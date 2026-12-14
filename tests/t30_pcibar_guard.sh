#!/bin/sh
# T30 PCI BAR 日志损坏保护（目标机上运行）：sh /data/t30_pcibar_guard.sh <run号>
# 背景：日志整体丢失（两份头部都坏）、条目两份副本都损坏、日志是旧格式被整体重建，这三种情况下驱动不知道
#   旧持有者占了哪几个 BAR 块。PCI BAR 后端在 unattributed > 0 或日志丢失未确认时拒绝新 arena 块分配（EAGAIN）。
# 模式由 A_CONF 决定：
#   含 pci_device 的配置（PCI BAR 后端）：场景 b / c / old，验证保护生效、审计限频、权限、分步解除、解除后恢复；
#   其他配置（系统内存后端）：只跑 b / c，验证分配不被拒绝，且状态行没有任何 PCI BAR 字段（行为不变）。
# 每个场景：第 1 代驱动 + 存活持有者 S1（安全层 8 MiB）-> kill -9 驱动 -> 破坏日志 -> 第 2 代驱动 -> 检查。
# 依赖：t28_holder journal_poke aimemctl devm-aimem（/data）；DRV 可指定驱动二进制（如 UBSan 版）。
D=/data
E=$D/evidence
RUN=${1:?need run}
A_CONF=${A_CONF:-$D/aimem_slots_pcibar.conf}
DRV=${DRV:-$D/devm-aimem}
L=$E/T30_run$RUN.log
T=/tmp/t30
J=/dev/shmem/aimem_journal
BLK=2048
mkdir -p $E $T
cd $D
if grep -q '^pci_device' $A_CONF; then MODE=pcibar; SCENS="b c old"; else MODE=sysmem; SCENS="b c"; fi
stop_all() { slay -9 -f t28_holder 2>/dev/null; slay -f devm-aimem 2>/dev/null; slay -f devm-aimem-ubsan 2>/dev/null; sleep 1; }
start_driver() {   # $1 = 日志标签
    $DRV -c $A_CONF > $E/T30_driver_$1_run$RUN.log 2>&1 &
    n=0; while [ ! -e /dev/aimem ] && [ $n -lt 30 ]; do sleep 1; n=$((n+1)); done
    sleep 1
}
rvf() { grep '^recovery' /dev/aimem | sed -n "s/.* $1=\([0-9]*\).*/\1/p"; }   # recovery 行中的数值字段
used_of() { grep '^devm-aimem' /dev/aimem | sed -n 's/.*(\([0-9]*\)\/[0-9]* blocks in use).*/\1/p'; }   # PCI BAR 已占用块数
levelf() { grep '^level' /dev/aimem | awk '{print $2}'; }
slc() { slog2info 2>/dev/null | grep -c "$1"; }                                # slog2 中匹配行数
st() { echo "--- $1" >> $L; grep -E '^devm-aimem|^pool|^level|^recovery' /dev/aimem >> $L; ./aimemctl recovery >> $L 2>&1; }
# 尝试建 8 MiB 安全层 arena，持有 $2 秒；输出写 $T/$1.out；成功（出现 "arena 8 MiB"）返回 0，否则返回 1
try_alloc() {
    on -u 1002:1002 -p 60f ./t28_holder 4e 8 $BLK $2 > $T/$1.out 2>&1
    grep -q 'arena 8 MiB' $T/$1.out
}
refused_eagain() { grep -q 'arena FAILED: Resource temporarily unavailable' $T/$1.out; }
{ echo "# T30: PCI BAR 日志损坏保护"; echo "模式: $MODE  配置: $A_CONF  驱动: $DRV"; uname -a; date; echo; } > $L
TOTAL=0; PASSN=0
verdict() {   # $1=场景 $2=1/0 $3=说明
    TOTAL=$((TOTAL + 1)); [ "$2" = 1 ] && PASSN=$((PASSN + 1))
    echo "判定 $MODE/$1: $( [ "$2" = 1 ] && echo PASS || echo FAIL ) $3" | tee -a $L
}
scen() {   # $1 = b | c | old
    X=$1
    echo >> $L; echo "## 场景 $X（$MODE）" >> $L
    stop_all; rm -f $J
    start_driver G1_$X
    on -u 1002:1002 -p 60f ./t28_holder 51 8 $BLK 600 > $T/s1_$X.out 2>&1 &
    sleep 3
    S1P=$(grep -o 't28 [0-9]*' $T/s1_$X.out | head -1 | cut -d' ' -f2)
    echo "S1 pid=$S1P: $(head -1 $T/s1_$X.out)" >> $L
    slay -9 -f devm-aimem; slay -9 -f devm-aimem-ubsan 2>/dev/null; sleep 1
    case $X in
        b)   ./journal_poke b >> $L 2>&1 ;;
        c)   ./journal_poke c >> $L 2>&1 ;;
        old) dd if=/dev/zero of=$J bs=221328 count=1 2>/dev/null; echo "旧格式文件: $(ls -l $J | awk '{print $5}') 字节" >> $L ;;
    esac
    B_ACT=$(slc 'BARGUARD: ACTIVE'); B_DEF=$(slc 'workspace deferred')
    start_driver G2_$X
    grep -E 'arena backend|journal|pci-bar' $E/T30_driver_G2_${X}_run$RUN.log >> $L
    st "第 2 代启动后"
    ALIVE=0; [ -n "$S1P" ] && [ -d /proc/$S1P ] && ALIVE=1
    UNA=$(rvf unattributed); LUN=0; grep '^recovery' /dev/aimem | grep -q '(unacked)' && LUN=1
    case $X in b) TRIG=$([ "${UNA:-0}" -gt 0 ] && echo 1 || echo 0) ;; *) TRIG=$LUN ;; esac
    echo "S1 存活=$ALIVE  触发条件成立=$TRIG（unattributed=$UNA lost_unacked=$LUN）" >> $L
    if [ "$MODE" = sysmem ]; then
        # 系统内存后端：分配不被拒绝，状态行无 PCI BAR 字段，没有任何 BARGUARD 审计
        B_G=$(slc 'BARGUARD')
        try_alloc N1_$X 2; A_OK=$?
        NOF=$(grep '^recovery' /dev/aimem | grep -c 'bar_alloc_paused')
        A_G=$(slc 'BARGUARD')
        echo "新分配 rc=$A_OK（0=成功）  状态行 bar_alloc_paused 出现次数=$NOF  BARGUARD 审计增量=$((A_G - B_G))" >> $L
        cat $T/N1_$X.out >> $L
        S1C=$(grep -c CORRUPT $T/s1_$X.out)
        ok=0; [ $ALIVE = 1 ] && [ $TRIG = 1 ] && [ $A_OK = 0 ] && [ $NOF = 0 ] && [ $A_G = $B_G ] && [ $S1C = 0 ] && ok=1
        verdict $X $ok "alive=$ALIVE trig=$TRIG alloc_rc=$A_OK bar_field=$NOF guard_audit_delta=$((A_G - B_G)) s1_corrupt=$S1C"
        stop_all; return
    fi
    # ---- PCI BAR 后端 ----
    PAUSED0=$(rvf bar_alloc_paused)
    ACT=$(( $(slc 'BARGUARD: ACTIVE') - B_ACT ))
    DEF=$(( $(slc 'workspace deferred') - B_DEF ))
    BU=$(used_of)
    LV0=$(levelf)
    echo "bar_alloc_paused=$PAUSED0  ACTIVE 审计增量=$ACT  'workspace deferred' 审计行数=$DEF  level=$LV0" >> $L
    # 1) 新分配被拒绝
    try_alloc N1_$X 2; R1=$?
    refused_eagain N1_$X && E1=1 || E1=0
    echo "--- 新分配 N1（安全层 8 MiB）输出" >> $L; cat $T/N1_$X.out >> $L
    # 2) 审计限频：先静默 11 秒（越过启动时 manifest 延后预建块所写审计的 10 秒窗口），再连续 6 次，应只多 1 条审计
    sleep 11
    B_REF=$(rvf bar_refused); B_AU=$(slc 'new block refused')
    i=0; while [ $i -lt 6 ]; do try_alloc burst_$X 1; i=$((i + 1)); done
    A_REF=$(rvf bar_refused); A_AU=$(slc 'new block refused')
    D_REF=$((A_REF - B_REF)); D_AU=$((A_AU - B_AU))
    echo "连续 6 次申请：bar_refused 增量=$D_REF（应 >= 6）  审计增量=$D_AU（应 = 1，10 秒限频）" >> $L
    sleep 11
    try_alloc late_$X 1
    L_AU=$(( $(slc 'new block refused') - A_AU ))
    echo "再静默 11 秒后一次申请：审计增量=$L_AU（应 = 1）" >> $L
    # 3) 旧持有者数据完整
    S1C=$(grep -c CORRUPT $T/s1_$X.out)
    ALIVE2=0; [ -d /proc/$S1P ] && ALIVE2=1
    echo "S1 仍存活=$ALIVE2  CORRUPT 行数=$S1C" >> $L
    # 4) uid 1001 执行 clear-unattributed / ack 得 EACCES，状态不变，分配仍被拒绝
    DF=$T/deny_$X.out; : > $DF
    for op in clear-unattributed ack; do
        on -u 1001:1001 -p 10r ./aimemctl recovery $op >> $DF 2>&1
        echo "uid1001 recovery $op rc=$?" >> $DF
    done
    cat $DF >> $L
    DENY=0; [ "$(grep -c 'EACCES' $DF)" = 2 ] && [ "$(grep -c 'rc=1' $DF)" = 2 ] && DENY=1
    PAUSED1=$(rvf bar_alloc_paused)
    try_alloc N2_$X 1; R2=$?
    echo "EACCES 之后 bar_alloc_paused=$PAUSED1，申请 rc=$R2（1=仍被拒绝）" >> $L
    # 5) root 分步解除。运维前提：先确认旧持有者已退出（这里结束 S1），否则解除后其块会被清零重用
    LVC=n/a; { [ "$X" = c ] || [ "$X" = old ]; } && LVC=$(levelf)
    slay -9 -f t28_holder; sleep 1
    B_CL=$(slc 'BARGUARD: CLEARED')
    if [ "$X" = b ]; then FIRST=ack; SECOND=clear-unattributed; else FIRST=clear-unattributed; SECOND=ack; fi
    ./aimemctl recovery $FIRST >> $L 2>&1
    PAUSED2=$(rvf bar_alloc_paused)
    try_alloc N3_$X 1; R3=$?
    echo "root $FIRST 之后 bar_alloc_paused=$PAUSED2（应仍为 1），申请 rc=$R3（应为 1）" >> $L
    ./aimemctl recovery $SECOND >> $L 2>&1
    sleep 1
    PAUSED3=$(rvf bar_alloc_paused)
    AUSED=$(used_of)   # 解除后：未知块清零放回池，延后的预建块由 refill_reserved 补齐，占用块数应小于解除前
    CL=$(( $(slc 'BARGUARD: CLEARED') - B_CL ))
    LV3=$(levelf)
    st "root 完成 $FIRST + $SECOND 之后"
    try_alloc N4_$X 2; R4=$?
    echo "--- 解除后新分配 N4 输出" >> $L; cat $T/N4_$X.out >> $L
    echo "占用块数 解除前=$BU 解除后（N4 之前）=$AUSED  解除后 bar_alloc_paused=$PAUSED3  CLEARED 审计增量=$CL  申请 rc=$R4（应为 0）  level 解除前=$LVC 解除后=$LV3" >> $L
    ok=1
    [ $ALIVE = 1 ] && [ $ALIVE2 = 1 ] && [ $TRIG = 1 ] || ok=0
    [ "$PAUSED0" = 1 ] && [ $ACT -ge 1 ] && [ $DEF -ge 1 ] || ok=0
    [ $R1 = 1 ] && [ $E1 = 1 ] || ok=0
    [ $D_REF -ge 6 ] && [ $D_AU = 1 ] && [ $L_AU = 1 ] || ok=0
    [ $S1C = 0 ] || ok=0
    [ $DENY = 1 ] && [ "$PAUSED1" = 1 ] && [ $R2 = 1 ] || ok=0
    [ "$PAUSED2" = 1 ] && [ $R3 = 1 ] || ok=0
    [ "$PAUSED3" = 0 ] && [ $CL -ge 1 ] && [ $R4 = 0 ] || ok=0
    [ "${AUSED:-99}" -lt "${BU:-0}" ] || ok=0
    if [ "$X" = c ] || [ "$X" = old ]; then [ "$LVC" = critical ] && [ "$LV3" != critical ] || ok=0; fi
    verdict $X $ok "alive=$ALIVE/$ALIVE2 trig=$TRIG paused0=$PAUSED0 active=$ACT deferred=$DEF refused=$R1/eagain=$E1 d_ref=$D_REF d_audit=$D_AU/$L_AU s1_corrupt=$S1C deny=$DENY paused1=$PAUSED1 paused2=$PAUSED2 paused3=$PAUSED3 cleared=$CL used=$BU->$AUSED after_rc=$R4 level=$LVC->$LV3"
    stop_all
}
for X in $SCENS; do scen $X; done
rm -f $J
echo "### T30 SUMMARY mode=$MODE pass=$PASSN/$TOTAL" | tee -a $L
