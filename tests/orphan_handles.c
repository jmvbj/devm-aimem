/*
 * Pitfall 3 against the driver: a client asks for blocks (the driver creates one handle per block for it)
 * and exits without mapping them. Repeat. Afterwards a normal client must still be served.
 *   orphan_handles <rounds> <blocks_per_round>
 *   orphan_handles hoard <requests> <blocks> <hold_s>   stay alive, never map, keep asking
 *   orphan_handles hoardw <conns> <requests_per_conn> <model> <hold_s>   weight lookups, never mapped
 *                  (weights use the mmap protocol: a lookup creates nothing in the driver)
 *   orphan_handles churn <rounds> <blocks>   one live connection: ALLOC blocks, never map, FREE; repeat.
 *                  Each round leaves <blocks> unused block handles behind unless the driver's revoke on
 *                  FREE gives their slots back; rounds x blocks is chosen above the driver's handle limit.
 */
#define _QNX_SOURCE
#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "aimem_proto.h"

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc == 6 && !strcmp(argv[1], "hoardw")) {
        int conns = atoi(argv[2]), req = atoi(argv[3]), granted = 0, refused = 0, other = 0;
        for (int c = 0; c < conns; c++) {
            int fd = open(AIMEM_DEVICE_PATH, O_RDWR);
            if (fd < 0) { other++; continue; }
            for (int i = 0; i < req; i++) {
                aimem_map_weights_t r;
                memset(&r, 0, sizeof(r));
                snprintf(r.name, sizeof(r.name), "%s", argv[4]);
                int rc = devctl(fd, DCMD_AIMEM_MAP_WEIGHTS, &r, sizeof(r), NULL);
                if (rc == EOK) granted++;
                else if (rc == EAGAIN) refused++;
                else other++;
            }
        }
        printf("[hoardw pid %d] %d connections x %d requests: %d lookups granted, %d refused (EAGAIN), %d other errors\n",
               (int)getpid(), conns, req, granted, refused, other);
        sleep((unsigned)atoi(argv[5]));
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "churn")) {
        int fd = open(AIMEM_DEVICE_PATH, O_RDWR);
        if (fd < 0) { perror("open"); return 1; }
        int rounds = atoi(argv[2]), blk = atoi(argv[3]), ok = 0, rc = EOK;
        for (int i = 0; i < rounds; i++) {
            aimem_arena_op_t op;
            memset(&op, 0, sizeof(op));
            op.add_blocks = (uint32_t)blk;
            rc = devctl(fd, DCMD_AIMEM_ARENA_ALLOC, &op, sizeof(op), NULL);
            if (rc != EOK) { printf("[churn] round %d ALLOC refused: %s\n", i + 1, strerror(rc)); break; }
            aimem_arena_free_t fr = {op.arena_id, 0};
            rc = devctl(fd, DCMD_AIMEM_ARENA_FREE, &fr, sizeof(fr), NULL);
            if (rc != EOK) { printf("[churn] round %d FREE failed: %s\n", i + 1, strerror(rc)); break; }
            ok++;
        }
        printf("[churn pid %d] %d of %d rounds ok, %d block handles issued and never used\n", (int)getpid(), ok,
               rounds, ok * blk);
        close(fd);
        return ok == rounds ? 0 : 1;
    }
    if (argc == 5 && !strcmp(argv[1], "hoard")) {
        int fd = open(AIMEM_DEVICE_PATH, O_RDWR);
        if (fd < 0) { perror("open"); return 1; }
        int req = atoi(argv[2]), blk = atoi(argv[3]), ok = 0;
        for (int i = 0; i < req; i++) {
            aimem_arena_op_t op;
            memset(&op, 0, sizeof(op));
            op.add_blocks = (uint32_t)blk;
            int rc = devctl(fd, DCMD_AIMEM_ARENA_ALLOC, &op, sizeof(op), NULL);
            if (rc == EOK) ok++;
            else { printf("[hoard] request %d refused: %s\n", i + 1, strerror(rc)); break; }
        }
        printf("[hoard pid %d] %d requests granted = %d handles issued to me, none used; holding %s s\n",
               (int)getpid(), ok, ok * blk, argv[4]);
        sleep((unsigned)atoi(argv[4]));
        return 0;
    }
    int rounds = argc > 1 ? atoi(argv[1]) : 1000;
    int nb = argc > 2 ? atoi(argv[2]) : 4;
    int fail = 0;
    for (int r = 0; r < rounds; r++) {
        pid_t c = fork();
        if (c == 0) {
            int fd = open(AIMEM_DEVICE_PATH, O_RDWR);
            if (fd < 0) _exit(10);
            aimem_arena_op_t op;
            memset(&op, 0, sizeof(op));
            op.add_blocks = (uint32_t)nb;
            int rc = devctl(fd, DCMD_AIMEM_ARENA_ALLOC, &op, sizeof(op), NULL);
            _exit(rc == EOK ? 0 : 20 + (rc & 0x3f));   /* never maps the handles, never closes: just dies */
        }
        int st = 0;
        waitpid(c, &st, 0);
        if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
            fail++;
            if (fail <= 5) printf("round %d: child status %d\n", r, WIFEXITED(st) ? WEXITSTATUS(st) : -1);
        }
        if ((r + 1) % 500 == 0) printf("  %d rounds, %d unused handles left behind so far, %d failed rounds\n", r + 1, (r + 1 - fail) * nb, fail);
    }
    printf("[orphan] %d rounds x %d blocks: %d rounds failed\n", rounds, nb, fail);
    return fail ? 1 : 0;
}
