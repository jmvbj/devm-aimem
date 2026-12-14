# QNX SDP 8.0 cross build for devm-aimem
ARCH    ?= x86_64
CC      := qcc -Vgcc_nto$(ARCH)
AR      := nto$(ARCH)-ar
CFLAGS  := -std=gnu11 -O2 -Wall -Wextra -Werror -Iinclude
OUT     := build/$(ARCH)

BINS := $(OUT)/devm-aimem $(OUT)/aimemctl $(OUT)/aimem_demo $(OUT)/ctl_loop $(OUT)/cpu_contend $(OUT)/libaimem.a
PROBES := $(OUT)/probe_qnx8_shm_api $(OUT)/probe_handle_diag $(OUT)/probe_blocks $(OUT)/probe_notify \
          $(OUT)/rlimit_probe $(OUT)/named_shm_probe $(OUT)/d8_client $(OUT)/probe_timer \
          $(OUT)/plain_llm $(OUT)/probe_tymem $(OUT)/probe_tymem2 $(OUT)/probe_pcibar $(OUT)/probe_keeper $(OUT)/probe_cputime $(OUT)/probe_mmap_ext $(OUT)/probe_handle_revoke $(OUT)/probe_journal $(OUT)/journal_poke

all: $(BINS)
probes: $(PROBES)

$(OUT):
	mkdir -p $(OUT)

$(OUT)/devm-aimem: src/devm_aimem.c src/journal.c src/recovery.c src/journal.h src/recovery.h include/aimem_proto.h | $(OUT)
	$(CC) $(CFLAGS) -Isrc src/devm_aimem.c src/journal.c src/recovery.c -o $@ -lslog2 -lcrypto -lpci

$(OUT)/libaimem.o: src/libaimem.c include/aimem.h include/aimem_proto.h | $(OUT)
	$(CC) $(CFLAGS) -c src/libaimem.c -o $@

$(OUT)/libaimem.a: $(OUT)/libaimem.o
	$(AR) rcs $@ $<

$(OUT)/aimem_demo: src/aimem_demo.c $(OUT)/libaimem.a | $(OUT)
	$(CC) $(CFLAGS) src/aimem_demo.c -o $@ -L$(OUT) -laimem

$(OUT)/aimemctl: src/aimemctl.c $(OUT)/libaimem.a | $(OUT)
	$(CC) $(CFLAGS) src/aimemctl.c -o $@ -L$(OUT) -laimem

$(OUT)/ctl_loop: demo/ctl_loop.c | $(OUT)
	$(CC) $(CFLAGS) $< -o $@

$(OUT)/d8_client: tests/d8_client.c $(OUT)/libaimem.a | $(OUT)
	$(CC) $(CFLAGS) tests/d8_client.c -o $@ -L$(OUT) -laimem

$(OUT)/probe_qnx8_shm_api: src/probe_qnx8_shm_api.c | $(OUT)
	$(CC) $(CFLAGS) $< -o $@
$(OUT)/probe_handle_diag: src/probe_handle_diag.c | $(OUT)
	$(CC) $(CFLAGS) $< -o $@
$(OUT)/probe_blocks: tests/probe_blocks.c | $(OUT)
	$(CC) $(CFLAGS) $< -o $@
$(OUT)/probe_notify: tests/probe_notify.c | $(OUT)
	$(CC) $(CFLAGS) $< -o $@
$(OUT)/rlimit_probe: tests/rlimit_probe.c | $(OUT)
	$(CC) $(CFLAGS) $< -o $@
$(OUT)/cpu_contend: demo/cpu_contend.c $(OUT)/libaimem.a | $(OUT)
	$(CC) $(CFLAGS) demo/cpu_contend.c -o $@ -L$(OUT) -laimem
$(OUT)/plain_llm: tests/plain_llm.c | $(OUT)
	$(CC) $(CFLAGS) $< -o $@
$(OUT)/probe_tymem: tests/probe_tymem.c | $(OUT)
	$(CC) $(CFLAGS) $< -o $@
$(OUT)/probe_tymem2: tests/probe_tymem2.c | $(OUT)
	$(CC) $(CFLAGS) $< -o $@
$(OUT)/probe_pcibar: tests/probe_pcibar.c | $(OUT)
	$(CC) $(CFLAGS) $< -o $@ -lpci
$(OUT)/probe_keeper: tests/probe_keeper.c | $(OUT)
	$(CC) $(CFLAGS) $< -o $@
$(OUT)/probe_cputime: tests/probe_cputime.c | $(OUT)
	$(CC) $(CFLAGS) $< -o $@
