# devm-aimem acceptance results (run 2)

QNX qnx8 8.0.0 2026/10/30-09:10:05EDT x86pc x86_64
Sat Dec 12 12:43:28 UTC 2026

| Test | Scenario | Result | Evidence |
|---|---|---|---|
| T00 | SHM_ANON / SEAL / REVOCABLE / subrange handle / revoke | PASS | T00_run2.log |
| T01 | vault is anonymous: no name to open | PASS | T01_run2.log |
| T02 | zero-copy: 2 x 16 MiB mapped, free memory -1 MB | PASS | T02_run2.log |
| T03 | PROT_WRITE map refused, store faults, checksum unchanged | PASS | T03_run2.log |
| T04 | subrange: beyond end / shifted offset refused | PASS | T04_run2.log |
| T06 | NOFD handle cannot become an fd; handle is single-use | PASS | T04_run2.log |
| T05 | SHMCTL_SEAL blocks layout change (EPERM) | PASS | T00_run2.log |
| T07 | background 40 + 32 MiB > 64 MiB cap -> ENOMEM | PASS | T07_run2.log |
| T08 | safety 48 MiB granted after background yielded | PASS | T08_run2.log |
| T15 | retained KV-cache intact after partial reclaim | PASS | T08_run2.log |
| T16 | yield within grace: no fault in the LLM | PASS | T08_run2.log |
| T09 | revoked after grace (~50 ms); holder faults on access | PASS | T09_run2.log |
| T10 | 16 MiB returned within 100 ms of kill -9 | PASS | T10_run2.log |
| T13 | unknown uid denied; non-loader cannot register; 60f does not make uid 1001 safety | PASS | T13_run2.log |
| T14 | reservation beyond safety share -> ENOSPC; beyond model workspace -> ENOMEM | PASS | T14_run2.log |
| T20 | 16 MiB from reservation, max of 5 = 0.4 ms (< 5 ms) | PASS | T20_run2.log |
| T18 | second copy registered, vault use unchanged (28 MiB) | PASS | T18_run2.log |
| T12 | spawn / phys map / I/O denied after start, abilities locked | PASS | T12_run2.log |
| T19 | invalid config -> refuses to start | PASS | T19_run2.log |
| T11 | 1 kHz loop p99 (misses/12000): idle 578 us (25), via /dev/aimem 356 us (2), same load without it 428 us (6) | MEASURED | T11_run2.log |
| T17 | mappings survive driver crash; reconnect + remap after restart | PASS | T17_run2.log |

**Total: 20 passed, 0 failed**
