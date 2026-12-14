/*
 * libaimem implementation. See include/aimem.h.
 *
 * QNX 8.0 facts this library relies on (measured, see docs/):
 *   - weights: mmap() on the /dev/aimem fd at the offset token from DCMD_AIMEM_MAP_WEIGHTS; the driver
 *     answers with its vault object (enhanced _IO_MMAP reply), no handle is involved
 *   - arena blocks: mmap_handle_pid(addr, len, prot, flags | MAP_HANDLE, handle, server_pid, off);
 *     a handle is consumed by its first use; on failure a new one must be requested
 *   - MAP_FIXED | MAP_HANDLE places independent blocks into one reserved range
 *   - events must be registered with MsgRegisterEvent() before a server may deliver them
 */
#define _QNX_SOURCE
#include "aimem.h"

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <unistd.h>

#include "aimem_proto.h"

#define MAX_LOCAL_ARENAS 16

struct aimem_arena {
    aimem_t  *s;
    uint32_t  id;
    uint32_t  tier;
    uint8_t  *base;
    size_t    reserved;    /* reserved address range */
    uint64_t  block;
    uint32_t  nblocks;
    uint32_t  last_wait_ms;
    uint32_t  last_reclaimed;
    int       orphan;      /* created by a driver instance that no longer exists */
};

struct aimem {
    int             fd;
    int             chid;
    int             coid;
    struct sigevent ev;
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
}

static int dctl(int fd, int cmd, void *data, size_t n) {
    int rc = devctl(fd, cmd, data, n, NULL);
    return rc; /* devctl returns an errno value, not -1 */
}

/* Open /dev/aimem and register the pressure pulse on it. 0 or errno. */
static int session_connect(aimem_t *s) {
    int fd = open(AIMEM_DEVICE_PATH, O_RDWR | O_CLOEXEC);
    if (fd < 0) return errno;
    SIGEV_PULSE_INIT(&s->ev, s->coid, SIGEV_PULSE_PRIO_INHERIT, AIMEM_PULSE_CODE_PRESSURE, 0);
    if (MsgRegisterEvent(&s->ev, fd) == -1) { int e = errno; close(fd); return e; }
    int rc = dctl(fd, DCMD_AIMEM_NOTIFY_REGISTER, &s->ev, sizeof(s->ev));
    if (rc != EOK) { MsgUnregisterEvent(&s->ev); close(fd); return rc; }
    s->fd = fd;
    return 0;
}

aimem_t *aimem_open(void) {
    aimem_t *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->fd = -1;
    s->chid = ChannelCreate(_NTO_CHF_PRIVATE);
    if (s->chid == -1) goto fail;
    s->coid = ConnectAttach(0, 0, s->chid, _NTO_SIDE_CHANNEL, 0);
    if (s->coid == -1) goto fail;
    int rc = session_connect(s);
    if (rc != 0) { errno = rc; goto fail; }
    return s;
fail: {
        int e = errno;
        if (s->coid > 0) ConnectDetach(s->coid);
        if (s->chid > 0) ChannelDestroy(s->chid);
        if (s->fd >= 0) close(s->fd);
        free(s);
        errno = e;
        return NULL;
    }
}

void aimem_close(aimem_t *s) {
    if (!s) return;
    for (int i = 0; i < MAX_LOCAL_ARENAS; i++) if (s->arenas[i]) aimem_arena_destroy(s->arenas[i]);
    MsgUnregisterEvent(&s->ev);
    if (s->level_cb) MsgUnregisterEvent(&s->level_ev);
    close(s->fd); /* driver returns everything still held */
    ConnectDetach(s->coid);
    ChannelDestroy(s->chid);
    free(s);
}

