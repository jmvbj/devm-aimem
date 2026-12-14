# Failure model of devm-aimem

Measured on QNX SDP 8.0.0 x86_64 (QEMU/KVM). Logs: `tests/d8_run1.log`, `tests/d8_run3.log`,
`tests/d5_d6_runBC.log`, `tests/d7_d9_run1.log`；第 3、4 节的重启恢复部分见
`docs/evidence/T22_run51.log` 至 `T22_run53.log`、`T23_run51.log` 至 `T23_run53.log`，以及
`docs/evidence/backends_restart/`（第 54 轮类型化内存、第 55 轮 PCI BAR）。

## 1. A client dies (`kill -9`, crash)
- QNX closes the client's connection; `io_close_ocb` returns every block and every model workspace charge.
- Measured: background usage 16 MiB -> 0 within 100 ms of `kill -9`.
- Blocks are destroyed, never recycled, so no data reaches another client.

## 2. A background client ignores a pressure notification
- The driver force-revokes the requested tail blocks when `grace_ms` expires (`shm_revoke`).
- The client gets `SIGSEGV` on its next access to those pages; its other blocks stay valid.
- The waiting safety request is answered after exactly `grace_ms` (measured 50 ms with grace 50 ms).

## 3. 驱动自己挂掉（`kill -9`）

### 3.1 停机期间（实测）

| 项目 | 结果 |
|---|---|
| 客户端已映射的权重 | 仍可读，校验和不变 |
| 客户端已映射的 arena 块 | 仍可读写 |
| 客户端下一次调用驱动 | `EBADF`，所以丢失能被可靠发现（`aimem_ping`） |
| `/dev/aimem` | 驱动重启前一直不存在 |
| 日志对象 `/dev/shmem/aimem_journal` | 驱动退出后仍在（T22、T23 的重启都读到了它）；权限 `-rw-------`，属主 root |

原因：内存属于内核共享内存对象，只要还有映射就一直存在。驱动崩溃不会打断已经在跑的推理。

停机期间失去的东西：
- 没有管控：不能收回任何内存，也不能分配新内存。
- 重启后的驱动靠日志知道旧持有者，在这之前（驱动起来之前）真实占用可以超过账目。
- **只有创建者能收回。** 创建者退出后，`shm_revoke()` 对该对象返回 `EPERM`，即使调用者持有指向它的 fd
  （实测：把对象交给"保管进程"，再交给重启后的驱动，都不行；`tests/probe_keeper.c`、`tests/x4_probe_keeper_run1.log`）。
  所以驱动崩溃后，旧客户端仍映射着的内存，在客户端解除映射或退出之前，没有任何进程能直接收回。
  绕开办法是让一个小而长寿的保管进程当所有对象的创建者，策略放在另一个可重启的进程里。该方案评估过，没有实现（可选项 X4）。
- 客户端只映射旧权重库的一个子区间，也会钉住**整个**旧权重库对象（实测：客户端解除映射前，约 64 MiB 一直占着）。

### 3.2 重启后的恢复（T22、T23 实测）

因为不能 `shm_revoke`，恢复靠"日志 + 结束持有进程"：

- **日志。** 驱动每次给某个进程记下持有（arena 块的字节数和各块的 `dev,ino`，或权重映射的授权），就写进
  `/dev/shmem/aimem_journal`。文件里有两份副本，每个条目和头部各带 FNV-1a 校验；每个条目先写副本 A 再写副本 B。
  驱动在放弃各项能力之前打开该文件，打不开就拒绝启动。同一进程的多个连接共用一个权重槽位（见 CODELAB 坑点）。
- **读回。** 重启时逐条选校验有效的副本（两份都有效取序号大的）。条目对应的字节先计入账目：`legacy_bg`、`legacy_safety`；
  准入与可用量都按"池容量减旧占用"算，所以旧持有者还在的时候，新的请求不会把池分超。
- **判定。** 对每个旧持有者，不信客户端，只读内核：`/proc/<pid>/as` 上 `DCMD_PROC_INFO`（进程启动时间，防 pid 复用）和
  `DCMD_PROC_MAPINFO`（映射表里的 `dev,ino`）。结果有三种：身份不符或进程已不存在 → 清除条目，**不发信号**；
  身份一致但映射表里已没有旧对象 → 清除；身份一致且仍映射旧对象 → 看层级。映射表读失败按"仍持有"处理
  （`recovery_decide`/`recovery_holds` 的代码行为，没有在目标机上制造读失败来测）：宽限期后后台层持有者会走到结束这一步，
  安全层持有者仍只记账。映射表里匹配到的对象如果属于新驱动自己创建的对象集合（Own_Object），不算旧对象（对象销毁后 `ino` 可被新对象重用，见 CODELAB）。
