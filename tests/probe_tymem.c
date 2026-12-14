/*
 * X6 probe: can a typed-memory region back a revocable, sealed shm block that is handed to
 * another process and taken back - exactly like a system-RAM block?
 */
#define _QNX_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define BLK (2u * 1024u * 1024u)

static int try_block(int tfd, const char *label) {
    int fd = shm_open(SHM_ANON, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) { printf("  [%s] shm_open: %s\n", label, strerror(errno)); return -1; }
    static const struct { unsigned f; const char *n; } combos[] = {
        {SHMCTL_TYMEM | SHMCTL_ANON | SHMCTL_REVOCABLE | SHMCTL_SEAL, "TYMEM|ANON|REVOCABLE|SEAL"},
        {SHMCTL_TYMEM | SHMCTL_ANON | SHMCTL_REVOCABLE, "TYMEM|ANON|REVOCABLE"},
        {SHMCTL_TYMEM | SHMCTL_ANON, "TYMEM|ANON"},
    };
    for (unsigned i = 0; i < sizeof(combos) / sizeof(combos[0]); i++) {
        if (shm_ctl(fd, (int)combos[i].f, (uint64_t)tfd, BLK) == 0) {
            printf("  [%s] shm_ctl(%s, tymem_fd, 2 MiB) OK\n", label, combos[i].n);
            return fd;
        }
        printf("  [%s] shm_ctl(%s) -> %s\n", label, combos[i].n, strerror(errno));
        close(fd);
        fd = shm_open(SHM_ANON, O_RDWR | O_CREAT | O_TRUNC, 0600);
    }
    close(fd);
    return -1;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    static const char *names[] = {"/below4G", "/below4G/ram/sysram", "/isa/ram/sysram", "/sysram"};
    for (unsigned n = 0; n < sizeof(names) / sizeof(names[0]); n++) {
        /* ALLOCATE, not ALLOCATE_CONTIG: with CONTIG, shm_ctl(SHMCTL_TYMEM|SHMCTL_ANON) returns EBADF */
        int tfd = posix_typed_mem_open(names[n], O_RDWR, POSIX_TYPED_MEM_ALLOCATE);
        if (tfd < 0) { printf("%-28s open: %s\n", names[n], strerror(errno)); continue; }
        struct posix_typed_mem_info info;
        memset(&info, 0, sizeof(info));
        posix_typed_mem_get_info(tfd, &info);
        printf("%-28s open OK, largest contiguous allocatable = %zu MiB\n", names[n], info.posix_tmi_length >> 20);
        int fd = try_block(tfd, names[n]);
        if (fd < 0) { close(tfd); continue; }

        uint8_t *p = mmap(NULL, BLK, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED) { printf("  mmap: %s\n", strerror(errno)); close(tfd); continue; }
        memset(p, 0x6B, BLK);
        off64_t phys = 0;
        size_t contig = 0;
        if (mem_offset64(p, NOFD, BLK, &phys, &contig) == 0)
            printf("  physical address 0x%llx, contiguous %zu KiB, below 4 GiB: %s\n", (unsigned long long)phys,
                   contig >> 10, (uint64_t)phys + BLK <= 0x100000000ULL ? "yes" : "NO");
        else
            printf("  mem_offset64: %s\n", strerror(errno));

        int p2c[2], c2p[2];
        if (pipe(p2c) || pipe(c2p)) return 1;
        pid_t c = fork();
        if (c == 0) {
            shm_handle_t h;
            if (read(p2c[0], &h, sizeof(h)) != (ssize_t)sizeof(h)) _exit(2);
            uint8_t *q = mmap_handle_pid(NULL, BLK, PROT_READ, MAP_SHARED | MAP_HANDLE, h, getppid(), 0);
            int ok = (q != MAP_FAILED && q[0] == 0x6B && q[BLK - 1] == 0x6B);
            printf("  child: map via handle %s\n", ok ? "OK, data matches" : (q == MAP_FAILED ? strerror(errno) : "DATA MISMATCH"));
            if (write(c2p[1], &ok, sizeof(ok)) != (ssize_t)sizeof(ok)) _exit(3);
            int go;
            if (read(p2c[0], &go, sizeof(go)) != (ssize_t)sizeof(go)) _exit(4);
            volatile uint8_t v = q[0]; /* must fault after revoke */
            (void)v;
            _exit(0);
        }
        shm_handle_t h;
        if (shm_create_handle(fd, c, O_RDONLY, &h, SHM_CREATE_HANDLE_OPT_NOFD) != 0) {
            printf("  shm_create_handle: %s\n", strerror(errno));
            kill(c, SIGKILL);
            waitpid(c, NULL, 0);
            close(tfd);
            continue;
        }
        if (write(p2c[1], &h, sizeof(h)) != (ssize_t)sizeof(h)) return 1;
        int ok = 0;
        if (read(c2p[0], &ok, sizeof(ok)) != (ssize_t)sizeof(ok)) return 1;
        int rr = shm_revoke(fd, c);
        printf("  shm_revoke -> %s\n", rr ? strerror(errno) : "OK");
        int go = 1;
        if (write(p2c[1], &go, sizeof(go)) != (ssize_t)sizeof(go)) return 1;
        int st = 0;
        waitpid(c, &st, 0);
        printf("  child after revoke: %s\n",
               WIFSIGNALED(st) ? (WTERMSIG(st) == SIGSEGV ? "SIGSEGV (revoked)" : "other signal") : "NOT revoked");
        printf("RESULT %s: %s\n", names[n], ok && rr == 0 && WIFSIGNALED(st) ? "PASS" : "FAIL");
        munmap(p, BLK);
        close(fd);
        close(tfd);
    }
    return 0;
}
