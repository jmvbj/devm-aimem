#!/bin/sh
# Run PCI BAR T28 and T30 on the target with the UBSan driver (background): sh /data/run_ubsan_guard.sh <start run#>
#   Same approach as run_ubsan_target.sh: back up /data/devm-aimem, swap in /data/san/devm-aimem-ubsan, then restore and verify cksum when done.
#   UBSan reports go to the driver's stderr, i.e. each driver*_run<N>.log under evidence; at the end it counts the "runtime error" lines.
R=${1:?need run}
cd /data
export UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=0
export LD_LIBRARY_PATH=/data/san:/proc/boot
ORIG=$(cksum < /data/devm-aimem)
cp -p /data/devm-aimem /data/san/devm-aimem.orig || exit 1
cp /data/san/devm-aimem-ubsan /data/devm-aimem || exit 1
echo "[$(date)] swapped in the UBSan build, original driver cksum=$ORIG"
R1=$R; R2=$((R + 1))
echo "[$(date)] T28 run=$R1 PCI BAR"
A_CONF=/data/aimem_slots_pcibar.conf sh /data/t28_pcibar_realloc.sh $R1 > /data/t28_summary_run$R1.out 2>&1
echo "[$(date)] T30 run=$R2 PCI BAR"
A_CONF=/data/aimem_slots_pcibar.conf sh /data/t30_pcibar_guard.sh $R2 > /data/T30_summary_run$R2.out 2>&1
slay -f devm-aimem 2>/dev/null; sleep 1
echo "UBSan runtime error line count: T28 driver log=$(cat /data/evidence/T28_driver_*_run$R1.log | grep -c 'runtime error')  T30 driver log=$(cat /data/evidence/T30_driver_*_run$R2.log | grep -c 'runtime error')"
cp -p /data/san/devm-aimem.orig /data/devm-aimem
NOW=$(cksum < /data/devm-aimem)
echo "[$(date)] restored the original driver cksum=$NOW match=$([ "$ORIG" = "$NOW" ] && echo yes || echo no)"
echo "[$(date)] UBSAN GUARD DONE"