- **后台层。** 重启后等 `[recovery] grace_ms`（默认 2000 ms，范围 100..60000，越界拒绝启动），期满仍持有就 `SIGKILL`：
  发信号之前再核对一次身份，发完之后轮询 `/proc/<pid>` 直到消失（最长 1000 ms）才清除条目；
  超时或 `kill` 失败则保留条目，下一轮再来。
- **安全层。** 永远不结束，只计入 `legacy_safety`，约每 1 s 复查一次（T22 中 5 条记录，相邻间隔 1000-1003 ms），
  持有者自己退出后条目清除，占用回 0。
- **审计。** 每个决定写一条 slog2 `RECOVERY:` 记录（pid、层级、字节数、身份结果、映射结果、决定 `WAIT/KEEP/CLEAR/KILL`）。

T22 的实测数值（第 51 轮，另四轮同结构）：

| 持有者 | 重启后 +1 s | 宽限期后 | 结果 |
|---|---|---|---|
| A 后台，顽固，16 MiB | 计入 `legacy_bg` | `KILL`，`sigkill-confirmed-gone` | `killed`=1，进程消失 |
| B 安全层，顽固，16 MiB | `legacy_safety`=16777216 | `KEEP`，持续复查 | 未被结束；自己退出后 `legacy_safety` 回 0 |
| C `d8_client`，后台，8 MiB，配合 | 计入 `legacy_bg` | `CLEAR`（重连后已不映射旧对象） | 未被结束，日志含 `reconnected`、`new arena: OK` |
| E 后台，驱动停机期间自行退出 | `CLEAR`，`identity=absent` | - | 没有对它发信号；重启 +1 s 时 `killed`=0 |

重启 +1 s：`legacy_bg`=25165824（A 16 MiB + C 8 MiB），`legacy_safety`=16777216，`holders`=3，`cleared`=1，`killed`=0。
宽限期后：`legacy_bg`=0，`killed`=1。第 51-55 轮（三种后端）T22 全部通过。

T23 的实测（`journal_poke` 在驱动停机时破坏日志，每种模式各自从干净状态开始）：

| 破坏方式 | 重启后的账目 | 管理操作 |
|---|---|---|
| 只破坏副本 A 的条目 | 与没破坏时一致：`legacy_safety`=16777216，`unattributed`=0，持有者仍存活 | - |
| 同一条目两份都破坏 | 条目不可读，`unattributed`=16777216（等于 `journal_poke` 报告的被破坏字节数），`legacy_safety`=0；不结束任何进程 | uid 1001 执行 `clear-unattributed` 得 `EACCES`，数值不变；root 执行后回 0 |
| 两份头部都破坏 | `journal_lost` 加 1，旧占用按 0 计，压力级别固定 `critical`，`recovery` 行带 `(unacked)` | uid 1001 执行 `ack` 得 `EACCES`，仍 `critical`；root 执行 `aimemctl recovery ack` 后级别恢复 `normal`，`journal_lost` 保持 1 |

### 3.3 仍然成立的限制
- 结束后台持有者不是"收回"：它丢掉自己的全部工作状态。这是在"不能 `shm_revoke`"前提下的选择，不是性能优化。
- 安全层持有者的旧占用在它退出前一直占着池，新请求可用的量相应变少（T22：16 MiB）。
- 账目的精度取决于日志。两份副本都坏的条目只能记为 `unattributed`，驱动不知道是谁占着，也不会结束任何进程，
  要人工（root）确认后清除。两份头部都坏时，旧占用按 0 计，真实占用可能更多，所以固定为 `critical` 直到确认。
- 日志槽位占满（T24、T25 实测，见 3.4）。
- 客户机内重启后日志与旧持有者（T26c 实测，见 3.5）。
- 映射表读失败（T27 实测，见 3.5）：后台层被结束，安全层保留。
- PCI BAR 后端驱动重启后新块与旧持有者的块重叠（T28 实测的缺陷，**已修复**，第 75、88 轮回归通过，见 3.7）。
  修复后仍有的局限：日志整体丢失、某条目两份副本都损坏、或日志为旧版格式时，旧持有者占的块不可知，按空闲处理，仍可能重叠。
- **仍然没有实测：** 真实内核条件下的映射表读失败；PCI BAR 后端下 arena 日志槽位占满（池容量先于槽位限制）；
  驱动本体在 ASan 下运行（QNX 8.0 SDK 的 ASan 运行库在资源管理器收到第一条消息时自身 SIGSEGV，见 3.8；UBSan 已跑关键测试）；
  真正的旧版驱动写出的带条目旧日志的升级路径（见 3.7）。

### 3.4 日志槽位占满（T24、T25 实测）

槽位：权重 64 个（按进程共用，同一进程的多个连接共用一个），arena 128 个（每个 arena 一个）。
旧代条目也占槽位，直到被清除。无空槽时驱动**在建块之前**拒绝请求，返回 `EAGAIN`，并写 slog2 审计
（`JOURNAL: no free weights slot` 或 `JOURNAL: no free arena slot`），这样每个持有都有日志记录。

