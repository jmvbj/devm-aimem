/*
 * aimem_proto.h - wire protocol between devm-aimem and its clients (devctl ABI).
 * Applications should normally use <aimem.h> (libaimem) instead of this header.
 *
 * All structures use fixed-width types only; sizes are checked with _Static_assert.
 */
#ifndef AIMEM_PROTO_H
#define AIMEM_PROTO_H

#include <devctl.h>
#include <stdint.h>
#include <sys/mman.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AIMEM_DEVICE_PATH        "/dev/aimem"
#define AIMEM_ABI_VERSION        0x00030100U
#define AIMEM_MAX_NAME_LEN       64
#define AIMEM_MAX_PATH_LEN       256
#define AIMEM_MAX_MODELS         16
#define AIMEM_MAX_ARENAS         64
#define AIMEM_MAX_BLOCKS         32   /* per arena */
#define AIMEM_HANDLES_PER_MSG    16   /* new blocks per ALLOC/GROW call */
#define AIMEM_MAX_PRESSURE       8    /* entries per PRESSURE_QUERY */
#define AIMEM_PAGE_SIZE          4096ULL

/* mmap() offset on /dev/aimem that selects a model's weights (returned by DCMD_AIMEM_MAP_WEIGHTS).
 * The driver answers the mmap with its vault object (enhanced _IO_MMAP reply), so no handle is involved. */
#define AIMEM_MMAP_WEIGHTS_TAG   (1ULL << 40)
#define AIMEM_MMAP_OFF_WEIGHTS(model_id) (AIMEM_MMAP_WEIGHTS_TAG | ((uint64_t)(model_id) << 20))

#define AIMEM_TIER_BACKGROUND    0U   /* revocable, e.g. cockpit LLM KV cache */
#define AIMEM_TIER_SAFETY        1U   /* reserved, never revoked, e.g. ADAS vision */

/* Pulse code delivered to a client that holds blocks the driver wants back. */
#define AIMEM_PULSE_CODE_PRESSURE (_PULSE_CODE_MINAVAIL + 7)
/* Pulse code delivered to level subscribers when the pool pressure level changes. */
#define AIMEM_PULSE_CODE_LEVEL    (_PULSE_CODE_MINAVAIL + 8)

#define AIMEM_LEVEL_NORMAL   0U
#define AIMEM_LEVEL_ELEVATED 1U   /* free share below elevated_pct */
#define AIMEM_LEVEL_CRITICAL 2U   /* free share below critical_pct, or a safety request is being held */

typedef struct {
    char     name[AIMEM_MAX_NAME_LEN];
    char     file_path[AIMEM_MAX_PATH_LEN];
    uint32_t tier;              /* IN: AIMEM_TIER_* */
    uint32_t model_id;          /* OUT */
    uint64_t workspace_bytes;   /* IN: workspace reserved for this model (safety tier only) */
    uint64_t size_bytes;        /* OUT: page-aligned size in vault */
    uint64_t checksum;          /* OUT: FNV-1a 64 of the stored image */
} aimem_register_model_t;

typedef struct {
    char         name[AIMEM_MAX_NAME_LEN];
    uint32_t     model_id;      /* OUT */
    uint32_t     server_pid;    /* OUT */
    uint64_t     size_bytes;    /* OUT */
    uint64_t     checksum;      /* OUT */
    uint64_t     mmap_off;      /* OUT: pass to mmap(PROT_READ, MAP_SHARED) on this same fd */
    uint64_t     reserved1;
} aimem_map_weights_t;

