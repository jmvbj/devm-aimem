/*
 * cpu_contend - X9 demo: one CPU, a background LLM that never stops, and a mid-priority HMI task.
 *
 *   on -p 8r ./cpu_contend calib                               loop iterations per ms on this CPU
 *   on -u 1001:1001 -p 10r ./cpu_contend llm <seconds>        allocates through /dev/aimem, then spins
 *   on -p 8r ./cpu_contend hmi <seconds> <period_ms> <work_iters>  periodic task, does not use /dev/aimem
 *
 * Both pin themselves to CPU 2 (CPU 0 of this guest is measurably slower, see
 * tests/x9_probe_cputime_run1.log). Work is a fixed number of loop iterations calibrated on an idle CPU:
 * thread CPU-time clocks here have 1 ms resolution and under-count, so they cannot measure work.
 * A miss = a job that completes after the end of its period.
 */
#define _QNX_SOURCE
#include <errno.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/neutrino.h>
#include <time.h>
#include <unistd.h>

#include "aimem.h"

static int64_t ns_of(clockid_t c) {
    struct timespec t;
    clock_gettime(c, &t);
    return (int64_t)t.tv_sec * 1000000000LL + t.tv_nsec;
}

#define DEMO_CPU 2
static void pin_cpu0(void) {
    if (ThreadCtl(_NTO_TCTL_RUNMASK, (void *)(uintptr_t)(1u << DEMO_CPU)) == -1) perror("runmask");
}

static void spin(uint64_t iters) {
    volatile uint64_t x = 0;
    for (uint64_t i = 0; i < iters; i++) x += i;
}

static int run_calib(void) {
    pin_cpu0();
    uint64_t best = 0;
    for (int r = 0; r < 5; r++) {
        int64_t t0 = ns_of(CLOCK_MONOTONIC);
        spin(20000000ULL);
        int64_t dt = ns_of(CLOCK_MONOTONIC) - t0;
        uint64_t per_ms = 20000000ULL * 1000000ULL / (uint64_t)dt;
        if (per_ms > best) best = per_ms; /* the fastest run is the least disturbed one */
    }
    printf("%llu\n", (unsigned long long)best);
    return 0;
}

static const char *policy_name(int p) {
    return p == SCHED_SPORADIC ? "SPORADIC" : p == SCHED_FIFO ? "FIFO" : p == SCHED_RR ? "RR" : "OTHER";
}

static int run_llm(int secs) {
    pin_cpu0();
    aimem_t *s = aimem_open();
    if (!s) { perror("aimem_open"); return 1; }
    aimem_arena_t *a = aimem_arena_create(s, 0, 2 << 20, 2 << 20); /* the driver may set a CPU budget here */
    if (!a) { perror("arena"); return 1; }
    struct sched_param sp;
    int pol = SchedGet(0, 0, &sp);
    printf("[llm %d] policy after allocation: %s prio=%d\n", (int)getpid(), policy_name(pol), sp.sched_priority);
    fflush(stdout);
    volatile uint64_t x = 0;
    uint64_t iters = 0;
    int64_t end = ns_of(CLOCK_MONOTONIC) + (int64_t)secs * 1000000000LL;
    while (ns_of(CLOCK_MONOTONIC) < end) {
        for (int i = 0; i < 20000; i++) x += (uint64_t)i;
        iters++;
    }
    printf("[llm %d] work units in %d s: %llu\n", (int)getpid(), secs, (unsigned long long)iters);
    aimem_close(s);
    return 0;
}

static int run_hmi(int secs, int period_ms, uint64_t work_iters) {
    int64_t period = (int64_t)period_ms * 1000000LL;
    /* Fix the schedule BEFORE moving to the contended CPU: if the HMI is starved right after pinning,
     * that time must count against it, not shift the start of the measurement. */
    int64_t start = ns_of(CLOCK_MONOTONIC) + 1000000000LL;
    pin_cpu0();
    long jobs = 0, misses = 0;
    int64_t worst = 0;
    for (long k = 0;; k++) {
        int64_t rel = start + k * period;
        if (rel > start + (int64_t)secs * 1000000000LL) break;
        struct timespec r = {(time_t)(rel / 1000000000LL), (long)(rel % 1000000000LL)};
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &r, NULL) == EINTR) {}
        spin(work_iters);
        int64_t resp = ns_of(CLOCK_MONOTONIC) - rel;
        if (resp > worst) worst = resp;
        if (resp > period) misses++;
        jobs++;
        /* releases that passed while this job ran or waited were never served: each one is a miss */
        int64_t now = ns_of(CLOCK_MONOTONIC);
        while (start + (k + 1) * period < now && start + (k + 1) * period <= start + (int64_t)secs * 1000000000LL) {
            k++;
            jobs++;
            misses++;
        }
    }
    printf("[hmi %d] prio 8, %llu iterations every %d ms: releases=%ld missed=%ld (%.1f%%) worst response=%.1f ms\n",
           (int)getpid(), (unsigned long long)work_iters, period_ms, jobs, misses, jobs ? 100.0 * misses / jobs : 0.0,
           worst / 1e6);
    return 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc == 3 && !strcmp(argv[1], "llm")) return run_llm(atoi(argv[2]));
    if (argc == 2 && !strcmp(argv[1], "calib")) return run_calib();
    if (argc == 5 && !strcmp(argv[1], "hmi")) return run_hmi(atoi(argv[2]), atoi(argv[3]), strtoull(argv[4], NULL, 10));
    fprintf(stderr, "usage: cpu_contend calib | llm <s> | hmi <s> <period_ms> <work_iters>\n");
    return 2;
}
