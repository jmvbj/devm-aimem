#!/usr/bin/env bash
set -euo pipefail

# Headless QEMU Launcher for QNX 8.0 x86_64 (Docker-safe, TCG & KVM compatible)
# IMPORTANT: Do NOT pass '-cpu max' under TCG; OpenSSL CPU probing in QNX 8.0 sshd can segfault.

IMG_PATH="${1:-/workspace/qnx8_x86_64.qcow2}"
MEM_MB="${MEM_MB:-2048}"
SMP_CORES="${SMP_CORES:-2}"
SSH_PORT="${SSH_PORT:-2222}"

if [[ ! -f "$IMG_PATH" ]]; then
    echo "[ERROR] QNX 8.0 image not found at: $IMG_PATH"
    echo "Usage: $0 /path/to/qnx8_x86_64.qcow2"
    exit 1
fi

ACCEL_FLAGS=()
if [[ -e /dev/kvm && -r /dev/kvm && -w /dev/kvm ]]; then
    echo "[INFO] Launching QEMU with KVM acceleration"
    ACCEL_FLAGS+=(-enable-kvm -cpu host)
else
    echo "[INFO] Launching QEMU in TCG software mode (safe default CPU, no -cpu max)"
    ACCEL_FLAGS+=(-accel tcg)
fi

exec qemu-system-x86_64 \
    "${ACCEL_FLAGS[@]}" \
    -m "$MEM_MB" \
    -smp "$SMP_CORES" \
    -nographic \
    -drive "file=${IMG_PATH},if=ide,format=qcow2" \
    -netdev "user,id=net0,hostfwd=tcp::${SSH_PORT}-:22" \
    -device e1000,netdev=net0 \
    -serial mon:stdio
