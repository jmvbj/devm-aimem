# Acceptance results

Three consecutive runs of `scripts/verify_evidence.sh` on the same QNX 8.0 guest (default backend: system RAM),
on ABI 0x00030000 (weights mapped through the driver's `_IO_MMAP` handler, no handles; arena blocks keep handles).
Per-run tables: `RESULTS_run43.md` to `RESULTS_run45.md`; every row names its raw log in this folder.

- run 43: 21 judged tests passed, 0 failed; T11 measured; T20 worst 0.6 ms
- run 44: 21 judged tests passed, 0 failed; T11 measured; T20 worst 0.4 ms
- run 45: 21 judged tests passed, 0 failed; T11 measured; T20 worst 0.6 ms

The previous final regression (ABI 0x00020000, weights through single-use handles, 20 judged tests, 3 x 20/20)
is kept unchanged in `archive_abi2_handles/`.

Other arena backends, same code, same suite (raw logs and tables in `backends_abi3/`):
- run 46, `CONF=/data/aimem_tymem.conf` (typed memory `/below4G`): 21 passed, 0 failed; T20 worst 0.3 ms
- run 47, `CONF=/data/aimem_pcibar.conf` (PCI 1af4:1110 BAR2, 48 blocks of 2 MiB): 21 passed, 0 failed; T20 worst 0.3 ms

30-minute soak on the same code (`tests/soak_30min_abi3/`): 1674 random actions, 3 driver starts, 12 of 12 idle checks passed.

## T11: 1 kHz control loop (70f, TIMER_PRECISE), p99 period jitter and misses per 12000 periods

| sample | idle | contention through /dev/aimem | same contention without the driver |
|---|---|---|---|
| acceptance run 43 | 449 us (16) | 594 us (36) | 495 us (23) |
| acceptance run 44 | 522 us (38) | 514 us (43) | 897 us (86) |
| acceptance run 45 | 560 us (36) | 470 us (21) | 651 us (42) |
| t11_control_run2.log round 1 | 320 us (4) | 471 us (22) | 319 us (1) |
| t11_control_run2.log round 2 | 329 us (3) | 354 us (4) | 776 us (71) |
| t11_control_run3.log round 1 | 435 us (11) | 542 us (29) | 333 us (4) |
| t11_control_run3.log round 2 | 346 us (0) | 327 us (3) | 845 us (62) |
| **median p99** | **435 us** | **471 us** | **651 us** |

Reading: in this QEMU/KVM guest on WSL2 the same memory-heavy workload sometimes raises the loop's p99 to 1.5-2.5x,
with or without the driver, and the idle loop itself varies from 320 to 560 us. There is no evidence that
/dev/aimem adds interference beyond the workload itself; this environment cannot support a zero-interference claim.
An earlier version of the suite judged T11 against the idle baseline only; in the final regression that criterion
failed in 2 of 3 runs, which is why the control group was added and T11 is now reported instead of judged.

---


## Appendix: full development verification record

> This appendix is a per-run record kept during development of the restart-recovery feature: T24-T29, the
> sanitizer and hardened builds, the 3.7 defect fix, and the soak tests. The main `README.md` keeps only the
> user-facing conclusions; the complete detail lives here and in the per-run tables `RESULTS_run*.md` in this folder.

The restart-recovery code (T22 and T23 included) was measured end to end:

* System-RAM backend, three consecutive runs: runs 51, 52, 53, each **23 passed / 0 failed**
  ([`RESULTS_run51.md`](RESULTS_run51.md), [`RESULTS_run52.md`](RESULTS_run52.md), [`RESULTS_run53.md`](RESULTS_run53.md)).
* Typed-memory backend (`/below4G`, `conf/aimem_tymem.conf`), one run: run 54, 23 passed / 0 failed.
* PCI BAR backend (QEMU `ivshmem`, `conf/aimem_pcibar.conf`), one run: run 55, 23 passed / 0 failed.
  Evidence for the two backends is in [`backends_restart/`](backends_restart/); the `arena backend:` line in each
  driver log reads `system RAM`, `/below4G`, and `PCI 1af4:1110 BAR2 @0xf0000000` respectively.
* These five runs ran back to back on the same QEMU guest; the binaries and the config files under `/data` were
  checksum-compared (`cksum`) against the WSL build artifacts, one by one.

**A real bug the property tests found, and the fix.** `jnl_refresh_header` in `src/journal.c` summed same-tier entry
byte counts without saturating, so a forged huge value could wrap (same tier `2^63+5` plus `2^63+7` gave 12), the
header `total_bytes` was under-counted, and corrupting one entry then under-counted `unattributed`. It now uses
saturating addition (like `jnl_decode`). Regression test `tests/pbt/test_journal_saturation.py` (a fixed
counterexample plus random huge values, `max_examples=300`) fails on the old code and passes on the new.
After the fix, run 56 (system RAM) was 23 passed / 0 failed ([`RESULTS_run56.md`](RESULTS_run56.md)); `make host-logic`,
`make -B all`, and `make -B probes` (qcc) all exited 0 with zero warnings; and all property tests in `tests/pbt`
(`.venv/bin/python -m pytest -q`) passed — **38 passed** ([`pbt_run.log`](pbt_run.log)). The other two backends were
then re-run in full (T00-T23): typed memory run 62 and PCI BAR run 63, **each 23 passed / 0 failed**
([`RESULTS_run62.md`](RESULTS_run62.md), [`RESULTS_run63.md`](RESULTS_run63.md)).

**Host-side sanitizer.** `journal.c` and `recovery.c` were built separately with
`gcc -fsanitize=address,undefined` (`make host-asan`), loaded via `LD_PRELOAD=libasan`; all 38 property tests passed
with no reports ([`asan_pbt_run.log`](asan_pbt_run.log)), including a deliberate out-of-bounds-read negative control
that confirms ASan is actually watching. Coverage is limited: only the library's own stack, globals, and `malloc`
accesses are checked; the struct buffers that Python `ctypes` allocates outside the library have no redzones, so an
out-of-bounds access into them is not guaranteed to be caught.

**Before the restart-recovery feature** (the code of that time): three consecutive runs passed **21/21 each**, and the
same code passed 21/21 with typed-memory blocks and with PCI BAR blocks ([`backends_abi3/`](backends_abi3/), runs 46 and
47). A 30-minute randomized soak on that earlier code (1674 actions, driver restarted every 10 min, `kill -9` of
clients, block-handle orphans) ended with 12 of 12 idle checks back at the idle state: no background memory, no arena,
no held request, the same 15 driver fds, free memory within 2 MB of the start ([`../../tests/soak_30min_abi3/`](../../tests/soak_30min_abi3/)).

**A 30-minute soak after adding journal and recovery (including the saturation fix).** Same `soak.sh`, output directory
`/data/soak_journal`, 1664 random actions (the driver was restarted after actions 566 and 1119, i.e. at minutes 10 and
20), 12 of 12 idle checks passed (background usage 0, arenas 0, no held request, 15 driver fds, free memory within 2 MB
of the 1784 MB start), 60 monitor samples, driver fd peak 47 during load
([`../../tests/soak_30min_journal/`](../../tests/soak_30min_journal/)). Limitation: in this soak the driver was
restarted with `slay` (SIGTERM) and all clients had stopped first, so all three starts read 0 journal entries and the
soak never exercised the old-holder recovery path; that path is covered separately by T22, T23, and T25. The soak was
run once, on the system-RAM backend.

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
| T20 | 16 MiB from the safety reservation: worst of 5 requests 0.4-0.6 ms per run (earlier runs); 0.3 / 0.9 / 1.3 ms (runs 51-53, RAM), 1.0 ms (run 54, typed memory), 0.6 ms (run 55, PCI BAR); all below the 5 ms limit | `T20_run*.log` |
| T21 | hoarding: 4000 weight lookups never mapped, none refused; one connection remaps 200 times; 4800 unused block handles (driver limit 4096) returned on release; safety still served | `T21_run*.log` |
| T22 | driver `kill -9` then restart, 4 old holders: a stubborn background holder (A, 16 MiB) is `SIGKILL`ed after the grace period (2 s), `legacy_bg` 25165824 -> 0; a stubborn safety holder (B, 16 MiB) is not terminated, `legacy_safety`=16777216, back to 0 after it exits; a cooperating `d8_client` (C) is left alone, reconnects and builds a new arena; a background holder (E) that exited while the driver was down checks out as `absent`, is cleared, and is never signalled. 5 safety-tier recheck records, adjacent interval 1000-1003 ms (range over five runs) | `T22_run*.log`, `T22_slog_run*.log` |
| T23 | restart after a corrupted journal, three independent cases: corrupt only copy A of an entry, accounting unchanged (`legacy_safety`=16777216, `unattributed`=0); corrupt the same entry in both copies, `unattributed`=16777216 = the byte count `journal_poke` reported, back to 0 after root runs `clear-unattributed`; corrupt both headers, `journal_lost` +1, level `critical` with `(unacked)`, back to `normal` after root runs `ack`. uid 1001 running `ack` or `clear-unattributed` gets `EACCES`, state unchanged | `T23_run*.log` |
| T24 | weight journal slots (64) filled: 66 processes map weights at once, **64 succeed, 2 get `EAGAIN`**, the driver writes one `JOURNAL: no free weights slot` audit each; after a holder exits a new process maps successfully (slot returned). The same script's arena stage opens 130 arenas at once, only 64 succeed, the rest `ENOSPC`, no JOURNAL audit: the limit is the driver's arena table (`AIMEM_MAX_ARENAS`=64), not the journal, so the 128 arena journal slots cannot be filled within one generation | `T24_run57.log`, `T24_driver_*_run57.log`, `T24_summary_run57.out`, script `tests/t24_slots.sh` |
| T25 | arena journal slots filled: old-generation entries also occupy slots, and safety holders are not terminated, so three driver generations accumulate. Generation 1: 64 safety holders, `kill -9` the driver; generation 2: reads back 64 entries (`legacy_safety`=128 MiB), builds 64 more, `kill -9` again; generation 3: reads back **128 entries** (`legacy_safety`=256 MiB, `holders`=128). Now a new arena in either tier gets **`EAGAIN`**, each with one `JOURNAL: no free arena slot` audit; weight mapping is unaffected (weight slots are separate). After terminating one old holder, `cleared`=1 and a new arena succeeds | `T25_run58.log`, `T25_driver_G*_run58.log`, `T25_summary_run58.out`, script `tests/t25_arena_slots.sh` |
| T24/T25 other backends | Typed memory (run 62): same as system RAM — weight slots 64 succeed / 2 `EAGAIN` / 2 audits; same-generation arenas 64 succeed, rest `ENOSPC`, no JOURNAL audit; T25 generation 3 reads back 128 entries (`legacy_safety`=268435456), a new arena gets `EAGAIN`, 2 audits, and after terminating one old holder a new arena succeeds. **PCI BAR (run 63):** weight slots behave the same (64 / 2 / 2 audits); arena slots are **never filled**: in this config the BAR pool is 64 blocks of 2 MiB, T24's 130 concurrent background arenas build only 48 (the other 82 `ENOMEM`, the fate of the 16 blocks not itemized), and T25 generation 1's 64 safety holders build only 56, which on restart read back 56 entries, `legacy_safety`=117440512, with the pool now empty, so generations 2 and 3 get `ENOMEM` on every new arena and no `no free arena slot` audit. After terminating one old holder a new arena succeeds. Conclusion: on the PCI BAR backend the 128 arena journal slots are unreachable — pool capacity is the limit first; that path is only covered on the first two backends | `T24_run62.log`, `T25_run62.log`, `T24_run63.log`, `T25_run63.log` and their `*_summary_*.out` |
| T26 | journal across a VM reboot. **Root cause found:** the earlier `shutdown -b` is "shut down but do not reboot" on QNX (`use shutdown`: `-b Shut down but do not reboot`), so the guest sat idle, QEMU never reset, and the host saw ssh `Connection timed out during banner exchange`; the earlier "reached Startup complete" reading was a misread. A plain `shutdown` (no `-b`) reboots. **Reboot measured (run 61, system RAM):** with a background holder (8 MiB) and a safety holder (16 MiB) live, a plain `shutdown` reboot raised the QEMU reset count 32 -> 40; after reboot there is no `aimem_journal` under `/dev/shmem`, the old holder processes are gone, the `/data` marker files remain, the driver reports `journal: created new`, `holders`=0, accounts 0. A `kill -9` of the driver alone (no reboot) keeps the journal file (`cksum` identical before/after, 221328 bytes), and restarting the driver reads back 2 entries. Typed memory (run 62) and PCI BAR (run 63) give the same result | `T26c_run61.log`, `T26c_run62.log`, `T26c_run63.log`, script `tests/t26c_reboot.sh`; earlier `T26_run59.log`, `T26_run60.log`, `T26_coldboot_run60.log` (those `shutdown -b` runs did not reboot) |
| T27 | mapping-table read failure (fault injection). `devm-aimem-fi` (`-DAIMEM_FAULT_INJECT`) + `AIMEM_TEST_MAPFAIL=<pid>`, run 68, 3/3: the background holder is terminated after the grace period, audit `decision=KILL ... maps=error`; the safety holder `decision=KEEP ... maps=error`, process alive, all 6 audits are KEEP; the control (default build with the same variable) ignores it, `maps=holds`, no `FAULT-INJECT` in the driver log. Run 67 was the first attempt and its B stage was judged FAIL: the script's `slay devm-aimem` did not stop the injection driver (different process name), and the injection hint line was truncated by stdout flushing; both were fixed, the evidence is kept | `T27_run68.log`, `T27_driver_*_run68.log` (run 67: `T27_run67.log`, superseded) |
| T28 | **PCI BAR backend block overlap after a driver `kill -9` restart: a defect found in runs 64/65, fixed.** Before the fix: after restart the 4 blocks of a new safety holder N1 had the exact same physical addresses as the still-live old safety holder S1 (different `dev:ino`), S1 read N1's data, and the blocks were zeroed at new-driver start. After the fix (journal entries record the BAR block indices `blockmap`, and on restart the live old holder's blocks are quarantined, `JNL_VERSION`=2), run 75 VERDICT=PASS: 0 intersecting blocks, S1 data intact, S1's 4 blocks zeroed and returned to the pool after it exits; run 88 with the UBSan driver also PASS. Runs 73/74 FAIL were a script sampling-timing issue. See `docs/FIX_3_7_REPORT.md`, `docs/FAILURE_MODEL.md` 3.7 | `T28_run64/65.log` (pre-fix), `T28_run75.log`, `T28_run88.log`, `T28_driver_*` |
| 3.7 post-fix three-backend regression | runs 76/77/78 (system RAM / `/below4G` / PCI BAR): T00-T23 each **23/23**; T24, T25 match the pre-fix numbers (PCI BAR: T24 A stage 48/82, T25 g1=56 g2=0, pool capacity before slots); T27 all three backends a=1 b=1 d=1; T26c runs 79/80/81 match the pre-fix result on all three backends | `RESULTS_run76/77/78.md`, `T24/T25/T27_run76-78.log`, `T26c_run79/80/81.log` |
| T26d | PCI BAR whole-machine reboot (run 83 `scripts/qnx_vm_reboot.sh`; run 84 monitor `system_reset` control): after reboot neither the journal nor the old holders remain, the new driver reports `0 blocks quarantined ... 48 zeroed and free`, accounts 0, a new arena can be built. `ivshmem` contents: fully preserved across a hard reset (non-zero pages 14336 -> 14336, zeroed to 8192 after driver start); on a `shutdown` reboot the holder's 24 MiB was already released and zeroed by the driver during shutdown (14336 -> 8192). See `docs/FAILURE_MODEL.md` 3.5 | `T26d_run83.log`, `T26d_run84.log`, script `tests/t26d_pcibar_reboot.sh` |
| T29 | old-format (`JNL_VERSION`=1, 221328 bytes) journal file: run 82, 2/2, the driver detects a format change by size, rebuilds it as 224400 bytes, `journal_lost=1(unacked)`, and a second restart does not re-increment; old entries are not read back. A file with entries written by a genuine older driver is **not tested** | `T29_run82.log`, script `tests/t29_old_journal.sh` |
| Driver-under-sanitizer | guest at 4096 MiB (`QNX_VM_MEM=4096 scripts/qnx_vm_start.sh`). The ASan driver (`make devm-aimem-san`) SIGSEGVs in the ASan runtime itself (`__asan::GetCurrentThread`) on the first `/dev/aimem` access; a minimal resource manager with none of our code reproduces it, so this is **blocked — the test did not run**. The UBSan driver (`make devm-aimem-ubsan`): T00-T23 PCI BAR 23/23, system RAM 23/23, T28 PASS, 0 `runtime error` lines | `san_driver_run85.log`, `build_devm_san_run85.log`, `build_devm_ubsan_run86.log`, `RESULTS_run86/87.md`, `T28_run88.log` |
| Hardened-build regression | with the `make hardened` driver swapped into `/data/devm-aimem`: run 66 T00-T23 **23/23**, T24 (W 64/2/2, A 64/66/0), T25 (64/64/2 audits/1 reuse), T26c pass. The default build (run 69) is also 23/23 with the same T24, T25 numbers | `RESULTS_run66.md`, `RESULTS_run69.md`, `T24_summary_run66/69.out`, `T25_summary_run66/69.out`, `T26c_run66.log`, `build_hardening_run64.log`, `build_compare_run64.log` |
| T11 | 1 kHz control loop under memory contention: **measured**, see README | `T11_run*.log` |
