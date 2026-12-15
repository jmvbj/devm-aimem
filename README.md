
<div align="center">

# devm-aimem — memory governance for on-device AI on QNX 8.0

**Tiered memory budgets, revocable KV-cache blocks, and a sealed read-only weight vault for on-device AI on QNX 8.0.**

[![Platform](https://img.shields.io/badge/platform-QNX%208.0-00A6D6)](https://blackberry.qnx.com/)
[![Language](https://img.shields.io/badge/language-C%20%28gnu11%29-555555)](src/)
[![Build](https://img.shields.io/badge/build-zero--warning-success)](Makefile)
[![Acceptance](https://img.shields.io/badge/acceptance-23%2F23%20%C3%97%203%20backends-success)](docs/evidence/RESULTS.md)
[![Property tests](https://img.shields.io/badge/property%20tests-38%20passed-success)](tests/pbt/)
[![License](https://img.shields.io/badge/license-Apache--2.0-blue)](LICENSE)

QNX Everywhere Hackathon 2026 · Category: **Low-level Software**

</div>

---

## Table of contents

- [The problem](#the-problem)
- [What it does](#what-it-does)
- [How we got here, and what we contribute to QNX](#how-we-got-here-and-what-we-contribute-to-qnx)
- [Results](#results)
- [Quick start](#quick-start)
- [QNX-specific technology map](#qnx-specific-technology-map)
- [Limits](#limits)
- [Repository layout](#repository-layout)

Deep dives: [CODELAB.md](CODELAB.md) · [docs/PRIOR_ART.md](docs/PRIOR_ART.md) · [docs/FAILURE_MODEL.md](docs/FAILURE_MODEL.md) · [docs/evidence/RESULTS.md](docs/evidence/RESULTS.md)

---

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
  The driver records every holding (arena blocks, authorized weight mappings) in a two-copy, checksummed journal.
  After a `kill -9` restart it reads the journal back: old holders' usage is first charged to the accounts, a
  background-tier holder still holding after the grace period is terminated, and a safety-tier holder is never
  terminated (T22, T23).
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
| T22 | driver `kill -9` then restart, 4 old holders: a stubborn background holder (A, 16 MiB) is `SIGKILL`ed after the grace period (2 s), `legacy_bg` 25165824 -> 0; a stubborn safety holder (B, 16 MiB) is not terminated, `legacy_safety`=16777216, back to 0 after it exits; a cooperating `d8_client` (C) is left alone, reconnects and builds a new arena; a background holder (E) that exited while the driver was down checks out as `absent`, is cleared, and is never signalled. 5 safety-tier recheck records, adjacent interval 1000-1003 ms (range over five runs) | `T22_run*.log`, `T22_slog_run*.log` |
| T23 | restart after a corrupted journal, three independent cases: corrupt only copy A of an entry, accounting unchanged (`legacy_safety`=16777216, `unattributed`=0); corrupt the same entry in both copies, `unattributed`=16777216 = the byte count `journal_poke` reported, back to 0 after root runs `clear-unattributed`; corrupt both headers, `journal_lost` +1, level `critical` with `(unacked)`, back to `normal` after root runs `ack`. uid 1001 running `ack` or `clear-unattributed` gets `EACCES`, state unchanged | `T23_run*.log` |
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
| Recovery: set of objects this instance created (`fstat` for `dev,ino`, to exclude ino reuse) | `own_add` l. 473, `own_remove` l. 591; test in `src/recovery.c` `recovery_holds` l. 58 |
| Recovery: read a process's start time and mapping table from the kernel | `facts_collect` l. 1074: `devctl(DCMD_PROC_INFO)` l. 1090, `DCMD_PROC_MAPINFO` l. 1099 (`/proc/<pid>/as`) |
| Recovery: verify identity before `SIGKILL`, poll `/proc` until the process is gone | `recovery_kill` l. 1243, `kill(pid, SIGKILL)` l. 1262; loop `recovery_pass` l. 1323; decision table `recovery_decide` (`src/recovery.c` l. 32) |
| Recovery audit and admin operations (loader uid only) | `RECOVERY:` slog2 records l. 1194; `handle_recovery` l. 1600, `DCMD_AIMEM_RECOVERY` (`include/aimem_proto.h` l. 196); `aimemctl recovery` |
| High-resolution periodic timer | `timer_settime(..., TIMER_PRECISE)` in `demo/ctl_loop.c` |

Line numbers refer to the commit of this README. The 5 restart-recovery rows were checked against `src/devm_aimem.c`
after the journal and recovery were added; the earlier line numbers were recorded before that work, the file has
changed substantially since, and those older numbers were not re-checked and may have shifted — search by function name.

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
* **Nothing is governed while the driver is down; after a restart, old memory still cannot be "reclaimed" by revocation — it is freed only when the holder releases it or the holder is terminated.**
  On QNX 8.0 only the creator of a shared-memory object can `shm_revoke()`; after the creator exits, any process that
  calls it gets `EPERM` (`tests/x4_probe_keeper_run1.log`). On restart the driver reads the old holders from the
  `/dev/shmem/aimem_journal` journal and handles them by tier (measured, T22): a background-tier holder still mapping an
  old object after `[recovery] grace_ms` (default 2000 ms) is `SIGKILL`ed; a safety-tier holder is never terminated, its
  old usage stays in the accounts (16 MiB in T22) until it exits, with the driver rechecking about once a second; an
  entry for a holder that already exited is cleared with no signal sent. This is not `shm_revoke`: a terminated
  background process loses all its working state, and the old memory a safety holder keeps cannot be reused until it
  exits. A "custodian process" that creates every object would close this gap — see
  [`docs/FAILURE_MODEL.md`](docs/FAILURE_MODEL.md) — not implemented.
* **Accounting is conservative when the journal is corrupt (measured, T23).** Both copies of one entry corrupt: the
  entry cannot be attributed to a process, its bytes go into `unattributed`, no process is terminated, and the usage is
  held until root runs `aimemctl recovery clear-unattributed`. Both headers corrupt: old usage counts as 0,
  `journal_lost` is incremented, and the pressure level is pinned to `critical` until root runs `aimemctl recovery ack`.
  In both cases the driver does not know how much memory the old holders actually hold.
* **Recovery only covers usage the journal recorded.** Items that were separately tested (results in T24, T25, T26 above
  and in `docs/FAILURE_MODEL.md`):
  * Journal-slot exhaustion: both weight slots (64) and arena slots (128) were measured to return `EAGAIN` and write an
    audit record (T24, T25). Arena slots can only be filled by accumulating entries across generations (at most 64
    arenas per generation).
  * Reading another process's `/proc/<pid>/as` after `drop_abilities`: works (the driver serves connections only after
    dropping abilities, and reads at every connection open; in runs 51-56 every client connected, with no
    `OPEN: cannot read start time` audit; after a T22 restart the per-second recheck reports `identity=match`,
    `maps=hold`, and `identity=absent` once a holder exits).
  * **Journal across a whole-guest reboot: measured.** The earlier "ssh times out after reboot" was a wrong command:
    `shutdown -b` on QNX means shut down without rebooting, so the guest never reset (the QEMU reset count did not
    change); it was not an sshd, network, or port-forwarding problem. With a plain `shutdown` (no `-b`), the network and
    sshd come back up via the boot script (static address, not relying on a first-boot script) and ssh recovers within
    seconds. After the reboot `/dev/shmem/aimem_journal` is gone, the old holder processes are gone, the driver reports
    `journal: created new`, accounts are 0, and the `/data` files remain (`T26c_run61/62/63.log`, same on all three
    backends). The journal disappearing on reboot is expected — the old holders disappear at the same time, so no
    unrecorded usage is left behind. `scripts/qnx_vm_reboot.sh` wraps the correct reboot and wait.
  * 30-minute soak after adding journal and recovery: run once, 12/12 idle checks passed (see Results); the soak did not
    exercise the old-holder recovery path.
  * **Behavior on mapping-table read failure: measured on target (T27, run 68).** A separately built `devm-aimem-fi`
    (`-DAIMEM_FAULT_INJECT`, `make devm-aimem-fi`) with `AIMEM_TEST_MAPFAIL=<pid>` makes `facts_collect` fail the
    `DCMD_PROC_MAPINFO` read for that pid. Background-tier holder: `SIGKILL`ed after the grace period, audit
    `decision=KILL ... maps=error note=sigkill-confirmed-gone`; safety-tier holder: `decision=KEEP ... maps=error`, the
    process stays alive, and every recheck writes `map table read failed, treated as holding`; the control (default
    build with the same variable) ignores it and audits `maps=holds`. The injection code is only inside
    `#ifdef AIMEM_FAULT_INJECT`; the default `devm-aimem` is byte-identical to the pre-injection build (sha256
    `968a5da2…`), has no injection marker in its string table, and the default build passed the full regression (run 69,
    23/23). This verifies the driver's reaction when the read fails; what makes a real kernel fail that read has not been
    constructed.
  * **PCI BAR backend: after a driver `kill -9` restart, a new allocation could get a block an old holder still maps (a
    defect — measured T28 runs 64/65; fixed, regression passed runs 75/88, see `docs/FIX_3_7_REPORT.md`).** Remaining
    limit after the fix: when the journal is lost entirely, both copies of an entry are corrupt, or the journal is an old
    format (`JNL_VERSION`=1, rebuilt wholesale after the size check), the blocks an old holder occupies are unknown and
    treated as free. The pre-fix behavior, for the record: with headroom in the accounts (`free=104 MiB` after restart),
    an old safety holder S1 was still alive and mapping 4 BAR blocks; the 4 blocks the new driver gave to a new client N1
    had the exact same physical addresses as S1's (`0xf1000000/f1200000/f1400000/f1600000`), with different `dev:ino`
    (the new driver rebuilt the objects). S1 checks its own data every second: it went all-zero at restart (`pcibar_init`
    zeroes every BAR block), and after N1 wrote, S1 read N1's data (tag=4e). The cause in `src/devm_aimem.c`:
    `block_create` takes the first block whose `dev_used` is false by index (l.617-618), `pcibar_init` sets every block's
    `dev_used` false and `memset`s it to zero at each start (l.2135, l.2139), and restart recovery only accounts by bytes
    (`legacy_*`), not knowing which blocks an old holder occupies. Only the PCI BAR backend is affected (RAM and
    typed-memory blocks are freshly created anonymous objects, so no single physical block is pointed to by two objects).
    Suggested fix in `docs/FAILURE_MODEL.md` 3.7.
  * **Hardened build (`make hardened`, run 66):** `-fstack-protector-strong -D_FORTIFY_SOURCE=2 -Wformat=2
    -Wformat-security -Warray-bounds`, all accepted by qcc, zero warnings, exit code 0. The hardened driver passed the
    full T00-T23 **23/23**, with T24, T25, T26c matching the default build. To be exact: the default build already
    references `__stack_chk_fail/__stack_chk_guard` (59 references in both builds), so stack protection is not new here;
    the visible change from `_FORTIFY_SOURCE=2` is three extra symbols `__printf_chk`, `__fprintf_chk`, `__snprintf_chk`
    (`docs/evidence/build_compare_run64.log`).
  * **sanitizer (`make sanitize-probe`, `docs/evidence/build_sanitize_run69.log`):** `-fsanitize=address/undefined`
    compiles; without the runtime it fails to link (`undefined reference to __asan_*/__ubsan_*`), and only links with an
    explicit `-lasan`/`-lubsan`. On target: the UBSan probe ran and reported an out-of-bounds write; the ASan probe exits
    immediately with `This sanitizer needs at least 3G of RAM`, and this guest has only 2047 MB, so ASan cannot run here.
  * **Sanitizing the driver itself (runs 85-88, `docs/evidence/san_driver_run85.log`):** with the guest raised to 4096
    MiB, the ASan driver (`make devm-aimem-san`, needs `on -ad` to disable ASLR) initializes, but on the first client
    message the ASan runtime SIGSEGVs inside `__asan::GetCurrentThread()` (located by core + addr2line); a minimal
    resource manager with none of our code reproduces it, and UBSan-only is fine, so this is an incompatibility between
    the SDK's ASan runtime and resource managers, not a driver defect. The UBSan driver (`make devm-aimem-ubsan`) passed
    T00-T23 (PCI BAR and RAM, 23/23 each) and T28 (PASS) with no UBSan reports.
  **Still not tested:** mapping-table read failure under a real kernel; arena journal-slot exhaustion on the PCI BAR
  backend (the BAR pool is only 64 blocks, so pool capacity is the limit first and 128 slots are never reached); running
  the driver itself under ASan (blocked by the runtime defect above); a deliberate negative control that trips UBSan
  inside the driver; the upgrade path for an old journal with entries written by a genuine older driver; sanitizer
  coverage of the `ctypes` out-of-library buffers.
* **CPU budget applies to the calling thread only**, not to every thread of a background process.
* The vault is allocated in full at start-up and is append-only. One dispatch thread and one background thread are serialised by one mutex.

---

## Repository layout

```
src/devm_aimem.c        the resource manager
src/libaimem.c          client library        include/aimem.h  public API
include/aimem_proto.h   devctl ABI (fixed-width types, _Static_assert sizes)
src/journal.c/.h        Restart recovery: encode/decode of the holdings journal (compiles and tests on the host)
src/recovery.c/.h       Restart recovery: identity check, holding test, decision table, admission accounting (same)
src/aimemctl.c          admin tool            src/aimem_demo.c test and demo client
demo/ctl_loop.c         1 kHz control loop    demo/cpu_contend.c  CPU-budget demo
conf/                   example policies (RAM, typed memory, PCI BAR, signatures, CPU budget) and bad ones
scripts/verify_evidence.sh   acceptance suite (runs on the target)
scripts/run_qemu_ivshmem.sh  QEMU guest with an ivshmem-plain PCI device
tests/                  probes, control workloads and the logs of every experiment behind this README
docs/PRIOR_ART.md       native QNX limits, measured
docs/FAILURE_MODEL.md   what happens when things die
docs/evidence/          acceptance logs; runs 51-53 (system RAM, incl. T22/T23) are here,
                        run 54 (typed memory) and run 55 (PCI BAR) are in backends_restart/
tests/journal_poke.c    test tool: corrupt the journal while the driver is down (copy A, both copies of one entry, both headers)
tests/pbt/              property tests for the journal and recovery logic (Hypothesis); after `make host-logic`, run with `tests/pbt/.venv/bin/python -m pytest -q`
tests/t24_slots.sh, t25_arena_slots.sh   journal-slot exhaustion (run on target)
tests/t27_mapfail.sh                    mapping-table read-failure injection (run on target, needs `devm-aimem-fi` from `make devm-aimem-fi`)
tests/t28_pcibar_realloc.sh, t28_holder.c, t28_jdump.c   PCI BAR post-restart block-overlap check (holder and read-only journal dump)
scripts/deploy_extra.sh                 deploy the hardened/injection builds and the T27/T28 artifacts, verifying cksum
tests/t26_reboot.sh, t26b.sh            journal across a VM reboot (run on WSL, driving the VM over ssh)
tests/t26c_reboot.sh, t26d_pcibar_reboot.sh   in-guest reboot and kill -9; PCI BAR whole-machine reboot and ivshmem contents (run on WSL)
tests/t29_old_journal.sh                compatibility behavior for an old-format (JNL_VERSION=1) journal file (run on target)
tests/run_ubsan_target.sh               temporarily swap in the UBSan driver, run key tests, swap back (run on target)
scripts/qnx_vm_start.sh                 start the VM; QNX_VM_MEM overrides memory (default 2048)
docs/FIX_3_7_REPORT.md                  fix and verification record for the PCI BAR block-overlap defect
tests/soak_30min_journal/               30-minute soak output after adding journal and recovery
```

QNX SDP headers, libraries and licence files are not part of this repository, and neither is the signing key.
