/*
 * 坑点 3 官方替代方案验证探针：增强 mmap 协议（_IO_MMAP_REPLY_FLAGS_SERVER_SHMEM_OBJECT）
 *
 * 官方文档（Writing a Resource Manager -> Handling mmap() messages）说明：资源管理器可以在
 * _IO_MMAP 的扩展回复里直接给出自己的共享内存对象 fd 和偏移，这条路不使用 shm_create_handle()。
 * 文档没有说明的几点，由本探针实测：
 *   Q1 这条路是否完全不占 RLIMIT_SHM_HANDLES_NP 名额（服务端把自身上限压到 4，客户端映射 200 次）
 *   Q2 创建者能否用 shm_revoke(fd, pid) 吊销这类映射；能否只吊销一个客户端而不影响另一个
 *   Q3 映射是否带 MAP_NOINHERIT（fork 出的子进程里不存在）
 *   Q4 MAP_FIXED 拼接是否可用（两个不连续的块拼成连续虚拟地址）
 *   Q5 服务端能否按偏移/长度/身份拒绝映射（策略由驱动自己执行）
 *   Q6 服务端退出后，客户端已有映射的状态
 *   Q7 服务端回复 _IO_MMAP 后立即吊销（最坏时序），映射能否逃过吊销
 *
 * 用法：
 *   probe_mmap_ext server            启动资源管理器 /dev/aimem_mmx（前台运行）
 *   probe_mmap_ext client all [轮数]  依次执行 Q1..Q7（Q7 竞态轮数默认 2000）
 *   probe_mmap_ext client hold <秒>  映射后保持，期间可杀掉服务端，结束时报告映射是否仍可读（Q6）
 */
#define _QNX_SOURCE
#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/dispatch.h>
#include <sys/iofunc.h>
#include <sys/iomsg.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/resource.h>
#include <sys/wait.h>

#define MMX_PATH  "/dev/aimem_mmx"
#define BLK       (2u * 1024u * 1024u)
#define NBLK      4u
#define POOL      (BLK * NBLK)
#define MAX_DENY  16
#define DCMD_MMX_REVOKE __DIOT(_DCMD_MISC, 0x51, int32_t)
#define RACE_OFF  (3u * BLK + BLK / 2)   /* Q7 专用偏移：服务端回复后立即吊销 */
#define RACE_LEN  (BLK / 2)

/* ------------------------------------------------------------------ 服务端 */
static int      g_shm = -1;
static pid_t    g_deny[MAX_DENY];
static unsigned g_ndeny;
static unsigned g_nmap;
static resmgr_connect_funcs_t g_cf;
static resmgr_io_funcs_t      g_iof;
static iofunc_attr_t          g_attr;

static int denied(pid_t pid) {
    for (unsigned i = 0; i < g_ndeny; i++) if (g_deny[i] == pid) return 1;
    return 0;
}

