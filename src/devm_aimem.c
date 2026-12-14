/*
 * devm-aimem - memory governance resource manager for on-device AI on QNX 8.0
 *
 *   /dev/aimem
 *
 *   Weight vault : one anonymous, sealed shm object; each model is a page-aligned subrange.
 *                  Clients mmap() /dev/aimem at the model's offset token; the driver answers the
 *                  _IO_MMAP with the vault object and the subrange (enhanced mmap reply), read-only.
 *                  No handle is created, so weight mappings cannot be hoarded against a handle quota.
 *                  Weights are never revoked, so the reply-then-map ordering is harmless here; arena
 *                  blocks keep single-use handles because a revoke also destroys an unused handle,
 *                  while an mmap reply can be mapped after a revoke (measured, see tests/).
 *   Arenas       : working memory (KV cache, activations) built from fixed-size blocks.
 *                  Every block is its own SHM_ANON|REVOCABLE|SEAL object, so the driver
 *                  can take back individual tail blocks with shm_revoke().
 *   Tiers        : decided by policy (client uid + kernel-reported priority).
 *                  safety     - reserved share, never revoked
 *                  background - may be asked to shrink; forcibly revoked after a grace period
 *   Yield        : when a safety request does not fit, background holders get a pulse,
 *                  the safety request is held (deferred reply) for at most grace_ms, then
 *                  any blocks still held are revoked and the request is answered.
 *   Lifetime     : io_close_ocb returns every block and every reservation of a client.
 *   Hardening    : procmgr_ability drops unneeded abilities after start-up; slog2 audit.
 */

#define _QNX_SOURCE

struct aimem_ocb;
#define IOFUNC_OCB_T struct aimem_ocb

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <devctl.h>
#include <sys/dispatch.h>
#include <sys/iofunc.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/procfs.h>
#include <sys/procmgr.h>
#include <sys/resource.h>
#include <sys/slog2.h>
#include <sys/stat.h>
#include <time.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <pci/pci.h>
#include <openssl/evp.h>
#include <openssl/pem.h>

#include "aimem_proto.h"
#include "journal.h"
#include "recovery.h"

#define ALIGN_UP(v, a) (((uint64_t)(v) + ((uint64_t)(a) - 1ULL)) & ~((uint64_t)(a) - 1ULL))
#define MAX_PENDING 16
#define MAX_SUBSCRIBERS 32
#define CFG_MAX_UIDS 16

/* ------------------------------------------------------------------ types */

typedef struct aimem_ocb {
    iofunc_ocb_t    hdr;
    pid_t           pid;
    uint32_t        uid;
    bool            notify_set;
    rcvid_t         notify_rcvid;
    struct sigevent notify_ev;
    int32_t         budget_tid;     /* thread already put on a CPU budget, 0 = none */
    bool            level_set;      /* subscribed to pressure-level changes */
    rcvid_t         level_rcvid;
    struct sigevent level_ev;
    uint32_t        weights_ok;     /* bit i: this connection passed the checks for g.models[i] */
    uint64_t        start_time;     /* client process start time (kernel-reported, read once in ocb_calloc, used for the journal) */
    int32_t         wslot;          /* the weight journal slot of this connection's process (shared per process, reference-counted); -1 means none */
} aimem_ocb_t;

typedef struct {
    bool     any;
    uint32_t n;
    uint32_t uid[CFG_MAX_UIDS];
} uidset_t;

#define KIND_MODEL 0U
#define KIND_ASSET 1U   /* read-only data that is not a model: HD-map tiles, calibration, ... */

typedef struct {
    bool     in_use;
    uint32_t id;
    uint32_t tier;
    uint32_t kind;
    bool     sig_verified;   /* Ed25519 signature checked at load */
    bool     has_readers;    /* if set, only these uids may map the entry */
    uidset_t readers;
    char     name[AIMEM_MAX_NAME_LEN];
    uint64_t offset;
    uint64_t size;
    uint64_t checksum;
    uint64_t ws_reserved;    /* charged to the pool at registration */
    uint64_t ws_used;        /* part of ws_reserved currently handed to clients */
    uint32_t nready;         /* pre-created blocks waiting to be handed out */
    int      ready[AIMEM_MAX_BLOCKS];
    jnl_obj_t ready_obj[AIMEM_MAX_BLOCKS];   /* (dev,ino) of each ready[] block, taken at creation, so the allocation path does not fstat again */
} model_t;

typedef struct {
    bool         in_use;
    uint32_t     id;
    uint32_t     tier;
    uint32_t     model_id;
    pid_t        pid;
    uint32_t     prio;
    aimem_ocb_t *ocb;
    uint32_t     nblocks;
    int          fd[AIMEM_MAX_BLOCKS];
    jnl_obj_t    obj[AIMEM_MAX_BLOCKS];  /* (dev,ino) of each fd[] block, used for the journal */
    int32_t      jslot;                  /* journal slot, -1 means none (freed at 0 blocks) */
    uint64_t     start_time;             /* holder process start time, copied from the OCB at creation */
    uint32_t     target;         /* == nblocks when no reclaim is pending */
    uint64_t     deadline_ns;    /* valid when target < nblocks */
    uint64_t     created_ns;
} arena_t;

typedef struct {
    bool             in_use;
    rcvid_t          rcvid;
    aimem_ocb_t     *ocb;
    unsigned         dcmd;
    aimem_arena_op_t req;
    uint32_t         tier;
    uint32_t         prio;
    uint64_t         start_ns;
    uint64_t         deadline_ns;
    uint32_t         reclaimed;
} pending_t;

typedef struct {
    uint64_t pool_bytes;
    uint64_t vault_bytes;
    uint64_t block_bytes;
    char     typed_mem[AIMEM_MAX_PATH_LEN]; /* empty: system RAM; else e.g. "/below4G" */
    uint32_t pci_vid, pci_did, pci_bar;
    /* pci_vid != 0: arena blocks are carved out of this PCI BAR */
    uint32_t handle_limit;      /* our RLIMIT_SHM_HANDLES_NP (QNX default is 50); only arena blocks use handles */
    char     pubkey[AIMEM_MAX_PATH_LEN];    /* Ed25519 public key (PEM); empty: no signature check */
    bool     require_sig;                   /* refuse every image without a valid <file>.sig */
    uidset_t safety_uids;
    uint32_t safety_min_prio;
    uint64_t safety_reserved;
    uidset_t bg_uids;
    uint32_t bg_grace_ms;
    uint32_t bg_cpu_budget_pct;   /* 0: off. Else SCHED_SPORADIC budget for background callers */
    uint32_t bg_cpu_period_ms;
    uint32_t bg_cpu_low_prio;
    uint32_t elevated_pct;
    uint32_t critical_pct;
    uint32_t recovery_grace_ms;   /* [recovery] grace_ms: how long after a restart to wait for a background-tier holder to release the old object on its own; default 2000, range 100..60000 */
    uidset_t loader_uids;
    uint32_t nmanifest;      /* models loaded at start-up, before /dev/aimem appears */
    struct {
        char     name[AIMEM_MAX_NAME_LEN];
        char     file[AIMEM_MAX_PATH_LEN];
        uint32_t tier;
        uint64_t ws_bytes;
        uint32_t kind;
        bool     has_readers;
        uidset_t readers;
    } manifest[AIMEM_MAX_MODELS];
} cfg_t;

/* Own_Object capacity: vault 1 + arena blocks + pre-built blocks (design component 4) */
#define OWN_MAX (1u + AIMEM_MAX_ARENAS * AIMEM_MAX_BLOCKS + AIMEM_MAX_MODELS * AIMEM_MAX_BLOCKS)
typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t  wake;
    slog2_buffer_t  slog;

    int       tymem_fd;    /* typed-memory object backing arena blocks, or -1 */
    /* PCI BAR backend: every block is carved at start-up (creating physical objects needs abilities
     * that are dropped afterwards), handed out, zeroed on release and reused. */
    pthread_mutex_t dev_lock;
    uint32_t  dev_n;
    int       dev_fd[AIMEM_MAX_ARENAS];
    jnl_obj_t dev_obj[AIMEM_MAX_ARENAS];
    uint8_t  *dev_ptr[AIMEM_MAX_ARENAS];
    bool      dev_used[AIMEM_MAX_ARENAS];
    bool      dev_old[AIMEM_MAX_ARENAS];   /* blocks quarantined because a surviving previous-generation holder occupies them: not zeroed, not allocated, freed only after the old entry is cleared (3.7 fix) */
    uint64_t  bar_paddr, bar_size;
    /* PCI BAR journal-corruption guard (all protected by dev_lock; unused and left at init on the RAM and typed-memory backends).
     * When bar_guard is true, new block allocation is refused (see bar_guard_update); dev_unk records blocks that cannot be
     * confirmed free while the journal is untrusted, so they are neither zeroed nor allocated, and are zeroed back into the pool only when the guard is lifted. */
    bool      bar_guard;
    bool      dev_unk[AIMEM_MAX_ARENAS];
    uint64_t  bar_refused;       /* number of new block allocations refused by the guard */
    uint64_t  bar_audit_ns;      /* time the last "refused" audit was written (0 = none yet), for rate limiting */
    EVP_PKEY *pubkey;      /* loaded before /dev/aimem appears */
    uint64_t  n_sig_ok, n_sig_rejected;
    int       vault_fd;
    jnl_obj_t vault_obj;   /* the vault's (dev,ino), used by weight journal entries */
    uint8_t  *vault_base;
    uint64_t  vault_used;
    model_t   models[AIMEM_MAX_MODELS];
    uint32_t  next_model_id;

    arena_t   arenas[AIMEM_MAX_ARENAS];
    uint32_t  next_arena_id;
    uint64_t  used_safety;
    uint64_t  used_bg;
    uint64_t  safety_committed;

    pending_t pending[MAX_PENDING];

    uint64_t  n_notified, n_yielded, n_forced, n_ocb_reclaims, n_oom, n_denied;

    uint32_t     level;
    uint64_t     n_level_changes;

    uint64_t     n_wmap_ok, n_wmap_refused;   /* weight mmaps answered / refused by io_mmap */
    aimem_ocb_t *subs[MAX_SUBSCRIBERS];
    /* restart recovery: the state journal (a named shared-memory mapping) and old-usage accounts */
    jnl_file_t  *jnl;             /* the mapping of /aimem_journal */
    uint64_t     legacy[2];       /* readable old entries' bytes, by tier */
    uint64_t     unattr[2];       /* unattributed old usage, by tier */
    bool         lost_unacked;    /* journal loss not yet acknowledged, level pinned to critical */
    uint32_t     jnl_lost;        /* persisted journal-loss count (including this time) */
    uint64_t     n_rec_cleared;   /* number of old entries cleared (incremented by old_entry_clear) */
    uint64_t     n_rec_killed;    /* number of old holders terminated during recovery (incremented by task 5.2; only defined and read here) */
    uint64_t     generation;      /* current generation: this driver process's start time */
    /* journal slot occupancy tables (all protected by g.lock). jslot_old records the slots of the previous generation's
     * readable entries: these slots must not be reused until the recovery logic clears the matching old entry, and the code
     * that clears an old entry must also set jslot_old[slot] to false. */
    bool         jslot_used[JNL_SLOTS];   /* occupied by the current generation */
    bool         jslot_old[JNL_SLOTS];    /* occupied by an old-generation entry */
    /* weight slots are shared per process (pid+start_time): several connections of one process share one slot, cleared only when the reference count reaches 0.
     * index = slot number - JNL_ARENA_SLOTS; refs>0 means the slot is occupied by the current generation. Protected by g.lock. */
    struct { int32_t pid; uint64_t start_time; uint32_t refs; } wproc[JNL_WEIGHT_SLOTS];
    /* the Own_Object set (requirement 4.5): the (dev,ino) of every object this instance created, used during recovery to rule out false matches from ino reuse */
    pthread_mutex_t own_lock;     /* leaf lock: no other locking function is called while it is held */
    jnl_obj_t    own[OWN_MAX];
    uint32_t     own_n;
} state_t;

static state_t g;
static cfg_t   cfg;
static bool    g_loading_manifest;   /* loading the manifest at start-up: while the guard is active, pre-built blocks may be deferred (see register_model) */

static resmgr_connect_funcs_t g_connect_funcs;
static resmgr_io_funcs_t      g_io_funcs;
static iofunc_attr_t          g_attr;
static iofunc_funcs_t         g_ocb_funcs;
static iofunc_mount_t         g_mount;

/* ---------------------------------------------------------------- helpers */

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static uint64_t fnv1a(const uint8_t *p, size_t n) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ULL; }
    return h;
}

#define AUDIT(sev, ...)                                                   \
    do {                                                                  \
        if (g.slog) slog2f(g.slog, 0, (sev), __VA_ARGS__);                \
    } while (0)

static bool uid_in(const uidset_t *s, uint32_t uid) {
    if (s->any) return true;
    for (uint32_t i = 0; i < s->n; i++) if (s->uid[i] == uid) return true;
    return false;
}

/* take an accounting snapshot for recovery.c's pure functions to compute admission and free space */
static rc_acct_t acct_snapshot(void) {
    rc_acct_t a;
    a.pool_bytes = cfg.pool_bytes;
    a.safety_reserved = cfg.safety_reserved;
    a.used_safety = g.used_safety;
    a.used_bg = g.used_bg;
    a.legacy[0] = g.legacy[0]; a.legacy[1] = g.legacy[1];
    a.unattr[0] = g.unattr[0]; a.unattr[1] = g.unattr[1];
    return a;
}

/* free = pool capacity - (current-generation usage + old-entry usage + unattributed usage) */
static uint64_t free_bytes(void) {
    rc_acct_t a = acct_snapshot();
    return recovery_free_bytes(&a);
}

static model_t *model_by_id(uint32_t id) {
    for (int i = 0; i < AIMEM_MAX_MODELS; i++)
        if (g.models[i].in_use && g.models[i].id == id) return &g.models[i];
    return NULL;
}

static arena_t *arena_by_id(uint32_t id) {
    for (int i = 0; i < AIMEM_MAX_ARENAS; i++)
        if (g.arenas[i].in_use && g.arenas[i].id == id) return &g.arenas[i];
    return NULL;
}

/* ----------------------------------------------------------------- config */

static char *trim(char *s) {
    while (*s == ' ' || *s == '\t') s++;
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) s[--n] = '\0';
    return s;
}