| 项目 | 实测结果 |
|---|---|
| 权重槽位（T24） | 同时 66 个不同进程映射权重：64 个成功，2 个得 `EAGAIN`，审计恰好 2 条；持有者退出后再映射成功 |
| 同代 arena（T24） | 想开 130 个后台 arena：64 个成功，66 个得 `ENOSPC`，**没有** JOURNAL 审计。原因是驱动 arena 表上限 `AIMEM_MAX_ARENAS`=64，同一代内 128 个 arena 槽位用不满 |
| 旧代累计占满 arena 槽位（T25） | 三代驱动：每代 64 个安全层持有者，后两代开头各 `kill -9` 一次驱动。第 3 代读回 128 条旧条目（`legacy_safety`=268435456，`holders`=128）。后台层、安全层新建 arena 都得 `EAGAIN`，审计恰好 2 条；权重映射仍成功（权重槽位独立）。结束一个旧持有者后 `cleared`=1，`holders`=127，新建 arena 成功 |

另外两个后端（饱和修复之后，证据 `T24_run62/63.log`、`T25_run62/63.log`）：

| 后端 | T24 权重 | T24 同代 arena | T25 旧代累计 |
|---|---|---|---|
| 类型化内存 `/below4G`（第 62 轮） | 64 成功，2 个 `EAGAIN`，审计 2 条，归还后成功 | 64 成功，66 个 `ENOSPC`，无 JOURNAL 审计 | 第 3 代读回 128 条（`legacy_safety`=268435456），新建 arena 得 `EAGAIN`，审计 2 条，结束一个旧持有者后成功 |
| PCI BAR `ivshmem`（第 63 轮） | 同上（64 / 2 / 2 条审计） | 48 成功，82 个 `ENOMEM`，无 JOURNAL 审计 | **没有走到槽位占满**：第 1 代建成 56 个，重启后读回 56 条（`legacy_safety`=117440512），池 `free=0 MiB`，第 2、3 代新建 arena 全部 `ENOMEM`，无 `no free arena slot` 审计；结束一个旧持有者后成功 |

PCI BAR 后端的 arena 总数受 BAR 内块数限制（该配置 64 块，上限 `AIMEM_MAX_ARENAS`=64），小于 128 个 arena 槽位，
所以在这个后端上日志槽位不会先于池容量耗尽；旧持有者的占用仍计入账目，池满时新请求被拒绝（`ENOMEM`），没有出现"有占用没记录"。

含义：槽位被安全层旧持有者占满的情况只会在驱动连续多次崩溃、旧持有者又都不退出时出现。
这时新请求被拒绝，不会出现"有占用没记录"。要恢复，需要旧持有者退出，或者人工结束它们。

### 3.5 整机重启后的日志（T26、T26c，已实测）

日志对象 `/dev/shmem/aimem_journal` 是内存里的共享内存对象，**预期**随系统重启消失。

**先前"重启后 ssh 超时"的根因（已查清）：** 命令用错。`use shutdown` 显示 `-b  Shut down but do not reboot (equivalent to "-S system")`，
即 `shutdown -b` 是关机不重启；默认（不带 `-b`）才是 reboot。用 `scripts/qnx_vm_start.sh` 启动的虚拟机带有 QEMU 监视器套接字和 `cpu_reset` 日志，
`T26c_run61.log` C 段记录：`shutdown -b` 之后 20 s 宿主侧 ssh 仍为 `Connection timed out during banner exchange`，
QEMU 复位计数不变（40 → 40），监视器 `info status` 为 `running`；再用监视器 `system_reset` 后客户机正常启动，复位计数 +8（计数是日志里 `CPU Reset` 的行数，一次整机复位增加 8 行，具体构成没有细查），ssh 几秒内恢复。
不带 `-b` 的 `shutdown`：复位计数 32 → 40，ssh 恢复。已排除的因素：QEMU 命令行没有 `-no-reboot`，也不是快照模式（`-drive` 无 `snapshot=on`，`/data` 写入重启后保留）；
端口转发 `hostfwd=tcp:127.0.0.1:2222-10.0.2.15:22` 正确；`qnxssh` 助手已用 `UserKnownHostsFile=/dev/null`、未用 ControlMaster，不受旧连接和 known_hosts 影响；
复位后控制台显示 Networking、sshd 都由启动脚本重新启动（`ifconfig` 设置静态地址 10.0.2.15），不依赖首次启动脚本。
旧文档里"`shutdown -b` 后客户机几秒内重启到 Startup complete"是把第一次启动的控制台输出误读成重启，已更正。

