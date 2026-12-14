/*
 * libaimem - client library for /dev/aimem (QNX 8.0)
 *
 * Hides the QNX shared-memory handle details (single-use handles, MAP_HANDLE,
 * per-block mapping into one contiguous range, pressure pulses).
 *
 * Thread safety: one aimem_t per thread, or serialise calls on it.
 */
#ifndef AIMEM_H
#define AIMEM_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct aimem aimem_t;
typedef struct aimem_arena aimem_arena_t;

/* Open a session. Registers a pressure notification for this session. NULL + errno on failure. */
aimem_t *aimem_open(void);
void aimem_close(aimem_t *s);

/* Register a model file into the sealed vault (loader uid only).
 * tier: 0 background, 1 safety. workspace_bytes: reserved working memory (safety only). */
int aimem_register_model(aimem_t *s, const char *name, const char *path, uint32_t tier,
                         size_t workspace_bytes, uint32_t *model_id, uint64_t *checksum);

/* Map a model's weights read-only, zero-copy. Returns NULL + errno on failure. */
const void *aimem_map_weights(aimem_t *s, const char *name, size_t *len, uint64_t *checksum);
void aimem_unmap_weights(const void *p, size_t len);

/* Create a working-memory arena. The whole max_bytes range is reserved in the address
 * space at once, so the arena base never moves when it grows.
 * model_id: 0, or a safety model whose reserved workspace is charged. */
aimem_arena_t *aimem_arena_create(aimem_t *s, uint32_t model_id, size_t initial_bytes, size_t max_bytes);
int    aimem_arena_grow(aimem_arena_t *a, size_t add_bytes);   /* 0 or errno (ENOMEM, EFBIG, ...) */
int    aimem_arena_shrink(aimem_arena_t *a, size_t keep_bytes);
void   aimem_arena_destroy(aimem_arena_t *a);
void  *aimem_arena_base(const aimem_arena_t *a);
size_t aimem_arena_size(const aimem_arena_t *a);               /* currently usable bytes */
uint32_t aimem_arena_tier(const aimem_arena_t *a);
uint32_t aimem_arena_last_wait_ms(const aimem_arena_t *a);     /* time the last grow was held */
uint32_t aimem_arena_last_reclaimed(const aimem_arena_t *a);   /* blocks taken from others for it */

/* Called when the driver wants memory back. keep_bytes is what the arena may still hold;
 * the application must stop using everything beyond it (e.g. truncate the KV cache)
 * before returning. The library then releases the tail. */
typedef void (*aimem_pressure_cb)(aimem_arena_t *a, size_t keep_bytes, uint32_t deadline_ms, void *user);

/* Wait up to timeout_ms (0 = poll) for a pressure notification and handle it.
 * Returns number of arenas shrunk, 0 if nothing happened, -1 + errno on error. */
int aimem_poll_pressure(aimem_t *s, int timeout_ms, aimem_pressure_cb cb, void *user);

/* Check that the session's driver connection is alive. 0, or errno (e.g. EBADF after a driver restart). */
int aimem_ping(aimem_t *s);

/* Re-establish the session after the driver was restarted (aimem_ping() returned EBADF).
 * Existing mappings stay valid (the kernel keeps the memory while it is mapped), but arenas
 * created before the restart become "orphaned": still usable, no longer governed or growable.
 * Free them with aimem_arena_destroy() once the application has moved its data.
 * Weights must be mapped again with aimem_map_weights(). 0 or errno. */
int aimem_reconnect(aimem_t *s);
int aimem_arena_is_orphaned(const aimem_arena_t *a);
/* Pressure levels (AIMEM_LEVEL_NORMAL / ELEVATED / CRITICAL from aimem_proto.h: 0 / 1 / 2).
 * Any authorised process may subscribe, also one that never allocates (e.g. a UI that drops effects).
 * The callback runs inside aimem_poll_pressure(). */
typedef void (*aimem_level_cb)(uint32_t level, uint64_t free_bytes, void *user);
int aimem_subscribe_level(aimem_t *s, aimem_level_cb cb, void *user);   /* 0 or errno */
int aimem_level(aimem_t *s, uint32_t *level, uint64_t *free_bytes);     /* 0 or errno */

/* Driver status text (same as `cat /dev/aimem`). */
int aimem_status(char *buf, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* AIMEM_H */
