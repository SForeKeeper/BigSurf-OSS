/* SPDX-License-Identifier: MIT */
/*
 * #107 S2 B3 host tests (tools/tests/test_xe_kms.py): a single-threaded double of the DRM core calls the KMS bridge
 * makes (glue/xe/bsxe_kms_bridge.c), with Linux's results: atomic states duplicated per object and swapped on
 * commit, -EDEADLK from the state getters, a nonblocking commit behind an unlatched one refused with -EBUSY
 * (stall_checks), a blocking one waiting for that latch (drm_atomic_helper_wait_for_dependencies), vblank works
 * that fire at their target count, connectors probed through fill_modes. The event and fence delivery itself is
 * Linux's code (drm_file.c, drm_vblank.c, drm_crtc.c), cut into the fixture by the test.
 *
 * Locks are flags: taking a held mutex or spinlock aborts the test (a deadlock on hardware).
 */
#ifndef KMS_DOUBLE_H
#define KMS_DOUBLE_H

#include <ctype.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bsxe_kms.h"
#include "bsxe_vblank_capture.h"

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int64_t s64;
typedef int64_t ktime_t;

#define EXPORT_SYMBOL(x)
#define THIS_MODULE ((struct module *)0)
#define GFP_KERNEL 0
#define __must_check
#define HZ 1000
#define BUG_ON(c) do { if (c) { fprintf(stderr, "BUG_ON %s at %d\n", #c, __LINE__); abort(); } } while (0)
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define U32_MAX UINT32_MAX
/* drm_fourcc.h's values (fourcc_code: a | b << 8 | c << 16 | d << 24) */
#define DBL_FOURCC(a, b, c, d) ((u32)(a) | ((u32)(b) << 8) | ((u32)(c) << 16) | ((u32)(d) << 24))
#define DRM_FORMAT_XRGB8888 DBL_FOURCC('X', 'R', '2', '4')
#define DRM_FORMAT_ARGB8888 DBL_FOURCC('A', 'R', '2', '4')
#define DRM_FORMAT_XRGB2101010 DBL_FOURCC('X', 'R', '3', '0')
#define DRM_FORMAT_XBGR16161616F DBL_FOURCC('X', 'B', '4', 'H')
#define min_t(t, a, b) ((t)(a) < (t)(b) ? (t)(a) : (t)(b))
#define ERR_PTR(e) ((void *)(intptr_t)(e))
#define PTR_ERR(p) ((long)(intptr_t)(p))
#define IS_ERR(p) ((uintptr_t)(p) >= (uintptr_t)-4095)
#define pr_err(...) (dbl.errors_logged++, fprintf(stderr, __VA_ARGS__))
#define pr_info(...) ((void)0)
#define drm_dbg_atomic(dev, ...) do { } while (0)
#define drm_err(dev, ...) (dbl.errors_logged++)
#define trace_drm_vblank_event_delivered(f, p, s) do { } while (0)

#define kzalloc(n, g) calloc(1, (n))
#define kmalloc(n, g) malloc(n)
#define kmalloc_array(n, s, g) calloc((n), (s))
#define kfree(p) free(p)

static void dbl_fail(const char *what, int line)
{
	fprintf(stderr, "kms double: %s (line %d)\n", what, line);
	abort();
}
#define DBL_ASSERT(c) do { if (!(c)) dbl_fail(#c, __LINE__); } while (0)

/* ------------------------------------------------------------------------------------------- lists */
struct list_head { struct list_head *next, *prev; };
#define LIST_HEAD_INIT(n) { &(n), &(n) }
static inline void INIT_LIST_HEAD(struct list_head *l) { l->next = l->prev = l; }
static inline void list_add_tail(struct list_head *n, struct list_head *h)
{ n->prev = h->prev; n->next = h; h->prev->next = n; h->prev = n; }
static inline void list_add(struct list_head *n, struct list_head *h)
{ n->next = h->next; n->prev = h; h->next->prev = n; h->next = n; }
static inline void list_del(struct list_head *n) { n->prev->next = n->next; n->next->prev = n->prev; }
static inline void list_del_init(struct list_head *n) { list_del(n); INIT_LIST_HEAD(n); }
static inline bool list_empty(const struct list_head *h) { return h->next == h; }
#define list_entry(p, t, m) container_of(p, t, m)
#define list_for_each_entry(pos, head, member) \
	for (pos = list_entry((head)->next, __typeof__(*pos), member); &pos->member != (head); \
	     pos = list_entry(pos->member.next, __typeof__(*pos), member))
#define list_for_each_entry_safe(pos, n, head, member) \
	for (pos = list_entry((head)->next, __typeof__(*pos), member), \
	     n = list_entry(pos->member.next, __typeof__(*pos), member); &pos->member != (head); \
	     pos = n, n = list_entry(n->member.next, __typeof__(*n), member))

/* ------------------------------------------------------------------------------------------- locks */
/* NullMoth's DEFINE_MUTEX lowers to SX_SYSINIT, which is uninitialised until stage 1's nmx_port_start runs (#1041);
 * dbl.before_stage1 catches any DEFINE_MUTEX lock taken before that point. */
struct mutex { int held; bool sysinit; };
typedef struct { int held; } spinlock_t;
#define DEFINE_MUTEX(n) struct mutex n = { 0, true }
static inline void mutex_init(struct mutex *m) { m->held = 0; }
#define mutex_lock(m) do { \
	if ((m)->sysinit && dbl.before_stage1) dbl_fail("SYSINIT mutex taken before stage 1: " #m, __LINE__); \
	if ((m)->held) dbl_fail("mutex taken twice: " #m, __LINE__); \
	(m)->held = 1; \
} while (0)
#define mutex_unlock(m) do { DBL_ASSERT((m)->held); (m)->held = 0; } while (0)
static inline void spin_lock_init(spinlock_t *l) { l->held = 0; }
#define spin_lock(l) do { if ((l)->held) dbl_fail("spinlock taken twice: " #l, __LINE__); (l)->held = 1; } while (0)
#define spin_unlock(l) do { DBL_ASSERT((l)->held); (l)->held = 0; } while (0)
#define spin_lock_irqsave(l, f) do { (void)(f); spin_lock(l); } while (0)
#define spin_unlock_irqrestore(l, f) do { (void)(f); spin_unlock(l); } while (0)
#define assert_spin_locked(l) DBL_ASSERT((l)->held)

/* ------------------------------------------------------------------------------------------- time */
#define NSEC_PER_SEC 1000000000ll
struct timespec64 { s64 tv_sec; long tv_nsec; };
static inline s64 ktime_to_ns(ktime_t t) { return t; }
static inline ktime_t ktime_sub(ktime_t a, ktime_t b) { return a - b; }
static inline struct timespec64 ktime_to_timespec64(ktime_t t)
{ struct timespec64 ts = { t / NSEC_PER_SEC, (long)(t % NSEC_PER_SEC) }; return ts; }
static inline unsigned long nsecs_to_jiffies(u64 ns) { return (unsigned long)(ns / 1000000ull); }
static inline unsigned long msecs_to_jiffies(unsigned int ms) { return ms; }

/* ------------------------------------------------------------------------------------------- workqueue */
/* A queued delayed work runs only when the test runs it (dbl_run_delayed), after moving the clock. */
struct work_struct { void (*func)(struct work_struct *work); };
struct delayed_work { struct work_struct work; bool pending; unsigned long delay; int queued; ktime_t at; };
static ktime_t ktime_get(void);
struct workqueue_struct { int unused; };
static struct workqueue_struct dbl_system_wq;
#define system_wq (&dbl_system_wq)
#define INIT_DELAYED_WORK(dw, fn) do { (dw)->work.func = (fn); (dw)->pending = false; } while (0)
static inline bool mod_delayed_work(struct workqueue_struct *wq, struct delayed_work *dw, unsigned long delay)
{
	bool was = dw->pending;

	(void)wq;
	dw->pending = true;
	dw->delay = delay;
	dw->at = ktime_get();	/* due `delay` ticks of 1 ms after this */
	dw->queued++;
	return was;
}
static inline bool cancel_delayed_work_sync(struct delayed_work *dw)
{
	bool was = dw->pending;

	dw->pending = false;
	return was;
}

/* ------------------------------------------------------------------------------------------- completion, waits */
struct completion { int done; };
static inline void init_completion(struct completion *c) { c->done = 0; }
static inline void complete_all(struct completion *c) { c->done = 1 << 30; }
static inline bool try_wait_for_completion(struct completion *c) { return c->done != 0; }
typedef struct { int wakes; } wait_queue_head_t;
static inline void init_waitqueue_head(wait_queue_head_t *q) { q->wakes = 0; }
static inline void wake_up_all(wait_queue_head_t *q) { q->wakes++; }
static void dbl_wait_hook(void);
/* The waiter sleeps: what the hardware does meanwhile is the test's dbl.during_wait (a vblank or nothing). */
#define wait_event_timeout(wq, cond, timeout) ({ long __t = (timeout); long __r = 1; \
	if (!(cond)) { dbl.waits++; dbl.last_wait_jiffies = __t; dbl_wait_hook(); __r = (cond) ? 1 : 0; } __r; })

/* ------------------------------------------------------------------------------------------- dma_fence */
struct dma_fence;
struct dma_fence_cb;
typedef void (*dma_fence_func_t)(struct dma_fence *fence, struct dma_fence_cb *cb);
struct dma_fence_cb { struct list_head node; dma_fence_func_t func; };
struct dma_fence_ops {
	const char *(*get_driver_name)(struct dma_fence *fence);
	const char *(*get_timeline_name)(struct dma_fence *fence);
};
struct dma_fence {
	spinlock_t *lock;
	const struct dma_fence_ops *ops;
	struct list_head cb_list;
	u64 context, seqno;
	ktime_t timestamp;
	int refcount;
	bool signaled;
};
static void dbl_fence_freed(void);
static inline void dma_fence_init(struct dma_fence *f, const struct dma_fence_ops *ops, spinlock_t *lock,
				  u64 context, u64 seqno)
{
	memset(f, 0, sizeof(*f));
	f->ops = ops;
	f->lock = lock;
	f->context = context;
	f->seqno = seqno;
	f->refcount = 1;
	INIT_LIST_HEAD(&f->cb_list);
}
static inline int dma_fence_add_callback(struct dma_fence *f, struct dma_fence_cb *cb, dma_fence_func_t func)
{
	if (f->signaled) {
		INIT_LIST_HEAD(&cb->node);
		return -ENOENT;
	}
	cb->func = func;
	list_add_tail(&cb->node, &f->cb_list);
	return 0;
}
static inline bool dma_fence_remove_callback(struct dma_fence *f, struct dma_fence_cb *cb)
{
	bool on = !list_empty(&cb->node);

	if (on)
		list_del_init(&cb->node);
	return on;
}
/* dma_fence_signal_timestamp_locked under the fence lock (dma-fence.c): timestamp first, then the callbacks. */
static inline int dma_fence_signal_timestamp(struct dma_fence *f, ktime_t timestamp)
{
	struct list_head cbs;

	if (f->signaled)
		return -EINVAL;
	spin_lock(f->lock);
	f->timestamp = timestamp;
	f->signaled = true;
	INIT_LIST_HEAD(&cbs);
	if (!list_empty(&f->cb_list)) {
		cbs = f->cb_list;
		cbs.next->prev = &cbs;
		cbs.prev->next = &cbs;
		INIT_LIST_HEAD(&f->cb_list);
	}
	while (!list_empty(&cbs)) {
		struct dma_fence_cb *cb = list_entry(cbs.next, struct dma_fence_cb, node);

		list_del_init(&cb->node);
		cb->func(f, cb);
	}
	spin_unlock(f->lock);
	return 0;
}
static ktime_t ktime_get(void);
static inline int dma_fence_signal(struct dma_fence *f) { return dma_fence_signal_timestamp(f, ktime_get()); }
static inline void dma_fence_put(struct dma_fence *f)
{
	DBL_ASSERT(f->refcount > 0);
	if (--f->refcount == 0) {
		dbl_fence_freed();
		free(f);
	}
}

/* ------------------------------------------------------------------------------------------- DRM types */
struct module;
struct drm_device;
struct drm_crtc;
struct drm_framebuffer;
struct drm_atomic_state;