/* Used by both ALLOC (arena_id = 0) and GROW (arena_id = existing arena). */
typedef struct {
    uint32_t     arena_id;      /* IN (GROW) / OUT (ALLOC) */
    uint32_t     model_id;      /* IN (ALLOC): charge this model's reserved workspace, 0 = none */
    uint32_t     add_blocks;    /* IN: 1..AIMEM_HANDLES_PER_MSG */
    uint32_t     tier;          /* OUT: resolved by policy, never taken from the client */
    uint32_t     server_pid;    /* OUT */
    uint32_t     first_block;   /* OUT: index of the first new block */
    uint32_t     nblocks;       /* OUT: blocks in the arena after this call */
    uint32_t     reclaimed_blocks; /* OUT: blocks taken back from background holders */
    uint32_t     waited_ms;     /* OUT: time this request was held while others yielded */
    uint32_t     reserved0;
    uint64_t     block_bytes;   /* OUT */
    shm_handle_t handles[AIMEM_HANDLES_PER_MSG]; /* OUT: one single-use RW NOFD handle per new block */
} aimem_arena_op_t;

typedef struct {
    uint32_t arena_id;          /* IN */
    uint32_t keep_blocks;       /* IN: blocks [keep_blocks, n) are released */
} aimem_arena_shrink_t;

typedef struct {
    uint32_t arena_id;          /* IN */
    uint32_t reserved0;
} aimem_arena_free_t;

typedef struct {
    uint32_t arena_id;
    uint32_t nblocks;           /* currently held */
    uint32_t target_blocks;     /* driver asks the client to shrink to this */
    uint32_t deadline_ms;       /* time left before forced revocation */
} aimem_pressure_entry_t;

typedef struct {
    uint32_t               count; /* OUT */
    uint32_t               reserved0;
    aimem_pressure_entry_t entry[AIMEM_MAX_PRESSURE];
} aimem_pressure_query_t;

typedef struct {
    int32_t  target_pid;        /* IN (loader only) */
    uint32_t revoked_blocks;    /* OUT */
    uint64_t reclaimed_bytes;   /* OUT */
} aimem_revoke_pid_t;

typedef struct {
    uint32_t abi_version;
    uint32_t active_models;
    uint32_t active_arenas;
    uint32_t pending_requests;
    uint64_t block_bytes;
    uint64_t vault_capacity_bytes;
    uint64_t vault_used_bytes;
    uint64_t pool_capacity_bytes;
    uint64_t safety_reserved_bytes;
    uint64_t safety_committed_bytes;
    uint64_t used_safety_bytes;
    uint64_t used_background_bytes;
    uint64_t total_notified;
    uint64_t total_yielded_blocks;
    uint64_t total_forced_blocks;
    uint64_t total_ocb_reclaims;
    uint64_t total_oom_rejects;
    uint64_t total_denied;
    uint32_t pressure_level;    /* AIMEM_LEVEL_* */
    uint32_t level_subscribers;
    uint64_t total_level_changes;
} aimem_stats_t;

/* Snapshot of every vault entry and arena (DCMD_AIMEM_LIST). */
#define AIMEM_KIND_MODEL 0U
#define AIMEM_KIND_ASSET 1U
typedef struct {
    uint32_t id;
    uint32_t kind;              /* AIMEM_KIND_* */
    uint32_t tier;
    uint32_t restricted;        /* 1 if a reader list applies */
    char     name[AIMEM_MAX_NAME_LEN];
    uint64_t size_bytes;
    uint64_t ws_reserved_bytes;
    uint64_t ws_used_bytes;
    uint32_t ready_blocks;
    uint32_t reserved0;
} aimem_model_info_t;

typedef struct {
    uint32_t id;
    uint32_t tier;
    uint32_t prio;
    uint32_t nblocks;
    uint32_t target_blocks;
    uint32_t model_id;
    int32_t  pid;
    uint32_t reserved0;
} aimem_arena_info_t;

typedef struct {
    uint32_t           nmodels;
    uint32_t           narenas;
    aimem_model_info_t model[AIMEM_MAX_MODELS];
    aimem_arena_info_t arena[AIMEM_MAX_ARENAS];
} aimem_list_t;

