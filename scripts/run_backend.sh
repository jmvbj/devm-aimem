#!/bin/sh
# 在客户机上对一个后端依次运行 verify_evidence.sh（T00-T23）、T24、T25，供后台运行并轮询。
# 用法: sh /data/run_backend.sh <run号> <主配置> <槽位配置>
#   例: sh /data/run_backend.sh 62 /data/aimem_tymem.conf /data/aimem_slots_tymem.conf
RUN=${1:?need run}
CONF=${2:?need conf}
SLOTS=${3:?need slots conf}
export CONF
cd /data
echo "[$(date)] verify_evidence start run=$RUN CONF=$CONF"
sh /data/verify_evidence.sh $RUN > /data/full$RUN.out 2>&1
echo "[$(date)] verify_evidence rc=$?"
echo "[$(date)] T24 start"
W_CONF=$CONF A_CONF=$SLOTS sh /data/t24_slots.sh $RUN > /data/T24_summary_run$RUN.out 2>&1
echo "[$(date)] T24 rc=$?"
echo "[$(date)] T25 start"
A_CONF=$SLOTS sh /data/t25_arena_slots.sh $RUN > /data/T25_summary_run$RUN.out 2>&1
echo "[$(date)] T25 rc=$?"
echo "[$(date)] ALL DONE"
