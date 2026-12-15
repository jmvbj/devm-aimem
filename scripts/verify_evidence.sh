#!/bin/sh
# verify_evidence.sh - acceptance tests for devm-aimem, run ON the QNX 8.0 target.
#   sh /data/verify_evidence.sh <run-number>
# Needs in /data: devm-aimem aimem_demo aimemctl journal_poke d8_client ctl_loop plain_llm orphan_handles probe_qnx8_shm_api named_shm_probe
#                 aimem.conf bad.conf model_a.bin model_b.bin
# Writes /data/evidence/<test>_run<N>.log and /data/evidence/RESULTS_run<N>.md
# Users 1001 (background) and 1002 (safety) must exist; uid 1003 must not be in any tier.

D=/data
E=$D/evidence
RUN=${1:-1}
CONF=${CONF:-$D/aimem.conf}   # e.g. CONF=/data/aimem_tymem.conf for the typed-memory backend
mkdir -p $E
cd $D
RES=$E/RESULTS_run$RUN.md
PASS=0
FAIL=0

log_of() { echo "$E/$1_run$RUN.log"; }
hdr() { L=$(log_of $1); { echo "# $1: $2"; uname -a; date; echo; } > $L; }
rec() {
    if [ "$3" = PASS ]; then PASS=$((PASS + 1)); else FAIL=$((FAIL + 1)); fi
    echo "| $1 | $2 | $3 | $4 |" >> $RES
    echo "[$3] $1 $2 $4"
}
stop_all() { slay -9 -f aimem_demo d8_client ctl_loop plain_llm orphan_handles 2>/dev/null; slay -f devm-aimem 2>/dev/null; sleep 1; }
start_driver() {
    stop_all
    ./devm-aimem -c $CONF > $E/driver_run$RUN.log 2>&1 &
    sleep 1.5
}
free_mb() { pidin info | head -1 | sed 's/.*FreeMem:\([0-9]*\)MB.*/\1/'; }
has() { grep -q -E "$1" "$2"; }

{ echo "# devm-aimem acceptance results (run $RUN)"; echo; uname -a; date; echo;
  echo "| Test | Scenario | Result | Evidence |"; echo "|---|---|---|---|"; } > $RES
[ -f $D/model_b.bin ] || head -c 8388608 /dev/urandom > $D/model_b.bin

# ---------------------------------------------------------------- T00 primitives
hdr T00 "QNX 8.0 secure shared-memory primitives (probe)"
./probe_qnx8_shm_api >> $L 2>&1
if has "ALL PASS" $L; then rec T00 "SHM_ANON / SEAL / REVOCABLE / subrange handle / revoke" PASS "$(basename $L)"
else rec T00 "SHM primitives" FAIL "$(basename $L)"; fi

start_driver
cat $E/driver_run$RUN.log > $(log_of T12)

# ---------------------------------------------------------------- T01
hdr T01 "weights are not reachable by name"
ls -la /dev/shmem >> $L 2>&1
for n in yolo llm model_weights; do ./named_shm_probe check $n >> $L 2>&1; done
if [ "$(grep -c 'open RO FAILED errno=2' $L)" = 3 ]; then rec T01 "vault is anonymous: no name to open" PASS "$(basename $L)"
else rec T01 "vault anonymous" FAIL "$(basename $L)"; fi

# ---------------------------------------------------------------- T02
hdr T02 "two clients share one copy of the weights"
F0=$(free_mb)
on -u 1001:1001 -p 10r ./aimem_demo hold yolo 4 >> $L 2>&1 &
on -u 1001:1001 -p 10r ./aimem_demo hold yolo 4 >> $L 2>&1 &
sleep 1.5
F1=$(free_mb)
echo "free before=$F0 MB, with two 16 MiB mappings=$F1 MB, delta=$((F0 - F1)) MB" >> $L
sleep 3
if [ "$(grep -c 'checksum MATCH' $L)" = 2 ] && [ $((F0 - F1)) -lt 16 ]; then
    rec T02 "zero-copy: 2 x 16 MiB mapped, free memory -$((F0 - F1)) MB" PASS "$(basename $L)"
else rec T02 "zero-copy sharing" FAIL "$(basename $L)"; fi

# ---------------------------------------------------------------- T03 T04 T06
hdr T03 "read-only weights"
on -u 1001:1001 -p 10r ./aimem_demo weights yolo >> $L 2>&1
on -u 1001:1001 -p 10r ./aimem_demo raw yolo > $(log_of T04) 2>&1
cat $(log_of T04) >> $L
if has "SIGSEGV \(blocked\)" $L && has "after attempt: unchanged" $L && has "T03 map .*Permission denied" $L &&
   ! has "T03 mprotect.*ALLOWED" $L; then
    rec T03 "PROT_WRITE map and mprotect refused, store faults, checksum unchanged" PASS "$(basename $L)"
