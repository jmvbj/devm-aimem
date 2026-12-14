#!/bin/sh
# T11 only, alternating backends in one session: does on-demand block allocation disturb a 70f loop?
cd /data
t11() {
  slay -9 -f aimem_demo ctl_loop 2>/dev/null; slay -f devm-aimem 2>/dev/null; sleep 1
  ./devm-aimem -c $1 > /data/ab_drv.log 2>&1 &
  sleep 1.5
  B=$(on -p 70f ./ctl_loop 10 baseline precise | grep -E "p99=|misses")
  on -p 70f ./ctl_loop 12 stress precise > /data/ab_ctl.log 2>&1 &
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
  sleep 3
  BP=$(echo "$B" | grep p99 | sed 's/.*p99=\([0-9]*\).*/\1/'); BM=$(echo "$B" | grep misses | sed 's/.*merged)=\([0-9]*\).*/\1/')
  SP=$(grep p99 /data/ab_ctl.log | sed 's/.*p99=\([0-9]*\).*/\1/'); SM=$(grep misses /data/ab_ctl.log | sed 's/.*merged)=\([0-9]*\).*/\1/')
  echo "$2: baseline p99=$BP us misses=$BM/10000 | stress p99=$SP us misses=$SM/12000"
}
uname -a; date
t11 /data/aimem.conf        "default-1"
t11 /data/aimem_pcibar.conf "pcibar-1 "
t11 /data/aimem.conf        "default-2"
t11 /data/aimem_pcibar.conf "pcibar-2 "
echo "### END"