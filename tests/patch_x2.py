import os, sys
base = os.path.expanduser('~/qnx-projects/aimem-qnx8')
if 'AIMEM_PULSE_CODE_LEVEL' in open(base + '/include/aimem_proto.h').read():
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
('''#define AIMEM_PULSE_CODE_PRESSURE (_PULSE_CODE_MINAVAIL + 7)''',
 '''#define AIMEM_PULSE_CODE_PRESSURE (_PULSE_CODE_MINAVAIL + 7)
/* Pulse code delivered to level subscribers when the pool pressure level changes. */
#define AIMEM_PULSE_CODE_LEVEL    (_PULSE_CODE_MINAVAIL + 8)

#define AIMEM_LEVEL_NORMAL   0U
#define AIMEM_LEVEL_ELEVATED 1U   /* free share below elevated_pct */
#define AIMEM_LEVEL_CRITICAL 2U   /* free share below critical_pct, or a safety request is being held */'''),
('''    uint64_t total_denied;
} aimem_stats_t;''', '''    uint64_t total_denied;
    uint32_t pressure_level;    /* AIMEM_LEVEL_* */
    uint32_t level_subscribers;
    uint64_t total_level_changes;
} aimem_stats_t;'''),
('''#define DCMD_AIMEM_LIST            __DIOF (_DCMD_MISC, 0x8A, aimem_list_t)''',
 '''#define DCMD_AIMEM_LIST            __DIOF (_DCMD_MISC, 0x8A, aimem_list_t)
#define DCMD_AIMEM_LEVEL_SUBSCRIBE __DIOT (_DCMD_MISC, 0x8B, struct sigevent)'''),
])

