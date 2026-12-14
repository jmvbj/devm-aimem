#!/bin/sh
# soak.sh - long-running randomized load against devm-aimem.
#   sh /data/soak.sh <minutes>
# Every ~1 s one random action; a monitor samples the driver every 30 s; every ~150 s all clients are
# stopped and the pool must be back to its idle state; every 10 min the driver is restarted.
# Output: /data/soak/soak.log (events + quiet checks), /data/soak/monitor.csv
cd /data
MIN=${1:-30}
S=/data/soak
mkdir -p $S
rm -f $S/*
LOG=$S/soak.log
CSV=$S/monitor.csv
END=$(( $(date +%s) + MIN * 60 ))
QUIET_FAIL=0

say() { echo "$(date +%H:%M:%S) $*" >> $LOG; }
drv_pid() { pidin -p devm-aimem 2>/dev/null | awk '/devm-aimem/ {print $1; exit}'; }
stop_clients() { slay -9 -f aimem_demo orphan_handles 2>/dev/null; sleep 2; }
start_driver() {
    slay -f devm-aimem 2>/dev/null; sleep 1
    ./devm-aimem -c /data/aimem.conf >> $S/driver.log 2>&1 &
    sleep 1.5
    say "driver started pid=$(drv_pid)"
}
stat_of() { ./aimemctl stats 2>/dev/null | grep "^$1=" | cut -d= -f2; }

quiet_check() {
    stop_clients
    sleep 1
    UB=$(stat_of used_background_bytes); US=$(stat_of used_safety_bytes); SC=$(stat_of safety_committed_bytes)
    AA=$(stat_of active_arenas); PR=$(stat_of pending_requests)
    FM=$(pidin info | head -1 | sed 's/.*FreeMem:\([0-9]*\)MB.*/\1/')
    P=$(drv_pid); FD=$(( $(pidin -p $P fds 2>/dev/null | wc -l) - 2 ))
    OK=yes
    [ "$UB" = 0 ] || OK=no
    [ "$US" = "$SC" ] || OK=no
    [ "$AA" = 0 ] || OK=no
    [ "$PR" = 0 ] || OK=no
    [ -n "$P" ] || OK=no
    D=$(( ${FM:-0} - ${FREE0:-0} )); [ $D -lt 0 ] && D=$(( -D ))
    [ $D -le 8 ] || OK=no
    [ "$OK" = yes ] || QUIET_FAIL=$((QUIET_FAIL + 1))
    say "QUIET $OK bg=$UB safety=$US committed=$SC arenas=$AA held=$PR free=${FM}MB (idle ${FREE0}MB) driver_fds=$FD"
}

monitor() {
    echo "time,driver_pid,driver_fds,driver_data,free_mb,used_safety_mb,used_bg_mb,arenas,held,ocb_reclaims,forced_blocks,yielded_blocks,clients" > $CSV
    while [ $(date +%s) -lt $END ]; do
        P=$(drv_pid)
        FD=$(( $(pidin -p $P fds 2>/dev/null | wc -l) - 2 ))
        DATA=$(pidin -p $P mem 2>/dev/null | sed -n 2p | awk '{print $7}')
        FM=$(pidin info | head -1 | sed 's/.*FreeMem:\([0-9]*\)MB.*/\1/')
        ./aimemctl stats > $S/st.tmp 2>/dev/null
        g() { grep "^$1=" $S/st.tmp | cut -d= -f2; }
        CL=$(pidin -p aimem_demo 2>/dev/null | grep -c aimem_demo)
        US=$(g used_safety_bytes); UB=$(g used_background_bytes)   # empty while the driver restarts
        echo "$(date +%H:%M:%S),${P:-none},$FD,${DATA:-?},${FM:-0},$(( ${US:-0} >> 20 )),$(( ${UB:-0} >> 20 )),$(g active_arenas),$(g pending_requests),$(g total_ocb_reclaims),$(g total_forced_blocks),$(g total_yielded_blocks),$CL" >> $CSV
        sleep 30
    done
}

start_driver
sleep 1
FREE0=$(pidin info | head -1 | sed 's/.*FreeMem:\([0-9]*\)MB.*/\1/')
say "soak start: $MIN min, idle free=${FREE0}MB"
monitor &
MON=$!
N=0
LAST_QUIET=$(date +%s)
LAST_RESTART=$(date +%s)
while [ $(date +%s) -lt $END ]; do
    A=$(( RANDOM % 10 ))
    case $A in
    0|1) on -u 1001:1001 -p 10r ./aimem_demo llm 8 64 8 $(( 2 + RANDOM % 4 )) > /dev/null 2>&1 & ;;
    2)   on -u 1001:1001 -p 10r ./aimem_demo llm 8 64 16 $(( 1 + RANDOM % 3 )) deaf > /dev/null 2>&1 & ;;
    3)   on -u 1002:1002 -p 60f ./aimem_demo safety $(( 16 * (1 + RANDOM % 3) )) 0 > /dev/null 2>&1 ;;
    4)   on -u 1002:1002 -p 60f ./aimem_demo safety 16 1 > /dev/null 2>&1 ;;
    5)   on -u 1001:1001 -p 10r ./aimem_demo hold calib 1 > /dev/null 2>&1 & ;;
    6)   on -u 1001:1001 -p 10r ./orphan_handles 20 4 > /dev/null 2>&1 ;;
    7)   V=$(pidin -p aimem_demo 2>/dev/null | awk '/aimem_demo/ {print $1}' | head -$(( 1 + RANDOM % 3 )) | tail -1)
         [ -n "$V" ] && kill -9 $V 2>/dev/null ;;
    8)   on -u 1001:1001 -p 10r ./aimem_demo level 3 > /dev/null 2>&1 & ;;
    9)   ./aimemctl json > /dev/null 2>&1 ;;
    esac
    N=$((N + 1))
    sleep 1
    NOW=$(date +%s)
    if [ $((NOW - LAST_RESTART)) -ge 600 ]; then
        stop_clients; quiet_check; start_driver; LAST_RESTART=$NOW; LAST_QUIET=$NOW
        say "driver restarted after $N actions"
    elif [ $((NOW - LAST_QUIET)) -ge 150 ]; then
        quiet_check; LAST_QUIET=$NOW
    fi
done
stop_clients
quiet_check
wait $MON 2>/dev/null
say "soak end: $N actions, quiet-check failures=$QUIET_FAIL"
echo "### SOAK END actions=$N quiet_fail=$QUIET_FAIL" >> $LOG
