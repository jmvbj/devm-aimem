#!/bin/sh
cd /data
[ -f /data/model_b.bin ] || head -c 8388608 /dev/urandom > /data/model_b.bin
slay -9 -f aimem_demo d8_client 2>/dev/null; slay -f devm-aimem 2>/dev/null; sleep 1
./devm-aimem -c /data/aimem.conf > /data/aimem.log 2>&1 &
sleep 1
pidin info | head -1
on -u 1001:1001 -p 10r ./d8_client yolo 8 9 > /data/d8c.log 2>&1 &
sleep 2
echo "### kill -9 driver at t~2s"; slay -9 -f devm-aimem; sleep 0.2; ls -l /dev/aimem 2>&1
pidin info | head -1
sleep 2
echo "### restart driver at t~4s (models come from the manifest)"
./devm-aimem -c /data/aimem.conf > /data/aimem2.log 2>&1 &
sleep 2; echo "### after reconnect"; cat /dev/aimem | grep -E "^pool|^arena"; pidin info | head -1
sleep 3
echo "### driver logs"; cat /data/aimem.log /data/aimem2.log
echo "### client log"; cat /data/d8c.log
echo "### after client exit"; cat /dev/aimem | grep -E "^pool|^arena"; pidin info | head -1
echo "### END"