# ------------------------------------------------------------------ driver
patch(base + '/src/devm_aimem.c', [
('''    struct sigevent notify_ev;
} aimem_ocb_t;''', '''    struct sigevent notify_ev;
    bool            level_set;      /* subscribed to pressure-level changes */
    rcvid_t         level_rcvid;
    struct sigevent level_ev;
} aimem_ocb_t;'''),
('''    uint32_t bg_grace_ms;''', '''    uint32_t bg_grace_ms;
    uint32_t elevated_pct;
    uint32_t critical_pct;'''),
('''    uint64_t  n_notified, n_yielded, n_forced, n_ocb_reclaims, n_oom, n_denied;''',
 '''    uint64_t  n_notified, n_yielded, n_forced, n_ocb_reclaims, n_oom, n_denied;

    uint32_t     level;
    uint64_t     n_level_changes;
    aimem_ocb_t *subs[MAX_SUBSCRIBERS];'''),
('''#define MAX_PENDING 16''', '''#define MAX_PENDING 16
#define MAX_SUBSCRIBERS 32'''),
# config
('''    enum { S_NONE, S_POOL, S_SAFETY, S_BG, S_LOADER, S_MODEL } sec = S_NONE;''',
 '''    enum { S_NONE, S_POOL, S_SAFETY, S_BG, S_LOADER, S_MODEL, S_PRESSURE } sec = S_NONE;'''),
('''            else if (!strcmp(nm, "loader")) sec = S_LOADER;''',
 '''            else if (!strcmp(nm, "loader")) sec = S_LOADER;
            else if (!strcmp(nm, "pressure")) sec = S_PRESSURE;'''),
('''        else if (sec == S_LOADER && !strcmp(k, "uids")) ok = !parse_uids(v, &cfg.loader_uids);''',
 '''        else if (sec == S_LOADER && !strcmp(k, "uids")) ok = !parse_uids(v, &cfg.loader_uids);
        else if (sec == S_PRESSURE && num && !strcmp(k, "elevated_pct")) { cfg.elevated_pct = (uint32_t)n; ok = n <= 100; }
        else if (sec == S_PRESSURE && num && !strcmp(k, "critical_pct")) { cfg.critical_pct = (uint32_t)n; ok = n <= 100; }'''),
('''    if (!rc && cfg.safety_reserved > cfg.pool_bytes) {''',
 '''    if (!rc && cfg.critical_pct > cfg.elevated_pct) { fprintf(stderr, "config: critical_pct > elevated_pct\\n"); rc = EINVAL; }
    if (!rc && cfg.safety_reserved > cfg.pool_bytes) {'''),
('''    cfg.bg_grace_ms = 50;''', '''    cfg.bg_grace_ms = 50;
    cfg.elevated_pct = 25;
    cfg.critical_pct = 10;'''),
# level computation, placed before the reaper
('''/* Background thread: enforces grace deadlines, answers held requests, refills reservations. */''',
 '''static const char *level_name(uint32_t l) {
    return l == AIMEM_LEVEL_CRITICAL ? "critical" : (l == AIMEM_LEVEL_ELEVATED ? "elevated" : "normal");
}

/* Recompute the pressure level; on change, pulse every subscriber. Called with g.lock held. */
static void update_level(void) {
    uint64_t f = free_bytes();
    bool held = false;
    for (int i = 0; i < MAX_PENDING; i++) if (g.pending[i].in_use) held = true;
    uint32_t l = AIMEM_LEVEL_NORMAL;
    if (held || f * 100 < (uint64_t)cfg.critical_pct * cfg.pool_bytes) l = AIMEM_LEVEL_CRITICAL;
    else if (f * 100 < (uint64_t)cfg.elevated_pct * cfg.pool_bytes) l = AIMEM_LEVEL_ELEVATED;
    if (l == g.level) return;
    AUDIT(SLOG2_INFO, "LEVEL: %s -> %s (free=%llu MiB%s)", level_name(g.level), level_name(l),
          (unsigned long long)(f >> 20), held ? ", request held" : "");
    g.level = l;
    g.n_level_changes++;
    for (int i = 0; i < MAX_SUBSCRIBERS; i++) {
        aimem_ocb_t *o = g.subs[i];
        if (o && o->level_set && MsgDeliverEvent(o->level_rcvid, &o->level_ev) == -1)
            AUDIT(SLOG2_WARNING, "LEVEL: notify pid=%d failed errno=%d", (int)o->pid, errno);
    }
}

/* Background thread: enforces grace deadlines, answers held requests, refills reservations. */'''),
('''        refill_reserved();
    }''', '''        refill_reserved();
        update_level();
    }'''),
# devctl: size table, handler, level update after every request
('''    case (unsigned)DCMD_AIMEM_NOTIFY_REGISTER: need_in = sizeof(struct sigevent); break;''',
 '''    case (unsigned)DCMD_AIMEM_NOTIFY_REGISTER: need_in = sizeof(struct sigevent); break;
    case (unsigned)DCMD_AIMEM_LEVEL_SUBSCRIBE: need_in = sizeof(struct sigevent); break;'''),
('''    case (unsigned)DCMD_AIMEM_PRESSURE_QUERY: rc = handle_pressure_query(o, data); break;
    case (unsigned)DCMD_AIMEM_REVOKE_PID: {''', '''    case (unsigned)DCMD_AIMEM_PRESSURE_QUERY: rc = handle_pressure_query(o, data); break;
    case (unsigned)DCMD_AIMEM_LEVEL_SUBSCRIBE: {
        uint32_t t;
        if (resolve_tier(o, (uint32_t)ctp->info.priority, &t) != EOK) { g.n_denied++; rc = EACCES; break; }
        struct sigevent *ev = data;
        if (MsgVerifyEvent(ctp->rcvid, ev) == -1) { rc = errno; break; }
        int slot = -1;
        for (int i = 0; i < MAX_SUBSCRIBERS; i++) {
            if (g.subs[i] == o) { slot = i; break; }
            if (!g.subs[i] && slot < 0) slot = i;
        }
        if (slot < 0) { rc = ENOSPC; break; }
        o->level_ev = *ev;
        o->level_rcvid = ctp->rcvid;
        o->level_set = true;
        g.subs[slot] = o;
        break;
    }
    case (unsigned)DCMD_AIMEM_REVOKE_PID: {'''),
('''    case (unsigned)DCMD_AIMEM_GET_STATS: fill_stats(data); break;
    }
    pthread_mutex_unlock(&g.lock);''', '''    case (unsigned)DCMD_AIMEM_GET_STATS: fill_stats(data); break;
    }
    update_level();
    if (dcmd == (unsigned)DCMD_AIMEM_GET_STATS) ((aimem_stats_t *)data)->pressure_level = g.level;
    pthread_mutex_unlock(&g.lock);'''),
('''    s->total_denied = g.n_denied;''', '''    s->total_denied = g.n_denied;
    s->pressure_level = g.level;
    s->total_level_changes = g.n_level_changes;
    for (int i = 0; i < MAX_SUBSCRIBERS; i++) if (g.subs[i]) s->level_subscribers++;'''),
# close: drop the subscription
('''    service_pending(now_ns());
    pthread_mutex_unlock(&g.lock);
    return iofunc_close_ocb_default(ctp, reserved, &o->hdr);''', '''    for (int i = 0; i < MAX_SUBSCRIBERS; i++) if (g.subs[i] == o) g.subs[i] = NULL;
    service_pending(now_ns());
    update_level();
    pthread_mutex_unlock(&g.lock);
    return iofunc_close_ocb_default(ctp, reserved, &o->hdr);'''),
# status text
('''    P("safety  reserved=%llu MiB  committed=%llu MiB\\n", (unsigned long long)(s.safety_reserved_bytes >> 20),''',
 '''    P("level   %s  (elevated < %u%% free, critical < %u%% free or a request held)  changes=%llu subscribers=%u\\n",
      level_name(g.level), cfg.elevated_pct, cfg.critical_pct, (unsigned long long)s.total_level_changes,
      s.level_subscribers);
    P("safety  reserved=%llu MiB  committed=%llu MiB\\n", (unsigned long long)(s.safety_reserved_bytes >> 20),'''),
])

