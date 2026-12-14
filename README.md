
# devm-aimem — memory governance for on-device AI on QNX 8.0


**A QNX 8.0 kernel-level driver built for one job: governing memory among on-device AI models.**
General-purpose allocators treat every buffer alike. `devm-aimem` is shaped around how AI models
actually use memory on an automotive SoC — read-only weights shared zero-copy, a KV cache that grows
and must be clawed back, a safety model that needs a guaranteed reserve — and enforces that with QNX's
own revocable shared memory, handles, and resource-manager mechanisms.


---


`devm-aimem` is a QNX 8.0 resource manager (`/dev/aimem`) that decides who gets memory when several
AI models share one SoC with hard real-time software. A cockpit language model can grow its KV cache
freely, and a safety-relevant vision model still gets memory within a bounded time. When the language
model holds memory the vision model needs, the driver first asks for it back. If the memory is not
returned within the grace period, the driver takes it.

Category: **Low-level Software**. Also entered for **Best Use of QNX-specific Technologies** and
**Best Codelab** ([CODELAB.md](CODELAB.md)).

> Everything below was measured on QNX SDP 8.0.0 x86_64 in a QEMU/KVM guest (WSL2 host, 4 vCPU, 2 GB).
> Each number refers to a raw log in [`docs/evidence/`](docs/evidence/) or [`tests/`](tests/).
> No neural network runs. The workloads are *model-shaped*: real weight files are mapped read-only, and a
> KV cache grows block by block. See [Limits](#limits).

---

## The problem

A cockpit/ADAS domain controller now runs these on the same SoC and the same memory:

| Workload | Priority | Memory behaviour |
|---|---|---|
| Brake / steering control loop | hard real-time, 1 kHz | small, static |
| Driver-assist vision model (YOLO-class) | high | fixed weights plus a fixed per-frame workspace; must always get it |
| Cockpit assistant (small language model) | low | large weights plus a KV cache that **grows with every token** |

The language model is the problem. Its KV cache grows until something stops it. When the vision model
needs a burst of memory at that moment, one of two things usually happens: the vision model's allocation
fails, or someone kills the assistant.

### What QNX 8.0 already offers, and what is missing

We measured the native mechanisms first ([`docs/PRIOR_ART.md`](docs/PRIOR_ART.md)):

| Need | Native QNX 8.0 (measured) | devm-aimem |
|---|---|---|
| Cap a class of processes | `RLIMIT_FREEMEM` is a system-wide ceiling, first come first served. A second process of the same class got **0 MB** while the first kept 616 MB | Tiered budget with a reserved share for the safety tier |
| Cap one process | `RLIMIT_AS` works. `RLIMIT_DATA` does **not** limit shared memory (400 MB obtained under a 100 MB limit) | Per-model workspace limits that also cover shared memory |
| Take memory back at runtime | not available | `shm_revoke()` of individual blocks |
| Tell the holder first | not available | Pressure pulse plus grace period: the holder shrinks without faulting |
| Share weights safely | A named `/dev/shmem` object could be overwritten and `ftruncate`d by any process of the same uid, and **outlived** its creator invisibly (`ls` does not list it, `rm` cannot remove it) | Anonymous, sealed vault; read-only, bounded, single-use handles |

---

## What it does

**Core**
* **Weight vault.** One anonymous (`SHM_ANON`), sealed (`SHMCTL_SEAL`) object holds every model.
  A client looks its model up and calls plain `mmap()` on `/dev/aimem`; the driver's `_IO_MMAP` handler answers with the
  vault object and exactly the model's subrange, read-only (enhanced mmap reply, no handle, so nothing to hoard).
  Identical images are stored once (byte-for-byte comparison).
* **Block-based working memory.** A KV cache or activation arena is made of fixed blocks (2 MiB by default).
  Each block is its own `SHMCTL_REVOCABLE | SHMCTL_SEAL` object. `libaimem` places the blocks in one contiguous
  address range (`MAP_FIXED | MAP_HANDLE`), so the driver can take back **only the tail**.
* **Tiers decided by policy, not by the client.** Tier = configured uid set + priority reported by the kernel
  (`ConnectClientInfo`, `ctp->info.priority`). A process cannot claim the safety tier by asking for it.
* **Bounded yield.** If a safety request does not fit, the driver holds it with a deferred reply (`_RESMGR_NOREPLY`).
  Background holders get a pulse (`MsgDeliverEvent`). When `grace_ms` expires, the driver revokes whatever is still
  held and answers the safety request.
* **Pre-built reservations.** The safety tier's reserved workspace is created when the model is registered, so handing
  it out allocates no pages. Released blocks are destroyed and rebuilt off the critical path, so no client ever sees
  another client's data.
* **Lifetime and recovery.** `io_close_ocb` returns everything a dead client held. Models are declared in the
  configuration and loaded **before** `/dev/aimem` appears, so a restarted driver never comes up without them.
  驱动把每个持有（arena 块、已授权的权重映射）写进双副本、带校验的日志；`kill -9` 重启后读回日志，
  旧持有者的占用先计入账目，后台层持有者宽限期后仍占着就被结束，安全层持有者不结束（T22、T23）。
* **Hardening.** `procmgr_ability()` denies and locks every ability the driver does not need. A self-test then proves
  they are gone and exits if they are not. Every decision is logged to `slog2`. A bad configuration stops start-up.

**Extensions** (each with its own tests)
* **Read-only assets** (HD-map tiles, calibration): same vault, with a per-entry reader list (`[asset NAME] readers=`).
* **Signed images**: Ed25519 signature `<file>.sig` (OpenSSL 3 from the SDK). A missing or bad signature is refused;
  so is a tampered image, a wrong key, or a missing key.
* **Pressure levels**: normal / elevated / critical, pushed to any subscriber, including processes that allocate nothing.
* **Other memory**: arena blocks can come from typed memory (`/below4G`) or from a **PCI BAR**
  (QEMU `ivshmem-plain` standing in for an accelerator's on-board memory). The same policy and revocation apply.
* **CPU budget**: a background caller can be put on a `SCHED_SPORADIC` budget, without its cooperation.
* **Machine-readable state**: `aimemctl json` / `aimemctl watch`.

```
 control loop 70f        ADAS vision 60f (uid 1002)        cockpit LLM 10r (uid 1001)
   (no /dev/aimem)        libaimem                          libaimem
        |                    | open/devctl/mmap/mmap_handle_pid  |  ^ pressure pulse
        |                    v                                   v  |
        |   +------------------------- devm-aimem -------------------------+
        |   | policy  : uid + kernel priority -> tier   (aimem.conf)       |
        |   | vault   : SHM_ANON + SEAL, RO subrange via io_mmap, dedup,   |
        |   |           Ed25519 signatures, per-entry reader lists         |
        |   | arenas  : 2 MiB REVOCABLE blocks from RAM | typed mem | BAR  |
        |   | yield   : pulse -> grace -> shm_revoke tail blocks          |
        |   | levels  : normal/elevated/critical pulses                    |
        |   | OCB close -> return everything ; procmgr_ability ; slog2    |
        |   +--------------------------------------------------------------+
        v
   QNX 8.0 microkernel scheduling (T11 measures whether memory contention leaks into it)
```

---

## How we got here, and what we contribute to QNX

We did not start from an idea and write it up. We started from the QNX 8.0 shared-memory API, measured
exactly how it behaves on a real target, and let those measurements decide the design. Every claim in
this README is backed by a probe or an acceptance log in [`docs/evidence/`](docs/evidence/) and
[`tests/`](tests/) — including the dead ends.

### What we contribute

- **A reusable pattern for "lend memory you can take back" on QNX 8.0.** The combination that makes this
  safe — `SHM_ANON` + `SHMCTL_SEAL` + `SHMCTL_REVOCABLE`, single-use `NOFD` handles, `shm_revoke()`, and
  reclaim-on-close in `io_close_ocb` — is scattered across the manuals and easy to get wrong. We turned it
  into a working resource manager, a client library that hides the sharp edges, and a 13-step
  [CODELAB](CODELAB.md) that teaches it with runnable code.
- **A field guide to the QNX 8.0 pitfalls we actually hit**, each with the measurement that exposed it
  (CODELAB "Pitfall" boxes): the `-std` flag that hides the extension declarations; `mmap_handle_pid`
  argument order; a handle is consumed even by a failed use; `SUBRANGE` needs `NOFD` to be enforced;
  1 ms tick rounding and `itimerspec` field order in periodic measurement; typed-memory `shm_ctl` flags;
  I/O privilege that `procmgr_ability` does not take back; `_IO_MMAP` reporting every client as pid 1;
  an unused handle keeping its quota slot after the object is closed; and more.
- **Two findings about the revocation model, with the probes that prove them.** (1) The enhanced `_IO_MMAP`
  reply (`_IO_MMAP_REPLY_FLAGS_SERVER_SHMEM_OBJECT`) lets a resource manager hand out memory with no handle
  and therefore no quota to exhaust — but the mapping is built *after* the reply, so it cannot be safely
  revoked (measured: 4882/5000 mappings survived an immediate `shm_revoke`). We use it only for read-only
  weights, which are never revoked, and keep handles for revocable arena blocks. (2) An unused handle's
  `RLIMIT_SHM_HANDLES_NP` slot comes back only on `shm_revoke`, not on `close` — so the driver always
  revokes before it releases. Probes: [`tests/probe_mmap_ext.c`](tests/probe_mmap_ext.c),
  [`tests/probe_handle_revoke.c`](tests/probe_handle_revoke.c).

### How the design evolved (and what we dropped)

The shape of the driver is the result of measuring, not guessing. Some turns:

- **We tried the native limits first.** `RLIMIT_DATA` does not bound shared memory at all (400 MB obtained
  under a 100 MB limit); `RLIMIT_FREEMEM` is a static, system-wide ceiling, first-come-first-served
  ([`docs/PRIOR_ART.md`](docs/PRIOR_ART.md), [`tests/rlimit_probe.c`](tests/rlimit_probe.c)). Neither can
  give a safety model a reserved share. That is *why* the driver exists.
- **We dropped a "keeper process" design (optional item X4).** A probe showed that only the object's
  *creator* can `shm_revoke()`; a process that merely holds an fd gets `EPERM`
  ([`tests/probe_keeper.c`](tests/probe_keeper.c)). So revocation cannot be delegated, which reshaped how
  restart recovery had to work.
- **Restart recovery was designed against the hardest case we could build.** When the driver exits, old
  clients still hold memory no one can revoke. We measured what the kernel *will* tell a new driver —
  a process's start time and its live mapping table via `/proc/<pid>/as`
  ([`tests/probe_journal.c`](tests/probe_journal.c), 6 runs, 7/7) — and built recovery to depend only on
  those facts, never on the client's cooperation. Property-based tests pin the rules that must never
  break: an identity mismatch never signals a process, the safety tier is never killed
  ([`tests/pbt/`](tests/pbt/), 38 properties, also run under a sanitizer).
- **Property testing found a real bug.** A header counter was not saturating, so a forged huge byte count
  could wrap and make the driver under-count old usage. Fixed, with a regression test that fails on the
  old code and passes on the new ([`docs/FIX_3_7_REPORT.md`](docs/FIX_3_7_REPORT.md)).
- **We say what we did not prove.** No neural network runs; timings are from a VM; T11 could not support a
  zero-interference claim so we report it instead of judging it. See [Limits](#limits). We would rather be
  exact than impressive.

---

## Results

### Acceptance suite

[`scripts/verify_evidence.sh`](scripts/verify_evidence.sh) runs 23 pass/fail tests plus one measurement (T11).
The final code passed **23/23** on three consecutive runs on system RAM, and **23/23** once each on typed memory
(`/below4G`) and on a PCI BAR (QEMU `ivshmem`). The 38 host-side property tests pass under a memory sanitizer.

> Full per-run logs, the extra stress tests (log-slot exhaustion, VM reboot, fault injection), the sanitizer
> and hardened builds, and the one bug this work found and fixed are all recorded in
> [`docs/evidence/RESULTS.md`](docs/evidence/RESULTS.md) and [`docs/FIX_3_7_REPORT.md`](docs/FIX_3_7_REPORT.md).

The table below describes what each test shows; `T*_run*.log` names the raw log in [`docs/evidence/`](docs/evidence/).

| Test | What was shown | Evidence |
|---|---|---|
| T00/T05 | the shared-memory primitives behave as documented; `SHMCTL_SEAL` blocks layout changes (`EPERM`) | `T00_run*.log` |
| T01 | weights cannot be opened by name | `T01_run*.log` |
| T02 | two clients map the same 16 MiB model; free memory dropped by 1-2 MB, not 32 | `T02_run*.log` |
| T03 | `PROT_WRITE` mapping and a later `mprotect(PROT_WRITE)` refused (`EACCES`); a store faults; checksum unchanged | `T03_run*.log` |
| T04 | mapping one page beyond the model, or with a shifted offset: `EINVAL` | `T04_run*.log` |
| T06 | the weight mapping is checked per call: through an fd inherited by another process, or on a connection that did not look the model up: `EACCES` | `T04_run*.log` |
| T07 | background 40 + 32 MiB above the 64 MiB background cap: `ENOMEM` | `T07_run*.log` |
| T08/T15/T16 | safety asks for 48 MiB with 16 MiB free; the LLM shrinks 64 -> 48 -> 32 MiB on two pulses; the request waits 0-2 ms in the driver; retained KV data intact; no fault | `T08_run*.log` |
| T09 | an LLM that ignores the pulse loses 8 tail blocks when the 50 ms grace period ends (measured wait 50-51 ms) and faults on its next access | `T09_run*.log` |
| T10 | `kill -9` of a holder: 16 MiB back within 100 ms | `T10_run*.log` |
| T12 | spawn, physical mapping and I/O privilege are denied after start, abilities locked | `T12_run*.log` |
| T13 | unknown uid denied; non-loader cannot register; uid 1001 at `60f` stays background | `T13_run*.log` |
| T14 | reservation beyond the safety share: `ENOSPC`; request beyond a model's workspace: `ENOMEM` | `T14_run*.log` |
| T17 | driver `kill -9`: client mappings keep working; after restart the client reconnects and remaps (same checksum) | `T17_run*.log` |
| T18 | identical weights registered twice: vault use unchanged | `T18_run*.log` |
| T19 | invalid configuration: the driver refuses to start | `T19_run*.log` |
| T20 | 16 MiB from the safety reservation: worst of 5 requests under 1.3 ms every run, well below the 5 ms limit | `T20_run*.log` |
| T21 | hoarding: 4000 weight lookups never mapped, none refused; one connection remaps 200 times; 4800 unused block handles (driver limit 4096) returned on release; safety still served | `T21_run*.log` |
| T22 | 驱动 `kill -9` 后重启：4 个旧持有者。顽固后台持有者（A，16 MiB）宽限期（2 s）后被 `SIGKILL`，`legacy_bg` 25165824 → 0；顽固安全层持有者（B，16 MiB）不被结束，`legacy_safety`=16777216，退出后回 0；配合型 `d8_client`（C）未被结束，重连并建立新 arena；驱动停机期间自行退出的后台持有者（E）身份核对为 `absent`，被清除，没有对它发信号。安全层复查记录 5 条，相邻间隔在 1000-1003 ms 之间（五轮合计范围） | `T22_run*.log`、`T22_slog_run*.log` |
| T23 | 日志被破坏后重启，三种破坏各自独立：只破坏副本 A 的条目，账目不变（`legacy_safety`=16777216，`unattributed`=0）；同一条目两份都破坏，`unattributed`=16777216=`journal_poke` 报告的字节数，root `clear-unattributed` 后回 0；两份头部都破坏，`journal_lost` +1，级别 `critical` 且带 `(unacked)`，root `ack` 后恢复 `normal`。uid 1001 执行 `ack`、`clear-unattributed` 均得 `EACCES`，状态不变 | `T23_run*.log` |
| T11 | 1 kHz control loop under memory contention: **measured**, see below | `T11_run*.log` |

Beyond these 23, extra stress tests cover log-slot exhaustion, whole-VM reboot, mapping-read failure, PCI-BAR
block reuse after restart, old-format journal files, and sanitizer/hardened builds. They are described in
[`docs/evidence/RESULTS.md`](docs/evidence/RESULTS.md).

### Allocation latency

Creating blocks on demand in this guest took 10 ms for 16 MiB, 55 ms for 32 MiB and 109 ms for 48 MiB
([`tests/latency_baseline_run1.log`](tests/latency_baseline_run1.log)). Serving the safety tier from pre-built blocks
cut 16 MiB to 0.1-0.6 ms (T20, [`tests/latency_reserved_run1.log`](tests/latency_reserved_run1.log)).
A burst beyond the reservation still pays for new blocks: end-to-end 105-121 ms in T08 (of which 0-2 ms waiting for the
LLM to yield) and 143-158 ms in T09 (50-51 ms of it the grace period). With the PCI BAR backend, where all blocks are
carved at start-up, the same 48 MiB burst took **4.3 ms** end to end ([`tests/x8_pcibar_run3.log`](tests/x8_pcibar_run3.log)).

### T11: does memory contention reach the control loop?

70f, 1 ms period, `TIMER_PRECISE`, p99 period jitter, misses per 12000 periods. Each sample runs the loop idle, then
under the same memory-heavy workload twice: once **through `/dev/aimem`**, and once with plain anonymous memory and
**no driver** (`tests/plain_llm.c`, same sizes, steps, page touching and `kill -9`):

| sample | idle | through /dev/aimem | same load without the driver |
|---|---|---|---|
| acceptance run 43 | 449 us (16) | 594 us (36) | 495 us (23) |
| acceptance run 44 | 522 us (38) | 514 us (43) | 897 us (86) |
| acceptance run 45 | 560 us (36) | 470 us (21) | 651 us (42) |
| control experiment 1, round 1 | 320 us (4) | 471 us (22) | 319 us (1) |
| control experiment 1, round 2 | 329 us (3) | 354 us (4) | 776 us (71) |
| control experiment 2, round 1 | 435 us (11) | 542 us (29) | 333 us (4) |
| control experiment 2, round 2 | 346 us (0) | 327 us (3) | 845 us (62) |
| acceptance run 51 (restart-recovery code, RAM) | 440 us (3) | 559 us (33) | 593 us (28) |
| acceptance run 52 | 490 us (11) | 565 us (32) | 429 us (5) |
| acceptance run 53 | 611 us (33) | 390 us (3) | 408 us (6) |
| **median p99 (10 samples)** | **445 us** | **493 us** | **544 us** |

(Typed-memory and PCI-BAR runs are not folded into this table; their T11 numbers are in the per-run tables.)

In this guest, the memory-heavy workload sometimes raises p99 to 1.5-2.5x **with or without the driver**. The idle loop
alone varies from 320 to 560 us. We found no evidence that `/dev/aimem` adds interference beyond the workload itself,
and this environment cannot support a zero-interference claim. An earlier version of the suite judged T11 against
the idle baseline only. In the final regression that criterion failed in 2 of 3 runs, so we added the control group
and now report T11 instead of judging it.

### Extensions

| Extension | Result | Evidence |
|---|---|---|
| Read-only assets | `hdmap` readable only by uid 1002; uid 1001 gets `EACCES` and a `DENY` audit record; `workspace_mb` on an asset stops start-up | `tests/x1_assets_run1.log` |
| Signed images | tampered image, wrong key, missing `.sig` (when required): `EBADMSG`, vault untouched; a bad manifest image or a missing key stops start-up; verification about 700 MB/s (16 MiB in 23 ms) | `tests/x5_signature_run1.log` |
| Pressure levels | a subscriber that allocates nothing saw normal -> elevated -> critical -> normal -> elevated -> normal, matching the pool; unknown uid cannot subscribe | `tests/x2_level_run1.log` |
| Typed memory | every observed block below 4 GiB (probe: 0x2000000, 0x8200000; driver: 0x6d200000, 0x74000000), 2 MiB contiguous, also when allocated after the abilities are dropped | `tests/x6_probe_tymem_run3.log`, `tests/x6_tymem_driver_run1.log` |
| PCI BAR | BAR2 of `1af4:1110` carved into 48 blocks before the lock-down; the host saw client data in the device memory and **0 non-zero pages** after every release (blocks are zeroed) | `tests/x8_probe_pcibar_run2.log`, `tests/x8_pcibar_run3.log` |
| CPU budget | one CPU, 8r task needing 5 ms every 50 ms: alone 35.6 / 40.6 % missed (VM steal time); next to a 10r busy LLM **100 %** missed (6.2 s worst); with a 30 %/100 ms sporadic budget set by the driver 19.8 / 22.8 %, LLM keeps about 76 % of its throughput | `tests/x9_cpubudget_run4_*.log` |
| JSON state | `aimemctl watch 400 5`: five lines, all valid JSON | `tests/x7_watch_run1.jsonl` |

---

## Quick start

Requirements: QNX SDP 8.0 on a Linux/WSL host, a QNX 8.0 x86_64 target (QEMU is fine), users 1001 and 1002 on the target.

```sh
source ~/qnx800/qnxsdp-env.sh
make all probes                      # -Wall -Wextra -Werror, zero warnings
scp build/x86_64/{devm-aimem,aimemctl,aimem_demo,ctl_loop} conf/aimem.conf root@target:/data/

# on the target
./devm-aimem -c /data/aimem.conf &
./aimemctl status
on -u 1001:1001 -p 10r ./aimem_demo llm 8 64 8 10 &      # background LLM, grows to 64 MiB
on -u 1002:1002 -p 60f ./aimem_demo safety 48            # safety burst: the LLM is asked to shrink
slog2info | grep devm_aimem                              # PRESSURE / HOLD / YIELD / GRANT / LEVEL
```

Full acceptance run: copy the binaries from `make all probes`, `scripts/verify_evidence.sh` and `conf/*`,
then run `sh /data/verify_evidence.sh 1` (`CONF=/data/aimem_pcibar.conf` for another backend).
The PCI BAR backend needs the guest started with `scripts/run_qemu_ivshmem.sh`.

### Policy (`conf/aimem.conf`, abridged)

```ini
[pool]
total_mb=96
vault_mb=64
block_kb=2048
# typed_mem=/below4G                 arena blocks from typed memory
# pci_device=1af4:1110  pci_bar=2    arena blocks from a PCI BAR

[tier safety]
uids=1002
min_priority=50      # uid in the list AND kernel-reported priority >= 50
reserved_mb=32       # never usable by background

[tier background]
uids=1001,1002
grace_ms=50          # how long a holder may take to shrink
# cpu_budget_pct=30  cpu_period_ms=100  cpu_low_priority=5

[pressure]
elevated_pct=25
critical_pct=10

# [trust]
# pubkey=/data/keys/aimem_pub.pem
# require=yes

[loader]
uids=0               # who may register models / revoke by pid

[model yolo]         # loaded before /dev/aimem appears
file=/data/model_a.bin
tier=safety
workspace_mb=16      # pre-built at start-up

[asset hdmap]
file=/data/hdmap.bin
readers=1002
```

### Using the library

```c
#include <aimem.h>

aimem_t *s = aimem_open();
size_t len;
const void *weights = aimem_map_weights(s, "llm", &len, NULL);         /* read-only, zero-copy */
aimem_arena_t *kv = aimem_arena_create(s, 0, 8 << 20, 64 << 20);        /* base never moves */

static void on_pressure(aimem_arena_t *a, size_t keep, uint32_t deadline_ms, void *u) {
    truncate_context_to(u, keep);   /* stop using bytes beyond `keep`; the library releases them */
}
for (;;) {
    generate_token(weights, aimem_arena_base(kv));
    if (need_more) aimem_arena_grow(kv, 2 << 20);
    aimem_poll_pressure(s, 0, on_pressure, ctx);
}
```

`aimem_subscribe_level()` delivers pressure levels to the same loop. If the driver restarts, `aimem_ping()` returns
`EBADF`. Call `aimem_reconnect()` then: old mappings stay usable, and old arenas are marked orphaned until the
application frees them ([`docs/FAILURE_MODEL.md`](docs/FAILURE_MODEL.md)).

---

## QNX-specific technology map

| Mechanism | Where (`src/devm_aimem.c` unless stated) |
|---|---|
| Resource manager, extended OCB, `io_devctl` / `io_read` / `io_close_ocb` | `resmgr_attach` l. 1535, `io_close_ocb` l. 1324 |
| Client identity from the kernel | `ConnectClientInfo` l. 1358, `ctp->info.priority`, `resolve_tier` l. 404 |
| Anonymous, revocable, sealed shared memory | `block_create` l. 412, vault `SHMCTL_ANON\|SHMCTL_SEAL` l. 1418 |
| Read-only weights without handles | `io_mmap` l. 1024: enhanced `_IO_MMAP` reply, `_IO_MMAP_REPLY_FLAGS_SERVER_SHMEM_OBJECT` l. 1056; client `mmap()` (`src/libaimem.c` l. 136) |
| Per-block handles; revocation | `shm_create_handle` l. 592; `shm_revoke` in `arena_trim` l. 473 (also returns unused handle slots) |
| Registered events and pulses | client `MsgRegisterEvent` (`src/libaimem.c` l. 70), `MsgVerifyEvent` l. 1200, `MsgDeliverEvent` l. 508, levels `update_level` l. 723 |
| Deferred reply | `_RESMGR_NOREPLY` l. 842, later `MsgReply` l. 659 |
| Contiguous mapping of independent objects | `mmap_handle_pid(..., MAP_SHARED\|MAP_HANDLE\|MAP_FIXED, ...)` (`src/libaimem.c` l. 151) |
| Typed memory | `posix_typed_mem_open` l. 1494 with `SHMCTL_TYMEM` in `block_create` |
| PCI BAR as memory | `pcibar_init` l. 1369: `libpci`, `SHMCTL_PHYS\|SHMCTL_REVOCABLE\|SHMCTL_SEAL` l. 1393, I/O level dropped l. 1408 |
| Sporadic-server CPU budget for another process | `apply_cpu_budget` l. 765, `SchedSet(..., SCHED_SPORADIC, ...)` l. 779 |
| Ability lock-down and self-test | `drop_abilities` l. 1423, `selftest_abilities` l. 1443 |
| Audit | `slog2_register` l. 1468 |
| Restart recovery: journal object `/dev/shmem/aimem_journal` (`shm_open`, mode `0600`, opened before abilities are dropped) | `journal_open`; format and decode in `src/journal.c` (FNV-1a checksum, two copies); decisions in `src/recovery.c` |
| 恢复：本实例自己创建的对象集合（`fstat` 取 `dev,ino`，排除 ino 复用） | `own_add` l. 473，`own_remove` l. 591；判定 `src/recovery.c` `recovery_holds` l. 58 |
| 恢复：从内核读进程启动时间和映射表 | `facts_collect` l. 1074：`devctl(DCMD_PROC_INFO)` l. 1090，`DCMD_PROC_MAPINFO` l. 1099（`/proc/<pid>/as`） |
| 恢复：先核对身份再 `SIGKILL`，轮询 `/proc` 至进程消失 | `recovery_kill` l. 1243，`kill(pid, SIGKILL)` l. 1262；循环 `recovery_pass` l. 1323；决定表 `recovery_decide`（`src/recovery.c` l. 32） |
| 恢复审计与管理操作（仅 loader uid） | `RECOVERY:` slog2 记录 l. 1194；`handle_recovery` l. 1600，`DCMD_AIMEM_RECOVERY`（`include/aimem_proto.h` l. 196）；`aimemctl recovery` |
| High-resolution periodic timer | `timer_settime(..., TIMER_PRECISE)` in `demo/ctl_loop.c` |

Line numbers refer to the commit of this README. 其中"重启恢复"相关的 5 行按加入日志与恢复之后的 `src/devm_aimem.c` 核对过；
更早的行号是加入日志与恢复之前记下的，该文件之后已大幅改动，这些旧行号没有重新核对，可能已偏移，请按函数名查找。

---

## Limits

* **No real inference.** Workloads map real files and grow memory like a KV cache, but no neural network runs.
  The library interface is designed to back a framework's weight buffer and allocator. That integration is not done.
* **CPU-side mappings only.** `devm-aimem` does not make inference faster. With the PCI BAR backend it governs and revokes
  CPU mappings of device memory. A real device's DMA engine is not stopped by a revocation; that needs an IOMMU, and
  QEMU's `ivshmem` has neither DMA nor an IOMMU.
* **Measured in a VM only.** All timings come from QEMU/KVM on WSL2. The host takes CPU away from the guest (steal time),
  and the control loop misses periods even when idle. T11 is therefore reported, not judged.
* **Bursts beyond the reservation still allocate on demand** with the RAM and typed-memory backends. `grace_ms` bounds
  the wait for other holders, not the time to create new blocks.
* **驱动停机期间不受管控；重启后旧内存仍不能被"收回"，只能等持有者释放或结束持有者。**
  QNX 8.0 上只有共享内存对象的创建者能 `shm_revoke()`，创建者退出后任何进程调用都返回 `EPERM`
  (`tests/x4_probe_keeper_run1.log`)。重启后的驱动从 `/dev/shmem/aimem_journal` 日志读出旧持有者，并按层级处理（T22 实测）：
  后台层持有者在 `[recovery] grace_ms`（默认 2000 ms）之后仍映射着旧对象，就被 `SIGKILL`；安全层持有者永远不被结束，
  它的旧占用一直计入账目（T22 中 16 MiB），直到它自己退出，驱动约每 1 s 复查一次；已退出的持有者条目被清除，不发任何信号。
  这不是 `shm_revoke`：被结束的后台进程会丢掉它的全部工作状态；安全层持有者占着的旧内存在它退出前不能给别人用。
  创建每个对象的"保管进程"可以补上这个缺口，见 [`docs/FAILURE_MODEL.md`](docs/FAILURE_MODEL.md)，未实现。
* **日志损坏时的账目只能保守处理（T23 实测）。** 同一条目两份副本都坏：条目无法归属到进程，其字节计入 `unattributed`，
  不结束任何进程，占用一直保留，直到 root 执行 `aimemctl recovery clear-unattributed`。两份头部都坏：旧占用按 0 计，`journal_lost` 加 1，
  压力级别固定为 `critical`，直到 root 执行 `aimemctl recovery ack`。这两种情况下旧持有者实际占着的内存，驱动并不知道。
* **恢复只覆盖日志里有记录的占用。** 已补测的项目（实测结果见上方 T24、T25、T26 与 `docs/FAILURE_MODEL.md`）：
  * 日志槽位占满：权重槽位（64）与 arena 槽位（128）都实测返回 `EAGAIN` 并写审计（T24、T25）。
    arena 槽位要靠"旧代条目累计"才能占满（同一代最多 64 个 arena）。
  * `drop_abilities` 之后读取其他进程的 `/proc/<pid>/as`：可用（驱动在放弃能力之后才处理连接，每个连接建立时都读；
    第 51-56 轮所有客户端都连上了，证据里没有 `OPEN: cannot read start time` 审计；
    T22 重启后每秒一次的复查给出 `identity=match`、`maps=hold`，持有者退出后得到 `identity=absent`）。
  * **整机（客户机）内重启后的日志：已实测。** 之前"重启后 ssh 一直超时"的原因是命令用错：`shutdown -b` 在 QNX 里是关机不重启，
    客户机没有复位（QEMU 重置计数不变），不是 sshd、网络或端口转发的问题。不带 `-b` 的 `shutdown` 重启后，网络与 sshd 由启动脚本自动拉起
    （静态地址，不依赖首次启动脚本），ssh 在几秒内恢复。重启后 `/dev/shmem/aimem_journal` 不存在，旧持有者进程不在，驱动 `journal: created new`，
    账目为 0，`/data` 文件保留（`T26c_run61/62/63.log`，三个后端结果一致）。日志随重启消失是预期，旧持有者也同时消失，所以不会留下无记录的占用。
    `scripts/qnx_vm_reboot.sh` 封装了正确的重启与等待。
  * 加入日志与恢复后的 30 分钟浸泡：已跑一次，12/12 空闲检查通过（见 Results 一节）；浸泡里没有走旧持有者恢复路径。
  * **映射表读失败时的行为：已在目标机上实测（T27，第 68 轮）。** 用 `-DAIMEM_FAULT_INJECT` 单独构建的 `devm-aimem-fi`（`make devm-aimem-fi`），
    环境变量 `AIMEM_TEST_MAPFAIL=<pid>` 让 `facts_collect` 对该 pid 的 `DCMD_PROC_MAPINFO` 读取返回失败。后台层持有者：宽限期后被 `SIGKILL`，
    审计 `decision=KILL ... maps=error note=sigkill-confirmed-gone`；安全层持有者：`decision=KEEP ... maps=error`，进程一直存活，每次复查都写
    `map table read failed, treated as holding`；对照（默认构建带同样环境变量）变量被忽略，审计 `maps=holds`。注入代码只在 `#ifdef AIMEM_FAULT_INJECT` 内，
    默认构建的 `devm-aimem` 与注入前逐字节相同（sha256 `968a5da2…`），字符串表里没有注入标记，默认构建全量回归第 69 轮 23/23。
    这验证的是"读失败发生时驱动的反应"；真实内核在什么情况下会让这个读取失败，仍然没有构造出来。
  * **PCI BAR 后端：驱动 `kill -9` 重启后，新分配会拿到旧持有者仍映射的块（缺陷，T28 第 64、65 轮实测；已修复，第 75、88 轮回归通过，见 `docs/FIX_3_7_REPORT.md`）。**
    修复后仍有的局限：日志整体丢失、条目两份副本都损坏、或日志是旧版格式（`JNL_VERSION`=1，按大小判定后整体重建）时，旧持有者占的块不可知，按空闲处理。
    以下为修复前的描述：
    账目有余量（重启后 `free=104 MiB`），旧安全层持有者 S1 仍存活并映射着 BAR 的 4 个块；新驱动给新客户端 N1 分配的 4 个块，物理地址与 S1 的完全相同
    （`0xf1000000/f1200000/f1400000/f1600000`），`dev:ino` 不同（新驱动重新建了对象）。S1 每秒校验自己写入的数据：重启时变为全零（`pcibar_init` 对全部 BAR 块清零），
    N1 写入后 S1 读到的是 N1 的数据（tag=4e）。原因在 `src/devm_aimem.c`：`block_create` 按序号取第一个 `dev_used` 为假的块（l.617–618），
    `pcibar_init` 每次启动把全部块 `dev_used` 置假并 `memset` 清零（l.2135、l.2139），重启后的恢复只按字节记账（`legacy_*`），不知道旧持有者占的是哪几个块。
    只有 PCI BAR 后端受影响（系统内存、类型化内存后端的块是新建的匿名对象，不存在同一物理块被两个对象指向的问题）。建议修法见 `docs/FAILURE_MODEL.md` 3.7。
  * **加固构建（`make hardened`，第 66 轮）：** `-fstack-protector-strong -D_FORTIFY_SOURCE=2 -Wformat=2 -Wformat-security -Warray-bounds`，qcc 全部接受，零警告，退出码 0。
    加固版驱动跑全量 T00–T23 **23/23**，T24、T25、T26c 与默认构建结果一致。需要如实说明：默认构建本来就引用 `__stack_chk_fail/__stack_chk_guard`
    （两个版本的相关引用都是 59 处），所以栈保护不是这次新增的；`_FORTIFY_SOURCE=2` 的可见变化是多出 `__printf_chk`、`__fprintf_chk`、`__snprintf_chk` 三个符号
    （`docs/evidence/build_compare_run64.log`）。
  * **sanitizer（`make sanitize-probe`，`docs/evidence/build_sanitize_run69.log`）：** `-fsanitize=address/undefined` 编译通过；不加运行库时链接失败（`undefined reference to __asan_*/__ubsan_*`），
    显式加 `-lasan`/`-lubsan` 才能链接成功。目标机上：UBSan 小程序运行正常并报告了越界写；ASan 小程序启动即退出，提示 `This sanitizer needs at least 3G of RAM`，
    本虚拟机只有 2047 MB，所以 ASan 在这台虚拟机上跑不起来。
  * **驱动本体 sanitizer（第 85–88 轮，`docs/evidence/san_driver_run85.log`）：** 虚拟机改用 4096 MiB 后，ASan 版驱动（`make devm-aimem-san`，需 `on -ad` 关闭 ASLR）
    初始化正常，但第一次处理客户端消息时 ASan 运行库在 `__asan::GetCurrentThread()` 处 SIGSEGV（core + addr2line 定位）；不含驱动代码的最小资源管理器同样复现，
    只加 UBSan 时正常，所以这是 SDK 的 ASan 运行库与资源管理器的不兼容，不是驱动缺陷。UBSan 版（`make devm-aimem-ubsan`）跑 T00–T23（PCI BAR、系统内存各 23/23）与 T28（PASS），没有任何 UBSan 报告。
  **仍然没有测：** 真实内核条件下的映射表读失败；PCI BAR 后端下 arena 日志槽位占满（BAR 池只有 64 块，先被池容量限制，达不到 128 个槽位）；
  驱动本体在 ASan 下的运行（被运行库缺陷阻塞，见上）；驱动内部故意触发 UBSan 的阴性对照；由真正的旧版驱动写出的带条目旧日志的升级路径；
  `ctypes` 库外缓冲区的 sanitizer 覆盖。
* **CPU budget applies to the calling thread only**, not to every thread of a background process.
* The vault is allocated in full at start-up and is append-only. One dispatch thread and one background thread are serialised by one mutex.

---

## Repository layout

```
src/devm_aimem.c        the resource manager
src/libaimem.c          client library        include/aimem.h  public API
include/aimem_proto.h   devctl ABI (fixed-width types, _Static_assert sizes)
src/journal.c/.h        重启恢复：持有日志的编码与解码（可在主机上编译测试）
src/recovery.c/.h       重启恢复：身份核对、持有判断、决定表、准入账目（同上）
src/aimemctl.c          admin tool            src/aimem_demo.c test and demo client
demo/ctl_loop.c         1 kHz control loop    demo/cpu_contend.c  CPU-budget demo
conf/                   example policies (RAM, typed memory, PCI BAR, signatures, CPU budget) and bad ones
scripts/verify_evidence.sh   acceptance suite (runs on the target)
scripts/run_qemu_ivshmem.sh  QEMU guest with an ivshmem-plain PCI device
tests/                  probes, control workloads and the logs of every experiment behind this README
docs/PRIOR_ART.md       native QNX limits, measured
docs/FAILURE_MODEL.md   what happens when things die
docs/evidence/          acceptance logs；第 51-53 轮（系统内存，含 T22/T23）在本目录，
                        第 54 轮（类型化内存）、第 55 轮（PCI BAR）在 backends_restart/
tests/journal_poke.c    测试工具：驱动停机时破坏日志（副本 A、同一条目两份、两份头部）
tests/pbt/              日志与恢复逻辑的属性测试（Hypothesis），`make host-logic` 后用 `tests/pbt/.venv/bin/python -m pytest -q` 运行
tests/t24_slots.sh, t25_arena_slots.sh   日志槽位占满（目标机上运行）
tests/t27_mapfail.sh                    映射表读失败的故障注入（目标机上运行，需 `make devm-aimem-fi` 的 `devm-aimem-fi`）
tests/t28_pcibar_realloc.sh, t28_holder.c, t28_jdump.c   PCI BAR 重启后块重叠检查（持有者与日志只读转储）
scripts/deploy_extra.sh                 部署加固版、注入版与 T27/T28 构件并核对 cksum
tests/t26_reboot.sh, t26b.sh            虚拟机重启后的日志（在 WSL 上运行，经 ssh 操作虚拟机）
tests/t26c_reboot.sh, t26d_pcibar_reboot.sh   客户机内重启与 kill -9；PCI BAR 整机重启与 ivshmem 内容（WSL 上运行）
tests/t29_old_journal.sh                旧版（JNL_VERSION=1）日志文件的兼容行为（目标机上运行）
tests/run_ubsan_target.sh               临时换入 UBSan 版驱动跑关键测试并换回（目标机上运行）
scripts/qnx_vm_start.sh                 启动虚拟机；QNX_VM_MEM 覆盖内存（默认 2048）
docs/FIX_3_7_REPORT.md                  PCI BAR 块重叠缺陷的修复与验证记录
tests/soak_30min_journal/               加入日志与恢复后的 30 分钟浸泡输出
```

QNX SDP headers, libraries and licence files are not part of this repository, and neither is the signing key.
