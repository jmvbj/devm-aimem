import os, sys
base = os.path.expanduser('~/qnx-projects/aimem-qnx8')
if 'DCMD_AIMEM_HANDLES_DONE' in open(base + '/include/aimem_proto.h').read():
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

# ------------------------------------------------------------------ protocol
patch(base + '/include/aimem_proto.h', [
('''#define DCMD_AIMEM_LEVEL_SUBSCRIBE __DIOT (_DCMD_MISC, 0x8B, struct sigevent)''',
 '''#define DCMD_AIMEM_LEVEL_SUBSCRIBE __DIOT (_DCMD_MISC, 0x8B, struct sigevent)
/* Client tells the driver it has used (or given up) these handles; the driver deletes them. */
#define DCMD_AIMEM_HANDLES_DONE    __DIOT (_DCMD_MISC, 0x8C, aimem_handles_done_t)'''),
('''#define DCMD_AIMEM_REGISTER_MODEL''', '''typedef struct {
    uint32_t     count;           /* 1..AIMEM_HANDLES_PER_MSG */
    uint32_t     reserved0;
    shm_handle_t handle[AIMEM_HANDLES_PER_MSG];
} aimem_handles_done_t;

#define DCMD_AIMEM_REGISTER_MODEL'''),
('''_Static_assert(sizeof(aimem_model_info_t) == 112, "ABI: aimem_model_info_t");''',
 '''_Static_assert(sizeof(aimem_model_info_t) == 112, "ABI: aimem_model_info_t");
_Static_assert(sizeof(aimem_handles_done_t) == 136, "ABI: aimem_handles_done_t");'''),
])

