/*
 * t28_holder —— T28（PCI BAR 重启后块重叠检查）使用的持有者。
 *
 *   t28_holder <tag 十六进制 1 字节> <mb> <block_kb> <seconds>
 *
 * 行为：经 libaimem 建一个固定大小的 arena（层级由运行身份决定，与 aimem_demo stubborn 相同），
 * 用 tag 写满整个区域，打印每个块的：虚拟地址、物理地址（mem_offset64）、映射对象的 dev/ino
 * （/proc/self/as 的 DCMD_PROC_MAPINFO），之后每秒抽查每个 4 KiB 页的首尾两个字：
 * 内容不再是自己写入的值就打印一次 CORRUPT（状态变化时才打印），恢复也打印。
 * 结束时打印 FINAL 一行。本程序从不重写数据：区域被别人改写或清零，只会被如实观察到。
 */
#define _QNX_SOURCE
#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/procfs.h>
#include <time.h>
#include <unistd.h>
#include "aimem.h"

static uint64_t word_of(uint8_t tag, size_t idx) { return ((uint64_t)tag << 56) | ((uint64_t)idx & 0x00FFFFFFFFFFFFFFULL); }

static void fill(volatile uint64_t *p, size_t bytes, uint8_t tag) {
    for (size_t i = 0; i < bytes / 8; i++) p[i] = word_of(tag, i);
}

/* 抽查每页首尾两个字；返回不符的字数，第一个不符处写入 *off、*got */
static size_t check(const volatile uint64_t *p, size_t bytes, uint8_t tag, size_t *off, uint64_t *got) {
    size_t bad = 0;
    for (size_t pg = 0; pg < bytes; pg += 4096) {
        size_t idx[2] = { pg / 8, (pg + 4096) / 8 - 1 };
        for (int k = 0; k < 2; k++) {
            uint64_t v = p[idx[k]];
            if (v != word_of(tag, idx[k])) {
                if (bad == 0) { *off = idx[k] * 8; *got = v; }
                bad++;
            }
        }
    }
    return bad;
}

/* 读取本进程映射表；成功返回 EOK，*out 由调用者 free */
static int read_maps(procfs_mapinfo **out, int *nout) {
    int fd = open("/proc/self/as", O_RDONLY);
    if (fd < 0) return errno;
    int n = 0;
    int rc = devctl(fd, DCMD_PROC_MAPINFO, NULL, 0, &n);
    if (rc != EOK || n < 0) { close(fd); return rc ? rc : EIO; }
    size_t cap = (size_t)n + 16;
    procfs_mapinfo *mi = calloc(cap, sizeof(*mi));
    if (!mi) { close(fd); return ENOMEM; }
    int got = 0;
    rc = devctl(fd, DCMD_PROC_MAPINFO, mi, (int)(cap * sizeof(*mi)), &got);
    close(fd);
    if (rc != EOK || got < 0 || (size_t)got > cap) { free(mi); return rc ? rc : EIO; }
    *out = mi;
    *nout = got;
    return EOK;
}

