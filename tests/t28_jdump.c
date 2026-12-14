/*
 * t28_jdump - read-only print of the valid entries in /dev/shmem/aimem_journal (for T28, to compare against the old holder's mapped dev/ino).
 * When both copies of a slot are valid, the larger seq wins, matching the driver's decode rule. Output lines start with "JDUMP ".
 * Does not modify the journal; runs whether or not the driver is running.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include "journal.h"

static int entry_ok(const jnl_entry_t *e) { return e->valid == JNL_ENTRY_VALID && e->crc == jnl_entry_crc(e); }

int main(void) {
    int fd = open("/dev/shmem/aimem_journal", O_RDONLY);
    if (fd < 0) { printf("JDUMP open failed: %s\n", strerror(errno)); return 1; }
    struct stat st;
    if (fstat(fd, &st) != 0 || (size_t)st.st_size < sizeof(jnl_file_t)) {
        printf("JDUMP file too small\n");
        close(fd);
        return 1;
    }
    const jnl_file_t *f = mmap(NULL, sizeof(jnl_file_t), PROT_READ, MAP_SHARED, fd, 0);
    if (f == MAP_FAILED) { printf("JDUMP mmap failed: %s\n", strerror(errno)); close(fd); return 1; }
    int n = 0;
    for (uint32_t i = 0; i < JNL_SLOTS; i++) {
        const jnl_entry_t *a = &f->copy[0].e[i], *b = &f->copy[1].e[i];
        int oa = entry_ok(a), ob = entry_ok(b);
        const jnl_entry_t *e = oa && ob ? (b->seq > a->seq ? b : a) : oa ? a : ob ? b : NULL;
        if (!e || e->nobj == 0) continue;
        n++;
        printf("JDUMP slot=%u kind=%u pid=%d tier=%u nobj=%u blockmap=0x%llx objs=", i, e->kind, (int)e->pid, e->tier, e->nobj,
               (unsigned long long)e->blockmap);
        for (uint32_t k = 0; k < e->nobj && k < JNL_MAX_OBJ; k++)
            printf("%s%llu:%llu", k ? "," : "", (unsigned long long)e->obj[k].dev, (unsigned long long)e->obj[k].ino);
        printf("\n");
    }
    printf("JDUMP entries=%d\n", n);
    munmap((void *)f, sizeof(jnl_file_t));
    close(fd);
    return 0;
}
