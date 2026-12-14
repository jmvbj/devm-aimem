#!/bin/sh
cd /data
slay -9 -f aimem_demo d8_client 2>/dev/null; slay -f devm-aimem 2>/dev/null; sleep 1
./devm-aimem -c /data/aimem.conf > /data/aimem.log 2>&1 &
sleep 1.5
echo "### D9 startup"; cat /data/aimem.log
echo "### D7: register an identical copy of yolo, and a different file"
./aimem_demo load yolo_copy /data/model_a.bin 0 0
cat /dev/aimem | grep -E "^vault|^model"
on -u 1001:1001 -p 10r ./aimem_demo weights yolo_copy
echo "### D7: same name twice -> EEXIST"; ./aimem_demo load yolo /data/model_a.bin 0 0
echo "### D9: abilities of the running driver"
P=$(pidin -p devm-aimem 2>/dev/null | awk '/devm-aimem/ {print $1; exit}')
pidin -p $P abilities 2>/dev/null | grep -i -E "spawn|fork|mem_phys|^ *io |interrupt|pathspace|setuid" | head -12
echo "### END"