# ------------------------------------------------------------------ library
patch(base + '/include/aimem.h', [
('''/* Driver status text (same as `cat /dev/aimem`). */''',
 '''/* Pressure levels (AIMEM_LEVEL_NORMAL / ELEVATED / CRITICAL from aimem_proto.h: 0 / 1 / 2).
 * Any authorised process may subscribe, also one that never allocates (e.g. a UI that drops effects).
 * The callback runs inside aimem_poll_pressure(). */
typedef void (*aimem_level_cb)(uint32_t level, uint64_t free_bytes, void *user);
int aimem_subscribe_level(aimem_t *s, aimem_level_cb cb, void *user);   /* 0 or errno */
int aimem_level(aimem_t *s, uint32_t *level, uint64_t *free_bytes);     /* 0 or errno */

/* Driver status text (same as `cat /dev/aimem`). */'''),
])
patch(base + '/src/libaimem.c', [
('''    struct sigevent ev;
    aimem_arena_t  *arenas[MAX_LOCAL_ARENAS];
};''', '''    struct sigevent ev;
    aimem_arena_t  *arenas[MAX_LOCAL_ARENAS];
    struct sigevent level_ev;
    aimem_level_cb  level_cb;
    void           *level_user;
};

static int level_register(aimem_t *s) {
    SIGEV_PULSE_INIT(&s->level_ev, s->coid, SIGEV_PULSE_PRIO_INHERIT, AIMEM_PULSE_CODE_LEVEL, 0);
    if (MsgRegisterEvent(&s->level_ev, s->fd) == -1) return errno;
    int rc = devctl(s->fd, DCMD_AIMEM_LEVEL_SUBSCRIBE, &s->level_ev, sizeof(s->level_ev), NULL);
    if (rc != EOK) MsgUnregisterEvent(&s->level_ev);
    return rc;
}'''),
('''    MsgUnregisterEvent(&s->ev);
    close(s->fd); /* driver returns everything still held */''', '''    MsgUnregisterEvent(&s->ev);
    if (s->level_cb) MsgUnregisterEvent(&s->level_ev);
    close(s->fd); /* driver returns everything still held */'''),
('''    s->fd = -1;
    return session_connect(s);
}''', '''    s->fd = -1;
    if (s->level_cb) MsgUnregisterEvent(&s->level_ev);
    int rc = session_connect(s);
    if (rc == 0 && s->level_cb) rc = level_register(s); /* keep the subscription across driver restarts */
    return rc;
}

int aimem_subscribe_level(aimem_t *s, aimem_level_cb cb, void *user) {
    if (!s || !cb) return EINVAL;
    if (s->level_cb) { s->level_cb = cb; s->level_user = user; return 0; }
    int rc = level_register(s);
    if (rc == 0) { s->level_cb = cb; s->level_user = user; }
    return rc;
}

int aimem_level(aimem_t *s, uint32_t *level, uint64_t *free_bytes) {
    if (!s) return EINVAL;
    aimem_stats_t st;
    int rc = dctl(s->fd, DCMD_AIMEM_GET_STATS, &st, sizeof(st));
    if (rc != EOK) return rc;
    uint64_t used = st.used_safety_bytes + st.used_background_bytes;
    if (level) *level = st.pressure_level;
    if (free_bytes) *free_bytes = used >= st.pool_capacity_bytes ? 0 : st.pool_capacity_bytes - used;
    return 0;
}'''),
('''    if (p.code != AIMEM_PULSE_CODE_PRESSURE) return 0;''', '''    if (p.code == AIMEM_PULSE_CODE_LEVEL) {
        uint32_t lv = 0;
        uint64_t fr = 0;
        if (s->level_cb && aimem_level(s, &lv, &fr) == 0) s->level_cb(lv, fr, s->level_user);
        return 0;
    }
    if (p.code != AIMEM_PULSE_CODE_PRESSURE) return 0;'''),
])

