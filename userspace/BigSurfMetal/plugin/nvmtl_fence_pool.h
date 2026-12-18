#ifndef NVMTL_FENCE_POOL_H
#define NVMTL_FENCE_POOL_H
#include <pthread.h>
#include <stdint.h>

// Submit fences kept for reuse (#123 fix 4, bigsurf-metal-opt bit 0x04). A fence enters the pool only after its wait
// returned VK_SUCCESS and it was reset, so nothing waits on it any more; a submit takes one before making a new one.
// Handles are opaque here.
#define NVMTL_FPOOL_CAP 32u
typedef struct { void *h[NVMTL_FPOOL_CAP]; uint32_t n; } nvmtl_fpool;

// The caller holds the lock for these two.
static inline void *nvmtl_fpool_take(nvmtl_fpool *p) { return p->n ? p->h[--p->n] : (void *)0; }
// 1 when kept; 0 when the pool is full (or h is NULL): the caller destroys it.
static inline int nvmtl_fpool_put(nvmtl_fpool *p, void *h)
{
    if (!h || p->n >= NVMTL_FPOOL_CAP) return 0;
    p->h[p->n++] = h;
    return 1;
}
// A pooled fence for the next submit, or NULL (the submit makes one).
static inline void *nvmtl_fpool_take_locked(nvmtl_fpool *p, pthread_mutex_t *lk)
{
    pthread_mutex_lock(lk); void *h = nvmtl_fpool_take(p); pthread_mutex_unlock(lk);
    return h;
}
// The waiting thread, after its wait on h returned success: h is reset (reset returns 0 on success) before it becomes
// visible in the pool, so a submit can never take a fence that still carries the previous submit's signal. 1 when
// kept; 0 when the reset failed or the pool is full: the caller destroys h.
static inline int nvmtl_fpool_recycle(nvmtl_fpool *p, pthread_mutex_t *lk, void *h, int (*reset)(void *ctx, void *h), void *ctx)
{
    if (!h || reset(ctx, h)) return 0;
    pthread_mutex_lock(lk); const int kept = nvmtl_fpool_put(p, h); pthread_mutex_unlock(lk);
    return kept;
}
#endif
