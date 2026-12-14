/*
 * ctl_loop - 1 kHz periodic control task (stand-in for brake/steering control).
 *   on -p 70f ./ctl_loop <seconds> [label] [sleep|precise]
 *
 *   sleep   : clock_nanosleep(TIMER_ABSTIME) - rounded to the system clock tick
 *   precise : periodic POSIX timer armed with TIMER_PRECISE (QNX 8.0 high-resolution timer),
 *             woken by a real-time signal; not rounded to the tick
 *
 * Measures how late each wake-up is against its ideal release time and counts a miss when
 * a wake-up is later than one full period. It does not use /dev/aimem: the point is to show
 * that memory contention around it does not reach it.
 */
#define _QNX_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define PERIOD_NS 1000000LL
#define NBUCKET 8

static int64_t ts_ns(const struct timespec *t) { return (int64_t)t->tv_sec * 1000000000LL + t->tv_nsec; }
static int64_t mono_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return ts_ns(&t);
}

static int cmp64(const void *a, const void *b) {
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

int main(int argc, char **argv) {
    int secs = argc > 1 ? atoi(argv[1]) : 10;
    const char *label = argc > 2 ? argv[2] : "run";
    int precise = argc > 3 && strcmp(argv[3], "precise") == 0;
    long n = (long)secs * 1000;
    int64_t *late = calloc((size_t)n + 1, sizeof(*late));
    if (!late) { perror("calloc"); return 1; }

    struct sched_param sp;
    int pol = 0;
    pthread_getschedparam(pthread_self(), &pol, &sp);

    static const int64_t edge_us[NBUCKET] = {10, 25, 50, 100, 250, 500, 1000, INT64_MAX};
    long bucket[NBUCKET] = {0};

    timer_t tid;
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGRTMIN);
    int64_t start = mono_ns() + 10 * PERIOD_NS;
    if (precise) {
        pthread_sigmask(SIG_BLOCK, &set, NULL);
        struct sigevent ev;
        SIGEV_SIGNAL_INIT(&ev, SIGRTMIN);
        if (timer_create(CLOCK_MONOTONIC, &ev, &tid) != 0) { perror("timer_create"); return 1; }
        struct itimerspec its;
        its.it_value.tv_sec = (time_t)(start / 1000000000LL);
        its.it_value.tv_nsec = (long)(start % 1000000000LL);
        its.it_interval.tv_sec = 0;
        its.it_interval.tv_nsec = PERIOD_NS;
        if (timer_settime(tid, TIMER_ABSTIME | TIMER_PRECISE, &its, NULL) != 0) {
            printf("[ctl_loop %s] TIMER_PRECISE refused: %s\n", label, strerror(errno));
            return 1;
        }
    }

    long misses = 0, overruns = 0, recorded = 0;
    int64_t prev = 0, first = 0, last = 0;
    volatile uint64_t work = 0;
    for (long i = 0; i <= n; i++) { /* one extra wake-up: the first only sets the reference */
        if (precise) {
            int sig = 0;
            sigwait(&set, &sig);
            int ov = timer_getoverrun(tid); /* periods whose signal was merged: each one is a miss */
            if (ov > 0) { overruns += ov; misses += ov; i += ov; if (i > n) break; }
        }
        int64_t release = start + (int64_t)i * PERIOD_NS;
        if (!precise) {
            struct timespec r = {(time_t)(release / 1000000000LL), (long)(release % 1000000000LL)};
            while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &r, NULL) == EINTR) {}
        }
        int64_t now = mono_ns(), l;
        if (precise) {
            /* jitter = how far this period deviates from 1 ms (immune to timer/clock drift) */
            if (!prev) { prev = first = now; continue; }
            int64_t d = now - prev;
            prev = last = now;
            l = d > PERIOD_NS ? d - PERIOD_NS : PERIOD_NS - d;
            if (d > 2 * PERIOD_NS) misses++; /* a whole period was skipped */
        } else {
            l = now - release; /* lateness against the absolute schedule */
            if (l > PERIOD_NS) misses++;
        }
        late[recorded++] = l;
        int64_t us = l / 1000;
        for (int b = 0; b < NBUCKET; b++) if (us <= edge_us[b]) { bucket[b]++; break; }
        for (int k = 0; k < 2000; k++) work += (uint64_t)k * (uint64_t)i; /* small control computation */
    }
    if (precise) timer_delete(tid);

    n = recorded;
    qsort(late, (size_t)n, sizeof(*late), cmp64);
    printf("[ctl_loop %s] mode=%s prio=%d policy=%s cycles=%ld misses(>1 period or merged)=%ld overruns=%ld\n", label,
           precise ? "TIMER_PRECISE" : "clock_nanosleep", sp.sched_priority,
           pol == SCHED_FIFO ? "FIFO" : (pol == SCHED_RR ? "RR" : "OTHER"), n + overruns, misses, overruns);
    if (precise && recorded > 1)
        printf("[ctl_loop %s] mean period=%.3f us (drift of the timer against CLOCK_MONOTONIC)\n", label,
               (double)(last - first) / (double)recorded / 1000.0);
    printf("[ctl_loop %s] %s us: p50=%lld p99=%lld p99.9=%lld max=%lld\n", label,
           precise ? "period jitter |T-1ms|" : "wake-up lateness",
           (long long)(late[n / 2] / 1000), (long long)(late[(long)(n * 0.99)] / 1000),
           (long long)(late[(long)(n * 0.999)] / 1000), (long long)(late[n - 1] / 1000));
    printf("[ctl_loop %s] histogram us: <=10:%ld <=25:%ld <=50:%ld <=100:%ld <=250:%ld <=500:%ld <=1000:%ld >1000:%ld\n",
           label, bucket[0], bucket[1], bucket[2], bucket[3], bucket[4], bucket[5], bucket[6], bucket[7]);
    free(late);
    return 0;
}
