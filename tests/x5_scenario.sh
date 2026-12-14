#!/bin/sh
cd /data
slay -9 -f aimem_demo 2>/dev/null; slay -f devm-aimem 2>/dev/null; sleep 1
[ -f model_c.bin ] || head -c 1048576 /dev/urandom > model_c.bin
echo "### 1 start, require=yes, manifest of 4 signed images"
./devm-aimem -c /data/aimem_signed.conf > /data/aimem.log 2>&1 &
sleep 2; grep -E "trust|manifest|ready" /data/aimem.log
./aimemctl status | grep -E "^trust|^vault|^model|^asset"
V0=$(./aimemctl stats | grep vault_used_bytes)
echo "### 2 tampered image, original signature"; ./aimemctl load tampered /data/model_b_tampered.bin background; echo "exit=$?"
echo "### 3 signed with another key"; ./aimemctl load wrongkey /data/calib_wrongkey.bin background; echo "exit=$?"
echo "### 4a no .sig, require=yes"; ./aimemctl load unsigned /data/model_c.bin background; echo "exit=$?"
echo "### 7 vault unchanged after rejections"; V1=$(./aimemctl stats | grep vault_used_bytes); echo "$V0 -> $V1"
./aimemctl status | grep "^trust"
slog2info 2>/dev/null | grep -E "devm.aimem" | grep "SIGNATURE" | tail -7
echo "### 4b require=no: unsigned accepted but not marked signed"
slay -f devm-aimem; sleep 1
sed 's/^require=yes.*/require=no/' /data/aimem_signed.conf > /data/aimem_sigopt.conf
./devm-aimem -c /data/aimem_sigopt.conf > /data/aimem2.log 2>&1 &
sleep 2; ./aimemctl load unsigned /data/model_c.bin background; ./aimemctl load tampered /data/model_b_tampered.bin background; echo "tampered exit=$?"
./aimemctl status | grep -E "unsigned|^trust"
slay -f devm-aimem; sleep 1
echo "### 5 manifest with a tampered image -> refuse to start"
sed 's|file=/data/model_b.bin|file=/data/model_b_tampered.bin|' /data/aimem_signed.conf > /data/aimem_badman.conf
./devm-aimem -c /data/aimem_badman.conf; echo "exit=$?"
echo "### 6 missing public key -> refuse to start"
sed 's|pubkey=/data/keys/aimem_pub.pem|pubkey=/data/keys/missing.pem|' /data/aimem_signed.conf > /data/aimem_nokey.conf
./devm-aimem -c /data/aimem_nokey.conf; echo "exit=$?"
echo "### END"