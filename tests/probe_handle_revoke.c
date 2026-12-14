/*
 * 混合方案前置验证：工作内存块的句柄（创建后从未被使用）在块被收回时，名额能否归还？
 *
 * 本进程充当驱动（句柄创建者），把自身 RLIMIT_SHM_HANDLES_NP 压到 4；
 * fork 出一个一直活着、从不映射的接收者。每轮：新建一个可吊销块 -> 给接收者建句柄 -> 收回块。
 * 若收回方式不能归还名额，第 5 轮起 shm_create_handle 会报 EAGAIN。
 *   A: shm_revoke(fd, pid) 后 close(fd)     （驱动 arena_trim + block_release 的实际顺序）
 *   B: 只 shm_revoke，不关闭 fd
 *   C: 只 close(fd)，不吊销                  （对照）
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

#define BLK 4096u   /* 句柄语义与块大小无关；用 4 KB 避免 B 方式同时持有 1000 个对象耗尽内存 */
#define ROUNDS 1000

static int make_block(void) {
    int fd = shm_open(SHM_ANON, O_RDWR | O_CREAT, 0600);
    if (fd < 0) return -1;
    if (shm_ctl(fd, SHMCTL_ANON | SHMCTL_REVOCABLE | SHMCTL_SEAL, 0, BLK) != 0) { close(fd); return -1; }
    return fd;
}

/* 返回成功轮数；mode: 'A' 'B' 'C' */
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
        if (mode == 'B') kept[nkept++] = fd;   /* 保持对象存活 */
        else close(fd);
    }
    for (int i = 0; i < nkept; i++) close(kept[i]);
    return ok;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    pid_t peer = fork();
    if (peer == 0) { for (;;) pause(); }   /* 活着，从不映射 */
    if (peer < 0) { perror("fork"); return 1; }

    struct rlimit rl;
    if (getrlimit(RLIMIT_SHM_HANDLES_NP, &rl) != 0) { perror("getrlimit"); return 1; }
    rl.rlim_cur = 4;
    if (setrlimit(RLIMIT_SHM_HANDLES_NP, &rl) != 0) { perror("setrlimit"); return 1; }
    printf("句柄上限压到 4，接收者 pid=%d 存活且从不映射，每种方式 %d 轮\n", (int)peer, ROUNDS);

    int fail = 0;
    const char *desc[3] = {"A 吊销后关闭", "B 只吊销不关闭", "C 只关闭不吊销（对照）"};
    const char modes[3] = {'A', 'B', 'C'};
    int res[3];
    for (int m = 0; m < 3; m++) {
        int e = 0;
        res[m] = run(modes[m], peer, &e);
        printf("%s: 成功 %d/%d 轮%s%s\n", desc[m], res[m], ROUNDS, e ? "，停止原因 " : "", e ? strerror(e) : "");
    }
    /* 混合方案只要求 A 能归还名额（驱动收回块时正是 A 的顺序） */
    if (res[0] != ROUNDS) fail++;
    kill(peer, SIGKILL);
    waitpid(peer, NULL, 0);
    printf("RESULT %s（判定只看 A；B、C 仅供记录）\n", fail ? "FAIL" : "PASS");
    return fail ? 1 : 0;
}