int aimem_register_model(aimem_t *s, const char *name, const char *path, uint32_t tier,
                         size_t workspace_bytes, uint32_t *model_id, uint64_t *checksum) {
    if (!s || !name || !path) return EINVAL;
    aimem_register_model_t r;
    memset(&r, 0, sizeof(r));
    if (strlen(name) >= sizeof(r.name) || strlen(path) >= sizeof(r.file_path)) return ENAMETOOLONG;
    strcpy(r.name, name);
    strcpy(r.file_path, path);
    r.tier = tier;
    r.workspace_bytes = workspace_bytes;
    int rc = dctl(s->fd, DCMD_AIMEM_REGISTER_MODEL, &r, sizeof(r));
    if (rc == EOK) {
        if (model_id) *model_id = r.model_id;
        if (checksum) *checksum = r.checksum;
    }
    return rc;
}

const void *aimem_map_weights(aimem_t *s, const char *name, size_t *len, uint64_t *checksum) {
    if (!s || !name) { errno = EINVAL; return NULL; }
    aimem_map_weights_t r;
    memset(&r, 0, sizeof(r));
    if (strlen(name) >= sizeof(r.name)) { errno = ENAMETOOLONG; return NULL; }
    strcpy(r.name, name);
    int rc = dctl(s->fd, DCMD_AIMEM_MAP_WEIGHTS, &r, sizeof(r));
    if (rc != EOK) { errno = rc; return NULL; }
    void *p = mmap(NULL, (size_t)r.size_bytes, PROT_READ, MAP_SHARED, s->fd, (off_t)r.mmap_off);
    if (p == MAP_FAILED) return NULL; /* errno from mmap(): the driver's verdict */
    if (len) *len = (size_t)r.size_bytes;
    if (checksum) *checksum = r.checksum;
    return p;
}

void aimem_unmap_weights(const void *p, size_t len) {
    if (p) munmap((void *)p, len);
}

/* Map new blocks [first, first+n) at their fixed place in the reserved range. */
static int map_blocks(aimem_arena_t *a, const aimem_arena_op_t *r) {
    for (uint32_t k = 0; k < r->add_blocks; k++) {
        uint8_t *at = a->base + (size_t)(r->first_block + k) * a->block;
        void *p = mmap_handle_pid(at, (size_t)a->block, PROT_READ | PROT_WRITE,
                                  MAP_SHARED | MAP_HANDLE | MAP_FIXED, r->handles[k], (pid_t)r->server_pid, 0);
        if (p != at) {
            int e = (p == MAP_FAILED) ? errno : EFAULT;
            /* give back what this call obtained; the driver revokes the rest */
            aimem_arena_shrink_t sh = {a->id, r->first_block};
            mmap(a->base + (size_t)r->first_block * a->block, (size_t)r->add_blocks * a->block, PROT_NONE,
                 MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0);
            dctl(a->s->fd, DCMD_AIMEM_ARENA_SHRINK, &sh, sizeof(sh));
            a->nblocks = r->first_block;
            return e;
        }
    }
    a->nblocks = r->nblocks;
    return 0;
}

static int arena_op(aimem_arena_t *a, int cmd, uint32_t model_id, uint32_t add) {
    aimem_arena_op_t r;
    memset(&r, 0, sizeof(r));
    r.arena_id = a->id;
    r.model_id = model_id;
    r.add_blocks = add;
    int rc = dctl(a->s->fd, cmd, &r, sizeof(r));
    if (rc != EOK) return rc;
    if (!a->id) {
        a->id = r.arena_id;
        a->tier = r.tier;
        a->block = r.block_bytes;
    }
    a->last_wait_ms = r.waited_ms;
    a->last_reclaimed = r.reclaimed_blocks;
    return map_blocks(a, &r);
}

