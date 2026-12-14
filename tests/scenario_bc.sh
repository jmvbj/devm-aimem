#!/bin/sh
cd /data
slay -f devm-aimem aimem_demo 2>/dev/null; sleep 1
./devm-aimem -c /data/aimem.conf > /data/aimem.log 2>&1 &
sleep 1
./aimem_demo load yolo /data/model_a.bin 1 16 >/dev/null
echo "### SCENARIO B: deaf LLM (ignores pressure)"
on -u 1001:1001 -p 10r ./aimem_demo llm 8 64 8 6 deaf > /data/llmB.log 2>&1 &
sleep 2.5
echo "-- before:"; cat /dev/aimem | grep -E "^pool|^arena"
echo "-- safety burst 32 MiB (unreserved, free is 16 MiB):"
on -u 1002:1002 -p 60f ./aimem_demo safety 32 0
echo "-- after:"; cat /dev/aimem | grep -E "^pool|^events|^arena"
sleep 4
echo "-- llm log:"; cat /data/llmB.log
echo "### SCENARIO C: kill -9 a holder"
on -u 1001:1001 -p 10r ./aimem_demo llm 16 16 2 30 > /data/llmC.log 2>&1 &
sleep 1.5
cat /dev/aimem | grep -E "^pool|^arena"
P=$(pidin -p aimem_demo 2>/dev/null | awk '/aimem_demo/ {print $1; exit}')
echo "kill -9 $P"; kill -9 $P; sleep 0.1
cat /dev/aimem | grep -E "^pool|^events|^arena"
echo "### audit (slog2info)"; slog2info 2>/dev/null | grep -i "devm_aimem\|devm-aimem" | tail -14
echo "### END"