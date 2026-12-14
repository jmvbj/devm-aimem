import os, sys
base = os.path.expanduser('~/qnx-projects/aimem-qnx8')
if 'cpu_budget_pct' in open(base + '/src/devm_aimem.c').read():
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

patch(base + '/src/devm_aimem.c', [
('''    uint32_t bg_grace_ms;''', '''    uint32_t bg_grace_ms;
    uint32_t bg_cpu_budget_pct;   /* 0: off. Else SCHED_SPORADIC budget for background callers */
    uint32_t bg_cpu_period_ms;
    uint32_t bg_cpu_low_prio;'''),
('''    cfg.bg_grace_ms = 50;''', '''    cfg.bg_grace_ms = 50;
    cfg.bg_cpu_period_ms = 100;
    cfg.bg_cpu_low_prio = 1;'''),
('''        else if (sec == S_BG && num && !strcmp(k, "grace_ms")) {''',
 '''        else if (sec == S_BG && num && !strcmp(k, "cpu_budget_pct")) { cfg.bg_cpu_budget_pct = (uint32_t)n; ok = n <= 100; }
        else if (sec == S_BG && num && !strcmp(k, "cpu_period_ms")) { cfg.bg_cpu_period_ms = (uint32_t)n; ok = n >= 1 && n <= 10000; }
        else if (sec == S_BG && num && !strcmp(k, "cpu_low_priority")) { cfg.bg_cpu_low_prio = (uint32_t)n; ok = n >= 1 && n < 255; }
        else if (sec == S_BG && num && !strcmp(k, "grace_ms")) {'''),
('''    bool            level_set;      /* subscribed to pressure-level changes */''',
 '''    int32_t         budget_tid;     /* thread already put on a CPU budget, 0 = none */
    bool            level_set;      /* subscribed to pressure-level changes */'''),
# helper before handle_arena_op
('''static int handle_arena_op(resmgr_context_t *ctp, aimem_ocb_t *o, unsigned dcmd, aimem_arena_op_t *req) {''',
 '''/* Put the calling background thread on a sporadic-server CPU budget: it keeps its priority for
 * budget/period of the time, then runs at cpu_low_priority until the budget is replenished. */
static void apply_cpu_budget(resmgr_context_t *ctp, aimem_ocb_t *o, uint32_t prio) {
    if (!cfg.bg_cpu_budget_pct || o->budget_tid == ctp->info.tid) return;
    if (prio <= cfg.bg_cpu_low_prio) return; /* nothing to lower */
    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    uint64_t period_ns = (uint64_t)cfg.bg_cpu_period_ms * 1000000ULL;
    uint64_t budget_ns = period_ns * cfg.bg_cpu_budget_pct / 100ULL;
    sp.sched_priority = (int)prio;
    sp.sched_ss_low_priority = (int)cfg.bg_cpu_low_prio;
    sp.sched_ss_max_repl = 8;
    sp.sched_ss_repl_period.tv_sec = (time_t)(period_ns / 1000000000ULL);
    sp.sched_ss_repl_period.tv_nsec = (long)(period_ns % 1000000000ULL);
    sp.sched_ss_init_budget.tv_sec = (time_t)(budget_ns / 1000000000ULL);
    sp.sched_ss_init_budget.tv_nsec = (long)(budget_ns % 1000000000ULL);
    if (SchedSet(o->pid, ctp->info.tid, SCHED_SPORADIC, &sp) == -1) {
        AUDIT(SLOG2_WARNING, "CPU: SchedSet(pid=%d tid=%d, SPORADIC) failed errno=%d", (int)o->pid, ctp->info.tid, errno);
        return;
    }
    o->budget_tid = ctp->info.tid;
    AUDIT(SLOG2_INFO, "CPU: pid=%d tid=%d sporadic: prio %u for %u%% of %u ms, then prio %u", (int)o->pid,
          ctp->info.tid, prio, cfg.bg_cpu_budget_pct, cfg.bg_cpu_period_ms, cfg.bg_cpu_low_prio);
}

static int handle_arena_op(resmgr_context_t *ctp, aimem_ocb_t *o, unsigned dcmd, aimem_arena_op_t *req) {'''),
('''    if (adm == ENOMEM) { g.n_oom++; return ENOMEM; }
    if (adm == EOK) return do_arena_op(o, dcmd, req, tier, prio);

    /* EAGAIN: safety request that fits once background holders yield. */''',
 '''    if (adm == ENOMEM) { g.n_oom++; return ENOMEM; }
    if (adm == EOK) {
        int st = do_arena_op(o, dcmd, req, tier, prio);
        if (st == EOK && tier == AIMEM_TIER_BACKGROUND) apply_cpu_budget(ctp, o, prio);
        return st;
    }

    /* EAGAIN: safety request that fits once background holders yield. */'''),
('''    printf("[devm-aimem] arena backend: %s\\n", cfg.typed_mem[0] ? cfg.typed_mem : "system RAM");''',
 '''    printf("[devm-aimem] arena backend: %s\\n", cfg.typed_mem[0] ? cfg.typed_mem : "system RAM");
    if (cfg.bg_cpu_budget_pct)
        printf("[devm-aimem] background CPU budget: %u%% of %u ms, then priority %u\\n", cfg.bg_cpu_budget_pct,
               cfg.bg_cpu_period_ms, cfg.bg_cpu_low_prio);'''),
])
print('PATCH OK')