/* Property values as drm_mode_object.c keeps them: an immutable property's value lives in obj->properties. */
struct drm_property { u32 flags; };
#define DRM_OBJECT_MAX_PROPERTY 64
struct drm_object_properties {
	int count;
	struct drm_property *properties[DRM_OBJECT_MAX_PROPERTY];
	uint64_t values[DRM_OBJECT_MAX_PROPERTY];
};
struct drm_mode_object { u32 id; struct drm_object_properties *properties; };

#define DRM_MODE_FLAG_PHSYNC (1 << 0)
#define DRM_MODE_FLAG_NHSYNC (1 << 1)
#define DRM_MODE_FLAG_PVSYNC (1 << 2)
#define DRM_MODE_FLAG_NVSYNC (1 << 3)
#define DRM_MODE_FLAG_INTERLACE (1 << 4)
#define DRM_MODE_FLAG_DBLSCAN (1 << 5)
#define DRM_MODE_FLAG_3D_MASK (0x1f << 14)
#define DRM_MODE_TYPE_PREFERRED (1 << 3)
#define DRM_MODE_TYPE_DRIVER (1 << 6)

struct drm_display_mode {
	struct list_head head;
	int clock;
	u16 hdisplay, hsync_start, hsync_end, htotal, hskew;
	u16 vdisplay, vsync_start, vsync_end, vtotal, vscan;
	u32 flags, type;
};
static inline void drm_mode_copy(struct drm_display_mode *dst, const struct drm_display_mode *src)
{
	struct list_head head = dst->head;

	*dst = *src;
	dst->head = head;
}
static inline bool drm_mode_equal(const struct drm_display_mode *a, const struct drm_display_mode *b)
{
	return a->clock == b->clock && a->hdisplay == b->hdisplay && a->hsync_start == b->hsync_start &&
	       a->hsync_end == b->hsync_end && a->htotal == b->htotal && a->vdisplay == b->vdisplay &&
	       a->vsync_start == b->vsync_start && a->vsync_end == b->vsync_end && a->vtotal == b->vtotal &&
	       (a->flags & ~DRM_MODE_FLAG_3D_MASK) == (b->flags & ~DRM_MODE_FLAG_3D_MASK);
}

struct drm_property_blob { size_t length; void *data; int refs; };	/* refs: #604's gamma blobs only */
struct drm_color_lut { u16 red, green, blue, reserved; };
static int dbl_blobs_live;	/* #604: created and not yet freed */
static inline struct drm_property_blob *drm_property_create_blob(struct drm_device *dev, size_t length, const void *data)
{
	struct drm_property_blob *b = calloc(1, sizeof(*b) + length);

	(void)dev;
	b->length = length;
	b->data = b + 1;
	if (data)
		memcpy(b->data, data, length);
	b->refs = 1;
	dbl_blobs_live++;
	return b;
}
static inline struct drm_property_blob *drm_property_blob_get(struct drm_property_blob *b)
{
	if (b)
		b->refs++;
	return b;
}
static inline void drm_property_blob_put(struct drm_property_blob *b)
{
	if (!b)
		return;
	DBL_ASSERT(b->refs > 0);
	if (--b->refs == 0) {
		dbl_blobs_live--;
		free(b);
	}
}
/* drm_property.c:828 */
static inline bool drm_property_replace_blob(struct drm_property_blob **blob, struct drm_property_blob *new_blob)
{
	struct drm_property_blob *old = *blob;

	if (old == new_blob)
		return false;
	drm_property_blob_put(old);
	if (new_blob)
		drm_property_blob_get(new_blob);
	*blob = new_blob;
	return true;
}

#define DRM_MODE_CONNECTOR_DisplayPort 10
#define DRM_MODE_CONNECTOR_HDMIA 11
#define DRM_MODE_CONNECTOR_eDP 14
enum drm_connector_status { connector_status_connected = 1, connector_status_disconnected = 2 };
enum drm_link_status { DRM_LINK_STATUS_GOOD = 0, DRM_LINK_STATUS_BAD = 1 };

struct drm_connector;
struct drm_connector_funcs { int (*fill_modes)(struct drm_connector *c, uint32_t max_w, uint32_t max_h); };
/* The two connector properties of HDR10 and their types (uapi/drm/drm_mode.h, linux/hdmi.h, drm_connector.h) */
#ifndef BIT
#define BIT(n) (1u << (n))
#endif
enum { HDMI_EOTF_TRADITIONAL_GAMMA_SDR, HDMI_EOTF_TRADITIONAL_GAMMA_HDR, HDMI_EOTF_SMPTE_ST2084, HDMI_EOTF_BT_2100_HLG };
enum { HDMI_STATIC_METADATA_TYPE1 = 0 };
enum { DRM_MODE_COLORIMETRY_DEFAULT = 0, DRM_MODE_COLORIMETRY_BT2020_RGB = 9 };
struct hdr_metadata_infoframe {
	u8 eotf, metadata_type;
	struct { u16 x, y; } display_primaries[3];
	struct { u16 x, y; } white_point;
	u16 max_display_mastering_luminance, min_display_mastering_luminance, max_cll, max_fall;
};
struct hdr_output_metadata { u32 metadata_type; union { struct hdr_metadata_infoframe hdmi_metadata_type1; }; };
struct hdr_static_metadata { u8 eotf; u8 metadata_type; u16 max_cll, max_fall, min_cll; };
struct hdr_sink_metadata { u32 metadata_type; union { struct hdr_static_metadata hdmi_type1; }; };
struct drm_connector_state {
	struct drm_connector *connector;
	struct drm_crtc *crtc;
	enum drm_link_status link_status;
	u32 colorspace;					/* DRM_MODE_COLORIMETRY_* */
	struct drm_property_blob *hdr_output_metadata;	/* reference, as drm_atomic_helper_connector_duplicate_state */
};
struct drm_monitor_range_info { u16 min_vfreq, max_vfreq; };
struct drm_display_info { unsigned int width_mm, height_mm; struct drm_monitor_range_info monitor_range; };
#define check_mul_overflow(a, b, d) __builtin_mul_overflow(a, b, d)
#define DIV_ROUND_CLOSEST_ULL(x, d) ({ unsigned long long _d = (d); ((unsigned long long)(x) + _d / 2) / _d; })
static inline u64 mul_u32_u32(u32 a, u32 b) { return (u64)a * b; }
int drm_mode_vrefresh(const struct drm_display_mode *mode);	/* drm_modes.c, cut in by the fixture */
struct dbl_sink;
struct drm_connector {
	struct drm_device *dev;
	struct drm_mode_object base;
	int connector_type;
	enum drm_connector_status status;
	struct list_head modes;
	struct drm_property_blob *edid_blob_ptr;
	struct drm_display_info display_info;
	struct drm_property *vrr_capable_property;	/* attached by intel_dp_add_properties on DP and eDP */
	struct drm_property *colorspace_property;	/* intel_attach_dp_colorspace_property */
	struct hdr_sink_metadata hdr_sink_metadata;	/* drm_parse_hdr_metadata_block, at fill_modes */
	struct drm_object_properties dbl_props;		/* double: what base.properties points to */
	const struct drm_connector_funcs *funcs;
	struct drm_connector_state *state;
	u32 possible_encoders;
	int refs;
	bool dbl_registered, dbl_mst;	/* dynamic connector list membership; Intel MST stream connector */
	bool dbl_destroyed;		/* last put after unregister poisons the dynamic object */
	uintptr_t dbl_port;		/* physical intel_dp identity shared by an SST root and its MST streams */
	struct dbl_sink *sink;		/* double: what fill_modes finds */
};
struct drm_encoder { u32 possible_crtcs; };

struct drm_event { u32 type, length; };
struct drm_event_vblank { struct drm_event base; u64 user_data; u32 tv_sec, tv_usec, sequence, crtc_id; };
struct drm_event_crtc_sequence { struct drm_event base; u64 user_data; s64 time_ns; u64 sequence; };
#define DRM_EVENT_VBLANK 0x01
#define DRM_EVENT_FLIP_COMPLETE 0x02
#define DRM_EVENT_CRTC_SEQUENCE 0x03
struct drm_file { int event_space; struct list_head event_list; };
struct drm_pending_event {
	struct completion *completion;
	void (*completion_release)(struct completion *completion);
	struct drm_event *event;
	struct dma_fence *fence;
	struct drm_file *file_priv;
	struct list_head link;
	struct list_head pending_link;
};
struct drm_pending_vblank_event {
	struct drm_pending_event base;
	unsigned int pipe;
	u64 sequence;
	union {
		struct drm_event base;
		struct drm_event_vblank vbl;
		struct drm_event_crtc_sequence seq;
	} event;
};

struct drm_crtc_state {
	struct drm_crtc *crtc;
	bool enable, active;
	bool mode_changed, active_changed, connectors_changed;	/* set by the check, as drm_atomic_helper_check_modeset */
	bool dbl_inherited;		/* i915's crtc_state->inherited: the readout state of a firmware-lit pipe */
	u32 dbl_joiner;			/* #127 X4: i915's joiner_pipes (bit = CRTC index = pipe), set by the check */
	bool dbl_fec;			/* #127 X4: i915's fec_enable, set by the check (see fec_khz) */
	struct drm_display_mode mode;
	struct drm_pending_vblank_event *event;
	struct drm_property_blob *gamma_lut;	/* #604: a duplicate holds its own reference */
	bool color_mgmt_changed;		/* #604: cleared by duplicate_state */
	bool vrr_enabled;			/* #839: the uapi VRR_ENABLED property */
	int dbl_vrr_floor;			/* #839: the bridge's floor when the check last computed vrr.* (Linux's
						 * intel_vrr_compute_config runs only in a commit that recomputes the pipe) */
};
struct drm_crtc_commit { int unused; };	/* #946: its hw_done is dbl.plane_commit_pending */
struct drm_plane_state {
	struct drm_crtc *crtc;
	struct drm_framebuffer *fb;
	int32_t crtc_x, crtc_y;
	uint32_t crtc_w, crtc_h, src_x, src_y, src_w, src_h;
	struct drm_crtc_commit *commit;	/* the commit that swapped this state in; a duplicate starts NULL */
};
struct drm_modeset_lock { int held; };
struct drm_modeset_acquire_ctx;
struct drm_plane;
struct drm_plane_funcs {
	int (*update_plane)(struct drm_plane *plane, struct drm_crtc *crtc, struct drm_framebuffer *fb, int crtc_x,
			    int crtc_y, unsigned int crtc_w, unsigned int crtc_h, u32 src_x, u32 src_y, u32 src_w, u32 src_h,
			    struct drm_modeset_acquire_ctx *ctx);
};
struct drm_plane { struct drm_plane_state *state; const struct drm_plane_funcs *funcs; struct drm_modeset_lock mutex; };
struct drm_crtc {
	struct drm_device *dev;
	struct drm_modeset_lock mutex;
	unsigned int index;
	const char *name;
	struct drm_mode_object base;
	struct drm_plane *primary, *cursor;
	struct drm_crtc_state *state;
	spinlock_t fence_lock;
	u64 fence_context;
	unsigned long fence_seqno;
	char timeline_name[32];
	u64 vbl_count;		/* double */
	ktime_t vbl_time;
	int vbl_refs;
	struct bsxe_vblank_capture *capture;
};
struct drm_format_info { u32 format; };
struct drm_framebuffer { struct drm_mode_object base; u32 width, height, pitches[4]; int refs; int id;
			 bool dbl_flushed;	/* #986: the import wrote the image from the CPU cache to memory */
			 const struct drm_format_info *format; struct drm_format_info dbl_format; };
struct drm_mode_config { struct mutex mutex; struct drm_modeset_lock connection_mutex; int max_width, max_height; };
struct drm_driver { const char *name; };

#define DBL_CRTCS 3		/* pipes A-C; dbl_setup turns on two (num_crtcs), dbl_three_pipes the third */
#define DBL_CONNECTORS 6	/* eDP, two physical DP roots, and up to three dynamic MST stream connectors */
struct drm_device {
	const struct drm_driver *driver;
	struct drm_mode_config mode_config;
	spinlock_t event_lock;
	struct drm_crtc crtcs[DBL_CRTCS];
	struct drm_plane planes[DBL_CRTCS], cursor_planes[DBL_CRTCS];
	struct drm_crtc_state crtc_states[DBL_CRTCS];
	struct drm_plane_state plane_states[DBL_CRTCS];
	struct drm_connector connectors[DBL_CONNECTORS];
	struct drm_connector_state conn_states[DBL_CONNECTORS];
	struct drm_encoder encoders[DBL_CONNECTORS];
	int num_crtcs, num_connectors;
};