else rec T03 "read-only weights" FAIL "$(basename $L)"; fi
L4=$(log_of T04)
if [ "$(grep -c 'T04 .*Invalid argument' $L4)" = 2 ]; then rec T04 "subrange: beyond end / shifted offset refused" PASS "$(basename $L4)"
else rec T04 "subrange isolation" FAIL "$(basename $L4)"; fi
if has "T06 .*inherited.*Permission denied" $L4 && has "T06 .*did not look.*Permission denied" $L4 && has "RESULT PASS" $L4; then
    rec T06 "weights map only for the process + connection the driver authorized (inherited fd / other connection refused)" PASS "$(basename $L4)"
else rec T06 "mapping authorization" FAIL "$(basename $L4)"; fi
L0=$(log_of T00)
if has "\[PASS\] SHMCTL_SEAL blocks" $L0; then rec T05 "SHMCTL_SEAL blocks layout change (EPERM)" PASS "$(basename $L0)"
else rec T05 "seal" FAIL "$(basename $L0)"; fi

# ---------------------------------------------------------------- T07
hdr T07 "background quota"
on -u 1001:1001 -p 10r ./aimem_demo safety 40 0 4 >> $L 2>&1 &
sleep 1.5
on -u 1001:1001 -p 10r ./aimem_demo safety 32 >> $L 2>&1
cat /dev/aimem | grep -E "^pool|^events" >> $L
sleep 3
if has "tier=0 granted 40 MiB" $L && has "request 32 MiB FAILED: Not enough memory" $L; then rec T07 "background 40 + 32 MiB > 64 MiB cap -> ENOMEM" PASS "$(basename $L)"
else rec T07 "background quota" FAIL "$(basename $L)"; fi

# ---------------------------------------------------------------- T08 T15 T16 (cooperative yield)
hdr T08 "safety burst, background LLM cooperates"
on -u 1001:1001 -p 10r ./aimem_demo llm 8 64 8 6 > $E/llmA_run$RUN.log 2>&1 &
sleep 2.5
cat /dev/aimem | grep -E "^pool|^arena" >> $L
on -u 1002:1002 -p 60f ./aimem_demo safety 48 >> $L 2>&1
cat /dev/aimem | grep -E "^pool|^events|^arena" >> $L
sleep 4.5
cat $E/llmA_run$RUN.log >> $L
if has "tier=1 granted 48 MiB" $L && has "yielded_blocks=[1-9]" $L; then rec T08 "safety 48 MiB granted after background yielded" PASS "$(basename $L)"
else rec T08 "cooperative reclaim" FAIL "$(basename $L)"; fi
if has "head_intact=yes" $L && has "PRESSURE" $L; then rec T15 "retained KV-cache intact after partial reclaim" PASS "$(basename $L)"
else rec T15 "partial reclaim integrity" FAIL "$(basename $L)"; fi
if has "pressure_events=[1-9][0-9]* faults=0" $L; then rec T16 "yield within grace: no fault in the LLM" PASS "$(basename $L)"
else rec T16 "graceful yield" FAIL "$(basename $L)"; fi

# ---------------------------------------------------------------- T09 (deaf holder)
hdr T09 "background LLM ignores the notification"
on -u 1001:1001 -p 10r ./aimem_demo llm 8 64 8 6 deaf > $E/llmB_run$RUN.log 2>&1 &
sleep 2.5
on -u 1002:1002 -p 60f ./aimem_demo safety 32 0 >> $L 2>&1
cat /dev/aimem | grep -E "^events" >> $L
sleep 4
cat $E/llmB_run$RUN.log >> $L
if has "FAULT \(signal 11\)" $L && has "held by driver 5[0-9] ms" $L && has "forced_blocks=[1-9]" $L; then
    rec T09 "revoked after grace (~50 ms); holder faults on access" PASS "$(basename $L)"
else rec T09 "forced revoke" FAIL "$(basename $L)"; fi

# ---------------------------------------------------------------- T10
hdr T10 "kill -9 of a holder"
on -u 1001:1001 -p 10r ./aimem_demo llm 16 16 2 30 > /dev/null 2>&1 &
sleep 1.5
cat /dev/aimem | grep -E "^pool" >> $L
P=$(pidin -p aimem_demo 2>/dev/null | awk '/aimem_demo/ {print $1; exit}')
kill -9 $P
sleep 0.1
cat /dev/aimem | grep -E "^pool|^events" >> $L
if has "background_used=16" $L && [ "$(grep -c 'background_used=0' $L)" -ge 1 ]; then rec T10 "16 MiB returned within 100 ms of kill -9" PASS "$(basename $L)"
else rec T10 "kill -9 reclaim" FAIL "$(basename $L)"; fi

