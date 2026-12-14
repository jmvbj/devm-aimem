/*
 * aimem_demo: End-to-End Verification & Demo Harness for /dev/aimem
 * Modes:
 *   ./aimem_demo load <model_name> <file_path>
 *   ./aimem_demo verify_ro <model_name>
 *   ./aimem_demo low_hog <mb>          (run via: on -p 10r ./aimem_demo low_hog 64)
 *   ./aimem_demo safety_preempt <mb>   (run via: on -p 60f ./aimem_demo safety_preempt 48)
 */
#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "aimem_ioctl.h"

static volatile sig_atomic_t g_revoked_fault = 0;

static void fault_handler(int sig) {
    g_revoked_fault = sig;
    _exit(100 + sig);
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <load|verify_ro|low_hog|safety_preempt> ...\n", argv[0]);
        return 1;
    }

    int fd = open(AIMEM_DEVICE_PATH, O_RDWR);
    if (fd < 0) { perror("open /dev/aimem"); return 1; }

    if (strcmp(argv[1], "load") == 0 && (argc == 4 || argc == 6)) {
        aimem_register_model_t req = {0};
        strncpy(req.name, argv[2], sizeof(req.name) - 1);
        strncpy(req.file_path, argv[3], sizeof(req.file_path) - 1);
        if (argc == 6) {
            req.tier = (uint32_t)strtoul(argv[4], NULL, 10);
            req.workspace_bytes = strtoull(argv[5], NULL, 10) * 1024ULL * 1024ULL;
        }
        int rc = devctl(fd, DCMD_AIMEM_REGISTER_MODEL, &req, sizeof(req), NULL);
        if (rc != EOK) { fprintf(stderr, "REGISTER failed: %s\n", strerror(rc)); return 1; }
        printf("[PASS] Model '%s' sealed in vault: id=%u size=%llu hash=0x%016llX\n",
               req.name, req.model_id, (unsigned long long)req.size_bytes, (unsigned long long)req.fnv1a_checksum);
    } else if (strcmp(argv[1], "verify_ro") == 0 && argc == 3) {
        aimem_map_weights_t req = {0};
        strncpy(req.name, argv[2], sizeof(req.name) - 1);
        int rc = devctl(fd, DCMD_AIMEM_MAP_WEIGHTS, &req, sizeof(req), NULL);
        if (rc != EOK) { fprintf(stderr, "MAP_WEIGHTS failed: %s\n", strerror(rc)); return 1; }

        void *rw_attempt = mmap_handle_pid(NULL, req.size_bytes, PROT_READ | PROT_WRITE,
                                           MAP_SHARED | MAP_HANDLE, req.handle, (pid_t)req.server_pid, 0);
        printf("[%s] PROT_WRITE attempt blocked (ptr=%p errno=%d)\n",
               rw_attempt == MAP_FAILED ? "PASS" : "FAIL", rw_attempt, errno);

        /* Request fresh single-use handle for legitimate RO mapping */
        rc = devctl(fd, DCMD_AIMEM_MAP_WEIGHTS, &req, sizeof(req), NULL);
        if (rc != EOK) return 1;
        uint8_t *ro = mmap_handle_pid(NULL, req.size_bytes, PROT_READ,
                                      MAP_SHARED | MAP_HANDLE, req.handle, (pid_t)req.server_pid, 0);
        if (ro == MAP_FAILED) { perror("mmap_handle_pid RO"); return 1; }
        printf("[PASS] Zero-copy RO weight mapped at %p (first byte=0x%02X)\n", (void *)ro, ro[0]);
        munmap(ro, req.size_bytes);
    } else if (strcmp(argv[1], "low_hog") == 0 && (argc == 3 || argc == 4)) {
        uint64_t mb = strtoull(argv[2], NULL, 10);
        aimem_alloc_arena_t req = {0};
        req.req_bytes = mb * 1024ULL * 1024ULL;
        if (argc == 4) req.model_id = (uint32_t)strtoul(argv[3], NULL, 10);
        int rc = devctl(fd, DCMD_AIMEM_ALLOC_ARENA, &req, sizeof(req), NULL);
        if (rc != EOK) { fprintf(stderr, "low_hog ALLOC failed: %s\n", strerror(rc)); return 2; }

        uint8_t *buf = mmap_handle_pid(NULL, req.granted_bytes, PROT_READ | PROT_WRITE,
                                       MAP_SHARED | MAP_HANDLE, req.handle, (pid_t)req.server_pid, 0);
        if (buf == MAP_FAILED) { perror("mmap_handle_pid"); return 1; }
        printf("[LOW-LLM PID=%d] Holding %llu MB KV-Cache arena=%u (tier=%u). Touching memory...\n",
               (int)getpid(), (unsigned long long)mb, req.arena_id, req.tier);
        fflush(stdout);

        signal(SIGSEGV, fault_handler);
        signal(SIGBUS, fault_handler);
        while (1) {
            buf[0] ^= 0x01;
            usleep(50000);
        }
    } else if (strcmp(argv[1], "safety_preempt") == 0 && (argc == 3 || argc == 4)) {
        uint64_t mb = strtoull(argv[2], NULL, 10);
        aimem_alloc_arena_t req = {0};
        req.req_bytes = mb * 1024ULL * 1024ULL;
        if (argc == 4) req.model_id = (uint32_t)strtoul(argv[3], NULL, 10);
        req.flags = AIMEM_ALLOC_ALLOW_PREEMPT;
        int rc = devctl(fd, DCMD_AIMEM_ALLOC_ARENA, &req, sizeof(req), NULL);
        if (rc != EOK) { fprintf(stderr, "safety_preempt ALLOC failed: %s\n", strerror(rc)); return 1; }
        printf("[PASS][SAFETY-AI PID=%d] Granted %llu MB (tier=%u, revoked_victims=%u)\n",
               (int)getpid(), (unsigned long long)mb, req.tier, req.revoked_victims);
    }
    close(fd);
    return 0;
}
