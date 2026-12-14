/*
 * D8: what happens to a client when devm-aimem itself dies and is restarted?
 *   d8_client <model> <arena_mb> <seconds>
 * Every 100 ms: read the weights, write+verify the arena, ping the driver.
 * When the driver is gone, keep using existing mappings and try to reconnect every 500 ms.
 */
#define _QNX_SOURCE
#include <errno.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "aimem.h"

static sigjmp_buf jb;
static volatile sig_atomic_t guard = 0;
static void on_fault(int sig) {
    if (guard) siglongjmp(jb, sig);
    _exit(128 + sig);
}

static double t_ms(double t0) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6 - t0;
}

static uint64_t fnv(const uint8_t *p, size_t n) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ULL; }
    return h;
}

/* returns 0 ok, or signal number */
static int touch(const uint8_t *w, size_t wlen, uint64_t wsum, uint8_t *a, size_t alen, uint32_t seq, int *w_ok, int *a_ok) {
    int sig = sigsetjmp(jb, 1);
    if (sig) { guard = 0; return sig; }
    guard = 1;
    *w_ok = w ? (fnv(w, wlen) == wsum) : -1;
    if (a) {
        for (size_t o = 0; o < alen; o += 4096) *(uint32_t *)(a + o) = seq;
        int ok = 1;
        for (size_t o = 0; o < alen; o += 4096) if (*(uint32_t *)(a + o) != seq) ok = 0;
        *a_ok = ok;
    } else {
        *a_ok = -1;
    }
    guard = 0;
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 4) { fprintf(stderr, "usage: %s <model> <arena_mb> <seconds>\n", argv[0]); return 2; }
    setvbuf(stdout, NULL, _IOLBF, 0);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_fault;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    const char *model = argv[1];
    size_t amb = (size_t)strtoull(argv[2], NULL, 10) << 20;
    int secs = atoi(argv[3]);
    double t0 = t_ms(0);

    aimem_t *s = aimem_open();
    if (!s) { perror("aimem_open"); return 1; }
    size_t wlen = 0;
    uint64_t wsum = 0;
    const uint8_t *w = aimem_map_weights(s, model, &wlen, &wsum);
    aimem_arena_t *ar = aimem_arena_create(s, 0, amb, amb);
    if (!w || !ar) { printf("setup failed: %s\n", strerror(errno)); return 1; }
    uint8_t *a = aimem_arena_base(ar);
    size_t alen = aimem_arena_size(ar);
    printf("[%7.0f ms] connected: weights %zu MiB, arena %zu MiB\n", t_ms(t0), wlen >> 20, alen >> 20);

    int driver_up = 1, need_remap = 0;
    double last_try = 0;
    uint32_t seq = 1;
    while (t_ms(t0) < secs * 1000.0) {
        int w_ok = 0, a_ok = 0;
        int sig = touch(w, wlen, wsum, a, alen, seq++, &w_ok, &a_ok);
        int ping = s ? aimem_ping(s) : EBADF;
        if (sig) {
            printf("[%7.0f ms] FAULT signal %d while touching old mappings\n", t_ms(t0), sig);
            w = NULL; a = NULL; /* never touch them again */
        }
        if (driver_up && ping != 0) {
            driver_up = 0;
            printf("[%7.0f ms] driver lost: ping=%s | old weights %s | old arena %s\n", t_ms(t0), strerror(ping),
                   w_ok == 1 ? "still readable+intact" : (w_ok == -1 ? "dropped" : "CORRUPT"),
                   a_ok == 1 ? "still read/write" : (a_ok == -1 ? "dropped" : "BROKEN"));
        }
        if (!driver_up && t_ms(t0) - last_try > 500) {
            last_try = t_ms(t0);
            int rrc = aimem_reconnect(s);
            aimem_t *n = (rrc == 0) ? s : NULL;
            if (n) {
                size_t nl = 0;
                uint64_t ns = 0;
                const uint8_t *nw = aimem_map_weights(n, model, &nl, &ns);
                printf("[%7.0f ms] reconnected; old weights %s; remap '%s': %s\n", t_ms(t0),
                       w_ok == 1 ? "were still intact" : "were gone", model,
                       nw ? (ns == wsum ? "OK, same checksum" : "OK, DIFFERENT checksum") : strerror(errno));
                printf("[%7.0f ms] old arena orphaned=%d\n", t_ms(t0), aimem_arena_is_orphaned(ar));
                if (w && nw) aimem_unmap_weights(w, wlen); /* drop the stale copy of the weights */
                if (nw) { w = nw; wlen = nl; wsum = ns; } else need_remap = 1;
                aimem_arena_destroy(ar); /* application decided it no longer needs the old data */
                aimem_arena_t *na = aimem_arena_create(s, 0, amb, amb);
                if (na) { ar = na; a = aimem_arena_base(na); alen = aimem_arena_size(na); }
                printf("[%7.0f ms] new arena: %s\n", t_ms(t0), na ? "OK" : strerror(errno));
                driver_up = 1;
            }
        }
        if (driver_up && need_remap && t_ms(t0) - last_try > 500) {
            last_try = t_ms(t0);
            size_t nl = 0;
            uint64_t ns = 0;
            const uint8_t *nw = aimem_map_weights(s, model, &nl, &ns);
            printf("[%7.0f ms] retry remap: %s\n", t_ms(t0), nw ? (ns == wsum ? "OK, same checksum" : "OK, DIFFERENT") : strerror(errno));
            if (nw) {
                if (w) aimem_unmap_weights(w, wlen);
                w = nw; wlen = nl; wsum = ns;
                need_remap = 0;
            }
        }
        usleep(100000);
    }
    printf("[%7.0f ms] done (driver_up=%d)\n", t_ms(t0), driver_up);
    return 0;
}