# ------------------------------------------------------------------ driver
D = base + '/src/devm_aimem.c'
patch(D, [
('''#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/procmgr.h>''', '''#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/procmgr.h>
#include <sys/resource.h>'''),
('''#define MAX_SUBSCRIBERS 32''', '''#define MAX_SUBSCRIBERS 32
#define MAX_TRACK 4096          /* handles issued and not yet known to be used or deleted */
#define WEIGHT_HANDLES_PER_OCB 8
#define KIND_HANDLE_WEIGHT 1
#define KIND_HANDLE_BLOCK 2'''),
('''    int          fd[AIMEM_MAX_BLOCKS];
    uint32_t     target;''', '''    int          fd[AIMEM_MAX_BLOCKS];
    shm_handle_t hdl[AIMEM_MAX_BLOCKS];  /* handle issued for each block, 0 once used or deleted */
    uint32_t     target;'''),
# config
('''    uint32_t pci_vid, pci_did, pci_bar;''', '''    uint32_t pci_vid, pci_did, pci_bar;
    uint32_t handle_limit;      /* our RLIMIT_SHM_HANDLES_NP (QNX default is 50) */
    uint32_t handle_ttl_ms;     /* an issued handle not used within this time is deleted */'''),
('''    cfg.bg_grace_ms = 50;''', '''    cfg.bg_grace_ms = 50;
    cfg.handle_limit = 4096;
    cfg.handle_ttl_ms = 2000;'''),
('''        else if (sec == S_POOL && num && !strcmp(k, "pci_bar")) {''',
 '''        else if (sec == S_POOL && num && !strcmp(k, "handle_limit")) { cfg.handle_limit = (uint32_t)n; ok = n >= 64 && n <= MAX_TRACK; }
        else if (sec == S_POOL && num && !strcmp(k, "handle_ttl_ms")) { cfg.handle_ttl_ms = (uint32_t)n; ok = n >= 100 && n <= 60000; }
        else if (sec == S_POOL && num && !strcmp(k, "pci_bar")) {'''),
# state
('''    uint32_t     level;
    uint64_t     n_level_changes;''', '''    uint32_t     level;
    uint64_t     n_level_changes;

    struct {
        bool         in_use;
        uint8_t      kind;
        uint8_t      tier;
        shm_handle_t h;
        aimem_ocb_t *ocb;
        uint64_t     t_ns;
    } track[MAX_TRACK];
    uint32_t     ntrack, ntrack_bg;
    uint64_t     n_h_acked, n_h_expired, n_h_refused;'''),
# helpers after account()
('''/* Release blocks [keep, nblocks) of an arena. revoke=true removes them from the client's''',
 '''/* ------------------------------------------------------- handle bookkeeping
 * QNX limits how many handles a process may have created that nobody has used yet
 * (RLIMIT_SHM_HANDLES_NP). Without bookkeeping one client that never maps could use up the driver's
 * allowance and starve everybody, the safety tier included. Every issued handle is tracked until it is
 * acknowledged, its block is released, its connection closes, or handle_ttl_ms passes; then it is
 * deleted. Deleting a handle that was already used fails harmlessly (ESRCH, the mapping stays). */
static uint32_t handle_reserve(void) { return cfg.handle_limit / 16 < 256 ? cfg.handle_limit / 16 : 256; }

static void track_unlink(uint32_t i, bool delete_it) {
    if (delete_it) {
        if (shm_delete_handle(g.track[i].h) == 0) g.n_h_expired++; /* was still unused: slot given back */
    }
    if (g.track[i].tier == AIMEM_TIER_BACKGROUND && g.ntrack_bg) g.ntrack_bg--;
    if (g.ntrack) g.ntrack--;
    memset(&g.track[i], 0, sizeof(g.track[i]));
}

/* May `o` receive `want` more handles? */
static bool track_room(const aimem_ocb_t *o, uint32_t tier, uint32_t want, bool weight) {
    if (g.ntrack + want > cfg.handle_limit) return false;
    if (tier == AIMEM_TIER_BACKGROUND && g.ntrack_bg + want > cfg.handle_limit - handle_reserve()) return false;
    if (weight) {
        uint32_t mine = 0;
        for (uint32_t i = 0; i < MAX_TRACK; i++)
            if (g.track[i].in_use && g.track[i].ocb == o && g.track[i].kind == KIND_HANDLE_WEIGHT) mine++;
        if (mine + want > WEIGHT_HANDLES_PER_OCB) return false;
    }
    return true;
}

static void track_add(shm_handle_t h, aimem_ocb_t *o, uint32_t tier, uint8_t kind) {
    int free_slot = -1;
    for (uint32_t i = 0; i < MAX_TRACK; i++) {
        /* The kernel reuses the value of a handle once it has been used. An entry with the same value
         * therefore belongs to a handle that is already used: forget it, never delete by stale value. */
        if (g.track[i].in_use && g.track[i].h == h) {
            track_unlink(i, false);
            for (int k = 0; k < AIMEM_MAX_ARENAS; k++)   /* and no arena may delete it by that stale value */
                for (uint32_t b = 0; b < AIMEM_MAX_BLOCKS; b++)
                    if (g.arenas[k].hdl[b] == h) g.arenas[k].hdl[b] = 0;
        }
        if (!g.track[i].in_use && free_slot < 0) free_slot = (int)i;
    }
    if (free_slot < 0) return; /* cannot happen: track_room() keeps ntrack below handle_limit <= MAX_TRACK */
    g.track[free_slot].in_use = true;
    g.track[free_slot].kind = kind;
    g.track[free_slot].tier = (uint8_t)tier;
    g.track[free_slot].h = h;
    g.track[free_slot].ocb = o;
    g.track[free_slot].t_ns = now_ns();
    g.ntrack++;
    if (tier == AIMEM_TIER_BACKGROUND) g.ntrack_bg++;
}

/* Delete and forget handle h if it is tracked (for `o`, or for anybody when o == NULL). */
static bool track_drop(shm_handle_t h, const aimem_ocb_t *o) {
    for (uint32_t i = 0; i < MAX_TRACK; i++) {
        if (!g.track[i].in_use || g.track[i].h != h || (o && g.track[i].ocb != o)) continue;
        track_unlink(i, true);
        return true;
    }
    return false;
}

static void track_drop_ocb(const aimem_ocb_t *o) {
    for (uint32_t i = 0; i < MAX_TRACK; i++)
        if (g.track[i].in_use && g.track[i].ocb == o) track_unlink(i, true);
}

static void track_expire(uint64_t now) {
    uint64_t ttl = (uint64_t)cfg.handle_ttl_ms * 1000000ULL;
    for (uint32_t i = 0; i < MAX_TRACK; i++)
        if (g.track[i].in_use && now - g.track[i].t_ns >= ttl) track_unlink(i, true);
}

static uint64_t track_next_deadline(void) {
    uint64_t d = UINT64_MAX, ttl = (uint64_t)cfg.handle_ttl_ms * 1000000ULL;
    for (uint32_t i = 0; i < MAX_TRACK; i++)
        if (g.track[i].in_use && g.track[i].t_ns + ttl < d) d = g.track[i].t_ns + ttl;
    return d;
}

/* Release blocks [keep, nblocks) of an arena. revoke=true removes them from the client's'''),
# trim: delete the block's handle if it was never used
('''        uint32_t i = --a->nblocks;
        if (revoke && a->pid > 0) (void)shm_revoke(a->fd[i], a->pid);''', '''        uint32_t i = --a->nblocks;
        if (a->hdl[i]) { track_drop(a->hdl[i], a->ocb); a->hdl[i] = 0; }
        if (revoke && a->pid > 0) (void)shm_revoke(a->fd[i], a->pid);'''),
# grant: room check + tracking
('''    model_t *m = a->model_id ? model_by_id(a->model_id) : NULL;
    req->first_block = a->nblocks;
    for (uint32_t k = 0; k < add; k++) {''', '''    model_t *m = a->model_id ? model_by_id(a->model_id) : NULL;
    req->first_block = a->nblocks;
    if (!track_room(a->ocb, a->tier, add, false)) { g.n_h_refused++; return EAGAIN; }
    for (uint32_t k = 0; k < add; k++) {'''),
('''        a->fd[a->nblocks++] = fd;
        if (m) m->ws_used += cfg.block_bytes;''', '''        track_add(req->handles[k], a->ocb, a->tier, KIND_HANDLE_BLOCK);
        a->hdl[a->nblocks] = req->handles[k];
        a->fd[a->nblocks++] = fd;
        if (m) m->ws_used += cfg.block_bytes;'''),
# next deadline includes handle expiry
('''    for (int i = 0; i < MAX_PENDING; i++)
        if (g.pending[i].in_use && g.pending[i].deadline_ns < d) d = g.pending[i].deadline_ns;
    return d;''', '''    for (int i = 0; i < MAX_PENDING; i++)
        if (g.pending[i].in_use && g.pending[i].deadline_ns < d) d = g.pending[i].deadline_ns;
    uint64_t t = track_next_deadline();
    return t < d ? t : d;'''),
('''        uint64_t now = now_ns();
        enforce_deadlines(now);
        service_pending(now);
        refill_reserved();
        update_level();''', '''        uint64_t now = now_ns();
        enforce_deadlines(now);
        service_pending(now);
        track_expire(now);
        refill_reserved();
        update_level();'''),
# weights: room check + tracking
('''    shm_handle_t h = 0;
    if (shm_create_subrange_handle(g.vault_fd, o->pid, O_RDONLY, &h,''', '''    if (!track_room(o, tier, 1, true)) { g.n_h_refused++; return EAGAIN; }
    shm_handle_t h = 0;
    if (shm_create_subrange_handle(g.vault_fd, o->pid, O_RDONLY, &h,'''),
('''    r->checksum = m->checksum;
    r->handle = h;
    return EOK;''', '''    r->checksum = m->checksum;
    r->handle = h;
    track_add(h, o, tier, KIND_HANDLE_WEIGHT);
    pthread_cond_signal(&g.wake); /* reaper must learn the new expiry time */
    return EOK;'''),
# devctl: size + handler
('''    case (unsigned)DCMD_AIMEM_LEVEL_SUBSCRIBE: need_in = sizeof(struct sigevent); break;''',
 '''    case (unsigned)DCMD_AIMEM_LEVEL_SUBSCRIBE: need_in = sizeof(struct sigevent); break;
    case (unsigned)DCMD_AIMEM_HANDLES_DONE:   need_in = sizeof(aimem_handles_done_t); break;'''),
('''    case (unsigned)DCMD_AIMEM_PRESSURE_QUERY: rc = handle_pressure_query(o, data); break;
    case (unsigned)DCMD_AIMEM_LEVEL_SUBSCRIBE: {''', '''    case (unsigned)DCMD_AIMEM_PRESSURE_QUERY: rc = handle_pressure_query(o, data); break;
    case (unsigned)DCMD_AIMEM_HANDLES_DONE: {
        aimem_handles_done_t *hd = data;
        if (hd->count > AIMEM_HANDLES_PER_MSG) { rc = EINVAL; break; }
        for (uint32_t i = 0; i < hd->count; i++) {
            if (!track_drop(hd->handle[i], o)) continue; /* not ours, or already gone: ignore */
            g.n_h_acked++;
            for (int k = 0; k < AIMEM_MAX_ARENAS; k++) {   /* the arena no longer needs to delete it */
                arena_t *a = &g.arenas[k];
                if (!a->in_use || a->ocb != o) continue;
                for (uint32_t b = 0; b < a->nblocks; b++) if (a->hdl[b] == hd->handle[i]) a->hdl[b] = 0;
            }
        }
        break;
    }
    case (unsigned)DCMD_AIMEM_LEVEL_SUBSCRIBE: {'''),
# close: forget the connection's handles
('''    for (int i = 0; i < MAX_SUBSCRIBERS; i++) if (g.subs[i] == o) g.subs[i] = NULL;''',
 '''    for (int i = 0; i < MAX_SUBSCRIBERS; i++) if (g.subs[i] == o) g.subs[i] = NULL;
    track_drop_ocb(o);'''),
# status
('''    P("safety  reserved=%llu MiB  committed=%llu MiB\\n", (unsigned long long)(s.safety_reserved_bytes >> 20),''',
 '''    P("handles outstanding=%u (background %u, safety reserve %u) limit=%u ttl=%u ms acked=%llu deleted_unused=%llu refused=%llu\\n",
      g.ntrack, g.ntrack_bg, handle_reserve(), cfg.handle_limit, cfg.handle_ttl_ms, (unsigned long long)g.n_h_acked,
      (unsigned long long)g.n_h_expired, (unsigned long long)g.n_h_refused);
    P("safety  reserved=%llu MiB  committed=%llu MiB\\n", (unsigned long long)(s.safety_reserved_bytes >> 20),'''),
# raise the limit before the lock-down; lock RLIMIT too
('''    int arc = drop_abilities();''', '''    struct rlimit hl = {cfg.handle_limit, cfg.handle_limit};
    if (setrlimit(RLIMIT_SHM_HANDLES_NP, &hl) != 0) {
        fprintf(stderr, "[devm-aimem] refusing to start: setrlimit(RLIMIT_SHM_HANDLES_NP, %u): %s\\n", cfg.handle_limit,
                strerror(errno));
        return EXIT_FAILURE;
    }
    int arc = drop_abilities();'''),
('''        PROCMGR_ADN_ROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_SETUID,
        PROCMGR_AID_EOL);
    /* Changing other''', '''        PROCMGR_ADN_ROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_SETUID,
        PROCMGR_ADN_ROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_RLIMIT,
        PROCMGR_AID_EOL);
    /* Changing other'''),
])

