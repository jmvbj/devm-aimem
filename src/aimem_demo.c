/*
 * aimem_demo - test and demo client for /dev/aimem, built on libaimem.
 *
 *   aimem_demo load    <name> <file> <tier 0|1> <workspace_mb>
 *   aimem_demo weights <name>                       map RO, verify checksum, show write is blocked
 *   aimem_demo llm     <init_mb> <max_mb> <step_mb> <seconds> [deaf]
 *                      background "LLM": KV cache grows by step_mb per 200 ms; on pressure it
 *                      truncates its context (or, with 'deaf', ignores the request)
 *   aimem_demo safety  <mb> [model_id] [hold_s]     safety "vision" arena; reports wait time
 *   aimem_demo stubborn <mb> <s> [safety [model_id]]
 *                      hold mb MiB for s seconds, never call the driver again, ignore pressure
 *   aimem_demo stats
 */
#define _QNX_SOURCE
#include <errno.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <devctl.h>
#include <fcntl.h>
#include <sys/neutrino.h>

#include "aimem.h"
#include "aimem_proto.h"

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

static uint64_t fnv(const uint8_t *p, size_t n) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ULL; }
    return h;
}

static int cmd_load(int argc, char **argv) {
    if (argc != 6) return 2;
    aimem_t *s = aimem_open();
    if (!s) { perror("aimem_open"); return 1; }
    uint32_t id = 0;
    uint64_t sum = 0;
    int rc = aimem_register_model(s, argv[2], argv[3], (uint32_t)atoi(argv[4]),
                                  (size_t)strtoull(argv[5], NULL, 10) << 20, &id, &sum);
    if (rc) printf("[load] %s FAILED: %s\n", argv[2], strerror(rc));
    else printf("[load] %s id=%u fnv=0x%016llX\n", argv[2], id, (unsigned long long)sum);
    aimem_close(s);
    return rc ? 1 : 0;
}

static int cmd_weights(int argc, char **argv) {
    if (argc != 3) return 2;
    aimem_t *s = aimem_open();
    if (!s) { perror("aimem_open"); return 1; }
    size_t len = 0;
    uint64_t want = 0;
    const uint8_t *w = aimem_map_weights(s, argv[2], &len, &want);
    if (!w) { printf("[weights] map FAILED: %s\n", strerror(errno)); aimem_close(s); return 1; }
    uint64_t got = fnv(w, len);
    printf("[weights] %s mapped RO %zu bytes at %p, checksum %s\n", argv[2], len, (const void *)w,
           got == want ? "MATCH" : "MISMATCH");
    fflush(stdout);
    pid_t c = fork();
    if (c == 0) {
        ((volatile uint8_t *)w)[0] = 0x00; /* must fault */
        _exit(0);
    }
    int st = 0;
    waitpid(c, &st, 0);
    printf("[weights] write attempt in child: %s\n",
           WIFSIGNALED(st) ? (WTERMSIG(st) == SIGSEGV ? "killed by SIGSEGV (blocked)" : "killed by signal")
                           : "NOT BLOCKED");
    printf("[weights] checksum after attempt: %s\n", fnv(w, len) == want ? "unchanged" : "CHANGED");
    aimem_unmap_weights(w, len);
    aimem_close(s);
    return 0;
}

/* Misuse of the weight mapping path. The client looks the model up (DCMD_AIMEM_MAP_WEIGHTS), then
 * mmap()s /dev/aimem at the returned offset; the driver decides every single mapping in io_mmap(). */
static int lookup_weights(int fd, const char *name, aimem_map_weights_t *r) {
    memset(r, 0, sizeof(*r));
    snprintf(r->name, sizeof(r->name), "%s", name);
    return devctl(fd, DCMD_AIMEM_MAP_WEIGHTS, r, sizeof(*r), NULL);
}

static const char *verdict_of(void *p) { return p == MAP_FAILED ? strerror(errno) : "ALLOWED"; }

