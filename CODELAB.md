# Codelab: hand out memory you can take back, with a QNX 8.0 resource manager

**What you build:** a small resource manager `/dev/lend` that gives other processes shared memory,
with three guarantees:
- they can only map what you gave them;
- you can take it back at any time;
- when they die, you get it back automatically.

On the way you meet five QNX 8.0 behaviours that are easy to get wrong. Each one was hit while
building [`devm-aimem`](README.md) and measured on a real QNX 8.0 target.

**Time:** about 60 minutes. **You need:** QNX SDP 8.0 on Linux or WSL, a QNX 8.0 x86_64 target
(the QEMU image from `mkqnximage` works), root on the target, and one ordinary user (uid 1001 here).

| Step | You learn |
|---|---|
| 1 | build flags that make the QNX shm extensions visible |
| 2 | create an anonymous, revocable, sealed object |
| 3 | give another process a handle, and map it there |
| 4 | the handle is single-use |
| 5 | restrict a handle to a subrange, and the flag combination that really enforces it |
| 6 | wrap it in a resource manager and learn who is calling |
| 7 | take memory back with `shm_revoke()` and reclaim on client death |
| 8 | warn the client first: registered events and `MsgDeliverEvent()` |
| 9 | measure a periodic task without fooling yourself |
| 10 | typed memory and PCI BAR memory; who may revoke |
| 11 | put a client thread on a CPU budget |
| 12 | hand out read-only memory without handles (enhanced mmap), and why not for revocable memory |
| 13 | after the driver is `kill -9`ed and restarted: the holdings journal, identity checks, terminating a process, and three pitfalls we actually hit |

---

## Step 1: build flags

```sh
source ~/qnx800/qnxsdp-env.sh
qcc -Vgcc_ntox86_64 -std=gnu11 -O2 -Wall -Wextra -Werror lend.c -o lend
```

> **Pitfall 1.** With `-std=c11`, `shm_revoke`, `shm_create_handle`, `mmap_handle_pid` and `shm_handle_t` are
> all "undeclared". They sit inside `#if defined(__EXT_QNX)` in `<sys/mman.h>`. Use `-std=gnu11`, or define
> `_QNX_SOURCE` before the first include.

## Step 2: an object nobody can find, resize or keep

```c
#define _QNX_SOURCE
#include <fcntl.h>
#include <sys/mman.h>

int make_block(size_t size) {
    int fd = shm_open(SHM_ANON, O_RDWR | O_CREAT | O_TRUNC, 0600);   /* no name at all */
    if (fd < 0) return -1;
    /* allocate, mark revocable, seal the layout - in one call */
    if (shm_ctl(fd, SHMCTL_ANON | SHMCTL_REVOCABLE | SHMCTL_SEAL, 0, size) != 0) { close(fd); return -1; }
    return fd;
}
```

- `SHM_ANON`: the object has no path, so no other process can `shm_open()` it.
- `SHMCTL_REVOCABLE`: you may later call `shm_revoke()` on it.
- `SHMCTL_SEAL`: the layout is fixed. A later `shm_ctl()` on it fails with `EPERM`. Seal protects the
  layout, not the content; read-only access comes from the handle (step 3).

**Why not just a named object?** On our target, `shm_open("/model_weights", ...)` gave any process of the same
uid read-write access. It could overwrite the data and `ftruncate()` it to 4 KiB. After the creator was killed,
the object still existed, yet `ls /dev/shmem` did not list it and `rm` did not remove it; only `shm_unlink()` did.
Three forgotten objects held about 33 MB.

## Step 3: give it to one process

The owner creates a handle **for a specific pid**:

```c
shm_handle_t h;
shm_create_handle(fd, client_pid, O_RDONLY, &h, SHM_CREATE_HANDLE_OPT_NOFD);
/* send h and your pid to the client (a reply, a pipe, ...) */
```

The client maps it:

```c
void *p = mmap_handle_pid(NULL, size, PROT_READ, MAP_SHARED | MAP_HANDLE, h, owner_pid, 0);
```

> **Pitfall 2.** Two details, each of which makes the call fail with `ESRCH` ("No such process"), which
> sends you looking at pids:
> - The flags must contain **`MAP_HANDLE`**. Without it, every variant fails.
> - The prototype is `mmap_handle_pid(addr, len, prot, flags, handle, pid, off)`: **pid comes before off**.
>
> Check the prototype in `$QNX_TARGET/usr/include/sys/mman.h` rather than trusting examples.

