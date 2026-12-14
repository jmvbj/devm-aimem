#!/bin/sh
cd /data
slay -f aimem_demo 2>/dev/null
echo "### baseline: empty pool, safety 60f"
for mb in 2 8 16 32 48; do on -u 1002:1002 -p 60f ./aimem_demo safety $mb; done
echo "### baseline: empty pool, background 10r (llm 1 sec, init only)"
on -u 1001:1001 -p 10r ./aimem_demo safety 16
echo "### raw shm_ctl cost of 2MB blocks (root)"
./rlimit_probe none 0 shm 2 48