# ------------------------------------------------------------------ demo: level watcher
patch(base + '/src/aimem_demo.c', [
('''/* ---------------------------------------------------------------- llm */''',
 '''static double g_t0;
static void on_level(uint32_t level, uint64_t free_bytes, void *user) {
    (void)user;
    static const char *n[] = {"normal", "elevated", "critical"};
    printf("[level %7.0f ms] %s (free %llu MiB)\\n", now_ms() - g_t0, level < 3 ? n[level] : "?",
           (unsigned long long)(free_bytes >> 20));
    fflush(stdout);
}

static int cmd_level(int argc, char **argv) {
    if (argc != 3) return 2;
    aimem_t *s = aimem_open();
    if (!s) { perror("aimem_open"); return 1; }
    int rc = aimem_subscribe_level(s, on_level, NULL);
    if (rc) { printf("[level] subscribe failed: %s\\n", strerror(rc)); return 1; }
    g_t0 = now_ms();
    uint32_t lv;
    uint64_t fr;
    aimem_level(s, &lv, &fr);
    on_level(lv, fr, NULL);
    double end = now_ms() + atoi(argv[2]) * 1000.0;
    while (now_ms() < end) aimem_poll_pressure(s, 100, NULL, NULL);
    aimem_close(s);
    return 0;
}

/* ---------------------------------------------------------------- llm */'''),
('''        else if (!strcmp(argv[1], "hold")) rc = cmd_hold(argc, argv);''',
 '''        else if (!strcmp(argv[1], "hold")) rc = cmd_hold(argc, argv);
        else if (!strcmp(argv[1], "level")) rc = cmd_level(argc, argv);'''),
])

# ------------------------------------------------------------------ aimemctl json
patch(base + '/src/aimemctl.c', [
('''    printf("\\"vault\\":{\\"capacity\\":%llu,\\"used\\":%llu},", (unsigned long long)s.vault_capacity_bytes,''',
 '''    static const char *lvn[] = {"normal", "elevated", "critical"};
    printf("\\"level\\":\\"%s\\",", s.pressure_level < 3 ? lvn[s.pressure_level] : "?");
    printf("\\"vault\\":{\\"capacity\\":%llu,\\"used\\":%llu},", (unsigned long long)s.vault_capacity_bytes,'''),
])
print('PATCH OK')