static int cmd_raw(int argc, char **argv) {
    if (argc != 3) return 2;
    int fd = open(AIMEM_DEVICE_PATH, O_RDWR);
    if (fd < 0) { perror("open"); return 1; }
    aimem_map_weights_t r;
    int bad = 0;
    if (lookup_weights(fd, argv[2], &r)) { printf("[raw] MAP_WEIGHTS failed\n"); close(fd); return 1; }
    const off_t off = (off_t)r.mmap_off;
    const size_t len = (size_t)r.size_bytes;
    void *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, off);
    printf("[raw] T03 map read-only weights with PROT_WRITE: %s\n", verdict_of(p));
    bad += (p != MAP_FAILED);
    p = mmap(NULL, len + 4096, PROT_READ, MAP_SHARED, fd, off);
    printf("[raw] T04 map one page beyond the model: %s\n", verdict_of(p));
    bad += (p != MAP_FAILED);
    p = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, off + 4096);
    printf("[raw] T04 map with offset shifted past the model start: %s\n", verdict_of(p));
    bad += (p != MAP_FAILED);

    /* T06a: the same fd, inherited by another process, does not carry the authorization */
    fflush(stdout);
    pid_t c = fork();
    if (c == 0) {
        void *q = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, off);
        printf("[raw] T06 map through an fd inherited by another process: %s\n", verdict_of(q));
        fflush(stdout);
        _exit(q == MAP_FAILED ? 0 : 1);
    }
    int st = 0;
    waitpid(c, &st, 0);
    bad += !(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    /* T06b: a second connection of the same process that did not look the model up */
    int fd2 = open(AIMEM_DEVICE_PATH, O_RDWR);
    p = fd2 >= 0 ? mmap(NULL, len, PROT_READ, MAP_SHARED, fd2, off) : MAP_FAILED;
    printf("[raw] T06 map on a connection that did not look the model up: %s\n", verdict_of(p));
    bad += (p != MAP_FAILED);
    if (fd2 >= 0) close(fd2);

    p = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, off);
    printf("[raw] correct read-only mapping: %s\n", p == MAP_FAILED ? strerror(errno) : "OK");
    bad += (p == MAP_FAILED);
    if (p != MAP_FAILED) {
        int mp = mprotect(p, len, PROT_READ | PROT_WRITE);
        printf("[raw] T03 mprotect(PROT_WRITE) on the mapping: %s\n", mp == -1 ? strerror(errno) : "ALLOWED");
        bad += (mp != -1);
        void *again = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, off);
        printf("[raw] second mapping of the same model (no handle to use up): %s\n", again == MAP_FAILED ? strerror(errno) : "OK");
        bad += (again == MAP_FAILED);
        if (again != MAP_FAILED) munmap(again, len);
        munmap(p, len);
    }
    printf("[raw] RESULT %s\n", bad ? "FAIL" : "PASS");
    close(fd);
    return bad ? 1 : 0;
}
/* One connection maps and unmaps the same weights n times in a row (legitimate heavy use). */
static int cmd_remap(int argc, char **argv) {
    if (argc != 4) return 2;
    aimem_t *s = aimem_open();
    if (!s) { perror("aimem_open"); return 1; }
    int n = atoi(argv[3]), ok = 0;
    for (int i = 0; i < n; i++) {
        size_t len = 0;
        const void *w = aimem_map_weights(s, argv[2], &len, NULL);
        if (!w) { printf("[remap] mapping %d failed: %s\n", i + 1, strerror(errno)); break; }
        aimem_unmap_weights(w, len);
        ok++;
    }
    printf("[remap] one connection mapped '%s' %d of %d times\n", argv[2], ok, n);
    aimem_close(s);
    return ok == n ? 0 : 1;
}

