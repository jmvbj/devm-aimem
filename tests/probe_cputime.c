/* Is CLOCK_THREAD_CPUTIME_ID trustworthy here, and is CPU 0 really free? */
#define _QNX_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/neutrino.h>
#include <time.h>

static int64_t ns_of(clockid_t c) {
    struct timespec t;
    clock_gettime(c, &t);
    return (int64_t)t.tv_sec * 1000000000LL + t.tv_nsec;
}

int main(int argc, char **argv) {
    int cpu = argc > 1 ? atoi(argv[1]) : 0;
    ThreadCtl(_NTO_TCTL_RUNMASK, (void *)(uintptr_t)(1u << cpu));
    struct timespec res;
    clock_getres(CLOCK_THREAD_CPUTIME_ID, &res);
    /* 1: spin 1 s of wall time */
    int64_t w0 = ns_of(CLOCK_MONOTONIC), c0 = ns_of(CLOCK_THREAD_CPUTIME_ID);
    volatile uint64_t x = 0;
    while (ns_of(CLOCK_MONOTONIC) - w0 < 1000000000LL) x++;
    int64_t dc = ns_of(CLOCK_THREAD_CPUTIME_ID) - c0;
    /* 2: spin a fixed amount of work, compare both clocks */
    w0 = ns_of(CLOCK_MONOTONIC);
    c0 = ns_of(CLOCK_THREAD_CPUTIME_ID);
    for (uint64_t i = 0; i < 400000000ULL; i++) x += i;
    int64_t dw2 = ns_of(CLOCK_MONOTONIC) - w0, dc2 = ns_of(CLOCK_THREAD_CPUTIME_ID) - c0;
    printf("cpu%d: resolution %ld ns | 1 s wall spin -> thread cpu %.3f s | fixed work: wall %.3f s, thread cpu %.3f s\n",
           cpu, res.tv_nsec, dc / 1e9, dw2 / 1e9, dc2 / 1e9);
    return 0;
}