static int parse_uids(const char *v, uidset_t *s) {
    memset(s, 0, sizeof(*s));
    if (strcmp(v, "*") == 0) { s->any = true; return 0; }
    char tmp[160], *save = NULL;
    snprintf(tmp, sizeof(tmp), "%s", v);
    for (char *t = strtok_r(tmp, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
        char *e = NULL;
        t = trim(t);
        unsigned long u = strtoul(t, &e, 10);
        if (*t == '\0' || *e != '\0' || s->n >= CFG_MAX_UIDS) return -1;
        s->uid[s->n++] = (uint32_t)u;
    }
    return s->n ? 0 : -1;
}

static void cfg_defaults(void) {
    memset(&cfg, 0, sizeof(cfg));
    cfg.pool_bytes = 96ULL << 20;
    cfg.vault_bytes = 64ULL << 20;
    cfg.block_bytes = 2ULL << 20;
    cfg.safety_uids.n = 1;          /* secure default: only root is safety/background/loader */
    cfg.safety_min_prio = 50;
    cfg.safety_reserved = 32ULL << 20;
    cfg.bg_uids.n = 1;
    cfg.bg_grace_ms = 50;
    cfg.handle_limit = 4096;
    cfg.bg_cpu_period_ms = 100;
    cfg.bg_cpu_low_prio = 1;
    cfg.elevated_pct = 25;
    cfg.critical_pct = 10;
    cfg.recovery_grace_ms = 2000;   /* requirement 4.2: default 2000 ms when unconfigured */
    cfg.loader_uids.n = 1;
}

/* 0 ok, ENOENT missing (defaults kept), EINVAL bad syntax (refuse to start). */
static int cfg_load(const char *path) {
    FILE *fp = fopen(path, "r");
    if (!fp) return errno == ENOENT ? ENOENT : errno;
    enum { S_NONE, S_POOL, S_SAFETY, S_BG, S_LOADER, S_MODEL, S_PRESSURE, S_TRUST, S_RECOVERY } sec = S_NONE;
    char line[256];
    int ln = 0, rc = 0;
    while (fgets(line, sizeof(line), fp)) {
        ln++;
        char *hash = strchr(line, '#');
        if (hash) *hash = '\0';
        char *s = trim(line);
        if (!*s) continue;
        if (*s == '[') {
            char *end = strchr(s, ']');
            if (!end) { rc = EINVAL; fprintf(stderr, "config:%d: bad section\n", ln); break; }
            *end = '\0';
            const char *nm = trim(s + 1);
            if (!strcmp(nm, "pool")) sec = S_POOL;
            else if (!strcmp(nm, "tier safety")) sec = S_SAFETY;
            else if (!strcmp(nm, "tier background")) sec = S_BG;
            else if (!strcmp(nm, "loader")) sec = S_LOADER;
            else if (!strcmp(nm, "pressure")) sec = S_PRESSURE;
            else if (!strcmp(nm, "trust")) sec = S_TRUST;
            else if (!strcmp(nm, "recovery")) sec = S_RECOVERY;
            else if ((!strncmp(nm, "model ", 6) || !strncmp(nm, "asset ", 6)) && cfg.nmanifest < AIMEM_MAX_MODELS) {
                bool asset = !strncmp(nm, "asset ", 6);
                const char *mn = trim((char *)nm + 6);
                if (!*mn || strlen(mn) >= AIMEM_MAX_NAME_LEN) { rc = EINVAL; fprintf(stderr, "config:%d: bad model name\n", ln); break; }
                memset(&cfg.manifest[cfg.nmanifest], 0, sizeof(cfg.manifest[0]));
                snprintf(cfg.manifest[cfg.nmanifest].name, AIMEM_MAX_NAME_LEN, "%s", mn);
                cfg.manifest[cfg.nmanifest].kind = asset ? KIND_ASSET : KIND_MODEL;
                cfg.nmanifest++;
                sec = S_MODEL;
            }
            else { rc = EINVAL; fprintf(stderr, "config:%d: unknown section '%s'\n", ln, nm); break; }
            continue;
        }
        char *eq = strchr(s, '=');
        if (!eq) { rc = EINVAL; fprintf(stderr, "config:%d: expected key=value\n", ln); break; }
        *eq = '\0';
        char *k = trim(s), *v = trim(eq + 1), *e = NULL;
        unsigned long long n = strtoull(v, &e, 10);
        bool num = (*v && !*e), ok = false;
        if (sec == S_POOL && num && !strcmp(k, "total_mb")) { cfg.pool_bytes = n << 20; ok = true; }
        else if (sec == S_POOL && num && !strcmp(k, "vault_mb")) { cfg.vault_bytes = n << 20; ok = true; }
        else if (sec == S_POOL && !strcmp(k, "pci_device")) {
            unsigned vid = 0, did = 0;
            char tail = 0;
            ok = sscanf(v, "%x:%x%c", &vid, &did, &tail) == 2 && vid && vid < 0xffff && did < 0xffff;
            cfg.pci_vid = vid;
            cfg.pci_did = did;
        }
        else if (sec == S_POOL && num && !strcmp(k, "handle_limit")) { cfg.handle_limit = (uint32_t)n; ok = n >= 64 && n <= 65536; }
        else if (sec == S_POOL && num && !strcmp(k, "pci_bar")) { cfg.pci_bar = (uint32_t)n; ok = n <= 5; }
        else if (sec == S_POOL && !strcmp(k, "typed_mem")) {
            ok = v[0] == '/' && strlen(v) < sizeof(cfg.typed_mem);
            if (ok) snprintf(cfg.typed_mem, sizeof(cfg.typed_mem), "%s", v);
        }
        else if (sec == S_POOL && num && !strcmp(k, "block_kb")) { cfg.block_bytes = n << 10; ok = n >= 4 && (n % 4) == 0; }
        else if (sec == S_SAFETY && !strcmp(k, "uids")) ok = !parse_uids(v, &cfg.safety_uids);
        else if (sec == S_SAFETY && num && !strcmp(k, "min_priority")) { cfg.safety_min_prio = (uint32_t)n; ok = n < 256; }
        else if (sec == S_SAFETY && num && !strcmp(k, "reserved_mb")) { cfg.safety_reserved = n << 20; ok = true; }
        else if (sec == S_BG && !strcmp(k, "uids")) ok = !parse_uids(v, &cfg.bg_uids);
        else if (sec == S_BG && num && !strcmp(k, "cpu_budget_pct")) { cfg.bg_cpu_budget_pct = (uint32_t)n; ok = n <= 100; }
        else if (sec == S_BG && num && !strcmp(k, "cpu_period_ms")) { cfg.bg_cpu_period_ms = (uint32_t)n; ok = n >= 1 && n <= 10000; }
        else if (sec == S_BG && num && !strcmp(k, "cpu_low_priority")) { cfg.bg_cpu_low_prio = (uint32_t)n; ok = n >= 1 && n < 255; }
        else if (sec == S_BG && num && !strcmp(k, "grace_ms")) { cfg.bg_grace_ms = (uint32_t)n; ok = n <= 10000; }
        else if (sec == S_LOADER && !strcmp(k, "uids")) ok = !parse_uids(v, &cfg.loader_uids);
        else if (sec == S_TRUST && !strcmp(k, "pubkey")) {
            ok = v[0] == '/' && strlen(v) < sizeof(cfg.pubkey);
            if (ok) snprintf(cfg.pubkey, sizeof(cfg.pubkey), "%s", v);
        }
        else if (sec == S_TRUST && !strcmp(k, "require")) { cfg.require_sig = !strcmp(v, "yes"); ok = cfg.require_sig || !strcmp(v, "no"); }
        else if (sec == S_PRESSURE && num && !strcmp(k, "elevated_pct")) { cfg.elevated_pct = (uint32_t)n; ok = n <= 100; }
        else if (sec == S_PRESSURE && num && !strcmp(k, "critical_pct")) { cfg.critical_pct = (uint32_t)n; ok = n <= 100; }
        else if (sec == S_RECOVERY && !strcmp(k, "grace_ms")) {
            /* a non-number, a negative (strtoull wraps to a huge value), or out of range all refuse to start, with the range stated */
            ok = num && *v != '-' && n >= 100 && n <= 60000;
            if (ok) cfg.recovery_grace_ms = (uint32_t)n;
            else fprintf(stderr, "config:%d: [recovery] grace_ms must be an integer in 100..60000\n", ln);
        }
        else if (sec == S_MODEL && !strcmp(k, "file")) {
            ok = strlen(v) < AIMEM_MAX_PATH_LEN && v[0] == '/';
            if (ok) snprintf(cfg.manifest[cfg.nmanifest - 1].file, AIMEM_MAX_PATH_LEN, "%s", v);
        }
        else if (sec == S_MODEL && !strcmp(k, "tier")) {
            ok = (!strcmp(v, "safety") || !strcmp(v, "background")) && cfg.manifest[cfg.nmanifest - 1].kind == KIND_MODEL;
            cfg.manifest[cfg.nmanifest - 1].tier = !strcmp(v, "safety") ? AIMEM_TIER_SAFETY : AIMEM_TIER_BACKGROUND;
        }
        else if (sec == S_MODEL && num && !strcmp(k, "workspace_mb")) {
            cfg.manifest[cfg.nmanifest - 1].ws_bytes = n << 20;
            ok = cfg.manifest[cfg.nmanifest - 1].kind == KIND_MODEL; /* assets have no working memory */
        }
        else if (sec == S_MODEL && !strcmp(k, "readers")) {
            ok = !parse_uids(v, &cfg.manifest[cfg.nmanifest - 1].readers);
            cfg.manifest[cfg.nmanifest - 1].has_readers = ok;
        }
        if (!ok) { rc = EINVAL; fprintf(stderr, "config:%d: invalid '%s'\n", ln, k); break; }
    }
    fclose(fp);
    for (uint32_t i = 0; !rc && i < cfg.nmanifest; i++)
        if (!cfg.manifest[i].file[0]) { fprintf(stderr, "config: model '%s' has no file=\n", cfg.manifest[i].name); rc = EINVAL; }
    if (!rc && cfg.pci_vid && cfg.typed_mem[0]) { fprintf(stderr, "config: pci_device and typed_mem exclude each other\n"); rc = EINVAL; }
    if (!rc && cfg.require_sig && !cfg.pubkey[0]) { fprintf(stderr, "config: [trust] require=yes needs pubkey=\n"); rc = EINVAL; }
    if (!rc && cfg.critical_pct > cfg.elevated_pct) { fprintf(stderr, "config: critical_pct > elevated_pct\n"); rc = EINVAL; }
    if (!rc && cfg.safety_reserved > cfg.pool_bytes) { fprintf(stderr, "config: reserved_mb > total_mb\n"); rc = EINVAL; }
    if (!rc && cfg.pool_bytes / cfg.block_bytes < 1) { fprintf(stderr, "config: pool smaller than one block\n"); rc = EINVAL; }
    return rc;
}

/* Tier from policy: uid + priority reported by the kernel. The message body is never trusted. */
static int resolve_tier(const aimem_ocb_t *o, uint32_t prio, uint32_t *tier) {
    if (uid_in(&cfg.safety_uids, o->uid) && prio >= cfg.safety_min_prio) { *tier = AIMEM_TIER_SAFETY; return EOK; }
    if (uid_in(&cfg.bg_uids, o->uid)) { *tier = AIMEM_TIER_BACKGROUND; return EOK; }
    return EACCES;
}

/* --------------------------------------------------------------- blocks */
/* ------------------------------------------------------ Own_Object set
 * After an object is destroyed its ino can be reused by a new object, so the recovery logic needs to know which (dev,ino) belong to this instance.
 * Registration is a single fstat and a memory write; a failure only logs and does not affect the allocation result. */
/* When out is non-NULL, returns the object's (dev,ino) for the journal. fstat failure returns errno (without dev/ino it cannot be accounted,
 * so the caller must treat it as a creation failure); a full set only logs and is not a failure. */
static int own_add(int fd, const char *what, jnl_obj_t *out) {
    struct stat st;
    if (fstat(fd, &st) != 0) {
        int e = errno;
        AUDIT(SLOG2_WARNING, "own: fstat(%s) failed errno=%d; object not registered", what, e);
        return e;
    }
    if (out) {
        out->dev = (uint64_t)st.st_dev;
        out->ino = (uint64_t)st.st_ino;
    }
    pthread_mutex_lock(&g.own_lock);
    if (g.own_n >= OWN_MAX) {
        pthread_mutex_unlock(&g.own_lock);
        AUDIT(SLOG2_WARNING, "own: set full (%u); %s dev=%llu ino=%llu not registered", (unsigned)OWN_MAX, what,
              (unsigned long long)st.st_dev, (unsigned long long)st.st_ino);
        return EOK;
    }
    g.own[g.own_n].dev = (uint64_t)st.st_dev;
    g.own[g.own_n].ino = (uint64_t)st.st_ino;
    g.own_n++;
    pthread_mutex_unlock(&g.own_lock);
    return EOK;
}

/* ------------------------------------------------------ state journal writes (requirements 1.2, 1.3, 1.5, 1.6, 7.1)
 * All memory writes (the journal object is mmap'd at start-up), no file I/O or messages; the caller holds g.lock. */

/* read a process's start time (the kernel-reported value only). Returns EOK on success, else errno (ENOENT if the process has exited). */
static int proc_start_time(pid_t pid, uint64_t *t) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/as", (int)pid);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return errno;
    procfs_info info;
    int rc = devctl(fd, DCMD_PROC_INFO, &info, sizeof(info), NULL);
    close(fd);
    if (rc != EOK) return rc;
    *t = (uint64_t)info.start_time;
    return EOK;
}

/* PCI BAR backend: find a block index by descriptor, -1 if not found. dev_fd does not change after start-up, so no lock is needed. */
static int dev_index_of_fd(int fd) {
    for (uint32_t i = 0; i < g.dev_n; i++) if (g.dev_fd[i] == fd) return (int)i;
    return -1;
}

/* allocate an empty slot: occupied by neither the current generation nor an old-generation entry. -1 if none free. */
static int32_t jslot_alloc(uint32_t kind) {
    uint32_t lo = (kind == JNL_KIND_ARENA) ? 0u : JNL_ARENA_SLOTS;
    uint32_t hi = (kind == JNL_KIND_ARENA) ? JNL_ARENA_SLOTS : JNL_SLOTS;
    for (uint32_t i = lo; i < hi; i++) {
        if (!g.jslot_used[i] && !g.jslot_old[i]) { g.jslot_used[i] = true; return (int32_t)i; }
    }
    return -1;
}

/* clear and free a current-generation slot, setting *slot to -1 */
static void jslot_release(int32_t *slot) {
    if (*slot < 0) return;
    if (g.jnl) jnl_clear(g.jnl, (uint32_t)*slot);
    g.jslot_used[*slot] = false;
    *slot = -1;
}

/* get this process's (pid+start_time) weight slot: if one exists, bump its reference count, otherwise allocate a new slot and write a journal entry.
 * -1 if no slot is free. Memory operations only; the caller holds g.lock. */
static int32_t wslot_acquire(pid_t pid, uint64_t start_time, uint32_t tier) {
    for (uint32_t i = 0; i < JNL_WEIGHT_SLOTS; i++) {
        if (g.wproc[i].refs && g.wproc[i].pid == (int32_t)pid && g.wproc[i].start_time == start_time) {
            g.wproc[i].refs++;
            return (int32_t)(JNL_ARENA_SLOTS + i);
        }
    }
    int32_t s = jslot_alloc(JNL_KIND_WEIGHTS);
    if (s < 0) return -1;
    uint32_t i = (uint32_t)s - JNL_ARENA_SLOTS;
    g.wproc[i].pid = (int32_t)pid;
    g.wproc[i].start_time = start_time;
    g.wproc[i].refs = 1;
    jnl_entry_t e;
    memset(&e, 0, sizeof(e));
    e.kind = JNL_KIND_WEIGHTS;
    e.generation = g.generation;
    e.pid = (int32_t)pid;
    e.tier = tier;
    e.start_time = start_time;
    e.bytes = 0;
    e.nobj = 1;
    e.obj[0] = g.vault_obj;
    if (g.jnl) jnl_put(g.jnl, (uint32_t)s, &e);
    return s;
}

/* release one connection's reference to a weight slot; the journal entry is cleared and the slot returned only when the last reference is released */
static void wslot_release(int32_t *slot) {
    if (*slot < (int32_t)JNL_ARENA_SLOTS) { *slot = -1; return; }
    uint32_t i = (uint32_t)*slot - JNL_ARENA_SLOTS;
    if (i < JNL_WEIGHT_SLOTS && g.wproc[i].refs > 0 && --g.wproc[i].refs == 0) {
        memset(&g.wproc[i], 0, sizeof(g.wproc[i]));
        int32_t s = *slot;
        jslot_release(&s);
    }
    *slot = -1;
}

/* write the arena's current state into its slot; at 0 blocks, clear and free the slot */
static void arena_jnl_sync(arena_t *a) {
    if (!g.jnl || a->jslot < 0) return;
    if (a->nblocks == 0) { jslot_release(&a->jslot); return; }
    jnl_entry_t e;
    memset(&e, 0, sizeof(e));
    e.kind = JNL_KIND_ARENA;
    e.generation = g.generation;
    e.pid = (int32_t)a->pid;
    e.tier = a->tier;
    e.start_time = a->start_time;
    e.bytes = (uint64_t)a->nblocks * cfg.block_bytes;
    e.nobj = a->nblocks;
    for (uint32_t i = 0; i < a->nblocks; i++) e.obj[i] = a->obj[i];
    /* PCI BAR backend: record the occupied block indices, used after a restart to quarantine a surviving holder's blocks (blockmap is 0 on other backends) */
    if (g.dev_n)
        for (uint32_t i = 0; i < a->nblocks; i++) {
            int bi = dev_index_of_fd(a->fd[i]);
            if (bi >= 0 && bi < 64) e.blockmap |= 1ULL << bi;
        }
    jnl_put(g.jnl, (uint32_t)a->jslot, &e);
}
/* called before destruction (the descriptor is still valid). Only logs if not found. */
static void own_remove(int fd) {
    struct stat st;
    if (fstat(fd, &st) != 0) {
        AUDIT(SLOG2_WARNING, "own: fstat before destroy failed errno=%d; entry may be stale", errno);
        return;
    }
    bool found = false;
    pthread_mutex_lock(&g.own_lock);
    for (uint32_t i = 0; i < g.own_n; i++) {
        if (g.own[i].dev == (uint64_t)st.st_dev && g.own[i].ino == (uint64_t)st.st_ino) {
            g.own[i] = g.own[--g.own_n];   /* unordered set: fill the gap with the last element */
            found = true;
            break;
        }
    }
    pthread_mutex_unlock(&g.own_lock);
    if (!found)
        AUDIT(SLOG2_WARNING, "own: dev=%llu ino=%llu not in set at destroy", (unsigned long long)st.st_dev,
              (unsigned long long)st.st_ino);
}

