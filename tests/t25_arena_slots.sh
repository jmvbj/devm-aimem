#!/bin/sh
# T25 arena journal slots full (runs on the target): sh /data/t25_arena_slots.sh <run#>
# Background: the driver's arena table caps at 64 (AIMEM_MAX_ARENAS), so a single generation cannot fill 128 arena journal slots (T24 A phase measured ENOSPC, not a journal cause).
# Entries from old generations also occupy slots, and safety holders are never killed, so we accumulate across three driver generations:
#   generation 1: 64 stubborn safety holders -> kill -9 the driver -> generation 2: 64 old entries, create 64 more safety holders
#   -> kill -9 the driver -> generation 3: 128 old entries, all arena slots taken by old entries. Creating a new arena should now return EAGAIN and be audited.
D=/data
E=$D/evidence
RUN=${1:?need run}
A_CONF=${A_CONF:-$D/aimem_slots.conf}   # environment variable selects the backend
L=$E/T25_run$RUN.log
T=/tmp/t25
mkdir -p $T
cd $D
stop_all() { slay -9 -f aimem_demo 2>/dev/null; slay -f devm-aimem 2>/dev/null; sleep 1; }
start_driver() {   # $1 = generation tag
    ./devm-aimem -c $A_CONF > $E/T25_driver_$1_run$RUN.log 2>&1 &
    sleep 2.5
}
launch_safety() {  # $1 = prefix
    i=1
    while [ $i -le 64 ]; do
        on -u 1002:1002 -p 60f ./aimem_demo stubborn 2 600 safety > $T/$1_$i.out 2>&1 &
        i=$((i + 1))
    done
    sleep 25
}
st() { ./aimemctl status 2>&1 | grep -E '^pool|^recovery'; }
{ echo "# T25: arena journal slots full (old entries accumulated over three generations)"; echo "config: $A_CONF"; uname -a; date; echo; } > $L
stop_all

echo "## generation 1: 64 safety holders" >> $L
start_driver G1
launch_safety g1
echo "created OK: $(grep -l holds $T/g1_*.out | wc -l)  failed: $(grep -l FAILED $T/g1_*.out | wc -l)" >> $L
./aimemctl stats 2>&1 | grep -E 'active_arenas' >> $L
slay -9 -f devm-aimem; sleep 1

echo "## generation 2: old entries should be 64 after restart; create 64 more safety holders" >> $L
start_driver G2
grep 'journal: decoded' $E/T25_driver_G2_run$RUN.log >> $L
st >> $L
launch_safety g2
echo "created OK: $(grep -l holds $T/g2_*.out | wc -l)  failed: $(grep -l FAILED $T/g2_*.out | wc -l)" >> $L
echo "failure-reason samples:" >> $L
grep -h FAILED $T/g2_*.out | sed 's/\[stubborn [0-9]*\]//' | sort | uniq -c >> $L
st >> $L
slay -9 -f devm-aimem; sleep 1

echo "## generation 3: old entries should be 128 after restart, all arena slots taken" >> $L
start_driver G3
grep 'journal: decoded' $E/T25_driver_G3_run$RUN.log >> $L
st >> $L
echo "--- background tier creates a new arena (2 MiB)" >> $L
on -u 1001:1001 -p 10r ./aimem_demo stubborn 2 2 >> $L 2>&1
echo "--- safety tier creates a new arena (2 MiB)" >> $L
on -u 1002:1002 -p 60f ./aimem_demo stubborn 2 2 safety >> $L 2>&1
echo "--- weight slots are independent, weights can still be mapped" >> $L
on -u 1001:1001 -p 10r ./aimem_demo hold yolo 1 >> $L 2>&1
AUD=$(slog2info 2>/dev/null | grep -c 'JOURNAL: no free arena slot')
echo "audit count (no free arena slot): $AUD" >> $L
slog2info 2>/dev/null | grep 'no free arena slot' | tail -3 >> $L
echo "--- kill one of the old holders (kill -9) and retry" >> $L
V=$(pidin -p aimem_demo 2>/dev/null | awk '/aimem_demo/ {print $1; exit}')
echo "killed holder pid=$V" >> $L
kill -9 $V
sleep 3
st >> $L
on -u 1001:1001 -p 10r ./aimem_demo stubborn 2 2 >> $L 2>&1
AGAIN=$(tail -1 $L | grep -c holds)
echo "new arena created OK after one slot was freed: $AGAIN" >> $L
stop_all
sleep 1
echo "### T25 SUMMARY g1_ok=$(grep -l holds $T/g1_*.out | wc -l) g2_ok=$(grep -l holds $T/g2_*.out | wc -l) audit=$AUD reuse=$AGAIN" | tee -a $L
