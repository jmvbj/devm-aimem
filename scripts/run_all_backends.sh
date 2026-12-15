#!/bin/sh
# On the guest, run the full verification (verify_evidence T00-T23, T24, T25) and extra tests (T27, T28, T29, T30) for the three backends in turn, for background use with polling.
# Usage: nohup sh /data/run_all_backends.sh <system-RAM run#> <typed-memory run#> <PCI BAR run#> > /data/all_backends.out 2>&1 &
# Each backend's run number is independent; T26c needs a guest reboot and is run separately by host-side tests/t26c_reboot.sh.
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