/* minimum interval between guard-refusal audits: 10 s (rate limit, to avoid a client's repeated retries flooding the log) */
#define BAR_AUDIT_INTERVAL_NS (10ULL * 1000000000ULL)
/* record one new-block allocation refused by the guard: the count increments each time, an audit at most once per 10 s. Takes dev_lock itself; the caller must not hold it. */
static void bar_guard_note_refusal(const char *path, int pid) {
    bool audit = false;
    uint64_t total;
    uint64_t now = now_ns();
    pthread_mutex_lock(&g.dev_lock);
    total = ++g.bar_refused;
    if (rc_bar_audit_allow(g.bar_audit_ns, now, BAR_AUDIT_INTERVAL_NS)) { g.bar_audit_ns = now ? now : 1; audit = true; }
    pthread_mutex_unlock(&g.dev_lock);
    if (audit)
        AUDIT(SLOG2_WARNING, "BARGUARD: new block refused (EAGAIN) path=%s pid=%d refused_total=%llu: journal untrusted "
              "(unattributed or unacked journal loss); root must run 'aimemctl recovery clear-unattributed' and/or 'ack'",
              path, pid, (unsigned long long)total);
}
/*
 * recompute the PCI BAR journal-corruption guard (the caller holds g.lock, or this is the single-threaded start-up stage).
 * condition = unattr[0] + unattr[1] > 0 or lost_unacked: the driver does not know which blocks an old holder occupies, so a new allocation may overlap them.
 * when the condition goes from true to false, zero the quarantined unknown blocks (dev_unk) back into the pool: they were either never occupied (zeroed on release),
 * or occupied by an old holder, with root taking responsibility when it clears/acknowledges; zeroing guarantees old data is never handed to a new client.
 * returns immediately on non-PCI BAR backends, changing nothing.
 */
