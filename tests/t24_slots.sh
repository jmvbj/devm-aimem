#!/bin/sh
# T24 日志槽位占满的真实行为（目标机上运行）：sh /data/t24_slots.sh <run号>
#   W 段：权重槽位 64 个。同时开 66 个不同进程各映射一次权重并持有，预期 64 个成功、其余 EAGAIN，驱动写 JOURNAL 审计
#   A 段：arena 槽位 128 个。用 aimem_slots.conf（池更大）同时开 130 个后台 arena，预期 128 个成功、其余 EAGAIN
# 每段结束后等持有者退出，再确认新请求能成功（槽位归还）。
D=/data
E=$D/evidence
RUN=${1:?need run}
# 可用环境变量切换后端：W_CONF 用于 W 段（默认系统内存），A_CONF 用于 A 段（池更大的配置）
W_CONF=${W_CONF:-$D/aimem.conf}
A_CONF=${A_CONF:-$D/aimem_slots.conf}
L=$E/T24_run$RUN.log
T=/tmp/t24
mkdir -p $T
cd $D
stop_all() { slay -9 -f aimem_demo 2>/dev/null; slay -f devm-aimem 2>/dev/null; sleep 1; }
start_driver() {   # $1 = 配置文件
    stop_all
    ./devm-aimem -c $1 > $E/T24_driver_$2_run$RUN.log 2>&1 &
    sleep 2
}
{ echo "# T24: 日志槽位占满"; uname -a; date; echo; } > $L

# ---------------- W 段
echo "## W 段：权重槽位（64 个），同时 66 个进程" >> $L
echo "W 段配置: $W_CONF" >> $L
start_driver $W_CONF W
i=1
while [ $i -le 66 ]; do
    on -u 1001:1001 -p 10r ./aimem_demo hold yolo 25 > $T/w_$i.out 2>&1 &
    i=$((i + 1))
done
sleep 15
W_OK=$(grep -l MATCH $T/w_*.out 2>/dev/null | wc -l)
W_FAIL=$(grep -l 'map failed' $T/w_*.out 2>/dev/null | wc -l)
echo "成功映射: $W_OK  失败: $W_FAIL" >> $L
echo "失败原因样本:" >> $L
grep -h 'map failed' $T/w_*.out | sort | uniq -c >> $L
echo "--- aimemctl status（持有期间）" >> $L
./aimemctl status >> $L 2>&1
echo "--- slog2 审计（JOURNAL）" >> $L
slog2info 2>/dev/null | grep -E 'JOURNAL' | tail -5 >> $L
W_AUD=$(slog2info 2>/dev/null | grep -c 'JOURNAL: no free weights slot')
echo "审计条数(no free weights slot): $W_AUD" >> $L
sleep 20
echo "--- 持有者退出后再映射一次" >> $L
on -u 1001:1001 -p 10r ./aimem_demo hold yolo 1 >> $L 2>&1
W_AGAIN=$(tail -1 $L | grep -c MATCH)
echo "槽位归还后新进程映射成功: $W_AGAIN" >> $L

# ---------------- A 段
echo >> $L
echo "## A 段：arena 槽位（128 个），同时 130 个后台 arena（每个 2 MiB）" >> $L
echo "A 段配置: $A_CONF" >> $L
start_driver $A_CONF A
i=1
while [ $i -le 130 ]; do
    on -u 1001:1001 -p 10r ./aimem_demo stubborn 2 25 > $T/a_$i.out 2>&1 &
    i=$((i + 1))
done
sleep 25
A_OK=$(grep -l 'holds' $T/a_*.out 2>/dev/null | wc -l)
A_FAIL=$(grep -l 'FAILED' $T/a_*.out 2>/dev/null | wc -l)
echo "成功建立 arena: $A_OK  失败: $A_FAIL" >> $L
echo "失败原因样本:" >> $L
grep -h 'FAILED' $T/a_*.out | sed 's/\[stubborn [0-9]*\]//' | sort | uniq -c >> $L
echo "--- aimemctl status（持有期间）" >> $L
./aimemctl status >> $L 2>&1
echo "--- slog2 审计（JOURNAL）" >> $L
slog2info 2>/dev/null | grep -E 'JOURNAL' | tail -5 >> $L
A_AUD=$(slog2info 2>/dev/null | grep -c 'JOURNAL: no free arena slot')
echo "审计条数(no free arena slot): $A_AUD" >> $L
sleep 15
echo "--- 持有者退出后再建一个 arena" >> $L
on -u 1001:1001 -p 10r ./aimem_demo stubborn 2 1 >> $L 2>&1
A_AGAIN=$(tail -1 $L | grep -c holds)
echo "槽位归还后新建 arena 成功: $A_AGAIN" >> $L
./aimemctl status >> $L 2>&1
stop_all
echo >> $L
echo "### T24 SUMMARY W_ok=$W_OK W_fail=$W_FAIL W_audit=$W_AUD W_reuse=$W_AGAIN A_ok=$A_OK A_fail=$A_FAIL A_audit=$A_AUD A_reuse=$A_AGAIN" | tee -a $L
