/*
 * 方案 E 前置验证：新驱动能否只凭内核事实，判断旧客户端是否仍持有旧驱动的内存。
 *
 *   P（本进程，root）= 重启后的新驱动，负责核对
 *   C（客户端，setuid 1001）= 旧客户端
 *   A（旧驱动）= 创建一个可吊销块，记下 st_dev/st_ino（相当于写日志），给 C 建句柄，然后退出
 *
 *   V1 能否读到 C 的进程启动时间（/proc/<pid>/as, DCMD_PROC_INFO），两次读取一致，且与别的进程不同
 *   V2 能否在 C 的映射表里（DCMD_PROC_MAPINFO）按日志记下的 dev/ino 找到旧块——旧驱动已退出之后
 *   V3 C 解除映射后，同样的查找找不到
 *   V4 C 被 kill -9 后，/proc/<pid> 消失（进程已死、内核已回收）
 */
#define _QNX_SOURCE
#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/procfs.h>
#include <sys/procmgr.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define BLK (2u * 1024u * 1024u)

typedef struct { shm_handle_t h; pid_t creator; uint64_t dev, ino; int64_t paddr; } rec_t;

static void wr(int fd, const void *p, size_t n) { if (write(fd, p, n) != (ssize_t)n) _exit(90); }
static void rd(int fd, void *p, size_t n) { if (read(fd, p, n) != (ssize_t)n) _exit(91); }

static int g_pass, g_fail;
static void verdict(const char *q, int ok, const char *d) {
    printf("%s %s: %s\n", ok ? "PASS" : "FAIL", q, d);
    if (ok) g_pass++; else g_fail++;
}

/* 0 成功；ENOENT 进程不存在 */
static int proc_start_time(pid_t pid, uint64_t *t) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/as", (int)pid);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return errno;
    procfs_info info;
    int rc = devctl(fd, DCMD_PROC_INFO, &info, sizeof(info), NULL);
    close(fd);
    if (rc == EOK) *t = info.start_time;
    return rc;
}