# ---------------------------------------------------------------- T13 T14
hdr T13 "identity and authorization"
on -u 1003:1003 -p 10r ./aimem_demo weights yolo >> $L 2>&1
on -u 1001:1001 ./aimem_demo load evil /data/model_a.bin 0 0 >> $L 2>&1
on -u 1001:1001 -p 60f ./aimem_demo safety 2 >> $L 2>&1
if has "map FAILED: Permission denied" $L && has "evil FAILED: Permission denied" $L && has "tier=0 granted 2 MiB" $L; then
    rec T13 "unknown uid denied; non-loader cannot register; 60f does not make uid 1001 safety" PASS "$(basename $L)"
else rec T13 "authorization" FAIL "$(basename $L)"; fi
hdr T14 "admission control"
./aimem_demo load big /data/model_b.bin 1 30 >> $L 2>&1
on -u 1002:1002 -p 60f ./aimem_demo safety 18 1 >> $L 2>&1
if has "big FAILED: No space left on device" $L && has "request 18 MiB FAILED: Not enough memory" $L; then
    rec T14 "reservation beyond safety share -> ENOSPC; beyond model workspace -> ENOMEM" PASS "$(basename $L)"
else rec T14 "admission" FAIL "$(basename $L)"; fi

# ---------------------------------------------------------------- T20 reserved-path latency
hdr T20 "allocation latency from the safety reservation"
i=0
while [ $i -lt 5 ]; do on -u 1002:1002 -p 60f ./aimem_demo safety 16 1 >> $L 2>&1; sleep 0.3; i=$((i + 1)); done
MAXMS=$(grep "granted 16 MiB in" $L | sed 's/.* in \([0-9.]*\) ms.*/\1/' | sort -n | tail -1)
echo "max=$MAXMS ms" >> $L
if [ "$(grep -c 'granted 16 MiB' $L)" = 5 ] && awk -v m="$MAXMS" 'BEGIN{exit !(m < 5.0)}'; then
    rec T20 "16 MiB from reservation, max of 5 = ${MAXMS} ms (< 5 ms)" PASS "$(basename $L)"
else rec T20 "reserved latency" FAIL "$(basename $L)"; fi

# ---------------------------------------------------------------- T18
hdr T18 "identical weights stored once"
cat /dev/aimem | grep "^vault" >> $L
./aimem_demo load yolo_copy_$RUN /data/model_a.bin 0 0 >> $L 2>&1
cat /dev/aimem | grep "^vault" >> $L
U1=$(grep "^vault" $L | head -1 | sed 's/.*used=\([0-9]*\).*/\1/')
U2=$(grep "^vault" $L | tail -1 | sed 's/.*used=\([0-9]*\).*/\1/')
if has "yolo_copy_$RUN id=" $L && [ "$U1" = "$U2" ]; then rec T18 "second copy registered, vault use unchanged ($U1 MiB)" PASS "$(basename $L)"
else rec T18 "dedup" FAIL "$(basename $L)"; fi

# ---------------------------------------------------------------- T12 privileges
L=$(log_of T12)
P=$(pidin -p devm-aimem 2>/dev/null | awk '/devm-aimem/ {print $1; exit}')
pidin -p $P abilities 2>/dev/null | grep -E " (spawn|fork|mem_phys|io|interrupt|pathspace|setuid) " >> $L
if [ "$(grep -c 'selftest: .*Operation not permitted' $L)" = 3 ] && has " spawn  --L-" $L && has " mem_phys  --L-" $L; then
    rec T12 "spawn / phys map / I/O denied after start, abilities locked" PASS "$(basename $L)"
else rec T12 "privileges" FAIL "$(basename $L)"; fi

# ---------------------------------------------------------------- T19 bad config
hdr T19 "invalid configuration"
./devm-aimem -c /data/bad.conf >> $L 2>&1
echo "exit=$?" >> $L
if has "refusing to start" $L && has "exit=1" $L; then rec T19 "invalid config -> refuses to start" PASS "$(basename $L)"
else rec T19 "fail closed" FAIL "$(basename $L)"; fi

