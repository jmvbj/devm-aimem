#!/bin/sh
cd /data
slay -f devm-aimem aimem_demo 2>/dev/null; sleep 1
./devm-aimem -c /data/aimem.conf > /data/aimem.log 2>&1 &
sleep 1
./aimem_demo load yolo /data/model_a.bin 1 16
./aimem_demo load llm /data/model_a.bin 0 0
cat /dev/aimem | grep -E "pool|model"
echo "### reserved path (model 1, pre-created blocks), 5 runs of 16 MiB"
for i in 1 2 3 4 5; do on -u 1002:1002 -p 60f ./aimem_demo safety 16 1; sleep 0.3; done
cat /dev/aimem | grep -E "pool|model"
echo "### unreserved burst path, 16 MiB"
on -u 1002:1002 -p 60f ./aimem_demo safety 16 0
echo "### reservation exhausted: model 1 asks 18 MiB"
on -u 1002:1002 -p 60f ./aimem_demo safety 18 1