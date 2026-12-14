#!/usr/bin/env bash
# Same QNX 8.0 guest as ~/btop-qnx8-port/scripts/run_qemu.sh, plus one QEMU ivshmem-plain PCI device
# (1af4:1110, 128 MiB BAR2) backed by /dev/shm/aimem_ivshmem on the host. Used by optional item X8.
# Usage: run_qemu_ivshmem.sh start|stop|status
set -uo pipefail
source "$HOME/btop-qnx8-port/scripts/common.sh"
PIDF="$QNX_IMG_DIR/output/qemu.pid"
CONSOLE="$QNX_IMG_DIR/output/qemu_console.log"
IVSHM=/dev/shm/aimem_ivshmem
running() { [ -f "$PIDF" ] && kill -0 "$(cat "$PIDF")" 2>/dev/null; }
start() {
  if running; then echo "[INFO] QEMU already running (pid $(cat "$PIDF")); stop it first"; return 1; fi
  cd "$QNX_IMG_DIR" || return 1
  local smp="${QEMU_SMP:-4}" mem="${QEMU_MEM:-2048}"
  echo "[INFO] starting QEMU with ivshmem-plain (128 MiB, $IVSHM)"
  qemu-system-x86_64 -enable-kvm -cpu host -smp "$smp" -m "$mem" \
    -kernel output/ifs.bin \
    -drive file=output/disk-qemu.vmdk,if=ide,id=drv0 \
    -netdev user,id=net0,hostfwd=tcp:127.0.0.1:${QNX_SSH_PORT}-10.0.2.15:22 \
    -device virtio-net-pci,netdev=net0 \
    -object rng-random,filename=/dev/urandom,id=rng0 -device virtio-rng-pci,rng=rng0 \
    -object memory-backend-file,id=ivmem,share=on,mem-path="$IVSHM",size=128M \
    -device ivshmem-plain,memdev=ivmem \
    -display none -serial file:"$CONSOLE" \
    -pidfile "$PIDF" -daemonize || { echo "[ERROR] QEMU failed to start"; return 1; }
  local t0=$SECONDS
  while (( SECONDS - t0 < 300 )); do
    if qnx_ssh true 2>/dev/null; then echo "[OK] SSH ready after $((SECONDS - t0))s"; return 0; fi
    sleep 3
  done
  echo "[ERROR] SSH timeout"; tail -20 "$CONSOLE"; return 1
}
stop() { if running; then kill "$(cat "$PIDF")"; sleep 2; running && kill -9 "$(cat "$PIDF")"; echo "[INFO] stopped"; else echo "[INFO] not running"; fi; }
case "${1:-status}" in
  start) start ;; stop) stop ;;
  status) if running; then echo "running pid $(cat "$PIDF")"; else echo "stopped"; fi ;;
  *) echo "usage: $0 start|stop|status"; exit 2 ;;
esac