# ---------------------------------------------------------------- T11 control loop (measurement)
# In this VM the same memory-heavy workload sometimes doubles the loop's p99 with or without the driver,
# so T11 is reported, not judged: baseline, workload through /dev/aimem, same workload without it.
hdr T11 "1 kHz control loop: idle, contention through /dev/aimem, same contention without it"
churn_aimem() {
    i=0
    while [ $i -lt 3 ]; do
        on -u 1001:1001 -p 10r ./aimem_demo llm 8 64 8 2 > /dev/null 2>&1 &
        sleep 1.6
        on -u 1002:1002 -p 60f ./aimem_demo safety 32 0 > /dev/null 2>&1
        on -u 1001:1001 -p 10r ./aimem_demo llm 8 64 16 1 deaf > /dev/null 2>&1 &
        sleep 1
        on -u 1002:1002 -p 60f ./aimem_demo safety 32 0 > /dev/null 2>&1
        slay -9 -f aimem_demo 2>/dev/null
        sleep 0.6
        i=$((i + 1))
    done
}
churn_plain() {
    i=0
    while [ $i -lt 3 ]; do
        on -u 1001:1001 -p 10r ./plain_llm llm 8 64 8 2 > /dev/null 2>&1 &
        sleep 1.6
        on -u 1002:1002 -p 60f ./plain_llm burst 32 > /dev/null 2>&1
        on -u 1001:1001 -p 10r ./plain_llm llm 8 64 16 1 > /dev/null 2>&1 &
        sleep 1
        on -u 1002:1002 -p 60f ./plain_llm burst 32 > /dev/null 2>&1
        slay -9 -f plain_llm 2>/dev/null
        sleep 0.6
        i=$((i + 1))
    done
}
t11_run() {
    on -p 70f ./ctl_loop 12 $1 precise > $E/ctl_$1_run$RUN.log 2>&1 &
    sleep 0.3
    $2
    sleep 3
    cat $E/ctl_$1_run$RUN.log >> $L
    T11P=$(grep p99 $E/ctl_$1_run$RUN.log | sed 's/.*p99=\([0-9]*\).*/\1/')
    T11M=$(grep misses $E/ctl_$1_run$RUN.log | sed 's/.*merged)=\([0-9]*\).*/\1/')
}
t11_run baseline "sleep 9.6"; BP=$T11P; BM=$T11M
t11_run through_aimem churn_aimem; AP=$T11P; AM=$T11M
t11_run plain_memory churn_plain; CP=$T11P; CM=$T11M
cat /dev/aimem | grep "^events" >> $L
echo "p99 us / misses per 12000: idle $BP/$BM, through /dev/aimem $AP/$AM, same workload without it $CP/$CM" >> $L
echo "| T11 | 1 kHz loop p99 (misses/12000): idle ${BP} us (${BM}), via /dev/aimem ${AP} us (${AM}), same load without it ${CP} us (${CM}) | MEASURED | $(basename $L) |" >> $RES
echo "[MEASURED] T11 idle ${BP}/${BM}  aimem ${AP}/${AM}  plain ${CP}/${CM}"
# ---------------------------------------------------------------- T21 hoarding (no handle quota to exhaust)
hdr T21 "weights need no handle; unused block handles are returned on release; safety still served"
on -u 1001:1001 -p 10r ./aimem_demo remap calib 200 >> $L 2>&1
i=0; while [ $i -lt 5 ]; do on -u 1001:1001 -p 10r ./orphan_handles hoardw 100 8 calib 6 > $E/hoardw${i}_run$RUN.log 2>&1 & i=$((i + 1)); done
sleep 1.2
on -u 1001:1001 -p 10r ./orphan_handles churn 600 8 >> $L 2>&1
cat /dev/aimem | grep "^mmap" >> $L
on -u 1002:1002 -p 60f ./aimem_demo safety 48 0 >> $L 2>&1
on -u 1002:1002 -p 60f ./aimem_demo safety 16 1 >> $L 2>&1
on -u 1001:1001 -p 10r ./aimem_demo weights calib >> $L 2>&1
sleep 5
cat $E/hoardw[0-4]_run$RUN.log >> $L   # separate files: concurrent writers would interleave
if has "mapped 'calib' 200 of 200" $L && [ "$(grep -c '800 lookups granted, 0 refused' $L)" = 5 ] &&
   has "600 of 600 rounds ok, 4800 block handles" $L && has "tier=1 granted 48 MiB" $L &&
   has "tier=1 granted 16 MiB" $L && has "calib mapped RO" $L; then
    rec T21 "200 remaps on one connection; 4000 weight lookups never mapped, none refused; 4800 unused block handles (limit 4096) returned on release; safety served" PASS "$(basename $L)"
