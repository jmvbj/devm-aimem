#!/bin/bash
# T26 journal persistence after a full reboot (runs on WSL, driving the VM over ssh): bash t26_reboot.sh <run#>
# Note: the "shutdown -b" this script issues means "shut down, do not reboot" on QNX, so the guest does not actually reboot (see tests/t26c_reboot.sh and docs/FAILURE_MODEL.md 3.5).
# It is kept only to reproduce the run59/run60 evidence; to test a real reboot use t26c_reboot.sh.
. ~/btop-qnx8-port/scripts/common.sh
RUN=${1:?need run}
OUT=~/qnx-projects/aimem-qnx8/docs/evidence/T26_run$RUN.log
exec > >(tee $OUT) 2>&1
echo "# T26: persistence of /dev/shmem/aimem_journal after a full reboot"; date
echo "## before reboot: start two holders then kill -9 the driver to leave entries in the journal"
qnx_ssh 'cd /data; slay -9 -f aimem_demo 2>/dev/null; slay -f devm-aimem 2>/dev/null; sleep 1
./devm-aimem -c /data/aimem.conf > /tmp/t26_drv1.log 2>&1 &
n=0; while [ ! -e /dev/aimem ] && [ $n -lt 30 ]; do sleep 1; n=$((n+1)); done; echo "waited ${n} s for the driver to be ready"
on -u 1001:1001 -p 10r ./aimem_demo stubborn 8 600 > /tmp/t26_bg.out 2>&1 &
on -u 1002:1002 -p 60f ./aimem_demo stubborn 16 600 safety > /tmp/t26_sf.out 2>&1 &
sleep 5
cat /tmp/t26_bg.out /tmp/t26_sf.out
slay -9 -f devm-aimem; sleep 1
echo "--- /dev/shmem (before reboot)"; ls -la /dev/shmem
echo "--- journal file cksum and first 64 bytes (before reboot)"; cksum /dev/shmem/aimem_journal; hd -n 64 /dev/shmem/aimem_journal | head -6
echo "--- boot time"; pidin info | head -1
echo "--- is /data persistent (write a marker file)"; date > /data/t26_marker; cat /data/t26_marker
sync'
echo "## issue the reboot command (shutdown -b)"
qnx_ssh 'shutdown -b' ; echo "shutdown command return code: $?"
T0=$SECONDS
sleep 15
echo "## wait for the VM to accept ssh again (up to 240 s)"
UP=0
while [ $((SECONDS - T0)) -lt 150 ]; do
  if ssh "${QNX_SSH_OPTS[@]}" -o ConnectTimeout=8 -p "$QNX_SSH_PORT" root@127.0.0.1 true 2>/dev/null; then UP=1; break; fi
  sleep 3
done
echo "ssh available again: $UP, took $((SECONDS - T0)) s"
if [ $UP != 1 ]; then echo "VM did not recover within 240 s"; exit 1; fi
sleep 5
echo "## after reboot"
qnx_ssh 'pidin info | head -1; echo "--- /dev/shmem (after reboot)"; ls -la /dev/shmem; echo "--- does the journal file exist"; ls -la /dev/shmem/aimem_journal 2>&1; echo "--- are the old holder processes still there"; pidin -p aimem_demo 2>&1 | head -3; echo "--- /data marker file"; cat /data/t26_marker 2>&1'
echo "## after reboot start the driver and check the journal state"
qnx_ssh 'cd /data; ./devm-aimem -c /data/aimem.conf > /tmp/t26_drv2.log 2>&1 & n=0; while [ ! -e /dev/aimem ] && [ $n -lt 30 ]; do sleep 1; n=$((n+1)); done; grep journal /tmp/t26_drv2.log; ./aimemctl status | grep -E "^recovery|^pool"; slog2info 2>/dev/null | grep -E "JOURNAL" | tail -3; ls -la /dev/shmem/aimem_journal; slay -f devm-aimem; sleep 1'
echo "### T26 END"
