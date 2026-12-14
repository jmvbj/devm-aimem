/*
 * Hybrid-approach pre-check: when a block is reclaimed, is the slot for its (never-used) working-memory block handle returned?
 *
 * This process acts as the driver (the handle creator), lowering its own RLIMIT_SHM_HANDLES_NP to 4;
 * it forks a recipient that stays alive and never maps. Each round: create a revocable block -> make a handle for the recipient -> reclaim the block.
 * If the reclaim method does not return the slot, shm_create_handle returns EAGAIN from round 5 on.
 *   A: shm_revoke(fd, pid) then close(fd)     (the actual order of the driver's arena_trim + block_release)
 *   B: shm_revoke only, do not close fd
 *   C: close(fd) only, no revoke                 (control)
 */
#define _QNX_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#define BLK 4096u   /* handle semantics are independent of block size; use 4 KB so method B holding 1000 objects at once does not exhaust memory */
#define ROUNDS 1000

static int make_block(void) {
    int fd = shm_open(SHM_ANON, O_RDWR | O_CREAT, 0600);
    if (fd < 0) return -1;
    if (shm_ctl(fd, SHMCTL_ANON | SHMCTL_REVOCABLE | SHMCTL_SEAL, 0, BLK) != 0) { close(fd); return -1; }
    return fd;
}

/* returns the number of successful rounds; mode: 'A' 'B' 'C' */
static int run(char mode, pid_t peer, int *first_err) {
    int kept[ROUNDS];
    int nkept = 0, ok = 0;
    *first_err = 0;
    for (int i = 0; i < ROUNDS; i++) {
        int fd = make_block();
        if (fd < 0) { *first_err = errno; break; }
        shm_handle_t h;
        if (shm_create_handle(fd, peer, O_RDWR, &h, SHM_CREATE_HANDLE_OPT_NOFD) != 0) {
            *first_err = errno;
            close(fd);
            break;
        }
        ok++;
        if (mode == 'A' || mode == 'B') {
            if (shm_revoke(fd, peer) != 0) { *first_err = errno; break; }
        }
        if (mode == 'B') kept[nkept++] = fd;   /* keep the object alive */
        else close(fd);
    }
    for (int i = 0; i < nkept; i++) close(kept[i]);
    return ok;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    pid_t peer = fork();
    if (peer == 0) { for (;;) pause(); }   /* alive, never maps */
    if (peer < 0) { perror("fork"); return 1; }

    struct rlimit rl;
    if (getrlimit(RLIMIT_SHM_HANDLES_NP, &rl) != 0) { perror("getrlimit"); return 1; }
    rl.rlim_cur = 4;
    if (setrlimit(RLIMIT_SHM_HANDLES_NP, &rl) != 0) { perror("setrlimit"); return 1; }
    printf("handle limit lowered to 4; recipient pid=%d alive and never mapping, %d rounds per method\n", (int)peer, ROUNDS);

    int fail = 0;
    const char *desc[3] = {"A revoke then close", "B revoke only, no close", "C close only, no revoke (control)"};
    const char modes[3] = {'A', 'B', 'C'};
    int res[3];
    for (int m = 0; m < 3; m++) {
        int e = 0;
        res[m] = run(modes[m], peer, &e);
        printf("%s: %d/%d rounds succeeded%s%s\n", desc[m], res[m], ROUNDS, e ? ", stopped because " : "", e ? strerror(e) : "");
    }
    /* the hybrid approach only requires A to return the slot (A is exactly the order the driver uses when reclaiming a block) */
    if (res[0] != ROUNDS) fail++;
    kill(peer, SIGKILL);
    waitpid(peer, NULL, 0);
    printf("RESULT %s (the verdict looks at A only; B and C are for the record)\n", fail ? "FAIL" : "PASS");
    return fail ? 1 : 0;
}