**客户机内重启（`shutdown`，第 61、62、63 轮，三个后端各一次）：** 驱动运行、后台与安全层持有者都在时直接重启：
重启后 `/dev/shmem` 只有 `pci`、`slogger2`，没有 `aimem_journal`；旧持有者进程不在；`/data` 标记文件保留；
驱动启动报 `journal: created new`，`holders`=0，`legacy_*`=0，账目为 0。三个后端一致。
**仅 `kill -9` 驱动（不重启客户机）：** 日志文件保留（221328 字节，修复前的旧格式；修复后为 224400 字节，`cksum` 前后相同），驱动重启读回 2 条
（`legacy_bg`=8 MiB、`legacy_safety`=16 MiB），宽限期后后台持有者被结束（`killed`=1），安全层持有者保留。三个后端一致。

早先几次实测情况：

- 冷重启（停止 QEMU 进程再用 `scripts/run_qemu_ivshmem.sh start` 启动）：`/dev/shmem` 里没有 `aimem_journal`，
  重启前留下的两个持有者进程也不存在；驱动启动报 `journal: created new`，`holders`=0，账目为 0。
  `/data` 上的文件（含重启前写入的标记文件）保留。
  这是新的虚拟机进程，对象消失本来就是预期，不能说明客户机内重启的行为。
- `shutdown -b`（`T26_run59`、`T26_run60`，当时误当作重启）：重启前日志存在（221328 字节，头部 `total_bytes` 为 8 MiB 与 16 MiB，说明有两个持有者的记录）。
  命令后客户机没有复位，SSH 一直超时（`Connection timed out during banner exchange`，先后等了约 7 分钟和 150 s），所以没能检查 `/dev/shmem`。
  原因见上：`-b` 是关机不重启。这两次**不是**重启实测，重启结果以上面的 T26c 为准。
- `T26_run59.log` 里的两个持有者因为脚本没有等驱动就绪而启动失败（`aimem_open: No such file or directory`），
  那一次重启前的日志内容来自更早的测试；`T26_run60.log` 修正了脚本，两个持有者都建立成功。

**3.7 修复后的复测（第 79/80/81 轮，`T26c_run79/80/81.log`，系统内存 / `/below4G` / PCI BAR）：** 结果与第 61–63 轮一致；日志文件大小变为 224400 字节（新条目布局）。
PCI BAR 后端在 kill -9 重启后驱动占用 20/48 块，宽限期后台层旧持有者被结束、其 4 块释放，变为 16/48。

**PCI BAR 后端整机重启（T26d，`tests/t26d_pcibar_reboot.sh`，配置 `aimem_pcibar.conf`）：** 驱动运行、后台层 8 MiB 与安全层 16 MiB 持有者（均写 `0x5A`）都在时重启客户机；
`ivshmem` 内容在宿主侧读 `/dev/shm/aimem_ivshmem` 统计（`tests/bar_scan.py`，128 MiB，按 4 KiB 页）。

| 阶段 | 第 83 轮：`scripts/qnx_vm_reboot.sh`（`shutdown`，不带 `-b`） | 第 84 轮对照：QEMU 监视器 `system_reset` |
|---|---|---|
| 重启前 | 20/48 块，非零页 14336（全部 `0x5A`） | 同左 |
| 复位计数 | 160 → 168，ssh 约 7 s 恢复 | 168 → 176 |
| 重启后、驱动启动前 | `/dev/shmem` 只有 `pci`、`slogger2`，无日志；旧持有者与驱动进程都不在；非零页 **8192** | 同左，但非零页 **14336**（内容全部保留） |
| 驱动启动后 | `journal: created new`；`pci-bar: 0 blocks quarantined for surviving old holders, 48 zeroed and free`；`holders=0`，账目 0；非零页 8192 | 同左；非零页 14336 → **8192** |
| 新驱动可用 | 后台层新建 8 MiB arena 成功 | 同左 |

解释：客户机复位本身不清 `ivshmem`（第 84 轮复位后内容完整保留）。第 83 轮少掉的 6144 页（24 MiB）正好是两个持有者的 arena：
正常关机流程结束了持有者，驱动在释放时清零了这些块。两轮驱动启动后都剩 8192 个非零页（32 MiB，均为 `0x5A`）。【推测/需验证】这是 BAR 中本配置不使用的后 32 MiB（`aimem_pcibar.conf` 只用 48 块 = 96 MiB，BAR 为 128 MiB），
由此前用 64 块配置（`aimem_slots_pcibar.conf`）的测试写入，驱动不会清零池以外的区域；本轮没有按地址区分。
日志随重启消失，所以新驱动没有可隔离的旧条目，全部 48 块清零后放回池；旧持有者进程同时消失，不存在重叠的对象。

对恢复逻辑的影响：如果日志在重启后消失，旧持有者进程也同时消失，账目为 0 是正确的，驱动按新建日志启动。
如果日志对象被保留而进程已经不在，条目会按 `identity=absent` 清除（T22 的 E 持有者）。两种情况下都不会误杀进程。

