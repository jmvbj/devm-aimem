#!/bin/sh
# T28 block-overlap check after a PCI BAR driver kill -9 and restart (runs on the target): sh /data/t28_pcibar_realloc.sh <run#>
# Scenario: the accounting has headroom, but old blocks are still mapped by old holders while the new driver's dev_used is already cleared.
#   generation 1: create safety holder S1 first (8 MiB, created first => takes lower-numbered blocks), then background holder B1 (8 MiB);
#   kill -9 the driver; generation 2 starts (pcibar_init memsets all BAR blocks to zero and dev_used resets to zero);
#   then create new holders N1 (safety 8 MiB) and N2 (background 8 MiB), compare physical addresses and dev/ino, and observe S1's data integrity.
# Observe only, do not modify the driver. Depends on: t28_holder t28_jdump aimemctl devm-aimem (/data) and the PCI BAR config A_CONF.
D=/data
E=$D/evidence
RUN=${1:?need run}
A_CONF=${A_CONF:-$D/aimem_slots_pcibar.conf}
L=$E/T28_run$RUN.log
T=/tmp/t28
BLK=2048
mkdir -p $E $T
cd $D
stop_all() { slay -9 -f t28_holder 2>/dev/null; slay -f devm-aimem 2>/dev/null; sleep 1; }
start_driver() {   # $1 = generation tag
    ./devm-aimem -c $A_CONF > $E/T28_driver_$1_run$RUN.log 2>&1 &
    sleep 2.5
}
st() { ./aimemctl status 2>&1 | grep -E '^devm-aimem|^pool|^recovery'; }
# extract the list of physical addresses / dev:ino from an output file (sorted, one per line)
phys_of() { grep -o 'phys=0x[0-9a-f]*' $1 | sed 's/phys=//' | sort; }
obj_of()  { grep ' block ' $1 | sed 's/.*dev=\([0-9]*\) ino=\([0-9]*\).*/\1:\2/' | sort; }
{ echo "# T28: after a PCI BAR driver kill -9 and restart, does a new allocation overlap blocks still mapped by old holders"; echo "config: $A_CONF"; uname -a; date; echo; } > $L
stop_all
rm -f /dev/shmem/aimem_journal
echo "## generation 1: start the driver, create S1 (safety 8 MiB) first, B1 (background 8 MiB) second" >> $L
start_driver G1
grep 'arena backend' $E/T28_driver_G1_run$RUN.log >> $L
on -u 1002:1002 -p 60f ./t28_holder 51 8 $BLK 240 > $T/s1.out 2>&1 &
sleep 3
on -u 1001:1001 -p 10r ./t28_holder 42 8 $BLK 240 > $T/b1.out 2>&1 &
sleep 3
echo "--- S1 output" >> $L; cat $T/s1.out >> $L
echo "--- B1 output" >> $L; cat $T/b1.out >> $L
echo "--- driver state (before kill -9)" >> $L; st >> $L
echo "--- journal entries (before kill -9, the dev:ino recorded by old holders)" >> $L; ./t28_jdump >> $L 2>&1
slay -9 -f devm-aimem
sleep 1
echo >> $L
echo "## after kill -9 the driver: are the holders still running" >> $L
pidin -p t28_holder 2>/dev/null | head -4 >> $L
echo "## generation 2: restart the driver (pcibar_init rebuilds and zeroes the blocks, dev_used resets to zero)" >> $L
start_driver G2
grep -E 'arena backend|journal' $E/T28_driver_G2_run$RUN.log >> $L
echo "--- driver state (immediately after restart)" >> $L; st >> $L
echo "--- journal entries (immediately after restart)" >> $L; ./t28_jdump >> $L 2>&1
echo "--- after the grace period (B1 should be killed, S1 kept)" >> $L
sleep 4
st >> $L
echo "--- holder processes" >> $L; pidin -p t28_holder 2>/dev/null | head -4 >> $L
echo >> $L
echo "## new allocations: N1 (safety 8 MiB), N2 (background 8 MiB)" >> $L
on -u 1002:1002 -p 60f ./t28_holder 4e 8 $BLK 12 > $T/n1.out 2>&1 &
sleep 3
on -u 1001:1001 -p 10r ./t28_holder 4f 8 $BLK 12 > $T/n2.out 2>&1 &
sleep 3
echo "--- N1 output" >> $L; cat $T/n1.out >> $L
echo "--- N2 output" >> $L; cat $T/n2.out >> $L
echo "--- driver state (after the new allocations)" >> $L; st >> $L
echo "--- journal entries (after the new allocations)" >> $L; ./t28_jdump >> $L 2>&1
sleep 8
echo >> $L
echo "## full output of S1 / B1 across the whole run (to observe integrity changes)" >> $L
echo "--- S1" >> $L; cat $T/s1.out >> $L
echo "--- B1" >> $L; cat $T/b1.out >> $L
echo "--- N1" >> $L; cat $T/n1.out >> $L
echo "--- N2" >> $L; cat $T/n2.out >> $L
echo >> $L
echo "## comparison" >> $L
phys_of $T/s1.out > $T/p_s1; phys_of $T/b1.out > $T/p_b1; phys_of $T/n1.out > $T/p_n1; phys_of $T/n2.out > $T/p_n2
obj_of $T/s1.out > $T/o_s1;  obj_of $T/b1.out > $T/o_b1;  obj_of $T/n1.out > $T/o_n1;  obj_of $T/n2.out > $T/o_n2
cat $T/p_n1 $T/p_n2 | sort > $T/p_new
cat $T/o_n1 $T/o_n2 | sort > $T/o_new
OV_S1=$(comm -12 $T/p_s1 $T/p_new | wc -l | tr -d ' ')
OV_B1=$(comm -12 $T/p_b1 $T/p_new | wc -l | tr -d ' ')
OVO_S1=$(comm -12 $T/o_s1 $T/o_new | wc -l | tr -d ' ')
OV_N=$(comm -12 $T/p_n1 $T/p_n2 | wc -l | tr -d ' ')
echo "S1 physical blocks: $(tr '\n' ' ' < $T/p_s1)" >> $L
echo "B1 physical blocks: $(tr '\n' ' ' < $T/p_b1)" >> $L
echo "N1 physical blocks: $(tr '\n' ' ' < $T/p_n1)" >> $L
echo "N2 physical blocks: $(tr '\n' ' ' < $T/p_n2)" >> $L
echo "S1 dev:ino: $(tr '\n' ' ' < $T/o_s1)" >> $L
echo "N1+N2 dev:ino: $(tr '\n' ' ' < $T/o_new)" >> $L
echo "overlap: S1 vs new blocks physical overlap=${OV_S1} blocks; B1 vs new blocks physical overlap=${OV_B1} blocks (if B1 was already killed this only reflects allocation history); S1 vs new blocks same dev:ino=${OVO_S1}; N1 vs N2 physical overlap=${OV_N} blocks" >> $L
S1C=$(grep -c "CORRUPT" $T/s1.out)
S1X=$(grep -c "content source changed.*tag=4e" $T/s1.out)
echo "S1 (old safety holder, process still alive) integrity events: CORRUPT line count=$S1C; lines where the content source became N1 tag=4e = $S1X (>0 means S1's region was overwritten by data N1 wrote)" >> $L
echo "note: after the fix the generation-2 driver no longer zeroes blocks held by a surviving old holder (journal blockmap isolation), so S1 data should stay intact; the unfixed old version used to turn this all-zero here" >> $L
# return-to-pool check: after killing the surviving old holder S1, its isolated blocks should be zeroed and returned to the pool (the driver's in-use block count drops by S1's block count)
used_of() { ./aimemctl status 2>&1 | grep -E '^devm-aimem' | sed -n 's/.*(\([0-9]*\)\/[0-9]* blocks in use).*/\1/p'; }
sleep 10   # wait for the N1/N2 holders to finish (each holds for 12 s) so their blocks are not counted in S1's freed amount
USED_B=$(used_of)
echo "--- before killing S1: driver in-use block count $USED_B" >> $L
slay -9 -f t28_holder
sleep 4
USED_A=$(used_of)
echo "--- after killing S1: driver in-use block count $USED_A (should be 4 fewer, S1's blocks)" >> $L
slog2info 2>/dev/null | grep -E 'released after old holder' | tail -6 >> $L
FREED=$((USED_B - USED_A))
echo "blocks returned to the pool after S1 ended=$FREED" >> $L
if [ "$OV_S1" = 0 ] && [ "$FREED" = 4 ] && [ "$OVO_S1" = 0 ] && [ "$OV_N" = 0 ] && [ "$S1C" = 0 ] && [ "$S1X" = 0 ]; then VERDICT=PASS; else VERDICT=FAIL; fi
echo "### T28 VERDICT=$VERDICT (new blocks are physically disjoint from the surviving old holder S1's blocks, different dev:ino, S1 data intact, and S1's 4 blocks returned to the pool after it ended)" | tee -a $L
stop_all
echo "### T28 SUMMARY ov_s1_phys=$OV_S1 ov_b1_phys=$OV_B1 ov_s1_devino=$OVO_S1 ov_n1_n2=$OV_N s1_corrupt_lines=$S1C s1_saw_n1_data=$S1X" | tee -a $L
