#!/bin/bash
# T26 supplement (runs on WSL, driving the VM over ssh and the QEMU monitor): bash t26c_reboot.sh <run#>
#   phase A  driver kill -9: the journal file survives, after restarting the driver the old entries are read back (holders are running)
#   phase B  in-guest warm reboot (shutdown, default reboot): reboot while both the driver and holders are running, then observe /dev/shmem and the journal state after the driver restarts
#   phase C  control: shutdown -b on QNX means "shut down, do not reboot"; the guest stops at HLT and host-side ssh times out (previously mistaken for a reboot)
# Prerequisite: the VM is started by scripts/qnx_vm_start.sh (with a monitor socket and a cpu_reset log)
. ~/btop-qnx8-port/scripts/common.sh
RUN=${1:?need run}
OUTD=~/qnx-projects/aimem-qnx8/docs/evidence
OUT=$OUTD/T26c_run$RUN.log
QO=~/qnx_images/x86_64/output
MON=$QO/qemu_mon.sock
exec > >(tee $OUT) 2>&1
g() { timeout "${T:-60}" ssh "${QNX_SSH_OPTS[@]}" -p "$QNX_SSH_PORT" root@127.0.0.1 "$@"; }
resets() { grep -c 'CPU Reset' $QO/qemu_debug.log 2>/dev/null; }
mon() { echo "$1" | timeout 6 socat - UNIX-CONNECT:$MON 2>/dev/null | tr -d '\r' | sed 's/\x1b\[[0-9;?]*[A-Za-z]//g'; }
wait_ssh() {  # $1=max seconds; returns 0 on success
  local t0=$SECONDS
  while [ $((SECONDS - t0)) -lt $1 ]; do
    if timeout 6 ssh "${QNX_SSH_OPTS[@]}" -o ConnectTimeout=3 -p "$QNX_SSH_PORT" root@127.0.0.1 true 2>/dev/null; then echo "ssh recovered, took $((SECONDS - t0)) s"; return 0; fi
    sleep 3
  done
  echo "ssh did not recover within $1 s"; return 1
}
CONFG=${CONF:-/data/aimem.conf}   # the CONF environment variable selects the backend config (path on the guest)
DRV="cd /data; ./devm-aimem -c $CONFG > /tmp/t26c_drv.log 2>&1 &
n=0; while [ ! -e /dev/aimem ] && [ \$n -lt 30 ]; do sleep 1; n=\$((n+1)); done; echo \"waited \${n} s for the driver to be ready\""
echo "driver config: $CONFG"
echo "# T26c: effect of guest reboot and driver kill -9 on the journal and old holders"; date
echo "QEMU reset count (start): $(resets)"

echo; echo "## phase A: with the driver running and background + safety holders, kill -9 the driver (no guest reboot)"
g "slay -9 -f aimem_demo 2>/dev/null; slay -f devm-aimem 2>/dev/null; sleep 1; rm -f /dev/shmem/aimem_journal
$DRV
on -u 1001:1001 -p 10r ./aimem_demo stubborn 8 900 > /tmp/t26c_bg.out 2>&1 &
on -u 1002:1002 -p 60f ./aimem_demo stubborn 16 900 safety > /tmp/t26c_sf.out 2>&1 &
sleep 4; cat /tmp/t26c_bg.out /tmp/t26c_sf.out
echo '--- journal lines in the driver log'; grep journal /tmp/t26c_drv.log
echo '--- before kill -9'; ls -la /dev/shmem/aimem_journal; cksum /dev/shmem/aimem_journal; ./aimemctl status | grep -E '^devm-aimem|^pool|^recovery'
slay -9 -f devm-aimem; sleep 1
echo '--- after kill -9 (guest not rebooted)'; ls -la /dev/shmem/aimem_journal; cksum /dev/shmem/aimem_journal; pidin -p aimem_demo | head -4
$DRV
echo '--- journal lines after the driver restarts'; grep journal /tmp/t26c_drv2.log /tmp/t26c_drv.log | tail -3
sleep 1; ./aimemctl status | grep -E '^devm-aimem|^pool|^recovery'
sleep 4; echo '--- after the grace period'; ./aimemctl status | grep -E '^devm-aimem|^pool|^recovery'; pidin -p aimem_demo | head -4"

echo; echo "## phase B: with the driver and holders still running, trigger a guest warm reboot (shutdown, without -b)"
g 'echo "--- before reboot"; pidin info | head -1; ls -la /dev/shmem; pidin -p aimem_demo | head -4; pidin -p devm-aimem | head -2; date > /data/t26c_marker; cat /data/t26c_marker; sync'
R0=$(resets)
T=10 g 'shutdown' ; echo "shutdown return code $? (the remote closing the connection is normal)"
sleep 8
wait_ssh 120 || echo "ssh did not recover after the warm reboot"
echo "QEMU reset count: $R0 -> $(resets)"
g 'echo "--- after reboot"; pidin info | head -1; echo "--- /dev/shmem"; ls -la /dev/shmem; echo "--- journal file"; ls -la /dev/shmem/aimem_journal 2>&1; echo "--- old holders"; pidin -p aimem_demo 2>&1 | head -3; echo "--- /data marker file"; cat /data/t26c_marker 2>&1'
g "$DRV
echo '--- journal lines after the driver restarts'; grep journal /tmp/t26c_drv.log
./aimemctl status | grep -E '^devm-aimem|^pool|^recovery'; ./aimemctl recovery 2>&1 | head -8; ls -la /dev/shmem/aimem_journal; slay -f devm-aimem; sleep 1"

echo; echo "## phase C: shutdown -b (shut down, do not reboot) control, with monitor evidence"
g 'use shutdown 2>&1 | grep -E "^ -b|^ -S"'
R1=$(resets)
echo "QEMU reset count before phase C=$R1 console bytes=$(stat -c %s $QO/qemu_console.log)"
T=10 g 'sync; shutdown -b'; echo "shutdown -b return code $?"
sleep 20
echo "--- ssh probe after 20 s"; timeout 8 ssh "${QNX_SSH_OPTS[@]}" -o ConnectTimeout=4 -p "$QNX_SSH_PORT" root@127.0.0.1 true 2>&1 | head -2; echo "probe return code ${PIPESTATUS[0]}"
echo "--- monitor info status"; mon "info status" | grep -E 'VM status'
echo "--- per-CPU state (note: a normally idle guest is also at HLT, so this cannot tell \"halted\" from \"idle\"; the distinction comes from the reset count and ssh)"
for c in 0 1 2 3; do echo "--- CPU$c"; { echo "cpu $c"; echo "info registers"; } | timeout 8 socat - UNIX-CONNECT:$MON 2>/dev/null | tr -d '\r' | sed 's/\x1b\[[0-9;?]*[A-Za-z]//g' | grep -oE 'RIP=[0-9a-f]+|HLT=[01]|RFL=[0-9a-f]+' | tr '\n' ' '; echo; done
echo "QEMU reset count after phase C=$(resets) (same as before phase C means the guest did not reset)"
echo "--- recover with monitor system_reset"; mon "system_reset" >/dev/null; sleep 8
wait_ssh 90
echo "QEMU reset count (end): $(resets)"
g 'pidin info | head -1; ls /dev/shmem'
echo "### T26c END"
