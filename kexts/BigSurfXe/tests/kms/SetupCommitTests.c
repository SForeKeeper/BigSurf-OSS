// SPDX-License-Identifier: MIT
/*
 * #107 S2 B3 host test: Linux's stall_checks, drm_atomic_helper_setup_commit (drm_atomic_helper.c:2136-2384),
 * drm_atomic_helper_wait_for_dependencies (:2386) and drm_crtc_commit_wait (drm_atomic.c:68), cut in by
 * tools/tests/test_xe_kms.py. What the bridge relies on (PLAN-s2-bridge.md 2.3): a nonblocking commit behind an
 * unlatched one gets -EBUSY, so the bridge waits for the latch itself; a blocking commit (modeset, park) waits for
 * the armed flip's flip_done, which the flip's event completes when it is sent at the latch.
 */
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint64_t u64;
typedef uint32_t u32;
#define EXPORT_SYMBOL(x)
#define HZ 1000
#define GFP_KERNEL 0
#define kzalloc(n, g) calloc(1, (n))
#define kfree(p) free(p)
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define for_each_if(c) if (!(c)) {} else
#define drm_dbg_atomic(dev, ...) do { } while (0)
#define drm_err(dev, ...) (errors++)
static int errors;

struct list_head { struct list_head *next, *prev; };
static void INIT_LIST_HEAD(struct list_head *l) { l->next = l->prev = l; }
static void list_add(struct list_head *n, struct list_head *h)
{ n->next = h->next; n->prev = h; h->next->prev = n; h->next = n; }
#define list_entry(p, t, m) container_of(p, t, m)
#define list_for_each_entry(pos, head, member) \
	for (pos = list_entry((head)->next, __typeof__(*pos), member); &pos->member != (head); \
	     pos = list_entry(pos->member.next, __typeof__(*pos), member))
typedef struct { int held; } spinlock_t;
#define spin_lock(l) ((l)->held++)
#define spin_unlock(l) ((l)->held--)

struct completion { int done; };
static void init_completion(struct completion *c) { c->done = 0; }
static void complete_all(struct completion *c) { c->done = 1; }
static bool try_wait_for_completion(struct completion *c) { return c->done; }
static void during_wait(struct completion *c);
static int waits;
static long wait_for_completion_timeout(struct completion *c, unsigned long t)
{
	if (!c->done) {
		waits++;
		during_wait(c);
	}
	return c->done ? (long)t : 0;
}
#define wait_for_completion_interruptible_timeout wait_for_completion_timeout

struct kref { int refcount; };
static void kref_init(struct kref *k) { k->refcount = 1; }

struct drm_mode_object { u32 id; };
struct drm_device;
struct drm_crtc_commit;
struct drm_pending_event {
	struct completion *completion;
	void (*completion_release)(struct completion *completion);
};
struct drm_pending_vblank_event { struct drm_pending_event base; };
struct drm_crtc {
	struct drm_device *dev;
	struct drm_mode_object base;
	const char *name;
	spinlock_t commit_lock;
	struct list_head commit_list;
};
struct drm_crtc_commit {
	struct drm_crtc *crtc;
	struct kref ref;
	struct completion flip_done, hw_done, cleanup_done;
	struct list_head commit_entry;
	struct drm_pending_vblank_event *event;
	bool abort_completion;
};
static int commits_freed;
static struct drm_crtc_commit *drm_crtc_commit_get(struct drm_crtc_commit *c) { c->ref.refcount++; return c; }
static void drm_crtc_commit_put(struct drm_crtc_commit *c)
{
	if (--c->ref.refcount == 0) {
		commits_freed++;
		free(c->event);
		free(c);
	}
}
struct drm_crtc_state { bool active; struct drm_pending_vblank_event *event; struct drm_crtc_commit *commit; };
struct drm_plane_state { struct drm_crtc *crtc; struct drm_crtc_commit *commit; };
struct drm_connector_state { struct drm_crtc *crtc; struct drm_crtc_commit *commit; };
struct drm_plane { struct drm_device *dev; struct drm_mode_object base; const char *name; };
struct drm_connector { struct drm_device *dev; struct drm_mode_object base; const char *name; };
struct drm_atomic_state;
struct drm_mode_config_helper_funcs { int (*atomic_commit_setup)(struct drm_atomic_state *state); };
struct drm_mode_config { int num_crtc, num_total_plane; const struct drm_mode_config_helper_funcs *helper_private; };
struct drm_device { struct drm_mode_config mode_config; };
struct drm_atomic_state {
	struct drm_device *dev;
	bool legacy_cursor_update;
	struct drm_crtc_commit *fake_commit;
	int num_connector;
	struct { struct drm_crtc *ptr; struct drm_crtc_state *old_state, *new_state; struct drm_crtc_commit *commit; } crtcs[1];
	struct { struct drm_plane *ptr; struct drm_plane_state *old_state, *new_state; } planes[1];
	struct { struct drm_connector *ptr; struct drm_connector_state *old_state, *new_state; } connectors[1];
};
/* drm_atomic.h iterators, same shape */
#define for_each_oldnew_crtc_in_state(s, crtc, o, n, i) \
	for ((i) = 0; (i) < (s)->dev->mode_config.num_crtc; (i)++) \
		for_each_if ((s)->crtcs[i].ptr && ((crtc) = (s)->crtcs[i].ptr, (o) = (s)->crtcs[i].old_state, \
						   (n) = (s)->crtcs[i].new_state, 1))
#define for_each_old_crtc_in_state(s, crtc, o, i) \
	for ((i) = 0; (i) < (s)->dev->mode_config.num_crtc; (i)++) \
		for_each_if ((s)->crtcs[i].ptr && ((crtc) = (s)->crtcs[i].ptr, (o) = (s)->crtcs[i].old_state, 1))
