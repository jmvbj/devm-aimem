/*
 * X4 gate probe: after the process that CREATED a revocable shm object dies, can another process
 * (a restarted driver) that obtained the object through a keeper still revoke a client's mapping?
 *
 *   K (this process, the keeper)  holds an fd to the object
 *   A (driver #1, creator)        creates the object, hands one handle to K and one to C, then dies
 *   C (client)                    maps the object read/write
 *   B (driver #2, restarted)      gets the object from K and calls shm_revoke(fd, C)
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

static sigjmp_buf jb;
static volatile sig_atomic_t guard;
static void on_fault(int s) { if (guard) siglongjmp(jb, s); _exit(100 + s); }
static int readable(volatile uint8_t *p) {
    int s = sigsetjmp(jb, 1);
    if (s) { guard = 0; return 0; }
    guard = 1;
    volatile uint8_t v = *p;
    (void)v;
    guard = 0;
    return 1;
}

static void wr(int fd, const void *p, size_t n) { if (write(fd, p, n) != (ssize_t)n) _exit(90); }
static void rd(int fd, void *p, size_t n) { if (read(fd, p, n) != (ssize_t)n) _exit(91); }

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    pid_t K = getpid();
    int toC[2], fromC[2], toA[2], fromA[2], toB[2], fromB[2];
    if (pipe(toC) || pipe(fromC) || pipe(toA) || pipe(fromA) || pipe(toB) || pipe(fromB)) return 1;

    /* ---- C: client */
    pid_t C = fork();
    if (C == 0) {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = on_fault;
        sigaction(SIGSEGV, &sa, NULL);
        shm_handle_t h;
        pid_t a;
        rd(toC[0], &h, sizeof(h));
        rd(toC[0], &a, sizeof(a));
        uint8_t *p = mmap_handle_pid(NULL, BLK, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_HANDLE, h, a, 0);
        int ok = (p != MAP_FAILED && p[0] == 0x77);
        printf("[C] mapped block from driver#1: %s\n", ok ? "OK" : "FAILED");
        wr(fromC[1], &ok, sizeof(ok));
        int step;
        rd(toC[0], &step, sizeof(step));            /* driver#1 is dead now */
        if (ok) { p[1] = 0x11; printf("[C] after driver#1 died: mapping %s\n", readable(p) && p[1] == 0x11 ? "still read/write" : "GONE"); }
        wr(fromC[1], &ok, sizeof(ok));
        rd(toC[0], &step, sizeof(step));            /* driver#2 tried to revoke */
        int r = ok ? readable(p) : 0;
        printf("[C] after driver#2 revoke: mapping %s\n", r ? "STILL readable (revoke had no effect)" : "revoked (fault)");
        wr(fromC[1], &r, sizeof(r));
        rd(toC[0], &step, sizeof(step));            /* keeper tried to revoke */
        r = ok ? readable(p) : 0;
        printf("[C] after keeper revoke: mapping %s\n", r ? "STILL readable" : "revoked (fault)");
        wr(fromC[1], &r, sizeof(r));
        _exit(0);
    }

    /* ---- A: driver #1, creates the object and dies */
    pid_t A = fork();
    if (A == 0) {
        pid_t c;
        rd(toA[0], &c, sizeof(c));
        int fd = shm_open(SHM_ANON, O_RDWR | O_CREAT | O_TRUNC, 0600);
        if (fd < 0 || shm_ctl(fd, SHMCTL_ANON | SHMCTL_REVOCABLE | SHMCTL_SEAL, 0, BLK)) _exit(2);
        uint8_t *p = mmap(NULL, BLK, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        p[0] = 0x77;
        shm_handle_t hk, hc;
        int r1 = shm_create_handle(fd, K, O_RDWR, &hk, 0);                           /* keeper: may open an fd */
        int r2 = shm_create_handle(fd, c, O_RDWR, &hc, SHM_CREATE_HANDLE_OPT_NOFD);  /* client: map only */
        printf("[A] driver#1 created object; handle for keeper rc=%d, for client rc=%d\n", r1, r2);
        wr(fromA[1], &hk, sizeof(hk));
        wr(fromA[1], &hc, sizeof(hc));
        int step;
        rd(toA[0], &step, sizeof(step));
        _exit(0);  /* "crash" */
    }

    /* ---- K: keeper */
    wr(toA[1], &C, sizeof(C));
    shm_handle_t hk, hc;
    rd(fromA[0], &hk, sizeof(hk));
    rd(fromA[0], &hc, sizeof(hc));
    int fdk = shm_open_handle(hk, O_RDWR);
    printf("[K] keeper shm_open_handle -> %s\n", fdk >= 0 ? "fd OK" : strerror(errno));
    wr(toC[1], &hc, sizeof(hc));
    wr(toC[1], &A, sizeof(A));
    int ok;
    rd(fromC[0], &ok, sizeof(ok));
    int step = 1;
    wr(toA[1], &step, sizeof(step));
    waitpid(A, NULL, 0);
    printf("[K] driver#1 (creator) has exited\n");
    wr(toC[1], &step, sizeof(step));
    rd(fromC[0], &ok, sizeof(ok));

    /* ---- B: driver #2 */
    pid_t B = fork();
    if (B == 0) {
        shm_handle_t hb;
        pid_t c;
        rd(toB[0], &hb, sizeof(hb));
        rd(toB[0], &c, sizeof(c));
        int fdb = shm_open_handle(hb, O_RDWR);
        printf("[B] driver#2 got the object from keeper: %s\n", fdb >= 0 ? "fd OK" : strerror(errno));
        int rv = fdb >= 0 ? shm_revoke(fdb, c) : -1;
        printf("[B] driver#2 shm_revoke(fd, client) -> %s\n", rv == 0 ? "rc=0" : strerror(errno));
        /* can driver#2 still hand the object to a NEW client? */
        shm_handle_t hn;
        int rn = fdb >= 0 ? shm_create_handle(fdb, getpid(), O_RDWR, &hn, SHM_CREATE_HANDLE_OPT_NOFD) : -1;
        void *q = rn == 0 ? mmap_handle_pid(NULL, BLK, PROT_READ, MAP_SHARED | MAP_HANDLE, hn, getpid(), 0) : MAP_FAILED;
        printf("[B] driver#2 issues and maps a new handle: %s\n", q != MAP_FAILED ? "OK" : strerror(errno));
        wr(fromB[1], &rv, sizeof(rv));
        _exit(0);
    }
    shm_handle_t hb;
    int rb = shm_create_handle(fdk, B, O_RDWR, &hb, 0);
    printf("[K] keeper (not creator) shm_create_handle for driver#2 -> %s\n", rb == 0 ? "OK" : strerror(errno));
    wr(toB[1], &hb, sizeof(hb));
    wr(toB[1], &C, sizeof(C));
    int rv;
    rd(fromB[0], &rv, sizeof(rv));
    waitpid(B, NULL, 0);
    wr(toC[1], &step, sizeof(step));
    int still;
    rd(fromC[0], &still, sizeof(still));
    int rk = shm_revoke(fdk, C);
    printf("[K] keeper shm_revoke(fd, client) -> %s\n", rk == 0 ? "rc=0" : strerror(errno));
    wr(toC[1], &step, sizeof(step));
    int still2;
    rd(fromC[0], &still2, sizeof(still2));
    waitpid(C, NULL, 0);
    printf("RESULT: non-creator revoke after creator death: %s\n",
           (rv == 0 && !still) ? "WORKS (driver#2)" : (!still2 ? "works only from keeper" : "DOES NOT WORK"));
    return 0;
}