static inline unsigned int drm_crtc_index(const struct drm_crtc *crtc) { return crtc->index; }
static inline uint32_t drm_crtc_mask(const struct drm_crtc *crtc) { return 1u << crtc->index; }
#define drm_for_each_crtc(crtc, dev) \
	for (int __c = 0; __c < (dev)->num_crtcs && ((crtc) = &(dev)->crtcs[__c]); __c++)
#define drm_connector_for_each_possible_encoder(connector, encoder) \
	for (int __e = 0; __e < DBL_CONNECTORS; __e++) \
		if ((((connector)->possible_encoders >> __e) & 1) && ((encoder) = &(connector)->dev->encoders[__e]))
struct drm_connector_list_iter { struct drm_device *dev; int next; };
static inline void drm_connector_list_iter_begin(struct drm_device *dev, struct drm_connector_list_iter *it)
{ it->dev = dev; it->next = 0; }
static inline struct drm_connector *drm_connector_list_iter_next(struct drm_connector_list_iter *it)
{
	while (it->next < it->dev->num_connectors) {
		struct drm_connector *c = &it->dev->connectors[it->next++];

		if (c->dbl_registered)
			return c;
	}
	return NULL;
}
static inline void drm_connector_list_iter_end(struct drm_connector_list_iter *it) { (void)it; }
#define drm_for_each_connector_iter(c, it) while (((c) = drm_connector_list_iter_next(it)))
static inline void drm_connector_get(struct drm_connector *c)
{
	DBL_ASSERT(!c->dbl_destroyed);
	c->refs++;
}
static inline void drm_connector_put(struct drm_connector *c)
{
	DBL_ASSERT(c->refs > 0 && !c->dbl_destroyed);
	if (--c->refs == 0 && !c->dbl_registered) {
		/* Dynamic MST teardown frees at the last reference. Poison dereference-sensitive fields so ASan tests fail at
		 * the first stale use instead of letting an embedded fixture object remain accidentally usable. */
		c->dbl_destroyed = true;
		c->state = NULL;
		c->sink = NULL;
		c->base.id = 0xdeadbeef;
	}
}

/* ------------------------------------------------------------------------------------------- vblank */
struct kthread_work { void (*func)(struct kthread_work *work); };
struct drm_vblank_work {
	struct kthread_work base;
	struct drm_crtc *crtc_dbl;
	u64 count;
	bool pending, running;
	int cancelling;
	struct drm_vblank_work *next_dbl;
};
#define to_drm_vblank_work(w) container_of((w), struct drm_vblank_work, base)

/* ------------------------------------------------------------------------------------------- client */
struct drm_client_dev;
struct drm_client_funcs {
	struct module *owner;
	void (*unregister)(struct drm_client_dev *client);
	int (*restore)(struct drm_client_dev *client);
	int (*hotplug)(struct drm_client_dev *client);
};
struct drm_client_dev { struct drm_device *dev; const char *name; const struct drm_client_funcs *funcs; };

/* ------------------------------------------------------------------------------------------- atomic */
struct drm_modeset_acquire_ctx { struct drm_modeset_lock *held[4]; int n; };	/* the locks taken with it */
#define DBL_OBJS 8
struct dbl_obj { void *obj; void *new_state; int kind; bool committed; };
struct drm_atomic_state {
	struct drm_device *dev;
	bool allow_modeset;
	bool legacy_cursor_update;
	struct drm_modeset_acquire_ctx *acquire_ctx;
	struct dbl_obj objs[DBL_OBJS];
	int n;
};

/* ------------------------------------------------------------------------------------------- the double's state */
#define DBL_MAX_MODES 8
struct dbl_sink {
	bool connected;
	int n_modes;
	struct drm_display_mode modes[DBL_MAX_MODES];
	int edid_bytes;			/* 0: the EDID read fails (Linux lists the no-EDID fallback modes) */
	bool tc_stale;			/* #107 ext3: Linux's TC link reset put the port in TBT-alt while the sink was
					 * away; while the connector's CRTC is active (its link reference) detect reads
					 * disconnected, the first detect after the CRTC went inactive reconnects DP-alt */
	bool hpd_live;			/* HPD live with detect still failing (its AUX not answering) */
	u8 edid[1024];
	bool vrr;			/* #121: intel_vrr_is_capable on this sink (VBT, DPCD MSA bit, EDID range) */
	struct drm_monitor_range_info range;	/* the EDID's vertical range (drm_get_monitor_range) */
	/* The EDID's CTA HDR static metadata block (EOTF bits, type bits, three coded luminances), DPCD 0x2210
	 * bit 3 as intel_dp->colorimetry_support, and a port without the GMP data island (no HDR_OUTPUT_METADATA) */
	u8 hdr_eotf, hdr_type, hdr_max, hdr_fall, hdr_min;
	bool vsc_colorimetry, no_hdr_property;
	struct drm_property_blob blob;
	struct drm_display_mode listed[DBL_MAX_MODES + 3];
	int sorted_n;			/* #362, with dbl.mode_sort: modes on the connector's list since the last probe */
	int order[DBL_MAX_MODES];	/* their list order after that probe's drm_mode_sort (indexes into listed) */
};

static struct {
	struct drm_device dev;
	struct drm_driver driver;
	bool probe_display;
	/* counters */
	int checks, commits, nonblocking, blocking, probes, count_reads, backoffs, waits, errors_logged;
	int fences_freed, fbs_created, fbs_freed, events_leaked, client_released;
	int primary_gets, cursor_gets, cursor_import_error;   /* #761 cursor operation budgets */
	bool cursor_import_unflushed;	/* #986: the next cursor imports skip the write to memory */
	bool last_allow_modeset;
	bool last_legacy_cursor_update;
	long last_wait_jiffies;
	/* #946: cursor update_plane calls, those its fast path served (cursor registers, no commit), and the armed primary
	 * flips a blocking commit waited for (wait_for_dependencies) */
	int cursor_updates, cursor_fast, flip_waits;
	/* #967: Linux's VRR pushes (intel_vrr_send_push with vrr.enable: intel_pipe_update_end's after each commit of the
	 * CRTC, and the bridge's bsxe_kms_vrr_push), the CRTCs whose push is still to end a frame, and the cursor position
	 * each CRTC's last frame start latched */
	int pushes;
	bool push_sent[DBL_CRTCS];
	int cursor_latched_x[DBL_CRTCS], cursor_latched_y[DBL_CRTCS];
	ktime_t frame_started[DBL_CRTCS];	/* the newest frame start (vbl_time is its vblank's end) */
	/* #989: DRM stamps a frame start in the vblank interrupt, which is on only while a reference is held or an
	 * event is armed; the reference that turns it on makes a stamp from the scanline (dbl_vblank_enabled) */
	bool stamp_needs_ref;
	bool event_held[DBL_CRTCS];	/* #967: a frame start latches the registers; the flip event waits for dbl_latch */
	bool plane_commit_pending;	/* the commits on planes have not reached hw_done */
	struct drm_crtc_commit plane_commit;
	int lock_deadlk;		/* > 0: that many ctx locks succeed, then one -EDEADLK */
	/* faults */
	int deadlk_after;		/* > 0: that many state getters succeed, then one -EDEADLK */
	u32 refuse_crtcs;		/* check_only refuses a modeset onto these CRTC indices */
	int refuse_clock_above;		/* > 0: no link fits a mode above this pixel clock (intel_dp_compute_config) */
	bool force_modeset;		/* the driver check finds every CRTC in the state needs a full modeset */
	int (*modeset_rule)(struct drm_atomic_state *s);	/* Linux's allow_modeset rule, cut in by the fixture */
	void (*mode_sort)(struct list_head *modes);	/* #362: Linux's drm_mode_sort on the shim's list_sort, cut in */
	int plans;			/* bsxe_kms_plan calls */
	struct drm_property vrr_capable;	/* the device's one "vrr_capable" property */
	bool lrr;			/* #121: Linux's LRR rule (intel_vrr_compute_config update_lrr, the fastset compare
					 * skipping vtotal and vblank_end, intel_display.c:5441-5444, :6028-6057): a mode
					 * change of an active CRTC in vtotal only is no modeset */
	int commit_error;		/* the next commit (either kind) fails with this */
	int commit_error_skip;		/* commits that pass first, before commit_error applies */
	int commit_error_more;		/* commits after the failing one that fail with commit_error too */
	int vblank_get_error;
	void (*vblank_wait_fn)(void);
	int vblank_waits;		/* drm_crtc_wait_one_vblank calls */
	int vbl_cancels;		/* drm_vblank_work_cancel_sync calls (the bridge stopping its vblank chain) */
	/* #604: commits whose state had a CRTC with color_mgmt_changed; of the last one: allow_modeset, the planes in
	 * the state, whether it was nonblocking and the CRTC's gamma_lut */
	int color_commits, color_planes;
	bool color_allow_modeset, color_nonblock;
	struct drm_property_blob *color_lut;
	int notes;			/* #121 B2b: fastset notes started */
	const char *fastset_miss;	/* the mismatch line the note reports */
	int vblank_stall_after;		/* > 0: from that wait on, no vblank comes (the pipe went off) */
	int joiner_khz;			/* #127 X4, > 0: Linux's joiner model (see dbl_check_joiner); its max dot clock */
	int joined_queries;		/* bsxe_kms_joined_pipes calls */
	void (*probe_fn)(void);		/* another thread's op while the hotplug pass probes a monitor (once): run in the
					 * next bsxe_kms_joined_pipes query, which the probe makes after it counted the
					 * heads that need a pipe and before the pass takes that monitor's head mutex */
	int fec_khz;			/* #127 X4, > 0: a mode above it gets DSC with FEC (8b/10b SST, intel_dp_fec_compute_config) */
	int (*vrr_floor)(const struct drm_connector *c);	/* #839: E-DISP-VRR-FLOOR's call (the bridge's floor) */
	/* E-DISP-VRR-PUSH's call from intel_vrr_send_push (the bridge's bsxe_kms_push_held): true leaves a commit's
	 * push unwritten. Null: every commit pushes. */
	bool (*push_held)(struct drm_crtc *crtc);
	/* the engine */
	struct drm_pending_vblank_event *armed[DBL_CRTCS];	/* sent at the next latch of that CRTC */
	enum { DBL_WAIT_NOTHING, DBL_WAIT_VBLANK } during_wait;
	void (*wait_fn)(void);		/* #684: another thread's work during the next wait (once), e.g. the S4 resume */
	int sleeps;	/* usleep_range calls: a bridge op that asks the kernel to sleep (an op called under its caller's gate asks none) */
	struct drm_vblank_work *works;
	void (*after_commit)(void);	/* hardware event while the commit's caller still holds its locks */
	void (*lock_wait_fn)(void);	/* what happens while a thread waits for a CRTC lock it takes without a context
					 * (once): another thread held it that long */
	void (*get_state_fn)(void);	/* #702: work inside a state getter (a lock wait, an allocation, a CPU change) */
	int cpu;			/* #702: nmx_curcpu */
	bool before_stage1;		/* #1041: stage 0, before nmx_port_start's SX_SYSINITs have run */
	ktime_t now_ns;
	u64 abs_now;
	struct drm_client_dev *client;
	struct dbl_sink sinks[DBL_CONNECTORS];
} dbl;

static ktime_t ktime_get(void) { return dbl.now_ns; }
uint64_t mach_absolute_time(void) { return dbl.abs_now; }
/* timebase 2 ns per tick, so a missing conversion shows */
void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *result) { *result = ns / 2; }
void absolutetime_to_nanoseconds(uint64_t abs, uint64_t *result) { *result = abs * 2; }
/* The ring, as far as tests read it: the last 64 lines' pairs. */
static char dbl_log[64][400];	/* the ring takes lines up to kLogLineMax (900) */
static unsigned dbl_logs;
int bsxe_port_ready(void) { return !dbl.before_stage1; }
void bsxe_log_v1(const char *ev, int rc, const char *pairs)
{
	(void)ev; (void)rc;
	snprintf(dbl_log[dbl_logs++ % 64], sizeof(dbl_log[0]), "%s", pairs ? pairs : "");
}
#define READ_ONCE(x) (x)
void bsxe_kms_flush_timing(int on, uint64_t *ns, uint32_t *writes) { if (!on) { *ns = 0; *writes = 0; } }
#define WRITE_ONCE(x, v) ((x) = (v))
static void dbl_fence_freed(void) { dbl.fences_freed++; }

