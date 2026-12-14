/* Handle mechanism diagnostic: same/cross process, NOFD or not, SUBRANGE or not */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static void rep(const char *tag, long rc) {
    int e = errno;
    int bad = (rc == -1 || rc == (long)MAP_FAILED);
    printf("  %-40s rc=%ld errno=%d(%s)\n", tag, rc, bad ? e : 0, bad ? strerror(e) : "-");
}

static void use_handle(const char *who, shm_handle_t h, pid_t creator, size_t len) {
    printf("[%s pid=%d] handle=0x%llx\n", who, (int)getpid(), (unsigned long long)h);
    errno = 0;
    int fd = shm_open_handle(h, O_RDONLY);
    rep("shm_open_handle(h,O_RDONLY)", fd);
    if (fd >= 0) {
        errno = 0;
        void *p = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, 0);
        rep("mmap(fd of opened handle)", (long)p);
        if (p != MAP_FAILED) printf("    data[0]=0x%02x\n", ((uint8_t *)p)[0]);
    }
    errno = 0;
    void *a = mmap_handle(NULL, len, PROT_READ, MAP_SHARED, h, 0);
    rep("mmap_handle(h,off=0)", (long)a);
    if (a != MAP_FAILED) printf("    data[0]=0x%02x\n", ((uint8_t *)a)[0]);
    pid_t c[3] = {0, getpid(), creator};
    const char *n[3] = {"mmap_handle_pid pid=0", "mmap_handle_pid pid=self", "mmap_handle_pid pid=creator"};
    for (int i = 0; i < 3; i++) {
        errno = 0;
        void *b = mmap_handle_pid(NULL, len, PROT_READ, MAP_SHARED, h, c[i], 0);
        rep(n[i], (long)b);
        if (b != MAP_FAILED) printf("    data[0]=0x%02x\n", ((uint8_t *)b)[0]);
    }
}

static int make_obj(void) {
    int fd = shm_open(SHM_ANON, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || shm_ctl(fd, SHMCTL_ANON | SHMCTL_REVOCABLE | SHMCTL_SEAL, 0, 8192) != 0) {
        perror("make_obj");
        return -1;
    }
    uint8_t *b = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (b == MAP_FAILED) {
        perror("mmap");
        return -1;
    }
    memset(b, 0xA5, 4096);
    memset(b + 4096, 0x5A, 4096);
    return fd;
}

int main(void) {
    int fd = make_obj();
    if (fd < 0) return 1;
    shm_handle_t h = 0;
    int rc;

    printf("== A: same-process, shm_create_handle(self, opt=0) ==\n");
    errno = 0;
    rc = shm_create_handle(fd, getpid(), O_RDONLY, &h, 0);
    rep("shm_create_handle(self,0)", rc);
    if (rc == 0) use_handle("A", h, getpid(), 8192);

    printf("== B: same-process, shm_create_handle(self, NOFD) ==\n");
    errno = 0;
    rc = shm_create_handle(fd, getpid(), O_RDONLY, &h, SHM_CREATE_HANDLE_OPT_NOFD);
    rep("shm_create_handle(self,NOFD)", rc);
    if (rc == 0) use_handle("B", h, getpid(), 8192);

    printf("== C: same-process, subrange(self, off=4096, opt=0) ==\n");
    errno = 0;
    rc = shm_create_subrange_handle(fd, getpid(), O_RDONLY, &h, 0, 4096, 4096);
    rep("subrange(self,0)", rc);
    if (rc == 0) use_handle("C", h, getpid(), 4096);

    printf("== E: same-process, NOFD|SUBRANGE off=4096 len=4096, MAP_HANDLE variants ==\n");
    errno = 0;
    rc = shm_create_subrange_handle(fd, getpid(), O_RDONLY, &h,
                                    SHM_CREATE_HANDLE_OPT_NOFD | SHM_CREATE_HANDLE_OPT_SUBRANGE, 4096, 4096);
    rep("subrange(self,NOFD|SUBRANGE)", rc);
    if (rc == 0) {
        pid_t pc[3] = {0, getpid(), getpid()};
        for (int i = 0; i < 2; i++) {
            errno = 0;
            void *m = mmap_handle(NULL, 4096, PROT_READ, MAP_SHARED | MAP_HANDLE, h, 0);
            rep("mmap_handle(MAP_SHARED|MAP_HANDLE)", (long)m);
            if (m != MAP_FAILED) printf("    data[0]=0x%02x (expect 0x5a)\n", ((uint8_t *)m)[0]);
            errno = 0;
            m = mmap_handle_pid(NULL, 4096, PROT_READ, MAP_SHARED | MAP_HANDLE, h, pc[i], 0);
            rep(i == 0 ? "mmap_handle_pid(HANDLE,pid=0)" : "mmap_handle_pid(HANDLE,pid=self)", (long)m);
            if (m != MAP_FAILED) printf("    data[0]=0x%02x (expect 0x5a)\n", ((uint8_t *)m)[0]);
        }
    }

    printf("== F: same-process, SUBRANGE only (no NOFD), open as fd, off=4096 ==\n");
    errno = 0;
    rc = shm_create_subrange_handle(fd, getpid(), O_RDONLY, &h, SHM_CREATE_HANDLE_OPT_SUBRANGE, 4096, 4096);
    rep("subrange(self,SUBRANGE)", rc);
    if (rc == 0) {
        errno = 0;
        int sfd = shm_open_handle(h, O_RDONLY);
        rep("shm_open_handle", sfd);
        if (sfd >= 0) {
            errno = 0;
            uint8_t *m = mmap(NULL, 4096, PROT_READ, MAP_SHARED, sfd, 0);
            rep("mmap(len 4096, off 0)", (long)m);
            if (m != MAP_FAILED) printf("    data[0]=0x%02x (expect 0x5a)\n", m[0]);
            errno = 0;
            m = mmap(NULL, 8192, PROT_READ, MAP_SHARED, sfd, 0);
            rep("mmap(len 8192) out-of-range", (long)m);
        }
    }

    printf("== D: cross-process fork, shm_create_handle(child, opt=0) ==\n");
    int p2c[2];
    if (pipe(p2c) != 0) return 1;
    pid_t child = fork();
    if (child == 0) {
        close(p2c[1]);
        shm_handle_t ch = 0;
        if (read(p2c[0], &ch, sizeof ch) != (ssize_t)sizeof ch) _exit(2);
        use_handle("D-child", ch, getppid(), 8192);
        _exit(0);
    }
    close(p2c[0]);
    errno = 0;
    rc = shm_create_handle(fd, child, O_RDONLY, &h, 0);
    rep("shm_create_handle(child,0)", rc);
    if (write(p2c[1], &h, sizeof h) != (ssize_t)sizeof h) return 1;
    int st = 0;
    waitpid(child, &st, 0);
    printf("== done ==\n");
    return 0;
}