/* 返回匹配 dev/ino 的映射条数；<0 为 -errno */
static int maps_object(pid_t pid, uint64_t dev, uint64_t ino, int *total) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/as", (int)pid);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -errno;
    int n = 0;
    int rc = devctl(fd, DCMD_PROC_MAPINFO, NULL, 0, &n);
    if (rc != EOK) { close(fd); return -rc; }
    procfs_mapinfo *mi = calloc((size_t)n + 16, sizeof(*mi));
    if (!mi) { close(fd); return -ENOMEM; }
    int got = 0;
    rc = devctl(fd, DCMD_PROC_MAPINFO, mi, (int)(((size_t)n + 16) * sizeof(*mi)), &got);
    close(fd);
    if (rc != EOK) { free(mi); return -rc; }
    if (got > n + 16) got = n + 16;
    int hit = 0;
    for (int i = 0; i < got; i++)
        if ((uint64_t)mi[i].dev == dev && (uint64_t)mi[i].ino == ino) {
            hit++;
            printf("    map vaddr=0x%llx size=%llu flags=0x%x off=0x%llx paddr=0x%llx\n", (unsigned long long)mi[i].vaddr,
                   (unsigned long long)mi[i].size, mi[i].flags, (unsigned long long)mi[i].offset, (unsigned long long)mi[i].paddr);
        }
    if (total) *total = got;
    free(mi);
    return hit;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    const int drop = argc > 1 && !strcmp(argv[1], "drop");
    int toC[2], fromC[2], fromA[2];
    if (pipe(toC) || pipe(fromC) || pipe(fromA)) { perror("pipe"); return 1; }

    pid_t c = fork();
    if (c == 0) {                       /* 旧客户端 */
        if (setgid(1001) || setuid(1001)) _exit(80);
        rec_t r;
        rd(toC[0], &r, sizeof(r));
        uint8_t *p = mmap_handle_pid(NULL, BLK, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_HANDLE, r.h, r.creator, 0);
        char ok = p != MAP_FAILED ? 'Y' : 'N';
        if (p != MAP_FAILED) p[0] = 1;
        rec_t r2;
        rd(toC[0], &r2, sizeof(r2));
        uint8_t *q = mmap_handle_pid(NULL, BLK, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_HANDLE, r2.h, r2.creator, 0);
        if (q == MAP_FAILED) ok = 'N'; else q[0] = 2;
        wr(fromC[1], &ok, 1);
        char cmd;
        rd(toC[0], &cmd, 1);            /* 'u' = 解除映射 */
        if (p != MAP_FAILED) munmap(p, BLK);
        wr(fromC[1], "d", 1);
        for (;;) pause();
    }

    pid_t a = fork();
    if (a == 0) {                       /* 旧驱动 */
        int fd = shm_open(SHM_ANON, O_RDWR | O_CREAT, 0600);
        if (fd < 0 || shm_ctl(fd, SHMCTL_ANON | SHMCTL_REVOCABLE | SHMCTL_SEAL, 0, BLK) != 0) _exit(70);
        struct stat st;
        if (fstat(fd, &st) != 0) _exit(71);
        rec_t r = {0, getpid(), (uint64_t)st.st_dev, (uint64_t)st.st_ino, -1};
        { uint8_t *s = mmap(NULL, BLK, PROT_READ, MAP_SHARED, fd, 0); size_t cl; off64_t pa = -1;
          if (s != MAP_FAILED) { (void)*(volatile uint8_t *)s; posix_mem_offset64(s, 4096, &pa, &cl, NULL); munmap(s, BLK); } r.paddr = pa; }
        if (shm_create_handle(fd, c, O_RDWR, &r.h, SHM_CREATE_HANDLE_OPT_NOFD) != 0) _exit(72);
        wr(fromA[1], &r, sizeof(r));
        for (;;) pause();               /* 等父进程 kill -9，模拟驱动崩溃 */
    }

    if (drop) {   /* 与 devm-aimem 的 drop_abilities() 相同（不含 X9 的调度权限） */
        int rc = procmgr_ability(0,
            PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_SPAWN,
            PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_FORK,
            PROCMGR_ADN_ROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_MEM_PHYS,
            PROCMGR_ADN_ROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_IO,
            PROCMGR_ADN_ROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_INTERRUPT,
            PROCMGR_ADN_ROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_PATHSPACE,
            PROCMGR_ADN_ROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_SETUID,
            PROCMGR_ADN_ROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_RLIMIT,
            PROCMGR_ADN_ROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_SCHEDULE,
            PROCMGR_ADN_ROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_PRIORITY,
            PROCMGR_AID_EOL);
        printf("已按驱动方式收缩权限 rc=%d\n", rc);
    }
    rec_t r;
    rd(fromA[0], &r, sizeof(r));        /* 相当于读日志：dev/ino 来自旧驱动 */
    printf("旧块首页物理地址 0x%llx\n", (unsigned long long)r.paddr);
    printf("旧驱动 pid=%d 记录的块 dev=0x%llx ino=0x%llx；客户端 pid=%d uid=1001\n", (int)a,
           (unsigned long long)r.dev, (unsigned long long)r.ino, (int)c);
    wr(toC[1], &r, sizeof(r));
    /* 对照对象：新驱动创建的块，客户端也映射它 */
    int nfd = shm_open(SHM_ANON, O_RDWR | O_CREAT, 0600);
    struct stat nst;
    if (nfd < 0 || shm_ctl(nfd, SHMCTL_ANON | SHMCTL_REVOCABLE | SHMCTL_SEAL, 0, BLK) != 0 || fstat(nfd, &nst) != 0) return 1;
    rec_t r2 = {0, getpid(), (uint64_t)nst.st_dev, (uint64_t)nst.st_ino, -1};
    if (shm_create_handle(nfd, c, O_RDWR, &r2.h, SHM_CREATE_HANDLE_OPT_NOFD) != 0) return 1;
    wr(toC[1], &r2, sizeof(r2));
    off64_t pa_old = -1, pa_new = -1;
    printf("对照块（新驱动创建）dev=0x%llx ino=0x%llx；与旧块 ino %s\n", (unsigned long long)r2.dev,
           (unsigned long long)r2.ino, r2.ino == r.ino ? "相同（ino 不能区分对象）" : "不同");
    { uint8_t *s = mmap(NULL, BLK, PROT_READ, MAP_SHARED, nfd, 0); size_t cl; if (s != MAP_FAILED) { posix_mem_offset64(s, 4096, &pa_new, &cl, NULL); munmap(s, BLK); } }
    (void)pa_old;
    printf("对照块首页物理地址 0x%llx\n", (unsigned long long)pa_new);
    char ok = 0;
    rd(fromC[0], &ok, 1);
    kill(a, SIGKILL);                   /* 旧驱动死掉 */
    waitpid(a, NULL, 0);
    printf("客户端映射%s，旧驱动已 kill -9\n", ok == 'Y' ? "成功" : "失败");

    char d[200];
    uint64_t t1 = 0, t2 = 0, tself = 0;
    int e1 = proc_start_time(c, &t1), e2 = proc_start_time(c, &t2), e3 = proc_start_time(getpid(), &tself);
    snprintf(d, sizeof(d), "客户端启动时间 %llu / %llu（rc=%d,%d），本进程 %llu", (unsigned long long)t1,
             (unsigned long long)t2, e1, e2, (unsigned long long)tself);
    verdict("V1 读取进程启动时间", !e1 && !e2 && !e3 && t1 && t1 == t2 && t1 != tself, d);

    int total = 0;
    int hit = maps_object(c, r.dev, r.ino, &total);
    snprintf(d, sizeof(d), "旧驱动退出后，客户端 %d 条映射中匹配旧块 %d 条", total, hit);
    verdict("V2 按 dev/ino 找到旧块的映射", ok == 'Y' && hit >= 1 && r.ino != 0, d);
    int self_hit = maps_object(getpid(), r.dev, r.ino, NULL);
    snprintf(d, sizeof(d), "本进程（未映射该块）匹配 %d 条", self_hit);
    verdict("V2b 未映射的进程不会误判", self_hit == 0, d);
    snprintf(d, sizeof(d), "旧块 ino %s 对照块 ino", r.ino == r2.ino ? "等于" : "不等于");
    verdict("V2c ino 能区分不同对象", r.ino != r2.ino, d);

    wr(toC[1], "u", 1);
    rd(fromC[0], &ok, 1);
    hit = maps_object(c, r.dev, r.ino, &total);
    snprintf(d, sizeof(d), "解除映射后，客户端 %d 条映射中匹配旧块 %d 条", total, hit);
    verdict("V3 解除映射后找不到", hit == 0, d);

    int kr = kill(c, SIGKILL);
    int ke = kr ? errno : 0;
    if (kr) printf("kill(客户端) 失败: %s\n", strerror(ke));
    waitpid(c, NULL, 0);
    snprintf(d, sizeof(d), "kill -9 uid 1001 的客户端：%s", kr ? strerror(ke) : "成功");
    verdict("V5 能结束其他用户的进程", kr == 0, d);
    uint64_t t3 = 0;
    int e4 = proc_start_time(c, &t3);
    snprintf(d, sizeof(d), "kill -9 后读取 /proc/%d/as：%s", (int)c, e4 ? strerror(e4) : "仍存在");
    verdict("V4 进程死后 /proc 条目消失", e4 == ENOENT, d);

    printf("RESULT pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
