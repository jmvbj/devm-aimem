#!/bin/bash
# Run all Hypothesis property tests (host side) against journal.c / recovery.c built with ASan + UBSan.
# Usage: bash tests/run_asan_pbt.sh   output is also written to docs/evidence/asan_pbt_run.log
cd "$(dirname "$0")/.." || exit 1
make host-asan || exit 1
LOG=docs/evidence/asan_pbt_run.log
LIBASAN=$(gcc -print-file-name=libasan.so)
{
echo "# host-side sanitizer check: journal.c / recovery.c + all property tests"; date; gcc --version | head -1
echo "library: build/host-asan/libaimem_logic.so"
echo "instrumented symbol count (__asan_*): $(nm -D build/host-asan/libaimem_logic.so | grep -c '__asan_')  (__ubsan_*): $(nm -D build/host-asan/libaimem_logic.so | grep -c '__ubsan_')"
echo "LD_PRELOAD=$LIBASAN  ASAN_OPTIONS=detect_leaks=0:abort_on_error=0:halt_on_error=1  UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1"
echo "--- negative control: an intentional out-of-bounds read to confirm ASan is really watching (expect ERROR: AddressSanitizer)"
cat > /tmp/asan_ctl.c <<'EOF'
#include <stdlib.h>
int main(int c, char **v) { volatile char *p = malloc(8); (void)v; return p[8 + c]; }
EOF
gcc -g -fsanitize=address /tmp/asan_ctl.c -o /tmp/asan_ctl && ASAN_OPTIONS=detect_leaks=0 /tmp/asan_ctl 2>&1 | grep -m2 -E 'ERROR: AddressSanitizer|READ of size'
echo "--- real run"
LD_PRELOAD=$LIBASAN ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
  AIMEM_LOGIC_SO=$PWD/build/host-asan/libaimem_logic.so \
  tests/pbt/.venv/bin/python -m pytest -q -p no:cacheprovider tests/pbt 2>&1 | tail -25
echo "pytest exit code: ${PIPESTATUS[0]}"
} 2>&1 | tee $LOG
