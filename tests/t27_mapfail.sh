#!/bin/sh
# T27 map-table read failure (maps=error) fault injection (runs on the target): sh /data/t27_mapfail.sh <run#>
# Uses /data/devm-aimem-fi built with -DAIMEM_FAULT_INJECT: the environment variable AIMEM_TEST_MAPFAIL=<pid> makes the driver
# fail the DCMD_PROC_MAPINFO read for that pid (the RM_ERROR path). Each phase is: generation-1 driver -> create holders -> kill -9 the driver ->
# generation-2 driver (with the injection variable) -> observe after the grace period.
#   phase A: inject the background holder   expected: SIGKILL after the grace period because the read failed, audit decision=KILL maps=error; the safety holder is unaffected
#   phase B: inject the safety holder   expected: KEEP on read failure, the process is not killed, audit decision=KEEP maps=error
#   phase D: control, the default build /data/devm-aimem with the same environment variable   expected: the variable is ignored, no FAULT-INJECT output, audit maps=holds
# Depends on: devm-aimem-fi devm-aimem aimem_demo aimemctl, config A_CONF (default /data/aimem.conf, system RAM backend).
D=/data
E=$D/evidence
RUN=${1:?need run}
A_CONF=${A_CONF:-$D/aimem.conf}
L=$E/T27_run$RUN.log
T=/tmp/t27
mkdir -p $E $T
cd $D
# slay matches process names exactly: devm-aimem and devm-aimem-fi must be listed separately, otherwise the injected driver is not killed
kill_drv() { slay -9 -f devm-aimem-fi 2>/dev/null; slay -9 -f devm-aimem 2>/dev/null; sleep 1; }
ndrv() { pidin ar 2>/dev/null | grep -c "[d]evm-aimem"; }
stop_all() { slay -9 -f aimem_demo 2>/dev/null; kill_drv; }
# $1=tag $2=driver binary $3=injection variable value (empty means unset)
start_driver() {
    if [ -n "$3" ]; then
        AIMEM_TEST_MAPFAIL=$3 $2 -c $A_CONF > $E/T27_driver_$1_run$RUN.log 2>&1 &
    else
        $2 -c $A_CONF > $E/T27_driver_$1_run$RUN.log 2>&1 &
    fi
    sleep 2.5
}
# create a pair of old holders: background BG (8 MiB) and safety SF (8 MiB); the pids go into the globals BG / SF
make_holders() {   # $1 = phase name
    on -u 1001:1001 -p 10r ./aimem_demo stubborn 8 150 > $T/$1_bg.out 2>&1 &
    on -u 1002:1002 -p 60f ./aimem_demo stubborn 8 150 safety > $T/$1_sf.out 2>&1 &
    sleep 3
    BG=$(sed -n 's/^\[stubborn \([0-9]*\)\] tier=0 holds.*/\1/p' $T/$1_bg.out | head -1)
    SF=$(sed -n 's/^\[stubborn \([0-9]*\)\] tier=1 holds.*/\1/p' $T/$1_sf.out | head -1)
    echo "holders: background pid=$BG ($(cat $T/$1_bg.out | head -1))  safety pid=$SF ($(cat $T/$1_sf.out | head -1))" >> $L
}
alive() { kill -0 $1 2>/dev/null && echo 1 || echo 0; }
aud() { slog2info 2>/dev/null | grep "RECOVERY" | grep "pid=$1 " | sed 's/^.*RECOVERY/RECOVERY/'; }
# one phase: $1=phase name $2=generation-2 driver $3=injection target (bg|sf|none)
segment() {
    SEG=$1; DRV2=$2; TARGET=$3
    echo "## phase $SEG: generation-2 driver=$DRV2 injection target=$TARGET" >> $L
    stop_all
    rm -f /dev/shmem/aimem_journal
    start_driver ${SEG}1 ./devm-aimem-fi ""
    make_holders $SEG
    kill_drv
    LEFT=$(ndrv)
    echo "generation-1 driver killed with kill -9, leftover driver processes=$LEFT (must be 0)" >> $L
    VAL=""
    [ "$TARGET" = bg ] && VAL=$BG
    [ "$TARGET" = sf ] && VAL=$SF
    [ "$TARGET" = ctl ] && VAL=$BG   # control: the default build carries the variable
    echo "generation-2 started, AIMEM_TEST_MAPFAIL=${VAL:-<unset>}" >> $L
    start_driver ${SEG}2 $DRV2 "$VAL"
    sleep 10
    BGA=$(alive $BG); SFA=$(alive $SF)
    echo "after the grace period (about 12 s): background pid=$BG alive=$BGA; safety pid=$SF alive=$SFA" >> $L
    echo "--- injection notice in the (generation-2) driver log" >> $L
    grep -E 'FAULT-INJECT|journal' $E/T27_driver_${SEG}2_run$RUN.log >> $L
    echo "--- audit: background pid=$BG" >> $L; aud $BG >> $L
    echo "--- audit: safety pid=$SF" >> $L; aud $SF >> $L
    echo "--- aimemctl status (recovery line)" >> $L; ./aimemctl status 2>&1 | grep -E '^recovery|^pool' >> $L
    echo >> $L
}
{ echo "# T27: map-table read failure (maps=error) fault injection"; echo "config: $A_CONF"; uname -a; date; echo;
  echo "injection marker string count (grep -c AIMEM_TEST_MAPFAIL): devm-aimem-fi=$(grep -c AIMEM_TEST_MAPFAIL ./devm-aimem-fi) default devm-aimem=$(grep -c AIMEM_TEST_MAPFAIL ./devm-aimem)"; echo; } > $L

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
echo "## verdict"
echo "A (background read failure): background killed=$([ "$A_BGA" = 0 ] && echo yes || echo no) audit KILL+maps=error count=$A_KILL_ERR safety still alive=$A_SFA (its KEEP+maps=holds audit count=$A_SF_KEEP) driver-log injection notice=$A_LOGMARK -> $A_OK"
echo "B (safety read failure): safety still alive=$B_SFA audit KEEP+maps=error count=$B_KEEP_ERR KILL count against safety=$B_SF_KILLED driver-log injection notice=$B_LOGMARK -> $B_OK"
echo "D (control, default build with the same variable): background killed=$([ "$D_BGA" = 0 ] && echo yes || echo no) audit KILL+maps=holds count=$D_KILL_HOLDS maps=error count=$D_ERR injection-notice line count=$D_MARK -> $D_OK"
} >> $L
echo "### T27 SUMMARY a=$A_OK b=$B_OK d=$D_OK" | tee -a $L
[ $A_OK = 1 ] && [ $B_OK = 1 ] && [ $D_OK = 1 ]