static void bar_guard_update(void) {
    if (!g.dev_n) return;
    bool on = rc_bar_guard_active(g.unattr, g.lost_unacked ? 1 : 0) != 0;
    uint32_t released = 0;
    pthread_mutex_lock(&g.dev_lock);
    bool was = g.bar_guard;
    g.bar_guard = on;
    if (!on) {
        for (uint32_t i = 0; i < g.dev_n; i++) {
            if (!g.dev_unk[i]) continue;
            memset(g.dev_ptr[i], 0, cfg.block_bytes);
            g.dev_unk[i] = false;
            g.dev_used[i] = false;
            released++;
        }
    }
    pthread_mutex_unlock(&g.dev_lock);
    if (was != on)
        AUDIT(SLOG2_WARNING, "BARGUARD: %s (unattributed=%llu lost_unacked=%d), unknown blocks zeroed and released=%u",
              on ? "ACTIVE, new block allocation paused" : "CLEARED, new block allocation resumed",
              (unsigned long long)(g.unattr[0] + g.unattr[1]), (int)g.lost_unacked, released);
    if (was && !on) pthread_cond_signal(&g.wake);   /* let the reaper refill deferred pre-built blocks and handle queued requests */
}
static int block_create(int *out_fd, jnl_obj_t *out_obj) {
    if (g.dev_n) {
        int e = ENOMEM;
        bool guarded;
        pthread_mutex_lock(&g.dev_lock);
        guarded = g.bar_guard;
        for (uint32_t i = 0; i < g.dev_n && !guarded; i++) {
            if (g.dev_used[i]) continue;
            g.dev_used[i] = true;
            *out_fd = g.dev_fd[i];
            *out_obj = g.dev_obj[i];
            e = EOK;
            break;
        }
        pthread_mutex_unlock(&g.dev_lock);
        if (guarded) {   /* both pre-built blocks and arena blocks are created here, so the guard takes effect in one place */
            bar_guard_note_refusal("block_create", 0);
            return EAGAIN;
        }
        return e;
    }
    int fd = shm_open(SHM_ANON, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return errno;
    /* With a typed-memory backend the third argument is the typed-memory fd (opened with
     * POSIX_TYPED_MEM_ALLOCATE; ALLOCATE_CONTIG makes this call fail with EBADF). */
    int flags = SHMCTL_ANON | SHMCTL_REVOCABLE | SHMCTL_SEAL | (g.tymem_fd >= 0 ? SHMCTL_TYMEM : 0);
    uint64_t arg = g.tymem_fd >= 0 ? (uint64_t)g.tymem_fd : 0;
    if (shm_ctl(fd, flags, arg, cfg.block_bytes) != 0) {
        int e = errno;
        close(fd);
        return e;
    }
    /* one fstat both registers Own_Object and obtains the (dev,ino) for the journal; pre-built blocks are created here too, and the PCI BAR path returned early above.
     * without dev/ino the journal cannot be written, so treat it as a creation failure; a holding that is not recorded is not allowed. */
    int oe = own_add(fd, "block", out_obj);
    if (oe != EOK) { close(fd); return oe; }
    *out_fd = fd;
    return EOK;
}

/* Give a block back. System RAM / typed memory: destroy it. PCI BAR: zero it and reuse it. Callers have
 * already revoked every client mapping, so zeroing here means no data reaches the next client. */
static void block_release(int fd) {
    if (!g.dev_n) { own_remove(fd); close(fd); return; }
    pthread_mutex_lock(&g.dev_lock);
    for (uint32_t i = 0; i < g.dev_n; i++) {
        if (g.dev_fd[i] != fd) continue;
        memset(g.dev_ptr[i], 0, cfg.block_bytes);
        g.dev_used[i] = false;
        break;
    }
    pthread_mutex_unlock(&g.dev_lock);
}

static void account(uint32_t tier, int64_t delta) {
    if (tier == AIMEM_TIER_SAFETY) g.used_safety = (uint64_t)((int64_t)g.used_safety + delta);
    else g.used_bg = (uint64_t)((int64_t)g.used_bg + delta);
}

/* ------------------------------------------------------- handle quota
 * QNX limits how many handles a process may have created that nobody has used yet
 * (RLIMIT_SHM_HANDLES_NP). Only arena blocks still use handles, one per block, so the number of unused
 * handles is bounded by the memory a client is allowed to hold. When a block is taken back, shm_revoke()
 * also destroys its unused handle and returns the slot; closing the object alone does NOT (measured:
 * tests/p3_handle_revoke_probe.log). arena_trim() therefore always revokes before it releases. */
/* Release blocks [keep, nblocks) of an arena. revoke=true removes them from the client's
 * address space even if the client did not unmap them. */
static uint32_t arena_trim(arena_t *a, uint32_t keep, bool revoke) {
    uint32_t n = 0;
    while (a->nblocks > keep) {
        uint32_t i = --a->nblocks;
        /* revoke also destroys the block's handle if the client never used it (frees the handle slot) */
        if (revoke && a->pid > 0) (void)shm_revoke(a->fd[i], a->pid);
        block_release(a->fd[i]); /* destroyed, or (PCI BAR) zeroed: the next client never sees this data */
        a->fd[i] = -1;
        model_t *m = a->model_id ? model_by_id(a->model_id) : NULL;
        if (m) {
            if (m->ws_used >= cfg.block_bytes) m->ws_used -= cfg.block_bytes;
            pthread_cond_signal(&g.wake); /* reaper re-creates the reserved block off the critical path */
        } else {
            account(a->tier, -(int64_t)cfg.block_bytes);
        }
        n++;
    }
    if (a->target > a->nblocks) a->target = a->nblocks;
    /* sync the journal when the block count changed; release first then write, so a crash in between only over-counts the journal (conservative) */
    if (n || a->nblocks == 0) arena_jnl_sync(a);
    return n;
}

static void arena_destroy(arena_t *a) {
    arena_trim(a, 0, true);
    memset(a, 0, sizeof(*a));
}

/* -------------------------------------------------------------- reclaim */

/* Bytes that background holders have already been asked to give back. */
static uint64_t pending_reclaim_bytes(void) {
    uint64_t b = 0;
    for (int i = 0; i < AIMEM_MAX_ARENAS; i++) {
        arena_t *a = &g.arenas[i];
        if (a->in_use && a->target < a->nblocks) b += (uint64_t)(a->nblocks - a->target) * cfg.block_bytes;
    }
    return b;
}

static void notify_holder(arena_t *a) {
    if (a->ocb && a->ocb->notify_set) {
        if (MsgDeliverEvent(a->ocb->notify_rcvid, &a->ocb->notify_ev) == -1) {
            AUDIT(SLOG2_WARNING, "notify pid=%d failed errno=%d; will revoke at deadline", (int)a->pid, errno);
        }
        g.n_notified++;
    }
}

/* Ask background arenas to shrink so that `need` more bytes become free.
 * Victims: lowest priority first, then the arena with the most blocks.
 * Holders without a registered notification are revoked immediately. Returns blocks revoked now. */
static uint32_t request_reclaim(uint64_t need, uint64_t now) {
    uint32_t forced_now = 0;
    uint64_t have = free_bytes() + pending_reclaim_bytes();
    while (have < need) {
        arena_t *v = NULL;
        for (int i = 0; i < AIMEM_MAX_ARENAS; i++) {
            arena_t *a = &g.arenas[i];
            if (!a->in_use || a->tier != AIMEM_TIER_BACKGROUND || a->target == 0) continue;
            if (!v || a->prio < v->prio || (a->prio == v->prio && a->target > v->target)) v = a;
        }
        if (!v) break;
        uint64_t short_by = need - have;
        uint32_t want = (uint32_t)((short_by + cfg.block_bytes - 1) / cfg.block_bytes);
        if (want > v->target) want = v->target;
        bool first_request = (v->target == v->nblocks);
        v->target -= want;
        have += (uint64_t)want * cfg.block_bytes;
        if (v->ocb && v->ocb->notify_set && cfg.bg_grace_ms > 0) {
            if (first_request) v->deadline_ns = now + (uint64_t)cfg.bg_grace_ms * 1000000ULL;
            AUDIT(SLOG2_NOTICE, "PRESSURE: ask arena=%u pid=%d to shrink %u->%u blocks within %u ms",
                  v->id, (int)v->pid, v->nblocks, v->target, cfg.bg_grace_ms);
            notify_holder(v);
        } else {
            uint32_t n = arena_trim(v, v->target, true);
            forced_now += n;
            g.n_forced += n;
            AUDIT(SLOG2_WARNING, "REVOKE: arena=%u pid=%d lost %u blocks (no notification registered)",
                  v->id, (int)v->pid, n);
        }
    }
    return forced_now;
}

/* Force-revoke blocks of arenas whose grace period expired. */
static void enforce_deadlines(uint64_t now) {
    for (int i = 0; i < AIMEM_MAX_ARENAS; i++) {
        arena_t *a = &g.arenas[i];
        if (!a->in_use || a->target >= a->nblocks || now < a->deadline_ns) continue;
        uint32_t n = arena_trim(a, a->target, true);
        g.n_forced += n;
        AUDIT(SLOG2_WARNING, "REVOKE: arena=%u pid=%d ignored pressure, %u blocks revoked", a->id, (int)a->pid, n);
    }
}

/* ------------------------------------------------------------- allocate */

/* Admission check for `add` more blocks in `tier`. Returns EOK, ENOMEM (never fits),
 * or EAGAIN (fits once background holders yield; only for safety). */
static int admit(uint32_t tier, model_t *m, uint32_t add) {
    uint64_t bytes = (uint64_t)add * cfg.block_bytes;
    if (m) return (m->ws_used + bytes <= m->ws_reserved) ? EOK : ENOMEM; /* reserved, already paid for */
    /* old usage (legacy and unattributed) is counted by tier; the logic is in recovery_admit */
    rc_acct_t a = acct_snapshot();
    switch (recovery_admit(&a, tier, bytes)) {
    case RA_OK:    return EOK;
    case RA_AGAIN: return EAGAIN;
    default:       return ENOMEM;
    }
}

/* Create the blocks and handles. Caller has checked admission and that the pool has room. */
static int grant(arena_t *a, aimem_arena_op_t *req, uint32_t add) {
    model_t *m = a->model_id ? model_by_id(a->model_id) : NULL;
    /* PCI BAR journal-corruption guard: a new block cannot be confirmed not to overlap an old holder, so just EAGAIN.
     * A model's pre-built blocks (m->nready) were built before the guard became active and are unaffected. g.bar_guard changes only while g.lock is held. */
    if (g.dev_n && g.bar_guard && !(m && m->nready >= add)) {
        bar_guard_note_refusal("grant", (int)a->pid);
        return EAGAIN;
    }
    /* take the journal slot before building blocks: with no free slot, EAGAIN and audit immediately, so every holding has a record (requirement 1.2) */
    if (a->jslot < 0) {
        a->jslot = jslot_alloc(JNL_KIND_ARENA);
        if (a->jslot < 0) {
            AUDIT(SLOG2_ERROR, "JOURNAL: no free arena slot, pid=%d request refused (EAGAIN)", (int)a->pid);
            return EAGAIN;
        }
    }
    req->first_block = a->nblocks;
    for (uint32_t k = 0; k < add; k++) {
        int fd = -1, e;
        jnl_obj_t obj = {0, 0};
        if (m && m->nready > 0) {
            --m->nready;
            fd = m->ready[m->nready];
            obj = m->ready_obj[m->nready];
            e = EOK;
        } else {
            e = block_create(&fd, &obj);
        }
        if (e == EOK && shm_create_handle(fd, a->pid, O_RDWR, &req->handles[k], SHM_CREATE_HANDLE_OPT_NOFD) != 0) {
            e = errno;
            block_release(fd);
        }
        if (e != EOK) {
            arena_trim(a, req->first_block, true); /* roll back this call */
            return e;
        }
        a->obj[a->nblocks] = obj;
        a->fd[a->nblocks++] = fd;
        if (m) m->ws_used += cfg.block_bytes;
        else account(a->tier, (int64_t)cfg.block_bytes);
    }
    a->target = a->nblocks;
    arena_jnl_sync(a);   /* write the journal before replying to the client (a pure memory write) */
    req->arena_id = a->id;
    req->tier = a->tier;
    req->server_pid = (uint32_t)getpid();
    req->nblocks = a->nblocks;
    req->block_bytes = cfg.block_bytes;
    return EOK;
}

static arena_t *arena_new(aimem_ocb_t *o, uint32_t tier, uint32_t prio, uint32_t model_id) {
    for (int i = 0; i < AIMEM_MAX_ARENAS; i++) {
        arena_t *a = &g.arenas[i];
        if (a->in_use) continue;
        memset(a, 0, sizeof(*a));
        for (int k = 0; k < AIMEM_MAX_BLOCKS; k++) a->fd[k] = -1;
        a->in_use = true;
        a->jslot = -1;
        a->start_time = o->start_time;
        a->id = ++g.next_arena_id;
        a->tier = tier;
        a->model_id = model_id;
        a->pid = o->pid;
        a->prio = prio;
        a->ocb = o;
        a->created_ns = now_ns();
        return a;
    }
    return NULL;
}

/* Executes ALLOC/GROW once there is room. On ALLOC, creates the arena. */
static int do_arena_op(aimem_ocb_t *o, unsigned dcmd, aimem_arena_op_t *req, uint32_t tier, uint32_t prio) {
    arena_t *a;
    if (dcmd == (unsigned)DCMD_AIMEM_ARENA_ALLOC) {
        a = arena_new(o, tier, prio, req->model_id);
        if (!a) return ENOSPC;
        int e = grant(a, req, req->add_blocks);
        if (e != EOK) memset(a, 0, sizeof(*a));
        return e;
    }
    a = arena_by_id(req->arena_id);
    if (!a || a->ocb != o) return ENOENT;
    return grant(a, req, req->add_blocks);
}

static void reply_arena(rcvid_t rcvid, int status, const aimem_arena_op_t *req) {
    if (status != EOK) {
        MsgError(rcvid, status);
        return;
    }
    struct {
        struct _io_devctl_reply o;
        aimem_arena_op_t  d;
    } r;
    memset(&r.o, 0, sizeof(r.o));
    r.o.nbytes = sizeof(r.d);
    r.d = *req;
    MsgReply(rcvid, EOK, &r, sizeof(r));
}

/* Try to answer held safety requests. Called whenever memory may have become free. */
static void service_pending(uint64_t now) {
    for (int i = 0; i < MAX_PENDING; i++) {
        pending_t *p = &g.pending[i];
        if (!p->in_use) continue;
        model_t *m = p->req.model_id ? model_by_id(p->req.model_id) : NULL;
        int adm = admit(p->tier, m, p->req.add_blocks);
        if (adm == EAGAIN && now >= p->deadline_ns) {
            enforce_deadlines(now);
            adm = admit(p->tier, m, p->req.add_blocks);
            if (adm == EAGAIN) adm = ENOMEM; /* nothing more can be taken back */
        }
        if (adm == EAGAIN) continue;
        int st = (adm == EOK) ? do_arena_op(p->ocb, p->dcmd, &p->req, p->tier, p->prio) : adm;
        p->req.waited_ms = (uint32_t)((now - p->start_ns) / 1000000ULL);
        p->req.reclaimed_blocks += p->reclaimed;
        if (st == ENOMEM) g.n_oom++;
        AUDIT(SLOG2_INFO, "GRANT(held): pid=%d blocks=%u status=%d waited=%u ms",
              (int)p->ocb->pid, p->req.add_blocks, st, p->req.waited_ms);
        reply_arena(p->rcvid, st, &p->req);
        memset(p, 0, sizeof(*p));
    }
}

static uint64_t next_deadline(void) {
    uint64_t d = UINT64_MAX;
    for (int i = 0; i < AIMEM_MAX_ARENAS; i++)
        if (g.arenas[i].in_use && g.arenas[i].target < g.arenas[i].nblocks && g.arenas[i].deadline_ns < d)
            d = g.arenas[i].deadline_ns;
    for (int i = 0; i < MAX_PENDING; i++)
        if (g.pending[i].in_use && g.pending[i].deadline_ns < d) d = g.pending[i].deadline_ns;
    return d;
}

/* Keep every safety model's unused reservation materialised as ready blocks.
 * Called with g.lock held; drops it while the kernel allocates and zeroes pages. */
static void refill_reserved(void) {
    if (g.dev_n && g.bar_guard) return;   /* do not refill pre-built blocks while the guard is active (bar_guard_update wakes this function when it is lifted) */
    for (int i = 0; i < AIMEM_MAX_MODELS; i++) {
        for (;;) {
            model_t *m = &g.models[i];
            if (!m->in_use || !m->ws_reserved) break;
            uint32_t want = (uint32_t)((m->ws_reserved - m->ws_used) / cfg.block_bytes);
            if (m->nready >= want) break;
            uint32_t id = m->id;
            pthread_mutex_unlock(&g.lock);
            int fd = -1;
            jnl_obj_t obj = {0, 0};
            int e = block_create(&fd, &obj);
            pthread_mutex_lock(&g.lock);
            m = model_by_id(id);
            if (e != EOK) { AUDIT(SLOG2_ERROR, "REFILL: model %u block create failed errno=%d", id, e); return; }
            want = m ? (uint32_t)((m->ws_reserved - m->ws_used) / cfg.block_bytes) : 0;
            if (!m || m->nready >= want) { block_release(fd); break; }
            m->ready_obj[m->nready] = obj;
            m->ready[m->nready++] = fd;
        }
    }
}

static const char *level_name(uint32_t l) {
    return l == AIMEM_LEVEL_CRITICAL ? "critical" : (l == AIMEM_LEVEL_ELEVATED ? "elevated" : "normal");
}

/* Recompute the pressure level; on change, pulse every subscriber. Called with g.lock held. */
static void update_level(void) {
    uint64_t f = free_bytes();
    bool held = false;
    for (int i = 0; i < MAX_PENDING; i++) if (g.pending[i].in_use) held = true;
    uint32_t l = AIMEM_LEVEL_NORMAL;
    /* while a journal loss is unacknowledged the level is pinned to critical, returning to the normal computation after acknowledgement (requirement 2.12) */
    if (g.lost_unacked || held || f * 100 < (uint64_t)cfg.critical_pct * cfg.pool_bytes) l = AIMEM_LEVEL_CRITICAL;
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

/* ------------------------------------------------------ restart recovery: the old-holder table and the recovery loop
 * (requirements 3.1, 4.1, 4.3, 5.4). Old entries come from the journal decoded at start-up; several entries with the same pid + start time merge into one holder.
 * Except for recovery_init (start-up, single-threaded), everything here is accessed by the reaper thread while holding g.lock,
 * and g.lock is released only during the facts_collect call. */

#define REC_RECHECK_MS 1000u   /* while there are old holders, the reaper wakes and rechecks at least every 1000 ms (requirement 5.4) */

typedef struct {
    int32_t    pid;
    uint64_t   start_time;
    uint32_t   tier;         /* if any member entry is safety-tier, treat as safety (the safety tier is never terminated) */
    uint32_t   nent;         /* number of member entries not yet cleared; 0 means this holder is fully handled */
    bool       decided;      /* a decision has been made */
    rd_t       decision;     /* the most recent decision (applied by recovery_apply) */
    rf_facts_t facts;        /* the kernel facts the most recent decision was based on */
    uint64_t   decided_ms;   /* time of the most recent decision (CLOCK_MONOTONIC, ms) */
    /* audit de-duplication state (task 5.2): the decision and facts of the last full audit written */
    bool       aud_valid;    /* a full audit has been written */
    rd_t       aud_decision;
    rf_exist_t aud_exist;
    rf_map_t   aud_maps;
    uint32_t   aud_repeat;   /* number of rechecks since the last full audit with decision and facts unchanged */
} old_holder_t;

/* audit trade-off for repeated KEEP/WAIT rechecks: write a full record when the decision or facts change; while unchanged, write a short record for the first REC_AUDIT_FULL_REPEATS rechecks
 * (enough for T22 to verify the ~1000 ms recheck interval by timestamp), then one every REC_AUDIT_SPARSE_EVERY,
 * so a long-lived safety holder does not flood the log every second. */
#define REC_AUDIT_FULL_REPEATS 5u
#define REC_AUDIT_SPARSE_EVERY 30u
/* the cap and interval for polling /proc/<pid>/as after a KILL (requirement 4.6, design 5.2) */
#define REC_KILL_POLL_MAX_MS  1000u
#define REC_KILL_POLL_STEP_MS 10u

static struct {
    jnl_summary_t *sum;                 /* the journal summary decoded at start-up, entry contents read-only */
    bool           live[JNL_SLOTS];     /* sum->entry[i] not yet cleared */
    int32_t        holder[JNL_SLOTS];   /* the holder index that sum->entry[i] belongs to */
    old_holder_t   h[JNL_SLOTS];
    uint32_t       nholders;
    uint32_t       nlive;               /* number of old entries not yet cleared */
    uint64_t       grace_end_ms;        /* grace-period end: start time + cfg.recovery_grace_ms */
    uint64_t       next_check_ns;       /* time of the next recovery loop */
} rec;

/* register the old entries decoded at start-up. Ownership of sum passes to rec (not freed again). Called only during start-up. */
static void recovery_init(jnl_summary_t *sum) {
    rec.sum = sum;
    rec.nholders = 0;
    rec.nlive = 0;
    rec.grace_end_ms = now_ns() / 1000000ULL + (uint64_t)cfg.recovery_grace_ms;
    rec.next_check_ns = 0;
    uint32_t n = sum->nentries < JNL_SLOTS ? sum->nentries : JNL_SLOTS;
    for (uint32_t i = 0; i < n; i++) {
        const jnl_entry_t *e = &sum->entry[i];
        int32_t hi = -1;
        for (uint32_t k = 0; k < rec.nholders; k++)
            if (rec.h[k].pid == e->pid && rec.h[k].start_time == e->start_time) { hi = (int32_t)k; break; }
        if (hi < 0) {
            hi = (int32_t)rec.nholders++;
            memset(&rec.h[hi], 0, sizeof(rec.h[hi]));
            rec.h[hi].pid = e->pid;
            rec.h[hi].start_time = e->start_time;
            rec.h[hi].tier = e->tier;
        }
        if (e->tier == AIMEM_TIER_SAFETY) rec.h[hi].tier = AIMEM_TIER_SAFETY;
        rec.h[hi].nent++;
        rec.holder[i] = hi;
        rec.live[i] = true;
        rec.nlive++;
    }
}

/* clear one old entry: clear the journal slot, release the slot-occupancy flag, and subtract the old usage. The caller holds g.lock.
 * Clearing an old entry must also set g.jslot_old[slot] to false, or that slot can never be reused. */
static void old_entry_clear(uint32_t i) {
    if (i >= JNL_SLOTS || !rec.live[i]) return;
    const jnl_entry_t *e = &rec.sum->entry[i];
    uint32_t slot = rec.sum->slot[i];
    if (slot < JNL_SLOTS) {
        if (g.jnl) jnl_clear(g.jnl, slot);
        g.jslot_old[slot] = false;
    }
    if (e->tier < JNL_TIERS) g.legacy[e->tier] = g.legacy[e->tier] > e->bytes ? g.legacy[e->tier] - e->bytes : 0;
    rec.live[i] = false;
    g.n_rec_cleared++;
    rec.nlive--;
    rec.h[rec.holder[i]].nent--;
    /* PCI BAR backend: the old holder no longer occupies them (a clear happens only after its mapping is gone or the process is terminated), so zero its quarantined blocks and return them to the pool.
     * If another surviving old entry still claims the same block (only possible if the journal was tampered with or corrupt), the block stays quarantined. */
    if (g.dev_n && e->blockmap) {
        pthread_mutex_lock(&g.dev_lock);
        for (uint32_t b = 0; b < g.dev_n && b < 64; b++) {
            if (!(e->blockmap & (1ULL << b)) || !g.dev_old[b]) continue;
            bool other = false;
            for (uint32_t k = 0; k < rec.sum->nentries && k < JNL_SLOTS; k++)
                if (rec.live[k] && (rec.sum->entry[k].blockmap & (1ULL << b))) { other = true; break; }
            if (other) continue;
            memset(g.dev_ptr[b], 0, cfg.block_bytes);
            g.dev_old[b] = false;
            g.dev_used[b] = false;
            AUDIT(SLOG2_INFO, "RECOVERY: PCI BAR block %u released after old holder pid=%d cleared", b, (int)e->pid);
        }
        pthread_mutex_unlock(&g.dev_lock);
    }
}

/* whether an old entry still matches the snapshot in the journal (at least one valid copy in the slot has the same seq). The caller holds g.lock. */
static bool old_entry_unchanged(uint32_t i, uint64_t seq) {
    if (i >= JNL_SLOTS || !rec.live[i] || !g.jnl) return false;
    uint32_t slot = rec.sum->slot[i];
    if (slot >= JNL_SLOTS) return false;
    for (int c = 0; c < 2; c++) {
        const jnl_entry_t *e = &g.jnl->copy[c].e[slot];
        if (e->valid == JNL_ENTRY_VALID && e->seq == seq) return true;
    }
    return false;
}

#ifdef AIMEM_FAULT_INJECT
/*
 * fault injection (present only in -DAIMEM_FAULT_INJECT builds; the default build has neither this code nor the environment-variable name):
 * when AIMEM_TEST_MAPFAIL=<pid> is set, facts_collect treats the DCMD_PROC_MAPINFO read for that pid as always failing,
 * taking the maps=RM_ERROR path. If the variable is unset, not a positive integer, or has trailing characters, nothing is injected (no silent loosening).
 * Called only on the reaper thread, no concurrency.
 */
/* write the whole line in one write: when stdout and stderr go to the same file, piecewise output interleaves with stdout's flushes and corrupts the line */
static void fi_say(const char *msg) {
    size_t len = strlen(msg);
    if (write(STDERR_FILENO, msg, len) != (ssize_t)len) { /* diagnostic output only; a write failure does not affect the injection logic */ }
}
static bool fi_mapfail(pid_t pid) {
    static int inited;
    static long target;
    if (!inited) {
        const char *s = getenv("AIMEM_TEST_MAPFAIL");
        char *end = NULL;
        inited = 1;
        if (s && *s) {
            long v = strtol(s, &end, 10);
            if (end && *end == '\0' && v > 0) target = v;
            else fi_say("[devm-aimem] FAULT-INJECT: AIMEM_TEST_MAPFAIL invalid, ignored\n");
        }
        if (target) {
            char msg[96];
            int m = snprintf(msg, sizeof(msg), "[devm-aimem] FAULT-INJECT: DCMD_PROC_MAPINFO fails for pid=%ld\n", target);
            if (m > 0) fi_say(msg);
        }
    }
    return target != 0 && (long)pid == target;
}
#endif

/*
 * gather one old holder's kernel facts (without holding g.lock, because a /proc read is a message round-trip).
 * Returns EOK when the facts are usable (a non-existent process counts as usable: exist = RF_ABSENT);
 * returns errno when the process identity cannot be confirmed (open fails with other than ENOENT, or the start time cannot be read), in which case the caller makes no decision this pass and retries next pass,
 * because without the start time identity cannot be checked, and it is better not to decide than to clear or terminate on no basis.
 * A mapping-table read failure is not an error return but facts->maps = RM_ERROR (requirement 4.7: treated as still holding).
 */
static int facts_collect(pid_t pid, const jnl_entry_t *const *ents, uint32_t nent, rf_facts_t *facts) {
    /* the buffer that copies the Own_Object set is used only on the reaper thread, no concurrency */
    static jnl_obj_t own_snap[OWN_MAX];
    memset(facts, 0, sizeof(*facts));
    facts->maps = RM_ERROR;

    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/as", (int)pid);
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        int e = errno;
        if (e == ENOENT) { facts->exist = RF_ABSENT; return EOK; }
        return e;
    }
    facts->exist = RF_PRESENT;
    procfs_info info;
    int rc = devctl(fd, DCMD_PROC_INFO, &info, sizeof(info), NULL);
    if (rc != EOK) { close(fd); return rc; }
    facts->start_time = (uint64_t)info.start_time;

    /* mapping table: get the count first, then allocate (+16 headroom) and read */
    int failed = 0, n = 0, got = 0;
    uint32_t nm = 0;
    procfs_mapinfo *mi = NULL;
    jnl_obj_t *mapped = NULL;
    rc = devctl(fd, DCMD_PROC_MAPINFO, NULL, 0, &n);
#ifdef AIMEM_FAULT_INJECT
    if (fi_mapfail(pid)) rc = EIO;   /* test injection: make the mapping-table read for the given pid return failure */
#endif
    if (rc != EOK || n < 0) {
        failed = 1;
    } else {
        size_t cap = (size_t)n + 16;
        mi = calloc(cap, sizeof(*mi));
        mapped = calloc(cap, sizeof(*mapped));
        if (!mi || !mapped) {
            failed = 1;
        } else {
            rc = devctl(fd, DCMD_PROC_MAPINFO, mi, (int)(cap * sizeof(*mi)), &got);
            /* got exceeding cap means the mapping count grew between the two calls, so the buffer is incomplete and it is treated as a failure */
            if (rc != EOK || got < 0 || (size_t)got > cap) {
                failed = 1;
            } else {
                for (int i = 0; i < got; i++) {
                    mapped[nm].dev = (uint64_t)mi[i].dev;
                    mapped[nm].ino = (uint64_t)mi[i].ino;
                    nm++;
                }
            }
        }
    }
    close(fd);
    if (failed) AUDIT(SLOG2_WARNING, "RECOVERY: pid=%d map table read failed, treated as holding", (int)pid);

    /* copy Own_Object only after reading the mapping table: objects this instance created before the read are guaranteed already registered */
    pthread_mutex_lock(&g.own_lock);
    uint32_t nown = g.own_n < OWN_MAX ? g.own_n : OWN_MAX;
    memcpy(own_snap, g.own, (size_t)nown * sizeof(own_snap[0]));
    pthread_mutex_unlock(&g.own_lock);

    rf_map_t res = RM_FREE;
    for (uint32_t k = 0; k < nent; k++) {
        uint32_t no = ents[k]->nobj < JNL_MAX_OBJ ? ents[k]->nobj : JNL_MAX_OBJ;
        rf_map_t r = recovery_holds(ents[k]->obj, no, mapped, nm, own_snap, nown, failed);
        if (r == RM_ERROR) { res = RM_ERROR; break; }
        if (r == RM_HOLDS) res = RM_HOLDS;
    }
    facts->maps = res;
    free(mi);
    free(mapped);
    return EOK;
}

/* ---- applying and auditing a decision (requirements 3.4, 4.6, 4.8, 5.4, 6.1). The caller holds g.lock. ---- */

static const char *rd_name(rd_t d) {
    switch (d) {
    case RD_CLEAR: return "CLEAR";
    case RD_KEEP:  return "KEEP";
    case RD_WAIT:  return "WAIT";
    case RD_KILL:  return "KILL";
    default:       return "?";
    }
}
static const char *rm_name(rf_map_t m) {
    return m == RM_FREE ? "free" : (m == RM_HOLDS ? "holds" : "error");
}
static const char *rec_tier_name(uint32_t tier) { return tier == AIMEM_TIER_SAFETY ? "safety" : "background"; }

/* a holder's representative entry: fills only the fields needed for the identity check and the tier */
static void rec_rep(uint32_t h, jnl_entry_t *rep) {
    memset(rep, 0, sizeof(*rep));
    rep->pid = rec.h[h].pid;
    rep->start_time = rec.h[h].start_time;
    rep->tier = rec.h[h].tier;
}

/* text for the identity-check result: process absent, start-time mismatch, or match */
static const char *rec_ident_str(uint32_t h, const rf_facts_t *f) {
    jnl_entry_t rep;
    rec_rep(h, &rep);
    if (f->exist == RF_ABSENT) return "absent";
    return recovery_identity_ok(&rep, f) ? "match" : "start_time_mismatch";
}

/* sum of bytes of the holder's not-yet-cleared entries */
static uint64_t rec_holder_bytes(uint32_t h) {
    uint64_t b = 0;
    uint32_t n = rec.sum->nentries < JNL_SLOTS ? rec.sum->nentries : JNL_SLOTS;
    for (uint32_t i = 0; i < n; i++)
        if (rec.live[i] && rec.holder[i] == (int32_t)h) b += rec.sum->entry[i].bytes;
    return b;
}

/* clear all of a holder's remaining entries (shared by CLEAR and the confirmed KILL) */
static void rec_clear_holder(uint32_t h) {
    for (uint32_t i = 0; i < JNL_SLOTS; i++)
        if (rec.live[i] && rec.holder[i] == (int32_t)h) old_entry_clear(i);
}

/* write one full decision audit: pid, tier, bytes, identity result, mapping result, decision. */
static void rec_audit_full(uint32_t h, int sev, uint64_t bytes, const char *decision, const rf_facts_t *f,
                           const char *note) {
    AUDIT(sev, "RECOVERY: decision=%s pid=%d tier=%s bytes=%llu identity=%s maps=%s%s%s", decision,
          (int)rec.h[h].pid, rec_tier_name(rec.h[h].tier), (unsigned long long)bytes, rec_ident_str(h, f),
          rm_name(f->maps), note ? " note=" : "", note ? note : "");
}

/*
 * KEEP/WAIT audit de-duplication: write a full record when the decision or facts change; while unchanged, write a short record for each of the first REC_AUDIT_FULL_REPEATS rechecks
 * (with a recheck index, so T22 can verify the ~1000 ms interval by timestamp), then one every REC_AUDIT_SPARSE_EVERY.
 */
static void rec_audit_hold(uint32_t h) {
    old_holder_t *oh = &rec.h[h];
    bool changed = !oh->aud_valid || oh->aud_decision != oh->decision || oh->aud_exist != oh->facts.exist ||
                   oh->aud_maps != oh->facts.maps;
    if (changed) {
        rec_audit_full(h, SLOG2_NOTICE, rec_holder_bytes(h), rd_name(oh->decision), &oh->facts, NULL);
        oh->aud_valid = true;
        oh->aud_decision = oh->decision;
        oh->aud_exist = oh->facts.exist;
        oh->aud_maps = oh->facts.maps;
        oh->aud_repeat = 0;
        return;
    }
    oh->aud_repeat++;
    if (oh->aud_repeat <= REC_AUDIT_FULL_REPEATS || oh->aud_repeat % REC_AUDIT_SPARSE_EVERY == 0)
        AUDIT(SLOG2_INFO, "RECOVERY: recheck#%u decision=%s pid=%d tier=%s identity=%s maps=%s", oh->aud_repeat,
              rd_name(oh->decision), (int)oh->pid, rec_tier_name(oh->tier), rec_ident_str(h, &oh->facts),
              rm_name(oh->facts.maps));
}

/* poll /proc/<pid>/as without the lock until ENOENT; return false after max_ms. */
static bool rec_wait_gone(pid_t pid, uint32_t max_ms) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/as", (int)pid);
    for (uint32_t waited = 0;; waited += REC_KILL_POLL_STEP_MS) {
        int fd = open(path, O_RDONLY);
        if (fd < 0 && errno == ENOENT) return true;
        if (fd >= 0) close(fd);
        if (waited >= max_ms) return false;
        struct timespec ts = {0, (long)REC_KILL_POLL_STEP_MS * 1000000L};
        nanosleep(&ts, NULL);
    }
}

