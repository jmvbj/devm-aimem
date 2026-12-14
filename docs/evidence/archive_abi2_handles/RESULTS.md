# Acceptance results

Three consecutive runs of `scripts/verify_evidence.sh` on the same QNX 8.0 guest (default backend: system RAM).
Per-run tables: `RESULTS_run1.md` to `RESULTS_run3.md`; every row names its raw log in this folder.

- run 1: 20 judged tests passed, 0 failed; T11 measured
- run 2: 20 judged tests passed, 0 failed; T11 measured
- run 3: 20 judged tests passed, 0 failed; T11 measured

## T11: 1 kHz control loop (70f, TIMER_PRECISE), p99 period jitter and misses per 12000 periods

| sample | idle | contention through /dev/aimem | same contention without the driver |
|---|---|---|---|
| acceptance run 1 | 348 us (5) | 378 us (24) | 499 us (32) |
| acceptance run 2 | 578 us (25) | 356 us (2) | 428 us (6) |
| acceptance run 3 | 456 us (9) | 421 us (9) | 411 us (5) |
| t11_control_run2.log round 1 | 320 us (4) | 471 us (22) | 319 us (1) |
| t11_control_run2.log round 2 | 329 us (3) | 354 us (4) | 776 us (71) |
| t11_control_run3.log round 1 | 435 us (11) | 542 us (29) | 333 us (4) |
| t11_control_run3.log round 2 | 346 us (0) | 327 us (3) | 845 us (62) |
| **median p99** | **348 us** | **378 us** | **428 us** |

Reading: in this QEMU/KVM guest on WSL2 the same memory-heavy workload sometimes raises the loop's p99 to 1.5-2.5x,
with or without the driver, and the idle loop itself varies from 320 to 578 us. There is no evidence that
/dev/aimem adds interference beyond the workload itself; this environment cannot support a zero-interference claim.
An earlier version of the suite judged T11 against the idle baseline only; in the final regression that criterion
failed in 2 of 3 runs, which is why the control group was added and T11 is now reported instead of judged.
