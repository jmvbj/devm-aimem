/*
 * recovery.c - 重启恢复的纯决策逻辑实现（无 QNX API、无 I/O）。
 */
#include <stddef.h>
#include "recovery.h"

/* 后台层数值，与 aimem_proto.h 的 AIMEM_TIER_BACKGROUND 一致；本文件不引入该头文件以保持可移植 */
#define RC_TIER_BACKGROUND 0U

static int obj_in(const jnl_obj_t *set, uint32_t n, const jnl_obj_t *x)
{
    uint32_t i;

    if (set == NULL)
        return 0;
    for (i = 0; i < n; i++) {
        if (set[i].dev == x->dev && set[i].ino == x->ino)
            return 1;
    }
    return 0;
}

int recovery_identity_ok(const jnl_entry_t *e, const rf_facts_t *facts)
{
    if (e == NULL || facts == NULL)
        return 0;
    if (facts->exist != RF_PRESENT)
        return 0;
    return facts->start_time == e->start_time;
}

rd_t recovery_decide(const jnl_entry_t *e, const rf_facts_t *facts,
                     uint64_t now_ms, uint64_t grace_end_ms)
{
    if (e == NULL || facts == NULL)
        return RD_KEEP;

    /* 进程不存在：清除，不发信号 */
    if (facts->exist == RF_ABSENT)
        return RD_CLEAR;
    /* 启动时间不一致（pid 被复用）：清除，不发信号 */
    if (facts->start_time != e->start_time)
        return RD_CLEAR;

    /* 非后台层一律按安全层处理：只记账，绝不结束 */
    if (e->tier != RC_TIER_BACKGROUND)
        return (facts->maps == RM_FREE) ? RD_CLEAR : RD_KEEP;

    /* 后台层：宽限期内等待 */
    if (now_ms < grace_end_ms)
        return RD_WAIT;
    /* 宽限期后：不再映射则清除，仍映射或读取失败则结束 */
    if (facts->maps == RM_FREE)
        return RD_CLEAR;
    return RD_KILL;
}

rf_map_t recovery_holds(const jnl_obj_t *obj, uint32_t nobj,
                        const jnl_obj_t *mapped, uint32_t nmapped,
                        const jnl_obj_t *own, uint32_t nown, int read_failed)
{
    uint32_t i;

    /* 读取失败视为仍持有（稳妥优先） */
    if (read_failed)
        return RM_ERROR;
    if (obj == NULL || mapped == NULL)
        return RM_FREE;

    for (i = 0; i < nmapped; i++) {
        /* 属于新驱动自己的对象（ino 被重用）不算旧对象 */
        if (obj_in(obj, nobj, &mapped[i]) && !obj_in(own, nown, &mapped[i]))
            return RM_HOLDS;
    }
    return RM_FREE;
}

/* ------------------------------------------------------------- 账目与准入 */

/* 饱和加法，避免溢出回绕后误判为有空余 */
static uint64_t rc_sat_add(uint64_t a, uint64_t b)
{
    return (a > UINT64_MAX - b) ? UINT64_MAX : a + b;
}

/* 全部已占用量：当前代两层 + 旧条目两层 + 来源不明两层 */
static uint64_t rc_used_total(const rc_acct_t *a)
{
    uint64_t u = rc_sat_add(a->used_safety, a->used_bg);
    u = rc_sat_add(u, a->legacy[0]);
    u = rc_sat_add(u, a->legacy[1]);
    u = rc_sat_add(u, a->unattr[0]);
    u = rc_sat_add(u, a->unattr[1]);
    return u;
}

uint64_t recovery_free_bytes(const rc_acct_t *a)
{
    if (!a) return 0;
    uint64_t used = rc_used_total(a);
    return used >= a->pool_bytes ? 0 : a->pool_bytes - used;
}

ra_t recovery_admit(const rc_acct_t *a, uint32_t tier, uint64_t bytes)
{
    if (!a) return RA_NOMEM;
    uint64_t freeb = recovery_free_bytes(a);

    if (tier == RC_TIER_BACKGROUND) {
        /* 后台层上限 = 池容量 - 安全层预留；已占用按层级计入旧占用 */
        uint64_t bg_cap = a->pool_bytes > a->safety_reserved ? a->pool_bytes - a->safety_reserved : 0;
        uint64_t bg_used = rc_sat_add(rc_sat_add(a->used_bg, a->legacy[0]), a->unattr[0]);
        if (rc_sat_add(bg_used, bytes) > bg_cap) return RA_NOMEM;
        return freeb >= bytes ? RA_OK : RA_NOMEM;
    }
    if (freeb >= bytes) return RA_OK;
    /* 安全层可占用所有不属于安全层的部分，安全层旧占用同样计入 */
    uint64_t sf_used = rc_sat_add(rc_sat_add(a->used_safety, a->legacy[1]), a->unattr[1]);
    if (rc_sat_add(sf_used, bytes) > a->pool_bytes) return RA_NOMEM;
    return RA_AGAIN;
}

int rc_bar_guard_active(const uint64_t unattr[2], int lost_unacked)
{
    if (lost_unacked) return 1;
    if (!unattr) return 0;
    return (unattr[0] | unattr[1]) != 0;
}
rc_blk_t rc_bar_block_class(uint32_t idx, uint64_t held, int guard)
{
    if (idx < 64 && (held & (1ULL << idx))) return RC_BLK_OLD;
    return guard ? RC_BLK_UNK : RC_BLK_FREE;
}
int rc_bar_audit_allow(uint64_t last_ns, uint64_t now_ns, uint64_t interval_ns)
{
    if (last_ns == 0) return 1;
    if (now_ns < last_ns) return 0;
    return now_ns - last_ns >= interval_ns;
}