else rec T21 "hoarding" FAIL "$(basename $L)"; fi
# ---------------------------------------------------------------- T22 recovery of legacy holders after driver kill -9 and restart
# Four holders: A stubborn background (should be killed), B stubborn safety (must not be killed, only accounted), C d8_client cooperator (reconnects and releases old memory,
# must not be killed), E background holder that exits on its own while the driver is down (its entry should be cleared, killing no process).
# All values come from /dev/aimem's recovery line and aimemctl recovery; decisions and recheck intervals come from slog2info's RECOVERY audit records.
hdr T22 "driver kill -9 + restart: stubborn background holder killed, safety holder kept, cooperating client untouched, exited holder cleared"
rvf() { grep '^recovery' /dev/aimem | sed -n "s/.* $1=\([0-9]*\).*/\1/p"; }   # read a numeric field from the recovery line
poolf() { grep '^pool' /dev/aimem | sed -n "s/.* $1=\([0-9]*\).*/\1/p"; }     # read a numeric field from the pool line
# wait up to $3 steps of 0.5 s until recovery-line field $1 equals $2
t22_wait() {
    n=0
    while [ $n -lt $3 ]; do
        [ "$(rvf $1)" = "$2" ] && return 0
        sleep 0.5
        n=$((n + 1))
    done
    return 1
}
t22_status() { echo "--- $1" >> $L; grep -E "^pool|^recovery" /dev/aimem >> $L; ./aimemctl recovery >> $L 2>&1; }
start_driver
on -u 1001:1001 -p 10r ./aimem_demo stubborn 16 120 > $E/T22_A_run$RUN.log 2>&1 &
on -u 1002:1002 -p 60f ./aimem_demo stubborn 16 120 safety > $E/T22_B_run$RUN.log 2>&1 &
on -u 1001:1001 -p 10r ./d8_client yolo 8 120 > $E/T22_C_run$RUN.log 2>&1 &
on -u 1001:1001 -p 10r ./aimem_demo stubborn 8 3 > $E/T22_E_run$RUN.log 2>&1 &
sleep 2
PA=$(sed -n 's/.*\[stubborn \([0-9]*\)\].*/\1/p' $E/T22_A_run$RUN.log | head -1)
PB=$(sed -n 's/.*\[stubborn \([0-9]*\)\].*/\1/p' $E/T22_B_run$RUN.log | head -1)
PE=$(sed -n 's/.*\[stubborn \([0-9]*\)\].*/\1/p' $E/T22_E_run$RUN.log | head -1)
PC=$(pidin -p d8_client 2>/dev/null | awk '/d8_client/ {print $1; exit}')
echo "pids: A(background stubborn)=$PA B(safety stubborn)=$PB C(d8_client)=$PC E(exits early)=$PE" >> $L
t22_status "before driver kill"
slay -9 -f devm-aimem
sleep 3.5                      # E exits on its own during this window (driver already stopped)
kill -0 $PE 2>/dev/null && echo "E still alive (unexpected)" >> $L || echo "E exited while driver was down" >> $L
for p in $PA $PB $PC; do kill -0 $p 2>/dev/null && echo "pid $p alive while driver down" >> $L || echo "pid $p NOT alive while driver down (unexpected)" >> $L; done
./devm-aimem -c $CONF > $E/driver_t22_run$RUN.log 2>&1 &
sleep 1.0
t22_status "driver restarted +1 s (inside Recovery_Grace)"
K1=$(rvf killed); CL1=$(rvf cleared); LB1=$(rvf legacy_bg); LS1=$(rvf legacy_safety); H1=$(rvf holders)
# after the grace period (default 2000 ms) A is killed and legacy background usage goes to zero
t22_wait killed 1 24; t22_wait legacy_bg 0 24
t22_status "after Recovery_Grace"
sleep 4                        # let the safety recheck records accumulate to recheck#5
t22_status "restart +9 s"
LS2=$(rvf legacy_safety); K2=$(rvf killed); LB2=$(rvf legacy_bg)
kill -0 $PA 2>/dev/null && A_ALIVE=1 || A_ALIVE=0
kill -0 $PB 2>/dev/null && B_ALIVE=1 || B_ALIVE=0
kill -0 $PC 2>/dev/null && C_ALIVE=1 || C_ALIVE=0
echo "alive after grace: A=$A_ALIVE B=$B_ALIVE C=$C_ALIVE" >> $L
# C releases: its arena under the new driver is returned too, after which background-tier usage should be 0
kill $PC 2>/dev/null
sleep 1
t22_status "after cooperating client C exited"
BG3=$(poolf background_used)
# B exits (releasing old memory): legacy safety usage should return to 0 within one recheck cycle
kill -9 $PB 2>/dev/null
t22_wait legacy_safety 0 12
t22_status "after safety holder B exited"
LS4=$(rvf legacy_safety); K4=$(rvf killed)
SL=$E/T22_slog_run$RUN.log
slog2info 2>/dev/null | grep RECOVERY > $SL
{ echo "--- slog2info RECOVERY records"; cat $SL; } >> $L
cat $E/T22_C_run$RUN.log >> $L
# recheck interval: time delta (ms) between consecutive recheck#N records for B. The timestamp field looks like 09:16:23.740
IV=$(grep "recheck#.*pid=$PB " $SL | awk '{ split($3, t, ":"); ms = (t[1] * 3600 + t[2] * 60 + t[3]) * 1000;
    if (n > 0) { d = ms - prev; if (min == "" || d < min) min = d; if (d > max) max = d }
    prev = ms; n++ } END { printf "%d %d %d", n, min, max }')