static int io_mmap_ext(resmgr_context_t *ctp, io_mmap_t *msg, void *vocb) {
    iofunc_ocb_t *ocb = vocb;
    io_mmap_ext_t *m = (io_mmap_ext_t *)msg;
    /* 实测：_IO_MMAP 由 procnto 代发，ctp->info.pid 恒为 1；真实客户端身份在消息体 msg->i.info 中 */
    const pid_t pid = (pid_t)msg->i.info.pid;
    const uint64_t off = msg->i.offset, len = msg->i.requested_len;
    const uint32_t want = (msg->i.prot & ~PROT_MASK) ? msg->i.required_prot : msg->i.prot;

    /* procnto 太旧时回复缓冲区只有基础结构大小，扩展协议不可用 */
    if (ctp->info.dstmsglen < (_Ssize64t)sizeof(struct _io_mmap_reply_ext)) {
        fprintf(stderr, "[mmx] pid=%d dstmsglen=%zu < ext=%zu, 拒绝\n", pid,
                (size_t)ctp->info.dstmsglen, sizeof(struct _io_mmap_reply_ext));
        return ENOSYS;
    }
    if (denied(pid)) { printf("[mmx] pid=%d 已被吊销，拒绝映射 EACCES\n", pid); return EACCES; }
    if (len == 0 || off >= POOL || len > POOL - off) {
        printf("[mmx] pid=%d off=%llu len=%llu 越界，拒绝 ENXIO\n", pid,
               (unsigned long long)off, (unsigned long long)len);
        return ENXIO;
    }
    uint32_t allowed = PROT_READ;
    if (ocb->ioflag & _IO_FLAG_WR) allowed |= PROT_WRITE;
    if ((want & PROT_MASK & ~allowed) != 0) return EACCES;

    memset(&m->o, 0, sizeof(m->o));
    m->o.base.allowed_prot = allowed;
    m->o.base.offset = off;                 /* 对象内偏移：本探针与客户端请求一致 */
    m->o.base.fd = g_shm;                   /* 服务端自己的共享内存对象 fd */
    m->o.base.coid = -1;                    /* 不走页 I/O */
    m->o.extended.flags = _IO_MMAP_REPLY_FLAGS_USE_EXTENDED | _IO_MMAP_REPLY_FLAGS_SERVER_SHMEM_OBJECT;
    if (off == RACE_OFF) {
        /* Q7 最坏时序：回复 procnto 后立刻吊销，此时客户端的映射可能还没建好 */
        if (MsgReply(ctp->rcvid, EOK, &m->o, sizeof(m->o)) == -1) return errno;
        if (shm_revoke(g_shm, pid) != 0) printf("[mmx] race revoke errno=%d\n", errno);
        return _RESMGR_NOREPLY;
    }
    g_nmap++;
    if (g_nmap <= 3 || g_nmap % 50 == 0)
        printf("[mmx] 第 %u 次映射 发送者=%d 客户端pid=%d off=%llu len=%llu prot=0x%x\n", g_nmap, ctp->info.pid, pid,
               (unsigned long long)off, (unsigned long long)len, allowed);
    return _RESMGR_PTR(ctp, &m->o, sizeof(m->o));
}

static int io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, void *ocb) {
    int st = iofunc_devctl_default(ctp, msg, ocb);
    if (st != _RESMGR_DEFAULT) return st;
    if (msg->i.dcmd != DCMD_MMX_REVOKE) return ENOSYS;
    if (msg->i.nbytes < sizeof(int32_t)) return EINVAL;
    const pid_t target = (pid_t)*(int32_t *)_DEVCTL_DATA(msg->i);
    if (g_ndeny < MAX_DENY) g_deny[g_ndeny++] = target;
    int rc = shm_revoke(g_shm, target);
    printf("[mmx] shm_revoke(pid=%d) -> %d (%s)\n", target, rc, rc == 0 ? "EOK" : strerror(errno));
    if (rc != 0) return errno;
    memset(&msg->o, 0, sizeof(msg->o));
    return _RESMGR_PTR(ctp, &msg->o, sizeof(msg->o));
}

/* 对照组：服务端自身上限压到 4 后，shm_create_handle 第 5 次应 EAGAIN，证明上限确实生效 */
static void quota_control(void) {
    shm_handle_t h[5];
    int ok = 0, err = 0;
    for (int i = 0; i < 5; i++) {
        if (shm_create_handle(g_shm, getpid(), O_RDWR, &h[i], 0) == 0) ok++;
        else { err = errno; break; }
    }
    printf("[mmx] 对照组：上限 4 时 shm_create_handle 成功 %d 次，第 %d 次失败 errno=%d (%s)\n",
           ok, ok + 1, err, err ? strerror(err) : "无");
    for (int i = 0; i < ok; i++)
        if (shm_delete_handle(h[i]) != 0) perror("[mmx] shm_delete_handle");
}

