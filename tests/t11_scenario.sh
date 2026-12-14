#!/bin/sh
# T11: 1 kHz control loop while /dev/aimem is under heavy memory contention.
cd /data
rm -f /data/t11_safety.log; slay -9 -f aimem_demo ctl_loop 2>/dev/null; slay -f devm-aimem 2>/dev/null; sleep 1
./devm-aimem -c /data/aimem.conf > /data/aimem.log 2>&1 &
sleep 1.5
uname -a; date
echo "### baseline: control loop alone, 10 s"
on -p 70f ./ctl_loop 10 baseline precise
echo "### stress: control loop 20 s while LLMs grow, yield, get revoked and killed"
on -p 70f ./ctl_loop 20 stress precise > /data/ctl_stress.log 2>&1 &
i=0
while [ $i -lt 4 ]; do
  on -u 1001:1001 -p 10r ./aimem_demo llm 8 64 8 3 > /dev/null 2>&1 &
  sleep 1.6
  on -u 1002:1002 -p 60f ./aimem_demo safety 32 0 >> /data/t11_safety.log 2>&1
  on -u 1002:1002 -p 60f ./aimem_demo safety 16 1 >> /data/t11_safety.log 2>&1
  on -u 1001:1001 -p 10r ./aimem_demo llm 8 64 16 2 deaf > /dev/null 2>&1 &
  sleep 1.2
  on -u 1002:1002 -p 60f ./aimem_demo safety 32 0 >> /data/t11_safety.log 2>&1
  slay -9 -f aimem_demo 2>/dev/null
  sleep 0.8
  i=$((i+1))
done
sleep 6
cat /data/ctl_stress.log
echo "### safety requests during stress"; grep -c granted /data/t11_safety.log; grep -c FAILED /data/t11_safety.log
echo "### driver counters"; cat /dev/aimem | grep -E "^events|^pool"
echo "### END"