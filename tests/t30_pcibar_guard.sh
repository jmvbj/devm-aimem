#!/bin/sh
# T30 PCI BAR journal-corruption protection (runs on the target): sh /data/t30_pcibar_guard.sh <run#>
# Background: in these three cases the driver does not know which BAR blocks the old holders used:
#   the whole journal is lost (both headers bad), both copies of an entry are corrupt, or an old-format journal was fully rebuilt. The PCI BAR backend refuses new arena block allocation (EAGAIN) while unattributed > 0 or a journal loss is unacknowledged.
# The mode depends on A_CONF:
#   a config with pci_device (PCI BAR backend): scenarios b / c / old, verifying the protection engages, audit rate-limiting, permissions, stepwise release, and recovery after release;
#   other configs (system RAM backend): run only b / c, verifying allocation is not refused and the status line has no PCI BAR fields (behavior unchanged).
# Each scenario: generation-1 driver + surviving holder S1 (safety 8 MiB) -> kill -9 the driver -> corrupt the journal -> generation-2 driver -> check.
# Depends on: t28_holder journal_poke aimemctl devm-aimem (/data); DRV can select the driver binary (e.g. the UBSan build).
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
start_driver() {   # $1 = log label
    $DRV -c $A_CONF > $E/T30_driver_$1_run$RUN.log 2>&1 &
    n=0; while [ ! -e /dev/aimem ] && [ $n -lt 30 ]; do sleep 1; n=$((n+1)); done
    sleep 1
}
rvf() { grep '^recovery' /dev/aimem | sed -n "s/.* $1=\([0-9]*\).*/\1/p"; }   # numeric field from the recovery line
used_of() { grep '^devm-aimem' /dev/aimem | sed -n 's/.*(\([0-9]*\)\/[0-9]* blocks in use).*/\1/p'; }   # PCI BAR in-use block count
levelf() { grep '^level' /dev/aimem | awk '{print $2}'; }
slc() { slog2info 2>/dev/null | grep -c "$1"; }                                # matching line count in slog2
st() { echo "--- $1" >> $L; grep -E '^devm-aimem|^pool|^level|^recovery' /dev/aimem >> $L; ./aimemctl recovery >> $L 2>&1; }
# try to create an 8 MiB safety arena, hold for $2 seconds; output goes to $T/$1.out; returns 0 on success ("arena 8 MiB" appears), otherwise 1
try_alloc() {
    on -u 1002:1002 -p 60f ./t28_holder 4e 8 $BLK $2 > $T/$1.out 2>&1
    grep -q 'arena 8 MiB' $T/$1.out
}
refused_eagain() { grep -q 'arena FAILED: Resource temporarily unavailable' $T/$1.out; }
{ echo "# T30: PCI BAR journal-corruption protection"; echo "mode: $MODE  config: $A_CONF  driver: $DRV"; uname -a; date; echo; } > $L
TOTAL=0; PASSN=0
verdict() {   # $1=scenario $2=1/0 $3=note
    TOTAL=$((TOTAL + 1)); [ "$2" = 1 ] && PASSN=$((PASSN + 1))
    echo "verdict $MODE/$1: $( [ "$2" = 1 ] && echo PASS || echo FAIL ) $3" | tee -a $L
}
scen() {   # $1 = b | c | old
    X=$1
    echo >> $L; echo "## scenario $X ($MODE)" >> $L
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
        old) dd if=/dev/zero of=$J bs=221328 count=1 2>/dev/null; echo "old-format file: $(ls -l $J | awk '{print $5}') bytes" >> $L ;;
    esac
    B_ACT=$(slc 'BARGUARD: ACTIVE'); B_DEF=$(slc 'workspace deferred')
    start_driver G2_$X
    grep -E 'arena backend|journal|pci-bar' $E/T30_driver_G2_${X}_run$RUN.log >> $L
    st "after generation-2 start"
    ALIVE=0; [ -n "$S1P" ] && [ -d /proc/$S1P ] && ALIVE=1
    UNA=$(rvf unattributed); LUN=0; grep '^recovery' /dev/aimem | grep -q '(unacked)' && LUN=1
    case $X in b) TRIG=$([ "${UNA:-0}" -gt 0 ] && echo 1 || echo 0) ;; *) TRIG=$LUN ;; esac
    echo "S1 alive=$ALIVE  trigger condition met=$TRIG (unattributed=$UNA lost_unacked=$LUN)" >> $L
    if [ "$MODE" = sysmem ]; then
        # system RAM backend: allocation is not refused, the status line has no PCI BAR fields, and there is no BARGUARD audit
        B_G=$(slc 'BARGUARD')
        try_alloc N1_$X 2; A_OK=$?
        NOF=$(grep '^recovery' /dev/aimem | grep -c 'bar_alloc_paused')
        A_G=$(slc 'BARGUARD')
        echo "new allocation rc=$A_OK (0=success)  bar_alloc_paused occurrences in status line=$NOF  BARGUARD audit delta=$((A_G - B_G))" >> $L
        cat $T/N1_$X.out >> $L
        S1C=$(grep -c CORRUPT $T/s1_$X.out)
        ok=0; [ $ALIVE = 1 ] && [ $TRIG = 1 ] && [ $A_OK = 0 ] && [ $NOF = 0 ] && [ $A_G = $B_G ] && [ $S1C = 0 ] && ok=1
        verdict $X $ok "alive=$ALIVE trig=$TRIG alloc_rc=$A_OK bar_field=$NOF guard_audit_delta=$((A_G - B_G)) s1_corrupt=$S1C"
        stop_all; return
    fi
    # ---- PCI BAR backend ----
    PAUSED0=$(rvf bar_alloc_paused)
    ACT=$(( $(slc 'BARGUARD: ACTIVE') - B_ACT ))
    DEF=$(( $(slc 'workspace deferred') - B_DEF ))
    BU=$(used_of)
    LV0=$(levelf)
    echo "bar_alloc_paused=$PAUSED0  ACTIVE audit delta=$ACT  'workspace deferred' audit line count=$DEF  level=$LV0" >> $L
    # 1) new allocation is refused
    try_alloc N1_$X 2; R1=$?
    refused_eagain N1_$X && E1=1 || E1=0
    echo "--- new allocation N1 (safety 8 MiB) output" >> $L; cat $T/N1_$X.out >> $L
    # 2) audit rate-limiting: stay quiet for 11 s first (past the 10 s window of the audit written by the deferred prebuild blocks at startup), then 6 times in a row, which should add only 1 audit
    sleep 11
    B_REF=$(rvf bar_refused); B_AU=$(slc 'new block refused')
    i=0; while [ $i -lt 6 ]; do try_alloc burst_$X 1; i=$((i + 1)); done
    A_REF=$(rvf bar_refused); A_AU=$(slc 'new block refused')
    D_REF=$((A_REF - B_REF)); D_AU=$((A_AU - B_AU))
    echo "6 requests in a row: bar_refused delta=$D_REF (should be >= 6)  audit delta=$D_AU (should = 1, 10 s rate limit)" >> $L
    sleep 11
    try_alloc late_$X 1
    L_AU=$(( $(slc 'new block refused') - A_AU ))
    echo "one request after another 11 s of quiet: audit delta=$L_AU (should = 1)" >> $L
    # 3) old holder data is intact
    S1C=$(grep -c CORRUPT $T/s1_$X.out)
    ALIVE2=0; [ -d /proc/$S1P ] && ALIVE2=1
    echo "S1 still alive=$ALIVE2  CORRUPT line count=$S1C" >> $L
    # 4) uid 1001 running clear-unattributed / ack gets EACCES, state unchanged, allocation still refused
    DF=$T/deny_$X.out; : > $DF
    for op in clear-unattributed ack; do
        on -u 1001:1001 -p 10r ./aimemctl recovery $op >> $DF 2>&1
        echo "uid1001 recovery $op rc=$?" >> $DF
    done
    cat $DF >> $L
    DENY=0; [ "$(grep -c 'EACCES' $DF)" = 2 ] && [ "$(grep -c 'rc=1' $DF)" = 2 ] && DENY=1
    PAUSED1=$(rvf bar_alloc_paused)
    try_alloc N2_$X 1; R2=$?
    echo "after EACCES bar_alloc_paused=$PAUSED1, request rc=$R2 (1=still refused)" >> $L
    # 5) root releases in steps. Operational prerequisite: first confirm the old holders have exited (here we kill S1), otherwise after release its blocks would be zeroed and reused
    LVC=n/a; { [ "$X" = c ] || [ "$X" = old ]; } && LVC=$(levelf)
    slay -9 -f t28_holder; sleep 1
    B_CL=$(slc 'BARGUARD: CLEARED')
    if [ "$X" = b ]; then FIRST=ack; SECOND=clear-unattributed; else FIRST=clear-unattributed; SECOND=ack; fi
    ./aimemctl recovery $FIRST >> $L 2>&1
    PAUSED2=$(rvf bar_alloc_paused)
    try_alloc N3_$X 1; R3=$?
    echo "after root $FIRST bar_alloc_paused=$PAUSED2 (should still be 1), request rc=$R3 (should be 1)" >> $L
    ./aimemctl recovery $SECOND >> $L 2>&1
    sleep 1
    PAUSED3=$(rvf bar_alloc_paused)
    AUSED=$(used_of)   # after release: unknown blocks are zeroed and returned to the pool, the deferred prebuild blocks are topped up by refill_reserved, so the in-use count should be lower than before release
    CL=$(( $(slc 'BARGUARD: CLEARED') - B_CL ))
    LV3=$(levelf)
    st "after root completes $FIRST + $SECOND"
    try_alloc N4_$X 2; R4=$?
    echo "--- new allocation N4 output after release" >> $L; cat $T/N4_$X.out >> $L
    echo "in-use blocks before release=$BU after release (before N4)=$AUSED  bar_alloc_paused after release=$PAUSED3  CLEARED audit delta=$CL  request rc=$R4 (should be 0)  level before release=$LVC after release=$LV3" >> $L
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
