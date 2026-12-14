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

## 附录：开发过程完整验证记录（原 README 结果段，归档）

> 以下为重启恢复功能开发期间的逐轮实测记录，含 T24–T29、sanitizer、加固构建、3.7 缺陷修复、浸泡测试。
> 主 README 只保留面向使用者的结论，完整过程留档于此。

## Results

### Acceptance suite

[`scripts/verify_evidence.sh`](scripts/verify_evidence.sh) has 23 pass/fail tests and one measurement (T11).
T22 and T23 (restart recovery, below) were added with the restart-recovery feature; earlier evidence has 21 tests.

**Restart-recovery code (T22 and T23 included), 全部实测：**
* 系统内存后端连跑三轮：第 51、52、53 轮，每轮 **23 通过 / 0 失败**
  ([`RESULTS_run51.md`](docs/evidence/RESULTS_run51.md)、[`RESULTS_run52.md`](docs/evidence/RESULTS_run52.md)、[`RESULTS_run53.md`](docs/evidence/RESULTS_run53.md))。
* 类型化内存后端（`/below4G`，`conf/aimem_tymem.conf`）一轮：第 54 轮，23 通过 / 0 失败。
* PCI BAR 后端（QEMU `ivshmem`，`conf/aimem_pcibar.conf`）一轮：第 55 轮，23 通过 / 0 失败。
  两个后端的证据在 [`docs/evidence/backends_restart/`](docs/evidence/backends_restart/)；各轮驱动日志里的 `arena backend:` 行分别是
  `system RAM`、`/below4G`、`PCI 1af4:1110 BAR2 @0xf0000000`。
* 这五轮在同一台 QEMU 虚拟机上依次运行，二进制与 `/data` 下的配置文件和 WSL 构建产物逐个比对过校验和（`cksum`）。
* **`jnl_refresh_header` 饱和修复后重新部署，第 56 轮（系统内存后端）23 通过 / 0 失败**
  （[`RESULTS_run56.md`](docs/evidence/RESULTS_run56.md)，`devm-aimem` 的 `cksum` 与 WSL 构建产物一致）。
  缺陷：`src/journal.c` 的 `jnl_refresh_header` 累加同层条目字节数时不饱和，伪造的巨大值会回绕
  （同层 `2^63+5` 与 `2^63+7` 相加得 12），头部 `total_bytes` 被低估，破坏其中一个条目后 `unattributed` 随之被低估。
  现改为饱和加法（与 `jnl_decode` 一致）。回归测试 `tests/pbt/test_journal_saturation.py`（固定反例 + 随机巨大值，`max_examples=300`）：
  在旧代码上两个测试都失败，修复后通过。
  `make host-logic`、`make -B all`、`make -B probes`（qcc）均退出码 0、零警告。
  全部属性测试 `tests/pbt`（`.venv/bin/python -m pytest -q`）：**38 通过**，输出见 [`docs/evidence/pbt_run.log`](docs/evidence/pbt_run.log)。
* **饱和修复之后，另外两个后端各重跑一遍全量（T00–T23）：** 类型化内存后端第 62 轮、PCI BAR 后端第 63 轮，**各 23 通过 / 0 失败**
  （[`RESULTS_run62.md`](docs/evidence/RESULTS_run62.md)、[`RESULTS_run63.md`](docs/evidence/RESULTS_run63.md)；
  驱动日志 `driver_run62.log` 的 `arena backend: /below4G`，`driver_run63.log` 的 `arena backend: PCI 1af4:1110 BAR2 @0xf0000000`）。
  部署后 `devm-aimem` 等二进制、配置、脚本的 `cksum` 与 WSL 构建产物逐个一致（`scripts/deploy_to_vm.sh` 的输出，21 项全部 `OK`）。
  每个后端接着在同一轮号下跑了 T24、T25 与 T26 补充项（结果见下方表格）。
