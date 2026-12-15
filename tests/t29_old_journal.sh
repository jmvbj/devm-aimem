#!/bin/sh
# T29 compatibility behavior with an old (JNL_VERSION=1, 576-byte entries) journal file (runs on the target): sh /data/t29_old_journal.sh <run#>
# The old journal file is 221328 bytes total, the new one 224400. The driver decides the format by file size; a mismatch triggers a full rebuild and journal_lost +1.
# Two old-file variants: phase A all-zero content; phase B writes the magic AIMJ and version=1 in the first 8 bytes with the rest random (not a file a real old driver produced, only exercising the size-based decision path).
# Each phase checks: the driver starts, the log shows a size mismatch notice, aimemctl's journal_lost=1, the file is the new size after restart,
# then restarts the driver once more to confirm journal_lost is not incremented again and the new journal decodes fine.
# Also checks the level line: critical after rebuild and before root ack, no longer critical after ack (previously only inferred from the code, not measured).
D=/data
E=$D/evidence
RUN=${1:?need run}
CONF=${CONF:-$D/aimem.conf}
L=$E/T29_run$RUN.log
J=/dev/shmem/aimem_journal
cd $D
stop_all() { slay -9 -f aimem_demo 2>/dev/null; slay -f devm-aimem 2>/dev/null; sleep 1; }
start_driver() {   # $1 = log label
    ./devm-aimem -c $CONF > $E/T29_driver_$1_run$RUN.log 2>&1 &
    n=0; while [ ! -e /dev/aimem ] && [ $n -lt 30 ]; do sleep 1; n=$((n+1)); done
    sleep 1
}
{ echo "# T29: old journal file compatibility"; echo "config: $CONF"; uname -a; date; echo; } > $L
PASS=0
seg() {   # $1=label $2=command that builds the old file
    echo "## $1" >> $L
    stop_all
    rm -f $J
    eval "$2"
    echo "old file size: $(ls -l $J | awk '{print $5}') bytes" >> $L
    start_driver "$3"
    echo "--- journal lines in the driver log" >> $L
    grep journal $E/T29_driver_$3_run$RUN.log >> $L
    ./aimemctl status | grep -E '^recovery' >> $L
    LOST1=$(./aimemctl recovery 2>&1 | grep '^journal_lost' | cut -d= -f2)
    SZ=$(ls -l $J | awk '{print $5}')
    echo "file size after rebuild: $SZ bytes (new format should be 224400)  journal_lost=$LOST1 (should be 1)" >> $L
    # level check: after an old-format journal is rebuilt it is critical before root ack; no longer critical after ack (the level is recomputed when /dev/aimem is read)
    LV1=$(grep '^level' /dev/aimem | awk '{print $2}')
    ./aimemctl recovery ack >> $L 2>&1
    LV2=$(grep '^level' /dev/aimem | awk '{print $2}')
    echo "level: before ack=$LV1 (should be critical) after ack=$LV2 (should not be critical)" >> $L
    LVOK=0; [ "$LV1" = critical ] && [ "$LV2" != critical ] && LVOK=1
    stop_all
    start_driver "$3"b
    echo "--- journal lines in the driver log for the second restart (new-format file)" >> $L
    grep journal $E/T29_driver_$3b_run$RUN.log >> $L
    LOST2=$(./aimemctl recovery 2>&1 | grep '^journal_lost' | cut -d= -f2)
    echo "journal_lost after the second restart=$LOST2 (should still be 1, not incremented again)" >> $L
    ok=0
    [ "$SZ" = 224400 ] && [ "$LOST1" = 1 ] && [ "$LOST2" = 1 ] && grep -q 'size 221328 != 224400' $E/T29_driver_$3_run$RUN.log && [ "$LVOK" = 1 ] && ok=1
    echo "verdict $3: $ok" >> $L
    echo >> $L
    stop_all
    PASS=$((PASS + ok))
}
seg "phase A: old-size all-zero file" "dd if=/dev/zero of=$J bs=221328 count=1 2>/dev/null" A
seg "phase B: old-size file with the old magic and a version=1 header appearance" "dd if=/dev/urandom of=$J bs=221328 count=1 2>/dev/null; printf 'AIMJ\\001\\000\\000\\000' | dd of=$J bs=1 count=8 conv=notrunc 2>/dev/null" B
rm -f $J
echo "### T29 SUMMARY pass=$PASS/2" | tee -a $L
