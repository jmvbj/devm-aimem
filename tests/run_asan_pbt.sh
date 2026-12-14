#!/bin/bash
# 用 ASan + UBSan 构建的 journal.c / recovery.c 跑全部 Hypothesis 属性测试（主机侧）。
# 用法: bash tests/run_asan_pbt.sh   输出同时写入 docs/evidence/asan_pbt_run.log
cd "$(dirname "$0")/.." || exit 1
make host-asan || exit 1
LOG=docs/evidence/asan_pbt_run.log
LIBASAN=$(gcc -print-file-name=libasan.so)
{
echo "# 主机侧 sanitizer 检查: journal.c / recovery.c + 全部属性测试"; date; gcc --version | head -1
echo "库: build/host-asan/libaimem_logic.so"
echo "已插桩符号数 (__asan_*): $(nm -D build/host-asan/libaimem_logic.so | grep -c '__asan_')  (__ubsan_*): $(nm -D build/host-asan/libaimem_logic.so | grep -c '__ubsan_')"
echo "LD_PRELOAD=$LIBASAN  ASAN_OPTIONS=detect_leaks=0:abort_on_error=0:halt_on_error=1  UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1"
echo "--- 阴性对照: 故意越界读，确认 ASan 确实在监视（预期报 ERROR: AddressSanitizer）"
cat > /tmp/asan_ctl.c <<'EOF'
#include <stdlib.h>
int main(int c, char **v) { volatile char *p = malloc(8); (void)v; return p[8 + c]; }
EOF
gcc -g -fsanitize=address /tmp/asan_ctl.c -o /tmp/asan_ctl && ASAN_OPTIONS=detect_leaks=0 /tmp/asan_ctl 2>&1 | grep -m2 -E 'ERROR: AddressSanitizer|READ of size'
echo "--- 正式运行"
LD_PRELOAD=$LIBASAN ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
  AIMEM_LOGIC_SO=$PWD/build/host-asan/libaimem_logic.so \
  tests/pbt/.venv/bin/python -m pytest -q -p no:cacheprovider tests/pbt 2>&1 | tail -25
echo "pytest 退出码: ${PIPESTATUS[0]}"
} 2>&1 | tee $LOG
