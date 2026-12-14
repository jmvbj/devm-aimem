#!/bin/sh
cd /data
slay -9 -f aimem_demo 2>/dev/null; slay -f devm-aimem 2>/dev/null; sleep 1
./devm-aimem -c /data/aimem.conf > /data/aimem.log 2>&1 &
sleep 1.5
echo "### uid 1003 (no tier) tries to subscribe"; on -u 1003:1003 ./aimem_demo level 1
echo "### level watcher (uid 1001, allocates nothing) runs 11 s"
on -u 1001:1001 -p 10r ./aimem_demo level 11 > /data/level.log 2>&1 &
sleep 0.5
on -u 1001:1001 -p 10r ./aimem_demo llm 8 64 8 7 > /data/llmL.log 2>&1 &
sleep 2.5
./aimemctl status | grep -E "^level|^pool"
on -u 1002:1002 -p 60f ./aimem_demo safety 48 0 1
sleep 6
echo "### watcher log"; cat /data/level.log
echo "### llm"; grep -E "PRESSURE|done" /data/llmL.log
./aimemctl json | sed 's/,"entries.*//'
slog2info 2>/dev/null | grep -E "devm.aimem" | grep "LEVEL:" | tail -8
echo "### END"