set -- $IV; RN=$1; RMIN=$2; RMAX=$3
echo "B recheck records=$RN interval min=${RMIN} ms max=${RMAX} ms" >> $L
echo "values: restart+1s killed=$K1 cleared=$CL1 legacy_bg=$LB1 legacy_safety=$LS1 holders=$H1; restart+9s legacy_safety=$LS2 killed=$K2 legacy_bg=$LB2; C gone background_used=$BG3; B gone legacy_safety=$LS4 killed=$K4" >> $L
# (a) stubborn background holder: KILL record, killed exactly 1, process gone, legacy background usage cleared
T22A=0
if has "decision=KILL pid=$PA tier=background" $SL && [ "$A_ALIVE" = 0 ] && [ "$K2" = 1 ] && [ "$LB2" = 0 ] &&
   [ "$LB1" = 25165824 ] && [ "$BG3" = 0 ]; then T22A=1; fi
# (b) safety holder: not killed, old 16 MiB counted in legacy_safety, back to 0 after exit, and no KILL against it
T22B=0
if has "decision=KEEP pid=$PB tier=safety" $SL && ! has "decision=KILL pid=$PB " $SL && [ "$B_ALIVE" = 1 ] &&
   [ "$LS1" = 16777216 ] && [ "$LS2" = 16777216 ] && [ "$LS4" = 0 ] && has "decision=CLEAR pid=$PB tier=safety" $SL; then T22B=1; fi
# (c) d8_client cooperator: still alive after the grace period, cleared rather than killed, logs show reconnect and a new arena
T22C=0
if [ "$C_ALIVE" = 1 ] && has "decision=CLEAR pid=$PC tier=background" $SL && ! has "decision=KILL pid=$PC " $SL &&
   has "reconnected" $E/T22_C_run$RUN.log && has "new arena: OK" $E/T22_C_run$RUN.log; then T22C=1; fi
# (d) holder that exited while the driver was down: identity check is absent and it is cleared, no KILL against it, killed still 0 one second after restart, killed finally exactly 1
T22D=0
if has "decision=CLEAR pid=$PE tier=background .*identity=absent" $SL && ! has "decision=KILL pid=$PE " $SL &&
   [ "$K1" = 0 ] && [ "$CL1" -ge 1 ] && [ "$K4" = 1 ]; then T22D=1; fi
# (e) recheck interval: at least 3 recheck records, every adjacent interval within 900..1300 ms
T22E=0
if [ "${RN:-0}" -ge 3 ] && [ "${RMIN:-0}" -ge 900 ] && [ "${RMAX:-99999}" -le 1300 ]; then T22E=1; fi
echo "sub-results: a=$T22A b=$T22B c=$T22C d=$T22D e=$T22E" >> $L
if [ $T22A = 1 ] && [ $T22B = 1 ] && [ $T22C = 1 ] && [ $T22D = 1 ] && [ $T22E = 1 ]; then
    rec T22 "after driver kill -9 + restart: stubborn background holder killed after grace, background_used 0; safety holder kept (16 MiB legacy, released to 0); d8_client untouched; exited holder cleared without a kill; recheck every ~1 s (n=$RN, ${RMIN}-${RMAX} ms)" PASS "$(basename $L)"
