#!/bin/sh
# T29 旧版（JNL_VERSION=1，条目 576 字节）日志文件兼容行为（目标机上运行）：sh /data/t29_old_journal.sh <run号>
# 旧版日志文件总大小 221328 字节，新版 224400 字节。驱动按文件大小判断格式，不符则整体重建并 journal_lost +1。
# 两种旧版文件：A 段 全零内容；B 段 前 8 字节写入魔数 AIMJ 与 version=1，其余随机（不是真正旧版驱动生成的文件，只验证按大小判定的路径）。
# 每段检查：驱动能启动、日志出现 size mismatch 提示、aimemctl 的 journal_lost=1、重启后文件为新版大小，
# 再重启一次驱动，确认 journal_lost 不被重复累加且新日志可正常解码。
# 另检查 level 行：重建后、root ack 前为 critical，ack 后不再 critical（原先只按代码推断，未实测）。
D=/data
E=$D/evidence
RUN=${1:?need run}
CONF=${CONF:-$D/aimem.conf}
L=$E/T29_run$RUN.log
J=/dev/shmem/aimem_journal
cd $D
stop_all() { slay -9 -f aimem_demo 2>/dev/null; slay -f devm-aimem 2>/dev/null; sleep 1; }
start_driver() {   # $1 = 日志标签
    ./devm-aimem -c $CONF > $E/T29_driver_$1_run$RUN.log 2>&1 &
    n=0; while [ ! -e /dev/aimem ] && [ $n -lt 30 ]; do sleep 1; n=$((n+1)); done
    sleep 1
}
{ echo "# T29: 旧版日志文件兼容"; echo "配置: $CONF"; uname -a; date; echo; } > $L
PASS=0
seg() {   # $1=标签 $2=构造旧文件的命令
    echo "## $1" >> $L
    stop_all
    rm -f $J
    eval "$2"
    echo "旧文件大小: $(ls -l $J | awk '{print $5}') 字节" >> $L
    start_driver "$3"
    echo "--- 驱动日志 journal 行" >> $L
    grep journal $E/T29_driver_$3_run$RUN.log >> $L
    ./aimemctl status | grep -E '^recovery' >> $L
    LOST1=$(./aimemctl recovery 2>&1 | grep '^journal_lost' | cut -d= -f2)
    SZ=$(ls -l $J | awk '{print $5}')
    echo "重建后文件大小: $SZ 字节（新版应为 224400）  journal_lost=$LOST1（应为 1）" >> $L
    # 级别检查：旧格式日志被重建后、root ack 前为 critical；ack 后不再 critical（读 /dev/aimem 时重算级别）
    LV1=$(grep '^level' /dev/aimem | awk '{print $2}')
    ./aimemctl recovery ack >> $L 2>&1
    LV2=$(grep '^level' /dev/aimem | awk '{print $2}')
    echo "level: ack 前=$LV1（应为 critical） ack 后=$LV2（应不是 critical）" >> $L
    LVOK=0; [ "$LV1" = critical ] && [ "$LV2" != critical ] && LVOK=1
    stop_all
    start_driver "$3"b
    echo "--- 第二次重启（新版文件）驱动日志 journal 行" >> $L
    grep journal $E/T29_driver_$3b_run$RUN.log >> $L
    LOST2=$(./aimemctl recovery 2>&1 | grep '^journal_lost' | cut -d= -f2)
    echo "第二次重启后 journal_lost=$LOST2（应仍为 1，不重复累加）" >> $L
    ok=0
    [ "$SZ" = 224400 ] && [ "$LOST1" = 1 ] && [ "$LOST2" = 1 ] && grep -q 'size 221328 != 224400' $E/T29_driver_$3_run$RUN.log && [ "$LVOK" = 1 ] && ok=1
    echo "判定 $3: $ok" >> $L
    echo >> $L
    stop_all
    PASS=$((PASS + ok))
}
seg "A 段：旧大小全零文件" "dd if=/dev/zero of=$J bs=221328 count=1 2>/dev/null" A
seg "B 段：旧大小、含旧版魔数与 version=1 头外观的文件" "dd if=/dev/urandom of=$J bs=221328 count=1 2>/dev/null; printf 'AIMJ\\001\\000\\000\\000' | dd of=$J bs=1 count=8 conv=notrunc 2>/dev/null" B
rm -f $J
echo "### T29 SUMMARY pass=$PASS/2" | tee -a $L
