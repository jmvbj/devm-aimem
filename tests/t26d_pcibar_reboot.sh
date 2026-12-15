#!/bin/bash
# T26d: guest full reboot with the PCI BAR backend (runs on WSL): bash t26d_pcibar_reboot.sh <run#>
# Use scripts/qnx_vm_reboot.sh (shutdown, without -b) for an in-guest reboot and observe:
#   1) before reboot: driver and holders running; scan the ivshmem backing file on the host and count pages with the holder fill (0x5A)
#   2) after reboot, before the driver starts: is the ivshmem content still there (the QEMU backing file lives on the host, a guest reset should not clear it)
#   3) after reboot start the driver: journal (/dev/shmem is lost on reboot), old holders (the processes are gone), the driver recovery path, and whether the BAR blocks were cleared
# Environment variable HARD=1: use the QEMU monitor system_reset (hard reset) as a control, to distinguish "a guest reset does not clear ivshmem" from "during shutdown the driver reclaims and clears the blocks"
# Prerequisite: the VM is started by scripts/qnx_vm_start.sh; /data has devm-aimem, aimem_demo, aimemctl, and aimem_pcibar.conf
. ~/btop-qnx8-port/scripts/common.sh
RUN=${1:?need run}
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=$HERE/../docs/evidence/T26d_run$RUN.log
QO=~/qnx_images/x86_64/output
exec > >(tee $OUT) 2>&1
g() { timeout "${T:-60}" ssh "${QNX_SSH_OPTS[@]}" -p "$QNX_SSH_PORT" root@127.0.0.1 "$@"; }
scan() { python3 $HERE/bar_scan.py "$1"; }
CONF=${CONF:-/data/aimem_pcibar.conf}
DRV="cd /data; ./devm-aimem -c $CONF > /tmp/t26d_drv.log 2>&1 &
n=0; while [ ! -e /dev/aimem ] && [ \$n -lt 30 ]; do sleep 1; n=\$((n+1)); done; echo \"waited \${n} s for the driver to be ready\""
echo "# T26d: PCI BAR backend full reboot"; date; echo "driver config: $CONF"
echo "QEMU reset count (start): $(grep -c 'CPU Reset' $QO/qemu_debug.log)"
echo; echo "## 1 before reboot: driver + background holder 8 MiB + safety holder 16 MiB (both write the 0x5A fill)"
g "slay -9 -f aimem_demo 2>/dev/null; slay -f devm-aimem 2>/dev/null; sleep 1; rm -f /dev/shmem/aimem_journal
$DRV
on -u 1001:1001 -p 10r ./aimem_demo stubborn 8 900 > /tmp/t26d_bg.out 2>&1 &
on -u 1002:1002 -p 60f ./aimem_demo stubborn 16 900 safety > /tmp/t26d_sf.out 2>&1 &
sleep 4; cat /tmp/t26d_bg.out /tmp/t26d_sf.out
grep journal /tmp/t26d_drv.log; ./aimemctl status | grep -E '^devm-aimem|^pool|^recovery'; ls -la /dev/shmem/aimem_journal; sync"
scan "before reboot"
if [ "${HARD:-0}" = 1 ]; then
  # extra control: QEMU monitor system_reset (like pressing the reset button); guest processes skip a normal shutdown, so the driver has no chance to reclaim the holders' blocks
  echo; echo "## 2 hard reset (QEMU monitor system_reset, driver and holders skip shutdown)"
  echo system_reset | timeout 6 socat - UNIX-CONNECT:$QO/qemu_mon.sock > /dev/null 2>&1
  sleep 8
  t0=$SECONDS
  until timeout 6 ssh "${QNX_SSH_OPTS[@]}" -o ConnectTimeout=3 -p "$QNX_SSH_PORT" root@127.0.0.1 true 2>/dev/null; do
    [ $((SECONDS - t0)) -gt 120 ] && { echo "ssh did not recover within 120 s"; break; }; sleep 3
  done
else
  echo; echo "## 2 full reboot (scripts/qnx_vm_reboot.sh, without -b)"
  bash $HERE/../scripts/qnx_vm_reboot.sh 120
fi
echo "QEMU reset count (after reboot): $(grep -c 'CPU Reset' $QO/qemu_debug.log)"
echo "--- guest state after reboot (driver not started yet)"
g 'pidin info | head -1; echo "--- /dev/shmem"; ls -la /dev/shmem; echo "--- old holder and driver processes"; pidin -p aimem_demo 2>&1 | head -3; pidin -p devm-aimem 2>&1 | head -3; ls /dev/aimem 2>&1'
scan "after reboot, before driver start"
echo; echo "## 3 after reboot start the driver (same config)"
g "$DRV
echo '--- driver log'; cat /tmp/t26d_drv.log | grep -E 'journal|pci-bar|arena backend|ready'
./aimemctl status | grep -E '^devm-aimem|^pool|^recovery'; ./aimemctl recovery 2>&1 | head -8"
scan "after driver start"
echo "--- after start, create an arena on the new driver to confirm it works (whether old content was cleared is judged by the host-side scan, not read back here)"
g 'cd /data; on -u 1001:1001 -p 10r ./aimem_demo stubborn 8 2 2>&1; ./aimemctl status | grep -E "^devm-aimem|^pool"; slay -f devm-aimem; sleep 1'
echo "### T26d END"