static int cmd_hold(int argc, char **argv) {
    if (argc != 4) return 2;
    aimem_t *s = aimem_open();
    if (!s) { perror("aimem_open"); return 1; }
    size_t len = 0;
    uint64_t want = 0;
    const uint8_t *w = aimem_map_weights(s, argv[2], &len, &want);
    if (!w) { printf("[hold] map failed: %s\n", strerror(errno)); return 1; }
    printf("[hold %d] %s %zu MiB checksum %s\n", (int)getpid(), argv[2], len >> 20, fnv(w, len) == want ? "MATCH" : "MISMATCH");
    fflush(stdout);
    sleep((unsigned)atoi(argv[3]));
    aimem_close(s);
    return 0;
}

static double g_t0;
static void on_level(uint32_t level, uint64_t free_bytes, void *user) {
    (void)user;
    static const char *n[] = {"normal", "elevated", "critical"};
    printf("[level %7.0f ms] %s (free %llu MiB)\n", now_ms() - g_t0, level < 3 ? n[level] : "?",
           (unsigned long long)(free_bytes >> 20));
    fflush(stdout);
}

static int cmd_level(int argc, char **argv) {
    if (argc != 3) return 2;
    aimem_t *s = aimem_open();
    if (!s) { perror("aimem_open"); return 1; }
    int rc = aimem_subscribe_level(s, on_level, NULL);
    if (rc) { printf("[level] subscribe failed: %s\n", strerror(rc)); return 1; }
    g_t0 = now_ms();
    uint32_t lv;
    uint64_t fr;
    aimem_level(s, &lv, &fr);
    on_level(lv, fr, NULL);
    double end = now_ms() + atoi(argv[2]) * 1000.0;
    while (now_ms() < end) aimem_poll_pressure(s, 100, NULL, NULL);
    aimem_close(s);
    return 0;
}

/* ---------------------------------------------------------------- llm */

typedef struct {
    size_t ctx_bytes;   /* bytes of KV cache currently in use */
    int    events;
} llm_t;

static sigjmp_buf g_jb;
static volatile sig_atomic_t g_guard = 0;
static void on_fault(int sig) {
    if (g_guard) siglongjmp(g_jb, sig);
    _exit(128 + sig);
}

static void on_pressure(aimem_arena_t *a, size_t keep, uint32_t deadline_ms, void *user) {
    llm_t *l = user;
    size_t before = l->ctx_bytes;
    if (l->ctx_bytes > keep) l->ctx_bytes = keep; /* drop the oldest-beyond-window tokens */
    l->events++;
    printf("[llm %d] PRESSURE: keep %zu MiB (deadline %u ms) -> context truncated %zu -> %zu MiB\n", (int)getpid(),
           keep >> 20, deadline_ms, before >> 20, l->ctx_bytes >> 20);
    (void)a;
    fflush(stdout);
}

/* Each 4 KiB page stores its own index; a wrong value means the head was damaged. */
static int verify_head(const uint8_t *base, size_t n) {
    for (size_t o = 0; o < n; o += 4096)
        if (*(const uint32_t *)(base + o) != (uint32_t)(o / 4096)) return 0;
    return 1;
}