int main(int argc, char **argv) {
    if (argc != 5) { fprintf(stderr, "usage: %s <tag-hex> <mb> <block_kb> <seconds>\n", argv[0]); return 2; }
    char *e1 = NULL, *e2 = NULL, *e3 = NULL, *e4 = NULL;
    unsigned long tag = strtoul(argv[1], &e1, 16);
    unsigned long mb = strtoul(argv[2], &e2, 10);
    unsigned long bkb = strtoul(argv[3], &e3, 10);
    unsigned long secs = strtoul(argv[4], &e4, 10);
    if (*e1 || *e2 || *e3 || *e4 || tag == 0 || tag > 255 || mb == 0 || bkb == 0) { fprintf(stderr, "bad arguments\n"); return 2; }
    setvbuf(stdout, NULL, _IOLBF, 0);
    const size_t bytes = (size_t)mb << 20, blk = (size_t)bkb << 10;
    const int pid = (int)getpid();

    aimem_t *s = aimem_open();
    if (!s) { printf("[t28 %d tag=%02lx] aimem_open FAILED: %s\n", pid, tag, strerror(errno)); return 1; }
    aimem_arena_t *a = aimem_arena_create(s, 0, bytes, bytes);
    if (!a) { printf("[t28 %d tag=%02lx] arena FAILED: %s\n", pid, tag, strerror(errno)); aimem_close(s); return 1; }
    uint8_t *base = aimem_arena_base(a);
    fill((volatile uint64_t *)base, bytes, (uint8_t)tag);
    printf("[t28 %d tag=%02lx] tier=%u arena %zu MiB base=%p\n", pid, tag, aimem_arena_tier(a), aimem_arena_size(a) >> 20, (void *)base);

    procfs_mapinfo *mi = NULL;
    int nm = 0;
    int me = read_maps(&mi, &nm);
    if (me != EOK) printf("[t28 %d tag=%02lx] maps read failed errno=%d\n", pid, tag, me);
    for (size_t b = 0; b < bytes / blk; b++) {
        uintptr_t va = (uintptr_t)base + b * blk;
        off64_t phys = 0;
        size_t contig = 0;
        int pe = mem_offset64((void *)va, NOFD, 4096, &phys, &contig) == 0 ? 0 : errno;
        unsigned long long dev = 0, ino = 0, moff = 0;
        for (int i = 0; me == EOK && i < nm; i++)
            if (va >= (uintptr_t)mi[i].vaddr && va < (uintptr_t)mi[i].vaddr + mi[i].size) { dev = mi[i].dev; ino = mi[i].ino; moff = (unsigned long long)mi[i].offset; break; }
        if (pe == 0) printf("[t28 %d tag=%02lx] block %zu vaddr=%p phys=0x%llx dev=%llu ino=%llu mapinfo_offset=0x%llx\n", pid, tag, b, (void *)va, (unsigned long long)phys, dev, ino, moff);
        else printf("[t28 %d tag=%02lx] block %zu vaddr=%p phys=ERR(%d) dev=%llu ino=%llu\n", pid, tag, b, (void *)va, pe, dev, ino);
    }
    free(mi);

    int corrupt = 0, transitions = 0;
    int last_src = -1;   /* 损坏期间最近一次观察到的内容来源 tag，变化时再打印一行 */
    for (unsigned long t = 1; t <= secs; t++) {
        sleep(1);
        size_t off = 0;
        uint64_t got = 0;
        size_t bad = check((const volatile uint64_t *)base, bytes, (uint8_t)tag, &off, &got);
        if ((bad != 0) != corrupt) {
            corrupt = bad != 0;
            transitions++;
            if (corrupt)
                printf("[t28 %d tag=%02lx] t=%lus CORRUPT bad_words=%zu first_off=0x%zx got=0x%016llx expected=0x%016llx (内容来源 tag=%02llx)\n",
                       pid, tag, t, bad, off, (unsigned long long)got, (unsigned long long)word_of((uint8_t)tag, off / 8), (unsigned long long)(got >> 56));
            else printf("[t28 %d tag=%02lx] t=%lus integrity restored\n", pid, tag, t);
            last_src = corrupt ? (int)(got >> 56) : -1;
        } else if (corrupt && (int)(got >> 56) != last_src) {
            last_src = (int)(got >> 56);
            transitions++;
            printf("[t28 %d tag=%02lx] t=%lus 损坏区域的内容来源变化: first_off=0x%zx got=0x%016llx (内容来源 tag=%02x)\n", pid, tag, t, off,
                   (unsigned long long)got, last_src);
        }
    }
    printf("[t28 %d tag=%02lx] FINAL integrity=%s transitions=%d\n", pid, tag, corrupt ? "CORRUPT" : "OK", transitions);
    aimem_close(s);
    return 0;
}
