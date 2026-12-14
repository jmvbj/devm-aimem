/*
 * P2: Probe QNX 8.0 native memory limits (RLIMIT_AS / RLIMIT_DATA / RLIMIT_FREEMEM).
 * Usage: rlimit_probe <none|as|data|freemem> <value> <anon|shm> <chunk_mb> <max_mb> [hold_sec]
 *  - as/data: value is in MB.  freemem: value is in 0.1% of total system memory.
 *  - anon: mmap(MAP_ANON|MAP_PRIVATE) chunks.  shm: SHM_ANON objects + mmap(MAP_SHARED).
 * Allocates chunk by chunk, touches every page, stops at first failure, reports total.
 */
#define _QNX_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>

static void *alloc_chunk(int use_shm, size_t sz, int *err) {
    void *p;
    if (use_shm) {
        int fd = shm_open(SHM_ANON, O_RDWR | O_CREAT | O_TRUNC, 0600);
        if (fd < 0) { *err = errno; return MAP_FAILED; }
        if (shm_ctl(fd, SHMCTL_ANON, 0, sz) != 0) { *err = errno; close(fd); return MAP_FAILED; }
        p = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED) *err = errno;
        close(fd);
        return p;
    }
    p = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (p == MAP_FAILED) *err = errno;
    return p;
}

int main(int argc, char **argv) {
    if (argc < 6) {
        fprintf(stderr, "usage: %s <none|as|data|freemem> <value> <anon|shm> <chunk_mb> <max_mb> [hold_sec]\n", argv[0]);
        return 2;
    }
    const char *res = argv[1];
    unsigned long long val = strtoull(argv[2], NULL, 10);
    int use_shm = strcmp(argv[3], "shm") == 0;
    size_t chunk = (size_t)strtoull(argv[4], NULL, 10) * 1024 * 1024;
    size_t max_total = (size_t)strtoull(argv[5], NULL, 10) * 1024 * 1024;
    int hold = argc > 6 ? atoi(argv[6]) : 0;

    if (strcmp(res, "none") != 0) {
        struct rlimit rl;
        int which;
        rlim_t lim;
        if (strcmp(res, "as") == 0) { which = RLIMIT_AS; lim = (rlim_t)(val * 1024ULL * 1024ULL); }
        else if (strcmp(res, "data") == 0) { which = RLIMIT_DATA; lim = (rlim_t)(val * 1024ULL * 1024ULL); }
        else if (strcmp(res, "freemem") == 0) { which = RLIMIT_FREEMEM; lim = (rlim_t)val; }
        else { fprintf(stderr, "bad resource\n"); return 2; }
        rl.rlim_cur = lim;
        rl.rlim_max = lim;
        if (setrlimit(which, &rl) != 0) {
            printf("[RESULT] setrlimit(%s=%llu) FAILED errno=%d(%s)\n", res, val, errno, strerror(errno));
            return 1;
        }
        printf("[INFO] setrlimit(%s=%llu) ok\n", res, val);
    }

    size_t total = 0;
    int err = 0;
    while (total < max_total) {
        void *p = alloc_chunk(use_shm, chunk, &err);
        if (p == MAP_FAILED) break;
        memset(p, 0xA5, chunk); /* touch every page so it is really consumed */
        total += chunk;
    }
    printf("[RESULT] res=%s val=%llu kind=%s got_mb=%zu stop_errno=%d(%s)\n", res, val,
           use_shm ? "shm" : "anon", total / (1024 * 1024), err, err ? strerror(err) : "reached max_mb");
    fflush(stdout);
    if (hold > 0) sleep((unsigned)hold);
    return 0;
}