else rec T22 "restart recovery (a=$T22A b=$T22B c=$T22C d=$T22D e=$T22E)" FAIL "$(basename $L)"; fi
slay -9 -f aimem_demo d8_client 2>/dev/null
# ---------------------------------------------------------------- T23 restart after the journal is corrupted (requirements 2.9, 2.10, 2.12, 8.5)
# The three corruptions are independent: each one stops everything, deletes the journal file, restarts the driver, and sets up a stubborn safety holder (16 MiB),
# then kills the driver, corrupts the journal with journal_poke, and restarts the driver; no state carries over between the three modes.
#   a corrupt only copy A's entry: the other copy is readable and the accounting matches the undamaged case (legacy_safety=16 MiB, unattributed=0)
#   b corrupt both copies of the same entry: unattributed equals the bytes= from journal_poke's output, legacy is 0
#   c corrupt both headers: journal_lost +1, level pinned to critical (recovery line shows (unacked)), recovers after ack
# Permissions: uid 1001 running recovery ack / clear-unattributed must get EACCES (state unchanged); root (Loader_Uid) running clear-unattributed returns unattributed to 0.
hdr T23 "corrupted journal + restart: copy-A damage harmless, double-copy damage -> unattributed, both headers -> journal_lost + critical until ack; non-loader gets EACCES"
levelf() { grep '^level' /dev/aimem | awk '{print $2}'; }                      # current pressure level
t23_status() { echo "--- $1" >> $L; grep -E "^pool|^level|^recovery" /dev/aimem >> $L; ./aimemctl recovery >> $L 2>&1; }
# prepare one round: clear everything, rebuild the journal and holder, record journal_lost before corruption, finally kill the driver (the holder keeps running)
t23_setup() {
    stop_all
    rm -f /dev/shmem/aimem_journal
    start_driver
    on -u 1002:1002 -p 60f ./aimem_demo stubborn 16 120 safety > $E/T23_$1_holder_run$RUN.log 2>&1 &
    sleep 1.5
    XP=$(sed -n 's/.*\[stubborn \([0-9]*\)\].*/\1/p' $E/T23_$1_holder_run$RUN.log | head -1)
    XL0=$(rvf journal_lost)
    echo "=== mode $1: holder pid=$XP journal_lost before=$XL0" >> $L
    t23_status "mode $1 before driver kill"
    slay -9 -f devm-aimem
    sleep 1
}
# restart the driver after corruption and wait for it to be ready
t23_restart() {
    ./devm-aimem -c $CONF > $E/driver_t23$1_run$RUN.log 2>&1 &
    sleep 1.5
    t23_status "mode $1 after restart"
}
# uid 1001's ack and clear-unattributed should both get EACCES: returns 0 when both were denied
t23_deny() {
    DF=$E/T23_$1_deny_run$RUN.log
    : > $DF
    for op in ack clear-unattributed; do
        on -u 1001:1001 -p 10r ./aimemctl recovery $op >> $DF 2>&1
        echo "uid1001 recovery $op rc=$?" >> $DF
    done
    { echo "--- mode $1 uid 1001 attempts"; cat $DF; } >> $L
    [ "$(grep -c 'EACCES' $DF)" = 2 ] && [ "$(grep -c 'rc=1' $DF)" = 2 ]
}
# ---- mode a: corrupt only copy A's entry
t23_setup a
./journal_poke a > $E/T23_poke_a_run$RUN.log 2>&1
cat $E/T23_poke_a_run$RUN.log >> $L
XAB=$(sed -n 's/^JPOKE mode=. target=entry.* bytes=\([0-9]*\).*/\1/p' $E/T23_poke_a_run$RUN.log | head -1)
t23_restart a
AUA=$(rvf unattributed); ALS=$(rvf legacy_safety); ALB=$(rvf legacy_bg); ALOST=$(rvf journal_lost)
kill -0 $XP 2>/dev/null && AALIVE=1 || AALIVE=0
T23A=0
if [ -n "$XAB" ] && [ "$XAB" -gt 0 ] && [ "$ALS" = "$XAB" ] && [ "$AUA" = 0 ] && [ "$ALB" = 0 ] && [ "$ALOST" = "$XL0" ] &&
   [ "$AALIVE" = 1 ] && has "decoded .* 0 corrupt" $E/driver_t23a_run$RUN.log; then T23A=1; fi
echo "mode a: poked_bytes=$XAB legacy_safety=$ALS legacy_bg=$ALB unattributed=$AUA journal_lost=$ALOST holder_alive=$AALIVE -> a=$T23A" >> $L
# ---- mode b: corrupt both copies of the same entry
t23_setup b
./journal_poke b > $E/T23_poke_b_run$RUN.log 2>&1
cat $E/T23_poke_b_run$RUN.log >> $L
XBB=$(sed -n 's/^JPOKE mode=. target=entry.* bytes=\([0-9]*\).*/\1/p' $E/T23_poke_b_run$RUN.log | head -1)
t23_restart b
BUA=$(rvf unattributed); BLS=$(rvf legacy_safety); BLOST=$(rvf journal_lost)
T23B=0
if [ -n "$XBB" ] && [ "$XBB" -gt 0 ] && [ "$BUA" = "$XBB" ] && [ "$BLS" = 0 ] && [ "$BLOST" = "$XL0" ] &&
   has "decoded .* 1 corrupt" $E/driver_t23b_run$RUN.log; then T23B=1; fi