**映射表读失败（T27，已在目标机上实测）。** 驱动里读失败的来源是 `devctl(DCMD_PROC_MAPINFO)` 返回错误、返回条数超过缓冲区，或内存不足
（`facts_collect`），此时记 `RM_ERROR` 并写 `RECOVERY: pid=... map table read failed, treated as holding`，按"仍持有"处理。
真实内核读取失败没有办法构造，所以用故障注入：`make devm-aimem-fi` 以 `-DAIMEM_FAULT_INJECT` 构建（输出 `build/x86_64/devm-aimem-fi`），
`facts_collect` 里 `#ifdef` 隔离的一小段代码，在环境变量 `AIMEM_TEST_MAPFAIL=<pid>` 命中时让该 pid 的第一次 `DCMD_PROC_MAPINFO` 返回 `EIO`。
第 68 轮（`T27_run68.log`，`tests/t27_mapfail.sh`），每段都是第 1 代驱动建持有者、`kill -9`、带变量启动第 2 代：

| 分段 | 实测 |
|---|---|
| A 后台层持有者读失败 | 宽限期内 `decision=WAIT ... maps=error`，宽限期后 `decision=KILL ... maps=error note=sigkill-confirmed-gone`，进程被结束；同代安全层持有者（未注入）`KEEP maps=holds`，存活 |
| B 安全层持有者读失败 | `decision=KEEP ... maps=error` 共 6 条（首次加 5 次复查），对该 pid 没有任何 `KILL`，进程在宽限期后仍存活，每次读失败都写 `map table read failed, treated as holding`；同代后台层持有者（未注入）被结束，`maps=holds` |
| D 对照：默认构建带同样变量 | 变量被忽略：驱动日志没有 `FAULT-INJECT`，审计 `maps=holds`，后台层按正常路径被结束 |

默认构建不含注入代码：`devm-aimem` 的 sha256 与加注入代码之前的构建相同（`968a5da2fc067cabaf6fb3d0093c7e1e72e37cd02695421568dbca5074f33f0c`），
字符串表里没有 `AIMEM_TEST_MAPFAIL`/`FAULT-INJECT`，反汇编指令序列与注入前一致（`docs/evidence/build_compare_run64.log`）；默认构建全量回归第 69 轮 23/23。
第 67 轮是第一次运行，B 段判定为失败，原因都在测试脚本一侧：注入提示行被 stdout 刷新截断，使判定里的字符串匹配落空；
脚本用 `slay -f devm-aimem` 结束驱动，匹配不到进程名为 `devm-aimem-fi` 的注入版驱动，旧一代驱动残留（5 个）。已改为单次 `write` 输出提示、`kill_drv` 同时结束两个名字并要求残留数为 0，
第 68 轮 3 段全过。第 67 轮证据保留，不作为结论依据。
**这验证的是读失败发生之后驱动的反应；真实内核在什么条件下会让该读取失败，没有构造出来。**

### 3.6 `proc_start_time` 与 `drop_abilities`

驱动在 `drop_abilities`（放弃 spawn、fork、mem_phys、io、interrupt、pathspace、setuid 等）之后才接受连接，
每个连接建立时读取客户端的 `/proc/<pid>/as`（`DCMD_PROC_INFO`）取启动时间，读不到就拒绝该连接。
代码顺序（`src/devm_aimem.c`）：`drop_abilities()` 与自检之后才进入 `dispatch_block` 循环，所以连接建立时的读取都发生在能力放弃之后。
实测：能力放弃之后读取其他进程（uid 1001、1002 的客户端，驱动是 root）的 `/proc/<pid>/as` 可用。证据：
第 51-56 轮所有客户端连接都成功，`docs/evidence` 里没有 `OPEN: cannot read start time` 审计；
T22 里恢复线程每秒一次的复查（`recheck#1` 至 `recheck#5`，在驱动启动 1 s 之后，也就是能力放弃之后）
读取旧持有者的启动时间与映射表，得到 `identity=match`、`maps=hold`，持有者退出后得到 `identity=absent`（`T22_run56.log`）。
没有观察到被拒绝的情形，也没有对比"能力放弃之前"的行为。

### 3.7 PCI BAR 后端：驱动 `kill -9` 重启后块重叠（T28 实测的缺陷，已修复）

**状态：已修复（完整方案：日志记录 BAR 块序号 + 重启后隔离），详细记录见 `docs/FIX_3_7_REPORT.md`。** 下面先给修复与回归结果，再保留修复前的分析原文。

**修复内容：** `jnl_entry_t` 新增 `uint64_t blockmap`（bit i 表示 BAR 块 i），条目 576 → 584 字节，`JNL_VERSION` 1 → 2，日志文件 221328 → 224400 字节。
`pcibar_init` 不再清零，启动时先把全部 BAR 块标记为占用；日志解码后 `pcibar_settle` 把仍存活的旧条目声明的块标记为隔离（`dev_old`，不清零、不分配），其余清零放回池；
旧持有者被清除（映射消失或被结束）时 `old_entry_clear` 把它的块清零释放，若其他存活旧条目也声明了该块则继续隔离。系统内存与类型化内存后端 `blockmap` 恒为 0，行为不变。

