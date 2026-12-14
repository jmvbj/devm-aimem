/*
 * journal_poke —— 驱动停机时直接破坏 /aimem_journal 的测试工具（T23，需求 8.5）
 *
 *   journal_poke a [slot|hdr]   破坏副本 A 的一处：指定槽位的条目，或 "hdr" 表示副本 A 的头部；
 *                               缺省取第一个有效条目（两份校验均通过且字节数大于 0）
 *   journal_poke b [slot]       同一条目的两份副本都破坏；缺省同上自动选择
 *   journal_poke c              两份头部都破坏
 *
 * 必须以 root 运行，且驱动已停止（否则驱动持有映射，写入会与驱动的日志更新交错）。
 * 破坏方式：翻转目标结构中的一个字节，不重算校验值，因此解码时校验必然失败。
 * 输出以 "JPOKE " 开头的行，便于脚本用 grep 提取；bytes= 为被破坏条目的字节数，供 T23 与
 * recovery 行的 unattributed 比对。
 */
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "journal.h"

/* 条目在该副本中是否有效：标记位正确且校验通过 */
static int entry_ok(const jnl_entry_t *e) {
    return e->valid == JNL_ENTRY_VALID && e->crc == jnl_entry_crc(e);
}

/* 翻转结构中偏移 off 处的一个字节（异或 0x5A，保证内容必然改变） */
static void flip_byte(void *base, size_t off) {
    ((uint8_t *)base)[off] ^= 0x5A;
}

/* 在条目内选择被翻转的位置：bytes 字段首字节，校验覆盖该字段 */
static void poke_entry(jnl_entry_t *e) {
    flip_byte(e, offsetof(jnl_entry_t, bytes));
}

/* 头部：翻转 total_bytes[0] 首字节，校验覆盖该字段 */
static void poke_header(jnl_header_t *h) {
    flip_byte(h, offsetof(jnl_header_t, total_bytes));
}

/* 解析槽位号，非法时返回 -1 */
static int parse_slot(const char *s) {
    char *end = NULL;
    errno = 0;
    unsigned long v = strtoul(s, &end, 10);
    if (errno || end == s || *end != '\0' || v >= JNL_SLOTS) return -1;
    return (int)v;
}

/* 自动选择第一个有效条目：A、B 两份都校验通过且字节数大于 0；找不到返回 -1 */
static int pick_slot(const jnl_file_t *f) {
    for (uint32_t i = 0; i < JNL_SLOTS; i++)
        if (entry_ok(&f->copy[0].e[i]) && entry_ok(&f->copy[1].e[i]) && f->copy[0].e[i].bytes > 0)
            return (int)i;
    return -1;
}

static void usage(void) {
    fprintf(stderr, "usage: journal_poke a [slot|hdr] | b [slot] | c\n");
}

int main(int argc, char **argv) {
    if (argc < 2 || argv[1][0] == '\0' || argv[1][1] != '\0' || argc > 3) { usage(); return 2; }
    const char mode = argv[1][0];
    if (mode != 'a' && mode != 'b' && mode != 'c') { usage(); return 2; }
    if (mode == 'c' && argc != 2) { usage(); return 2; }
    if (geteuid() != 0) { fprintf(stderr, "journal_poke: must run as root\n"); return 1; }

    int fd = shm_open("/aimem_journal", O_RDWR, 0);
    if (fd < 0) { fprintf(stderr, "journal_poke: shm_open /aimem_journal: %s\n", strerror(errno)); return 1; }
    struct stat st;
    if (fstat(fd, &st) != 0) { perror("journal_poke: fstat"); close(fd); return 1; }
    if ((size_t)st.st_size != sizeof(jnl_file_t)) {
        fprintf(stderr, "journal_poke: size %lld != expected %zu\n", (long long)st.st_size, sizeof(jnl_file_t));
        close(fd);
        return 1;
    }
    jnl_file_t *f = mmap(NULL, sizeof(jnl_file_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);   /* 映射建立后不再需要描述符 */
    if (f == MAP_FAILED) { perror("journal_poke: mmap"); return 1; }

    /* 破坏前先汇总当前可读条目，供脚本比对 */
    uint32_t nvalid = 0;
    uint64_t sum[JNL_TIERS] = {0, 0};
    for (uint32_t i = 0; i < JNL_SLOTS; i++) {
        const jnl_entry_t *e = &f->copy[0].e[i];
        if (entry_ok(e) && e->tier < JNL_TIERS) { nvalid++; sum[e->tier] += e->bytes; }
    }
    printf("JPOKE before valid_entries_A=%u bytes_bg=%llu bytes_safety=%llu\n", nvalid,
           (unsigned long long)sum[0], (unsigned long long)sum[1]);

    int rc = 0;
    if (mode == 'c') {
        poke_header(&f->copy[0].hdr);
        poke_header(&f->copy[1].hdr);
        printf("JPOKE mode=c headers=both bytes=0\n");
    } else if (mode == 'a' && argc == 3 && strcmp(argv[2], "hdr") == 0) {
        poke_header(&f->copy[0].hdr);
        printf("JPOKE mode=a target=header copy=A bytes=0\n");
    } else {
        int slot = -1;
        if (argc == 3) {
            slot = parse_slot(argv[2]);
            if (slot < 0) { fprintf(stderr, "journal_poke: bad slot '%s' (0..%d)\n", argv[2], JNL_SLOTS - 1); rc = 2; }
        } else {
            slot = pick_slot(f);
            if (slot < 0) { fprintf(stderr, "journal_poke: no valid entry with bytes > 0\n"); rc = 1; }
        }
        if (rc == 0) {
            jnl_entry_t *a = &f->copy[0].e[slot];
            if (!entry_ok(a) || (mode == 'b' && !entry_ok(&f->copy[1].e[slot]))) {
                fprintf(stderr, "journal_poke: slot %d is not a valid entry in the required copies\n", slot);
                rc = 1;
            } else {
                /* 先记录被破坏条目的信息，再动手 */
                printf("JPOKE mode=%c target=entry slot=%d copies=%s kind=%u tier=%u pid=%d bytes=%llu\n", mode, slot,
                       mode == 'a' ? "A" : "A+B", a->kind, a->tier, (int)a->pid, (unsigned long long)a->bytes);
                poke_entry(a);
                if (mode == 'b') poke_entry(&f->copy[1].e[slot]);
            }
        }
    }
    fflush(stdout);
    if (munmap(f, sizeof(jnl_file_t)) != 0) { perror("journal_poke: munmap"); rc = rc ? rc : 1; }
    return rc;
}
