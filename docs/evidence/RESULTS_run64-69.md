# 第 64–69 轮证据索引

目标机：QNX SDP 8.0.0 x86_64（本地 QEMU/KVM，2047 MB 内存）。系统内存后端用 `/data/aimem.conf`、`/data/aimem_slots.conf`，
PCI BAR 后端（仅 T28）用 `/data/aimem_slots_pcibar.conf`（`1af4:1110` BAR2，128 MiB，块 2 MiB）。

| 轮 | 内容 | 驱动二进制 | 结果 | 证据 |
|---|---|---|---|---|
| 64 | 构建（默认 / 加固 / 注入 / sanitizer 探测）；T28 首次运行 | 默认 | T28：发现 PCI BAR 重启后块重叠 | `build_hardening_run64.log`、`build_compare_run64.log`（最终版，含 `fi_say` 修改后的注入版）、`T28_run64.log` |
| 65 | T28 重跑（持有者增加 `mapinfo_offset` 与内容来源变化打印） | 默认 | 重叠 4 块；S1 读到 N1 数据 | `T28_run65.log`、`t28_summary_run65.out` |
| 66 | 加固版全量：T00–T23、T24、T25；T26c | `devm-aimem-hardened`（sha256 `5f0e0859…670b`），换入 `/data/devm-aimem`，跑完换回 | T00–T23 23/23；T24 `W 64/2/2 A 64/66/0`；T25 `64/64/审计 2/复用 1`；T26c 完成 | `RESULTS_run66.md`、`full_run66.out`、`T24_summary_run66.out`、`T25_summary_run66.out`、`T26c_run66.log` |
| 67 | T27 首次运行（作废） | `devm-aimem-fi` | a=1 b=0 d=1：B 段判定失败，原因在测试脚本（提示行被截断；`slay` 没有结束注入版驱动，残留 5 个） | `T27_run67.log` |
| 68 | T27 修正后 | `devm-aimem-fi`、对照段用默认 `devm-aimem` | a=1 b=1 d=1 | `T27_run68.log`、`T27_driver_*_run68.log`、`t27_summary_run68.out` |
| 69 | 默认构建全量回归；sanitizer 探测 | 默认（sha256 `968a5da2…f33f0c`，与注入前相同） | T00–T23 23/23；T24 `W 64/2/2 A 64/66/0`；T25 `64/64/审计 2/复用 1` | `RESULTS_run69.md`、`full_run69.out`、`T24_summary_run69.out`、`T25_summary_run69.out`、`build_sanitize_run69.log` |

默认驱动 sha256：`968a5da2fc067cabaf6fb3d0093c7e1e72e37cd02695421568dbca5074f33f0c`（注入代码加入前后相同）。
目标机 cksum：默认 `3351322028 71936`，加固 `3249053733 71992`，注入版（最终）`1652531714 72088`。