static inline void drm_framebuffer_get(struct drm_framebuffer *fb) { fb->refs++; }
static inline void drm_framebuffer_put(struct drm_framebuffer *fb)
{
	DBL_ASSERT(fb->refs > 0);
	if (--fb->refs == 0) {
		dbl.fbs_freed++;
		free(fb);
	}
}

static inline bool drm_dev_has_vblank(const struct drm_device *dev) { (void)dev; return true; }
static inline u64 drm_vblank_count_and_time(struct drm_device *dev, unsigned int pipe, ktime_t *t)
{
	*t = dev->crtcs[pipe].vbl_time;
	return dev->crtcs[pipe].vbl_count;
}
static inline u64 drm_crtc_vblank_count_and_time(struct drm_crtc *crtc, ktime_t *t)
{
	dbl.count_reads++;
	*t = crtc->vbl_time;
	return crtc->vbl_count;
}
static inline u64 drm_crtc_vblank_count(struct drm_crtc *crtc) { return crtc->vbl_count; }
static void dbl_vblank_enabled(struct drm_crtc *crtc);
static inline int drm_crtc_vblank_get(struct drm_crtc *crtc)
{
	if (dbl.vblank_get_error)
		return dbl.vblank_get_error;
	if (!crtc->vbl_refs++ && dbl.stamp_needs_ref)
		dbl_vblank_enabled(crtc);
	return 0;
}
static inline void drm_crtc_vblank_put(struct drm_crtc *crtc) { DBL_ASSERT(crtc->vbl_refs > 0); crtc->vbl_refs--; }

static inline void drm_vblank_work_init(struct drm_vblank_work *w, struct drm_crtc *crtc,
					void (*fn)(struct kthread_work *work))
{
	struct drm_vblank_work **p;

	DBL_ASSERT(!w->pending && !w->running);
	for (p = &dbl.works; *p; p = &(*p)->next_dbl)
		if (*p == w)
			break;
	if (!*p) {
		w->next_dbl = NULL;
		*p = w;
	}
	w->base.func = fn;
	w->crtc_dbl = crtc;
	w->cancelling = 0;
}
/* drm_vblank_work.c:109: a pending work holds its own vblank reference; ignored while cancelling. */
static inline int drm_vblank_work_schedule(struct drm_vblank_work *w, u64 count, bool nextonmiss)
{
	if (w->cancelling)
		return 0;
	if (!w->pending) {
		int ret = drm_crtc_vblank_get(w->crtc_dbl);

		if (ret)
			return ret;
	}
	w->pending = true;
	w->count = count <= w->crtc_dbl->vbl_count && nextonmiss ? w->crtc_dbl->vbl_count + 1 : count;
	return 0;
}
static inline bool drm_vblank_work_cancel_sync(struct drm_vblank_work *w)
{
	bool was = w->pending;

	dbl.vbl_cancels++;
	DBL_ASSERT(!w->running);	/* from the work itself it would deadlock */
	if (was) {
		w->pending = false;
		drm_crtc_vblank_put(w->crtc_dbl);
	}
	return was;
}

static inline void drm_modeset_acquire_init(struct drm_modeset_acquire_ctx *c, unsigned flags)
{ (void)flags; c->n = 0; }
static inline void drm_modeset_drop_locks(struct drm_modeset_acquire_ctx *c)
{
	while (c->n)
		c->held[--c->n]->held = 0;
}
static inline void drm_modeset_acquire_fini(struct drm_modeset_acquire_ctx *c) { DBL_ASSERT(!c->n); }
static inline int drm_modeset_backoff(struct drm_modeset_acquire_ctx *c) { drm_modeset_drop_locks(c); dbl.backoffs++; return 0; }
/* With a context the lock is the context's until drop_locks (ww_mutex); without one, a plain flag. */
static inline int drm_modeset_lock(struct drm_modeset_lock *l, struct drm_modeset_acquire_ctx *c)
{
	if (c && dbl.lock_deadlk > 0 && --dbl.lock_deadlk == 0)
		return -EDEADLK;
	if (!c && dbl.lock_wait_fn) {
		void (*f)(void) = dbl.lock_wait_fn;

		dbl.lock_wait_fn = NULL;
		f();
	}
	DBL_ASSERT(!l->held);
	l->held = 1;
	if (c) {
		DBL_ASSERT(c->n < 4);
		c->held[c->n++] = l;
	}
	return 0;
}
static inline void drm_modeset_unlock(struct drm_modeset_lock *l) { DBL_ASSERT(l->held); l->held = 0; }
static inline void drm_modeset_lock_all(struct drm_device *d) { (void)d; }
static inline void drm_modeset_unlock_all(struct drm_device *d) { (void)d; }

static inline int drm_client_init(struct drm_device *dev, struct drm_client_dev *client, const char *name,
				  const struct drm_client_funcs *funcs)
{
	client->dev = dev;
	client->name = name;
	client->funcs = funcs;
	dbl.client = client;
	return 0;
}
static inline void drm_client_register(struct drm_client_dev *client)
{
	if (client->funcs->hotplug)
		client->funcs->hotplug(client);	/* drm_client.c: the first hotplug pass */
}
static inline void drm_client_release(struct drm_client_dev *client) { (void)client; dbl.client_released++; }

/* --- states ---------------------------------------------------------------------------------------------------- */
enum { DBL_CRTC, DBL_PLANE, DBL_CONN };

static inline struct drm_atomic_state *drm_atomic_state_alloc(struct drm_device *dev)
{
	struct drm_atomic_state *s = calloc(1, sizeof(*s));

	s->dev = dev;
	s->allow_modeset = true;	/* drm_atomic_state_init, drm_atomic.c:131 */
	return s;
}
static void dbl_free_state(int kind, void *st)
{
	if (kind == DBL_PLANE && ((struct drm_plane_state *)st)->fb)
		drm_framebuffer_put(((struct drm_plane_state *)st)->fb);
	if (kind == DBL_CRTC && ((struct drm_crtc_state *)st)->event)
		dbl.events_leaked++;
	if (kind == DBL_CRTC)
		drm_property_blob_put(((struct drm_crtc_state *)st)->gamma_lut);
	if (kind == DBL_CONN)
		drm_property_blob_put(((struct drm_connector_state *)st)->hdr_output_metadata);
	free(st);
}
static inline void drm_atomic_state_clear(struct drm_atomic_state *s)
{
	for (int i = 0; i < s->n; i++)
		if (s->objs[i].new_state && !s->objs[i].committed)
			dbl_free_state(s->objs[i].kind, s->objs[i].new_state);
	s->n = 0;
}
static inline void drm_atomic_state_put(struct drm_atomic_state *s)
{
	drm_atomic_state_clear(s);
	free(s);
}
static void *dbl_get_state(struct drm_atomic_state *s, int kind, void *obj, const void *cur, size_t size)
{
	void *st;

	for (int i = 0; i < s->n; i++)
		if (s->objs[i].obj == obj)
			return s->objs[i].new_state;
	if (dbl.get_state_fn)
		dbl.get_state_fn();
	if (dbl.deadlk_after > 0 && --dbl.deadlk_after == 0)
		return ERR_PTR(-EDEADLK);
	DBL_ASSERT(s->n < DBL_OBJS);
	st = malloc(size);
	memcpy(st, cur, size);
	s->objs[s->n].obj = obj;
	s->objs[s->n].new_state = st;
	s->objs[s->n].kind = kind;
	s->n++;
	return st;
}
static inline struct drm_crtc_state *drm_atomic_get_crtc_state(struct drm_atomic_state *s, struct drm_crtc *c)
{
	bool fresh = true;
	struct drm_crtc_state *st;

	for (int i = 0; i < s->n; i++)
		fresh = fresh && s->objs[i].obj != c;
	st = dbl_get_state(s, DBL_CRTC, c, c->state, sizeof(*c->state));
	if (!IS_ERR(st) && fresh) {	/* __drm_atomic_helper_crtc_duplicate_state */
		drm_property_blob_get(st->gamma_lut);
		st->color_mgmt_changed = false;
		st->mode_changed = st->active_changed = st->connectors_changed = false;
	}

	if (!IS_ERR(st) && st->event && st->event == c->state->event)
		st->event = NULL;	/* duplicate_state does not copy the event */
	return st;
}
static inline struct drm_atomic_state *dbl_unused(void) { return NULL; }
static inline struct drm_crtc_state *drm_atomic_get_new_crtc_state(struct drm_atomic_state *s, struct drm_crtc *c)
{
	for (int i = 0; i < s->n; i++)
		if (s->objs[i].obj == c)
			return s->objs[i].new_state;
	return NULL;
}
static inline struct drm_plane_state *drm_atomic_get_plane_state(struct drm_atomic_state *s, struct drm_plane *p)
{
	bool fresh = true;
	struct drm_plane_state *st;

	for (int i = 0; i < s->n; i++)
		fresh = fresh && s->objs[i].obj != p;
	for (int i = 0; i < DBL_CRTCS; i++) {
		if (p == &s->dev->planes[i]) dbl.primary_gets++;
		if (p == &s->dev->cursor_planes[i]) dbl.cursor_gets++;
	}
	st = dbl_get_state(s, DBL_PLANE, p, p->state, sizeof(*p->state));
	if (!IS_ERR(st) && fresh)
		st->commit = NULL;		/* __drm_atomic_helper_plane_duplicate_state */
	if (!IS_ERR(st) && fresh && st->fb)
		drm_framebuffer_get(st->fb);	/* the duplicate holds its own reference */
	return st;
}
static inline struct drm_connector_state *drm_atomic_get_connector_state(struct drm_atomic_state *s,
									 struct drm_connector *c)
{
	bool fresh = true;
	struct drm_connector_state *st;

	for (int i = 0; i < s->n; i++)
		fresh = fresh && s->objs[i].obj != c;
	st = dbl_get_state(s, DBL_CONN, c, c->state, sizeof(*c->state));
	if (!IS_ERR(st) && fresh)	/* __drm_atomic_helper_connector_duplicate_state */
		drm_property_blob_get(st->hdr_output_metadata);
	return st;
}
static inline int drm_atomic_set_mode_for_crtc(struct drm_crtc_state *st, const struct drm_display_mode *mode)
{
	if (mode) {
		drm_mode_copy(&st->mode, mode);
		st->enable = true;
	} else {
		memset(&st->mode, 0, sizeof(st->mode));
		st->enable = false;
	}
	return 0;
}
static inline int drm_atomic_set_crtc_for_plane(struct drm_plane_state *ps, struct drm_crtc *crtc)
{ ps->crtc = crtc; return 0; }
static inline void drm_atomic_set_fb_for_plane(struct drm_plane_state *ps, struct drm_framebuffer *fb)
{
	if (fb)
		drm_framebuffer_get(fb);
	if (ps->fb)
		drm_framebuffer_put(ps->fb);
	ps->fb = fb;
}
static inline int drm_atomic_set_crtc_for_connector(struct drm_connector_state *cs, struct drm_crtc *crtc)
{ cs->crtc = crtc; return 0; }

#define for_each_new_crtc_in_state(s, c, ncs, i) \
	for ((i) = 0; (i) < (s)->n; (i)++) \
		if ((s)->objs[i].kind == DBL_CRTC && \
		    ((c) = (s)->objs[i].obj, (ncs) = (s)->objs[i].new_state, 1))

static void dbl_latch(struct drm_crtc *crtc);
/* The driver's half: drm_atomic_helper_check_modeset's change flags (mode, enable, active, connector routing),
 * i915's rule that a CRTC still holding the firmware's readout state needs its pipe recomputed
 * (intel_display.c:6819-6826), and force_modeset for a commit Linux would not fastset. Then Linux's core rule. */
