#!/usr/bin/env bash
set -euo pipefail

# Local Docker Development Environment Launcher for QNX SDP 8.0 (x86_64)
WORK_DIR="${WORK_DIR:-$HOME/qnx_work}"
LICENSE_DIR="${LICENSE_DIR:-$HOME/qnx_license}"
CONTAINER_NAME="${CONTAINER_NAME:-qnx8-dev}"

mkdir -p "$WORK_DIR" "$LICENSE_DIR"

EXTRA_ARGS=()
# Auto-detect Apple Silicon (ARM64 host running x86_64 QNX SDP)
if [[ "$(uname -m)" == "arm64" || "$(uname -m)" == "aarch64" ]]; then
    echo "[INFO] Detected ARM64 host -> enabling --platform linux/amd64 (Rosetta 2 / binfmt)"
    EXTRA_ARGS+=(--platform linux/amd64)
fi

# Auto-detect KVM hardware acceleration (Linux / Windows WSL2)
if [[ -e /dev/kvm && -r /dev/kvm && -w /dev/kvm ]]; then
    echo "[INFO] Detected /dev/kvm -> enabling hardware virtualization"
    EXTRA_ARGS+=(--device /dev/kvm)
else
    echo "[WARN] /dev/kvm not available -> QEMU will run in software TCG mode (fully supported)"
fi

if docker ps -a --format '{{.Names}}' | grep -qx "$CONTAINER_NAME"; then
    echo "[INFO] Starting existing container: $CONTAINER_NAME"
    docker start -ai "$CONTAINER_NAME"
else
    echo "[INFO] Creating new QNX 8.0 dev container: $CONTAINER_NAME"
    docker run -it --name "$CONTAINER_NAME" \
        --shm-size=2g \
        -p 2222:2222 \
        -v "$WORK_DIR:/workspace" \
        -v "$LICENSE_DIR:/root/.qnx" \
        "${EXTRA_ARGS[@]}" \
        ubuntu:22.04 bash
fi
