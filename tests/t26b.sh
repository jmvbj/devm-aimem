#!/bin/bash
# T26 补充：虚拟机冷重启（QEMU 进程停止后重新启动）之后的状态
. ~/btop-qnx8-port/scripts/common.sh
OUT=~/qnx-projects/aimem-qnx8/docs/evidence/T26_coldboot_run${1:?}.log
exec > >(tee $OUT) 2>&1
echo "# T26 补充：冷重启（stop + start）之后"; date
qnx_ssh 'pidin info | head -1; echo "--- /dev/shmem"; ls -la /dev/shmem; ls -la /dev/shmem/aimem_journal 2>&1; echo "--- /data 标记文件（重启前写入）"; cat /data/t26_marker; echo "--- 旧持有者进程"; pidin -p aimem_demo 2>&1 | head -3
cd /data; ./devm-aimem -c /data/aimem.conf > /tmp/t26_drv2.log 2>&1 &
n=0; while [ ! -e /dev/aimem ] && [ $n -lt 30 ]; do sleep 1; n=$((n+1)); done
grep journal /tmp/t26_drv2.log; ./aimemctl status | grep -E "^recovery|^pool"; slog2info 2>/dev/null | grep -E "JOURNAL" | tail -3; ls -la /dev/shmem/aimem_journal; slay -f devm-aimem; sleep 1'
echo "### T26 COLD END"
