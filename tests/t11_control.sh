#!/bin/sh
# T11 with a control group: the same process churn and memory volume, once through /dev/aimem and once
# with plain anonymous memory (rlimit_probe), alternating in one session.
cd /data
churn_aimem() {
  i=0
  while [ $i -lt 3 ]; do
    on -u 1001:1001 -p 10r ./aimem_demo llm 8 64 8 2 > /dev/null 2>&1 &
    sleep 1.6
    on -u 1002:1002 -p 60f ./aimem_demo safety 32 0 > /dev/null 2>&1
    on -u 1001:1001 -p 10r ./aimem_demo llm 8 64 16 1 deaf > /dev/null 2>&1 &
    sleep 1
    on -u 1002:1002 -p 60f ./aimem_demo safety 32 0 > /dev/null 2>&1
    slay -9 -f aimem_demo 2>/dev/null
    sleep 0.6
    i=$((i + 1))
  done
}
churn_plain() {   # same rhythm, sizes and page touching (plain_llm mirrors aimem_demo), no driver
  i=0
  while [ $i -lt 3 ]; do
    on -u 1001:1001 -p 10r ./plain_llm llm 8 64 8 2 > /dev/null 2>&1 &
    sleep 1.6
    on -u 1002:1002 -p 60f ./plain_llm burst 32 > /dev/null 2>&1
    on -u 1001:1001 -p 10r ./plain_llm llm 8 64 16 1 > /dev/null 2>&1 &
    sleep 1
    on -u 1002:1002 -p 60f ./plain_llm burst 32 > /dev/null 2>&1
    slay -9 -f plain_llm 2>/dev/null
    sleep 0.6
    i=$((i + 1))
  done
}
run() {
  on -p 70f ./ctl_loop 12 $1 precise > /data/ab_ctl.log 2>&1 &
  sleep 0.3
  $2
  sleep 3
  P=$(grep p99 /data/ab_ctl.log | sed 's/.*p99=\([0-9]*\).*/\1/'); M=$(grep misses /data/ab_ctl.log | sed 's/.*merged)=\([0-9]*\).*/\1/')
  echo "$1: p99=$P us misses=$M/12000"
}
slay -9 -f aimem_demo ctl_loop plain_llm 2>/dev/null; slay -f devm-aimem 2>/dev/null; sleep 1
./devm-aimem -c /data/aimem.conf > /data/ab_drv.log 2>&1 &
sleep 1.5
uname -a; date
for r in 1 2; do
  run "baseline-$r     " "sleep 9.6"
  run "through-aimem-$r" churn_aimem
  run "plain-memory-$r " churn_plain
done
echo "### END"