`O_RDONLY` in the handle is enforced: mapping it with `PROT_WRITE` fails with `EACCES`. A process that stores
into a read-only mapping gets `SIGSEGV`, and the data stays unchanged. `SHM_CREATE_HANDLE_OPT_NOFD` means the
client cannot turn the handle into a file descriptor: `shm_open_handle()` returns `EPERM`, so it cannot pass
the memory on to a third process.

## Step 4: the handle is single-use

Try this in the client:

```c
int fd2 = shm_open_handle(h, O_RDONLY);                     /* fails with EPERM (NOFD) ...          */
void *p = mmap_handle_pid(NULL, size, PROT_READ,
                          MAP_SHARED | MAP_HANDLE, h, owner_pid, 0);  /* ... and now this fails too: ESRCH */
```

> **Pitfall 3.** The first use of a handle consumes it, **even a failed one**. The comment on
> `RLIMIT_SHM_HANDLES_NP` in `<sys/resource.h>` confirms the model: it counts "handles created and not yet consumed".
> Never probe a handle before using it. If a mapping fails, ask the owner for a new handle.

## Step 5: a handle for part of an object

Many models in one object, each client sees only its own:

```c
shm_create_subrange_handle(vault_fd, client_pid, O_RDONLY, &h,
                           SHM_CREATE_HANDLE_OPT_NOFD | SHM_CREATE_HANDLE_OPT_SUBRANGE,
                           model_size, model_offset);
/* client: mmap_handle_pid(NULL, model_size, PROT_READ, MAP_SHARED | MAP_HANDLE, h, owner_pid, 0)
 *         offset 0 in the mapping = model_offset in the object */
```

> **Pitfall 4.** Use **both** options. On our target, with `SUBRANGE` alone, the handle was opened as an fd,
> the offset was ignored (the client saw page 0 of the object), and a mapping larger than the subrange
> succeeded. With `NOFD | SUBRANGE`, the offset applied, and a mapping one page too long or with a shifted
> offset failed with `EINVAL`.

## Step 6: a resource manager that knows its callers

Skeleton (full version: `src/devm_aimem.c`):

```c
struct lend_ocb;
#define IOFUNC_OCB_T struct lend_ocb
#include <sys/iofunc.h>
#include <sys/dispatch.h>

typedef struct lend_ocb { iofunc_ocb_t hdr; pid_t pid; uid_t uid; int fd; } lend_ocb_t;

static lend_ocb_t *ocb_calloc(resmgr_context_t *ctp, iofunc_attr_t *attr) {
    lend_ocb_t *o = calloc(1, sizeof(*o));
    struct _client_info ci;
    if (!o || ConnectClientInfo(ctp->info.scoid, &ci, 0) == -1) { free(o); return NULL; }
    o->pid = ctp->info.pid;          /* from the kernel, not from the message */
    o->uid = ci.cred.euid;
    o->fd = -1;
    return o;
}
```

Hook it up: `iofunc_funcs_t.ocb_calloc/ocb_free`, `mount.funcs`, then `resmgr_attach()`. Handle a `devctl` that creates
a block and returns a handle for `o->pid`.

Identity rules worth copying:
- Take the caller's pid and uid from the kernel (`ctp->info`, `ConnectClientInfo`). Never read them from the request.
- `ctp->info.priority` is the priority of the calling thread. Use it together with a uid list: a process can
  raise its own priority, but it cannot change its uid.

> Callback signatures: with `IOFUNC_OCB_T` defined, `resmgr_io_funcs_t.devctl/read/close_ocb` still expect
> `void *` as the third argument. Declare yours that way and cast inside, or `-Werror` stops the build.

## Step 7: take it back, and get it back when the client dies

```c
shm_revoke(block_fd, client_pid);   /* the client's mapping is gone; its next access faults */
close(block_fd);
```

Reclaim on death is the resource manager's `close_ocb`:

```c
static int io_close_ocb(resmgr_context_t *ctp, void *reserved, void *v) {
    lend_ocb_t *o = v;
    if (o->fd >= 0) { shm_revoke(o->fd, o->pid); close(o->fd); }
    return iofunc_close_ocb_default(ctp, reserved, &o->hdr);
}
```

