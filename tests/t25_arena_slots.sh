#!/bin/sh
# T25 arena 日志槽位占满（目标机上运行）：sh /data/t25_arena_slots.sh <run号>
# 背景：驱动 arena 表上限 64（AIMEM_MAX_ARENAS），同一代内用不满 128 个 arena 日志槽位（T24 A 段实测为 ENOSPC，非日志原因）。
# 旧代条目也占槽位，而安全层持有者不会被结束，因此用三代驱动累计：
#   第 1 代：64 个安全层顽固持有者 → kill -9 驱动 → 第 2 代：旧条目 64 个，再建 64 个安全层持有者
#   → kill -9 驱动 → 第 3 代：旧条目 128 个，arena 槽位全被旧条目占满。此时新建 arena 应返回 EAGAIN 并审计。
D=/data
E=$D/evidence
RUN=${1:?need run}
A_CONF=${A_CONF:-$D/aimem_slots.conf}   # 可用环境变量切换后端
L=$E/T25_run$RUN.log
T=/tmp/t25
mkdir -p $T
cd $D
stop_all() { slay -9 -f aimem_demo 2>/dev/null; slay -f devm-aimem 2>/dev/null; sleep 1; }
start_driver() {   # $1 = 代号
    ./devm-aimem -c $A_CONF > $E/T25_driver_$1_run$RUN.log 2>&1 &
    sleep 2.5
}
launch_safety() {  # $1 = 前缀
    i=1
    while [ $i -le 64 ]; do
        on -u 1002:1002 -p 60f ./aimem_demo stubborn 2 600 safety > $T/$1_$i.out 2>&1 &
        i=$((i + 1))
    done
    sleep 25
}
st() { ./aimemctl status 2>&1 | grep -E '^pool|^recovery'; }
{ echo "# T25: arena 日志槽位占满（三代旧条目累计）"; echo "配置: $A_CONF"; uname -a; date; echo; } > $L
stop_all

echo "## 第 1 代：64 个安全层持有者" >> $L
start_driver G1
launch_safety g1
echo "建立成功: $(grep -l holds $T/g1_*.out | wc -l)  失败: $(grep -l FAILED $T/g1_*.out | wc -l)" >> $L
./aimemctl stats 2>&1 | grep -E 'active_arenas' >> $L
slay -9 -f devm-aimem; sleep 1

echo "## 第 2 代：重启后旧条目应为 64；再建 64 个安全层持有者" >> $L
start_driver G2
grep 'journal: decoded' $E/T25_driver_G2_run$RUN.log >> $L
st >> $L
launch_safety g2
echo "建立成功: $(grep -l holds $T/g2_*.out | wc -l)  失败: $(grep -l FAILED $T/g2_*.out | wc -l)" >> $L
echo "失败原因样本:" >> $L
grep -h FAILED $T/g2_*.out | sed 's/\[stubborn [0-9]*\]//' | sort | uniq -c >> $L
st >> $L
slay -9 -f devm-aimem; sleep 1

echo "## 第 3 代：重启后旧条目应为 128，arena 槽位全被占用" >> $L
start_driver G3
grep 'journal: decoded' $E/T25_driver_G3_run$RUN.log >> $L
st >> $L
echo "--- 后台层新建 arena（2 MiB）" >> $L
on -u 1001:1001 -p 10r ./aimem_demo stubborn 2 2 >> $L 2>&1
echo "--- 安全层新建 arena（2 MiB）" >> $L
on -u 1002:1002 -p 60f ./aimem_demo stubborn 2 2 safety >> $L 2>&1
echo "--- 权重槽位独立，仍可映射权重" >> $L
on -u 1001:1001 -p 10r ./aimem_demo hold yolo 1 >> $L 2>&1
AUD=$(slog2info 2>/dev/null | grep -c 'JOURNAL: no free arena slot')
echo "审计条数(no free arena slot): $AUD" >> $L
slog2info 2>/dev/null | grep 'no free arena slot' | tail -3 >> $L
echo "--- 结束其中一个旧持有者（kill -9）后再试" >> $L
V=$(pidin -p aimem_demo 2>/dev/null | awk '/aimem_demo/ {print $1; exit}')
echo "被结束的持有者 pid=$V" >> $L
kill -9 $V
sleep 3
st >> $L
on -u 1001:1001 -p 10r ./aimem_demo stubborn 2 2 >> $L 2>&1
AGAIN=$(tail -1 $L | grep -c holds)
echo "释放一个槽位后新建 arena 成功: $AGAIN" >> $L
stop_all
sleep 1
echo "### T25 SUMMARY g1_ok=$(grep -l holds $T/g1_*.out | wc -l) g2_ok=$(grep -l holds $T/g2_*.out | wc -l) audit=$AUD reuse=$AGAIN" | tee -a $L
