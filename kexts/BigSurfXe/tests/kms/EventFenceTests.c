// SPDX-License-Identifier: MIT
/*
 * #107 S2 B3 host test: Linux's drm_send_event_helper (drm_file.c:771-800), drm_crtc_send_vblank_event
 * (drm_vblank.c:1133) and drm_crtc_create_fence (drm_crtc.c:184), cut in by tools/tests/test_xe_kms.py, on the
 * bridge's flip event: no file, an out fence, a completion as drm_atomic_helper_setup_commit attaches one.
 */
#include "kms_double.h"

// ACTUAL_EVENT_FENCE

static int failures;
#define CHECK(c) do { if (!(c)) { failures++; fprintf(stderr, "FAIL %s:%d: %s\n", __func__, __LINE__, #c); } } while (0)

static int calls, order, released_at, called_at;
static ktime_t seen;
static struct completion flip_done;

static void on_fence(struct dma_fence *fence, struct dma_fence_cb *cb)
{
	(void)cb;
	calls++;
	called_at = ++order;
	seen = fence->timestamp;
	CHECK(flip_done.done);			/* the commit's flip_done completes before the fence signals */
	CHECK(dbl.dev.event_lock.held);
}
static void on_release(struct completion *c)
{
	CHECK(c == &flip_done);
	released_at = ++order;
}

static struct drm_pending_vblank_event *flip_event(struct drm_crtc *crtc, struct dma_fence_cb *cb)
{
	struct drm_pending_vblank_event *e = calloc(1, sizeof(*e));

	e->event.base.type = DRM_EVENT_FLIP_COMPLETE;
	e->event.base.length = sizeof(e->event);
	e->event.vbl.crtc_id = crtc->base.id;
	e->base.fence = drm_crtc_create_fence(crtc);
	CHECK(e->base.fence && e->base.fence->seqno == crtc->fence_seqno && e->base.fence->context == crtc->fence_context);
	CHECK(dma_fence_add_callback(e->base.fence, cb, on_fence) == 0);
	return e;
}

static void test_fileless_event_signals_once_and_is_freed(ktime_t stamp, bool explicit_time)
{
	struct drm_crtc *crtc;
	struct drm_pending_vblank_event *e;
	struct dma_fence_cb cb;

	dbl_setup();
	crtc = &dbl.dev.crtcs[1];
	crtc->vbl_count = 41;
	crtc->vbl_time = stamp;
	dbl.now_ns = 127654321;
	calls = order = 0;
	e = flip_event(crtc, &cb);
	CHECK(!strcmp(e->base.fence->ops->get_driver_name(e->base.fence), "xe"));
	CHECK(!strcmp(e->base.fence->ops->get_timeline_name(e->base.fence), "CRTC:51"));
	init_completion(&flip_done);
	e->base.completion = &flip_done;
	e->base.completion_release = on_release;
	spin_lock(&dbl.dev.event_lock);
	if (explicit_time)
		drm_crtc_send_vblank_event(crtc, e);
	else
		drm_send_event_locked(&dbl.dev, &e->base);
	spin_unlock(&dbl.dev.event_lock);
	CHECK(calls == 1 && (explicit_time ? seen == stamp : seen == dbl.now_ns));
	CHECK(released_at == 1 && called_at == 2);
	CHECK(dbl.fences_freed == 1);		/* the event held the only reference */
}

static void test_cancelled_event_never_signals(void)
{
	struct drm_crtc *crtc;
	struct drm_pending_vblank_event *e;
	struct dma_fence_cb cb;

	dbl_setup();
	calls = 0;
	crtc = &dbl.dev.crtcs[0];
	e = flip_event(crtc, &cb);
	CHECK(dma_fence_remove_callback(e->base.fence, &cb));
	drm_event_cancel_free(&dbl.dev, &e->base);
	CHECK(calls == 0 && dbl.fences_freed == 1);
}

int main(void)
{
	test_fileless_event_signals_once_and_is_freed(123456789, true);
	test_fileless_event_signals_once_and_is_freed(0, true);
	test_fileless_event_signals_once_and_is_freed(0, false);
	test_cancelled_event_never_signals();
	if (failures)
		return 1;
	printf("event fence PASS\n");
	return 0;
}
