#!/bin/sh
cd /data
for C in aimem.conf aimem_cpubudget.conf; do
  slay -9 -f aimem_demo cpu_contend 2>/dev/null; slay -f devm-aimem 2>/dev/null; sleep 1
  ./devm-aimem -c /data/$C > /data/aimem.log 2>&1 &
  sleep 1.5
  P=$(pidin -p devm-aimem 2>/dev/null | awk '/devm-aimem/ {print $1; exit}')
  echo "### $C"; grep -E "ready|budget" /data/aimem.log
  pidin -p $P abilities 2>/dev/null | grep -E " (schedule|priority) "
  on -u 1001:1001 -p 10r ./aimem_demo llm 8 64 8 4 > /data/l.log 2>&1 &
  sleep 2.5
  on -u 1002:1002 -p 60f ./aimem_demo safety 48
  on -u 1001:1001 -p 10r ./cpu_contend llm 1
  sleep 2; grep -E "PRESSURE|done" /data/l.log
done
echo "### END"