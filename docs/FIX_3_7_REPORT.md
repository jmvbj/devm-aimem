# 3.7 PCI BAR 重启后块重叠缺陷：修复报告

## 采用方案：完整方案（日志记录 BAR 块序号 + 重启后隔离）

- 日志条目 `jnl_entry_t` 新增 `uint64_t blockmap`（bit i = BAR 块 i），条目 576 -> 584 字节，`JNL_VERSION` 1 -> 2。
  同步修改 `journal.h`、`journal.c`（`jnl_put` 写入 blockmap，crc 覆盖该字段）、`tests/pbt/aimem_logic.py` 及相关 pbt。
- 驱动启动：`pcibar_init` 不再清零，所有 BAR 块先标记 `dev_used` 隔离；日志解码后由 `pcibar_settle` 处理：
  被存活旧条目 blockmap 声明的块保持 `dev_used` 并标记 `dev_old`（不清零）；其余块清零放回池。
- 旧持有者被清除（映射消失或被结束）时，`old_entry_clear` 把其隔离的块清零并释放回池；若仍有别的旧条目声明同一块则继续隔离。
- 旧版（576 字节条目）日志文件大小不符：清空重建并计入一次丢失（保守处理，不按新布局误读）。
- 系统内存/类型化内存后端：blockmap 恒为 0，新增代码都受 `g.dev_n` 保护，行为不变。

## 选择理由

- 根因：重启后 `dev_used` 全部清零且 `pcibar_init` 清零旧块，新分配与旧持有者仍映射的块重叠，并破坏其数据。
- 完整方案只隔离被占用的块，保留其余容量，改动集中在 PCI BAR 路径；风险由 pbt、ASAN 与三后端全量回归覆盖。
- 备选方案（PCI BAR 下存在存活旧条目就拒绝新 arena 分配，EAGAIN 并审计）更简单，但会让整个后端不可用，仅在完整方案验证失败时退回。

## 已知局限

- 日志整体丢失，或某条目两份副本都损坏时，块序号不可知，对应块按空闲处理，仍可能重叠。
- blockmap 上限 64 块（= `AIMEM_MAX_ARENAS`）。

## 状态说明

改动文件：`src/devm_aimem.c`、`src/journal.c`、`src/journal.h`、`tests/pbt/aimem_logic.py`、`tests/pbt/test_journal_both_corrupt.py`，
测试脚本 `tests/t28_pcibar_realloc.sh`（增加判定与释放检查）、`tests/t28_jdump.c`（按新条目布局转储）。已同步到 aimem-work 并逐文件核对 sha256。

## 验证记录

以下全部是本次修复后的构建（`devm-aimem` cksum `1650700105 71936`，sha256 前 16 位 `62ba63b39a0b2d5b`）。