**回归结果：**

| 项目 | 修复前（第 64/65 轮） | 修复后（第 75 轮；第 88 轮 UBSan 版相同） |
|---|---|---|
| N1 与存活 S1 物理地址相交块数 `ov_s1_phys` | 4 | 0 |
| S1 数据损坏事件 `s1_corrupt_lines` | 1 | 0 |
| S1 读到 N1 数据 `s1_saw_n1_data` | 1（第 65 轮） | 0 |
| 第 2 代驱动启动 | 全部块清零 | `pci-bar: 8 blocks quarantined for surviving old holders, 56 zeroed and free` |
| S1 结束后 | — | 其 4 块清零放回池（占用 12 → 8 块），有 `PCI BAR block N released after old holder ... cleared` 审计 |

三后端全量回归（第 76/77/78 轮）T00–T23 各 23/23；T24、T25 与修复前数值相同；T27 三后端 a=1 b=1 d=1；T26c（第 79–81 轮）三后端结果与修复前一致；
属性测试 34 项（普通与 ASan+UBSan 构建）通过。第 73、74 轮 T28 的 FAIL 是脚本采样时机问题（见 `FIX_3_7_REPORT.md`），不是驱动缺陷。

**旧版日志（`JNL_VERSION`=1）的兼容行为（T29 第 82 轮实测）：** 驱动按文件大小判断，221328 字节的旧文件被重建为新格式，`journal_lost=1(unacked)`，再次重启不重复累加。
旧文件里的条目不会被读回，对应持有者不计入账目、不会被结束，占用的 PCI BAR 块按空闲处理。
**未测：** 真正的旧版驱动写出、带有效条目的旧文件，以及升级时仍有旧持有者存活的情形。

**修复后仍有的局限：** 日志整体丢失、条目两份副本都损坏、旧版日志三种情况下，块序号不可知，仍可能重叠；`blockmap` 上限 64 块（= `AIMEM_MAX_ARENAS`）。

---

以下为修复前的分析（第 64/65 轮），保留原文：

**构造的情形：** 账目有余量，但块仍被旧持有者占用，且新驱动的 `dev_used` 已全部清零。`tests/t28_pcibar_realloc.sh`，配置 `aimem_slots_pcibar.conf`（`ivshmem` BAR2，128 MiB，块 2 MiB，64 块）：
第 1 代驱动先建安全层持有者 S1（8 MiB）再建后台层持有者 B1（8 MiB）；`kill -9` 驱动；第 2 代启动；再建新的安全层 N1 与后台层 N2（各 8 MiB）。
持有者 `tests/t28_holder.c` 用 `mem_offset64` 取每个块的物理地址，用 `/proc/self/as` 的 `DCMD_PROC_MAPINFO` 取映射对象的 `dev:ino`，并每秒校验自己写入的内容。
`tests/t28_jdump.c` 只读转储日志条目。证据：`T28_run64.log`、`T28_run65.log`（第 65 轮增加 `mapinfo_offset` 与"内容来源变化"打印）。

**结果（第 65 轮，第 64 轮相同）：**

| 项目 | 实测 |
|---|---|
| 重启前 | `16/64 blocks in use`（前 8 块是安全模型的预留工作区，S1 占块 8–11，B1 占块 12–15）；日志两条，记录了 S1、B1 各自的 `dev:ino` |
| 重启后立即 | `8/64 blocks in use`（只有预留工作区）；`pool free=104 MiB`，`recovery legacy_safety=8388608`；日志只剩 S1 的一条（B1 已在宽限期内被结束，`killed=1`） |
| N1（安全层）拿到的块 | 物理地址 `0xf1000000 0xf1200000 0xf1400000 0xf1600000`，**与仍存活的 S1 的块完全相同**；`dev:ino` 不同（新驱动重新建了对象），日志里 S1 的旧 `dev:ino` 与 N1 的新 `dev:ino` 没有交集，因此"按 `dev:ino` 判断"看不出重叠 |
| N2（后台层）拿到的块 | 物理地址 `0xf1800000` 起的 4 块，与 B1 原来的相同；B1 此时已被结束，没有活着的持有者受影响 |
| S1 的数据 | 重启后第一次校验（t=8 s）全部变为 0（新驱动启动时对全部 BAR 块清零）；N1 建立后 S1 读到的内容来源变为 N1 的 tag（`got=0x4e00…`）；N1 退出、块被清零后又变回 0 |
| N1 的数据 | 全程完整（它是后写入的一方） |

