#!/bin/sh
# Run the key tests on the target with the UBSan driver (background): sh /data/run_ubsan_target.sh <start run#>
#   First back up /data/devm-aimem, then put /data/san/devm-aimem-ubsan at /data/devm-aimem (the test scripts start and stop the driver by that name),
#   run in order: verify_evidence (PCI BAR config), verify_evidence (system RAM config), T28 (PCI BAR block overlap after restart);
#   finally restore the original driver and verify sha256 (cksum). UBSan reports go to the driver's stderr, i.e. each driver*_run<N>.log under evidence.
R=${1:?need run}
cd /data
export UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=0
export LD_LIBRARY_PATH=/data/san:/proc/boot
ORIG=$(cksum < /data/devm-aimem)
cp -p /data/devm-aimem /data/san/devm-aimem.orig || exit 1
cp /data/san/devm-aimem-ubsan /data/devm-aimem || exit 1
echo "[$(date)] swapped in the UBSan build, original driver cksum=$ORIG"
R1=$R; R2=$((R + 1)); R3=$((R + 2))
echo "[$(date)] verify_evidence run=$R1 PCI BAR"
CONF=/data/aimem_pcibar.conf sh /data/verify_evidence.sh $R1 > /data/full$R1.out 2>&1
echo "[$(date)] verify_evidence run=$R2 system RAM"
CONF=/data/aimem.conf sh /data/verify_evidence.sh $R2 > /data/full$R2.out 2>&1
echo "[$(date)] T28 run=$R3 PCI BAR"
A_CONF=/data/aimem_slots_pcibar.conf sh /data/t28_pcibar_realloc.sh $R3 > /data/t28_summary_run$R3.out 2>&1
slay -f devm-aimem 2>/dev/null; sleep 1
cp -p /data/san/devm-aimem.orig /data/devm-aimem
NOW=$(cksum < /data/devm-aimem)
echo "[$(date)] restored the original driver cksum=$NOW match=$([ "$ORIG" = "$NOW" ] && echo yes || echo no)"
echo "[$(date)] UBSAN ALL DONE"
