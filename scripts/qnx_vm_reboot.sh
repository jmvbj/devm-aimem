#!/usr/bin/env bash
# 客户机内热重启并等待 ssh 恢复。
# 注意：QNX 的 "shutdown -b" 含义是“关机但不重启”（等同 -S system），内核会停在 HLT 空转，
# 不会触发复位，宿主侧 ssh 会表现为 "Connection timed out during banner exchange"。
# 要重启必须使用不带 -b 的 "shutdown"（默认 -S reboot）。
# 用法: qnx_vm_reboot.sh [等待上限秒数，默认 90]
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
    echo "[OK] 客户机已重启, ssh 恢复 (cpu_reset $before -> $after, 用时约 $((SECONDS-t0+6))s)"; exit 0
  fi
  sleep 3
done
echo "[ERROR] ${LIMIT}s 内未恢复; 可用监视器强制: echo system_reset | socat - UNIX-CONNECT:$OUT/qemu_mon.sock" >&2
exit 1
