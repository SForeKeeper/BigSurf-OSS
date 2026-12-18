/* SPDX-License-Identifier: MIT */
/*
 * D4a item 3 (#100): the per-IOSurface write-fence table (glue/include/bsxe_surface_fence.h).
 *
 * One fence per surface, replaced as dma_resv_add_fence replaces a fence of the same context: a later fence of the
 * same context, or any fence of another context. A display surface has one GPU writer, so one slot per surface is
 * enough. 64 slots; a registration takes the surface's slot, else an empty one, else the signaled one registered
 * longest ago (a signaled entry still answers the display's lookup until a newer surface needs its slot), else
 * ENOSPC. A pending fence is never evicted.
 *
 * #109 O6 (PLAN-gpu-power.md 10.3): every armed wait is counted by the waitboost (bsxe_boost.h): begin before
 * dma_fence_add_callback, since the callback can run as soon as it is added; done exactly once, from the callback, or
 * from bsxe_surface_wait_end when the callback was still queued, or at once when the fence was already signalled.
 */
#include <linux/types.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/dma-fence.h>
#include <drm/drm_syncobj.h>

#include "bsxe_surface_fence.h"
#include "bsxe_boost.h"

#define BSXE_SURFACE_FENCE_SLOTS 64

struct bsxe_surface_slot {
	u32 surface;
	u64 identity;			/* #676: the identity the consumer attached it with; 0: not attached yet */
	struct dma_fence *fence;	/* NULL: empty */
	u64 registered;			/* bsxe_surface_registrations when fence was recorded */
};

struct bsxe_surface_wait {
	struct dma_fence_cb cb;
	struct dma_fence *fence;
	void (*fn)(void *ctx);
	void *ctx;
	u64 boost;			/* bsxe_boost_wait_begin; 0: not counted */
};

static DEFINE_MUTEX(bsxe_surface_lock);
static struct bsxe_surface_slot bsxe_surface_slots[BSXE_SURFACE_FENCE_SLOTS];
static u64 bsxe_surface_registrations;

static struct bsxe_surface_slot *bsxe_surface_find(u32 surface)
{
	int i;

	for (i = 0; i < BSXE_SURFACE_FENCE_SLOTS; i++)
		if (bsxe_surface_slots[i].fence != NULL && bsxe_surface_slots[i].surface == surface)
			return &bsxe_surface_slots[i];
	return NULL;
}

int bsxe_surface_fence_set(struct drm_file *file, const struct bsxe_surface_write_fence *arg)
{
	struct bsxe_surface_slot *slot;
	struct dma_fence *f, *old;
	int i, err;

	if (arg->flags != 0 || arg->pad != 0)
		return EINVAL;
	err = drm_syncobj_find_fence(file, arg->syncobj, 0, 0, &f);
	if (err != 0)
		return -err;

	mutex_lock(&bsxe_surface_lock);
	slot = bsxe_surface_find(arg->surface_id);
	for (i = 0; slot == NULL && i < BSXE_SURFACE_FENCE_SLOTS; i++)
		if (bsxe_surface_slots[i].fence == NULL)
			slot = &bsxe_surface_slots[i];
	if (slot == NULL)
		for (i = 0; i < BSXE_SURFACE_FENCE_SLOTS; i++)
			if ((slot == NULL || bsxe_surface_slots[i].registered < slot->registered) &&
			    dma_fence_is_signaled(bsxe_surface_slots[i].fence))
				slot = &bsxe_surface_slots[i];
	if (slot == NULL) {
		mutex_unlock(&bsxe_surface_lock);
		dma_fence_put(f);
		return ENOSPC;
	}
	old = slot->fence;
	if (old != NULL && slot->surface == arg->surface_id && old->context == f->context &&
	    !dma_fence_is_later(f, old)) {
		old = f;	/* an earlier fence of the same context: keep the recorded one */
	} else {
		if (slot->surface != arg->surface_id) slot->identity = 0;	/* a new surface: no identity yet */
		slot->surface = arg->surface_id;
		slot->fence = f;
		slot->registered = ++bsxe_surface_registrations;
	}
	mutex_unlock(&bsxe_surface_lock);
	dma_fence_put(old);
	return 0;
}

static void bsxe_surface_wait_signaled(struct dma_fence *fence, struct dma_fence_cb *cb)
{
	struct bsxe_surface_wait *w = container_of(cb, struct bsxe_surface_wait, cb);

	(void)fence;
	bsxe_boost_wait_done(w->boost, 1);
	w->fn(w->ctx);
}

int bsxe_surface_wait_arm(struct BsxeSurfaceWait *arg)
{
	struct bsxe_surface_slot *slot;
	struct bsxe_surface_wait *w;
	struct dma_fence *f = NULL;

	if (arg->version != BSXE_SURFACE_WAIT_VERSION)
		return EINVAL;
	w = kzalloc(sizeof(*w), GFP_KERNEL);
	if (w == NULL)
		return ENOMEM;
	mutex_lock(&bsxe_surface_lock);
	slot = bsxe_surface_find(arg->surface);
	if (slot != NULL && arg->identity != 0) {
		if (slot->identity == 0) {
			slot->identity = arg->identity;	/* first consumer of this registration: adopt it */
		} else if (slot->identity != arg->identity) {
			/* #676: the same IOSurfaceID now names another surface (the kernel reused it after a destroy).
			 * Its recorded fence belongs to a surface that no longer exists, so the slot is dropped rather than
			 * run: a display that waited on it would treat a dead surface's work as this surface's writes. */
			dma_fence_put(slot->fence);
			slot->fence = NULL;
			slot->identity = 0;
			slot = NULL;
		}
	}
	if (slot != NULL)
		f = dma_fence_get(slot->fence);
	mutex_unlock(&bsxe_surface_lock);

	arg->wait = NULL;
	if (f == NULL) {
		kfree(w);
		arg->state = BSXE_SURFACE_WAIT_NONE;
		return 0;
	}
	if (dma_fence_is_signaled(f)) {
		/* nothing to wait for: no callback, no waitboost hook */
		dma_fence_put(f);
		kfree(w);
		arg->state = BSXE_SURFACE_WAIT_SIGNALED;
		return 0;
	}
	w->fence = f;
	w->fn = arg->fn;
	w->ctx = arg->ctx;
	w->boost = bsxe_boost_wait_begin();
	if (dma_fence_add_callback(f, &w->cb, bsxe_surface_wait_signaled) != 0) {
		/* -ENOENT: signaled since the lookup */
		bsxe_boost_wait_done(w->boost, 0);
		dma_fence_put(f);
		kfree(w);
		arg->state = BSXE_SURFACE_WAIT_SIGNALED;
		return 0;
	}
	arg->state = BSXE_SURFACE_WAIT_ARMED;
	arg->wait = w;
	return 0;
}

void bsxe_surface_wait_end(void *wait)
{
	struct bsxe_surface_wait *w = wait;

	if (dma_fence_remove_callback(w->fence, &w->cb))	/* false: the callback ran */
		bsxe_boost_wait_done(w->boost, 0);
	dma_fence_put(w->fence);
	kfree(w);
}

void bsxe_surface_fence_reset(void)
{
	int i;

	mutex_lock(&bsxe_surface_lock);
	for (i = 0; i < BSXE_SURFACE_FENCE_SLOTS; i++) {
		dma_fence_put(bsxe_surface_slots[i].fence);
		bsxe_surface_slots[i].fence = NULL;
		bsxe_surface_slots[i].identity = 0;
	}
	mutex_unlock(&bsxe_surface_lock);
}
