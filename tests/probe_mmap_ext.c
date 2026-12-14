/*
 * probe for pitfall 3's official alternative: the enhanced mmap protocol (_IO_MMAP_REPLY_FLAGS_SERVER_SHMEM_OBJECT)
 *
 * The official docs (Writing a Resource Manager -> Handling mmap() messages) say a resource manager can
 * give its own shared-memory object fd and offset directly in the extended _IO_MMAP reply, a path that does not use shm_create_handle().
 * Points the docs do not state, measured by this probe:
 *   Q1 does this path use no RLIMIT_SHM_HANDLES_NP slots at all (the server lowers its own limit to 4, the client maps 200 times)
 *   Q2 can the creator revoke such mappings with shm_revoke(fd, pid); can it revoke one client without affecting another
 *   Q3 is the mapping MAP_NOINHERIT (absent in a forked child)
 *   Q4 does MAP_FIXED stitching work (two non-contiguous blocks into one contiguous virtual range)
 *   Q5 can the server refuse a mapping by offset/length/identity (the policy is enforced by the driver itself)
 *   Q6 the state of the client's existing mappings after the server exits
 *   Q7 revoke immediately after the server replies to _IO_MMAP (worst-case timing): can the mapping escape the revoke
 *
 * Usage:
 *   probe_mmap_ext server            start the resource manager /dev/aimem_mmx (runs in the foreground)
 *   probe_mmap_ext client all [rounds]  run Q1..Q7 in order (Q7 race rounds default 2000)
 *   probe_mmap_ext client hold <seconds>  map and hold; the server can be killed meanwhile, and at the end it reports whether the mapping is still readable (Q6)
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
#define RACE_OFF  (3u * BLK + BLK / 2)   /* Q7-only offset: revoke immediately after the server replies */
#define RACE_LEN  (BLK / 2)