**为什么没有任何保护（代码位置，`src/devm_aimem.c`）：**
- `block_create`（l.612–）：PCI BAR 路径按序号取第一个 `dev_used[i]` 为假的块（l.617–618）。
- `pcibar_init`（l.2104–）：每次启动都为每个 BAR 块重新 `shm_open` + `SHMCTL_PHYS` 建新对象，`memset(p, 0, …)` 清零（l.2135），`dev_used[i] = false`（l.2139）。
  内核允许对同一段物理地址再建对象，也允许它被另一个进程已映射的旧对象同时映射，没有报错。
- 重启恢复只按字节记账（`legacy_safety`、`legacy_bg`），并用旧 `dev:ino` 判断旧持有者是否还映射着旧对象；它不知道旧持有者占的是哪几个块，也没有把这些块从 `dev_used` 中排除。
  账目挡得住"总量超出"，挡不住"同一块发给两个人"：本次测试里池还有 104 MiB 空闲，账目放行是对的，块的选择才是错的。
- 因为 `procfs_mapinfo.offset` 实测为 0（`mapinfo_offset=0x0`），驱动无法从旧持有者的映射表直接读出它占的物理块。**【推测/需验证】** `DCMD_PROC_PAGEDATA` 是否能给出物理地址，没有试。

**影响：** 只有 PCI BAR 后端。系统内存与类型化内存后端的块是新建的匿名对象，重启后旧块不会再发给别人。
在 PCI BAR 后端上，驱动重启后只要还有存活的旧持有者（安全层持有者不会被结束），新持有者（任何层级）就会按序号拿到同一物理块：互相能读到对方的数据，互相能覆盖。
另外新驱动启动时的清零会直接清掉存活的安全层持有者的数据。T17（第 63 轮，PCI BAR 后端通过）只检查旧映射仍可读写、重启后能重连并新建 arena，没有检查新旧块是否重叠，所以它的通过与本缺陷不矛盾。

**建议修法（未实施，需要你决定）：**
1. 让日志记录 BAR 块序号（`jnl_entry_t` 加字段并提升日志版本；`jnl_obj_t` 目前被 `_Static_assert` 固定为 16 字节）。重启恢复时，对每个仍存活的旧条目，把对应序号的 `dev_used` 置真（隔离），
   旧持有者被清除或结束之后再清零并释放。
2. `pcibar_init` 不再对全部块无条件清零：先读日志，被旧条目占用的块跳过，释放时再清零。
3. 没有日志字段时的保守替代：PCI BAR 后端启动时只要日志里存在存活的旧 arena 条目，就拒绝所有新 arena 分配（`EAGAIN`）直到旧持有者全部清除。安全，但会让安全层新请求等到旧安全层持有者退出。
修完之后用 `tests/t28_pcibar_realloc.sh` 回归：N1/N2 的物理地址与存活的 S1 不得相交，S1 数据不得变化。

### 3.8 加固构建与 sanitizer（第 64–69 轮，驱动本体第 85–88 轮）

- `make hardened`：`-fstack-protector-strong -D_FORTIFY_SOURCE=2 -Wformat=2 -Wformat-security -Warray-bounds`，qcc 零警告。第 66 轮换入 `/data/devm-aimem` 后 T00–T23 23/23，T24、T25、T26c 通过；跑完已换回默认构建（cksum 对照）。
  默认构建本来就有 `__stack_chk_*` 引用（相同的 59 处），加固版新增的可见变化是 `__printf_chk`、`__fprintf_chk`、`__snprintf_chk`。
- `-fsanitize=address/undefined`：编译通过，链接要显式加 `-lasan`/`-lubsan`。目标机上 UBSan 小程序可运行；ASan 小程序报 `This sanitizer needs at least 3G of RAM` 后退出（虚拟机 2047 MB）。
- **驱动本体（第 85–88 轮，`docs/evidence/san_driver_run85.log`）：** `scripts/qnx_vm_start.sh` 新增 `QNX_VM_MEM`（默认 2048 不变），以 4096 MiB 启动虚拟机。
  - `make devm-aimem-san`（`-fsanitize=address,undefined -lasan -lubsan`）构建成功、零警告。目标机上必须用 `on -ad` 关闭 ASLR 才能启动；
    驱动初始化完成、打印 ready，但第一次访问 `/dev/aimem` 时 ASan 报 `DEADLYSIGNAL` / `nested bug in the same thread`，进程退出。
    dumper 的 core 经 SDK gdb 与 addr2line 定位：主线程在 `__asan::Allocator::QuarantineChunk` → `__asan::GetCurrentThread()`（`asan_thread.cpp:441`）处 SIGSEGV。
    不含驱动代码的最小资源管理器在 ASan 下同样崩溃（3 种模式全部崩溃，关闭隔离区也一样），只加 UBSan 时正常。
    **结论：阻塞在 QNX 8.0 SDK 的 ASan 运行库与资源管理器消息处理，不是驱动缺陷；驱动在 ASan 下没有跑成任何测试。**
  - `make devm-aimem-ubsan`（只加 `-fsanitize=undefined -lubsan`，2033 个检查调用点）：临时换入 `/data/devm-aimem`，
    T00–T23 PCI BAR 23/23（第 86 轮）、系统内存 23/23（第 87 轮）、T28 PASS（第 88 轮），全部日志中 `runtime error` 0 条；跑完换回原驱动（cksum 前后一致）。
    驱动内部没有另做故意触发的阴性对照，UBSan 运行库能在目标机报错的依据是第 69 轮小程序。

