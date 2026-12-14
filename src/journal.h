/*
 * journal.h —— devm-aimem 重启恢复用的状态日志（可移植，不依赖 QNX API）
 *
 * 日志放在具名共享内存对象里，驱动退出后仍然存在。内含两份完整副本（A、B）和一个丢失计数记录。
 * 每个条目、每个头部都带独立的 64 位 FNV-1a 校验值。
 * 本文件含数据结构、常量、写入接口和解码接口 jnl_decode。
 */
#ifndef AIMEM_JOURNAL_H
#define AIMEM_JOURNAL_H

#include <stddef.h>
#include <stdint.h>

#define JNL_MAGIC        0x4A4D4941u   /* "AIMJ" */
#define JNL_LOST_MAGIC   0x544C4D41u   /* 丢失计数记录魔数 */
#define JNL_VERSION      2u            /* 2：条目新增 blockmap（PCI BAR 块位图），条目 576 -> 584 字节 */
#define JNL_ENTRY_VALID  0x56414C44u   /* "VALD" */
#define JNL_ARENA_SLOTS  128           /* 2 x AIMEM_MAX_ARENAS：容纳一代旧条目 + 当前代 */
#define JNL_WEIGHT_SLOTS 64
#define JNL_SLOTS        (JNL_ARENA_SLOTS + JNL_WEIGHT_SLOTS)
#define JNL_MAX_OBJ      32            /* = AIMEM_MAX_BLOCKS；权重条目只用 1 个 */

#define JNL_KIND_ARENA   0u
#define JNL_KIND_WEIGHTS 1u
#define JNL_TIERS        2u            /* 层级数：0 后台，1 安全（与 AIMEM_TIER_* 一致） */

typedef struct { uint64_t dev, ino; } jnl_obj_t;

typedef struct {
    uint32_t  valid;        /* 最后写；JNL_ENTRY_VALID 表示有效，0 表示空槽或正在写 */
    uint32_t  kind;         /* 0 arena, 1 weights */
    uint64_t  seq;          /* 单调递增，两份副本都有效时取较大者（由 jnl_put 赋值） */
    uint64_t  generation;   /* 写入该条目的驱动实例启动时间 */
    int32_t   pid;
    uint32_t  tier;         /* AIMEM_TIER_* */
    uint64_t  start_time;   /* DCMD_PROC_INFO.start_time */
    uint64_t  bytes;        /* 计入内存池的字节数（权重条目为 0） */
    uint32_t  nobj;
    uint32_t  reserved;
    jnl_obj_t obj[JNL_MAX_OBJ];
    uint64_t  blockmap;     /* PCI BAR 后端：该条目占用的 BAR 块序号位图（bit i = 块 i，上限 64 块 = AIMEM_MAX_ARENAS）；其他后端为 0 */
    uint64_t  crc;          /* 覆盖 valid 之后到 crc 之前的全部字段 */
} jnl_entry_t;

typedef struct {
    uint32_t magic, version, size, reserved;
    uint64_t seq;
    uint64_t total_bytes[2];        /* 按层级：所有有效条目字节和 */
    uint64_t unattributed[2];       /* 持久化的来源不明旧占用 */
    uint64_t crc;                   /* 覆盖 crc 之前的全部字段 */
} jnl_header_t;

typedef struct { jnl_header_t hdr; jnl_entry_t e[JNL_SLOTS]; } jnl_copy_t;
typedef struct { uint32_t magic; uint32_t count; uint64_t crc; } jnl_lost_t;
typedef struct { jnl_copy_t copy[2]; jnl_lost_t lost; } jnl_file_t;

/* 无填充字节，布局固定，保证校验值与跨进程读取一致 */
_Static_assert(sizeof(jnl_obj_t) == 16, "jnl_obj_t 大小");
_Static_assert(sizeof(jnl_entry_t) == 584, "jnl_entry_t 大小");
_Static_assert(sizeof(jnl_header_t) == 64, "jnl_header_t 大小");
_Static_assert(sizeof(jnl_lost_t) == 16, "jnl_lost_t 大小");

/* 64 位 FNV-1a（与驱动现有 fnv1a() 算法相同） */
uint64_t jnl_fnv1a(const void *p, size_t n);

/* 校验值计算：条目覆盖 kind..reserved/obj（valid 之后、crc 之前）；头部覆盖 crc 之前；丢失记录覆盖 magic、count */
uint64_t jnl_entry_crc(const jnl_entry_t *e);
uint64_t jnl_header_crc(const jnl_header_t *h);
uint64_t jnl_lost_crc(const jnl_lost_t *l);

/*
 * 写一条（slot 越界或 content 为空时不做任何事）。
 * 每份副本依次执行：valid=0 → 内容+crc → valid=VALID；A、B 依次写；
 * 然后两份头部依次重算 total_bytes 与 crc。
 * seq 由本函数赋值（两份头部有效 seq 的最大值 + 1），忽略 content->seq、valid、crc。
 * nobj 超过 JNL_MAX_OBJ 时按 JNL_MAX_OBJ 截断；tier 必须小于 JNL_TIERS，否则不写入。
 */
void jnl_put(jnl_file_t *f, uint32_t slot, const jnl_entry_t *content);

/* 清除一个槽位：两份副本依次 valid=0 并清零内容，然后两份头部依次重算 */
void jnl_clear(jnl_file_t *f, uint32_t slot);

/* 保存来源不明旧占用：两份头部依次改写并重算 crc */
void jnl_set_unattributed(jnl_file_t *f, const uint64_t ua[2]);

/* 初始化为空日志（全部清零，两份头部有效），并写入带独立 crc 的丢失计数 */
void jnl_init(jnl_file_t *f, uint32_t lost_count);

/* 解码汇总结果（需求 2.1、2.5、2.6、2.7、2.11、2.13） */
typedef struct {
    int      header_ok;            /* 至少一个头部有效 */
    uint32_t lost_count;           /* 已包含本次（若两头部都坏则 +1） */
    uint32_t nentries;             /* 可读条目数 */
    uint32_t slot[JNL_SLOTS];      /* 可读条目所在槽位 */
    jnl_entry_t entry[JNL_SLOTS];  /* 选定副本中的条目内容 */
    uint32_t ncorrupt;             /* 两份副本都损坏的条目数 */
    uint64_t legacy[2];            /* 可读条目按层级字节和 */
    uint64_t unattributed[2];      /* 头部 unattributed + max(0, 头部总量 - 可读和)（仅当存在损坏条目） */
} jnl_summary_t;

/*
 * 纯函数：只读 f，结果写入 out。
 * 逐条选择校验有效的副本；两份都有效取 seq 较大者（相等取 A）；两份都坏计入 ncorrupt。
 * 两个头部都坏：条目为空、legacy/unattributed 为 0、lost_count + 1。
 * pool_capacity：legacy 与 unattributed 四项之和按顺序截断到该容量以内。
 */
void jnl_decode(const jnl_file_t *f, uint64_t pool_capacity, jnl_summary_t *out);

#endif /* AIMEM_JOURNAL_H */
