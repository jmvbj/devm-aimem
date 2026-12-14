/*
 * journal.c - the write side of the state journal (portable, no QNX API)
 *
 * Memory reads/writes only, no file I/O and no messages, so it can be called holding the lock on the allocation path.
 */
#include "journal.h"

#include <string.h>

/* write-ordering barrier: keeps the "clear valid, write contents, set valid last" order from being reordered by the compiler or CPU */
#define JNL_BARRIER() __atomic_thread_fence(__ATOMIC_SEQ_CST)

uint64_t jnl_fnv1a(const void *p, size_t n)
{
    const uint8_t *b = (const uint8_t *)p;
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ULL; }
    return h;
}

uint64_t jnl_entry_crc(const jnl_entry_t *e)
{
    const size_t off = offsetof(jnl_entry_t, kind);
    return jnl_fnv1a((const uint8_t *)e + off, offsetof(jnl_entry_t, crc) - off);
}

uint64_t jnl_header_crc(const jnl_header_t *h)
{
    return jnl_fnv1a(h, offsetof(jnl_header_t, crc));
}

uint64_t jnl_lost_crc(const jnl_lost_t *l)
{
    return jnl_fnv1a(l, offsetof(jnl_lost_t, crc));
}

/* read the maximum header seq (trusting only headers whose magic and checksum are both correct) */
static uint64_t jnl_max_seq(const jnl_file_t *f)
{
    uint64_t m = 0;
    for (int c = 0; c < 2; c++) {
        const jnl_header_t *h = &f->copy[c].hdr;
        if (h->magic == JNL_MAGIC && h->crc == jnl_header_crc(h) && h->seq > m) m = h->seq;
    }
    return m;
}

/* whether an entry is valid (valid flag, tier range, and checksum all pass) */
static int jnl_entry_ok(const jnl_entry_t *e)
{
    return e->valid == JNL_ENTRY_VALID && e->tier < JNL_TIERS && e->crc == jnl_entry_crc(e);
}

/* saturating addition: a forged huge byte count cannot wrap */
static uint64_t jnl_sat_add(uint64_t a, uint64_t b)
{
    return (a > UINT64_MAX - b) ? UINT64_MAX : a + b;
}

/* recompute one header: total_bytes is the sum of this copy's valid entries' bytes; if ua is non-NULL, unattributed is rewritten too */
static void jnl_refresh_header(jnl_copy_t *c, uint64_t seq, const uint64_t *ua)
{
    uint64_t total[JNL_TIERS] = {0, 0};
    for (uint32_t i = 0; i < JNL_SLOTS; i++) {
        /* saturating accumulation: a forged huge byte count must not wrap, or unattributed would be under-counted */
        if (jnl_entry_ok(&c->e[i]))
            total[c->e[i].tier] = jnl_sat_add(total[c->e[i].tier], c->e[i].bytes);
    }
    jnl_header_t h = c->hdr;
    h.magic = JNL_MAGIC;
    h.version = JNL_VERSION;
    h.size = (uint32_t)sizeof(jnl_copy_t);
    h.reserved = 0;
    h.seq = seq;
    h.total_bytes[0] = total[0];
    h.total_bytes[1] = total[1];
    if (ua) { h.unattributed[0] = ua[0]; h.unattributed[1] = ua[1]; }
    h.crc = jnl_header_crc(&h);
    JNL_BARRIER();
    c->hdr = h;
    JNL_BARRIER();
}

void jnl_put(jnl_file_t *f, uint32_t slot, const jnl_entry_t *content)
{
    if (!f || !content || slot >= JNL_SLOTS || content->tier >= JNL_TIERS) return;

    const uint64_t seq = jnl_max_seq(f) + 1;

    /* build the full entry locally, zeroing unused object slots so the checksum is reproducible */
    jnl_entry_t t;
    memset(&t, 0, sizeof t);
    t.kind = content->kind;
    t.seq = seq;
    t.generation = content->generation;
    t.pid = content->pid;
    t.tier = content->tier;
    t.start_time = content->start_time;
    t.bytes = content->bytes;
    t.nobj = content->nobj > JNL_MAX_OBJ ? JNL_MAX_OBJ : content->nobj;
    t.blockmap = content->blockmap;
    for (uint32_t i = 0; i < t.nobj; i++) t.obj[i] = content->obj[i];
    t.valid = JNL_ENTRY_VALID;
    t.crc = jnl_entry_crc(&t);

    /* each copy: valid=0 -> contents and crc -> valid=VALID; A then B */
    for (int c = 0; c < 2; c++) {
        jnl_entry_t *d = &f->copy[c].e[slot];
        volatile uint32_t *vp = &d->valid;
        *vp = 0;
        JNL_BARRIER();
        memcpy((uint8_t *)d + offsetof(jnl_entry_t, kind),
               (const uint8_t *)&t + offsetof(jnl_entry_t, kind),
               sizeof(jnl_entry_t) - offsetof(jnl_entry_t, kind));
        JNL_BARRIER();
        *vp = JNL_ENTRY_VALID;
        JNL_BARRIER();
    }

    /* both headers recomputed in turn */
    for (int c = 0; c < 2; c++) jnl_refresh_header(&f->copy[c], seq, NULL);
}

