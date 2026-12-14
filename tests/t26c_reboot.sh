#!/bin/bash
# T26 补充（在 WSL 上运行，经 ssh 与 QEMU 监视器操作虚拟机）：bash t26c_reboot.sh <run号>
#   A 段  驱动 kill -9：日志文件保留，重启驱动后读回旧条目（有持有者在运行）
#   B 段  客户机内热重启（shutdown，默认 reboot）：驱动与持有者都在运行时直接重启，观察 /dev/shmem 与驱动重启后的日志状态
#   C 段  对照：shutdown -b 在 QNX 中是“关机不重启”，客户机停在 HLT，宿主侧 ssh 超时（此前误当作重启）
# 前置：虚拟机由 scripts/qnx_vm_start.sh 启动（带监视器套接字与 cpu_reset 日志）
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
wait_ssh() {  # $1=上限秒数；成功返回 0
  local t0=$SECONDS
  while [ $((SECONDS - t0)) -lt $1 ]; do
    if timeout 6 ssh "${QNX_SSH_OPTS[@]}" -o ConnectTimeout=3 -p "$QNX_SSH_PORT" root@127.0.0.1 true 2>/dev/null; then echo "ssh 恢复，用时 $((SECONDS - t0)) s"; return 0; fi
    sleep 3
  done
  echo "ssh 在 $1 s 内未恢复"; return 1
}
CONFG=${CONF:-/data/aimem.conf}   # 环境变量 CONF 切换后端配置（在客户机上的路径）
DRV="cd /data; ./devm-aimem -c $CONFG > /tmp/t26c_drv.log 2>&1 &
n=0; while [ ! -e /dev/aimem ] && [ \$n -lt 30 ]; do sleep 1; n=\$((n+1)); done; echo \"驱动就绪等待 \${n} s\""
echo "驱动配置: $CONFG"
echo "# T26c: 客户机重启与驱动 kill -9 对日志及旧持有者的影响"; date
echo "QEMU 重置计数(开始): $(resets)"

echo; echo "## A 段：驱动运行中有后台持有者与安全层持有者，然后 kill -9 驱动（不重启客户机）"
g "slay -9 -f aimem_demo 2>/dev/null; slay -f devm-aimem 2>/dev/null; sleep 1; rm -f /dev/shmem/aimem_journal
$DRV
on -u 1001:1001 -p 10r ./aimem_demo stubborn 8 900 > /tmp/t26c_bg.out 2>&1 &
on -u 1002:1002 -p 60f ./aimem_demo stubborn 16 900 safety > /tmp/t26c_sf.out 2>&1 &
sleep 4; cat /tmp/t26c_bg.out /tmp/t26c_sf.out
echo '--- 驱动日志中的 journal 行'; grep journal /tmp/t26c_drv.log
echo '--- kill -9 之前'; ls -la /dev/shmem/aimem_journal; cksum /dev/shmem/aimem_journal; ./aimemctl status | grep -E '^devm-aimem|^pool|^recovery'
slay -9 -f devm-aimem; sleep 1
echo '--- kill -9 之后（客户机未重启）'; ls -la /dev/shmem/aimem_journal; cksum /dev/shmem/aimem_journal; pidin -p aimem_demo | head -4
$DRV
echo '--- 驱动重启后的 journal 行'; grep journal /tmp/t26c_drv2.log /tmp/t26c_drv.log | tail -3
sleep 1; ./aimemctl status | grep -E '^devm-aimem|^pool|^recovery'
sleep 4; echo '--- 宽限期后'; ./aimemctl status | grep -E '^devm-aimem|^pool|^recovery'; pidin -p aimem_demo | head -4"

echo; echo "## B 段：驱动与持有者仍在运行，直接发起客户机热重启（shutdown，不带 -b）"
g 'echo "--- 重启前"; pidin info | head -1; ls -la /dev/shmem; pidin -p aimem_demo | head -4; pidin -p devm-aimem | head -2; date > /data/t26c_marker; cat /data/t26c_marker; sync'
R0=$(resets)
T=10 g 'shutdown' ; echo "shutdown 返回码 $? (连接被远端关闭属正常)"
sleep 8
wait_ssh 120 || echo "热重启后 ssh 未恢复"
echo "QEMU 重置计数: $R0 -> $(resets)"
g 'echo "--- 重启后"; pidin info | head -1; echo "--- /dev/shmem"; ls -la /dev/shmem; echo "--- 日志文件"; ls -la /dev/shmem/aimem_journal 2>&1; echo "--- 旧持有者"; pidin -p aimem_demo 2>&1 | head -3; echo "--- /data 标记文件"; cat /data/t26c_marker 2>&1'
g "$DRV
echo '--- 驱动重启后的 journal 行'; grep journal /tmp/t26c_drv.log
./aimemctl status | grep -E '^devm-aimem|^pool|^recovery'; ./aimemctl recovery 2>&1 | head -8; ls -la /dev/shmem/aimem_journal; slay -f devm-aimem; sleep 1"

echo; echo "## C 段：shutdown -b（关机不重启）对照，附监视器取证"
g 'use shutdown 2>&1 | grep -E "^ -b|^ -S"'
R1=$(resets)
echo "C 段前 QEMU 重置计数=$R1 控制台字节=$(stat -c %s $QO/qemu_console.log)"
T=10 g 'sync; shutdown -b'; echo "shutdown -b 返回码 $?"
sleep 20
echo "--- 20 s 后 ssh 探测"; timeout 8 ssh "${QNX_SSH_OPTS[@]}" -o ConnectTimeout=4 -p "$QNX_SSH_PORT" root@127.0.0.1 true 2>&1 | head -2; echo "探测返回码 ${PIPESTATUS[0]}"
echo "--- 监视器 info status"; mon "info status" | grep -E 'VM status'
echo "--- 各 CPU 状态（说明：正常空闲的客户机也会处于 HLT，此项不能区分“已停机”与“空闲”，区分依据是重置计数与 ssh）"
for c in 0 1 2 3; do echo "--- CPU$c"; { echo "cpu $c"; echo "info registers"; } | timeout 8 socat - UNIX-CONNECT:$MON 2>/dev/null | tr -d '\r' | sed 's/\x1b\[[0-9;?]*[A-Za-z]//g' | grep -oE 'RIP=[0-9a-f]+|HLT=[01]|RFL=[0-9a-f]+' | tr '\n' ' '; echo; done
echo "C 段后 QEMU 重置计数=$(resets)（与 C 段前相同表示客户机没有复位）"
echo "--- 用监视器 system_reset 恢复"; mon "system_reset" >/dev/null; sleep 8
wait_ssh 90
echo "QEMU 重置计数(结束): $(resets)"
g 'pidin info | head -1; ls /dev/shmem'
echo "### T26c END"
