#!/bin/bash
# Deploy the artifacts added in run64 to the VM's /data and verify each cksum (without overwriting existing files like /data/devm-aimem).
# Added: devm-aimem-hardened (hardened build), devm-aimem-fi (fault-injection build, T27 only), t28_holder, t28_jdump,
#       tests/t27_mapfail.sh、tests/t28_pcibar_realloc.sh
# Usage: bash scripts/deploy_extra.sh   (can run outside the WSL project root; the script cd's to the project root)
cd "$(dirname "$0")/.." || exit 1
. ~/btop-qnx8-port/scripts/common.sh
B=build/x86_64
FILES="$B/devm-aimem-hardened $B/devm-aimem-fi $B/t28_holder $B/t28_jdump tests/t27_mapfail.sh tests/t28_pcibar_realloc.sh tests/t29_old_journal.sh tests/t30_pcibar_guard.sh"
qnx_scp $FILES root@127.0.0.1:/data/ 2>&1 | head
qnx_ssh 'chmod 755 /data/devm-aimem-hardened /data/devm-aimem-fi /data/t28_holder /data/t28_jdump /data/t27_mapfail.sh /data/t28_pcibar_realloc.sh /data/t29_old_journal.sh /data/t30_pcibar_guard.sh'
echo "== cksum comparison (host vs guest)"
rc=0
for f in $FILES; do
  n=$(basename $f)
  h=$(cksum < $f | cut -d' ' -f1,2)
  g=$(qnx_ssh "cksum < /data/$n" | tr -s ' ' | cut -d' ' -f1,2)
  if [ "$h" = "$g" ]; then echo "OK   $n $h"; else echo "DIFF $n host=$h guest=$g"; rc=1; fi
done
exit $rc
