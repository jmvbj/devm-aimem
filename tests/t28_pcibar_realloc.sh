#!/bin/sh
# T28 PCI BAR 驱动 kill -9 重启后的块重叠检查（目标机上运行）：sh /data/t28_pcibar_realloc.sh <run号>
# 场景：账目有余量，但旧块仍被旧持有者映射，而新驱动的 dev_used 已清零。
#   第 1 代：先建安全层持有者 S1（8 MiB，先建 => 占用较低编号的块），再建后台层持有者 B1（8 MiB）；
#   kill -9 驱动；第 2 代启动（pcibar_init 会对全部 BAR 块 memset 清零，dev_used 全部归零）；
#   再建新持有者 N1（安全层 8 MiB）与 N2（后台层 8 MiB），对照物理地址与 dev/ino，并观察 S1 的数据完整性。
# 只观察，不修改驱动。依赖：t28_holder t28_jdump aimemctl devm-aimem（/data）以及 PCI BAR 配置 A_CONF。
D=/data
E=$D/evidence
RUN=${1:?need run}
A_CONF=${A_CONF:-$D/aimem_slots_pcibar.conf}
L=$E/T28_run$RUN.log
T=/tmp/t28
BLK=2048
mkdir -p $E $T
cd $D
stop_all() { slay -9 -f t28_holder 2>/dev/null; slay -f devm-aimem 2>/dev/null; sleep 1; }
start_driver() {   # $1 = 代号
    ./devm-aimem -c $A_CONF > $E/T28_driver_$1_run$RUN.log 2>&1 &
    sleep 2.5
}
st() { ./aimemctl status 2>&1 | grep -E '^devm-aimem|^pool|^recovery'; }
# 取出某个输出文件里的物理地址 / dev:ino 列表（排序后一行一个）
phys_of() { grep -o 'phys=0x[0-9a-f]*' $1 | sed 's/phys=//' | sort; }
obj_of()  { grep ' block ' $1 | sed 's/.*dev=\([0-9]*\) ino=\([0-9]*\).*/\1:\2/' | sort; }
{ echo "# T28: PCI BAR 驱动 kill -9 重启后，新分配是否与旧持有者仍映射的块重叠"; echo "配置: $A_CONF"; uname -a; date; echo; } > $L
stop_all
rm -f /dev/shmem/aimem_journal
echo "## 第 1 代：启动驱动，S1（安全层 8 MiB）先建，B1（后台层 8 MiB）后建" >> $L
start_driver G1
grep 'arena backend' $E/T28_driver_G1_run$RUN.log >> $L
on -u 1002:1002 -p 60f ./t28_holder 51 8 $BLK 240 > $T/s1.out 2>&1 &
sleep 3
on -u 1001:1001 -p 10r ./t28_holder 42 8 $BLK 240 > $T/b1.out 2>&1 &
sleep 3
echo "--- S1 输出" >> $L; cat $T/s1.out >> $L
echo "--- B1 输出" >> $L; cat $T/b1.out >> $L
echo "--- 驱动状态（kill -9 之前）" >> $L; st >> $L
echo "--- 日志条目（kill -9 之前，旧持有者记录的 dev:ino）" >> $L; ./t28_jdump >> $L 2>&1
slay -9 -f devm-aimem
sleep 1
echo >> $L
echo "## kill -9 驱动之后：持有者是否仍在运行" >> $L
pidin -p t28_holder 2>/dev/null | head -4 >> $L
echo "## 第 2 代：重启驱动（pcibar_init 重新建块并清零，dev_used 归零）" >> $L
start_driver G2
grep -E 'arena backend|journal' $E/T28_driver_G2_run$RUN.log >> $L
echo "--- 驱动状态（重启后立即）" >> $L; st >> $L
echo "--- 日志条目（重启后立即）" >> $L; ./t28_jdump >> $L 2>&1
echo "--- 等待宽限期后（B1 应被结束，S1 保留）" >> $L
sleep 4
st >> $L
echo "--- 持有者进程" >> $L; pidin -p t28_holder 2>/dev/null | head -4 >> $L
echo >> $L
echo "## 新分配：N1（安全层 8 MiB）、N2（后台层 8 MiB）" >> $L
on -u 1002:1002 -p 60f ./t28_holder 4e 8 $BLK 12 > $T/n1.out 2>&1 &
sleep 3
on -u 1001:1001 -p 10r ./t28_holder 4f 8 $BLK 12 > $T/n2.out 2>&1 &
sleep 3
echo "--- N1 输出" >> $L; cat $T/n1.out >> $L
echo "--- N2 输出" >> $L; cat $T/n2.out >> $L
echo "--- 驱动状态（新分配之后）" >> $L; st >> $L
echo "--- 日志条目（新分配之后）" >> $L; ./t28_jdump >> $L 2>&1
sleep 8
echo >> $L
echo "## S1 / B1 在整个过程中的完整输出（观察完整性变化）" >> $L
echo "--- S1" >> $L; cat $T/s1.out >> $L
echo "--- B1" >> $L; cat $T/b1.out >> $L
echo "--- N1" >> $L; cat $T/n1.out >> $L
echo "--- N2" >> $L; cat $T/n2.out >> $L
echo >> $L
echo "## 对照" >> $L
phys_of $T/s1.out > $T/p_s1; phys_of $T/b1.out > $T/p_b1; phys_of $T/n1.out > $T/p_n1; phys_of $T/n2.out > $T/p_n2
obj_of $T/s1.out > $T/o_s1;  obj_of $T/b1.out > $T/o_b1;  obj_of $T/n1.out > $T/o_n1;  obj_of $T/n2.out > $T/o_n2
cat $T/p_n1 $T/p_n2 | sort > $T/p_new
cat $T/o_n1 $T/o_n2 | sort > $T/o_new
OV_S1=$(comm -12 $T/p_s1 $T/p_new | wc -l | tr -d ' ')
OV_B1=$(comm -12 $T/p_b1 $T/p_new | wc -l | tr -d ' ')
OVO_S1=$(comm -12 $T/o_s1 $T/o_new | wc -l | tr -d ' ')
OV_N=$(comm -12 $T/p_n1 $T/p_n2 | wc -l | tr -d ' ')
echo "S1 物理块: $(tr '\n' ' ' < $T/p_s1)" >> $L
echo "B1 物理块: $(tr '\n' ' ' < $T/p_b1)" >> $L
echo "N1 物理块: $(tr '\n' ' ' < $T/p_n1)" >> $L
echo "N2 物理块: $(tr '\n' ' ' < $T/p_n2)" >> $L
echo "S1 dev:ino: $(tr '\n' ' ' < $T/o_s1)" >> $L
echo "N1+N2 dev:ino: $(tr '\n' ' ' < $T/o_new)" >> $L
echo "重叠：S1 与新块物理重叠=${OV_S1} 块；B1 与新块物理重叠=${OV_B1} 块（B1 若已被结束则仅反映分配历史）；S1 与新块 dev:ino 相同=${OVO_S1}；N1 与 N2 物理重叠=${OV_N} 块" >> $L
S1C=$(grep -c "CORRUPT" $T/s1.out)
S1X=$(grep -c "内容来源变化.*tag=4e" $T/s1.out)
echo "S1（旧安全层持有者，进程仍存活）的完整性事件: CORRUPT 行数=$S1C；观察到内容来源变为 N1 的 tag=4e 的行数=$S1X（>0 表示 S1 的区域被 N1 写入的数据覆盖）" >> $L
echo "说明：修复后第 2 代驱动不再清零被存活旧持有者占用的块（日志 blockmap 隔离），S1 数据应保持完整；未修复的旧版本此处曾变为全零" >> $L
# 释放回池检查：结束存活旧持有者 S1 后，它被隔离的块应清零并放回池（驱动占用块数减少 S1 的块数）
used_of() { ./aimemctl status 2>&1 | grep -E '^devm-aimem' | sed -n 's/.*(\([0-9]*\)\/[0-9]* blocks in use).*/\1/p'; }
sleep 10   # 等 N1/N2 持有者结束（它们各持有 12 s），避免把它们的块算进 S1 的释放量
USED_B=$(used_of)
echo "--- 结束 S1 之前：驱动占用块数 $USED_B" >> $L
slay -9 -f t28_holder
sleep 4
USED_A=$(used_of)
echo "--- 结束 S1 之后：驱动占用块数 $USED_A（应比之前少 S1 的 4 块）" >> $L
slog2info 2>/dev/null | grep -E 'released after old holder' | tail -6 >> $L
FREED=$((USED_B - USED_A))
echo "S1 结束后释放回池的块数=$FREED" >> $L
if [ "$OV_S1" = 0 ] && [ "$FREED" = 4 ] && [ "$OVO_S1" = 0 ] && [ "$OV_N" = 0 ] && [ "$S1C" = 0 ] && [ "$S1X" = 0 ]; then VERDICT=PASS; else VERDICT=FAIL; fi
echo "### T28 VERDICT=$VERDICT（新块与存活旧持有者 S1 的块物理地址不相交、dev:ino 不同、S1 数据完整、S1 结束后其 4 块释放回池）" | tee -a $L
stop_all
echo "### T28 SUMMARY ov_s1_phys=$OV_S1 ov_b1_phys=$OV_B1 ov_s1_devino=$OVO_S1 ov_n1_n2=$OV_N s1_corrupt_lines=$S1C s1_saw_n1_data=$S1X" | tee -a $L