static int run_server(void) {
    g_shm = shm_open(SHM_ANON, O_RDWR | O_CREAT, 0600);
    if (g_shm < 0) { perror("shm_open"); return 1; }
    if (shm_ctl(g_shm, SHMCTL_ANON | SHMCTL_REVOCABLE | SHMCTL_SEAL, 0, POOL) != 0) {
        perror("shm_ctl"); close(g_shm); return 1;
    }
    uint8_t *p = mmap(NULL, POOL, PROT_READ | PROT_WRITE, MAP_SHARED, g_shm, 0);
    if (p == MAP_FAILED) { perror("mmap(self)"); close(g_shm); return 1; }
    for (unsigned i = 0; i < NBLK; i++) memset(p + (size_t)i * BLK, 0xA0 + (int)i, BLK);

    struct rlimit rl;
    if (getrlimit(RLIMIT_SHM_HANDLES_NP, &rl) != 0) { perror("getrlimit"); return 1; }
    printf("[mmx] 原始 RLIMIT_SHM_HANDLES_NP cur=%llu max=%llu\n",
           (unsigned long long)rl.rlim_cur, (unsigned long long)rl.rlim_max);
    rl.rlim_cur = 4;
    if (setrlimit(RLIMIT_SHM_HANDLES_NP, &rl) != 0) { perror("setrlimit"); return 1; }
    quota_control();

    dispatch_t *dpp = dispatch_create();
    if (!dpp) { perror("dispatch_create"); return 1; }
    resmgr_attr_t ra;
    memset(&ra, 0, sizeof(ra));
    ra.nparts_max = 1;
    ra.msg_max_size = 2048;
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &g_cf, _RESMGR_IO_NFUNCS, &g_iof);
    g_iof.mmap = io_mmap_ext;
    g_iof.devctl = io_devctl;
    iofunc_attr_init(&g_attr, S_IFCHR | 0666, NULL, NULL);
    g_attr.nbytes = POOL;
    if (resmgr_attach(dpp, &ra, MMX_PATH, _FTYPE_ANY, 0, &g_cf, &g_iof, &g_attr) == -1) {
        perror("resmgr_attach"); return 1;
    }
    printf("[mmx] 就绪 %s pool=%u MB, 对象 fd=%d\n", MMX_PATH, POOL >> 20, g_shm);
    fflush(stdout);
    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    if (!ctp) { perror("dispatch_context_alloc"); return 1; }
    for (;;) {
        if ((ctp = dispatch_block(ctp)) == NULL) { perror("dispatch_block"); break; }
        dispatch_handler(ctp);
        fflush(stdout);
    }
    return 1;
}

/* ------------------------------------------------------------------ 客户端 */
static sigjmp_buf jb;
static volatile sig_atomic_t guard;
static void on_fault(int s) { if (guard) siglongjmp(jb, s); _exit(100 + s); }

/* 返回读到的字节；映射不可访问时返回 -信号号 */
static int peek(volatile uint8_t *p) {
    int s = sigsetjmp(jb, 1);
    if (s) { guard = 0; return -s; }
    guard = 1;
    int v = *p;
    guard = 0;
    return v;
}

static int g_pass, g_fail;
static void verdict(const char *q, int ok, const char *detail) {
    printf("%s %s: %s\n", ok ? "PASS" : "FAIL", q, detail);
    if (ok) g_pass++; else g_fail++;
}

static uint8_t *map_at(int fd, void *addr, size_t len, off_t off, int extra) {
    return mmap(addr, len, PROT_READ | PROT_WRITE, MAP_SHARED | extra, fd, off);
}

static int revoke_pid(int fd, pid_t pid) {
    int32_t v = pid;
    return devctl(fd, DCMD_MMX_REVOKE, &v, sizeof(v), NULL);
}

static double now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3;
}

static void q1_quota(void) {
    enum { N = 200 };
    static uint8_t *m[N];
    char d[256];
    int fd = open(MMX_PATH, O_RDWR);
    if (fd < 0) { verdict("Q1", 0, "open 失败"); return; }
    int ok = 0, err = 0;
    double t0 = now_us(), worst = 0;
    for (int i = 0; i < N; i++) {
        double a = now_us();
        m[i] = map_at(fd, NULL, BLK, (off_t)(i % NBLK) * BLK, 0);
        double dt = now_us() - a;
        if (dt > worst) worst = dt;
        if (m[i] == MAP_FAILED) { err = errno; break; }
        ok++;
    }
    double avg = ok ? (now_us() - t0) / ok : 0;
    close(fd);  /* 关闭 fd 后映射应仍有效 */
    int intact = 1;
    for (int i = 0; i < ok; i++) if (peek(m[i]) != 0xA0 + (i % (int)NBLK)) { intact = 0; break; }
    snprintf(d, sizeof(d), "服务端上限=4，客户端映射成功 %d/%d 次（errno=%d），关 fd 后内容%s；平均 %.1f us，最慢 %.1f us",
             ok, N, err, intact ? "全部正确" : "有误", avg, worst);
    verdict("Q1 不占句柄名额", ok == N && intact, d);
    for (int i = 0; i < ok; i++) munmap(m[i], BLK);
}

