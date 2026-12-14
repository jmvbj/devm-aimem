/* X6 second (last) attempt: other open flags and shm_ctl flag combinations for SHMCTL_TYMEM. */
#define _QNX_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define BLK (2u * 1024u * 1024u)

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    static const struct { int t; const char *n; } tfl[] = {
        {POSIX_TYPED_MEM_ALLOCATE, "ALLOCATE"},
        {POSIX_TYPED_MEM_ALLOCATE_CONTIG, "ALLOCATE_CONTIG"},
        {POSIX_TYPED_MEM_MAP_ALLOCATABLE, "MAP_ALLOCATABLE"},
    };
    static const struct { unsigned f; const char *n; } sfl[] = {
        {SHMCTL_TYMEM | SHMCTL_ANON, "TYMEM|ANON"},
        {SHMCTL_TYMEM | SHMCTL_LAZY, "TYMEM|LAZY"},
        {SHMCTL_TYMEM | SHMCTL_ANON | SHMCTL_LAZY, "TYMEM|ANON|LAZY"},
        {SHMCTL_TYMEM | SHMCTL_REVOCABLE, "TYMEM|REVOCABLE"},
    };
    for (unsigned a = 0; a < 3; a++) {
        int tfd = posix_typed_mem_open("/below4G", O_RDWR, tfl[a].t);
        if (tfd < 0) { printf("open(%s): %s\n", tfl[a].n, strerror(errno)); continue; }
        /* control: mapping the typed-memory fd directly must work */
        void *d = mmap(NULL, BLK, PROT_READ | PROT_WRITE, MAP_SHARED, tfd, 0);
        printf("open(/below4G, %s) ok; direct mmap of the typed fd: %s\n", tfl[a].n, d == MAP_FAILED ? strerror(errno) : "OK");
        if (d != MAP_FAILED) munmap(d, BLK);
        for (unsigned b = 0; b < 4; b++) {
            int fd = shm_open(SHM_ANON, O_RDWR | O_CREAT | O_TRUNC, 0600);
            int rc = shm_ctl(fd, (int)sfl[b].f, (uint64_t)tfd, BLK);
            printf("   shm_ctl(%-18s) -> %s\n", sfl[b].n, rc ? strerror(errno) : "OK");
            close(fd);
        }
        close(tfd);
    }
    return 0;
}
