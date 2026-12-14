#!/bin/sh
cd /data
slay -9 -f aimem_demo orphan_handles 2>/dev/null; slay -f devm-aimem 2>/dev/null; sleep 1
./devm-aimem -c /data/aimem.conf > /data/aimem.log 2>&1 &
sleep 1.5
P=$(pidin -p devm-aimem | awk '/devm-aimem/ {print $1; exit}')
echo "### 1 limit raised and locked"; ./aimemctl status | grep "^handles"; pidin -p $P abilities | grep -E " rlimit "
echo "### 2 legitimate client: 20 mappings on one connection"; on -u 1001:1001 -p 10r ./aimem_demo remap calib 20
./aimemctl status | grep "^handles"
echo "### 3 one connection asks 20 weight handles and never maps"; on -u 1001:1001 -p 10r ./orphan_handles hoardw 1 20 calib 0
echo "### 4 five hoarders x 100 connections x 8 handles (4000) stay alive"
for i in 1 2 3 4 5; do on -u 1001:1001 -p 10r ./orphan_handles hoardw 100 8 calib 8 > /data/hw$i.log 2>&1 & done
sleep 1.2
./aimemctl status | grep "^handles"
echo "-- safety while the hoarders are alive:"
on -u 1002:1002 -p 60f ./aimem_demo safety 48 0
on -u 1002:1002 -p 60f ./aimem_demo safety 16 1
on -u 1002:1002 -p 60f ./aimem_demo weights yolo | head -1
echo "-- background newcomer while the hoarders are alive:"; on -u 1001:1001 -p 10r ./aimem_demo weights calib | head -1
echo "### 5 after the expiry time (hoarders still alive)"
sleep 2.5
./aimemctl status | grep "^handles"
cat /data/hw*.log
on -u 1001:1001 -p 10r ./aimem_demo weights calib | head -1
sleep 5
echo "### 6 hoarders gone"; ./aimemctl status | grep -E "^handles|^pool"
echo "### END"