/*
 * apply RD_KILL. The caller holds g.lock; this function releases it during facts_collect, the kill, and the poll (the reaper thread owns rec exclusively,
 * and entry contents are read-only, so rec state is not modified while released).
 * order: re-gather identity and mapping -> SIGKILL only if identity matches and it still holds -> poll until ENOENT (up to 1000 ms) -> clear and count.
 * on a failed kill or a timeout, keep the entry and decide again next pass.
 */
static void recovery_kill(uint32_t h) {
    uint32_t nentries = rec.sum->nentries < JNL_SLOTS ? rec.sum->nentries : JNL_SLOTS;
    const jnl_entry_t *ep[JNL_SLOTS];
    uint32_t nm = 0;
    for (uint32_t i = 0; i < nentries; i++)
        if (rec.live[i] && rec.holder[i] == (int32_t)h) ep[nm++] = &rec.sum->entry[i];
    if (nm == 0) return;

    jnl_entry_t rep;
    rec_rep(h, &rep);
    uint64_t bytes = rec_holder_bytes(h);
    pid_t pid = (pid_t)rec.h[h].pid;

    pthread_mutex_unlock(&g.lock);
    rf_facts_t f2;
    int fe = facts_collect(pid, ep, nm, &f2);   /* re-gather identity immediately before the KILL (requirement 3.4) */
    int kerr = 0;
    bool gone = false;
    if (fe == EOK && recovery_identity_ok(&rep, &f2) && f2.maps != RM_FREE) {
        if (kill(pid, SIGKILL) != 0) kerr = errno;
        if (kerr == 0 || kerr == ESRCH) gone = rec_wait_gone(pid, REC_KILL_POLL_MAX_MS);
    }
    pthread_mutex_lock(&g.lock);

    if (fe != EOK) {
        rf_facts_t none = { RF_PRESENT, 0, RM_ERROR };
        char note[48];
        snprintf(note, sizeof(note), "kill-aborted:identity-unreadable errno=%d", fe);
        rec_audit_full(h, SLOG2_WARNING, bytes, "KEEP", &none, note);
        return;
    }
    if (!recovery_identity_ok(&rep, &f2)) {   /* process has exited or pid was reused: clear only, send no signal */
        rec_audit_full(h, SLOG2_NOTICE, bytes, "CLEAR", &f2, "no-signal:identity-changed");
        rec_clear_holder(h);
        return;
    }
    if (f2.maps == RM_FREE) {                 /* no longer mapped at re-gather: clear only, send no signal */
        rec_audit_full(h, SLOG2_NOTICE, bytes, "CLEAR", &f2, "no-signal:no-longer-mapped");
        rec_clear_holder(h);
        return;
    }
    if (kerr != 0 && kerr != ESRCH) {
        char note[32];
        snprintf(note, sizeof(note), "kill-failed errno=%d", kerr);
        rec_audit_full(h, SLOG2_WARNING, bytes, "KEEP", &f2, note);
        return;
    }
    if (!gone) {
        rec_audit_full(h, SLOG2_WARNING, bytes, "KEEP", &f2, "sigkill-sent:still-present-after-1000ms");
        return;
    }
    rec_audit_full(h, SLOG2_NOTICE, bytes, "KILL", &f2, kerr == 0 ? "sigkill-confirmed-gone" : "already-gone");
    rec_clear_holder(h);
    if (kerr == 0) g.n_rec_killed++;
}

/*
 * apply a decision (the caller holds g.lock, the decision is already in rec.h[h]).
 * CLEAR: write the audit, clear the entries, and subtract the old usage; KILL: see recovery_kill; KEEP/WAIT: only the de-duplicated audit, rechecked next pass.
 */
static void recovery_apply(uint32_t h) {
    old_holder_t *oh = &rec.h[h];
    switch (oh->decision) {
    case RD_CLEAR:
        rec_audit_full(h, SLOG2_NOTICE, rec_holder_bytes(h), "CLEAR", &oh->facts, NULL);
        rec_clear_holder(h);
        break;
    case RD_KILL:
        recovery_kill(h);
        oh->aud_valid = false;   /* if the entry remains after a KILL, next pass's KEEP/WAIT writes a full record again */
        break;
    case RD_KEEP:
    case RD_WAIT:
        rec_audit_hold(h);
        break;
    default:
        break;
    }
}
/* one pass of the recovery loop: gather facts and decide for every old holder that still has entries. The caller holds g.lock; it is released during gathering. */
static void recovery_pass(uint64_t now) {
    if (rec.nlive == 0 || now < rec.next_check_ns) return;
    rec.next_check_ns = now + (uint64_t)REC_RECHECK_MS * 1000000ULL;
    uint32_t nentries = rec.sum->nentries < JNL_SLOTS ? rec.sum->nentries : JNL_SLOTS;

    for (uint32_t h = 0; h < rec.nholders; h++) {
        if (rec.h[h].nent == 0) continue;
        /* snapshot the member entries and seq while locked; rep is the representative entry, with the holder's merged tier */
        uint32_t mem[JNL_SLOTS];
        uint64_t seq[JNL_SLOTS];
        const jnl_entry_t *ep[JNL_SLOTS];
        uint32_t nm = 0;
        for (uint32_t i = 0; i < nentries; i++) {
            if (!rec.live[i] || rec.holder[i] != (int32_t)h) continue;
            mem[nm] = i;
            seq[nm] = rec.sum->entry[i].seq;
            ep[nm] = &rec.sum->entry[i];
            nm++;
        }
        if (nm == 0) continue;
        jnl_entry_t rep = *ep[0];
        rep.tier = rec.h[h].tier;
        pid_t pid = (pid_t)rec.h[h].pid;

        pthread_mutex_unlock(&g.lock);
        rf_facts_t facts;
        int fe = facts_collect(pid, ep, nm, &facts);
        pthread_mutex_lock(&g.lock);

        if (fe != EOK) {
            AUDIT(SLOG2_WARNING, "RECOVERY: pid=%d identity not readable errno=%d, retry next round", (int)pid, fe);
            continue;
        }
        /* after re-locking, confirm the entries still match the snapshot, otherwise abandon this pass and re-gather next pass */
        bool same = true;
        for (uint32_t k = 0; k < nm; k++)
            if (!old_entry_unchanged(mem[k], seq[k])) { same = false; break; }
        if (!same) continue;

        uint64_t now_ms = now_ns() / 1000000ULL;
        rec.h[h].facts = facts;
        rec.h[h].decision = recovery_decide(&rep, &facts, now_ms, rec.grace_end_ms);
        rec.h[h].decided = true;
        rec.h[h].decided_ms = now_ms;
        recovery_apply(h);
    }
}

/* Background thread: enforces grace deadlines, answers held requests, refills reservations. */
static void *reaper(void *arg) {
    (void)arg;
    pthread_mutex_lock(&g.lock);
    for (;;) {
        uint64_t d = next_deadline();
        /* while there are old holders, wake at least every REC_RECHECK_MS */
        if (rec.nlive > 0 && rec.next_check_ns < d) d = rec.next_check_ns;
        if (d == UINT64_MAX) {
            pthread_cond_wait(&g.wake, &g.lock);
        } else {
            struct timespec ts = {(time_t)(d / 1000000000ULL), (long)(d % 1000000000ULL)};
            pthread_cond_timedwait(&g.wake, &g.lock, &ts);
        }
        uint64_t now = now_ns();
        recovery_pass(now);   /* before service_pending: clearing old entries releases old usage */
        enforce_deadlines(now);
        service_pending(now);
        refill_reserved();
        update_level();
    }
    return NULL;
}

/* Put the calling background thread on a sporadic-server CPU budget: it keeps its priority for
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

static int handle_arena_op(resmgr_context_t *ctp, aimem_ocb_t *o, unsigned dcmd, aimem_arena_op_t *req) {
    uint32_t prio = (uint32_t)ctp->info.priority, tier;
    int e = resolve_tier(o, prio, &tier);
    if (e != EOK) { g.n_denied++; return e; }
    if (req->add_blocks == 0 || req->add_blocks > AIMEM_HANDLES_PER_MSG) return EINVAL;

    model_t *m = NULL;
    if (dcmd == (unsigned)DCMD_AIMEM_ARENA_ALLOC) {
        if (req->model_id) {
            m = model_by_id(req->model_id);
            if (!m) return ENOENT;
            if (m->tier != tier) { g.n_denied++; return EPERM; }
        }
    } else {
        arena_t *a = arena_by_id(req->arena_id);
        if (!a || a->ocb != o) return ENOENT;
        if (a->nblocks + req->add_blocks > AIMEM_MAX_BLOCKS) return EFBIG;
        tier = a->tier; /* an arena keeps the tier it was created with */
        m = a->model_id ? model_by_id(a->model_id) : NULL;
    }
    req->reclaimed_blocks = 0;
    req->waited_ms = 0;

    int adm = admit(tier, m, req->add_blocks);
    if (adm == ENOMEM) { g.n_oom++; return ENOMEM; }
    if (adm == EOK) {
        int st = do_arena_op(o, dcmd, req, tier, prio);
        if (st == EOK && tier == AIMEM_TIER_BACKGROUND) apply_cpu_budget(ctp, o, prio);
        return st;
    }

    /* EAGAIN: safety request that fits once background holders yield. */
    uint64_t now = now_ns();
    uint32_t forced = request_reclaim((uint64_t)req->add_blocks * cfg.block_bytes, now);
    req->reclaimed_blocks = forced;
    adm = admit(tier, m, req->add_blocks);
    if (adm == EOK) return do_arena_op(o, dcmd, req, tier, prio);
    if (adm == ENOMEM) { g.n_oom++; return ENOMEM; }

    for (int i = 0; i < MAX_PENDING; i++) {
        pending_t *p = &g.pending[i];
        if (p->in_use) continue;
        p->in_use = true;
        p->rcvid = ctp->rcvid;
        p->ocb = o;
        p->dcmd = dcmd;
        p->req = *req;
        p->tier = tier;
        p->prio = prio;
        p->start_ns = now;
        p->deadline_ns = now + (uint64_t)cfg.bg_grace_ms * 1000000ULL;
        AUDIT(SLOG2_NOTICE, "HOLD: safety pid=%d waits up to %u ms for %u blocks", (int)o->pid,
              cfg.bg_grace_ms, req->add_blocks);
        pthread_cond_signal(&g.wake);
        return _RESMGR_NOREPLY;
    }
    return EBUSY;
}

/* ------------------------------------------------------------ handlers */

/* Verify the detached Ed25519 signature <path>.sig over the exact file bytes.
 * Returns EOK, ENOENT (no signature file), or EBADMSG (bad signature). */
static int verify_signature(const char *path, const uint8_t *data, size_t len) {
    char sp[AIMEM_MAX_PATH_LEN + 8];
    snprintf(sp, sizeof(sp), "%s.sig", path);
    int fd = open(sp, O_RDONLY);
    if (fd < 0) return ENOENT;
    uint8_t sig[128];
    ssize_t n = read(fd, sig, sizeof(sig));
    close(fd);
    if (n != 64) return EBADMSG; /* Ed25519 signatures are exactly 64 bytes */
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    int ok = ctx && EVP_DigestVerifyInit(ctx, NULL, NULL, NULL, g.pubkey) == 1 &&
             EVP_DigestVerify(ctx, sig, (size_t)n, data, len) == 1;
    EVP_MD_CTX_free(ctx);
    return ok ? EOK : EBADMSG;
}

static int register_model(aimem_register_model_t *r, uint32_t kind, const uidset_t *readers) {
    if (r->tier > AIMEM_TIER_SAFETY) return EINVAL;
    r->name[AIMEM_MAX_NAME_LEN - 1] = '\0';
    r->file_path[AIMEM_MAX_PATH_LEN - 1] = '\0';
    if (!r->name[0]) return EINVAL;
    for (int i = 0; i < AIMEM_MAX_MODELS; i++)
        if (g.models[i].in_use && !strcmp(g.models[i].name, r->name)) return EEXIST;
    uint64_t ws = ALIGN_UP(r->workspace_bytes, cfg.block_bytes);
    if (r->tier == AIMEM_TIER_SAFETY && g.safety_committed + ws > cfg.safety_reserved) return ENOSPC;
    if (r->tier == AIMEM_TIER_BACKGROUND && ws) return EINVAL; /* background memory is never reserved */

    int slot = -1;
    for (int i = 0; i < AIMEM_MAX_MODELS; i++) if (!g.models[i].in_use) { slot = i; break; }
    if (slot < 0) return ENOSPC;

    int ffd = open(r->file_path, O_RDONLY);
    if (ffd < 0) return errno;
    struct stat st;
    if (fstat(ffd, &st) != 0 || st.st_size <= 0) { close(ffd); return EINVAL; }
    uint64_t aligned = ALIGN_UP((uint64_t)st.st_size, AIMEM_PAGE_SIZE);
    if (g.vault_used + aligned > cfg.vault_bytes) { close(ffd); return ENOSPC; }

    uint8_t *dst = g.vault_base + g.vault_used;
    memset(dst, 0, aligned);
    size_t got = 0;
    while (got < (size_t)st.st_size) {
        ssize_t n = read(ffd, dst + got, (size_t)st.st_size - got);
        if (n <= 0) { close(ffd); return EIO; }
        got += (size_t)n;
    }
    close(ffd);

    bool verified = false;
    if (g.pubkey) {
        uint64_t t0 = now_ns();
        int sv = verify_signature(r->file_path, dst, (size_t)st.st_size);
        uint64_t us = (now_ns() - t0) / 1000ULL;
        if (sv == EOK) {
            verified = true;
            g.n_sig_ok++;
            AUDIT(SLOG2_INFO, "SIGNATURE: '%s' ok (ed25519, %lld bytes, %llu us)", r->name, (long long)st.st_size,
                  (unsigned long long)us);
        } else if (sv == EBADMSG || cfg.require_sig) {
            g.n_sig_rejected++;
            AUDIT(SLOG2_ERROR, "SIGNATURE: '%s' REJECTED (%s)", r->name, sv == ENOENT ? "no .sig file" : "bad signature");
            memset(dst, 0, aligned); /* nothing of the rejected image stays in the vault */
            return EBADMSG;
        }
    }

    uint64_t sum = fnv1a(dst, aligned);
    uint64_t offset = g.vault_used;
    bool shared = false;
    for (int i = 0; i < AIMEM_MAX_MODELS; i++) {
        model_t *o = &g.models[i];
        if (o->in_use && o->size == aligned && o->checksum == sum &&
            memcmp(g.vault_base + o->offset, dst, aligned) == 0) { /* exact match: no hash-collision risk */
            offset = o->offset;
            shared = true;
            break;
        }
    }

    model_t *m = &g.models[slot];
    memset(m, 0, sizeof(*m));
    m->in_use = true;
    m->id = ++g.next_model_id;
    m->tier = r->tier;
    m->kind = kind;
    m->sig_verified = verified;
    if (readers) { m->has_readers = true; m->readers = *readers; }
    snprintf(m->name, sizeof(m->name), "%s", r->name);
    m->offset = offset;
    m->size = aligned;
    m->checksum = sum;
    m->ws_reserved = ws;
    uint32_t nb = (uint32_t)(ws / cfg.block_bytes);
    if (nb > AIMEM_MAX_BLOCKS || ws > free_bytes()) { memset(m, 0, sizeof(*m)); return ENOSPC; }
    for (uint32_t k = 0; k < nb; k++) {
        int e = block_create(&m->ready[m->nready], &m->ready_obj[m->nready]);
        if (e == EAGAIN && g_loading_manifest && g.dev_n && g.bar_guard) {
            /* loading the manifest at start-up hits the guard: a block that cannot be confirmed free cannot be pre-built, but the driver must still start.
             * the model is registered and reserved as usual, the missing pre-built blocks deferred until refill_reserved completes them when the guard lifts;
             * until then an arena request for this model gets EAGAIN. */
            AUDIT(SLOG2_WARNING, "BARGUARD: model '%s' workspace deferred, %u of %u blocks prebuilt", r->name, m->nready, nb);
            break;
        }
        if (e != EOK) {
            while (m->nready) block_release(m->ready[--m->nready]);
            memset(m, 0, sizeof(*m));
            return e;
        }
        m->nready++;
    }
    g.used_safety += ws; /* reserved memory is physically held from now on */
    if (!shared) g.vault_used += aligned;
    if (r->tier == AIMEM_TIER_SAFETY) g.safety_committed += ws;

    r->model_id = m->id;
    r->size_bytes = m->size;
    r->checksum = m->checksum;
    AUDIT(SLOG2_INFO, "LOAD: %s '%s' id=%u tier=%u size=%llu ws=%llu fnv=0x%016llx%s",
          kind == KIND_ASSET ? "asset" : "model", m->name, m->id, m->tier,
          (unsigned long long)m->size, (unsigned long long)ws, (unsigned long long)m->checksum,
          shared ? " (identical image already in vault: shared, no extra memory)" : "");
    return EOK;
}

