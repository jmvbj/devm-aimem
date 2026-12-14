/* Why does a POSIX timer not fire on this QNX 8.0 guest? Try the variants, 200 ms each. */
#define _QNX_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/neutrino.h>
#include <time.h>

static void try_variant(const char *name, int reg, int flags, int absolute) {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGRTMIN);
    sigprocmask(SIG_BLOCK, &set, NULL);
    struct sigevent ev;
    SIGEV_SIGNAL_INIT(&ev, SIGRTMIN);
    int rr = 0;
    if (reg) rr = MsgRegisterEvent(&ev, _NTO_REGEVENT_ALLOW_SELF);
    timer_t t;
    if (timer_create(CLOCK_MONOTONIC, &ev, &t) != 0) {
        printf("%-34s timer_create FAILED %s\n", name, strerror(errno));
        return;
    }
    struct itimerspec its = {{0, 1000000}, {0, 5000000}}; /* first in 5 ms, then every 1 ms */
    if (absolute) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        now.tv_nsec += 5000000;
        if (now.tv_nsec >= 1000000000) { now.tv_sec++; now.tv_nsec -= 1000000000; }
        its.it_value = now;
    }
    int sr = timer_settime(t, flags | (absolute ? TIMER_ABSTIME : 0), &its, NULL);
    int got = 0;
    struct timespec to = {0, 200000000};
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        if (sigtimedwait(&set, NULL, &to) == SIGRTMIN) got++;
        else break;
        clock_gettime(CLOCK_MONOTONIC, &t1);
        if ((t1.tv_sec - t0.tv_sec) * 1000000000L + (t1.tv_nsec - t0.tv_nsec) > 200000000L) break;
        to.tv_nsec = 200000000;
    }
    printf("%-34s register=%d settime=%d(%s) fired=%d in ~200 ms\n", name, rr, sr, sr ? strerror(errno) : "-", got);
    timer_delete(t);
    if (reg) MsgUnregisterEvent(&ev);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    try_variant("A relative, no flags", 0, 0, 0);
    try_variant("B relative, TIMER_PRECISE", 0, TIMER_PRECISE, 0);
    try_variant("C absolute, TIMER_PRECISE", 0, TIMER_PRECISE, 1);
    try_variant("D registered, relative", 1, 0, 0);
    try_variant("E registered, abs, TIMER_PRECISE", 1, TIMER_PRECISE, 1);
    return 0;
}
