#!/bin/sh
# T24 real behavior when journal slots fill up (runs on the target): sh /data/t24_slots.sh <run#>
#   W phase: 64 weight slots. Start 66 different processes, each mapping a weight once and holding it; expect 64 to succeed and the rest EAGAIN, with the driver writing a JOURNAL audit
#   A phase: 128 arena slots. Using aimem_slots.conf (larger pool), start 130 background arenas at once; expect 128 to succeed and the rest EAGAIN
# After each phase, wait for the holders to exit, then confirm a new request can succeed (slots returned).
D=/data
E=$D/evidence
RUN=${1:?need run}
# Environment variables select the backend: W_CONF for the W phase (default system RAM), A_CONF for the A phase (larger-pool config)
W_CONF=${W_CONF:-$D/aimem.conf}
A_CONF=${A_CONF:-$D/aimem_slots.conf}
L=$E/T24_run$RUN.log
T=/tmp/t24
mkdir -p $T
cd $D
stop_all() { slay -9 -f aimem_demo 2>/dev/null; slay -f devm-aimem 2>/dev/null; sleep 1; }
start_driver() {   # $1 = config file
    stop_all
    ./devm-aimem -c $1 > $E/T24_driver_$2_run$RUN.log 2>&1 &
    sleep 2
}
{ echo "# T24: journal slots full"; uname -a; date; echo; } > $L

# ---------------- W phase
echo "## W phase: weight slots (64), 66 processes at once" >> $L
echo "W phase config: $W_CONF" >> $L
start_driver $W_CONF W
i=1
while [ $i -le 66 ]; do
    on -u 1001:1001 -p 10r ./aimem_demo hold yolo 25 > $T/w_$i.out 2>&1 &
    i=$((i + 1))
done
sleep 15
W_OK=$(grep -l MATCH $T/w_*.out 2>/dev/null | wc -l)
W_FAIL=$(grep -l 'map failed' $T/w_*.out 2>/dev/null | wc -l)
echo "mapped OK: $W_OK  failed: $W_FAIL" >> $L
echo "failure-reason samples:" >> $L
grep -h 'map failed' $T/w_*.out | sort | uniq -c >> $L
echo "--- aimemctl status (while held)" >> $L
./aimemctl status >> $L 2>&1
echo "--- slog2 audit (JOURNAL)" >> $L
slog2info 2>/dev/null | grep -E 'JOURNAL' | tail -5 >> $L
W_AUD=$(slog2info 2>/dev/null | grep -c 'JOURNAL: no free weights slot')
echo "audit count (no free weights slot): $W_AUD" >> $L
sleep 20
echo "--- map once more after the holders exit" >> $L
on -u 1001:1001 -p 10r ./aimem_demo hold yolo 1 >> $L 2>&1
W_AGAIN=$(tail -1 $L | grep -c MATCH)
echo "new process mapped OK after slots returned: $W_AGAIN" >> $L

# ---------------- A phase
echo >> $L
echo "## A phase: arena slots (128), 130 background arenas at once (2 MiB each)" >> $L
echo "A phase config: $A_CONF" >> $L
start_driver $A_CONF A
i=1
while [ $i -le 130 ]; do
    on -u 1001:1001 -p 10r ./aimem_demo stubborn 2 25 > $T/a_$i.out 2>&1 &
    i=$((i + 1))
done
sleep 25
A_OK=$(grep -l 'holds' $T/a_*.out 2>/dev/null | wc -l)
A_FAIL=$(grep -l 'FAILED' $T/a_*.out 2>/dev/null | wc -l)
echo "arenas created OK: $A_OK  failed: $A_FAIL" >> $L
echo "failure-reason samples:" >> $L
grep -h 'FAILED' $T/a_*.out | sed 's/\[stubborn [0-9]*\]//' | sort | uniq -c >> $L
echo "--- aimemctl status (while held)" >> $L
./aimemctl status >> $L 2>&1
echo "--- slog2 audit (JOURNAL)" >> $L
slog2info 2>/dev/null | grep -E 'JOURNAL' | tail -5 >> $L
A_AUD=$(slog2info 2>/dev/null | grep -c 'JOURNAL: no free arena slot')
echo "audit count (no free arena slot): $A_AUD" >> $L
sleep 15
echo "--- create one more arena after the holders exit" >> $L
on -u 1001:1001 -p 10r ./aimem_demo stubborn 2 1 >> $L 2>&1
A_AGAIN=$(tail -1 $L | grep -c holds)
echo "new arena created OK after slots returned: $A_AGAIN" >> $L
./aimemctl status >> $L 2>&1
stop_all
echo >> $L
echo "### T24 SUMMARY W_ok=$W_OK W_fail=$W_FAIL W_audit=$W_AUD W_reuse=$W_AGAIN A_ok=$A_OK A_fail=$A_FAIL A_audit=$A_AUD A_reuse=$A_AGAIN" | tee -a $L