## 4. 重启与恢复

- 模型在配置里声明（`[model NAME]` 段）。驱动在 `/dev/aimem` 出现**之前**把它们加载好，
  所以客户端不会连上一个没有模型的驱动。
  这项修改之前，客户端会在模型登记前约 0.5 s 重连成功，然后得到 `ENOENT`（`tests/d8_run1.log` 对比 `tests/d8_run3.log`）。
- `libaimem`：`aimem_reconnect()` 重新打开会话，并把旧 arena 标为孤儿（仍可用，但不再受管控、不能再增长）。
  之后应用重新映射权重、解除旧映射，数据搬完后销毁孤儿 arena。
- 实测这个顺序：重连并重新映射第一次就成功，校验和相同；空闲内存回到起始值（1767 -> 1768 MiB）。
- **重启后的恢复（见 3.2）与客户端重连是两件事。** 驱动启动后，日志里的旧持有者按层级处理：后台层持有者要么在宽限期内
  自己释放旧对象（例如 `d8_client` 重连、重映射并建立新 arena 后，旧映射解除，条目被 `CLEAR`），要么宽限期后被结束；
  安全层持有者不结束。应用层要做的事不变：`aimem_ping()` 返回 `EBADF` 就 `aimem_reconnect()`，尽快搬走旧 arena，
  这样才不会在宽限期后被驱动结束。
- T17 实测：驱动被 `kill -9` 后，`d8_client` 的旧权重和旧 arena 仍可读写，重启后重连、重映射成功（第 51-55 轮均通过）。
  T22 的 C（`d8_client`，配合型）在恢复流程里没有被结束，日志含 `reconnected` 与 `new arena: OK`。
- 自动重启驱动是系统监督进程（例如 SLM）的事。SLM 配置示例是可选任务（X 列表）。

## 5. Bad configuration
- Unknown key, bad value, missing model file, or reservations larger than the pool: the driver
  refuses to start (fail closed) instead of running with defaults.
- Missing configuration file: built-in defaults that allow only root.

## 6. Privileges
- After start-up the driver denies and locks spawn, fork, mem_phys, io, interrupt, pathspace, setuid.
- A self-test then calls `posix_spawn`, a physical-memory `mmap`, and `ThreadCtl(IO_LEVEL)`;
  all must fail with `EPERM`, otherwise the driver exits.

## 7. Known limits
- One dispatch thread plus one background thread; requests are serialised by one mutex.
- The weight vault is allocated in full at start-up (`vault_mb`), even if models use less.
- `grace_ms` bounds the wait of a safety request beyond its reservation, not the allocation time
  of new blocks for such a burst (measured 50-110 ms for 16-48 MiB in this VM).

## 8. A client hoards handles or mappings
QNX counts every shared-memory handle that was created and not yet consumed against the creator's
`RLIMIT_SHM_HANDLES_NP` (QNX 8.0 C Library Reference, `shm_create_handle()`: `EAGAIN`; default 50). A client that
asks and never maps could once use up the driver's slots and starve everybody, the safety tier included.
- **Weights** no longer use handles. The client looks the model up (`DCMD_AIMEM_MAP_WEIGHTS`, which only marks the
  connection as authorised) and calls `mmap()` on `/dev/aimem`; `io_mmap()` answers with the vault object and the
  model's subrange (enhanced `_IO_MMAP` reply, "Handling mmap() messages" in Writing a Resource Manager). Each mapping is
  checked: same process as the connection (`msg->i.info.pid`), model looked up on this connection, read-only, within the
  model. T21: 4000 lookups never mapped, none refused; one connection remapped 200 times.
- **Arena blocks** keep single-use handles. Every block handle is charged to the client's memory budget, so unused
  handles are bounded by memory, and when a block is taken back `shm_revoke()` destroys its unused handle and returns the
  slot (official: "Any unused handles given to the recipient for that object are destroyed"; measured: closing alone
  does not, `tests/p3_handle_revoke_probe.log`). T21: one live connection left 4800 unused block handles behind, above
  the driver's limit of 4096, without a single refusal.
- **Why not blocks via `mmap()` as well:** the mapping is built after the driver's reply. A `shm_revoke()` between the two
  misses it: 4882 of 5000 mappings survived an immediate revoke (`tests/p3_mmap_ext_race.log`). A client could keep
  memory the driver has already counted as free, or (PCI BAR backend) see the next client's data. Weights are never
  revoked, so the race does not apply to them.