* **补测（不在 `verify_evidence.sh` 内，脚本在 `tests/`）：** T24、T25（日志槽位占满）、T26（虚拟机重启后日志），见下方表格与 Limits。
* **主机侧 sanitizer：** 用 `gcc -fsanitize=address,undefined` 单独构建 `journal.c`、`recovery.c`（`make host-asan`，不影响既有目标），
  经 `LD_PRELOAD=libasan` 加载，全部 38 个属性测试通过、无任何报告，输出见 [`docs/evidence/asan_pbt_run.log`](docs/evidence/asan_pbt_run.log)
  （含一个故意越界读的阴性对照，确认 ASan 确实在监视）。脚本 `tests/run_asan_pbt.sh`。
  覆盖范围有限：只有被测库内部的栈、全局与 `malloc` 访问会被检查；Python `ctypes` 在库外分配的结构体缓冲区没有红区，库对它们的越界访问不一定被发现。

**Before the restart-recovery feature** (code of that time): three consecutive runs passed **21/21 each**
([`docs/evidence/RESULTS.md`](docs/evidence/RESULTS.md)), and the same code passed 21/21 with typed-memory blocks and with PCI BAR blocks
([`docs/evidence/backends_abi3/`](docs/evidence/backends_abi3/), runs 46 and 47).
A 30-minute randomized soak on that earlier code (1674 actions, driver restarted every 10 min, `kill -9` of clients, block-handle orphans)
ended with 12 of 12 idle checks back at the idle state: no background memory, no arena, no held request,
the same 15 driver fds, free memory within 2 MB of the start ([`tests/soak_30min_abi3/`](tests/soak_30min_abi3/)).
**加入日志与恢复之后（含饱和修复）重跑了一次 30 分钟浸泡**：同一脚本 `soak.sh`，输出目录改为 `/data/soak_journal`，
1664 次随机动作（第 566、1119 次动作后各重启一次驱动，对应第 10、20 分钟），12 次空闲检查全部通过
（后台占用 0、arena 0、无挂起请求、驱动 fd 15 个、空闲内存与起始值（1784 MB）相差不超过 2 MB），监控 60 个样本，
驱动 fd 峰值 47（负载期间）。证据：[`tests/soak_30min_journal/`](tests/soak_30min_journal/)。
**限制：** 这次浸泡里驱动是 `slay`（SIGTERM）重启，且重启前客户端都已停止，三次启动都读到 0 条日志条目，
所以没有在浸泡里走到"旧持有者恢复"路径；那条路径由 T22、T23、T25 单独覆盖。浸泡只做了一次，系统内存后端。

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
| T22 | 驱动 `kill -9` 后重启：4 个旧持有者。顽固后台持有者（A，16 MiB）宽限期（2 s）后被 `SIGKILL`，`legacy_bg` 25165824 → 0；顽固安全层持有者（B，16 MiB）不被结束，`legacy_safety`=16777216，退出后回 0；配合型 `d8_client`（C）未被结束，重连并建立新 arena；驱动停机期间自行退出的后台持有者（E）身份核对为 `absent`，被清除，没有对它发信号。安全层复查记录 5 条，相邻间隔在 1000-1003 ms 之间（五轮合计范围） | `T22_run*.log`、`T22_slog_run*.log` |
| T23 | 日志被破坏后重启，三种破坏各自独立：只破坏副本 A 的条目，账目不变（`legacy_safety`=16777216，`unattributed`=0）；同一条目两份都破坏，`unattributed`=16777216=`journal_poke` 报告的字节数，root `clear-unattributed` 后回 0；两份头部都破坏，`journal_lost` +1，级别 `critical` 且带 `(unacked)`，root `ack` 后恢复 `normal`。uid 1001 执行 `ack`、`clear-unattributed` 均得 `EACCES`，状态不变 | `T23_run*.log` |
| T24 | 权重日志槽位（64 个）占满：同时 66 个进程映射权重，**64 个成功、2 个得 `EAGAIN`**，驱动各写一条 `JOURNAL: no free weights slot` 审计；持有者退出后新进程映射成功（槽位归还）。同一脚本的 arena 段想同时开 130 个 arena，只有 64 个成功，其余 `ENOSPC`，没有 JOURNAL 审计：限制来自驱动 arena 表（`AIMEM_MAX_ARENAS`=64），不是日志，所以同一代内 arena 日志槽位（128）用不满 | `T24_run57.log`、`T24_driver_*_run57.log`、`T24_summary_run57.out`，脚本 `tests/t24_slots.sh` |
| T25 | arena 日志槽位占满：旧代条目也占槽位，安全层持有者不会被结束，因此用三代驱动累计。第 1 代 64 个安全层持有者，`kill -9` 驱动；第 2 代读回 64 条（`legacy_safety`=128 MiB），再建 64 个，再 `kill -9`；第 3 代读回 **128 条**（`legacy_safety`=256 MiB，`holders`=128）。此时后台层与安全层新建 arena 都得 **`EAGAIN`**，各写一条 `JOURNAL: no free arena slot` 审计；权重映射不受影响（权重槽位独立）。结束一个旧持有者后 `cleared`=1，新建 arena 成功 | `T25_run58.log`、`T25_driver_G*_run58.log`、`T25_summary_run58.out`，脚本 `tests/t25_arena_slots.sh` |
| T24/T25 其他后端 | 类型化内存（第 62 轮）：与系统内存一致，权重槽位 64 成功 / 2 个 `EAGAIN` / 审计 2 条；同代 arena 64 成功、其余 `ENOSPC`、无 JOURNAL 审计；T25 第 3 代读回 128 条（`legacy_safety`=268435456），新建 arena 得 `EAGAIN`，审计 2 条，结束一个旧持有者后新建成功。**PCI BAR（第 63 轮）：** 权重槽位部分相同（64 / 2 / 2 条审计）；arena 槽位**没有占满**：该配置下 BAR 池为 64 个 2 MiB 块，T24 同时开 130 个后台 arena 只建成 48 个（其余 82 个 `ENOMEM`，没有逐项核对 16 个块的去向），T25 第 1 代 64 个安全层持有者建成 56 个，重启后读回 56 条、`legacy_safety`=117440512，池已无剩余，第 2、3 代新建 arena 全部得 `ENOMEM`，没有 `no free arena slot` 审计。结束一个旧持有者后新建成功。结论：PCI BAR 后端下 arena 日志槽位（128）达不到，先被池容量限制；这条路径只在前两个后端覆盖 | `T24_run62.log`、`T25_run62.log`、`T24_run63.log`、`T25_run63.log` 及各自的 `*_summary_*.out` |
| T26 | 虚拟机重启后的日志。**根因已查清：** 之前用的 `shutdown -b` 在 QNX 里是"关机但不重启"（`use shutdown`：`-b Shut down but do not reboot`），客户机停在空闲，QEMU 没有复位，宿主侧 ssh 表现为 `Connection timed out during banner exchange`；之前"到达 Startup complete"的判断是误读。不带 `-b` 的 `shutdown` 才重启。**重启实测（第 61 轮，系统内存后端）：** 驱动运行中有后台持有者（8 MiB）与安全层持有者（16 MiB）时直接 `shutdown` 重启，QEMU 复位计数 32 → 40，重启后 `/dev/shmem` 里没有 `aimem_journal`，旧持有者进程不在，`/data` 标记文件保留，驱动启动报 `journal: created new`，`holders`=0，账目为 0。仅 `kill -9` 驱动（不重启）则日志文件保留（`cksum` 前后一致，221328 字节），重启驱动读回 2 条。类型化内存（第 62 轮）与 PCI BAR（第 63 轮）两个后端结果一致 | `T26c_run61.log`、`T26c_run62.log`、`T26c_run63.log`，脚本 `tests/t26c_reboot.sh`；早先 `T26_run59.log`、`T26_run60.log`、`T26_coldboot_run60.log`（这几次的 `shutdown -b` 并未重启） |
| T27 | 映射表读失败（故障注入）。`devm-aimem-fi`（`-DAIMEM_FAULT_INJECT`）+ `AIMEM_TEST_MAPFAIL=<pid>`，第 68 轮 3/3：后台层持有者宽限期后被结束，审计 `decision=KILL ... maps=error`；安全层持有者 `decision=KEEP ... maps=error`，进程存活，6 条审计全是 KEEP；对照（默认构建带同样变量）变量被忽略，`maps=holds`，驱动日志无 `FAULT-INJECT`。第 67 轮是第一次运行，B 段判定为失败：脚本用 `slay devm-aimem` 没有结束注入版驱动（进程名不同），且注入提示行被 stdout 刷新截断；两处已修正，证据保留。 | `T27_run68.log`、`T27_driver_*_run68.log`（第 67 轮：`T27_run67.log`，已作废） |
| T28 | **PCI BAR 后端驱动 `kill -9` 重启后的块重叠：第 64、65 轮发现缺陷，已修复。** 修复前：重启后新安全层持有者 N1 的 4 个块与仍存活的旧安全层持有者 S1 物理地址完全相同（`dev:ino` 不同），S1 读到 N1 的数据，且在新驱动启动时被清零。修复（日志条目记录 BAR 块序号 `blockmap`，重启后隔离存活旧持有者的块，`JNL_VERSION`=2）后第 75 轮 VERDICT=PASS：相交块 0、S1 数据完整、S1 结束后其 4 块清零放回池；第 88 轮 UBSan 版驱动同样 PASS。第 73、74 轮 FAIL 是脚本采样时机问题。详见 `docs/FIX_3_7_REPORT.md`、`docs/FAILURE_MODEL.md` 3.7 | `T28_run64/65.log`（修复前）、`T28_run75.log`、`T28_run88.log`、`T28_driver_*` |
| 3.7 修复后三后端回归 | 第 76/77/78 轮（系统内存 / `/below4G` / PCI BAR）：T00–T23 各 **23/23**；T24、T25 与修复前数值相同（PCI BAR：T24 A 段 48/82，T25 g1=56 g2=0，池容量先于槽位）；T27 三后端 a=1 b=1 d=1；T26c 第 79/80/81 轮三后端结果与修复前一致 | `RESULTS_run76/77/78.md`、`T24/T25/T27_run76–78.log`、`T26c_run79/80/81.log` |
| T26d | PCI BAR 后端整机重启（第 83 轮 `scripts/qnx_vm_reboot.sh`；第 84 轮监视器 `system_reset` 对照）：重启后日志与旧持有者都不在，新驱动 `0 blocks quarantined ... 48 zeroed and free`，账目 0，新 arena 可建。`ivshmem` 内容：硬复位后完整保留（非零页 14336 → 14336，驱动启动后清零到 8192）；`shutdown` 重启时持有者的 24 MiB 已在关机流程中被驱动释放清零（14336 → 8192）。详见 `docs/FAILURE_MODEL.md` 3.5 | `T26d_run83.log`、`T26d_run84.log`，脚本 `tests/t26d_pcibar_reboot.sh` |
| T29 | 旧版（`JNL_VERSION`=1，221328 字节）日志文件：第 82 轮 2/2，驱动按大小判定为格式变化，重建为 224400 字节，`journal_lost=1(unacked)`，再次重启不重复累加；旧条目不读回。由真正的旧版驱动写出的带条目文件**未测** | `T29_run82.log`，脚本 `tests/t29_old_journal.sh` |
| 驱动本体 sanitizer | 虚拟机 4096 MiB（`QNX_VM_MEM=4096 scripts/qnx_vm_start.sh`）。ASan 版（`make devm-aimem-san`）在第一次访问 `/dev/aimem` 时 ASan 运行库自身 SIGSEGV（`__asan::GetCurrentThread`），不含驱动代码的最小资源管理器同样复现，**阻塞，未跑成测试**。UBSan 版（`make devm-aimem-ubsan`）：T00–T23 PCI BAR 23/23、系统内存 23/23、T28 PASS，`runtime error` 0 条 | `san_driver_run85.log`、`build_devm_san_run85.log`、`build_devm_ubsan_run86.log`、`RESULTS_run86/87.md`、`T28_run88.log` |
| 加固构建回归 | `make hardened` 构建的驱动换入 `/data/devm-aimem` 后：第 66 轮 T00–T23 **23/23**，T24（W 64/2/2，A 64/66/0）、T25（64/64/审计 2/复用 1）、T26c 通过。默认构建（第 69 轮）同样 23/23，T24、T25 结果相同。 | `RESULTS_run66.md`、`RESULTS_run69.md`、`T24_summary_run66/69.out`、`T25_summary_run66/69.out`、`T26c_run66.log`、`build_hardening_run64.log`、`build_compare_run64.log` |
| T11 | 1 kHz control loop under memory contention: **measured**, see below | `T11_run*.log` |