/* Restart-recovery query and operations (DCMD_AIMEM_RECOVERY). ops 1, 2 are Loader_Uid only, otherwise EACCES. */
#define AIMEM_RECOVERY_QUERY   0U   /* query */
#define AIMEM_RECOVERY_CLEAR   1U   /* clear unattributed old usage */
#define AIMEM_RECOVERY_ACK     2U   /* acknowledge the journal-loss warning */
typedef struct {
    uint32_t op;                  /* IN: AIMEM_RECOVERY_* */
    uint32_t holders;             /* OUT: remaining old holders */
    uint64_t legacy_bytes[2];     /* OUT: sum of readable old-entry bytes, by tier (0 background, 1 safety) */
    uint64_t unattributed[2];     /* OUT: unattributed old usage, by tier */
    uint64_t cleared;             /* OUT: number of old entries cleared */
    uint64_t killed;              /* OUT: number of old holders terminated */
    uint32_t journal_lost;        /* OUT: cumulative journal-loss count */
    uint32_t lost_unacked;        /* OUT: 1 = the journal-loss warning is not yet acknowledged */
} aimem_recovery_t;

#define DCMD_AIMEM_REGISTER_MODEL  __DIOTF(_DCMD_MISC, 0x80, aimem_register_model_t)
#define DCMD_AIMEM_MAP_WEIGHTS     __DIOTF(_DCMD_MISC, 0x81, aimem_map_weights_t)
#define DCMD_AIMEM_ARENA_ALLOC     __DIOTF(_DCMD_MISC, 0x82, aimem_arena_op_t)
#define DCMD_AIMEM_ARENA_GROW      __DIOTF(_DCMD_MISC, 0x83, aimem_arena_op_t)
#define DCMD_AIMEM_ARENA_SHRINK    __DIOT (_DCMD_MISC, 0x84, aimem_arena_shrink_t)
#define DCMD_AIMEM_ARENA_FREE      __DIOT (_DCMD_MISC, 0x85, aimem_arena_free_t)
#define DCMD_AIMEM_NOTIFY_REGISTER __DIOT (_DCMD_MISC, 0x86, struct sigevent)
#define DCMD_AIMEM_PRESSURE_QUERY  __DIOF (_DCMD_MISC, 0x87, aimem_pressure_query_t)
#define DCMD_AIMEM_REVOKE_PID      __DIOTF(_DCMD_MISC, 0x88, aimem_revoke_pid_t)
#define DCMD_AIMEM_GET_STATS       __DIOF (_DCMD_MISC, 0x89, aimem_stats_t)
#define DCMD_AIMEM_LIST            __DIOF (_DCMD_MISC, 0x8A, aimem_list_t)
#define DCMD_AIMEM_LEVEL_SUBSCRIBE __DIOT (_DCMD_MISC, 0x8B, struct sigevent)
#define DCMD_AIMEM_RECOVERY        __DIOTF(_DCMD_MISC, 0x8C, aimem_recovery_t)

_Static_assert(sizeof(aimem_register_model_t) == 352, "ABI: aimem_register_model_t");
_Static_assert(sizeof(aimem_map_weights_t) == 104, "ABI: aimem_map_weights_t");
_Static_assert(sizeof(aimem_arena_op_t) == 176, "ABI: aimem_arena_op_t");
_Static_assert(sizeof(aimem_pressure_query_t) == 136, "ABI: aimem_pressure_query_t");
_Static_assert(sizeof(aimem_model_info_t) == 112, "ABI: aimem_model_info_t");
_Static_assert(sizeof(aimem_arena_info_t) == 32, "ABI: aimem_arena_info_t");
_Static_assert(sizeof(aimem_recovery_t) == 64, "ABI: aimem_recovery_t");
_Static_assert(sizeof(aimem_list_t) == 8 + 112 * AIMEM_MAX_MODELS + 32 * AIMEM_MAX_ARENAS, "ABI: aimem_list_t");

#ifdef __cplusplus
}
#endif

#endif /* AIMEM_PROTO_H */
