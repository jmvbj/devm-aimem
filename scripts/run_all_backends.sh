#!/bin/sh
# 在客户机上依次对三个后端运行全量验证（verify_evidence T00-T23、T24、T25）与补测（T27、T28、T29、T30），供后台运行并轮询。
# 用法: nohup sh /data/run_all_backends.sh <系统内存run号> <typed-memory run号> <PCI BAR run号> > /data/all_backends.out 2>&1 &
# 每个后端的 run 号各自独立；T26c 需要重启客户机，由宿主侧 tests/t26c_reboot.sh 另行运行。
R1=${1:?need sysmem run}
R2=${2:?need tymem run}
R3=${3:?need pcibar run}
cd /data
echo "[$(date)] ===== sysmem run=$R1"
sh /data/run_backend.sh $R1 /data/aimem.conf /data/aimem_slots.conf > /data/backend_run$R1.out 2>&1
sh /data/run_backend_ext.sh $R1 /data/aimem.conf /data/aimem_slots.conf sysmem > /data/backend_ext_run$R1.out 2>&1
echo "[$(date)] ===== tymem run=$R2"
sh /data/run_backend.sh $R2 /data/aimem_tymem.conf /data/aimem_slots_tymem.conf > /data/backend_run$R2.out 2>&1
sh /data/run_backend_ext.sh $R2 /data/aimem_tymem.conf /data/aimem_slots_tymem.conf tymem > /data/backend_ext_run$R2.out 2>&1
echo "[$(date)] ===== pcibar run=$R3"
sh /data/run_backend.sh $R3 /data/aimem_pcibar.conf /data/aimem_slots_pcibar.conf > /data/backend_run$R3.out 2>&1
sh /data/run_backend_ext.sh $R3 /data/aimem_pcibar.conf /data/aimem_slots_pcibar.conf pcibar > /data/backend_ext_run$R3.out 2>&1
echo "[$(date)] ALL BACKENDS DONE"
