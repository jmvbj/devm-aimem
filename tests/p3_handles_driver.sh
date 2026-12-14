#!/bin/sh
cd /data
slay -9 -f aimem_demo orphan_handles 2>/dev/null; slay -f devm-aimem 2>/dev/null; sleep 1
./devm-aimem -c /data/aimem.conf > /data/aimem.log 2>&1 &
sleep 1.5
echo "### 1: 2000 clients each get 4 handles and die without mapping (8000 handles)"
on -u 1001:1001 -p 10r ./orphan_handles 2000 4
echo "-- a normal safety client afterwards:"; on -u 1002:1002 -p 60f ./aimem_demo safety 16 1
./aimemctl status | grep -E "^pool|^events"
echo "### 2: one LIVING background client asks 15 x 4 blocks and never maps them"
on -u 1001:1001 -p 10r ./orphan_handles hoard 15 4 20 &
sleep 3
./aimemctl status | grep -E "^pool"
echo "-- safety client while the hoarder is alive:"; on -u 1002:1002 -p 60f ./aimem_demo safety 16 1
echo "-- weights for another client:"; on -u 1001:1001 -p 10r ./aimem_demo weights calib
slay -9 -f orphan_handles; sleep 0.5
echo "-- after the hoarder died:"; on -u 1002:1002 -p 60f ./aimem_demo safety 16 1
echo "### END"