QNX closes every connection of a process that exits, including on `kill -9`, so this runs every time.
Measured: 16 MiB back within 100 ms of `kill -9`.

**Taking back only part.** Make large buffers out of several blocks. The client reserves the full address
range once, then places each block in it:

```c
uint8_t *base = mmap(NULL, n * BLK, PROT_NONE, MAP_ANON | MAP_PRIVATE, -1, 0);  /* reserve */
for (int i = 0; i < n; i++)
    mmap_handle_pid(base + i * BLK, BLK, PROT_READ | PROT_WRITE,
                    MAP_SHARED | MAP_HANDLE | MAP_FIXED, h[i], owner_pid, 0);
```

The range is contiguous, so a `memcpy` across a block boundary works. Revoking only the last two blocks
left the first two readable with their data intact, while the last two faulted.

## Step 8: warn the client before you take it back

QNX 8.0 servers may only deliver events that the client has **registered** for them:

```c
/* client */
int chid = ChannelCreate(_NTO_CHF_PRIVATE);
int coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
struct sigevent ev;
SIGEV_PULSE_INIT(&ev, coid, SIGEV_PULSE_PRIO_INHERIT, MY_PULSE_CODE, 0);
MsgRegisterEvent(&ev, fd);                                     /* fd = open("/dev/lend") */
devctl(fd, DCMD_LEND_NOTIFY, &ev, sizeof(ev), NULL);           /* hand the event to the server */
```

```c
/* server, in the devctl handler */
MsgVerifyEvent(ctp->rcvid, ev);          /* refuse events the client did not register */
o->ev = *ev; o->ev_rcvid = ctp->rcvid;   /* keep both */

/* later, from any thread, when you need the memory */
MsgDeliverEvent(o->ev_rcvid, &o->ev);
```

The stored `rcvid` stays valid after you replied, so another thread can deliver the pulse later. Measured
(`tests/probe_notify.c`): a second server thread delivered the pulse 1 s after the reply, and the client received it
after 1000 ms, both as root and as uid 1001.

The pattern used in `devm-aimem`:
1. A high-priority request does not fit. Do not reply yet: return `_RESMGR_NOREPLY` and keep `ctp->rcvid`.
2. Deliver the pulse to the holders, and give them `grace_ms`.
3. A holder that shrinks in time is never revoked and never faults.
4. When `grace_ms` expires, `shm_revoke()` whatever is still held. Then `MsgReply()` the waiting request from a background thread.

The wait of the high-priority client is now bounded by `grace_ms` (measured 50-51 ms with 50 ms configured).

**Do not allocate on the critical path.** Creating SHM blocks costs page allocation and zeroing. In our guest it took 10 ms for
16 MiB and 109 ms for 48 MiB. Pre-create the high-priority client's blocks and hand out only handles: 16 MiB then took
0.1-0.5 ms. Destroy released blocks and rebuild them in the background, so nobody receives another client's data.

## Step 9: measure a periodic task without fooling yourself

To show that memory contention does not disturb a real-time task, you need a periodic task and an honest metric.
We got it wrong twice before it was right:

> **Pitfall 5a: tick rounding.** `pidin syspage=qtime` showed `nsec_inc` 0xf4240, i.e. a 1 ms clock tick.
> `clock_nanosleep(TIMER_ABSTIME)` with a 1 ms period then "missed" a third of its deadlines **with nothing else running**.
> Use a periodic timer armed with `TIMER_PRECISE`:
>
> ```c
> struct sigevent ev; SIGEV_SIGNAL_INIT(&ev, SIGRTMIN);
> timer_create(CLOCK_MONOTONIC, &ev, &tid);
> struct itimerspec its;
> its.it_value.tv_sec = start_s; its.it_value.tv_nsec = start_ns;   /* assign by NAME ... */
> its.it_interval.tv_sec = 0;    its.it_interval.tv_nsec = 1000000;
> timer_settime(tid, TIMER_ABSTIME | TIMER_PRECISE, &its, NULL);
> ```
>
> **Pitfall 5b: field order.** QNX declares `it_value` **before** `it_interval`, so `{{0, 1000000}, {0, 5000000}}`
> sets a 5 ms period, not 1 ms. Assign the fields by name.
>
> **Pitfall 5c: drift.** The precise timer's period was 1001.3 us against `CLOCK_MONOTONIC` on our guest. If you measure lateness
> as `now - (start + i * period)`, the error accumulates to tens of milliseconds. Measure the interval between consecutive
> wake-ups instead. Count merged periods with `timer_getoverrun()`.