echo "mode b: poked_bytes=$XBB unattributed=$BUA legacy_safety=$BLS journal_lost=$BLOST -> b=$T23B" >> $L
# permissions: uid 1001 is denied and unattributed is unchanged; after root clears it returns to 0
T23D1=0
t23_deny b && [ "$(rvf unattributed)" = "$XBB" ] && T23D1=1
./aimemctl recovery clear-unattributed >> $L 2>&1
BUA2=$(rvf unattributed)
T23D2=0
[ "$BUA2" = 0 ] && T23D2=1
t23_status "mode b after root clear-unattributed"
echo "mode b perms: uid1001 denied+unchanged=$T23D1 root clear -> unattributed=$BUA2 ($T23D2)" >> $L
# ---- mode c: corrupt both headers
t23_setup c
./journal_poke c > $E/T23_poke_c_run$RUN.log 2>&1
cat $E/T23_poke_c_run$RUN.log >> $L
t23_restart c
CLOST=$(rvf journal_lost); CLV=$(levelf); CLS=$(rvf legacy_safety); CUA=$(rvf unattributed)
grep '^recovery' /dev/aimem | grep -q '(unacked)' && CUN=1 || CUN=0
T23C=0
if [ "$CLOST" = $((XL0 + 1)) ] && [ "$CLV" = critical ] && [ "$CUN" = 1 ] && [ "$CLS" = 0 ] && [ "$CUA" = 0 ]; then T23C=1; fi
echo "mode c: journal_lost=$CLOST (before $XL0) level=$CLV unacked=$CUN legacy_safety=$CLS unattributed=$CUA -> c=$T23C" >> $L
# uid 1001's ack is denied: still critical and still shows (unacked)
T23D3=0
t23_deny c && [ "$(levelf)" = critical ] && grep '^recovery' /dev/aimem | grep -q '(unacked)' && T23D3=1
# root ack: level recovers (the level is recomputed within the same devctl after ack), journal_lost stays unchanged
./aimemctl recovery ack >> $L 2>&1
CLV2=$(levelf); CLOST2=$(rvf journal_lost)
grep '^recovery' /dev/aimem | grep -q '(unacked)' && CUN2=1 || CUN2=0
t23_status "mode c after root ack"
T23C2=0
[ "$CLV2" != critical ] && [ "$CUN2" = 0 ] && [ "$CLOST2" = "$CLOST" ] && T23C2=1
echo "mode c perms: uid1001 denied+unchanged=$T23D3; after root ack level=$CLV2 unacked=$CUN2 journal_lost=$CLOST2 ($T23C2)" >> $L
# wrap-up: restore a clean driver environment for the later T17
stop_all
rm -f /dev/shmem/aimem_journal
start_driver
echo "sub-results: a=$T23A b=$T23B c=$T23C d(denied)=$T23D1/$T23D3 d(root clear)=$T23D2 c(ack recovers)=$T23C2" >> $L
if [ $T23A = 1 ] && [ $T23B = 1 ] && [ $T23C = 1 ] && [ $T23D1 = 1 ] && [ $T23D2 = 1 ] && [ $T23D3 = 1 ] && [ $T23C2 = 1 ]; then
    rec T23 "corrupt journal + restart: copy A only -> accounting unchanged (legacy ${ALS} B, unattributed 0); both copies -> unattributed ${BUA} B = poked bytes, root clear -> 0; both headers -> journal_lost +1, critical until ack; uid 1001 ack/clear -> EACCES" PASS "$(basename $L)"
else rec T23 "journal corruption (a=$T23A b=$T23B c=$T23C perms=$T23D1/$T23D2/$T23D3 ack=$T23C2)" FAIL "$(basename $L)"; fi
# ---------------------------------------------------------------- T17 driver crash (last: kills the driver)
hdr T17 "the driver itself is killed and restarted"
on -u 1001:1001 -p 10r ./d8_client yolo 8 8 > $E/d8c_run$RUN.log 2>&1 &
sleep 2
slay -9 -f devm-aimem
sleep 2
./devm-aimem -c $CONF > $E/driver2_run$RUN.log 2>&1 &
sleep 5
cat $E/d8c_run$RUN.log >> $L
if has "old weights still readable\+intact \| old arena still read/write" $L && has "remap 'yolo': OK, same checksum" $L && has "new arena: OK" $L; then
    rec T17 "mappings survive driver crash; reconnect + remap after restart" PASS "$(basename $L)"
else rec T17 "driver crash" FAIL "$(basename $L)"; fi

stop_all
{ echo; echo "**Total: $PASS passed, $FAIL failed**"; } >> $RES
echo "### TOTAL pass=$PASS fail=$FAIL"
echo "### END"
