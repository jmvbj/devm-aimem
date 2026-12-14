/*
 * Pitfall 3 follow-up: do handles that are never used pile up?
 *   probe_handles limit                 RLIMIT_SHM_HANDLES_NP of this process
 *   probe_handles fill <max>            create NOFD handles for a living child that never maps them;
 *                                       report when creation fails, then kill the child and retry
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

static void show_limit(const char *who) {
    struct rlimit rl;
    if (getrlimit(RLIMIT_SHM_HANDLES_NP, &rl) == 0)
        printf("[%s] RLIMIT_SHM_HANDLES_NP cur=%lld max=%lld%s\n", who, (long long)rl.rlim_cur, (long long)rl.rlim_max,
               rl.rlim_cur == RLIM_INFINITY ? " (infinite)" : "");
    else
        printf("[%s] getrlimit: %s\n", who, strerror(errno));
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    show_limit("probe");
    if (argc < 2 || strcmp(argv[1], "fill")) return 0;
    long max = argc > 2 ? atol(argv[2]) : 100000;
    int fd = shm_open(SHM_ANON, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || shm_ctl(fd, SHMCTL_ANON, 0, 4096) != 0) { perror("shm"); return 1; }
    pid_t c = fork();
    if (c == 0) { pause(); _exit(0); }   /* alive, never maps anything */
    long n = 0;
    int e = 0;
    shm_handle_t h;
    for (; n < max; n++) {
        if (shm_create_handle(fd, c, O_RDONLY, &h, SHM_CREATE_HANDLE_OPT_NOFD) != 0) { e = errno; break; }
        if ((n + 1) % 5000 == 0) printf("  %ld unused handles outstanding for the living child\n", n + 1);
    }
    printf("[fill] created %ld handles for a living child before %s\n", n, e ? strerror(e) : "reaching the test maximum");
    kill(c, SIGKILL);
    waitpid(c, NULL, 0);
    pid_t c2 = fork();
    if (c2 == 0) { pause(); _exit(0); }
    long m = 0;
    for (; m < 1000; m++)
        if (shm_create_handle(fd, c2, O_RDONLY, &h, SHM_CREATE_HANDLE_OPT_NOFD) != 0) { e = errno; break; }
    printf("[fill] after the first child died: %ld of 1000 new handles created%s%s\n", m, m < 1000 ? " - stopped: " : "",
           m < 1000 ? strerror(e) : "");
    kill(c2, SIGKILL);
    waitpid(c2, NULL, 0);
    return 0;
}