Then compare **with and without** the contention, on the same machine. Report the baseline next to the result.
Our idle guest also missed a few periods, so we report "no degradation", not "zero misses" (`demo/ctl_loop.c`).


## Step 10: other memory, other limits (what we learned adding backends)

The same lend/revoke pattern works for memory that is not ordinary RAM. Each case had its own trap.

**Typed memory (e.g. memory below 4 GiB for 32-bit DMA engines).**

```c
int tfd = posix_typed_mem_open("/below4G", O_RDWR, POSIX_TYPED_MEM_ALLOCATE);
int fd  = shm_open(SHM_ANON, O_RDWR | O_CREAT | O_TRUNC, 0600);
shm_ctl(fd, SHMCTL_TYMEM | SHMCTL_ANON | SHMCTL_REVOCABLE | SHMCTL_SEAL, (uint64_t)tfd, size);
```

> **Pitfall 6.** The third argument of `shm_ctl()` is the typed-memory **fd**. Open it with `POSIX_TYPED_MEM_ALLOCATE`:
> with `ALLOCATE_CONTIG` the same call failed with `EBADF`, and without `SHMCTL_ANON` it failed with `EINVAL`.
> Measured: 2 MiB blocks at physical 0x2000000-0x8200000, contiguous, handed out and revoked like RAM blocks.