aimem_arena_t *aimem_arena_create(aimem_t *s, uint32_t model_id, size_t initial_bytes, size_t max_bytes) {
    if (!s || initial_bytes == 0 || max_bytes < initial_bytes) { errno = EINVAL; return NULL; }
    int slot = -1;
    for (int i = 0; i < MAX_LOCAL_ARENAS; i++) if (!s->arenas[i]) { slot = i; break; }
    if (slot < 0) { errno = ENOSPC; return NULL; }
    aimem_stats_t st;
    int rc = dctl(s->fd, DCMD_AIMEM_GET_STATS, &st, sizeof(st));
    if (rc != EOK) { errno = rc; return NULL; }
    uint64_t blk = st.block_bytes;
    uint64_t maxb = (max_bytes + blk - 1) / blk;
    uint64_t init = (initial_bytes + blk - 1) / blk;
    if (maxb > AIMEM_MAX_BLOCKS) { errno = EFBIG; return NULL; }

    aimem_arena_t *a = calloc(1, sizeof(*a));
    if (!a) return NULL;
    a->s = s;
    a->block = blk;
    a->reserved = (size_t)(maxb * blk);
    a->base = mmap(NULL, a->reserved, PROT_NONE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (a->base == MAP_FAILED) { free(a); return NULL; }
    /* the protocol carries at most AIMEM_HANDLES_PER_MSG handles per call: allocate, then grow */
    uint32_t first = init > AIMEM_HANDLES_PER_MSG ? AIMEM_HANDLES_PER_MSG : (uint32_t)init;
    rc = arena_op(a, DCMD_AIMEM_ARENA_ALLOC, model_id, first);
    uint32_t wait = a->last_wait_ms, recl = a->last_reclaimed;
    while (rc == 0 && a->nblocks < init) {
        uint32_t n = (uint32_t)(init - a->nblocks);
        if (n > AIMEM_HANDLES_PER_MSG) n = AIMEM_HANDLES_PER_MSG;
        rc = arena_op(a, DCMD_AIMEM_ARENA_GROW, 0, n);
        wait += a->last_wait_ms;
        recl += a->last_reclaimed;
    }
    a->last_wait_ms = wait;
    a->last_reclaimed = recl;
    if (rc != 0 && a->id) {
        aimem_arena_free_t f = {a->id, 0};
        dctl(s->fd, DCMD_AIMEM_ARENA_FREE, &f, sizeof(f));
    }
    if (rc != 0) {
        munmap(a->base, a->reserved);
        free(a);
        errno = rc;
        return NULL;
    }
    s->arenas[slot] = a;
    return a;
}

int aimem_arena_grow(aimem_arena_t *a, size_t add_bytes) {
    if (!a || add_bytes == 0) return EINVAL;
    if (a->orphan) return ENOTCONN;
    uint64_t add = (add_bytes + a->block - 1) / a->block;
    if ((uint64_t)a->nblocks + add > a->reserved / a->block) return EFBIG;
    uint32_t wait = 0, recl = 0;
    int rc = 0;
    while (rc == 0 && add > 0) {
        uint32_t n = add > AIMEM_HANDLES_PER_MSG ? AIMEM_HANDLES_PER_MSG : (uint32_t)add;
        rc = arena_op(a, DCMD_AIMEM_ARENA_GROW, 0, n);
        wait += a->last_wait_ms;
        recl += a->last_reclaimed;
        if (rc == 0) add -= n;
    }
    a->last_wait_ms = wait;
    a->last_reclaimed = recl;
    return rc;
}

int aimem_arena_shrink(aimem_arena_t *a, size_t keep_bytes) {
    if (!a) return EINVAL;
    if (a->orphan) return ENOTCONN;
    uint32_t keep = (uint32_t)(keep_bytes / a->block);
    if (keep >= a->nblocks) return 0;
    /* stop using the tail first, keep the address range reserved */
    mmap(a->base + (size_t)keep * a->block, (size_t)(a->nblocks - keep) * a->block, PROT_NONE,
         MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0);
    a->nblocks = keep;
    aimem_arena_shrink_t sh = {a->id, keep};
    return dctl(a->s->fd, DCMD_AIMEM_ARENA_SHRINK, &sh, sizeof(sh));
}

void aimem_arena_destroy(aimem_arena_t *a) {
    if (!a) return;
    aimem_arena_free_t f = {a->id, 0};
    munmap(a->base, a->reserved); /* for an orphan this is what finally returns the memory */
    if (!a->orphan) dctl(a->s->fd, DCMD_AIMEM_ARENA_FREE, &f, sizeof(f));
    for (int i = 0; i < MAX_LOCAL_ARENAS; i++) if (a->s->arenas[i] == a) a->s->arenas[i] = NULL;
    free(a);
}

void *aimem_arena_base(const aimem_arena_t *a) { return a ? a->base : NULL; }
size_t aimem_arena_size(const aimem_arena_t *a) { return a ? (size_t)a->nblocks * a->block : 0; }
uint32_t aimem_arena_tier(const aimem_arena_t *a) { return a ? a->tier : 0; }
uint32_t aimem_arena_last_wait_ms(const aimem_arena_t *a) { return a ? a->last_wait_ms : 0; }
uint32_t aimem_arena_last_reclaimed(const aimem_arena_t *a) { return a ? a->last_reclaimed : 0; }

int aimem_poll_pressure(aimem_t *s, int timeout_ms, aimem_pressure_cb cb, void *user) {
    if (!s) { errno = EINVAL; return -1; }
    struct _pulse p;
    uint64_t ns = (uint64_t)(timeout_ms < 0 ? 0 : timeout_ms) * 1000000ULL;
    if (TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_RECEIVE, NULL, &ns, NULL) == -1) return -1;
    if (MsgReceivePulse(s->chid, &p, sizeof(p), NULL) == -1) {
        if (errno == ETIMEDOUT) return 0;
        return -1;
    }
    if (p.code == AIMEM_PULSE_CODE_LEVEL) {
        uint32_t lv = 0;
        uint64_t fr = 0;
        if (s->level_cb && aimem_level(s, &lv, &fr) == 0) s->level_cb(lv, fr, s->level_user);
        return 0;
    }
    if (p.code != AIMEM_PULSE_CODE_PRESSURE) return 0;
    aimem_pressure_query_t q;
    int rc = dctl(s->fd, DCMD_AIMEM_PRESSURE_QUERY, &q, sizeof(q));
    if (rc != EOK) { errno = rc; return -1; }
    int shrunk = 0;
    for (uint32_t i = 0; i < q.count; i++) {
        aimem_arena_t *a = NULL;
        for (int k = 0; k < MAX_LOCAL_ARENAS; k++)
            if (s->arenas[k] && !s->arenas[k]->orphan && s->arenas[k]->id == q.entry[i].arena_id) a = s->arenas[k];
        if (!a) continue;
        size_t keep = (size_t)q.entry[i].target_blocks * a->block;
        if (cb) cb(a, keep, q.entry[i].deadline_ms, user);
        if (aimem_arena_shrink(a, keep) == EOK) shrunk++;
    }
    return shrunk;
}

int aimem_reconnect(aimem_t *s) {
    if (!s) return EINVAL;
    for (int i = 0; i < MAX_LOCAL_ARENAS; i++) if (s->arenas[i]) s->arenas[i]->orphan = 1;
    MsgUnregisterEvent(&s->ev);
    if (s->fd >= 0) close(s->fd);
    s->fd = -1;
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
}

int aimem_arena_is_orphaned(const aimem_arena_t *a) { return a ? a->orphan : 0; }

int aimem_ping(aimem_t *s) {
    if (!s) return EINVAL;
    aimem_stats_t st;
    return dctl(s->fd, DCMD_AIMEM_GET_STATS, &st, sizeof(st));
}

int aimem_status(char *buf, size_t len) {
    if (!buf || len == 0) return EINVAL;
    int fd = open(AIMEM_DEVICE_PATH, O_RDONLY);
    if (fd < 0) return errno;
    size_t got = 0;
    while (got + 1 < len) {
        ssize_t n = read(fd, buf + got, len - 1 - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    buf[got] = '\0';
    close(fd);
    return 0;
}