static void q2_revoke(void) {
    char d[256];
    int pfd[2], rfd[2];
    if (pipe(pfd) != 0 || pipe(rfd) != 0) { verdict("Q2", 0, "pipe 失败"); return; }
    pid_t child = fork();
    if (child == 0) {                     /* 另一个独立客户端：自己 open、自己映射 */
        int fd = open(MMX_PATH, O_RDWR);
        uint8_t *p = fd >= 0 ? map_at(fd, NULL, BLK, BLK, 0) : MAP_FAILED;
        char c = (p != MAP_FAILED && peek(p) == 0xA1) ? 'Y' : 'N';
        if (write(pfd[1], &c, 1) != 1) _exit(90);
        if (read(rfd[0], &c, 1) != 1) _exit(91);  /* 等父进程吊销完 */
        int v = (p != MAP_FAILED) ? peek(p) : -1;
        c = v < 0 ? 'R' : 'A';                    /* R=已被吊销 A=仍可访问 */
        if (write(pfd[1], &c, 1) != 1) _exit(92);
        _exit(0);
    }
    int fd = open(MMX_PATH, O_RDWR);
    uint8_t *p = map_at(fd, NULL, BLK, 0, 0);
    char c1 = 0, c2 = 0;
    if (read(pfd[0], &c1, 1) != 1) c1 = '?';
    if (p == MAP_FAILED || c1 != 'Y') { verdict("Q2", 0, "映射失败"); return; }
    p[4096] = 0x5A;   /* 不改动块首字节，避免影响其他用例的内容校验 */
    /* 只吊销子进程 */
    int rc = revoke_pid(fd, child);
    if (write(rfd[1], "g", 1) != 1) c2 = '?';
    if (read(pfd[0], &c2, 1) != 1) c2 = '?';
    int self_ok = peek(p + 4096) == 0x5A;
    waitpid(child, NULL, 0);
    snprintf(d, sizeof(d), "devctl 吊销子进程 rc=%d；子进程映射%s；父进程映射%s",
             rc, c2 == 'R' ? "已失效" : "仍可访问", self_ok ? "不受影响" : "被误伤");
    verdict("Q2a 按进程吊销", rc == 0 && c2 == 'R' && self_ok, d);

    /* 再吊销自己：映射应失效，重新映射应被服务端策略拒绝 */
    rc = revoke_pid(fd, getpid());
    int v = peek(p);
    errno = 0;
    uint8_t *again = map_at(fd, NULL, BLK, 0, 0);
    int e = errno;
    snprintf(d, sizeof(d), "吊销自身 rc=%d；访问旧映射结果=%d（负数为信号）；再次映射%s errno=%d",
             rc, v, again == MAP_FAILED ? "被拒绝" : "成功", e);
    verdict("Q2b 吊销后旧映射失效且不能重映射", rc == 0 && v < 0 && again == MAP_FAILED, d);
    if (again != MAP_FAILED) munmap(again, BLK);
    munmap(p, BLK);
    close(fd);
}

static void q3_noinherit(void) {
    char d[200];
    int fd = open(MMX_PATH, O_RDWR);
    uint8_t *p = fd >= 0 ? map_at(fd, NULL, BLK, 2 * BLK, 0) : MAP_FAILED;
    if (p == MAP_FAILED) { verdict("Q3", 0, "映射失败"); return; }
    pid_t c = fork();
    if (c == 0) { int v = peek(p); _exit(v < 0 ? 0 : 1); }   /* 0=子进程里不存在 */
    int st = 0;
    waitpid(c, &st, 0);
    int absent = WIFEXITED(st) && WEXITSTATUS(st) == 0;
    snprintf(d, sizeof(d), "fork 子进程访问父进程映射：%s", absent ? "不可访问（不继承）" : "可访问（被继承）");
    verdict("Q3 不随 fork 继承", absent, d);
    munmap(p, BLK);
    close(fd);
}

