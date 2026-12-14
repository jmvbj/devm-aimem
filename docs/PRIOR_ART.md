# Prior Art: what QNX 8.0 already provides, and what `devm-aimem` adds

Environment: QNX SDP 8.0.0 (x86_64), QEMU/KVM guest, 2 GB RAM, 4 vCPU.
All numbers below come from `tests/*.log` produced on that guest. No Linux comparison is made.

## 1. What exists in this SDP install

| Mechanism | What it does | Source |
|---|---|---|
| `RLIMIT_AS` | Per-process address-space cap | measured, `tests/p2_rlimit_run1.log` |
| `RLIMIT_DATA` | Per-process cap on private anonymous memory only | measured |
| `RLIMIT_FREEMEM` | Cap on **total system memory usage** seen by this process's allocations; unit is 0.1 % of RAM. Intended "to crudely partition the memory pool" | header `sys/resource.h`, measured |
| `RLIMIT_SHM_HANDLES_NP` | Max number of created-but-not-yet-consumed shm handles per process (counted for the creator) | header `sys/resource.h`; `shm_create_handle()` returns `EAGAIN` beyond it |
| Enhanced `_IO_MMAP` reply | A resource manager answers `mmap()` with its own shm object and offset, no handle (`_IO_MMAP_REPLY_FLAGS_SERVER_SHMEM_OBJECT`) | Writing a Resource Manager, "Handling mmap() messages"; measured `tests/p3_mmap_ext_probe.log` |
| Containers (`sys/container.h`) | Process grouping with id range and chroot. `container_config_t` has no memory field | header |
| Adaptive partitioning | `PROCMGR_AID_APS_ROOT` ability exists (scheduler). No `mempart`/`sched_aps` header and no `aps` tool in this install | header grep, VM listing |

Not verified: whether a separate package provides memory partitioning on 8.0.
Verifying requires `qnxsoftwarecenter_clt -listAccessible` with a myQNX account.

## 2. Measured behaviour of the native limits (`tests/rlimit_probe.c`)

| Test | Result |
|---|---|
| No limit, anon 8 MB chunks | reached 400 MB cap of the test |
| `RLIMIT_AS=100MB`, anon | 96 MB, then `ENOMEM` |
| `RLIMIT_AS=100MB`, shm | 96 MB, then `ENOMEM` |
| `RLIMIT_DATA=100MB`, anon | 96 MB, then `ENOMEM` |
| `RLIMIT_DATA=100MB`, shm | **400 MB, not limited** (shared memory bypasses it) |
| `RLIMIT_FREEMEM=400` (40 %), anon / shm | 608 MB / 616 MB, then `ENOMEM` |
| Same class, second process arrives later (`FREEMEM=400`) | **0 MB**: first come, first served |
| Process without the limit arrives later | 600 MB granted (the unreserved part) |

Read-out:
- `RLIMIT_FREEMEM` is a static, class-wide ceiling checked **at allocation time**.
- Memory already held by an earlier process in the same class is never taken back. The measured low1 process kept its 616 MB for its whole lifetime while low2 got 0 MB.
- There is no event telling a process to shrink, and no notion of a model, a block, or an owner's priority at runtime.

## 3. Baseline without the driver: named shared memory (`tests/named_shm_probe.c`)

| Test | Result |
|---|---|
| Owner creates `model_weights` (16 MB) | Another process of the same uid opens it read-write |
| Same-uid process overwrites page 0 and calls `ftruncate(4096)` | Both succeed; later readers see size 4096 and a different checksum |
| Different uid (1001) tries to open read-write | `EACCES` (so protection depends entirely on uid separation) |
| Owner killed with `kill -9`, or exits normally | Object **still exists** and data is intact |
| Visibility | `ls /dev/shmem` does not list the object; `rm` does not remove it; only `shm_unlink()` does |
| Memory | Free memory dropped by about 33 MB for the three leftover objects and recovered after `shm_unlink` |

Read-out: with plain named shm, integrity depends on every same-uid process behaving, and leftovers are both invisible and unaccounted.

## 4. Existing hackathon work (search, not exhaustive)
ivshm, IronBus, HostShare, Patchbay, qnx-vsock, QNX-vNPU-Gen, SensorHub, resmgr-kit, resfuzz.
None of those found addresses model-aware memory governance.

## 5. Difference of `devm-aimem`

| Need | Native QNX | `devm-aimem` |
|---|---|---|
| Class-wide memory ceiling | `RLIMIT_FREEMEM` (static, first come first served) | Tiered budget with reserved share for safety tier |
| Take memory back from a lower-priority holder at runtime | Not available | `shm_revoke` on that holder's blocks |
| Tell the holder before taking it back | Not available | Pressure notification with grace period (planned, D6) |
| Partial reclaim of a growing KV cache | Not available | Block-based arenas, tail blocks reclaimed (planned, D5) |
| Weights shared read-only, unreadable by path | Named shm, same-uid writable | Anonymous sealed object, mapped read-only through the driver's `_IO_MMAP` handler (no handle, nothing to hoard) |
| Accounting returned when a client dies | Leftover named objects remain | `io_close_ocb` returns blocks and budget |
| Audit | none specific | `slog2` events, `/dev/aimem` status |

## 6. Complementary use of native limits
- `RLIMIT_SHM_HANDLES_NP` limits the **creator** of handles, i.e. the driver, not the client. The driver raises its own limit at start-up and locks `PROCMGR_AID_RLIMIT`; only arena blocks still use handles (see `docs/FAILURE_MODEL.md` section 8).
- `RLIMIT_FREEMEM=infinite` for the safety tier plus a finite value for others gives a coarse floor even if the driver is down. Worth stating as defence in depth.

## 7. Limits of this document
- Only the SDP 8.0 install on this machine was inspected.
- Memory partitioning on other QNX versions or packages was not tested.
