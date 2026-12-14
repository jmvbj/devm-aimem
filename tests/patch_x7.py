import os, sys
base = os.path.expanduser('~/qnx-projects/aimem-qnx8')
if 'DCMD_AIMEM_LIST' in open(base + '/include/aimem_proto.h').read():
    print('already applied'); sys.exit(0)

def patch(path, pairs):
    t = open(path, encoding='utf-8').read()
    for old, new in pairs:
        c = t.count(old)
        if c != 1:
            print('PATCH FAIL %s count=%d: %s' % (path, c, old[:90].replace('\n', '\\n')))
            sys.exit(1)
        t = t.replace(old, new)
    open(path, 'w', encoding='utf-8').write(t)

patch(base + '/include/aimem_proto.h', [
('''#define DCMD_AIMEM_REGISTER_MODEL''', '''/* Snapshot of every vault entry and arena (DCMD_AIMEM_LIST). */
#define AIMEM_KIND_MODEL 0U
#define AIMEM_KIND_ASSET 1U
typedef struct {
    uint32_t id;
    uint32_t kind;              /* AIMEM_KIND_* */
    uint32_t tier;
    uint32_t restricted;        /* 1 if a reader list applies */
    char     name[AIMEM_MAX_NAME_LEN];
    uint64_t size_bytes;
    uint64_t ws_reserved_bytes;
    uint64_t ws_used_bytes;
    uint32_t ready_blocks;
    uint32_t reserved0;
} aimem_model_info_t;

typedef struct {
    uint32_t id;
    uint32_t tier;
    uint32_t prio;
    uint32_t nblocks;
    uint32_t target_blocks;
    uint32_t model_id;
    int32_t  pid;
    uint32_t reserved0;
} aimem_arena_info_t;

typedef struct {
    uint32_t           nmodels;
    uint32_t           narenas;
    aimem_model_info_t model[AIMEM_MAX_MODELS];
    aimem_arena_info_t arena[AIMEM_MAX_ARENAS];
} aimem_list_t;

#define DCMD_AIMEM_REGISTER_MODEL'''),
('''#define DCMD_AIMEM_GET_STATS       __DIOF (_DCMD_MISC, 0x89, aimem_stats_t)''',
 '''#define DCMD_AIMEM_GET_STATS       __DIOF (_DCMD_MISC, 0x89, aimem_stats_t)
#define DCMD_AIMEM_LIST            __DIOF (_DCMD_MISC, 0x8A, aimem_list_t)'''),
('''_Static_assert(sizeof(aimem_pressure_query_t) == 136, "ABI: aimem_pressure_query_t");''',
 '''_Static_assert(sizeof(aimem_pressure_query_t) == 136, "ABI: aimem_pressure_query_t");
_Static_assert(sizeof(aimem_model_info_t) == 112, "ABI: aimem_model_info_t");
_Static_assert(sizeof(aimem_arena_info_t) == 32, "ABI: aimem_arena_info_t");
_Static_assert(sizeof(aimem_list_t) == 8 + 112 * AIMEM_MAX_MODELS + 32 * AIMEM_MAX_ARENAS, "ABI: aimem_list_t");'''),
])

patch(base + '/src/devm_aimem.c', [
# the list does not fit in the 2 KiB receive buffer: reply from a static buffer
('''static int io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, void *ocb_v) {''',
'''static struct {
    struct _io_devctl_reply o;
    aimem_list_t            d;
} g_list_reply; /* larger than the receive buffer; only touched by the dispatch thread */

static void fill_list(aimem_list_t *l) {
    memset(l, 0, sizeof(*l));
    for (int i = 0; i < AIMEM_MAX_MODELS; i++) {
        model_t *m = &g.models[i];
        if (!m->in_use) continue;
        aimem_model_info_t *e = &l->model[l->nmodels++];
        e->id = m->id;
        e->kind = m->kind;
        e->tier = m->tier;
        e->restricted = m->has_readers;
        snprintf(e->name, sizeof(e->name), "%s", m->name);
        e->size_bytes = m->size;
        e->ws_reserved_bytes = m->ws_reserved;
        e->ws_used_bytes = m->ws_used;
        e->ready_blocks = m->nready;
    }
    for (int i = 0; i < AIMEM_MAX_ARENAS; i++) {
        arena_t *a = &g.arenas[i];
        if (!a->in_use) continue;
        aimem_arena_info_t *e = &l->arena[l->narenas++];
        e->id = a->id;
        e->tier = a->tier;
        e->prio = a->prio;
        e->nblocks = a->nblocks;
        e->target_blocks = a->target;
        e->model_id = a->model_id;
        e->pid = (int32_t)a->pid;
    }
}

static int io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, void *ocb_v) {'''),
('''    case (unsigned)DCMD_AIMEM_GET_STATS:      out = sizeof(aimem_stats_t); break;
    default: return ENOSYS;''', '''    case (unsigned)DCMD_AIMEM_GET_STATS:      out = sizeof(aimem_stats_t); break;
    case (unsigned)DCMD_AIMEM_LIST:
        if (msg->i.nbytes < sizeof(aimem_list_t)) return EINVAL;
        pthread_mutex_lock(&g.lock);
        fill_list(&g_list_reply.d);
        pthread_mutex_unlock(&g.lock);
        memset(&g_list_reply.o, 0, sizeof(g_list_reply.o));
        g_list_reply.o.nbytes = sizeof(aimem_list_t);
        return _RESMGR_PTR(ctp, &g_list_reply, sizeof(g_list_reply));
    default: return ENOSYS;'''),
# status: sizes in KiB so small assets are not shown as 0 MiB
('''            P("%s   id=%u %-16s tier=%s size=%llu MiB ws_used=%llu/%llu MiB ready_blocks=%u%s\\n",''',
 '''            P("%s   id=%u %-16s tier=%s size=%llu KiB ws_used=%llu/%llu MiB ready_blocks=%u%s\\n",'''),
('''              m->kind == KIND_ASSET ? "-" : (m->tier ? "safety" : "background"), (unsigned long long)(m->size >> 20),''',
 '''              m->kind == KIND_ASSET ? "-" : (m->tier ? "safety" : "background"), (unsigned long long)(m->size >> 10),'''),
])