void jnl_clear(jnl_file_t *f, uint32_t slot)
{
    if (!f || slot >= JNL_SLOTS) return;

    const uint64_t seq = jnl_max_seq(f) + 1;

    for (int c = 0; c < 2; c++) {
        jnl_entry_t *d = &f->copy[c].e[slot];
        volatile uint32_t *vp = &d->valid;
        *vp = 0;
        JNL_BARRIER();
        memset((uint8_t *)d + offsetof(jnl_entry_t, kind), 0,
               sizeof(jnl_entry_t) - offsetof(jnl_entry_t, kind));
        JNL_BARRIER();
    }

    for (int c = 0; c < 2; c++) jnl_refresh_header(&f->copy[c], seq, NULL);
}

void jnl_set_unattributed(jnl_file_t *f, const uint64_t ua[2])
{
    if (!f || !ua) return;
    const uint64_t seq = jnl_max_seq(f) + 1;
    for (int c = 0; c < 2; c++) jnl_refresh_header(&f->copy[c], seq, ua);
}

void jnl_init(jnl_file_t *f, uint32_t lost_count)
{
    if (!f) return;

    memset(f, 0, sizeof *f);

    /* loss-count record: its own crc, part of neither copy */
    jnl_lost_t l;
    memset(&l, 0, sizeof l);
    l.magic = JNL_LOST_MAGIC;
    l.count = lost_count;
    l.crc = jnl_lost_crc(&l);
    f->lost = l;
    JNL_BARRIER();

    /* both empty headers generated in turn */
    static const uint64_t zero[2] = {0, 0};
    for (int c = 0; c < 2; c++) jnl_refresh_header(&f->copy[c], 0, zero);
}

/* ---------------- decode side (pure function, read-only) ---------------- */

/* whether a header is valid (magic and checksum both correct) */
static int jnl_hdr_ok(const jnl_header_t *h)
{
    return h->magic == JNL_MAGIC && h->crc == jnl_header_crc(h);
}

/* whether an entry's contents are all zero (a cleared or never-used slot) */
static int jnl_entry_zero(const jnl_entry_t *e)
{
    const uint8_t *p = (const uint8_t *)e;
    for (size_t i = 0; i < sizeof *e; i++) if (p[i]) return 0;
    return 1;
}

/* subtract want from cap, return the amount actually available, and update cap */
static uint64_t jnl_take(uint64_t want, uint64_t *cap)
{
    uint64_t r = want < *cap ? want : *cap;
    *cap -= r;
    return r;
}

void jnl_decode(const jnl_file_t *f, uint64_t pool_capacity, jnl_summary_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    if (!f) return;

    /* loss-count record: treated as 0 if its checksum fails */
    const uint32_t lost = (f->lost.magic == JNL_LOST_MAGIC && f->lost.crc == jnl_lost_crc(&f->lost))
                          ? f->lost.count : 0;
    out->lost_count = lost;

    const int okA = jnl_hdr_ok(&f->copy[0].hdr);
    const int okB = jnl_hdr_ok(&f->copy[1].hdr);
    if (!okA && !okB) {
        /* both headers bad: zero old usage, loss count +1 (saturating) */
        out->header_ok = 0;
        out->lost_count = lost == UINT32_MAX ? lost : lost + 1;
        return;
    }
    out->header_ok = 1;

    /* pick a header: if both are valid take the larger seq, ties take A */
    const jnl_header_t *hd;
    if (okA && okB) hd = (f->copy[1].hdr.seq > f->copy[0].hdr.seq) ? &f->copy[1].hdr : &f->copy[0].hdr;
    else hd = okA ? &f->copy[0].hdr : &f->copy[1].hdr;

    /* pick a copy per entry */
    for (uint32_t i = 0; i < JNL_SLOTS; i++) {
        const jnl_entry_t *a = &f->copy[0].e[i];
        const jnl_entry_t *b = &f->copy[1].e[i];
        const int va = jnl_entry_ok(a);
        const int vb = jnl_entry_ok(b);
        const jnl_entry_t *sel = NULL;
        if (va && vb) sel = (b->seq > a->seq) ? b : a;
        else if (va) sel = a;
        else if (vb) sel = b;
        else if (jnl_entry_zero(a) && jnl_entry_zero(b)) continue;   /* a normal empty slot */
        else { out->ncorrupt++; continue; }                          /* both corrupt */

        jnl_entry_t *d = &out->entry[out->nentries];
        *d = *sel;
        if (d->nobj > JNL_MAX_OBJ) d->nobj = JNL_MAX_OBJ;            /* defensive: keep the object count in range */
        out->slot[out->nentries++] = i;
        out->legacy[d->tier] = jnl_sat_add(out->legacy[d->tier], d->bytes);
    }

    /* unattributed old usage: the header's persisted value, plus the difference between the header total and the readable sum when corrupt entries exist */
    for (uint32_t t = 0; t < JNL_TIERS; t++) {
        uint64_t ua = hd->unattributed[t];
        if (out->ncorrupt > 0 && hd->total_bytes[t] > out->legacy[t])
            ua = jnl_sat_add(ua, hd->total_bytes[t] - out->legacy[t]);
        out->unattributed[t] = ua;
    }

    /* clamp to pool capacity (requirement 2.13): legacy[0], legacy[1], unattributed[0], unattributed[1] in order */
    uint64_t cap = pool_capacity;
    out->legacy[0] = jnl_take(out->legacy[0], &cap);
    out->legacy[1] = jnl_take(out->legacy[1], &cap);
    out->unattributed[0] = jnl_take(out->unattributed[0], &cap);
    out->unattributed[1] = jnl_take(out->unattributed[1], &cap);
}
