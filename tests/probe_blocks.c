/*
 * D5 feasibility probe: block-based arena.
 *  - server creates N independent SHM objects (blocks), hands each client a NOFD handle
 *  - client reserves one contiguous virtual range, maps every block into it with MAP_FIXED|MAP_HANDLE
 *  - server revokes only the tail blocks; head blocks must stay intact and accessible
 */
#define _QNX_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define NBLK 4
#define BLK (2u * 1024u * 1024u)

static sigjmp_buf g_jb;
static volatile sig_atomic_t g_in_probe = 0;

static void on_fault(int sig) {
    if (g_in_probe) siglongjmp(g_jb, sig);
    _exit(120 + sig);
}

/* returns 0 if readable, else the signal number */
static int try_read(volatile uint8_t *p) {
    int sig = sigsetjmp(g_jb, 1);
    if (sig != 0) { g_in_probe = 0; return sig; }
    g_in_probe = 1;
    volatile uint8_t v = *p;
    (void)v;
    g_in_probe = 0;
    return 0;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    int fds[NBLK];
    for (int i = 0; i < NBLK; i++) {
        fds[i] = shm_open(SHM_ANON, O_RDWR | O_CREAT | O_TRUNC, 0600);
        if (fds[i] < 0 || shm_ctl(fds[i], SHMCTL_ANON | SHMCTL_REVOCABLE | SHMCTL_SEAL, 0, BLK) != 0) {
            perror("block create");
            return 1;
        }
    }
    int p2c[2], c2p[2];
    if (pipe(p2c) != 0 || pipe(c2p) != 0) return 1;
    pid_t child = fork();
    if (child == 0) {
        close(p2c[1]); close(c2p[0]);
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = on_fault;
        sigaction(SIGSEGV, &sa, NULL);
        sigaction(SIGBUS, &sa, NULL);
        shm_handle_t h[NBLK];
        if (read(p2c[0], h, sizeof(h)) != (ssize_t)sizeof(h)) _exit(2);
        pid_t srv = getppid();

        uint8_t *base = mmap(NULL, (size_t)NBLK * BLK, PROT_NONE, MAP_ANON | MAP_PRIVATE, -1, 0);
        printf("[client] reserved %p (PROT_NONE, %u MB)\n", (void *)base, (NBLK * BLK) >> 20);
        int mapped = 0;
        for (int i = 0; i < NBLK; i++) {
            errno = 0;
            void *r = mmap_handle_pid(base + (size_t)i * BLK, BLK, PROT_READ | PROT_WRITE,
                                      MAP_SHARED | MAP_HANDLE | MAP_FIXED, h[i], srv, 0);
            printf("[client] block %d MAP_FIXED|MAP_HANDLE -> %p (want %p) errno=%d(%s)\n", i, r,
                   (void *)(base + (size_t)i * BLK), r == MAP_FAILED ? errno : 0,
                   r == MAP_FAILED ? strerror(errno) : "-");
            if (r == (void *)(base + (size_t)i * BLK)) mapped++;
        }
        int contiguous = (mapped == NBLK);
        if (contiguous) {
            /* write a pattern across the whole contiguous range, crossing block boundaries */
            for (size_t o = 0; o < (size_t)NBLK * BLK; o += 4096) base[o] = (uint8_t)(o / BLK + 1);
            /* a memcpy that straddles the boundary between block 0 and block 1 */
            char msg[64] = "straddle-block-boundary";
            memcpy(base + BLK - 8, msg, sizeof(msg));
            printf("[client] contiguous write across %d blocks OK, straddle test written\n", NBLK);
        }
        int ok = contiguous ? 1 : 0;
        (void)!write(c2p[1], &ok, sizeof(ok));
        int go = 0;
        (void)!read(p2c[0], &go, sizeof(go)); /* parent revoked tail blocks */
        for (int i = 0; i < NBLK; i++) {
            int s = try_read(base + (size_t)i * BLK);
            printf("[client] after tail revoke: block %d read -> %s\n", i, s ? (s == SIGSEGV ? "SIGSEGV" : "SIGBUS") : "OK");
        }
        /* straddle string overwrote base[BLK-8 .. BLK+55], so check page 1 of block 1 and the string itself */
        printf("[client] diag base[0]=%u base[BLK]=0x%02x base[BLK+4096]=%u\n", base[0], base[BLK], base[BLK + 4096]);
        int head_ok = (base[0] == 1) && (base[BLK + 4096] == 2) &&
                      (memcmp(base + BLK - 8, "straddle-block-boundary", 23) == 0);
        printf("[client] head data intact: %s\n", head_ok ? "YES" : "NO");
        int res = head_ok ? 1 : 0;
        (void)!write(c2p[1], &res, sizeof(res));
        _exit(0);
    }
    close(p2c[0]); close(c2p[1]);
    shm_handle_t h[NBLK];
    for (int i = 0; i < NBLK; i++) {
        if (shm_create_handle(fds[i], child, O_RDWR, &h[i], SHM_CREATE_HANDLE_OPT_NOFD) != 0) {
            perror("shm_create_handle");
            kill(child, SIGKILL);
            return 1;
        }
    }
    (void)!write(p2c[1], h, sizeof(h));
    int ok = 0;
    (void)!read(c2p[0], &ok, sizeof(ok));
    printf("[server] client contiguous map ok=%d\n", ok);
    if (ok) {
        /* revoke only the tail two blocks */
        for (int i = NBLK - 2; i < NBLK; i++) {
            int rc = shm_revoke(fds[i], child);
            printf("[server] shm_revoke(block %d) rc=%d errno=%d\n", i, rc, rc ? errno : 0);
        }
        int go = 1;
        (void)!write(p2c[1], &go, sizeof(go));
        int res = 0;
        (void)!read(c2p[0], &res, sizeof(res));
        printf("[server] head intact reported by client: %d\n", res);
    }
    int st = 0;
    waitpid(child, &st, 0);
    printf("[server] child exit status=%d signaled=%d\n", WEXITSTATUS(st), WIFSIGNALED(st));
    return 0;
}
