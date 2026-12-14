/*
 * journal.h - the state journal for devm-aimem restart recovery (portable, no QNX API)
 *
 * The journal lives in a named shared-memory object and survives the driver exiting. It holds two full copies (A, B) and one loss-count record.
 * Every entry and every header carries its own 64-bit FNV-1a checksum.
 * This file has the data structures, constants, the write interface, and the decode interface jnl_decode.
 */
#ifndef AIMEM_JOURNAL_H
#define AIMEM_JOURNAL_H

#include <stddef.h>
#include <stdint.h>

#define JNL_MAGIC        0x4A4D4941u   /* "AIMJ" */
#define JNL_LOST_MAGIC   0x544C4D41u   /* magic for the loss-count record */
#define JNL_VERSION      2u            /* 2: entry gains blockmap (PCI BAR block bitmap), entry 576 -> 584 bytes */
#define JNL_ENTRY_VALID  0x56414C44u   /* "VALD" */
#define JNL_ARENA_SLOTS  128           /* 2 x AIMEM_MAX_ARENAS: holds one generation of old entries + the current one */
#define JNL_WEIGHT_SLOTS 64
#define JNL_SLOTS        (JNL_ARENA_SLOTS + JNL_WEIGHT_SLOTS)
#define JNL_MAX_OBJ      32            /* = AIMEM_MAX_BLOCKS; a weight entry uses only 1 */

#define JNL_KIND_ARENA   0u
#define JNL_KIND_WEIGHTS 1u
#define JNL_TIERS        2u            /* number of tiers: 0 background, 1 safety (matching AIMEM_TIER_*) */

typedef struct { uint64_t dev, ino; } jnl_obj_t;

typedef struct {
    uint32_t  valid;        /* written last; JNL_ENTRY_VALID means valid, 0 means empty slot or mid-write */
    uint32_t  kind;         /* 0 arena, 1 weights */
    uint64_t  seq;          /* monotonically increasing; if both copies are valid, the larger wins (set by jnl_put) */
    uint64_t  generation;   /* start time of the driver instance that wrote this entry */
    int32_t   pid;
    uint32_t  tier;         /* AIMEM_TIER_* */
    uint64_t  start_time;   /* DCMD_PROC_INFO.start_time */
    uint64_t  bytes;        /* bytes charged to the pool (0 for a weight entry) */
    uint32_t  nobj;
    uint32_t  reserved;
    jnl_obj_t obj[JNL_MAX_OBJ];
    uint64_t  blockmap;     /* PCI BAR backend: bitmap of BAR block indices this entry occupies (bit i = block i, up to 64 = AIMEM_MAX_ARENAS); 0 on other backends */
    uint64_t  crc;          /* covers all fields after valid and before crc */
} jnl_entry_t;

typedef struct {
    uint32_t magic, version, size, reserved;
    uint64_t seq;
    uint64_t total_bytes[2];        /* by tier: sum of all valid entries' bytes */
    uint64_t unattributed[2];       /* persisted unattributed old usage */
    uint64_t crc;                   /* covers all fields before crc */
} jnl_header_t;

typedef struct { jnl_header_t hdr; jnl_entry_t e[JNL_SLOTS]; } jnl_copy_t;
typedef struct { uint32_t magic; uint32_t count; uint64_t crc; } jnl_lost_t;
typedef struct { jnl_copy_t copy[2]; jnl_lost_t lost; } jnl_file_t;

/* no padding, fixed layout, so the checksum and cross-process reads stay consistent */
_Static_assert(sizeof(jnl_obj_t) == 16, "jnl_obj_t size");
_Static_assert(sizeof(jnl_entry_t) == 584, "jnl_entry_t size");
_Static_assert(sizeof(jnl_header_t) == 64, "jnl_header_t size");
_Static_assert(sizeof(jnl_lost_t) == 16, "jnl_lost_t size");

/* 64-bit FNV-1a (same algorithm as the driver's existing fnv1a()) */
uint64_t jnl_fnv1a(const void *p, size_t n);

/* checksum scope: an entry covers kind..reserved/obj (after valid, before crc); a header covers everything before crc; the loss record covers magic and count */
uint64_t jnl_entry_crc(const jnl_entry_t *e);
uint64_t jnl_header_crc(const jnl_header_t *h);
uint64_t jnl_lost_crc(const jnl_lost_t *l);

/*
 * Write one entry (does nothing if slot is out of range or content is NULL).
 * Each copy in turn: valid=0 -> contents+crc -> valid=VALID; A then B;
 * then both headers recompute total_bytes and crc in turn.
 * seq is assigned here (max of the two headers' valid seq + 1), ignoring content->seq, valid, crc.
 * nobj is clamped to JNL_MAX_OBJ; tier must be less than JNL_TIERS, otherwise nothing is written.
 */
void jnl_put(jnl_file_t *f, uint32_t slot, const jnl_entry_t *content);

/* Clear one slot: each copy valid=0 and zeroed in turn, then both headers recomputed in turn */
void jnl_clear(jnl_file_t *f, uint32_t slot);

/* Store unattributed old usage: each header is rewritten and its crc recomputed in turn */
void jnl_set_unattributed(jnl_file_t *f, const uint64_t ua[2]);

/* Initialize an empty journal (all zeroed, both headers valid) and write the loss count with its own crc */
void jnl_init(jnl_file_t *f, uint32_t lost_count);

/* decode summary (requirements 2.1, 2.5, 2.6, 2.7, 2.11, 2.13) */
typedef struct {
    int      header_ok;            /* at least one header is valid */
    uint32_t lost_count;           /* already includes this time (+1 if both headers are bad) */
    uint32_t nentries;             /* number of readable entries */
    uint32_t slot[JNL_SLOTS];      /* slots of the readable entries */
    jnl_entry_t entry[JNL_SLOTS];  /* entry contents from the chosen copy */
    uint32_t ncorrupt;             /* number of entries corrupt in both copies */
    uint64_t legacy[2];            /* readable entries' bytes, by tier */
    uint64_t unattributed[2];      /* header unattributed + max(0, header total - readable sum) (only when corrupt entries exist) */
} jnl_summary_t;

/*
 * Pure function: reads f only, writes the result into out.
 * Per entry, pick the copy with a valid checksum; if both are valid take the larger seq (ties take A); if both are bad count it into ncorrupt.
 * Both headers bad: no entries, legacy/unattributed 0, lost_count + 1.
 * pool_capacity: the four legacy and unattributed terms are clamped in order to stay within this capacity.
 */
void jnl_decode(const jnl_file_t *f, uint64_t pool_capacity, jnl_summary_t *out);

#endif /* AIMEM_JOURNAL_H */
