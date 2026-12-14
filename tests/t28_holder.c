/*
 * t28_holder - the holder used by T28 (PCI BAR post-restart block-overlap check).
 *
 *   t28_holder <tag, 1 hex byte> <mb> <block_kb> <seconds>
 *
 * Behavior: build a fixed-size arena via libaimem (the tier is decided by the run identity, as with aimem_demo stubborn),
 * fill the whole region with tag, and print for each block: virtual address, physical address (mem_offset64), and the mapped object's dev/ino
 * (from /proc/self/as DCMD_PROC_MAPINFO); then once a second it spot-checks the first and last word of each 4 KiB page:
 * if the content is no longer the value it wrote, it prints CORRUPT once (only on a state change), and prints recovery too.
 * At the end it prints a FINAL line. This program never rewrites its data: if the region is overwritten or zeroed by another party, that is only observed faithfully.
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

/* spot-check the first and last word of each page; return the number of mismatching words, writing the first mismatch into *off, *got */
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

/* read this process's mapping table; returns EOK on success, *out freed by the caller */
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
    int last_src = -1;   /* the most recently observed content-source tag during corruption; print another line only when it changes */
    for (unsigned long t = 1; t <= secs; t++) {
        sleep(1);
        size_t off = 0;
        uint64_t got = 0;
        size_t bad = check((const volatile uint64_t *)base, bytes, (uint8_t)tag, &off, &got);
        if ((bad != 0) != corrupt) {
            corrupt = bad != 0;
            transitions++;
            if (corrupt)
                printf("[t28 %d tag=%02lx] t=%lus CORRUPT bad_words=%zu first_off=0x%zx got=0x%016llx expected=0x%016llx (content source tag=%02llx)\n",
                       pid, tag, t, bad, off, (unsigned long long)got, (unsigned long long)word_of((uint8_t)tag, off / 8), (unsigned long long)(got >> 56));
            else printf("[t28 %d tag=%02lx] t=%lus integrity restored\n", pid, tag, t);
            last_src = corrupt ? (int)(got >> 56) : -1;
        } else if (corrupt && (int)(got >> 56) != last_src) {
            last_src = (int)(got >> 56);
            transitions++;
            printf("[t28 %d tag=%02lx] t=%lus corrupted region content source changed: first_off=0x%zx got=0x%016llx (content source tag=%02x)\n", pid, tag, t, off,
                   (unsigned long long)got, last_src);
        }
    }
    printf("[t28 %d tag=%02lx] FINAL integrity=%s transitions=%d\n", pid, tag, corrupt ? "CORRUPT" : "OK", transitions);
    aimem_close(s);
    return 0;
}