/* DCMD_AIMEM_RECOVERY (requirements 2.9, 2.10, 2.12). The caller holds g.lock.
 * op 0 query (any authorized connection); op 1 clear unattributed old usage, op 2 acknowledge the journal-loss warning, both Loader_Uid only. */
static int handle_recovery(aimem_ocb_t *o, aimem_recovery_t *r) {
    uint32_t op = r->op;
    if (op > 2) return EINVAL;
    if (op != 0 && !uid_in(&cfg.loader_uids, o->uid)) {
        g.n_denied++;
        AUDIT(SLOG2_WARNING, "RECOVERY: op=%u denied for uid=%u", op, (unsigned)o->uid);
        return EACCES;
    }
    if (op == 1) {
        uint64_t bytes = g.unattr[0] + g.unattr[1];
        g.unattr[0] = g.unattr[1] = 0;
        if (g.jnl) jnl_set_unattributed(g.jnl, g.unattr);   /* persist it, so it does not come back after another crash */
        AUDIT(SLOG2_WARNING, "RECOVERY: clear-unattributed by uid=%u, cleared_bytes=%llu", (unsigned)o->uid,
              (unsigned long long)bytes);
        bar_guard_update();          /* the condition may now lift (unknown blocks zeroed back into the pool, PCI BAR backend only) */
        service_pending(now_ns());   /* usage was freed, so give queued requests a chance to pass */
    } else if (op == 2) {
        bool was = g.lost_unacked;
        g.lost_unacked = false;
        AUDIT(SLOG2_WARNING, "RECOVERY: ack journal-lost by uid=%u, was_unacked=%d", (unsigned)o->uid, (int)was);
        bar_guard_update();
    }
    uint32_t holders = 0;
    for (uint32_t k = 0; k < rec.nholders; k++) if (rec.h[k].nent) holders++;
    memset(r, 0, sizeof(*r));
    r->op = op;
    r->holders = holders;
    for (int t = 0; t < 2; t++) { r->legacy_bytes[t] = g.legacy[t]; r->unattributed[t] = g.unattr[t]; }
    r->cleared = g.n_rec_cleared;
    r->killed = g.n_rec_killed;
    r->journal_lost = g.jnl_lost;
    r->lost_unacked = g.lost_unacked ? 1u : 0u;
    return EOK;
}

static int handle_register(aimem_ocb_t *o, aimem_register_model_t *r) {
    if (!uid_in(&cfg.loader_uids, o->uid)) { g.n_denied++; return EACCES; }
    return register_model(r, KIND_MODEL, NULL);
}

/* Load the manifest before /dev/aimem exists, so clients never see the path without its models. */
static int load_manifest(void) {
    g_loading_manifest = true;
    for (uint32_t i = 0; i < cfg.nmanifest; i++) {
        aimem_register_model_t r;
        memset(&r, 0, sizeof(r));
        snprintf(r.name, sizeof(r.name), "%s", cfg.manifest[i].name);
        snprintf(r.file_path, sizeof(r.file_path), "%s", cfg.manifest[i].file);
        r.tier = cfg.manifest[i].tier;
        r.workspace_bytes = cfg.manifest[i].ws_bytes;
        int e = register_model(&r, cfg.manifest[i].kind, cfg.manifest[i].has_readers ? &cfg.manifest[i].readers : NULL);
        if (e != EOK) {
            fprintf(stderr, "[devm-aimem] manifest model '%s' (%s) failed: %s\n", r.name, r.file_path, strerror(e));
            g_loading_manifest = false;
            return e;
        }
        printf("[devm-aimem] manifest: %s %s id=%u %s fnv=0x%016llx%s\n",
               cfg.manifest[i].kind == KIND_ASSET ? "asset" : "model", r.name, r.model_id,
               cfg.manifest[i].kind == KIND_ASSET ? "read-only" : (r.tier ? "tier=safety" : "tier=background"),
               (unsigned long long)r.checksum, cfg.manifest[i].has_readers ? " readers=restricted" : "");
    }
    g_loading_manifest = false;
    return EOK;
}

static int handle_map_weights(resmgr_context_t *ctp, aimem_ocb_t *o, aimem_map_weights_t *r) {
    uint32_t tier;
    if (resolve_tier(o, (uint32_t)ctp->info.priority, &tier) != EOK) { g.n_denied++; return EACCES; }
    r->name[AIMEM_MAX_NAME_LEN - 1] = '\0';
    model_t *m = NULL;
    for (int i = 0; i < AIMEM_MAX_MODELS; i++)
        if (g.models[i].in_use && !strcmp(g.models[i].name, r->name)) { m = &g.models[i]; break; }
    if (!m) return ENOENT;
    if (m->has_readers && !uid_in(&m->readers, o->uid)) {
        g.n_denied++;
        AUDIT(SLOG2_WARNING, "DENY: uid=%u pid=%d may not read '%s'", o->uid, (int)o->pid, m->name);
        return EACCES;
    }
    /* this connection's first weight authorization: write the weight journal slot (obj = the vault's dev/ino). With no free slot, refuse and audit (requirements 1.3, 1.2) */
    if (o->wslot < 0 && g.jnl) {
        int32_t s = wslot_acquire(o->pid, o->start_time, tier);
        if (s < 0) {
            AUDIT(SLOG2_ERROR, "JOURNAL: no free weights slot, pid=%d request refused (EAGAIN)", (int)o->pid);
            return EAGAIN;
        }
        o->wslot = s;
    }
    /* Authorize this connection for this model; the mapping itself happens in io_mmap(). Nothing is
     * created here, so asking again and again costs the driver nothing. */
    o->weights_ok |= 1U << (uint32_t)(m - g.models);
    r->model_id = m->id;
    r->server_pid = (uint32_t)getpid();
    r->size_bytes = m->size;
    r->checksum = m->checksum;
    r->mmap_off = AIMEM_MMAP_OFF_WEIGHTS(m->id);
    r->reserved1 = 0;
    return EOK;
}

/* mmap() on /dev/aimem: map a model's weights, read-only, from the vault (enhanced _IO_MMAP reply with
 * _IO_MMAP_REPLY_FLAGS_SERVER_SHMEM_OBJECT). The message comes from procnto, so ctp->info.pid is 1; the
 * client is msg->i.info.pid. Only the process that opened this connection, after DCMD_AIMEM_MAP_WEIGHTS
 * passed for the model, gets the exact subrange of that model. */
static int io_mmap(resmgr_context_t *ctp, io_mmap_t *msg, void *ocb_v) {
    aimem_ocb_t *o = ocb_v;
    io_mmap_ext_t *m = (io_mmap_ext_t *)msg;
    const pid_t pid = (pid_t)msg->i.info.pid;
    const uint64_t off = msg->i.offset, len = msg->i.requested_len;
    const uint32_t want = ((msg->i.prot & ~PROT_MASK) ? msg->i.required_prot : msg->i.prot) & PROT_MASK;
    if (ctp->info.dstmsglen < (_Ssize64t)sizeof(struct _io_mmap_reply_ext)) return ENOSYS; /* procnto too old */

    int rc = EOK;
    model_t *mod = NULL;
    pthread_mutex_lock(&g.lock);
    const uint32_t id = (uint32_t)((off & ~AIMEM_MMAP_WEIGHTS_TAG) >> 20);
    if ((off & ~(AIMEM_MMAP_WEIGHTS_TAG | (0xFFFFFULL << 20))) != 0 || !(off & AIMEM_MMAP_WEIGHTS_TAG)) rc = EINVAL;
    else if (!(mod = model_by_id(id))) rc = ENXIO;
    else if (pid != o->pid || !(o->weights_ok & (1U << (uint32_t)(mod - g.models)))) rc = EACCES;
    else if (want & ~(uint32_t)PROT_READ) rc = EACCES;                 /* weights are read-only */
    else if (len == 0 || len > mod->size) rc = EINVAL;                 /* never past the model's end */
    if (rc == EOK) g.n_wmap_ok++;
    else {
        g.n_wmap_refused++;
        AUDIT(SLOG2_WARNING, "MMAP: refused pid=%d (conn pid=%d uid=%u) off=0x%llx len=%llu prot=0x%x: %d",
              (int)pid, (int)o->pid, o->uid, (unsigned long long)off, (unsigned long long)len, want, rc);
    }
    uint64_t vault_off = mod ? mod->offset : 0;
    pthread_mutex_unlock(&g.lock);
    if (rc != EOK) return rc;

    memset(&m->o, 0, sizeof(m->o));
    m->o.base.allowed_prot = PROT_READ;
    m->o.base.offset = vault_off;
    m->o.base.fd = g.vault_fd;
    m->o.base.coid = -1;
    m->o.extended.flags = _IO_MMAP_REPLY_FLAGS_USE_EXTENDED | _IO_MMAP_REPLY_FLAGS_SERVER_SHMEM_OBJECT;
    return _RESMGR_PTR(ctp, &m->o, sizeof(m->o));
}

static int handle_shrink(aimem_ocb_t *o, aimem_arena_shrink_t *r) {
    arena_t *a = arena_by_id(r->arena_id);
    if (!a || a->ocb != o) return ENOENT;
    if (r->keep_blocks > a->nblocks) return EINVAL;
    uint32_t n = arena_trim(a, r->keep_blocks, true); /* revoke too: never trust the client to have unmapped */
    g.n_yielded += n;
    if (a->target >= a->nblocks) a->target = a->nblocks;
    AUDIT(SLOG2_INFO, "YIELD: arena=%u pid=%d released %u blocks, now %u", a->id, (int)a->pid, n, a->nblocks);
    service_pending(now_ns());
    pthread_cond_signal(&g.wake);
    return EOK;
}

static int handle_pressure_query(aimem_ocb_t *o, aimem_pressure_query_t *q) {
    memset(q, 0, sizeof(*q));
    uint64_t now = now_ns();
    for (int i = 0; i < AIMEM_MAX_ARENAS && q->count < AIMEM_MAX_PRESSURE; i++) {
        arena_t *a = &g.arenas[i];
        if (!a->in_use || a->ocb != o || a->target >= a->nblocks) continue;
        aimem_pressure_entry_t *e = &q->entry[q->count++];
        e->arena_id = a->id;
        e->nblocks = a->nblocks;
        e->target_blocks = a->target;
        e->deadline_ms = a->deadline_ns > now ? (uint32_t)((a->deadline_ns - now) / 1000000ULL) : 0;
    }
    return EOK;
}

static void fill_stats(aimem_stats_t *s) {
    memset(s, 0, sizeof(*s));
    s->abi_version = AIMEM_ABI_VERSION;
    for (int i = 0; i < AIMEM_MAX_MODELS; i++) if (g.models[i].in_use) s->active_models++;
    for (int i = 0; i < AIMEM_MAX_ARENAS; i++) if (g.arenas[i].in_use) s->active_arenas++;
    for (int i = 0; i < MAX_PENDING; i++) if (g.pending[i].in_use) s->pending_requests++;
    s->block_bytes = cfg.block_bytes;
    s->vault_capacity_bytes = cfg.vault_bytes;
    s->vault_used_bytes = g.vault_used;
    s->pool_capacity_bytes = cfg.pool_bytes;
    s->safety_reserved_bytes = cfg.safety_reserved;
    s->safety_committed_bytes = g.safety_committed;
    s->used_safety_bytes = g.used_safety;
    s->used_background_bytes = g.used_bg;
    s->total_notified = g.n_notified;
    s->total_yielded_blocks = g.n_yielded;
    s->total_forced_blocks = g.n_forced;
    s->total_ocb_reclaims = g.n_ocb_reclaims;
    s->total_oom_rejects = g.n_oom;
    s->total_denied = g.n_denied;
    s->pressure_level = g.level;
    s->total_level_changes = g.n_level_changes;
    for (int i = 0; i < MAX_SUBSCRIBERS; i++) if (g.subs[i]) s->level_subscribers++;
}