patch(base + '/src/aimemctl.c', [
('''            "       aimemctl revoke <pid>\\n");''', '''            "       aimemctl revoke <pid>\\n"
            "       aimemctl json                           one JSON snapshot\\n"
            "       aimemctl watch <interval_ms> [count]    one JSON line per interval\\n");'''),
('''static int cmd_load(int argc, char **argv) {''', '''static void json_str(const char *s) {
    putchar('"');
    for (; *s; s++) {
        if (*s == '"' || *s == '\\\\') printf("\\\\%c", *s);
        else if ((unsigned char)*s < 0x20) printf("\\\\u%04x", (unsigned char)*s);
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
    printf("{\\"t_ms\\":%llu,\\"pool\\":{\\"total\\":%llu,\\"safety_reserved\\":%llu,\\"used_safety\\":%llu,"
           "\\"used_background\\":%llu,\\"block\\":%llu},",
           (unsigned long long)ts.tv_sec * 1000ULL + (unsigned long long)ts.tv_nsec / 1000000ULL,
           (unsigned long long)s.pool_capacity_bytes, (unsigned long long)s.safety_reserved_bytes,
           (unsigned long long)s.used_safety_bytes, (unsigned long long)s.used_background_bytes,
           (unsigned long long)s.block_bytes);
    printf("\\"vault\\":{\\"capacity\\":%llu,\\"used\\":%llu},", (unsigned long long)s.vault_capacity_bytes,
           (unsigned long long)s.vault_used_bytes);
    printf("\\"events\\":{\\"notified\\":%llu,\\"yielded_blocks\\":%llu,\\"forced_blocks\\":%llu,\\"ocb_reclaims\\":%llu,"
           "\\"oom\\":%llu,\\"denied\\":%llu,\\"held\\":%u},",
           (unsigned long long)s.total_notified, (unsigned long long)s.total_yielded_blocks,
           (unsigned long long)s.total_forced_blocks, (unsigned long long)s.total_ocb_reclaims,
           (unsigned long long)s.total_oom_rejects, (unsigned long long)s.total_denied, s.pending_requests);
    printf("\\"entries\\":[");
    for (uint32_t i = 0; i < l.nmodels; i++) {
        aimem_model_info_t *m = &l.model[i];
        printf("%s{\\"id\\":%u,\\"name\\":", i ? "," : "", m->id);
        json_str(m->name);
        printf(",\\"kind\\":\\"%s\\",\\"tier\\":\\"%s\\",\\"restricted\\":%s,\\"size\\":%llu,\\"ws_reserved\\":%llu,"
               "\\"ws_used\\":%llu,\\"ready_blocks\\":%u}",
               m->kind == AIMEM_KIND_ASSET ? "asset" : "model",
               m->kind == AIMEM_KIND_ASSET ? "-" : (m->tier ? "safety" : "background"),
               m->restricted ? "true" : "false", (unsigned long long)m->size_bytes,
               (unsigned long long)m->ws_reserved_bytes, (unsigned long long)m->ws_used_bytes, m->ready_blocks);
    }
    printf("],\\"arenas\\":[");
    for (uint32_t i = 0; i < l.narenas; i++) {
        aimem_arena_info_t *a = &l.arena[i];
        printf("%s{\\"id\\":%u,\\"pid\\":%d,\\"tier\\":\\"%s\\",\\"prio\\":%u,\\"blocks\\":%u,\\"target\\":%u,\\"model_id\\":%u}",
               i ? "," : "", a->id, a->pid, a->tier ? "safety" : "background", a->prio, a->nblocks,
               a->target_blocks, a->model_id);
    }
    printf("]}\\n");
    fflush(stdout);
    return 0;
}

static int cmd_json(int argc, char **argv) {
    long interval = 0, count = 1;
    if (argc >= 3) {
        char *e = NULL;
        interval = strtol(argv[2], &e, 10);
        if (*argv[2] == '\\0' || *e || interval < 10) return usage();
        count = argc >= 4 ? strtol(argv[3], NULL, 10) : -1; /* -1: forever */
    }
    int fd = open_dev();
    if (fd < 0) return 1;
    for (long i = 0; count < 0 || i < count; i++) {
        int rc = print_json(fd);
        if (rc != 0) { fprintf(stderr, "aimemctl: %s\\n", strerror(rc)); close(fd); return 1; }
        if (interval) usleep((useconds_t)interval * 1000);
    }
    close(fd);
    return 0;
}

static int cmd_load(int argc, char **argv) {'''),
('''    if (!strcmp(argv[1], "revoke")) return cmd_revoke(argc, argv);''',
 '''    if (!strcmp(argv[1], "revoke")) return cmd_revoke(argc, argv);
    if (!strcmp(argv[1], "json") && argc == 2) return cmd_json(argc, argv);
    if (!strcmp(argv[1], "watch") && (argc == 3 || argc == 4)) return cmd_json(argc, argv);'''),
('''#include <string.h>
#include <unistd.h>''', '''#include <string.h>
#include <time.h>
#include <unistd.h>'''),
])
print('PATCH OK')