static bool dbl_lrr_only(const struct drm_display_mode *a, const struct drm_display_mode *b)
{
	struct drm_display_mode x = *a;

	x.vtotal = b->vtotal;
	return a->vtotal != b->vtotal && drm_mode_equal(&x, b);
}
/* #127 X4, with joiner_khz: drm_atomic_helper_check_modeset's enabled/connectors rule (drm_atomic_helper.c:669) and
 * i915's joiner (display 20, max dot clock joiner_khz): a mode above it on CRTC n claims n and n + 1
 * (intel_dp.c:2623); refused when n + 1 does not exist (intel_display.c:6273), when n + 1 is enabled as a normal CRTC
 * (:6290), or when an enabled CRTC is another primary's secondary (intel_joiner_add_affected_crtcs pulls the primary
 * in, which then meets :6290). A secondary's own state stays disabled, as its uapi state does. */
static struct drm_crtc_state *dbl_crtc_new_or_cur(struct drm_atomic_state *s, struct drm_crtc *c)
{
	for (int i = 0; i < s->n; i++)
		if (s->objs[i].obj == c)
			return s->objs[i].new_state;
	return c->state;
}
static int dbl_check_joiner(struct drm_atomic_state *s)
{
	struct drm_device *d = s->dev;

	for (int i = 0; i < s->n; i++) {
		struct drm_crtc_state *cs = s->objs[i].new_state;
		struct drm_crtc *c = s->objs[i].obj;
		bool has_conn = false;

		if (s->objs[i].kind != DBL_CRTC)
			continue;
		for (int k = 0; k < d->num_connectors; k++) {
			struct drm_connector *conn = &d->connectors[k];
			const struct drm_connector_state *st = conn->state;

			for (int j = 0; j < s->n; j++)
				if (s->objs[j].obj == conn)
					st = s->objs[j].new_state;
			has_conn = has_conn || st->crtc == c;
		}
		if (cs->enable != has_conn)
			return -EINVAL;
		cs->dbl_joiner = 0;
		if (cs->enable && cs->mode.clock > dbl.joiner_khz) {
			if ((int)c->index + 1 >= d->num_crtcs || dbl_crtc_new_or_cur(s, &d->crtcs[c->index + 1])->enable)
				return -EINVAL;
			cs->dbl_joiner = 3u << c->index;
		}
	}
	for (int i = 0; i < s->n; i++) {
		struct drm_crtc_state *cs = s->objs[i].new_state;
		struct drm_crtc *c = s->objs[i].obj;

		if (s->objs[i].kind != DBL_CRTC || !cs->enable)
			continue;
		for (int p = 0; p < d->num_crtcs; p++) {
			const struct drm_crtc_state *ps = dbl_crtc_new_or_cur(s, &d->crtcs[p]);

			if (p != (int)c->index && ps->enable && (ps->dbl_joiner & drm_crtc_mask(c)))
				return -EINVAL;
		}
	}
	return 0;
}
/* The bridge's floor (E-DISP-VRR-FLOOR) for the VRR-capable sink routed to c, 0 none. */
static int dbl_vrr_floor_of(struct drm_crtc *c)
{
	for (int i = 0; i < DBL_CONNECTORS; i++)
		if (dbl.dev.connectors[i].state && dbl.dev.connectors[i].state->crtc == c && dbl.sinks[i].vrr)
			return dbl.vrr_floor ? dbl.vrr_floor(&dbl.dev.connectors[i]) : 0;
	return 0;
}
static int dbl_check(struct drm_atomic_state *s)
{
	for (int i = 0; i < s->n; i++) {
		struct drm_crtc_state *cs = s->objs[i].new_state;
		struct drm_crtc *c = s->objs[i].obj;

		if (s->objs[i].kind != DBL_CRTC)
			continue;
		bool asked = cs->mode_changed;	/* the requester's (the bridge's floor change); the helper only sets it */

		cs->mode_changed = asked || !drm_mode_equal(&cs->mode, &c->state->mode) || cs->enable != c->state->enable ||
				   c->state->dbl_inherited || dbl.force_modeset;
		/* intel_vrr_check_modeset: a vrr_enabled change recomputes the pipe (and fastsets: vrr.* is not compared) */
		if (cs->mode_changed || cs->vrr_enabled != c->state->vrr_enabled)
			cs->dbl_vrr_floor = dbl_vrr_floor_of(c);
		/* intel_crtc_check_fastset with update_lrr; hw.active is a compared field, so an enabled CRTC left
		 * inactive (DPMS off) fastsets the same way; an unchanged mode recomputed on request fastsets too */
		if (cs->mode_changed && ((dbl.lrr && dbl_lrr_only(&cs->mode, &c->state->mode)) ||
					 (asked && drm_mode_equal(&cs->mode, &c->state->mode))) && cs->enable &&
		    c->state->enable && cs->active == c->state->active && !c->state->dbl_inherited &&
		    !dbl.force_modeset)
			cs->mode_changed = false;
		cs->active_changed = cs->active != c->state->active;
		/* connectors_changed: what the requester set (intel_modeset_commit_pipes), plus routing below */
		if (cs->enable && (dbl.refuse_crtcs & drm_crtc_mask(c)))
			return -EINVAL;
		if (cs->enable && dbl.refuse_clock_above && cs->mode.clock > dbl.refuse_clock_above)
			return -EINVAL;
	}
	for (int i = 0; i < s->n; i++)
		if (s->objs[i].kind == DBL_CRTC) {
			struct drm_crtc_state *cs = s->objs[i].new_state;

			cs->dbl_fec = cs->enable && dbl.fec_khz && cs->mode.clock > dbl.fec_khz;
		}
	if (dbl.joiner_khz) {
		int ret = dbl_check_joiner(s);

		if (ret)
			return ret;
	}
	for (int i = 0; i < s->n; i++) {
		struct drm_connector_state *conn = s->objs[i].new_state;
		struct drm_connector *k = s->objs[i].obj;

		if (s->objs[i].kind != DBL_CONN || conn->crtc == k->state->crtc)
			continue;
		for (int j = 0; j < s->n; j++)
			if (s->objs[j].kind == DBL_CRTC && (s->objs[j].obj == conn->crtc || s->objs[j].obj == k->state->crtc))
				((struct drm_crtc_state *)s->objs[j].new_state)->connectors_changed = true;
	}
	/* intel_digital_connector_atomic_check (intel_atomic.c): a change of Colorspace or of the HDR metadata
	 * (drm_connector_atomic_hdr_metadata_equal compares the blobs' bytes) is mode_changed on the connector's CRTC.
	 * It stays a full modeset when HDR10 goes on or off: the pipe's infoframes.enable and VSC SDP differ, which
	 * intel_pipe_config_compare checks for a fastset. */
	for (int i = 0; i < s->n; i++) {
		const struct drm_connector_state *conn = s->objs[i].new_state;
		const struct drm_connector_state *old = s->objs[i].kind == DBL_CONN ?
							((struct drm_connector *)s->objs[i].obj)->state : NULL;
		const struct drm_property_blob *a = old ? old->hdr_output_metadata : NULL, *b = old ? conn->hdr_output_metadata : NULL;

		if (!old || !conn->crtc ||
		    (conn->colorspace == old->colorspace &&
		     (a == b || (a && b && a->length == b->length && !memcmp(a->data, b->data, a->length)))))
			continue;
		for (int j = 0; j < s->n; j++)
			if (s->objs[j].kind == DBL_CRTC && s->objs[j].obj == conn->crtc)
				((struct drm_crtc_state *)s->objs[j].new_state)->mode_changed = true;
	}
	return dbl.modeset_rule ? dbl.modeset_rule(s) : 0;
}
static inline int drm_atomic_check_only(struct drm_atomic_state *s)
{
	dbl.checks++;
	return dbl_check(s);
}
/* Swap: the new states become current, the old ones are freed (their framebuffer references dropped). An event
 * goes to the engine; a CRTC that turns off sends its armed event (intel_display.c:7809-7815). */
static void dbl_swap(struct drm_atomic_state *s)
{
	for (int i = 0; i < s->n; i++) {
		void *obj = s->objs[i].obj, *st = s->objs[i].new_state;

		if (s->objs[i].kind == DBL_CRTC) {
			struct drm_crtc *c = obj;
			struct drm_crtc_state *cs = st;

			cs->crtc = c;
			cs->dbl_inherited = false;	/* committed: the CRTC now holds a state Linux computed */
			if (cs->event) {
				DBL_ASSERT(!dbl.armed[c->index]);
				dbl.armed[c->index] = cs->event;
				cs->event = NULL;
			}
			dbl_free_state(DBL_CRTC, c->state);
			c->state = cs;
		} else if (s->objs[i].kind == DBL_PLANE) {
			struct drm_plane *p = obj;

			dbl_free_state(DBL_PLANE, p->state);
			p->state = st;
			p->state->commit = &dbl.plane_commit;	/* drm_atomic_helper_setup_commit */
		} else {
			struct drm_connector *c = obj;

			dbl_free_state(DBL_CONN, c->state);
			c->state = st;
		}
		s->objs[i].committed = true;	/* new_state stays readable, as after Linux's swap_state */
	}
	for (int i = 0; i < s->n; i++)
		if (s->objs[i].kind == DBL_CRTC && !((struct drm_crtc *)s->objs[i].obj)->state->active)
			dbl_latch(s->objs[i].obj);
}
/* #127 X4: the DPCD side of a DisplayPort link, in order. 'L': a write Linux's own commit makes (at = CRTC):
 * intel_ddi_post_disable_dp's DP_SET_POWER D3 and, for a FEC state, FEC_READY 0 (intel_ddi.c:3131-3151);
 * mtl_ddi_pre_enable_dp's D0 and, for a FEC state, FEC_READY 1 before its training (:2645-2658). 'T': that training.
 * 'W': a write the bridge makes (at = connector), 'F': a DP_SET_POWER write the sink did not answer (dpcd_fail), 'C':
 * bsxe_kms_dp_caps_init (at = connector), 'S': msleep (val = ms). */
struct dbl_dp_op {
	char kind;
	int at;
	u32 addr, val;
};
#define DBL_DP_OPS 64
static struct dbl_dp_op dbl_dp_ops[DBL_DP_OPS];
static int dbl_dp_n, dbl_dpcd_fail;
/* #127: enables after which the sink stays out of sync (< 0: every one), the sink now, its link lost (lane 0 not
 * EQ), an AUX read that fails, a link Linux reports untrained (bsxe_kms_dp_sync_status's 1) */