/* ------------------------------------------------------------------ server */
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
    /* measured: _IO_MMAP is sent on behalf by procnto, so ctp->info.pid is always 1; the real client identity is in the message body msg->i.info */
    const pid_t pid = (pid_t)msg->i.info.pid;
    const uint64_t off = msg->i.offset, len = msg->i.requested_len;
    const uint32_t want = (msg->i.prot & ~PROT_MASK) ? msg->i.required_prot : msg->i.prot;

    /* if procnto is too old the reply buffer is only the base struct size and the extended protocol is unavailable */
    if (ctp->info.dstmsglen < (_Ssize64t)sizeof(struct _io_mmap_reply_ext)) {
        fprintf(stderr, "[mmx] pid=%d dstmsglen=%zu < ext=%zu, refused\n", pid,
                (size_t)ctp->info.dstmsglen, sizeof(struct _io_mmap_reply_ext));
        return ENOSYS;
    }
    if (denied(pid)) { printf("[mmx] pid=%d already revoked, refusing the mapping EACCES\n", pid); return EACCES; }
    if (len == 0 || off >= POOL || len > POOL - off) {
        printf("[mmx] pid=%d off=%llu len=%llu out of range, refused ENXIO\n", pid,
               (unsigned long long)off, (unsigned long long)len);
        return ENXIO;
    }
    uint32_t allowed = PROT_READ;
    if (ocb->ioflag & _IO_FLAG_WR) allowed |= PROT_WRITE;
    if ((want & PROT_MASK & ~allowed) != 0) return EACCES;

    memset(&m->o, 0, sizeof(m->o));
    m->o.base.allowed_prot = allowed;
    m->o.base.offset = off;                 /* offset within the object: this probe matches the client's request */
    m->o.base.fd = g_shm;                   /* the server's own shared-memory object fd */
    m->o.base.coid = -1;                    /* no page I/O */
    m->o.extended.flags = _IO_MMAP_REPLY_FLAGS_USE_EXTENDED | _IO_MMAP_REPLY_FLAGS_SERVER_SHMEM_OBJECT;
    if (off == RACE_OFF) {
        /* Q7 worst-case timing: revoke right after replying to procnto, when the client's mapping may not be built yet */
        if (MsgReply(ctp->rcvid, EOK, &m->o, sizeof(m->o)) == -1) return errno;
        if (shm_revoke(g_shm, pid) != 0) printf("[mmx] race revoke errno=%d\n", errno);
        return _RESMGR_NOREPLY;
    }
    g_nmap++;
    if (g_nmap <= 3 || g_nmap % 50 == 0)
        printf("[mmx] mapping #%u sender=%d client pid=%d off=%llu len=%llu prot=0x%x\n", g_nmap, ctp->info.pid, pid,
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

/* control: after the server lowers its own limit to 4, the 5th shm_create_handle should EAGAIN, proving the limit really applies */
static void quota_control(void) {
    shm_handle_t h[5];
    int ok = 0, err = 0;
    for (int i = 0; i < 5; i++) {
        if (shm_create_handle(g_shm, getpid(), O_RDWR, &h[i], 0) == 0) ok++;
        else { err = errno; break; }
    }
    printf("[mmx] control: with limit 4, shm_create_handle succeeded %d times, failed on #%d errno=%d (%s)\n",
           ok, ok + 1, err, err ? strerror(err) : "none");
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
    printf("[mmx] original RLIMIT_SHM_HANDLES_NP cur=%llu max=%llu\n",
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
    printf("[mmx] ready %s pool=%u MB, object fd=%d\n", MMX_PATH, POOL >> 20, g_shm);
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

/* ------------------------------------------------------------------ client */
static sigjmp_buf jb;
static volatile sig_atomic_t guard;
static void on_fault(int s) { if (guard) siglongjmp(jb, s); _exit(100 + s); }

/* return the byte read; return -signal if the mapping is inaccessible */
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
    if (fd < 0) { verdict("Q1", 0, "open failed"); return; }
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
    close(fd);  /* the mapping should stay valid after closing fd */
    int intact = 1;
    for (int i = 0; i < ok; i++) if (peek(m[i]) != 0xA0 + (i % (int)NBLK)) { intact = 0; break; }
    snprintf(d, sizeof(d), "server limit=4, client mapped %d/%d times (errno=%d), content after closing fd %s; avg %.1f us, worst %.1f us",
             ok, N, err, intact ? "all correct" : "wrong", avg, worst);
    verdict("Q1 uses no handle slots", ok == N && intact, d);
    for (int i = 0; i < ok; i++) munmap(m[i], BLK);
}

static void q2_revoke(void) {
    char d[256];
    int pfd[2], rfd[2];
    if (pipe(pfd) != 0 || pipe(rfd) != 0) { verdict("Q2", 0, "pipe failed"); return; }
    pid_t child = fork();
    if (child == 0) {                     /* another independent client: opens and maps on its own */
        int fd = open(MMX_PATH, O_RDWR);
        uint8_t *p = fd >= 0 ? map_at(fd, NULL, BLK, BLK, 0) : MAP_FAILED;
        char c = (p != MAP_FAILED && peek(p) == 0xA1) ? 'Y' : 'N';
        if (write(pfd[1], &c, 1) != 1) _exit(90);
        if (read(rfd[0], &c, 1) != 1) _exit(91);  /* wait for the parent to finish revoking */
        int v = (p != MAP_FAILED) ? peek(p) : -1;
        c = v < 0 ? 'R' : 'A';                    /* R=revoked A=still accessible */
        if (write(pfd[1], &c, 1) != 1) _exit(92);
        _exit(0);
    }
    int fd = open(MMX_PATH, O_RDWR);
    uint8_t *p = map_at(fd, NULL, BLK, 0, 0);
    char c1 = 0, c2 = 0;
    if (read(pfd[0], &c1, 1) != 1) c1 = '?';
    if (p == MAP_FAILED || c1 != 'Y') { verdict("Q2", 0, "mapping failed"); return; }
    p[4096] = 0x5A;   /* leave the block's first byte unchanged, to not affect other cases' content checks */
    /* revoke the child only */
    int rc = revoke_pid(fd, child);
    if (write(rfd[1], "g", 1) != 1) c2 = '?';
    if (read(pfd[0], &c2, 1) != 1) c2 = '?';
    int self_ok = peek(p + 4096) == 0x5A;
    waitpid(child, NULL, 0);
    snprintf(d, sizeof(d), "devctl revoke child rc=%d; child mapping %s; parent mapping %s",
             rc, c2 == 'R' ? "invalidated" : "still accessible", self_ok ? "unaffected" : "hit by mistake");
    verdict("Q2a revoke by process", rc == 0 && c2 == 'R' && self_ok, d);

    /* then revoke self: the mapping should be invalidated, and a remap should be refused by the server policy */
    rc = revoke_pid(fd, getpid());
    int v = peek(p);
    errno = 0;
    uint8_t *again = map_at(fd, NULL, BLK, 0, 0);
    int e = errno;
    snprintf(d, sizeof(d), "revoke self rc=%d; accessing the old mapping=%d (negative is a signal); remapping %s errno=%d",
             rc, v, again == MAP_FAILED ? "refused" : "succeeded", e);
    verdict("Q2b after revoke the old mapping is invalid and cannot be remapped", rc == 0 && v < 0 && again == MAP_FAILED, d);
    if (again != MAP_FAILED) munmap(again, BLK);
    munmap(p, BLK);
    close(fd);
}

static void q3_noinherit(void) {
    char d[200];
    int fd = open(MMX_PATH, O_RDWR);
    uint8_t *p = fd >= 0 ? map_at(fd, NULL, BLK, 2 * BLK, 0) : MAP_FAILED;
    if (p == MAP_FAILED) { verdict("Q3", 0, "mapping failed"); return; }
    pid_t c = fork();
    if (c == 0) { int v = peek(p); _exit(v < 0 ? 0 : 1); }   /* 0=absent in the child */
    int st = 0;
    waitpid(c, &st, 0);
    int absent = WIFEXITED(st) && WEXITSTATUS(st) == 0;
    snprintf(d, sizeof(d), "forked child accessing the parents mapping: %s", absent ? "inaccessible (not inherited)" : "accessible (inherited)");
    verdict("Q3 not inherited across fork", absent, d);
    munmap(p, BLK);
    close(fd);
}

static void q4_stitch(void) {
    char d[200];
    int fd = open(MMX_PATH, O_RDWR);
    uint8_t *base = mmap(NULL, 2 * BLK, PROT_NONE, MAP_PRIVATE | MAP_ANON, NOFD, 0);
    if (fd < 0 || base == MAP_FAILED) { verdict("Q4", 0, "setup failed"); return; }
    uint8_t *a = map_at(fd, base, BLK, 3 * BLK, MAP_FIXED);
    uint8_t *b = map_at(fd, base + BLK, BLK, 0, MAP_FIXED);
    int v0 = (a == base) ? peek(base) : -1;
    int v1 = (b == base + BLK) ? peek(base + BLK) : -1;
    snprintf(d, sizeof(d), "block3+block0 stitch: first half=0x%x second half=0x%x (expect 0xa3/0xa0)", v0, v1);
    verdict("Q4 MAP_FIXED stitching", v0 == 0xA3 && v1 == 0xA0, d);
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
    snprintf(d, sizeof(d), "out-of-range offset mapping %s errno=%d; read-only fd requesting a writable mapping %s errno=%d",
             p == MAP_FAILED ? "refused" : "succeeded", e1, q == MAP_FAILED ? "refused" : "succeeded", e2);
    verdict("Q5 server policy applies", p == MAP_FAILED && q == MAP_FAILED, d);
    if (p != MAP_FAILED) munmap(p, BLK);
    if (q != MAP_FAILED) munmap(q, BLK);
    close(fd);
    close(rofd);
}

/* Q7: the server shm_revokes right after replying to _IO_MMAP. If the mapping is built after the revoke, it escapes the revoke. */
static void q7_race(int rounds) {
    char d[200];
    int fd = open(MMX_PATH, O_RDWR);
    if (fd < 0) { verdict("Q7", 0, "open failed"); return; }
    int mapped = 0, survived = 0, failed = 0;
    for (int i = 0; i < rounds; i++) {
        uint8_t *p = map_at(fd, NULL, RACE_LEN, RACE_OFF, 0);
        if (p == MAP_FAILED) { failed++; continue; }
        mapped++;
        if (peek(p) >= 0) survived++;
        munmap(p, RACE_LEN);
    }
    close(fd);
    snprintf(d, sizeof(d), "%d rounds: mmap succeeded %d times, of which %d were still accessible after revoke; mmap failed outright %d times",
             rounds, mapped, survived, failed);
    verdict("Q7 revoke right after reply, the mapping cannot escape", survived == 0, d);
}
static int run_hold(int secs) {
    int fd = open(MMX_PATH, O_RDWR);
    uint8_t *p = fd >= 0 ? map_at(fd, NULL, BLK, 0, 0) : MAP_FAILED;
    if (p == MAP_FAILED) { perror("hold map"); return 1; }
    p[0] = 0x77;
    printf("[hold] pid=%d mapped, waiting %d seconds\n", getpid(), secs);
    fflush(stdout);
    sleep((unsigned)secs);
    int v = peek(p);
    printf("[hold] accessing the mapping at the end=%d (0x77 means still usable, negative is a signal)\n", v);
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
        q2_revoke();   /* run last: it adds this process to the deny list */
        printf("RESULT pass=%d fail=%d\n", g_pass, g_fail);
        return g_fail ? 1 : 0;
    }
    fprintf(stderr, "usage: %s server | client all | client hold <seconds>\n", argv[0]);
    return 2;
}
