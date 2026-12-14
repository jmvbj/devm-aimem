/*
 * recovery.h - pure decision logic for restart recovery (no QNX API; compiles on the host for property tests).
 *
 * Decisions only, no I/O: the kernel facts are gathered by the driver's procfacts and passed in.
 */
#ifndef AIMEM_RECOVERY_H
#define AIMEM_RECOVERY_H

#include <stdint.h>
#include "journal.h"

/* whether the process exists */
typedef enum { RF_ABSENT = 0, RF_PRESENT = 1 } rf_exist_t;

/* mapping-check outcome: RM_ERROR means the mapping table could not be read */
typedef enum { RM_FREE = 0, RM_HOLDS = 1, RM_ERROR = 2 } rf_map_t;

/* kernel facts gathered by procfacts */
typedef struct {
    rf_exist_t exist;
    uint64_t   start_time;
    rf_map_t   maps;              /* the outcome after excluding Own_Object */
} rf_facts_t;

/* recovery decision */
typedef enum { RD_WAIT = 0, RD_KEEP = 1, RD_CLEAR = 2, RD_KILL = 3 } rd_t;

/*
 * Identity check: returns 1 if the process exists and its start time matches the entry, else 0.
 * Returns 0 if e or facts is NULL.
 */
int recovery_identity_ok(const jnl_entry_t *e, const rf_facts_t *facts);

/*
 * Decision (pure function, in the order of the design.md decision table, returning on the first match).
 * now_ms / grace_end_ms are supplied by the caller.
 * Returns RD_KEEP for NULL arguments (most conservative: neither clear nor terminate).
 * When it returns RD_KILL, recovery_identity_ok is guaranteed true; it never returns RD_KILL for the safety tier (non-background).
 */
rd_t recovery_decide(const jnl_entry_t *e, const rf_facts_t *facts,
                     uint64_t now_ms, uint64_t grace_end_ms);

/*
 * Decide whether a process still holds an old object (pure function).
 * Returns RM_ERROR if read_failed is non-zero;
 * otherwise returns RM_HOLDS if some mapped[i] is in obj[] and not in own[], else RM_FREE.
 * A NULL pointer is treated as a count of 0.
 */
rf_map_t recovery_holds(const jnl_obj_t *obj, uint32_t nobj,
                        const jnl_obj_t *mapped, uint32_t nmapped,
                        const jnl_obj_t *own, uint32_t nown, int read_failed);

/* accounting snapshot for admission (tier index: 0 = background, 1 = safety) */
typedef struct {
    uint64_t pool_bytes;        /* total pool capacity */
    uint64_t safety_reserved;   /* safety-tier reservation */
    uint64_t used_safety;       /* current-generation safety usage */
    uint64_t used_bg;           /* current-generation background usage */
    uint64_t legacy[2];         /* readable old-entry usage, by tier */
    uint64_t unattr[2];         /* unattributed old usage, by tier */
} rc_acct_t;

/* admission outcome */
typedef enum { RA_OK = 0, RA_NOMEM = 1, RA_AGAIN = 2 } ra_t;

/*
 * Free bytes (pure function):
 * used = used_safety + used_bg + legacy[0] + legacy[1] + unattr[0] + unattr[1] (saturating),
 * returns 0 when used >= pool capacity. Returns 0 if a is NULL.
 */
uint64_t recovery_free_bytes(const rc_acct_t *a);

/*
 * Admission for a non-reserved model (pure function):
 * - background (tier == 0): returns RA_NOMEM if used_bg + legacy[0] + unattr[0] + bytes exceeds pool - safety_reserved;
 *   otherwise RA_OK if free space is enough, RA_NOMEM if not.
 * - other tier (safety): RA_OK if free space is enough;
 *   RA_NOMEM if used_safety + legacy[1] + unattr[1] + bytes exceeds pool capacity; otherwise RA_AGAIN (wait for the background tier to yield).
 * With no old usage this matches the original behavior. Returns RA_NOMEM if a is NULL.
 */
ra_t recovery_admit(const rc_acct_t *a, uint32_t tier, uint64_t bytes);

/* ---- PCI BAR journal-corruption guard (pure functions) ---- */
/* a block's fate: RC_BLK_FREE zero and return to the pool; RC_BLK_OLD claimed by a readable old entry's blockmap, kept quarantined;
 * RC_BLK_UNK a block that cannot be confirmed free while the journal is untrusted, kept quarantined and not zeroed, zeroed back into the pool only when the guard is lifted. */
typedef enum { RC_BLK_FREE = 0, RC_BLK_OLD = 1, RC_BLK_UNK = 2 } rc_blk_t;
/*
 * Whether the guard is active: returns 1 if unattr[0] + unattr[1] > 0 (saturating, true if either is non-zero) or lost_unacked is non-zero.
 * A NULL unattr is treated as 0.
 */
int rc_bar_guard_active(const uint64_t unattr[2], int lost_unacked);
/*
 * Fate of block idx at start-up: held is the blockmap claimed by readable old entries (only the low 64 blocks are valid).
 * A claimed block is always RC_BLK_OLD (idx >= 64 cannot be claimed); other blocks are RC_BLK_FREE when guard is 0, else RC_BLK_UNK.
 */
rc_blk_t rc_bar_block_class(uint32_t idx, uint64_t held, int guard);
/*
 * Audit rate limit: last_ns of 0 means none written yet; otherwise returns 0 if less than interval_ns since the last one.
 * Returns 0 if now_ns is less than last_ns (clock went backwards).
 */
int rc_bar_audit_allow(uint64_t last_ns, uint64_t now_ns, uint64_t interval_ns);

#endif /* AIMEM_RECOVERY_H */
