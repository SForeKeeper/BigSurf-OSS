// SPDX-License-Identifier: MIT
/*
 * #107 S2 B3/B4 host test: the KMS bridge (glue/xe/bsxe_kms_bridge.c, included below by the test without its
 * #include lines) against the DRM double (stubs/kms_double.h) with two CRTCs (three with Linux's joiner rule for
 * #127 X4) and three connectors. Event and fence
 * delivery is Linux's own code, cut in by tools/tests/test_xe_kms.py. Run through that script.
 */
#include "kms_double.h"
#include "bsxe_kms.h"
#include "bsxe_kms_internal.h"

// ACTUAL_EVENT_FENCE

// ACTUAL_NEEDS_MODESET

/* drm_atomic_check_only's refusal of a state that needs a modeset without allow_modeset (drm_atomic.c), cut in. */
static int linux_modeset_rule(struct drm_atomic_state *state)
{
	struct drm_device *dev = state->dev;
	struct drm_crtc *crtc;
	struct drm_crtc_state *new_crtc_state;
	int i;

	(void)dev;
	// ACTUAL_MODESET_RULE
	return 0;
}

// ACTUAL_VREFRESH

/* #362: Linux's drm_mode_compare and drm_mode_sort (drm_modes.c) on the shim's list_sort (override linux_compat.c
 * with fork edit E-LKPI-LIST-SORT) and NullMoth's qsort_r (nmx_misc.c), cut in; the double's fill_modes sorts with
 * them when dbl.mode_sort is set. */
#define M_KMALLOC 0
#define M_WAITOK 0
#ifndef list_for_each
#define list_for_each(pos, head) for (pos = (head)->next; pos != (head); pos = pos->next)
#endif
static void *lkpi_malloc(size_t n, int type, int flags) { (void)type; (void)flags; return malloc(n); }
static void lkpi_free(void *p, int type) { (void)type; free(p); }
// ACTUAL_MODE_SORT

#define I915_MAX_TRANSCODERS 4
#define DEFINE_SPINLOCK(name) spinlock_t name
// ACTUAL_VRR_PHASE
// ACTUAL_BRIDGE

// ACTUAL_FORMATS

/* bsxe_kms_fb.c's interface, doubled: a framebuffer is a counted record of its geometry and DRM format; the format
 * table and the geometry rule are bsxe_kms_fb.c's own (cut in just above). */
struct drm_framebuffer *bsxe_kms_fb_create(void *memory, uint32_t width, uint32_t height, uint64_t pitch,
					   uint32_t format, int *err)
{
	struct drm_framebuffer *fb;

	*err = 0;
	if (!memory || bsxe_kms_fb_geometry(format, width, height, pitch)) {
		*err = -EINVAL;
		return NULL;
	}
	fb = calloc(1, sizeof(*fb));
	fb->width = width;
	fb->height = height;
	fb->pitches[0] = (u32)pitch;
	fb->dbl_format.format = bsxe_kms_format_drm(format);
	fb->format = &fb->dbl_format;
	fb->refs = 1;
	fb->id = ++dbl.fbs_created;
	fb->base.id = (u32)fb->id;
	return fb;
}

/* Cursor import is independently production-tested by CursorFbTests.c. This double supplies its
 * framebuffer/refcount boundary to the complete production bridge, including real atomic retries. */
struct drm_framebuffer *bsxe_kms_cursor_fb_create(void *memory, uint32_t size, int *err)
{
	struct drm_framebuffer *fb;

	if (dbl.cursor_import_error) {
		*err = dbl.cursor_import_error;
		return NULL;
	}
	if (size != 64 && size != 128 && size != 256) {
		*err = -EINVAL;
		return NULL;
	}
	fb = bsxe_kms_fb_create(memory, size, size, size * 4, BSXE_KMS_FORMAT_BGRA, err);
	if (fb) {
		fb->dbl_format.format = DRM_FORMAT_ARGB8888;
		fb->dbl_flushed = !dbl.cursor_import_unflushed;	/* production: bsxe_kms_bo_flush, CursorFbTests.c */
	}
	return fb;
}
int bsxe_kms_fb_flushed(const struct drm_framebuffer *fb) { return fb && fb->dbl_flushed; }

static int failures;
#define CHECK(c) do { if (!(c)) { failures++; fprintf(stderr, "FAIL %s:%d: %s\n", __func__, __LINE__, #c); } } while (0)

/* ------------------------------------------------------------------------------------------- framebuffer side */
struct fbside {
	int connects, vblanks, dones, done_in_event_lock, deads;
	int32_t last_dead;
	uint32_t last_epoch;
	uint64_t last_tick, last_count, done_tick;
	int stop_vblank_after;		/* vblankEnable(0) from inside the vblank event after this many */
	const struct BsxeKmsHeadOps *ops;
	void *head;
	int memory;			/* stands for an IOMemoryDescriptor */
};
static void fb_connect(void *ctx, uint32_t epoch)
{
	struct fbside *f = ctx;

	f->connects++;
	f->last_epoch = epoch;
}
static void fb_vblank(void *ctx, uint64_t tick, uint64_t count)
{
	struct fbside *f = ctx;

	f->vblanks++;
	f->last_tick = tick;
	f->last_count = count;
	if (f->stop_vblank_after && f->vblanks == f->stop_vblank_after)
		f->ops->vblankEnable(f->head, 0);
}
static void fb_dead(void *ctx, int32_t reason)
{
	struct fbside *f = ctx;

	f->deads++;
	f->last_dead = reason;
}
static void fb_done(void *ctx, uint64_t tick)
{
	struct fbside *f = ctx;

	f->dones++;
	f->done_tick = tick;
	f->done_in_event_lock += dbl.dev.event_lock.held;
}

static const struct drm_display_mode m2880_120 = { .clock = 711002, .hdisplay = 2880, .hsync_start = 2928,
	.hsync_end = 2960, .htotal = 3000, .vdisplay = 1920, .vsync_start = 1923, .vsync_end = 1933, .vtotal = 1975,
	.flags = DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_NVSYNC, .type = DRM_MODE_TYPE_PREFERRED };
static const struct drm_display_mode m2880_60 = { .clock = 355501, .hdisplay = 2880, .hsync_start = 2928,
	.hsync_end = 2960, .htotal = 3000, .vdisplay = 1920, .vsync_start = 1923, .vsync_end = 1933, .vtotal = 1975,
	.flags = DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_NVSYNC };
static const struct drm_display_mode m5k_60 = { .clock = 938250, .hdisplay = 5120, .hsync_start = 5168,
	.hsync_end = 5200, .htotal = 5280, .vdisplay = 2880, .vsync_start = 2883, .vsync_end = 2888, .vtotal = 2962,
	.flags = DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_NVSYNC, .type = DRM_MODE_TYPE_PREFERRED };
static const struct drm_display_mode m1080_60 = { .clock = 148500, .hdisplay = 1920, .hsync_start = 2008,
	.hsync_end = 2052, .htotal = 2200, .vdisplay = 1080, .vsync_start = 1084, .vsync_end = 1089, .vtotal = 1125,
	.flags = DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_PVSYNC };
static const struct drm_display_mode m1080i = { .clock = 74250, .hdisplay = 1920, .hsync_start = 2008,
	.hsync_end = 2052, .htotal = 2200, .vdisplay = 1080, .vsync_start = 1084, .vsync_end = 1094, .vtotal = 1125,
	.flags = DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_PVSYNC | DRM_MODE_FLAG_INTERLACE };

static void sink(int i, bool connected, int edid_blocks, int n, const struct drm_display_mode *const *modes)
{
	struct dbl_sink *s = &dbl.sinks[i];

	s->connected = connected;
	dbl.dev.connectors[i].status = connected ? connector_status_connected : connector_status_disconnected;
	s->edid_bytes = edid_blocks * 128;
	for (int b = 0; b < s->edid_bytes; b++)
		s->edid[b] = (u8)(b * 7 + i);
	s->n_modes = n;
	for (int k = 0; k < n; k++)
		s->modes[k] = *modes[k];
}

static const struct drm_display_mode *const panel_modes[] = { &m2880_60, &m2880_120 };	/* preferred second */
static const struct drm_display_mode *const dp_modes[] = { &m1080i, &m1080_60, &m5k_60 };

/* Linux's intel_dp_mst.c creates a dynamic connector whose possible encoders are the stream encoders for every pipe.
 * The stream shares its physical intel_dp identity with root and can independently disappear from the connector list. */
static void mst_stream(int index, int root, bool connected)
{
	struct drm_connector *c = &dbl.dev.connectors[index];

	CHECK(index >= 3 && index < DBL_CONNECTORS && root > 0 && root < 3);
	if (dbl.dev.num_connectors < index + 1)
		dbl.dev.num_connectors = index + 1;
	c->dbl_registered = true;
	c->dbl_destroyed = false;
	c->dbl_mst = true;
	c->dbl_port = dbl.dev.connectors[root].dbl_port;
	c->possible_encoders = 1u << index;
	dbl.dev.encoders[index].possible_crtcs = dbl.dev.num_crtcs == 3 ? 0x7 : 0x3;
	sink(index, connected, 2, 3, dp_modes);
}

/* Recreate a Linux dynamic connector object for the same branch port and sink. The object address and connector ID
 * differ while every fact that feeds BsxeKmsSnapshot is byte-identical. */
static void mst_stream_clone(int index, int root, int source)
{
	mst_stream(index, root, dbl.dev.connectors[source].status == connector_status_connected);
	dbl.sinks[index] = dbl.sinks[source];
	dbl.dev.connectors[index].status = dbl.dev.connectors[source].status;
}

static bool slot_is(uint32_t slot, struct drm_connector *want)
{
	struct drm_connector *c = bsxe_kms_slot_connector_get(slot);
	bool same = c == want;

	bsxe_kms_slot_connector_put(c);
	return same;
}

/* Fresh double and bridge: eDP sink on connector 0, DP sinks per argument; with lit_edp, pipe A scans the panel
 * at 2880x1920@120 from the firmware framebuffer (the takeover state). */
static struct drm_framebuffer *setup(bool lit_edp, bool dp1, bool dp2)
{
	struct drm_framebuffer *fw = NULL;

	dbl_setup();
	memset(&bsxe_kms, 0, sizeof(bsxe_kms));
	dbl_tcss[1] = dbl_tcss[2] = 0x5;		/* DP-alt partner, HPD live */
	dbl.modeset_rule = linux_modeset_rule;
	bsxe_kms_set_vrr(0, 0);
	dbl.vrr_floor = bsxe_kms_vrr_floor_hz;
	dbl.push_held = bsxe_kms_push_held;
	mutex_init(&bsxe_kms_lock);
	mutex_init(&bsxe_kms_hp_lock);
	sink(0, true, 1, 2, panel_modes);
	sink(1, dp1, 4, 3, dp_modes);
	sink(2, dp2, 2, 3, dp_modes);
	if (lit_edp) {
		struct drm_crtc *a = &dbl.dev.crtcs[0];

		fw = calloc(1, sizeof(*fw));
		fw->width = 2880;
		fw->height = 1920;
		fw->pitches[0] = 2880 * 4;
		fw->refs = 1;
		fw->dbl_format.format = DRM_FORMAT_XRGB8888;	/* TakeoverChecks admits only this */
		fw->format = &fw->dbl_format;
		a->state->active = a->state->enable = true;
		a->state->dbl_inherited = true;		/* xe's readout of the firmware's pipe */
		drm_mode_copy(&a->state->mode, &m2880_120);
		a->primary->state->crtc = a;
		a->primary->state->fb = fw;
		dbl.dev.connectors[0].state->crtc = a;
	}
	return fw;
}

static int bind(struct fbside *f, uint32_t slot, bool with_memory)
{
	struct BsxeKmsBind b = { .version = BSXE_KMS_VERSION, .slot = slot,
				 .events = { .ctx = f, .connect = fb_connect, .vblank = fb_vblank },
				 .memory = with_memory ? &f->memory : NULL, .pitch = 2880 * 4, .dead = fb_dead,
				 .format = BSXE_KMS_FORMAT_BGRA };
	int ret = bsxe_kms_bind(&b);

	f->ops = b.ops;
	f->head = b.head;
	return ret;
}

static struct BsxeKmsSnapshot snap;
static int snapshot(struct fbside *f) { return f->ops->snapshot(f->head, &snap); }
static int mode_index(uint32_t w, uint32_t h, uint32_t mhz_min)
{
	for (uint32_t i = 0; i < snap.modeCount; i++)
		if (snap.modes[i].hActive == w && snap.modes[i].vActive == h && snap.modes[i].refreshMilliHz >= mhz_min)
			return (int)i;
	return -1;
}
static struct BsxeKmsFlip flipreq(struct fbside *f, void *pin, uint32_t w, uint32_t h)
{
	struct BsxeKmsFlip r = { .pin = pin, .width = w, .height = h, .pitch = (uint64_t)w * 4, .done = fb_done, .ctx = f,
				 .format = BSXE_KMS_FORMAT_BGRA };

	return r;
}

/* ------------------------------------------------------------------------------------------- cases */

/* T7 and the start budget: the bridge's start adopts pipe A, its mode and the firmware framebuffer and commits
 * nothing; the first hotplug pass probes each slot once. Binding the adopted head is the claim (G1a): one blocking
 * commit of the current mode on the adopted framebuffer. */
static void test_start_adopts_without_commit(void)
{
	struct fbside f = { 0 };
	struct BsxeKmsPlan plan;
	struct drm_framebuffer *fw = setup(true, false, false);

	CHECK(bsxe_kms_check_slot(0, 0, &plan) == 0);	/* starts the bridge; a check commits nothing */
	CHECK(dbl.commits == 0 && dbl.checks == 1);
	CHECK(dbl.probes == 3);
	CHECK(bind(&f, 0, true) == 0);
	CHECK(dbl.commits == 1 && dbl.blocking == 1 && dbl.nonblocking == 0 && dbl.probes == 3);
	CHECK(dbl.plans == 2 && !dbl.dev.crtcs[0].state->dbl_inherited);
	CHECK(fw->refs == 2);			/* the plane's and the head buffer's */
	CHECK(dbl.fbs_created == 0);		/* the adopted framebuffer is the head buffer */
	CHECK(snapshot(&f) == 0);
	CHECK(snap.version == BSXE_KMS_VERSION && snap.epoch == 1 && snap.connected == 1 && snap.modeCount == 2);
	CHECK(snap.modes[0].hActive == 2880 && snap.modes[0].refreshMilliHz == 120000 &&
	      (snap.modes[0].flags & BSXE_KMS_MODE_FLAG_PREFERRED) && (snap.modes[0].flags & BSXE_KMS_MODE_FLAG_CURRENT));
	CHECK(snap.modes[0].clockHz == 711002000ull && snap.modes[0].hTotal == 3000 && snap.modes[0].vTotal == 1975 &&
	      snap.modes[0].sync == BSXE_KMS_MODE_SYNC_HPOS);
	CHECK(!(snap.modes[1].flags & BSXE_KMS_MODE_FLAG_CURRENT) && snap.modes[1].refreshMilliHz == 60000);
	CHECK(snap.edidBytes == 128);
	CHECK(f.connects == 0);
}

static void test_bind_results(void)
{
	struct fbside f = { 0 }, g = { 0 };
	struct BsxeKmsBind b = { .version = BSXE_KMS_VERSION + 1, .slot = 0 };

	setup(true, false, false);
	CHECK(bsxe_kms_bind(NULL) == -EINVAL);
	CHECK(bsxe_kms_bind(&b) == -EINVAL);
	b.version = 0;
	CHECK(bsxe_kms_bind(&b) == -EINVAL);
	b.version = BSXE_KMS_VERSION;
	b.slot = BSXE_KMS_SLOTS;
	CHECK(bsxe_kms_bind(&b) == -EINVAL);
	dbl.probe_display = false;
	CHECK(bind(&f, 0, true) == -EOPNOTSUPP);
	dbl.probe_display = true;
	CHECK(bind(&f, 0, true) == 0);
	CHECK(bind(&g, 0, true) == -EBUSY);
	CHECK(bind(&g, 3, false) == 0);		/* no fourth connector: the head stays disconnected */
	CHECK(snapshot(&g) == 0 && snap.connected == 0 && snap.modeCount == 0);
}

/* Flip budget: 1 commit, 0 probes; done once at the latch, on the interrupt path under event_lock, with the vblank
 * timestamp in mach_absolute_time units. */
static void test_flip_completes_once(void)
{
	struct fbside f = { 0 };
	struct BsxeKmsFlip r;
	int probes, commits;

	setup(true, false, false);
	bind(&f, 0, true);
	probes = dbl.probes;
	commits = dbl.commits;
	r = flipreq(&f, NULL, 2880, 1920);
	CHECK(f.ops->flip(f.head, &r) == 0);
	CHECK(dbl.commits == commits + 1 && dbl.nonblocking == 1 && dbl.probes == probes);
	CHECK(f.dones == 0);
	dbl_vblank(&dbl.dev.crtcs[0]);
	CHECK(f.dones == 1 && f.done_in_event_lock == 1);
	CHECK(f.done_tick == (uint64_t)dbl.dev.crtcs[0].vbl_time / 2);
	CHECK(dbl.fences_freed == 1 && dbl.events_leaked == 0);
	dbl_vblank(&dbl.dev.crtcs[0]);
	CHECK(f.dones == 1);
}

/* A second flip while one is armed waits for that latch; the earlier done runs before the later is accepted. */
static void test_second_flip_waits_for_latch(void)
{
	struct fbside f = { 0 };
	struct BsxeKmsFlip r;

	setup(true, false, false);
	bind(&f, 0, true);
	r = flipreq(&f, NULL, 2880, 1920);
	CHECK(f.ops->flip(f.head, &r) == 0);
	dbl.during_wait = DBL_WAIT_VBLANK;
	CHECK(f.ops->flip(f.head, &r) == 0);
	CHECK(dbl.waits == 1 && f.dones == 1);
	CHECK(dbl.last_wait_jiffies == 16);	/* two periods of 2880x1920@120: 16.7 ms */
	dbl_vblank(&dbl.dev.crtcs[0]);
	CHECK(f.dones == 2);
}

/* Without a vblank for two periods the second flip is refused and never completes; the first completes once,
 * when the head is disabled. */
static void test_second_flip_refused_then_disable_completes_first(void)
{
	struct fbside f = { 0 };
	struct BsxeKmsFlip r;

	setup(true, false, false);
	bind(&f, 0, true);
	r = flipreq(&f, NULL, 2880, 1920);
	CHECK(f.ops->flip(f.head, &r) == 0);
	CHECK(f.ops->flip(f.head, &r) == -EBUSY);
	CHECK(dbl.nonblocking == 1);
	CHECK(f.dones == 0);
	CHECK(f.ops->disable(f.head) == 0);
	CHECK(f.dones == 1);
	CHECK(dbl.dev.crtcs[0].state->active == false && dbl.dev.connectors[0].state->crtc == NULL &&
	      dbl.dev.planes[0].state->fb == NULL);
	CHECK(f.ops->flip(f.head, &r) == -ENODEV);
	CHECK(f.dones == 1);
}

/* Geometry: a pin of another size or pitch is refused with -EINVAL (the caller copies). */
static void test_flip_geometry(void)
{
	struct fbside f = { 0 };
	struct BsxeKmsFlip r;
	int err;
	struct drm_framebuffer *small;

	setup(true, false, false);
	bind(&f, 0, true);
	small = bsxe_kms_fb_create(&f.memory, 1920, 1280, 1920 * 4, BSXE_KMS_FORMAT_BGRA, &err);
	r = flipreq(&f, small, 1920, 1280);
	CHECK(f.ops->flip(f.head, &r) == -EINVAL);
	r = flipreq(&f, small, 2880, 1920);
	CHECK(f.ops->flip(f.head, &r) == -EINVAL);
	CHECK(dbl.commits == 1 && f.dones == 0);
	bsxe_kms_fb_put(small);
}

/* #1043, bsxe_kms_set_mode through version 9's setModeSource: a head buffer of 3840x2560 on the panel's 2880x1920
 * mode is one blocking commit whose primary plane has the whole buffer as its source and the whole mode as its
 * destination (the rectangles Linux assigns the plane scaler from). Flips are then taken at the buffer's size and
 * refused at the mode's; the same request again keeps the plane; setMode on the mode-sized memory is a new
 * framebuffer and ends the scaling, and flips are taken at the mode's size again. */
static void test_setmode_source(void)
{
	struct fbside f = { 0 };
	struct BsxeKmsFlip r;
	struct drm_framebuffer *pin;
	struct drm_plane_state *ps;
	static char source_mem;
	int err, i, commits;

	setup(true, false, false);
	bind(&f, 0, true);
	CHECK(snapshot(&f) == 0);
	i = mode_index(2880, 1920, 100000);
	CHECK(i >= 0);
	CHECK(offsetof(struct BsxeKmsHeadOps, setModeSource) == BSXE_KMS_OPS_V8_BYTES);
	CHECK(offsetof(struct BsxeKmsHeadOps, reclaim) == BSXE_KMS_OPS_V9_BYTES);
	commits = dbl.commits;
	CHECK(f.ops->setModeSource(f.head, snap.epoch, (uint32_t)i, &source_mem, 3840 * 4, BSXE_KMS_FORMAT_BGRA, 0,
				   2560) == -EINVAL);
	CHECK(dbl.commits == commits);
	CHECK(f.ops->setModeSource(f.head, snap.epoch, (uint32_t)i, &source_mem, 3840 * 4, BSXE_KMS_FORMAT_BGRA, 3840,
				   2560) == 0);
	ps = dbl.dev.planes[0].state;
	CHECK(dbl.commits == commits + 1 && ps->fb && ps->fb->width == 3840 && ps->fb->height == 2560);
	CHECK(ps->src_w == 3840u << 16 && ps->src_h == 2560u << 16 && ps->crtc_w == 2880 && ps->crtc_h == 1920);
	/* the same mode and buffer again: the plane keeps its surface (version 3's answer 1), no commit */
	CHECK(f.ops->setModeSource(f.head, snap.epoch, (uint32_t)i, &source_mem, 3840 * 4, BSXE_KMS_FORMAT_BGRA, 3840,
				   2560) == 1);
	CHECK(dbl.commits == commits + 1);
	pin = bsxe_kms_fb_create(&f.memory, 3840, 2560, 3840 * 4, BSXE_KMS_FORMAT_BGRA, &err);
	r = flipreq(&f, pin, 2880, 1920);
	CHECK(f.ops->flip(f.head, &r) == -EINVAL);
	r = flipreq(&f, pin, 3840, 2560);
	CHECK(f.ops->flip(f.head, &r) == 0);
	ps = dbl.dev.planes[0].state;
	CHECK(ps->fb == pin && ps->src_w == 3840u << 16 && ps->crtc_w == 2880 && ps->crtc_h == 1920);
	dbl_vblank(&dbl.dev.crtcs[0]);
	CHECK(f.dones == 1);
	/* the same memory and pitch at the mode's own size is another framebuffer, not a kept plane */
	CHECK(f.ops->setMode(f.head, snap.epoch, (uint32_t)i, &f.memory, 2880 * 4) == 0);
	ps = dbl.dev.planes[0].state;
	CHECK(ps->fb && ps->fb->width == 2880 && ps->src_w == 2880u << 16 && ps->src_h == 1920u << 16 &&
	      ps->crtc_w == 2880 && ps->crtc_h == 1920);
	r = flipreq(&f, pin, 3840, 2560);
	CHECK(f.ops->flip(f.head, &r) == -EINVAL);
	r = flipreq(&f, NULL, 2880, 1920);
	CHECK(f.ops->flip(f.head, &r) == 0);
	bsxe_kms_fb_put(pin);
}

/* #1043, bsxe_kms_unbind and bsxe_kms_bind around a scaled source. The unbind parks the plane on the 3840x2560 head
 * buffer and keeps its rectangles. The next bind brings the mode-sized memory of a caller that knows no source size:
 * one commit puts the plane on a framebuffer over that memory with the mode's own source, and the caller's flips at
 * the mode's size are taken at once. A display engine that refuses that commit leaves the scaled source lit; the
 * caller's setMode then ends it as before. */
static void test_setmode_source_rebind(void)
{
	struct fbside f = { 0 };
	struct BsxeKmsFlip r;
	struct drm_framebuffer *scaled, *listed;
	struct drm_plane_state *ps;
	static char source_mem;
	int err, i, commits, pass;

	for (pass = 0; pass < 2; pass++) {
		setup(true, false, false);
		bind(&f, 0, true);
		CHECK(snapshot(&f) == 0);
		i = mode_index(2880, 1920, 100000);
		CHECK(i >= 0);
		CHECK(f.ops->setModeSource(f.head, snap.epoch, (uint32_t)i, &source_mem, 3840 * 4, BSXE_KMS_FORMAT_BGRA, 3840,
					   2560) == 0);
		scaled = bsxe_kms_fb_create(&f.memory, 3840, 2560, 3840 * 4, BSXE_KMS_FORMAT_BGRA, &err);
		listed = bsxe_kms_fb_create(&f.memory, 2880, 1920, 2880 * 4, BSXE_KMS_FORMAT_BGRA, &err);
		r = flipreq(&f, scaled, 3840, 2560);
		CHECK(f.ops->flip(f.head, &r) == 0);
		dbl_vblank(&dbl.dev.crtcs[0]);
		bsxe_kms_unbind(f.head);
		ps = dbl.dev.planes[0].state;
		CHECK(ps->fb && ps->fb != scaled && ps->fb->width == 3840 && ps->fb->height == 2560);
		CHECK(ps->src_w == 3840u << 16 && ps->src_h == 2560u << 16 && ps->crtc_w == 2880 && ps->crtc_h == 1920);
		commits = dbl.commits;
		dbl.commit_error = pass ? -EIO : 0;
		CHECK(bind(&f, 0, true) == 0);
		dbl.commit_error = 0;
		CHECK(snapshot(&f) == 0 && (snap.modes[i].flags & BSXE_KMS_MODE_FLAG_CURRENT));
		ps = dbl.dev.planes[0].state;
		if (!pass) {
			CHECK(dbl.commits == commits + 1 && ps->fb && ps->fb->width == 2880 && ps->fb->height == 1920);
			CHECK(ps->src_w == 2880u << 16 && ps->src_h == 1920u << 16 && ps->crtc_w == 2880 && ps->crtc_h == 1920);
			r = flipreq(&f, NULL, 2880, 1920);
			CHECK(f.ops->flip(f.head, &r) == 0);
			dbl_vblank(&dbl.dev.crtcs[0]);
			r = flipreq(&f, listed, 2880, 1920);
			CHECK(f.ops->flip(f.head, &r) == 0);
			dbl_vblank(&dbl.dev.crtcs[0]);
			r = flipreq(&f, scaled, 3840, 2560);
			CHECK(f.ops->flip(f.head, &r) == -EINVAL);
			/* the bind's memory is the head buffer: the same mode on it keeps the plane */
			CHECK(f.ops->setMode(f.head, snap.epoch, (uint32_t)i, &f.memory, 2880 * 4) == 1);
			CHECK(f.ops->setModeSource(f.head, snap.epoch, (uint32_t)i, &source_mem, 3840 * 4, BSXE_KMS_FORMAT_BGRA,
						   3840, 2560) == 0);
		} else {
			CHECK(ps->fb && ps->fb->width == 3840 && ps->src_w == 3840u << 16 && ps->crtc_w == 2880);
			r = flipreq(&f, listed, 2880, 1920);
			CHECK(f.ops->flip(f.head, &r) == -EINVAL);
			CHECK(f.ops->setMode(f.head, snap.epoch, (uint32_t)i, &f.memory, 2880 * 4) == 0);
			r = flipreq(&f, listed, 2880, 1920);
			CHECK(f.ops->flip(f.head, &r) == 0);
			dbl_vblank(&dbl.dev.crtcs[0]);
		}
		bsxe_kms_unbind(f.head);
		bsxe_kms_fb_put(scaled);
		bsxe_kms_fb_put(listed);
	}
}

/* A modeset while a flip is armed: the blocking commit waits for that latch, so done runs once before setMode
 * returns; a pin of the old size is then refused. */
static void test_modeset_completes_armed_flip(void)
{
	struct fbside f = { 0 };
	struct BsxeKmsFlip r;
	int err, i;
	struct drm_framebuffer *pin;

	setup(true, false, false);
	bind(&f, 0, true);
	pin = bsxe_kms_fb_create(&f.memory, 2880, 1920, 2880 * 4, BSXE_KMS_FORMAT_BGRA, &err);
	r = flipreq(&f, pin, 2880, 1920);
	CHECK(f.ops->flip(f.head, &r) == 0);
	snapshot(&f);
	i = mode_index(2880, 1920, 59000);
	i = snap.modes[i].refreshMilliHz == 60000 ? i : 1;
	CHECK(f.ops->setMode(f.head, snap.epoch, (uint32_t)i, &f.memory, 2880 * 4) == 0);
	CHECK(f.dones == 1);
	CHECK(dbl.dev.crtcs[0].state->mode.clock == 355501);
	r = flipreq(&f, pin, 2880, 1920);
	CHECK(f.ops->flip(f.head, &r) == 0);	/* same size, same pitch: accepted */
	dbl_vblank(&dbl.dev.crtcs[0]);
	CHECK(f.dones == 2);
	bsxe_kms_fb_put(pin);
	CHECK(pin->refs >= 1);			/* the plane still holds it */
}

/* setMode on DP-1 with pipe A taken by the panel: one check per candidate and one commit, on pipe B. */
static void test_setmode_takes_free_crtc(void)
{
	struct fbside p = { 0 }, f = { 0 };
	int i;

	setup(true, true, false);
	bind(&p, 0, true);
	bind(&f, 1, false);
	CHECK(snapshot(&f) == 0 && snap.connected && snap.modeCount == 2);	/* the interlaced mode is dropped */
	CHECK(snap.modes[0].hActive == 5120 && (snap.modes[0].flags & BSXE_KMS_MODE_FLAG_PREFERRED));
	CHECK(snap.edidBytes == 512);
	i = mode_index(5120, 2880, 0);
	CHECK(f.ops->setMode(f.head, snap.epoch, (uint32_t)i, &f.memory, 5120 * 4) == 0);
	CHECK(dbl.checks == 1 && dbl.commits == 2 && dbl.blocking == 2);
	CHECK(dbl.dev.connectors[1].state->crtc == &dbl.dev.crtcs[1] && dbl.dev.crtcs[1].state->active);
	CHECK(dbl.dev.planes[1].state->fb && dbl.dev.planes[1].state->fb->width == 5120 &&
	      dbl.dev.planes[1].state->src_w == 5120u << 16 && dbl.dev.planes[1].state->crtc_h == 2880);
	CHECK(f.ops->setMode(f.head, snap.epoch, 99, &f.memory, 5120 * 4) == -EINVAL);
	CHECK(f.ops->setMode(f.head, snap.epoch + 1, 0, &f.memory, 5120 * 4) == -ESTALE);
}

/* First CRTC refused by the check, the next accepted; then no CRTC free for a third head. */
static void test_crtc_retry_and_none_free(void)
{
	struct fbside f = { 0 }, g = { 0 }, p = { 0 };

	setup(false, true, true);
	bind(&f, 1, false);
	bind(&g, 2, false);
	bind(&p, 0, false);
	dbl.refuse_crtcs = 0x1;
	snapshot(&f);
	CHECK(f.ops->setMode(f.head, snap.epoch, 0, &f.memory, 5120 * 4) == 0);
	CHECK(dbl.checks == 2 && dbl.commits == 1);
	CHECK(dbl.dev.connectors[1].state->crtc == &dbl.dev.crtcs[1]);
	dbl.refuse_crtcs = 0;
	snapshot(&g);
	CHECK(g.ops->setMode(g.head, snap.epoch, 1, &g.memory, 1920 * 4) == 0);
	CHECK(dbl.dev.connectors[2].state->crtc == &dbl.dev.crtcs[0]);
	snapshot(&p);
	dbl.errors_logged = 0;
	CHECK(p.ops->setMode(p.head, snap.epoch, 0, &p.memory, 2880 * 4) == -ENOSPC);	/* eDP: pipe A only */
	CHECK(dbl.commits == 2 && dbl.errors_logged == 1);
	CHECK(dbl.fbs_freed == 1);			/* the refused mode's head buffer */
}

/* The hold's delayed pass, when it is due: the clock moves by its delay (1 jiffy = 1 ms in the double). */
static void run_recheck(void)
{
	struct delayed_work *w = &bsxe_kms.recheck;

	CHECK(w->pending);
	if (!w->pending)
		return;
	dbl.now_ns += (ktime_t)w->delay * 1000000;
	w->pending = false;
	w->work.func(&w->work);
}
static void advance_ms(long ms) { dbl.now_ns += (ktime_t)ms * 1000000; }
/* The hold's passes until none is armed (a sink still away is then reported); returns how many ran. */
static int run_hold_out(void)
{
	int n = 0;

	while (bsxe_kms.recheck.pending && n < 100) {
		run_recheck();
		n++;
	}
	return n;
}
static int log_has(const char *needle)
{
	for (unsigned i = 0; i < 64 && i < dbl_logs; i++)
		if (strstr(dbl_log[(dbl_logs - 1 - i) % 64], needle))
			return 1;
	return 0;
}

/* Unplug during a modeset: the hotplug pass waits for setMode, then holds the lit head (no event, no commit) and
 * runs again one HPD_RETRY_DELAY later. The port with no partner (#650: TCSS_DDI_STATUS 0 on both passes) ends the
 * hold: one connect, the CRTC disabled once, the old epoch refused; nothing is armed again. */
static void test_unplug_during_modeset(void)
{
	struct fbside f = { 0 };
	uint32_t epoch;

	setup(true, true, false);
	bind(&f, 1, false);
	snapshot(&f);
	epoch = snap.epoch;
	dbl.sinks[1].connected = false;		/* the cable goes while the commit runs */
	dbl_tcss[1] = 0;
	CHECK(f.ops->setMode(f.head, epoch, 0, &f.memory, 5120 * 4) == 0);
	CHECK(f.connects == 0);
	dbl.client->funcs->hotplug(dbl.client);
	CHECK(f.connects == 0 && dbl.commits == 1 && dbl.dev.crtcs[1].state->active);
	CHECK(bsxe_kms.recheck.pending && bsxe_kms.recheck.delay == BSXE_KMS_HOLD_RETRY_MS);
	CHECK(log_has("what=kms-hold slot=1 hold-ms=15000 detect=0 tcss=0x0"));
	CHECK(run_hold_out() == 1 && log_has("what=kms-hold-gone slot=1 n=1 ms=1000 tcss=0x0"));
	CHECK(!bsxe_kms.recheck.pending && bsxe_kms.recheck.queued == 1);
	CHECK(f.connects == 1 && f.last_epoch == epoch + 1);
	CHECK(dbl.commits == 2 && !dbl.dev.crtcs[1].state->active && dbl.dev.connectors[1].state->crtc == NULL);
	CHECK(f.ops->setMode(f.head, epoch, 0, &f.memory, 5120 * 4) == -ESTALE);
	snapshot(&f);
	CHECK(snap.connected == 0 && snap.modeCount == 0);
	CHECK(f.ops->setMode(f.head, snap.epoch, 0, &f.memory, 5120 * 4) == -ENODEV);
	dbl.client->funcs->hotplug(dbl.client);	/* nothing changed: no event, no commit */
	CHECK(f.connects == 1 && dbl.commits == 2 && !bsxe_kms.recheck.pending);
}

/* #107 ext2, run 20261112T095650Z b1: the monitor drops HPD 2.4 s, comes back with the same EDID, drops it again
 * for 0.26 s. The lit head keeps its CRTC, its epoch and its mode throughout: no connect, no commit; a mode set
 * WindowServer sends meanwhile with the epoch it latched is taken (it was -ESTALE); a flip completes at the latch.
 * The sink back with its link BAD (Linux's retrain fell back) gets the one recommit, still without an event. */
static void test_hpd_pulse_on_lit_head(void)
{
	struct fbside f = { 0 };
	struct BsxeKmsFlip r;
	uint32_t epoch;
	int commits;

	setup(true, true, false);
	bind(&f, 1, false);
	snapshot(&f);
	epoch = snap.epoch;
	CHECK(f.ops->setMode(f.head, epoch, 0, &f.memory, 5120 * 4) == 0);
	commits = dbl.commits;
	dbl.sinks[1].connected = false;
	dbl.client->funcs->hotplug(dbl.client);
	CHECK(dbl.commits == commits && f.connects == 0 && dbl.dev.crtcs[1].state->active);
	CHECK(bsxe_kms.recheck.pending && bsxe_kms.recheck.delay == BSXE_KMS_HOLD_RETRY_MS);
	advance_ms(1100);
	/* WindowServer's set during the drop: the current mode on the head buffer, nothing to commit (#121 B2) */
	CHECK(f.ops->setMode(f.head, epoch, 0, &f.memory, 5120 * 4) == 1 && dbl.commits == commits);
	r = flipreq(&f, NULL, 5120, 2880);
	CHECK(f.ops->flip(f.head, &r) == 0);
	dbl_vblank(&dbl.dev.crtcs[1]);
	CHECK(f.dones == 1);
	commits = dbl.commits;
	advance_ms(1300);
	dbl.sinks[1].connected = true;			/* back after 2.4 s, the same EDID */
	dbl.client->funcs->hotplug(dbl.client);
	advance_ms(1500);
	dbl.sinks[1].connected = false;			/* the second drop, 0.26 s */
	dbl.client->funcs->hotplug(dbl.client);
	CHECK(bsxe_kms.recheck.delay == BSXE_KMS_HOLD_RETRY_MS);	/* a new hold from this drop */
	advance_ms(260);
	dbl.sinks[1].connected = true;
	dbl.dev.connectors[1].state->link_status = DRM_LINK_STATUS_BAD;
	dbl.client->funcs->hotplug(dbl.client);
	CHECK(dbl.commits == commits + 1 && dbl.dev.connectors[1].state->link_status == DRM_LINK_STATUS_GOOD);
	run_recheck();					/* the hold's pass finds the sink there: nothing */
	CHECK(dbl.commits == commits + 1 && f.connects == 0 && f.deads == 0);
	CHECK(dbl.dev.crtcs[1].state->active && dbl.dev.connectors[1].state->crtc == &dbl.dev.crtcs[1]);
	CHECK(snapshot(&f) == 0 && snap.epoch == epoch && snap.connected && (snap.modes[0].flags & BSXE_KMS_MODE_FLAG_CURRENT));
	CHECK(!bsxe_kms.recheck.pending);
}

/* #107 ext2b, run 20261112T114921Z h1: the monitor stayed away 5.46 s, longer than the first 5 s hold. It now
 * stays lit through a 5.5 s drop (no connect, no commit, the epoch kept) with one pass per second recording Linux's
 * detect and TCSS_DDI_STATUS; back with the same EDID it is the same sink. #650: the port reads as the SKG's did
 * with its cable in (run 20261112T122936Z t1): 0x8 for 2 s, 0 once right after Linux's link reset, then live in
 * DP-alt; that keeps the hold. A sink still away with its partner present is reported at 15 s; an unplugged one,
 * the port reading 0 on two passes HPD_RETRY_DELAY apart, at the second. */
static void test_hold_covers_5500ms_drop(void)
{
	struct fbside f = { 0 };
	uint32_t epoch;
	int commits, passes = 0;

	setup(true, true, false);
	bind(&f, 1, false);
	snapshot(&f);
	epoch = snap.epoch;
	CHECK(f.ops->setMode(f.head, epoch, 0, &f.memory, 5120 * 4) == 0);
	commits = dbl.commits;
	dbl.sinks[1].connected = false;
	dbl_tcss[1] = 0x8;
	dbl.client->funcs->hotplug(dbl.client);
	CHECK(log_has("what=kms-hold slot=1 hold-ms=15000 detect=0 tcss=0x8"));
	for (; passes < 5 && bsxe_kms.recheck.pending; passes++) {
		CHECK(bsxe_kms.recheck.delay == BSXE_KMS_HOLD_RETRY_MS);
		dbl_tcss[1] = passes == 1 ? 0 : passes == 0 ? 0x8 : 0x6002025;
		run_recheck();
	}
	CHECK(passes == 5 && log_has("what=kms-hold-retry slot=1 n=2 ms=2000 detect=0 tcss=0x0"));
	CHECK(log_has("what=kms-hold-retry slot=1 n=5 ms=5000 detect=0 tcss=0x6002025"));
	CHECK(f.connects == 0 && dbl.commits == commits && dbl.dev.crtcs[1].state->active);
	advance_ms(500);				/* back after 5.5 s, the same EDID */
	dbl.sinks[1].connected = true;
	dbl.client->funcs->hotplug(dbl.client);
	CHECK(log_has("what=kms-hold-back slot=1 ms=5500 same=1"));
	CHECK(f.connects == 0 && dbl.commits == commits && snapshot(&f) == 0 && snap.epoch == epoch && snap.connected);
	run_hold_out();					/* the armed pass finds the sink there: nothing */
	CHECK(f.connects == 0 && dbl.dev.crtcs[1].state->active && !bsxe_kms.recheck.pending);
	/* away with the partner still on the port (HPD live, AUX silent): reported when the third round ends */
	dbl.sinks[1].connected = false;
	{
		ktime_t from = dbl.now_ns;

		dbl.client->funcs->hotplug(dbl.client);
		CHECK(run_hold_out() == 15 && f.connects == 1 && dbl.now_ns - from == (ktime_t)BSXE_KMS_HOLD_MS * 1000000);
	}
	CHECK(!dbl.dev.crtcs[1].state->active && snapshot(&f) == 0 && !snap.connected);
	/* back, lit again, then unplugged as the SKG was in runP: 0x8 for a second, 0 from 2 s: reported at 3 s */
	dbl.sinks[1].connected = true;
	dbl.client->funcs->hotplug(dbl.client);
	snapshot(&f);
	CHECK(f.ops->setMode(f.head, snap.epoch, 0, &f.memory, 5120 * 4) == 0 && dbl.dev.crtcs[1].state->active);
	dbl.sinks[1].connected = false;
	dbl_tcss[1] = 0x8;
	{
		ktime_t from = dbl.now_ns;
		int connects = f.connects;

		dbl.client->funcs->hotplug(dbl.client);
		run_recheck();
		dbl_tcss[1] = 0;
		run_recheck();
		CHECK(f.connects == connects && dbl.dev.crtcs[1].state->active);
		run_recheck();
		CHECK(f.connects == connects + 1 && dbl.now_ns - from == 3000 * 1000000LL && !bsxe_kms.recheck.pending);
		CHECK(log_has("what=kms-hold-gone slot=1 n=3 ms=3000 tcss=0x0") && !dbl.dev.crtcs[1].state->active);
	}
}

/* Only a lit head is held. A bound head with no CRTC reports its sink gone at once; a lit head whose sink comes
 * back within the hold with another EDID reports the new sink at once and stays lit (macOS picks the mode). */
static void test_hold_lit_heads_only(void)
{
	struct fbside f = { 0 }, g = { 0 };

	setup(true, true, true);
	bind(&f, 1, false);
	bind(&g, 2, false);
	snapshot(&f);
	CHECK(f.ops->setMode(f.head, snap.epoch, 0, &f.memory, 5120 * 4) == 0);
	dbl.sinks[2].connected = false;
	dbl.client->funcs->hotplug(dbl.client);
	CHECK(g.connects == 1 && g.last_epoch == 2 && f.connects == 0 && !bsxe_kms.recheck.pending);
	dbl.sinks[1].connected = false;
	dbl.client->funcs->hotplug(dbl.client);
	CHECK(f.connects == 0 && bsxe_kms.recheck.pending);
	advance_ms(1000);
	sink(1, true, 2, 3, dp_modes);			/* another monitor: a 2-block EDID */
	dbl.client->funcs->hotplug(dbl.client);
	CHECK(f.connects == 1 && f.last_epoch == 2 && dbl.dev.crtcs[1].state->active);
	run_recheck();
	CHECK(f.connects == 1 && dbl.dev.crtcs[1].state->active);
}

/* EDID read failure: the sink is online with Linux's fallback modes and no EDID; a later good read is a new epoch. */
/* #107 ext3, run 20261112T122936Z t1: the monitor away 2.3-3.3 s; Linux's TC link reset ran while it was away, so
 * with the pipe lit detect keeps reading it gone although HPD is live. The hold releases the link (CRTC inactive,
 * mode, connector and plane kept), detect finds the same EDID, the CRTC is active again on the same mode: two power
 * commits, no connect, the epoch and the mode kept, flips complete again. */
static void test_hold_releases_reset_tc_link(void)
{
	struct fbside f = { 0 };
	struct BsxeKmsFlip r;
	uint32_t epoch;
	int commits, i;

	setup(true, true, false);
	bind(&f, 1, false);
	snapshot(&f);
	epoch = snap.epoch;
	CHECK(f.ops->setMode(f.head, epoch, 0, &f.memory, 5120 * 4) == 0);
	commits = dbl.commits;
	dbl.sinks[1].connected = false;
	dbl.client->funcs->hotplug(dbl.client);
	run_recheck();
	run_recheck();
	dbl.sinks[1].tc_stale = true;			/* 2 s: Linux's link reset relit the pipe in TBT-alt */
	CHECK(dbl.commits == commits && f.connects == 0);
	dbl.sinks[1].connected = true;			/* back, the same EDID; Linux reports no change */
	run_recheck();					/* the 3 s pass */
	CHECK(log_has("what=kms-hold-retry slot=1 n=3 ms=3000 detect=0"));
	CHECK(log_has("what=kms-hold-release slot=1 ms=3000 detect=1"));
	CHECK(log_has("what=kms-hold-back slot=1 ms=3000 same=1") && log_has("what=kms-hold-relit slot=1 index=0"));
	CHECK(dbl.commits == commits + 2 && f.connects == 0 && f.deads == 0 && !dbl.sinks[1].tc_stale);
	CHECK(dbl.dev.crtcs[1].state->active && dbl.dev.connectors[1].state->crtc == &dbl.dev.crtcs[1]);
	CHECK(dbl.dev.crtcs[1].state->mode.hdisplay == 5120 && !bsxe_kms_dpms_off(&dbl.dev.crtcs[1]));
	CHECK(snapshot(&f) == 0 && snap.epoch == epoch && snap.connected);
	for (i = 0; i < (int)snap.modeCount && !(snap.modes[i].flags & BSXE_KMS_MODE_FLAG_CURRENT); i++)
		;
	CHECK(i < (int)snap.modeCount && snap.modes[i].hActive == 5120);
	CHECK(!bsxe_kms.recheck.pending);
	r = flipreq(&f, NULL, 5120, 2880);
	CHECK(f.ops->flip(f.head, &r) == 0);
	dbl_vblank(&dbl.dev.crtcs[1]);
	CHECK(f.dones == 1);
}

/* A released link whose sink stays unreadable (HPD live, AUX silent) is still a real unplug: the CRTC stays
 * inactive (the dark guard counts it as off), the head is reported gone at the 15 s bound and disabled. Another
 * sink found after the release is reported at once and waits inactive for WindowServer's mode. */
static void test_hold_release_unplug_and_other_sink(void)
{
	struct fbside f = { 0 };
	ktime_t from;
	int commits;

	setup(true, true, false);
	bind(&f, 1, false);
	snapshot(&f);
	CHECK(f.ops->setMode(f.head, snap.epoch, 0, &f.memory, 5120 * 4) == 0);
	commits = dbl.commits;
	from = dbl.now_ns;
	dbl.sinks[1].connected = false;
	dbl.sinks[1].tc_stale = true;
	dbl.client->funcs->hotplug(dbl.client);
	CHECK(dbl.commits == commits);			/* no live HPD: nothing released */
	dbl.sinks[1].hpd_live = true;
	run_recheck();
	CHECK(dbl.commits == commits + 1 && !dbl.dev.crtcs[1].state->active && bsxe_kms_dpms_off(&dbl.dev.crtcs[1]));
	CHECK(log_has("what=kms-hold-release slot=1 ms=1000 detect=0") && f.connects == 0);
	CHECK(run_hold_out() == 14 && dbl.now_ns - from == (ktime_t)BSXE_KMS_HOLD_MS * 1000000);
	CHECK(f.connects == 1 && dbl.commits == commits + 2 && dbl.dev.connectors[1].state->crtc == NULL);
	CHECK(snapshot(&f) == 0 && !snap.connected);

	/* another monitor behind the reset link */
	setup(true, true, false);
	memset(&f, 0, sizeof(f));
	bind(&f, 1, false);
	snapshot(&f);
	CHECK(f.ops->setMode(f.head, snap.epoch, 0, &f.memory, 5120 * 4) == 0);
	commits = dbl.commits;
	dbl.sinks[1].connected = false;
	dbl.client->funcs->hotplug(dbl.client);
	dbl.sinks[1].tc_stale = true;
	sink(1, true, 2, 3, dp_modes);			/* a 2-block EDID */
	run_recheck();
	CHECK(f.connects == 1 && f.last_epoch == 2 && dbl.commits == commits + 1);	/* the release only */
	CHECK(!dbl.dev.crtcs[1].state->active && dbl.dev.connectors[1].state->crtc == &dbl.dev.crtcs[1]);
	snapshot(&f);
	CHECK(f.ops->setMode(f.head, snap.epoch, 0, &f.memory, 5120 * 4) == 0);	/* WindowServer's choice */
	CHECK(dbl.dev.crtcs[1].state->active && !bsxe_kms_dpms_off(&dbl.dev.crtcs[1]));
}

static void test_edid_failure_then_good_read(void)
{
	struct fbside f = { 0 };

	setup(true, false, false);
	sink(1, true, 0, 3, dp_modes);
	bind(&f, 1, false);
	CHECK(snapshot(&f) == 0 && snap.connected && snap.edidBytes == 0 && snap.modeCount == 3);
	CHECK(snap.modes[0].hActive == 1024 && snap.modes[0].vActive == 768);
	sink(1, true, 4, 3, dp_modes);
	dbl.client->funcs->hotplug(dbl.client);
	CHECK(f.connects == 1 && f.last_epoch == 2);
	CHECK(snapshot(&f) == 0 && snap.epoch == 2 && snap.edidBytes == 512 && snap.modes[0].hActive == 5120);
	CHECK(snap.edid[0] == 1 && snap.edid[511] == (u8)(511 * 7 + 1));
	CHECK(dbl.commits == 0);
}

/* Hotplug budget: one fill_modes per slot with a connector. */
static void test_hotplug_budget(void)
{
	struct fbside f = { 0 };
	int probes;

	setup(true, true, true);
	bind(&f, 0, true);
	probes = dbl.probes;
	dbl.client->funcs->hotplug(dbl.client);
	CHECK(dbl.probes == probes + 3 && dbl.commits == 1);
}

/* Unplug with a flip armed: the bridge disables the head and the engine completes the flip once. */
static void test_unplug_with_flip_armed(void)
{
	struct fbside f = { 0 };
	struct BsxeKmsFlip r;

	setup(true, true, false);
	bind(&f, 1, false);
	snapshot(&f);
	CHECK(f.ops->setMode(f.head, snap.epoch, 0, &f.memory, 5120 * 4) == 0);
	r = flipreq(&f, NULL, 5120, 2880);
	CHECK(f.ops->flip(f.head, &r) == 0);
	dbl.sinks[1].connected = false;
	dbl.client->funcs->hotplug(dbl.client);
	CHECK(f.dones == 0 && f.connects == 0);		/* held: still lit, the flip still armed */
	run_hold_out();
	CHECK(f.dones == 1 && f.connects == 1);
	dbl_vblank(&dbl.dev.crtcs[1]);
	CHECK(f.dones == 1);
}

/* Unbind with a flip armed parks the head on its head buffer (blocking commit): done once before unbind returns,
 * no event callback afterwards. */
static void test_unbind_with_flip_armed(void)
{
	struct fbside f = { 0 };
	struct BsxeKmsFlip r;
	int err;
	struct drm_framebuffer *pin, *fw;

	fw = setup(true, false, false);
	bind(&f, 0, true);
	CHECK(f.ops->vblankEnable(f.head, 1) == 0);
	pin = bsxe_kms_fb_create(&f.memory, 2880, 1920, 2880 * 4, BSXE_KMS_FORMAT_BGRA, &err);
	r = flipreq(&f, pin, 2880, 1920);
	CHECK(f.ops->flip(f.head, &r) == 0);
	bsxe_kms_unbind(f.head);
	CHECK(f.dones == 1);
	CHECK(dbl.dev.planes[0].state->fb == fw);	/* parked on the head buffer */
	bsxe_kms_fb_put(pin);
	CHECK(dbl.fbs_freed == 1);			/* the pin is gone once the plane let go */
	sink(0, true, 2, 2, panel_modes);
	dbl.client->funcs->hotplug(dbl.client);
	dbl_vblank(&dbl.dev.crtcs[0]);
	CHECK(f.connects == 0 && f.vblanks == 0 && dbl.dev.crtcs[0].vbl_refs == 0);
	CHECK(bind(&f, 0, true) == 0);		/* the slot can be bound again */
}

/* link-status BAD: one recommit while the mode is still listed; when the mode is pruned, a new epoch and no
 * recommit (macOS picks a mode). */
static void test_link_bad(void)
{
	struct fbside f = { 0 };
	int commits;

	setup(true, true, false);
	bind(&f, 1, false);
	snapshot(&f);
	CHECK(f.ops->setMode(f.head, snap.epoch, 0, &f.memory, 5120 * 4) == 0);
	commits = dbl.commits;
	dbl.dev.connectors[1].state->link_status = DRM_LINK_STATUS_BAD;
	dbl.client->funcs->hotplug(dbl.client);
	CHECK(dbl.commits == commits + 1 && dbl.dev.connectors[1].state->link_status == DRM_LINK_STATUS_GOOD);
	CHECK(f.connects == 0);
	dbl.dev.connectors[1].state->link_status = DRM_LINK_STATUS_BAD;
	sink(1, true, 4, 2, dp_modes);		/* 5K pruned at the lower link rate */
	dbl.client->funcs->hotplug(dbl.client);
	CHECK(dbl.commits == commits + 1 && f.connects == 1 && f.last_epoch == 2);
}

/* -EDEADLK from a state getter: backoff and retry; the flip is accepted once and completes once, nothing leaks. */
static void test_deadlock_backoff(void)
{
	struct fbside f = { 0 };
	struct BsxeKmsFlip r;

	setup(true, false, false);
	bind(&f, 0, true);
	dbl.deadlk_after = 2;			/* the plane state after the CRTC state */
	r = flipreq(&f, NULL, 2880, 1920);
	CHECK(f.ops->flip(f.head, &r) == 0);
	CHECK(dbl.backoffs == 1 && dbl.nonblocking == 1);
	dbl_vblank(&dbl.dev.crtcs[0]);
	CHECK(f.dones == 1 && dbl.fences_freed == 1 && dbl.events_leaked == 0);
	setup(true, true, false);
	bind(&f, 1, false);
	snapshot(&f);
	dbl.deadlk_after = 3;			/* inside the modeset's connector state */
	CHECK(f.ops->setMode(f.head, snap.epoch, 0, &f.memory, 5120 * 4) == 0);
	CHECK(dbl.backoffs == 1 && dbl.commits == 1);
}

/* A commit that fails: the flip is refused and its done never runs; event and fence are freed. */
static void test_commit_error_frees_event(void)
{
	struct fbside f = { 0 };
	struct BsxeKmsFlip r;

	setup(true, false, false);
	bind(&f, 0, true);
	dbl.commit_error = -EIO;
	r = flipreq(&f, NULL, 2880, 1920);
	CHECK(f.ops->flip(f.head, &r) == -EIO);
	CHECK(dbl.fences_freed == 1 && dbl.events_leaked == 0);
	dbl_vblank(&dbl.dev.crtcs[0]);
	CHECK(f.dones == 0);
	CHECK(f.ops->flip(f.head, &r) == 0);	/* the head is idle, not left armed */
	dbl_vblank(&dbl.dev.crtcs[0]);
	CHECK(f.dones == 1);
}

/* VBL: one event per vblank with the count and converted timestamp, one count read per tick; vblankEnable(0) from
 * inside the event ends the chain and returns every vblank reference. */
static void test_vblank_events(void)
{
	struct fbside f = { 0 };
	struct drm_crtc *a;
	int reads;

	setup(true, false, false);
	a = &dbl.dev.crtcs[0];
	bind(&f, 0, true);
	f.stop_vblank_after = 3;
	CHECK(f.ops->vblankEnable(f.head, 1) == 0);
	CHECK(a->vbl_refs == 2);		/* ours and the scheduled work's */
	reads = dbl.count_reads;
	dbl_vblank(a);
	CHECK(f.vblanks == 1 && f.last_count == 1 && f.last_tick == dbl.abs_now - 500);
	CHECK(dbl.count_reads == reads + 1);
	dbl_vblank(a);
	dbl_vblank(a);
	CHECK(f.vblanks == 3);
	dbl_vblank(a);
	CHECK(f.vblanks == 3 && a->vbl_refs == 0);
	CHECK(f.ops->vblankEnable(f.head, 1) == 0);
	dbl_vblank(a);
	CHECK(f.vblanks == 4);
	CHECK(f.ops->vblankEnable(f.head, 0) == 0);
	dbl_vblank(a);
	CHECK(f.vblanks == 4 && a->vbl_refs == 0);
	CHECK(f.ops->vblankEnable(f.head, 1) == 0);
	CHECK(f.ops->disable(f.head) == 0);	/* the chain stops with the CRTC */
	CHECK(a->vbl_refs == 0);
	CHECK(f.ops->vblankEnable(f.head, 1) == -ENODEV);
}

static void test_backlight_slot0_only(void)
{
	struct fbside p = { 0 }, f = { 0 };
	uint32_t level = 50, max = 100;

	setup(true, true, false);
	bind(&p, 0, true);
	bind(&f, 1, false);
	CHECK(p.ops->backlight(p.head, 1, &level, &max) == 0 && level == 500 && max == 1000);
	CHECK(f.ops->backlight(f.head, 0, &level, &max) == -ENODEV);
}

/* #684 H2.3: the bridge across S4. The suspend commits nothing and stops the vblank chain (no callback until the
 * resume); Linux's suspend then turns the CRTC off and its resume recommits the saved state. A power-off while
 * suspended is recorded without waiting and committed by the resume before any op that waited; a power-on, a flip and
 * a snapshot issued while suspended wait and complete after the resume; a hotplug pass meanwhile is deferred to the
 * one pass the resume queues; operator commits are refused. Budgets: suspend 0 commits, resume 1 per recorded off. */
static void pm_linux_resume(void)
{
	struct drm_crtc *a = &dbl.dev.crtcs[0];

	a->state->active = true;	/* intel_display_driver_resume recommitted the saved (active) state */
	bsxe_kms_pm_resume();
}

static void pm_linux_resume_5ms(void)
{
	pm_linux_resume();
	dbl.now_ns += 5000000;	/* the first flip enters 5 ms after the resume */
}

static void test_pm_suspend_resume(void)
{
	struct fbside f = { 0 };
	struct bsxe_kms_pm_record pm;
	struct BsxeKmsFlip r;
	struct drm_crtc *a;
	int commits, probes, vblanks, waits;

	setup(true, false, false);
	a = &dbl.dev.crtcs[0];
	bind(&f, 0, true);
	CHECK(f.ops->vblankEnable(f.head, 1) == 0 && a->vbl_refs == 2);
	dbl_vblank(a);
	CHECK(f.vblanks == 1);

	/* suspend: no commit, the chain off, our vblank reference returned */
	commits = dbl.commits;
	CHECK(bsxe_kms_pm_suspend() == 0);
	CHECK(dbl.commits == commits && a->vbl_refs == 0);
	a->state->active = false;	/* drm_atomic_helper_suspend */
	vblanks = f.vblanks;
	dbl_vblank(a);
	CHECK(f.vblanks == vblanks);	/* nothing between suspend and resume */
	CHECK(f.ops->vblankEnable(f.head, 1) == 0);	/* the wish is kept, no -ENODEV */
	probes = dbl.probes;
	CHECK(dbl.client->funcs->hotplug(dbl.client) == 0 && dbl.probes == probes);	/* deferred */
	CHECK(bsxe_kms_claim_slot(0) == -EBUSY);

	/* an off while suspended: recorded, no wait, no commit */
	waits = dbl.waits;
	CHECK(f.ops->power(f.head, 0) == 0 && dbl.waits == waits && dbl.commits == commits && bsxe_kms_dpms_off(a));
	/* an on while suspended waits; the resume (on the power thread) commits the off, then the on enters */
	dbl.wait_fn = pm_linux_resume;
	CHECK(f.ops->power(f.head, 1) == 0);
	CHECK(dbl.waits == waits + 1 && dbl.commits == commits + 2 && a->state->active && !bsxe_kms_dpms_off(a));
	CHECK(a->vbl_refs == 2);	/* the chain is back with the wish kept */
	vblanks = f.vblanks;
	dbl_vblank(a);
	CHECK(f.vblanks == vblanks + 1);
	bsxe_kms_pm_result(&pm);
	CHECK(pm.suspends == 1 && pm.resumes == 1 && pm.waits == 1 && pm.offs == 1 && pm.passes == 1 && !pm.timeouts);
	/* readouts: the lit head's chain stopped, no flip in flight, the power-on that waited returned 0 */
	CHECK(pm.vbl_stops == 1 && pm.flip_waits == 0 && pm.flip_stuck == 0);
	CHECK(pm.power_on_waits == 1 && pm.power_on_rc == 0 && pm.first_flip == 0);
	CHECK(bsxe_kms.recheck.pending);	/* the one pass after the resume */
	run_recheck();
	CHECK(dbl.probes > probes);

	/* a flip and a snapshot issued while suspended complete after the resume; the lit head's chain restarts there */
	CHECK(bsxe_kms_pm_suspend() == 0);
	a->state->active = false;
	commits = dbl.commits;
	r = flipreq(&f, NULL, 2880, 1920);
	dbl.wait_fn = pm_linux_resume_5ms;
	CHECK(f.ops->flip(f.head, &r) == 0 && dbl.commits == commits + 1);
	CHECK(a->vbl_refs >= 2);
	bsxe_kms_pm_result(&pm);
	CHECK(pm.first_flip == 1 && pm.first_flip_rc == 0 && pm.first_flip_us == 5000);	/* 5 ms after the resume */
	CHECK(f.ops->flip(f.head, &r) == -EBUSY);	/* no vblank yet: the next flip is not the first again */
	bsxe_kms_pm_result(&pm);
	CHECK(pm.first_flip_rc == 0);
	dbl_vblank(a);
	CHECK(bsxe_kms_pm_suspend() == 0);
	dbl.wait_fn = pm_linux_resume;
	CHECK(f.ops->snapshot(f.head, &snap) == 0);
	bsxe_kms_pm_result(&pm);
	CHECK(pm.suspends == 3 && pm.resumes == 3 && pm.waits == 3);

	/* a resume that never comes: the op gives up after the bound with -ENODEV */
	CHECK(bsxe_kms_pm_suspend() == 0);
	CHECK(f.ops->snapshot(f.head, &snap) == -ENODEV && dbl.last_wait_jiffies == BSXE_KMS_PM_WAIT_MS);
	bsxe_kms_pm_result(&pm);
	CHECK(pm.timeouts == 1);
	pm_linux_resume();
	CHECK(f.ops->snapshot(f.head, &snap) == 0);
}

/* #684 readouts: a flip armed at the suspend is waited for (two frames); one whose vblank never comes is counted
 * stuck. A first flip after the resume that finds the head dark is recorded with its -ENODEV. */
static void test_pm_flip_in_flight(void)
{
	struct fbside f = { 0 };
	struct bsxe_kms_pm_record pm;
	struct BsxeKmsFlip r;
	struct drm_crtc *a;

	setup(true, false, false);
	a = &dbl.dev.crtcs[0];
	bind(&f, 0, true);
	r = flipreq(&f, NULL, 2880, 1920);
	CHECK(f.ops->flip(f.head, &r) == 0);
	dbl.during_wait = DBL_WAIT_VBLANK;		/* the latch comes within the wait */
	CHECK(bsxe_kms_pm_suspend() == 0);
	CHECK(f.dones == 1);
	pm_linux_resume();
	CHECK(f.ops->flip(f.head, &r) == 0);
	dbl.during_wait = DBL_WAIT_NOTHING;		/* this one never latches */
	CHECK(bsxe_kms_pm_suspend() == 0);
	bsxe_kms_pm_result(&pm);
	CHECK(pm.suspends == 2 && pm.flip_waits == 2 && pm.flip_stuck == 1);
	a->state->active = false;			/* Linux's resume left the head dark */
	bsxe_kms_pm_resume();
	CHECK(f.ops->flip(f.head, &r) == -ENODEV);
	bsxe_kms_pm_result(&pm);
	CHECK(pm.first_flip == 1 && pm.first_flip_rc == -ENODEV);
}

/* Teardown from drm_dev_unregister: ops answer -ENODEV, references are returned. */
static void test_unregister(void)
{
	struct fbside f = { 0 };
	struct BsxeKmsFlip r;
	struct drm_framebuffer *fw = setup(true, false, false);

	bind(&f, 0, true);
	CHECK(f.ops->vblankEnable(f.head, 1) == 0);
	dbl.client->funcs->unregister(dbl.client);
	CHECK(dbl.client_released == 1 && dbl.dev.connectors[0].refs == 0 && fw->refs == 1);
	CHECK(dbl.dev.crtcs[0].vbl_refs == 0);
	r = flipreq(&f, NULL, 2880, 1920);
	CHECK(f.ops->flip(f.head, &r) == -ENODEV);
	CHECK(f.ops->snapshot(f.head, &snap) == -ENODEV);
}

/* G1a: the claim runs once per adopted CRTC. A version-1 bind (no `dead`) claims too; rebinding commits nothing; a
 * head that was not lit at takeover has nothing to claim. */
static void test_claim_once(void)
{
	struct fbside f = { 0 }, g = { 0 };
	struct bsxe_kms_claim_record c;
	struct BsxeKmsBind b1 = { .version = 1, .slot = 0, .events = { .ctx = &f, .connect = fb_connect } };

	setup(true, true, false);
	CHECK(bsxe_kms_bind(&b1) == 0 && dbl.commits == 1 && dbl.blocking == 1);
	bsxe_kms_claim_result(&c);
	CHECK(c.count == 1 && c.slot == 0 && c.ret == 0 && c.mode == 0 && c.plan.modeset == 1 &&
	      c.plan.portClockKHz == 540000 && c.plan.lanes == 4);
	bsxe_kms_unbind(b1.head);
	CHECK(dbl.commits == 2);			/* the parking commit, allow_modeset false, passes */
	CHECK(bind(&f, 0, true) == 0 && dbl.commits == 2);
	CHECK(bind(&g, 1, false) == 0 && dbl.commits == 2);
	CHECK(bsxe_kms_claim_slot(0) == 0 && bsxe_kms_claim_slot(1) == 0 && dbl.commits == 2);
	bsxe_kms_claim_result(&c);
	CHECK(c.count == 1);
}

/* The operator's claim before any framebuffer bound: one blocking commit; the later bind commits nothing. */
static void test_claim_slot_before_bind(void)
{
	struct fbside f = { 0 };

	setup(true, false, false);
	CHECK(bsxe_kms_claim_slot(0) == 0 && dbl.commits == 1 && dbl.blocking == 1);
	CHECK(bsxe_kms_claim_slot(4) == -EINVAL && bsxe_kms_claim_slot(3) == -ENODEV);
	CHECK(bind(&f, 0, true) == 0 && dbl.commits == 1);
	dbl.probe_display = false;
	setup(true, false, false);
	dbl.probe_display = false;
	CHECK(bsxe_kms_claim_slot(0) == -EOPNOTSUPP && dbl.commits == 0);
}

/* The firmware's 60 Hz timing is not the EDID's (355,501 against 355,500 kHz): the claim commits the listed mode
 * of the same size and closest refresh, which becomes the current mode. */
static void test_claim_unlisted_mode(void)
{
	static const struct drm_display_mode m2880_60_edid = { .clock = 355500, .hdisplay = 2880, .hsync_start = 2928,
		.hsync_end = 2960, .htotal = 3000, .vdisplay = 1920, .vsync_start = 1923, .vsync_end = 1933,
		.vtotal = 1975, .flags = DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_NVSYNC, .type = DRM_MODE_TYPE_PREFERRED };
	static const struct drm_display_mode *const edid_modes[] = { &m2880_60_edid, &m2880_120 };
	struct fbside f = { 0 };
	struct bsxe_kms_claim_record c;

	setup(true, false, false);
	bsxe_kms_set_claim_hz(60);					/* bigsurf-xe-display-hz=60: as before #120 */
	sink(0, true, 1, 2, edid_modes);
	drm_mode_copy(&dbl.dev.crtcs[0].state->mode, &m2880_60);	/* the firmware's timing */
	CHECK(bind(&f, 0, true) == 0 && dbl.commits == 1 && dbl.checks == 0);
	CHECK(dbl.dev.crtcs[0].state->mode.clock == 355500);
	bsxe_kms_claim_result(&c);
	CHECK(c.mode == 0 && c.ret == 0 && c.plan.portClockKHz == 270000 && c.plan.cdclkKHz == 192000);
	CHECK(snapshot(&f) == 0 && (snap.modes[0].flags & BSXE_KMS_MODE_FLAG_CURRENT) &&
	      snap.modes[0].clockHz == 355500000ull);
	CHECK(c.wanted == 0 && (snap.modes[0].flags & BSXE_KMS_MODE_FLAG_DEFAULT) &&
	      !(snap.modes[1].flags & BSXE_KMS_MODE_FLAG_DEFAULT));
}

/* #120 A1: the Surface's boot. The firmware runs 60 Hz (its timing unlisted), the EDID's 60 Hz mode is preferred and
 * listed first, 120 Hz second. */
static const struct drm_display_mode m2880_60_edid = { .clock = 355500, .hdisplay = 2880, .hsync_start = 2928,
	.hsync_end = 2960, .htotal = 3000, .vdisplay = 1920, .vsync_start = 1923, .vsync_end = 1933, .vtotal = 1975,
	.flags = DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_NVSYNC, .type = DRM_MODE_TYPE_PREFERRED };
static const struct drm_display_mode *const surface_modes[] = { &m2880_60_edid, &m2880_120 };
static void setup_60(uint32_t hz)
{
	setup(true, false, false);
	bsxe_kms_set_claim_hz(hz);
	sink(0, true, 1, 2, surface_modes);
	drm_mode_copy(&dbl.dev.crtcs[0].state->mode, &m2880_60);
}

/* Without the boot-arg the claim wants the highest rate at the adopted size: one check and one commit of index 1,
 * which becomes current and default; =120 picks the same, =60 picks index 0 with no check, an unlisted rate the
 * highest's none (the adopted index, no check). */
static void test_claim_rate_policy(void)
{
	static const uint32_t hz[] = { 0, 120, 60, 75 };
	static const int want[] = { 1, 1, 0, -1 }, mode[] = { 1, 1, 0, 0 };
	struct fbside f = { 0 };
	struct bsxe_kms_claim_record c;

	for (int i = 0; i < 4; i++) {
		memset(&f, 0, sizeof(f));
		setup_60(hz[i]);
		CHECK(bind(&f, 0, true) == 0 && dbl.commits == 1 && dbl.blocking == 1);
		CHECK(dbl.checks == (want[i] == 1 ? 1 : 0));			/* budget: one check, one commit */
		bsxe_kms_claim_result(&c);
		CHECK(c.count == 1 && c.ret == 0 && c.wanted == want[i] && c.mode == mode[i] && !c.check_rc &&
		      !c.commit_rc);
		CHECK(dbl.dev.crtcs[0].state->mode.clock == (mode[i] ? 711002 : 355500));
		CHECK(c.plan.modeset == 1 && c.plan.portClockKHz == (mode[i] ? 540000u : 270000u) &&
		      c.plan.cdclkKHz == (mode[i] ? 360000u : 192000u));
		CHECK(snapshot(&f) == 0 && (snap.modes[mode[i]].flags & BSXE_KMS_MODE_FLAG_CURRENT) &&
		      (snap.modes[mode[i]].flags & BSXE_KMS_MODE_FLAG_DEFAULT) &&
		      !(snap.modes[1 - mode[i]].flags & (BSXE_KMS_MODE_FLAG_DEFAULT | BSXE_KMS_MODE_FLAG_CURRENT)));
	}
}

/* Linux's check refuses 120 Hz (no link fits): nothing was written, the one commit is index 0. A 120 Hz commit that
 * fails: a second commit, of index 0, in the same claim. Either way the bind succeeds at 60 Hz. */
static void test_claim_falls_back_to_60(void)
{
	struct fbside f = { 0 };
	struct bsxe_kms_claim_record c;

	setup_60(0);
	dbl.refuse_clock_above = 400000;
	CHECK(bind(&f, 0, true) == 0 && dbl.checks == 1 && dbl.commits == 1);
	bsxe_kms_claim_result(&c);
	CHECK(c.count == 1 && c.wanted == 1 && c.check_rc == -EINVAL && c.mode == 0 && c.ret == 0 &&
	      dbl.dev.crtcs[0].state->mode.clock == 355500);
	CHECK(snapshot(&f) == 0 && (snap.modes[0].flags & BSXE_KMS_MODE_FLAG_DEFAULT));

	memset(&f, 0, sizeof(f));
	setup_60(0);
	dbl.commit_error = -EIO;
	CHECK(bind(&f, 0, true) == 0 && dbl.checks == 1 && dbl.commits == 2 && dbl.blocking == 2);
	bsxe_kms_claim_result(&c);
	CHECK(c.count == 1 && c.check_rc == 0 && c.commit_rc == -EIO && c.mode == 0 && c.ret == 0 &&
	      dbl.dev.crtcs[0].state->mode.clock == 355500 && !dbl.dev.crtcs[0].state->dbl_inherited);
	CHECK(snapshot(&f) == 0 && (snap.modes[0].flags & (BSXE_KMS_MODE_FLAG_DEFAULT | BSXE_KMS_MODE_FLAG_CURRENT)) ==
	      (BSXE_KMS_MODE_FLAG_DEFAULT | BSXE_KMS_MODE_FLAG_CURRENT));
}

/* Training at 540000 failed after a 120 Hz claim: Linux lowered the link, marked it BAD and fill_modes no longer
 * lists 120 Hz. One relight of the preferred mode on the head buffer (live, connect raised, default follows); BAD
 * again on that mode is dead once, with no further commit. */
static void test_link_bad_pruned_relights_60(void)
{
	static const struct drm_display_mode *const pruned[] = { &m2880_60_edid };
	struct fbside f = { 0 };
	int commits, connects;

	setup_60(0);
	CHECK(bind(&f, 0, true) == 0 && dbl.dev.crtcs[0].state->mode.clock == 711002);
	commits = dbl.commits;
	connects = f.connects;
	sink(0, true, 1, 1, pruned);
	dbl.dev.connectors[0].state->link_status = DRM_LINK_STATUS_BAD;
	dbl.client->funcs->hotplug(dbl.client);
	CHECK(dbl.commits == commits + 1 && f.deads == 0 && f.connects == connects + 1);
	CHECK(dbl.dev.crtcs[0].state->mode.clock == 355500 && dbl.dev.crtcs[0].state->active &&
	      dbl.dev.crtcs[0].primary->state->fb && dbl.dev.connectors[0].state->link_status == DRM_LINK_STATUS_GOOD);
	CHECK(snapshot(&f) == 0 && snap.modeCount == 1 &&
	      (snap.modes[0].flags & (BSXE_KMS_MODE_FLAG_DEFAULT | BSXE_KMS_MODE_FLAG_CURRENT)) ==
	      (BSXE_KMS_MODE_FLAG_DEFAULT | BSXE_KMS_MODE_FLAG_CURRENT));
	dbl.dev.connectors[0].state->link_status = DRM_LINK_STATUS_BAD;
	dbl.client->funcs->hotplug(dbl.client);
	CHECK(dbl.commits == commits + 1 && f.deads == 1 && f.last_dead == BSXE_KMS_DEAD_LINK);
	dbl.client->funcs->hotplug(dbl.client);
	CHECK(dbl.commits == commits + 1 && f.deads == 1);
}

/* #121: the Surface's panel as Linux lists it (EDID DTD 60 Hz preferred, DisplayID 120 Hz), VRR-capable with the
 * EDID's 30-120 Hz range; the firmware runs the 355,501 kHz 60 Hz timing. */
static const struct drm_display_mode s2880_120 = { .clock = 715201, .hdisplay = 2880, .hsync_start = 2888,
	.hsync_end = 2920, .htotal = 2980, .vdisplay = 1920, .vsync_start = 1986, .vsync_end = 1994, .vtotal = 2000,
	.flags = DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_NVSYNC, .type = DRM_MODE_TYPE_DRIVER };
static const struct drm_display_mode s2880_60 = { .clock = 355500, .hdisplay = 2880, .hsync_start = 2928,
	.hsync_end = 2960, .htotal = 3000, .vdisplay = 1920, .vsync_start = 1925, .vsync_end = 1930, .vtotal = 1975,
	.flags = DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_NVSYNC, .type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED };
static const struct drm_display_mode s2880_60_fw = { .clock = 355501, .hdisplay = 2880, .hsync_start = 2928,
	.hsync_end = 2960, .htotal = 3000, .vdisplay = 1920, .vsync_start = 1925, .vsync_end = 1930, .vtotal = 1975,
	.flags = DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_NVSYNC };
static const struct drm_display_mode *const lrr_modes[] = { &s2880_60, &s2880_120 };
static void setup_lrr(uint32_t hz, bool vrr)
{
	setup(true, false, false);
	bsxe_kms_set_claim_hz(hz);
	sink(0, true, 1, 2, lrr_modes);
	dbl.sinks[0].vrr = vrr;
	dbl.sinks[0].range = (struct drm_monitor_range_info){ 30, 120 };
	drm_mode_copy(&dbl.dev.crtcs[0].state->mode, &s2880_60_fw);
}

/* B1: index 0 (60 Hz, preferred) is the 120 Hz timing with vtotal 4000 (DIV_ROUND_CLOSEST(715201000, 2980 * 60));
 * index 1 is untouched; the mode IDs keep their rates. Today's DTD stays with vrr_capable 0, with
 * bigsurf-xe-display-lrr=0, without the 120 Hz mode (a link that cannot carry it), and on a DP sink. */
static void test_lrr_mode_list(void)
{
	static const struct drm_display_mode *const only60[] = { &s2880_60 };
	struct fbside f = { 0 };

	setup_lrr(0, true);
	CHECK(bind(&f, 0, true) == 0 && snapshot(&f) == 0 && snap.modeCount == 2 && bsxe_kms_lrr_modes(0) == 1);
	CHECK(snap.modes[0].clockHz == 715201000ull && snap.modes[0].hTotal == 2980 && snap.modes[0].vTotal == 4000 &&
	      snap.modes[0].hSyncStart == 2888 && snap.modes[0].vSyncStart == 1986 && snap.modes[0].vSyncEnd == 1994 &&
	      snap.modes[0].refreshMilliHz == 60000 && (snap.modes[0].flags & BSXE_KMS_MODE_FLAG_PREFERRED));
	CHECK(snap.modes[1].clockHz == 715201000ull && snap.modes[1].vTotal == 2000 &&
	      snap.modes[1].refreshMilliHz == 120000 && !(snap.modes[1].flags & BSXE_KMS_MODE_FLAG_PREFERRED));
	/* the claim (A1) takes 120 Hz; its fallback would be the derived 60 Hz */
	CHECK(dbl.dev.crtcs[0].state->mode.clock == 715201 && dbl.dev.crtcs[0].state->mode.vtotal == 2000);

	for (int k = 0; k < 4; k++) {
		memset(&f, 0, sizeof(f));
		setup_lrr(0, k != 0);
		if (k == 1)
			bsxe_kms_set_lrr(0);
		if (k == 2)
			sink(0, true, 1, 1, only60);
		if (k == 3) {			/* the same sink on a DP connector (slot 1) */
			setup(false, true, false);
			sink(1, true, 1, 2, lrr_modes);
			dbl.sinks[1].vrr = true;
			dbl.sinks[1].range = (struct drm_monitor_range_info){ 30, 120 };
		}
		CHECK(bind(&f, k == 3 ? 1 : 0, true) == 0 && snapshot(&f) == 0);
		CHECK(snap.modes[0].clockHz == 355500000ull && snap.modes[0].vTotal == 1975 &&
		      bsxe_kms_lrr_modes(k == 3 ? 1 : 0) == 0);
	}
}

/* B2: the panel at 120 Hz with a surface on the plane and the vblank chain running. 120 -> 60 -> 120 on the head
 * buffer's memory: each one commit of the CRTC's mode alone (allow_modeset false, so Linux's core rule would refuse
 * a modeset), no check, no new framebuffer, no vblank chain stop; the surface stays on the plane, vblank counts keep
 * stepping by one; result 1 for a version-3 caller, kind fastset, plane kept. The current mode again: no commit. */
static struct drm_framebuffer *lrr_lit(struct fbside *f, int *surface_mem)
{
	struct drm_framebuffer *x;
	struct BsxeKmsFlip r;
	int err;

	setup_lrr(0, true);
	dbl.lrr = true;
	CHECK(bind(f, 0, true) == 0 && snapshot(f) == 0 && (snap.modes[1].flags & BSXE_KMS_MODE_FLAG_CURRENT));
	CHECK(f->ops->vblankEnable(f->head, 1) == 0);
	x = bsxe_kms_fb_create(surface_mem, 2880, 1920, 2880 * 4, BSXE_KMS_FORMAT_BGRA, &err);
	r = flipreq(f, x, 2880, 1920);
	CHECK(f->ops->flip(f->head, &r) == 0);
	dbl_vblank(&dbl.dev.crtcs[0]);
	CHECK(f->dones == 1 && dbl.dev.crtcs[0].primary->state->fb == x);
	return x;
}

static void test_rate_change_keeps_plane(void)
{
	struct bsxe_kms_mode_record m;
	struct fbside f = { 0 };
	int surface_mem, commits, checks, fbs, cancels, vblanks;
	struct drm_crtc *a = &dbl.dev.crtcs[0];
	struct drm_framebuffer *x = lrr_lit(&f, &surface_mem);
	uint64_t count = f.last_count;

	for (int k = 0; k < 4; k++) {
		uint32_t index = k % 2 == 0 ? 0 : 1;	/* 60, 120, 60, 120 */

		commits = dbl.commits;
		checks = dbl.checks;
		fbs = dbl.fbs_created;
		cancels = dbl.vbl_cancels;
		CHECK(f.ops->setMode(f.head, snap.epoch, index, &f.memory, 2880 * 4) == 1);
		CHECK(dbl.commits == commits + 1 && dbl.blocking && dbl.checks == checks && dbl.fbs_created == fbs &&
		      dbl.vbl_cancels == cancels);		/* budget: one atomic call */
		CHECK(a->state->mode.clock == 715201 && a->state->mode.htotal == 2980 &&
		      a->state->mode.vtotal == (index ? 2000 : 4000) && a->state->active && a->primary->state->fb == x);
		bsxe_kms_mode_result(0, &m);
		CHECK(m.ret == 0 && m.kept == 1 && m.commits == 1 && m.plan.modeset == 0 && m.mode == (int32_t)index &&
		      m.kept_count == (uint32_t)k + 1 && m.at_ns != 0);
		CHECK(log_has("what=kms-mode slot=0") && log_has("kind=fastset plane=kept commits=1"));
		vblanks = f.vblanks;
		dbl_vblank(a);				/* the chain runs on: one event, count + 1 */
		CHECK(f.vblanks == vblanks + 1 && f.last_count == count + 1);
		count = f.last_count;
		CHECK(snapshot(&f) == 0 && (snap.modes[index].flags & BSXE_KMS_MODE_FLAG_CURRENT) &&
		      !(snap.modes[1 - index].flags & BSXE_KMS_MODE_FLAG_CURRENT));
	}
	/* the current mode again (WindowServer's set at login and wake): no commit, plane kept */
	commits = dbl.commits;
	CHECK(f.ops->setMode(f.head, snap.epoch, 1, &f.memory, 2880 * 4) == 1 && dbl.commits == commits &&
	      a->primary->state->fb == x);
	bsxe_kms_mode_result(0, &m);
	CHECK(m.kept == 1 && m.commits == 0 && log_has("kind=same plane=kept commits=0"));
	/* flips go on at the new rate's head geometry */
	{
		struct BsxeKmsFlip r = flipreq(&f, NULL, 2880, 1920);

		CHECK(f.ops->flip(f.head, &r) == 0);
		dbl_vblank(a);
		CHECK(f.dones == 2 && a->primary->state->fb != x);
	}
	bsxe_kms_fb_put(x);
}

/* B2 fallbacks: Linux refusing the mode-only commit (a change it cannot fastset) is today's path in the same call
 * (refused commit, then the blocking modeset onto the new head buffer, chain restarted; result 0); other memory (a
 * new head buffer) or another size never tries it; a commit error is returned with the head unchanged and the chain
 * running; a version-2 caller gets 0 for a kept plane. */
static void test_rate_change_fallbacks(void)
{
	struct bsxe_kms_mode_record m;
	struct fbside f = { 0 };
	int surface_mem, other_mem, commits, fbs, cancels, vblanks;
	struct drm_crtc *a = &dbl.dev.crtcs[0];
	struct drm_framebuffer *x = lrr_lit(&f, &surface_mem);

	dbl.lrr = false;				/* Linux: needs a modeset */
	commits = dbl.commits;
	fbs = dbl.fbs_created;
	cancels = dbl.vbl_cancels;
	CHECK(f.ops->setMode(f.head, snap.epoch, 0, &f.memory, 2880 * 4) == 0);
	CHECK(dbl.commits == commits + 2 && dbl.fbs_created == fbs + 1 && dbl.vbl_cancels == cancels + 1);
	CHECK(a->state->mode.vtotal == 4000 && a->primary->state->fb != x && a->state->active);
	bsxe_kms_mode_result(0, &m);
	CHECK(m.ret == 0 && m.kept == 0 && m.commits == 2 && m.plan.modeset == 1 && log_has("kind=modeset plane=ram"));
	vblanks = f.vblanks;
	dbl_vblank(a);
	CHECK(f.vblanks == vblanks + 1);		/* restarted on the same CRTC */

	dbl.lrr = true;					/* other memory: today's path, no mode-only try */
	commits = dbl.commits;
	CHECK(f.ops->setMode(f.head, snap.epoch, 1, &other_mem, 2880 * 4) == 0 && dbl.commits == commits + 1);
	bsxe_kms_mode_result(0, &m);
	CHECK(m.kept == 0 && m.commits == 1);

	commits = dbl.commits;				/* a commit error: returned, head as it was */
	dbl.commit_error = -EIO;
	CHECK(f.ops->setMode(f.head, snap.epoch, 0, &other_mem, 2880 * 4) == -EIO && dbl.commits == commits + 1);
	CHECK(a->state->mode.vtotal == 2000 && snapshot(&f) == 0 && (snap.modes[1].flags & BSXE_KMS_MODE_FLAG_CURRENT));
	vblanks = f.vblanks;
	dbl_vblank(a);
	CHECK(f.vblanks == vblanks + 1);
	bsxe_kms_fb_put(x);

	/* version 2: the same kept switch answers 0 */
	memset(&f, 0, sizeof(f));
	setup_lrr(0, true);
	dbl.lrr = true;
	{
		struct BsxeKmsBind b = { .version = 2, .slot = 0, .events = { .ctx = &f, .connect = fb_connect,
					 .vblank = fb_vblank }, .memory = &f.memory, .pitch = 2880 * 4, .dead = fb_dead };

		CHECK(bsxe_kms_bind(&b) == 0);
		f.ops = b.ops;
		f.head = b.head;
	}
	CHECK(snapshot(&f) == 0 && f.ops->setMode(f.head, snap.epoch, 0, &f.memory, 2880 * 4) == 0);
	bsxe_kms_mode_result(0, &m);
	CHECK(m.kept == 1 && dbl.dev.crtcs[0].state->mode.vtotal == 4000);
	{
		struct BsxeKmsBind b = { .version = BSXE_KMS_VERSION + 1, .slot = 1 };

		CHECK(bsxe_kms_bind(&b) == -EINVAL);
	}
}

/* B2 with the switch's vblank late: a flip armed when the rate change comes is latched by the blocking commit
 * (wait_for_dependencies) and its done runs once; no vblank arrives for a while after the switch, then the first
 * one is one event with the next count, and the next flip is accepted. */
static void test_rate_change_vblank_late(void)
{
	struct fbside f = { 0 };
	int surface_mem, err;
	struct drm_crtc *a = &dbl.dev.crtcs[0];
	struct drm_framebuffer *x = lrr_lit(&f, &surface_mem), *y;
	struct BsxeKmsFlip r;
	uint64_t count = f.last_count;

	y = bsxe_kms_fb_create(&surface_mem, 2880, 1920, 2880 * 4, BSXE_KMS_FORMAT_BGRA, &err);
	r = flipreq(&f, y, 2880, 1920);
	CHECK(f.ops->flip(f.head, &r) == 0 && f.dones == 1);
	CHECK(f.ops->setMode(f.head, snap.epoch, 0, &f.memory, 2880 * 4) == 1);
	CHECK(f.dones == 2 && a->primary->state->fb == y && a->state->mode.vtotal == 4000);
	advance_ms(100);				/* no vblank for six 60 Hz periods */
	CHECK(f.vblanks == 1);
	dbl_vblank(a);
	CHECK(f.vblanks == 2 && f.last_count == count + 1);
	r = flipreq(&f, x, 2880, 1920);
	CHECK(f.ops->flip(f.head, &r) == 0);
	dbl_vblank(a);
	CHECK(f.dones == 3 && a->primary->state->fb == x);
	bsxe_kms_fb_put(x);
	bsxe_kms_fb_put(y);
}

/* B3: the claim at 60 Hz (bigsurf-xe-display-hz=60) is one modeset onto the derived 60 Hz (715,201 kHz, vtotal
 * 4000); the first switch to 120 Hz is a kept-plane fastset. With an external sink lit on pipe B, the panel's
 * switches leave pipe B's state and its vblank chain alone. */
static void test_rate_change_from_60_boot_and_second_head(void)
{
	struct bsxe_kms_claim_record c;
	struct bsxe_kms_mode_record m;
	struct fbside f = { 0 }, g = { 0 };
	struct drm_crtc *a = &dbl.dev.crtcs[0], *b = &dbl.dev.crtcs[1];
	struct drm_crtc_state *bs;
	int ext_mem, vblanks;

	setup_lrr(60, true);
	dbl.lrr = true;
	sink(1, true, 4, 3, dp_modes);
	CHECK(bind(&f, 0, true) == 0 && dbl.commits == 1 && dbl.checks == 0);
	bsxe_kms_claim_result(&c);
	CHECK(c.ret == 0 && c.mode == 0 && c.wanted == 0 && c.plan.modeset == 1);
	CHECK(a->state->mode.clock == 715201 && a->state->mode.vtotal == 4000);
	CHECK(snapshot(&f) == 0 && (snap.modes[0].flags & (BSXE_KMS_MODE_FLAG_CURRENT | BSXE_KMS_MODE_FLAG_DEFAULT)) ==
	      (BSXE_KMS_MODE_FLAG_CURRENT | BSXE_KMS_MODE_FLAG_DEFAULT));
	/* the external head lights 1080p on pipe B */
	CHECK(bind(&g, 1, false) == 0 && g.ops->snapshot(g.head, &snap) == 0);
	CHECK(g.ops->setMode(g.head, snap.epoch, (uint32_t)mode_index(1920, 1080, 59000), &ext_mem, 1920 * 4) == 0);
	CHECK(b->state->active && b->state->mode.clock == 148500);
	CHECK(g.ops->vblankEnable(g.head, 1) == 0);
	CHECK(f.ops->snapshot(f.head, &snap) == 0);
	bs = b->state;
	for (int k = 0; k < 3; k++) {
		uint32_t index = k % 2 == 0 ? 1 : 0;	/* 120, 60, 120 */

		vblanks = g.vblanks;
		CHECK(f.ops->setMode(f.head, snap.epoch, index, &f.memory, 2880 * 4) == 1);
		CHECK(a->state->mode.vtotal == (index ? 2000 : 4000) && b->state == bs && b->state->active);
		bsxe_kms_mode_result(0, &m);
		CHECK(m.kept == 1 && m.plan.modeset == 0);
		dbl_vblank(b);
		CHECK(g.vblanks == vblanks + 1);
	}
}

/* #121 B2b, the Surface's s7 state: the panel claimed at 120 Hz on pipe A, an external 5K60 sink lit on pipe B, and
 * the panel's display asleep (DPMS off: crtc-active 0, the report's pp-status 0, cdclk 153600) when `check` of the
 * derived 60 Hz ran. The check asked for an active CRTC, so the wake itself (active_changed) made it a modeset
 * (check-plan modeset 1). Now the check commits the active state setMode would, and is a fastset asleep and awake;
 * the note names the change flags; a check Linux would refuse names the double's mismatch. */
static void test_check_two_heads_asleep(void)
{
	struct fbside f = { 0 }, g = { 0 };
	struct BsxeKmsPlan plan;
	struct drm_crtc *a = &dbl.dev.crtcs[0], *b = &dbl.dev.crtcs[1];
	char why[256];
	int ext_mem, commits;

	setup_lrr(0, true);
	dbl.lrr = true;
	sink(1, true, 4, 3, dp_modes);
	CHECK(bind(&f, 0, true) == 0 && a->state->mode.vtotal == 2000);
	CHECK(bind(&g, 1, false) == 0 && g.ops->snapshot(g.head, &snap) == 0);
	CHECK(g.ops->setMode(g.head, snap.epoch, (uint32_t)mode_index(5120, 2880, 59000), &ext_mem, 5120 * 4) == 0);
	CHECK(b->state->active && b->state->mode.clock == 938250);
	CHECK(f.ops->snapshot(f.head, &snap) == 0);

	commits = dbl.commits;
	CHECK(f.ops->check(f.head, snap.epoch, 0, &plan) == 0 && plan.modeset == 0 && dbl.commits == commits);
	bsxe_kms_why(why, sizeof(why));
	CHECK(strstr(why, "slot=0 req=check rc=0 mode=0 active=0 conn=0 crtcs=1 lrr=-1/-1/-1 miss=none") != NULL);
	CHECK(log_has("what=kms-why slot=0 req=check rc=0 mode=0 active=0"));

	CHECK(f.ops->power(f.head, 0) == 0 && !a->state->active && b->state->active);	/* the display sleeps */
	CHECK(f.ops->check(f.head, snap.epoch, 0, &plan) == 0 && plan.modeset == 0 && !a->state->active);
	bsxe_kms_why(why, sizeof(why));
	CHECK(strstr(why, "active=0 conn=0") != NULL);
	CHECK(f.ops->power(f.head, 1) == 0 && a->state->active);

	dbl.lrr = false;				/* Linux's compare refuses: the note carries its line */
	dbl.fastset_miss = "[CRTC:50:pipe A] fastset requirement not met in hw.adjusted_mode.crtc_vsync_start (expected 1986, found 1987)";
	CHECK(f.ops->check(f.head, snap.epoch, 0, &plan) == 0 && plan.modeset == 1);
	bsxe_kms_why(why, sizeof(why));
	CHECK(strstr(why, "mode=1 active=0 conn=0") && strstr(why, "miss=[CRTC:50:pipe A] fastset requirement"));
	CHECK(log_has("miss=_CRTC:50:pipe_A__fastset_requirement_not_met_in_hw.adjusted_mode.crtc_vsync_start"));
	dbl.fastset_miss = NULL;
}

/* A failed claim refuses the bind (the nub answers kIOReturnError) and leaves the head unbound and unclaimed; the
 * next bind claims again. */
static void test_claim_failure(void)
{
	struct fbside f = { 0 };
	struct bsxe_kms_claim_record c;

	setup(true, false, false);
	dbl.commit_error = -EINVAL;
	CHECK(bind(&f, 0, true) == -EIO);
	bsxe_kms_claim_result(&c);
	CHECK(c.count == 1 && c.ret == -EINVAL);
	CHECK(dbl.dev.crtcs[0].state->dbl_inherited);
	CHECK(bind(&f, 0, true) == 0 && dbl.commits == 2);
	CHECK(!dbl.dev.crtcs[0].state->dbl_inherited);
}

/* G1b: a flip is committed with allow_modeset false. A flip whose state would need a modeset is refused by Linux's
 * core rule with -EINVAL (the caller copies); its done never runs and its event is freed. The next flip that needs
 * none goes through. */
static void test_flip_cannot_modeset(void)
{
	struct fbside f = { 0 };
	struct BsxeKmsFlip r;
	int commits;

	setup(true, false, false);
	bind(&f, 0, true);
	commits = dbl.commits;
	r = flipreq(&f, NULL, 2880, 1920);
	dbl.force_modeset = true;
	CHECK(f.ops->flip(f.head, &r) == -EINVAL);
	CHECK(dbl.commits == commits + 1 && dbl.nonblocking == 1 && dbl.armed[0] == NULL);
	dbl_vblank(&dbl.dev.crtcs[0]);
	CHECK(f.dones == 0 && dbl.fences_freed == 1 && dbl.events_leaked == 0);
	dbl.force_modeset = false;
	CHECK(f.ops->flip(f.head, &r) == 0);
	dbl_vblank(&dbl.dev.crtcs[0]);
	CHECK(f.dones == 1);
}

/* G11: check runs drm_atomic_check_only and reports the plan; nothing is committed, the head keeps its mode. */
static void test_check_commits_nothing(void)
{
	struct fbside f = { 0 };
	struct BsxeKmsPlan plan;
	int commits, checks, i60, i120;

	setup(true, false, false);
	bind(&f, 0, true);
	snapshot(&f);
	i60 = mode_index(2880, 1920, 59000);
	i120 = mode_index(2880, 1920, 119000);
	i60 = i60 == i120 ? 1 : i60;
	commits = dbl.commits;
	checks = dbl.checks;
	CHECK(f.ops->check(f.head, snap.epoch, (uint32_t)i120, &plan) == 0);
	CHECK(plan.portClockKHz == 540000 && plan.lanes == 4 && plan.pipeBpp == 24 && plan.cdclkKHz == 360000 &&
	      plan.modeset == 0 && plan.dsc == 0);		/* the current mode: no change */
	CHECK(f.ops->check(f.head, snap.epoch, (uint32_t)i60, &plan) == 0);
	CHECK(plan.portClockKHz == 270000 && plan.modeset == 1);
	CHECK(dbl.commits == commits && dbl.checks == checks + 2);
	CHECK(dbl.dev.crtcs[0].state->mode.clock == m2880_120.clock);
	CHECK(f.ops->check(f.head, snap.epoch + 1, 0, &plan) == -ESTALE);
	CHECK(f.ops->check(f.head, snap.epoch, snap.modeCount, &plan) == -EINVAL);
	CHECK(bsxe_kms_check_slot(0, (uint32_t)i60, &plan) == 0 && plan.modeset == 1 && dbl.commits == commits);
	CHECK(bsxe_kms_check_slot(2, 0, &plan) == -ENODEV);	/* DP-2 has no sink */
}

/* DPMS off with a flip armed completes it; on with the link BAD: one recommit, and BAD again on the same mode raises
 * `dead` once with no further commit; a successful setMode makes the head live again. */
static void test_power_link_bad_dead(void)
{
	struct fbside f = { 0 };
	struct BsxeKmsFlip r;
	int commits;

	setup(true, false, false);
	bind(&f, 0, true);
	r = flipreq(&f, NULL, 2880, 1920);
	CHECK(f.ops->flip(f.head, &r) == 0);
	CHECK(f.ops->power(f.head, 0) == 0 && f.dones == 1);
	CHECK(f.ops->power(f.head, 1) == 0);
	commits = dbl.commits;
	dbl.dev.connectors[0].state->link_status = DRM_LINK_STATUS_BAD;
	dbl.client->funcs->hotplug(dbl.client);
	CHECK(dbl.commits == commits + 1 && f.deads == 0);
	dbl.dev.connectors[0].state->link_status = DRM_LINK_STATUS_BAD;
	dbl.client->funcs->hotplug(dbl.client);
	CHECK(dbl.commits == commits + 1 && f.deads == 1 && f.last_dead == BSXE_KMS_DEAD_LINK);
	dbl.client->funcs->hotplug(dbl.client);
	CHECK(dbl.commits == commits + 1 && f.deads == 1);
	snapshot(&f);
	CHECK(f.ops->setMode(f.head, snap.epoch, 0, &f.memory, 2880 * 4) == 0);
	dbl.dev.connectors[0].state->link_status = DRM_LINK_STATUS_BAD;
	dbl.client->funcs->hotplug(dbl.client);
	CHECK(dbl.commits == commits + 3 && f.deads == 1);		/* setMode, then one recommit: live */
}

/* #45 G1/G7: DPMS off is a request the head keeps: the display sample sees it, a setMode meanwhile commits the mode
 * with the CRTC inactive and starts no vblank, a flip is refused; a wake whose commit fails stays wanted on, a failed
 * off is no request, and unbind drops it. */
static void test_dpms_off_request(void)
{
	struct fbside f = { 0 };
	struct drm_crtc *a;
	struct BsxeKmsFlip r;
	int i;

	setup(true, false, false);
	a = &dbl.dev.crtcs[0];
	bind(&f, 0, true);
	CHECK(f.ops->vblankEnable(f.head, 1) == 0 && a->vbl_refs == 2);
	CHECK(!bsxe_kms_dpms_off(a));
	CHECK(f.ops->power(f.head, 0) == 0 && !a->state->active && bsxe_kms_dpms_off(a) && a->vbl_refs == 0);
	snapshot(&f);
	i = mode_index(2880, 1920, 59000);
	i = snap.modes[i].refreshMilliHz == 60000 ? i : 1;
	CHECK(f.ops->setMode(f.head, snap.epoch, (uint32_t)i, &f.memory, 2880 * 4) == 0);
	CHECK(a->state->enable && !a->state->active && a->state->mode.clock == 355501 && a->vbl_refs == 0);
	r = flipreq(&f, NULL, 2880, 1920);
	CHECK(f.ops->flip(f.head, &r) == -ENODEV);
	dbl.commit_error = -ETIMEDOUT;
	CHECK(f.ops->power(f.head, 1) == -ETIMEDOUT && !a->state->active && !bsxe_kms_dpms_off(a));
	CHECK(f.ops->power(f.head, 1) == 0 && a->state->active && a->state->mode.clock == 355501 && a->vbl_refs == 2);
	dbl.commit_error = -EIO;
	CHECK(f.ops->power(f.head, 0) == -EIO && a->state->active && !bsxe_kms_dpms_off(a));
	CHECK(f.ops->power(f.head, 0) == 0 && bsxe_kms_dpms_off(a));
	bsxe_kms_unbind(f.head);
	CHECK(!bsxe_kms_dpms_off(a));
}

/* #290: the operator's failed wake fails the next power-on request once, without a commit: the CRTC stays inactive
 * while the request is on (the dark timer's dark panel), and the wake after it commits. Only slot 0 is armed. */
static void test_fail_wake_once(void)
{
	struct fbside f = { 0 };
	struct drm_crtc *a;
	int commits;

	setup(true, false, false);
	a = &dbl.dev.crtcs[0];
	bind(&f, 0, true);
	CHECK(f.ops->power(f.head, 0) == 0 && !a->state->active && bsxe_kms_dpms_off(a));
	CHECK(bsxe_kms_fail_wake_slot(BSXE_KMS_SLOTS) == -EINVAL);
	CHECK(bsxe_kms_fail_wake_slot(0) == 0);
	commits = dbl.commits;
	CHECK(f.ops->power(f.head, 0) == 0 && dbl.commits == commits + 1);	/* an off is not a wake */
	commits = dbl.commits;
	CHECK(f.ops->power(f.head, 1) == -ETIMEDOUT && dbl.commits == commits);
	CHECK(a->state->enable && !a->state->active && !bsxe_kms_dpms_off(a));
	CHECK(f.ops->power(f.head, 1) == 0 && dbl.commits == commits + 1 && a->state->active);
	CHECK(bsxe_kms_fail_wake_slot(0) == 0);
	bsxe_kms_unbind(f.head);
	bind(&f, 0, true);
	CHECK(f.ops->power(f.head, 0) == 0 && f.ops->power(f.head, 1) == 0 && a->state->active);	/* unbind disarms */
	bsxe_kms_unbind(f.head);
}

/* Runtime standby (#1041), bsxe_kms_standby_enter/_exit on a bound, lit internal panel. The standby's off is the
 * power op's commit and leaves the bridge running: a flip, a mode set and a vblank wish return at once (no wait is
 * counted), the dark timer's guard reads the head as asked off, and the exit relights with one commit and times the
 * first flip. A system suspend that owns the bridge refuses both calls and changes nothing. */
static void test_standby_off_and_back(void)
{
	struct fbside f = { 0 };
	struct bsxe_kms_standby_call call;
	struct bsxe_kms_standby_record rec;
	struct BsxeKmsFlip r;
	struct drm_crtc *a;
	int commits, waits, i;

	setup(true, false, false);
	a = &dbl.dev.crtcs[0];
	bind(&f, 0, true);
	CHECK(f.ops->vblankEnable(f.head, 1) == 0 && a->vbl_refs == 2);
	commits = dbl.commits;
	waits = dbl.waits;
	CHECK(bsxe_kms_standby_enter(&call) == 0 && call.changed == 1 && call.held == 1 && call.recovery_rc == 0);
	CHECK(dbl.commits == commits + 1 && !a->state->active && a->state->enable && bsxe_kms_dpms_off(a));
	CHECK(a->vbl_refs == 0);
	/* the framebuffer's ops while the standby holds the head: none waits, none lights the panel */
	r = flipreq(&f, NULL, 2880, 1920);
	CHECK(f.ops->flip(f.head, &r) == -ENODEV);
	snapshot(&f);
	i = mode_index(2880, 1920, 59000);
	i = snap.modes[i].refreshMilliHz == 60000 ? i : 1;
	CHECK(f.ops->setMode(f.head, snap.epoch, (uint32_t)i, &f.memory, 2880 * 4) == 0);
	CHECK(a->state->enable && !a->state->active);
	CHECK(f.ops->vblankEnable(f.head, 1) == -ENODEV);	/* no chain on a dark CRTC; the wish is kept for the relight */
	CHECK(dbl.waits == waits);
	CHECK(bsxe_kms_standby_enter(&call) == 0 && call.changed == 0 && call.held == 1);	/* nothing lit is left */

	/* the system suspend owns the bridge: the exit is refused and the hold stays for the retry */
	CHECK(bsxe_kms_pm_suspend() == 0);
	commits = dbl.commits;
	CHECK(bsxe_kms_standby_exit(&call) == -EBUSY && call.held == 1 && dbl.commits == commits);
	CHECK(bsxe_kms_standby_enter(&call) == -EBUSY);
	bsxe_kms_pm_resume();	/* Linux restored the saved state: the CRTC inactive */
	CHECK(!a->state->active && bsxe_kms_dpms_off(a));

	commits = dbl.commits;
	CHECK(bsxe_kms_standby_exit(&call) == 0 && call.changed == 1 && call.held == 0);
	CHECK(dbl.commits == commits + 1 && a->state->active && !bsxe_kms_dpms_off(a) && a->vbl_refs == 2);
	dbl.now_ns += 7000000;	/* the first flip enters 7 ms after the relight */
	r = flipreq(&f, NULL, 2880, 1920);
	CHECK(f.ops->flip(f.head, &r) == 0);
	bsxe_kms_standby_result(&rec);
	CHECK(rec.enters == 2 && rec.exits == 1 && rec.heads_on == 1 && rec.held == 0 && rec.exit_rc == 0);
	CHECK(rec.first_flip == 1 && rec.first_flip_rc == 0 && rec.first_flip_us == 7000 && rec.fb_ended == 0);
	CHECK(bsxe_kms_standby_exit(&call) == 0 && call.changed == 0 && call.held == 0);	/* nothing is owed */
	dbl_vblank(a);
	bsxe_kms_unbind(f.head);
}

/* The panel refuses the standby's commits: the link training or the panel-power sequence times out, which the
 * commit returns as -ETIMEDOUT. A refused off leaves the panel lit with no hold. A refused relight keeps the hold
 * with the power request on (the dark timer's guard reads the head as wanted), and the next exit lights it. */
static void test_standby_commit_faults(void)
{
	struct fbside f = { 0 };
	struct bsxe_kms_standby_call call;
	struct drm_crtc *a;

	setup(true, false, false);
	a = &dbl.dev.crtcs[0];
	bind(&f, 0, true);
	dbl.commit_error = -ETIMEDOUT;
	CHECK(bsxe_kms_standby_enter(&call) == -ETIMEDOUT && call.changed == 0 && call.held == 0);
	CHECK(a->state->active && !bsxe_kms_dpms_off(a));

	CHECK(bsxe_kms_standby_enter(&call) == 0 && call.held == 1 && !a->state->active);
	dbl.commit_error = -ETIMEDOUT;
	CHECK(bsxe_kms_standby_exit(&call) == -ETIMEDOUT && call.changed == 0 && call.held == 1);
	CHECK(!a->state->active && !bsxe_kms_dpms_off(a));
	CHECK(bsxe_kms_standby_exit(&call) == 0 && call.changed == 1 && call.held == 0 && a->state->active);
	bsxe_kms_unbind(f.head);
}

/* Two lit heads, and the second refuses its off after the first went dark. The rollback relights the first; when
 * that relight is refused too, the first head stays dark with its hold, so the caller still owes the exit that
 * lights it. */
static void test_standby_partial_off(void)
{
	struct fbside f = { 0 }, g = { 0 };
	struct bsxe_kms_standby_call call;
	struct drm_crtc *a = &dbl.dev.crtcs[0], *b = &dbl.dev.crtcs[1];
	int ext_mem;

	setup_lrr(0, true);
	dbl.lrr = true;
	sink(1, true, 4, 3, dp_modes);
	CHECK(bind(&f, 0, true) == 0);
	CHECK(bind(&g, 1, false) == 0 && g.ops->snapshot(g.head, &snap) == 0);
	CHECK(g.ops->setMode(g.head, snap.epoch, (uint32_t)mode_index(5120, 2880, 59000), &ext_mem, 5120 * 4) == 0);
	CHECK(a->state->active && b->state->active);
	dbl.commit_error_skip = 1;	/* the first head's off commits; the second head's is refused */
	dbl.commit_error = -EIO;
	CHECK(bsxe_kms_standby_enter(&call) == -EIO && call.changed == 1 && call.held == 0 && call.recovery_rc == 0);
	CHECK(a->state->active && b->state->active && !bsxe_kms_dpms_off(a));

	dbl.commit_error_skip = 1;
	dbl.commit_error = -EIO;
	dbl.commit_error_more = 1;	/* the second head's off, then the first head's relight */
	CHECK(bsxe_kms_standby_enter(&call) == -EIO && call.held == 1 && call.recovery_rc == -EIO);
	CHECK(!a->state->active && b->state->active && !bsxe_kms_dpms_off(a));
	CHECK(bsxe_kms_standby_exit(&call) == 0 && call.changed == 1 && call.held == 0 && a->state->active);
	bsxe_kms_unbind(g.head);
	bsxe_kms_unbind(f.head);
}

/* The framebuffer's own power requests while the standby holds the head are the newer wish, as a Linux
 * compositor's DPMS request is: its on lights the panel and its off keeps it, and the standby's exit undoes
 * neither. An unbind during the hold lights the panel first, since nothing can light it afterwards. */
static void test_standby_framebuffer_requests(void)
{
	struct fbside f = { 0 };
	struct bsxe_kms_standby_call call;
	struct bsxe_kms_standby_record rec;
	struct drm_crtc *a;
	int commits;

	setup(true, false, false);
	a = &dbl.dev.crtcs[0];
	bind(&f, 0, true);
	CHECK(bsxe_kms_standby_enter(&call) == 0 && call.held == 1);
	CHECK(f.ops->power(f.head, 1) == 0 && a->state->active && !bsxe_kms_dpms_off(a));
	commits = dbl.commits;
	CHECK(bsxe_kms_standby_exit(&call) == 0 && call.changed == 0 && call.held == 0 && dbl.commits == commits);

	CHECK(bsxe_kms_standby_enter(&call) == 0 && call.held == 1);
	CHECK(f.ops->power(f.head, 0) == 0 && !a->state->active && bsxe_kms_dpms_off(a));
	commits = dbl.commits;
	CHECK(bsxe_kms_standby_exit(&call) == 0 && call.changed == 0 && dbl.commits == commits);
	CHECK(!a->state->active && bsxe_kms_dpms_off(a));	/* the display sleep the framebuffer asked for stays */
	CHECK(f.ops->power(f.head, 1) == 0 && a->state->active);

	CHECK(bsxe_kms_standby_enter(&call) == 0 && call.held == 1 && !a->state->active);
	bsxe_kms_unbind(f.head);
	CHECK(a->state->active && !bsxe_kms_dpms_off(a));
	CHECK(bsxe_kms_standby_exit(&call) == 0 && call.changed == 0 && call.held == 0);
	bsxe_kms_standby_result(&rec);
	CHECK(rec.fb_ended == 3);
}

/* macOS display sleep through the framebuffer's power op (bsxe_kms_op_power): the two edges the standby's watcher
 * is told, and bsxe_kms_standby_asleep, which the standby's entry asks before it lets the GT idle. The watcher
 * stands in for BigSurfPower's; it records each edge with the commit count at the call, which shows that the awake
 * edge precedes the relight's commit. The faults are the panel refusing a commit: the panel-power sequence timing
 * out at the off and link training timing out at the wake (-ETIMEDOUT). */
static struct {
	uint32_t n, asleep[8];
	int commits[8];
} sleep_edges;

static void sleep_edge(uint32_t asleep)
{
	if (sleep_edges.n < 8) {
		sleep_edges.asleep[sleep_edges.n] = asleep;
		sleep_edges.commits[sleep_edges.n] = dbl.commits;
	}
	sleep_edges.n++;
}

static void test_display_sleep_edges(void)
{
	struct fbside f = { 0 };
	struct bsxe_kms_standby_call call;
	struct bsxe_kms_standby_record rec;
	struct bsxe_kms_sleep_record sleep;
	struct BsxeKmsFlip r;
	struct drm_crtc *a;
	int commits;

	setup(true, false, false);
	memset(&sleep_edges, 0, sizeof(sleep_edges));
	a = &dbl.dev.crtcs[0];
	bind(&f, 0, true);
	bsxe_kms_sleep_watch(sleep_edge);
	CHECK(bsxe_kms_standby_asleep() == 0);	/* lit */

	/* the off commit is refused: the panel stays lit, macOS's sleep reached no head, no edge */
	dbl.commit_error = -ETIMEDOUT;
	CHECK(f.ops->power(f.head, 0) == -ETIMEDOUT && a->state->active && sleep_edges.n == 0);
	CHECK(bsxe_kms_standby_asleep() == 0);

	/* sleep: one edge after the commit; the standby's entry finds the head asleep and nothing to turn off */
	commits = dbl.commits;
	CHECK(f.ops->power(f.head, 0) == 0 && !a->state->active && bsxe_kms_dpms_off(a));
	CHECK(sleep_edges.n == 1 && sleep_edges.asleep[0] == 1 && sleep_edges.commits[0] == commits + 1);
	CHECK(bsxe_kms_standby_asleep() == 1);
	CHECK(bsxe_kms_standby_enter(&call) == 0 && call.changed == 0 && call.held == 0 && dbl.commits == commits + 1);
	CHECK(f.ops->power(f.head, 0) == 0 && sleep_edges.n == 1);	/* a repeated off is no second edge */
	bsxe_kms_sleep_result(&sleep);
	CHECK(sleep.asleep == 1 && sleep.sleeps == 1 && sleep.wakes == 0);

	/* wake: the edge comes before the relight's commit; the first flip after it is recorded */
	commits = dbl.commits;
	dbl.now_ns += 400000000;
	CHECK(f.ops->power(f.head, 1) == 0 && a->state->active && !bsxe_kms_dpms_off(a));
	CHECK(sleep_edges.n == 2 && sleep_edges.asleep[1] == 0 && sleep_edges.commits[1] == commits);
	CHECK(dbl.commits == commits + 1 && bsxe_kms_standby_asleep() == 0);
	CHECK(bsxe_kms_standby_exit(&call) == 0 && call.changed == 0 && call.held == 0 && dbl.commits == commits + 1);
	dbl.now_ns += 9000000;	/* the first flip enters 9 ms after the relight */
	r = flipreq(&f, NULL, 2880, 1920);
	CHECK(f.ops->flip(f.head, &r) == 0);
	bsxe_kms_standby_result(&rec);
	CHECK(rec.first_flip == 1 && rec.first_flip_rc == 0 && rec.first_flip_us == 9000);
	bsxe_kms_sleep_result(&sleep);
	CHECK(sleep.asleep == 0 && sleep.sleeps == 1 && sleep.wakes == 1 && sleep.wake_rc == 0);
	CHECK(f.ops->power(f.head, 1) == 0 && sleep_edges.n == 2);	/* a power-on while awake is no edge */
	dbl_vblank(a);

	/* link training times out at the wake: the edge was told, the request is on (the dark timer's guard), and
	 * the head is neither lit nor asleep */
	CHECK(f.ops->power(f.head, 0) == 0 && sleep_edges.n == 3 && sleep_edges.asleep[2] == 1);
	dbl.commit_error = -ETIMEDOUT;
	CHECK(f.ops->power(f.head, 1) == -ETIMEDOUT && !a->state->active && !bsxe_kms_dpms_off(a));
	CHECK(sleep_edges.n == 4 && sleep_edges.asleep[3] == 0 && bsxe_kms_standby_asleep() == 0);
	bsxe_kms_sleep_result(&sleep);
	CHECK(sleep.asleep == 0 && sleep.wakes == 2 && sleep.wake_rc == -ETIMEDOUT);
	CHECK(f.ops->power(f.head, 1) == 0 && a->state->active && sleep_edges.n == 4);

	/* macOS sleeps the display while the standby holds the head: the hold ends, the head is the framebuffer's
	 * and asleep, and the standby's exit relights nothing */
	CHECK(bsxe_kms_standby_enter(&call) == 0 && call.held == 1 && bsxe_kms_standby_asleep() == 0);
	CHECK(f.ops->power(f.head, 0) == 0 && sleep_edges.n == 5 && sleep_edges.asleep[4] == 1);
	CHECK(bsxe_kms_standby_asleep() == 1);
	CHECK(bsxe_kms_standby_exit(&call) == 0 && call.changed == 0 && call.held == 0 && !a->state->active);

	/* the device leaves during the sleep: the watcher is told it is over */
	bsxe_kms_client_unregister(&bsxe_kms.client);
	CHECK(sleep_edges.n == 6 && sleep_edges.asleep[5] == 0);
	CHECK(f.ops->power(f.head, 1) == -ENODEV && sleep_edges.n == 6);
	bsxe_kms_unbind(f.head);
}

/* Two bound heads: the display is asleep only when the last one's framebuffer turned it off, and the first power-on
 * is the wake. */
static void test_display_sleep_two_heads(void)
{
	struct fbside f = { 0 }, g = { 0 };
	struct drm_crtc *a = &dbl.dev.crtcs[0], *b = &dbl.dev.crtcs[1];
	int ext_mem;

	setup_lrr(0, true);
	memset(&sleep_edges, 0, sizeof(sleep_edges));
	dbl.lrr = true;
	sink(1, true, 4, 3, dp_modes);
	CHECK(bind(&f, 0, true) == 0);
	CHECK(bind(&g, 1, false) == 0 && g.ops->snapshot(g.head, &snap) == 0);
	CHECK(g.ops->setMode(g.head, snap.epoch, (uint32_t)mode_index(5120, 2880, 59000), &ext_mem, 5120 * 4) == 0);
	CHECK(a->state->active && b->state->active);
	bsxe_kms_sleep_watch(sleep_edge);
	CHECK(f.ops->power(f.head, 0) == 0 && sleep_edges.n == 0 && bsxe_kms_standby_asleep() == 0);
	CHECK(g.ops->power(g.head, 0) == 0 && sleep_edges.n == 1 && sleep_edges.asleep[0] == 1);
	CHECK(bsxe_kms_standby_asleep() == 2);
	CHECK(g.ops->power(g.head, 1) == 0 && sleep_edges.n == 2 && sleep_edges.asleep[1] == 0);
	CHECK(bsxe_kms_standby_asleep() == 0);	/* one head lit: not asleep */
	CHECK(f.ops->power(f.head, 1) == 0 && sleep_edges.n == 2 && a->state->active && b->state->active);
	bsxe_kms_unbind(g.head);
	bsxe_kms_unbind(f.head);
}

/* Stage 0 before nmx_port_start runs NullMoth's SX_SYSINITs (#1041): bsxe_kms_sleep_watch stores the watcher without
 * taking an uninitialised DEFINE_MUTEX, and bsxe_kms_start keeps it so the edges arrive once KMS binds. */
static void test_display_sleep_watch_before_stage1(void)
{
	struct fbside f = { 0 };
	struct drm_crtc *a = &dbl.dev.crtcs[0];

	setup(true, false, false);
	memset(&sleep_edges, 0, sizeof(sleep_edges));
	dbl.before_stage1 = true;
	bsxe_kms_sleep_watch(sleep_edge);
	dbl.before_stage1 = false;
	CHECK(bind(&f, 0, true) == 0 && a->state->active);
	CHECK(f.ops->power(f.head, 0) == 0 && sleep_edges.n == 1 && sleep_edges.asleep[0] == 1);
	CHECK(f.ops->power(f.head, 1) == 0 && sleep_edges.n == 2 && sleep_edges.asleep[1] == 0);
	bsxe_kms_unbind(f.head);
}

/* Dark sampler DC6 wake guard (#1041): bsxe_kms_dark_expected reads RAM state without touching registers or pps_lock,
 * returning 1 only when the bridge is started and active and no head or CRTC wants scanout on, while returning 0
 * before stage 1, before bind, while lit, while suspended, or after a refused framebuffer or standby wake commit. */
static void test_dark_expected(void)
{
	struct fbside f = { 0 }, g = { 0 };
	struct bsxe_kms_standby_call call;
	struct drm_crtc *a, *b;
	int ext_mem, sleeps;

	setup_lrr(0, true);
	dbl.lrr = true;
	sink(1, true, 4, 3, dp_modes);
	a = &dbl.dev.crtcs[0];
	b = &dbl.dev.crtcs[1];

	dbl.before_stage1 = true;
	CHECK(bsxe_kms_dark_expected() == 0);	/* stage 0: touches no SX_SYSINIT mutex */
	dbl.before_stage1 = false;
	CHECK(bsxe_kms_dark_expected() == 0);	/* before bsxe_kms_start: GOP pipe A is still unclaimed */

	CHECK(bind(&f, 0, true) == 0 && a->state->active);
	CHECK(bsxe_kms_dark_expected() == 0);	/* lit */

	sleeps = dbl.sleeps;
	CHECK(f.ops->power(f.head, 0) == 0 && !a->state->active);
	CHECK(bsxe_kms_dark_expected() == 1 && dbl.sleeps == sleeps);	/* framebuffer DPMS off: dark expected */

	dbl.commit_error = -ETIMEDOUT;
	CHECK(f.ops->power(f.head, 1) == -ETIMEDOUT && !a->state->active && !bsxe_kms_dpms_off(a));
	CHECK(bsxe_kms_dark_expected() == 0);	/* refused wake: crtc_wanted is 1, dark timer must sample */
	CHECK(f.ops->power(f.head, 1) == 0 && a->state->active && bsxe_kms_dark_expected() == 0);

	CHECK(bsxe_kms_standby_enter(&call) == 0 && call.held == 1 && !a->state->active);
	CHECK(bsxe_kms_dark_expected() == 1);	/* runtime standby hold: dark expected */
	CHECK(bsxe_kms_pm_suspend() == 0 && bsxe_kms_dark_expected() == 0);
	bsxe_kms_pm_resume();
	CHECK(!a->state->active && bsxe_kms_dark_expected() == 1);

	dbl.commit_error = -ETIMEDOUT;
	CHECK(bsxe_kms_standby_exit(&call) == -ETIMEDOUT && call.held == 1 && !a->state->active);
	CHECK(bsxe_kms_dark_expected() == 0);	/* refused standby relight: dark timer must sample */
	CHECK(bsxe_kms_standby_exit(&call) == 0 && a->state->active && bsxe_kms_dark_expected() == 0);

	/* Second head lit while internal panel sleeps: DC_OFF is held by the lit external pipe, not dark expected. */
	CHECK(bind(&g, 1, false) == 0 && g.ops->snapshot(g.head, &snap) == 0);
	CHECK(g.ops->setMode(g.head, snap.epoch, (uint32_t)mode_index(5120, 2880, 59000), &ext_mem, 5120 * 4) == 0);
	CHECK(f.ops->power(f.head, 0) == 0 && !a->state->active && b->state->active);
	CHECK(bsxe_kms_dark_expected() == 0);
	CHECK(g.ops->power(g.head, 0) == 0 && !b->state->active);
	CHECK(bsxe_kms_dark_expected() == 1);
	bsxe_kms_unbind(g.head);
	CHECK(bsxe_kms_dark_expected() == 0);	/* unbind clears power_off so an inactive CRTC stays guarded */
	bsxe_kms_unbind(f.head);
}

/* bsxe_kms_standby_exit's relight and the frame the plane shows after it. WindowServer keeps presenting while the
 * standby holds the panel dark: each flip to a surface is refused, BigSurfAccel copies the frame into the head
 * buffer and asks for a flip without a pin, which is refused as well. The relight's one commit then puts the head
 * buffer on the plane. With nothing presented during the hold, or only a surface flip refused, the plane keeps its
 * surface. A relight Linux refuses with the head buffer (a plane check failure, -EINVAL) runs once more without it
 * and lights the panel on the surface. */
static void test_standby_relight_frame(void)
{
	struct fbside f = { 0 };
	struct bsxe_kms_standby_call call;
	struct bsxe_kms_standby_record rec;
	struct drm_framebuffer *x, *ram;
	struct BsxeKmsFlip r;
	struct drm_crtc *a;
	int surface_mem, commits, err;

	setup(true, false, false);
	a = &dbl.dev.crtcs[0];
	bind(&f, 0, true);
	r = flipreq(&f, NULL, 2880, 1920);
	CHECK(f.ops->flip(f.head, &r) == 0);
	dbl_vblank(a);
	ram = a->primary->state->fb;	/* the head buffer */
	x = bsxe_kms_fb_create(&surface_mem, 2880, 1920, 2880 * 4, BSXE_KMS_FORMAT_BGRA, &err);
	r = flipreq(&f, x, 2880, 1920);
	CHECK(f.ops->flip(f.head, &r) == 0);
	dbl_vblank(a);
	CHECK(ram && x && ram != x && a->primary->state->fb == x);

	/* nothing presented while dark: the surface is still the newest frame */
	CHECK(bsxe_kms_standby_enter(&call) == 0 && call.held == 1 && !a->state->active);
	commits = dbl.commits;
	CHECK(bsxe_kms_standby_exit(&call) == 0 && call.changed == 1 && dbl.commits == commits + 1);
	bsxe_kms_standby_result(&rec);
	CHECK(a->state->active && a->primary->state->fb == x && rec.relight_fb == 0 && rec.relight_fb_rc == 0);

	/* a surface flip refused and no copy after it (BigSurfAccel's copy failed): the head buffer holds no frame */
	CHECK(bsxe_kms_standby_enter(&call) == 0 && call.held == 1);
	r = flipreq(&f, x, 2880, 1920);
	CHECK(f.ops->flip(f.head, &r) == -ENODEV);
	CHECK(bsxe_kms_standby_exit(&call) == 0 && a->state->active && a->primary->state->fb == x);
	bsxe_kms_standby_result(&rec);
	CHECK(rec.relight_fb == 0 && rec.relight_fb_rc == 0);

	/* a frame presented while dark: refused on its surface, copied, refused on the head buffer */
	CHECK(bsxe_kms_standby_enter(&call) == 0 && call.held == 1);
	r = flipreq(&f, x, 2880, 1920);
	CHECK(f.ops->flip(f.head, &r) == -ENODEV);
	r = flipreq(&f, NULL, 2880, 1920);
	CHECK(f.ops->flip(f.head, &r) == -ENODEV && a->primary->state->fb == x);
	commits = dbl.commits;
	CHECK(bsxe_kms_standby_exit(&call) == 0 && call.changed == 1 && call.held == 0 && dbl.commits == commits + 1);
	bsxe_kms_standby_result(&rec);
	CHECK(a->state->active && a->primary->state->fb == ram && rec.relight_fb == 1 && rec.relight_fb_rc == 0);

	/* the same, and Linux refuses the commit that carries the head buffer */
	r = flipreq(&f, x, 2880, 1920);
	CHECK(f.ops->flip(f.head, &r) == 0);
	dbl_vblank(a);
	CHECK(a->primary->state->fb == x);
	CHECK(bsxe_kms_standby_enter(&call) == 0 && call.held == 1);
	r = flipreq(&f, NULL, 2880, 1920);
	CHECK(f.ops->flip(f.head, &r) == -ENODEV);
	dbl.commit_error = -EINVAL;
	commits = dbl.commits;
	CHECK(bsxe_kms_standby_exit(&call) == 0 && call.changed == 1 && call.held == 0 && dbl.commits == commits + 2);
	bsxe_kms_standby_result(&rec);
	CHECK(a->state->active && a->primary->state->fb == x && rec.relight_fb == 0 && rec.relight_fb_rc == -EINVAL);

	/* a refused head-buffer flip belongs to its own hold: the framebuffer ends this one, the next presents nothing */
	CHECK(bsxe_kms_standby_enter(&call) == 0 && call.held == 1);
	r = flipreq(&f, NULL, 2880, 1920);
	CHECK(f.ops->flip(f.head, &r) == -ENODEV);
	CHECK(f.ops->power(f.head, 1) == 0 && a->state->active && a->primary->state->fb == x);
	CHECK(bsxe_kms_standby_enter(&call) == 0 && call.held == 1);
	CHECK(bsxe_kms_standby_exit(&call) == 0 && call.changed == 1 && a->primary->state->fb == x);
	bsxe_kms_standby_result(&rec);
	CHECK(rec.relight_fb == 0 && rec.relight_fb_rc == 0);
	dbl_vblank(a);
	bsxe_kms_unbind(f.head);
	bsxe_kms_fb_put(x);
}

/* A recommit that fails is dead at once. */
static void test_recommit_failure_dead(void)
{
	struct fbside f = { 0 };

	setup(true, false, false);
	bind(&f, 0, true);
	dbl.dev.connectors[0].state->link_status = DRM_LINK_STATUS_BAD;
	dbl.commit_error = -EIO;
	dbl.client->funcs->hotplug(dbl.client);
	CHECK(f.deads == 1 && f.last_dead == BSXE_KMS_DEAD_LINK);
}

static void test_backlight_info(void)
{
	struct fbside p = { 0 }, f = { 0 };
	struct BsxeKmsBacklight b;

	setup(true, true, false);
	bind(&p, 0, true);
	bind(&f, 1, false);
	CHECK(p.ops->backlightInfo(p.head, &b) == 0 && b.level == dbl_backlight_level && b.max == 1000 && b.enabled == 1 &&
	      b.kind == BSXE_KMS_BACKLIGHT_PWM);
	CHECK(f.ops->backlightInfo(f.head, &b) == -ENODEV);
}

/* #118: slot 0's committed flips one by one, oldest first; the ring keeps the newest BSXE_KMS_FLIP_SAMPLES, and a
 * refused flip is no sample. */
static void test_flip_samples(void)
{
	static struct bsxe_kms_flip_sample s[BSXE_KMS_FLIP_SAMPLES];
	struct fbside f = { 0 };
	struct BsxeKmsFlip r;
	uint64_t recorded;
	uint32_t i, n;

	setup(true, false, false);
	CHECK(bsxe_kms_flip_samples(s, BSXE_KMS_FLIP_SAMPLES, &recorded) == 0 && recorded == 0);
	bind(&f, 0, true);
	r = flipreq(&f, NULL, 2880, 1920);
	for (i = 0; i < BSXE_KMS_FLIP_SAMPLES + 3; i++) {
		CHECK(f.ops->flip(f.head, &r) == 0);
		dbl_vblank(&dbl.dev.crtcs[0]);
	}
	r = flipreq(&f, NULL, 1920, 1080);
	CHECK(f.ops->flip(f.head, &r) == -EINVAL);
	n = bsxe_kms_flip_samples(s, BSXE_KMS_FLIP_SAMPLES, &recorded);
	CHECK(n == BSXE_KMS_FLIP_SAMPLES && recorded == BSXE_KMS_FLIP_SAMPLES + 3);
	CHECK(s[0].seq == 4 && s[n - 1].seq == BSXE_KMS_FLIP_SAMPLES + 3 && s[1].tick > s[0].tick);
	n = bsxe_kms_flip_samples(s, 2, &recorded);
	CHECK(n == 2 && s[0].seq == BSXE_KMS_FLIP_SAMPLES + 2 && s[1].seq == BSXE_KMS_FLIP_SAMPLES + 3);
}

/* #702: the check part of a flip split at the marks E-KMS-MARK puts in intel_atomic_check, the bridge's fill mark
 * and intel_atomic_commit's mark 0. The rule stands in for intel_atomic_check: it spends time between the marks a
 * flip's check passes, one step 3.1 ms (slow), and leaves the global mark out (that step counts 0). The steps add up
 * to the check part; a flip whose check fires no mark adds nothing to any step. */
static int split_marks;
static int split_rule(struct drm_atomic_state *state)
{
	static const struct { int mark; long us; } at[] = {
		{ BSXE_KMS_MARK_CHECK_ENTER, 20 }, { BSXE_KMS_MARK_CHECK_MODESET, 30 }, { BSXE_KMS_MARK_CHECK_PLANES, 3100 },
		{ BSXE_KMS_MARK_CHECK_CRTCS, 40 }, { BSXE_KMS_MARK_CHECK_DONE, 5 }, { BSXE_KMS_MARK_COMMIT, 7 },
	};
	unsigned i;

	for (i = 0; split_marks && i < sizeof(at) / sizeof(at[0]); i++) {
		dbl.now_ns += (ktime_t)at[i].us * 1000;
		bsxe_kms_mark(at[i].mark);
	}
	return linux_modeset_rule(state);
}

static void test_flip_check_split(void)
{
	struct bsxe_kms_flip_record fr;
	struct fbside f = { 0 };
	struct BsxeKmsFlip r;
	uint64_t sum = 0;
	int i;

	setup(true, false, false);
	bind(&f, 0, true);
	dbl.modeset_rule = split_rule;
	split_marks = 1;
	r = flipreq(&f, NULL, 2880, 1920);
	CHECK(f.ops->flip(f.head, &r) == 0);
	dbl_vblank(&dbl.dev.crtcs[0]);
	split_marks = 0;
	CHECK(f.ops->flip(f.head, &r) == 0);
	dbl_vblank(&dbl.dev.crtcs[0]);
	bsxe_kms_flip_result(0, &fr);
	CHECK(fr.count == 2);
	CHECK(fr.check_us[BSXE_KMS_CHECK_FILL] == 0 && fr.check_us[BSXE_KMS_CHECK_CORE] == 20 &&
	      fr.check_us[BSXE_KMS_CHECK_MODESET] == 30 && fr.check_us[BSXE_KMS_CHECK_PLANES] == 3100 &&
	      fr.check_us[BSXE_KMS_CHECK_GLOBAL] == 0 && fr.check_us[BSXE_KMS_CHECK_CRTCS] == 40 &&
	      fr.check_us[BSXE_KMS_CHECK_TAIL] == 5 && fr.check_us[BSXE_KMS_CHECK_COMMIT] == 7);
	for (i = 0; i < BSXE_KMS_CHECK_STEPS; i++) {
		sum += fr.check_us[i];
		CHECK(fr.check_slow[i] == (i == BSXE_KMS_CHECK_PLANES ? 1u : 0u));
		CHECK(fr.check_max_us[i] == fr.check_us[i]);
	}
	CHECK(sum == fr.sum_us[BSXE_KMS_FLIP_CHECK] && fr.max_us[BSXE_KMS_FLIP_CHECK] == 3202);
}

/* #702 slow-check ring: the shim's CPU number and run-cache counters, the xnu glue's thread id */
unsigned long long nmx_run_cache_stats[3];
int nmx_curcpu(void) { return dbl.cpu; }
uint64_t bsxe_kms_thread_id(void) { return 0x3c6; }
static unsigned cursor_motion_marks;
void bsxe_kms_cursor_motion_mark(uint64_t tick) { CHECK(tick); cursor_motion_marks++; }
/* #989: cursor.fine's double. The call is pending until vrr_run reaches its time; fine_late is how long its thread
 * then takes to be dispatched. */
static struct fine_dbl { void (*fn)(void *arg, uint64_t entered, uint64_t due, uint64_t soft); void *arg; bool pending; ktime_t at; int arms; } fine_dbl[BSXE_KMS_SLOTS];
static ktime_t fine_late;
/* hold.fine's double, the head's second timer (the kept push of a flip that asked for a later latch): the bridge
 * allocates it after cursor.fine, with another call. */
static struct fine_dbl hold_dbl[BSXE_KMS_SLOTS];
void *bsxe_kms_fine_alloc(void (*fn)(void *arg, uint64_t entered, uint64_t due, uint64_t soft), void *arg)
{
	struct fine_dbl *t = &fine_dbl[((struct bsxe_kms_head *)arg)->slot];

	if (t->fn && t->fn != fn)
		t = &hold_dbl[((struct bsxe_kms_head *)arg)->slot];
	*t = (struct fine_dbl){ .fn = fn, .arg = arg };
	return t;
}
void bsxe_kms_fine_arm(void *timer, uint64_t ns)
{
	struct fine_dbl *t = timer;

	t->pending = true;
	t->at = dbl.now_ns + (ktime_t)ns;
	t->arms++;
}
void bsxe_kms_fine_cancel(void *timer) { ((struct fine_dbl *)timer)->pending = false; }

/* A fill that waits: the CRTC state getter (the first) spends 1.5 ms, moves the thread from CPU 2 to CPU 5 and takes
 * a kept two-page run (the CRTC state); the plane getter takes a new one (a miss). */
static int slow_getters;
static void slow_getter(void)
{
	if (slow_getters == 0) {
		dbl.now_ns += 1500 * 1000;
		dbl.cpu = 5;
		nmx_run_cache_stats[0]++;
	} else if (slow_getters == 1) {
		nmx_run_cache_stats[1]++;
	}
	slow_getters++;
}

/* #702: a flip whose check has a step of 1 ms or more is recorded in the head's ring of 8 with its step, the fill's
 * CPUs, the run-cache counters' change inside the fill and the backoffs; a flip with no slow step writes nothing
 * (the counts stay). The ring keeps the newest 8, and the report reads them oldest first. */
static void test_flip_check_slow_ring(void)
{
	struct bsxe_kms_flip_record fr;
	struct fbside f = { 0 };
	struct BsxeKmsFlip r;
	int i;

	setup(true, false, false);
	bind(&f, 0, true);
	dbl.cpu = 2;
	dbl.abs_now = 1000000;
	dbl.now_ns = 2000000;	/* the same instant at 2 ns per tick */
	r = flipreq(&f, NULL, 2880, 1920);
	CHECK(f.ops->flip(f.head, &r) == 0);
	dbl_vblank(&dbl.dev.crtcs[0]);
	bsxe_kms_flip_result(0, &fr);
	CHECK(fr.count == 1 && fr.slow_recorded == 0);
	dbl.get_state_fn = slow_getter;
	slow_getters = 0;
	CHECK(f.ops->flip(f.head, &r) == 0);
	dbl_vblank(&dbl.dev.crtcs[0]);
	bsxe_kms_flip_result(0, &fr);
	CHECK(fr.count == 2 && fr.slow_recorded == 1 && fr.check_slow[BSXE_KMS_CHECK_FILL] == 1);
	CHECK(fr.slow[0].seq == 2 && fr.slow[0].step == BSXE_KMS_CHECK_FILL && fr.slow[0].step_us == 1500 &&
	      fr.slow[0].fill_us == 1500 && fr.slow[0].check_us == 1500 && fr.slow[0].tid == 0x3c6);
	CHECK(fr.slow[0].cpu_start == 2 && fr.slow[0].cpu_filled == 5 && fr.slow[0].cpu_end == 5);
	CHECK(fr.slow[0].run_hits == 1 && fr.slow[0].run_misses == 1 && fr.slow[0].backoffs == 0);
	/* a contended lock's -EDEADLK: the fill runs again after the backoff, inside the same fill step */
	dbl.cpu = 3;
	slow_getters = 0;
	dbl.deadlk_after = 2;
	CHECK(f.ops->flip(f.head, &r) == 0);
	dbl_vblank(&dbl.dev.crtcs[0]);
	bsxe_kms_flip_result(0, &fr);
	CHECK(fr.slow_recorded == 2 && fr.slow[1].seq == 3 && fr.slow[1].step == BSXE_KMS_CHECK_FILL);
	CHECK(fr.slow[1].backoffs == 1 && fr.slow[1].cpu_start == 3 && fr.slow[1].cpu_filled == 5);
	CHECK(fr.slow[1].run_hits == 1 && fr.slow[1].run_misses == 1);	/* the retried getters are past slow_getters 1 */
	/* the newest 8 stay */
	for (i = 0; i < 8; i++) {
		slow_getters = 0;
		CHECK(f.ops->flip(f.head, &r) == 0);
		dbl_vblank(&dbl.dev.crtcs[0]);
	}
	dbl.get_state_fn = NULL;
	CHECK(f.ops->flip(f.head, &r) == 0);
	dbl_vblank(&dbl.dev.crtcs[0]);
	bsxe_kms_flip_result(0, &fr);
	CHECK(fr.count == 12 && fr.slow_recorded == 10 && fr.check_slow[BSXE_KMS_CHECK_FILL] == 10);
	CHECK(fr.slow[(fr.slow_recorded - 1) % BSXE_KMS_SLOW_CHECKS].seq == 11);
	CHECK(fr.slow[fr.slow_recorded % BSXE_KMS_SLOW_CHECKS].seq == 4);
	CHECK(fr.slow[fr.slow_recorded % BSXE_KMS_SLOW_CHECKS].tick < fr.slow[(fr.slow_recorded - 1) % 8].tick);
}

static void sampled_crtc_unregister(void)
{
	/* Unregister marks the bridge gone before waiting for the sampler lock. */
	bsxe_kms.gone = true;
}

/* #47 R3: n consecutive vblanks of the slot's lit CRTC with DRM's timestamps; the sample ends at the first wait that
 * sees no vblank and gives its vblank reference back. */
/* Captured fixed-60 DRM sequence 29159–29161. The middle projected
 * edge is ahead of dispatch while the preceding edge is behind it. */
static void test_vblank_timestamp_conversion(void)
{
	const ktime_t previous = 505038971934LL;
	const ktime_t projected = 505055640627LL;
	const ktime_t following = 505072306574LL;

	setup(true, false, false);
	dbl.now_ns = 505047394462LL;
	dbl.abs_now = 252523697231ULL;
	CHECK(previous < dbl.now_ns && projected > dbl.now_ns);
	CHECK(bsxe_kms_tick(previous) == 252519485967ULL);
	CHECK(bsxe_kms_tick(projected) == 252527820313ULL);
	CHECK(bsxe_kms_tick(projected) - bsxe_kms_tick(previous) == 8334346ULL);

	dbl.now_ns = 505080000000LL;
	dbl.abs_now = 252540000000ULL;
	CHECK(bsxe_kms_tick(projected) == 252527820313ULL);
	CHECK(bsxe_kms_tick(following) - bsxe_kms_tick(projected) == 8332974ULL);
	/* Consumers that skip the middle sequence still see two periods. */
	CHECK(bsxe_kms_tick(following) - bsxe_kms_tick(previous) == 16667320ULL);
	CHECK(bsxe_kms_tick(0) == 0 && bsxe_kms_tick(-1) == 0);
	CHECK(bsxe_kms_tick(INT64_MAX) == 4611686018427387903ULL);
}

static void test_cursor_phase(void)
{
	struct fbside f = { 0 };
	struct drm_crtc *a;
	struct bsxe_vblank_source_sample src[1];
	struct bsxe_vrr_push_sample send[2];
	struct bsxe_vblank_capture native = { src, 1, 0, 0, true };
	struct bsxe_vrr_push_capture pushes = { send, 2, 0, 0 };
	int refs;

	setup(true, false, false);
	a = &dbl.dev.crtcs[0];
	CHECK(bsxe_kms_cursor_phase(&native, &pushes) == -ENODEV);
	CHECK(bind(&f, 0, true) == 0);
	refs = a->vbl_refs;
	CHECK(bsxe_kms_cursor_phase(&native, &pushes) == 0);
	CHECK(a->capture == &native && a->vbl_refs == refs);
	CHECK(bsxe_kms_cursor_phase(&native, &pushes) == -EBUSY);
	dbl_vblank(a);
	CHECK(native.count == 1 && native.recorded == 1 && !pushes.recorded);
	bsxe_display_vrr_pushed(0, true);
	dbl_vblank(a);
	bsxe_display_vrr_pushed(0, false);
	bsxe_display_vrr_pushed(0, true);
	bsxe_display_vrr_pushed(0, false);
	dbl_vblank(a);
	CHECK(pushes.count == 2 && pushes.recorded == 3);
	CHECK(send[0].tick < send[1].tick && send[0].cursor && !send[1].cursor);
	CHECK(src[0].source == BSXE_VBL_SCANOUT && native.count == 1 && native.recorded == 2);
	CHECK(bsxe_kms_cursor_phase(NULL, NULL) == 0 && !a->capture && a->vbl_refs == refs);
	bsxe_display_vrr_pushed(0, false);
	CHECK(pushes.recorded == 3);
	CHECK(bsxe_kms_cursor_phase(&native, &pushes) == 0);
	CHECK(f.ops->disable(f.head) == 0 && !a->capture);
	CHECK(bsxe_kms_cursor_phase(NULL, NULL) == -ESTALE);
	bsxe_display_vrr_pushed(0, false);
	CHECK(pushes.recorded == 3);
}

static void test_vblank_sample(void)
{
	static struct bsxe_kms_vbl_sample v[BSXE_KMS_VBL_SAMPLES];
	struct fbside f = { 0 };
	struct drm_crtc *a;

	setup(true, false, false);
	a = &dbl.dev.crtcs[0];
	CHECK(bsxe_kms_vblank_sample(0, 4, v, NULL) == -ENODEV);	/* the bridge has not started */
	bind(&f, 0, true);
	CHECK(bsxe_kms_vblank_sample(0, 0, v, NULL) == -EINVAL);
	CHECK(bsxe_kms_vblank_sample(0, BSXE_KMS_VBL_SAMPLES + 1, v, NULL) == -EINVAL);
	CHECK(bsxe_kms_vblank_sample(1, 4, v, NULL) == -ENODEV);	/* DP-1 is dark */
	struct bsxe_vblank_source_sample src[3];
	struct bsxe_vblank_capture capture = { src, 3, 0, 0, false };
	CHECK(bsxe_kms_vblank_sample(0, 4, v, &capture) == 4);
	CHECK(capture.count == 3 && capture.recorded == 4 && a->capture == NULL);
	for (unsigned i = 0; i < capture.count; i++) {
		CHECK(src[i].count == v[i].count && src[i].ns == v[i].ns && src[i].pipe == 0);
		CHECK(src[i].source == BSXE_VBL_SCANOUT);
		CHECK(v[i].tick == v[i].ns / 2);
	}
	dbl_vblank(a);
	CHECK(capture.recorded == 4);
	CHECK(v[1].count == v[0].count + 1 && v[3].count == v[0].count + 3);
	CHECK(v[1].ns - v[0].ns == 8333333 && v[1].tick > v[0].tick);
	CHECK(a->vbl_refs == 0);
	dbl.vblank_stall_after = dbl.vblank_waits + 3;
	capture.count = capture.recorded = 0;
	CHECK(bsxe_kms_vblank_sample(0, 10, v, &capture) == 2);
	CHECK(capture.count == 2 && capture.recorded == 2 && a->capture == NULL);
	CHECK(src[1].count == v[1].count && src[1].ns == v[1].ns);
	CHECK(a->vbl_refs == 0);
	dbl.vblank_stall_after = 0;
	dbl.vblank_wait_fn = sampled_crtc_unregister;
	capture.count = capture.recorded = 0;
	CHECK(bsxe_kms_vblank_sample(0, 4, v, &capture) == 0);
	CHECK(a->capture == NULL && a->vbl_refs == 0);
	dbl.vblank_wait_fn = NULL;
	bsxe_kms.gone = false;
	dbl.vblank_get_error = -EINVAL;
	CHECK(bsxe_kms_vblank_sample(0, 4, v, NULL) == -EINVAL);
	dbl.vblank_get_error = 0;
	CHECK(f.ops->disable(f.head) == 0);
	CHECK(bsxe_kms_vblank_sample(0, 4, v, NULL) == -ENODEV);
}

/* #107 bigsurf-ext-max-khz: slots 1..3 offer only the modes at or below the cap, so the first listed (the framebuffer's
 * startup mode) is the largest one under it; slot 0 is never filtered; a cap below every mode leaves the sink
 * connected with no modes (the framebuffer stays offline). */
static void test_ext_mode_cap(void)
{
	struct fbside p = { 0 }, f = { 0 };

	setup(true, true, false);
	bsxe_kms_set_ext_max_khz(148500);
	bind(&p, 0, true);
	bind(&f, 1, false);
	CHECK(snapshot(&p) == 0 && snap.modeCount == 2);
	CHECK(snapshot(&f) == 0 && snap.connected && snap.modeCount == 1);
	CHECK(snap.modes[0].hActive == 1920 && snap.modes[0].clockHz == 148500000ull);
	CHECK(f.ops->setMode(f.head, snap.epoch, 0, &f.memory, 1920 * 4) == 0);
	CHECK(dbl.dev.connectors[1].state->crtc == &dbl.dev.crtcs[1] && dbl.dev.crtcs[1].state->active);

	setup(true, true, false);
	bsxe_kms_set_ext_max_khz(100000);
	bind(&f, 1, false);
	CHECK(snapshot(&f) == 0 && snap.connected && snap.modeCount == 0);
	bsxe_kms_set_ext_max_khz(0);
}

/* #126 X3 bigsurf-ext-dsc: at 1 the bridge forces DSC on the DisplayPort connectors of slots 1..3 when it maps them,
 * before its first commit, and never on the eDP panel's; at 0 it leaves every connector's DSC fields alone. */
static void test_ext_dsc_switch(void)
{
	struct fbside p = { 0 };

	setup(true, true, false);
	dbl_forced_dsc = 0;
	bind(&p, 0, true);
	CHECK(dbl_forced_dsc == 0);

	setup(true, true, false);
	dbl_forced_dsc = 0;
	bsxe_kms_set_ext_dsc(1);
	bind(&p, 0, true);
	CHECK(dbl_forced_dsc == 0x6);
	bsxe_kms_set_ext_dsc(0);
}

/* #127 X4: the Studio Display XDR's 5K modes; 120 Hz (1 903 240 kHz) is above one pipe's 1 305 600 kHz. */
static const struct drm_display_mode m5k_120 = { .clock = 1903240, .hdisplay = 5120, .hsync_start = 5168,
	.hsync_end = 5200, .htotal = 5280, .vdisplay = 2880, .vsync_start = 2883, .vsync_end = 2888, .vtotal = 3003,
	.flags = DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_NVSYNC };
static const struct drm_display_mode *const xdr_modes[] = { &m1080_60, &m5k_60, &m5k_120 };

/* The Surface: three pipes, the panel lit on A from the firmware and bound, the XDR on DP-1, another sink on DP-2,
 * Linux's joiner rule in the double, the switch as given. */
static void setup_xdr(struct fbside *p, struct fbside *f, struct fbside *g, uint32_t joiner)
{
	setup(true, true, true);
	dbl_three_pipes();
	dbl.joiner_khz = 1305600;
	sink(1, true, 4, 3, xdr_modes);
	bsxe_kms_set_ext_joiner(joiner);
	bind(p, 0, true);
	bind(f, 1, false);
	bind(g, 2, false);
}
/* setMode of the listed mode with m's pixel clock, on a head buffer of its size; -ENOENT when it is not listed. */
static int set_mode(struct fbside *f, const struct drm_display_mode *m)
{
	snapshot(f);
	for (uint32_t i = 0; i < snap.modeCount; i++)
		if (snap.modes[i].clockHz == (uint64_t)m->clock * 1000)
			return f->ops->setMode(f->head, snap.epoch, i, &f->memory, (uint64_t)m->hdisplay * 4);
	return -ENOENT;
}
/* #128 X5b-3: a deep head (a version-5 bind with deep = 1) on a DSC sink. Linux's 24 bpp plan is run again with
 * DSC forced: the commit carries the force and reports 30 bpp, the check op's plan too, snapshots carry the planned
 * depth per mode, and the force is clear after each. An 8-bit head, a sink without DSC and the eDP panel keep
 * Linux's plan; a forced commit Linux refuses runs once more unforced and leaves the force clear. */
static int bind_deep(struct fbside *f, uint32_t slot, uint32_t deep)
{
	struct BsxeKmsBind b = { .version = BSXE_KMS_VERSION, .slot = slot,
				 .events = { .ctx = f, .connect = fb_connect, .vblank = fb_vblank },
				 .pitch = 2880 * 4, .dead = fb_dead, .format = BSXE_KMS_FORMAT_BGRA, .deep = deep };
	int ret = bsxe_kms_bind(&b);

	f->ops = b.ops;
	f->head = b.head;
	return ret;
}
static int refuse_forced_rule(struct drm_atomic_state *state)
{
	return dbl_forced_dsc ? -EINVAL : linux_modeset_rule(state);
}
static uint32_t forced_of(uint32_t slot)
{
	uint32_t format, deep, forced;

	bsxe_kms_head_format(slot, &format, &deep, &forced);
	return forced;
}
static void test_deep_head_forces_dsc(void)
{
	struct fbside p = { 0 }, f = { 0 }, g = { 0 };
	struct BsxeKmsPlan plan;
	int i5k;

	setup(true, true, true);
	dbl_three_pipes();
	dbl_forced_dsc = dbl_commit_forced = 0;
	dbl_sink_dsc = 0x7;			/* the panel's bit too: it is never deep */
	CHECK(bind_deep(&p, 0, 1) == 0 && bind_deep(&f, 1, 1) == 0 && bind_deep(&g, 2, 0) == 0);
	CHECK(snapshot(&f) == 0 && (i5k = mode_index(5120, 2880, 0)) >= 0);
	for (uint32_t i = 0; i < snap.modeCount; i++)
		CHECK(snap.modes[i].pipeBpp == 30);
	CHECK(dbl_forced_dsc == 0);
	CHECK(set_mode(&f, &m5k_60) == 0 && dbl_commit_forced == 0x2 && dbl_forced_dsc == 0);
	memset(&plan, 0, sizeof(plan));
	CHECK(f.ops->check(f.head, snap.epoch, (uint32_t)i5k, &plan) == 0 && plan.pipeBpp == 30 && plan.dsc == 1);
	CHECK(dbl_forced_dsc == 0 && forced_of(1) > 0);
	/* Same timing and EDID after fallback, but the reduced link no longer takes the forced DSC plan. */
	const uint32_t epoch = snap.epoch;
	const int connects = f.connects;
	dbl.modeset_rule = refuse_forced_rule;
	dbl.dev.connectors[1].state->link_status = DRM_LINK_STATUS_BAD;
	dbl.client->funcs->hotplug(dbl.client);
	CHECK(f.connects == connects + 1 && f.last_epoch == epoch + 1);
	CHECK(snapshot(&f) == 0 && snap.epoch == epoch + 1 && snap.modes[i5k].pipeBpp == 24);
	dbl.modeset_rule = NULL;
	/* the 8-bit head on the same kind of sink */
	CHECK(snapshot(&g) == 0 && snap.modes[mode_index(5120, 2880, 0)].pipeBpp == 0);
	CHECK(set_mode(&g, &m5k_60) == 0 && dbl_commit_forced == 0 && forced_of(2) == 0);
	CHECK(g.ops->check(g.head, snap.epoch, (uint32_t)mode_index(5120, 2880, 0), &plan) == 0 && plan.pipeBpp == 24);
	/* the panel, bound deep: not deep, Linux's plan */
	CHECK(snapshot(&p) == 0 && snap.modes[0].pipeBpp == 0 && forced_of(0) == 0 && bsxe_kms.heads[0].deep == false);
	CHECK(p.ops->check(p.head, snap.epoch, 0, &plan) == 0 && plan.pipeBpp == 24 && dbl_forced_dsc == 0);

	/* a sink without DSC: one depth's worth of plan, nothing forced */
	setup(true, true, false);
	dbl_forced_dsc = dbl_commit_forced = dbl_sink_dsc = 0;
	CHECK(bind_deep(&p, 0, 0) == 0 && bind_deep(&f, 1, 1) == 0);
	CHECK(snapshot(&f) == 0 && snap.modes[mode_index(5120, 2880, 0)].pipeBpp == 24);
	CHECK(set_mode(&f, &m5k_60) == 0 && dbl_commit_forced == 0 && forced_of(1) == 0);

	/* Linux refuses the forced state: the request runs as Linux plans it, the force is clear */
	setup(true, true, false);
	dbl_forced_dsc = dbl_commit_forced = 0;
	dbl_sink_dsc = 0x2;
	dbl.modeset_rule = refuse_forced_rule;
	CHECK(bind_deep(&p, 0, 0) == 0 && bind_deep(&f, 1, 1) == 0);
	CHECK(snapshot(&f) == 0 && snap.modes[mode_index(5120, 2880, 0)].pipeBpp == 24 && dbl_forced_dsc == 0);
	CHECK(set_mode(&f, &m5k_60) == 0 && dbl_commit_forced == 0 && dbl_forced_dsc == 0 && forced_of(1) == 0);
	CHECK(f.ops->check(f.head, snap.epoch, (uint32_t)mode_index(5120, 2880, 0), &plan) == 0 && plan.pipeBpp == 24);
	CHECK(dbl_forced_dsc == 0);
	dbl_sink_dsc = 0;
}

/* Contract version 11, HDR10 on a deep head (bsxe_kms_set_mode, bsxe_kms_hdr_fill, bsxe_kms_op_snapshot). The sink is
 * the Studio Display XDR's: DSC, VSC SDP colorimetry (DPCD 0x2210 bit 3), an HDR static metadata block with ST 2084,
 * type 1 and the coded luminances AB 73 00 (the display's EDID as the Surface's DP port reads it). The DRM
 * double's check marks a change of either connector property as a full modeset, as intel_digital_connector_atomic_check
 * and the pipe compare do. */
static uint32_t d3_count(void)	/* link power-downs Linux's commits made: one per full modeset of a lit pipe */
{
	uint32_t n = 0;

	for (int i = 0; i < dbl_dp_n && i < DBL_DP_OPS; i++)
		n += dbl_dp_ops[i].kind == 'L' && dbl_dp_ops[i].addr == DP_SET_POWER && dbl_dp_ops[i].val == DP_SET_POWER_D3;
	return n;
}
static void hdr_sink(int i, bool on)
{
	dbl.sinks[i].hdr_eotf = on ? BIT(HDMI_EOTF_TRADITIONAL_GAMMA_SDR) | BIT(HDMI_EOTF_SMPTE_ST2084) : 0;
	dbl.sinks[i].hdr_type = on ? BIT(HDMI_STATIC_METADATA_TYPE1) : 0;
	dbl.sinks[i].hdr_max = on ? 0xab : 0;
	dbl.sinks[i].hdr_fall = on ? 0x73 : 0;
	dbl.sinks[i].hdr_min = 0;
	dbl.sinks[i].vsc_colorimetry = on;
	dbl.sinks[i].no_hdr_property = false;
}
static void test_hdr10(void)
{
	struct fbside p = { 0 }, f = { 0 }, g = { 0 };
	const struct drm_connector *c = &dbl.dev.connectors[1];
	const struct hdr_output_metadata *m;
	struct bsxe_kms_hdr_record rec;
	struct bsxe_kms_sdp_record sdp;
	uint8_t pkt[BSXE_KMS_SDP_BYTES] = { 0, 0x04, 0x20, 0, 0x10, 0x08, 0xff };
	int other, mem2 = 0;
	uint32_t i5k, i;

	setup(true, true, true);
	dbl_three_pipes();
	dbl_forced_dsc = dbl_commit_forced = 0;
	dbl_sink_dsc = 0x6;
	hdr_sink(1, true);
	hdr_sink(2, true);
	CHECK(bind_deep(&p, 0, 0) == 0 && bind_deep(&f, 1, 1) == 0 && bind_deep(&g, 2, 0) == 0);
	dbl.client->funcs->hotplug(dbl.client);		/* a probe with these sinks: it reads their HDR facts */
	/* every 30 bpp mode of the deep head is flagged; the 8-bit head's and the panel's are not */
	CHECK(snapshot(&g) == 0 && snap.modeCount > 0);
	for (i = 0; i < snap.modeCount; i++)
		CHECK(!(snap.modes[i].flags & BSXE_KMS_MODE_FLAG_HDR10));
	CHECK(g.ops->setMode(g.head, snap.epoch, 0 | BSXE_KMS_MODE_HDR10, &g.memory, (uint64_t)snap.modes[0].hActive * 4) == -EINVAL);
	CHECK(snapshot(&p) == 0 && !(snap.modes[0].flags & BSXE_KMS_MODE_FLAG_HDR10));
	CHECK(snapshot(&f) == 0 && snap.modeCount > 1);
	for (i = 0; i < snap.modeCount; i++)
		CHECK(snap.modes[i].pipeBpp == 30 && (snap.modes[i].flags & BSXE_KMS_MODE_FLAG_HDR10));
	i5k = (uint32_t)mode_index(5120, 2880, 0);
	other = (int)(i5k ? 0 : 1);
	bsxe_kms_hdr_result(1, &rec);
	CHECK(rec.offered == 1 && rec.sink == (0x80000000u | 0xab7300) && rec.on == 0 && rec.sent == 0);

	/* SDR first: the connector keeps Linux's defaults, and a held EDR packet goes out after the modeset */
	dbl_sdp_writes = dbl_sdp_clears = dbl_sdp_refused = 0;
	CHECK(f.ops->sdp(f.head, pkt, sizeof(pkt)) == -ENODEV);
	CHECK(f.ops->setMode(f.head, snap.epoch, i5k, &f.memory, 5120 * 4) == 0);
	CHECK(c->state->colorspace == DRM_MODE_COLORIMETRY_DEFAULT && c->state->hdr_output_metadata == NULL);
	CHECK(dbl_sdp_writes == 1 && dbl_blobs_live == 0);

	/* the same mode with HDR10 on the buffer already shown: a full modeset (not the rate-only answer 1), carrying
	 * both properties with the metadata of the sink's block; the EDR packet is forgotten and not written again */
	dbl_dp_n = 0;
	CHECK(f.ops->setMode(f.head, snap.epoch, i5k | BSXE_KMS_MODE_HDR10, &f.memory, 5120 * 4) == 0);
	CHECK(d3_count() == 1 && c->state->colorspace == DRM_MODE_COLORIMETRY_BT2020_RGB && c->state->hdr_output_metadata);
	CHECK(c->state->hdr_output_metadata->length == sizeof(struct hdr_output_metadata));
	m = c->state->hdr_output_metadata->data;
	CHECK(m->metadata_type == 0 && m->hdmi_metadata_type1.eotf == 2 && m->hdmi_metadata_type1.metadata_type == 0);
	CHECK(m->hdmi_metadata_type1.max_display_mastering_luminance == 2030 && m->hdmi_metadata_type1.max_cll == 2030 &&
	      m->hdmi_metadata_type1.max_fall == 604 && m->hdmi_metadata_type1.min_display_mastering_luminance == 0);
	CHECK(m->hdmi_metadata_type1.display_primaries[0].x == 8500 && m->hdmi_metadata_type1.display_primaries[0].y == 39850 &&
	      m->hdmi_metadata_type1.display_primaries[1].x == 6550 && m->hdmi_metadata_type1.display_primaries[1].y == 2300 &&
	      m->hdmi_metadata_type1.display_primaries[2].x == 35400 && m->hdmi_metadata_type1.display_primaries[2].y == 14600 &&
	      m->hdmi_metadata_type1.white_point.x == 15635 && m->hdmi_metadata_type1.white_point.y == 16450);
	CHECK(dbl_sdp_writes == 1 && dbl_commit_forced == 0x2);
	bsxe_kms_sdp_result(1, &sdp);
	bsxe_kms_hdr_result(1, &rec);
	CHECK(sdp.valid == 0 && rec.on == 1 && rec.sent == 1 && rec.changes == 1 && rec.max_nits == 2030 &&
	      rec.fall_nits == 604 && rec.min_units == 0);
	/* the GMP slot is Linux's: an EDR packet is refused and nothing is written or cleared */
	CHECK(f.ops->sdp(f.head, pkt, sizeof(pkt)) == -EBUSY && f.ops->sdp(f.head, NULL, 0) == -EBUSY);
	CHECK(dbl_sdp_writes == 1 && dbl_sdp_clears == 0);
	bsxe_kms_sdp_result(1, &sdp);
	CHECK(sdp.valid == 0);

	/* HDR10 again on the same mode and buffer: nothing to commit (answer 1), and the committed blob stays */
	dbl_dp_n = 0;
	CHECK(f.ops->setMode(f.head, snap.epoch, i5k | BSXE_KMS_MODE_HDR10, &f.memory, 5120 * 4) == 1 && d3_count() == 0);
	CHECK(c->state->colorspace == DRM_MODE_COLORIMETRY_BT2020_RGB && dbl_blobs_live == 2);	/* the head's, the state's */
	/* another HDR10 mode: the modeset carries equal metadata in a new blob */
	CHECK(f.ops->setMode(f.head, snap.epoch, (uint32_t)other | BSXE_KMS_MODE_HDR10, &mem2,
			     (uint64_t)snap.modes[other].hActive * 4) == 0);
	m = c->state->hdr_output_metadata->data;
	CHECK(c->state->colorspace == DRM_MODE_COLORIMETRY_BT2020_RGB && m->hdmi_metadata_type1.max_cll == 2030 &&
	      dbl_blobs_live == 1);
	/* the bridge's own modesets keep the state: display off and on, and the check op's plan */
	CHECK(f.ops->power(f.head, 0) == 0 && f.ops->power(f.head, 1) == 0);
	CHECK(c->state->colorspace == DRM_MODE_COLORIMETRY_BT2020_RGB && c->state->hdr_output_metadata);

	/* a refused HDR10 modeset leaves the head on HDR10 as it was; a refused SDR one too */
	dbl.refuse_crtcs = 0x7;
	CHECK(f.ops->setMode(f.head, snap.epoch, i5k, &f.memory, 5120 * 4) != 0);
	dbl.refuse_crtcs = 0;
	bsxe_kms_hdr_result(1, &rec);
	CHECK(rec.on == 1 && rec.sent == 1 && rec.changes == 1 && c->state->colorspace == DRM_MODE_COLORIMETRY_BT2020_RGB &&
	      dbl_blobs_live == 1);

	/* back to SDR on the mode and buffer shown: a full modeset that resets both properties and frees the blob */
	dbl_dp_n = 0;
	CHECK(f.ops->setMode(f.head, snap.epoch, (uint32_t)other, &mem2, (uint64_t)snap.modes[other].hActive * 4) == 0);
	CHECK(d3_count() == 1 && c->state->colorspace == DRM_MODE_COLORIMETRY_DEFAULT && !c->state->hdr_output_metadata &&
	      dbl_blobs_live == 0);
	bsxe_kms_hdr_result(1, &rec);
	CHECK(rec.on == 0 && rec.sent == 0 && rec.changes == 2 && rec.refused == 0);
	/* turning HDR10 on fails: the head stays SDR and holds no blob */
	dbl.refuse_crtcs = 0x7;
	CHECK(f.ops->setMode(f.head, snap.epoch, i5k | BSXE_KMS_MODE_HDR10, &f.memory, 5120 * 4) != 0);
	dbl.refuse_crtcs = 0;
	bsxe_kms_hdr_result(1, &rec);
	CHECK(rec.on == 0 && rec.changes == 2 && dbl_blobs_live == 0 && c->state->colorspace == DRM_MODE_COLORIMETRY_DEFAULT);

	/* an unbind forgets HDR10 while the pipe signals it; the next bind's first setMode is a modeset back to SDR even
	 * on the buffer the bridge still holds */
	CHECK(f.ops->setMode(f.head, snap.epoch, i5k | BSXE_KMS_MODE_HDR10, &f.memory, 5120 * 4) == 0);
	bsxe_kms_unbind(f.head);
	bsxe_kms_hdr_result(1, &rec);
	CHECK(rec.on == 0 && rec.sent == 1 && c->state->colorspace == DRM_MODE_COLORIMETRY_BT2020_RGB);
	CHECK(bind_deep(&f, 1, 1) == 0 && snapshot(&f) == 0);
	dbl_dp_n = 0;
	CHECK(f.ops->setMode(f.head, snap.epoch, i5k, &f.memory, 5120 * 4) == 0);
	CHECK(d3_count() == 1 && c->state->colorspace == DRM_MODE_COLORIMETRY_DEFAULT && !c->state->hdr_output_metadata);
	bsxe_kms_hdr_result(1, &rec);
	CHECK(rec.sent == 0 && dbl_blobs_live == 0);

	/* The HDR sink is unplugged and a DisplayPort monitor without an HDR static metadata block takes its port, one
	 * that takes colorimetry in the VSC SDP all the same. Linux's EDID parse (bsxe_kms_probe's fill_modes) writes
	 * nothing for such an EDID, and the first sink's ST 2084 bit must not flag the second sink's modes. The HDR sink
	 * back on the port is flagged again. */
	dbl.sinks[1].hdr_eotf = dbl.sinks[1].hdr_type = dbl.sinks[1].hdr_max = dbl.sinks[1].hdr_fall = 0;
	dbl.client->funcs->hotplug(dbl.client);
	CHECK(snapshot(&f) == 0 && snap.modeCount > 0);
	for (i = 0; i < snap.modeCount; i++)
		CHECK(snap.modes[i].pipeBpp == 30 && !(snap.modes[i].flags & BSXE_KMS_MODE_FLAG_HDR10));
	bsxe_kms_hdr_result(1, &rec);
	CHECK(rec.offered == 0 && rec.sink == 0);
	CHECK(f.ops->setMode(f.head, snap.epoch, i5k | BSXE_KMS_MODE_HDR10, &f.memory, 5120 * 4) == -EINVAL);
	hdr_sink(1, true);
	dbl.client->funcs->hotplug(dbl.client);
	CHECK(snapshot(&f) == 0 && (snap.modes[i5k].flags & BSXE_KMS_MODE_FLAG_HDR10));
	bsxe_kms_hdr_result(1, &rec);
	CHECK(rec.offered == 1 && rec.sink == (0x80000000u | 0xab7300));

	/* sinks the bridge does not offer HDR10 on: no VSC SDP colorimetry, no ST 2084 in the EDID, a connector without
	 * the metadata property; and a version-10 framebuffer sees no flag and cannot set the mode */
	for (int why = 0; why < 4; why++) {
		setup(true, true, false);
		dbl_forced_dsc = dbl_commit_forced = 0;
		dbl_sink_dsc = 0x2;
		hdr_sink(1, true);
		if (why == 0)
			dbl.sinks[1].vsc_colorimetry = false;
		if (why == 1)
			dbl.sinks[1].hdr_eotf = BIT(HDMI_EOTF_TRADITIONAL_GAMMA_SDR);
		if (why == 2)
			dbl.sinks[1].no_hdr_property = true;
		if (why == 3) {
			struct BsxeKmsBind b = { .version = 10, .slot = 1,
						 .events = { .ctx = &f, .connect = fb_connect, .vblank = fb_vblank },
						 .pitch = 2880 * 4, .dead = fb_dead, .format = BSXE_KMS_FORMAT_BGRA, .deep = 1 };

			CHECK(bsxe_kms_bind(&b) == 0);
			f.ops = b.ops;
			f.head = b.head;
		} else {
			CHECK(bind_deep(&f, 1, 1) == 0);
		}
		dbl.client->funcs->hotplug(dbl.client);
		CHECK(snapshot(&f) == 0 && snap.modeCount > 0);
		for (i = 0; i < snap.modeCount; i++)
			CHECK(snap.modes[i].pipeBpp == 30 && !(snap.modes[i].flags & BSXE_KMS_MODE_FLAG_HDR10));
		CHECK(f.ops->setMode(f.head, snap.epoch, 0 | BSXE_KMS_MODE_HDR10, &f.memory,
				     (uint64_t)snap.modes[0].hActive * 4) == -EINVAL);
		bsxe_kms_hdr_result(1, &rec);
		CHECK(rec.offered == 0 && rec.on == 0 && rec.refused == 1 &&
		      dbl.dev.connectors[1].state->colorspace == DRM_MODE_COLORIMETRY_DEFAULT && dbl_blobs_live == 0);
	}
	hdr_sink(1, false);
	hdr_sink(2, false);
	dbl_sink_dsc = 0;
}

/* The framebuffer sets every HDR10 mode without BSXE_KMS_MODE_VRR, the one it lists as the HDR10 twin of the VRR
 * twin too, because WindowServer schedules HDR10 modes for a fixed rate. From the head's lit VRR twin,
 * bsxe_kms_set_mode then turns Linux's VRR off before the HDR10 modeset (no modeset runs with VRR on) and leaves it
 * off through the same request again; the SDR twin turns it on again. The sink is the XDR's with its 47-120 Hz range
 * and the offer on (bigsurf-vrr). */
static int hdr_vrr_modesets;	/* commits that allowed a modeset and left slot 1's CRTC with vrr_enabled on */
static void hdr_vrr_after_commit(void)
{
	const struct drm_connector *c = &dbl.dev.connectors[1];

	hdr_vrr_modesets += dbl.last_allow_modeset && c->state->crtc && c->state->crtc->state->vrr_enabled;
	dbl.after_commit = hdr_vrr_after_commit;	/* the double runs the hook once per arming */
}
static void test_hdr10_without_the_vrr_bit_runs_fixed(void)
{
	struct fbside p = { 0 }, f = { 0 };
	const struct drm_connector *c = &dbl.dev.connectors[1];
	const struct drm_crtc *crtc;
	struct bsxe_kms_vrr_record v;
	uint32_t i5k;

	setup(true, true, true);
	dbl_three_pipes();
	dbl_forced_dsc = dbl_commit_forced = 0;
	dbl_sink_dsc = 0x6;
	hdr_sink(1, true);
	dbl.sinks[1].vrr = true;
	dbl.sinks[1].range = (struct drm_monitor_range_info){ 47, 120 };
	bsxe_kms_set_vrr(1, 0);
	CHECK(bind_deep(&p, 0, 0) == 0 && bind_deep(&f, 1, 1) == 0);
	dbl.client->funcs->hotplug(dbl.client);
	CHECK(snapshot(&f) == 0 && (snap.vrr & BSXE_KMS_VRR_CAPABLE));
	i5k = (uint32_t)mode_index(5120, 2880, 0);
	CHECK(snap.modes[i5k].flags & BSXE_KMS_MODE_FLAG_HDR10);
	CHECK(f.ops->setMode(f.head, snap.epoch, i5k, &f.memory, 5120 * 4) == 0);
	crtc = bsxe_kms.heads[1].crtc;
	CHECK(crtc && f.ops->setMode(f.head, snap.epoch, i5k | BSXE_KMS_MODE_VRR, &f.memory, 5120 * 4) == 1 &&
	      crtc->state->vrr_enabled);
	/* HDR10 from the lit VRR twin: VRR off, then one full modeset */
	dbl_dp_n = 0;
	hdr_vrr_modesets = 0;
	dbl.after_commit = hdr_vrr_after_commit;
	CHECK(f.ops->setMode(f.head, snap.epoch, i5k | BSXE_KMS_MODE_HDR10, &f.memory, 5120 * 4) == 0);
	dbl.after_commit = NULL;
	crtc = bsxe_kms.heads[1].crtc;
	CHECK(d3_count() == 1 && c->state->colorspace == DRM_MODE_COLORIMETRY_BT2020_RGB && !crtc->state->vrr_enabled);
	CHECK(hdr_vrr_modesets == 0);
	bsxe_kms_vrr_result(1, &v);
	CHECK(v.twin == 0 && v.on == 0 && v.refused == 0);
	/* the same request for the HDR10 twin of the VRR twin: nothing to commit, still fixed */
	CHECK(f.ops->setMode(f.head, snap.epoch, i5k | BSXE_KMS_MODE_HDR10, &f.memory, 5120 * 4) == 1 &&
	      !crtc->state->vrr_enabled);
	/* back on the SDR VRR twin: the modeset to SDR, then VRR on */
	CHECK(f.ops->setMode(f.head, snap.epoch, i5k | BSXE_KMS_MODE_VRR, &f.memory, 5120 * 4) == 0);
	crtc = bsxe_kms.heads[1].crtc;
	CHECK(c->state->colorspace == DRM_MODE_COLORIMETRY_DEFAULT && crtc->state->vrr_enabled);
	bsxe_kms_vrr_result(1, &v);
	CHECK(v.twin == 1 && v.on == 1);
	hdr_sink(1, false);
	dbl.sinks[1].vrr = false;
	dbl_sink_dsc = 0;
}

static struct bsxe_kms_join_record join_of(uint32_t slot)
{
	struct bsxe_kms_join_record j;

	bsxe_kms_join_result(slot, &j);
	return j;
}

/* Passes until none is armed (a sink's arrival or a pipe change asks for one more); returns how many ran. */
static int settle(void)
{
	int n = 0;

	while (bsxe_kms.recheck.pending && n < 20) {
		run_recheck();
		n++;
	}
	CHECK(n < 20);
	return n;
}
static void plug(int i, bool connected)
{
	sink(i, connected, 4, 3, xdr_modes);
	dbl.client->funcs->hotplug(dbl.client);
}

/* #127 X4 mode list: without the switch the 120 Hz mode is listed as today (only ext_max_khz cuts) and Linux is not
 * asked; with it, the mode is listed while B and C are free and no other head needs a pipe. #650 X8b: a sink plugged
 * on DP-2 withdraws it by a new snapshot before that head lights C, the head lit on C keeps it withdrawn, and the
 * framebuffer turning that head off lists it again. */
static void test_joiner_mode_list(void)
{
	struct fbside p = { 0 }, f = { 0 }, g = { 0 };
	struct bsxe_kms_join_record j;
	uint32_t epoch;

	setup_xdr(&p, &f, &g, 0);
	CHECK(snapshot(&f) == 0 && snap.modeCount == 3 && mode_index(5120, 2880, 100000) >= 0);
	CHECK(dbl.joined_queries == 0 && join_of(1).listed == 0 && join_of(1).on == 0);

	setup_xdr(&p, &f, &g, 1);
	CHECK(snapshot(&f) == 0 && snap.modeCount == 3 && mode_index(5120, 2880, 100000) >= 0);
	j = join_of(1);
	CHECK(j.on == 1 && j.listed == 1 && j.withheld == 0 && j.join_pipe == 1);
	CHECK(j.joined_modes == 1ull << mode_index(5120, 2880, 100000));
	CHECK(snapshot(&p) == 0 && snap.modeCount == 2);	/* the panel's list is never touched */
	plug(2, false);
	settle();

	CHECK(set_mode(&f, &m5k_60) == 0 && dbl.dev.connectors[1].state->crtc == &dbl.dev.crtcs[1]);
	epoch = snap.epoch;
	f.connects = 0;
	settle();					/* B lit: the XDR keeps its own pair, no new snapshot */
	CHECK(f.connects == 0 && snapshot(&f) == 0 && snap.epoch == epoch && snap.modeCount == 3);
	CHECK(join_of(1).reserved == 0);

	g.connects = 0;
	plug(2, true);					/* C is free: DP-2 is reported, and needs it */
	CHECK(g.connects == 1 && snapshot(&g) == 0 && snap.connected && join_of(2).waits == 0);
	CHECK(settle() >= 1);
	CHECK(f.connects == 1 && f.last_epoch == epoch + 1);
	CHECK(snapshot(&f) == 0 && snap.modeCount == 2 && mode_index(5120, 2880, 100000) < 0);
	j = join_of(1);
	CHECK(j.listed == 0 && j.withheld == 1 && j.join_pipe == -1 && j.joined_modes == 0 && j.reserved == 1);

	CHECK(set_mode(&g, &m1080_60) == 0 && dbl.dev.connectors[2].state->crtc == &dbl.dev.crtcs[2]);
	CHECK(bsxe_kms.recheck.pending && bsxe_kms.recheck.delay == 0 && join_of(2).rechecks == 1);
	settle();
	CHECK(f.connects == 1 && join_of(1).withheld == 1 && join_of(1).reserved == 0);	/* C taken */

	CHECK(g.ops->disable(g.head) == 0);
	settle();
	CHECK(f.connects == 2 && snapshot(&f) == 0 && snap.modeCount == 3 && join_of(1).listed == 1);
	CHECK(join_of(1).reserved == 0);		/* turned off by its framebuffer: it needs no pipe */
	bsxe_kms_set_ext_joiner(0);
}

/* #595: the XDR's 118.89 Hz mode (bsxe_ext_modes.c, the 120.042 Hz timing at 1 884 977 kHz) is above one pipe's
 * maximum, so it is listed with the 120 Hz mode while B and C are free, at 118 890 mHz (16.16 0x76e3d7, under
 * CoreDisplay's 0x770001), and withheld with it while DP-2 needs a pipe. */
static const struct drm_display_mode m5k_119 = { .clock = 1884977, .hdisplay = 5120, .hsync_start = 5128,
	.hsync_end = 5160, .htotal = 5200, .vdisplay = 2880, .vsync_start = 3035, .vsync_end = 3043, .vtotal = 3049,
	.flags = DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_NVSYNC };
static const struct drm_display_mode *const xdr_modes_595[] = { &m1080_60, &m5k_60, &m5k_120, &m5k_119 };
static void test_joiner_mode_list_119(void)
{
	struct fbside p = { 0 }, f = { 0 }, g = { 0 };
	struct bsxe_kms_join_record j;
	int i119 = -1, i120 = -1;

	setup_xdr(&p, &f, &g, 1);
	sink(1, true, 4, 4, xdr_modes_595);
	plug(2, false);					/* the hotplug pass probes the XDR's new list; DP-2 empty */
	settle();
	CHECK(snapshot(&f) == 0 && snap.modeCount == 4);
	for (uint32_t i = 0; i < snap.modeCount; i++) {
		if (snap.modes[i].clockHz == 1884977000ull) i119 = (int)i;
		if (snap.modes[i].clockHz == 1903240000ull) i120 = (int)i;
	}
	CHECK(i119 >= 0 && i120 >= 0);
	if (i119 >= 0) {
		CHECK(snap.modes[i119].refreshMilliHz == 118890 && snap.modes[i119].hActive == 5120 &&
		      snap.modes[i119].vActive == 2880 && snap.modes[i119].hTotal == 5200 && snap.modes[i119].vTotal == 3049);
		CHECK(((uint64_t)snap.modes[i119].refreshMilliHz << 16) / 1000 == 0x76e3d7);
	}
	j = join_of(1);
	CHECK(j.listed == 2 && j.withheld == 0 && i119 >= 0 && i120 >= 0 &&
	      j.joined_modes == ((1ull << i119) | (1ull << i120)));
	CHECK(set_mode(&f, &m5k_119) == 0 && dbl.dev.crtcs[1].state->dbl_joiner == 0x6 &&
	      dbl.dev.crtcs[1].state->mode.clock == 1884977);
	CHECK(f.ops->disable(f.head) == 0);
	settle();

	g.connects = 0;
	plug(2, true);					/* DP-2 needs C: both joined modes go */
	settle();
	CHECK(snapshot(&f) == 0 && snap.modeCount == 2 && mode_index(5120, 2880, 100000) < 0);
	j = join_of(1);
	CHECK(j.listed == 0 && j.withheld == 2 && j.joined_modes == 0);
	bsxe_kms_set_ext_joiner(0);
}

/* #650 X8b: the wait's bound, when it is due. */
static void run_join_wait(void)
{
	struct delayed_work *w = &bsxe_kms.join_wait;

	CHECK(w->pending);
	if (!w->pending)
		return;
	dbl.now_ns += (ktime_t)w->delay * 1000000;
	w->pending = false;
	w->work.func(&w->work);
}

/* #650 X8b: the XDR lit at 5K120 on B+C beside the panel on A, DP-2 without a sink; then the SKG plugged on DP-2. */
static void join_then_plug(struct fbside *p, struct fbside *f, struct fbside *g)
{
	setup_xdr(p, f, g, 1);
	plug(2, false);
	settle();
	CHECK(set_mode(f, &m5k_120) == 0 && dbl.dev.crtcs[1].state->dbl_joiner == 0x6);
	settle();
	CHECK(join_of(1).pipes == 0x6 && join_of(1).reserved == 0);
	f->connects = g->connects = 0;
	plug(2, true);
	/* every CRTC DP-2 could take is A (the panel's) or C (the XDR's secondary): held unreported */
	CHECK(g->connects == 0 && snapshot(g) == 0 && !snap.connected && snap.modeCount == 0);
	CHECK(join_of(2).waiting == 1 && join_of(2).waits == 1 && bsxe_kms.heads[2].present);
	CHECK(bsxe_kms.join_wait.pending && bsxe_kms.join_wait.delay == 5000);
	CHECK(bsxe_kms.recheck.pending && bsxe_kms.recheck.delay == 0);
	/* the next pass withdraws the XDR's joined mode: a new snapshot without it, still lit at 5K120 */
	CHECK(settle() == 1);
	CHECK(f->connects == 1 && snapshot(f) == 0 && snap.modeCount == 2 && mode_index(5120, 2880, 100000) < 0);
	CHECK(join_of(1).reserved == 1 && join_of(1).withheld == 1 && join_of(1).pipes == 0x6);
	CHECK(g->connects == 0 && join_of(2).waiting == 1);
}

/* #650 X8b: the XDR at 5K120, the SKG plugged: the XDR's joined mode is withdrawn, the 5K60 WindowServer applies
 * releases C, and DP-2 is reported and lights C at 5K60. Unplugged (its port reads no partner, so after one retry),
 * the XDR lists 5K120 again and the pass lights it on B+C before the one connect, which reports it current. */
static void test_join_yields_to_second_head(void)
{
	struct fbside p = { 0 }, f = { 0 }, g = { 0 };
	struct bsxe_kms_join_record j;
	struct BsxeKmsFlip req;

	join_then_plug(&p, &f, &g);
	/* WindowServer sets the offline mode on the unreported head: it still needs its pipe */
	CHECK(g.ops->disable(g.head) == 0 && !bsxe_kms.heads[2].declined);
	dbl.client->funcs->hotplug(dbl.client);
	CHECK(f.connects == 1 && join_of(1).reserved == 1 && join_of(2).waiting == 1 && join_of(2).waits == 1);
	CHECK(set_mode(&f, &m5k_60) == 0);
	CHECK(dbl.dev.crtcs[1].state->dbl_joiner == 0 && dbl.dev.crtcs[1].state->active);
	CHECK(!dbl.dev.crtcs[2].state->enable && !dbl.dev.crtcs[2].state->active);
	CHECK(join_of(1).pipes == 0x2 && bsxe_kms.recheck.pending && bsxe_kms.recheck.delay == 0);
	settle();
	CHECK(g.connects == 1 && snapshot(&g) == 0 && snap.connected && mode_index(5120, 2880, 0) >= 0);
	CHECK(mode_index(5120, 2880, 100000) < 0);	/* B is the XDR's: no pair for DP-2 either */
	j = join_of(2);
	CHECK(j.waiting == 0 && j.waits == 1 && j.wait_reported == 1 && j.wait_expired == 0 && j.wait_ms == 0);
	CHECK(set_mode(&g, &m5k_60) == 0 && dbl.dev.connectors[2].state->crtc == &dbl.dev.crtcs[2]);
	settle();
	CHECK(f.connects == 1 && join_of(1).withheld == 1);
	CHECK(f.ops->vblankEnable(f.head, 1) == 0 && g.ops->vblankEnable(g.head, 1) == 0);
	req = flipreq(&f, NULL, 5120, 2880);
	CHECK(f.ops->flip(f.head, &req) == 0);
	req = flipreq(&g, NULL, 5120, 2880);
	CHECK(g.ops->flip(g.head, &req) == 0);
	dbl_vblank(&dbl.dev.crtcs[1]);
	dbl_vblank(&dbl.dev.crtcs[2]);
	CHECK(f.dones == 1 && g.dones == 1);
	run_join_wait();				/* the bound passes after the wait ended: nothing counted */
	CHECK(join_of(2).wait_expired == 0 && !bsxe_kms.join_wait.pending);

	/* the SKG unplugged: its port reads no partner, reported at the first retry and off; the XDR's 5K120 returns */
	dbl_tcss[2] = 0;
	{
		ktime_t from = dbl.now_ns;
		int i;

		plug(2, false);
		CHECK(f.connects == 1 && g.connects == 1 && dbl.dev.crtcs[2].state->active);
		settle();
		CHECK(dbl.now_ns - from == (ktime_t)BSXE_KMS_HOLD_RETRY_MS * 1000000);
		CHECK(log_has("what=kms-hold-gone slot=2 n=1 ms=1000 tcss=0x0") && log_has("what=kms-join-back slot=1"));
		CHECK(f.connects == 2 && g.connects == 2 && snapshot(&f) == 0 && snap.modeCount == 3);
		i = mode_index(5120, 2880, 100000);
		CHECK(i >= 0 && (snap.modes[i].flags & BSXE_KMS_MODE_FLAG_CURRENT));
	}
	CHECK(bsxe_kms.heads[1].crtc == &dbl.dev.crtcs[1] && dbl.dev.crtcs[1].state->dbl_joiner == 0x6);
	CHECK(!bsxe_kms.heads[2].present && bsxe_kms.heads[2].crtc == NULL);
	CHECK(join_of(1).listed == 1 && join_of(1).reserved == 0 && join_of(1).pipes == 0x6);
	CHECK(set_mode(&f, &m5k_120) == 1);		/* WindowServer's set of the current mode: nothing to commit */
	CHECK(f.connects == 2);
	bsxe_kms_set_ext_joiner(0);
}

/* #650: a mode picked by hand while both monitors run is kept: the XDR moved to 5K60 when the SKG came, the owner
 * then chose 1080p and 5K60 again; with the SKG unplugged the 5K120 mode is listed again (one connect) and the XDR
 * stays at the owner's 5K60. */
static void test_join_back_keeps_hand_pick(void)
{
	struct fbside p = { 0 }, f = { 0 }, g = { 0 };
	unsigned logs;
	int commits;

	join_then_plug(&p, &f, &g);
	CHECK(set_mode(&f, &m5k_60) == 0);
	settle();
	CHECK(set_mode(&g, &m5k_60) == 0);
	settle();
	CHECK(set_mode(&f, &m1080_60) == 0 && dbl.dev.crtcs[1].state->mode.hdisplay == 1920);
	CHECK(set_mode(&f, &m5k_60) == 0);
	settle();
	commits = dbl.commits;
	logs = dbl_logs;
	dbl_tcss[2] = 0;
	plug(2, false);
	settle();
	CHECK(f.connects == 2 && snapshot(&f) == 0 && mode_index(5120, 2880, 100000) >= 0);
	CHECK(dbl.dev.crtcs[1].state->mode.clock == m5k_60.clock && dbl.dev.crtcs[1].state->dbl_joiner == 0);
	CHECK(dbl.commits == commits + 1);		/* the SKG's off only */
	for (unsigned i = logs; i < dbl_logs; i++)
		CHECK(!strstr(dbl_log[i % 64], "what=kms-join-back"));
	bsxe_kms_set_ext_joiner(0);
}

/* #650 X8b: the XDR does not leave its joined mode. Nobody sets a mode: the wait is counted expired at its bound,
 * DP-2 stays unreported and nothing more is armed; another hotplug pass keeps it so. The XDR's switch to 5K60 then
 * fails (a refused commit): still joined, still waiting, no pass. The next switch succeeds and DP-2 is reported. A
 * sink that leaves while it waits ends the wait unreported and the XDR's 5K120 returns. */
static void test_join_wait_bounded(void)
{
	struct fbside p = { 0 }, f = { 0 }, g = { 0 };
	struct bsxe_kms_join_record j;
	int commits;

	join_then_plug(&p, &f, &g);
	commits = dbl.commits;
	run_join_wait();
	j = join_of(2);
	CHECK(j.waiting == 1 && j.wait_expired == 1 && j.wait_ms >= 5000 && j.wait_reported == 0);
	CHECK(!bsxe_kms.join_wait.pending && !bsxe_kms.recheck.pending && dbl.commits == commits);
	CHECK(log_has("what=kms-join-wait-expired slot=2"));
	dbl.client->funcs->hotplug(dbl.client);
	CHECK(g.connects == 0 && join_of(2).waits == 1 && join_of(2).wait_expired == 1);
	CHECK(!bsxe_kms.join_wait.pending && !bsxe_kms.recheck.pending && f.connects == 1);

	dbl.commit_error = -EIO;
	CHECK(set_mode(&f, &m5k_60) == -EIO);
	CHECK(dbl.dev.crtcs[1].state->dbl_joiner == 0x6 && join_of(1).pipes == 0x6 && !bsxe_kms.recheck.pending);
	CHECK(g.connects == 0 && join_of(2).waiting == 1);
	CHECK(set_mode(&f, &m5k_60) == 0 && join_of(1).pipes == 0x2);
	settle();
	j = join_of(2);
	CHECK(g.connects == 1 && j.waiting == 0 && j.wait_reported == 1 && j.wait_expired == 1 && j.wait_ms >= 5000);
	CHECK(log_has("what=kms-join-wait-end slot=2"));
	bsxe_kms_set_ext_joiner(0);

	/* the sink leaves during the wait */
	join_then_plug(&p, &f, &g);
	plug(2, false);
	j = join_of(2);
	CHECK(j.waiting == 0 && j.wait_reported == 0 && g.connects == 0 && !bsxe_kms.heads[2].present);
	settle();
	CHECK(f.connects == 2 && snapshot(&f) == 0 && mode_index(5120, 2880, 100000) >= 0 && join_of(1).reserved == 0);
	CHECK(join_of(1).pipes == 0x6 && dbl.dev.crtcs[1].state->active);
	run_join_wait();
	CHECK(join_of(2).wait_expired == 0);
	bsxe_kms_set_ext_joiner(0);
}

/* #702: a framebuffer-only flip of the XDR at 5K120 (B+C joined) hands Linux what a compositor's page flip does
 * (drm_mode_atomic_ioctl with FB_ID and an event, no ALLOW_MODESET): one nonblocking commit, no check-only probe, a
 * state of the head's CRTC (for the event) and its primary plane only, no connector, and no CRTC flag that makes
 * intel_atomic_check recompute the pipe (mode, active, connectors, colour management). */
static struct { int calls, crtcs, planes, conns, flagged, allow_modeset; } flip_seen;
static int flip_state_rule(struct drm_atomic_state *state)
{
	flip_seen.calls++;
	flip_seen.allow_modeset += state->allow_modeset;
	for (int i = 0; i < state->n; i++) {
		const struct drm_crtc_state *cs = state->objs[i].new_state;

		if (state->objs[i].kind == DBL_PLANE) {
			flip_seen.planes++;
		} else if (state->objs[i].kind == DBL_CRTC) {
			flip_seen.crtcs++;
			flip_seen.flagged += cs->mode_changed || cs->active_changed || cs->connectors_changed ||
					     cs->color_mgmt_changed;
		} else {
			flip_seen.conns++;
		}
	}
	return linux_modeset_rule(state);
}

static void test_flip_state_5k(void)
{
	struct fbside p = { 0 }, f = { 0 }, g = { 0 };
	struct BsxeKmsFlip req;
	int commits, nonblocking, blocking, checks;

	setup_xdr(&p, &f, &g, 1);
	CHECK(set_mode(&f, &m5k_120) == 0 && dbl.dev.crtcs[1].state->dbl_joiner == 0x6);
	memset(&flip_seen, 0, sizeof(flip_seen));
	dbl.modeset_rule = flip_state_rule;
	commits = dbl.commits;
	nonblocking = dbl.nonblocking;
	blocking = dbl.blocking;
	checks = dbl.checks;
	req = flipreq(&f, NULL, 5120, 2880);
	CHECK(f.ops->flip(f.head, &req) == 0);
	dbl_vblank(&dbl.dev.crtcs[1]);
	CHECK(dbl.commits == commits + 1 && dbl.nonblocking == nonblocking + 1 && dbl.blocking == blocking &&
	      dbl.checks == checks);
	CHECK(flip_seen.calls == 1 && flip_seen.crtcs == 1 && flip_seen.planes == 1 && flip_seen.conns == 0 &&
	      flip_seen.flagged == 0 && flip_seen.allow_modeset == 0);
	bsxe_kms_set_ext_joiner(0);
}

/* #127 X4: the XDR lit at 5K120 on B uses B and C; the free mask leaves both out, so a third head gets no CRTC and no
 * check is tried; flips complete from the primary and vblank runs on it. */
static void test_joiner_free_mask_and_flips(void)
{
	struct fbside p = { 0 }, f = { 0 }, g = { 0 };
	struct bsxe_kms_join_record j;
	struct BsxeKmsFlip req;
	int checks;

	setup_xdr(&p, &f, &g, 1);
	CHECK(set_mode(&f, &m5k_120) == 0);
	CHECK(dbl.dev.connectors[1].state->crtc == &dbl.dev.crtcs[1] && dbl.dev.crtcs[1].state->dbl_joiner == 0x6);
	CHECK(!dbl.dev.crtcs[2].state->enable);			/* the secondary keeps its uapi state off */
	j = join_of(1);
	CHECK(j.pipes == 0x6 && j.primary == 1 && j.mode_joiner == 0x6 && j.moves == 0);
	CHECK(bsxe_kms_free_crtcs(&bsxe_kms.heads[2]) == 0);	/* A: the panel; B, C: the XDR */
	checks = dbl.checks;
	dbl.errors_logged = 0;
	CHECK(set_mode(&g, &m1080_60) == -ENOSPC && dbl.checks == checks && dbl.errors_logged == 1);

	CHECK(f.ops->vblankEnable(f.head, 1) == 0);
	CHECK(bsxe_kms.heads[1].vbl_crtc == &dbl.dev.crtcs[1]);
	req = flipreq(&f, NULL, 5120, 2880);
	CHECK(f.ops->flip(f.head, &req) == 0);
	dbl_vblank(&dbl.dev.crtcs[1]);
	CHECK(f.dones == 1 && f.vblanks >= 1);
	bsxe_kms_set_ext_joiner(0);
}

/* #127 X4: a head on C cannot be a joiner primary. Without the switch its 5K120 commit stays on C and Linux refuses
 * it; with the switch the same setMode moves the head to B in one commit (C off with its plane, B+C joined), and a
 * failed move leaves the head lit on C with its previous mode. The XDR is on C because a second monitor with a joined
 * mode of its own lit first and took B (bsxe_kms_first_crtc: such a monitor takes the lowest free CRTC). */
static void test_joiner_moves_off_c(void)
{
	struct fbside p = { 0 }, f = { 0 }, g = { 0 };
	struct bsxe_kms_join_record j;
	struct BsxeKmsPlan plan = { 0 };
	int commits;

	for (int on = 0; on < 2; on++) {
		setup_xdr(&p, &f, &g, (uint32_t)on);
		plug(2, true);
		CHECK(set_mode(&g, &m1080_60) == 0 && dbl.dev.connectors[2].state->crtc == &dbl.dev.crtcs[1]);
		CHECK(set_mode(&f, &m5k_60) == 0 && dbl.dev.connectors[1].state->crtc == &dbl.dev.crtcs[2]);
		CHECK(g.ops->disable(g.head) == 0);
		while (bsxe_kms.recheck.pending)
			run_recheck();
		CHECK(snapshot(&f) == 0 && snap.modeCount == 3);	/* B free again: the pair B+C is offered */
		if (on) {
			CHECK(f.ops->check(f.head, snap.epoch, (uint32_t)mode_index(5120, 2880, 100000), &plan) == 0);
			CHECK(join_of(1).check_joiner == 0x6 && dbl.dev.connectors[1].state->crtc == &dbl.dev.crtcs[2]);
			dbl.commit_error = -EIO;
			CHECK(set_mode(&f, &m5k_120) == -EIO);
			j = join_of(1);
			CHECK(j.moves == 1 && j.move_failed == 1 && j.moved_from == 2 && j.moved_to == 1 && j.move_rc == -EIO);
			CHECK(dbl.dev.connectors[1].state->crtc == &dbl.dev.crtcs[2] && dbl.dev.crtcs[2].state->active);
			CHECK(dbl.dev.crtcs[2].state->mode.clock == m5k_60.clock && bsxe_kms.heads[1].crtc == &dbl.dev.crtcs[2]);
		}
		commits = dbl.commits;
		CHECK(set_mode(&f, &m5k_120) == (on ? 0 : -EINVAL));
		if (!on) {
			CHECK(dbl.dev.connectors[1].state->crtc == &dbl.dev.crtcs[2] && bsxe_kms.heads[1].crtc == &dbl.dev.crtcs[2]);
			continue;
		}
		CHECK(dbl.commits == commits + 2);			/* the refused rate-only try, then the move */
		CHECK(dbl.dev.connectors[1].state->crtc == &dbl.dev.crtcs[1] && bsxe_kms.heads[1].crtc == &dbl.dev.crtcs[1]);
		CHECK(dbl.dev.crtcs[1].state->dbl_joiner == 0x6 && dbl.dev.crtcs[1].state->active);
		CHECK(!dbl.dev.crtcs[2].state->enable && !dbl.dev.crtcs[2].state->active && !dbl.dev.planes[2].state->fb);
		CHECK(dbl.dev.planes[1].state->fb && dbl.dev.planes[1].state->fb->width == 5120);
		j = join_of(1);
		CHECK(j.moves == 2 && j.move_failed == 1 && j.moved_from == 2 && j.moved_to == 1 && j.move_rc == 0);
		CHECK(j.pipes == 0x6 && j.primary == 1 && j.mode_joiner == 0x6);
		CHECK(dbl.dev.crtcs[0].state->active && dbl.dev.connectors[0].state->crtc == &dbl.dev.crtcs[0]);
	}
	bsxe_kms_set_ext_joiner(0);
}

/* #570 X8: the panel lit on A, the XDR on DP-1 and a second 5K sink on DP-2 (the SKG on TC2), each 5K60 on one pipe:
 * B and C, with and without the joiner switch; the panel keeps A, no pipe is left, and both externals' flips complete
 * on their own pipes. (The XDR's 5K120 withheld while C is held is test_joiner_mode_list.) */
static void test_two_5k60_beside_panel(void)
{
	for (uint32_t joiner = 0; joiner < 2; joiner++) {
		struct fbside p = { 0 }, f = { 0 }, g = { 0 };
		struct BsxeKmsFlip req;

		setup_xdr(&p, &f, &g, joiner);
		sink(2, true, 4, 3, xdr_modes);
		CHECK(set_mode(&f, &m5k_60) == 0);
		CHECK(set_mode(&g, &m5k_60) == 0);
		CHECK(dbl.dev.connectors[0].state->crtc == &dbl.dev.crtcs[0] && dbl.dev.crtcs[0].state->active);
		CHECK(dbl.dev.connectors[1].state->crtc == &dbl.dev.crtcs[1] && dbl.dev.crtcs[1].state->active);
		CHECK(dbl.dev.connectors[2].state->crtc == &dbl.dev.crtcs[2] && dbl.dev.crtcs[2].state->active);
		CHECK(dbl.dev.crtcs[1].state->dbl_joiner == 0 && dbl.dev.crtcs[2].state->dbl_joiner == 0);
		CHECK(dbl.dev.planes[1].state->fb && dbl.dev.planes[1].state->fb->width == 5120);
		CHECK(dbl.dev.planes[2].state->fb && dbl.dev.planes[2].state->fb->width == 5120);
		CHECK(bsxe_kms_free_crtcs(&bsxe_kms.heads[1]) == drm_crtc_mask(&dbl.dev.crtcs[1]));
		CHECK(bsxe_kms_free_crtcs(&bsxe_kms.heads[2]) == drm_crtc_mask(&dbl.dev.crtcs[2]));
		CHECK(f.ops->vblankEnable(f.head, 1) == 0 && g.ops->vblankEnable(g.head, 1) == 0);
		req = flipreq(&f, NULL, 5120, 2880);
		CHECK(f.ops->flip(f.head, &req) == 0);
		req = flipreq(&g, NULL, 5120, 2880);
		CHECK(g.ops->flip(g.head, &req) == 0);
		dbl_vblank(&dbl.dev.crtcs[1]);
		dbl_vblank(&dbl.dev.crtcs[2]);
		CHECK(f.dones == 1 && g.dones == 1 && f.vblanks >= 1 && g.vblanks >= 1);
		CHECK(bsxe_kms.heads[1].vbl_crtc == &dbl.dev.crtcs[1] && bsxe_kms.heads[2].vbl_crtc == &dbl.dev.crtcs[2]);
		bsxe_kms_set_ext_joiner(0);
	}
}

static int mst_admission_khz;
static int mst_admission_double(struct drm_atomic_state *state)
{
	int total = 0, ret = linux_modeset_rule(state);

	if (ret)
		return ret;
	for (int i = 0; i < state->dev->num_connectors; i++) {
		struct drm_connector *c = &state->dev->connectors[i];
		const struct drm_connector_state *cs = c->state;

		if (!c->dbl_registered || !c->dbl_mst)
			continue;
		for (int j = 0; j < state->n; j++)
			if (state->objs[j].kind == DBL_CONN && state->objs[j].obj == c)
				cs = state->objs[j].new_state;
		if (cs->crtc)
			total += dbl_crtc_new_or_cur(state, cs->crtc)->mode.clock;
	}
	return mst_admission_khz && total > mst_admission_khz ? -ENOSPC : 0;
}

/* Linux may destroy a stream connector and create a different object for the same still-connected sink before the
 * client callback. A report reference acquired first keeps the old object alive through remap; connector identity,
 * not EDID equality, advances the framebuffer epoch and the other stream remains lit. */
static void test_mst_recreated_connector_report_before_callback(void)
{
	struct fbside p = { 0 }, f = { 0 }, g = { 0 };
	struct drm_connector *held;
	struct drm_crtc *g_crtc;
	uint32_t f_epoch, g_epoch;

	setup(true, true, false);
	dbl_three_pipes();
	mst_stream(3, 1, true);
	mst_stream(4, 1, true);
	CHECK(bind(&p, 0, false) == 0 && bind(&f, 1, false) == 0 && bind(&g, 2, false) == 0);
	CHECK(slot_is(1, &dbl.dev.connectors[3]) && slot_is(2, &dbl.dev.connectors[4]));
	CHECK(set_mode(&f, &m5k_60) == 0 && set_mode(&g, &m5k_60) == 0);
	g_crtc = dbl.dev.connectors[4].state->crtc;
	CHECK(snapshot(&f) == 0);
	f_epoch = snap.epoch;
	CHECK(snapshot(&g) == 0);
	g_epoch = snap.epoch;

	held = bsxe_kms_slot_connector_get(1);
	CHECK(held == &dbl.dev.connectors[3] && held->refs == 2);
	mst_stream_clone(5, 1, 3);
	dbl.dev.connectors[3].dbl_registered = false;
	dbl.client->funcs->hotplug(dbl.client);
	CHECK(slot_is(1, &dbl.dev.connectors[5]));
	CHECK(snapshot(&f) == 0 && snap.connected && snap.epoch == f_epoch + 1 && f.connects == 1);
	CHECK(dbl.dev.connectors[5].state->crtc == NULL);
	CHECK(!held->dbl_destroyed && held->base.id == 73 && held->state != NULL);
	bsxe_kms_slot_connector_put(held);
	CHECK(dbl.dev.connectors[3].dbl_destroyed && dbl.dev.connectors[3].state == NULL);
	CHECK(set_mode(&f, &m5k_60) == 0);
	CHECK(slot_is(2, &dbl.dev.connectors[4]) && dbl.dev.connectors[4].state->crtc == g_crtc && g_crtc->state->active);
	CHECK(snapshot(&g) == 0 && snap.epoch == g_epoch && g.connects == 0);
}

/* The opposite order removes the old object in one client callback and creates the replacement in the next. A report
 * acquired after each callback sees only the committed slot object, and the destructive double frees the old one. */
static void test_mst_recreated_connector_callback_before_report(void)
{
	struct fbside f = { 0 };
	struct drm_connector *current;
	struct dbl_sink same_sink;
	uint32_t epoch;

	setup(false, true, false);
	dbl_three_pipes();
	sink(1, false, 0, 0, NULL);
	mst_stream(3, 1, true);
	CHECK(bind(&f, 1, false) == 0);
	CHECK(snapshot(&f) == 0);
	epoch = snap.epoch;
	same_sink = dbl.sinks[3];
	dbl.dev.connectors[3].dbl_registered = false;
	dbl.client->funcs->hotplug(dbl.client);
	CHECK(dbl.dev.connectors[3].dbl_destroyed);
	CHECK(snapshot(&f) == 0 && !snap.connected && snap.epoch == epoch + 1 && f.connects == 1);
	current = bsxe_kms_slot_connector_get(1);
	CHECK(current == &dbl.dev.connectors[1]);
	bsxe_kms_slot_connector_put(current);

	mst_stream(5, 1, true);
	dbl.sinks[5] = same_sink;
	dbl.client->funcs->hotplug(dbl.client);
	CHECK(slot_is(1, &dbl.dev.connectors[5]));
	CHECK(snapshot(&f) == 0 && snap.connected && snap.epoch == epoch + 2 && f.connects == 2);
	current = bsxe_kms_slot_connector_get(1);
	CHECK(current == &dbl.dev.connectors[5] && !current->dbl_destroyed);
	bsxe_kms_slot_connector_put(current);
}

/* All connected outputs outrank a registered disconnected stream object. When the fourth topology object appears,
 * the stale stream loses slot 3 and the new connected stream receives its framebuffer callback there. */
static void test_mst_disconnected_slot_eviction(void)
{
	struct fbside p = { 0 }, f = { 0 }, g = { 0 }, h = { 0 };

	setup(true, true, true);
	dbl_three_pipes();
	mst_stream(3, 1, false);
	mst_stream(4, 1, true);
	CHECK(bind(&p, 0, false) == 0 && bind(&f, 1, false) == 0 && bind(&g, 2, false) == 0 &&
	      bind(&h, 3, false) == 0);
	CHECK(slot_is(1, &dbl.dev.connectors[4]));
	CHECK(slot_is(2, &dbl.dev.connectors[2]));
	CHECK(slot_is(3, &dbl.dev.connectors[3]));
	mst_stream(5, 1, true);
	dbl.client->funcs->hotplug(dbl.client);
	CHECK(slot_is(1, &dbl.dev.connectors[4]));
	CHECK(slot_is(2, &dbl.dev.connectors[2]));
	CHECK(slot_is(3, &dbl.dev.connectors[5]));
	CHECK(h.connects == 1 && snapshot(&h) == 0 && snap.connected);
}

/* This synthetic final-check refusal does not model Linux PBN, VCPI slots, DSC or FEC overhead. It verifies only the
 * bridge's production rollback contract when Linux rejects a second MST stream after another stream is active. */
static void test_mst_atomic_rejection_rollback(void)
{
	struct fbside p = { 0 }, f = { 0 }, g = { 0 };
	int commits;

	setup(true, true, false);
	dbl_three_pipes();
	mst_stream(3, 1, true);
	mst_stream(4, 1, true);
	CHECK(bind(&p, 0, false) == 0 && bind(&f, 1, false) == 0 && bind(&g, 2, false) == 0);
	dbl.modeset_rule = mst_admission_double;
	mst_admission_khz = 1500000;
	CHECK(set_mode(&f, &m5k_60) == 0);
	commits = dbl.commits;
	CHECK(set_mode(&g, &m5k_60) == -ENOSPC && dbl.commits == commits);
	CHECK(dbl.dev.connectors[3].state->crtc && dbl.dev.connectors[3].state->crtc->state->active);
	CHECK(dbl.dev.connectors[4].state->crtc == NULL && dbl.dev.crtcs[0].state->active);
	mst_admission_khz = 0;
}

/* MST streams use the same hardware joiner candidates as SST. A 5K120 stream reserves two adjacent pipes when they
 * are free, and is refused before commit when the panel and another external head leave no joined pair. */
static void test_mst_joined_pipe_candidates(void)
{
	struct fbside p = { 0 }, f = { 0 }, g = { 0 };
	struct drm_crtc *crtc;

	setup(false, true, false);
	dbl_three_pipes();
	dbl.joiner_khz = 1305600;
	bsxe_kms_set_ext_joiner(1);
	mst_stream(3, 1, true);
	sink(3, true, 4, 3, xdr_modes);
	CHECK(bind(&f, 1, false) == 0);
	CHECK(bsxe_kms_joined_pipes(&dbl.dev.connectors[3], &m5k_120) == 2);
	CHECK(set_mode(&f, &m5k_120) == 0);
	crtc = dbl.dev.connectors[3].state->crtc;
	CHECK(crtc && __builtin_popcount(crtc->state->dbl_joiner) == 2);

	setup(true, true, true);
	dbl_three_pipes();
	dbl.joiner_khz = 1305600;
	bsxe_kms_set_ext_joiner(1);
	mst_stream(3, 1, true);
	sink(3, true, 4, 3, xdr_modes);
	CHECK(bind(&p, 0, false) == 0 && bind(&f, 1, false) == 0 && bind(&g, 2, false) == 0);
	CHECK(set_mode(&g, &m5k_60) == 0);
	CHECK(set_mode(&f, &m5k_120) == -EINVAL);
	CHECK(dbl.dev.connectors[3].state->crtc == NULL && dbl.dev.crtcs[0].state->active);
	bsxe_kms_set_ext_joiner(0);
}

/* A topology replacement is itself atomic from the framebuffer's point of view. If disabling the old SST connector
 * fails, its slot, pipe and picture remain unchanged; the next hotplug pass can replace it with the MST stream. */
static void test_mst_slot_remap_rollback(void)
{
	struct fbside f = { 0 };
	struct drm_crtc *old_crtc;

	setup(false, true, false);
	dbl_three_pipes();
	CHECK(bind(&f, 1, false) == 0 && set_mode(&f, &m5k_60) == 0);
	old_crtc = dbl.dev.connectors[1].state->crtc;
	mst_stream(3, 1, true);
	dbl.commit_error = -EIO;
	dbl.client->funcs->hotplug(dbl.client);
	CHECK(slot_is(1, &dbl.dev.connectors[1]));
	CHECK(dbl.dev.connectors[1].state->crtc == old_crtc && old_crtc->state->active);
	CHECK(log_has("what=kms-slot slot=1 old=71 new=73 mst=1"));

	dbl.client->funcs->hotplug(dbl.client);
	CHECK(slot_is(1, &dbl.dev.connectors[3]));
	CHECK(!old_crtc->state->active && dbl.dev.connectors[1].state->crtc == NULL);
	CHECK(snapshot(&f) == 0 && snap.connected);
}

/* Linux retains a disconnected MST connector while a replacement stream appears on the same branch. The candidate
 * map moves the retained object to a free slot; a failed disable must leave the complete old ownership map intact. */
static void test_mst_retained_move_disable_failure(void)
{
	struct fbside f = { 0 }, g = { 0 }, h = { 0 };
	struct drm_crtc *old_crtc;

	setup(false, true, true);
	dbl_three_pipes();
	mst_stream(3, 1, true);
	CHECK(bind(&f, 1, false) == 0 && bind(&g, 2, false) == 0 && bind(&h, 3, false) == 0);
	CHECK(slot_is(1, &dbl.dev.connectors[3]) && slot_is(2, &dbl.dev.connectors[2]) && slot_is(3, NULL));
	CHECK(set_mode(&f, &m5k_60) == 0);
	old_crtc = dbl.dev.connectors[3].state->crtc;

	sink(3, false, 2, 3, dp_modes);
	mst_stream(4, 1, true);
	dbl.commit_error = -EIO;
	dbl.client->funcs->hotplug(dbl.client);
	CHECK(slot_is(1, &dbl.dev.connectors[3]) && slot_is(2, &dbl.dev.connectors[2]) && slot_is(3, NULL));
	CHECK(dbl.dev.connectors[3].state->crtc == old_crtc && old_crtc->state->active);
	CHECK(log_has("what=kms-slot slot=1 old=73 new=74 mst=1"));

	dbl.client->funcs->hotplug(dbl.client);
	CHECK(slot_is(1, &dbl.dev.connectors[4]) && slot_is(2, &dbl.dev.connectors[2]) &&
	      slot_is(3, &dbl.dev.connectors[3]));
	CHECK(!old_crtc->state->active && dbl.dev.connectors[3].state->crtc == NULL);
}

/* Closing the lid releases pipe A through the panel head's production disable path. Linux can then move the XDR's
 * joined mode to A+B while the second 5K60 output remains on C: three pipes, two external pictures. */
static void test_lid_closed_joiner_reallocation(void)
{
	struct fbside p = { 0 }, f = { 0 }, g = { 0 };

	setup_xdr(&p, &f, &g, 1);
	CHECK(set_mode(&f, &m5k_60) == 0 && set_mode(&g, &m5k_60) == 0);
	CHECK(p.ops->disable(p.head) == 0);
	while (bsxe_kms.recheck.pending)
		run_recheck();
	CHECK(snapshot(&f) == 0 && mode_index(5120, 2880, 100000) >= 0);
	CHECK(set_mode(&f, &m5k_120) == 0);
	CHECK(dbl.dev.connectors[1].state->crtc == &dbl.dev.crtcs[0]);
	CHECK(dbl.dev.crtcs[0].state->dbl_joiner == 0x3);
	CHECK(dbl.dev.connectors[2].state->crtc == &dbl.dev.crtcs[2] && dbl.dev.crtcs[2].state->active);
	bsxe_kms_set_ext_joiner(0);
}

/* The lid closed beside two monitors: the panel disabled by its framebuffer, the XDR at 5K120 on A+B (it moved to A
 * for the pair) and the second monitor at 5K60 on C. Passes are left armed for the caller. */
static void lid_closed_joined(struct fbside *p, struct fbside *f, struct fbside *g)
{
	setup_xdr(p, f, g, 1);
	CHECK(set_mode(f, &m5k_60) == 0 && set_mode(g, &m5k_60) == 0);
	CHECK(p->ops->disable(p->head) == 0 && bsxe_kms.heads[0].declined);
	settle();
	CHECK(set_mode(f, &m5k_120) == 0 && dbl.dev.crtcs[0].state->dbl_joiner == 0x3);
	CHECK(bsxe_kms.heads[1].crtc == &dbl.dev.crtcs[0] && dbl.dev.connectors[2].state->crtc == &dbl.dev.crtcs[2]);
}

/* bsxe_kms_op_reclaim and bsxe_kms_yield_crtc when the lid opens with every pipe in use by the monitors. With the
 * lid closed the hotplug pass already holds the disabled panel unreported and withdraws nothing for it. The reclaim
 * counts the panel again and restarts its wait; the pass withdraws the XDR's joined mode; the 5K60 WindowServer then
 * applies turns A off and lights B in one commit; the panel is reported and lights A; the second monitor's CRTC
 * takes no commit. Closing the lid again lights the XDR's 5K120 on A+B once more. Operation budget: the reclaim runs
 * no check, commit or detect; the XDR's release is one refused rate-only request and one modeset commit; the panel's
 * light is one check and one commit. */
static void test_lid_open_reclaims_pipe(void)
{
	struct fbside p = { 0 }, f = { 0 }, g = { 0 };
	struct bsxe_kms_join_record j;
	int commits, checks, probes;
	uint32_t epoch;

	lid_closed_joined(&p, &f, &g);
	settle();
	CHECK(snapshot(&p) == 0 && !snap.connected && join_of(0).waiting == 1 && join_of(0).waits == 1);
	epoch = snap.epoch;
	CHECK(snapshot(&f) == 0 && mode_index(5120, 2880, 100000) >= 0 && join_of(1).reserved == 0);
	run_join_wait();				/* nobody waits for the closed panel: its bound passes */
	CHECK(join_of(0).wait_expired == 1 && dbl.dev.crtcs[0].state->dbl_joiner == 0x3);

	p.connects = f.connects = g.connects = 0;
	commits = dbl.commits;
	checks = dbl.checks;
	probes = dbl.probes;
	CHECK(p.ops->reclaim(p.head, 1) == 1 && !bsxe_kms.heads[0].declined);
	CHECK(dbl.commits == commits && dbl.checks == checks && dbl.probes == probes && p.connects == 0);
	CHECK(snapshot(&p) == 0 && !snap.connected && snap.epoch == epoch);
	CHECK(join_of(0).waits == 2 && bsxe_kms.recheck.pending && bsxe_kms.recheck.delay == 0);
	CHECK(p.ops->reclaim(p.head, 1) == 1 && join_of(0).waits == 2);	/* held and counted already */
	settle();
	CHECK(f.connects == 1 && p.connects == 0 && g.connects == 0);
	CHECK(snapshot(&f) == 0 && mode_index(5120, 2880, 100000) < 0);
	CHECK(join_of(1).reserved == 1 && join_of(1).withheld == 1 && join_of(1).pipes == 0x3);
	CHECK(bsxe_kms.join_wait.pending && bsxe_kms.join_wait.delay == 5000);	/* the bound runs from the reclaim */

	commits = dbl.commits;
	/* same size, another rate: bsxe_kms_set_mode first asks for a rate-only change, which Linux refuses without a
	 * modeset (the pair ends), then commits the modeset */
	CHECK(set_mode(&f, &m5k_60) == 0 && dbl.commits == commits + 2);
	CHECK(bsxe_kms.heads[1].crtc == &dbl.dev.crtcs[1] && dbl.dev.connectors[1].state->crtc == &dbl.dev.crtcs[1]);
	CHECK(dbl.dev.crtcs[1].state->active && dbl.dev.crtcs[1].state->dbl_joiner == 0);
	CHECK(!dbl.dev.crtcs[0].state->enable && !dbl.dev.crtcs[0].state->active);
	j = join_of(1);
	CHECK(j.moved_from == 0 && j.moved_to == 1 && j.move_rc == 0 && j.pipes == 0x2);
	settle();
	CHECK(p.connects == 1 && snapshot(&p) == 0 && snap.connected && snap.epoch == epoch + 1);
	j = join_of(0);
	CHECK(j.waiting == 0 && j.wait_reported == 1 && j.wait_expired == 1);
	CHECK(log_has("what=kms-join-wait-end slot=0 ms=0 reported=1 expired=0"));

	commits = dbl.commits;
	checks = dbl.checks;
	CHECK(set_mode(&p, &m2880_120) == 0 && dbl.checks == checks + 1 && dbl.commits == commits + 1);
	CHECK(bsxe_kms.heads[0].crtc == &dbl.dev.crtcs[0] && dbl.dev.crtcs[0].state->active);
	CHECK(dbl.dev.crtcs[0].state->dbl_joiner == 0);
	settle();
	CHECK(dbl.dev.connectors[2].state->crtc == &dbl.dev.crtcs[2] && dbl.dev.crtcs[2].state->active);
	CHECK(g.connects == 0 && f.connects == 1 && join_of(1).withheld == 1);

	/* the lid closes again: A is free, the XDR's 5K120 is listed and the pass lights it on A+B */
	CHECK(p.ops->disable(p.head) == 0);
	settle();
	CHECK(log_has("what=kms-join-back slot=1"));
	CHECK(bsxe_kms.heads[1].crtc == &dbl.dev.crtcs[0] && dbl.dev.crtcs[0].state->dbl_joiner == 0x3);
	CHECK(dbl.dev.connectors[2].state->crtc == &dbl.dev.crtcs[2] && dbl.dev.crtcs[2].state->active);
	bsxe_kms_set_ext_joiner(0);
}

/* bsxe_kms_op_reclaim away from the held case. A lit head changes nothing. With a pipe free (the monitors on B and C
 * at 5K60) it answers 0 and keeps the snapshot, and the pass withdraws the XDR's joined mode before the panel lights
 * A. When the XDR lit 5K120 on A+B and the lid opens before a pass ran, the reclaim itself replaces the snapshot, so
 * the mode set WindowServer still holds is refused as stale instead of finding no CRTC. */
static void test_reclaim_unheld(void)
{
	struct fbside p = { 0 }, f = { 0 }, g = { 0 };
	uint32_t epoch;
	int commits;

	setup_xdr(&p, &f, &g, 1);
	CHECK(set_mode(&f, &m5k_60) == 0 && set_mode(&g, &m5k_60) == 0);
	settle();
	CHECK(p.ops->reclaim(p.head, 1) == 0 && !bsxe_kms.recheck.pending);
	CHECK(p.ops->disable(p.head) == 0);
	settle();
	CHECK(snapshot(&f) == 0 && mode_index(5120, 2880, 100000) >= 0);
	CHECK(snapshot(&p) == 0 && snap.connected);
	epoch = snap.epoch;
	CHECK(p.ops->reclaim(p.head, 1) == 0 && !bsxe_kms.heads[0].declined && join_of(0).waits == 0);
	CHECK(snapshot(&p) == 0 && snap.connected && snap.epoch == epoch);
	settle();
	CHECK(join_of(1).reserved == 1 && snapshot(&f) == 0 && mode_index(5120, 2880, 100000) < 0);
	CHECK(set_mode(&p, &m2880_120) == 0 && bsxe_kms.heads[0].crtc == &dbl.dev.crtcs[0]);
	bsxe_kms_set_ext_joiner(0);

	lid_closed_joined(&p, &f, &g);
	CHECK(bsxe_kms.recheck.pending && snapshot(&p) == 0 && snap.connected);
	epoch = snap.epoch;
	p.connects = 0;
	commits = dbl.commits;
	CHECK(p.ops->reclaim(p.head, 1) == 1 && p.connects == 0 && join_of(0).waits == 1);
	CHECK(snapshot(&p) == 0 && !snap.connected && snap.modeCount == 0 && snap.epoch == epoch + 1);
	CHECK(p.ops->setMode(p.head, epoch, 0, &p.memory, 2880 * 4) == -ESTALE && dbl.commits == commits);
	settle();
	CHECK(p.connects == 0 && join_of(0).waiting == 1 && join_of(1).withheld == 1);
	bsxe_kms_set_ext_joiner(0);
}

/* bsxe_kms_op_reclaim with want 0: the lid opens beside two monitors that hold every pipe and closes again before the
 * panel is lit (WindowServer needs a second or more to move the XDR off its joined mode). The reclaim counted the
 * panel and the pass withdrew the XDR's 5K120; the close ends the count without a commit, a check or a detect. In the
 * first order WindowServer's 5K60 for the withdrawn mode arrives after the close: the XDR keeps pipe A (nothing is
 * given up for a panel nobody wants), the pass lists 5K120 again and returns the XDR to it on A+B, and the panel ends
 * held unreported as before the lid opened. In the second order the pass runs first: 5K120 is listed again while the
 * XDR still runs it, and the 5K60 from the older snapshot is refused as stale. A lit panel is not declined by the
 * call; its disable does that. */
static void test_lid_closes_before_panel_relights(void)
{
	for (int pass_first = 0; pass_first < 2; pass_first++) {
		struct fbside p = { 0 }, f = { 0 }, g = { 0 };
		int commits, checks, probes, index;
		uint32_t epoch, moves;
		unsigned logs;

		lid_closed_joined(&p, &f, &g);
		settle();
		CHECK(p.ops->reclaim(p.head, 1) == 1);
		settle();
		CHECK(snapshot(&f) == 0 && mode_index(5120, 2880, 100000) < 0 && join_of(1).reserved == 1);
		epoch = snap.epoch;
		index = mode_index(5120, 2880, 0);

		commits = dbl.commits;
		checks = dbl.checks;
		probes = dbl.probes;
		logs = dbl_logs;
		moves = join_of(1).moves;
		CHECK(p.ops->reclaim(p.head, 0) == 0 && bsxe_kms.heads[0].declined && bsxe_kms.heads[0].waiting);
		CHECK(dbl.commits == commits && dbl.checks == checks && dbl.probes == probes);
		CHECK(bsxe_kms.recheck.pending && bsxe_kms.recheck.delay == 0);
		bsxe_kms.recheck.pending = false;
		CHECK(p.ops->reclaim(p.head, 0) == 0 && !bsxe_kms.recheck.pending);	/* declined already: no pass */
		bsxe_kms.recheck.pending = true;
		if (pass_first) {
			settle();
			CHECK(snapshot(&f) == 0 && mode_index(5120, 2880, 100000) >= 0 && snap.epoch == epoch + 1);
			CHECK(f.ops->setMode(f.head, epoch, (uint32_t)index, &f.memory, 5120 * 4) == -ESTALE);
			CHECK(dbl.commits == commits);
		} else {
			CHECK(set_mode(&f, &m5k_60) == 0 && bsxe_kms.heads[1].crtc == &dbl.dev.crtcs[0]);
			CHECK(join_of(1).moves == moves && dbl.dev.crtcs[0].state->dbl_joiner == 0);
			settle();
			CHECK(log_has("what=kms-join-back slot=1"));
			CHECK(snapshot(&f) == 0 && mode_index(5120, 2880, 100000) >= 0);
		}
		CHECK(bsxe_kms.heads[1].crtc == &dbl.dev.crtcs[0] && dbl.dev.crtcs[0].state->dbl_joiner == 0x3);
		CHECK(dbl.dev.crtcs[0].state->mode.clock == m5k_120.clock && join_of(1).reserved == 0);
		CHECK(dbl.dev.connectors[2].state->crtc == &dbl.dev.crtcs[2] && dbl.dev.crtcs[2].state->active);
		CHECK(snapshot(&p) == 0 && !snap.connected && join_of(0).waiting == 1 && bsxe_kms.heads[0].declined);
		for (unsigned i = logs; i < dbl_logs; i++)
			CHECK(!strstr(dbl_log[i % 64], "what=kms-join-move"));

		/* the lid opens again: the panel is counted and held as after the first reclaim */
		CHECK(p.ops->reclaim(p.head, 1) == 1 && !bsxe_kms.heads[0].declined);
		settle();
		CHECK(snapshot(&f) == 0 && mode_index(5120, 2880, 100000) < 0);
		bsxe_kms_set_ext_joiner(0);
	}

	{
		struct fbside p = { 0 }, f = { 0 }, g = { 0 };

		setup_xdr(&p, &f, &g, 1);
		settle();
		CHECK(bsxe_kms.heads[0].crtc && p.ops->reclaim(p.head, 0) == 0);
		CHECK(!bsxe_kms.heads[0].declined && !bsxe_kms.recheck.pending);
		bsxe_kms_set_ext_joiner(0);
	}
}

static struct fbside *lid_side;
static void lid_opens_now(void)
{
	CHECK(lid_side->ops->reclaim(lid_side->head, 1) == 0);
}

/* bsxe_kms_join_back against a reclaim that lands while the pass probes the XDR. After one lid cycle the XDR runs
 * 5K60 on B with its return to 5K120 armed, and the panel is lit on A. The lid closes, and opens again while the
 * close's pass is between the XDR's probe, which counted no head in need of a pipe, and its return: pipe A is free,
 * so the reclaim answers 0 and the framebuffer raises the panel's connect. The pass does not light 5K120 on A+B over
 * that answer: the XDR stays on B with no commit, the pass the reclaim scheduled withdraws 5K120 again, and the
 * panel's mode set lights A. The return stays armed and runs when the lid next closes. */
static void test_join_back_yields_to_reclaim(void)
{
	struct fbside p = { 0 }, f = { 0 }, g = { 0 };
	unsigned logs;
	int commits;

	lid_closed_joined(&p, &f, &g);
	settle();
	CHECK(p.ops->reclaim(p.head, 1) == 1);
	settle();
	CHECK(set_mode(&f, &m5k_60) == 0 && bsxe_kms.heads[1].crtc == &dbl.dev.crtcs[1]);
	settle();
	CHECK(set_mode(&p, &m2880_120) == 0 && bsxe_kms.heads[0].crtc == &dbl.dev.crtcs[0]);
	settle();

	CHECK(p.ops->disable(p.head) == 0 && bsxe_kms.heads[0].declined && bsxe_kms.recheck.pending);
	commits = dbl.commits;
	logs = dbl_logs;
	lid_side = &p;
	dbl.probe_fn = lid_opens_now;
	run_recheck();
	CHECK(!dbl.probe_fn && !bsxe_kms.heads[0].declined);
	CHECK(dbl.commits == commits && bsxe_kms.heads[1].crtc == &dbl.dev.crtcs[1]);
	CHECK(dbl.dev.crtcs[1].state->dbl_joiner == 0 && !dbl.dev.crtcs[0].state->active);
	settle();
	for (unsigned i = logs; i < dbl_logs; i++)
		CHECK(!strstr(dbl_log[i % 64], "what=kms-join-back"));
	CHECK(snapshot(&f) == 0 && mode_index(5120, 2880, 100000) < 0 && join_of(1).reserved == 1);
	CHECK(snapshot(&p) == 0 && snap.connected);
	CHECK(set_mode(&p, &m2880_120) == 0 && bsxe_kms.heads[0].crtc == &dbl.dev.crtcs[0]);
	CHECK(bsxe_kms.heads[1].crtc == &dbl.dev.crtcs[1] && dbl.dev.crtcs[1].state->active);
	settle();

	CHECK(p.ops->disable(p.head) == 0);
	settle();
	CHECK(log_has("what=kms-join-back slot=1"));
	CHECK(bsxe_kms.heads[1].crtc == &dbl.dev.crtcs[0] && dbl.dev.crtcs[0].state->dbl_joiner == 0x3);
	bsxe_kms_set_ext_joiner(0);
}

static uint32_t checked_crtcs;	/* the CRTCs the newest checked state enables */
static int checked_crtcs_rule(struct drm_atomic_state *state)
{
	struct drm_crtc *crtc;
	struct drm_crtc_state *new_crtc_state;
	int i;

	checked_crtcs = 0;
	for_each_new_crtc_in_state(state, crtc, new_crtc_state, i)
		if (new_crtc_state->enable)
			checked_crtcs |= drm_crtc_mask(crtc);
	return linux_modeset_rule(state);
}

/* bsxe_kms_first_crtc: the first-light CRTC when WindowServer lights the monitor that cannot join before the XDR.
 * That monitor (no mode above one pipe's dot clock) takes the highest free CRTC, C, and its check op plans the same
 * CRTC; the XDR, whose 5K120 is a joined mode, takes the lowest, B, beside the panel on A. With the lid closed, A+B is
 * then free for the XDR's 5K120. In ascending order for every head the monitors ended on B and C the other way
 * round, and the XDR on C had no second pipe. Without the joiner switch every head keeps the ascending order. */
static void test_first_light_pipe_order(void)
{
	struct fbside p = { 0 }, f = { 0 }, g = { 0 };
	struct BsxeKmsPlan plan = { 0 };

	setup_xdr(&p, &f, &g, 1);
	settle();
	dbl.modeset_rule = checked_crtcs_rule;
	CHECK(snapshot(&g) == 0 && join_of(2).listed == 0 && join_of(2).withheld == 0);
	CHECK(g.ops->check(g.head, snap.epoch, (uint32_t)mode_index(5120, 2880, 0), &plan) == 0 && checked_crtcs == 0x4);
	CHECK(set_mode(&g, &m5k_60) == 0 && bsxe_kms.heads[2].crtc == &dbl.dev.crtcs[2]);
	settle();
	CHECK(snapshot(&f) == 0 && join_of(1).withheld == 1);
	CHECK(f.ops->check(f.head, snap.epoch, (uint32_t)mode_index(5120, 2880, 0), &plan) == 0 && checked_crtcs == 0x2);
	CHECK(set_mode(&f, &m5k_60) == 0 && bsxe_kms.heads[1].crtc == &dbl.dev.crtcs[1]);
	CHECK(bsxe_kms.heads[0].crtc == &dbl.dev.crtcs[0]);
	settle();
	CHECK(p.ops->disable(p.head) == 0);
	settle();
	CHECK(snapshot(&f) == 0 && mode_index(5120, 2880, 100000) >= 0);
	CHECK(set_mode(&f, &m5k_120) == 0 && bsxe_kms.heads[1].crtc == &dbl.dev.crtcs[0]);
	CHECK(dbl.dev.crtcs[0].state->dbl_joiner == 0x3 && dbl.dev.crtcs[2].state->active);
	bsxe_kms_set_ext_joiner(0);

	setup_xdr(&p, &f, &g, 0);
	CHECK(set_mode(&g, &m5k_60) == 0 && bsxe_kms.heads[2].crtc == &dbl.dev.crtcs[1]);
}

/* #127 X4, bigsurf-fec-warm: the XDR's DPCD sequence on pipe B (CRTC 1, connector 1) for each option. Off, and for
 * the first enable, a non-FEC switch, a FEC-to-non-FEC switch and a wake from display off, the sequence is Linux's
 * single commit; options 1 and 2 put the off commit and the hold (and option 2 the LTTPR, D0 and caps steps) before a
 * modeset that turns FEC on from a live link; a failed modeset puts the old mode back on. */
#define OPS(...) ((const struct dbl_dp_op[]){ __VA_ARGS__ })
static bool dp_ops_are(const struct dbl_dp_op *want, int n)
{
	bool same = dbl_dp_n == n;

	for (int i = 0; same && i < n; i++)
		same = dbl_dp_ops[i].kind == want[i].kind && dbl_dp_ops[i].at == want[i].at &&
		       dbl_dp_ops[i].addr == want[i].addr && dbl_dp_ops[i].val == want[i].val;
	if (!same)
		for (int i = 0; i < dbl_dp_n && i < DBL_DP_OPS; i++)
			fprintf(stderr, "  op %d: %c %d 0x%x %u\n", i, dbl_dp_ops[i].kind, dbl_dp_ops[i].at,
				dbl_dp_ops[i].addr, dbl_dp_ops[i].val);
	return same;
}
static struct bsxe_kms_fec_warm_record warm_of(uint32_t slot)
{
	struct bsxe_kms_fec_warm_record w;

	bsxe_kms_fec_warm_result(slot, &w);
	return w;
}
static void arm_commit_eio(void)
{
	dbl.commit_error = -EIO;
}
/* Linux's commits on CRTC 1: a disable of a non-FEC or a FEC link, an enable of a non-FEC or a FEC link */
#define L_OFF { 'L', 1, DP_SET_POWER, DP_SET_POWER_D3 }
#define L_OFF_FEC L_OFF, { 'L', 1, DP_FEC_CONFIGURATION, 0 }
#define L_ON { 'L', 1, DP_SET_POWER, DP_SET_POWER_D0 }, { 'T', 1, 0, 0 }
#define L_ON_FEC { 'L', 1, DP_SET_POWER, DP_SET_POWER_D0 }, { 'L', 1, DP_FEC_CONFIGURATION, 1 }, { 'T', 1, 0, 0 }
static void test_fec_warm(void)
{
	for (uint32_t opt = 0; opt < 3; opt++) {
		struct fbside p = { 0 }, f = { 0 }, g = { 0 };
		struct bsxe_kms_fec_warm_record w;

		setup_xdr(&p, &f, &g, 1);
		dbl.fec_khz = 1305600;
		bsxe_kms_set_fec_warm(opt, 700);
		dbl_dp_n = 0;
		CHECK(set_mode(&f, &m1080_60) == 0);			/* the first enable: Linux's alone */
		CHECK(dp_ops_are(OPS(L_ON), 2));
		dbl_dp_n = 0;
		CHECK(set_mode(&f, &m5k_60) == 0);			/* a switch without FEC: Linux's alone */
		CHECK(dp_ops_are(OPS(L_OFF, L_ON), 3));
		CHECK(warm_of(1).runs == 0);
		dbl_dp_n = 0;
		dbl_dpcd_fail = 2;					/* option 2's D0: the sink answers the third */
		CHECK(set_mode(&f, &m5k_120) == 0);
		dbl_dpcd_fail = 0;
		if (opt == 0)
			CHECK(dp_ops_are(OPS(L_OFF, L_ON_FEC), 4));
		else if (opt == 1)
			CHECK(dp_ops_are(OPS(L_OFF, { 'S', -1, 0, 700 }, L_ON_FEC), 5));
		else
			CHECK(dp_ops_are(OPS(L_OFF, { 'W', 1, DP_PHY_REPEATER_MODE, DP_PHY_REPEATER_MODE_TRANSPARENT },
					     { 'S', -1, 0, 700 }, { 'F', 1, DP_SET_POWER, DP_SET_POWER_D0 },
					     { 'S', -1, 0, 1 }, { 'F', 1, DP_SET_POWER, DP_SET_POWER_D0 },
					     { 'S', -1, 0, 1 }, { 'W', 1, DP_SET_POWER, DP_SET_POWER_D0 }, { 'C', 1, 0, 0 },
					     L_ON_FEC), 12));
		w = warm_of(1);
		CHECK(w.mode == opt && w.ms == 700 && w.runs == (opt ? 1u : 0u));
		if (opt) {
			CHECK(w.used == opt && w.used_ms == 700 && w.off_rc == 0 && w.mode_rc == 0 && w.restore_rc == 1);
			CHECK(w.hold_us == (opt == 2 ? 702000u : 700000u));
			CHECK(opt == 1 ? w.d0_tries == 0 && w.lttpr_rc == 0 && w.caps_rc == 0 :
					 w.d0_tries == 3 && w.d0_rc == 1 && w.lttpr_rc == 1 && w.caps_rc == 1);
		}
		CHECK(bsxe_kms.heads[1].crtc == &dbl.dev.crtcs[1] && dbl.dev.crtcs[1].state->active);
		CHECK(dbl.dev.crtcs[1].state->dbl_joiner == 0x6 && dbl.dev.crtcs[1].state->dbl_fec);
		CHECK(dbl.dev.crtcs[1].state->mode.clock == m5k_120.clock && bsxe_kms.heads[1].vbl_crtc == &dbl.dev.crtcs[1]);
		dbl_dp_n = 0;
		CHECK(f.ops->power(f.head, 0) == 0 && f.ops->power(f.head, 1) == 0);	/* the display-off wake */
		CHECK(dp_ops_are(OPS(L_OFF_FEC, L_ON_FEC), 5));
		dbl_dp_n = 0;
		CHECK(set_mode(&f, &m5k_60) == 0);			/* FEC off: Linux's alone */
		CHECK(dp_ops_are(OPS(L_OFF_FEC, L_ON), 4));
		CHECK(warm_of(1).runs == (opt ? 1u : 0u));
		if (opt) {						/* a modeset that fails after the off commit */
			dbl_dp_n = 0;
			dbl.after_commit = arm_commit_eio;
			CHECK(set_mode(&f, &m5k_120) == -EIO);
			CHECK(dp_ops_are(opt == 1 ? OPS(L_OFF, { 'S', -1, 0, 700 }, L_ON) :
					 OPS(L_OFF, { 'W', 1, DP_PHY_REPEATER_MODE, DP_PHY_REPEATER_MODE_TRANSPARENT },
					     { 'S', -1, 0, 700 }, { 'W', 1, DP_SET_POWER, DP_SET_POWER_D0 },
					     { 'C', 1, 0, 0 }, L_ON), opt == 1 ? 4 : 7));
			w = warm_of(1);
			CHECK(w.runs == 2 && w.mode_rc == -EIO && w.restore_rc == 0);
			CHECK(dbl.dev.crtcs[1].state->active && dbl.dev.crtcs[1].state->mode.clock == m5k_60.clock);
			CHECK(bsxe_kms.heads[1].crtc == &dbl.dev.crtcs[1] && bsxe_kms.heads[1].vbl_crtc == &dbl.dev.crtcs[1]);
		}
		bsxe_kms_set_fec_warm(0, 0);
		bsxe_kms_set_ext_joiner(0);
	}
	bsxe_kms_set_fec_warm(4, 20000);
	CHECK(warm_of(1).ms == 10000);
	bsxe_kms_set_fec_warm(0, 0);
}

/* #127: the in-sync check after an enable. The XDR's 5K60 runs DSC with FEC. In sync: one read 1 s after the
 * enable and nothing else (no commit, the DPCD sequence as before). Trained, link ok, sink not in sync: one full
 * modeset on the same mode and CRTC (Linux's disable and enable), then a read that finds it in sync. A sink that
 * never syncs gets that one retrain per enable and no loop; a link that is not ok is left to Linux's link check;
 * bigsurf-sync-retrain=0 reads only; the same mode again or a fastset arms nothing; a wake from display off arms the
 * check again. */
static void run_sync(uint32_t slot)
{
	struct delayed_work *w = &bsxe_kms.heads[slot].sync_work;

	CHECK(w->pending && w->delay == BSXE_KMS_SYNC_CHECK_MS);
	if (!w->pending)
		return;
	dbl.now_ns += (ktime_t)w->delay * 1000000;
	w->pending = false;
	w->work.func(&w->work);
}
static struct bsxe_kms_sync_record sync_of(uint32_t slot)
{
	struct bsxe_kms_sync_record y;

	bsxe_kms_sync_result(slot, &y);
	return y;
}
#define R_SYNC(v) { 'R', 1, 0x202, v }
static bool sync_bytes(const uint8_t *b, uint8_t s3)
{
	return b[0] == 0x77 && b[1] == 0x77 && b[2] == 0x01 && b[3] == s3;
}
static void sync_setup(struct fbside *p, struct fbside *f, struct fbside *g, int fail)
{
	setup_xdr(p, f, g, 0);
	dbl.fec_khz = 900000;
	dbl_sync_fail = fail;
	dbl_sink_synced = true;
	dbl_sink_link_lost = dbl_sink_read_fail = dbl_sink_untrained = false;
	dbl_dp_n = 0;
	f->deads = 0;
	CHECK(set_mode(f, &m5k_60) == 0);			/* the boot's first enable */
	CHECK(dp_ops_are(OPS(L_ON_FEC), 3));
}
static void test_sync_retrain(void)
{
	struct fbside p = { 0 }, f = { 0 }, g = { 0 };
	struct bsxe_kms_sync_record y;
	struct delayed_work *w = &bsxe_kms.heads[1].sync_work;
	int commits;

	/* in sync: the read alone */
	sync_setup(&p, &f, &g, 0);
	commits = dbl.commits;
	run_sync(1);
	CHECK(dp_ops_are(OPS(L_ON_FEC, R_SYNC(0x05)), 4));
	CHECK(dbl.commits == commits && !w->pending);
	y = sync_of(1);
	CHECK(y.mode == 1 && y.checks == 1 && y.retrains == 0 && y.unsynced == 0 && y.check_rc == 0 && y.retrain_rc == 1 &&
	      y.check_ns != 0 && y.retrain_ns == 0);
	CHECK(sync_bytes(y.last, 0x05));
	dbl_dp_n = 0;
	CHECK(set_mode(&f, &m5k_60) == 1 && !w->pending);	/* the mode it has (1): no enable, no check */
	snapshot(&f);
	for (uint32_t i = 0; i < snap.modeCount; i++)	/* the same mode on another buffer: Linux's fastset */
		if (snap.modes[i].clockHz == (uint64_t)m5k_60.clock * 1000) {
			static int other;

			CHECK(f.ops->setMode(f.head, snap.epoch, i, &other, (uint64_t)m5k_60.hdisplay * 4) == 0);
		}
	CHECK(dbl.commits == commits + 1 && dbl_dp_n == 0 && !w->pending);
	CHECK(sync_of(0).checks == 0 && !bsxe_kms.heads[0].sync_work.pending);	/* the eDP panel is never checked */

	/* trained, link ok, sink not in sync: one retrain, then in sync */
	sync_setup(&p, &f, &g, 1);
	commits = dbl.commits;
	run_sync(1);
	CHECK(dp_ops_are(OPS(L_ON_FEC, R_SYNC(0x00), L_OFF_FEC, L_ON_FEC), 9));
	CHECK(dbl.commits == commits + 1);
	CHECK(bsxe_kms.heads[1].crtc == &dbl.dev.crtcs[1] && dbl.dev.crtcs[1].state->active);
	CHECK(dbl.dev.crtcs[1].state->mode.clock == m5k_60.clock && bsxe_kms.heads[1].vbl_crtc == &dbl.dev.crtcs[1]);
	run_sync(1);
	CHECK(dp_ops_are(OPS(L_ON_FEC, R_SYNC(0x00), L_OFF_FEC, L_ON_FEC, R_SYNC(0x05)), 10));
	CHECK(dbl.commits == commits + 1 && !w->pending);
	y = sync_of(1);
	CHECK(y.checks == 2 && y.retrains == 1 && y.unsynced == 0 && y.retrain_rc == 0 &&
	      y.check_ns >= y.retrain_ns && y.retrain_ns != 0);
	CHECK(sync_bytes(y.trigger, 0x00) && sync_bytes(y.last, 0x05));

	/* never in sync: one retrain for the enable, then counted, marked dead, and reported BSXE_KMS_DEAD_LINK (#675) */
	sync_setup(&p, &f, &g, -1);
	commits = dbl.commits;
	run_sync(1);
	CHECK(f.deads == 0 && !bsxe_kms.heads[1].dead);
	run_sync(1);
	CHECK(dp_ops_are(OPS(L_ON_FEC, R_SYNC(0x00), L_OFF_FEC, L_ON_FEC, R_SYNC(0x00)), 10));
	CHECK(dbl.commits == commits + 1 && !w->pending);
	y = sync_of(1);
	CHECK(y.checks == 2 && y.retrains == 1 && y.unsynced == 1 && sync_bytes(y.last, 0x00));
	CHECK(bsxe_kms.heads[1].dead && f.deads == 1 && f.last_dead == BSXE_KMS_DEAD_LINK);
	CHECK(f.ops->power(f.head, 0) == 0 && !w->pending);	/* display off, then the wake: a new enable */
	CHECK(f.ops->power(f.head, 1) == 0 && w->pending);
	run_sync(1);
	run_sync(1);
	CHECK(dbl.commits == commits + 4 && !w->pending);
	y = sync_of(1);
	CHECK(y.checks == 4 && y.retrains == 2 && y.unsynced == 2 && f.deads == 1);

	/* channel EQ lost without an HPD short pulse: queues Linux's intel_dp_check_link_state, rereads, marks dead if still lost (#675) */
	sync_setup(&p, &f, &g, -1);
	dbl_sink_link_lost = true;
	commits = dbl.commits;
	run_sync(1);
	CHECK(dbl.commits == commits && w->pending && f.deads == 0);
	CHECK(dp_ops_are(OPS(L_ON_FEC, R_SYNC(0x00), { 'K', 1, 0x202, 0 }), 5));
	run_sync(1);
	CHECK(!w->pending && bsxe_kms.heads[1].dead && f.deads == 1 && f.last_dead == BSXE_KMS_DEAD_LINK);
	y = sync_of(1);
	CHECK(y.checks == 2 && y.retrains == 0 && y.unsynced == 1 && y.trigger[0] == 0x71 && y.last[0] == 0x71);

	/* a failed read and an untrained link: recorded, nothing committed */
	sync_setup(&p, &f, &g, -1);
	dbl_sink_read_fail = true;
	commits = dbl.commits;
	run_sync(1);
	CHECK(dbl.commits == commits && sync_of(1).check_rc == -ETIMEDOUT && sync_of(1).retrains == 0);
	dbl_sink_read_fail = false;
	dbl_sink_untrained = true;
	CHECK(set_mode(&f, &m1080_60) == 0);
	run_sync(1);
	CHECK(dbl.commits == commits + 1 && sync_of(1).check_rc == 1 && sync_of(1).retrains == 0);

	/* bigsurf-sync-retrain=0: the read only, head left live */
	sync_setup(&p, &f, &g, -1);
	bsxe_kms_set_sync_retrain(0);
	commits = dbl.commits;
	run_sync(1);
	CHECK(dbl.commits == commits && !w->pending);
	y = sync_of(1);
	CHECK(y.mode == 0 && y.checks == 1 && y.retrains == 0 && y.unsynced == 1 && f.deads == 0 && !bsxe_kms.heads[1].dead);
	bsxe_kms_set_sync_retrain(1);
	dbl_sync_fail = 0;
	dbl_sink_synced = true;
	dbl_sink_untrained = false;
}

/* #675: when link-training fallback lowers a deep HDR10 head below 30 bpp (no DSC) or hotplug withdraws VRR, the
 * bridge's recovery pass resets connector colorspace/HDR_OUTPUT_METADATA and CRTC vrr_enabled so wire state matches
 * the replanned snapshot. */
static void test_fallback_recovery_resets_hdr_and_vrr(void)
{
	struct fbside p = { 0 }, f = { 0 };
	struct drm_connector *c = &dbl.dev.connectors[1];
	struct drm_crtc *crtc;
	struct bsxe_kms_hdr_record rec;
	uint32_t i5k;

	setup(true, true, true);
	dbl_three_pipes();
	dbl_forced_dsc = dbl_commit_forced = 0;
	dbl_sink_dsc = 0x2;
	hdr_sink(1, true);
	dbl.sinks[1].vrr = true;
	dbl.sinks[1].range = (struct drm_monitor_range_info){ 47, 120 };
	bsxe_kms_set_vrr(1, 0);
	CHECK(bind_deep(&p, 0, 0) == 0 && bind_deep(&f, 1, 1) == 0);
	dbl.client->funcs->hotplug(dbl.client);
	CHECK(snapshot(&f) == 0 && snap.modeCount > 0);
	i5k = (uint32_t)mode_index(5120, 2880, 0);
	CHECK(f.ops->setMode(f.head, snap.epoch, i5k | BSXE_KMS_MODE_HDR10, &f.memory, 5120 * 4) == 0);
	CHECK(c->state->colorspace == DRM_MODE_COLORIMETRY_BT2020_RGB && c->state->hdr_output_metadata);

	/* Link fallback drops pipeBpp to 24 (no DSC): RECOVER clears HDR10 on the connector and bumps the epoch. */
	dbl_sink_dsc = 0;
	c->state->link_status = DRM_LINK_STATUS_BAD;
	f.connects = 0;
	dbl.client->funcs->hotplug(dbl.client);
	bsxe_kms_hdr_result(1, &rec);
	CHECK(f.connects == 1 && f.deads == 0 && c->state->link_status == DRM_LINK_STATUS_GOOD);
	CHECK(c->state->colorspace == DRM_MODE_COLORIMETRY_DEFAULT && !c->state->hdr_output_metadata && dbl_blobs_live == 0);
	CHECK(rec.on == 0 && rec.sent == 0 && rec.changes == 2);
	CHECK(snapshot(&f) == 0 && snap.modes[i5k].pipeBpp == 24 && !(snap.modes[i5k].flags & BSXE_KMS_MODE_FLAG_HDR10));

	/* VRR twin active, then hotplug withdraws sink VRR capability: CRTC vrr_enabled turns off. */
	CHECK(f.ops->setMode(f.head, snap.epoch, i5k | BSXE_KMS_MODE_VRR, &f.memory, 5120 * 4) == 1);
	crtc = bsxe_kms.heads[1].crtc;
	CHECK(crtc && crtc->state->vrr_enabled);
	dbl.sinks[1].vrr = false;
	dbl.client->funcs->hotplug(dbl.client);
	CHECK(!crtc->state->vrr_enabled && !bsxe_kms.heads[1].vrr.twin);
	hdr_sink(1, false);
	bsxe_kms_set_vrr(0, 0);
}

/* #626: boot with panel + XDR (slot 1) + second 5K60 monitor (slot 2) connected, where slot 1 binds and lights its
 * 5K120 joined mode (pipes B+C) before slot 2 binds. bsxe_kms_bind holds slot 2 disconnected until recheck withdraws
 * slot 1's joined mode and frees pipe C, so slot 2 never receives an unlightable snapshot or fails with -ENOSPC. */
static void test_boot_two_externals_second_binds_after_joined_light(void)
{
	struct fbside p = { 0 }, f = { 0 }, g = { 0 };
	static const struct drm_display_mode *const one_5k60[] = { &m5k_60 };

	setup(true, true, true);
	dbl_three_pipes();
	dbl.joiner_khz = 1305600;
	sink(1, true, 4, 3, xdr_modes);
	sink(2, true, 5, 1, one_5k60);
	bsxe_kms_set_ext_joiner(1);
	CHECK(bind(&p, 0, true) == 0);
	CHECK(bind(&f, 1, false) == 0);
	CHECK(set_mode(&f, &m5k_120) == 0 && join_of(1).pipes == 0x6);
	f.connects = 0;

	/* Slot 2 binds while pipes A, B, C are all held (A panel, B+C XDR): held disconnected immediately. */
	CHECK(bind(&g, 2, false) == 0);
	CHECK(snapshot(&g) == 0 && !snap.connected && snap.modeCount == 0 && join_of(2).waiting == 1);
	settle();
	/* Recheck withdrew 5K120 from slot 1; WindowServer sets 5K60 on pipe B, freeing pipe C for slot 2. */
	CHECK(f.connects == 1 && snapshot(&f) == 0 && mode_index(5120, 2880, 100000) < 0);
	CHECK(set_mode(&f, &m5k_60) == 0 && join_of(1).pipes == 0x2);
	settle();
	CHECK(g.connects == 1 && snapshot(&g) == 0 && snap.connected && snap.modeCount == 1);
	CHECK(set_mode(&g, &m5k_60) == 0 && bsxe_kms.heads[2].crtc == &dbl.dev.crtcs[2] && join_of(2).pipes == 0x4);
	bsxe_kms_set_ext_joiner(0);
}

/* #128 X6e: the SDP op keeps the packet per head, writes it when the head is lit and again after every commit that
 * is not a flip (a modeset, a fastset rate change, a power on, a link recover); a flip, a check and a dark head write
 * nothing; slot 0 and other sizes are refused; bytes 0 clears; unbind forgets it. */
static void test_sdp_written_and_resent(void)
{
	struct fbside p = { 0 }, f = { 0 };
	struct bsxe_kms_sdp_record rec;
	struct BsxeKmsPlan plan;
	uint8_t pkt[BSXE_KMS_SDP_BYTES] = { 0, 0x04, 0x20, 0, 0x10, 0x08, 0xff };
	int i, writes;

	setup(true, true, false);
	bind(&p, 0, true);
	bind(&f, 1, false);
	dbl_sdp_writes = dbl_sdp_clears = dbl_sdp_refused = 0;
	CHECK(p.ops->sdp(p.head, pkt, sizeof(pkt)) == -EINVAL);		/* the panel's slot */
	CHECK(f.ops->sdp(f.head, pkt, 35) == -EINVAL && f.ops->sdp(f.head, NULL, 36) == -EINVAL);
	/* not lit yet: kept, nothing written */
	CHECK(f.ops->sdp(f.head, pkt, sizeof(pkt)) == -ENODEV && dbl_sdp_writes == 0);
	bsxe_kms_sdp_result(1, &rec);
	CHECK(rec.valid == 1 && rec.writes == 0 && rec.skipped == 1 && !memcmp(rec.packet, pkt, sizeof(pkt)));
	/* the modeset lights the head and the held packet goes out after it, once */
	CHECK(snapshot(&f) == 0);
	i = mode_index(5120, 2880, 0);
	CHECK(f.ops->setMode(f.head, snap.epoch, (uint32_t)i, &f.memory, 5120 * 4) == 0);
	CHECK(dbl_sdp_writes == 1 && dbl_sdp_crtc == &dbl.dev.crtcs[1] && !memcmp(dbl_sdp_packet, pkt, sizeof(pkt)));
	/* a new packet while lit: written at once */
	pkt[6] = 0x55;
	CHECK(f.ops->sdp(f.head, pkt, sizeof(pkt)) == 0 && dbl_sdp_writes == 2 && dbl_sdp_packet[6] == 0x55);
	/* flips and checks are not commits of the transcoder's infoframes: nothing */
	{
		struct BsxeKmsFlip r = flipreq(&f, NULL, 5120, 2880);

		CHECK(f.ops->flip(f.head, &r) == 0);
		dbl_vblank(&dbl.dev.crtcs[1]);
	}
	CHECK(f.ops->check(f.head, snap.epoch, (uint32_t)i, &plan) == 0 && dbl_sdp_writes == 2);
	/* another modeset (the other mode), DPMS off and on: off writes nothing (inactive), on writes again */
	CHECK(f.ops->setMode(f.head, snap.epoch, (uint32_t)mode_index(1920, 1080, 0), &f.memory, 1920 * 4) == 0);
	CHECK(dbl_sdp_writes == 3);
	writes = dbl_sdp_writes;
	CHECK(f.ops->power(f.head, 0) == 0 && dbl_sdp_writes == writes);
	CHECK(f.ops->power(f.head, 1) == 0 && dbl_sdp_writes == writes + 1);
	bsxe_kms_sdp_result(1, &rec);
	CHECK(rec.writes == (uint32_t)dbl_sdp_writes && rec.failed == 0 && rec.ret == 0 && rec.at_ns != 0);
	/* disable: no write; clear forgets the packet and clears the enable on a lit head only */
	CHECK(f.ops->disable(f.head) == 0 && dbl_sdp_writes == writes + 1);
	CHECK(f.ops->sdp(f.head, NULL, 0) == 0 && dbl_sdp_clears == 0);
	bsxe_kms_sdp_result(1, &rec);
	CHECK(rec.valid == 0);
	CHECK(f.ops->setMode(f.head, snap.epoch, (uint32_t)i, &f.memory, 5120 * 4) == 0 && dbl_sdp_writes == writes + 1);
	CHECK(f.ops->sdp(f.head, NULL, 0) == 0 && dbl_sdp_clears == 1);
	/* unbind forgets a held packet */
	CHECK(f.ops->sdp(f.head, pkt, sizeof(pkt)) == 0);
	bsxe_kms_unbind(f.head);
	bsxe_kms_sdp_result(1, &rec);
	CHECK(rec.valid == 0);
}

/* Version 4 has sdp, 5 setModeFormat, 6 gamma, 7 cursor, 8 the flip's present request, 9 setModeSource, 10 reclaim; an
 * unknown version is refused. */
static void test_sdp_version(void)
{
	struct BsxeKmsBind b = { .version = 12, .slot = 1 };

	setup(false, true, false);
	CHECK(bsxe_kms_bind(&b) == -EINVAL);
	b.version = 11;
	CHECK(bsxe_kms_bind(&b) == 0 && b.ops->reclaim && b.ops->setModeSource);
	bsxe_kms_unbind(b.head);
	b.version = 10;
	CHECK(bsxe_kms_bind(&b) == 0 && b.ops->reclaim && b.ops->setModeSource);
	bsxe_kms_unbind(b.head);
	b.version = 9;
	CHECK(bsxe_kms_bind(&b) == 0 && b.ops->setModeSource && b.ops->cursor && b.ops->setModeFormat);
	bsxe_kms_unbind(b.head);
	b.version = 8;
	CHECK(bsxe_kms_bind(&b) == 0 && b.ops->cursor && b.ops->gamma && b.ops->setModeFormat);
	bsxe_kms_unbind(b.head);
	b.version = 7;
	CHECK(bsxe_kms_bind(&b) == 0 && b.ops->cursor && b.ops->gamma && b.ops->setModeFormat);
	bsxe_kms_unbind(b.head);
	b.version = 6;
	CHECK(bsxe_kms_bind(&b) == 0 && b.ops->gamma && b.ops->setModeFormat);
	bsxe_kms_unbind(b.head);
	b.version = 5;
	CHECK(bsxe_kms_bind(&b) == 0 && b.ops->sdp && b.ops->setModeFormat);
	bsxe_kms_unbind(b.head);
	b.version = 4;
	CHECK(bsxe_kms_bind(&b) == 0 && b.ops->sdp);
	bsxe_kms_unbind(b.head);
}

/* ------------------------------------------------------------------------------------------- #604 gamma */

static void run_gamma(struct fbside *f)
{
	struct delayed_work *w = &((struct bsxe_kms_head *)f->head)->gamma.work;

	CHECK(w->pending && w->delay == 0);
	w->pending = false;
	w->work.func(&w->work);
}
static uint16_t gamma_table[3 * BSXE_KMS_GAMMA_ENTRIES];
static void gamma_fill(uint16_t red_top, uint16_t blue_top)
{
	for (int i = 0; i < BSXE_KMS_GAMMA_ENTRIES; i++) {
		gamma_table[i] = (uint16_t)((uint32_t)red_top * i / 1023);
		gamma_table[BSXE_KMS_GAMMA_ENTRIES + i] = (uint16_t)(65535u * i / 1023);
		gamma_table[2 * BSXE_KMS_GAMMA_ENTRIES + i] = (uint16_t)((uint32_t)blue_top * i / 1023);
	}
}

/* Contract version 6: only 1024 entries or 0; the table waits for a lit head; one CRTC-only commit per queued table
 * (a newer one replaces one not yet committed), without a modeset and without a plane; flips keep it; a modeset onto
 * another CRTC carries it; off clears it; a head that never set one gives a NULL table to the CRTC it lights. */
static void test_gamma_commit(void)
{
	struct fbside f = { 0 }, g = { 0 };
	struct bsxe_kms_gamma_record rec;
	struct drm_crtc_state *cs;
	int i, commits, modesets;

	setup(true, true, true);
	bind(&f, 1, false);
	CHECK(f.ops->gamma(f.head, gamma_table, 256) == -EINVAL && f.ops->gamma(f.head, gamma_table, 1023) == -EINVAL);
	CHECK(f.ops->gamma(f.head, NULL, BSXE_KMS_GAMMA_ENTRIES) == -EINVAL);
	bsxe_kms_gamma_result(1, &rec);
	CHECK(!rec.used && rec.sets == 0);
	/* unlit: kept and queued; the work finds no lit CRTC and leaves it pending */
	gamma_fill(65535, 40000);
	commits = dbl.color_commits;
	CHECK(f.ops->gamma(f.head, gamma_table, BSXE_KMS_GAMMA_ENTRIES) == 0);
	run_gamma(&f);
	bsxe_kms_gamma_result(1, &rec);
	CHECK(rec.used && rec.on && rec.sets == 1 && rec.pending && rec.commits == 0 && dbl.color_commits == commits);
	/* the modeset that lights the head carries it */
	CHECK(snapshot(&f) == 0);
	i = mode_index(5120, 2880, 0);
	CHECK(f.ops->setMode(f.head, snap.epoch, (uint32_t)i, &f.memory, 5120 * 4) == 0);
	cs = dbl.dev.crtcs[1].state;
	CHECK(cs->gamma_lut && cs->gamma_lut->length == sizeof(struct drm_color_lut) * BSXE_KMS_GAMMA_ENTRIES);
	CHECK(dbl.color_commits == commits + 1 && dbl.color_allow_modeset);
	{
		const struct drm_color_lut *l = cs->gamma_lut->data;

		CHECK(l[1023].red == 65535 && l[1023].green == 65535 && l[1023].blue == 40000 && l[0].red == 0);
		CHECK(l[511].red == gamma_table[511] && l[511].blue == gamma_table[2048 + 511]);
	}
	/* two tables before the work runs: the second replaces the first, one colour commit, no modeset, no plane */
	modesets = dbl.blocking;
	gamma_fill(65535, 30000);
	CHECK(f.ops->gamma(f.head, gamma_table, BSXE_KMS_GAMMA_ENTRIES) == 0);
	gamma_fill(65535, 20000);
	CHECK(f.ops->gamma(f.head, gamma_table, BSXE_KMS_GAMMA_ENTRIES) == 0);
	run_gamma(&f);
	cs = dbl.dev.crtcs[1].state;
	CHECK(dbl.color_commits == commits + 2 && !dbl.color_allow_modeset && dbl.color_planes == 0 && !dbl.color_nonblock);
	CHECK(dbl.blocking == modesets + 1 && !cs->mode_changed && !cs->active_changed && !cs->connectors_changed);
	CHECK(((const struct drm_color_lut *)cs->gamma_lut->data)[1023].blue == 20000);
	bsxe_kms_gamma_result(1, &rec);
	CHECK(rec.sets == 3 && rec.commits == 1 && !rec.pending && rec.read && rec.lut_read && rec.lut[2][2] == 20000);
	CHECK(rec.lut[0][2] == 65535 && rec.want[2][2] == 20000 && rec.mode == 0x80000001u);
	CHECK(dbl_blobs_live == 1);		/* the replaced tables are freed */
	/* a flip keeps the LUT and changes no colour state */
	{
		struct BsxeKmsFlip r = flipreq(&f, NULL, 5120, 2880);
		const struct drm_property_blob *held = cs->gamma_lut;

		CHECK(f.ops->flip(f.head, &r) == 0);
		dbl_vblank(&dbl.dev.crtcs[1]);
		CHECK(dbl.color_commits == commits + 2 && dbl.dev.crtcs[1].state->gamma_lut == held);
	}
	/* a commit error is counted; the next table commits again */
	CHECK(f.ops->gamma(f.head, gamma_table, BSXE_KMS_GAMMA_ENTRIES) == 0);
	dbl.commit_error = -EIO;
	run_gamma(&f);
	bsxe_kms_gamma_result(1, &rec);
	CHECK(rec.failures == 1 && rec.ret == -EIO && !rec.pending);
	/* off clears the stage */
	CHECK(f.ops->gamma(f.head, NULL, 0) == 0);
	run_gamma(&f);
	CHECK(dbl.dev.crtcs[1].state->gamma_lut == NULL && dbl.color_commits == commits + 3 && dbl_blobs_live == 0);
	bsxe_kms_gamma_result(1, &rec);
	CHECK(!rec.on && rec.lut_read == 0 && rec.want[2][2] == 0);
	/* a head that never set a table, lit onto the CRTC the first head left, does not keep the first head's table */
	CHECK(f.ops->gamma(f.head, gamma_table, BSXE_KMS_GAMMA_ENTRIES) == 0);
	run_gamma(&f);
	CHECK(dbl.dev.crtcs[1].state->gamma_lut != NULL && f.ops->disable(f.head) == 0);
	bind(&g, 2, false);
	CHECK(g.ops->snapshot(g.head, &snap) == 0);
	CHECK(g.ops->setMode(g.head, snap.epoch, 0, &g.memory, 5120 * 4) == 0);
	CHECK(((struct bsxe_kms_head *)g.head)->crtc == &dbl.dev.crtcs[1] && dbl.dev.crtcs[1].state->gamma_lut == NULL);
	/* unbind drops a queued commit; the work after it does nothing */
	CHECK(f.ops->gamma(f.head, gamma_table, BSXE_KMS_GAMMA_ENTRIES) == 0);
	bsxe_kms_unbind(f.head);
	CHECK(!((struct bsxe_kms_head *)f.head)->gamma.work.pending);
	bsxe_kms_unbind(g.head);
}

/* ------------------------------------------------------------------------------------------- #128 X5b-1 formats */

/* bsxe_kms_fb.c's table: each contract format makes a framebuffer of its DRM format and pitch; half float needs 8
 * bytes per pixel; anything else is refused. */
static void test_format_table(void)
{
	static const struct { uint32_t format, drm; uint64_t pitch; } ok[] = {
		{ BSXE_KMS_FORMAT_BGRA, DRM_FORMAT_XRGB8888, 2880 * 4 },
		{ BSXE_KMS_FORMAT_L10R, DRM_FORMAT_XRGB2101010, 2880 * 4 },
		{ BSXE_KMS_FORMAT_RGHA, DRM_FORMAT_XBGR16161616F, 2880 * 8 },
	};
	struct drm_framebuffer *fb;
	int mem, err;

	setup(false, false, false);
	for (size_t i = 0; i < ARRAY_SIZE(ok); i++) {
		fb = bsxe_kms_fb_create(&mem, 2880, 1920, ok[i].pitch, ok[i].format, &err);
		CHECK(fb && !err && fb->format->format == ok[i].drm && fb->pitches[0] == ok[i].pitch);
		CHECK(bsxe_kms_fb_format(fb) == ok[i].format);
		bsxe_kms_fb_put(fb);
	}
	CHECK(bsxe_kms_format_cpp(BSXE_KMS_FORMAT_BGRA) == 4 && bsxe_kms_format_cpp(BSXE_KMS_FORMAT_L10R) == 4 &&
	      bsxe_kms_format_cpp(BSXE_KMS_FORMAT_RGHA) == 8);
	CHECK(!bsxe_kms_fb_create(&mem, 2880, 1920, 2880 * 4, BSXE_KMS_FORMAT_RGHA, &err) && err == -EINVAL);
	CHECK(!bsxe_kms_fb_create(&mem, 2880, 1920, 2880 * 4, 0x77333072u /* 'w30r' */, &err) && err == -EINVAL);
	CHECK(!bsxe_kms_fb_create(&mem, 2880, 1920, 2880 * 4, 0, &err) && err == -EINVAL);
	CHECK(!bsxe_kms_fb_create(&mem, 2880, 1920, 2880 * 4 + 32, BSXE_KMS_FORMAT_L10R, &err) && err == -EINVAL);
	CHECK(bsxe_kms_fb_format(NULL) == 0);
}

static int current_index(void)
{
	for (uint32_t i = 0; i < snap.modeCount; i++)
		if (snap.modes[i].flags & BSXE_KMS_MODE_FLAG_CURRENT)
			return (int)i;
	return -1;
}

/* A version-5 head: setModeFormat of the current mode on a new 'l10r' buffer is one blocking commit with no mode
 * change; the head buffer is then 'l10r'. Flips name their pin's format: a half-float pin latches as a non-modeset
 * commit and completes once; a request whose format is not the pin's, or a head-buffer flip with a foreign pitch,
 * is -EINVAL without a commit. */
static void test_v5_depth_switch_and_flip_formats(void)
{
	struct fbside f = { 0 };
	struct drm_crtc *a = &dbl.dev.crtcs[0];
	struct drm_framebuffer *half;
	struct BsxeKmsFlip r;
	int mem10, memh, err, commits, blocking, nonblocking, fbs, idx = -1;

	setup(true, false, false);
	CHECK(bind(&f, 0, true) == 0);
	CHECK(snapshot(&f) == 0 && (idx = current_index()) >= 0);
	commits = dbl.commits;
	blocking = dbl.blocking;
	fbs = dbl.fbs_created;
	CHECK(f.ops->setModeFormat(f.head, snap.epoch, (uint32_t)idx, &mem10, 2880 * 4, BSXE_KMS_FORMAT_L10R) == 0);
	CHECK(dbl.commits == commits + 1 && dbl.blocking == blocking + 1 && dbl.fbs_created == fbs + 1);
	CHECK(!a->state->mode_changed && a->state->active);
	CHECK(a->primary->state->fb->format->format == DRM_FORMAT_XRGB2101010);
	/* the same memory, pitch and format again: rate only, no commit (result 1) */
	commits = dbl.commits;
	CHECK(f.ops->setModeFormat(f.head, snap.epoch, (uint32_t)idx, &mem10, 2880 * 4, BSXE_KMS_FORMAT_L10R) == 1);
	CHECK(dbl.commits == commits);
	/* the same memory and pitch in another format is not rate only: a new buffer */
	fbs = dbl.fbs_created;
	CHECK(f.ops->setModeFormat(f.head, snap.epoch, (uint32_t)idx, &mem10, 2880 * 4, BSXE_KMS_FORMAT_BGRA) == 0);
	CHECK(dbl.fbs_created == fbs + 1 && a->primary->state->fb->format->format == DRM_FORMAT_XRGB8888);
	CHECK(f.ops->setModeFormat(f.head, snap.epoch, (uint32_t)idx, &mem10, 2880 * 4, BSXE_KMS_FORMAT_L10R) == 0);
	/* a head-buffer flip names the head's format */
	r = flipreq(&f, NULL, 2880, 1920);
	commits = dbl.commits;
	CHECK(f.ops->flip(f.head, &r) == -EINVAL && dbl.commits == commits);	/* BGRA asked, 'l10r' held */
	r.format = BSXE_KMS_FORMAT_L10R;
	CHECK(f.ops->flip(f.head, &r) == 0);
	dbl_vblank(a);
	CHECK(f.dones == 1);
	r.pitch = 2880 * 4 + 64;
	CHECK(f.ops->flip(f.head, &r) == -EINVAL);	/* pin NULL: the head's pitch */
	/* a half-float pin on the 'l10r' head: an ordinary flip */
	half = bsxe_kms_fb_create(&memh, 2880, 1920, 2880 * 8, BSXE_KMS_FORMAT_RGHA, &err);
	CHECK(half != NULL);
	r = flipreq(&f, half, 2880, 1920);
	r.pitch = 2880 * 8;
	commits = dbl.commits;
	CHECK(f.ops->flip(f.head, &r) == -EINVAL && dbl.commits == commits);	/* BGRA asked of a float pin */
	r.format = BSXE_KMS_FORMAT_L10R;
	CHECK(f.ops->flip(f.head, &r) == -EINVAL && dbl.commits == commits);
	r.format = BSXE_KMS_FORMAT_RGHA;
	nonblocking = dbl.nonblocking;
	CHECK(f.ops->flip(f.head, &r) == 0);
	CHECK(dbl.commits == commits + 1 && dbl.nonblocking == nonblocking + 1 && !a->state->mode_changed);
	CHECK(f.dones == 1);
	dbl_vblank(a);
	CHECK(f.dones == 2 && a->primary->state->fb == half);
	dbl_vblank(a);
	CHECK(f.dones == 2);
	/* a failed set leaves buffer and format as they were */
	dbl.commit_error = -EINVAL;
	CHECK(f.ops->setModeFormat(f.head, snap.epoch, (uint32_t)idx, &f.memory, 2880 * 4, BSXE_KMS_FORMAT_BGRA) != 0);
	dbl.commit_error = 0;
	r = flipreq(&f, NULL, 2880, 1920);
	r.format = BSXE_KMS_FORMAT_L10R;
	CHECK(f.ops->flip(f.head, &r) == 0);
	dbl_vblank(a);
	CHECK(f.dones == 3 && a->primary->state->fb->format->format == DRM_FORMAT_XRGB2101010);
	/* an unknown format is no head buffer */
	CHECK(f.ops->setModeFormat(f.head, snap.epoch, (uint32_t)idx, &f.memory, 2880 * 4, 0x77333072u) == -EINVAL);
	bsxe_kms_fb_put(half);
}

/* #128 X5b/X6b (bigsurf-edr-l10r): the panel's head (slot 0, version 5, bound with 'BGRA' memory and not deep) takes
 * an 'l10r' pin, then a 'BGRA' pin, then its own head buffer, each as one non-modeset flip whose plane framebuffer has
 * the pin's format; nothing forces DSC. The framebuffer's copy switch is setModeFormat of the current mode with the
 * other buffer in the other format: one blocking commit without a mode change each way, after which head-buffer
 * flips name the new format. */
static void test_slot0_plane_format_changes_between_flips(void)
{
	struct fbside f = { 0 };
	struct drm_crtc *a = &dbl.dev.crtcs[0];
	struct drm_framebuffer *p10, *p8;
	struct BsxeKmsFlip r;
	int mem10, mem8, memh, err, commits, blocking, nonblocking, idx = -1;

	setup(true, false, false);
	CHECK(bind(&f, 0, true) == 0);
	CHECK(snapshot(&f) == 0 && (idx = current_index()) >= 0);
	p10 = bsxe_kms_fb_create(&mem10, 2880, 1920, 2880 * 4, BSXE_KMS_FORMAT_L10R, &err);
	p8 = bsxe_kms_fb_create(&mem8, 2880, 1920, 2880 * 4, BSXE_KMS_FORMAT_BGRA, &err);
	CHECK(p10 && p8);
	r = flipreq(&f, p10, 2880, 1920);
	r.format = BSXE_KMS_FORMAT_L10R;
	commits = dbl.commits;
	nonblocking = dbl.nonblocking;
	CHECK(f.ops->flip(f.head, &r) == 0);
	CHECK(dbl.commits == commits + 1 && dbl.nonblocking == nonblocking + 1 && !a->state->mode_changed);
	dbl_vblank(a);
	CHECK(f.dones == 1 && a->primary->state->fb == p10 && a->primary->state->fb->format->format == DRM_FORMAT_XRGB2101010);
	r = flipreq(&f, p8, 2880, 1920);
	CHECK(f.ops->flip(f.head, &r) == 0 && !a->state->mode_changed);
	dbl_vblank(a);
	CHECK(f.dones == 2 && a->primary->state->fb->format->format == DRM_FORMAT_XRGB8888);
	r = flipreq(&f, NULL, 2880, 1920);
	CHECK(f.ops->flip(f.head, &r) == 0);
	dbl_vblank(a);
	CHECK(f.dones == 3 && a->primary->state->fb->format->format == DRM_FORMAT_XRGB8888 && forced_of(0) == 0);
	/* the copy switch to 'l10r' and back */
	commits = dbl.commits;
	blocking = dbl.blocking;
	CHECK(f.ops->setModeFormat(f.head, snap.epoch, (uint32_t)idx, &memh, 2880 * 4, BSXE_KMS_FORMAT_L10R) == 0);
	CHECK(dbl.commits == commits + 1 && dbl.blocking == blocking + 1 && !a->state->mode_changed && a->state->active);
	CHECK(a->primary->state->fb->format->format == DRM_FORMAT_XRGB2101010 && forced_of(0) == 0);
	r = flipreq(&f, NULL, 2880, 1920);
	CHECK(f.ops->flip(f.head, &r) == -EINVAL);	/* 'BGRA' asked, 'l10r' held */
	r.format = BSXE_KMS_FORMAT_L10R;
	CHECK(f.ops->flip(f.head, &r) == 0);
	dbl_vblank(a);
	CHECK(f.dones == 4);
	CHECK(f.ops->setModeFormat(f.head, snap.epoch, (uint32_t)idx, &f.memory, 2880 * 4, BSXE_KMS_FORMAT_BGRA) == 0);
	CHECK(!a->state->mode_changed && a->primary->state->fb->format->format == DRM_FORMAT_XRGB8888 && forced_of(0) == 0);
	bsxe_kms_fb_put(p10);
	bsxe_kms_fb_put(p8);
}

/* A version-4 head flips XRGB8888 pins only (the caller copies the rest); its BGRA flips are unchanged, including
 * the head-pitch rule for pins. */
static void test_v4_head_formats(void)
{
	struct fbside f = { 0 };
	struct BsxeKmsBind b = { .version = 4, .slot = 0, .events = { .ctx = &f, .connect = fb_connect },
				 .memory = &f.memory, .pitch = 2880 * 4 };
	struct drm_framebuffer *p10, *p8;
	struct BsxeKmsFlip r;
	int mem, err, commits;

	setup(true, false, false);
	CHECK(bsxe_kms_bind(&b) == 0);
	f.ops = b.ops;
	f.head = b.head;
	p10 = bsxe_kms_fb_create(&mem, 2880, 1920, 2880 * 4, BSXE_KMS_FORMAT_L10R, &err);
	p8 = bsxe_kms_fb_create(&mem, 2880, 1920, 2880 * 4, BSXE_KMS_FORMAT_BGRA, &err);
	r = flipreq(&f, p10, 2880, 1920);
	r.format = BSXE_KMS_FORMAT_L10R;	/* not read for version 4 */
	commits = dbl.commits;
	CHECK(f.ops->flip(f.head, &r) == -EINVAL && dbl.commits == commits);
	r.pin = p8;
	CHECK(f.ops->flip(f.head, &r) == 0);
	dbl_vblank(&dbl.dev.crtcs[0]);
	CHECK(f.dones == 1 && dbl.dev.crtcs[0].primary->state->fb == p8);
	bsxe_kms_fb_put(p10);
	bsxe_kms_fb_put(p8);
}

/* Bind: version 5 with 'l10r' memory on a lit head without an adopted plane makes an XRGB2101010 head buffer, which
 * the claim commits; version 4 makes XRGB8888 from the same request. An 'l10r' bind does not take over the adopted
 * XRGB8888 buffer. */
static void test_bind_format(void)
{
	for (int v = 4; v <= 5; v++) {
		struct fbside f = { 0 };
		struct BsxeKmsBind b = { .version = (uint32_t)v, .slot = 0, .events = { .ctx = &f, .connect = fb_connect },
					 .memory = &f.memory, .pitch = 2880 * 4, .format = BSXE_KMS_FORMAT_L10R };
		struct drm_framebuffer *fw = setup(true, false, false);

		dbl.dev.crtcs[0].primary->state->fb = NULL;	/* lit, no plane adopted */
		dbl.dev.crtcs[0].primary->state->crtc = NULL;
		CHECK(bsxe_kms_bind(&b) == 0);
		CHECK(dbl.dev.crtcs[0].primary->state->fb &&
		      dbl.dev.crtcs[0].primary->state->fb->format->format ==
		      (v == 5 ? DRM_FORMAT_XRGB2101010 : DRM_FORMAT_XRGB8888));
		bsxe_kms_unbind(b.head);
		free(fw);
	}
	{
		struct fbside f = { 0 };
		struct BsxeKmsBind b = { .version = 5, .slot = 0, .events = { .ctx = &f, .connect = fb_connect },
					 .memory = &f.memory, .pitch = 2880 * 4, .format = BSXE_KMS_FORMAT_L10R };
		struct drm_framebuffer *fw = setup(true, false, false);
		int idx = -1;

		CHECK(bsxe_kms_bind(&b) == 0);
		f.ops = b.ops;
		f.head = b.head;
		CHECK(dbl.dev.crtcs[0].primary->state->fb == fw);	/* the claim kept the adopted plane */
		CHECK(snapshot(&f) == 0 && (idx = current_index()) >= 0);
		/* the memory was not adopted: the same request again is a new buffer, not rate only */
		CHECK(f.ops->setModeFormat(f.head, snap.epoch, (uint32_t)idx, &f.memory, 2880 * 4, BSXE_KMS_FORMAT_L10R) == 0);
		CHECK(dbl.dev.crtcs[0].primary->state->fb->format->format == DRM_FORMAT_XRGB2101010);
		bsxe_kms_unbind(b.head);
	}
}

/* #559: a head per DisplayPort connector, each bound to its own for good (Linux's connectors). A sink on connector 2
 * while connector 1 is empty reaches head 2 only, with connector 2's EDID; head 1 stays offline. A sink on connector 1
 * later lights head 1 on the third pipe, the others untouched; head 2's unplug ends only head 2 (after the hold) and its
 * replug lights it again on the pipe that is free. */
static void test_head_per_connector(void)
{
	struct fbside p = { 0 }, f = { 0 }, g = { 0 };
	uint8_t edid[512];
	int commits;

	setup(true, false, false);
	dbl_three_pipes();
	bind(&p, 0, true);
	bind(&f, 1, false);
	bind(&g, 2, false);
	CHECK(snapshot(&f) == 0 && !snap.connected && snapshot(&g) == 0 && !snap.connected);
	CHECK(slot_is(1, &dbl.dev.connectors[1]) && slot_is(2, &dbl.dev.connectors[2]));

	sink(2, true, 2, 3, dp_modes);
	dbl.client->funcs->hotplug(dbl.client);
	CHECK(f.connects == 0 && g.connects == 1 && g.last_epoch == 2);
	CHECK(snapshot(&g) == 0 && snap.connected && snap.edidBytes == 256 && snap.edid[0] == 2 && snap.modeCount == 2);
	CHECK(bsxe_kms_edid(2, edid, sizeof(edid)) == 256 && edid[255] == (u8)(255 * 7 + 2) && bsxe_kms_edid(1, edid, 512) == 0);
	CHECK(snapshot(&f) == 0 && !snap.connected && snap.modeCount == 0);
	commits = dbl.commits;
	CHECK(set_mode(&g, &m5k_60) == 0 && dbl.commits == commits + 1);
	CHECK(dbl.dev.connectors[2].state->crtc == &dbl.dev.crtcs[1] && dbl.dev.crtcs[1].state->active);
	CHECK(dbl.dev.crtcs[0].state->active && dbl.dev.connectors[1].state->crtc == NULL);

	sink(1, true, 4, 3, dp_modes);
	dbl.client->funcs->hotplug(dbl.client);
	CHECK(f.connects == 1 && g.connects == 1);
	CHECK(snapshot(&f) == 0 && snap.connected && snap.edid[0] == 1 && snap.edidBytes == 512);
	CHECK(set_mode(&f, &m5k_60) == 0 && dbl.dev.connectors[1].state->crtc == &dbl.dev.crtcs[2]);
	CHECK(dbl.dev.crtcs[0].state->active && dbl.dev.crtcs[1].state->active && dbl.dev.crtcs[2].state->active);

	sink(2, false, 0, 0, NULL);
	dbl.client->funcs->hotplug(dbl.client);
	run_hold_out();
	CHECK(g.connects == 2 && f.connects == 1 && dbl.dev.connectors[2].state->crtc == NULL);
	CHECK(!dbl.dev.crtcs[1].state->active && dbl.dev.crtcs[2].state->active && dbl.dev.crtcs[0].state->active);
	sink(2, true, 2, 3, dp_modes);
	dbl.client->funcs->hotplug(dbl.client);
	CHECK(g.connects == 3 && f.connects == 1);
	CHECK(set_mode(&g, &m5k_60) == 0 && dbl.dev.connectors[2].state->crtc == &dbl.dev.crtcs[1]);
}

/* #559: both external sinks arrive in one pass (one HPD work run sees both): each head gets one connect with its own
 * connector's snapshot, and each lights on its own pipe. */
static void test_both_connect_in_one_pass(void)
{
	struct fbside p = { 0 }, f = { 0 }, g = { 0 };

	setup(true, false, false);
	dbl_three_pipes();
	bind(&p, 0, true);
	bind(&f, 1, false);
	bind(&g, 2, false);
	sink(1, true, 4, 3, dp_modes);
	sink(2, true, 2, 3, dp_modes);
	dbl.client->funcs->hotplug(dbl.client);
	CHECK(f.connects == 1 && g.connects == 1);
	CHECK(snapshot(&f) == 0 && snap.connected && snap.edid[0] == 1 && snap.edidBytes == 512);
	CHECK(snapshot(&g) == 0 && snap.connected && snap.edid[0] == 2 && snap.edidBytes == 256);
	CHECK(set_mode(&g, &m5k_60) == 0 && set_mode(&f, &m5k_60) == 0);
	CHECK(dbl.dev.connectors[2].state->crtc == &dbl.dev.crtcs[1] && dbl.dev.connectors[1].state->crtc == &dbl.dev.crtcs[2]);
	CHECK(dbl.dev.crtcs[0].state->active);
}

/* #362 (run-20261115T094934Z-strict, H27P3 5K monitor): the EDID lists two modes drm_mode_compare ranks equal,
 * 1920x1080@60 at 148.5 MHz with +h+v and with +h-v sync. Every hotplug pass reprobes the sink and Linux's probe
 * helper sorts the previous probe's list again; with the shim's unstable sort the pair swapped places on each sort,
 * so the same EDID made a new snapshot (diff=0x4 at=7) and epoch on every pass. Eight reprobes of the same EDID keep
 * the epoch, the pair's order and raise no connect; a real change (one mode less) still makes a new epoch. */
static const struct drm_display_mode h27_5k = { .clock = 967330, .hdisplay = 5120, .hsync_start = 5144,
	.hsync_end = 5240, .htotal = 5480, .vdisplay = 2880, .vsync_start = 2928, .vsync_end = 2936, .vtotal = 2942,
	.flags = DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_NVSYNC, .type = DRM_MODE_TYPE_PREFERRED };
static const struct drm_display_mode h27_4k_rb = { .clock = 533250, .hdisplay = 3840, .hsync_start = 3888,
	.hsync_end = 3920, .htotal = 4000, .vdisplay = 2160, .vsync_start = 2163, .vsync_end = 2168, .vtotal = 2222,
	.flags = DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_NVSYNC };
static const struct drm_display_mode h27_4k = { .clock = 594000, .hdisplay = 3840, .hsync_start = 4016,
	.hsync_end = 4104, .htotal = 4400, .vdisplay = 2160, .vsync_start = 2168, .vsync_end = 2178, .vtotal = 2250,
	.flags = DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_PVSYNC };
static const struct drm_display_mode h27_1080_nv = { .clock = 148500, .hdisplay = 1920, .hsync_start = 2008,
	.hsync_end = 2052, .htotal = 2200, .vdisplay = 1080, .vsync_start = 1084, .vsync_end = 1089, .vtotal = 1125,
	.flags = DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_NVSYNC };
static const struct drm_display_mode h27_1080_5994 = { .clock = 148352, .hdisplay = 1920, .hsync_start = 2008,
	.hsync_end = 2052, .htotal = 2200, .vdisplay = 1080, .vsync_start = 1084, .vsync_end = 1089, .vtotal = 1125,
	.flags = DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_PVSYNC };
static const struct drm_display_mode h27_720 = { .clock = 74250, .hdisplay = 1280, .hsync_start = 1390,
	.hsync_end = 1430, .htotal = 1650, .vdisplay = 720, .vsync_start = 725, .vsync_end = 730, .vtotal = 750,
	.flags = DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_PVSYNC };
static const struct drm_display_mode h27_480 = { .clock = 25175, .hdisplay = 640, .hsync_start = 656,
	.hsync_end = 752, .htotal = 800, .vdisplay = 480, .vsync_start = 490, .vsync_end = 492, .vtotal = 525,
	.flags = DRM_MODE_FLAG_NHSYNC | DRM_MODE_FLAG_NVSYNC };
static const struct drm_display_mode *const h27_modes[] = { &h27_5k, &h27_4k_rb, &h27_4k, &m1080_60, &h27_1080_nv,
	&h27_1080_5994, &h27_720, &h27_480 };

/* Index of the 1080p60 mode with the given vertical sync in the snapshot, -1 none. */
static int h27_1080_at(bool vpos)
{
	for (uint32_t i = 0; i < snap.modeCount; i++)
		if (snap.modes[i].hActive == 1920 && snap.modes[i].clockHz == 148500000 &&
		    !!(snap.modes[i].sync & BSXE_KMS_MODE_SYNC_VPOS) == vpos)
			return (int)i;
	return -1;
}

static void test_same_edid_reprobe_keeps_epoch(void)
{
	struct fbside f = { 0 };
	uint32_t epoch;
	int connects, pos, neg, probes;

	setup(true, false, false);
	dbl.mode_sort = drm_mode_sort;
	sink(1, true, 2, 8, h27_modes);
	CHECK(bind(&f, 1, false) == 0);
	CHECK(snapshot(&f) == 0 && snap.connected && snap.modeCount == 8);
	epoch = snap.epoch;
	connects = f.connects;
	pos = h27_1080_at(true);
	neg = h27_1080_at(false);
	CHECK(pos >= 0 && neg >= 0 && pos != neg);
	probes = dbl.probes;
	for (int n = 0; n < 8; n++)
		dbl.client->funcs->hotplug(dbl.client);
	CHECK(dbl.probes > probes);
	CHECK(snapshot(&f) == 0 && snap.epoch == epoch && f.connects == connects);
	CHECK(h27_1080_at(true) == pos && h27_1080_at(false) == neg);
	CHECK(!log_has("diff=0x4"));
	sink(1, true, 2, 7, h27_modes);		/* the sink's list changes: 640x480 gone */
	dbl.client->funcs->hotplug(dbl.client);
	CHECK(snapshot(&f) == 0 && snap.epoch == epoch + 1 && snap.modeCount == 7 && f.connects == connects + 1);
	CHECK(log_has("diff=0x2"));
	dbl.client->funcs->hotplug(dbl.client);
	CHECK(snapshot(&f) == 0 && snap.epoch == epoch + 1 && f.connects == connects + 1);
}

/* #761: the new provider's v6 prefix remains usable without cursor opt-in. */
static void test_cursor_v6_compatibility(void)
{
	struct fbside f = { 0 };
	struct BsxeKmsBind b = { .version = 6, .slot = 0, .events = { .ctx = &f, .connect = fb_connect },
		.format = BSXE_KMS_FORMAT_BGRA };
	struct BsxeKmsCursor c = { .visible = 0 };

	setup(true, false, false);
	CHECK(offsetof(struct BsxeKmsHeadOps, cursor) == BSXE_KMS_OPS_V6_BYTES);
	CHECK(bsxe_kms_bind(&b) == 0);
	f.ops = b.ops;
	f.head = b.head;
	CHECK(snapshot(&f) == 0 && snap.modeCount == 2);
	CHECK(f.ops->cursor(f.head, &c) == -EOPNOTSUPP);
	CHECK(!((struct bsxe_kms_head *)f.head)->cursor.used && dbl.cursor_gets == 0);
	CHECK(f.ops->power(f.head, 0) == 0 && f.ops->power(f.head, 1) == 0 && dbl.cursor_gets == 0);
	bsxe_kms_unbind(f.head);
	CHECK(dbl.cursor_gets == 0);
}

static void test_cursor_atomic(void)
{
	struct fbside f = { 0 };
	struct BsxeKmsCursor c = { .memory = &f.memory, .size = 64, .x = -5, .y = -7, .visible = 1 };
	struct bsxe_kms_cursor_record rec;
	struct bsxe_kms_head *h;
	struct drm_crtc *crtc;
	struct drm_framebuffer *image, *primary;
	int primary_gets, commits, freed, created, sdp_writes, colors;

	setup(true, false, false);
	bsxe_kms_set_cursor_legacy(0);	/* #946: bigsurf-xe-cursor-legacy=0, every update an atomic commit */
	CHECK(bind(&f, 0, false) == 0);
	h = f.head;
	crtc = h->crtc;
	primary = crtc->primary->state->fb;
	primary_gets = dbl.primary_gets;
	commits = dbl.commits;
	cursor_motion_marks = 0;
	dbl.abs_now = 1000000;
	dbl.now_ns = 2000000;	/* the same instant at 2 ns per tick */
	CHECK(f.ops->cursor(f.head, NULL) == -EINVAL);
	struct BsxeKmsCursor empty = { .visible = 1 };
	CHECK(f.ops->cursor(f.head, &empty) == -EINVAL);
	empty.visible = 2;
	CHECK(f.ops->cursor(f.head, &empty) == -EINVAL && dbl.commits == commits);
	CHECK(f.ops->cursor(f.head, &c) == 0);
	image = h->cursor.fb;
	CHECK(image && image->refs == 2 && crtc->cursor->state->fb == image);
	CHECK(image->format->format == DRM_FORMAT_ARGB8888);
	CHECK(crtc->cursor->state->crtc_x == -5 && crtc->cursor->state->crtc_y == -7);
	CHECK(crtc->cursor->state->src_x == 0 && crtc->cursor->state->src_y == 0);
	CHECK(crtc->cursor->state->src_w == 64u << 16 && crtc->cursor->state->crtc_w == 64);
	CHECK(!dbl.armed[0] && !dbl.nonblocking && dbl.primary_gets == primary_gets);
	CHECK(cursor_motion_marks == 0);
	CHECK(!dbl.last_legacy_cursor_update);
	created = dbl.fbs_created;
	h->sdp.valid = 1;
	sdp_writes = dbl_sdp_writes + dbl_sdp_refused;
	colors = dbl.color_commits;
	c.memory = NULL;
	for (int i = 0; i < 16; i++) {
		int gets = dbl.cursor_gets, before = dbl.commits;
		c.x = i * 500 - 1000; c.y = i * 500 - 2000;   /* also entirely outside the head */
		CHECK(f.ops->cursor(f.head, &c) == 0);
		CHECK(dbl.cursor_gets == gets + 1 && dbl.commits == before + 1);
		CHECK(!dbl.last_allow_modeset); /* standalone cursor updates must never modeset */
		CHECK(dbl.last_legacy_cursor_update);
	}
	CHECK(dbl.fbs_created == created && dbl.primary_gets == primary_gets);
	CHECK(crtc->primary->state->fb == primary && crtc->cursor->state->fb == image && image->refs == 2);
	CHECK(dbl.color_commits == colors && dbl_sdp_writes + dbl_sdp_refused == sdp_writes);
	h->sdp.valid = 0;
	bsxe_kms_cursor_result(0, &rec);
	CHECK(rec.uploads == 1 && rec.commits == 17 && rec.motion_commits == 16 && rec.x == c.x && rec.y == c.y);
	CHECK(h->flips.count == 0);   /* own counters, no primary flip accounting */
	CHECK(cursor_motion_marks == 16);
	dbl.commit_error = -EIO;
	c.x++;
	CHECK(f.ops->cursor(f.head, &c) == -EIO && dbl.last_legacy_cursor_update);
	CHECK(h->cursor.record.motion_commits == rec.motion_commits && h->cursor.record.x == rec.x);
	CHECK(crtc->cursor->state->fb == image && crtc->cursor->state->crtc_x == rec.x && image->refs == 2);
	CHECK(cursor_motion_marks == 16);
	c.x = rec.x;
	CHECK(f.ops->cursor(f.head, &c) == 0 && cursor_motion_marks == 16);
	/* A refused replacement cannot expose its image or partially change desired coordinates. */
	freed = dbl.fbs_freed;
	c.memory = &f.memory; c.size = 128; c.x = 80; c.y = 90;
	dbl.commit_error = -EIO;
	CHECK(f.ops->cursor(f.head, &c) == -EIO);
	CHECK(h->cursor.fb == image && h->cursor.record.x == rec.x && h->cursor.record.y == rec.y);
	CHECK(crtc->cursor->state->fb == image && image->refs == 2 && dbl.fbs_freed == freed + 1);
	dbl.cursor_import_error = -ENOMEM;
	CHECK(f.ops->cursor(f.head, &c) == -ENOMEM && h->cursor.fb == image);
	dbl.cursor_import_error = 0;
	/* Backoff rebuilds the cursor state; it does not import again or replace the image early. */
	int backoffs = dbl.backoffs;
	created = dbl.fbs_created;
	dbl.deadlk_after = 1;
	CHECK(f.ops->cursor(f.head, &c) == 0 && dbl.backoffs == backoffs + 1);
	CHECK(!dbl.last_legacy_cursor_update);
	CHECK(dbl.fbs_created == created + 1 && dbl.fbs_freed == freed + 2);
	image = h->cursor.fb;
	CHECK(image->width == 128 && image->refs == 2 && crtc->cursor->state->fb == image);
	c.memory = NULL; c.visible = 0;
	CHECK(f.ops->cursor(f.head, &c) == 0 && !crtc->cursor->state->fb && image->refs == 1);
	CHECK(!dbl.last_legacy_cursor_update);
	c.visible = 1;
	CHECK(f.ops->cursor(f.head, &c) == 0 && crtc->cursor->state->fb == image && image->refs == 2);
	CHECK(cursor_motion_marks == 16);
	CHECK(!dbl.last_legacy_cursor_update);
	freed = dbl.fbs_freed;
	bsxe_kms_unbind(f.head);
	CHECK(!crtc->cursor->state->fb && !h->cursor.fb && !h->cursor.used && dbl.fbs_freed == freed + 1);
	CHECK(dbl.primary_gets == primary_gets + 1);   /* only the existing unbind parking flip */
	CHECK(f.ops->cursor(f.head, &c) == -ENODEV);
	CHECK(dbl.cursor_updates == 0);
}

/* #946: with bigsurf-xe-cursor-legacy on (the default), a move of the shown image calls the cursor plane's
 * update_plane (Linux's intel_legacy_cursor_update) under the CRTC and plane locks: one call, no atomic state, no
 * commit per move, and an armed primary flip is neither waited for nor latched. An image or visibility change stays
 * a blocking atomic commit, which waits for that flip. Linux's own slow path (a commit on the plane short of hw_done)
 * commits with legacy_cursor_update; its failure leaves the saved state; a lock -EDEADLK backs off. */
static void test_cursor_legacy_motion(void)
{
	struct fbside f = { 0 };
	struct BsxeKmsCursor c = { .memory = &f.memory, .size = 64, .x = 10, .y = 20, .visible = 1 };
	struct bsxe_kms_head *h;
	struct drm_crtc *crtc;
	struct drm_framebuffer *image;
	struct BsxeKmsFlip r;
	int commits, gets, created, waits, backoffs;
	unsigned marks;

	setup(true, false, false);
	CHECK(bind(&f, 0, false) == 0);
	h = f.head;
	crtc = h->crtc;
	dbl.abs_now = 1000000;
	dbl.now_ns = 2000000;	/* the same instant at 2 ns per tick */
	marks = cursor_motion_marks;
	commits = dbl.commits;
	CHECK(f.ops->cursor(f.head, &c) == 0 && dbl.commits == commits + 1 && dbl.cursor_updates == 0);
	image = h->cursor.fb;
	CHECK(image && crtc->cursor->state->fb == image && crtc->cursor->state->commit);
	c.memory = NULL;
	commits = dbl.commits;
	gets = dbl.cursor_gets;
	created = dbl.fbs_created;
	for (int i = 0; i < 16; i++) {
		c.x = i * 500 - 1000; c.y = i * 500 - 2000;   /* also entirely outside the head */
		CHECK(f.ops->cursor(f.head, &c) == 0);
		CHECK(dbl.cursor_updates == i + 1 && dbl.cursor_fast == i + 1);
		CHECK(crtc->cursor->state->crtc_x == c.x && crtc->cursor->state->crtc_y == c.y);
		CHECK(!crtc->mutex.held && !crtc->cursor->mutex.held);
	}
	/* budget: per move one update_plane, no atomic state, commit or import */
	CHECK(dbl.commits == commits && dbl.cursor_gets == gets && dbl.fbs_created == created);
	CHECK(crtc->cursor->state->fb == image && image->refs == 2 && crtc->cursor->state->crtc_w == 64);
	CHECK(crtc->cursor->state->src_w == 64u << 16 && crtc->cursor->state->crtc == crtc);
	CHECK(h->cursor.record.commits == 17 && h->cursor.record.motion_commits == 16 && h->cursor.record.legacy == 16);
	CHECK(h->cursor.record.legacy_fast == 16 && h->cursor.record.failures == 0 && h->cursor.times_written == 17);
	CHECK(cursor_motion_marks == marks + 16);

	/* a pending primary flip does not hold a move */
	r = flipreq(&f, NULL, 2880, 1920);
	CHECK(f.ops->flip(f.head, &r) == 0 && dbl.armed[0]);
	waits = dbl.flip_waits;
	commits = dbl.commits;
	for (int i = 0; i < 4; i++) {
		c.x += 3;
		CHECK(f.ops->cursor(f.head, &c) == 0 && dbl.armed[0] && f.dones == 0);
	}
	CHECK(dbl.flip_waits == waits && dbl.commits == commits && h->cursor.record.legacy_fast == 20);
	CHECK(crtc->cursor->state->crtc_x == c.x);
	/* an image change, with the flip still armed, is the blocking atomic commit: it waits for that flip */
	c.memory = &f.memory; c.size = 128;
	CHECK(f.ops->cursor(f.head, &c) == 0 && dbl.commits == commits + 1 && dbl.flip_waits == waits + 1);
	CHECK(!dbl.armed[0] && f.dones == 1 && dbl.cursor_updates == 20 && !dbl.last_legacy_cursor_update);
	image = h->cursor.fb;
	CHECK(image->width == 128 && crtc->cursor->state->fb == image && image->refs == 2);
	c.memory = NULL;

	/* Linux's slow path: a commit on the plane short of hw_done */
	dbl.plane_commit_pending = true;
	commits = dbl.commits;
	c.y += 5;
	CHECK(f.ops->cursor(f.head, &c) == 0 && dbl.commits == commits + 1 && dbl.last_legacy_cursor_update);
	CHECK(dbl.cursor_updates == 21 && dbl.cursor_fast == 20 && h->cursor.record.legacy == 21);
	CHECK(h->cursor.record.legacy_fast == 20 && crtc->cursor->state->crtc_y == c.y && image->refs == 2);
	dbl.commit_error = -EIO;
	c.y += 5;
	CHECK(f.ops->cursor(f.head, &c) == -EIO && h->cursor.record.y == c.y - 5 && h->cursor.record.legacy == 21);
	CHECK(crtc->cursor->state->crtc_y == c.y - 5 && image->refs == 2 && h->cursor.record.failures == 1);
	CHECK(!crtc->mutex.held && !crtc->cursor->mutex.held);
	dbl.plane_commit_pending = false;

	/* -EDEADLK on the plane lock: back off, take both again */
	backoffs = dbl.backoffs;
	dbl.lock_deadlk = 2;
	CHECK(f.ops->cursor(f.head, &c) == 0 && dbl.backoffs == backoffs + 1 && dbl.cursor_updates == 23);
	CHECK(crtc->cursor->state->crtc_y == c.y && h->cursor.record.legacy_fast == 21);

	/* hide and show are atomic commits */
	commits = dbl.commits;
	c.visible = 0;
	CHECK(f.ops->cursor(f.head, &c) == 0 && !crtc->cursor->state->fb && dbl.commits == commits + 1);
	c.visible = 1;
	CHECK(f.ops->cursor(f.head, &c) == 0 && crtc->cursor->state->fb == image && dbl.commits == commits + 2);
	CHECK(dbl.cursor_updates == 23 && image->refs == 2);
	struct bsxe_kms_cursor_record rec;
	bsxe_kms_cursor_result(0, &rec);
	CHECK(rec.legacy_on == 1 && rec.legacy == 22 && rec.legacy_fast == 21);
	CHECK(rec.vrr_pushes == 0 && dbl.pushes == 0);	/* #967: VRR off */
	int freed = dbl.fbs_freed;
	bsxe_kms_unbind(f.head);
	CHECK(!crtc->cursor->state->fb && !h->cursor.fb && dbl.fbs_freed == freed + 1);
}

/* #1045: a new image of the shown size for a cursor that stays shown (a shape change: arrow to I-beam, each frame of
 * the wait cursor) is the cursor plane's update_plane with the new framebuffer, Linux's intel_legacy_cursor_update:
 * no atomic commit, and an armed primary flip does not hold it. Budget per shape change: one import, one
 * update_plane, no commit. The previous image is freed when the plane's previous state goes (this double frees the
 * state inside update_plane; Linux leaves it to a vblank work). Linux's slow path commits with
 * legacy_cursor_update; an image of another size, an image that arrives with a show, and every image under
 * bigsurf-xe-cursor-legacy=0 take the bridge's blocking commit; a failed update keeps the shown image. */
static void test_cursor_legacy_image(void)
{
	struct fbside f = { 0 };
	struct BsxeKmsCursor c = { .memory = &f.memory, .size = 64, .x = 10, .y = 20, .visible = 1 };
	struct bsxe_kms_cursor_record rec;
	struct bsxe_kms_head *h;
	struct drm_crtc *crtc;
	struct drm_framebuffer *image;
	struct BsxeKmsFlip r;
	int commits, updates, fast, created, freed, waits;
	unsigned marks;

	setup(true, false, false);
	CHECK(bind(&f, 0, false) == 0);
	h = f.head;
	crtc = h->crtc;
	dbl.abs_now = 1000000;
	dbl.now_ns = 2000000;	/* the same instant at 2 ns per tick */
	marks = cursor_motion_marks;
	commits = dbl.commits;
	CHECK(f.ops->cursor(f.head, &c) == 0 && dbl.commits == commits + 1 && dbl.cursor_updates == 0);
	CHECK(h->cursor.record.image_commits == 1 && h->cursor.record.image_legacy == 0);	/* the first image */

	/* Linux's slow path: the first image's commit on the plane is short of hw_done */
	dbl.plane_commit_pending = true;
	image = h->cursor.fb;
	CHECK(f.ops->cursor(f.head, &c) == 0 && dbl.commits == commits + 2 && dbl.last_legacy_cursor_update);
	CHECK(dbl.cursor_updates == 1 && dbl.cursor_fast == 0 && h->cursor.fb != image);
	CHECK(h->cursor.record.image_legacy == 1 && h->cursor.record.image_fast == 0);
	/* a failed update keeps the shown image and frees the new one */
	image = h->cursor.fb;
	freed = dbl.fbs_freed;
	dbl.commit_error = -EIO;
	CHECK(f.ops->cursor(f.head, &c) == -EIO && h->cursor.fb == image && crtc->cursor->state->fb == image);
	CHECK(image->refs == 2 && dbl.fbs_freed == freed + 1 && h->cursor.record.image_legacy == 1);
	CHECK(h->cursor.record.failures == 1 && !crtc->mutex.held && !crtc->cursor->mutex.held);
	dbl.plane_commit_pending = false;

	/* the fast path, with a primary flip armed: eight shape changes, the position carried by the last */
	r = flipreq(&f, NULL, 2880, 1920);
	CHECK(f.ops->flip(f.head, &r) == 0 && dbl.armed[0]);
	commits = dbl.commits;
	updates = dbl.cursor_updates;
	fast = dbl.cursor_fast;
	created = dbl.fbs_created;
	freed = dbl.fbs_freed;
	waits = dbl.flip_waits;
	for (int i = 0; i < 8; i++) {
		image = h->cursor.fb;
		if (i == 7) {
			c.x = 33; c.y = 44;
		}
		CHECK(f.ops->cursor(f.head, &c) == 0 && h->cursor.fb != image);
		CHECK(crtc->cursor->state->fb == h->cursor.fb && h->cursor.fb->refs == 2 && !crtc->cursor->state->commit);
		CHECK(!crtc->mutex.held && !crtc->cursor->mutex.held && dbl.armed[0] && f.dones == 0);
	}
	CHECK(dbl.commits == commits && dbl.flip_waits == waits);
	CHECK(dbl.cursor_updates == updates + 8 && dbl.cursor_fast == fast + 8);
	CHECK(dbl.fbs_created == created + 8 && dbl.fbs_freed == freed + 8);
	CHECK(crtc->cursor->state->crtc_x == 33 && crtc->cursor->state->crtc_y == 44 && crtc->cursor->state->crtc_w == 64);
	bsxe_kms_cursor_result(0, &rec);
	CHECK(rec.image_legacy == 9 && rec.image_fast == 8 && rec.image_commits == 1 && rec.uploads == 10);
	CHECK(rec.legacy == 0 && rec.motion_commits == 0 && rec.commits == 10 && rec.x == 33 && rec.y == 44);
	CHECK(cursor_motion_marks == marks);	/* a shape change is not pointer motion */

	/* another size: the blocking commit, which waits for the armed flip */
	c.size = 128;
	CHECK(f.ops->cursor(f.head, &c) == 0 && dbl.commits == commits + 1 && dbl.flip_waits == waits + 1);
	CHECK(dbl.cursor_updates == updates + 8 && !dbl.last_legacy_cursor_update && h->cursor.fb->width == 128);
	CHECK(h->cursor.record.image_commits == 2 && h->cursor.record.image_legacy == 9);
	/* an image that arrives with the show */
	c.memory = NULL; c.visible = 0;
	CHECK(f.ops->cursor(f.head, &c) == 0 && dbl.commits == commits + 2);
	c.memory = &f.memory; c.visible = 1;
	CHECK(f.ops->cursor(f.head, &c) == 0 && dbl.commits == commits + 3 && dbl.cursor_updates == updates + 8);
	CHECK(h->cursor.record.image_commits == 3 && crtc->cursor->state->fb == h->cursor.fb);
	/* bigsurf-xe-cursor-legacy=0 */
	bsxe_kms_set_cursor_legacy(0);
	CHECK(f.ops->cursor(f.head, &c) == 0 && dbl.commits == commits + 4 && dbl.cursor_updates == updates + 8);
	CHECK(h->cursor.record.image_commits == 4 && h->cursor.record.image_legacy == 9);
	bsxe_kms_set_cursor_legacy(1);
	freed = dbl.fbs_freed;
	bsxe_kms_unbind(f.head);
	CHECK(!crtc->cursor->state->fb && !h->cursor.fb && dbl.fbs_freed == freed + 1);
}

/* #946 parity: one request sequence (an image, moves on and off the head, a hide, a show, moves) through the atomic
 * path and through Linux's legacy update leaves the same plane state, image references and cursor record. */
static void cursor_sequence(uint32_t legacy, struct bsxe_kms_cursor_record *rec, struct drm_plane_state *plane, int *refs,
			    int *commits)
{
	struct fbside f = { 0 };
	struct BsxeKmsCursor c = { .memory = &f.memory, .size = 64, .x = 0, .y = 0, .visible = 1 };
	struct bsxe_kms_head *h;
	static const int32_t xy[][3] = { { 100, 50, 1 }, { -30, -40, 1 }, { 5000, 3000, 1 }, { 7, 9, 0 }, { 8, 9, 1 },
					 { 2879, 1919, 1 }, { 1440, 960, 1 } };

	setup(true, false, false);
	bsxe_kms_set_cursor_legacy(legacy);
	CHECK(bind(&f, 0, false) == 0);
	h = f.head;
	CHECK(f.ops->cursor(f.head, &c) == 0);
	c.memory = NULL;
	for (size_t i = 0; i < sizeof(xy) / sizeof(xy[0]); i++) {
		c.x = xy[i][0]; c.y = xy[i][1]; c.visible = (uint32_t)xy[i][2];
		CHECK(f.ops->cursor(f.head, &c) == 0);
	}
	*rec = h->cursor.record;
	*plane = *h->crtc->cursor->state;
	*refs = h->cursor.fb->refs;
	*commits = dbl.commits;
	bsxe_kms_unbind(f.head);
}

static void test_cursor_legacy_parity(void)
{
	struct bsxe_kms_cursor_record a, l;
	struct drm_plane_state pa, pl;
	int ra, rl, ca, cl;

	cursor_sequence(0, &a, &pa, &ra, &ca);
	cursor_sequence(1, &l, &pl, &rl, &cl);
	CHECK(a.legacy == 0 && l.legacy == 5 && l.legacy_fast == 5 && ca == cl + 5);
	CHECK(a.requests == l.requests && a.uploads == l.uploads && a.commits == l.commits);
	CHECK(a.motion_commits == l.motion_commits && a.failures == l.failures && a.deferred == l.deferred);
	CHECK(a.size == l.size && a.visible == l.visible && a.x == l.x && a.y == l.y && a.ret == l.ret);
	CHECK(ra == rl && pa.crtc_x == pl.crtc_x && pa.crtc_y == pl.crtc_y && pa.crtc_w == pl.crtc_w);
	CHECK(pa.crtc_h == pl.crtc_h && pa.src_x == pl.src_x && pa.src_y == pl.src_y && pa.src_w == pl.src_w);
	CHECK(pa.src_h == pl.src_h && !pa.fb == !pl.fb && !pa.crtc == !pl.crtc);
}

static void test_cursor_offline_restore(void)
{
	struct fbside f = { 0 };
	struct BsxeKmsCursor c = { .memory = &f.memory, .size = 256, .x = -10, .y = 44, .visible = 1 };
	struct bsxe_kms_head *h;
	struct drm_crtc *crtc;
	struct drm_framebuffer *image;
	int commits, freed;

	setup(true, false, false);
	CHECK(bind(&f, 0, false) == 0);
	h = f.head; crtc = h->crtc;
	CHECK(f.ops->power(f.head, 0) == 0);
	commits = dbl.commits;
	CHECK(f.ops->cursor(f.head, &c) == 0 && dbl.commits == commits && !crtc->cursor->state->fb);
	image = h->cursor.fb;
	CHECK(image && image->refs == 1 && h->cursor.record.deferred == 1);
	dbl.commit_error = -EIO;
	CHECK(f.ops->power(f.head, 1) == -EIO && !crtc->cursor->state->fb && image->refs == 1);
	CHECK(h->cursor.fb == image && h->cursor.record.visible == 1 && h->cursor.record.x == -10);
	CHECK(f.ops->power(f.head, 1) == 0 && crtc->cursor->state->fb == image && image->refs == 2);
	CHECK(f.ops->disable(f.head) == 0 && !crtc->cursor->state->fb && image->refs == 1);
	c.memory = NULL; c.x = 25;
	commits = dbl.commits;
	const unsigned saved_marks = cursor_motion_marks;
	CHECK(f.ops->cursor(f.head, &c) == 0 && dbl.commits == commits);
	CHECK(cursor_motion_marks == saved_marks);
	CHECK(snapshot(&f) == 0);
	int index = mode_index(2880, 1920, 120000);
	CHECK(index >= 0 && f.ops->setMode(f.head, snap.epoch, (uint32_t)index, &f.memory, 2880 * 4) == 0);
	CHECK(h->crtc->cursor->state->fb == image && h->crtc->cursor->state->crtc_x == 25);
	/* Failed detach leaves only DRM's scanout reference, never a freed descriptor. */
	freed = dbl.fbs_freed;
	dbl.commit_error = -EIO;
	bsxe_kms_unbind(f.head);
	CHECK(!h->cursor.fb && image->refs == 1 && h->cursor.record.ret == -EIO && dbl.fbs_freed == freed);
	/* Even a v6 successor's ordinary power transition cleans up the failed detach. */
	CHECK(h->cursor.used);
	struct BsxeKmsBind b = { .version = 6, .slot = 0, .format = BSXE_KMS_FORMAT_BGRA };
	CHECK(bsxe_kms_bind(&b) == 0);
	CHECK(b.ops->power(b.head, 0) == 0 && !h->crtc->cursor->state->fb);
	CHECK(dbl.fbs_freed == freed + 1);
	bsxe_kms_unbind(b.head);
}

/* #741: the XDR at 5K120 (slot 1, pipes B+C joined) moves its cursor with the same legacy completion as the panel:
 * a same-image position change commits with legacy_cursor_update and marks the frame boost; an image change does
 * not, as on slot 0. */
static void test_cursor_joiner_motion(void)
{
	struct fbside p = { 0 }, f = { 0 }, g = { 0 };
	struct BsxeKmsCursor c = { .memory = &f.memory, .size = 64, .x = 5100, .y = 10, .visible = 1 };
	struct bsxe_kms_head *h;
	struct drm_framebuffer *image;
	unsigned marks;

	setup_xdr(&p, &f, &g, 1);
	CHECK(set_mode(&f, &m5k_120) == 0 && dbl.dev.crtcs[1].state->dbl_joiner == 0x6);
	h = f.head;
	dbl.abs_now = 1000000;
	dbl.now_ns = 2000000;	/* the same instant at 2 ns per tick */
	marks = cursor_motion_marks;
	CHECK(f.ops->cursor(f.head, &c) == 0 && !dbl.last_legacy_cursor_update);
	image = h->cursor.fb;
	CHECK(image && h->crtc->cursor->state->fb == image && h->crtc->cursor->state->crtc == h->crtc);
	c.memory = NULL;
	for (int i = 0; i < 4; i++) {
		c.x -= 8;
		CHECK(f.ops->cursor(f.head, &c) == 0 && dbl.last_legacy_cursor_update);
		CHECK(h->crtc->cursor->state->fb == image && h->crtc->cursor->state->crtc_x == c.x);
	}
	CHECK(h->cursor.record.commits == 5 && h->cursor.record.motion_commits == 4 && h->cursor.record.failures == 0);
	CHECK(cursor_motion_marks == marks + 4);
	c.memory = &f.memory; c.size = 128;
	CHECK(f.ops->cursor(f.head, &c) == 0 && !dbl.last_legacy_cursor_update && h->cursor.record.motion_commits == 4);
	bsxe_kms_set_ext_joiner(0);
}

static void test_cursor_migration_unregister(void)
{
	struct fbside f = { 0 };
	struct BsxeKmsCursor c = { .memory = &f.memory, .size = 64, .x = 20, .y = 30, .visible = 1 };
	struct bsxe_kms_head *h;
	struct drm_crtc *old, *next;
	struct drm_framebuffer *image;

	setup(false, true, false);
	CHECK(bind(&f, 1, false) == 0 && snapshot(&f) == 0);
	int index = mode_index(1920, 1080, 60000);
	CHECK(index >= 0 && f.ops->setMode(f.head, snap.epoch, (uint32_t)index, &f.memory, 1920 * 4) == 0);
	h = f.head; old = h->crtc;
	next = old == &dbl.dev.crtcs[0] ? &dbl.dev.crtcs[1] : &dbl.dev.crtcs[0];
	CHECK(f.ops->cursor(f.head, &c) == 0);
	image = h->cursor.fb;
	/* Exercise the production migration atomic engine with a connector that can use either pipe. */
	struct bsxe_kms_req r = { .kind = BSXE_KMS_MODESET, .crtc = next, .old_crtc = old,
		.mode = &h->mode, .fb = h->buffer, .active = true };
	mutex_lock(&h->lock);
	CHECK(bsxe_kms_atomic(h, &r) == 0);
	h->crtc = next;   /* the set-mode caller's ownership update, after its successful atomic request */
	mutex_unlock(&h->lock);
	CHECK(!old->cursor->state->fb && !old->state->active);
	CHECK(next->cursor->state->fb == image && next->cursor->state->crtc_x == 20 && image->refs == 2);
	bsxe_kms_client_unregister(&bsxe_kms.client);
	CHECK(!h->cursor.fb && !h->cursor.used && !h->cursor.record.visible);
	CHECK(next->cursor->state->fb == image && image->refs == 1);   /* DRM still owns its reference */
	CHECK(f.ops->cursor(f.head, &c) == -ENODEV);
}

/* #986: the two moments the pointer appears on the panel with an image it has not shown yet. After a lock the
 * image is replaced while the pointer is hidden and shown afterwards; when the pointer crosses from the external
 * head, the panel shows its own saved image while the other head hides its own. In both the panel's plane is enabled
 * by one commit with the panel's own framebuffer at its own size and pitch, and every image a plane update shows was
 * written from the CPU cache to memory at its import (cursor-unflushed 0). An image imported without that write is
 * counted at each plane update that shows it: the commit that shows it, a legacy move, a mode set's restore.
 * Budget: a hide, a show and an upload are one commit each; an upload while hidden leaves the plane off. */
static void test_cursor_first_show_scans_a_written_image(void)
{
	struct fbside f = { 0 }, g = { 0 };
	struct BsxeKmsCursor up = { .memory = &f.memory, .size = 128, .x = 300, .y = 200, .visible = 1 };
	struct BsxeKmsCursor st = { .x = 300, .y = 200 };
	struct bsxe_kms_cursor_record rec;
	struct bsxe_kms_head *h, *x;
	struct drm_framebuffer *first, *locked, *ext;
	int commits, index;

	setup(true, true, false);
	CHECK(bind(&f, 0, false) == 0 && bind(&g, 1, false) == 0 && snapshot(&g) == 0);
	index = mode_index(1920, 1080, 60000);
	CHECK(index >= 0 && g.ops->setMode(g.head, snap.epoch, (uint32_t)index, &g.memory, 1920 * 4) == 0);
	h = f.head; x = g.head;
	CHECK(h->crtc && x->crtc && h->crtc != x->crtc && x->crtc->state->active);
	bsxe_kms_cursor_result(0, &rec);
	CHECK(!rec.plane_fb && rec.plane_x1 == rec.plane_x2);	/* no plane before the first image */

	/* the desktop pointer on the panel */
	CHECK(f.ops->cursor(f.head, &up) == 0);
	first = h->cursor.fb;
	/* post-lock placement: hidden, a new image at another size while hidden, then shown at the lock screen's place */
	commits = dbl.commits;
	CHECK(f.ops->cursor(f.head, &st) == 0 && dbl.commits == commits + 1 && !h->crtc->cursor->state->fb);
	bsxe_kms_cursor_result(0, &rec);
	CHECK(!rec.plane_fb && !rec.plane_width && rec.plane_x1 == rec.plane_x2);
	up.size = 64; up.visible = 0;
	CHECK(f.ops->cursor(f.head, &up) == 0 && dbl.commits == commits + 2);	/* stored, not scanned */
	locked = h->cursor.fb;
	CHECK(locked && locked != first && !h->crtc->cursor->state->fb);
	st.x = 2860; st.y = 1000; st.visible = 1;
	CHECK(f.ops->cursor(f.head, &st) == 0 && dbl.commits == commits + 3 && !dbl.last_legacy_cursor_update);
	CHECK(h->crtc->cursor->state->fb == locked && h->crtc->cursor->state->crtc_w == 64);
	bsxe_kms_cursor_result(0, &rec);
	CHECK(rec.unflushed == 0 && rec.uploads == 2);
	CHECK(rec.plane_fb == (uint32_t)locked->id && rec.plane_width == 64 && rec.plane_height == 64);
	CHECK(rec.plane_pitch == 256 && rec.plane_format == DRM_FORMAT_ARGB8888);
	CHECK(rec.plane_x1 == 2860 && rec.plane_x2 == 2880 && rec.plane_y1 == 1000 && rec.plane_y2 == 1064);

	/* cross-head handoff: the pointer leaves the panel for the external head (HiDPI, a 256 image) and returns */
	st.visible = 0;
	CHECK(f.ops->cursor(f.head, &st) == 0);
	struct BsxeKmsCursor eup = { .memory = &g.memory, .size = 256, .x = 10, .y = 500, .visible = 1 };
	struct BsxeKmsCursor est = { .x = -40, .y = 500 };
	CHECK(g.ops->cursor(g.head, &eup) == 0);
	ext = x->cursor.fb;
	CHECK(x->crtc->cursor->state->fb == ext && !h->crtc->cursor->state->fb);
	commits = dbl.commits;
	CHECK(g.ops->cursor(g.head, &est) == 0);
	st.x = 2800; st.y = 480; st.visible = 1;
	CHECK(f.ops->cursor(f.head, &st) == 0 && dbl.commits == commits + 2);
	CHECK(!x->crtc->cursor->state->fb && h->crtc->cursor->state->fb == locked && locked != ext);
	CHECK(h->crtc->cursor->state->crtc_w == 64 && h->crtc->cursor->state->src_w == 64u << 16);
	bsxe_kms_cursor_result(0, &rec);
	CHECK(rec.unflushed == 0 && rec.plane_fb == (uint32_t)locked->id && rec.plane_width == 64);
	CHECK(rec.plane_pitch == 256 && rec.plane_x1 == 2800 && rec.plane_x2 == 2864 && rec.plane_y1 == 480);
	bsxe_kms_cursor_result(1, &rec);
	CHECK(rec.unflushed == 0 && !rec.plane_fb && rec.size == 256);
	/* ten crossings, as the operator's reading: one hide and one show each, the same images, none unwritten */
	commits = dbl.commits;
	for (int i = 0; i < 10; i++) {
		st.visible = 0; est.visible = 1; est.x = 10;
		CHECK(f.ops->cursor(f.head, &st) == 0 && g.ops->cursor(g.head, &est) == 0);
		CHECK(x->crtc->cursor->state->fb == ext && x->crtc->cursor->state->crtc_w == 256);
		st.visible = 1; est.visible = 0;
		CHECK(g.ops->cursor(g.head, &est) == 0 && f.ops->cursor(f.head, &st) == 0);
		CHECK(h->crtc->cursor->state->fb == locked && !x->crtc->cursor->state->fb);
	}
	CHECK(dbl.commits == commits + 40);
	bsxe_kms_cursor_result(0, &rec);
	CHECK(rec.unflushed == 0 && rec.uploads == 2 && rec.failures == 0);
	bsxe_kms_cursor_result(1, &rec);
	CHECK(rec.unflushed == 0 && rec.uploads == 1);

	/* an image imported without the write: counted when a plane update shows it, not while it is only stored */
	dbl.cursor_import_unflushed = true;
	st.visible = 0;
	CHECK(f.ops->cursor(f.head, &st) == 0);
	up.size = 128; up.visible = 0;
	CHECK(f.ops->cursor(f.head, &up) == 0);
	bsxe_kms_cursor_result(0, &rec);
	CHECK(rec.unflushed == 0 && rec.uploads == 3);
	st.visible = 1;
	CHECK(f.ops->cursor(f.head, &st) == 0);		/* the commit that shows it */
	bsxe_kms_cursor_result(0, &rec);
	CHECK(rec.unflushed == 1 && rec.plane_width == 128 && rec.plane_pitch == 512);
	st.x = 2700;
	CHECK(f.ops->cursor(f.head, &st) == 0);		/* a legacy move with it */
	CHECK(h->cursor.record.unflushed == 2);
	up.visible = 1; up.x = 2700; up.y = 480;
	CHECK(f.ops->cursor(f.head, &up) == 0);		/* an upload while visible */
	CHECK(h->cursor.record.unflushed == 3);
	dbl.cursor_import_unflushed = false;
	CHECK(f.ops->cursor(f.head, &up) == 0 && f.ops->cursor(f.head, &st) == 0);
	CHECK(h->cursor.record.unflushed == 3);		/* a written image again */
	bsxe_kms_unbind(g.head);
	bsxe_kms_unbind(f.head);
}

/* ------------------------------------------------------------------------------------------- #838/#839 VRR */

/* The CRTC's vrr_enabled and vtotal at each commit, in order, and whether it allowed a modeset. */
static struct { int n; bool vrr[16], allow[16]; int vtotal[16]; } vrr_seen;
static void vrr_after_commit(void)
{
	struct drm_crtc *a = &dbl.dev.crtcs[0];

	if (vrr_seen.n < 16) {
		vrr_seen.vrr[vrr_seen.n] = a->state->vrr_enabled;
		vrr_seen.allow[vrr_seen.n] = dbl.last_allow_modeset;
		vrr_seen.vtotal[vrr_seen.n++] = a->state->mode.vtotal;
	}
	dbl.after_commit = vrr_after_commit;	/* the double runs the hook once per arming */
}

/* Both boot arguments absent: the snapshot carries no VRR facts, no commit sets vrr_enabled, the rate changes keep
 * their one commit and the flip wait its two nominal frames. */
static void test_vrr_off_without_boot_args(void)
{
	struct bsxe_kms_vrr_record v;
	struct fbside f = { 0 };
	struct BsxeKmsFlip r;
	int commits;

	setup_lrr(0, true);
	dbl.lrr = true;
	CHECK(bind(&f, 0, true) == 0 && snapshot(&f) == 0 && snap.vrr == 0);
	for (uint32_t i = 0; i < snap.modeCount; i++)
		CHECK(!(snap.modes[i].flags & BSXE_KMS_MODE_FLAG_JOINED));
	commits = dbl.commits;
	CHECK(f.ops->setMode(f.head, snap.epoch, 0, &f.memory, 2880 * 4) == 1 && dbl.commits == commits + 1);
	CHECK(f.ops->setMode(f.head, snap.epoch, 1, &f.memory, 2880 * 4) == 1 && dbl.commits == commits + 2);
	CHECK(f.ops->setMode(f.head, snap.epoch, 1 | BSXE_KMS_MODE_VRR, &f.memory, 2880 * 4) == -EINVAL &&
	      dbl.commits == commits + 2);
	r = flipreq(&f, NULL, 2880, 1920);
	CHECK(f.ops->flip(f.head, &r) == 0);
	dbl.during_wait = DBL_WAIT_VBLANK;
	CHECK(f.ops->flip(f.head, &r) == 0 && dbl.last_wait_jiffies == 16);
	dbl_vblank(&dbl.dev.crtcs[0]);
	CHECK(!dbl.dev.crtcs[0].state->vrr_enabled);
	bsxe_kms_vrr_result(0, &v);
	CHECK(v.offer == 0 && v.f2 == 0 && v.commits == 0 && v.on == 0 && v.floor_hz == 0);
}

/* F2's floor on the panel's 120 Hz timing (2980 px lines at 715201 kHz): the lines Linux's vmax gets from it
 * (intel_vrr.c E-DISP-VRR-FLOOR) and that frame in ns. 54 Hz (#977): 4444 lines, 18.52 ms. */
#define F2_VMAX (715201u * 1000 / (2980 * BSXE_KMS_VRR_FLOOR_HZ))
#define F2_FRAME_NS ((uint64_t)F2_VMAX * 2980 * 1000000 / 715201)

/* F2 (bigsurf-xe-display-vrr=1): the claim is today's commit, then one fastset of vrr_enabled alone; Linux's vmax is
 * the 60 Hz floor's 4000 lines. A rate change turns VRR off in its own fastset first, changes the rate, and turns it
 * on again; at 60 Hz the floor leaves Linux no range (enable 0, uapi still on). */
static void test_vrr_f2_fastset_and_mode_change(void)
{
	struct bsxe_kms_vrr_record v;
	struct fbside f = { 0 };
	struct drm_crtc *a = &dbl.dev.crtcs[0];
	char line[128];
	int commits;

	setup_lrr(0, true);
	dbl.lrr = true;
	bsxe_kms_set_vrr(0, 1);
	memset(&vrr_seen, 0, sizeof(vrr_seen));
	dbl.after_commit = vrr_after_commit;
	CHECK(bind(&f, 0, true) == 0 && snapshot(&f) == 0 && snap.vrr == 0);	/* the offer stays off */
	CHECK(vrr_seen.n == 2 && !vrr_seen.vrr[0] && vrr_seen.allow[0] && vrr_seen.vrr[1] && !vrr_seen.allow[1] &&
	      vrr_seen.vtotal[1] == 2000);
	snprintf(line, sizeof(line), "what=kms-vrr slot=0 on=1 floor=%d enable=1 vmin=2000 vmax=%u", BSXE_KMS_VRR_FLOOR_HZ,
		 F2_VMAX);
	CHECK(a->state->vrr_enabled && log_has(line));
	bsxe_kms_vrr_result(0, &v);
	CHECK(v.f2 == 1 && v.want == 1 && v.twin == 0 && v.floor_hz == BSXE_KMS_VRR_FLOOR_HZ && v.on == 1 &&
	      v.commits == 1 && v.failed == 0 && v.ret == 0);
	CHECK(v.linux_state.enable == 1 && v.linux_state.vmin == 2000 && v.linux_state.flipline == 2001 &&
	      v.linux_state.vmax == F2_VMAX);
	/* 60 Hz: off, the rate (no modeset allowed, VRR off), on. #977: a rate at or under 60 Hz keeps the 60 Hz floor, so
	 * Linux's vmax is the mode's vtotal (4000): no range, VRR not enabled, the frame fixed at 4000 lines */
	memset(&vrr_seen, 0, sizeof(vrr_seen));
	commits = dbl.commits;
	CHECK(f.ops->setMode(f.head, snap.epoch, 0, &f.memory, 2880 * 4) == 1 && dbl.commits == commits + 3);
	CHECK(vrr_seen.n == 3 && !vrr_seen.vrr[0] && vrr_seen.vtotal[0] == 2000 && !vrr_seen.vrr[1] &&
	      vrr_seen.vtotal[1] == 4000 && vrr_seen.vrr[2] && vrr_seen.vtotal[2] == 4000);
	CHECK(!vrr_seen.allow[0] && !vrr_seen.allow[1] && !vrr_seen.allow[2]);
	bsxe_kms_vrr_result(0, &v);
	CHECK(v.on == 1 && v.commits == 3 && v.floor_hz == BSXE_KMS_VRR_F2_ABOVE_HZ && v.linux_state.enable == 0 &&
	      v.linux_state.vmin == 0 && v.linux_state.vmax == 0 && a->state->mode.vtotal == 4000);
	CHECK(log_has("what=kms-vrr slot=0 on=1 floor=60 enable=0 vmin=0 vmax=0"));
	/* the same mode again: no commit */
	commits = dbl.commits;
	CHECK(f.ops->setMode(f.head, snap.epoch, 0, &f.memory, 2880 * 4) == 1 && dbl.commits == commits);
	/* back to 120 Hz: VRR on again with the floor's vmax */
	CHECK(f.ops->setMode(f.head, snap.epoch, 1, &f.memory, 2880 * 4) == 1 && dbl.commits == commits + 3);
	bsxe_kms_vrr_result(0, &v);
	CHECK(v.on == 1 && v.floor_hz == BSXE_KMS_VRR_FLOOR_HZ && v.linux_state.enable == 1 &&
	      v.linux_state.vmin == 2000 && v.linux_state.vmax == F2_VMAX);
	/* Linux refusing the fastset (an Adaptive-Sync SDP sink: the infoframe change needs a modeset): VRR off and on
	 * again each retried once with a modeset allowed */
	dbl.force_modeset = true;
	commits = dbl.commits;
	CHECK(f.ops->setMode(f.head, snap.epoch, 0, &f.memory, 2880 * 4) == 0);
	dbl.force_modeset = false;
	bsxe_kms_vrr_result(0, &v);
	CHECK(v.modesets == 2 && v.on == 1 && v.ret == 0 && a->state->vrr_enabled && a->state->mode.vtotal == 4000);
	/* a disable clears vrr_enabled with the CRTC */
	CHECK(f.ops->disable(f.head) == 0 && !a->state->vrr_enabled);
	dbl.after_commit = NULL;
}

/* F2 and the offer together (the Surface's VRR boot): the twin on the same 120 Hz mode keeps vrr_enabled but drops F2's
 * floor, so one fastset recomputes Linux's vrr.* (vmax 8000, the EDID's 30 Hz) with VRR kept; the fixed mode back
 * puts the floor's vmax again; the same mode and floor once more makes no commit. */
static void test_vrr_floor_change_under_vrr_commits_vmax(void)
{
	struct bsxe_kms_vrr_record v;
	struct fbside f = { 0 };
	struct drm_crtc *a = &dbl.dev.crtcs[0];
	int commits;

	setup_lrr(0, true);
	dbl.lrr = true;
	bsxe_kms_set_vrr(1, 1);
	CHECK(bind(&f, 0, true) == 0 && snapshot(&f) == 0 && a->state->vrr_enabled);
	bsxe_kms_vrr_result(0, &v);
	CHECK(v.floor_hz == BSXE_KMS_VRR_FLOOR_HZ && v.commits == 1 && v.linux_state.vmax == F2_VMAX);
	/* the twin: one fastset, VRR kept, vmax from the EDID minimum */
	memset(&vrr_seen, 0, sizeof(vrr_seen));
	dbl.after_commit = vrr_after_commit;
	commits = dbl.commits;
	CHECK(f.ops->setMode(f.head, snap.epoch, 1 | BSXE_KMS_MODE_VRR, &f.memory, 2880 * 4) == 1);
	CHECK(dbl.commits == commits + 1 && vrr_seen.n == 1 && vrr_seen.vrr[0] && !vrr_seen.allow[0] &&
	      vrr_seen.vtotal[0] == 2000 && !a->state->mode_changed && a->state->vrr_enabled);
	bsxe_kms_vrr_result(0, &v);
	CHECK(v.twin == 1 && v.floor_hz == 0 && v.on == 1 && v.commits == 2 && v.failed == 0 && v.modesets == 0 &&
	      v.ret == 0);
	CHECK(v.linux_state.enable == 1 && v.linux_state.vmin == 2000 && v.linux_state.vmax == 8000);
	CHECK(log_has("what=kms-vrr slot=0 on=1 floor=0 enable=1 vmin=2000 vmax=8000"));
	/* the twin again: nothing to commit */
	commits = dbl.commits;
	CHECK(f.ops->setMode(f.head, snap.epoch, 1 | BSXE_KMS_MODE_VRR, &f.memory, 2880 * 4) == 1 &&
	      dbl.commits == commits);
	/* the fixed mode: F2's floor again in one fastset */
	CHECK(f.ops->setMode(f.head, snap.epoch, 1, &f.memory, 2880 * 4) == 1 && dbl.commits == commits + 1 &&
	      !dbl.last_allow_modeset && a->state->vrr_enabled);
	bsxe_kms_vrr_result(0, &v);
	CHECK(v.twin == 0 && v.floor_hz == BSXE_KMS_VRR_FLOOR_HZ && v.commits == 3 && v.linux_state.vmax == F2_VMAX);
	commits = dbl.commits;
	CHECK(f.ops->setMode(f.head, snap.epoch, 1, &f.memory, 2880 * 4) == 1 && dbl.commits == commits);
	bsxe_kms_vrr_result(0, &v);
	CHECK(v.commits == 3);
	/* Linux refusing the fastset: retried once with a modeset allowed, the new vmax committed */
	dbl.force_modeset = true;
	CHECK(f.ops->setMode(f.head, snap.epoch, 1 | BSXE_KMS_MODE_VRR, &f.memory, 2880 * 4) == 1);
	dbl.force_modeset = false;
	bsxe_kms_vrr_result(0, &v);
	CHECK(v.modesets == 1 && v.ret == 0 && v.on == 1 && v.linux_state.vmax == 8000);
	dbl.after_commit = NULL;
}

/* A flip waiting on the one in flight under VRR: the latch comes at the latest at vmax, so the bound is two vmax
 * frames (F2: 2 x 18.52 ms), and the flip commits as a page flip with vrr_enabled kept. */
static void test_vrr_flip_in_flight_waits_two_vmax_frames(void)
{
	struct fbside f = { 0 };
	struct BsxeKmsFlip r;
	struct drm_crtc *a = &dbl.dev.crtcs[0];
	int commits;

	setup_lrr(0, true);
	dbl.lrr = true;
	bsxe_kms_set_vrr(0, 1);
	CHECK(bind(&f, 0, true) == 0 && a->state->vrr_enabled);
	r = flipreq(&f, NULL, 2880, 1920);
	commits = dbl.commits;
	CHECK(f.ops->flip(f.head, &r) == 0);
	dbl.during_wait = DBL_WAIT_VBLANK;
	CHECK(f.ops->flip(f.head, &r) == 0);
	CHECK(dbl.waits == 1 && f.dones == 1 && dbl.last_wait_jiffies == 2 * F2_FRAME_NS / 1000000);
	CHECK(dbl.commits == commits + 2 && !dbl.last_allow_modeset && a->state->vrr_enabled);
	dbl_vblank(a);
	CHECK(f.dones == 2);
}

/* #841 VRR9: the panel on its VRR twin (vmin 2000, vmax 8000 lines of 2980 px at 715201 kHz: 8.3336 and 33.334 ms;
 * the double's mach clock runs at half the ns rate). */
static struct fbside vrr_f;
static void vrr_twin_on(void)
{
	struct drm_crtc *a = &dbl.dev.crtcs[0];

	setup_lrr(0, true);
	dbl.lrr = true;
	bsxe_kms_set_vrr(1, 0);
	memset(&vrr_f, 0, sizeof(vrr_f));
	CHECK(bind(&vrr_f, 0, true) == 0 && snapshot(&vrr_f) == 0);
	CHECK(vrr_f.ops->setMode(vrr_f.head, snap.epoch, 1 | BSXE_KMS_MODE_VRR, &vrr_f.memory, 2880 * 4) == 1 &&
	      a->state->vrr_enabled);
	dbl_vblank(a);	/* the frame start a request's window is measured from */
}
static uint64_t vrr_abs(uint64_t lines) { return lines * 2980 * 1000000ull / 715201 / 2; }
/* The frame start the bridge measures from: the vblank stamp, or the clock while the stamp is ahead of it. */
static uint64_t vrr_start(void)
{
	const uint64_t edge = (uint64_t)dbl.dev.crtcs[0].vbl_time / 2;

	return edge < dbl.abs_now ? edge : dbl.abs_now;
}


/* bsxe_kms_op_flip on the VRR twin with WindowServer's requested time ahead of the clock (#1045). The call is made
 * from BigSurfAccel's display pipe inside the framebuffer's gate, so it must not wait for that time: it commits at
 * the instant it is called (no sleep asked of the kernel, the clock where it was), as a page flip with VRR kept, and
 * answers the frame's shortest and longest durations and the target. The transcoder places the latch.
 * A pointer move at that same instant, the flip still armed, is served on the cursor plane's fast path without a
 * commit or a wait for the flip. */
static void test_vrr_present_commits_without_waiting(void)
{
	struct BsxeKmsCursor c = { .memory = &vrr_f.memory, .size = 64, .x = 10, .y = 20, .visible = 1 };
	struct drm_crtc *a = &dbl.dev.crtcs[0];
	struct bsxe_kms_vrr_record rec;
	struct BsxeKmsFlipVrr v = { 0 };
	struct BsxeKmsFlip r;
	uint64_t start, now;
	ktime_t now_ns;
	int commits, waits, fast;

	vrr_twin_on();
	CHECK(vrr_f.ops->cursor(vrr_f.head, &c) == 0);	/* the pointer's image, before any flip */
	c.memory = NULL;
	r = flipreq(&vrr_f, NULL, 2880, 1920);
	r.vrr = &v;
	/* 12 ms after the frame start, inside [8.33, 33.3] ms */
	start = vrr_start();
	now = dbl.abs_now;
	now_ns = dbl.now_ns;
	v.present = start + 6000000;
	commits = dbl.commits;
	CHECK(vrr_f.ops->flip(vrr_f.head, &r) == 0);
	CHECK(dbl.sleeps == 0 && dbl.abs_now == now && dbl.now_ns == now_ns);
	CHECK(dbl.commits == commits + 1 && dbl.armed[0] && !dbl.last_allow_modeset && a->state->vrr_enabled);
	CHECK(v.vrr == 1 && v.outcome == BSXE_KMS_PRESENT_HONOURED && v.target == v.present);
	CHECK(v.minFrame == vrr_abs(2000) && v.maxFrame == vrr_abs(8000));
	commits = dbl.commits;
	waits = dbl.flip_waits;
	fast = dbl.cursor_fast;
	c.x += 3;
	CHECK(vrr_f.ops->cursor(vrr_f.head, &c) == 0 && dbl.armed[0] && vrr_f.dones == 0);
	CHECK(dbl.cursor_fast == fast + 1 && dbl.commits == commits && dbl.flip_waits == waits && dbl.abs_now == now);
	CHECK(a->cursor->state->crtc_x == c.x);
	dbl_vblank(a);
	CHECK(vrr_f.dones == 1);
	/* before the frame's shortest (4 ms; the flipline is at 8.33 ms): the transcoder ends the frame there */
	start = vrr_start();
	now = dbl.abs_now;
	v = (struct BsxeKmsFlipVrr){ .present = start + 2000000 };
	commits = dbl.commits;
	CHECK(vrr_f.ops->flip(vrr_f.head, &r) == 0 && dbl.sleeps == 0 && dbl.abs_now == now && dbl.commits == commits + 1);
	CHECK(v.outcome == BSXE_KMS_PRESENT_CLAMP_MIN && v.target == start + vrr_abs(2000));
	dbl_vblank(a);
	CHECK(vrr_f.dones == 2);
	bsxe_kms_vrr_result(0, &rec);
	CHECK(rec.present_honoured == 1 && rec.present_clamp_min == 1);
}

static void test_flip_request_sequence_at_latch(void)
{
	struct drm_crtc *a = &dbl.dev.crtcs[0];
	struct bsxe_kms_flip_record record;
	struct BsxeKmsFlipVrr v = { .sequence = 42 };
	struct BsxeKmsFlip request;

	vrr_twin_on();
	request = flipreq(&vrr_f, NULL, 2880, 1920);
	request.vrr = &v;
	CHECK(vrr_f.ops->flip(vrr_f.head, &request) == 0);
	bsxe_kms_flip_result(0, &record);
	CHECK(record.sequenced_latches == 0 && record.out_of_order_latches == 0);
	dbl_vblank(a);
	v.sequence = 43;
	CHECK(vrr_f.ops->flip(vrr_f.head, &request) == 0);
	dbl_vblank(a);
	v.sequence = 41;
	CHECK(vrr_f.ops->flip(vrr_f.head, &request) == 0);
	bsxe_kms_flip_result(0, &record);
	CHECK(record.sequenced_latches == 2 && record.out_of_order_latches == 0);
	dbl_vblank(a);
	bsxe_kms_flip_result(0, &record);
	CHECK(record.sequenced_latches == 3 && record.out_of_order_latches == 1);
}

/* The requests WindowServer's transaction can carry, each answered and committed in the call without a sleep: a time
 * already passed, one beyond the frame's longest (the target is that latch), one before the frame's shortest under
 * per-frame limits (the target is that latch), none at all; limits outside [vmin, vmax] fall back as Apple's
 * Validate_Populate_OS_Req_Min_Max does. */
static void test_vrr_present_clamps(void)
{
	struct drm_crtc *a = &dbl.dev.crtcs[0];
	struct bsxe_kms_vrr_record rec;
	struct BsxeKmsFlipVrr v;
	struct BsxeKmsFlip r;
	uint64_t start;
	int pushes;

	vrr_twin_on();
	r = flipreq(&vrr_f, NULL, 2880, 1920);
	r.vrr = &v;
	/* in the past */
	v = (struct BsxeKmsFlipVrr){ .present = dbl.abs_now - 1 };
	CHECK(vrr_f.ops->flip(vrr_f.head, &r) == 0 && v.vrr == 1 && v.outcome == BSXE_KMS_PRESENT_PAST && dbl.sleeps == 0);
	dbl_vblank(a);
	/* beyond vmax: the frame's latest latch */
	start = vrr_start();
	v = (struct BsxeKmsFlipVrr){ .present = start + 30000000 };	/* 60 ms */
	CHECK(vrr_f.ops->flip(vrr_f.head, &r) == 0 && v.outcome == BSXE_KMS_PRESENT_CLAMP_MAX &&
	      v.target == start + vrr_abs(8000) && dbl.sleeps == 0);
	dbl_vblank(a);
	/* per-frame limits 2000 and 4000 lines over vmin: shortest 4000, longest 6000; a request at 5 ms has its target
	 * at 16.7. The reported frames stay the mode's own (test_vrr_present_reports_the_modes_window). */
	start = vrr_start();
	v = (struct BsxeKmsFlipVrr){ .present = start + 2500000, .minLines = 2000, .maxLines = 4000, .limits = 1 };
	CHECK(vrr_f.ops->flip(vrr_f.head, &r) == 0 && v.outcome == BSXE_KMS_PRESENT_CLAMP_MIN &&
	      v.minFrame == vrr_abs(2000) && v.maxFrame == vrr_abs(8000) && v.target == start + vrr_abs(4000) && dbl.sleeps == 0);
	dbl_vblank(a);
	/* limits past vmax: the mode's own range bounds the target */
	start = vrr_start();
	v = (struct BsxeKmsFlipVrr){ .present = start + 30000000, .minLines = 9000, .maxLines = 9500, .limits = 1 };
	CHECK(vrr_f.ops->flip(vrr_f.head, &r) == 0 && v.outcome == BSXE_KMS_PRESENT_CLAMP_MAX &&
	      v.target == start + vrr_abs(8000) && dbl.sleeps == 0);
	dbl_vblank(a);
	/* no requested time */
	v = (struct BsxeKmsFlipVrr){ 0 };
	CHECK(vrr_f.ops->flip(vrr_f.head, &r) == 0 && v.outcome == BSXE_KMS_PRESENT_FREE && v.vrr == 1 && v.target == 0 &&
	      dbl.sleeps == 0);
	dbl_vblank(a);
	/* a stale frame start (no vblank for longer than a longest frame) is not measured from: no target, and the
	 * push waits for the requested time itself, 2 ms ahead */
	dbl.now_ns += 40000000;
	dbl.abs_now += 20000000;
	v = (struct BsxeKmsFlipVrr){ .present = dbl.abs_now + 1000000 };
	pushes = dbl.pushes;
	CHECK(vrr_f.ops->flip(vrr_f.head, &r) == 0 && v.outcome == BSXE_KMS_PRESENT_NO_FRAME && v.target == 0 &&
	      dbl.sleeps == 0 && dbl.pushes == pushes && hold_dbl[0].pending);
	dbl_vblank(a);
	CHECK(vrr_f.dones == 6);
	bsxe_kms_vrr_result(0, &rec);
	CHECK(rec.present_past == 1 && rec.present_clamp_max == 2 && rec.present_clamp_min == 1 && rec.present_free == 1 &&
	      rec.present_no_frame == 1 && rec.present_honoured == 0);
}

/* setMode from the twin to the fixed mode: a request on the twin is answered, one after the switch is not (vrr 0,
 * NONE, no target), and both flips are committed. */
static void test_vrr_present_twin_left(void)
{
	struct drm_crtc *a = &dbl.dev.crtcs[0];
	struct bsxe_kms_vrr_record rec;
	struct BsxeKmsFlipVrr v;
	struct BsxeKmsFlip r;

	vrr_twin_on();
	r = flipreq(&vrr_f, NULL, 2880, 1920);
	r.vrr = &v;
	v = (struct BsxeKmsFlipVrr){ .present = vrr_start() + 6000000 };
	CHECK(vrr_f.ops->flip(vrr_f.head, &r) == 0 && v.vrr == 1 && v.outcome == BSXE_KMS_PRESENT_HONOURED);
	dbl_vblank(a);
	CHECK(vrr_f.dones == 1);
	CHECK(vrr_f.ops->setMode(vrr_f.head, snap.epoch, 1, &vrr_f.memory, 2880 * 4) == 1 && !a->state->vrr_enabled);
	v = (struct BsxeKmsFlipVrr){ .present = dbl.abs_now + 6000000, .vrr = 7, .outcome = 7 };
	CHECK(vrr_f.ops->flip(vrr_f.head, &r) == 0 && v.vrr == 0 && v.outcome == BSXE_KMS_PRESENT_NONE && v.target == 0 &&
	      dbl.sleeps == 0);
	dbl_vblank(a);
	CHECK(vrr_f.dones == 2);
	bsxe_kms_vrr_result(0, &rec);
	CHECK(rec.present_honoured == 1);
}

/* What bsxe_kms_op_flip answers WindowServer on the VRR twin when it asks for one fixed frame length, as it does for
 * its first variable-rate frame (limits with minLines = maxLines = 0: shortest = longest = 8.33 ms). The reported
 * window stays the mode's own [vmin, vmax]: BigSurfAccel passes it on as the display's frame range, and WindowServer
 * stops treating the display as variable-rate when the two are equal. The limits themselves are state for the
 * target: the next flip, which carries none, is still clamped to the fixed length, and a mode change returns to the
 * mode's window. */
static void test_vrr_present_reports_the_modes_window(void)
{
	struct drm_crtc *a = &dbl.dev.crtcs[0];
	struct bsxe_kms_vrr_record rec;
	struct BsxeKmsFlipVrr v;
	struct BsxeKmsFlip r;
	uint64_t start;

	vrr_twin_on();
	r = flipreq(&vrr_f, NULL, 2880, 1920);
	r.vrr = &v;
	start = vrr_start();
	v = (struct BsxeKmsFlipVrr){ .present = start + 2000000, .limits = 1 };
	CHECK(vrr_f.ops->flip(vrr_f.head, &r) == 0 && v.vrr == 1 && v.outcome == BSXE_KMS_PRESENT_CLAMP_MIN);
	CHECK(v.minFrame == vrr_abs(2000) && v.maxFrame == vrr_abs(8000) && v.target == start + vrr_abs(2000));
	dbl_vblank(a);
	/* no limits in this one, 12 ms asked: the fixed length the last flip set still bounds the frame */
	start = vrr_start();
	v = (struct BsxeKmsFlipVrr){ .present = start + 6000000 };
	CHECK(vrr_f.ops->flip(vrr_f.head, &r) == 0 && v.outcome == BSXE_KMS_PRESENT_CLAMP_MAX &&
	      v.target == start + vrr_abs(2000));
	CHECK(v.minFrame == vrr_abs(2000) && v.maxFrame == vrr_abs(8000));
	dbl_vblank(a);
	bsxe_kms_vrr_result(0, &rec);
	CHECK(rec.limits_set == 1 && rec.limit_min_lines == 0 && rec.limit_max_lines == 0);
	/* limits that widen the frame again, then none: 12 ms is inside */
	start = vrr_start();
	v = (struct BsxeKmsFlipVrr){ .present = start + 2000000, .limits = 1, .maxLines = 6000 };
	CHECK(vrr_f.ops->flip(vrr_f.head, &r) == 0 && v.outcome == BSXE_KMS_PRESENT_CLAMP_MIN);
	dbl_vblank(a);
	start = vrr_start();
	v = (struct BsxeKmsFlipVrr){ .present = start + 2000000, .limits = 1 };
	CHECK(vrr_f.ops->flip(vrr_f.head, &r) == 0);
	dbl_vblank(a);
	/* the fixed mode and the twin again: the limits went with the VRR state they were set in */
	CHECK(vrr_f.ops->setMode(vrr_f.head, snap.epoch, 1, &vrr_f.memory, 2880 * 4) == 1 && !a->state->vrr_enabled);
	CHECK(vrr_f.ops->setMode(vrr_f.head, snap.epoch, 1 | BSXE_KMS_MODE_VRR, &vrr_f.memory, 2880 * 4) == 1 &&
	      a->state->vrr_enabled);
	dbl_vblank(a);
	bsxe_kms_vrr_result(0, &rec);
	CHECK(rec.limits_set == 0);
	start = vrr_start();
	v = (struct BsxeKmsFlipVrr){ .present = start + 6000000 };
	CHECK(vrr_f.ops->flip(vrr_f.head, &r) == 0 && v.outcome == BSXE_KMS_PRESENT_HONOURED && v.target == v.present);
	dbl_vblank(a);
	CHECK(vrr_f.dones == 5);
}

/* A flip on the VRR twin that asks for a latch after the frame's flipline, as WindowServer does when it skips a
 * refresh (here 12 ms into the frame; the flipline is at 8.33 ms). bsxe_kms_op_flip commits at once and returns, and
 * the commit writes no push: the double's commit asks bsxe_kms_push_held where fork edit E-DISP-VRR-PUSH does. The
 * bridge's timer sends the push one guardband (80 lines) before the requested time, so the transcoder ends the frame
 * there and the flip latches at the requested time instead of on arrival. A late timer thread latches it that much
 * later, never earlier. A request at the flipline keeps Linux's push with the commit, and a refused commit leaves
 * no push owed. */
static int vrr_run(struct drm_crtc *crtc, uint64_t ns);
static void vrr_frame_ends(void) { dbl_frame(&dbl.dev.crtcs[0]); }
static void vrr_frame_ends_in_getter(void) { dbl.get_state_fn = NULL; vrr_frame_ends(); }
static void test_vrr_present_push_waits_for_the_requested_time(void)
{
	struct BsxeKmsCursor c = { .memory = &vrr_f.memory, .size = 64, .x = 10, .y = 20, .visible = 1 };
	struct drm_crtc *a = &dbl.dev.crtcs[0];
	struct bsxe_kms_vrr_record rec;
	struct BsxeKmsFlipVrr v = { 0 };
	struct BsxeKmsFlip r;
	uint64_t start, now;
	int pushes, commits;

	vrr_twin_on();
	r = flipreq(&vrr_f, NULL, 2880, 1920);
	r.vrr = &v;
	start = vrr_start();
	now = dbl.abs_now;
	v.present = start + 6000000;
	pushes = dbl.pushes;
	commits = dbl.commits;
	CHECK(vrr_f.ops->flip(vrr_f.head, &r) == 0 && v.outcome == BSXE_KMS_PRESENT_HONOURED && v.target == v.present);
	CHECK(dbl.commits == commits + 1 && dbl.armed[0] && dbl.sleeps == 0 && dbl.abs_now == now);
	CHECK(dbl.pushes == pushes && hold_dbl[0].pending);
	/* half a millisecond before the push is due the frame is past its flipline and has not ended */
	CHECK(vrr_run(a, (v.target - vrr_abs(80) - dbl.abs_now) * 2 - 500000) == 0 && vrr_f.dones == 0 &&
	      dbl.pushes == pushes);
	CHECK(vrr_run(a, 1000000) == 1 && dbl.pushes == pushes + 1 && vrr_f.dones == 1);
	CHECK(vrr_f.done_tick + 5000 >= v.target && vrr_f.done_tick <= v.target + 5000);
	/* the timer's thread dispatched 0.3 ms late: the latch is 0.3 ms after the requested time */
	fine_late = 300000;
	start = vrr_start();
	v = (struct BsxeKmsFlipVrr){ .present = start + 8000000 };
	pushes = dbl.pushes;
	CHECK(vrr_f.ops->flip(vrr_f.head, &r) == 0 && v.outcome == BSXE_KMS_PRESENT_HONOURED && dbl.pushes == pushes);
	CHECK(vrr_run(a, 20000000) == 1 && dbl.pushes == pushes + 1 && vrr_f.dones == 2);
	CHECK(vrr_f.done_tick >= v.target + 150000 - 5000 && vrr_f.done_tick <= v.target + 150000 + 5000);
	fine_late = 0;
	/* 4 ms asked, before the flipline: the commit pushes and the transcoder ends the frame at the flipline */
	start = vrr_start();
	v = (struct BsxeKmsFlipVrr){ .present = start + 2000000 };
	pushes = dbl.pushes;
	CHECK(vrr_f.ops->flip(vrr_f.head, &r) == 0 && v.outcome == BSXE_KMS_PRESENT_CLAMP_MIN &&
	      dbl.pushes == pushes + 1 && !hold_dbl[0].pending);
	CHECK(vrr_run(a, 10000000) == 1 && vrr_f.dones == 3 && dbl.pushes == pushes + 1);
	CHECK(vrr_f.done_tick + 5000 >= v.target && vrr_f.done_tick <= v.target + 5000);
	/* 12 ms asked and the commit refused: no push is owed, so the next commit on the CRTC, the pointer's first
	 * image, sends its own, and the timer's call finds nothing to send */
	start = vrr_start();
	v = (struct BsxeKmsFlipVrr){ .present = start + 6000000 };
	dbl.commit_error = -EINVAL;
	CHECK(vrr_f.ops->flip(vrr_f.head, &r) == -EINVAL && !dbl.armed[0] &&
	      bsxe_kms.heads[0].hold.state == BSXE_KMS_HOLD_NONE);
	pushes = dbl.pushes;
	CHECK(vrr_f.ops->cursor(vrr_f.head, &c) == 0 && dbl.pushes == pushes + 1);
	vrr_run(a, 20000000);
	CHECK(dbl.pushes == pushes + 1 && vrr_f.dones == 3);
	bsxe_kms_vrr_result(0, &rec);
	CHECK(rec.push_kept == 2 && rec.push_timed == 2);
}

/* A flip on the VRR twin that arrives 12 ms into the frame and asks for a latch at 16.17 ms, so its push is kept,
 * and WindowServer hides the pointer 1 ms after it: a blocking cursor commit under the head mutex, which waits for the flip to latch (the double's
 * commit runs the clocks to the frame's end, as drm_atomic_helper_wait_for_dependencies waits). The bridge sends
 * the kept push before that commit, so the flip latches one guardband later and the pointer call does not wait for
 * the frame's end at vmax (33 ms) behind a timer that needs the mutex it holds. The timer's call then sends nothing.
 * Second flip: the timer's thread waited for the CRTC lock while the frame ended at vmax and the flip latched; it
 * sends no push into the next frame and is not counted. */
static void test_vrr_blocking_commit_sends_the_kept_push(void)
{
	struct BsxeKmsCursor c = { .memory = &vrr_f.memory, .size = 64, .x = 10, .y = 20, .visible = 1 };
	struct drm_crtc *a = &dbl.dev.crtcs[0];
	struct bsxe_kms_vrr_record rec;
	struct BsxeKmsFlipVrr v = { 0 };
	struct BsxeKmsFlip r;
	uint64_t start, now;
	int pushes, commits;

	vrr_twin_on();
	CHECK(vrr_f.ops->cursor(vrr_f.head, &c) == 0);
	c.memory = NULL;
	r = flipreq(&vrr_f, NULL, 2880, 1920);
	r.vrr = &v;
	dbl_frame(a);	/* the frame the pointer's image commit pushed */
	CHECK(vrr_run(a, 12000000) == 0);
	start = vrr_start();
	v.present = start + 8085000;
	pushes = dbl.pushes;
	CHECK(vrr_f.ops->flip(vrr_f.head, &r) == 0 && v.outcome == BSXE_KMS_PRESENT_HONOURED && dbl.pushes == pushes);
	CHECK(vrr_run(a, 1000000) == 0 && vrr_f.dones == 0);
	now = dbl.abs_now;
	commits = dbl.commits;
	c.visible = 0;
	CHECK(vrr_f.ops->cursor(vrr_f.head, &c) == 0 && dbl.commits == commits + 1 && vrr_f.dones == 1);
	CHECK(dbl.abs_now < now + 500000 && vrr_f.done_tick < now + vrr_abs(80) + 5000 && vrr_f.done_tick < v.target);
	pushes = dbl.pushes;
	vrr_run(a, 12000000);	/* past the timer's time: nothing left to send */
	CHECK(dbl.pushes == pushes);
	bsxe_kms_vrr_result(0, &rec);
	CHECK(rec.push_kept == 1 && rec.push_timed == 0);
	dbl_frame(a);
	/* the frame ends and the flip latches while the timer's call waits for the CRTC lock */
	start = vrr_start();
	v = (struct BsxeKmsFlipVrr){ .present = start + 6000000 };
	pushes = dbl.pushes;
	CHECK(vrr_f.ops->flip(vrr_f.head, &r) == 0 && v.outcome == BSXE_KMS_PRESENT_HONOURED && dbl.pushes == pushes);
	dbl.lock_wait_fn = vrr_frame_ends;
	CHECK(vrr_run(a, 12000000) == 0 && vrr_f.dones == 2 && !dbl.lock_wait_fn);
	CHECK(dbl.pushes == pushes && !dbl.push_sent[0]);
	bsxe_kms_vrr_result(0, &rec);
	CHECK(rec.push_kept == 2 && rec.push_timed == 0);
	/* The next flip arrives while a flip's push is still kept: bsxe_kms_op_flip waits for that flip under the
	 * head mutex, so it sends the push first and waits one guardband, not until the frame's end at vmax. */
	CHECK(vrr_run(a, 12000000) == 0);
	start = vrr_start();
	v = (struct BsxeKmsFlipVrr){ .present = start + 8085000 };
	pushes = dbl.pushes;
	CHECK(vrr_f.ops->flip(vrr_f.head, &r) == 0 && v.outcome == BSXE_KMS_PRESENT_HONOURED && dbl.pushes == pushes);
	now = dbl.abs_now;
	dbl.wait_fn = vrr_frame_ends;
	v = (struct BsxeKmsFlipVrr){ 0 };
	CHECK(vrr_f.ops->flip(vrr_f.head, &r) == 0 && vrr_f.dones == 3 && !dbl.wait_fn);
	CHECK(dbl.abs_now < now + 500000 && vrr_f.done_tick < start + 8085000);
}

/* A flip that asks for a latch at or after the frame's end at vmax (60 ms asked, the frame ends at 33.3 ms): the
 * commit's push is kept and no timer is armed, because the transcoder ends the frame at vmax by itself and a push
 * sent then would end the next frame at its flipline. The flip latches at vmax, its target. A commit that reaches
 * its push only after that end keeps Linux's push. */
static void test_vrr_present_at_vmax_arms_no_timer(void)
{
	struct drm_crtc *a = &dbl.dev.crtcs[0];
	struct bsxe_kms_vrr_record rec;
	struct BsxeKmsFlipVrr v = { 0 };
	struct BsxeKmsFlip r;
	uint64_t start;
	int pushes;

	vrr_twin_on();
	r = flipreq(&vrr_f, NULL, 2880, 1920);
	r.vrr = &v;
	start = vrr_start();
	v.present = start + 30000000;
	pushes = dbl.pushes;
	CHECK(vrr_f.ops->flip(vrr_f.head, &r) == 0 && v.outcome == BSXE_KMS_PRESENT_CLAMP_MAX &&
	      v.target == start + vrr_abs(8000));
	CHECK(dbl.pushes == pushes && !hold_dbl[0].pending);
	CHECK(vrr_run(a, 40000000) == 1 && vrr_f.dones == 1 && dbl.pushes == pushes && !dbl.push_sent[0]);
	CHECK(vrr_f.done_tick + 5000 >= v.target && vrr_f.done_tick <= v.target + vrr_abs(80) + 5000);
	bsxe_kms_vrr_result(0, &rec);
	CHECK(rec.push_kept == 1 && rec.push_timed == 0);
	/* The same request, and the commit is delayed past the frame's end at vmax before it reaches its push (here
	 * inside a state getter): the flip is in the next frame, where nothing would end it before vmax again, so the
	 * commit pushes itself and the flip latches at that frame's flipline. */
	start = vrr_start();
	v = (struct BsxeKmsFlipVrr){ .present = start + 30000000 };
	pushes = dbl.pushes;
	dbl.get_state_fn = vrr_frame_ends_in_getter;
	CHECK(vrr_f.ops->flip(vrr_f.head, &r) == 0 && v.outcome == BSXE_KMS_PRESENT_CLAMP_MAX && !dbl.get_state_fn);
	CHECK(dbl.pushes == pushes + 1 && vrr_f.dones == 1);
	CHECK(vrr_run(a, 10000000) == 1 && vrr_f.dones == 2);
	bsxe_kms_vrr_result(0, &rec);
	CHECK(rec.push_kept == 1 && rec.push_timed == 0);
}

/* 60 frames a second on the VRR twin while WindowServer asks for limits (0, 0) on every flip, as it does on its
 * variable-rate path: each flip asks for a latch two refreshes ahead, 16.17 ms after the last one. The first is
 * submitted 7 ms into the frame, before the flipline (8.33 ms), the second 9 ms in, after it. Both latch at the
 * requested time. The limits bound only the reported target: aimed at it, the first would latch at the flipline,
 * 7.8 ms before the time it asked for, and frames of 8.33 and 16.17 ms would alternate with the submit time. */
static void test_vrr_present_two_refreshes_ahead_under_fixed_limits(void)
{
	struct drm_crtc *a = &dbl.dev.crtcs[0];
	struct BsxeKmsFlipVrr v = { 0 };
	struct BsxeKmsFlip r;
	uint64_t start;
	int pushes;

	vrr_twin_on();
	r = flipreq(&vrr_f, NULL, 2880, 1920);
	r.vrr = &v;
	CHECK(vrr_run(a, 7000000) == 0);
	start = vrr_start();
	v = (struct BsxeKmsFlipVrr){ .present = start + 8085000, .limits = 1 };
	pushes = dbl.pushes;
	CHECK(vrr_f.ops->flip(vrr_f.head, &r) == 0 && v.outcome == BSXE_KMS_PRESENT_CLAMP_MAX &&
	      v.target == start + vrr_abs(2000) && dbl.pushes == pushes && dbl.sleeps == 0);
	CHECK(vrr_run(a, 12000000) == 1 && vrr_f.dones == 1 && dbl.pushes == pushes + 1);
	CHECK(vrr_f.done_tick + 5000 >= v.present && vrr_f.done_tick <= v.present + 5000);
	CHECK(vrr_run(a, 6170000) == 0);	/* 19 ms after the first frame's start: 9 ms into this one */
	start = vrr_start();
	CHECK(dbl.abs_now > start + vrr_abs(2000));
	v = (struct BsxeKmsFlipVrr){ .present = start + 8085000, .limits = 1 };
	pushes = dbl.pushes;
	CHECK(vrr_f.ops->flip(vrr_f.head, &r) == 0 && v.outcome == BSXE_KMS_PRESENT_NO_FRAME && dbl.pushes == pushes);
	CHECK(vrr_run(a, 12000000) == 1 && vrr_f.dones == 2 && dbl.pushes == pushes + 1);
	CHECK(vrr_f.done_tick + 5000 >= v.present && vrr_f.done_tick <= v.present + 5000);
}

/* Without the twin (F2's 60 Hz floor: VRR on, no twin) and from a version-7 head nothing is answered. */
static void test_vrr_present_needs_twin_and_version_8(void)
{
	struct drm_crtc *a = &dbl.dev.crtcs[0];
	struct BsxeKmsFlipVrr v;
	struct BsxeKmsFlip r;
	struct fbside f = { 0 };
	struct BsxeKmsBind b;

	setup_lrr(0, true);
	dbl.lrr = true;
	bsxe_kms_set_vrr(0, 1);
	CHECK(bind(&f, 0, true) == 0 && a->state->vrr_enabled);
	dbl_vblank(a);
	r = flipreq(&f, NULL, 2880, 1920);
	r.vrr = &v;
	v = (struct BsxeKmsFlipVrr){ .present = dbl.abs_now + 3000000, .vrr = 7, .outcome = 7 };
	CHECK(f.ops->flip(f.head, &r) == 0 && v.vrr == 0 && v.outcome == BSXE_KMS_PRESENT_NONE && dbl.sleeps == 0);
	dbl_vblank(a);
	/* a version-7 framebuffer on the twin: its flip has no `vrr` field, which the bridge never reads */
	setup_lrr(0, true);
	dbl.lrr = true;
	bsxe_kms_set_vrr(1, 0);
	memset(&f, 0, sizeof(f));
	b = (struct BsxeKmsBind){ .version = 7, .slot = 0, .events = { .ctx = &f, .connect = fb_connect, .vblank = fb_vblank },
				  .memory = &f.memory, .pitch = 2880 * 4, .dead = fb_dead, .format = BSXE_KMS_FORMAT_BGRA };
	CHECK(bsxe_kms_bind(&b) == 0);
	f.ops = b.ops;
	f.head = b.head;
	CHECK(snapshot(&f) == 0 && f.ops->setMode(f.head, snap.epoch, 1 | BSXE_KMS_MODE_VRR, &f.memory, 2880 * 4) == 1);
	dbl_vblank(a);
	r = flipreq(&f, NULL, 2880, 1920);
	r.vrr = &v;
	v = (struct BsxeKmsFlipVrr){ .present = dbl.abs_now + 3000000, .vrr = 7, .outcome = 7 };
	CHECK(f.ops->flip(f.head, &r) == 0 && v.vrr == 7 && v.outcome == 7 && dbl.sleeps == 0);
}

/* bigsurf-vrr=1: the snapshot carries Linux's capability and range; the VRR twin of the current 120 Hz mode is one
 * fastset with the plane kept and Linux's own vmax (8000 = vtotal 2000 + the twin's extension 6000); the fixed mode
 * again turns it off. A sink Linux does not call capable has no `vrr`, and the twin is refused without a commit. */
static void test_vrr_twin_request(void)
{
	struct bsxe_kms_vrr_record v;
	struct fbside f = { 0 };
	struct drm_crtc *a = &dbl.dev.crtcs[0];
	int commits;

	setup_lrr(0, true);
	dbl.lrr = true;
	bsxe_kms_set_vrr(1, 0);
	CHECK(bind(&f, 0, true) == 0 && snapshot(&f) == 0);
	CHECK(snap.vrr == (BSXE_KMS_VRR_CAPABLE | 30 | (120 << 12)) && !a->state->vrr_enabled);
	CHECK(snap.modes[1].flags & BSXE_KMS_MODE_FLAG_CURRENT);
	commits = dbl.commits;
	CHECK(f.ops->setMode(f.head, snap.epoch, 1 | BSXE_KMS_MODE_VRR, &f.memory, 2880 * 4) == 1);
	CHECK(dbl.commits == commits + 1 && !dbl.last_allow_modeset && a->state->vrr_enabled);
	bsxe_kms_vrr_result(0, &v);
	CHECK(v.offer == 1 && v.twin == 1 && v.floor_hz == 0 && v.on == 1 && v.linux_state.vmax == 8000 &&
	      v.linux_state.vmin == 2000 && v.linux_state.enable == 1);
	CHECK(f.ops->setMode(f.head, snap.epoch, 1, &f.memory, 2880 * 4) == 1 && dbl.commits == commits + 2 &&
	      !a->state->vrr_enabled);
	bsxe_kms_vrr_result(0, &v);
	CHECK(v.twin == 0 && v.on == 0 && v.commits == 2);

	setup_lrr(0, false);
	bsxe_kms_set_vrr(1, 0);
	memset(&f, 0, sizeof(f));
	CHECK(bind(&f, 0, true) == 0 && snapshot(&f) == 0 && snap.vrr == 0);
	commits = dbl.commits;
	CHECK(f.ops->setMode(f.head, snap.epoch, 1 | BSXE_KMS_MODE_VRR, &f.memory, 2880 * 4) == -EINVAL &&
	      dbl.commits == commits);
	bsxe_kms_vrr_result(0, &v);
	CHECK(v.refused == 1 && v.ret == -EINVAL && v.on == 0);
}

/* #968 VRR12: the XDR's 5K120 on joined pipes B+C with the offer on. The twin of the joined mode turns vrr_enabled on
 * in one fastset on the head's CRTC, the joiner primary B (never on C), with Linux's vmax for the EDID's 47 Hz
 * (1 903 240 kHz / (5280 x 47) = 7669 lines), still joined; the fixed mode turns it off; an Adaptive-Sync SDP sink
 * gets the same VRR through one modeset retry, still joined. With F2 naming slot 1, the fixed mode runs VRR at the
 * floor (54 Hz: 1 903 240 kHz / (5280 x 54) = 6675 lines), and the twin and back change only the floor: commits without a modeset. A flip under VRR
 * completes. */
static void test_vrr_on_joined_pipes(void)
{
	struct bsxe_kms_vrr_record v;
	struct fbside p = { 0 }, f = { 0 }, g = { 0 };
	struct drm_crtc *b = &dbl.dev.crtcs[1], *c = &dbl.dev.crtcs[2];
	struct BsxeKmsFlip req;
	int i5k120 = -1, commits;
	uint32_t modesets;

	setup(true, true, true);
	dbl_three_pipes();
	dbl.joiner_khz = 1305600;
	sink(1, true, 4, 3, xdr_modes);
	dbl.sinks[1].vrr = true;
	dbl.sinks[1].range = (struct drm_monitor_range_info){ 47, 120 };
	bsxe_kms_set_ext_joiner(1);
	bsxe_kms_set_vrr(1, 0);
	bind(&p, 0, true);
	bind(&f, 1, false);
	bind(&g, 2, false);
	CHECK(set_mode(&f, &m5k_120) == 0 && b->state->dbl_joiner == 0x6 && !b->state->vrr_enabled);
	CHECK(snap.vrr == (BSXE_KMS_VRR_CAPABLE | 47 | (120 << 12)));
	for (uint32_t i = 0; i < snap.modeCount; i++) {
		bool joined = snap.modes[i].clockHz == (uint64_t)m5k_120.clock * 1000;

		CHECK(!!(snap.modes[i].flags & BSXE_KMS_MODE_FLAG_JOINED) == joined);
		if (joined)
			i5k120 = (int)i;
	}
	CHECK(i5k120 >= 0);
	/* the twin: one fastset on the primary */
	commits = dbl.commits;
	CHECK(f.ops->setMode(f.head, snap.epoch, (uint32_t)i5k120 | BSXE_KMS_MODE_VRR, &f.memory, 5120 * 4) == 1);
	CHECK(dbl.commits == commits + 1 && !dbl.last_allow_modeset && b->state->vrr_enabled &&
	      b->state->dbl_joiner == 0x6 && !(c->state && c->state->vrr_enabled));
	bsxe_kms_vrr_result(1, &v);
	CHECK(v.offer == 1 && v.f2 == 0 && v.twin == 1 && v.floor_hz == 0 && v.on == 1 && v.modesets == 0 &&
	      v.refused == 0 && v.ret == 0 && v.linux_state.enable == 1 && v.linux_state.vmin == 3003 &&
	      v.linux_state.flipline == 3004 && v.linux_state.vmax == 7669);
	CHECK(log_has("what=kms-vrr slot=1 on=1 floor=0 enable=1 vmin=3003 vmax=7669"));
	/* a flip on the joined head under VRR completes from the primary's vblank, VRR kept */
	req = flipreq(&f, NULL, 5120, 2880);
	CHECK(f.ops->flip(f.head, &req) == 0);
	dbl_vblank(b);
	CHECK(f.dones == 1 && b->state->vrr_enabled && b->state->dbl_joiner == 0x6);
	/* #1045: a flip 10 ms into the joined twin's frame asks for a latch at 14 ms, so its push is kept, and the
	 * pointer moves. On a joined CRTC Linux's intel_legacy_cursor_update commits blocking and waits for the flip
	 * (the double's update_plane does the same), under the head mutex the kept push's timer needs. The bridge
	 * sends the push before the move, so the flip latches then and the move does not wait for the frame's end
	 * at vmax (21 ms). */
	{
		struct BsxeKmsCursor cur = { .memory = &f.memory, .size = 64, .x = 10, .y = 20, .visible = 1 };
		struct BsxeKmsFlipVrr pv = { 0 };
		uint64_t now;
		int pushes, updates;

		CHECK(f.ops->cursor(f.head, &cur) == 0);
		dbl_frame(b);
		cur.memory = NULL;
		dbl.now_ns += 10000000;
		dbl.abs_now += 5000000;
		pv.present = dbl.abs_now + 2000000;
		req.vrr = &pv;
		pushes = dbl.pushes;
		CHECK(f.ops->flip(f.head, &req) == 0 && pv.outcome == BSXE_KMS_PRESENT_HONOURED && dbl.pushes == pushes);
		now = dbl.abs_now;
		updates = dbl.cursor_updates;
		commits = dbl.commits;
		cur.x += 5;
		CHECK(f.ops->cursor(f.head, &cur) == 0 && dbl.cursor_updates == updates + 1 && dbl.commits == commits + 1);
		CHECK(f.dones == 2 && dbl.abs_now < now + 500000 && f.done_tick < pv.present);
		req.vrr = NULL;
		dbl_frame(b);
	}
	/* the fixed mode: off */
	CHECK(f.ops->setMode(f.head, snap.epoch, (uint32_t)i5k120, &f.memory, 5120 * 4) == 1 && !b->state->vrr_enabled);
	bsxe_kms_vrr_result(1, &v);
	CHECK(v.twin == 0 && v.on == 0 && v.commits == 2 && b->state->dbl_joiner == 0x6);
	/* the AS SDP sink: the one retry with a modeset, still joined */
	dbl.force_modeset = true;
	CHECK(f.ops->setMode(f.head, snap.epoch, (uint32_t)i5k120 | BSXE_KMS_MODE_VRR, &f.memory, 5120 * 4) >= 0);
	dbl.force_modeset = false;
	bsxe_kms_vrr_result(1, &v);
	CHECK(v.on == 1 && v.twin == 1 && v.modesets == 1 && v.ret == 0 && v.linux_state.vmax == 7669 &&
	      b->state->vrr_enabled && b->state->dbl_joiner == 0x6 && !(c->state && c->state->vrr_enabled));
	CHECK(f.ops->setMode(f.head, snap.epoch, (uint32_t)i5k120, &f.memory, 5120 * 4) == 1 && !b->state->vrr_enabled);
	/* F2 on slot 1: the fixed mode at the 60 Hz floor, then floor changes under VRR without a modeset */
	bsxe_kms_set_vrr(1, 1u << 1);
	CHECK(f.ops->setMode(f.head, snap.epoch, (uint32_t)i5k120, &f.memory, 5120 * 4) == 1 && b->state->vrr_enabled);
	bsxe_kms_vrr_result(1, &v);
	CHECK(v.f2 == 1 && v.twin == 0 && v.floor_hz == BSXE_KMS_VRR_FLOOR_HZ && v.on == 1 &&
	      v.linux_state.vmax == 1903240u * 1000 / (5280 * BSXE_KMS_VRR_FLOOR_HZ));
	modesets = v.modesets;
	commits = dbl.commits;
	CHECK(f.ops->setMode(f.head, snap.epoch, (uint32_t)i5k120 | BSXE_KMS_MODE_VRR, &f.memory, 5120 * 4) == 1);
	CHECK(dbl.commits == commits + 1 && !dbl.last_allow_modeset && b->state->vrr_enabled &&
	      b->state->dbl_joiner == 0x6);
	bsxe_kms_vrr_result(1, &v);
	CHECK(v.twin == 1 && v.floor_hz == 0 && v.on == 1 && v.modesets == modesets && v.linux_state.vmax == 7669);
	commits = dbl.commits;
	CHECK(f.ops->setMode(f.head, snap.epoch, (uint32_t)i5k120, &f.memory, 5120 * 4) == 1);
	CHECK(dbl.commits == commits + 1 && !dbl.last_allow_modeset && b->state->vrr_enabled &&
	      b->state->dbl_joiner == 0x6 && !(c->state && c->state->vrr_enabled));
	bsxe_kms_vrr_result(1, &v);
	CHECK(v.twin == 0 && v.floor_hz == BSXE_KMS_VRR_FLOOR_HZ && v.on == 1 && v.modesets == modesets &&
	      v.linux_state.vmax == 1903240u * 1000 / (5280 * BSXE_KMS_VRR_FLOOR_HZ));
	bsxe_kms_set_vrr(0, 0);
	bsxe_kms_set_ext_joiner(0);
}

/* #843 VRR11: the XDR's non-joined 2560x1440@120 (its EDID's DisplayID timing) on slot 1 with the offer only (the
 * everyday boot: bigsurf-vrr=1, F2 on the panel): the twin request turns vrr_enabled on in one fastset with Linux's
 * vmax for the EDID's 47 Hz (3894 lines), the fixed mode turns it off; an Adaptive-Sync SDP sink, whose infoframe
 * change Linux's fastset compare refuses at this revision, gets the same VRR through one modeset retry. */
static const struct drm_display_mode m1440_120 = { .clock = 483290, .hdisplay = 2560, .hsync_start = 2568,
	.hsync_end = 2600, .htotal = 2640, .vdisplay = 1440, .vsync_start = 1511, .vsync_end = 1519, .vtotal = 1525,
	.flags = DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_NVSYNC };
static const struct drm_display_mode *const xdr_vrr_modes[] = { &m1080_60, &m5k_60, &m1440_120 };

static void test_vrr_xdr_twin_on_a_non_joined_mode(void)
{
	struct bsxe_kms_vrr_record v;
	struct fbside p = { 0 }, f = { 0 };
	int i1440 = -1, commits;

	setup(true, true, true);
	dbl_three_pipes();
	sink(1, true, 4, 3, xdr_vrr_modes);
	dbl.sinks[1].vrr = true;
	dbl.sinks[1].range = (struct drm_monitor_range_info){ 47, 120 };
	bsxe_kms_set_vrr(1, 0);
	bind(&p, 0, true);
	bind(&f, 1, false);
	CHECK(set_mode(&f, &m1440_120) == 0);
	struct drm_crtc *c = dbl.dev.connectors[1].state->crtc;
	CHECK(c && !c->state->vrr_enabled && snap.vrr == (BSXE_KMS_VRR_CAPABLE | 47 | (120 << 12)));
	for (uint32_t i = 0; i < snap.modeCount; i++) {
		CHECK(!(snap.modes[i].flags & BSXE_KMS_MODE_FLAG_JOINED));
		if (snap.modes[i].clockHz == (uint64_t)m1440_120.clock * 1000)
			i1440 = (int)i;
	}
	CHECK(i1440 >= 0);
	commits = dbl.commits;
	CHECK(f.ops->setMode(f.head, snap.epoch, (uint32_t)i1440 | BSXE_KMS_MODE_VRR, &f.memory, 2560 * 4) == 1);
	CHECK(dbl.commits == commits + 1 && !dbl.last_allow_modeset && c->state->vrr_enabled);
	bsxe_kms_vrr_result(1, &v);
	CHECK(v.offer == 1 && v.f2 == 0 && v.twin == 1 && v.floor_hz == 0 && v.on == 1 && v.modesets == 0 &&
	      v.linux_state.enable == 1 && v.linux_state.vmax == 3894);
	CHECK(log_has("what=kms-vrr slot=1 on=1 floor=0 enable=1"));
	CHECK(f.ops->setMode(f.head, snap.epoch, (uint32_t)i1440, &f.memory, 2560 * 4) == 1 && !c->state->vrr_enabled);
	bsxe_kms_vrr_result(1, &v);
	CHECK(v.twin == 0 && v.on == 0 && v.commits == 2);
	/* the AS SDP sink: Linux needs a modeset for the infoframe; the bridge retries once with it allowed */
	dbl.force_modeset = true;
	CHECK(f.ops->setMode(f.head, snap.epoch, (uint32_t)i1440 | BSXE_KMS_MODE_VRR, &f.memory, 2560 * 4) >= 0);
	dbl.force_modeset = false;
	bsxe_kms_vrr_result(1, &v);
	CHECK(v.on == 1 && v.twin == 1 && v.modesets == 1 && v.ret == 0 && v.linux_state.vmax == 3894 &&
	      c->state->vrr_enabled);
	/* #977, F2 naming slot 1: the XDR's 5K60 keeps the 60 Hz floor, so Linux gives it no range and VRR is not
	 * enabled; 2560x1440@120 runs at BSXE_KMS_VRR_FLOOR_HZ */
	bsxe_kms_set_vrr(1, 1u << 1);
	CHECK(set_mode(&f, &m5k_60) == 0);
	bsxe_kms_vrr_result(1, &v);
	CHECK(v.f2 == 1 && v.twin == 0 && v.floor_hz == BSXE_KMS_VRR_F2_ABOVE_HZ && v.linux_state.enable == 0 &&
	      v.linux_state.vmax == 0 && dbl.dev.connectors[1].state->crtc->state->mode.vtotal == 2962);
	CHECK(set_mode(&f, &m1440_120) == 0);
	bsxe_kms_vrr_result(1, &v);
	CHECK(v.f2 == 1 && v.twin == 0 && v.floor_hz == BSXE_KMS_VRR_FLOOR_HZ && v.linux_state.enable == 1 &&
	      v.linux_state.vmax == (uint32_t)m1440_120.clock * 1000 / ((uint32_t)m1440_120.htotal * BSXE_KMS_VRR_FLOOR_HZ));
	bsxe_kms_set_vrr(0, 0);
}

/* #967: with VRR on a frame lasts until a push or vmax, and the cursor registers latch at its start. A pointer move on
 * a still desktop is Linux's legacy cursor update, which has no commit to carry the push, so the bridge sends it: the
 * move is latched within one shortest frame (8.34 ms) instead of at the floor (the twin's 30 Hz, F2's 60 Hz). Budget
 * per move: one update_plane and one push, no commit. A flip in flight carries the push itself; VRR off sends none. */
static void vrr_clock(ktime_t to)
{
	if (to > dbl.now_ns) {
		dbl.abs_now += (uint64_t)(to - dbl.now_ns) / 2;
		dbl.now_ns = to;
	}
}
/* The next ns in order: the frame starts due, slot 0's cursor push work when its delay has passed, (#989) its fine
 * timer's call and its kept-push timer's call. Returns the frame starts; the clocks end there. */
static int vrr_run(struct drm_crtc *crtc, uint64_t ns)
{
	struct delayed_work *w = &bsxe_kms.heads[0].cursor.push;
	const ktime_t end = dbl.now_ns + (ktime_t)ns;
	int frames = 0;

	for (;;) {
		const ktime_t frame = dbl_frame_at(crtc) + 1000;
		const ktime_t work = w->pending ? w->at + (ktime_t)w->delay * 1000000 : end + 1;
		const ktime_t cursor = fine_dbl[0].pending ? fine_dbl[0].at + fine_late : end + 1;
		const ktime_t held = hold_dbl[0].pending ? hold_dbl[0].at + fine_late : end + 1;
		struct fine_dbl *t = held < cursor ? &hold_dbl[0] : &fine_dbl[0];
		const ktime_t fine = held < cursor ? held : cursor;

		if (frame > end && work > end && fine > end)
			break;
		if (fine <= work && fine < frame) {
			vrr_clock(fine);
			t->pending = false;
			t->fn(t->arg, bsxe_kms_tick(fine), bsxe_kms_tick(t->at), bsxe_kms_tick(t->at - 100000));
		} else if (work < frame) {
			vrr_clock(work);
			w->pending = false;
			w->work.func(&w->work);
		} else {
			dbl_frame(crtc);
			frames++;
		}
	}
	vrr_clock(end);
	return frames;
}

static void test_cursor_move_starts_a_vrr_frame(void)
{
	const uint64_t shortest = 2001ull * 2980 * 1000000 / 715201, longest = 8000ull * 2980 * 1000000 / 715201;
	struct BsxeKmsCursor c = { .memory = &vrr_f.memory, .size = 64, .x = 10, .y = 20, .visible = 1 };
	struct drm_crtc *a = &dbl.dev.crtcs[0];
	struct bsxe_kms_cursor_record rec;
	struct BsxeKmsFlip r;
	int pushes, updates, commits, frames = 0, late = 0;

	vrr_twin_on();
	CHECK(vrr_f.ops->cursor(vrr_f.head, &c) == 0);	/* the image: an atomic commit, whose pipe update pushes */
	CHECK(dbl_frame(a) < shortest && dbl.cursor_latched_x[0] == 10);
	c.memory = NULL;
	CHECK(dbl_frame(a) == longest - 1000);	/* a still desktop: every frame runs to vmax, 33.3 ms */

	/* 12 ms into a frame, past its flipline: the move ends the frame at once */
	vrr_run(a, 12000000);
	pushes = dbl.pushes;
	updates = dbl.cursor_updates;
	commits = dbl.commits;
	c.x = 300; c.y = 200;
	CHECK(vrr_f.ops->cursor(vrr_f.head, &c) == 0 && !a->mutex.held && !a->cursor->mutex.held);
	CHECK(dbl.cursor_updates == updates + 1 && dbl.cursor_fast == dbl.cursor_updates && dbl.pushes == pushes + 1 &&
	      dbl.commits == commits);
	CHECK(dbl_frame(a) == 0 && dbl.cursor_latched_x[0] == 300 && dbl.cursor_latched_y[0] == 200);
	/* 2 ms into the next frame: the move is latched at that frame's flipline */
	vrr_run(a, 2000000);
	c.x = 310;
	CHECK(vrr_f.ops->cursor(vrr_f.head, &c) == 0 && dbl.pushes == pushes + 2);
	CHECK(dbl_frame(a) == shortest - 2001000 && dbl.cursor_latched_x[0] == 310);

	/* one second of a sweep on a still desktop, a move every 4 ms: frames at the panel's maximum rate, and every
	 * move latched within one shortest frame of its request */
	for (int i = 0; i < 250; i++) {
		const ktime_t moved = dbl.now_ns;
		int n;

		c.x = 400 + i;
		CHECK(vrr_f.ops->cursor(vrr_f.head, &c) == 0);
		late += dbl_frame_at(a) > moved + (ktime_t)shortest;
		n = vrr_run(a, 4000000);
		late += n && dbl.cursor_latched_x[0] != c.x;
		frames += n;
	}
	CHECK(frames >= 110 && frames <= 120 && late == 0);
	CHECK(dbl.cursor_updates == updates + 252 && dbl.cursor_fast == dbl.cursor_updates && dbl.pushes == pushes + 252 &&
	      dbl.commits == commits);

	/* a flip in flight sends the push after its own plane writes: the move sends none and is latched with the flip */
	dbl_frame(a);
	r = flipreq(&vrr_f, NULL, 2880, 1920);
	pushes = dbl.pushes;
	CHECK(vrr_f.ops->flip(vrr_f.head, &r) == 0 && dbl.armed[0] && dbl.pushes == pushes + 1);
	c.x = 900;
	CHECK(vrr_f.ops->cursor(vrr_f.head, &c) == 0 && dbl.pushes == pushes + 1 && dbl.armed[0] && vrr_f.dones == 0);
	CHECK(dbl_frame(a) < shortest && dbl.cursor_latched_x[0] == 900 && vrr_f.dones == 1);
	CHECK(vrr_run(a, 3 * shortest) == 0 && dbl.pushes == pushes + 1);	/* the work finds the move latched */

	/* the fixed mode with VRR off: Linux's fast path alone */
	CHECK(vrr_f.ops->setMode(vrr_f.head, snap.epoch, 1, &vrr_f.memory, 2880 * 4) == 1 && !a->state->vrr_enabled);
	pushes = dbl.pushes;
	updates = dbl.cursor_updates;
	c.x = 950;
	CHECK(vrr_f.ops->cursor(vrr_f.head, &c) == 0 && dbl.cursor_updates == updates + 1 && dbl.pushes == pushes);
	bsxe_kms_cursor_result(0, &rec);
	CHECK(rec.vrr_pushes == 252 && rec.legacy == 254 && rec.legacy_fast == 254 && rec.failures == 0);
	CHECK(rec.vrr_owed == 1 && rec.vrr_late_pushes == 0);
}

/* #967 (run 1121i, k1121i against k1121g): a window drag. WindowServer flips every frame, and each pointer move is
 * followed by its flip 2-6 ms later; the flips that come past the frame's flipline latch at once. A push for the move
 * would end that frame at the flipline and hold such a flip for the whole next frame, so on a pipe WindowServer is
 * flipping the move sends none and the flip carries the pointer: every flip waits exactly as long as in the same drag
 * without moves. Budget per frame: one update_plane, the flip's commit and its push; the work is queued at most once
 * per move. When the flips stop, the work shows the last move two shortest frames after the last flip's latch. */
static int vrr_drag(struct drm_crtc *a, bool moves, uint64_t *waits, int n)
{
	static const uint64_t move_at[] = { 1000000, 3000000, 5000000, 6500000 };
	static const uint64_t gap[] = { 2000000, 3000000, 4000000, 5000000, 6000000 };
	struct BsxeKmsCursor c = { .size = 64, .y = 20, .visible = 1 };
	int carried = 0;

	for (int i = 0; i < n; i++) {
		struct BsxeKmsFlip r = flipreq(&vrr_f, NULL, 2880, 1920);

		vrr_run(a, move_at[i % 4]);
		c.x = 100 + i;
		if (moves)
			CHECK(vrr_f.ops->cursor(vrr_f.head, &c) == 0);
		vrr_run(a, gap[i % 5]);
		CHECK(vrr_f.ops->flip(vrr_f.head, &r) == 0);
		waits[i] = dbl_frame(a);
		carried += dbl.cursor_latched_x[0] == c.x;
	}
	return carried;
}

static void test_cursor_drag_leaves_frames_to_flips(void)
{
	enum { N = 60 };
	const uint64_t shortest = 2001ull * 2980 * 1000000 / 715201;
	struct BsxeKmsCursor c = { .memory = &vrr_f.memory, .size = 64, .x = 10, .y = 20, .visible = 1 };
	struct drm_crtc *a = &dbl.dev.crtcs[0];
	struct bsxe_kms_cursor_record rec;
	struct delayed_work *w;
	uint64_t still[N], moved[N];
	struct BsxeKmsFlip r;
	int pushes, updates, commits, queued, at_once = 0;
	ktime_t latch;

	vrr_twin_on();
	w = &bsxe_kms.heads[0].cursor.push;
	CHECK(vrr_f.ops->cursor(vrr_f.head, &c) == 0);
	dbl_frame(a);
	c.memory = NULL;
	r = flipreq(&vrr_f, NULL, 2880, 1920);
	CHECK(vrr_f.ops->flip(vrr_f.head, &r) == 0);
	dbl_frame(a);
	vrr_drag(a, false, still, N);
	for (int i = 0; i < N; i++)
		at_once += still[i] == 0;
	CHECK(at_once >= N / 4 && at_once < N);	/* the drag has flips past the flipline and flips before it */

	pushes = dbl.pushes;
	updates = dbl.cursor_updates;
	commits = dbl.commits;
	queued = w->queued;
	CHECK(vrr_drag(a, true, moved, N) == N);	/* every move is on screen with its flip */
	CHECK(memcmp(still, moved, sizeof(still)) == 0);
	CHECK(dbl.cursor_updates == updates + N && dbl.cursor_fast == dbl.cursor_updates && dbl.commits == commits + N &&
	      dbl.pushes == pushes + N && w->queued - queued <= N);
	bsxe_kms_cursor_result(0, &rec);
	CHECK(rec.vrr_owed == N && rec.vrr_pushes == 0 && rec.vrr_late_pushes == 0 && rec.legacy_fast == N);

	/* the drag ends; a move 3 ms after its last flip's latch has no flip to carry it */
	latch = dbl.frame_started[0];
	vrr_run(a, 3000000);
	pushes = dbl.pushes;
	c.x = 700;
	CHECK(vrr_f.ops->cursor(vrr_f.head, &c) == 0 && dbl.pushes == pushes && w->pending);
	CHECK(vrr_run(a, F2_FRAME_NS) == 1 && dbl.pushes == pushes + 1 && dbl.cursor_latched_x[0] == 700);
	CHECK(dbl.frame_started[0] - latch >= (ktime_t)F2_FRAME_NS &&
	      dbl.frame_started[0] - latch <= (ktime_t)(F2_FRAME_NS + 2000000));
	/* and the desktop is still again: the next move ends its frame itself */
	vrr_run(a, 5000000);
	c.x = 710;
	CHECK(vrr_f.ops->cursor(vrr_f.head, &c) == 0 && dbl.pushes == pushes + 2 && !w->pending);
	CHECK(dbl_frame_at(a) == dbl.frame_started[0] + (ktime_t)shortest);
	dbl_frame(a);
	CHECK(dbl.cursor_latched_x[0] == 710);
	bsxe_kms_cursor_result(0, &rec);
	CHECK(rec.vrr_owed == N + 1 && rec.vrr_pushes == 1 && rec.vrr_late_pushes == 1);
}

/* #967: a move written after an in-flight flip's frame start and before xe's interrupt thread sends the flip's event.
 * The flip's push is spent and its frame start did not take the move, so with no push of its own the pointer would
 * wait for vmax (the twin: 33.3 ms). The move is owed, and the work pushes once the time a flip after one skipped
 * frame can take (#977: F2's longest frame, 18.52 ms) has passed since the flip's latch. Budget: one update_plane, one push. */
static void test_cursor_move_behind_a_latched_flip(void)
{
	const uint64_t longest = 8000ull * 2980 * 1000000 / 715201;
	struct BsxeKmsCursor c = { .memory = &vrr_f.memory, .size = 64, .x = 10, .y = 20, .visible = 1 };
	struct drm_crtc *a = &dbl.dev.crtcs[0];
	struct bsxe_kms_cursor_record rec;
	struct BsxeKmsFlip r;
	ktime_t latch;
	int pushes;

	vrr_twin_on();
	CHECK(vrr_f.ops->cursor(vrr_f.head, &c) == 0);
	dbl_frame(a);
	c.memory = NULL;
	vrr_run(a, 12000000);
	r = flipreq(&vrr_f, NULL, 2880, 1920);
	CHECK(vrr_f.ops->flip(vrr_f.head, &r) == 0);
	dbl.event_held[0] = true;
	dbl_frame(a);		/* the flip's frame start */
	dbl.event_held[0] = false;
	latch = dbl.frame_started[0];
	CHECK(dbl.armed[0] && vrr_f.dones == 0);
	vrr_run(a, 200000);
	pushes = dbl.pushes;
	c.x = 500;
	CHECK(vrr_f.ops->cursor(vrr_f.head, &c) == 0 && dbl.pushes == pushes && dbl.cursor_latched_x[0] == 10);
	vrr_run(a, 100000);
	dbl_latch(a);
	CHECK(vrr_f.dones == 1 && dbl_frame_at(a) == latch + (ktime_t)longest);	/* no push is pending for the move */
	CHECK(vrr_run(a, F2_FRAME_NS + 1000000) == 1 && dbl.pushes == pushes + 1 && dbl.cursor_latched_x[0] == 500);
	CHECK(dbl.frame_started[0] - latch >= (ktime_t)F2_FRAME_NS &&
	      dbl.frame_started[0] - latch <= (ktime_t)(F2_FRAME_NS + 2000000));
	bsxe_kms_cursor_result(0, &rec);
	CHECK(rec.vrr_owed == 1 && rec.vrr_late_pushes == 1 && rec.vrr_pushes == 0);
}

/* #976, run 1121l (k1121l, fixed mode with F2): the drag's frames in which a flip armed past the flipline waited for
 * the next frame instead of latching at once. Offsets in ns from the frame start that latched the previous flip: the
 * pointer moves, the first of each inside that frame start's vblank (0.03-0.19 ms, where the flip event's timestamp is
 * still ahead of the clock), then the flip. With the moves left to the flips, each flip latches as in the same frames
 * without moves, at once, and carries the pointer. Budget per frame: the moves' update_planes, one commit, one push. */
static void test_cursor_move_in_a_flips_vblank(void)
{
	static const struct { uint64_t move[4], flip; } frames[] = {
		{ { 185000, 9300000, 9400000 }, 10320000 },
		{ { 54000, 4700000, 6600000, 10100000 }, 11990000 },
		{ { 151000, 3400000, 9200000 }, 10160000 },
		{ { 27000 }, 11410000 },
	};
	struct fbside f = { 0 };
	struct BsxeKmsCursor c = { .memory = &f.memory, .size = 64, .x = 10, .y = 20, .visible = 1 };
	struct drm_crtc *a = &dbl.dev.crtcs[0];
	struct bsxe_kms_cursor_record rec;
	struct BsxeKmsFlip r;
	int pushes, updates, commits, moves = 0;

	setup_lrr(0, true);
	dbl.lrr = true;
	bsxe_kms_set_vrr(0, 1);
	CHECK(bind(&f, 0, true) == 0 && a->state->vrr_enabled);
	dbl_vblank(a);
	CHECK(f.ops->cursor(f.head, &c) == 0);
	dbl_frame(a);
	c.memory = NULL;
	CHECK(dbl_frame(a) == F2_FRAME_NS - 1000 && a->vbl_time > dbl.now_ns);	/* the stamp is the vblank's end */
	for (int with = 0; with < 2; with++) {
		r = flipreq(&f, NULL, 2880, 1920);
		CHECK(f.ops->flip(f.head, &r) == 0);
		dbl_frame(a);
		pushes = dbl.pushes;
		updates = dbl.cursor_updates;
		commits = dbl.commits;
		for (unsigned i = 0; i < ARRAY_SIZE(frames); i++) {
			const ktime_t start = dbl.frame_started[0];

			for (int m = 0; with && m < 4 && frames[i].move[m]; m++) {
				vrr_run(a, (uint64_t)(start + (ktime_t)frames[i].move[m] - dbl.now_ns));
				c.x = 100 + 10 * (int)i + m;
				CHECK(f.ops->cursor(f.head, &c) == 0);
				moves++;
			}
			CHECK(vrr_run(a, (uint64_t)(start + (ktime_t)frames[i].flip - dbl.now_ns)) == 0);	/* no frame start yet */
			r = flipreq(&f, NULL, 2880, 1920);
			CHECK(f.ops->flip(f.head, &r) == 0);
			CHECK(dbl_frame(a) == 0 && dbl.cursor_latched_x[0] == c.x);	/* past the flipline: at once */
		}
		CHECK(dbl.commits == commits + 4 && dbl.pushes == pushes + 4 && dbl.cursor_updates == updates + (with ? 11 : 0));
	}
	bsxe_kms_cursor_result(0, &rec);
	CHECK(moves == 11 && rec.vrr_owed == 11 && rec.vrr_pushes == 0 && rec.vrr_late_pushes == 0);
}

/* #977, run 1121l (k1121l, the fixed 120 Hz mode with F2), drag 1: the 75 flips that each waited 6.5-8.3 ms for their
 * latch, and the 159 pointer moves among them. Times in us from the completion tick of the flip before the run; by the
 * recorded cut that tick comes 0.17 ms after its flip's frame start (flips armed up to 16.50 ms after a tick latched
 * in the 16.67 ms frame of a 60 Hz floor, later ones did not). The first flip, WindowServer's after one skipped frame,
 * was armed 16.98 ms after the tick: the frame had ended at that vmax, so the flip waited for the next frame's
 * flipline (25.0 ms) and each later flip was armed just behind its predecessor's latch. */
static const uint32_t k1121l_drag1_flip_us[] = {
	16978, 25055, 33781, 41722, 50063, 58385, 66925, 75053, 83869, 91717, 100345, 108846,
	116720, 125042, 133456, 141772, 150082, 158433, 166786, 175096, 185194, 191764, 200097, 208415,
	216764, 225087, 233429, 241763, 250102, 258443, 266753, 275606, 283443, 291728, 301706, 308371,
	316766, 325050, 333378, 341707, 350074, 358379, 366717, 375073, 383416, 391702, 400047, 408437,
	416763, 425182, 433455, 441766, 450074, 458412, 466736, 475098, 483419, 491771, 500089, 508444,
	516751, 525099, 533436, 541780, 550091, 558419, 566770, 575080, 583433, 591738, 600141, 608427,
	617999, 625068, 633444,
};
static const uint32_t k1121l_drag1_move_us[] = {
	5477, 5609, 5714, 11952, 12025, 15671, 18918, 23456, 27053, 32256, 40153, 40265,
	43006, 50034, 51054, 56521, 58933, 68793, 68874, 73358, 83526, 83778, 83932, 87538,
	100587, 100698, 100771, 107370, 108513, 115899, 115994, 123258, 126855, 126923, 132755, 134773,
	139900, 148342, 148466, 160078, 160145, 160236, 164938, 166851, 175178, 175238, 181997, 183463,
	189863, 191699, 198166, 199698, 206661, 214925, 215053, 216717, 219388, 224701, 231480, 231608,
	234858, 241843, 243414, 248234, 259852, 259963, 260092, 264948, 274132, 274265, 275669, 289736,
	289857, 289997, 291042, 295066, 299301, 303186, 316891, 317066, 317189, 319211, 323121, 332918,
	333052, 340255, 340366, 344406, 350038, 350566, 356271, 368512, 368634, 368749, 371404, 381991,
	382132, 389638, 389763, 391220, 396399, 398709, 403660, 414844, 414998, 416837, 419343, 425134,
	426724, 439734, 439921, 440040, 443390, 448023, 456933, 457067, 466304, 466398, 467387, 472928,
	475449, 482128, 483377, 486999, 499532, 499645, 499747, 508546, 508641, 510673, 515918, 518687,
	526621, 526717, 531506, 535404, 544696, 544793, 548080, 557070, 557202, 558524, 562751, 566852,
	573726, 577761, 581355, 590199, 590334, 590602, 597927, 600201, 608498, 608611, 616840, 617016,
	623815, 623924, 629243,
};

/* With vmax at BSXE_KMS_VRR_FLOOR_HZ the first flip latches at once, and the later flips, replayed at their recorded
 * times, find their frame past its flipline or within the spread of those times (2.1 ms) of it: none waits a frame.
 * The moves are left to the flips. Budget: 75 commits, 75 pushes, 159 update_planes. */
static void test_f2_flip_after_a_skipped_frame_latches_at_once(void)
{
	const uint64_t shortest = 2001ull * 2980 * 1000000 / 715201, lead = 170;
	struct fbside f = { 0 };
	struct BsxeKmsCursor c = { .memory = &f.memory, .size = 64, .x = 10, .y = 20, .visible = 1 };
	struct drm_crtc *a = &dbl.dev.crtcs[0];
	struct bsxe_kms_cursor_record rec;
	struct BsxeKmsFlip r;
	uint64_t wait, longest = 0, first = ~0ull;
	int pushes, updates, commits;
	unsigned m = 0;
	ktime_t t0;

	setup_lrr(0, true);
	dbl.lrr = true;
	bsxe_kms_set_vrr(0, 1);
	CHECK(bind(&f, 0, true) == 0 && a->state->vrr_enabled);
	dbl_vblank(a);
	CHECK(f.ops->cursor(f.head, &c) == 0);
	dbl_frame(a);
	c.memory = NULL;
	r = flipreq(&f, NULL, 2880, 1920);
	CHECK(f.ops->flip(f.head, &r) == 0);
	dbl_frame(a);
	t0 = dbl.frame_started[0];
	pushes = dbl.pushes;
	updates = dbl.cursor_updates;
	commits = dbl.commits;
	for (unsigned i = 0; i < ARRAY_SIZE(k1121l_drag1_flip_us); i++) {
		for (; m < ARRAY_SIZE(k1121l_drag1_move_us) && k1121l_drag1_move_us[m] < k1121l_drag1_flip_us[i]; m++) {
			vrr_run(a, (uint64_t)(t0 + (ktime_t)(lead + k1121l_drag1_move_us[m]) * 1000 - dbl.now_ns));
			c.x = 100 + (int)m;
			CHECK(f.ops->cursor(f.head, &c) == 0);
		}
		vrr_run(a, (uint64_t)(t0 + (ktime_t)(lead + k1121l_drag1_flip_us[i]) * 1000 - dbl.now_ns));
		r = flipreq(&f, NULL, 2880, 1920);
		CHECK(f.ops->flip(f.head, &r) == 0);
		wait = (uint64_t)(dbl_frame_at(a) - dbl.now_ns);
		if (!i)
			first = wait;
		longest = wait > longest ? wait : longest;
	}
	CHECK(first == 0);			/* recorded: 8.02 ms */
	CHECK(longest < shortest / 2);		/* recorded: 6.48-8.32 ms each */
	vrr_run(a, shortest);
	CHECK(m == ARRAY_SIZE(k1121l_drag1_move_us) && dbl.cursor_latched_x[0] == 100 + (int)m - 1 && f.dones == 76);
	CHECK(dbl.commits == commits + 75 && dbl.pushes == pushes + 75 && dbl.cursor_updates == updates + 159);
	bsxe_kms_cursor_result(0, &rec);
	CHECK(rec.vrr_owed == 159 && rec.vrr_pushes == 0 && rec.vrr_late_pushes == 0);
}

/* #977: on F2 the wait for a flip ends where the frame ends by itself (vmax), and that frame start takes an owed move:
 * the work sends no push, so the frame after it is not cut at its flipline under a flip that arrives later. A move
 * stamped within a guardband of that frame end keeps its push: its write may have fallen on either side.
 * Budget: one update_plane a move, no push for the first, one for the second. */
static void test_cursor_move_owed_to_f2s_vmax(void)
{
	const uint64_t shortest = 2001ull * 2980 * 1000000 / 715201;
	struct fbside f = { 0 };
	struct BsxeKmsCursor c = { .memory = &f.memory, .size = 64, .x = 10, .y = 20, .visible = 1 };
	struct drm_crtc *a = &dbl.dev.crtcs[0];
	struct delayed_work *w = &bsxe_kms.heads[0].cursor.push;
	struct bsxe_kms_cursor_record rec;
	struct BsxeKmsFlip r;
	ktime_t latch;
	int pushes;

	setup_lrr(0, true);
	dbl.lrr = true;
	bsxe_kms_set_vrr(0, 1);
	CHECK(bind(&f, 0, true) == 0 && a->state->vrr_enabled);
	dbl_vblank(a);
	CHECK(f.ops->cursor(f.head, &c) == 0);
	dbl_frame(a);
	c.memory = NULL;
	for (int late = 0; late < 2; late++) {
		r = flipreq(&f, NULL, 2880, 1920);
		CHECK(f.ops->flip(f.head, &r) == 0);
		dbl_frame(a);
		latch = dbl.frame_started[0];
		vrr_run(a, late ? F2_FRAME_NS - 100000 : 3000000);
		pushes = dbl.pushes;
		c.x = 400 + late;
		CHECK(f.ops->cursor(f.head, &c) == 0 && dbl.pushes == pushes && w->pending);
		CHECK(dbl_frame_at(a) == latch + (ktime_t)F2_FRAME_NS);
		CHECK(vrr_run(a, late ? 2000000 : F2_FRAME_NS) == 1 && !w->pending && dbl.cursor_latched_x[0] == c.x);
		CHECK(dbl.frame_started[0] - latch >= (ktime_t)F2_FRAME_NS - 1000 &&
		      dbl.frame_started[0] - latch <= (ktime_t)F2_FRAME_NS + 1000 && dbl.pushes == pushes + late);
		CHECK(dbl_frame_at(a) == dbl.frame_started[0] + (ktime_t)(late ? shortest : F2_FRAME_NS));
		vrr_run(a, 2 * F2_FRAME_NS);
	}
	bsxe_kms_cursor_result(0, &rec);
	CHECK(rec.vrr_owed == 2 && rec.vrr_pushes == 0 && rec.vrr_late_pushes == 1);
}

/* #967, F2 (VRR on under macOS's fixed 120 Hz mode, vmax at the floor): the same push, so a move is not held to vmax. */
static void test_cursor_move_starts_an_f2_frame(void)
{
	const uint64_t shortest = 2001ull * 2980 * 1000000 / 715201;
	struct fbside f = { 0 };
	struct BsxeKmsCursor c = { .memory = &f.memory, .size = 64, .x = 10, .y = 20, .visible = 1 };
	struct drm_crtc *a = &dbl.dev.crtcs[0];
	struct bsxe_kms_cursor_record rec;
	int pushes;

	setup_lrr(0, true);
	dbl.lrr = true;
	bsxe_kms_set_vrr(0, 1);
	CHECK(bind(&f, 0, true) == 0 && a->state->vrr_enabled);
	dbl_vblank(a);
	CHECK(f.ops->cursor(f.head, &c) == 0 && dbl_frame(a) < shortest);
	c.memory = NULL;
	CHECK(dbl_frame(a) == F2_FRAME_NS - 1000);
	vrr_run(a, 10000000);
	pushes = dbl.pushes;
	c.x = 300;
	CHECK(f.ops->cursor(f.head, &c) == 0 && dbl.pushes == pushes + 1);
	CHECK(dbl_frame(a) == 0 && dbl.cursor_latched_x[0] == 300);
	bsxe_kms_cursor_result(0, &rec);
	CHECK(rec.vrr_pushes == 1 && rec.legacy_fast == 1);
}

/* ---- #989: BigSurfAccel announces a transaction; the pointer's push is left to it ---- */

/* The panel in the fixed 120 Hz mode with F2, an image on the cursor plane and one flip behind it, then at rest: no
 * flip for longer than F2's longest frame. announce: that flip's transaction was announced, so the head decides by
 * #989. DRM stamps frame starts only while a vblank reference is held. Ends at a frame start that came at vmax. */
static ktime_t f2_at_rest(struct fbside *f, struct BsxeKmsCursor *c, bool announce)
{
	struct drm_crtc *a = &dbl.dev.crtcs[0];
	struct BsxeKmsFlip r;

	fine_late = 0;
	setup_lrr(0, true);
	dbl.lrr = true;
	dbl.stamp_needs_ref = true;
	bsxe_kms_set_vrr(0, 1);
	CHECK(bind(f, 0, true) == 0 && a->state->vrr_enabled);
	dbl_vblank(a);
	*c = (struct BsxeKmsCursor){ .memory = &f->memory, .size = 64, .x = 10, .y = 20, .visible = 1 };
	CHECK(f->ops->cursor(f->head, c) == 0);
	dbl_frame(a);
	c->memory = NULL;
	if (announce)
		CHECK(bsxe_kms_transaction(0) == 0);
	r = flipreq(f, NULL, 2880, 1920);
	CHECK(f->ops->flip(f->head, &r) == 0);
	dbl_frame(a);
	vrr_run(a, 4 * F2_FRAME_NS);
	CHECK(dbl_frame(a) > 0 && !bsxe_kms.heads[0].cursor.owed);
	return dbl.frame_started[0];
}
static void f2_to(struct drm_crtc *a, ktime_t at) { vrr_run(a, (uint64_t)(at - dbl.now_ns)); }

/* Corrected sweep, sequence 12226: a desktop primary after a long idle, then a move 1.99 ms after its latch.
 * The completed isolated flip must not leave the cursor waiting for the entire 54 Hz frame. */
static void f2_cursor_after_an_isolated_announced_flip(bool next_transaction)
{
	const ktime_t shortest = 2001ull * 2980 * 1000000 / 715201;
	struct drm_crtc *a = &dbl.dev.crtcs[0];
	struct fbside f = { 0 };
	struct BsxeKmsCursor c;
	const ktime_t t0 = f2_at_rest(&f, &c, true);
	struct BsxeKmsFlip r = flipreq(&f, NULL, 2880, 1920);
	struct bsxe_kms_cursor_record rec;
	ktime_t latch;
	int pushes;

	f2_to(a, t0 + 300000000);
	CHECK(bsxe_kms_transaction(0) == 0 && f.ops->flip(f.head, &r) == 0);
	dbl_frame(a);
	latch = dbl.frame_started[0];
	f2_to(a, latch + 1987000);
	c.x = 202;
	pushes = dbl.pushes;
	CHECK(f.ops->cursor(f.head, &c) == 0 && dbl.pushes == pushes);
	if (next_transaction) {
		f2_to(a, latch + 4000000);
		CHECK(bsxe_kms_transaction(0) == 0);
		f2_to(a, latch + 8100000);
		CHECK(dbl.pushes == pushes && f.ops->flip(f.head, &r) == 0);
		c.x++;
		CHECK(f.ops->cursor(f.head, &c) == 0 && dbl.pushes == pushes + 1);
	}
	f2_to(a, latch + shortest + 1000);
	CHECK(dbl.cursor_latched_x[0] == c.x && dbl.pushes == pushes + 1);
	bsxe_kms_cursor_result(0, &rec);
	CHECK(rec.tx_late == 0);
	if (next_transaction)
		CHECK(rec.tx_hints == 3 && rec.tx_flipline == 0 && rec.tx_deferred == 1 && rec.tx_expired == 0);
	else
		CHECK(rec.tx_hints == 2 && rec.tx_flipline == 1);
}

static void test_f2_cursor_after_an_isolated_announced_flip(void)
{
	f2_cursor_after_an_isolated_announced_flip(false);
	f2_cursor_after_an_isolated_announced_flip(true);
}

/* Run 1121n (k1121n), the second drag, in us from the frame start at vmax that preceded it (18630 before the first
 * flip's arm): the pointer's moves, the transaction's entry into BigSurfPipe (trace event 1) and the flip's arm
 * (event 8). Recorded: the move at 9260 was pushed and ended the frame at its flipline, 16660; the flip, armed 1970
 * later, waited 6360 for the next frame start, and the 91 flips after it each waited a whole frame.
 * With the transactions announced the moves from 9260 on send no push: the two before the announcement wait for the
 * look before the flipline, which finds the transaction open, and the two after it are left to it. The flip arrives
 * 10.3 ms into the frame, latches at once and takes the pointer; the flips that follow one frame apart are not held.
 * Without announcements every decision is #967's and the flip waits for the flipline, as recorded.
 * Budget: one update_plane per move, one commit and one push per flip, and one push for the drag's first move. */
static const uint32_t k1121n_drag2_move_us[] = { 1740, 9260, 9390, 15210, 16910 };
#define K1121N_DRAG2_ENTER_US 14810
#define K1121N_DRAG2_ARM_US 18630
static void k1121n_drag2(bool announce, uint64_t *first, uint64_t *longest, struct bsxe_kms_cursor_record *rec)
{
	const uint64_t shortest = 2001ull * 2980 * 1000000 / 715201;
	struct fbside f = { 0 };
	struct BsxeKmsCursor c;
	struct drm_crtc *a = &dbl.dev.crtcs[0];
	const ktime_t t0 = f2_at_rest(&f, &c, announce);
	const int pushes = dbl.pushes, updates = dbl.cursor_updates, commits = dbl.commits, dones = f.dones;
	struct BsxeKmsFlip r;
	ktime_t arm = t0 + K1121N_DRAG2_ARM_US * 1000ll;
	int moves = 0;

	for (unsigned m = 0; m < ARRAY_SIZE(k1121n_drag2_move_us); m++) {
		if (announce && k1121n_drag2_move_us[m] > K1121N_DRAG2_ENTER_US && (!m || k1121n_drag2_move_us[m - 1] < K1121N_DRAG2_ENTER_US)) {
			f2_to(a, t0 + K1121N_DRAG2_ENTER_US * 1000ll);
			CHECK(bsxe_kms_transaction(0) == 0);
		}
		f2_to(a, t0 + k1121n_drag2_move_us[m] * 1000ll);
		c.x = 100 + moves++;
		CHECK(f.ops->cursor(f.head, &c) == 0);
	}
	*longest = 0;
	for (int i = 0; i < 21; i++, arm += (ktime_t)shortest + 60000) {
		uint64_t wait;

		if (i) {	/* a frame of the drag: a move, the transaction 2 ms before its flip, a move inside it */
			f2_to(a, arm - 4000000);
			c.x = 100 + moves++;
			CHECK(f.ops->cursor(f.head, &c) == 0);
			f2_to(a, arm - 2000000);
			if (announce)
				CHECK(bsxe_kms_transaction(0) == 0);
			f2_to(a, arm - 1000000);
			c.x = 100 + moves++;
			CHECK(f.ops->cursor(f.head, &c) == 0);
		}
		f2_to(a, arm);
		r = flipreq(&f, NULL, 2880, 1920);
		CHECK(f.ops->flip(f.head, &r) == 0);
		wait = (uint64_t)(dbl_frame_at(a) - dbl.now_ns);
		if (!i)
			*first = wait;
		else
			*longest = wait > *longest ? wait : *longest;
		if (announce) {		/* the flip's own frame start shows the newest move */
			f2_to(a, dbl_frame_at(a) + 1000);
			CHECK(dbl.cursor_latched_x[0] == c.x && f.dones == dones + i + 1);
		}
	}
	vrr_run(a, shortest);
	CHECK(f.dones == dones + 21 && dbl.cursor_latched_x[0] == c.x);
	CHECK(dbl.cursor_updates == updates + moves && dbl.cursor_fast == dbl.cursor_updates && dbl.commits == commits + 21);
	CHECK(dbl.pushes == pushes + 21 + (announce ? 1 : 5));
	bsxe_kms_cursor_result(0, rec);
	CHECK(rec->failures == 0);
}
static void test_f2_drag_start_left_to_the_announced_transaction(void)
{
	const uint64_t shortest = 2001ull * 2980 * 1000000 / 715201;
	struct bsxe_kms_cursor_record rec;
	uint64_t first, longest;

	k1121n_drag2(true, &first, &longest, &rec);
	CHECK(first == 0 && longest < 100000);		/* recorded: 6.36 ms, then 8.24 ms each */
	/* the drag's first move is pushed at the look before its flipline; 15210 and 16910 are left to the transaction */
	CHECK(rec.tx_hints == 22 && rec.tx_flipline == 1 && rec.tx_deferred == 2 && rec.tx_expired == 0 && rec.tx_late == 0);
	CHECK(rec.vrr_pushes == 0 && rec.vrr_late_pushes == 0);

	k1121n_drag2(false, &first, &longest, &rec);
	CHECK(first > 6300000 && first < 6400000);	/* recorded: 6.36 ms */
	CHECK(longest > shortest * 3 / 4);		/* and every flip after it behind a frame start */
	CHECK(rec.tx_hints == 0 && rec.tx_flipline == 0 && rec.tx_deferred == 0 && rec.tx_expired == 0);
	CHECK(rec.vrr_pushes == 5);			/* every move before the first flip, at once */
}

/* An announced transaction that arms no flip (its fence is late, it was copied or abandoned): the moves left to it are
 * pushed when it is BSXE_KMS_TX_DEADLINE_NS old, so no move waits longer than that for its push, and the frame ends
 * at its flipline. Announcements that follow without a flip do not move that time. Budget: one push. */
static void test_f2_announced_transaction_without_a_flip_expires(void)
{
	const uint64_t shortest = 2001ull * 2980 * 1000000 / 715201;
	struct fbside f = { 0 };
	struct BsxeKmsCursor c;
	struct drm_crtc *a = &dbl.dev.crtcs[0];
	const ktime_t t0 = f2_at_rest(&f, &c, true);
	const int pushes = dbl.pushes, commits = dbl.commits;
	struct bsxe_kms_cursor_record rec;
	struct BsxeKmsFlip r;
	ktime_t t1;
	int updates;

	f2_to(a, t0 + 1000000);
	CHECK(bsxe_kms_transaction(0) == 0);
	for (int i = 0; i < 5; i++) {		/* 1.2 ... 5.2 ms: moves, and an abandoned transaction after each */
		f2_to(a, t0 + 1200000 + i * 1000000ll);
		c.x = 200 + i;
		CHECK(f.ops->cursor(f.head, &c) == 0 && bsxe_kms.heads[0].cursor.owed);
		f2_to(a, t0 + 1700000 + i * 1000000ll);
		CHECK(bsxe_kms_transaction(0) == 0);
	}
	f2_to(a, t0 + 1000000 + (ktime_t)BSXE_KMS_TX_DEADLINE_NS - 1000);
	CHECK(dbl.pushes == pushes && bsxe_kms.heads[0].cursor.owed);
	f2_to(a, t0 + 1000000 + (ktime_t)BSXE_KMS_TX_DEADLINE_NS);
	CHECK(dbl.pushes == pushes + 1 && !bsxe_kms.heads[0].cursor.owed);	/* 5.8 ms after the first move */
	CHECK(dbl_frame_at(a) == t0 + (ktime_t)shortest);
	f2_to(a, t0 + (ktime_t)shortest + 1000);
	CHECK(dbl.cursor_latched_x[0] == 204 && dbl.commits == commits);
	bsxe_kms_cursor_result(0, &rec);
	CHECK(rec.tx_deferred == 5 && rec.tx_expired == 1 && rec.tx_flipline == 0 && rec.vrr_pushes == 0);

	/* the next move finds no transaction: the announcements above ended with the expiry or are older than it */
	f2_to(a, t0 + (ktime_t)shortest + 9000000);
	c.x = 300;
	CHECK(f.ops->cursor(f.head, &c) == 0 && dbl.pushes == pushes + 2 && dbl_frame_at(a) == dbl.now_ns);
	bsxe_kms_cursor_result(0, &rec);
	CHECK(rec.tx_deferred == 5 && rec.tx_expired == 1 && rec.vrr_pushes == 1);

	/* a move left to a transaction in a frame that ends at vmax first: that frame start shows it, nothing is pushed */
	vrr_run(a, 4 * F2_FRAME_NS);
	dbl_frame(a);
	t1 = dbl.frame_started[0];
	f2_to(a, t1 + (ktime_t)F2_FRAME_NS - 3000000);
	CHECK(bsxe_kms_transaction(0) == 0);
	f2_to(a, t1 + (ktime_t)F2_FRAME_NS - 2500000);
	c.x = 301;
	CHECK(f.ops->cursor(f.head, &c) == 0 && bsxe_kms.heads[0].cursor.owed && dbl.pushes == pushes + 2);
	CHECK(vrr_run(a, 3000000) == 1 && dbl.cursor_latched_x[0] == 301);
	vrr_run(a, BSXE_KMS_TX_DEADLINE_NS);
	bsxe_kms_cursor_result(0, &rec);
	CHECK(dbl.pushes == pushes + 2 && !bsxe_kms.heads[0].cursor.owed && rec.tx_deferred == 6 && rec.tx_expired == 1);

	/* a transaction whose flip is refused has ended: the move after it sends its push */
	vrr_run(a, 4 * F2_FRAME_NS);
	dbl_frame(a);
	t1 = dbl.frame_started[0];
	f2_to(a, t1 + 9000000);
	CHECK(bsxe_kms_transaction(0) == 0);
	dbl.commit_error = -EINVAL;
	r = flipreq(&f, NULL, 2880, 1920);
	CHECK(f.ops->flip(f.head, &r) != 0 && !bsxe_kms.heads[0].armed);
	f2_to(a, t1 + 10000000);
	updates = dbl.pushes;
	c.x = 302;
	CHECK(f.ops->cursor(f.head, &c) == 0 && dbl.pushes == updates + 1 && !bsxe_kms.heads[0].cursor.owed);
}

/* One second of a pointer sweep on a still desktop, a move every 4 ms, on a head whose transactions were announced
 * before: no transaction is open, so each frame's push goes out at the look before its flipline and the frames start
 * exactly where #967's pushes started them. Returns the frame starts; *sum: their times, added. */
static int f2_sweep(bool announce, ktime_t late, uint64_t *sum, int *unshown, struct bsxe_kms_cursor_record *rec)
{
	const uint64_t shortest = 2001ull * 2980 * 1000000 / 715201;
	struct fbside f = { 0 };
	struct BsxeKmsCursor c;
	struct drm_crtc *a = &dbl.dev.crtcs[0];
	const ktime_t t0 = f2_at_rest(&f, &c, announce);
	const int pushes = dbl.pushes, updates = dbl.cursor_updates, commits = dbl.commits;
	const ktime_t most = (ktime_t)shortest + (late > (ktime_t)BSXE_KMS_TX_GUARD_NS ? late - (ktime_t)BSXE_KMS_TX_GUARD_NS : 0) + 2000;
	ktime_t oldest = 0;	/* the oldest move no frame start has shown yet */
	int frames = 0;

	*sum = 0;
	*unshown = 0;
	fine_late = late;
	f2_to(a, t0 + 1000000);
	for (int i = 0; i < 250; i++) {
		if (!oldest)
			oldest = dbl.now_ns;
		c.x = 400 + i;
		CHECK(f.ops->cursor(f.head, &c) == 0);
		for (int ms = 0; ms < 4; ms++) {
			const int n = vrr_run(a, 1000000);

			CHECK(n <= 1);
			if (!n)
				continue;
			frames++;
			*sum += (uint64_t)(dbl.frame_started[0] - t0);
			/* every move is shown within one shortest frame (and what the look came late) */
			*unshown += dbl.cursor_latched_x[0] != c.x || dbl.frame_started[0] - oldest > most;
			oldest = 0;
		}
	}
	fine_late = 0;
	CHECK(dbl.cursor_updates == updates + 250 && dbl.cursor_fast == dbl.cursor_updates && dbl.commits == commits);
	bsxe_kms_cursor_result(0, rec);
	/* a push per move at most: the move's own (inside the guard before a flipline, or past it) or its frame's look */
	CHECK(dbl.pushes - pushes == (int)(rec->vrr_pushes + rec->tx_flipline) && rec->tx_flipline <= (uint32_t)frames + 1);
	CHECK(rec->vrr_pushes + rec->vrr_owed == 250 && rec->vrr_late_pushes == 0);
	return frames;
}
static void test_f2_lone_pointer_keeps_its_frames_with_announcements(void)
{
	struct bsxe_kms_cursor_record rec;
	uint64_t before, with, slow;
	int unshown, frames;

	frames = f2_sweep(false, 0, &before, &unshown, &rec);
	CHECK(frames >= 110 && frames <= 120 && unshown == 0 && rec.vrr_pushes == 250 && rec.tx_flipline == 0 && rec.tx_hints == 0);
	CHECK(f2_sweep(true, 0, &with, &unshown, &rec) == frames && with == before && unshown == 0);
	CHECK(rec.tx_flipline == (uint32_t)frames && rec.tx_late == 0 && rec.tx_deferred == 0 && rec.tx_expired == 0);
	CHECK(rec.tx_late_events[0].looked == 0);
	CHECK(rec.vrr_pushes < 20);		/* the moves inside the guard, at once */
	/* the look's thread dispatched 0.1 ms late still sends the push before the flipline */
	CHECK(f2_sweep(true, 100000, &slow, &unshown, &rec) == frames && slow == before && unshown == 0 && rec.tx_late == 0);
	/* 0.5 ms late it is past the flipline: the push ends the frame at once, 0.2 ms late, and is counted */
	frames = f2_sweep(true, 500000, &slow, &unshown, &rec);
	CHECK(frames >= 110 && unshown == 0 && slow != before && rec.tx_late > 0 && rec.tx_late == rec.tx_flipline);
	CHECK(rec.tx_late_max_us >= 199 && rec.tx_late_max_us <= 201);
	const struct bsxe_kms_cursor_late_event *latest =
		&rec.tx_late_events[(rec.tx_late - 1) % BSXE_KMS_CURSOR_LATE_EVENTS];
	const struct bsxe_kms_cursor_late_event *oldest =
		&rec.tx_late_events[rec.tx_late % BSXE_KMS_CURSOR_LATE_EVENTS];
	CHECK(rec.tx_late > BSXE_KMS_CURSOR_LATE_EVENTS && oldest->looked < latest->looked);
	CHECK(latest->moved > 0 && latest->moved <= latest->looked && latest->flipline <= latest->looked &&
	      latest->looked <= latest->pushed);
	/* The DRM double's Mach timebase is 2 ns per tick. */
	CHECK(latest->armed_due + BSXE_KMS_TX_GUARD_NS / 2 == latest->flipline &&
	      latest->entered == latest->armed_due + 250000 && latest->looked == latest->entered &&
	      latest->soft_deadline == latest->armed_due - 50000);
}

/* The look needs each frame start's stamp, so the first move takes a vblank reference: one, kept while the pointer
 * moves, returned BSXE_KMS_CURSOR_IDLE_MS after it rested and at the unbind. Taken inside a vblank it comes with a
 * stamp ahead of the clock, and without it there is no stamp: those moves send their push at once, as before. */
static void test_f2_pointer_holds_the_vblank_stamp(void)
{
	struct fbside f = { 0 };
	struct BsxeKmsCursor c;
	struct drm_crtc *a = &dbl.dev.crtcs[0];
	ktime_t t0 = f2_at_rest(&f, &c, true);
	struct delayed_work *idle = &bsxe_kms.heads[0].cursor.idle;
	const int refs = a->vbl_refs;
	int pushes = dbl.pushes;

	/* 12 ms into a frame that waits for a push: the stamp made with the reference is the vblank's end at vmax */
	f2_to(a, t0 + 12000000);
	c.x = 500;
	CHECK(f.ops->cursor(f.head, &c) == 0 && a->vbl_refs == refs + 1 && a->vbl_time > dbl.now_ns);
	CHECK(dbl.pushes == pushes + 1 && dbl_frame_at(a) == dbl.now_ns && idle->pending);
	f2_to(a, dbl.now_ns + 3000000);		/* the next frame is stamped: the move waits for the look */
	c.x = 501;
	CHECK(f.ops->cursor(f.head, &c) == 0 && a->vbl_refs == refs + 1 && dbl.pushes == pushes + 1);
	CHECK(vrr_run(a, 6000000) == 1 && dbl.pushes == pushes + 2 && dbl.cursor_latched_x[0] == 501);
	vrr_clock(dbl.now_ns + 500000000);	/* a rest of 0.5 s: the work looks again later */
	idle->pending = false;
	idle->work.func(&idle->work);
	CHECK(a->vbl_refs == refs + 1 && idle->pending);
	vrr_clock(dbl.now_ns + 600000000);
	idle->pending = false;
	idle->work.func(&idle->work);
	CHECK(a->vbl_refs == refs && !idle->pending);

	/* no reference to be had: #967's push at once, in a frame younger than vmin too */
	dbl_frame(a);
	vrr_run(a, 2000000);
	dbl.vblank_get_error = -EINVAL;
	pushes = dbl.pushes;
	c.x = 502;
	CHECK(f.ops->cursor(f.head, &c) == 0 && dbl.pushes == pushes + 1 && a->vbl_refs == refs);
	dbl.vblank_get_error = 0;
	c.x = 503;
	CHECK(f.ops->cursor(f.head, &c) == 0 && a->vbl_refs == refs + 1);
	CHECK(bsxe_kms.heads[0].cursor.owed && fine_dbl[0].pending);
	bsxe_kms_unbind(f.head);
	CHECK(a->vbl_refs <= refs && !bsxe_kms.heads[0].cursor.vbl && !fine_dbl[0].pending);
}

/* The announcement names a bound head; a head decides by it only after one since its bind. */
static void test_transaction_announcement_needs_a_bound_head(void)
{
	struct fbside f = { 0 };
	struct BsxeKmsCursor c;
	struct drm_crtc *a = &dbl.dev.crtcs[0];
	struct bsxe_kms_cursor_record rec;
	ktime_t t0;
	int pushes;

	setup_lrr(0, true);
	CHECK(bsxe_kms_transaction(BSXE_KMS_SLOTS) == -EINVAL && bsxe_kms_transaction(0) == -ENODEV);
	t0 = f2_at_rest(&f, &c, true);
	CHECK(bsxe_kms_transaction(1) == -ENODEV);
	bsxe_kms_unbind(f.head);
	CHECK(bsxe_kms_transaction(0) == -ENODEV);
	(void)t0;

	/* bound again by a framebuffer whose BigSurfAccel announces nothing: #967's push at once */
	CHECK(bind(&f, 0, true) == 0);
	c = (struct BsxeKmsCursor){ .memory = &f.memory, .size = 64, .x = 10, .y = 20, .visible = 1 };
	CHECK(f.ops->cursor(f.head, &c) == 0);
	c.memory = NULL;
	vrr_run(a, 4 * F2_FRAME_NS);
	dbl_frame(a);
	vrr_run(a, 2000000);
	pushes = dbl.pushes;
	c.x = 600;
	CHECK(f.ops->cursor(f.head, &c) == 0 && dbl.pushes == pushes + 1 && !bsxe_kms.heads[0].cursor.owed);
	bsxe_kms_cursor_result(0, &rec);
	CHECK(rec.tx_hints == 1 && rec.tx_flipline == 0);
}

/* bsxe_kms_fine_wake against XNU's rule for a kernel thread's timer: it fires between the time asked for and that
 * time plus 1/8 of the wait, at most 1 ms later (timer_call_slop, i386_timer.c). Wherever in that range each wake
 * falls, the call runs inside its window, after at most two wakes for a time within 12 ms. */
static void test_fine_timer_wakes_inside_its_window(void)
{
	const uint64_t slack = BSXE_KMS_FINE_SLACK_NS;
	int outside = 0, many = 0;

	for (uint64_t ns = 0; ns <= 18600000; ns += 37000) {
		for (unsigned pattern = 0; pattern < 5; pattern++) {
			uint64_t now = 1000000, due = now + ns, wake;
			int wakes = 0;

			while ((wake = bsxe_kms_fine_wake(now, due, slack)) != 0) {
				const uint64_t slop = (wake - now) / 8 < 1000000 ? (wake - now) / 8 : 1000000;
				const unsigned part = pattern < 3 ? pattern : (pattern + wakes) & 1 ? 2 : 0;	/* 0 none, 1 half, 2 all */

				CHECK(wake > now);
				now = wake + slop * part / 2;
				wakes++;
			}
			outside += now < due || now > due + slack;
			many += wakes > (ns <= 12000000 ? 2 : 3);
		}
	}
	CHECK(outside == 0 && many == 0);
}


int main(void)
{
	test_same_edid_reprobe_keeps_epoch();
	test_start_adopts_without_commit();
	test_bind_results();
	test_flip_completes_once();
	test_second_flip_waits_for_latch();
	test_second_flip_refused_then_disable_completes_first();
	test_flip_geometry();
	test_setmode_source();
	test_setmode_source_rebind();
	test_modeset_completes_armed_flip();
	test_setmode_takes_free_crtc();
	test_crtc_retry_and_none_free();
	test_unplug_during_modeset();
	test_hpd_pulse_on_lit_head();
	test_hold_lit_heads_only();
	test_hold_covers_5500ms_drop();
	test_hold_releases_reset_tc_link();
	test_hold_release_unplug_and_other_sink();
	test_edid_failure_then_good_read();
	test_hotplug_budget();
	test_unplug_with_flip_armed();
	test_unbind_with_flip_armed();
	test_link_bad();
	test_deadlock_backoff();
	test_commit_error_frees_event();
	test_vblank_events();
	test_backlight_slot0_only();
	test_unregister();
	test_pm_suspend_resume();
	test_pm_flip_in_flight();
	test_claim_once();
	test_claim_slot_before_bind();
	test_claim_unlisted_mode();
	test_claim_rate_policy();
	test_claim_falls_back_to_60();
	test_link_bad_pruned_relights_60();
	test_claim_failure();
	test_flip_cannot_modeset();
	test_check_commits_nothing();
	test_power_link_bad_dead();
	test_dpms_off_request();
	test_fail_wake_once();
	test_standby_off_and_back();
	test_standby_commit_faults();
	test_standby_partial_off();
	test_standby_framebuffer_requests();
	test_standby_relight_frame();
	test_display_sleep_edges();
	test_display_sleep_two_heads();
	test_display_sleep_watch_before_stage1();
	test_dark_expected();
	test_recommit_failure_dead();
	test_backlight_info();
	test_flip_samples();
	test_flip_check_split();
	test_flip_check_slow_ring();
	test_flip_state_5k();
	test_vblank_timestamp_conversion();
	test_vblank_sample();
	test_cursor_phase();
	test_ext_mode_cap();
	test_ext_dsc_switch();
	test_deep_head_forces_dsc();
	test_lrr_mode_list();
	test_rate_change_keeps_plane();
	test_rate_change_fallbacks();
	test_rate_change_vblank_late();
	test_rate_change_from_60_boot_and_second_head();
	test_check_two_heads_asleep();
	test_joiner_mode_list();
	test_joiner_mode_list_119();
	test_joiner_free_mask_and_flips();
	test_joiner_moves_off_c();
	test_two_5k60_beside_panel();
	test_mst_recreated_connector_report_before_callback();
	test_mst_recreated_connector_callback_before_report();
	test_mst_disconnected_slot_eviction();
	test_mst_atomic_rejection_rollback();
	test_mst_joined_pipe_candidates();
	test_mst_slot_remap_rollback();
	test_mst_retained_move_disable_failure();
	test_lid_closed_joiner_reallocation();
	test_lid_open_reclaims_pipe();
	test_reclaim_unheld();
	test_lid_closes_before_panel_relights();
	test_join_back_yields_to_reclaim();
	test_first_light_pipe_order();
	test_join_yields_to_second_head();
	test_join_back_keeps_hand_pick();
	test_join_wait_bounded();
	test_fec_warm();
	test_sync_retrain();
	test_fallback_recovery_resets_hdr_and_vrr();
	test_boot_two_externals_second_binds_after_joined_light();
	test_head_per_connector();
	test_both_connect_in_one_pass();
	test_sdp_written_and_resent();
	test_hdr10();
	test_hdr10_without_the_vrr_bit_runs_fixed();
	test_sdp_version();
	test_format_table();
	test_v5_depth_switch_and_flip_formats();
	test_slot0_plane_format_changes_between_flips();
	test_v4_head_formats();
	test_bind_format();
	test_gamma_commit();
	test_cursor_v6_compatibility();
	test_cursor_atomic();
	test_cursor_legacy_motion();
	test_cursor_legacy_image();
	test_cursor_legacy_parity();
	test_cursor_offline_restore();
	test_cursor_migration_unregister();
	test_cursor_first_show_scans_a_written_image();
	test_vrr_off_without_boot_args();
	test_vrr_f2_fastset_and_mode_change();
	test_vrr_floor_change_under_vrr_commits_vmax();
	test_vrr_flip_in_flight_waits_two_vmax_frames();
	test_vrr_twin_request();
	test_vrr_present_commits_without_waiting();
	test_flip_request_sequence_at_latch();
	test_vrr_present_clamps();
	test_vrr_present_twin_left();
	test_vrr_present_reports_the_modes_window();
	test_vrr_present_push_waits_for_the_requested_time();
	test_vrr_blocking_commit_sends_the_kept_push();
	test_vrr_present_at_vmax_arms_no_timer();
	test_vrr_present_two_refreshes_ahead_under_fixed_limits();
	test_vrr_present_needs_twin_and_version_8();
	test_vrr_on_joined_pipes();
	test_vrr_xdr_twin_on_a_non_joined_mode();
	test_cursor_move_starts_a_vrr_frame();
	test_cursor_move_starts_an_f2_frame();
	test_cursor_move_owed_to_f2s_vmax();
	test_f2_flip_after_a_skipped_frame_latches_at_once();
	test_cursor_drag_leaves_frames_to_flips();
	test_cursor_move_behind_a_latched_flip();
	test_cursor_move_in_a_flips_vblank();
	test_f2_drag_start_left_to_the_announced_transaction();
	test_f2_announced_transaction_without_a_flip_expires();
	test_f2_lone_pointer_keeps_its_frames_with_announcements();
	test_f2_cursor_after_an_isolated_announced_flip();
	test_f2_pointer_holds_the_vblank_stamp();
	test_transaction_announcement_needs_a_bound_head();
	test_fine_timer_wakes_inside_its_window();
	test_cursor_joiner_motion();
	if (failures)
		return 1;
	printf("kms bridge PASS\n");
	return 0;
}
