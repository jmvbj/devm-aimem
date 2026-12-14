/*
 * Step 1 Verification Probe for QNX 8.0 Secure Shared Memory Primitives
 * Verifies: SHM_ANON, SHMCTL_REVOCABLE, SHMCTL_SEAL, shm_create_subrange_handle,
 *           SHM_CREATE_HANDLE_OPT_NOFD, mmap_handle_pid, and shm_revoke().
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static int check(const char *name, int cond) {
    printf("[%s] %s\n", cond ? "PASS" : "FAIL", name);
    return cond ? 0 : 1;
}

int main(void) {
    int failures = 0;
    const size_t total_sz = 2 * 4096; /* 2 pages */
    printf("=== QNX 8.0 Secure SHM API Probe (PID=%d) ===\n", (int)getpid());

    int fd = shm_open(SHM_ANON, O_RDWR | O_CREAT | O_TRUNC, 0600);
    failures += check("shm_open(SHM_ANON)", fd >= 0);
    if (fd < 0) {
        perror("shm_open");
        return 1;
    }

    /* Try allocating + marking revocable + sealing in shm_ctl */
    int rc = shm_ctl(fd, SHMCTL_ANON | SHMCTL_REVOCABLE | SHMCTL_SEAL, 0, total_sz);
    if (rc != 0) {
        printf("[INFO] combined shm_ctl failed (errno=%d: %s), testing ftruncate + separate shm_ctl...\n",
               errno, strerror(errno));
        close(fd);
        fd = shm_open(SHM_ANON, O_RDWR | O_CREAT | O_TRUNC, 0600);
        rc = ftruncate(fd, (off_t)total_sz);
        if (rc == 0) {
            rc = shm_ctl(fd, SHMCTL_REVOCABLE | SHMCTL_SEAL, 0, 0);
        }
    }
    failures += check("shm_ctl(REVOCABLE | SEAL)", rc == 0);
    if (rc != 0) {
        perror("shm_ctl");
        return 1;
    }

    /* Verify secondary shm_ctl is blocked by SHMCTL_SEAL */
    int seal_test = shm_ctl(fd, SHMCTL_ANON, 0, total_sz);
    failures += check("SHMCTL_SEAL blocks layout mutation (EPERM)", seal_test == -1 && errno == EPERM);

    /* Creator writes recognizable pattern to page 0 and page 1 */
    uint8_t *base = mmap(NULL, total_sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    failures += check("creator mmap(MAP_SHARED)", base != MAP_FAILED);
    if (base == MAP_FAILED) return 1;
    memset(base, 0xA5, 4096);
    memset(base + 4096, 0x5A, 4096);

    /* Fork child to verify subrange RO handle + NOFD + revoke */
    int p2c[2], c2p[2];
    if (pipe(p2c) != 0 || pipe(c2p) != 0) return 1;

    pid_t child = fork();
    if (child == 0) {
        close(p2c[1]);
        close(c2p[0]);
        shm_handle_t h = 0;
        pid_t parent_pid = getppid();
        if (read(p2c[0], &h, sizeof(h)) != (ssize_t)sizeof(h)) _exit(2);

        /* Map page 1 subrange read-only (MAP_HANDLE required). Try pid=creator first, then mmap_handle. */
        errno = 0;
        uint8_t *ro = mmap_handle_pid(NULL, 4096, PROT_READ, MAP_SHARED | MAP_HANDLE, h, parent_pid, 0);
        fprintf(stderr, "[DIAG] mmap_handle_pid(MAP_HANDLE,pid=creator) ro=%p errno=%d(%s)\n", (void *)ro, errno, strerror(errno));
        if (ro == MAP_FAILED) {
            errno = 0;
            ro = mmap_handle(NULL, 4096, PROT_READ, MAP_SHARED | MAP_HANDLE, h, 0);
            fprintf(stderr, "[DIAG] fallback mmap_handle(MAP_HANDLE) ro=%p errno=%d(%s)\n", (void *)ro, errno, strerror(errno));
        }
        /* Verify NOFD rejects shm_open_handle */
        int bad_fd = shm_open_handle(h, O_RDONLY);
        int nofd_errno = errno;
        int nofd_ok = (bad_fd == -1);
        fprintf(stderr, "[DIAG] shm_open_handle ret=%d errno=%d(%s)\n", bad_fd, nofd_errno, strerror(nofd_errno));

        int map_ok = (ro != MAP_FAILED && ro[0] == 0x5A && ro[4095] == 0x5A);
        if (ro != MAP_FAILED) fprintf(stderr, "[DIAG] ro[0]=0x%02x ro[4095]=0x%02x\n", ro[0], ro[4095]);

        int report = (nofd_ok && map_ok) ? 1 : 0;
        (void)write(c2p[1], &report, sizeof(report));

        /* Wait for parent to call shm_revoke(), then touch page -> expect SIGSEGV/SIGBUS */
        int go = 0;
        if (read(p2c[0], &go, sizeof(go)) != (ssize_t)sizeof(go)) _exit(3);
        volatile uint8_t v = ro[0];
        (void)v;
        _exit(0); /* Should NOT reach here after shm_revoke! */
    }

    close(p2c[0]);
    close(c2p[1]);

    shm_handle_t sub_h = 0;
    rc = shm_create_subrange_handle(fd, child, O_RDONLY, &sub_h,
                                    SHM_CREATE_HANDLE_OPT_NOFD | SHM_CREATE_HANDLE_OPT_SUBRANGE, 4096, 4096);
    fprintf(stderr, "[DIAG] parent rc=%d errno=%d handle=0x%llx child=%d\n", rc, errno, (unsigned long long)sub_h, (int)child);
    failures += check("shm_create_subrange_handle(O_RDONLY, NOFD, off=4096)", rc == 0);
    if (rc != 0) {
        perror("shm_create_subrange_handle");
        kill(child, SIGKILL);
        return 1;
    }

    (void)write(p2c[1], &sub_h, sizeof(sub_h));
    int child_report = 0;
    (void)read(c2p[0], &child_report, sizeof(child_report));
    failures += check("child NOFD enforcement + mmap_handle_pid subrange data match", child_report == 1);

    /* Revoke child mapping */
    rc = shm_revoke(fd, child);
    failures += check("shm_revoke(fd, child_pid)", rc == 0);

    int go = 1;
    (void)write(p2c[1], &go, sizeof(go));

    int status = 0;
    waitpid(child, &status, 0);
    int killed_by_fault = WIFSIGNALED(status) && (WTERMSIG(status) == SIGSEGV || WTERMSIG(status) == SIGBUS);
    printf("[INFO] Post-revoke child exit status: signaled=%d sig=%d\n",
           WIFSIGNALED(status), WIFSIGNALED(status) ? WTERMSIG(status) : 0);
    failures += check("post-revoke memory access blocked by MMU fault (SIGSEGV/SIGBUS)", killed_by_fault);

    munmap(base, total_sz);
    close(fd);
    printf("=== Probe Finished: %s (failures=%d) ===\n", failures == 0 ? "ALL PASS" : "FAILED", failures);
    return failures == 0 ? 0 : 1;
}
