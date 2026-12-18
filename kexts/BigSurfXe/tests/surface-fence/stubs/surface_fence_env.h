/*
 * Host doubles for glue/xnu/uapi/bsxe_surface_fence.c: dma_fence with drm-kmod's callback semantics
 * (vendor/drm-kmod/drivers/dma-buf/dma-fence.c: add_callback returns -ENOENT once signaled, callbacks run once at
 * signal, remove_callback unlinks a queued one), a reference count per fence, the syncobj lookup, mutex and kmalloc.
 */
#ifndef SURFACE_FENCE_ENV_H
#define SURFACE_FENCE_ENV_H

#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

typedef uint32_t u32;
typedef uint64_t u64;
typedef uint32_t __u32;

#define _IOW(g, n, t) (0x80000000u | ((uint32_t)(sizeof(t) & 0x1fff) << 16) | ((g) << 8) | (n))
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))

struct mutex { int held; };
#define DEFINE_MUTEX(m) struct mutex m = { 0 }
static inline void mutex_lock(struct mutex *m) { assert(!m->held); m->held = 1; }
static inline void mutex_unlock(struct mutex *m) { assert(m->held); m->held = 0; }

#define GFP_KERNEL 0
static int kmalloc_live, kmalloc_fail;
static inline void *kzalloc(size_t n, int gfp)
{
    (void)gfp;
    if (kmalloc_fail) return NULL;
    ++kmalloc_live;
    return calloc(1, n);
}
static inline void kfree(void *p) { if (p) { --kmalloc_live; free(p); } }

struct dma_fence;
struct dma_fence_cb;
typedef void (*dma_fence_func_t)(struct dma_fence *, struct dma_fence_cb *);
struct dma_fence_cb { struct dma_fence_cb *next; dma_fence_func_t func; };
struct dma_fence {
    u64 context, seqno;
    int refs, error;
    bool signaled;
    struct dma_fence_cb *cbs;
};

static struct dma_fence *signal_on_add;   /* signal this fence inside add_callback, before it looks */
static struct dma_fence *signal_after_add; /* signal this fence inside add_callback, once the callback is queued */

static inline struct dma_fence *dma_fence_get(struct dma_fence *f) { if (f) ++f->refs; return f; }
static inline void dma_fence_put(struct dma_fence *f) { if (f) { assert(f->refs > 0); --f->refs; } }
static inline bool dma_fence_is_signaled(struct dma_fence *f) { return f->signaled; }
static inline bool dma_fence_is_later(struct dma_fence *f1, struct dma_fence *f2)
{
    assert(f1->context == f2->context);
    return f1->seqno > f2->seqno;
}
static inline void fence_signal(struct dma_fence *f, int error)
{
    if (f->signaled) return;
    f->error = error;
    f->signaled = true;
    while (f->cbs) {
        struct dma_fence_cb *cb = f->cbs;
        f->cbs = cb->next;
        cb->func(f, cb);
    }
}
static inline int dma_fence_add_callback(struct dma_fence *f, struct dma_fence_cb *cb, dma_fence_func_t func)
{
    assert(f->refs > 0);
    if (signal_on_add == f) fence_signal(f, 0);
    if (f->signaled) return -ENOENT;
    cb->func = func;
    cb->next = f->cbs;
    f->cbs = cb;
    if (signal_after_add == f) fence_signal(f, 0);   /* the callback can run as soon as it is added */
    return 0;
}
static inline bool dma_fence_remove_callback(struct dma_fence *f, struct dma_fence_cb *cb)
{
    for (struct dma_fence_cb **p = &f->cbs; *p; p = &(*p)->next)
        if (*p == cb) { *p = cb->next; return true; }
    return false;
}

/* syncobj lookup: handle -> fence of this file; drm_syncobj_find_fence's errors */
struct drm_file { struct dma_fence *syncobj[8]; bool exists[8]; };
static inline int drm_syncobj_find_fence(struct drm_file *file, u32 handle, u64 point, u64 flags,
                                         struct dma_fence **fence)
{
    assert(point == 0 && flags == 0);
    if (handle >= 8 || !file->exists[handle]) return -ENOENT;
    if (!file->syncobj[handle]) return -EINVAL;
    *fence = dma_fence_get(file->syncobj[handle]);
    return 0;
}

#endif
