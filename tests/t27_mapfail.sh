#!/bin/sh
# T27 映射表读取失败（maps=error）故障注入（目标机上运行）：sh /data/t27_mapfail.sh <run号>
# 使用 -DAIMEM_FAULT_INJECT 构建的 /data/devm-aimem-fi：环境变量 AIMEM_TEST_MAPFAIL=<pid> 让驱动对该 pid 的
# DCMD_PROC_MAPINFO 读取返回失败（走 RM_ERROR 路径）。每个分段都是：第 1 代驱动 -> 建持有者 -> kill -9 驱动 ->
# 第 2 代驱动（带注入变量）-> 宽限期后观察。
#   A 段：注入后台层持有者   期望：宽限期后因读失败被 SIGKILL，审计 decision=KILL maps=error；安全层持有者不受影响
#   B 段：注入安全层持有者   期望：读失败时 KEEP，进程不被结束，审计 decision=KEEP maps=error
#   D 段：对照，默认构建 /data/devm-aimem 带同样的环境变量 期望：变量被忽略，无 FAULT-INJECT 输出，审计 maps=holds
# 依赖：devm-aimem-fi devm-aimem aimem_demo aimemctl，配置 A_CONF（默认 /data/aimem.conf，系统内存后端）。
D=/data
E=$D/evidence
RUN=${1:?need run}
A_CONF=${A_CONF:-$D/aimem.conf}
L=$E/T27_run$RUN.log
T=/tmp/t27
mkdir -p $E $T
cd $D
# slay 按进程名精确匹配：必须分别指定 devm-aimem 与 devm-aimem-fi，否则注入版驱动不会被结束
kill_drv() { slay -9 -f devm-aimem-fi 2>/dev/null; slay -9 -f devm-aimem 2>/dev/null; sleep 1; }
ndrv() { pidin ar 2>/dev/null | grep -c "[d]evm-aimem"; }
stop_all() { slay -9 -f aimem_demo 2>/dev/null; kill_drv; }
# $1=代号 $2=驱动二进制 $3=注入变量值（空表示不设置）
start_driver() {
    if [ -n "$3" ]; then
        AIMEM_TEST_MAPFAIL=$3 $2 -c $A_CONF > $E/T27_driver_$1_run$RUN.log 2>&1 &
    else
        $2 -c $A_CONF > $E/T27_driver_$1_run$RUN.log 2>&1 &
    fi
    sleep 2.5
}
# 建一对旧持有者：后台层 BG（8 MiB）与安全层 SF（8 MiB）；pid 写入全局 BG / SF
make_holders() {   # $1 = 分段名
    on -u 1001:1001 -p 10r ./aimem_demo stubborn 8 150 > $T/$1_bg.out 2>&1 &
    on -u 1002:1002 -p 60f ./aimem_demo stubborn 8 150 safety > $T/$1_sf.out 2>&1 &
    sleep 3
    BG=$(sed -n 's/^\[stubborn \([0-9]*\)\] tier=0 holds.*/\1/p' $T/$1_bg.out | head -1)
    SF=$(sed -n 's/^\[stubborn \([0-9]*\)\] tier=1 holds.*/\1/p' $T/$1_sf.out | head -1)
    echo "持有者: 后台层 pid=$BG ($(cat $T/$1_bg.out | head -1))  安全层 pid=$SF ($(cat $T/$1_sf.out | head -1))" >> $L
}
alive() { kill -0 $1 2>/dev/null && echo 1 || echo 0; }
aud() { slog2info 2>/dev/null | grep "RECOVERY" | grep "pid=$1 " | sed 's/^.*RECOVERY/RECOVERY/'; }
# 一个分段：$1=分段名 $2=第 2 代驱动 $3=注入目标（bg|sf|none）
segment() {
    SEG=$1; DRV2=$2; TARGET=$3
    echo "## $SEG 段：第 2 代驱动=$DRV2 注入目标=$TARGET" >> $L
    stop_all
    rm -f /dev/shmem/aimem_journal
    start_driver ${SEG}1 ./devm-aimem-fi ""
    make_holders $SEG
    kill_drv
    LEFT=$(ndrv)
    echo "第 1 代驱动已 kill -9，残留驱动进程数=$LEFT（必须为 0）" >> $L
    VAL=""
    [ "$TARGET" = bg ] && VAL=$BG
    [ "$TARGET" = sf ] && VAL=$SF
    [ "$TARGET" = ctl ] && VAL=$BG   # 对照：默认构建带变量
    echo "第 2 代启动，AIMEM_TEST_MAPFAIL=${VAL:-<未设置>}" >> $L
    start_driver ${SEG}2 $DRV2 "$VAL"
    sleep 10
    BGA=$(alive $BG); SFA=$(alive $SF)
    echo "宽限期后（约 12 s）：后台层 pid=$BG 存活=$BGA；安全层 pid=$SF 存活=$SFA" >> $L
    echo "--- 驱动日志（第 2 代）中的注入提示" >> $L
    grep -E 'FAULT-INJECT|journal' $E/T27_driver_${SEG}2_run$RUN.log >> $L
    echo "--- 审计：后台层 pid=$BG" >> $L; aud $BG >> $L
    echo "--- 审计：安全层 pid=$SF" >> $L; aud $SF >> $L
    echo "--- aimemctl status（recovery 行）" >> $L; ./aimemctl status 2>&1 | grep -E '^recovery|^pool' >> $L
    echo >> $L
}
{ echo "# T27: 映射表读取失败（maps=error）故障注入"; echo "配置: $A_CONF"; uname -a; date; echo;
  echo "注入标记字符串计数（grep -c AIMEM_TEST_MAPFAIL）：devm-aimem-fi=$(grep -c AIMEM_TEST_MAPFAIL ./devm-aimem-fi) 默认 devm-aimem=$(grep -c AIMEM_TEST_MAPFAIL ./devm-aimem)"; echo; } > $L