# ------------------------------------------------------------------ library: acknowledge handles
L = base + '/src/libaimem.c'
patch(L, [
('''static int dctl(int fd, int cmd, void *data, size_t n) {
    int rc = devctl(fd, cmd, data, n, NULL);
    return rc; /* devctl returns an errno value, not -1 */
}''', '''static int dctl(int fd, int cmd, void *data, size_t n) {
    int rc = devctl(fd, cmd, data, n, NULL);
    return rc; /* devctl returns an errno value, not -1 */
}

/* Tell the driver these handles are used (or will never be): it deletes them, which frees its
 * allowance of not-yet-used handles. Best effort: the driver also expires them after a timeout. */
static void handles_done(int fd, const shm_handle_t *h, uint32_t n) {
    aimem_handles_done_t d;
    memset(&d, 0, sizeof(d));
    d.count = n > AIMEM_HANDLES_PER_MSG ? AIMEM_HANDLES_PER_MSG : n;
    memcpy(d.handle, h, d.count * sizeof(h[0]));
    (void)dctl(fd, DCMD_AIMEM_HANDLES_DONE, &d, sizeof(d));
}'''),
('''    void *p = mmap_handle_pid(NULL, (size_t)r.size_bytes, PROT_READ, MAP_SHARED | MAP_HANDLE, r.handle,
                              (pid_t)r.server_pid, 0);
    if (p == MAP_FAILED) return NULL;''', '''    void *p = mmap_handle_pid(NULL, (size_t)r.size_bytes, PROT_READ, MAP_SHARED | MAP_HANDLE, r.handle,
                              (pid_t)r.server_pid, 0);
    int e = errno;
    handles_done(s->fd, &r.handle, 1);
    if (p == MAP_FAILED) { errno = e; return NULL; }'''),
('''    a->nblocks = r->nblocks;
    return 0;
}''', '''    a->nblocks = r->nblocks;
    handles_done(a->s->fd, r->handles, r->add_blocks);
    return 0;
}'''),
])

# ------------------------------------------------------------------ test client: handle hoarders
patch(base + '/tests/orphan_handles.c', [
(''' *   orphan_handles hoard <requests> <blocks> <hold_s>   stay alive, never map, keep asking''',
 ''' *   orphan_handles hoard <requests> <blocks> <hold_s>   stay alive, never map, keep asking
 *   orphan_handles hoardw <conns> <requests_per_conn> <model> <hold_s>   weight handles, never mapped'''),
('''    if (argc == 5 && !strcmp(argv[1], "hoard")) {''', '''    if (argc == 6 && !strcmp(argv[1], "hoardw")) {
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
        printf("[hoardw pid %d] %d connections x %d requests: %d handles granted, %d refused (EAGAIN), %d other errors\\n",
               (int)getpid(), conns, req, granted, refused, other);
        sleep((unsigned)atoi(argv[5]));
        return 0;
    }
    if (argc == 5 && !strcmp(argv[1], "hoard")) {'''),
])
print('PATCH OK')