static void q4_stitch(void) {
    char d[200];
    int fd = open(MMX_PATH, O_RDWR);
    uint8_t *base = mmap(NULL, 2 * BLK, PROT_NONE, MAP_PRIVATE | MAP_ANON, NOFD, 0);
    if (fd < 0 || base == MAP_FAILED) { verdict("Q4", 0, "准备失败"); return; }
    uint8_t *a = map_at(fd, base, BLK, 3 * BLK, MAP_FIXED);
    uint8_t *b = map_at(fd, base + BLK, BLK, 0, MAP_FIXED);
    int v0 = (a == base) ? peek(base) : -1;
    int v1 = (b == base + BLK) ? peek(base + BLK) : -1;
    snprintf(d, sizeof(d), "块3+块0 拼接：前半=0x%x 后半=0x%x（期望 0xa3/0xa0）", v0, v1);
    verdict("Q4 MAP_FIXED 拼接", v0 == 0xA3 && v1 == 0xA0, d);
    munmap(base, 2 * BLK);
    close(fd);
}

static void q5_policy(void) {
    char d[200];
    int fd = open(MMX_PATH, O_RDWR);
    errno = 0;
    uint8_t *p = map_at(fd, NULL, BLK, POOL, 0);
    int e1 = errno;
    int rofd = open(MMX_PATH, O_RDONLY);
    errno = 0;
    uint8_t *q = map_at(rofd, NULL, BLK, 0, 0);
    int e2 = errno;
    snprintf(d, sizeof(d), "越界偏移映射%s errno=%d；只读 fd 请求写映射%s errno=%d",
             p == MAP_FAILED ? "被拒" : "成功", e1, q == MAP_FAILED ? "被拒" : "成功", e2);
    verdict("Q5 服务端策略生效", p == MAP_FAILED && q == MAP_FAILED, d);
    if (p != MAP_FAILED) munmap(p, BLK);
    if (q != MAP_FAILED) munmap(q, BLK);
    close(fd);
    close(rofd);
}

/* Q7：服务端在回复 _IO_MMAP 之后立即 shm_revoke。若映射在吊销之后才建立，它会逃过吊销。 */
static void q7_race(int rounds) {
    char d[200];
    int fd = open(MMX_PATH, O_RDWR);
    if (fd < 0) { verdict("Q7", 0, "open 失败"); return; }
    int mapped = 0, survived = 0, failed = 0;
    for (int i = 0; i < rounds; i++) {
        uint8_t *p = map_at(fd, NULL, RACE_LEN, RACE_OFF, 0);
        if (p == MAP_FAILED) { failed++; continue; }
        mapped++;
        if (peek(p) >= 0) survived++;
        munmap(p, RACE_LEN);
    }
    close(fd);
    snprintf(d, sizeof(d), "%d 轮：mmap 成功 %d 次，其中吊销后仍可访问 %d 次；mmap 直接失败 %d 次",
             rounds, mapped, survived, failed);
    verdict("Q7 回复后立即吊销，映射不能逃过", survived == 0, d);
}
static int run_hold(int secs) {
    int fd = open(MMX_PATH, O_RDWR);
    uint8_t *p = fd >= 0 ? map_at(fd, NULL, BLK, 0, 0) : MAP_FAILED;
    if (p == MAP_FAILED) { perror("hold map"); return 1; }
    p[0] = 0x77;
    printf("[hold] pid=%d 已映射，等待 %d 秒\n", getpid(), secs);
    fflush(stdout);
    sleep((unsigned)secs);
    int v = peek(p);
    printf("[hold] 结束时访问映射结果=%d（0x77 表示仍可用，负数为信号）\n", v);
    munmap(p, BLK);
    close(fd);
    return 0;
}

int main(int argc, char **argv) {
    if (argc >= 2 && strcmp(argv[1], "server") == 0) return run_server();
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_fault;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    if (argc >= 3 && strcmp(argv[1], "client") == 0 && strcmp(argv[2], "hold") == 0)
        return run_hold(argc >= 4 ? atoi(argv[3]) : 10);
    if (argc >= 3 && strcmp(argv[1], "client") == 0 && strcmp(argv[2], "all") == 0) {
        q1_quota();
        q3_noinherit();
        q4_stitch();
        q5_policy();
        q7_race(argc >= 4 ? atoi(argv[3]) : 2000);
        q2_revoke();   /* 最后执行：会把本进程加入拒绝名单 */
        printf("RESULT pass=%d fail=%d\n", g_pass, g_fail);
        return g_fail ? 1 : 0;
    }
    fprintf(stderr, "用法: %s server | client all | client hold <秒>\n", argv[0]);
    return 2;
}
