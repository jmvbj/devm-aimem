#!/bin/bash
# 部署 run64 新增的构件到虚拟机 /data，并逐个核对 cksum（不覆盖 /data/devm-aimem 等既有文件）。
# 新增：devm-aimem-hardened（加固版）、devm-aimem-fi（故障注入版，仅 T27 用）、t28_holder、t28_jdump、
#       tests/t27_mapfail.sh、tests/t28_pcibar_realloc.sh
# 用法: bash scripts/deploy_extra.sh   （在 WSL 的项目根目录之外也可，脚本会 cd 到项目根）
cd "$(dirname "$0")/.." || exit 1
. ~/btop-qnx8-port/scripts/common.sh
B=build/x86_64
FILES="$B/devm-aimem-hardened $B/devm-aimem-fi $B/t28_holder $B/t28_jdump tests/t27_mapfail.sh tests/t28_pcibar_realloc.sh tests/t29_old_journal.sh tests/t30_pcibar_guard.sh"
qnx_scp $FILES root@127.0.0.1:/data/ 2>&1 | head
qnx_ssh 'chmod 755 /data/devm-aimem-hardened /data/devm-aimem-fi /data/t28_holder /data/t28_jdump /data/t27_mapfail.sh /data/t28_pcibar_realloc.sh /data/t29_old_journal.sh /data/t30_pcibar_guard.sh'
echo "== cksum 对比（宿主 vs 客户机）"
rc=0
for f in $FILES; do
  n=$(basename $f)
  h=$(cksum < $f | cut -d' ' -f1,2)
  g=$(qnx_ssh "cksum < /data/$n" | tr -s ' ' | cut -d' ' -f1,2)
  if [ "$h" = "$g" ]; then echo "OK   $n $h"; else echo "DIFF $n 宿主=$h 客户机=$g"; rc=1; fi
done
exit $rc
