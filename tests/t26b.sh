#!/bin/bash
# T26 supplement: state after a VM cold reboot (QEMU process stopped and started again)
. ~/btop-qnx8-port/scripts/common.sh
OUT=~/qnx-projects/aimem-qnx8/docs/evidence/T26_coldboot_run${1:?}.log
exec > >(tee $OUT) 2>&1
echo "# T26 supplement: after a cold reboot (stop + start)"; date
qnx_ssh 'pidin info | head -1; echo "--- /dev/shmem"; ls -la /dev/shmem; ls -la /dev/shmem/aimem_journal 2>&1; echo "--- /data marker file (written before reboot)"; cat /data/t26_marker; echo "--- old holder processes"; pidin -p aimem_demo 2>&1 | head -3
cd /data; ./devm-aimem -c /data/aimem.conf > /tmp/t26_drv2.log 2>&1 &
n=0; while [ ! -e /dev/aimem ] && [ $n -lt 30 ]; do sleep 1; n=$((n+1)); done
grep journal /tmp/t26_drv2.log; ./aimemctl status | grep -E "^recovery|^pool"; slog2info 2>/dev/null | grep -E "JOURNAL" | tail -3; ls -la /dev/shmem/aimem_journal; slay -f devm-aimem; sleep 1'
echo "### T26 COLD END"