segment A ./devm-aimem-fi bg
A_LEFT=$LEFT; A_BG=$BG; A_SF=$SF; A_BGA=$BGA; A_SFA=$SFA
A_KILL_ERR=$(aud $A_BG | grep -c "decision=KILL.*maps=error")
A_LOGMARK=$(grep -c "FAULT-INJECT: DCMD_PROC_MAPINFO fails for pid=$A_BG" $E/T27_driver_A2_run$RUN.log)
A_SF_KEEP=$(aud $A_SF | grep -c "decision=KEEP.*maps=holds")

segment B ./devm-aimem-fi sf
B_LEFT=$LEFT; B_BG=$BG; B_SF=$SF; B_BGA=$BGA; B_SFA=$SFA
B_KEEP_ERR=$(aud $B_SF | grep -c "decision=KEEP.*maps=error")
B_SF_KILLED=$(aud $B_SF | grep -c "decision=KILL")
B_LOGMARK=$(grep -c "FAULT-INJECT: DCMD_PROC_MAPINFO fails for pid=$B_SF" $E/T27_driver_B2_run$RUN.log)

segment D ./devm-aimem ctl
D_LEFT=$LEFT; D_BG=$BG; D_SF=$SF; D_BGA=$BGA
D_KILL_HOLDS=$(aud $D_BG | grep -c "decision=KILL.*maps=holds")
D_ERR=$(aud $D_BG | grep -c "maps=error")
D_MARK=$(grep -c "FAULT-INJECT" $E/T27_driver_D2_run$RUN.log)
stop_all

A_OK=0; [ "$A_LEFT" = 0 ] && [ "$A_BGA" = 0 ] && [ "$A_KILL_ERR" -ge 1 ] && [ "$A_SFA" = 1 ] && [ "$A_LOGMARK" -ge 1 ] && A_OK=1
B_OK=0; [ "$B_LEFT" = 0 ] && [ "$B_SFA" = 1 ] && [ "$B_KEEP_ERR" -ge 1 ] && [ "$B_SF_KILLED" = 0 ] && [ "$B_LOGMARK" -ge 1 ] && B_OK=1
D_OK=0; [ "$D_LEFT" = 0 ] && [ "$D_BGA" = 0 ] && [ "$D_KILL_HOLDS" -ge 1 ] && [ "$D_ERR" = 0 ] && [ "$D_MARK" = 0 ] && D_OK=1
{
echo "## 判定"
echo "A（后台层读失败）: 后台层被结束=$([ "$A_BGA" = 0 ] && echo 是 || echo 否) 审计 KILL+maps=error 条数=$A_KILL_ERR 安全层仍存活=$A_SFA（其审计 KEEP+maps=holds 条数=$A_SF_KEEP） 驱动日志注入提示=$A_LOGMARK -> $A_OK"
echo "B（安全层读失败）: 安全层仍存活=$B_SFA 审计 KEEP+maps=error 条数=$B_KEEP_ERR 对安全层的 KILL 条数=$B_SF_KILLED 驱动日志注入提示=$B_LOGMARK -> $B_OK"
echo "D（对照，默认构建带同样变量）: 后台层被结束=$([ "$D_BGA" = 0 ] && echo 是 || echo 否) 审计 KILL+maps=holds 条数=$D_KILL_HOLDS maps=error 条数=$D_ERR 注入提示行数=$D_MARK -> $D_OK"
} >> $L
echo "### T27 SUMMARY a=$A_OK b=$B_OK d=$D_OK" | tee -a $L
[ $A_OK = 1 ] && [ $B_OK = 1 ] && [ $D_OK = 1 ]