static int cmd_llm(int argc, char **argv) {
    if (argc < 6) return 2;
    size_t init = (size_t)strtoull(argv[2], NULL, 10) << 20;
    size_t maxb = (size_t)strtoull(argv[3], NULL, 10) << 20;
    size_t step = (size_t)strtoull(argv[4], NULL, 10) << 20;
    int secs = atoi(argv[5]);
    int deaf = (argc > 6 && strcmp(argv[6], "deaf") == 0);
    setvbuf(stdout, NULL, _IOLBF, 0);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_fault;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);

    aimem_t *s = aimem_open();
    if (!s) { perror("aimem_open"); return 1; }
    aimem_arena_t *a = aimem_arena_create(s, 0, init, maxb);
    if (!a) { printf("[llm] arena FAILED: %s\n", strerror(errno)); return 1; }
    llm_t l = {aimem_arena_size(a), 0};
    uint8_t *base = aimem_arena_base(a);
    for (size_t o = 0; o < l.ctx_bytes; o += 4096) *(uint32_t *)(base + o) = (uint32_t)(o / 4096);
    printf("[llm %d] tier=%u arena %zu MiB (max %zu)%s\n", (int)getpid(), aimem_arena_tier(a), l.ctx_bytes >> 20,
           maxb >> 20, deaf ? "  [deaf: ignores pressure]" : "");

    double end = now_ms() + secs * 1000.0, next_grow = now_ms();
    int faults = 0;
    while (now_ms() < end) {
        if (!deaf) aimem_poll_pressure(s, 20, on_pressure, &l);
        else usleep(20000);
        if (now_ms() >= next_grow && aimem_arena_size(a) < maxb) {
            next_grow = now_ms() + 200;
            size_t old = aimem_arena_size(a);
            int rc = aimem_arena_grow(a, step);
            if (rc == 0) {
                for (size_t o = old; o < aimem_arena_size(a); o += 4096) *(uint32_t *)(base + o) = (uint32_t)(o / 4096);
                l.ctx_bytes = aimem_arena_size(a);
                printf("[llm %d] KV cache grew to %zu MiB\n", (int)getpid(), l.ctx_bytes >> 20);
            } else if (rc == ENOMEM) {
                next_grow = now_ms() + 1000; /* pool full for background: keep generating */
            }
        }
        /* "generate a token": touch every page of the context in use */
        int sig = sigsetjmp(g_jb, 1);
        if (sig) {
            g_guard = 0;
            faults++;
            printf("[llm %d] FAULT (signal %d): memory was revoked by the driver\n", (int)getpid(), sig);
            break;
        }
        g_guard = 1;
        volatile uint32_t acc = 0;
        for (size_t o = 0; o < l.ctx_bytes; o += 4096) acc += *(volatile uint32_t *)(base + o);
        (void)acc;
        g_guard = 0;
        if (!verify_head(base, l.ctx_bytes)) {
            printf("[llm %d] DATA CORRUPTION in retained context\n", (int)getpid());
            return 3;
        }
    }
    printf("[llm %d] done: context=%zu MiB pressure_events=%d faults=%d head_intact=%s\n", (int)getpid(),
           l.ctx_bytes >> 20, l.events, faults, faults ? "n/a" : "yes");
    aimem_close(s);
    return faults ? 4 : 0;
}

static int cmd_safety(int argc, char **argv) {
    if (argc < 3) return 2;
    size_t want = (size_t)strtoull(argv[2], NULL, 10) << 20;
    uint32_t model = argc > 3 ? (uint32_t)atoi(argv[3]) : 0;
    int hold = argc > 4 ? atoi(argv[4]) : 0;
    aimem_t *s = aimem_open();
    if (!s) { perror("aimem_open"); return 1; }
    double t0 = now_ms();
    aimem_arena_t *a = aimem_arena_create(s, model, want, want);
    double t1 = now_ms();
    if (!a) {
        printf("[safety %d] request %zu MiB FAILED: %s (%.1f ms)\n", (int)getpid(), want >> 20, strerror(errno), t1 - t0);
        aimem_close(s);
        return 1;
    }
    memset(aimem_arena_base(a), 0x5A, aimem_arena_size(a));
    if (getenv("AIMEM_SHOW_PHYS")) {
        off64_t phys = 0;
        size_t contig = 0;
        if (mem_offset64(aimem_arena_base(a), NOFD, 4096, &phys, &contig) == 0)
            printf("[safety %d] first block at physical 0x%llx (%s 4 GiB)\n", (int)getpid(),
                   (unsigned long long)phys, (uint64_t)phys < 0x100000000ULL ? "below" : "ABOVE");
        else
            printf("[safety %d] mem_offset64: %s\n", (int)getpid(), strerror(errno));
    }
    printf("[safety %d] tier=%u granted %zu MiB in %.1f ms (held by driver %u ms, reclaimed %u blocks)\n",
           (int)getpid(), aimem_arena_tier(a), aimem_arena_size(a) >> 20, t1 - t0, aimem_arena_last_wait_ms(a),
           aimem_arena_last_reclaimed(a));
    fflush(stdout);
    if (hold > 0) sleep((unsigned)hold);
    aimem_close(s);
    return 0;
}