| 项目 | 结果 | 证据 |
|---|---|---|
| 构建 `make all/probes/hardened/devm-aimem-fi/host-asan` | 全部 RC=0，零警告（`-Werror`） | 上一轮终端输出（未单独存档） |
| 属性测试（普通构建） | 38 passed | `docs/evidence/pbt_run.log` |
| 属性测试（ASan+UBSan 构建的 journal.c/recovery.c） | 38 passed，无 sanitizer 报告；阴性对照照常报错 | `docs/evidence/asan_pbt_run.log`（修复前的旧记录保留为 `*_before_3_7_fix.log`） |
| T28 PCI BAR 重启后块重叠（第 75 轮） | VERDICT=PASS：`ov_s1_phys=0`（修复前第 64/65 轮为 4），`s1_corrupt_lines=0`（修复前 1），`s1_saw_n1_data=0`（修复前 1），驱动日志 `pci-bar: 8 blocks quarantined for surviving old holders, 56 zeroed and free`，S1 结束后其 4 块清零放回池 | `T28_run75.log`、`T28_driver_G2_run75.log` |
| T28 用 UBSan 版驱动（第 88 轮） | VERDICT=PASS，数值同上；0 条 UBSan 报告 | `T28_run88.log`、`san_driver_run85.log` |
| 三后端全量回归 T00–T23（第 76/77/78 轮：系统内存 / `/below4G` / PCI BAR） | 各 23/23 | `RESULTS_run76/77/78.md`、`full76/77/78.out` |
| T24（第 76/77/78 轮） | 系统内存、`/below4G`：W 64/2/审计 2/归还 1，A 64 成功 66 失败；PCI BAR：W 同上，A 48 成功 82 个 `ENOMEM`，与修复前第 63 轮相同 | `T24_run76/77/78.log` |
| T25（第 76/77/78 轮） | 系统内存、`/below4G`：g1=64 g2=64 审计 2 归还 1；PCI BAR：g1=56 g2=0 审计 0 归还 1（池满先于槽位，与第 63 轮相同）。PCI BAR 第 2 代驱动日志：`56 blocks quarantined for surviving old holders, 8 zeroed and free` | `T25_run76/77/78.log`、`T25_driver_G2_run78.log` |
| T27 映射表读失败注入（第 76/77/78 轮） | 三后端 a=1 b=1 d=1；PCI BAR 后台层持有者被结束后审计 `PCI BAR block 12..15 released after old holder ... cleared` | `T27_run76/77/78.log` |
| T26c 客户机内重启与驱动 kill -9（第 79/80/81 轮：系统内存 / `/below4G` / PCI BAR） | 三后端一致：kill -9 后日志保留（224400 字节，cksum 前后相同），重启驱动读回 2 条，后台层被结束、安全层保留；客户机重启后日志消失、旧持有者不在、`journal: created new`；`shutdown -b` 不复位。PCI BAR 宽限期后块数 20/48 → 16/48 | `T26c_run79/80/81.log` |
| T26d PCI BAR 整机重启（第 83 轮 `shutdown`，第 84 轮监视器 `system_reset` 对照） | 见 `docs/FAILURE_MODEL.md` 3.5 | `T26d_run83/84.log` |
| T29 旧版（`JNL_VERSION`=1）日志文件 | 2/2：221328 字节的旧文件被重建为 224400 字节，`journal_lost=1(unacked)`，再次重启不重复累加 | `T29_run82.log` |

测试脚本问题（不是驱动缺陷）：第 73、74 轮 T28 判定为 FAIL，原因是“S1 结束前”的块数采样时 N1/N2 尚未退出（16 块），
`slay -9 -f t28_holder` 又把它们一起结束，释放量算成 8 块。第 75 轮在采样前加 `sleep 10` 后为 4 块，PASS；其余数值三轮相同。

## 旧版日志的兼容行为（实测）

驱动只按文件大小判断格式（`src/devm_aimem.c` `journal_open`：`st.st_size != sizeof(jnl_file_t)`），不读旧文件内容：
旧版文件（221328 字节）被截断重建为新版（224400 字节），日志置 `lost_count=1`，打印
`journal: size 221328 != 224400 (format changed), reinitialised, lost_count=1` 并写审计；`aimemctl status` 显示 `journal_lost=1(unacked)`（实测）。
按代码（`update_level` 中 `g.lost_unacked` 使级别为 critical），确认前级别应为 critical，T29 没有记录 `level` 行，这一点未实测。
旧文件里记录的持有者不会被读回：既不计入 `legacy_*`，也不会被结束；它们占用的 PCI BAR 块按空闲处理（与“日志整体丢失”相同的局限）。
依据：`tests/t29_old_journal.sh` 第 82 轮（全零的旧大小文件、以及写入魔数 `AIMJ` 与 `version=1` 的旧大小文件各一次）。
**未测：** 由真正的旧版驱动（`JNL_VERSION`=1 构建）运行时写出、带有效条目的旧文件；升级时仍有旧持有者存活的情形。
属性测试只覆盖 `journal.c` 的编解码，不覆盖按大小判定的这段驱动代码。
