import os, sys
p = os.path.expanduser('~/qnx-projects/aimem-qnx8/src/devm_aimem.c')
t = open(p, encoding='utf-8').read()

def rep(old, new, count=1):
    global t
    c = t.count(old)
    if c != count:
        print('PATCH FAIL count=%d: %s' % (c, old[:90].replace('\n', '\\n')))
        sys.exit(1)
    t = t.replace(old, new)

UIDSET = '''typedef struct {
    bool     any;
    uint32_t n;
    uint32_t uid[CFG_MAX_UIDS];
} uidset_t;

'''
# move uidset_t in front of model_t
rep(UIDSET, '')
rep('''typedef struct {
    bool     in_use;
    uint32_t id;
    uint32_t tier;
    char     name[AIMEM_MAX_NAME_LEN];''', UIDSET + '''#define KIND_MODEL 0U
#define KIND_ASSET 1U   /* read-only data that is not a model: HD-map tiles, calibration, ... */

typedef struct {
    bool     in_use;
    uint32_t id;
    uint32_t tier;
    uint32_t kind;
    bool     has_readers;    /* if set, only these uids may map the entry */
    uidset_t readers;
    char     name[AIMEM_MAX_NAME_LEN];''')

# manifest entries carry kind + readers
rep('''        uint32_t tier;
        uint64_t ws_bytes;
    } manifest[AIMEM_MAX_MODELS];''', '''        uint32_t tier;
        uint64_t ws_bytes;
        uint32_t kind;
        bool     has_readers;
        uidset_t readers;
    } manifest[AIMEM_MAX_MODELS];''')

# parser: [asset NAME] shares the model section handling
rep('''            else if (!strncmp(nm, "model ", 6) && cfg.nmanifest < AIMEM_MAX_MODELS) {
                const char *mn = trim((char *)nm + 6);''', '''            else if ((!strncmp(nm, "model ", 6) || !strncmp(nm, "asset ", 6)) && cfg.nmanifest < AIMEM_MAX_MODELS) {
                bool asset = !strncmp(nm, "asset ", 6);
                const char *mn = trim((char *)nm + 6);''')
rep('''                snprintf(cfg.manifest[cfg.nmanifest].name, AIMEM_MAX_NAME_LEN, "%s", mn);
                cfg.nmanifest++;''', '''                snprintf(cfg.manifest[cfg.nmanifest].name, AIMEM_MAX_NAME_LEN, "%s", mn);
                cfg.manifest[cfg.nmanifest].kind = asset ? KIND_ASSET : KIND_MODEL;
                cfg.nmanifest++;''')
rep('''        else if (sec == S_MODEL && num && !strcmp(k, "workspace_mb")) { cfg.manifest[cfg.nmanifest - 1].ws_bytes = n << 20; ok = true; }''',
'''        else if (sec == S_MODEL && num && !strcmp(k, "workspace_mb")) {
            cfg.manifest[cfg.nmanifest - 1].ws_bytes = n << 20;
            ok = cfg.manifest[cfg.nmanifest - 1].kind == KIND_MODEL; /* assets have no working memory */
        }
        else if (sec == S_MODEL && !strcmp(k, "readers")) {
            ok = !parse_uids(v, &cfg.manifest[cfg.nmanifest - 1].readers);
            cfg.manifest[cfg.nmanifest - 1].has_readers = ok;
        }''')
rep('''        else if (sec == S_MODEL && !strcmp(k, "tier")) {
            ok = !strcmp(v, "safety") || !strcmp(v, "background");''', '''        else if (sec == S_MODEL && !strcmp(k, "tier")) {
            ok = (!strcmp(v, "safety") || !strcmp(v, "background")) && cfg.manifest[cfg.nmanifest - 1].kind == KIND_MODEL;''')

# register_model takes kind and readers
rep('''static int register_model(aimem_register_model_t *r) {''',
    '''static int register_model(aimem_register_model_t *r, uint32_t kind, const uidset_t *readers) {''')
rep('''    m->tier = r->tier;
    snprintf(m->name, sizeof(m->name), "%s", r->name);''', '''    m->tier = r->tier;
    m->kind = kind;
    if (readers) { m->has_readers = true; m->readers = *readers; }
    snprintf(m->name, sizeof(m->name), "%s", r->name);''')
rep('''    AUDIT(SLOG2_INFO, "LOAD: model '%s' id=%u tier=%u size=%llu ws=%llu fnv=0x%016llx%s", m->name, m->id, m->tier,''',
    '''    AUDIT(SLOG2_INFO, "LOAD: %s '%s' id=%u tier=%u size=%llu ws=%llu fnv=0x%016llx%s",
          kind == KIND_ASSET ? "asset" : "model", m->name, m->id, m->tier,''')
rep('''    return register_model(r);
}''', '''    return register_model(r, KIND_MODEL, NULL);
}''')
rep('''        int e = register_model(&r);''', '''        int e = register_model(&r, cfg.manifest[i].kind, cfg.manifest[i].has_readers ? &cfg.manifest[i].readers : NULL);''')
rep('''        printf("[devm-aimem] manifest: %s id=%u tier=%s fnv=0x%016llx\\n", r.name, r.model_id,
               r.tier ? "safety" : "background", (unsigned long long)r.checksum);''',
'''        printf("[devm-aimem] manifest: %s %s id=%u %s fnv=0x%016llx%s\\n",
               cfg.manifest[i].kind == KIND_ASSET ? "asset" : "model", r.name, r.model_id,
               cfg.manifest[i].kind == KIND_ASSET ? "read-only" : (r.tier ? "tier=safety" : "tier=background"),
               (unsigned long long)r.checksum, cfg.manifest[i].has_readers ? " readers=restricted" : "");''')

# map_weights: per-entry reader list
rep('''    if (!m) return ENOENT;
    shm_handle_t h = 0;''', '''    if (!m) return ENOENT;
    if (m->has_readers && !uid_in(&m->readers, o->uid)) {
        g.n_denied++;
        AUDIT(SLOG2_WARNING, "DENY: uid=%u pid=%d may not read '%s'", o->uid, (int)o->pid, m->name);
        return EACCES;
    }
    shm_handle_t h = 0;''')

# status line
rep('''            P("model   id=%u %-16s tier=%s size=%llu MiB ws_used=%llu/%llu MiB ready_blocks=%u\\n", m->id, m->name,
              m->tier ? "safety" : "background", (unsigned long long)(m->size >> 20),''',
'''            P("%s   id=%u %-16s tier=%s size=%llu MiB ws_used=%llu/%llu MiB ready_blocks=%u%s\\n",
              m->kind == KIND_ASSET ? "asset" : "model", m->id, m->name,
              m->kind == KIND_ASSET ? "-" : (m->tier ? "safety" : "background"), (unsigned long long)(m->size >> 20),''')
rep('''              (unsigned long long)(m->ws_used >> 20), (unsigned long long)(m->ws_reserved >> 20), m->nready);''',
'''              (unsigned long long)(m->ws_used >> 20), (unsigned long long)(m->ws_reserved >> 20), m->nready,
              m->has_readers ? " readers=restricted" : "");''')

open(p, 'w', encoding='utf-8').write(t)
print('PATCH OK')