static int dbl_sync_fail;
static bool dbl_sink_synced = true, dbl_sink_link_lost, dbl_sink_read_fail, dbl_sink_untrained;
static void dbl_dp_log(char kind, int at, u32 addr, u32 val)
{
	if (dbl_dp_n < DBL_DP_OPS)	/* a test clears dbl_dp_n before the steps it reads */
		dbl_dp_ops[dbl_dp_n] = (struct dbl_dp_op){ kind, at, addr, val };
	dbl_dp_n++;
}
#define DP_SET_POWER 0x600
#define DP_SET_POWER_D0 0x1
#define DP_SET_POWER_D3 0x2
#define DP_FEC_CONFIGURATION 0x120
#define DP_PHY_REPEATER_MODE 0xf0003
#define DP_PHY_REPEATER_MODE_TRANSPARENT 0x55
static void dbl_dp_commit(struct drm_atomic_state *s)
{
	for (int i = 0; i < s->n; i++) {
		const struct drm_crtc_state *cs = s->objs[i].new_state, *old;
		struct drm_crtc *c = s->objs[i].obj;
		bool modeset;

		if (s->objs[i].kind != DBL_CRTC)
			continue;
		old = c->state;
		modeset = cs->mode_changed || cs->active_changed || cs->connectors_changed;
		if (old->active && (!cs->active || modeset)) {
			dbl_dp_log('L', (int)c->index, DP_SET_POWER, DP_SET_POWER_D3);
			if (old->dbl_fec)
				dbl_dp_log('L', (int)c->index, DP_FEC_CONFIGURATION, 0);
		}
		if (cs->active && (!old->active || modeset)) {
			dbl_dp_log('L', (int)c->index, DP_SET_POWER, DP_SET_POWER_D0);
			if (cs->dbl_fec)
				dbl_dp_log('L', (int)c->index, DP_FEC_CONFIGURATION, 1);
			dbl_dp_log('T', (int)c->index, 0, 0);
			dbl_sink_synced = dbl_sync_fail == 0;	/* #127: the sink after this enable */
			if (dbl_sync_fail > 0)
				dbl_sync_fail--;
		}
	}
}
static void dbl_push(struct drm_crtc *crtc);
static void dbl_wait_latch(struct drm_crtc *crtc);
static int dbl_commit(struct drm_atomic_state *s, bool nonblock)
{
	int ret = dbl_check(s);

	dbl.commits++;
	dbl.last_allow_modeset = s->allow_modeset;
	dbl.last_legacy_cursor_update = s->legacy_cursor_update;
	for (int i = 0; !ret && i < s->n; i++) {
		struct drm_crtc *c = s->objs[i].obj;

		if (s->objs[i].kind != DBL_CRTC || !dbl.armed[c->index])
			continue;
		if (nonblock)
			ret = -EBUSY;		/* stall_checks */
		else {
			dbl.flip_waits++;
			dbl_wait_latch(c);	/* wait_for_dependencies: the armed flip latches first */
		}
	}
	if (!ret && dbl.commit_error) {
		if (dbl.commit_error_skip) {
			dbl.commit_error_skip--;
		} else {
			ret = dbl.commit_error;
			if (dbl.commit_error_more)
				dbl.commit_error_more--;
			else
				dbl.commit_error = 0;
		}
	}
	if (ret)
		return ret;
	for (int i = 0; i < s->n; i++) {
		struct drm_crtc_state *cs = s->objs[i].new_state;

		if (s->objs[i].kind != DBL_CRTC || !cs->color_mgmt_changed)
			continue;
		dbl.color_commits++;
		dbl.color_allow_modeset = s->allow_modeset;
		dbl.color_nonblock = nonblock;
		dbl.color_lut = cs->gamma_lut;
		dbl.color_planes = 0;
		for (int j = 0; j < s->n; j++)
			dbl.color_planes += s->objs[j].kind == DBL_PLANE;
	}
	dbl_dp_commit(s);
	dbl_swap(s);
	for (int i = 0; i < s->n; i++) {	/* intel_pipe_update_end's intel_vrr_send_push */
		struct drm_crtc *crtc = s->objs[i].obj;

		/* fork edit E-DISP-VRR-PUSH: asked only with vrr.enable, and a held push is not written */
		if (s->objs[i].kind != DBL_CRTC || (crtc->state->vrr_enabled && dbl.push_held && dbl.push_held(crtc)))
			continue;
		dbl_push(crtc);
	}
	if (dbl.after_commit) {
		void (*f)(void) = dbl.after_commit;

		dbl.after_commit = NULL;
		f();
	}
	return 0;
}
/* #126 X3: Linux's DSC debug fields, doubled: the connectors whose intel_dp got force_dsc_en (bit = index). */
static uint32_t dbl_forced_dsc;
/* #128 X5b-3: the connectors whose sink (and source) has DSC (bit = index), and the forced set each commit saw. */
static uint32_t dbl_sink_dsc, dbl_commit_forced;
static inline int drm_atomic_commit(struct drm_atomic_state *s)
{
	dbl.blocking++;
	dbl_commit_forced = dbl_forced_dsc;
	return dbl_commit(s, false);
}
static inline int drm_atomic_nonblocking_commit(struct drm_atomic_state *s)
{ dbl.nonblocking++; return dbl_commit(s, true); }

/* #946: the cursor plane's update_plane, Linux's intel_legacy_cursor_update (intel_cursor.c:781-956) on this double:
 * its slow-path conditions (the committed CRTC state inactive, needing a modeset, joined; a commit on the plane short
 * of hw_done; the plane's crtc, size or fb presence changing) commit through drm_atomic_helper_update_plane (a
 * blocking commit of the plane and its CRTC with legacy_cursor_update; the caller backs off an -EDEADLK); otherwise
 * the plane takes a duplicate state no commit owns (the cursor registers written after vblank evasion). */
static int dbl_cursor_update_plane(struct drm_plane *plane, struct drm_crtc *crtc, struct drm_framebuffer *fb,
				   int crtc_x, int crtc_y, unsigned int crtc_w, unsigned int crtc_h, u32 src_x, u32 src_y,
				   u32 src_w, u32 src_h, struct drm_modeset_acquire_ctx *ctx)
{
	const struct drm_crtc_state *cs = crtc->state;
	struct drm_plane_state *old = plane->state, *st;

	DBL_ASSERT(crtc->mutex.held && plane->mutex.held && plane == crtc->cursor);
	dbl.cursor_updates++;
	if (!cs->active || cs->mode_changed || cs->active_changed || cs->connectors_changed || cs->dbl_joiner ||
	    (old->commit && dbl.plane_commit_pending) || old->crtc != crtc || old->src_w != src_w ||
	    old->src_h != src_h || old->crtc_w != crtc_w || old->crtc_h != crtc_h || !old->fb != !fb) {
		struct drm_atomic_state *s = drm_atomic_state_alloc(crtc->dev);
		struct drm_crtc_state *ncs;
		int ret;

		s->acquire_ctx = ctx;
		st = drm_atomic_get_plane_state(s, plane);
		ret = IS_ERR(st) ? (int)PTR_ERR(st) : 0;
		ncs = ret ? NULL : drm_atomic_get_crtc_state(s, crtc);	/* drm_atomic_set_crtc_for_plane */
		if (!ret && IS_ERR(ncs))
			ret = (int)PTR_ERR(ncs);
		if (!ret) {
			drm_atomic_set_crtc_for_plane(st, crtc);
			drm_atomic_set_fb_for_plane(st, fb);
			st->crtc_x = crtc_x; st->crtc_y = crtc_y; st->crtc_w = crtc_w; st->crtc_h = crtc_h;
			st->src_x = src_x; st->src_y = src_y; st->src_w = src_w; st->src_h = src_h;
			s->legacy_cursor_update = true;
			ret = drm_atomic_commit(s);
		}
		drm_atomic_state_put(s);
		return ret;
	}
	st = malloc(sizeof(*st));
	*st = *old;
	st->commit = NULL;
	if (st->fb)
		drm_framebuffer_get(st->fb);
	drm_atomic_set_fb_for_plane(st, fb);
	st->crtc_x = crtc_x; st->crtc_y = crtc_y; st->crtc_w = crtc_w; st->crtc_h = crtc_h;
	st->src_x = src_x; st->src_y = src_y; st->src_w = src_w; st->src_h = src_h;
	plane->state = st;
	dbl_free_state(DBL_PLANE, old);
	dbl.cursor_fast++;
	return 0;
}
static const struct drm_plane_funcs dbl_cursor_funcs = { .update_plane = dbl_cursor_update_plane };

/* the cut Linux functions (fixture placeholders) */
void drm_crtc_send_vblank_event(struct drm_crtc *crtc, struct drm_pending_vblank_event *e);
void drm_event_cancel_free(struct drm_device *dev, struct drm_pending_event *p);
struct dma_fence *drm_crtc_create_fence(struct drm_crtc *crtc);

/* A vblank on crtc: the counter moves, the armed event is sent under event_lock as the engine does
 * (intel_crtc.c:440 via drm_crtc_send_vblank_event), then the vblank works whose count arrived run. */
static void dbl_latch(struct drm_crtc *crtc)
{
	struct drm_pending_vblank_event *e = dbl.armed[crtc->index];

	if (!e)
		return;
	dbl.armed[crtc->index] = NULL;
	spin_lock(&crtc->dev->event_lock);
	drm_crtc_send_vblank_event(crtc, e);
	spin_unlock(&crtc->dev->event_lock);
}
static ktime_t dbl_vblank_ns(struct drm_crtc *crtc);
static void bsxe_drm_vblank_capture(struct drm_crtc *crtc, struct bsxe_vblank_capture *capture)
{
	DBL_ASSERT((crtc->capture == NULL) != (capture == NULL));
	crtc->capture = capture;
}
static void dbl_frame_start(struct drm_crtc *crtc)
{
	crtc->vbl_count++;
	dbl.frame_started[crtc->index] = dbl.now_ns - 1000;	/* a microsecond before the handler */
	if (!dbl.stamp_needs_ref || crtc->vbl_refs > 0 || dbl.armed[crtc->index])
		crtc->vbl_time = dbl.frame_started[crtc->index] + dbl_vblank_ns(crtc);
	if (bsxe_vblank_capture_open(crtc->capture)) {
		struct bsxe_vblank_source_sample sample = {
			.count = crtc->vbl_count, .ns = crtc->vbl_time, .pipe = crtc->index,
			.source = BSXE_VBL_SCANOUT,
		};
		bsxe_vblank_capture_record(crtc->capture, sample);
	}
	dbl.push_sent[crtc->index] = false;
	if (crtc->cursor && crtc->cursor->state) {	/* the double-buffered cursor registers */
		dbl.cursor_latched_x[crtc->index] = crtc->cursor->state->crtc_x;
		dbl.cursor_latched_y[crtc->index] = crtc->cursor->state->crtc_y;
	}
	if (!dbl.event_held[crtc->index])	/* held: the interrupt thread sends the event later (dbl_latch) */
		dbl_latch(crtc);
	for (struct drm_vblank_work *w = dbl.works; w; w = w->next_dbl) {
		if (w->crtc_dbl != crtc || !w->pending || w->count > crtc->vbl_count)
			continue;
		w->pending = false;
		drm_crtc_vblank_put(crtc);	/* drm_handle_vblank_works drops the work's reference */
		w->running = true;
		w->base.func(&w->base);
		w->running = false;
	}
}
static void dbl_vblank(struct drm_crtc *crtc)
{
	dbl.now_ns += 8333333;
	dbl.abs_now += 8333333 / 2;
	dbl_frame_start(crtc);
}
/* drm_wait_one_vblank: the next vblank of a running pipe, else the 100 ms timeout passes with none. */
static void drm_crtc_wait_one_vblank(struct drm_crtc *crtc)
{
	dbl.vblank_waits++;
	if (dbl.vblank_wait_fn)
		dbl.vblank_wait_fn();
	if (crtc->state->active && !(dbl.vblank_stall_after && dbl.vblank_waits >= dbl.vblank_stall_after))
		dbl_vblank(crtc);
	else
		dbl.now_ns += 100000000;
}
static void dbl_wait_hook(void)
{
	if (dbl.wait_fn) {
		void (*fn)(void) = dbl.wait_fn;

		dbl.wait_fn = NULL;
		fn();
	}
	if (dbl.during_wait == DBL_WAIT_VBLANK)
		for (int i = 0; i < dbl.dev.num_crtcs; i++)
			if (dbl.armed[i])
				dbl_vblank(&dbl.dev.crtcs[i]);
}

/* fill_modes: Linux's probe result for the sink; without an EDID a connected sink lists the no-EDID fallback modes
 * (drm_probe_helper.c:655-685, drm_add_modes_noedid). */