#define for_each_oldnew_connector_in_state(s, c, o, n, i) \
	for ((i) = 0; (i) < (s)->num_connector; (i)++) \
		for_each_if ((s)->connectors[i].ptr && ((c) = (s)->connectors[i].ptr, (o) = (s)->connectors[i].old_state, \
							(n) = (s)->connectors[i].new_state, 1))
#define for_each_old_connector_in_state(s, c, o, i) \
	for ((i) = 0; (i) < (s)->num_connector; (i)++) \
		for_each_if ((s)->connectors[i].ptr && ((c) = (s)->connectors[i].ptr, (o) = (s)->connectors[i].old_state, 1))
#define for_each_oldnew_plane_in_state(s, p, o, n, i) \
	for ((i) = 0; (i) < (s)->dev->mode_config.num_total_plane; (i)++) \
		for_each_if ((s)->planes[i].ptr && ((p) = (s)->planes[i].ptr, (o) = (s)->planes[i].old_state, \
						    (n) = (s)->planes[i].new_state, 1))
#define for_each_old_plane_in_state(s, p, o, i) \
	for ((i) = 0; (i) < (s)->dev->mode_config.num_total_plane; (i)++) \
		for_each_if ((s)->planes[i].ptr && ((p) = (s)->planes[i].ptr, (o) = (s)->planes[i].old_state, 1))
static struct drm_crtc_state *drm_atomic_get_new_crtc_state(struct drm_atomic_state *s, struct drm_crtc *crtc)
{
	return s->crtcs[0].ptr == crtc ? s->crtcs[0].new_state : NULL;
}

// ACTUAL_SETUP_COMMIT

static int failures;
#define CHECK(c) do { if (!(c)) { failures++; fprintf(stderr, "FAIL %s:%d: %s\n", __func__, __LINE__, #c); } } while (0)

static struct drm_device dev = { .mode_config = { .num_crtc = 1, .num_total_plane = 1 } };
static struct drm_crtc crtc = { .dev = &dev, .base = { 50 }, .name = "pipe A" };
static struct drm_plane plane = { .dev = &dev, .base = { 31 }, .name = "plane 1A" };
static struct drm_crtc_state cur_crtc = { .active = true };
static struct drm_plane_state cur_plane = { .crtc = &crtc };
static int latches;

/* What the engine does at the next latch while the waiter sleeps: the armed commit's event is sent, which completes
 * its flip_done (drm_send_event_helper) and releases the event's commit reference. */
static void during_wait(struct completion *c)
{
	struct drm_crtc_commit *armed = cur_crtc.commit;

	if (armed && c == &armed->flip_done && armed->event) {
		latches++;
		complete_all(&armed->cleanup_done);	/* the nonblocking commit's tail ends after its latch */
		complete_all(armed->event->base.completion);
		armed->event->base.completion_release(armed->event->base.completion);
	}
}

/* One commit of the primary plane: duplicated states, setup_commit, and on success the swap
 * (drm_atomic_helper_swap_state adds the commit to the CRTC's list) and hw_done (commit_hw_done). */
static int commit(bool nonblock, bool cursor_motion)
{
	struct drm_crtc_state *ncs = calloc(1, sizeof(*ncs));
	struct drm_plane_state *nps = calloc(1, sizeof(*nps));
	struct drm_atomic_state s = { .dev = &dev, .legacy_cursor_update = cursor_motion };
	int ret;

	ncs->active = true;
	nps->crtc = &crtc;
	if (!cursor_motion)
		ncs->event = calloc(1, sizeof(*ncs->event));	/* the bridge's flip event */
	s.crtcs[0].ptr = &crtc;
	s.crtcs[0].old_state = &cur_crtc;
	s.crtcs[0].new_state = ncs;
	s.planes[0].ptr = &plane;
	s.planes[0].old_state = &cur_plane;
	s.planes[0].new_state = nps;
	ret = drm_atomic_helper_setup_commit(&s, nonblock);
	if (ret)
		return ret;
	if (!nonblock)
		drm_atomic_helper_wait_for_dependencies(&s);	/* commit_tail runs in the caller (blocking) */
	list_add(&ncs->commit->commit_entry, &crtc.commit_list);
	ncs->commit->event = ncs->event;	/* the engine owns the event until the latch */
	complete_all(&ncs->commit->hw_done);
	cur_crtc.commit = ncs->commit;
	cur_plane.commit = nps->commit;
	return 0;
}

int main(void)
{
	INIT_LIST_HEAD(&crtc.commit_list);

	CHECK(commit(true, false) == 0);			/* flip A armed */
	CHECK(!cur_crtc.commit->flip_done.done);
	CHECK(commit(true, false) == -EBUSY);		/* flip B behind the unlatched A */
	CHECK(waits == 0 && latches == 0);
	CHECK(commit(false, false) == 0);		/* modeset behind A: waits for A's latch */
	CHECK(waits == 1 && latches == 1 && errors == 0);
	during_wait(&cur_crtc.commit->flip_done);	/* the modeset's own latch */
	CHECK(commit(true, false) == 0);			/* a flip after both latched is accepted */
	CHECK(errors == 0 && waits == 1);
	int before_latches = latches;
	CHECK(commit(false, true) == 0);			/* motion behind a primary flip */
	CHECK(latches == before_latches + 1 && waits == 2 && errors == 0);
	CHECK(cur_crtc.commit->flip_done.done && !cur_crtc.commit->event);
	if (failures)
		return 1;
	printf("setup commit PASS\n");
	return 0;
}