$(OUT)/probe_timer: tests/probe_timer.c | $(OUT)
	$(CC) $(CFLAGS) $< -o $@
$(OUT)/named_shm_probe: tests/named_shm_probe.c | $(OUT)
	$(CC) $(CFLAGS) $< -o $@

$(OUT)/probe_mmap_ext: tests/probe_mmap_ext.c | $(OUT)
	$(CC) $(CFLAGS) $< -o $@

$(OUT)/probe_handle_revoke: tests/probe_handle_revoke.c | $(OUT)
	$(CC) $(CFLAGS) $< -o $@

$(OUT)/probe_journal: tests/probe_journal.c | $(OUT)
	$(CC) $(CFLAGS) $< -o $@

# T23：驱动停机时破坏日志的工具，复用 journal.c 的校验函数
$(OUT)/journal_poke: tests/journal_poke.c src/journal.c src/journal.h | $(OUT)
	$(CC) $(CFLAGS) -Isrc tests/journal_poke.c src/journal.c -o $@

# 主机侧纯逻辑库（journal/recovery），供 Hypothesis 属性测试通过 ctypes 加载
HOST_CC     ?= gcc
HOST_CFLAGS := -std=gnu11 -Wall -Wextra -Werror -shared -fPIC -Iinclude -Isrc
HOST_OUT    := build/host

host-logic: $(HOST_OUT)/libaimem_logic.so

$(HOST_OUT)/libaimem_logic.so: src/journal.c src/recovery.c src/journal.h src/recovery.h
	mkdir -p $(HOST_OUT)
	$(HOST_CC) $(HOST_CFLAGS) src/journal.c src/recovery.c -o $@

clean:
	rm -rf build

.PHONY: all probes clean host-logic
# 主机侧 sanitizer 构建（不改变上面的既有目标）：journal.c / recovery.c 带 ASan + UBSan，
# 用法见 README：LD_PRELOAD=$(gcc -print-file-name=libasan.so) ASAN_OPTIONS=detect_leaks=0 \
#   AIMEM_LOGIC_SO=build/host-asan/libaimem_logic.so tests/pbt/.venv/bin/python -m pytest -q tests/pbt
ASAN_OUT    := build/host-asan
ASAN_CFLAGS := -std=gnu11 -Wall -Wextra -Werror -shared -fPIC -Iinclude -Isrc -g -O1 \
               -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer
host-asan: $(ASAN_OUT)/libaimem_logic.so
$(ASAN_OUT)/libaimem_logic.so: src/journal.c src/recovery.c src/journal.h src/recovery.h
	mkdir -p $(ASAN_OUT)
	$(HOST_CC) $(ASAN_CFLAGS) src/journal.c src/recovery.c -o $@
.PHONY: host-asan

# ---------------------------------------------------------------------------------------------
# 加固版与故障注入版（新增目标，不改变上面的既有目标与产物）
#   make hardened       -> build/x86_64/devm-aimem-hardened
#       -fstack-protector-strong -D_FORTIFY_SOURCE=2，另加 -Wformat=2 -Wformat-security -Warray-bounds
#       （仍受 CFLAGS 中的 -Wall -Wextra -Werror 约束，零警告才算构建成功）
#   make devm-aimem-fi  -> build/x86_64/devm-aimem-fi
#       -DAIMEM_FAULT_INJECT：编入 src/devm_aimem.c 里 #ifdef 隔离的测试代码（AIMEM_TEST_MAPFAIL=<pid>），
#       仅用于 tests/t27_mapfail.sh，不得部署为正式驱动
#   make sanitize-probe -> 仅探测 qcc 对 -fsanitize=address/undefined 的支持（编译与链接分别记录），产物不保留
# ---------------------------------------------------------------------------------------------
DRV_SRCS  := src/devm_aimem.c src/journal.c src/recovery.c
DRV_DEPS  := $(DRV_SRCS) src/journal.h src/recovery.h include/aimem_proto.h
DRV_LIBS  := -lslog2 -lcrypto -lpci
HARD_FLAGS := -fstack-protector-strong -D_FORTIFY_SOURCE=2 -Wformat=2 -Wformat-security -Warray-bounds

hardened: $(OUT)/devm-aimem-hardened
$(OUT)/devm-aimem-hardened: $(DRV_DEPS) | $(OUT)
	$(CC) $(CFLAGS) $(HARD_FLAGS) -Isrc $(DRV_SRCS) -o $@ $(DRV_LIBS)

