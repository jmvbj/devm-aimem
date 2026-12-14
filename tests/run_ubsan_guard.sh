#!/bin/sh
# 在目标机上用 UBSan 版驱动跑 PCI BAR 的 T28 与 T30（后台运行）：sh /data/run_ubsan_guard.sh <起始run号>
#   做法与 run_ubsan_target.sh 相同：先备份 /data/devm-aimem，换成 /data/san/devm-aimem-ubsan，跑完恢复并核对 cksum。
#   UBSan 报告写在驱动的 stderr，即 evidence 下各 driver*_run<N>.log，最后统计 "runtime error" 行数。
R=${1:?need run}
cd /data
export UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=0
export LD_LIBRARY_PATH=/data/san:/proc/boot
ORIG=$(cksum < /data/devm-aimem)
cp -p /data/devm-aimem /data/san/devm-aimem.orig || exit 1
cp /data/san/devm-aimem-ubsan /data/devm-aimem || exit 1
echo "[$(date)] 已替换为 UBSan 版，原驱动 cksum=$ORIG"
R1=$R; R2=$((R + 1))
echo "[$(date)] T28 run=$R1 PCI BAR"
A_CONF=/data/aimem_slots_pcibar.conf sh /data/t28_pcibar_realloc.sh $R1 > /data/t28_summary_run$R1.out 2>&1
echo "[$(date)] T30 run=$R2 PCI BAR"
A_CONF=/data/aimem_slots_pcibar.conf sh /data/t30_pcibar_guard.sh $R2 > /data/T30_summary_run$R2.out 2>&1
slay -f devm-aimem 2>/dev/null; sleep 1
echo "UBSan runtime error 行数: T28 驱动日志=$(cat /data/evidence/T28_driver_*_run$R1.log | grep -c 'runtime error')  T30 驱动日志=$(cat /data/evidence/T30_driver_*_run$R2.log | grep -c 'runtime error')"
cp -p /data/san/devm-aimem.orig /data/devm-aimem
NOW=$(cksum < /data/devm-aimem)
echo "[$(date)] 已恢复原驱动 cksum=$NOW 一致=$([ "$ORIG" = "$NOW" ] && echo 是 || echo 否)"
echo "[$(date)] UBSAN GUARD DONE"
