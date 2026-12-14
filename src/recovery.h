/*
 * recovery.h - 重启恢复的纯决策逻辑（不依赖 QNX API，可在主机上编译做属性测试）。
 *
 * 只做判断，不做 I/O：内核事实由驱动的 procfacts 采集后传入。
 */
#ifndef AIMEM_RECOVERY_H
#define AIMEM_RECOVERY_H

#include <stdint.h>
#include "journal.h"

/* 进程是否存在 */
typedef enum { RF_ABSENT = 0, RF_PRESENT = 1 } rf_exist_t;

/* 映射检查结论：RM_ERROR 表示读取映射表失败 */
typedef enum { RM_FREE = 0, RM_HOLDS = 1, RM_ERROR = 2 } rf_map_t;

/* 由 procfacts 采集的内核事实 */
typedef struct {
    rf_exist_t exist;
    uint64_t   start_time;
    rf_map_t   maps;              /* 已排除 Own_Object 后的结论 */
} rf_facts_t;

/* 恢复决定 */
typedef enum { RD_WAIT = 0, RD_KEEP = 1, RD_CLEAR = 2, RD_KILL = 3 } rd_t;

/*
 * 身份核对：进程存在且启动时间与条目一致时返回 1，否则返回 0。
 * e 或 facts 为 NULL 时返回 0。
 */
int recovery_identity_ok(const jnl_entry_t *e, const rf_facts_t *facts);

/*
 * 决策（纯函数，按 design.md 决策表顺序，第一条命中即返回）。
 * now_ms / grace_end_ms 由调用者给出。
 * 参数为 NULL 时返回 RD_KEEP（最保守：不清除、不结束）。
 * 返回 RD_KILL 时 recovery_identity_ok 必为真；层级为安全层（非后台层）时绝不返回 RD_KILL。
 */
rd_t recovery_decide(const jnl_entry_t *e, const rf_facts_t *facts,
                     uint64_t now_ms, uint64_t grace_end_ms);

/*
 * 判断进程是否仍持有旧对象（纯函数）。
 * read_failed 非 0 时返回 RM_ERROR；
 * 否则当存在某个 mapped[i] 属于 obj[] 且不属于 own[] 时返回 RM_HOLDS，其余返回 RM_FREE。
 * 指针为 NULL 时按对应个数为 0 处理。
 */
rf_map_t recovery_holds(const jnl_obj_t *obj, uint32_t nobj,
                        const jnl_obj_t *mapped, uint32_t nmapped,
                        const jnl_obj_t *own, uint32_t nown, int read_failed);

/* 准入判断所需的账目快照（层级下标：0 = 后台层，1 = 安全层） */
typedef struct {
    uint64_t pool_bytes;        /* 池总容量 */
    uint64_t safety_reserved;   /* 安全层预留 */
    uint64_t used_safety;       /* 当前代安全层占用 */
    uint64_t used_bg;           /* 当前代后台层占用 */
    uint64_t legacy[2];         /* 可读旧条目占用，按层级 */
    uint64_t unattr[2];         /* 来源不明旧占用，按层级 */
} rc_acct_t;

/* 准入结论 */
typedef enum { RA_OK = 0, RA_NOMEM = 1, RA_AGAIN = 2 } ra_t;

/*
 * 剩余字节数（纯函数）：
 * 已占用 = used_safety + used_bg + legacy[0] + legacy[1] + unattr[0] + unattr[1]（饱和相加），
 * 已占用不小于池容量时返回 0。a 为 NULL 时返回 0。
 */
uint64_t recovery_free_bytes(const rc_acct_t *a);

/*
 * 未预留模型的准入判断（纯函数）：
 * - 后台层（tier == 0）：used_bg + legacy[0] + unattr[0] + bytes 超过 pool - safety_reserved 返回 RA_NOMEM；
 *   否则剩余足够返回 RA_OK，不足返回 RA_NOMEM。
 * - 其他层（安全层）：剩余足够返回 RA_OK；
 *   used_safety + legacy[1] + unattr[1] + bytes 超过池容量返回 RA_NOMEM；否则返回 RA_AGAIN（等后台层让出）。
 * 无旧占用时与原行为一致。a 为 NULL 时返回 RA_NOMEM。
 */
ra_t recovery_admit(const rc_acct_t *a, uint32_t tier, uint64_t bytes);

/* ---- PCI BAR 日志损坏保护（纯函数）---- */
/* 块的去向：RC_BLK_FREE 清零放回池；RC_BLK_OLD 被可读旧条目的块位图声明，保持隔离；
 * RC_BLK_UNK 日志不可信时无法确认空闲的块，保持隔离且不清零，保护解除时才清零放回池。 */
typedef enum { RC_BLK_FREE = 0, RC_BLK_OLD = 1, RC_BLK_UNK = 2 } rc_blk_t;
/*
 * 保护是否生效：unattr[0] + unattr[1] > 0（饱和相加，任一项非 0 即成立）或 lost_unacked 非 0 时返回 1。
 * unattr 为 NULL 时按 0 处理。
 */
int rc_bar_guard_active(const uint64_t unattr[2], int lost_unacked);
/*
 * 启动时块 idx 的去向：held 为可读旧条目声明的块位图（仅低 64 块有效）。
 * 声明过的块恒为 RC_BLK_OLD（idx >= 64 不可能被声明）；其余块在 guard 为 0 时为 RC_BLK_FREE，否则为 RC_BLK_UNK。
 */
rc_blk_t rc_bar_block_class(uint32_t idx, uint64_t held, int guard);
/*
 * 审计限频：last_ns 为 0 表示尚未写过；否则距上次不足 interval_ns 返回 0。
 * now_ns 小于 last_ns（时钟回退）时返回 0。
 */
int rc_bar_audit_allow(uint64_t last_ns, uint64_t now_ns, uint64_t interval_ns);

#endif /* AIMEM_RECOVERY_H */