devm-aimem-fi: $(OUT)/devm-aimem-fi
$(OUT)/devm-aimem-fi: $(DRV_DEPS) | $(OUT)
	$(CC) $(CFLAGS) -DAIMEM_FAULT_INJECT -Isrc $(DRV_SRCS) -o $@ $(DRV_LIBS)

sanitize-probe: SHELL := /bin/bash
sanitize-probe: | $(OUT)
	@for s in address undefined; do \
	  echo "== -fsanitize=$$s: 仅编译(-c)"; \
	  $(CC) $(CFLAGS) -fsanitize=$$s -Isrc -c src/journal.c -o $(OUT)/san_probe_$$s.o; echo "编译退出码=$$?"; \
	  echo "== -fsanitize=$$s: 链接 devm-aimem（不加运行库）"; \
	  $(CC) $(CFLAGS) -fsanitize=$$s -Isrc $(DRV_SRCS) -o $(OUT)/san_probe_$$s $(DRV_LIBS) > $(OUT)/san_probe_$$s.log 2>&1; rc=$$?; \
	  head -4 $(OUT)/san_probe_$$s.log; echo "...（共 $$(grep -c 'undefined reference' $(OUT)/san_probe_$$s.log) 处 undefined reference）"; \
	  echo "链接退出码=$$rc"; \
	  lib=asan; [ $$s = undefined ] && lib=ubsan; \
	  echo "== -fsanitize=$$s: 链接 devm-aimem，显式加 -l$$lib（qcc 不会自动链接运行库）"; \
	  $(CC) $(CFLAGS) -fsanitize=$$s -Isrc $(DRV_SRCS) -o $(OUT)/san_probe_$$s $(DRV_LIBS) -l$$lib > $(OUT)/san_probe_$$s.log 2>&1; rc=$$?; \
	  head -4 $(OUT)/san_probe_$$s.log; echo "链接退出码=$$rc（0 为成功）"; \
	  rm -f $(OUT)/san_probe_$$s.o $(OUT)/san_probe_$$s $(OUT)/san_probe_$$s.log; \
	done
.PHONY: hardened devm-aimem-fi sanitize-probe

# T28（PCI BAR 重启后块重叠检查）工具：持有者与日志只读转储；make t28
$(OUT)/t28_holder: tests/t28_holder.c $(OUT)/libaimem.a | $(OUT)
	$(CC) $(CFLAGS) tests/t28_holder.c -o $@ -L$(OUT) -laimem
$(OUT)/t28_jdump: tests/t28_jdump.c src/journal.c src/journal.h | $(OUT)
	$(CC) $(CFLAGS) -Isrc tests/t28_jdump.c src/journal.c -o $@
t28: $(OUT)/t28_holder $(OUT)/t28_jdump
.PHONY: t28
# 驱动本体 sanitizer 版（新增目标，不改变既有目标）：make devm-aimem-san -> build/x86_64/devm-aimem-san
#   -fsanitize=address,undefined，qcc 不会自动链接运行库，必须显式加 -lasan -lubsan
#   目标机运行要求：客户机内存至少 3 GiB（QNX_VM_MEM=4096 scripts/qnx_vm_start.sh），
#   并把 libasan.so.8 / libubsan.so.1 等运行库放到 LD_LIBRARY_PATH 可见的目录（见 tests/san_run.sh）
SAN_FLAGS := -fsanitize=address,undefined -fno-omit-frame-pointer -g
devm-aimem-san: $(OUT)/devm-aimem-san
$(OUT)/devm-aimem-san: $(DRV_DEPS) | $(OUT)
	$(CC) $(CFLAGS) $(SAN_FLAGS) -Isrc $(DRV_SRCS) -o $@ $(DRV_LIBS) -lasan -lubsan
.PHONY: devm-aimem-san
# 仅 UBSan 版（新增目标）：make devm-aimem-ubsan -> build/x86_64/devm-aimem-ubsan
#   原因：QNX 8.0 SDK 的 ASan 运行库在资源管理器收到第一条消息时于 __asan::GetCurrentThread() 处 SIGSEGV，
#   不含驱动代码的最小资源管理器同样复现（见 docs/evidence/san_driver_run85.log），因此驱动在目标机上只能跑 UBSan
UBSAN_FLAGS := -fsanitize=undefined -fno-omit-frame-pointer -g
devm-aimem-ubsan: $(OUT)/devm-aimem-ubsan
$(OUT)/devm-aimem-ubsan: $(DRV_DEPS) | $(OUT)
	$(CC) $(CFLAGS) $(UBSAN_FLAGS) -Isrc $(DRV_SRCS) -o $@ $(DRV_LIBS) -lubsan
.PHONY: devm-aimem-ubsan
