/*
 * Before fixing pitfall 3: (1) can a root server raise its own RLIMIT_SHM_HANDLES_NP?
 * (2) does shm_delete_handle() on an unused handle give the slot back? (3) what does it do on a used one?
 */
#define _QNX_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

static long fill(int fd, pid_t c, long max, shm_handle_t *keep, long nkeep) {
    shm_handle_t h;
    long n = 0;
    for (; n < max; n++) {
        if (shm_create_handle(fd, c, O_RDONLY, &h, SHM_CREATE_HANDLE_OPT_NOFD) != 0) break;
        if (n < nkeep) keep[n] = h;
    }
    return n;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    int fd = shm_open(SHM_ANON, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || shm_ctl(fd, SHMCTL_ANON, 0, 4096) != 0) { perror("shm"); return 1; }
    pid_t c = fork();
    if (c == 0) { pause(); _exit(0); }

    /* (2) delete unused handles: does the count go down? */
    static shm_handle_t keep[64];
    long a = fill(fd, c, 1000, keep, 64);
    int del_ok = 0, del_err = 0;
    for (int i = 0; i < 10; i++) { if (shm_delete_handle(keep[i]) == 0) del_ok++; else del_err = errno; }
    long b = fill(fd, c, 1000, keep, 0);
    printf("(2) at the limit after %ld handles; deleted 10 (ok=%d%s%s); then %ld more could be created\n", a, del_ok,
           del_err ? ", last error " : "", del_err ? strerror(del_err) : "", b);

    /* (1) raise the limit */
    struct rlimit rl = {4096, 4096};
    int sr = setrlimit(RLIMIT_SHM_HANDLES_NP, &rl);
    printf("(1) setrlimit(RLIMIT_SHM_HANDLES_NP, 4096) -> %s\n", sr ? strerror(errno) : "OK");
    long d = fill(fd, c, 5000, keep, 0);
    printf("    afterwards %ld more unused handles could be created\n", d);
    kill(c, SIGKILL);
    waitpid(c, NULL, 0);

    /* (3) delete a handle the client already used */
    int p2c[2], c2p[2];
    if (pipe(p2c) || pipe(c2p)) return 1;
    pid_t m = fork();
    if (m == 0) {
        shm_handle_t h;
        if (read(p2c[0], &h, sizeof(h)) != (ssize_t)sizeof(h)) _exit(2);
        void *p = mmap_handle_pid(NULL, 4096, PROT_READ, MAP_SHARED | MAP_HANDLE, h, getppid(), 0);
        int ok = p != MAP_FAILED;
        if (write(c2p[1], &ok, sizeof(ok)) != (ssize_t)sizeof(ok)) _exit(3);
        int go;
        if (read(p2c[0], &go, sizeof(go)) != (ssize_t)sizeof(go)) _exit(4);
        volatile char v = ((char *)p)[0];   /* still mapped after the server deleted the used handle? */
        (void)v;
        _exit(0);
    }
    shm_handle_t h;
    shm_create_handle(fd, m, O_RDONLY, &h, SHM_CREATE_HANDLE_OPT_NOFD);
    if (write(p2c[1], &h, sizeof(h)) != (ssize_t)sizeof(h)) return 1;
    int ok = 0;
    if (read(c2p[0], &ok, sizeof(ok)) != (ssize_t)sizeof(ok)) return 1;
    int dr = shm_delete_handle(h);
    int de = errno;
    int go = 1;
    if (write(p2c[1], &go, sizeof(go)) != (ssize_t)sizeof(go)) return 1;
    int st = 0;
    waitpid(m, &st, 0);
    printf("(3) client mapped=%d; shm_delete_handle(used) -> %s; client mapping afterwards: %s\n", ok,
           dr ? strerror(de) : "OK", WIFEXITED(st) && WEXITSTATUS(st) == 0 ? "still valid" : "BROKEN");
    return 0;
}
