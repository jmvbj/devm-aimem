/*
 * aimemctl - administration tool for /dev/aimem
 *
 *   aimemctl status                         human-readable state (same as cat /dev/aimem)
 *   aimemctl stats                          counters, one key=value per line (for scripts)
 *   aimemctl load <name> <file> <safety|background> [workspace_mb]
 *   aimemctl revoke <pid>                   take back every block held by <pid> (loader uid only)
 *   aimemctl recovery [clear-unattributed|ack]   query restart recovery / clear unattributed usage / acknowledge the journal-loss warning
 */
#define _QNX_SOURCE
#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "aimem.h"
#include "aimem_proto.h"

static int usage(void) {
    fprintf(stderr,
            "usage: aimemctl status\n"
            "       aimemctl stats\n"
            "       aimemctl load <name> <file> <safety|background> [workspace_mb]\n"
            "       aimemctl revoke <pid>\n"
            "       aimemctl recovery                       query restart-recovery state\n"
            "       aimemctl recovery clear-unattributed    clear unattributed legacy usage (loader uid only)\n"
            "       aimemctl recovery ack                   acknowledge journal-lost alarm (loader uid only)\n"
            "       aimemctl json                           one JSON snapshot\n"
            "       aimemctl watch <interval_ms> [count]    one JSON line per interval\n");
    return 2;
}

static int open_dev(void) {
    int fd = open(AIMEM_DEVICE_PATH, O_RDWR);
    if (fd < 0) fprintf(stderr, "aimemctl: cannot open %s: %s\n", AIMEM_DEVICE_PATH, strerror(errno));
    return fd;
}

static int cmd_stats(void) {
    int fd = open_dev();
    if (fd < 0) return 1;
    aimem_stats_t s;
    int rc = devctl(fd, DCMD_AIMEM_GET_STATS, &s, sizeof(s), NULL);
    close(fd);
    if (rc != EOK) { fprintf(stderr, "aimemctl: stats: %s\n", strerror(rc)); return 1; }
    printf("abi_version=0x%08x\nactive_models=%u\nactive_arenas=%u\npending_requests=%u\n", s.abi_version,
           s.active_models, s.active_arenas, s.pending_requests);
    printf("block_bytes=%llu\nvault_capacity_bytes=%llu\nvault_used_bytes=%llu\n", (unsigned long long)s.block_bytes,
           (unsigned long long)s.vault_capacity_bytes, (unsigned long long)s.vault_used_bytes);
    printf("pool_capacity_bytes=%llu\nsafety_reserved_bytes=%llu\nsafety_committed_bytes=%llu\n",
           (unsigned long long)s.pool_capacity_bytes, (unsigned long long)s.safety_reserved_bytes,
           (unsigned long long)s.safety_committed_bytes);
    printf("used_safety_bytes=%llu\nused_background_bytes=%llu\n", (unsigned long long)s.used_safety_bytes,
           (unsigned long long)s.used_background_bytes);
    printf("total_notified=%llu\ntotal_yielded_blocks=%llu\ntotal_forced_blocks=%llu\n",
           (unsigned long long)s.total_notified, (unsigned long long)s.total_yielded_blocks,
           (unsigned long long)s.total_forced_blocks);
    printf("total_ocb_reclaims=%llu\ntotal_oom_rejects=%llu\ntotal_denied=%llu\n",
           (unsigned long long)s.total_ocb_reclaims, (unsigned long long)s.total_oom_rejects,
           (unsigned long long)s.total_denied);
    return 0;
}

static void json_str(const char *s) {
    putchar('"');
    for (; *s; s++) {
        if (*s == '"' || *s == '\\') printf("\\%c", *s);
        else if ((unsigned char)*s < 0x20) printf("\\u%04x", (unsigned char)*s);
        else putchar(*s);
    }
    putchar('"');
}