static struct {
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

static int io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, void *ocb_v) {
    aimem_ocb_t *o = ocb_v;
    int st = iofunc_devctl_default(ctp, msg, &o->hdr);
    if (st != _RESMGR_DEFAULT) return st;

    unsigned dcmd = (unsigned)msg->i.dcmd;
    void *data = _DEVCTL_DATA(msg->i);
    size_t need_in = 0, out = 0;
    switch (dcmd) {
    case (unsigned)DCMD_AIMEM_REGISTER_MODEL: need_in = out = sizeof(aimem_register_model_t); break;
    case (unsigned)DCMD_AIMEM_MAP_WEIGHTS:    need_in = out = sizeof(aimem_map_weights_t); break;
    case (unsigned)DCMD_AIMEM_ARENA_ALLOC:
    case (unsigned)DCMD_AIMEM_ARENA_GROW:     need_in = out = sizeof(aimem_arena_op_t); break;
    case (unsigned)DCMD_AIMEM_ARENA_SHRINK:   need_in = sizeof(aimem_arena_shrink_t); break;
    case (unsigned)DCMD_AIMEM_ARENA_FREE:     need_in = sizeof(aimem_arena_free_t); break;
    case (unsigned)DCMD_AIMEM_NOTIFY_REGISTER: need_in = sizeof(struct sigevent); break;
    case (unsigned)DCMD_AIMEM_LEVEL_SUBSCRIBE: need_in = sizeof(struct sigevent); break;
    case (unsigned)DCMD_AIMEM_PRESSURE_QUERY: out = sizeof(aimem_pressure_query_t); break;
    case (unsigned)DCMD_AIMEM_REVOKE_PID:     need_in = out = sizeof(aimem_revoke_pid_t); break;
    case (unsigned)DCMD_AIMEM_GET_STATS:      out = sizeof(aimem_stats_t); break;
    case (unsigned)DCMD_AIMEM_RECOVERY:       need_in = out = sizeof(aimem_recovery_t); break;
    case (unsigned)DCMD_AIMEM_LIST:
        if (msg->i.nbytes < sizeof(aimem_list_t)) return EINVAL;
        pthread_mutex_lock(&g.lock);
        fill_list(&g_list_reply.d);
        pthread_mutex_unlock(&g.lock);
        memset(&g_list_reply.o, 0, sizeof(g_list_reply.o));
        g_list_reply.o.nbytes = sizeof(aimem_list_t);
        return _RESMGR_PTR(ctp, &g_list_reply, sizeof(g_list_reply));
    default: return ENOSYS;
    }
    /* Message must carry the whole input structure, and the reply must fit in the client buffer. */
    if (msg->i.nbytes < need_in || msg->i.nbytes < out) return EINVAL;
    if ((size_t)ctp->info.msglen < sizeof(msg->i) + need_in) return EBADMSG;

    int rc = EOK;
    pthread_mutex_lock(&g.lock);
    switch (dcmd) {
    case (unsigned)DCMD_AIMEM_REGISTER_MODEL: rc = handle_register(o, data); break;
    case (unsigned)DCMD_AIMEM_MAP_WEIGHTS:    rc = handle_map_weights(ctp, o, data); break;
    case (unsigned)DCMD_AIMEM_ARENA_ALLOC:
    case (unsigned)DCMD_AIMEM_ARENA_GROW:     rc = handle_arena_op(ctp, o, dcmd, data); break;
    case (unsigned)DCMD_AIMEM_ARENA_SHRINK:   rc = handle_shrink(o, data); break;
    case (unsigned)DCMD_AIMEM_ARENA_FREE: {
        aimem_arena_free_t *f = data;
        arena_t *a = arena_by_id(f->arena_id);
        if (!a || a->ocb != o) { rc = ENOENT; break; }
        arena_destroy(a);
        service_pending(now_ns());
        break;
    }
    case (unsigned)DCMD_AIMEM_NOTIFY_REGISTER: {
        struct sigevent *ev = data;
        if (MsgVerifyEvent(ctp->rcvid, ev) == -1) { rc = errno; break; }
        o->notify_ev = *ev;
        o->notify_rcvid = ctp->rcvid;
        o->notify_set = true;
        break;
    }
    case (unsigned)DCMD_AIMEM_PRESSURE_QUERY: rc = handle_pressure_query(o, data); break;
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
    case (unsigned)DCMD_AIMEM_REVOKE_PID: {
        aimem_revoke_pid_t *r = data;
        if (!uid_in(&cfg.loader_uids, o->uid)) { g.n_denied++; rc = EACCES; break; }
        r->revoked_blocks = 0;
        r->reclaimed_bytes = 0;
        for (int i = 0; i < AIMEM_MAX_ARENAS; i++) {
            arena_t *a = &g.arenas[i];
            if (!a->in_use || a->pid != r->target_pid) continue;
            uint32_t n = a->nblocks;
            r->revoked_blocks += n;
            r->reclaimed_bytes += (uint64_t)n * cfg.block_bytes;
            g.n_forced += n;
            arena_destroy(a);
        }
        AUDIT(SLOG2_WARNING, "REVOKE_PID: pid=%d by uid=%u, %u blocks", (int)r->target_pid, o->uid, r->revoked_blocks);
        service_pending(now_ns());
        break;
    }
    case (unsigned)DCMD_AIMEM_GET_STATS: fill_stats(data); break;
    case (unsigned)DCMD_AIMEM_RECOVERY:  rc = handle_recovery(o, data); break;
    }
    update_level();
    if (dcmd == (unsigned)DCMD_AIMEM_GET_STATS) ((aimem_stats_t *)data)->pressure_level = g.level;
    pthread_mutex_unlock(&g.lock);

    if (rc != EOK) return rc;
    memset(&msg->o, 0, sizeof(msg->o));
    msg->o.nbytes = (uint32_t)out;
    return _RESMGR_PTR(ctp, &msg->o, sizeof(msg->o) + out);
}

static int io_read(resmgr_context_t *ctp, io_read_t *msg, void *ocb_v) {
    aimem_ocb_t *o = ocb_v;
    int st = iofunc_read_verify(ctp, msg, &o->hdr, NULL);
    if (st != EOK) return st;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;

    static char buf[8192];
    int len = 0;
    pthread_mutex_lock(&g.lock);
    aimem_stats_t s;
    fill_stats(&s);
#define P(...) len += snprintf(buf + len, sizeof(buf) - (size_t)len, __VA_ARGS__)
    if (g.dev_n) {
        uint32_t used = 0;
        for (uint32_t i = 0; i < g.dev_n; i++) used += g.dev_used[i];
        P("devm-aimem  abi=0x%08x  block=%llu KiB  arena backend=PCI %04x:%04x BAR%u @0x%llx (%u/%u blocks in use)\n",
          s.abi_version, (unsigned long long)(s.block_bytes >> 10), cfg.pci_vid, cfg.pci_did, cfg.pci_bar,
          (unsigned long long)g.bar_paddr, used, g.dev_n);
    } else {
        P("devm-aimem  abi=0x%08x  block=%llu KiB  arena backend=%s\n", s.abi_version,
          (unsigned long long)(s.block_bytes >> 10), cfg.typed_mem[0] ? cfg.typed_mem : "system RAM");
    }
    P("vault   used=%llu/%llu MiB  models=%u\n", (unsigned long long)(s.vault_used_bytes >> 20),
      (unsigned long long)(s.vault_capacity_bytes >> 20), s.active_models);
    P("pool    total=%llu MiB  safety_used=%llu  background_used=%llu  free=%llu MiB\n",
      (unsigned long long)(s.pool_capacity_bytes >> 20), (unsigned long long)(s.used_safety_bytes >> 20),
      (unsigned long long)(s.used_background_bytes >> 20), (unsigned long long)(free_bytes() >> 20));
    if (g.pubkey) P("trust   ed25519 signatures %s  verified=%llu rejected=%llu\n",
                    cfg.require_sig ? "required" : "checked when present", (unsigned long long)g.n_sig_ok,
                    (unsigned long long)g.n_sig_rejected);
    P("level   %s  (elevated < %u%% free, critical < %u%% free or a request held)  changes=%llu subscribers=%u\n",
      level_name(g.level), cfg.elevated_pct, cfg.critical_pct, (unsigned long long)s.total_level_changes,
      s.level_subscribers);
    P("mmap    weights maps=%llu refused=%llu (no handles); arena blocks use handles, limit=%u\n",
      (unsigned long long)g.n_wmap_ok, (unsigned long long)g.n_wmap_refused, cfg.handle_limit);
    P("safety  reserved=%llu MiB  committed=%llu MiB\n", (unsigned long long)(s.safety_reserved_bytes >> 20),
      (unsigned long long)(s.safety_committed_bytes >> 20));
    P("events  notified=%llu yielded_blocks=%llu forced_blocks=%llu ocb_reclaims=%llu oom=%llu denied=%llu held=%u\n",
      (unsigned long long)s.total_notified, (unsigned long long)s.total_yielded_blocks,
      (unsigned long long)s.total_forced_blocks, (unsigned long long)s.total_ocb_reclaims,
      (unsigned long long)s.total_oom_rejects, (unsigned long long)s.total_denied, s.pending_requests);
    {   /* restart-recovery status line (requirement 6.2): old usage in bytes; an unacknowledged journal loss appends (unacked) after the count */
        uint32_t rec_holders = 0;
        for (uint32_t k = 0; k < rec.nholders; k++) if (rec.h[k].nent) rec_holders++;
        char barf[96] = "";   /* appended on the PCI BAR backend only: guard state and refusal count; other backends print byte-for-byte as before */
        if (g.dev_n) snprintf(barf, sizeof(barf), "bar_alloc_paused=%u bar_refused=%llu ", g.bar_guard ? 1u : 0u,
                              (unsigned long long)g.bar_refused);
        P("recovery legacy_safety=%llu legacy_bg=%llu unattributed=%llu holders=%u cleared=%llu killed=%llu "
          "%sjournal_lost=%u%s\n",
          (unsigned long long)g.legacy[AIMEM_TIER_SAFETY], (unsigned long long)g.legacy[AIMEM_TIER_BACKGROUND],
          (unsigned long long)(g.unattr[0] + g.unattr[1]), rec_holders, (unsigned long long)g.n_rec_cleared,
          (unsigned long long)g.n_rec_killed, barf, g.jnl_lost, g.lost_unacked ? "(unacked)" : "");
    }
    for (int i = 0; i < AIMEM_MAX_MODELS; i++) {
        model_t *m = &g.models[i];
        if (m->in_use && len < (int)sizeof(buf) - 160)
            P("%s   id=%u %-16s tier=%s size=%llu KiB ws_used=%llu/%llu MiB ready_blocks=%u%s%s\n",
              m->kind == KIND_ASSET ? "asset" : "model", m->id, m->name,
              m->kind == KIND_ASSET ? "-" : (m->tier ? "safety" : "background"), (unsigned long long)(m->size >> 10),
              (unsigned long long)(m->ws_used >> 20), (unsigned long long)(m->ws_reserved >> 20), m->nready,
              m->has_readers ? " readers=restricted" : "", m->sig_verified ? " signed=ed25519" : "");
    }
    for (int i = 0; i < AIMEM_MAX_ARENAS; i++) {
        arena_t *a = &g.arenas[i];
        if (a->in_use && len < (int)sizeof(buf) - 160)
            P("arena   id=%u pid=%d tier=%s prio=%u blocks=%u target=%u\n", a->id, (int)a->pid,
              a->tier ? "safety" : "background", a->prio, a->nblocks, a->target);
    }
#undef P
    pthread_mutex_unlock(&g.lock);
    if (len > (int)sizeof(buf)) len = (int)sizeof(buf);

    off_t off = o->hdr.offset;
    if (off >= len) { _IO_SET_READ_NBYTES(ctp, 0); return _RESMGR_NPARTS(0); }
    size_t n = (size_t)(len - off);
    if (n > msg->i.nbytes) n = msg->i.nbytes;
    o->hdr.offset += (off_t)n;
    _IO_SET_READ_NBYTES(ctp, (int64_t)n);
    SETIOV(ctp->iov, buf + off, n);
    return _RESMGR_NPARTS(1);
}

static int io_close_ocb(resmgr_context_t *ctp, void *reserved, void *ocb_v) {
    aimem_ocb_t *o = ocb_v;
    pthread_mutex_lock(&g.lock);
    uint32_t arenas = 0, blocks = 0;
    for (int i = 0; i < AIMEM_MAX_ARENAS; i++) {
        arena_t *a = &g.arenas[i];
        if (!a->in_use || a->ocb != o) continue;
        blocks += a->nblocks;
        arenas++;
        arena_destroy(a);
    }
    for (int i = 0; i < MAX_PENDING; i++) {
        pending_t *p = &g.pending[i];
        if (p->in_use && p->ocb == o) {
            MsgError(p->rcvid, EINTR);
            memset(p, 0, sizeof(*p));
        }
    }
    wslot_release(&o->wslot);   /* release this connection's reference to the process weight slot, cleared only at the last reference (arena slots were cleared in arena_destroy) */
    if (arenas) {
        g.n_ocb_reclaims += arenas;
        AUDIT(SLOG2_NOTICE, "CLOSE: pid=%d returned %u arena(s), %u block(s)", (int)o->pid, arenas, blocks);
    }
    for (int i = 0; i < MAX_SUBSCRIBERS; i++) if (g.subs[i] == o) g.subs[i] = NULL;
    service_pending(now_ns());
    update_level();
    pthread_mutex_unlock(&g.lock);
    return iofunc_close_ocb_default(ctp, reserved, &o->hdr);
}

static aimem_ocb_t *ocb_calloc(resmgr_context_t *ctp, iofunc_attr_t *attr) {
    (void)attr;
    aimem_ocb_t *o = calloc(1, sizeof(*o));
    if (!o) return NULL;
    struct _client_info ci;
    if (ConnectClientInfo(ctp->info.scoid, &ci, 0) == -1) { free(o); return NULL; }
    o->pid = ctp->info.pid;
    o->uid = (uint32_t)ci.cred.euid;
    o->wslot = -1;
    /* the start time is the kernel-reported value only, read once at connection open, not on the allocation path.
     * if it cannot be read, refuse the connection: a journal entry without a start time cannot be used for the post-restart identity check. */
    int pe = proc_start_time(o->pid, &o->start_time);
    if (pe != EOK) {
        AUDIT(SLOG2_WARNING, "OPEN: cannot read start time of pid=%d errno=%d; connection refused", (int)o->pid, pe);
        free(o);
        errno = pe;
        return NULL;
    }
    return o;
}

static void ocb_free(aimem_ocb_t *o) { free(o); }

/* ---------------------------------------------------------------- start */

/* Carve the configured pool out of a PCI BAR. Runs before procmgr_ability() drops IO and MEM_PHYS. */
static int pcibar_init(void) {
    if (ThreadCtl(_NTO_TCTL_IO_LEVEL, (void *)_NTO_IO_LEVEL_1) == -1) { perror("ThreadCtl(IO_LEVEL)"); return -1; }
    pci_bdf_t bdf = pci_device_find(0, (pci_vid_t)cfg.pci_vid, (pci_did_t)cfg.pci_did, PCI_CCODE_ANY);
    if (bdf == PCI_BDF_NONE) { fprintf(stderr, "pci device %04x:%04x not found\n", cfg.pci_vid, cfg.pci_did); return -1; }
    pci_err_t err = PCI_ERR_OK;
    pci_devhdl_t hdl = pci_device_attach(bdf, pci_attachFlags_EXCLUSIVE_OWNER, &err); /* kept for our lifetime */
    if (!hdl) { fprintf(stderr, "pci_device_attach failed (%d)\n", (int)err); return -1; }
    pci_ba_t ba[7];
    int_t nba = 7;
    if (pci_device_read_ba(hdl, &nba, ba, pci_reqType_e_UNSPECIFIED) != PCI_ERR_OK) { fprintf(stderr, "read_ba failed\n"); return -1; }
    for (int i = 0; i < nba; i++)
        if (ba[i].bar_num == (int_t)cfg.pci_bar) { g.bar_paddr = ba[i].addr; g.bar_size = ba[i].size; }
    if (!g.bar_size) { fprintf(stderr, "BAR%u not present\n", cfg.pci_bar); return -1; }
    if (cfg.pool_bytes > g.bar_size) {
        fprintf(stderr, "[devm-aimem] pool reduced from %llu to %llu MiB (BAR size)\n",
                (unsigned long long)(cfg.pool_bytes >> 20), (unsigned long long)(g.bar_size >> 20));
        cfg.pool_bytes = g.bar_size;
    }
    if (cfg.safety_reserved > cfg.pool_bytes) { fprintf(stderr, "safety reservation larger than the BAR\n"); return -1; }
    uint32_t n = (uint32_t)(cfg.pool_bytes / cfg.block_bytes);
    if (n > AIMEM_MAX_ARENAS) n = AIMEM_MAX_ARENAS;
    cfg.pool_bytes = (uint64_t)n * cfg.block_bytes;
    for (uint32_t i = 0; i < n; i++) {
        int fd = shm_open(SHM_ANON, O_RDWR | O_CREAT | O_TRUNC, 0600);
        if (fd < 0 || shm_ctl(fd, SHMCTL_PHYS | SHMCTL_REVOCABLE | SHMCTL_SEAL,
                              g.bar_paddr + (uint64_t)i * cfg.block_bytes, cfg.block_bytes) != 0) {
            perror("shm_ctl(SHMCTL_PHYS) on BAR");
            return -1;
        }
        uint8_t *p = mmap(NULL, cfg.block_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED) { perror("mmap BAR block"); return -1; }
        /* do not zero here: a block may still be occupied by a surviving previous-generation holder. Quarantine all first (dev_used),
         * and after the journal is decoded pcibar_settle() decides which blocks are zeroed back into the pool and which stay quarantined. */
        g.dev_fd[i] = fd;
        if (own_add(fd, "pci-bar-block", &g.dev_obj[i]) != EOK) return -1;   /* BAR blocks are reused for the lifetime and never removed */
        g.dev_ptr[i] = p;
        g.dev_used[i] = true;
        g.dev_old[i] = false;
    }
    g.dev_n = n;
    /* procmgr_ability() only forbids acquiring I/O privilege again; it does not take back the level this
     * thread already holds. Give it up explicitly, or the self-test (rightly) refuses to run. */
    if (ThreadCtl(_NTO_TCTL_IO_LEVEL, (void *)_NTO_IO_LEVEL_NONE) == -1) { perror("ThreadCtl(IO_LEVEL_NONE)"); return -1; }
    printf("[devm-aimem] arena backend: PCI %04x:%04x BAR%u @0x%llx, %u blocks of %llu KiB (zeroed on release)\n",
           cfg.pci_vid, cfg.pci_did, cfg.pci_bar, (unsigned long long)g.bar_paddr, n,
           (unsigned long long)(cfg.block_bytes >> 10));
    return 0;
}