/*
 * Stubborn holder (T22): allocate mb MiB, then just sleep s seconds, making no further driver calls and ignoring reclaim pulses.
 * The tier is decided by the run identity (uid and priority), not by this argument: background uses "on -u 1001:1001 -p 10r",
 * safety uses "on -u 1002:1002 -p 60f". The optional argument safety means the safety tier is expected; it errors out if the actual tier differs;
 * an optional model_id may follow (the safety model's reserved workspace, default 0).
 */
static int cmd_stubborn(int argc, char **argv) {
    if (argc < 4 || argc > 6) return 2;
    int want_safety = 0;
    uint32_t model = 0;
    if (argc >= 5) {
        if (strcmp(argv[4], "safety") != 0) return 2;
        want_safety = 1;
        if (argc == 6) model = (uint32_t)atoi(argv[5]);
    }
    size_t bytes = (size_t)strtoull(argv[2], NULL, 10) << 20;
    int secs = atoi(argv[3]);
    if (bytes == 0 || secs < 0) return 2;
    setvbuf(stdout, NULL, _IOLBF, 0);
    aimem_t *s = aimem_open();
    if (!s) { perror("aimem_open"); return 1; }
    aimem_arena_t *a = aimem_arena_create(s, model, bytes, bytes);
    if (!a) {
        printf("[stubborn %d] request %zu MiB FAILED: %s\n", (int)getpid(), bytes >> 20, strerror(errno));
        aimem_close(s);
        return 1;
    }
    const uint32_t tier = aimem_arena_tier(a);
    if (want_safety != (tier == AIMEM_TIER_SAFETY)) {
        printf("[stubborn %d] tier MISMATCH: expected %s, got tier=%u\n", (int)getpid(),
               want_safety ? "safety" : "background", tier);
        aimem_close(s);
        return 3;
    }
    memset(aimem_arena_base(a), 0x5A, aimem_arena_size(a));
    printf("[stubborn %d] tier=%u holds %zu MiB for %d s, ignoring pressure\n", (int)getpid(), tier,
           aimem_arena_size(a) >> 20, secs);
    fflush(stdout);
    /* Just sleep: no driver calls, no reclaim-pulse polling. If sleep is interrupted early by a signal, keep sleeping for the remaining time */
    unsigned left = (unsigned)secs;
    while (left > 0) left = sleep(left);
    aimem_close(s);
    return 0;
}

int main(int argc, char **argv) {
    int rc = 2;
    if (argc >= 2) {
        if (!strcmp(argv[1], "load")) rc = cmd_load(argc, argv);
        else if (!strcmp(argv[1], "weights")) rc = cmd_weights(argc, argv);
        else if (!strcmp(argv[1], "llm")) rc = cmd_llm(argc, argv);
        else if (!strcmp(argv[1], "safety")) rc = cmd_safety(argc, argv);
        else if (!strcmp(argv[1], "raw")) rc = cmd_raw(argc, argv);
        else if (!strcmp(argv[1], "stubborn")) rc = cmd_stubborn(argc, argv);
        else if (!strcmp(argv[1], "hold")) rc = cmd_hold(argc, argv);
        else if (!strcmp(argv[1], "remap")) rc = cmd_remap(argc, argv);
        else if (!strcmp(argv[1], "level")) rc = cmd_level(argc, argv);
        else if (!strcmp(argv[1], "stats")) {
            static char buf[8192];
            rc = aimem_status(buf, sizeof(buf));
            if (!rc) fputs(buf, stdout);
        }
    }
    if (rc == 2) fprintf(stderr, "usage: see header of aimem_demo.c\n");
    return rc;
}