**PCI BAR memory (here QEMU `ivshmem-plain`, standing in for an accelerator's on-board memory).**

```c
ThreadCtl(_NTO_TCTL_IO_LEVEL, (void *)_NTO_IO_LEVEL_1);        /* x86: libpci faults without it */
pci_bdf_t bdf = pci_device_find(0, 0x1af4, 0x1110, PCI_CCODE_ANY);
pci_devhdl_t h = pci_device_attach(bdf, pci_attachFlags_EXCLUSIVE_OWNER, &err);
pci_device_read_ba(h, &nba, ba, pci_reqType_e_UNSPECIFIED);    /* BAR2 address and size */
shm_ctl(fd, SHMCTL_PHYS | SHMCTL_REVOCABLE | SHMCTL_SEAL, bar2 + offset, size);
ThreadCtl(_NTO_TCTL_IO_LEVEL, (void *)_NTO_IO_LEVEL_NONE);     /* give it back - see pitfall 7 */
```

Creating physical objects needs abilities you want to drop afterwards. So carve every block at start-up.
Do not destroy blocks: revoke, zero, and reuse them. The host saw the data in the device memory while a client
held a block, and 0 non-zero pages once everything was released.

> **Pitfall 7.** `procmgr_ability(... PROCMGR_AID_IO ...)` stops a process from *acquiring* I/O privilege again.
> It does **not** take back the level the thread already holds. Our self-test, which calls `ThreadCtl(IO_LEVEL)` after the lock-down,
> caught this and refused to run until the driver dropped to `_NTO_IO_LEVEL_NONE` itself. Test the abilities you drop: do not assume.

**Revocation belongs to the creator.**

> **Pitfall 8.** `shm_revoke()` on an object whose creator has exited returns `EPERM`, even from a process that holds an fd
> to it. So you cannot hand objects to a "keeper" and revoke through it after the creator dies. If revocation must survive a
> restart, the long-lived process has to be the one that creates the objects.

**ABI changes fail safely.**

> `devctl()` command codes built with `__DIOT/__DIOF/__DIOTF` include `sizeof(type)`. When we grew a structure, an old client
> got `ENOTTY` instead of a half-filled reply. Rebuild every client together with the server.

## Step 11: limit CPU, not only memory

A background thread can be put on a sporadic-server budget by the server, without the client's cooperation:

```c
struct sched_param sp = {0};
sp.sched_priority = prio;                      /* while budget lasts */
sp.sched_ss_low_priority = 5;                  /* afterwards */
sp.sched_ss_max_repl = 8;
sp.sched_ss_repl_period = (struct timespec){0, 100000000};   /* 100 ms */
sp.sched_ss_init_budget = (struct timespec){0, 30000000};    /* 30 ms */
SchedSet(client_pid, ctp->info.tid, SCHED_SPORADIC, &sp);
```

On one CPU, a 10r busy thread starved an 8r periodic task completely (100 % missed, worst response 6.2 s).
With the 30 %/100 ms budget, misses went back to the level of the task running alone (20-23 %; this VM loses CPU to its host),
and the busy thread kept about 76 % of its throughput (`demo/cpu_contend.c`, `tests/x9_cpubudget_run4_*.log`).

> **Pitfall 9: measuring contention.** Four mistakes, each of which made the numbers look plausible and wrong:
> 1. Fix the task's schedule **before** pinning it to the contended CPU. Otherwise a task that is starved right away starts its
>    clock only after the contention ends, and measures an idle CPU.
> 2. Count releases that passed while the task was starved as misses. Do not skip them.
> 3. In a VM, the host takes CPU away from the guest (steal time): a fixed loop took 0.23-0.63 s of wall time on different vCPUs
>    for the same 0.11 s of thread CPU time. Always run the "alone" baseline in the same session.
> 4. Check the CPUs: vCPU 0 of our guest was markedly slower. Pin to a quieter one.

## Step 12: map without a handle (enhanced mmap protocol), and where not to

Each handle that is created and not yet used counts against the creator's `RLIMIT_SHM_HANDLES_NP` (default 50).
A client that keeps asking for read-only weights and never maps them costs the server one slot per request and
nothing else. QNX 8.0 has a second way to hand out a shared-memory object: the client calls plain `mmap()` on the
resource manager's fd, and the `_IO_MMAP` handler answers with **its own** object and an offset
(Writing a Resource Manager, "Handling mmap() messages"):

```c
static int io_mmap(resmgr_context_t *ctp, io_mmap_t *msg, void *ocb) {
    io_mmap_ext_t *m = (io_mmap_ext_t *)msg;
    if (ctp->info.dstmsglen < (_Ssize64t)sizeof(struct _io_mmap_reply_ext)) return ENOSYS; /* old procnto */
    pid_t client = (pid_t)msg->i.info.pid;            /* NOT ctp->info.pid, see pitfall 10 */
    /* ... decide from client, msg->i.offset, msg->i.requested_len, msg->i.prot / required_prot ... */
    memset(&m->o, 0, sizeof(m->o));
    m->o.base.allowed_prot = PROT_READ;
    m->o.base.fd = vault_fd;                          /* the server's object */
    m->o.base.offset = model_offset;                  /* where in it */
    m->o.base.coid = -1;
    m->o.extended.flags = _IO_MMAP_REPLY_FLAGS_USE_EXTENDED | _IO_MMAP_REPLY_FLAGS_SERVER_SHMEM_OBJECT;
    return _RESMGR_PTR(ctp, &m->o, sizeof(m->o));
}
/* client: p = mmap(NULL, len, PROT_READ, MAP_SHARED, fd_of_dev_lend, offset_token); */
```

No handle is created, so nothing can be hoarded: with the server's handle limit lowered to 4, a client mapped
200 times; `allowed_prot = PROT_READ` also refuses a later `mprotect(PROT_WRITE)`; a revocable object served this
way is still revoked by `shm_revoke()`, is not inherited across `fork()`, and works with `MAP_FIXED`
([`tests/p3_mmap_ext_probe.log`](tests/p3_mmap_ext_probe.log)). The official note applies: the memory manager
enforces no policy here, the handler must check every request itself.

> **Pitfall 10.** `_IO_MMAP` is sent by procnto on the client's behalf, so `ctp->info.pid` is **1**. The client is in
> the message: `msg->i.info.pid`. A policy keyed on `ctp->info.pid` silently treats every client the same.

> **Pitfall 11.** Do not use this path for memory you will take back. The mapping is built **after** your reply. If
> `shm_revoke()` runs between the reply and the mapping, the late mapping survives: replying and revoking at once,
> 4882 of 5000 mappings were still readable afterwards ([`tests/p3_mmap_ext_race.log`](tests/p3_mmap_ext_race.log)).
> A handle does not have this hole, because `shm_revoke()` also destroys the unused handle. `devm-aimem` therefore
> maps read-only weights this way (never revoked) and keeps handles for revocable arena blocks.

> **Pitfall 12.** An unused handle keeps its `RLIMIT_SHM_HANDLES_NP` slot even after the object is closed and gone.
> With a limit of 4: create a handle, then `close()` the object: the 5th round fails with `EAGAIN`. `shm_revoke()`
> first, then `close()`: 1000 of 1000 rounds succeed ([`tests/p3_handle_revoke_probe.log`](tests/p3_handle_revoke_probe.log)).
> Always revoke before you release an object you made handles for.

## Step 13: after a driver restart, find out who still holds old memory

The problem: after the creator exits, nobody can `shm_revoke()` (pitfall 8), so a restarted driver cannot reclaim old
memory. What you can do: record who holds what, verify only against the kernel after a restart, and terminate the
holding process if you must. The full implementation is in `src/journal.c` (the journal format, compiles on the host),
`src/recovery.c` (the decisions, no QNX calls), and the `recovery_*` functions in `src/devm_aimem.c`. Below is only the
approach and the measured numbers; the numbers come from `docs/evidence/T22_run51.log`, `T23_run51.log`.

**Record the holdings.** In the shared memory from `shm_open("/aimem_journal", O_CREAT | O_RDWR, 0600)` the driver
writes fixed-size entries: pid, process start time, tier, byte count, and each block's `st_dev/st_ino`. The file keeps
two copies, each with an FNV-1a checksum, written in a fixed order (first set one copy's `valid=0`, write the contents
and checksum, then mark it valid), so an interrupted half-write never reads back as a mixed old/new entry.

**Verify old holders; do not trust the client.** Use `devctl()` on `/proc/<pid>/as`:

```c
int fd = open("/proc/<pid>/as", O_RDONLY);
devctl(fd, DCMD_PROC_INFO, &info, sizeof(info), NULL);        /* info.start_time: guard against pid reuse */
devctl(fd, DCMD_PROC_MAPINFO, NULL, 0, &n);                    /* first get the number of mappings */
devctl(fd, DCMD_PROC_MAPINFO, mi, cap * sizeof(*mi), &got);    /* mi[i].dev / mi[i].ino: which object is mapped */
```

If the process start time disagrees with the journal, or the process does not exist: clear the entry, send no signal.
If it matches and the mapping table still contains the `dev,ino` from the journal: it still holds the old object.
Re-verify identity once more before terminating; after `kill(pid, SIGKILL)`, poll `/proc/<pid>/as` until `ENOENT`, then
clear the entry. Measured (T22, run 51): the stubborn background holder is terminated after the grace period (2 s),
`background` old usage 25165824 -> 0 (which included a cooperating client's 8 MiB — after it reconnected its old mapping
was released, so it was cleared, not terminated); the stubborn safety holder's 16 MiB is not terminated, only accounted;
a holder that exited on its own while the driver was down checks out as `absent`, is cleared, and is never signalled.

### Pitfalls we actually hit

> **Pitfall 13: weight slots are shared per process, not per connection.** One process can open several connections to
> `/dev/aimem`, and each connection may "look up a model" and get a mapping authorization. The journal's weight-entry
> slots are allocated by (pid + process start time), so several connections of one process share a slot, with a
> reference count (`wproc[].refs`) tracking how many connections use it; the journal entry is cleared only when the last
> connection closes. There are 64 weight slots in total. If each connection took its own slot, a process reconnecting
> repeatedly would exhaust the slots; if the first connection closing cleared the entry, a process that still has a
> mapping would vanish from the journal. These two reasons are deduced from the code structure, not verified with a
> separate fault; what the measurements support is that T21 (one connection remapping 200 times, 5 concurrent processes
> doing 800 lookups each) passed every time in runs 51-55, never refused once.

> **Pitfall 14: after an object is destroyed, its `ino` can be reused by a new object.** Deciding "this process still
> holds the old object" relies on the `(dev, ino)` in the mapping table. A design-stage probe found that after an object
> is destroyed a new object may get the same `ino`, while objects that exist at the same time have distinct `ino`s (probe
> `tests/probe_journal.c`, 6 runs of V2c pass: the old block and the control block have different `ino`s, see
> `tests/e_probe_journal.log`). The reuse itself was not separately journaled; this point rests on the design-document
> record. So every object the new driver creates (vault, arena blocks, pre-built blocks, PCI BAR blocks) is `fstat()`ed
> at creation to register its `(dev, ino)` and removed on destruction, and anything in that set is not counted as an
> "old object" during the decision (`own_add`, `recovery_holds`). Otherwise, if the new driver's block happened to take
> an old block's `ino`, an innocent process would be treated as an old holder and terminated.

> **Pitfall 15: using `slay -f` to clean up processes on a QNX target can also end the ssh session.** This showed up
> during acceptance. `verify_evidence.sh`'s `stop_all` uses `slay -9 -f aimem_demo ...` and `slay -f devm-aimem`. The
> approach in the final acceptance was: put the script in a file, send it to the target with `ssh ... 'sh -s' < script`,
> run the real long task in the background with `nohup sh /data/verify_evidence.sh <run> > outfile 2>&1 < /dev/null &`,
> and keep the names to be cleaned off the ssh command line; with that, the five acceptance runs (each of which runs
> `slay -9 -f` several times internally) never dropped the session once. The mechanism is not confirmed: afterwards we
> tried, on the target, putting a non-existent name in the ssh command string and `slay -f`-ing that name, and the
> session was not ended (once with `slay -f zzmarkerq` directly in the command, once with a background
> `sh -c 'sleep 20; echo zzmarkerq'` then `slay -f zzmarkerq`), so we could not reproduce it. All we can state is that
> the send-a-script, background-the-task approach above did not misbehave in these five runs.

---

## Where to go next

- The full driver adds tiers, reservations, a weight vault with deduplication, and a failure model:
  [`src/devm_aimem.c`](src/devm_aimem.c), [`docs/FAILURE_MODEL.md`](docs/FAILURE_MODEL.md).
- The client library hides steps 3-8 behind `aimem_open / aimem_map_weights / aimem_arena_* / aimem_poll_pressure`:
  [`include/aimem.h`](include/aimem.h).
- Every claim above has a log in [`tests/`](tests/) or [`docs/evidence/`](docs/evidence/).

### Cheat sheet

| Symptom | Cause |
|---|---|
| `shm_revoke` undeclared | `-std=c11`; use `-std=gnu11` / `_QNX_SOURCE` |
| `mmap_handle_pid` → `ESRCH` | missing `MAP_HANDLE`, pid/off swapped, or the handle was already used |
| subrange offset ignored, oversize map allowed | `SUBRANGE` without `NOFD` |
| `shm_open_handle` → `EPERM` | the handle is `NOFD`, as intended |
| server cannot deliver a pulse | client did not call `MsgRegisterEvent` |
| object in `/dev/shmem` cannot be seen or removed | named object outlives its creator; use `shm_unlink()` |
| 1 kHz loop misses deadlines while idle | 1 ms tick; use `TIMER_PRECISE` |
| `shm_ctl(SHMCTL_TYMEM...)` -> `EBADF` | typed memory opened with `ALLOCATE_CONTIG`; use `ALLOCATE` |
| self-test: I/O privilege still allowed after lock-down | the thread still holds its I/O level; drop to `_NTO_IO_LEVEL_NONE` |
| `shm_revoke` -> `EPERM` | the caller is not the creator of the object |
| old client gets `ENOTTY` | devctl codes encode the structure size; rebuild clients |
| starved task reports few misses | its clock started after the starvation, or skipped releases were not counted |
| 1 ms timer fires every 5 ms | `itimerspec` initialised by position |
| `_IO_MMAP` policy sees every client as pid 1 | use `msg->i.info.pid`, not `ctp->info.pid` |
| a revoked client still has a mapping served by `_IO_MMAP` | mapping was built after the revoke; use handles for revocable memory |
| `shm_create_handle` -> `EAGAIN` with few live objects | unused handles of closed objects keep their slots; revoke before close |
| an innocent process treated as an old holder after restart | a new object reused an old object's `ino`; register the `(dev, ino)` of objects you create and exclude them in the decision |
| a process's journal entry vanishes early, or slots run out | weight slots must be shared per process and reference-counted, not allocated per connection |
| ssh drops while running a cleanup script on the target | the relation between `slay -f` and the session is unconfirmed; send the script as a file, background the long task with `nohup`, write output to a file |
