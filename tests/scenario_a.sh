#!/bin/sh
# scenario A: cooperative background LLM vs safety burst
cd /data
slay -f devm-aimem aimem_demo 2>/dev/null; sleep 1
./devm-aimem -c /data/aimem.conf > /data/aimem.log 2>&1 &
sleep 1; cat /data/aimem.log
./aimem_demo load yolo /data/model_a.bin 1 8
./aimem_demo load llm /data/model_a.bin 0 0
echo "### SCENARIO A: cooperative LLM"
on -u 1001:1001 -p 10r ./aimem_demo llm 8 64 8 6 > /data/llmA.log 2>&1 &
sleep 2.5
echo "-- before safety:"; cat /dev/aimem | grep -E "pool|arena"
on -u 1002:1002 -p 60f ./aimem_demo safety 48 0 1 > /data/safA.log 2>&1 &
sleep 0.5
echo "-- while safety holds:"; cat /dev/aimem | grep -E "pool|events|arena"
sleep 4.5
echo "-- safety log:"; cat /data/safA.log
echo "-- llm log:"; cat /data/llmA.log
echo "-- final:"; cat /dev/aimem | grep -E "pool|events|arena"