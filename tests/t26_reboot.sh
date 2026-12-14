#!/bin/bash
# T26 整机重启后日志的保留情况（在 WSL 上运行，经 ssh 操作虚拟机）：bash t26_reboot.sh <run号>
# 注意：本脚本发出的 "shutdown -b" 在 QNX 里是“关机不重启”，客户机并不会重启（见 tests/t26c_reboot.sh 与 docs/FAILURE_MODEL.md 3.5）。
# 保留它只为复现 run59/run60 的证据；要测真正的重启请用 t26c_reboot.sh。
. ~/btop-qnx8-port/scripts/common.sh
RUN=${1:?need run}
OUT=~/qnx-projects/aimem-qnx8/docs/evidence/T26_run$RUN.log
exec > >(tee $OUT) 2>&1
echo "# T26: 整机重启后 /dev/shmem/aimem_journal 的保留情况"; date
echo "## 重启前：启动两个持有者后 kill -9 驱动，使日志里留下条目"
qnx_ssh 'cd /data; slay -9 -f aimem_demo 2>/dev/null; slay -f devm-aimem 2>/dev/null; sleep 1
./devm-aimem -c /data/aimem.conf > /tmp/t26_drv1.log 2>&1 &
n=0; while [ ! -e /dev/aimem ] && [ $n -lt 30 ]; do sleep 1; n=$((n+1)); done; echo "驱动就绪等待 ${n} s"
on -u 1001:1001 -p 10r ./aimem_demo stubborn 8 600 > /tmp/t26_bg.out 2>&1 &
on -u 1002:1002 -p 60f ./aimem_demo stubborn 16 600 safety > /tmp/t26_sf.out 2>&1 &
sleep 5
cat /tmp/t26_bg.out /tmp/t26_sf.out
slay -9 -f devm-aimem; sleep 1
echo "--- /dev/shmem（重启前）"; ls -la /dev/shmem
echo "--- 日志文件 cksum 与头 64 字节（重启前）"; cksum /dev/shmem/aimem_journal; hd -n 64 /dev/shmem/aimem_journal | head -6
echo "--- 启动时间"; pidin info | head -1
echo "--- /data 是否持久（写入标记文件）"; date > /data/t26_marker; cat /data/t26_marker
sync'
echo "## 发出重启命令（shutdown -b）"
qnx_ssh 'shutdown -b' ; echo "shutdown 命令返回码: $?"
T0=$SECONDS
sleep 15
echo "## 等待虚拟机重新可 ssh（最长 240 s）"
UP=0
while [ $((SECONDS - T0)) -lt 150 ]; do
  if ssh "${QNX_SSH_OPTS[@]}" -o ConnectTimeout=8 -p "$QNX_SSH_PORT" root@127.0.0.1 true 2>/dev/null; then UP=1; break; fi
  sleep 3
done
echo "重新可 ssh: $UP，用时 $((SECONDS - T0)) s"
if [ $UP != 1 ]; then echo "虚拟机未在 240 s 内恢复"; exit 1; fi
sleep 5
echo "## 重启后"
qnx_ssh 'pidin info | head -1; echo "--- /dev/shmem（重启后）"; ls -la /dev/shmem; echo "--- 日志文件是否存在"; ls -la /dev/shmem/aimem_journal 2>&1; echo "--- 旧持有者进程是否还在"; pidin -p aimem_demo 2>&1 | head -3; echo "--- /data 标记文件"; cat /data/t26_marker 2>&1'
echo "## 重启后启动驱动，看日志状态"
qnx_ssh 'cd /data; ./devm-aimem -c /data/aimem.conf > /tmp/t26_drv2.log 2>&1 & n=0; while [ ! -e /dev/aimem ] && [ $n -lt 30 ]; do sleep 1; n=$((n+1)); done; grep journal /tmp/t26_drv2.log; ./aimemctl status | grep -E "^recovery|^pool"; slog2info 2>/dev/null | grep -E "JOURNAL" | tail -3; ls -la /dev/shmem/aimem_journal; slay -f devm-aimem; sleep 1'
echo "### T26 END"
