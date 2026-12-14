#!/bin/sh
cd /data
[ -f hdmap.bin ] || head -c 4194304 /dev/urandom > hdmap.bin
[ -f calib.bin ] || head -c 65536 /dev/urandom > calib.bin
slay -9 -f aimem_demo 2>/dev/null; slay -f devm-aimem 2>/dev/null; sleep 1
./devm-aimem -c /data/aimem.conf > /data/aimem.log 2>&1 &
sleep 1.5
cat /data/aimem.log
./aimemctl status | grep -E "^vault|^model|^asset"
echo "### uid 1002 (safety process) reads hdmap"; on -u 1002:1002 -p 10r ./aimem_demo weights hdmap
echo "### uid 1001 (cockpit LLM) reads hdmap -> must be denied"; on -u 1001:1001 -p 10r ./aimem_demo weights hdmap
echo "### uid 1001 reads calib (no reader list)"; on -u 1001:1001 -p 10r ./aimem_demo weights calib
echo "### handle misuse on an asset"; on -u 1002:1002 ./aimem_demo raw hdmap
echo "### bad config: workspace_mb on an asset"
printf '[asset x]\nfile=/data/calib.bin\nworkspace_mb=2\n' > /data/bad_asset.conf; ./devm-aimem -c /data/bad_asset.conf; echo "exit=$?"
slog2info 2>/dev/null | grep -E "devm.aimem" | grep -E "LOAD: asset|DENY" | tail -4
echo "### END"