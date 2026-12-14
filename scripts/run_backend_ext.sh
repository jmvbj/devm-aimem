#!/bin/sh
# 在客户机上对一个后端依次运行补测 T27、T28（仅 PCI BAR）、T29、T30（系统内存与 PCI BAR），供后台运行并轮询。
# T26c 需要宿主侧监视器与客户机重启，不在此脚本内，由 tests/t26c_reboot.sh 在 WSL 上运行。
# 用法: sh /data/run_backend_ext.sh <run号> <主配置> <槽位配置> <后端: sysmem|tymem|pcibar>
#   T27/T29 用主配置；T28/T30 用槽位配置（与 T24/T25 一致）。T30 在 tymem 后端不适用，跳过。
RUN=${1:?need run}
CONF=${2:?need conf}
SLOTS=${3:?need slots conf}
BK=${4:?need backend}
cd /data
echo "[$(date)] T27 start"
A_CONF=$CONF sh /data/t27_mapfail.sh $RUN > /data/T27_summary_run$RUN.out 2>&1
echo "[$(date)] T27 rc=$?"
if [ "$BK" = pcibar ]; then
    echo "[$(date)] T28 start"
    A_CONF=$SLOTS sh /data/t28_pcibar_realloc.sh $RUN > /data/T28_summary_run$RUN.out 2>&1
    echo "[$(date)] T28 rc=$?"
fi
echo "[$(date)] T29 start"
CONF=$CONF sh /data/t29_old_journal.sh $RUN > /data/T29_summary_run$RUN.out 2>&1
echo "[$(date)] T29 rc=$?"
if [ "$BK" != tymem ]; then
    echo "[$(date)] T30 start"
    A_CONF=$SLOTS sh /data/t30_pcibar_guard.sh $RUN > /data/T30_summary_run$RUN.out 2>&1
    echo "[$(date)] T30 rc=$?"
fi
echo "[$(date)] EXT DONE"
