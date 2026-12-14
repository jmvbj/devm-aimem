#!/bin/bash
# T26d：PCI BAR 后端下客户机整机重启（在 WSL 上运行）：bash t26d_pcibar_reboot.sh <run号>
# 用 scripts/qnx_vm_reboot.sh（shutdown，不带 -b）做客户机内重启，观察：
#   1) 重启前：驱动与持有者运行，宿主侧扫描 ivshmem 后端文件，统计带持有者填充（0x5A）的页数
#   2) 重启后、驱动启动前：ivshmem 内容是否仍在（QEMU 后端文件在宿主侧，客户机复位不应清除）
#   3) 重启后启动驱动：日志（/dev/shmem 随重启丢失）、旧持有者（进程已不存在）、驱动恢复路径与 BAR 块是否被清零
# 环境变量 HARD=1：改用 QEMU 监视器 system_reset（硬复位）作对照，用来区分“客户机复位不清 ivshmem”与“关机流程中驱动回收并清零”
# 前置：虚拟机由 scripts/qnx_vm_start.sh 启动；/data 下有 devm-aimem、aimem_demo、aimemctl 与 aimem_pcibar.conf
. ~/btop-qnx8-port/scripts/common.sh
RUN=${1:?need run}
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=$HERE/../docs/evidence/T26d_run$RUN.log
QO=~/qnx_images/x86_64/output
exec > >(tee $OUT) 2>&1
g() { timeout "${T:-60}" ssh "${QNX_SSH_OPTS[@]}" -p "$QNX_SSH_PORT" root@127.0.0.1 "$@"; }
scan() { python3 $HERE/bar_scan.py "$1"; }
CONF=${CONF:-/data/aimem_pcibar.conf}
DRV="cd /data; ./devm-aimem -c $CONF > /tmp/t26d_drv.log 2>&1 &
n=0; while [ ! -e /dev/aimem ] && [ \$n -lt 30 ]; do sleep 1; n=\$((n+1)); done; echo \"驱动就绪等待 \${n} s\""
echo "# T26d: PCI BAR 后端整机重启"; date; echo "驱动配置: $CONF"
echo "QEMU 重置计数(开始): $(grep -c 'CPU Reset' $QO/qemu_debug.log)"
echo; echo "## 1 重启前：驱动 + 后台持有者 8 MiB + 安全层持有者 16 MiB（均写 0x5A 填充）"
g "slay -9 -f aimem_demo 2>/dev/null; slay -f devm-aimem 2>/dev/null; sleep 1; rm -f /dev/shmem/aimem_journal
$DRV
on -u 1001:1001 -p 10r ./aimem_demo stubborn 8 900 > /tmp/t26d_bg.out 2>&1 &
on -u 1002:1002 -p 60f ./aimem_demo stubborn 16 900 safety > /tmp/t26d_sf.out 2>&1 &
sleep 4; cat /tmp/t26d_bg.out /tmp/t26d_sf.out
grep journal /tmp/t26d_drv.log; ./aimemctl status | grep -E '^devm-aimem|^pool|^recovery'; ls -la /dev/shmem/aimem_journal; sync"
scan "重启前"
if [ "${HARD:-0}" = 1 ]; then
  # 补充对照：QEMU 监视器 system_reset（相当于按复位键），客户机进程不经过正常关机，驱动没有机会回收持有者的块
  echo; echo "## 2 硬复位（QEMU 监视器 system_reset，驱动与持有者未经关机流程）"
  echo system_reset | timeout 6 socat - UNIX-CONNECT:$QO/qemu_mon.sock > /dev/null 2>&1
  sleep 8
  t0=$SECONDS
  until timeout 6 ssh "${QNX_SSH_OPTS[@]}" -o ConnectTimeout=3 -p "$QNX_SSH_PORT" root@127.0.0.1 true 2>/dev/null; do
    [ $((SECONDS - t0)) -gt 120 ] && { echo "ssh 在 120 s 内未恢复"; break; }; sleep 3
  done
else
  echo; echo "## 2 整机重启（scripts/qnx_vm_reboot.sh，不带 -b）"
  bash $HERE/../scripts/qnx_vm_reboot.sh 120
fi
echo "QEMU 重置计数(重启后): $(grep -c 'CPU Reset' $QO/qemu_debug.log)"
echo "--- 重启后（驱动尚未启动）客户机状态"
g 'pidin info | head -1; echo "--- /dev/shmem"; ls -la /dev/shmem; echo "--- 旧持有者与驱动进程"; pidin -p aimem_demo 2>&1 | head -3; pidin -p devm-aimem 2>&1 | head -3; ls /dev/aimem 2>&1'
scan "重启后、驱动启动前"
echo; echo "## 3 重启后启动驱动（同一配置）"
g "$DRV
echo '--- 驱动日志'; cat /tmp/t26d_drv.log | grep -E 'journal|pci-bar|arena backend|ready'
./aimemctl status | grep -E '^devm-aimem|^pool|^recovery'; ./aimemctl recovery 2>&1 | head -8"
scan "驱动启动后"
echo "--- 启动后在新驱动上建 arena，确认新驱动可用（旧内容是否清零以宿主侧扫描为准，这里不读回）"
g 'cd /data; on -u 1001:1001 -p 10r ./aimem_demo stubborn 8 2 2>&1; ./aimemctl status | grep -E "^devm-aimem|^pool"; slay -f devm-aimem; sleep 1'
echo "### T26d END"
