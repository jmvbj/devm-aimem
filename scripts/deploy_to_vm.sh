#!/bin/bash
# 把 WSL 构建产物、配置、验证脚本部署到虚拟机 /data，并逐个核对 cksum。
# 用法: bash scripts/deploy_to_vm.sh
cd "$(dirname "$0")/.." || exit 1
. ~/btop-qnx8-port/scripts/common.sh
B=build/x86_64
# 槽位测试用配置：在 aimem_slots.conf（系统内存，池 400 MiB）基础上派生两个后端的版本
[ -f conf/aimem_slots.conf ] || qnx_ssh 'cat /data/aimem_slots.conf' > conf/aimem_slots.conf
sed 's/^total_mb=.*/&\ntyped_mem=\/below4G/' conf/aimem_slots.conf > conf/aimem_slots_tymem.conf
sed -e 's/^total_mb=.*/total_mb=128/' -e 's/^block_kb=.*/&\npci_device=1af4:1110\npci_bar=2/' conf/aimem_slots.conf > conf/aimem_slots_pcibar.conf
BINS="devm-aimem aimemctl aimem_demo journal_poke d8_client ctl_loop plain_llm named_shm_probe probe_qnx8_shm_api cpu_contend"
FILES=""
for f in $BINS; do FILES="$FILES $B/$f"; done
qnx_scp $FILES scripts/verify_evidence.sh scripts/run_backend.sh tests/t24_slots.sh tests/t25_arena_slots.sh \
        conf/aimem.conf conf/aimem_tymem.conf conf/aimem_pcibar.conf conf/aimem_slots.conf conf/aimem_slots_tymem.conf \
        conf/aimem_slots_pcibar.conf conf/bad.conf root@127.0.0.1:/data/ 2>&1 | head
qnx_ssh 'chmod 755 /data/devm-aimem /data/aimemctl /data/aimem_demo /data/journal_poke /data/d8_client /data/ctl_loop /data/plain_llm /data/named_shm_probe /data/probe_qnx8_shm_api /data/cpu_contend /data/verify_evidence.sh /data/t2*.sh 2>&1'
echo "== cksum 对比（宿主 vs 客户机）"
for f in $BINS verify_evidence.sh run_backend.sh t24_slots.sh t25_arena_slots.sh aimem.conf aimem_tymem.conf aimem_pcibar.conf aimem_slots.conf aimem_slots_tymem.conf aimem_slots_pcibar.conf bad.conf; do
  case $f in
    *.conf) src=conf/$f ;;
    verify_evidence.sh|run_backend.sh) src=scripts/$f ;;
    t2*.sh) src=tests/$f ;;
    *) src=$B/$f ;;
  esac
  h=$(cksum < $src | cut -d' ' -f1,2)
  g=$(qnx_ssh "cksum < /data/$f" | tr -s ' ' | cut -d' ' -f1,2)
  [ "$h" = "$g" ] && echo "OK   $f $h" || echo "DIFF $f 宿主=$h 客户机=$g"
done