static int vault_init(void) {
    g.vault_fd = shm_open(SHM_ANON, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (g.vault_fd < 0) return -1;
    if (shm_ctl(g.vault_fd, SHMCTL_ANON | SHMCTL_SEAL, 0, cfg.vault_bytes) != 0) return -1;
    g.vault_base = mmap(NULL, cfg.vault_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, g.vault_fd, 0);
    if (g.vault_base == MAP_FAILED) return -1;
    if (own_add(g.vault_fd, "vault", &g.vault_obj) != EOK) return -1;   /* weight journal entries need the vaults dev/ino */
    return 0;
}

/*
 * open and decode the state journal (requirements 1.1, 2.1, 2.11, 2.12).
 * must be called before drop_abilities and resmgr_attach. Returns -1 on failure, and the caller refuses to start.
 */
static int journal_open(void) {
    int fd = shm_open("/aimem_journal", O_CREAT | O_RDWR, 0600);
    if (fd < 0) { fprintf(stderr, "[devm-aimem] journal: shm_open: %s\n", strerror(errno)); return -1; }
    struct stat st;
    if (fstat(fd, &st) != 0) { perror("[devm-aimem] journal: fstat"); close(fd); return -1; }
    /* the owner must be root, otherwise the journal contents are not trustworthy */
    if (st.st_uid != 0) {
        fprintf(stderr, "[devm-aimem] journal: owner uid %u is not root\n", (unsigned)st.st_uid);
        close(fd);
        return -1;
    }
    if (fchmod(fd, 0600) != 0) { perror("[devm-aimem] journal: fchmod"); close(fd); return -1; }
    /* a journal left by an old version (576-byte entries) has a different size and cannot be parsed under the new layout: wipe and rebuild below and count one loss */
    const bool size_mismatch = st.st_size != 0 && (size_t)st.st_size != sizeof(jnl_file_t);
    if (ftruncate(fd, (off_t)sizeof(jnl_file_t)) != 0) { perror("[devm-aimem] journal: ftruncate"); close(fd); return -1; }
    void *m = mmap(NULL, sizeof(jnl_file_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);   /* the descriptor is no longer needed once the mapping is set up */
    if (m == MAP_FAILED) { perror("[devm-aimem] journal: mmap"); return -1; }
    jnl_file_t *f = m;
    if (size_mismatch) {
        memset(f, 0, sizeof(*f));
        jnl_init(f, 1);
        g.jnl = f;
        g.jnl_lost = 1;
        g.lost_unacked = true;
        fprintf(stderr, "[devm-aimem] journal: size %lld != %zu (format changed), reinitialised, lost_count=1\n",
                (long long)st.st_size, sizeof(jnl_file_t));
        AUDIT(SLOG2_ERROR, "JOURNAL: size mismatch (format changed), reinitialised, journal_lost=1");
        return 0;
    }
    /* new-journal test: the whole file is zero (just created or never written). Both headers bad means there is non-zero content, which distinguishes them */
    bool is_new = true;
    const uint8_t *raw = (const uint8_t *)f;
    for (size_t i = 0; i < sizeof(*f); i++) if (raw[i]) { is_new = false; break; }
    if (is_new) {
        jnl_init(f, 0);   /* a fresh journal does not accumulate a loss */
        g.jnl = f;
        g.jnl_lost = 0;
        printf("[devm-aimem] journal: created new\n");
        AUDIT(SLOG2_INFO, "JOURNAL: created new");
        return 0;
    }
    jnl_summary_t *sum = malloc(sizeof(*sum));
    if (!sum) { fprintf(stderr, "[devm-aimem] journal: out of memory\n"); munmap(m, sizeof(jnl_file_t)); return -1; }
    jnl_decode(f, cfg.pool_bytes, sum);
    const uint32_t lost = sum->lost_count;
    if (!sum->header_ok) {
        /* both headers bad: start with zero old usage, loss count +1 and persisted, level critical until acknowledged */
        jnl_init(f, sum->lost_count);
        g.lost_unacked = true;
        g.legacy[0] = g.legacy[1] = g.unattr[0] = g.unattr[1] = 0;
        fprintf(stderr, "[devm-aimem] journal: both headers corrupt, reinitialised, lost_count=%u\n", sum->lost_count);
        AUDIT(SLOG2_ERROR, "JOURNAL: both headers corrupt, reinitialised, journal_lost=%u", sum->lost_count);
    } else {
        for (int t = 0; t < 2; t++) { g.legacy[t] = sum->legacy[t]; g.unattr[t] = sum->unattributed[t]; }
        /* record the slots the old entries occupy in the slot table: the current generation must avoid them when allocating slots */
        for (uint32_t i = 0; i < sum->nentries; i++)
            if (sum->slot[i] < JNL_SLOTS) g.jslot_old[sum->slot[i]] = true;
        jnl_set_unattributed(f, g.unattr);   /* persist it, so it survives another crash */
        printf("[devm-aimem] journal: decoded %u entries, %u corrupt, legacy=%llu/%llu unattributed=%llu/%llu\n",
               sum->nentries, sum->ncorrupt, (unsigned long long)g.legacy[0], (unsigned long long)g.legacy[1],
               (unsigned long long)g.unattr[0], (unsigned long long)g.unattr[1]);
        AUDIT(SLOG2_INFO, "JOURNAL: decoded entries=%u corrupt=%u legacy=%llu/%llu unattributed=%llu/%llu",
              sum->nentries, sum->ncorrupt, (unsigned long long)g.legacy[0], (unsigned long long)g.legacy[1],
              (unsigned long long)g.unattr[0], (unsigned long long)g.unattr[1]);
        recovery_init(sum);   /* ownership of the summary passes to the recovery loop (the old-holder table), not freed again */
        sum = NULL;
    }
    g.jnl = f;
    g.jnl_lost = lost;
    free(sum);   /* freed on the corrupt-header path; after hand-off sum is NULL, and free(NULL) does nothing */
    return 0;
}
/*
 * PCI BAR backend: decide each BAR block's fate after the journal is decoded (FAILURE_MODEL 3.7 fix).
 * blocks occupied by a surviving previous-generation old entry (blocks claimed by blockmap in rec.sum): keep dev_used, mark dev_old, do not zero,
 * and old_entry_clear zeroes them back into the pool when the old entry is cleared; all other blocks are zeroed and returned to the pool.
 * limitation: when the journal is lost entirely or both copies of an entry are corrupt, the block indices are unknown and those blocks are treated as free (see the docs).
 * called single-threaded at start-up only.
 */
static void pcibar_settle(void) {
    if (!g.dev_n) return;
    uint64_t held = 0;
    if (rec.sum) {
        uint32_t n = rec.sum->nentries < JNL_SLOTS ? rec.sum->nentries : JNL_SLOTS;
        for (uint32_t k = 0; k < n; k++)
            if (rec.sum->entry[k].kind == JNL_KIND_ARENA) held |= rec.sum->entry[k].blockmap;
    }
    /* the journal is not trustworthy (unattributed usage > 0 or an unacknowledged journal loss): an unclaimed block cannot be confirmed free, so keep it quarantined and do not zero it.
     * zeroing would overwrite physical memory an old holder still maps; zeroing these blocks is deferred until the guard lifts (bar_guard_update). */
    const int guard = rc_bar_guard_active(g.unattr, g.lost_unacked ? 1 : 0);
    uint32_t nheld = 0, nfree = 0, nunk = 0;
    for (uint32_t i = 0; i < g.dev_n; i++) {
        switch (rc_bar_block_class(i, held, guard)) {
        case RC_BLK_OLD:
            g.dev_old[i] = true;   /* keep dev_used */
            nheld++;
            break;
        case RC_BLK_UNK:
            g.dev_unk[i] = true;   /* keep dev_used, do not zero */
            nunk++;
            break;
        default:
            memset(g.dev_ptr[i], 0, cfg.block_bytes);
            g.dev_used[i] = false;
            nfree++;
            break;
        }
    }
    bar_guard_update();   /* set bar_guard and write the ACTIVE audit (does nothing if the condition does not hold) */
    printf("[devm-aimem] pci-bar: %u blocks quarantined for surviving old holders, %u zeroed and free", nheld, nfree);
    if (nunk) printf(", %u unconfirmed blocks quarantined (journal untrusted, allocation paused)", nunk);
    printf("\n");
    AUDIT(SLOG2_INFO, "RECOVERY: PCI BAR blocks quarantined=%u free=%u unconfirmed=%u", nheld, nfree, nunk);
}
static int drop_abilities(void) {
    int rc = procmgr_ability(0,
        PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_SPAWN,
        PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_FORK,
        PROCMGR_ADN_ROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_MEM_PHYS,
        PROCMGR_ADN_ROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_IO,
        PROCMGR_ADN_ROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_INTERRUPT,
        PROCMGR_ADN_ROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_PATHSPACE,
        PROCMGR_ADN_ROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_SETUID,
        PROCMGR_ADN_ROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_RLIMIT,
        PROCMGR_AID_EOL);
    /* Changing other processes' scheduling is only needed for the background CPU budget (X9). */
    if (rc != 0 || cfg.bg_cpu_budget_pct) return rc;
    return procmgr_ability(0,
        PROCMGR_ADN_ROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_SCHEDULE,
        PROCMGR_ADN_ROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_PRIORITY,
        PROCMGR_AID_EOL);
}

/* Prove the dropped abilities are really gone. Returns number of checks that FAILED. */
static int selftest_abilities(void) {
    int bad = 0;
    pid_t pid;
    char *const av[] = {"/proc/boot/echo", "aimem-selftest", NULL};
    int sp = posix_spawn(&pid, av[0], NULL, NULL, av, NULL);
    printf("[devm-aimem] selftest: posix_spawn -> %s\n", sp ? strerror(sp) : "ALLOWED (unexpected)");
    if (sp == 0) { bad++; waitpid(pid, NULL, 0); }
    void *ph = mmap(NULL, 4096, PROT_READ, MAP_PHYS | MAP_SHARED, NOFD, 0);
    printf("[devm-aimem] selftest: physical memory map -> %s\n", ph == MAP_FAILED ? strerror(errno) : "ALLOWED (unexpected)");
    if (ph != MAP_FAILED) { bad++; munmap(ph, 4096); }
    int io = ThreadCtl(_NTO_TCTL_IO_LEVEL, (void *)_NTO_IO_LEVEL_1);
    printf("[devm-aimem] selftest: I/O privilege -> %s\n", io == -1 ? strerror(errno) : "ALLOWED (unexpected)");
    if (io != -1) bad++;
    AUDIT(bad ? SLOG2_ERROR : SLOG2_INFO, "SELFTEST: abilities spawn/mem_phys/io denied: %s", bad ? "NO" : "yes");
    return bad;
}

static void slog_init(void) {
    slog2_buffer_set_config_t c;
    memset(&c, 0, sizeof(c));
    c.buffer_set_name = "devm-aimem";
    c.num_buffers = 1;
    c.verbosity_level = SLOG2_INFO;
    c.buffer_config[0].buffer_name = "aimem";
    c.buffer_config[0].num_pages = 8;
    if (slog2_register(&c, &g.slog, 0) != 0) {
        g.slog = NULL;
        fprintf(stderr, "[devm-aimem] warning: slog2_register failed, audit goes to stderr only\n");
    }
}

int main(int argc, char **argv) {
    const char *cfg_path = "/data/aimem.conf";
    int opt;
    while ((opt = getopt(argc, argv, "c:")) != -1) {
        if (opt == 'c') cfg_path = optarg;
        else { fprintf(stderr, "usage: %s [-c config]\n", argv[0]); return EXIT_FAILURE; }
    }
    cfg_defaults();
    int crc = cfg_load(cfg_path);
    if (crc == ENOENT) fprintf(stderr, "[devm-aimem] %s not found, using built-in root-only defaults\n", cfg_path);
    else if (crc) { fprintf(stderr, "[devm-aimem] refusing to start: bad config %s\n", cfg_path); return EXIT_FAILURE; }

    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&g.wake, &ca);
    pthread_mutex_init(&g.lock, NULL);
    slog_init();
    g.tymem_fd = -1;
    if (cfg.typed_mem[0]) {
        g.tymem_fd = posix_typed_mem_open(cfg.typed_mem, O_RDWR, POSIX_TYPED_MEM_ALLOCATE);
        if (g.tymem_fd < 0) {
            fprintf(stderr, "[devm-aimem] refusing to start: typed memory %s: %s\n", cfg.typed_mem, strerror(errno));
            return EXIT_FAILURE;
        }
    }
    pthread_mutex_init(&g.dev_lock, NULL);
    pthread_mutex_init(&g.own_lock, NULL);
    if (cfg.pci_vid && pcibar_init() != 0) { fprintf(stderr, "[devm-aimem] refusing to start: PCI BAR backend\n"); return EXIT_FAILURE; }
    if (vault_init() != 0) { perror("[devm-aimem] vault"); return EXIT_FAILURE; }
    /* current generation = this driver process's start time (kernel-reported), written into every journal entry */
    int ge = proc_start_time(getpid(), &g.generation);
    if (ge != EOK) { fprintf(stderr, "[devm-aimem] refusing to start: own start time: %s\n", strerror(ge)); return EXIT_FAILURE; }
    if (journal_open() != 0) { fprintf(stderr, "[devm-aimem] refusing to start: journal unavailable\n"); return EXIT_FAILURE; }
    pcibar_settle();
    if (cfg.pubkey[0]) {
        FILE *kf = fopen(cfg.pubkey, "r");
        g.pubkey = kf ? PEM_read_PUBKEY(kf, NULL, NULL, NULL) : NULL;
        if (kf) fclose(kf);
        if (!g.pubkey || EVP_PKEY_get_base_id(g.pubkey) != EVP_PKEY_ED25519) {
            fprintf(stderr, "[devm-aimem] refusing to start: %s is not an Ed25519 public key\n", cfg.pubkey);
            return EXIT_FAILURE;
        }
        printf("[devm-aimem] trust: ed25519 key %s, signatures %s\n", cfg.pubkey,
               cfg.require_sig ? "required" : "checked when present");
    }

    if (load_manifest() != EOK) { fprintf(stderr, "[devm-aimem] refusing to start: manifest incomplete\n"); return EXIT_FAILURE; }

    dispatch_t *dpp = dispatch_create();
    if (!dpp) { perror("dispatch_create"); return EXIT_FAILURE; }
    resmgr_attr_t ra;
    memset(&ra, 0, sizeof(ra));
    ra.nparts_max = 2;
    ra.msg_max_size = 2048;
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &g_connect_funcs, _RESMGR_IO_NFUNCS, &g_io_funcs);
    g_io_funcs.devctl = io_devctl;
    g_io_funcs.read = io_read;
    g_io_funcs.mmap = io_mmap;
    g_io_funcs.close_ocb = io_close_ocb;
    g_ocb_funcs.nfuncs = _IOFUNC_NFUNCS;
    g_ocb_funcs.ocb_calloc = ocb_calloc;
    g_ocb_funcs.ocb_free = ocb_free;
    iofunc_attr_init(&g_attr, S_IFCHR | 0666, NULL, NULL);
    memset(&g_mount, 0, sizeof(g_mount));
    g_mount.funcs = &g_ocb_funcs;
    g_attr.mount = &g_mount;
    if (resmgr_attach(dpp, &ra, AIMEM_DEVICE_PATH, _FTYPE_ANY, 0, &g_connect_funcs, &g_io_funcs, &g_attr) == -1) {
        perror("resmgr_attach");
        return EXIT_FAILURE;
    }

    pthread_t th;
    if (pthread_create(&th, NULL, reaper, NULL) != 0) { fprintf(stderr, "reaper thread failed\n"); return EXIT_FAILURE; }

    struct rlimit hl = {cfg.handle_limit, cfg.handle_limit};
    if (setrlimit(RLIMIT_SHM_HANDLES_NP, &hl) != 0) {
        fprintf(stderr, "[devm-aimem] refusing to start: setrlimit(RLIMIT_SHM_HANDLES_NP, %u): %s\n", cfg.handle_limit,
                strerror(errno));
        return EXIT_FAILURE;
    }
    int arc = drop_abilities();
    if (arc == 0 && selftest_abilities() != 0) {
        fprintf(stderr, "[devm-aimem] refusing to run: privileges still present after procmgr_ability\n");
        return EXIT_FAILURE;
    }
    AUDIT(SLOG2_INFO, "START: pool=%llu MiB block=%llu KiB safety_reserved=%llu MiB grace=%u ms abilities_dropped=%d",
          (unsigned long long)(cfg.pool_bytes >> 20), (unsigned long long)(cfg.block_bytes >> 10),
          (unsigned long long)(cfg.safety_reserved >> 20), cfg.bg_grace_ms, arc == 0);
    if (!g.dev_n) printf("[devm-aimem] arena backend: %s\n", cfg.typed_mem[0] ? cfg.typed_mem : "system RAM");
    if (cfg.bg_cpu_budget_pct)
        printf("[devm-aimem] background CPU budget: %u%% of %u ms, then priority %u\n", cfg.bg_cpu_budget_pct,
               cfg.bg_cpu_period_ms, cfg.bg_cpu_low_prio);
    printf("[devm-aimem] ready at %s  pool=%llu MiB block=%llu KiB safety_reserved=%llu MiB grace=%u ms%s\n",
           AIMEM_DEVICE_PATH, (unsigned long long)(cfg.pool_bytes >> 20), (unsigned long long)(cfg.block_bytes >> 10),
           (unsigned long long)(cfg.safety_reserved >> 20), cfg.bg_grace_ms,
           arc == 0 ? "" : "  (WARNING: procmgr_ability failed)");
    fflush(stdout);

    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    for (;;) {
        if ((ctp = dispatch_block(ctp)) == NULL) { perror("dispatch_block"); break; }
        dispatch_handler(ctp);
    }
    return EXIT_FAILURE;
}
