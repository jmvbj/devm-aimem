/*
 * journal.c —— 状态日志写入侧实现（可移植，不依赖 QNX API）
 *
 * 只做内存读写，不做文件 I/O，不发消息，可在分配路径上持锁调用。
 */
#include "journal.h"

#include <string.h>

/* 写入顺序屏障：保证"先清有效标记、再写内容、最后置有效标记"的顺序不被编译器或 CPU 重排 */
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

/* 读取头部 seq 的最大值（只采信魔数与校验值都正确的头部） */
static uint64_t jnl_max_seq(const jnl_file_t *f)
{
    uint64_t m = 0;
    for (int c = 0; c < 2; c++) {
        const jnl_header_t *h = &f->copy[c].hdr;
        if (h->magic == JNL_MAGIC && h->crc == jnl_header_crc(h) && h->seq > m) m = h->seq;
    }
    return m;
}

/* 条目是否有效（有效标记、层级范围、校验值都通过） */
static int jnl_entry_ok(const jnl_entry_t *e)
{
    return e->valid == JNL_ENTRY_VALID && e->tier < JNL_TIERS && e->crc == jnl_entry_crc(e);
}

/* 饱和加法：伪造的巨大字节数不会回绕 */
static uint64_t jnl_sat_add(uint64_t a, uint64_t b)
{
    return (a > UINT64_MAX - b) ? UINT64_MAX : a + b;
}

/* 重算一份头部：total_bytes 取本副本全部有效条目的字节和；ua 非空时同时改写 unattributed */
static void jnl_refresh_header(jnl_copy_t *c, uint64_t seq, const uint64_t *ua)
{
    uint64_t total[JNL_TIERS] = {0, 0};
    for (uint32_t i = 0; i < JNL_SLOTS; i++) {
        /* 饱和累加：伪造的巨大字节数不得回绕，否则 unattributed 会被低估 */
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

    /* 在本地构造完整条目，未使用的对象位清零，使校验值可复现 */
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

    /* 每份副本：valid=0 → 内容与 crc → valid=VALID；A、B 依次写 */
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

    /* 两份头部依次重算 */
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

    /* 丢失计数记录：独立 crc，不属于任何一份副本 */
    jnl_lost_t l;
    memset(&l, 0, sizeof l);
    l.magic = JNL_LOST_MAGIC;
    l.count = lost_count;
    l.crc = jnl_lost_crc(&l);
    f->lost = l;
    JNL_BARRIER();

    /* 两份空头部依次生成 */
    static const uint64_t zero[2] = {0, 0};
    for (int c = 0; c < 2; c++) jnl_refresh_header(&f->copy[c], 0, zero);
}

/* ---------------- 解码侧（纯函数，只读） ---------------- */

/* 头部是否有效（魔数与校验值都正确） */
static int jnl_hdr_ok(const jnl_header_t *h)
{
    return h->magic == JNL_MAGIC && h->crc == jnl_header_crc(h);
}

/* 条目内容是否全零（已清除或从未使用的槽位） */
static int jnl_entry_zero(const jnl_entry_t *e)
{
    const uint8_t *p = (const uint8_t *)e;
    for (size_t i = 0; i < sizeof *e; i++) if (p[i]) return 0;
    return 1;
}

/* 从 cap 中扣除 want，返回实际可用量并更新 cap */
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

    /* 丢失计数记录：校验失败时按 0 处理 */
    const uint32_t lost = (f->lost.magic == JNL_LOST_MAGIC && f->lost.crc == jnl_lost_crc(&f->lost))
                          ? f->lost.count : 0;
    out->lost_count = lost;

    const int okA = jnl_hdr_ok(&f->copy[0].hdr);
    const int okB = jnl_hdr_ok(&f->copy[1].hdr);
    if (!okA && !okB) {
        /* 两个头部都坏：零旧占用，丢失计数 +1（饱和） */
        out->header_ok = 0;
        out->lost_count = lost == UINT32_MAX ? lost : lost + 1;
        return;
    }
    out->header_ok = 1;

    /* 选头部：两份都有效取 seq 较大者，相等取 A */
    const jnl_header_t *hd;
    if (okA && okB) hd = (f->copy[1].hdr.seq > f->copy[0].hdr.seq) ? &f->copy[1].hdr : &f->copy[0].hdr;
    else hd = okA ? &f->copy[0].hdr : &f->copy[1].hdr;

    /* 逐条选择副本 */
    for (uint32_t i = 0; i < JNL_SLOTS; i++) {
        const jnl_entry_t *a = &f->copy[0].e[i];
        const jnl_entry_t *b = &f->copy[1].e[i];
        const int va = jnl_entry_ok(a);
        const int vb = jnl_entry_ok(b);
        const jnl_entry_t *sel = NULL;
        if (va && vb) sel = (b->seq > a->seq) ? b : a;
        else if (va) sel = a;
        else if (vb) sel = b;
        else if (jnl_entry_zero(a) && jnl_entry_zero(b)) continue;   /* 正常空槽 */
        else { out->ncorrupt++; continue; }                          /* 两份都坏 */

        jnl_entry_t *d = &out->entry[out->nentries];
        *d = *sel;
        if (d->nobj > JNL_MAX_OBJ) d->nobj = JNL_MAX_OBJ;            /* 防御：对象个数不越界 */
        out->slot[out->nentries++] = i;
        out->legacy[d->tier] = jnl_sat_add(out->legacy[d->tier], d->bytes);
    }

    /* 来源不明旧占用：头部持久化值，存在损坏条目时再加上头部总量与可读和之差 */
    for (uint32_t t = 0; t < JNL_TIERS; t++) {
        uint64_t ua = hd->unattributed[t];
        if (out->ncorrupt > 0 && hd->total_bytes[t] > out->legacy[t])
            ua = jnl_sat_add(ua, hd->total_bytes[t] - out->legacy[t]);
        out->unattributed[t] = ua;
    }

    /* 按池容量截断（需求 2.13）：依次 legacy[0]、legacy[1]、unattributed[0]、unattributed[1] */
    uint64_t cap = pool_capacity;
    out->legacy[0] = jnl_take(out->legacy[0], &cap);
    out->legacy[1] = jnl_take(out->legacy[1], &cap);
    out->unattributed[0] = jnl_take(out->unattributed[0], &cap);
    out->unattributed[1] = jnl_take(out->unattributed[1], &cap);
}