static const struct drm_display_mode dbl_noedid[3] = {
	{ .clock = 65000, .hdisplay = 1024, .hsync_start = 1048, .hsync_end = 1184, .htotal = 1344,
	  .vdisplay = 768, .vsync_start = 771, .vsync_end = 777, .vtotal = 806, .flags = 10, .type = DRM_MODE_TYPE_DRIVER },
	{ .clock = 40000, .hdisplay = 800, .hsync_start = 840, .hsync_end = 968, .htotal = 1056,
	  .vdisplay = 600, .vsync_start = 601, .vsync_end = 605, .vtotal = 628, .flags = 5, .type = DRM_MODE_TYPE_DRIVER },
	{ .clock = 25175, .hdisplay = 640, .hsync_start = 656, .hsync_end = 752, .htotal = 800,
	  .vdisplay = 480, .vsync_start = 490, .vsync_end = 492, .vtotal = 525, .flags = 10, .type = DRM_MODE_TYPE_DRIVER },
};
static bool dbl_link_held(const struct drm_connector *c)
{
	return c->state && c->state->crtc && c->state->crtc->state->active;
}
static int dbl_fill_modes(struct drm_connector *c, uint32_t max_w, uint32_t max_h)
{
	struct dbl_sink *s = c->sink;
	const struct drm_display_mode *src = s->edid_bytes ? s->modes : dbl_noedid;
	int n = s->edid_bytes ? s->n_modes : 3;

	(void)max_w;
	(void)max_h;
	DBL_ASSERT(c->dev->mode_config.mutex.held);
	dbl.probes++;
	INIT_LIST_HEAD(&c->modes);
	c->edid_blob_ptr = NULL;
	c->status = s->connected ? connector_status_connected : connector_status_disconnected;
	if (s->tc_stale && dbl_link_held(c))
		c->status = connector_status_disconnected;	/* intel_tc_port_connected: BIT(tc->mode) */
	else if (s->connected)
		s->tc_stale = false;				/* __intel_tc_port_lock without a link: update_mode */
	/* intel_dp_set_edid (intel_dp.c:5629-5634): display info from the EDID, then the vrr_capable value */
	c->display_info.monitor_range = s->connected ? s->range : (struct drm_monitor_range_info){ 0, 0 };
	c->dbl_props.values[0] = s->connected && s->vrr;
	/* drm_parse_hdr_metadata_block, from drm_edid_connector_update: written only for an EDID with the HDR static
	 * metadata block (a sink with hdr_eotf or hdr_type set) and never cleared, as in the vendored drm_edid.c, so a
	 * later sink without the block leaves the earlier sink's values in place */
	if (c->status == connector_status_connected && (s->hdr_eotf || s->hdr_type)) {
		c->hdr_sink_metadata.hdmi_type1.eotf = s->hdr_eotf;
		c->hdr_sink_metadata.hdmi_type1.metadata_type = s->hdr_type;
		c->hdr_sink_metadata.hdmi_type1.max_cll = s->hdr_max;
		c->hdr_sink_metadata.hdmi_type1.max_fall = s->hdr_fall;
		c->hdr_sink_metadata.hdmi_type1.min_cll = s->hdr_min;
	}
	if (c->status != connector_status_connected) {
		s->sorted_n = 0;	/* Linux prunes a disconnected connector's modes */
		return 0;
	}
	for (int i = 0; i < n; i++)
		s->listed[i] = src[i];
	/* #362, with mode_sort: Linux's probe helper marks the listed modes stale, replaces each in place with the equal
	 * probed mode (drm_probe_helper.c:587, drm_connector_list_update drm_modes.c:1887ff) and sorts the list
	 * (drm_probe_helper.c:701), so a reprobe of the same modes sorts the previous probe's order again */
	for (int i = 0; i < n; i++)
		list_add_tail(&s->listed[dbl.mode_sort && s->sorted_n == n ? s->order[i] : i].head, &c->modes);
	if (dbl.mode_sort) {
		struct drm_display_mode *m;
		int i = 0;

		dbl.mode_sort(&c->modes);
		list_for_each_entry(m, &c->modes, head)
			s->order[i++] = (int)(m - s->listed);
		s->sorted_n = n;
	}
	if (s->edid_bytes) {
		s->blob.length = (size_t)s->edid_bytes;
		s->blob.data = s->edid;
		c->edid_blob_ptr = &s->blob;
	}
	return n;
}
static const struct drm_connector_funcs dbl_connector_funcs = { .fill_modes = dbl_fill_modes };

/* Two CRTCs (pipes A and B) and three connectors: eDP-1 (CRTC A only), DP-1 and DP-2 (either CRTC); dbl_three_pipes
 * adds pipe C for #127 X4. */
static void dbl_setup(void)
{
	struct drm_device *d = &dbl.dev;

	for (struct drm_vblank_work *w = dbl.works; w; w = w->next_dbl)
		w->pending = false;
	memset(&dbl, 0, sizeof(dbl));
	dbl.driver.name = "xe";
	d->driver = &dbl.driver;
	d->mode_config.max_width = 16384;
	d->mode_config.max_height = 16384;
	d->num_crtcs = 2;
	d->num_connectors = 3;
	for (int i = 0; i < DBL_CRTCS; i++) {
		struct drm_crtc *c = &d->crtcs[i];

		c->dev = d;
		c->index = (unsigned)i;
		c->name = i == 0 ? "pipe A" : i == 1 ? "pipe B" : "pipe C";
		c->base.id = 50 + (u32)i;
		c->primary = &d->planes[i];
		c->cursor = &d->cursor_planes[i];
		d->cursor_planes[i].funcs = &dbl_cursor_funcs;
		d->cursor_planes[i].state = calloc(1, sizeof(*d->cursor_planes[i].state));
		c->fence_context = 100 + (u64)i;
		snprintf(c->timeline_name, sizeof(c->timeline_name), "CRTC:%d", c->base.id);
		c->state = calloc(1, sizeof(*c->state));
		c->state->crtc = c;
		d->planes[i].state = calloc(1, sizeof(*d->planes[i].state));
	}
	for (int i = 0; i < DBL_CONNECTORS; i++) {
		struct drm_connector *c = &d->connectors[i];

		c->dev = d;
		c->base.id = 70 + (u32)i;
		c->connector_type = i == 0 ? DRM_MODE_CONNECTOR_eDP : DRM_MODE_CONNECTOR_DisplayPort;
		c->funcs = &dbl_connector_funcs;
		c->state = calloc(1, sizeof(*c->state));
		c->state->connector = c;
		c->possible_encoders = 1u << i;
		c->dbl_registered = i < d->num_connectors;
		c->dbl_port = (uintptr_t)(i ? i : 100);
		c->sink = &dbl.sinks[i];
		c->vrr_capable_property = &dbl.vrr_capable;
		c->colorspace_property = &dbl.vrr_capable;	/* any property object: the bridge tests it for presence */
		c->dbl_props.count = 1;
		c->dbl_props.properties[0] = &dbl.vrr_capable;
		c->base.properties = &c->dbl_props;
		INIT_LIST_HEAD(&c->modes);
		d->encoders[i].possible_crtcs = i == 0 ? 0x1 : 0x3;
	}
	dbl.probe_display = true;
}
/* #127 X4: the Surface's three pipes. Every connector may take any of them, the eDP panel's included: Linux's
 * intel_ddi_init gives each DDI encoder pipe_mask ~0. */
static void dbl_three_pipes(void)
{
	dbl.dev.num_crtcs = 3;
	for (int i = 0; i < DBL_CONNECTORS; i++)
		dbl.dev.encoders[i].possible_crtcs = 0x7;
}

/* bsxe_kms_fb_create's double is in KmsBridgeTests.c, after bsxe_kms_fb.c's format table. */
void bsxe_kms_fb_put(struct drm_framebuffer *fb) { if (fb) drm_framebuffer_put(fb); }
/* E-DISP-FASTSET's note, doubled: Linux's compare is not in the double; a fixture sets the mismatch it would name. */
void bsxe_kms_fastset_note(int on, char *out, uint32_t cap)
{
	dbl.notes += on ? 1 : 0;
	if (!on && out && cap)
		snprintf(out, cap, "lrr=-1/-1/-1 miss=%s", dbl.fastset_miss ? dbl.fastset_miss : "none");
}
struct drm_device *bsxe_kms_drm(void) { return dbl.probe_display ? &dbl.dev : NULL; }
bool bsxe_kms_connector_mst(const struct drm_connector *connector)
{
	return connector && connector->connector_type == DRM_MODE_CONNECTOR_DisplayPort && connector->dbl_mst;
}
bool bsxe_kms_connector_same_port(const struct drm_connector *a, const struct drm_connector *b)
{
	return a && b && a->connector_type == DRM_MODE_CONNECTOR_DisplayPort &&
	       b->connector_type == DRM_MODE_CONNECTOR_DisplayPort && a->dbl_port == b->dbl_port;
}
static uint32_t dbl_backlight_level = 400, dbl_backlight_max = 1000;
/* Linux's link plan, doubled: rate from the mode's clock class, four lanes, CDCLK from the pixel rate; the link rule
 * of X5b-3: 24 bpp, 30 bpp with DSC while some connector is forced (intel_dp.c:2199-2212 with force_dsc_bpc 10). */
void bsxe_kms_plan(struct drm_atomic_state *state, struct drm_crtc *crtc, struct BsxeKmsPlan *out)
{
	const struct drm_crtc_state *cs = drm_atomic_get_new_crtc_state(state, crtc);

	dbl.plans++;
	out->portClockKHz = cs->mode.clock > 400000 ? 540000 : 270000;
	out->lanes = 4;
	out->pipeBpp = dbl_forced_dsc ? 30 : 24;
	out->dsc = dbl_forced_dsc ? 1 : 0;
	out->cdclkKHz = cs->mode.clock > 400000 ? 360000 : 192000;
}
int bsxe_kms_backlight_info(struct drm_connector *connector, struct BsxeKmsBacklight *out)
{
	(void)connector;
	out->level = dbl_backlight_level;
	out->max = dbl_backlight_max;
	out->enabled = 1;
	out->kind = BSXE_KMS_BACKLIGHT_PWM;
	return 0;
}
int bsxe_kms_force_dsc(struct drm_connector *connector, bool on)
{
	for (int i = 0; i < DBL_CONNECTORS; i++)
		if (connector == &dbl.dev.connectors[i] && connector->connector_type == DRM_MODE_CONNECTOR_DisplayPort) {
			if (on)
				dbl_forced_dsc |= 1u << i;
			else
				dbl_forced_dsc &= ~(1u << i);
			return 0;
		}
	return -ENODEV;
}
bool bsxe_kms_sink_dsc(struct drm_connector *connector)
{
	for (int i = 0; i < DBL_CONNECTORS; i++)
		if (connector == &dbl.dev.connectors[i])
			return connector->connector_type == DRM_MODE_CONNECTOR_DisplayPort && (dbl_sink_dsc & (1u << i));
	return false;
}
/* Models bsxe_kms_joined_pipes for both SST and MST: modes above joiner_khz require two pipes. The production bridge
 * then asks the atomic double to admit that consecutive pair, with each CRTC index representing its hardware pipe. */
int bsxe_kms_joined_pipes(struct drm_connector *connector, const struct drm_display_mode *mode)
{
	dbl.joined_queries++;
	if (dbl.probe_fn) {
		void (*fn)(void) = dbl.probe_fn;

		dbl.probe_fn = NULL;
		fn();
	}
	return connector->connector_type == DRM_MODE_CONNECTOR_DisplayPort && dbl.joiner_khz &&
	       mode->clock > dbl.joiner_khz ? 2 : 1;
}
#include "bsxe_kms_internal.h"
/* #839: Linux's intel_vrr_compute_config on the committed state: nothing on a sink that is not capable or on joined
 * pipes without vrr_enabled (#968 VRR12, fork edit E-DISP-VRR-JOINER: joined pipes compute under vrr_enabled);
 * vmin from the sink's maximum, vmax from its minimum or the bridge's floor (E-DISP-VRR-FLOOR) as the check that last
 * recomputed the pipe read it, enable with
 * vrr_enabled. */
void bsxe_kms_vrr_state(struct drm_crtc *crtc, struct bsxe_kms_vrr_state *out)
{
	const struct drm_crtc_state *cs = crtc->state;
	const struct drm_display_mode *m = &cs->mode;
	const struct drm_monitor_range_info *range = NULL;
	int floor = 0, lo, i, vmin, vmax;

	memset(out, 0, sizeof(*out));
	for (i = 0; i < DBL_CONNECTORS; i++)
		if (dbl.dev.connectors[i].state && dbl.dev.connectors[i].state->crtc == crtc && dbl.sinks[i].vrr) {
			range = &dbl.dev.connectors[i].display_info.monitor_range;
			floor = cs->dbl_vrr_floor;	/* the floor of the commit that computed vrr.* */
		}
	if (!cs->enable || (__builtin_popcount(cs->dbl_joiner) > 1 && !cs->vrr_enabled) || !range || !range->max_vfreq ||
	    !m->htotal)
		return;
	lo = floor > range->min_vfreq ? floor : range->min_vfreq;
	vmin = (int)(((uint64_t)m->clock * 1000 + (uint64_t)m->htotal * range->max_vfreq - 1) /
		     ((uint64_t)m->htotal * range->max_vfreq));
	vmax = (int)((uint64_t)m->clock * 1000 / ((uint64_t)m->htotal * (uint32_t)lo));
	vmin = vmin > m->vtotal ? vmin : m->vtotal;
	vmax = vmax > m->vtotal ? vmax : m->vtotal;
	if (vmin >= vmax)
		return;
	out->enable = cs->vrr_enabled;
	out->vmin = (uint32_t)vmin - 1;
	out->vmax = (uint32_t)vmax;
	out->flipline = (uint32_t)vmin;
	out->guardband = (uint32_t)vmin > m->vdisplay ? (uint32_t)vmin - m->vdisplay : 0;	/* intel_vrr.c:257 */
}
/* #967: Linux's intel_vrr_send_push: TRANS_PUSH's send bit, nothing unless crtc_state->vrr.enable. */
static void dbl_push(struct drm_crtc *crtc)
{
	struct bsxe_kms_vrr_state v;

	bsxe_kms_vrr_state(crtc, &v);
	if (!v.enable)
		return;
	dbl.pushes++;
	dbl.push_sent[crtc->index] = true;
}
/* DRM's vblank timestamp is the vblank's end (drm_vblank.c:786-797). With VRR on that is the guardband after the frame
 * start the handler runs at, so the timestamp is ahead of the clock for that long (#976). */