/* One JSON object on one line. Returns 0 or errno. */
static int print_json(int fd) {
    static aimem_list_t l;
    aimem_stats_t s;
    int rc = devctl(fd, DCMD_AIMEM_GET_STATS, &s, sizeof(s), NULL);
    if (rc == EOK) rc = devctl(fd, DCMD_AIMEM_LIST, &l, sizeof(l), NULL);
    if (rc != EOK) return rc;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    printf("{\"t_ms\":%llu,\"pool\":{\"total\":%llu,\"safety_reserved\":%llu,\"used_safety\":%llu,"
           "\"used_background\":%llu,\"block\":%llu},",
           (unsigned long long)ts.tv_sec * 1000ULL + (unsigned long long)ts.tv_nsec / 1000000ULL,
           (unsigned long long)s.pool_capacity_bytes, (unsigned long long)s.safety_reserved_bytes,
           (unsigned long long)s.used_safety_bytes, (unsigned long long)s.used_background_bytes,
           (unsigned long long)s.block_bytes);
    static const char *lvn[] = {"normal", "elevated", "critical"};
    printf("\"level\":\"%s\",", s.pressure_level < 3 ? lvn[s.pressure_level] : "?");
    printf("\"vault\":{\"capacity\":%llu,\"used\":%llu},", (unsigned long long)s.vault_capacity_bytes,
           (unsigned long long)s.vault_used_bytes);
    printf("\"events\":{\"notified\":%llu,\"yielded_blocks\":%llu,\"forced_blocks\":%llu,\"ocb_reclaims\":%llu,"
           "\"oom\":%llu,\"denied\":%llu,\"held\":%u},",
           (unsigned long long)s.total_notified, (unsigned long long)s.total_yielded_blocks,
           (unsigned long long)s.total_forced_blocks, (unsigned long long)s.total_ocb_reclaims,
           (unsigned long long)s.total_oom_rejects, (unsigned long long)s.total_denied, s.pending_requests);
    printf("\"entries\":[");
    for (uint32_t i = 0; i < l.nmodels; i++) {
        aimem_model_info_t *m = &l.model[i];
        printf("%s{\"id\":%u,\"name\":", i ? "," : "", m->id);
        json_str(m->name);
        printf(",\"kind\":\"%s\",\"tier\":\"%s\",\"restricted\":%s,\"size\":%llu,\"ws_reserved\":%llu,"
               "\"ws_used\":%llu,\"ready_blocks\":%u}",
               m->kind == AIMEM_KIND_ASSET ? "asset" : "model",
               m->kind == AIMEM_KIND_ASSET ? "-" : (m->tier ? "safety" : "background"),
               m->restricted ? "true" : "false", (unsigned long long)m->size_bytes,
               (unsigned long long)m->ws_reserved_bytes, (unsigned long long)m->ws_used_bytes, m->ready_blocks);
    }
    printf("],\"arenas\":[");
    for (uint32_t i = 0; i < l.narenas; i++) {
        aimem_arena_info_t *a = &l.arena[i];
        printf("%s{\"id\":%u,\"pid\":%d,\"tier\":\"%s\",\"prio\":%u,\"blocks\":%u,\"target\":%u,\"model_id\":%u}",
               i ? "," : "", a->id, a->pid, a->tier ? "safety" : "background", a->prio, a->nblocks,
               a->target_blocks, a->model_id);
    }
    printf("]}\n");
    fflush(stdout);
    return 0;
}

static int cmd_json(int argc, char **argv) {
    long interval = 0, count = 1;
    if (argc >= 3) {
        char *e = NULL;
        interval = strtol(argv[2], &e, 10);
        if (*argv[2] == '\0' || *e || interval < 10) return usage();
        count = argc >= 4 ? strtol(argv[3], NULL, 10) : -1; /* -1: forever */
    }
    int fd = open_dev();
    if (fd < 0) return 1;
    for (long i = 0; count < 0 || i < count; i++) {
        int rc = print_json(fd);
        if (rc != 0) { fprintf(stderr, "aimemctl: %s\n", strerror(rc)); close(fd); return 1; }
        if (interval) usleep((useconds_t)interval * 1000);
    }
    close(fd);
    return 0;
}

static int cmd_load(int argc, char **argv) {
    if (argc < 5 || argc > 6) return usage();
    uint32_t tier;
    if (!strcmp(argv[4], "safety")) tier = AIMEM_TIER_SAFETY;
    else if (!strcmp(argv[4], "background")) tier = AIMEM_TIER_BACKGROUND;
    else return usage();
    char *end = NULL;
    unsigned long long ws = argc == 6 ? strtoull(argv[5], &end, 10) : 0;
    if (argc == 6 && (*argv[5] == '\0' || *end != '\0')) return usage();
    aimem_t *s = aimem_open();
    if (!s) { fprintf(stderr, "aimemctl: %s\n", strerror(errno)); return 1; }
    uint32_t id = 0;
    uint64_t sum = 0;
    int rc = aimem_register_model(s, argv[2], argv[3], tier, (size_t)(ws << 20), &id, &sum);
    aimem_close(s);
    if (rc) { fprintf(stderr, "aimemctl: load %s: %s\n", argv[2], strerror(rc)); return 1; }
    printf("loaded %s id=%u tier=%s workspace=%llu MiB fnv1a64=0x%016llx\n", argv[2], id, argv[4], ws,
           (unsigned long long)sum);
    return 0;
}

