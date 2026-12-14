/*
 * t28_jdump —— 只读打印 /dev/shmem/aimem_journal 中的有效条目（T28 用，对照旧持有者映射的 dev/ino）。
 * 同一槽位在两份副本都有效时取 seq 较大者，与驱动解码规则一致。输出行以 "JDUMP " 开头。
 * 不修改日志；驱动运行与否都可执行。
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
