/*
 * X8 gate probe: can PCI BAR memory (QEMU ivshmem-plain, 1af4:1110, BAR2) back a revocable shm
 * block that is handed to another process and taken back, like a system-RAM block?
 */
#define _QNX_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/wait.h>
#include <unistd.h>
#include <pci/pci.h>

#define BLK (2u * 1024u * 1024u)

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("start\n");
    /* x86: libpci touches configuration I/O ports; without I/O privilege the process faults */
    if (ThreadCtl(_NTO_TCTL_IO_LEVEL, (void *)_NTO_IO_LEVEL_1) == -1) printf("ThreadCtl(IO_LEVEL): %s\n", strerror(errno));
    pci_bdf_t bdf = pci_device_find(0, 0x1af4, 0x1110, PCI_CCODE_ANY);
    if (bdf == PCI_BDF_NONE) { printf("ivshmem device 1af4:1110 not found\n"); return 1; }
    pci_err_t err = PCI_ERR_OK;
    pci_devhdl_t hdl = pci_device_attach(bdf, pci_attachFlags_EXCLUSIVE_OWNER, &err);
    if (!hdl) { printf("pci_device_attach failed: %d\n", (int)err); return 1; }
    pci_ba_t ba[7];
    int_t nba = 7;
    err = pci_device_read_ba(hdl, &nba, ba, pci_reqType_e_UNSPECIFIED);
    if (err != PCI_ERR_OK) { printf("pci_device_read_ba failed: %d\n", (int)err); return 1; }
    uint64_t bar2 = 0, bar2_size = 0;
    for (int i = 0; i < nba; i++) {
        printf("BAR%d addr=0x%llx size=%llu KiB\n", ba[i].bar_num, (unsigned long long)ba[i].addr,
               (unsigned long long)(ba[i].size >> 10));
        if (ba[i].bar_num == 2) { bar2 = ba[i].addr; bar2_size = ba[i].size; }
    }
    if (!bar2 || bar2_size < 2 * BLK) { printf("no usable BAR2\n"); return 1; }

    /* the gate: a revocable, sealed shm object over BAR2 physical pages */
    static const struct { int f; const char *n; } combos[] = {
        {SHMCTL_PHYS | SHMCTL_REVOCABLE | SHMCTL_SEAL, "PHYS|REVOCABLE|SEAL"},
        {SHMCTL_PHYS | SHMCTL_REVOCABLE, "PHYS|REVOCABLE"},
        {SHMCTL_PHYS, "PHYS"},
    };
    int fd = -1, used = -1;
    for (unsigned i = 0; i < 3 && fd < 0; i++) {
        int f = shm_open(SHM_ANON, O_RDWR | O_CREAT | O_TRUNC, 0600);
        if (shm_ctl(f, combos[i].f, bar2 + BLK, BLK) == 0) { fd = f; used = (int)i; }
        else { printf("shm_ctl(%s, BAR2+2MiB, 2 MiB) -> %s\n", combos[i].n, strerror(errno)); close(f); }
    }
    if (fd < 0) { printf("RESULT: GATE FAILED (no shm object over BAR memory)\n"); return 1; }
    printf("shm_ctl(%s, BAR2+2MiB, 2 MiB) OK\n", combos[used].n);

    uint8_t *p = mmap(NULL, BLK, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) { printf("mmap: %s\n", strerror(errno)); return 1; }
    memcpy(p, "AIMEM-PCIBAR-BLOCK", 18);
    memset(p + 4096, 0x3C, 4096);
    msync(p, BLK, MS_SYNC);

    int p2c[2], c2p[2];
    if (pipe(p2c) || pipe(c2p)) return 1;
    pid_t c = fork();
    if (c == 0) {
        shm_handle_t h;
        if (read(p2c[0], &h, sizeof(h)) != (ssize_t)sizeof(h)) _exit(2);
        uint8_t *q = mmap_handle_pid(NULL, BLK, PROT_READ, MAP_SHARED | MAP_HANDLE, h, getppid(), 0);
        int ok = q != MAP_FAILED && !memcmp(q, "AIMEM-PCIBAR-BLOCK", 18) && q[4096] == 0x3C;
        printf("child: map BAR block via handle: %s\n", ok ? "OK, data matches" : (q == MAP_FAILED ? strerror(errno) : "MISMATCH"));
        if (write(c2p[1], &ok, sizeof(ok)) != (ssize_t)sizeof(ok)) _exit(3);
        int go;
        if (read(p2c[0], &go, sizeof(go)) != (ssize_t)sizeof(go)) _exit(4);
        volatile uint8_t v = q[0];
        (void)v;
        _exit(0);
    }
    shm_handle_t h;
    if (shm_create_handle(fd, c, O_RDONLY, &h, SHM_CREATE_HANDLE_OPT_NOFD) != 0) {
        printf("shm_create_handle: %s\n", strerror(errno));
        kill(c, SIGKILL);
        return 1;
    }
    if (write(p2c[1], &h, sizeof(h)) != (ssize_t)sizeof(h)) return 1;
    int ok = 0;
    if (read(c2p[0], &ok, sizeof(ok)) != (ssize_t)sizeof(ok)) return 1;
    int rr = shm_revoke(fd, c);
    printf("shm_revoke -> %s\n", rr ? strerror(errno) : "OK");
    int go = 1;
    if (write(p2c[1], &go, sizeof(go)) != (ssize_t)sizeof(go)) return 1;
    int st = 0;
    waitpid(c, &st, 0);
    int revoked = WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV;
    printf("child after revoke: %s\n", revoked ? "SIGSEGV (revoked)" : "NOT revoked");
    printf("RESULT: %s\n", ok && rr == 0 && revoked ? "GATE PASSED" : "GATE FAILED");
    munmap(p, BLK);
    close(fd);
    pci_device_detach(hdl);
    return 0;
}
