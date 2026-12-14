/*
 * P3: Baseline WITHOUT /dev/aimem: weights shared through a named POSIX shm object.
 * Usage:
 *   named_shm_probe create <name> <mb>   create + fill 0xA5, print checksum, hold 20s
 *   named_shm_probe tamper <name>        open RW, overwrite first page, ftruncate smaller
 *   named_shm_probe check  <name>        open RO, print size + checksum of first 1MB
 */
#define _QNX_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static uint64_t fnv(const uint8_t *d, size_t n) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < n; i++) { h ^= d[i]; h *= 1099511628211ULL; }
    return h;
}

int main(int argc, char **argv) {
    if (argc < 3) return 2;
    const char *mode = argv[1], *name = argv[2];
    if (strcmp(mode, "create") == 0 && argc == 4) {
        size_t sz = (size_t)strtoull(argv[3], NULL, 10) * 1024 * 1024;
        int fd = shm_open(name, O_RDWR | O_CREAT | O_TRUNC, 0644);
        if (fd < 0 || ftruncate(fd, (off_t)sz) != 0) { perror("create"); return 1; }
        uint8_t *p = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED) { perror("mmap"); return 1; }
        memset(p, 0xA5, sz);
        printf("[create] %s size=%zu fnv(1MB)=0x%016llX\n", name, sz, (unsigned long long)fnv(p, 1 << 20));
        fflush(stdout);
        sleep(20);
    } else if (strcmp(mode, "tamper") == 0) {
        int fd = shm_open(name, O_RDWR, 0);
        if (fd < 0) { printf("[tamper] open RW FAILED errno=%d(%s)\n", errno, strerror(errno)); return 1; }
        uint8_t *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED) { printf("[tamper] mmap RW FAILED errno=%d(%s)\n", errno, strerror(errno)); return 1; }
        memset(p, 0x00, 4096);
        printf("[tamper] overwrote first page: OK\n");
        int rc = ftruncate(fd, 4096);
        printf("[tamper] ftruncate(4096) rc=%d errno=%d(%s)\n", rc, rc ? errno : 0, rc ? strerror(errno) : "-");
    } else if (strcmp(mode, "unlink") == 0) {
        int rc = shm_unlink(name);
        printf("[unlink] %s rc=%d errno=%d(%s)\n", name, rc, rc ? errno : 0, rc ? strerror(errno) : "-");
    } else if (strcmp(mode, "check") == 0) {
        int fd = shm_open(name, O_RDONLY, 0);
        if (fd < 0) { printf("[check] open RO FAILED errno=%d(%s)\n", errno, strerror(errno)); return 1; }
        struct stat st;
        fstat(fd, &st);
        size_t n = st.st_size < (1 << 20) ? (size_t)st.st_size : (size_t)(1 << 20);
        uint8_t *p = mmap(NULL, n, PROT_READ, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED) { printf("[check] mmap FAILED errno=%d(%s)\n", errno, strerror(errno)); return 1; }
        printf("[check] %s size=%lld fnv(first %zu)=0x%016llX\n", name, (long long)st.st_size, n, (unsigned long long)fnv(p, n));
    }
    return 0;
}