static ktime_t dbl_vblank_ns(struct drm_crtc *crtc)
{
	const struct drm_display_mode *m = &crtc->state->mode;
	struct bsxe_kms_vrr_state v;

	bsxe_kms_vrr_state(crtc, &v);
	return v.enable && m->clock > 0 ? (ktime_t)((uint64_t)v.guardband * m->htotal * 1000000ull / (uint64_t)m->clock) : 0;
}
void bsxe_kms_vrr_push(struct drm_crtc *crtc)
{
	DBL_ASSERT(crtc->mutex.held);
	dbl_push(crtc);
}
/* #967: when the CRTC's next frame starts, as the transcoder's VRR timing generator decides it. With vrr.enable the
 * frame that began at the last vblank ends vmax lines later, or with a push sent at its flipline, at once when the
 * flipline has passed; without VRR it ends at the mode's vtotal. */
static ktime_t dbl_frame_at(struct drm_crtc *crtc)
{
	const struct drm_display_mode *m = &crtc->state->mode;
	struct bsxe_kms_vrr_state v;
	uint64_t lines;
	ktime_t at;

	bsxe_kms_vrr_state(crtc, &v);
	lines = !v.enable ? (uint64_t)m->vtotal : dbl.push_sent[crtc->index] ? v.flipline : v.vmax;
	at = dbl.frame_started[crtc->index] + (ktime_t)(lines * (uint64_t)m->htotal * 1000000ull / (uint64_t)m->clock);
	return at > dbl.now_ns ? at : dbl.now_ns;
}
/* #989: drm_vblank_enable's stamp (drm_update_vblank_count outside the interrupt: the scanout position's vblank end).
 * In the active lines that is this frame's; in the vblank it is the end of a vblank that runs to vmax
 * (intel_vblank.c:528-535), ahead of the clock. */
static void dbl_vblank_enabled(struct drm_crtc *crtc)
{
	const struct drm_display_mode *m = &crtc->state->mode;
	const ktime_t started = dbl.frame_started[crtc->index], guard = dbl_vblank_ns(crtc);
	struct bsxe_kms_vrr_state v;
	ktime_t active;

	bsxe_kms_vrr_state(crtc, &v);
	if (!v.enable || m->clock <= 0)
		return;
	active = started + (ktime_t)((uint64_t)v.flipline * m->htotal * 1000000ull / (uint64_t)m->clock);
	crtc->vbl_time = dbl.now_ns >= started + guard && dbl.now_ns < active ? started + guard :
			 started + (ktime_t)((uint64_t)v.vmax * m->htotal * 1000000ull / (uint64_t)m->clock) + guard;
}
/* That frame start: the clocks move to it, the cursor registers latch, the armed flip completes. Returns the ns it
 * was away. */
static uint64_t dbl_frame(struct drm_crtc *crtc)
{
	const uint64_t wait = (uint64_t)(dbl_frame_at(crtc) - dbl.now_ns);

	dbl.now_ns += (ktime_t)wait + 1000;
	dbl.abs_now += (wait + 1000) / 2;
	dbl_frame_start(crtc);
	return wait;
}
/* A blocking commit's wait for the CRTC's armed flip (drm_atomic_helper_wait_for_dependencies). With VRR on the
 * flip latches when its frame ends, so the clocks run to that end: the flipline or at once after a push, vmax when
 * nobody pushed. Without VRR the latch is delivered where the clocks stand, as before VRR was modelled. */
static void dbl_wait_latch(struct drm_crtc *crtc)
{
	struct bsxe_kms_vrr_state v;

	bsxe_kms_vrr_state(crtc, &v);
	if (v.enable && !dbl.event_held[crtc->index])
		dbl_frame(crtc);
	else
		dbl_latch(crtc);
}
uint32_t bsxe_kms_crtc_pipes(struct drm_crtc *crtc, uint32_t *pipe_mask)
{
	uint32_t pipes = crtc->state->enable && crtc->state->dbl_joiner ? crtc->state->dbl_joiner : drm_crtc_mask(crtc);

	if (pipe_mask)
		*pipe_mask = pipes;
	return pipes;
}
uint32_t bsxe_kms_joined_crtcs(struct drm_crtc *crtc, int pipes)
{
	return (int)crtc->index + pipes <= crtc->dev->num_crtcs ? ((1u << pipes) - 1) << crtc->index : 0;
}
uint32_t bsxe_kms_plan_joiner(struct drm_atomic_state *state, struct drm_crtc *crtc)
{
	const struct drm_crtc_state *cs = drm_atomic_get_new_crtc_state(state, crtc);

	return cs ? cs->dbl_joiner : 0;
}
int bsxe_kms_crtc_pipe(struct drm_crtc *crtc) { return (int)crtc->index; }
/* #127 X4: bsxe_kms_fb.c's FEC and AUX facts, doubled on dbl_dp_ops. */
bool bsxe_kms_plan_fec(struct drm_atomic_state *state, struct drm_crtc *crtc)
{
	const struct drm_crtc_state *cs = drm_atomic_get_new_crtc_state(state, crtc);

	return cs && cs->dbl_fec;
}
struct drm_dp_aux {
	int conn;
};
static struct drm_dp_aux dbl_aux[DBL_CONNECTORS];
struct drm_dp_aux *bsxe_kms_dp_aux(struct drm_connector *connector)
{
	for (int i = 0; i < DBL_CONNECTORS; i++)
		if (connector == &dbl.dev.connectors[i] && connector->connector_type == DRM_MODE_CONNECTOR_DisplayPort) {
			dbl_aux[i].conn = i;
			return &dbl_aux[i];
		}
	return NULL;
}
static int drm_dp_dpcd_writeb(struct drm_dp_aux *aux, unsigned int offset, u8 value)
{
	if (offset == DP_SET_POWER && dbl_dpcd_fail > 0) {	/* a sink still waking misses AUX until it is up */
		dbl_dpcd_fail--;
		dbl_dp_log('F', aux->conn, offset, value);
		return -ETIMEDOUT;
	}
	dbl_dp_log('W', aux->conn, offset, value);
	return 1;
}
#define DP_RECEIVE_PORT_0_STATUS 0x1
/* #127: bsxe_kms_fb.c's read, on the sink model above; 'R' logs it (val = 0x205). */
int bsxe_kms_dp_sync_status(struct drm_connector *connector, uint8_t st[4], bool *link_ok)
{
	struct drm_dp_aux *aux = bsxe_kms_dp_aux(connector);

	if (!aux || dbl_sink_untrained)
		return 1;
	if (dbl_sink_read_fail) {
		dbl_dp_log('R', aux->conn, 0x202, ~0u);
		return -ETIMEDOUT;
	}
	st[0] = dbl_sink_link_lost ? 0x71 : 0x77;
	st[1] = 0x77;
	st[2] = 0x01;
	st[3] = dbl_sink_synced ? 0x05 : 0x00;
	*link_ok = !dbl_sink_link_lost;
	dbl_dp_log('R', aux->conn, 0x202, st[3]);
	return 0;
}
void bsxe_kms_dp_check_link(struct drm_connector *connector)
{
	struct drm_dp_aux *aux = bsxe_kms_dp_aux(connector);

	if (aux)
		dbl_dp_log('K', aux->conn, 0x202, 0);
}
int bsxe_kms_dp_caps_init(struct drm_connector *connector)
{
	struct drm_dp_aux *aux = bsxe_kms_dp_aux(connector);

	if (!aux)
		return -ENODEV;
	dbl_dp_log('C', aux->conn, 0, 0);
	return 1;
}
/* The sleeper wakes at max; time and the mach clock (abs = ns / 2) advance together. */
static void usleep_range(unsigned long min, unsigned long max)
{
	(void)min;
	dbl.sleeps++;
	dbl.now_ns += (ktime_t)max * 1000;
	dbl.abs_now += (u64)max * 1000 / 2;
}
static void msleep(unsigned int ms)
{
	dbl.now_ns += (ktime_t)ms * 1000000;
	dbl_dp_log('S', -1, 0, ms);
}
/* #107 ext2b: the port's TCSS_DDI_STATUS as the test sets it per slot (HPD live ALT bit 0). */
static uint32_t dbl_tcss[DBL_CONNECTORS] = { ~0u, 0x5, 0x5 };
uint32_t bsxe_kms_tc_status(struct drm_connector *connector)
{
	for (int i = 0; i < DBL_CONNECTORS; i++)
		if (connector == &dbl.dev.connectors[i])
			return dbl_tcss[i];
	return ~0u;
}
/* #650: no HPD interrupt record in the double (the readout only). */
uint32_t bsxe_kms_hpd_irqs(struct drm_connector *connector, long *ago_ms, bool *long_pulse)
{
	(void)connector;
	*ago_ms = -1;
	*long_pulse = false;
	return 0;
}
bool bsxe_kms_tc_stale(struct drm_connector *connector)
{
	return (connector->sink->connected || connector->sink->hpd_live) && connector->sink->tc_stale &&
	       dbl_link_held(connector);
}
/* glue/xe/bsxe_kms_fb.c's two HDR10 sink facts, from the double's sink */
bool bsxe_kms_vsc_colorimetry(struct drm_connector *connector)
{
	return connector->connector_type == DRM_MODE_CONNECTOR_DisplayPort && connector->sink->vsc_colorimetry;
}
bool bsxe_kms_connector_has_hdr_metadata(const struct drm_connector *connector)
{
	return !connector->sink->no_hdr_property;
}
/* #128 X6e: the GMP writes the bridge asks for (the Linux side runs in tests/kms/sdp/SdpWrite.c): refused as the
 * glue refuses them when the CRTC is not active on the connector. */
static int dbl_sdp_writes, dbl_sdp_clears, dbl_sdp_refused;
static struct drm_crtc *dbl_sdp_crtc;
static uint8_t dbl_sdp_packet[BSXE_KMS_SDP_BYTES];
int bsxe_kms_sdp_write(struct drm_connector *connector, struct drm_crtc *crtc, const uint8_t *packet)
{
	if (!crtc || !crtc->state->active || connector->state->crtc != crtc) {
		dbl_sdp_refused++;
		return -ENODEV;
	}
	dbl_sdp_crtc = crtc;
	if (!packet) {
		dbl_sdp_clears++;
		return 0;
	}
	memcpy(dbl_sdp_packet, packet, BSXE_KMS_SDP_BYTES);
	dbl_sdp_writes++;
	return 0;
}
/* #604: Linux's readout runs in tests/kms/gamma/GammaLut.c; here it reads back the CRTC's committed table. */
static int dbl_gamma_reads;
int bsxe_display_gamma_read(struct drm_crtc *crtc, uint32_t *mode, uint32_t *lut_read, uint16_t lut[3][3])
{
	static const int pick[3] = { 0, 511, 1023 };
	const struct drm_property_blob *b = crtc->state->gamma_lut;

	dbl_gamma_reads++;
	*mode = b ? 0x80000001u : 0;	/* POST_CSC_GAMMA_ENABLE | GAMMA_MODE_MODE_10BIT, as icl_gamma_mode gives it */
	*lut_read = b != NULL;
	for (int i = 0; b && i < 3; i++) {
		const struct drm_color_lut *l = b->data;

		lut[0][i] = l[pick[i]].red;
		lut[1][i] = l[pick[i]].green;
		lut[2][i] = l[pick[i]].blue;
	}
	return 1;
}
int bsxe_kms_backlight(struct drm_connector *connector, uint32_t set, uint32_t *level, uint32_t *max)
{
	(void)connector;
	if (set)
		dbl_backlight_level = *level * dbl_backlight_max / *max;
	*level = dbl_backlight_level;
	*max = dbl_backlight_max;
	return 0;
}

#endif
