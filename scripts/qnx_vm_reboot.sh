#!/usr/bin/env bash
# Reboot the guest in place and wait for ssh to recover.
# Note: QNX's "shutdown -b" means "shut down but do not reboot" (same as -S system); the kernel spins at HLT,
# never triggers a reset, and host-side ssh appears as "Connection timed out during banner exchange".
# To reboot, use "shutdown" without -b (default -S reboot).
# Usage: qnx_vm_reboot.sh [max wait seconds, default 90]
set -uo pipefail
OUT=${QNX_IMG_DIR:-$HOME/qnx_images/x86_64}/output
LIMIT=${1:-90}
SSH="ssh -i $HOME/.ssh/id_ed25519_qnx -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -o ConnectTimeout=3 -p ${QNX_SSH_PORT:-2222} root@127.0.0.1"
before=$(grep -c 'CPU Reset' "$OUT/qemu_debug.log" 2>/dev/null || echo 0)
timeout 10 $SSH 'sync; shutdown' >/dev/null 2>&1
sleep 6
t0=$SECONDS
while (( SECONDS - t0 < LIMIT )); do
  after=$(grep -c 'CPU Reset' "$OUT/qemu_debug.log" 2>/dev/null || echo 0)
  if (( after > before )) && timeout 6 $SSH true 2>/dev/null; then
    echo "[OK] guest rebooted, ssh recovered (cpu_reset $before -> $after, about $((SECONDS-t0+6))s)"; exit 0
  fi
  sleep 3
done
echo "[ERROR] not recovered within ${LIMIT}s; force via the monitor: echo system_reset | socat - UNIX-CONNECT:$OUT/qemu_mon.sock" >&2
exit 1