static int cmd_revoke(int argc, char **argv) {
    if (argc != 3) return usage();
    char *end = NULL;
    long pid = strtol(argv[2], &end, 10);
    if (*argv[2] == '\0' || *end != '\0' || pid <= 0) return usage();
    int fd = open_dev();
    if (fd < 0) return 1;
    aimem_revoke_pid_t r;
    memset(&r, 0, sizeof(r));
    r.target_pid = (int32_t)pid;
    int rc = devctl(fd, DCMD_AIMEM_REVOKE_PID, &r, sizeof(r), NULL);
    close(fd);
    if (rc != EOK) { fprintf(stderr, "aimemctl: revoke %ld: %s\n", pid, strerror(rc)); return 1; }
    printf("revoked %u blocks (%llu MiB) from pid %ld\n", r.revoked_blocks,
           (unsigned long long)(r.reclaimed_bytes >> 20), pid);
    return 0;
}

/* Restart recovery: query (no argument), clear-unattributed (op 1), ack (op 2). Returns 1 on failure, 2 on a bad argument. */
static int cmd_recovery(int argc, char **argv) {
    uint32_t op = AIMEM_RECOVERY_QUERY;
    const char *what = "recovery";
    if (argc == 3) {
        if (!strcmp(argv[2], "clear-unattributed")) { op = AIMEM_RECOVERY_CLEAR; what = "recovery clear-unattributed"; }
        else if (!strcmp(argv[2], "ack")) { op = AIMEM_RECOVERY_ACK; what = "recovery ack"; }
        else return usage();
    } else if (argc != 2) {
        return usage();
    }
    int fd = open_dev();
    if (fd < 0) return 1;
    aimem_recovery_t r;
    memset(&r, 0, sizeof(r));
    r.op = op;
    int rc = devctl(fd, DCMD_AIMEM_RECOVERY, &r, sizeof(r), NULL);
    close(fd);
    if (rc != EOK) {
        if (rc == EACCES)
            fprintf(stderr, "aimemctl: %s: permission denied (EACCES); this operation is restricted to a loader uid\n", what);
        else
            fprintf(stderr, "aimemctl: %s: errno=%d (%s)\n", what, rc, strerror(rc));
        return 1;
    }
    printf("holders=%u\n", r.holders);
    printf("legacy_bytes_background=%llu\nlegacy_bytes_safety=%llu\n", (unsigned long long)r.legacy_bytes[0],
           (unsigned long long)r.legacy_bytes[1]);
    printf("unattributed_background=%llu\nunattributed_safety=%llu\n", (unsigned long long)r.unattributed[0],
           (unsigned long long)r.unattributed[1]);
    printf("cleared=%llu\nkilled=%llu\n", (unsigned long long)r.cleared, (unsigned long long)r.killed);
    printf("journal_lost=%u\nlost_unacked=%u\n", r.journal_lost, r.lost_unacked);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) return usage();
    if (!strcmp(argv[1], "recovery")) return cmd_recovery(argc, argv);
    if (!strcmp(argv[1], "status")) {
        static char buf[8192];
        int rc = aimem_status(buf, sizeof(buf));
        if (rc) { fprintf(stderr, "aimemctl: %s\n", strerror(rc)); return 1; }
        fputs(buf, stdout);
        return 0;
    }
    if (!strcmp(argv[1], "stats")) return cmd_stats();
    if (!strcmp(argv[1], "load")) return cmd_load(argc, argv);
    if (!strcmp(argv[1], "revoke")) return cmd_revoke(argc, argv);
    if (!strcmp(argv[1], "json") && argc == 2) return cmd_json(argc, argv);
    if (!strcmp(argv[1], "watch") && (argc == 3 || argc == 4)) return cmd_json(argc, argv);
    return usage();
}
