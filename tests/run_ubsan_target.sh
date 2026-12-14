#!/bin/sh
# 在目标机上用 UBSan 版驱动跑关键测试（后台运行）：sh /data/run_ubsan_target.sh <起始run号>
#   先备份 /data/devm-aimem，再把 /data/san/devm-aimem-ubsan 放到 /data/devm-aimem（测试脚本按此名启动与结束驱动），
#   依次跑：verify_evidence（PCI BAR 配置）、verify_evidence（系统内存配置）、T28（PCI BAR 重启后块重叠）；
#   最后恢复原驱动并核对 sha256（cksum）。UBSan 报告写在驱动的 stderr，即 evidence 下各 driver*_run<N>.log。
R=${1:?need run}
cd /data
export UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=0
export LD_LIBRARY_PATH=/data/san:/proc/boot
ORIG=$(cksum < /data/devm-aimem)
cp -p /data/devm-aimem /data/san/devm-aimem.orig || exit 1
cp /data/san/devm-aimem-ubsan /data/devm-aimem || exit 1
echo "[$(date)] 已替换为 UBSan 版，原驱动 cksum=$ORIG"
R1=$R; R2=$((R + 1)); R3=$((R + 2))
echo "[$(date)] verify_evidence run=$R1 PCI BAR"
CONF=/data/aimem_pcibar.conf sh /data/verify_evidence.sh $R1 > /data/full$R1.out 2>&1
echo "[$(date)] verify_evidence run=$R2 系统内存"
CONF=/data/aimem.conf sh /data/verify_evidence.sh $R2 > /data/full$R2.out 2>&1
echo "[$(date)] T28 run=$R3 PCI BAR"
A_CONF=/data/aimem_slots_pcibar.conf sh /data/t28_pcibar_realloc.sh $R3 > /data/t28_summary_run$R3.out 2>&1
slay -f devm-aimem 2>/dev/null; sleep 1
cp -p /data/san/devm-aimem.orig /data/devm-aimem
NOW=$(cksum < /data/devm-aimem)
echo "[$(date)] 已恢复原驱动 cksum=$NOW 一致=$([ "$ORIG" = "$NOW" ] && echo 是 || echo 否)"
echo "[$(date)] UBSAN ALL DONE"
