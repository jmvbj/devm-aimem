#!/usr/bin/env bash
# 启动带 ivshmem 的 QNX 8.0 虚拟机（WSL + KVM），与此前手工命令行等价，
# 额外加上：QEMU 监视器套接字（便于排查热重启）与 cpu_reset 日志。
# 用法: qnx_vm_start.sh            启动并等待 ssh（上限 BOOT_TIMEOUT 秒，默认 120）
# 环境变量: NO_REBOOT=1 追加 -no-reboot（仅排障用）；EXTRA_QEMU_ARGS 追加参数；
#           QNX_VM_MEM 客户机内存（MiB，默认 2048；跑 ASan 需要至少 3072，例如 QNX_VM_MEM=4096）
set -uo pipefail
IMG=${QNX_IMG_DIR:-$HOME/qnx_images/x86_64}
OUT=$IMG/output
PIDF=$OUT/qemu.pid
CON=$OUT/qemu_console.log
MON=$OUT/qemu_mon.sock
LOG=$OUT/qemu_debug.log
SSH_PORT=${QNX_SSH_PORT:-2222}
SSH="ssh -i $HOME/.ssh/id_ed25519_qnx -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -o ConnectTimeout=3 -p $SSH_PORT root@127.0.0.1"

if [ -f "$PIDF" ] && kill -0 "$(cat "$PIDF")" 2>/dev/null; then
  echo "[INFO] QEMU 已在运行 (pid $(cat "$PIDF"))"; exit 0
fi
cd "$IMG" || exit 1
rm -f "$MON"
extra=()
[ "${NO_REBOOT:-0}" = 1 ] && extra+=(-no-reboot)
qemu-system-x86_64 -enable-kvm -cpu host -smp 4 -m "${QNX_VM_MEM:-2048}" \
  -kernel output/ifs.bin \
  -drive file=output/disk-qemu.vmdk,if=ide,id=drv0 \
  -netdev user,id=net0,hostfwd=tcp:127.0.0.1:${SSH_PORT}-10.0.2.15:22 \
  -device virtio-net-pci,netdev=net0 \
  -object rng-random,filename=/dev/urandom,id=rng0 -device virtio-rng-pci,rng=rng0 \
  -object memory-backend-file,id=ivmem,share=on,mem-path=/dev/shm/aimem_ivshmem,size=128M \
  -device ivshmem-plain,memdev=ivmem \
  -display none -serial file:"$CON" \
  -monitor unix:"$MON",server,nowait \
  -d cpu_reset,guest_errors -D "$LOG" \
  "${extra[@]}" ${EXTRA_QEMU_ARGS:-} \
  -pidfile "$PIDF" -daemonize || { echo "[ERROR] QEMU 启动失败"; exit 1; }
t0=$SECONDS
while (( SECONDS - t0 < ${BOOT_TIMEOUT:-120} )); do
  if timeout 6 $SSH true 2>/dev/null; then echo "[OK] ssh 就绪, 用时 $((SECONDS-t0))s"; exit 0; fi
  sleep 3
done
echo "[ERROR] ssh 等待超时"; tail -5 "$CON"; exit 1
