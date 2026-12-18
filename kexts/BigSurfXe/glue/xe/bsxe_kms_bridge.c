// SPDX-License-Identifier: MIT
/*
 * This KMS bridge presents four stable macOS framebuffer slots over Linux DRM connectors. Slot 0 owns eDP;
 * slots 1..3 form a pool for physical DisplayPort connectors and dynamic MST stream connectors. A drm_client
 * receives xe hotplug events. Framebuffers in drivers/Display bind a slot through bsxeKmsBind and drive it through
 * struct BsxeKmsHeadOps. Each operation builds an atomic state with the public DRM setters; the bridge does not use
 * fbdev or drm_client_modeset commits.
 *
 * Operations run on the caller's thread under the head mutex and DRM acquire context. Hotplug reconciliation runs
 * on the client's hotplug work thread under the bridge hotplug lock and the affected head mutexes. Flip completion
 * runs from xe interrupt context under event_lock and the fence lock; vblank completion runs on the CRTC vblank
 * worker. Lock order is bsxe_kms_lock, DRM clientlist_mutex, bsxe_kms_hp_lock, head mutex, then DRM modeset locks.
 * Framebuffer callbacks run without a head mutex. One device exists per boot, so the bridge records are static.
 *
 * This file uses DRM core calls only; bsxe_kms_fb.c owns xe/i915-specific framebuffer import and display helpers.
 * KmsBridgeTests.c compiles the complete production bridge against a DRM double.
 *
 * A CRTC inherited lit from firmware is claimed by one blocking commit when its head binds. Linux's first client
 * commit on an inherited CRTC recomputes the pipe in intel_display.c. Flips use allow_modeset=false, matching a
 * compositor page flip and the refusal in drm_atomic.c. bsxe_kms_initial_match permits the inherited plane's alias
 * binding, check requests run drm_atomic_check_only, and a link that remains BAD after one recommit emits `dead`.
 */
#include <linux/delay.h>
#include <linux/dma-fence.h>
#include <linux/err.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#include <drm/display/drm_dp_helper.h>
#include <drm/drm_atomic.h>
#include <drm/drm_atomic_uapi.h>
#include <drm/drm_client.h>
#include <drm/drm_connector.h>
#include <drm/drm_crtc.h>
#include <drm/drm_drv.h>
#include <drm/drm_encoder.h>
#include <drm/drm_file.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_mode_config.h>
#include <drm/drm_modes.h>
#include <drm/drm_modeset_lock.h>
#include <drm/drm_plane.h>
#include <drm/drm_property.h>
#include <drm/drm_vblank.h>
#include "bsxe_vblank_capture.h"
#include "bsxe_display.h"
#include <drm/drm_vblank_work.h>

#include "bsxe_kms.h"
#include "bsxe_kms_internal.h"

struct dma_fence *drm_crtc_create_fence(struct drm_crtc *crtc);	/* drm_crtc_internal.h; drm_crtc.c:184 */
uint64_t mach_absolute_time(void);
int bsxe_port_ready(void);					/* bsxe_boost.h: stage 1's SX_SYSINITs have run */
void bsxe_log_v1(const char *ev, int rc, const char *pairs);	/* bsxe_hooks.h: the kext's log ring */
void nanoseconds_to_absolutetime(uint64_t nanoseconds, uint64_t *result);
void absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *result);

#define BSXE_KMS_SKIP_FLAGS	(DRM_MODE_FLAG_INTERLACE | DRM_MODE_FLAG_DBLSCAN | DRM_MODE_FLAG_3D_MASK)

/* #604: the head's post-CSC gamma table (contract version 6), under the head mutex. */
struct bsxe_kms_gamma {
	bool used;				/* the framebuffer called gamma since the bridge started */
	bool pending;				/* blob not committed yet: bsxe_kms_gamma_fn commits it */
	struct drm_property_blob *blob;		/* drm_color_lut[BSXE_KMS_GAMMA_ENTRIES] (reference), NULL: off */
	uint32_t sets, commits, failures;
	int32_t ret;				/* the last colour commit's result */
	uint16_t want[3][3];			/* entries 0, 511, 1023 of red, green, blue of blob (0 when off) */
	struct delayed_work work;
};

struct bsxe_kms_head {
	uint32_t slot;
	struct drm_connector *connector;	/* reference; NULL when the device has no connector for this slot */
	struct mutex lock;			/* serializes connector replacement, use and the rest of this head */
	bool connector_changed;		/* replacement invalidates the snapshot even when the new sink facts match */
	bool bound;
	struct BsxeKmsEvents events;
	struct BsxeKmsSnapshot snap;		/* newest; the current-mode flag is added by the snapshot op */
	struct drm_display_mode modes[BSXE_KMS_MAX_MODES];	/* snap.modes as KMS modes */
	struct drm_crtc *crtc;			/* the head's CRTC while lit */
	struct drm_display_mode mode;		/* its mode */
	struct drm_framebuffer *buffer;		/* the head buffer of the current mode (reference), or NULL */
	void *memory;				/* #121 B2: the bind's or setMode's memory buffer was made from, or NULL */
	uint64_t pitch;
	uint32_t format;			/* #128 X5b-1: buffer's contract format (BSXE_KMS_FORMAT_*), 0 without one */
	/* #1043: buffer is a scaled source (setModeSource): its size in pixels, which the primary plane scales to
	 * the mode. Both 0 while buffer has the mode's active size. Written with buffer. */
	uint32_t src_w, src_h;
	uint32_t version;			/* the bound framebuffer's contract version (1..BSXE_KMS_VERSION) */
	bool deep;				/* #128 X5b-1: a version-5 bind's `deep` (the head offers a depth above 8 bits) */
	uint32_t deep_forced;			/* #128 X5b-3: commits and checks the bridge ran with DSC forced */
	bool bpp_valid;				/* #128 X5b-3: mode_bpp holds bpp_epoch's planned pipe depths */
	uint32_t bpp_epoch;
	uint8_t mode_bpp[BSXE_KMS_MAX_MODES];
	bool claimed;				/* the bridge committed this head's CRTC (no inherited state left) */
	bool recovering;			/* the one link-status recommit ran; BAD again on the same mode is dead */
	bool dead;				/* `dead` raised; cleared by the next successful modeset */
	uint32_t lrr_modes;			/* #121 B1: listed modes derived from the highest rate (snap's probe) */
	bool has_default;			/* #120: default_mode holds the mode the claim or the relight lit */
	struct drm_display_mode default_mode;	/* the snapshot op flags it BSXE_KMS_MODE_FLAG_DEFAULT while listed */
	bool power_off;				/* #45: the framebuffer asked for DPMS off (crtc_state->active false) and
						 * no power on since; a modeset keeps the CRTC inactive meanwhile. Head
						 * mutex; read without it by bsxe_kms_dpms_off. Cleared at unbind. */
	void (*dead_fn)(void *ctx, int32_t reason);	/* version-2 bind's `dead`, copied with events */
	bool absent;				/* #107 ext2: lit, and the sink reads disconnected since absent_since */
	ktime_t absent_since;
	uint32_t hold_retries;			/* #107 ext2b: passes of the hold so far (one per BSXE_KMS_HOLD_RETRY_MS) */
	uint32_t hold_tcss;			/* #650: the port's TCSS_DDI_STATUS at the hold's newest pass */
	bool tc_empty;				/* #650: every pass since tc_empty_since read the port with no partner */
	ktime_t tc_empty_since;
	bool hold_off;				/* #107 ext3: the hold made the CRTC inactive to release the Type-C link;
						 * bsxe_kms_hold_relight, a modeset, a power request or off ends it.
						 * Head mutex; read without it by bsxe_kms_dpms_off. */
	bool fail_wake;				/* #290: the next power-on request fails as a refused commit would
						 * (-ETIMEDOUT, nothing committed), once. Head mutex. */
	bool standby_off;			/* The runtime standby made the CRTC inactive, or still owes the relight
						 * of one it turned off (bsxe_kms_standby_enter/_exit). While the hold is
						 * unbroken power_off is set too, so every op treats the head as after a
						 * framebuffer DPMS off. A framebuffer power request, a lighting mode set,
						 * a disable or the unbind ends the hold. Head mutex. */
	bool standby_first;			/* slot 0's next flip is its first after a standby exit relit it (head
						 * mutex) */
	bool standby_ram;			/* During this standby hold a flip without a pin was refused for the dark
						 * CRTC: the head buffer holds a newer frame than the plane's framebuffer
						 * (bsxe_kms_standby_frame). Cleared by bsxe_kms_standby_enter's off and by
						 * the relight. Head mutex. */

	/* the flip in flight: set by flip() before its commit, ended by the event's fence */
	spinlock_t flip_lock;
	bool armed;
	ktime_t flip_latch;			/* #967: the newest flip's event timestamp (flip_lock) */
	ktime_t previous_flip_latch;		/* #989: distinguish an isolated primary flip from an active sequence */
	uint32_t flip_sequence, last_latch_sequence, sequenced_latches, out_of_order_latches; /* #963: flip_lock */
	/* #989 (flip_lock): BigSurfAccel's word that a WindowServer transaction which will flip this head has begun
	 * (bsxe_kms_transaction). seen: one came since the bind; open: none of the head's flips was armed since
	 * `begun` and no pointer move found it past its deadline. */
	struct {
		bool bound, seen, open;
		uint32_t hints;
		ktime_t begun;
	} tx;
	void (*done)(void *ctx, uint64_t tick);
	void *done_ctx;
	struct dma_fence_cb flip_cb;
	wait_queue_head_t flip_wq;
	struct bsxe_kms_flip_record flips;	/* where the flips' time went (head mutex) */
	uint64_t last_tick;			/* #705: the newest committed flip's entry in mach_absolute_time units, 0
						 * before any (head mutex) */
	struct bsxe_kms_mode_record modesets;	/* the setMode calls (head mutex) */

	/* vblank: vbl_lock guards vbl_on, vbl_armed (our drm_crtc_vblank_get is held), vbl_crtc and events' copy */
	spinlock_t vbl_lock;
	bool vbl_on, vbl_armed;
	struct drm_crtc *phase_crtc;		/* #989: passive native timestamp capture (head mutex) */
	struct drm_crtc *vbl_crtc;		/* the head's CRTC while lit and vbl_work belongs to it */
	struct drm_crtc *vbl_work_crtc;		/* the CRTC vbl_work was initialised for */
	struct drm_vblank_work vbl_work;

	struct bsxe_kms_join_record join;	/* #127 X4 (head mutex; the snapshot part with snap) */
	/* #650 X8b, with bigsurf-ext-joiner (head mutex; read without it by the other heads' probes): */
	bool present;				/* the newest pass's detect read the sink connected */
	bool declined;				/* the framebuffer disabled the head with its sink present, or said it
						 * does not want the unlit head (reclaim, want 0); the next light, a
						 * reclaim with want 1 or the sink going away ends it */
	bool waiting;				/* present, held unreported: every CRTC it could take is a joiner
						 * secondary of another head (bsxe_kms_join_blocked) */
	bool wait_expired;			/* the wait passed BSXE_KMS_JOIN_WAIT_MS (counted once) */
	ktime_t wait_since;
	/* #650: the joined mode the head ran when another head took its pipe, and the mode WindowServer then set
	 * (bsxe_kms_join_back); back_armed ends at the return, a second mode change, off and bind */
	bool back_armed, back_forced;
	struct drm_display_mode back_mode, back_forced_mode;
	struct bsxe_kms_fec_warm_record fec_warm;	/* #127 X4: bigsurf-fec-warm (head mutex) */
	struct bsxe_kms_sdp_record sdp;		/* #128 X6e: the EDR SDP the framebuffer gave (head mutex) */
	struct bsxe_kms_gamma gamma;		/* #604 */
	/* HDR10 (contract version 11), head mutex. on: the head's modesets carry Colorspace BT2020_RGB and `blob`;
	 * blob (reference) is non-NULL exactly while on. sent: what the newest committed modeset of the head carried,
	 * which differs from `on` only after an unbind forgot the state while the pipe went on signalling it. */
	struct {
		bool on, sent;
		struct drm_property_blob *blob;	/* struct hdr_output_metadata */
		uint32_t changes, refused;	/* setModes that changed the state; HDR10 indexes refused */
		struct hdr_output_metadata meta;	/* blob's contents (zero before the first) */
	} hdr;
	/* The sink's HDR10 facts as BSXE_KMS_HDR_SINK_*, one word: written by bsxe_kms_probe under mode_config.mutex
	 * (Linux's EDID parse runs there), read under the head mutex with READ_ONCE. */
	uint32_t hdr_sink;
	/* #761: head-owned immutable image; DRM plane states hold their own refs. Head mutex. */
	struct {
		struct drm_framebuffer *fb;
		struct bsxe_kms_cursor_record record;
		uint64_t times[BSXE_KMS_CURSOR_TIMES];	/* #118/#123: standalone cursor commit ticks, newest ring */
		uint64_t times_written;
		bool used;
		/* #967: a move left to WindowServer's flips: its registers are written, no push was sent */
		bool owed;
		ktime_t moved;			/* the newest such move's write */
		struct delayed_work push;	/* the push when the flips stopped before one latched it */
		/* #989: the owed move waits for an announced transaction's flip (tx_owed) or for the look shortly
		 * before `flipline`, the end of the shortest frame it was written in (0: not that); `fine` runs the
		 * look. vbl: the CRTC whose vblank interrupt the bridge holds on so that each frame start is stamped,
		 * from a move (`seen`, the newest) until the pointer rests (`idle`). */
		bool tx_owed;
		ktime_t flipline;
		void *fine;
		struct drm_crtc *vbl;
		ktime_t seen;
		struct delayed_work idle;
	} cursor;
	struct bsxe_kms_sync_record sync;	/* #127: the in-sync check after an enable (head mutex) */
	bool sync_spent;			/* #127: the check's one retrain for the current enable ran */
	struct delayed_work sync_work;
	bool pm_off;				/* #684: a power-off arrived while suspended; committed at the resume
						 * (head mutex) */
	bool pm_waited;				/* #684: the op holding the head mutex waited for the resume (head
						 * mutex) */
	bool pm_first;				/* #684: slot 0's next flip is its first after a resume (head mutex) */
	struct bsxe_kms_vrr_record vrr;		/* #839 (head mutex; floor_hz read without it by the fork edit) */
	uint32_t vrr_floor_done;		/* #839: the floor of the last commit that left vrr_enabled on (head
						 * mutex) */
	/* The push of a flip on the VRR twin that asks for a latch later than a push sent with its commit would give
	 * (bsxe_kms_present, bsxe_kms_hold_ask). flip_lock guards all but `fine`:
	 *   NONE  -> ASKED  the flip op, before it queues the commit;
	 *   ASKED -> KEPT   that commit's intel_vrr_send_push (bsxe_kms_push_held), which then writes no push;
	 *   KEPT  -> NONE   whoever sends the push: hold.fine's call, or an op that is about to wait for the flip under
	 *                   the head mutex (bsxe_kms_hold_push_now: a blocking commit, a joined CRTC's pointer
	 *                   move, the next flip); also the flip's latch, when the frame ended at vmax first;
	 *   ASKED -> NONE   hold.fine's call that ran before the commit reached its push, another commit's push on the
	 *                   CRTC, a blocking commit, a commit that failed. The flip's commit then pushes itself.
	 * So the registers a commit armed always get a push or the frame's end at vmax.
	 * seq counts the asks: a timer call that waited for its locks sends only while seq is the one it started with.
	 * at: when the timer's push is due (mach units); 0: this flip has no timer push (its aim is the frame's end at
	 * vmax). until: the vmax vblank start of the frame the ask was made in (mach units); a commit that reaches its
	 * push later is in another frame and pushes itself.
	 * kept, timed: pushes left by a commit, and pushes the timer sent. fine: the timer (bsxe_kms_fine_alloc),
	 * allocated at the head's first bind and kept for the kext's life; null (no memory): no push is ever kept. */
	struct {
		uint32_t state;			/* BSXE_KMS_HOLD_* */
		uint32_t seq;
		uint64_t at, until;
		uint32_t kept, timed;
		void *fine;
	} hold;
};
enum { BSXE_KMS_HOLD_NONE, BSXE_KMS_HOLD_ASKED, BSXE_KMS_HOLD_KEPT };

static struct {
	struct drm_device *drm;
	struct drm_client_dev client;
	bool started, gone;
	struct bsxe_kms_head heads[BSXE_KMS_SLOTS];
	struct bsxe_kms_claim_record claim;	/* the last claim commit, for the display report */
	struct bsxe_kms_flip_sample samples[BSXE_KMS_FLIP_SAMPLES];	/* slot 0, heads[0] mutex */
	uint64_t sampled;			/* samples written; the next goes to sampled % BSXE_KMS_FLIP_SAMPLES */
	uint32_t ext_max_khz;			/* #107: modes of slots 1..3 above this pixel clock are not offered; 0 all */
	uint32_t ext_dsc;			/* #126 X3: bigsurf-ext-dsc, DSC forced on slots 1..3 */
	uint32_t ext_joiner;			/* #127 X4: bigsurf-ext-joiner, joined modes on slots 1..3 */
	uint32_t cursor_atomic;			/* #946: bigsurf-xe-cursor-legacy=0, motion as an atomic commit */
	uint32_t fec_warm, fec_warm_ms;		/* #127 X4: bigsurf-fec-warm, bigsurf-fec-warm-ms */
	uint32_t sync_read_only;		/* #127: bigsurf-sync-retrain=0, the in-sync check reads only */
	uint32_t claim_hz;			/* #120: the refresh the claim wants; 0 the highest at the adopted size */
	uint32_t no_lrr;			/* #121 B1: bigsurf-xe-display-lrr=0, the panel's own lower-rate timings */
	uint32_t vrr_offer, vrr_f2;		/* #838 bigsurf-vrr; #839 bigsurf-xe-display-vrr (slot mask) */
	char why[224];				/* #121 B2b: the last noted check or rate commit (bsxe_kms_note_lock) */
	struct delayed_work recheck;		/* #107 ext2: the pass again when a held disconnect's window ends */
	struct delayed_work join_wait;		/* #650 X8b: marks a head's wait for a pipe expired */
	/* #684 H2.3: set by bsxe_kms_pm_suspend, cleared by bsxe_kms_pm_resume (written under bsxe_kms_pm_lock, read
	 * without it); ops wait on pm_wq while it is set */
	bool pm_suspended;
	wait_queue_head_t pm_wq;
	struct bsxe_kms_pm_record pm;		/* bsxe_kms_pm_lock */
	ktime_t pm_resumed;			/* the last resume's end, for pm.first_flip_us (bsxe_kms_pm_lock) */
	struct bsxe_kms_standby_record standby;	/* bsxe_kms_pm_lock */
	ktime_t standby_lit;			/* slot 0's last relight by the standby's exit or by a display wake,
						 * for standby.first_flip_us (bsxe_kms_pm_lock) */
	struct bsxe_kms_sleep_record sleep;	/* bsxe_kms_pm_lock */
	void (*sleep_watch)(uint32_t asleep);	/* atomic store (bsxe_kms_sleep_watch); read and called under bsxe_kms_pm_lock */
} bsxe_kms;

static DEFINE_MUTEX(bsxe_kms_lock);	/* start, bind, unbind */
static DEFINE_MUTEX(bsxe_kms_hp_lock);	/* one hotplug pass, bind's and unbind's event registration */
static DEFINE_MUTEX(bsxe_kms_note_lock);	/* #121 B2b: one noted atomic request at a time, and bsxe_kms.why */
/* #559: one head's CRTC choice and its commit at a time. Each head lights under its own mutex; without this, two heads
 * lighting at once read the same free CRTC (bsxe_kms_free_crtcs reads the other heads' crtc) and the second commit
 * puts two connectors on one pipe, which Linux refuses (drm_atomic_add_affected_connectors adds the first connector,
 * intel_atomic_check's encoder cloning check fails). A Linux compositor picks the CRTCs of all its outputs in one
 * place; this lock makes bsxe_kms_light that place. Order: head mutex -> this -> bsxe_kms_note_lock, DRM's locks. */
static DEFINE_MUTEX(bsxe_kms_crtc_lock);
static DEFINE_MUTEX(bsxe_kms_sample_lock); /* the sampler drops its DRM pointers before client unregister returns */
static DEFINE_MUTEX(bsxe_kms_pm_lock);	/* #684: pm_suspended's writes and the pm record; taken last, held briefly */

static void bsxe_kms_map_slots(struct drm_device *dev);

/* ---------------------------------------------------------------------------------------------- time */

static uint64_t bsxe_kms_tick(ktime_t timestamp)
{
	const int64_t ns = ktime_to_ns(timestamp);
	uint64_t absolute = 0;

	/* LinuxKPI monotonic time is Mach absolute time expressed in nanoseconds.
	 * Scanout can project the vblank end ahead of the IRQ dispatch clock. */
	if (ns > 0)
		nanoseconds_to_absolutetime((uint64_t)ns, &absolute);
	return absolute;
}

/* Two frame periods of the head's mode, the bound for a flip waiting on the one in flight (section 2.3). #839: with
 * VRR on, a frame lasts up to vmax lines (the latch waits for a push or vmax), so two frames are two vmax frames. */
static long bsxe_kms_two_frames(const struct bsxe_kms_head *h)
{
	uint64_t clock = h->mode.clock > 0 ? (uint64_t)h->mode.clock : 1;
	uint64_t lines = h->vrr.on && h->vrr.linux_state.vmax > (uint32_t)h->mode.vtotal ? h->vrr.linux_state.vmax :
			 (uint64_t)h->mode.vtotal;
	uint64_t ns = 2ull * h->mode.htotal * lines * 1000000ull / clock;
	long j = (long)nsecs_to_jiffies(ns);

	return j > 0 ? j : 1;
}

/* ---------------------------------------------------------------------------------------------- snapshot */

static void bsxe_kms_mode_out(struct BsxeKmsMode *o, const struct drm_display_mode *m)
{
	uint64_t pixels = (uint64_t)m->htotal * m->vtotal;

	memset(o, 0, sizeof(*o));
	o->clockHz = (uint64_t)m->clock * 1000;
	o->hActive = m->hdisplay;
	o->hTotal = m->htotal;
	o->hSyncStart = m->hsync_start;
	o->hSyncEnd = m->hsync_end;
	o->vActive = m->vdisplay;
	o->vTotal = m->vtotal;
	o->vSyncStart = m->vsync_start;
	o->vSyncEnd = m->vsync_end;
	o->sync = ((m->flags & DRM_MODE_FLAG_PHSYNC) ? BSXE_KMS_MODE_SYNC_HPOS : 0) |
		  ((m->flags & DRM_MODE_FLAG_PVSYNC) ? BSXE_KMS_MODE_SYNC_VPOS : 0);
	o->flags = (m->type & DRM_MODE_TYPE_PREFERRED) ? BSXE_KMS_MODE_FLAG_PREFERRED : 0;
	o->refreshMilliHz = pixels ? (uint32_t)(((uint64_t)m->clock * 1000000ull + pixels / 2) / pixels) : 0;
}

/* bsxe_kms_head.hdr_sink: bit 31, the sink takes HDR10 from this connector (bsxe_kms_hdr_probe); bits 0-23 the three
 * coded luminance bytes of its CTA-861 HDR static metadata block as Linux's drm_parse_hdr_metadata_block kept them
 * (0: the block leaves the byte out). */
#define BSXE_KMS_HDR_SINK_CAPABLE	(1u << 31)
#define BSXE_KMS_HDR_SINK_MAX(w)	(((w) >> 16) & 0xffu)	/* Desired Content Max Luminance */
#define BSXE_KMS_HDR_SINK_FALL(w)	(((w) >> 8) & 0xffu)	/* Desired Content Max Frame-average Luminance */
#define BSXE_KMS_HDR_SINK_MIN(w)	((w) & 0xffu)		/* Desired Content Min Luminance */

/* mode_config.mutex held, after bsxe_kms_probe cleared hdr_sink_metadata and fill_modes parsed the EDID, so the
 * facts are this sink's. A Linux compositor offers HDR10 on a connector that has both properties and whose EDID
 * declares the ST 2084 EOTF with static metadata type 1; the bridge is that compositor.
 * It also needs the sink's VSC SDP colorimetry support (bsxe_kms_vsc_colorimetry): without it Linux sends no
 * colorimetry, and the sink would decode BT.2020 pixels with its default gamut. */
static uint32_t bsxe_kms_hdr_probe(struct drm_connector *c)
{
	const struct hdr_static_metadata *sink = &c->hdr_sink_metadata.hdmi_type1;

	if (c->status != connector_status_connected || !c->colorspace_property ||
	    !bsxe_kms_connector_has_hdr_metadata(c) || !bsxe_kms_vsc_colorimetry(c) ||
	    !(sink->eotf & BIT(HDMI_EOTF_SMPTE_ST2084)) || !(sink->metadata_type & BIT(HDMI_STATIC_METADATA_TYPE1)))
		return 0;
	return BSXE_KMS_HDR_SINK_CAPABLE | ((uint32_t)(sink->max_cll & 0xff) << 16) |
	       ((uint32_t)(sink->max_fall & 0xff) << 8) | (uint32_t)(sink->min_cll & 0xff);
}

/* The connector's immutable vrr_capable property, which intel_dp sets from intel_vrr_is_capable at each detect
 * (intel_dp.c:5631-5634). Read from the object's property values as __drm_object_property_get_value does for an
 * immutable property (drm_mode_object.c); drm_object_property_get_value itself WARNs on an atomic driver. */
static bool bsxe_kms_vrr_capable(const struct drm_connector *c)
{
	const struct drm_object_properties *props = c->base.properties;
	int i;

	if (!c->vrr_capable_property || !props)
		return false;
	for (i = 0; i < props->count; i++)
		if (props->properties[i] == c->vrr_capable_property)
			return props->values[i] != 0;
	return false;
}

/* #121 B1 (PLAN-seamless-120 section 2.6): on a VRR-capable eDP panel each listed mode below the highest rate of
 * its size, with both rates in the panel's range, becomes that highest mode with vtotal stretched to its rate, the
 * way intel_panel_compute_config stretches a fixed mode (intel_panel.c:199ff). Fork edit E-DISP-LRR makes Linux take
 * the highest mode as the base of such a request, and LRR makes a change between them a fastset. Type bits (the
 * preferred flag) and list positions stay, so the mode IDs keep their rates. Under mode_config.mutex. External
 * sinks keep their own timings: E-DISP-LRR is in the eDP fixed-mode path, a DP sink's request goes to Linux as is.
 * Returns the number of derived modes. */
static uint32_t bsxe_kms_lrr_derive(const struct drm_connector *c, struct BsxeKmsSnapshot *s,
				    struct drm_display_mode *modes)
{
	const struct drm_monitor_range_info *range = &c->display_info.monitor_range;
	uint32_t i, j, n = 0;

	if (READ_ONCE(bsxe_kms.no_lrr) || c->connector_type != DRM_MODE_CONNECTOR_eDP || !bsxe_kms_vrr_capable(c))
		return 0;
	for (i = 0; i < s->modeCount; i++) {
		struct drm_display_mode *m = &modes[i];
		const struct drm_display_mode *hi = NULL;
		int r = drm_mode_vrefresh(m), r_hi;
		uint64_t line;
		__typeof__(m->type) type;

		for (j = 0; j < s->modeCount; j++)
			if (modes[j].hdisplay == m->hdisplay && modes[j].vdisplay == m->vdisplay &&
			    (!hi || drm_mode_vrefresh(&modes[j]) > drm_mode_vrefresh(hi)))
				hi = &modes[j];
		r_hi = drm_mode_vrefresh(hi);
		if (r >= r_hi || r < range->min_vfreq || r_hi > range->max_vfreq || !hi->htotal)
			continue;
		line = (uint64_t)hi->htotal * (uint32_t)r;
		type = m->type;
		drm_mode_copy(m, hi);
		m->vtotal = (__typeof__(m->vtotal))(((uint64_t)hi->clock * 1000 + line / 2) / line);
		m->type = type;
		bsxe_kms_mode_out(&s->modes[i], m);
		n++;
	}
	return n;
}

/* #127 X4: what one probe found about joined modes (stored in the head's join record with the snapshot). */
struct bsxe_kms_join_probe {
	uint64_t joined;
	uint32_t listed, withheld;
	int32_t join_pipe;
	uint32_t reserved;
};
static uint32_t bsxe_kms_free_crtcs(const struct bsxe_kms_head *h);
static struct drm_crtc *bsxe_kms_join_crtc(const struct bsxe_kms_head *h, int pipes, uint32_t avail);

/* #650 X8b: the pipes other heads need: one for each bound head whose sink is present and that holds no CRTC and was
 * not disabled by its framebuffer (a sink just plugged, or one waiting for a pipe). Three pipes carry the panel with
 * one joined 5K120 head or with two 5K60 heads; a second monitor wins over the first one's joined modes, as under
 * Linux a compositor that lights every connected output finds no secondary pipe left (intel_display.c:5990-5996). Read
 * without the other heads' mutexes, as bsxe_kms_free_crtcs reads their CRTCs: a change reruns the pass. */
static uint32_t bsxe_kms_join_reserved(const struct bsxe_kms_head *h)
{
	uint32_t n = 0;
	int i;

	for (i = 0; i < BSXE_KMS_SLOTS; i++) {
		const struct bsxe_kms_head *o = &bsxe_kms.heads[i];

		if (o != h && READ_ONCE(o->bound) && READ_ONCE(o->present) && !READ_ONCE(o->crtc) &&
		    !READ_ONCE(o->declined))
			n++;
	}
	return n;
}

/* fill_modes under mode_config.mutex, then the connector's modes (preferred first; interlaced, doublescan and
 * stereo dropped; on slots 1..3 also those above ext_max_khz, so the framebuffer's default is the largest mode
 * under the cap), EDID and link status into s/modes (section 1.3 `snapshot`). #121 B1: the panel's lower rates on
 * its highest rate's timing (bsxe_kms_lrr_derive); returns how many. #127 X4, bigsurf-ext-joiner on slots 1..3: a
 * mode Linux runs on joined pipes is listed only while bsxe_kms_join_crtc finds a CRTC for it that leaves a pipe for
 * each head bsxe_kms_join_reserved counts (#650 X8b). h->crtc is read without
 * the head mutex (the pass probes before taking it): a light or off racing with the probe changes the head's pipes
 * and so schedules another pass (bsxe_kms_join_changed), whose snapshot is the settled one. */
static uint32_t bsxe_kms_probe(struct bsxe_kms_head *h, struct BsxeKmsSnapshot *s, struct drm_display_mode *modes,
			       bool *link_bad, struct bsxe_kms_join_probe *jp)
{
	uint32_t lrr = 0;
	struct drm_connector *c = h->connector;
	struct drm_device *dev = c->dev;
	struct drm_display_mode *m;
	uint32_t cap = READ_ONCE(bsxe_kms.ext_max_khz);
	uint32_t joiner = h->slot ? READ_ONCE(bsxe_kms.ext_joiner) : 0, avail = 0;
	struct drm_crtc *join;
	int pass;

	memset(s, 0, sizeof(*s));
	memset(jp, 0, sizeof(*jp));
	jp->join_pipe = -1;
	s->version = BSXE_KMS_VERSION;
	mutex_lock(&dev->mode_config.mutex);
	/* The vendored drm_parse_hdr_metadata_block (drm_edid.c) writes hdr_sink_metadata only for an EDID that has the
	 * HDR static metadata block, and nothing in that tree clears it: an SDR sink plugged into the port after an
	 * HDR one would keep the first sink's ST 2084 bit, and bsxe_kms_hdr_probe would offer it HDR10. Cleared before
	 * fill_modes' detect parses the EDID again, which is where the pinned Linux clears it (v7.3 keeps the field in
	 * display_info, drm_reset_display_info). */
	memset(&c->hdr_sink_metadata, 0, sizeof(c->hdr_sink_metadata));
	c->funcs->fill_modes(c, (uint32_t)dev->mode_config.max_width, (uint32_t)dev->mode_config.max_height);
	s->connected = c->status == connector_status_connected;
	if (joiner && s->connected) {
		avail = bsxe_kms_free_crtcs(h);
		jp->reserved = bsxe_kms_join_reserved(h);
	}
	for (pass = 0; pass < 2 && s->connected; pass++) {
		list_for_each_entry(m, &c->modes, head) {
			bool preferred = (m->type & DRM_MODE_TYPE_PREFERRED) != 0;
			int pipes;

			if ((m->flags & BSXE_KMS_SKIP_FLAGS) || preferred != (pass == 0) ||
			    s->modeCount == BSXE_KMS_MAX_MODES ||
			    (h->slot && cap && (uint32_t)m->clock > cap))
				continue;
			pipes = joiner ? bsxe_kms_joined_pipes(c, m) : 1;
			if (pipes > 1) {
				join = bsxe_kms_join_crtc(h, pipes, avail);
				/* #650 X8b: and a pipe left for each head that needs one */
				if (join && jp->reserved &&
				    (uint32_t)__builtin_popcount(avail & ~bsxe_kms_joined_crtcs(join, pipes)) < jp->reserved)
					join = NULL;
				if (!join) {
					jp->withheld++;
					continue;
				}
				jp->joined |= 1ull << s->modeCount;
				jp->listed++;
				jp->join_pipe = bsxe_kms_crtc_pipe(join);
			}
			drm_mode_copy(&modes[s->modeCount], m);
			bsxe_kms_mode_out(&s->modes[s->modeCount], m);
			s->modeCount++;
		}
	}
	if (s->connected)
		lrr = bsxe_kms_lrr_derive(c, s, modes);
	if (s->connected && READ_ONCE(bsxe_kms.vrr_offer)) {
		/* #838: Linux's VRR facts for the head's offer, and which modes it runs on joined pipes */
		uint32_t i;

		if (bsxe_kms_vrr_capable(c))
			s->vrr = BSXE_KMS_VRR_CAPABLE | min_t(uint32_t, c->display_info.monitor_range.min_vfreq, 0xfff) |
				 (min_t(uint32_t, c->display_info.monitor_range.max_vfreq, 0xfff) << 12);
		for (i = 0; i < s->modeCount; i++)
			if (bsxe_kms_joined_pipes(c, &modes[i]) > 1)
				s->modes[i].flags |= BSXE_KMS_MODE_FLAG_JOINED;
	}
	if (s->connected && c->edid_blob_ptr) {
		s->edidBytes = (uint32_t)min_t(size_t, c->edid_blob_ptr->length, BSXE_KMS_EDID_MAX);
		memcpy(s->edid, c->edid_blob_ptr->data, s->edidBytes);
	}
	s->widthMm = c->display_info.width_mm;
	s->heightMm = c->display_info.height_mm;
	WRITE_ONCE(h->hdr_sink, bsxe_kms_hdr_probe(c));
	drm_modeset_lock(&dev->mode_config.connection_mutex, NULL);
	*link_bad = c->state->link_status == DRM_LINK_STATUS_BAD;
	drm_modeset_unlock(&dev->mode_config.connection_mutex);
	mutex_unlock(&dev->mode_config.mutex);
	return lrr;
}

/* #570: what differs, as BSXE_KMS_DIFF_* bits (0: the same snapshot); *at: the first differing mode's index (or the
 * first differing EDID byte when only the EDID differs), -1 none. The ring's kms-snapshot line carries both. */
#define BSXE_KMS_DIFF_CONNECTED 0x1
#define BSXE_KMS_DIFF_COUNT 0x2
#define BSXE_KMS_DIFF_MODES 0x4
#define BSXE_KMS_DIFF_EDID 0x8
#define BSXE_KMS_DIFF_SIZE 0x10
#define BSXE_KMS_DIFF_IDENTITY 0x20
static uint32_t bsxe_kms_snap_differs(const struct BsxeKmsSnapshot *a, const struct BsxeKmsSnapshot *b, int *at)
{
	uint32_t diff = 0, i, n = min_t(uint32_t, a->modeCount, b->modeCount);

	*at = -1;
	if (a->connected != b->connected)
		diff |= BSXE_KMS_DIFF_CONNECTED;
	if (a->modeCount != b->modeCount)
		diff |= BSXE_KMS_DIFF_COUNT;
	if (a->widthMm != b->widthMm || a->heightMm != b->heightMm)
		diff |= BSXE_KMS_DIFF_SIZE;
	if (a->vrr != b->vrr)
		diff |= BSXE_KMS_DIFF_MODES;	/* #838: the sink's VRR facts, which the head's offer follows */
	for (i = 0; i < n; i++)
		if (memcmp(&a->modes[i], &b->modes[i], sizeof(a->modes[0]))) {
			diff |= BSXE_KMS_DIFF_MODES;
			*at = (int)i;
			break;
		}
	if (a->edidBytes != b->edidBytes) {
		diff |= BSXE_KMS_DIFF_EDID;
	} else if (memcmp(a->edid, b->edid, a->edidBytes)) {
		diff |= BSXE_KMS_DIFF_EDID;
		for (i = 0; *at < 0 && i < a->edidBytes; i++)
			if (a->edid[i] != b->edid[i])
				*at = (int)i;
	}
	return diff;
}

/* Index of the head's current mode in the snapshot's list, or -1. */
static int bsxe_kms_mode_index(const struct bsxe_kms_head *h)
{
	uint32_t i;

	if (!h->crtc)
		return -1;
	for (i = 0; i < h->snap.modeCount; i++)
		if (drm_mode_equal(&h->modes[i], &h->mode))
			return (int)i;
	return -1;
}

/* ---------------------------------------------------------------------------------------------- vblank */

static void bsxe_kms_vbl_fn(struct kthread_work *base)
{
	struct drm_vblank_work *work = to_drm_vblank_work(base);
	struct bsxe_kms_head *h = container_of(work, struct bsxe_kms_head, vbl_work);
	struct drm_crtc *crtc = h->vbl_work_crtc;	/* fixed while the work can run (bsxe_kms_vbl_attach) */
	struct BsxeKmsEvents ev;
	ktime_t ts;
	uint64_t count = drm_crtc_vblank_count_and_time(crtc, &ts);
	bool on, put;

	spin_lock(&h->vbl_lock);
	on = h->vbl_on;
	ev = h->events;
	spin_unlock(&h->vbl_lock);
	if (on && ev.vblank)
		ev.vblank(ev.ctx, bsxe_kms_tick(ts), count);	/* may call vblankEnable */

	spin_lock(&h->vbl_lock);
	on = h->vbl_on && h->vbl_armed;
	put = !on && h->vbl_armed;	/* vbl_armed already false: bsxe_kms_vbl_stop took the reference */
	if (!on)
		h->vbl_armed = false;
	spin_unlock(&h->vbl_lock);
	if (on && drm_vblank_work_schedule(work, count + 1, true) >= 0)
		return;
	if (on) {
		spin_lock(&h->vbl_lock);
		put = h->vbl_armed;
		h->vbl_armed = false;
		spin_unlock(&h->vbl_lock);
	}
	if (put)
		drm_crtc_vblank_put(crtc);
}

/* Takes our vblank reference and schedules the work for the next count. vbl_armed is already set. */
static int bsxe_kms_vbl_arm(struct bsxe_kms_head *h, struct drm_crtc *crtc)
{
	int ret = drm_crtc_vblank_get(crtc);

	if (!ret) {
		ret = drm_vblank_work_schedule(&h->vbl_work, drm_crtc_vblank_count(crtc) + 1, true);
		if (ret >= 0)
			return 0;
		drm_crtc_vblank_put(crtc);
	}
	spin_lock(&h->vbl_lock);
	h->vbl_armed = false;
	spin_unlock(&h->vbl_lock);
	return ret;
}

/* #989: the pointer's vblank reference (bsxe_kms_cursor_vbl_hold). Head mutex held. */
static void bsxe_kms_cursor_vbl_drop(struct bsxe_kms_head *h)
{
	if (h->cursor.vbl)
		drm_crtc_vblank_put(h->cursor.vbl);
	h->cursor.vbl = NULL;
}

/* Head mutex held. No vblank reference belongs to this diagnostic. */
static void bsxe_kms_cursor_phase_stop(struct bsxe_kms_head *h)
{
	if (!h->phase_crtc)
		return;
	bsxe_display_vrr_capture(NULL);
	bsxe_drm_vblank_capture(h->phase_crtc, NULL);
	h->phase_crtc = NULL;
}

/* Head mutex held, never from the vblank callback: ends the vblank chain before a commit that changes the head's
 * CRTC or its active state, and at unbind. drm_vblank_work_cancel_sync waits for a running callback. */
static void bsxe_kms_vbl_stop(struct bsxe_kms_head *h)
{
	struct drm_crtc *crtc = h->vbl_crtc;
	bool armed;

	bsxe_kms_cursor_phase_stop(h);
	bsxe_kms_cursor_vbl_drop(h);
	if (!crtc)
		return;
	drm_vblank_work_cancel_sync(&h->vbl_work);
	spin_lock(&h->vbl_lock);
	armed = h->vbl_armed;
	h->vbl_armed = false;
	h->vbl_crtc = NULL;
	spin_unlock(&h->vbl_lock);
	if (armed)
		drm_crtc_vblank_put(crtc);
}

/* Head mutex held: the head is lit on crtc; restarts the chain when the framebuffer has vblank enabled. */
static void bsxe_kms_vbl_attach(struct bsxe_kms_head *h, struct drm_crtc *crtc)
{
	bool arm;

	if (h->vbl_work_crtc != crtc) {
		drm_vblank_work_init(&h->vbl_work, crtc, bsxe_kms_vbl_fn);
		h->vbl_work_crtc = crtc;
	}
	spin_lock(&h->vbl_lock);
	h->vbl_crtc = crtc;
	arm = h->vbl_on && !h->vbl_armed;
	if (arm)
		h->vbl_armed = true;
	spin_unlock(&h->vbl_lock);
	if (arm)
		bsxe_kms_vbl_arm(h, crtc);
}

/* ---------------------------------------------------------------------------------------------- flips */

/* The event's fence callback: xe's interrupt thread, event_lock and the fence lock held (drm_send_event_helper,
 * drm_file.c:771-800). `done` runs before the head counts as idle, so a waiting flip is accepted only after it. */
static void bsxe_kms_flip_done(struct dma_fence *fence, struct dma_fence_cb *cb)
{
	struct bsxe_kms_head *h = container_of(cb, struct bsxe_kms_head, flip_cb);
	void (*done)(void *ctx, uint64_t tick);
	void *ctx;

	spin_lock(&h->flip_lock);
	done = h->done;
	ctx = h->done_ctx;
	h->done = NULL;
	if (h->flip_sequence) {
		h->sequenced_latches++;
		if (h->last_latch_sequence && (int32_t)(h->flip_sequence - h->last_latch_sequence) <= 0)
			h->out_of_order_latches++;
		h->last_latch_sequence = h->flip_sequence;
	}
	spin_unlock(&h->flip_lock);
	if (done)
		done(ctx, bsxe_kms_tick(fence->timestamp));
	spin_lock(&h->flip_lock);
	h->armed = false;
	h->hold.state = BSXE_KMS_HOLD_NONE;	/* latched (at vmax, or by another push): hold.fine has nothing to send */
	h->previous_flip_latch = h->flip_latch;
	h->flip_latch = fence->timestamp;
	spin_unlock(&h->flip_lock);
	wake_up_all(&h->flip_wq);
}

static bool bsxe_kms_idle(struct bsxe_kms_head *h)
{
	bool armed;

	spin_lock(&h->flip_lock);
	armed = h->armed;
	spin_unlock(&h->flip_lock);
	return !armed;
}

/* ---------------------------------------------------------------------------------------------- atomic states */

enum bsxe_kms_kind {
	BSXE_KMS_MODESET,	/* mode + active (r->active), connector -> crtc, primary plane -> fb, link-status GOOD */
	BSXE_KMS_RECOVER,	/* connector link-status back to GOOD on the same mode (drm_atomic_uapi.c:724-737) */
	BSXE_KMS_DISABLE,	/* as drm_atomic_helper_disable_all (drm_atomic_helper.c:3304) for one head */
	BSXE_KMS_POWER,		/* crtc_state->active; with r->fb also the primary plane's fb (the standby's relight) */
	BSXE_KMS_FLIP,		/* primary plane's fb, event with an out fence (drm_atomic_uapi.c:1238-1249) */
	BSXE_KMS_RATE,		/* #121 B2: the CRTC's mode alone, no modeset allowed (a client without ALLOW_MODESET) */
	BSXE_KMS_COLOR,		/* #604: the CRTC's gamma_lut alone, no modeset allowed, no plane */
	BSXE_KMS_CURSOR,	/* #761: cursor plane only, blocking, no modeset/primary/event */
	BSXE_KMS_VRR,		/* #839: the CRTC's vrr_enabled alone (r->vrr_on), no modeset allowed */
};

struct bsxe_kms_req {
	enum bsxe_kms_kind kind;
	struct drm_crtc *crtc;
	const struct drm_display_mode *mode;
	struct drm_framebuffer *fb;
	bool active, check_only, nonblock;
	const struct BsxeKmsFlip *flip;
	const struct BsxeKmsCursor *cursor;	/* #761: already imported r->fb, position/visibility only */
	struct BsxeKmsPlan *plan;		/* check_only: Linux's link plan for the CRTC */
	bool note;				/* #121 B2b: record why Linux decided as it did (bsxe_kms_why) */
	struct drm_crtc *old_crtc;		/* #127 X4, MODESET: the head's CRTC it leaves in the same commit */
	uint32_t *joiner;			/* #127 X4: joiner_pipes Linux computed for crtc (after a passing request) */
	bool *fec_modeset;			/* #127 X4: crtc needs a modeset and Linux planned it with FEC (passing) */
	bool retrain;				/* #127, RECOVER: a full modeset on the same mode (connectors_changed) */
	bool hdr_reset;				/* #675, RECOVER: update connector HDR10 state when fallback drops 30 bpp */
	bool *enabled;				/* #127: a commit that ran Linux's enable of crtc (a modeset, active) */
	bool vrr_on;				/* #839, VRR: the vrr_enabled to commit */
	bool vrr_modeset;			/* #839, VRR: modeset allowed (the retry after a refused fastset) */
	bool vrr_recompute;			/* #839, VRR: vrr_enabled kept, the floor changed: Linux recomputes vrr.* */
};

static int bsxe_kms_plane(struct drm_atomic_state *state, struct drm_crtc *crtc, struct drm_framebuffer *fb,
			  const struct drm_display_mode *mode)
{
	struct drm_plane_state *ps = drm_atomic_get_plane_state(state, crtc->primary);
	int ret;

	if (IS_ERR(ps))
		return (int)PTR_ERR(ps);
	ret = drm_atomic_set_crtc_for_plane(ps, fb ? crtc : NULL);
	if (ret)
		return ret;
	drm_atomic_set_fb_for_plane(ps, fb);
	if (fb) {
		ps->crtc_x = 0;
		ps->crtc_y = 0;
		ps->crtc_w = mode->hdisplay;
		ps->crtc_h = mode->vdisplay;
		ps->src_x = 0;
		ps->src_y = 0;
		ps->src_w = fb->width << 16;
		ps->src_h = fb->height << 16;
	}
	return 0;
}

/* #761: Linux owns cursor clipping and the ARGB plane programming. Keep source and destination
 * the full padded image, including for negative/off-screen positions (intel_cursor.c intel_check_cursor).
 * No primary plane state, event or image import is requested by a position-only update. */
static int bsxe_kms_cursor_plane(struct drm_atomic_state *state, struct drm_crtc *crtc,
				struct drm_framebuffer *fb, int32_t x, int32_t y, bool motion)
{
	struct drm_plane_state *ps;
	int ret;

	if (!crtc->cursor)
		return fb ? -EOPNOTSUPP : 0;
	ps = drm_atomic_get_plane_state(state, crtc->cursor);
	if (IS_ERR(ps))
		return (int)PTR_ERR(ps);
	/* #123: use the legacy cursor helper's no-own-vblank commit semantics for motion on the
	 * same framebuffer. The locked plane state still points at the old image and pipe here.
	 * The Intel commit tail still waits for preceding commits; the saved image stays pinned.
	 * #741: every head, as in Linux: a joiner pipe refuses intel_legacy_cursor_update's fast path
	 * and commits through drm_atomic_helper_update_plane, which sets the flag for any cursor plane. */
	state->legacy_cursor_update = motion && fb && ps->fb == fb && ps->crtc == crtc;
	ret = drm_atomic_set_crtc_for_plane(ps, fb ? crtc : NULL);
	if (ret)
		return ret;
	drm_atomic_set_fb_for_plane(ps, fb);
	if (fb) {
		ps->crtc_x = x;
		ps->crtc_y = y;
		ps->crtc_w = fb->width;
		ps->crtc_h = fb->height;
		ps->src_x = ps->src_y = 0;
		ps->src_w = fb->width << 16;
		ps->src_h = fb->height << 16;
	}
	return 0;
}

/* #986: every plane update that shows a cursor image passes here: the image must have been written to memory
 * (bsxe_kms_fb_flushed) before the display engine reads it. Counted, since the update itself cannot tell. */
static struct drm_framebuffer *bsxe_kms_cursor_shows(struct bsxe_kms_head *h, struct drm_framebuffer *fb)
{
	if (fb && !bsxe_kms_fb_flushed(fb))
		h->cursor.record.unflushed++;
	return fb;
}

static int bsxe_kms_cursor_restore(struct bsxe_kms_head *h, struct drm_atomic_state *state,
				  struct drm_crtc *crtc, bool on)
{
	if (!h->cursor.used)
		return 0;   /* a version <= 6 consumer's commits remain unchanged */
	return bsxe_kms_cursor_plane(state, crtc,
				      on && h->cursor.record.visible ? bsxe_kms_cursor_shows(h, h->cursor.fb) : NULL,
				      h->cursor.record.x, h->cursor.record.y, false);
}

/* #604: set once the first head's framebuffer calls gamma; from then on every commit that computes a CRTC of a head
 * (not a flip) gives it its head's table, NULL for a head without one, so a CRTC another head left does not keep
 * that head's table. Never set while no framebuffer calls gamma: such a boot commits exactly what it did before. */
static bool bsxe_kms_gamma_any;

/* #839: set by bsxe_kms_set_vrr when bigsurf-vrr or bigsurf-xe-display-vrr is given. Only then does a disable clear the
 * CRTC's vrr_enabled (a CRTC another head takes later starts off); without them no commit touches vrr_enabled. */
static bool bsxe_kms_vrr_any;

/* #604: the CRTC state cs of a commit of head h gets h's table (drm_property_replace_blob, as
 * drm_atomic_crtc_set_property does for GAMMA_LUT) and color_mgmt_changed when it differs from the one cs holds.
 * A state DRM duplicated keeps the committed gamma_lut with color_mgmt_changed false (drm_atomic_state_helper.c),
 * so flips after the colour commit leave the LUT as it is. */
static void bsxe_kms_gamma_fill_head(const struct bsxe_kms_head *h, struct drm_crtc_state *cs)
{
	if (!READ_ONCE(bsxe_kms_gamma_any) || cs->gamma_lut == h->gamma.blob)
		return;
	drm_property_replace_blob(&cs->gamma_lut, h->gamma.blob);
	cs->color_mgmt_changed = true;
}

/* ---------------------------------------------------------------------------------------------- HDR10 (#1028) */

/* CTA-861.3 Desired Content Max (Frame-average) Luminance: 50 x 2^(cv / 32) cd/m2, rounded; 0 for cv 0, which the
 * infoframe reads as "unknown" and Linux stores for a byte the block leaves out. frac[r] = 2^(r / 32) in 16.16.
 * Linux's own drm_calculate_luminance_range uses whole-number steps (2016 for the coded 171 that is 2030 cd/m2),
 * which is for backlight ranges; the infoframe carries the declared value. Largest result 12526 (cv 255). */
static uint16_t bsxe_kms_hdr_nits(uint32_t cv)
{
	static const uint32_t frac[32] = {
		65536, 66971, 68438, 69936, 71468, 73032, 74632, 76266, 77936, 79642, 81386, 83169, 84990, 86851, 88752,
		90696, 92682, 94711, 96785, 98905, 101070, 103283, 105545, 107856, 110218, 112631, 115098, 117618, 120194,
		122825, 125515, 128263
	};

	if (!cv)
		return 0;
	return (uint16_t)((((uint64_t)50 << (cv >> 5)) * frac[cv & 31] + 32768) >> 16);
}

/* The HDR_OUTPUT_METADATA a compositor sets for HDR10 on a sink with the coded luminances of `sink`
 * (BSXE_KMS_HDR_SINK_*): static metadata type 1, EOTF ST 2084, the BT.2020 primaries and D65 white point in units of
 * 0.00002 (CTA-861.3 lists them green, blue, red), the sink's declared maximum as mastering maximum and MaxCLL, its
 * frame-average as MaxFALL, and its minimum (max x (cv / 255)^2 / 100 cd/m2) in units of 0.0001 cd/m2. The content is
 * WindowServer's desktop, which is composed for these limits: CoreDisplay computes its headroom from the same block. */
static void bsxe_kms_hdr_meta(uint32_t sink, struct hdr_output_metadata *m)
{
	struct hdr_metadata_infoframe *t = &m->hdmi_metadata_type1;
	const uint32_t max = bsxe_kms_hdr_nits(BSXE_KMS_HDR_SINK_MAX(sink)), min = BSXE_KMS_HDR_SINK_MIN(sink);

	memset(m, 0, sizeof(*m));
	m->metadata_type = HDMI_STATIC_METADATA_TYPE1;
	t->eotf = HDMI_EOTF_SMPTE_ST2084;
	t->metadata_type = HDMI_STATIC_METADATA_TYPE1;
	t->display_primaries[0].x = 8500;	/* green 0.170, 0.797 */
	t->display_primaries[0].y = 39850;
	t->display_primaries[1].x = 6550;	/* blue 0.131, 0.046 */
	t->display_primaries[1].y = 2300;
	t->display_primaries[2].x = 35400;	/* red 0.708, 0.292 */
	t->display_primaries[2].y = 14600;
	t->white_point.x = 15635;		/* D65 0.3127, 0.3290 */
	t->white_point.y = 16450;
	t->max_display_mastering_luminance = (uint16_t)max;
	t->min_display_mastering_luminance = (uint16_t)min_t(uint32_t, max * min * min * 100 / 65025, 0xffff);
	t->max_cll = (uint16_t)max;
	t->max_fall = bsxe_kms_hdr_nits(BSXE_KMS_HDR_SINK_FALL(sink));
}

/* A new blob with the metadata for head h's sink (also in *meta), or an ERR_PTR. */
static struct drm_property_blob *bsxe_kms_hdr_blob(const struct bsxe_kms_head *h, struct hdr_output_metadata *meta)
{
	bsxe_kms_hdr_meta(READ_ONCE(h->hdr_sink), meta);
	return drm_property_create_blob(bsxe_kms.drm, sizeof(*meta), meta);
}

/* Head mutex held: the head's framebuffer may ask for HDR10. A deep head only: its modesets are planned with DSC
 * forced where Linux plans below 30 bpp (bsxe_kms_deep_applies), which is what Linux itself does for a connector in
 * HDR mode (intel_dp_compute_config_limits, intel_dp.c:2699-2702 at the pinned commit; the vendored tree predates
 * it). */
static bool bsxe_kms_hdr_offered(const struct bsxe_kms_head *h)
{
	return h->version >= 11 && h->deep && h->connector && (READ_ONCE(h->hdr_sink) & BSXE_KMS_HDR_SINK_CAPABLE);
}

/* The connector state of a modeset of head h gets the two properties as drm_atomic_connector_set_property stores
 * them (drm_atomic_uapi.c: colorspace by value, HDR_OUTPUT_METADATA as a blob reference), set for HDR10 or reset to
 * their defaults. intel_digital_connector_atomic_check turns a change of either into mode_changed, and Linux's
 * compute then builds the VSC SDP and the infoframe SDP from them (intel_dp_compute_vsc_sdp,
 * intel_dp_compute_hdr_metadata_infoframe_sdp). */
static void bsxe_kms_hdr_fill(const struct bsxe_kms_head *h, struct drm_connector_state *conn)
{
	conn->colorspace = h->hdr.on ? DRM_MODE_COLORIMETRY_BT2020_RGB : DRM_MODE_COLORIMETRY_DEFAULT;
	drm_property_replace_blob(&conn->hdr_output_metadata, h->hdr.on ? h->hdr.blob : NULL);
}

static int bsxe_kms_fill(struct bsxe_kms_head *h, struct drm_atomic_state *state, const struct bsxe_kms_req *r,
			 struct drm_pending_vblank_event **event)
{
	struct drm_crtc_state *cs = drm_atomic_get_crtc_state(state, r->crtc);
	struct drm_connector_state *conn;
	struct drm_pending_vblank_event *e;
	struct drm_plane_state *ps;
	int ret;

	if (IS_ERR(cs))
		return (int)PTR_ERR(cs);
	if (r->kind != BSXE_KMS_FLIP && r->kind != BSXE_KMS_DISABLE && r->kind != BSXE_KMS_CURSOR)
		bsxe_kms_gamma_fill_head(h, cs);
	switch (r->kind) {
	case BSXE_KMS_MODESET:
	case BSXE_KMS_DISABLE:
		ret = drm_atomic_set_mode_for_crtc(cs, r->kind == BSXE_KMS_MODESET ? r->mode : NULL);
		if (ret)
			return ret;
		cs->active = r->kind == BSXE_KMS_MODESET && r->active;
		if (r->kind == BSXE_KMS_DISABLE && READ_ONCE(bsxe_kms_vrr_any))
			cs->vrr_enabled = false;
		conn = drm_atomic_get_connector_state(state, h->connector);
		if (IS_ERR(conn))
			return (int)PTR_ERR(conn);
		ret = drm_atomic_set_crtc_for_connector(conn, r->kind == BSXE_KMS_MODESET ? r->crtc : NULL);
		if (ret)
			return ret;
		if (r->kind == BSXE_KMS_MODESET) {
			conn->link_status = DRM_LINK_STATUS_GOOD;
			bsxe_kms_hdr_fill(h, conn);
		}
		if (r->kind == BSXE_KMS_MODESET && r->old_crtc) {
			/* #127 X4: the CRTC the connector leaves goes off with its plane, as BSXE_KMS_DISABLE does; an
			 * enabled CRTC without a connector fails drm_atomic_helper_check_modeset (drm_atomic_helper.c:669) */
			struct drm_crtc_state *old = drm_atomic_get_crtc_state(state, r->old_crtc);

			if (IS_ERR(old))
				return (int)PTR_ERR(old);
			ret = drm_atomic_set_mode_for_crtc(old, NULL);
			if (ret)
				return ret;
			old->active = false;
			if (READ_ONCE(bsxe_kms_vrr_any))
				old->vrr_enabled = false;
			ret = bsxe_kms_cursor_restore(h, state, r->old_crtc, false);
			if (ret)
				return ret;
			ret = bsxe_kms_plane(state, r->old_crtc, NULL, NULL);
			if (ret)
				return ret;
		}
		ret = bsxe_kms_cursor_restore(h, state, r->crtc, r->kind == BSXE_KMS_MODESET && r->active);
		if (ret)
			return ret;
		return bsxe_kms_plane(state, r->crtc, r->kind == BSXE_KMS_MODESET ? r->fb : NULL, r->mode);
	case BSXE_KMS_RECOVER:
		conn = drm_atomic_get_connector_state(state, h->connector);
		if (IS_ERR(conn))
			return (int)PTR_ERR(conn);
		conn->link_status = DRM_LINK_STATUS_GOOD;
		if (r->hdr_reset)
			bsxe_kms_hdr_fill(h, conn);
		/* #127: Linux's retrain commit, intel_modeset_commit_pipes (intel_display.c:5905-5937); i915's fastset
		 * check clears only mode_changed (:6043), so the enable runs again with the link trained anew */
		if (r->retrain)
			cs->connectors_changed = true;
		return 0;
	case BSXE_KMS_POWER:
		cs->active = r->active;
		ret = bsxe_kms_cursor_restore(h, state, r->crtc, r->active);
		if (ret || !r->fb)
			return ret;
		/* the plane's framebuffer alone, its rectangles kept, as BSXE_KMS_FLIP sets it */
		ps = drm_atomic_get_plane_state(state, r->crtc->primary);
		if (IS_ERR(ps))
			return (int)PTR_ERR(ps);
		drm_atomic_set_fb_for_plane(ps, r->fb);
		return 0;
	case BSXE_KMS_CURSOR:
		return bsxe_kms_cursor_plane(state, r->crtc, r->cursor->visible ? r->fb : NULL,
					     r->cursor->x, r->cursor->y, !r->cursor->memory);
	case BSXE_KMS_RATE:
		return drm_atomic_set_mode_for_crtc(cs, r->mode);
	case BSXE_KMS_COLOR:
		return 0;
	case BSXE_KMS_VRR:
		/* drm_atomic_crtc_set_property's VRR_ENABLED; intel_vrr_check_modeset marks the change mode_changed and
		 * intel_crtc_check_fastset makes it a fastset (vrr.* is not compared in a fastset) */
		cs->vrr_enabled = r->vrr_on;
		/* a new floor under vrr_enabled: mode_changed as intel_vrr_check_modeset (intel_vrr.c:102-111) sets it
		 * for the property, before drm_atomic_helper_check_modeset (intel_display.c:6492-6494); the fastset
		 * (:5532-5538 leave vrr.* out) then turns VRR off with the old vrr.* (intel_crtc_vrr_disabling,
		 * vrr_params_changed :938-947, :1185) and on with the new ones (:957-971, :6799) in this commit */
		if (r->vrr_recompute)
			cs->mode_changed = true;
		return 0;
	case BSXE_KMS_FLIP:
		ps = drm_atomic_get_plane_state(state, r->crtc->primary);
		if (IS_ERR(ps))
			return (int)PTR_ERR(ps);
		drm_atomic_set_fb_for_plane(ps, r->fb);
		if (!r->flip)
			return 0;		/* the parking commit at unbind: blocking, no event */
		e = kzalloc(sizeof(*e), GFP_KERNEL);
		if (!e)
			return -ENOMEM;
		e->event.base.type = DRM_EVENT_FLIP_COMPLETE;
		e->event.base.length = sizeof(e->event);
		e->event.vbl.crtc_id = r->crtc->base.id;
		e->base.fence = drm_crtc_create_fence(r->crtc);
		if (!e->base.fence) {
			kfree(e);
			return -ENOMEM;
		}
		cs->event = e;
		*event = e;
		return 0;
	}
	return -EINVAL;
}

/* #121 B2b: under bsxe_kms_note_lock, after Linux's check of a noted request: the panel CRTC's change flags as
 * drm_atomic_crtc_needs_modeset reads them (drm_atomic.h), how many CRTCs the check put in the state, and the
 * E-DISP-FASTSET note (the LRR inputs and the fastset compare's first mismatch). */
static void bsxe_kms_note(const struct bsxe_kms_head *h, const struct bsxe_kms_req *r, struct drm_atomic_state *state,
			  int ret)
{
	const struct drm_crtc_state *cs = drm_atomic_get_new_crtc_state(state, r->crtc);
	struct drm_crtc_state *each;
	struct drm_crtc *crtc;
	char note[176];
	int i, crtcs = 0;
	char line[sizeof(bsxe_kms.why) + 16], *c;

	for_each_new_crtc_in_state(state, crtc, each, i)
		crtcs++;
	bsxe_kms_fastset_note(0, note, sizeof(note));
	snprintf(bsxe_kms.why, sizeof(bsxe_kms.why), "slot=%u req=%s rc=%d mode=%d active=%d conn=%d crtcs=%d %s",
		 h->slot, r->kind == BSXE_KMS_RATE ? "rate" : "check", ret, cs ? cs->mode_changed : -1,
		 cs ? cs->active_changed : -1, cs ? cs->connectors_changed : -1, crtcs, note);
	/* the ring's pairs take [A-Za-z0-9_.,:/=+-] (LogLine): the mismatch text's other characters become '_' */
	snprintf(line, sizeof(line), "what=kms-why %s", bsxe_kms.why);
	c = strstr(line, "miss=");
	for (c = c ? c + 5 : NULL; c && *c; c++)
		if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') ||
		      strchr("_.,:/=+-", *c)))
			*c = '_';
	bsxe_log_v1("step", ret, line);
}

/* #128 X6e: head mutex held, no modeset lock. */
static void bsxe_kms_sdp_send(struct bsxe_kms_head *h, struct drm_crtc *crtc)
{
	int ret = crtc && h->connector ? bsxe_kms_sdp_write(h->connector, crtc, h->sdp.packet) : -ENODEV;

	h->sdp.ret = ret;
	h->sdp.at_ns = (uint64_t)ktime_to_ns(ktime_get());
	if (!ret)
		h->sdp.writes++;
	else if (ret == -ENODEV)
		h->sdp.skipped++;
	else
		h->sdp.failed++;
}

/* One atomic request with the -EDEADLK backoff of drm_mode_atomic_ioctl. A flip's done is armed on the event's
 * fence just before the nonblocking commit; on a commit error the callback is removed and event and fence are
 * freed as complete_signaling does (drm_atomic_uapi.c:1303), so done never runs. */
static uint32_t bsxe_kms_backoffs;	/* #702: -EDEADLK backoffs of every request, read around a timed flip */

static void bsxe_kms_hold_push_now(struct bsxe_kms_head *h);

static int bsxe_kms_atomic_once(struct bsxe_kms_head *h, const struct bsxe_kms_req *r)
{
	struct drm_device *dev = bsxe_kms.drm;
	struct drm_modeset_acquire_ctx ctx;
	struct drm_atomic_state *state;
	int ret;

	/* A blocking commit waits for the CRTC's previous commit to latch (drm_atomic_helper_wait_for_dependencies in
	 * intel_atomic_commit_tail), under the head mutex its caller holds. A flip whose push is kept would latch
	 * only at vmax then, because the timer that sends the push needs the same mutex. */
	if (r->kind != BSXE_KMS_FLIP && !r->nonblock && !r->check_only)
		bsxe_kms_hold_push_now(h);
	state = drm_atomic_state_alloc(dev);
	if (!state)
		return -ENOMEM;
	/* G1b: a flip (and the parking commit) is a page flip, never a modeset, as drm_mode_atomic_ioctl without
	 * DRM_MODE_ATOMIC_ALLOW_MODESET; drm_atomic_check_only then refuses a state that needs one with -EINVAL
	 * (drm_atomic.c:1452-1460). #121 B2: a rate change is tried the same way. */
	state->allow_modeset = (r->kind != BSXE_KMS_FLIP && r->kind != BSXE_KMS_RATE && r->kind != BSXE_KMS_COLOR &&
				r->kind != BSXE_KMS_CURSOR && r->kind != BSXE_KMS_VRR) || r->vrr_modeset;
	drm_modeset_acquire_init(&ctx, 0);
	state->acquire_ctx = &ctx;
	if (r->note)
		mutex_lock(&bsxe_kms_note_lock);
retry:
	{
		struct drm_pending_vblank_event *event = NULL;

		if (r->note)
			bsxe_kms_fastset_note(1, NULL, 0);
		ret = bsxe_kms_fill(h, state, r, &event);
		if (!ret && event) {
			spin_lock(&h->flip_lock);
			h->done = r->flip->done;
			h->done_ctx = r->flip->ctx;
			h->flip_sequence = h->version >= 8 && r->flip->vrr ? r->flip->vrr->sequence : 0;
			h->armed = true;
			h->tx.open = false;	/* #989: the announced transaction's flip */
			spin_unlock(&h->flip_lock);
			ret = dma_fence_add_callback(event->base.fence, &h->flip_cb, bsxe_kms_flip_done);
		}
		bsxe_kms_mark(BSXE_KMS_MARK_FILLED);	/* #702: a timed flip's fill ends here */
		if (!ret)
			ret = r->check_only ? drm_atomic_check_only(state) :
			      r->nonblock ? drm_atomic_nonblocking_commit(state) : drm_atomic_commit(state);
		if (!ret && r->kind == BSXE_KMS_CURSOR && state->legacy_cursor_update)
			h->cursor.record.motion_commits++;
		if (!ret && r->plan) {
			memset(r->plan, 0, sizeof(*r->plan));
			bsxe_kms_plan(state, r->crtc, r->plan);
			r->plan->modeset = drm_atomic_crtc_needs_modeset(drm_atomic_get_new_crtc_state(state, r->crtc));
		}
		if (!ret && r->joiner)
			*r->joiner = bsxe_kms_plan_joiner(state, r->crtc);
		if (!ret && r->enabled && !r->check_only)	/* the committed state, swapped in (blocking commit) */
			*r->enabled = r->crtc->state->active && drm_atomic_crtc_needs_modeset(r->crtc->state);
		if (!ret && r->fec_modeset)
			*r->fec_modeset = drm_atomic_crtc_needs_modeset(drm_atomic_get_new_crtc_state(state, r->crtc)) &&
					  bsxe_kms_plan_fec(state, r->crtc);
		if (r->note)
			bsxe_kms_note(h, r, state, ret);
		if (ret && event) {
			dma_fence_remove_callback(event->base.fence, &h->flip_cb);
			spin_lock(&h->flip_lock);
			h->done = NULL;
			h->armed = false;
			spin_unlock(&h->flip_lock);
			drm_event_cancel_free(dev, &event->base);
			drm_atomic_get_new_crtc_state(state, r->crtc)->event = NULL;
		}
	}
	if (ret == -EDEADLK) {
		WRITE_ONCE(bsxe_kms_backoffs, bsxe_kms_backoffs + 1);
		drm_atomic_state_clear(state);
		drm_modeset_backoff(&ctx);
		goto retry;
	}
	if (r->note)
		mutex_unlock(&bsxe_kms_note_lock);
	drm_atomic_state_put(state);
	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);
	/* #128 X6e: a commit of the head other than a flip ran intel_dp_set_infoframes (the enable or the fastset), which
	 * clears the GMP enable: the held SDP goes out again. A disable or an inactive CRTC writes nothing. #604: a colour
	 * commit is neither a fastset nor an enable (intel_crtc_needs_fastset is false), so the slot keeps the packet.
	 * With HDR10 on the slot holds Linux's HDR infoframe, which the same intel_dp_set_infoframes wrote: the packet
	 * stays out (a setMode that turns HDR10 on forgets it once its modeset succeeded). */
	if (!ret && h->sdp.valid && !h->hdr.on && !r->check_only && r->kind != BSXE_KMS_FLIP &&
	    r->kind != BSXE_KMS_DISABLE && r->kind != BSXE_KMS_COLOR && r->kind != BSXE_KMS_CURSOR)
		bsxe_kms_sdp_send(h, r->crtc ? r->crtc : h->crtc);
	if (!ret && !r->check_only && (r->kind == BSXE_KMS_MODESET || (r->kind == BSXE_KMS_RECOVER && r->hdr_reset)))
		h->hdr.sent = h->hdr.on;
	return ret;
}

/* #128 X5b-3 (PLAN-x5b.md section 3): ten bits on the wire for a deep head. Every request that makes Linux compute
 * the head's pipe (a modeset, a link recovery, a rate change, a wake) first runs as a check without the force; when
 * Linux plans the pipe below 30 bpp (or refuses a rate change) and the connector has DSC, the request runs with force_dsc_en and
 * force_dsc_bpc = 10 (intel_dp.c:2044, 2199-2212, 2627), which Linux turns into a 30 bpp pipe with compression. The
 * force is cleared again right after, so no other compute sees it; a forced request that fails runs once more as
 * Linux plans it. bigsurf-ext-dsc keeps its own unconditional force; the eDP panel is never deep. */
static bool bsxe_kms_deep_applies(const struct bsxe_kms_head *h, const struct bsxe_kms_req *r)
{
	if (!h->deep || h == &bsxe_kms.heads[0] || !h->connector || READ_ONCE(bsxe_kms.ext_dsc))
		return false;
	return r->kind == BSXE_KMS_MODESET || r->kind == BSXE_KMS_RECOVER || r->kind == BSXE_KMS_RATE ||
	       (r->kind == BSXE_KMS_POWER && r->active);
}

static int bsxe_kms_atomic(struct bsxe_kms_head *h, const struct bsxe_kms_req *r)
{
	struct bsxe_kms_req probe;
	struct BsxeKmsPlan plan;
	int ret;

	if (!bsxe_kms_deep_applies(h, r))
		return bsxe_kms_atomic_once(h, r);
	probe = *r;
	probe.check_only = true;
	probe.note = false;
	probe.joiner = NULL;
	probe.plan = &plan;
	ret = bsxe_kms_atomic_once(h, &probe);
	if ((!ret && (!plan.pipeBpp || plan.pipeBpp >= 30)) || !bsxe_kms_sink_dsc(h->connector))
		return bsxe_kms_atomic_once(h, r);
	/* a rate change of a forced pipe fails unforced (the depth would change, a modeset); it is tried forced */
	if (ret && r->kind != BSXE_KMS_RATE)
		return bsxe_kms_atomic_once(h, r);
	bsxe_kms_force_dsc(h->connector, true);
	ret = bsxe_kms_atomic_once(h, r);
	bsxe_kms_force_dsc(h->connector, false);
	if (!ret) {
		h->deep_forced++;
		return 0;
	}
	return bsxe_kms_atomic_once(h, r);
}

/* CRTCs of the connector's possible encoders not lit by another head (section 1.4 "CRTC assignment"). #127 X4, with
 * bigsurf-ext-joiner: a lit head uses every pipe of its CRTC's committed joined pipe mask (intel_crtc_joined_pipe_mask);
 * a joiner secondary keeps uapi.enable false, so DRM's own state does not show it. */
static uint32_t bsxe_kms_free_crtcs(const struct bsxe_kms_head *h)
{
	struct drm_encoder *encoder;
	uint32_t mask = 0, used = 0;
	int i;

	drm_connector_for_each_possible_encoder(h->connector, encoder)
		mask |= encoder->possible_crtcs;
	for (i = 0; i < BSXE_KMS_SLOTS; i++) {
		struct drm_crtc *crtc = READ_ONCE(bsxe_kms.heads[i].crtc);

		if (&bsxe_kms.heads[i] != h && crtc)
			used |= bsxe_kms_crtc_pipes(crtc, NULL);
	}
	return mask & ~used;
}

/* #650 X8b, head mutex held, sink present: the head holds no CRTC and none of its CRTCs is free, while one would be
 * if the lit heads used only their primaries: another head's joined mode holds the pipe it needs. Without the switch,
 * or when the primaries alone fill the pipes, the head is reported as before (its setMode answers -ENOSPC). */
static bool bsxe_kms_join_blocked(const struct bsxe_kms_head *h)
{
	struct drm_encoder *encoder;
	uint32_t mask = 0, primaries = 0;
	int i;

	if (!READ_ONCE(bsxe_kms.ext_joiner) || !h->bound || h->crtc || bsxe_kms_free_crtcs(h))
		return false;
	drm_connector_for_each_possible_encoder(h->connector, encoder)
		mask |= encoder->possible_crtcs;
	for (i = 0; i < BSXE_KMS_SLOTS; i++) {
		struct drm_crtc *crtc = READ_ONCE(bsxe_kms.heads[i].crtc);

		if (&bsxe_kms.heads[i] != h && crtc)
			primaries |= drm_crtc_mask(crtc);
	}
	return (mask & ~primaries) != 0;
}

/* Head mutex held: starts the wait, and its clock, of a head bsxe_kms_join_blocked found blocked:
 * bsxe_kms_join_settle for a sink plugged in that state, bsxe_kms_op_reclaim for a head its framebuffer wants back.
 * For the latter a wait the pass began while the head was disabled starts over, because nothing wanted the pipe
 * until the reclaim. line: the ring line, logged by the caller after the mutex is released. */
static void bsxe_kms_join_wait_begin(struct bsxe_kms_head *h, char *line, size_t cap)
{
	h->waiting = true;
	h->wait_expired = false;
	h->wait_since = ktime_get();
	h->join.waits++;
	h->join.waiting = 1;
	snprintf(line, cap, "what=kms-join-wait slot=%u free=0x%x", h->slot, bsxe_kms_free_crtcs(h));
}

/* Head mutex held: the head's snapshot becomes a disconnected one of the next epoch, with the mode-list records that
 * describe a snapshot (the panel's lower rates, the joined modes) emptied with it. The caller reports the epoch. */
static void bsxe_kms_snap_absent(struct bsxe_kms_head *h)
{
	uint32_t epoch = h->snap.epoch + 1;

	memset(&h->snap, 0, sizeof(h->snap));
	h->snap.version = BSXE_KMS_VERSION;
	h->snap.epoch = epoch;
	h->lrr_modes = 0;
	h->join.listed = h->join.withheld = h->join.reserved = 0;
	h->join.joined_modes = 0;
	h->join.join_pipe = -1;
}

/* #127 X4: how many pipes Linux joins for mode on this head; 1 without the switch and on the panel's slot. */
static int bsxe_kms_mode_pipes(const struct bsxe_kms_head *h, const struct drm_display_mode *mode)
{
	return h->slot && READ_ONCE(bsxe_kms.ext_joiner) ? bsxe_kms_joined_pipes(h->connector, mode) : 1;
}

/* #127 X4: the CRTC a mode on `pipes` joined pipes takes: the head's own when all its pipes are in avail (the head's
 * free CRTCs, its own included), else the lowest such CRTC (Linux's pairs start at the primary, intel_dp.c:2623);
 * NULL when none. A head on pipe C finds none of its own on this machine (pipe D does not exist). */
static struct drm_crtc *bsxe_kms_join_crtc(const struct bsxe_kms_head *h, int pipes, uint32_t avail)
{
	struct drm_crtc *crtc, *own = READ_ONCE(h->crtc);
	uint32_t need;

	if (own) {
		need = bsxe_kms_joined_crtcs(own, pipes);
		if (need && !(need & ~avail))
			return own;
	}
	drm_for_each_crtc(crtc, bsxe_kms.drm) {
		need = bsxe_kms_joined_crtcs(crtc, pipes);
		if (need && !(need & ~avail))
			return crtc;
	}
	return NULL;
}

/* #127 X4, head mutex held: the CRTC mask of the pipes the head's CRTC uses now (0 unlit, or without the switch);
 * keeps the join record's pipes and primary current. */
static uint32_t bsxe_kms_head_pipes(struct bsxe_kms_head *h)
{
	uint32_t pipes = 0, crtcs = 0;

	if (!READ_ONCE(bsxe_kms.ext_joiner))
		return 0;
	if (h->crtc)
		crtcs = bsxe_kms_crtc_pipes(h->crtc, &pipes);
	h->join.pipes = pipes;
	h->join.primary = h->crtc ? bsxe_kms_crtc_pipe(h->crtc) : -1;
	return crtcs;
}

/* #127 X4, head mutex held, after a light or off: when the head's pipes changed, the other heads' joined modes may
 * have too; the hotplug pass probes every head again and issues a new snapshot where the list differs (section 3
 * item 3 of the plan). The pass runs on the work queue after the caller (possibly the pass itself) returns. */
static void bsxe_kms_join_changed(struct bsxe_kms_head *h, uint32_t before)
{
	if (!READ_ONCE(bsxe_kms.ext_joiner) || bsxe_kms.gone || bsxe_kms_head_pipes(h) == before)
		return;
	h->join.rechecks++;
	mod_delayed_work(system_wq, &bsxe_kms.recheck, 0);
}

/* #127 X4, head mutex held: the record and ring line of a modeset that moved the head to another CRTC
 * (bsxe_kms_lit_target). */
static void bsxe_kms_join_moved(struct bsxe_kms_head *h, struct drm_crtc *from, struct drm_crtc *to, int ret)
{
	char pairs[96];

	h->join.moves++;
	if (ret)
		h->join.move_failed++;
	h->join.moved_from = bsxe_kms_crtc_pipe(from);
	h->join.moved_to = bsxe_kms_crtc_pipe(to);
	h->join.move_rc = ret;
	snprintf(pairs, sizeof(pairs), "what=kms-join-move slot=%u from=%d to=%d", h->slot, h->join.moved_from,
		 h->join.moved_to);
	bsxe_log_v1("step", ret, pairs);
}

/* Head mutex held, the head lit: the CRTC it moves to for a one-pipe mode so that the panel gets the device's first
 * CRTC back; NULL: it stays on its own. The move is for a head whose joined pipes start at the first CRTC while the
 * panel's sink is present and the panel has no CRTC and was not disabled by its framebuffer (what
 * bsxe_kms_join_reserved counts: after the panel's reclaim, lid opened). Such a head took the first CRTC for its
 * pair while the panel was off; it keeps the last of its pipes instead of the first, and the three heads end as a
 * boot leaves them, panel first, as Linux's own client also assigns them (drm_client_pick_crtcs gives the first
 * connector the first CRTC). Not left to the order the pipes come free in, because the panel lights the lowest free
 * CRTC (bsxe_kms_light_locked; any pipe drives eDP, intel_ddi_init sets pipe_mask ~0): on the middle pipe it would
 * sit inside both pairs Linux can join (consecutive pipes from the primary, intel_dp_compute_link_config), and no
 * monitor could return to a joined mode beside it. The same commit turns the head's primary off and lights its
 * former secondary: Linux ends the old pair when the primary needs a modeset (kill_joiner_secondaries from
 * intel_joiner_add_affected_crtcs) and then computes the secondary as a CRTC of its own. The panel head is read
 * without its mutex, as bsxe_kms_join_reserved reads it; a change there reruns the hotplug pass. A head alone on the
 * first CRTC (a monitor that took it for a one-pipe mode while the lid was closed) has no pipe of its own to move to
 * and stays; the panel then lights the lowest pipe that is free. */
static struct drm_crtc *bsxe_kms_yield_crtc(const struct bsxe_kms_head *h)
{
	const struct bsxe_kms_head *panel = &bsxe_kms.heads[0];
	struct drm_crtc *crtc, *last = NULL;
	uint32_t rest;

	if (!h->slot || drm_crtc_index(h->crtc) || !READ_ONCE(panel->bound) || !READ_ONCE(panel->present) ||
	    READ_ONCE(panel->crtc) || READ_ONCE(panel->declined))
		return NULL;
	rest = bsxe_kms_crtc_pipes(h->crtc, NULL) & ~drm_crtc_mask(h->crtc);
	drm_for_each_crtc(crtc, bsxe_kms.drm)
		if (rest & drm_crtc_mask(crtc))
			last = crtc;
	return last;
}

/* #127 X4: the CRTC a lit head's request for mode targets: its own, or the one it moves to in the same commit (then
 * *old is the head's CRTC, which that commit turns off): bsxe_kms_join_crtc's when mode is joined and its own CRTC
 * cannot be the primary, bsxe_kms_yield_crtc's when a one-pipe mode gives the first CRTC back to the panel. */
static struct drm_crtc *bsxe_kms_lit_target(const struct bsxe_kms_head *h, const struct drm_display_mode *mode,
					    struct drm_crtc **old)
{
	int pipes = bsxe_kms_mode_pipes(h, mode);
	struct drm_crtc *to = pipes > 1 ? bsxe_kms_join_crtc(h, pipes, bsxe_kms_free_crtcs(h)) : bsxe_kms_yield_crtc(h);

	*old = to && to != h->crtc ? h->crtc : NULL;
	return *old ? to : h->crtc;
}

/* #127 X4, head mutex held, bigsurf-fec-warm: before a lit head's modeset r, when Linux plans it with FEC and the
 * head's CRTC is active (a live link), the link goes down first and stays down for the hold, so the modeset enables
 * FEC from a link that was off, as the boot's first enable does. On the XDR behind the Thunderbolt DP tunnel that
 * first enable passes (FEC_DECODE_EN_DETECTED, 0x205 05) and the same modeset ~100 ms after Linux's own link-off
 * from a live non-FEC link at the same HBR3 x4 does not (0x280 00, 0x205 00); Linux's sequence is the same in both
 * (FEC_READY before TPS1, the LTTPR mode toggle in intel_dp_start_link_train). The off commit is Linux's disable:
 * intel_ddi_post_disable_dp writes DP_SET_POWER D3 and turns the buffer and DP_TP_CTL off; the modeset then runs
 * Linux's enable unchanged (D0 with retries, FEC_READY, training, FEC enable). Option 2 adds, while the link is
 * down, what the cold path had before its enable: the LTTPR put in transparent mode (it resets its state, DP 2.0
 * 3.6.7), the sink in D0 and the detect step's LTTPR and DPRX capability init. True when the off commit ran. */
static bool bsxe_kms_fec_warm(struct bsxe_kms_head *h, const struct bsxe_kms_req *r)
{
	uint32_t opt = READ_ONCE(bsxe_kms.fec_warm), ms = READ_ONCE(bsxe_kms.fec_warm_ms);
	struct bsxe_kms_req c = *r, off = { .kind = BSXE_KMS_POWER, .crtc = h->crtc, .active = false };
	struct bsxe_kms_fec_warm_record *w = &h->fec_warm;
	struct drm_dp_aux *aux;
	bool fec = false;
	ktime_t t0;
	int i;

	if (!opt || !h->slot || !r->active || !h->crtc->state->active)
		return false;
	c.check_only = true;
	c.plan = NULL;
	c.joiner = NULL;
	c.note = false;
	c.fec_modeset = &fec;
	if (bsxe_kms_atomic(h, &c) || !fec)
		return false;
	w->runs++;
	w->used = opt;
	w->used_ms = ms;
	w->lttpr_rc = w->d0_rc = w->caps_rc = 0;
	w->d0_tries = 0;
	w->restore_rc = 1;
	w->hold_us = 0;
	w->off_rc = bsxe_kms_atomic(h, &off);
	if (w->off_rc)
		return false;
	t0 = ktime_get();
	aux = opt == 2 ? bsxe_kms_dp_aux(h->connector) : NULL;
	if (aux)
		w->lttpr_rc = (int32_t)drm_dp_dpcd_writeb(aux, DP_PHY_REPEATER_MODE, DP_PHY_REPEATER_MODE_TRANSPARENT);
	if (ms)
		msleep(ms);
	if (aux) {
		for (i = 0; i < 3; i++) {
			w->d0_tries++;
			w->d0_rc = (int32_t)drm_dp_dpcd_writeb(aux, DP_SET_POWER, DP_SET_POWER_D0);
			if (w->d0_rc == 1)
				break;
			msleep(1);
		}
		w->caps_rc = bsxe_kms_dp_caps_init(h->connector);
	}
	w->hold_us = (uint64_t)ktime_to_ns(ktime_sub(ktime_get(), t0)) / 1000;
	return true;
}

/* #127 X4: after the modeset the warm path preceded: a failed one leaves the old mode on its CRTC, inactive since
 * the off commit; it goes on again, as the head was. */
static void bsxe_kms_fec_warm_done(struct bsxe_kms_head *h, int ret)
{
	struct bsxe_kms_req on = { .kind = BSXE_KMS_POWER, .crtc = h->crtc, .active = true };

	h->fec_warm.mode_rc = ret;
	if (ret)
		h->fec_warm.restore_rc = bsxe_kms_atomic(h, &on);
}

/* #127, head mutex held: an enable of h just lit an SST DisplayPort sink; its in-sync check runs after the delay
 * (bsxe_kms_sync_fn), with this enable's one retrain still to spend. */
static void bsxe_kms_sync_arm(struct bsxe_kms_head *h)
{
	if (h == &bsxe_kms.heads[0] || !h->connector || !bsxe_kms_dp_aux(h->connector) || !h->crtc ||
	    !h->crtc->state->active)
		return;
	h->sync_spent = false;
	mod_delayed_work(system_wq, &h->sync_work, msecs_to_jiffies(BSXE_KMS_SYNC_CHECK_MS));
}

/* Head mutex held, the head unlit: takes the next CRTC to try for its first light out of *avail (its free CRTCs,
 * bsxe_kms_free_crtcs); NULL when none is left. The panel and a monitor with modes on joined pipes take the lowest. A
 * monitor whose newest snapshot has no such mode, listed or withheld, takes the highest, so the pipes do not depend
 * on the order WindowServer lights the monitors in: on three pipes the panel is on A, the monitor that cannot join on
 * C, and a monitor that can on B, with the pair B+C beside the panel when it is alone and A+B once the panel is off
 * (bsxe_kms_join_crtc). Not ascending order for every head: a 5K60 monitor lit first would take B and the joinable
 * one C, and with the lid closed no pair would be left for it, because Linux's pairs are consecutive pipes from the
 * primary (intel_dp_compute_link_config) and C is the last pipe. Any pipe drives a Type-C DDI (intel_ddi_init sets
 * pipe_mask ~0). The panel always takes the lowest: PSR2 needs transcoder A or B (transcoder_has_psr2, intel_psr.c).
 * The check op and the mode set both take their CRTCs from here, so a check plans the CRTC the set will light. */
static struct drm_crtc *bsxe_kms_first_crtc(const struct bsxe_kms_head *h, uint32_t *avail)
{
	bool highest = h->slot && READ_ONCE(bsxe_kms.ext_joiner) && !h->join.joined_modes && !h->join.withheld;
	struct drm_crtc *crtc, *pick = NULL;

	drm_for_each_crtc(crtc, bsxe_kms.drm) {
		if (!(*avail & drm_crtc_mask(crtc)))
			continue;
		pick = crtc;
		if (!highest)
			break;
	}
	if (pick)
		*avail &= ~drm_crtc_mask(pick);
	return pick;
}

/* Head mutex held. Lights the head with mode on fb: its current CRTC, else the first free CRTC in
 * bsxe_kms_first_crtc's order whose check passes. -ENOSPC when no CRTC is free. plan (may be NULL): what Linux
 * computed for the commit. While DPMS off was requested the mode is committed with the CRTC inactive
 * (crtc_state->enable without active, as an atomic client that leaves ACTIVE 0 gets): the panel stays off until the
 * power op turns it on with that mode. */
static int bsxe_kms_light_locked(struct bsxe_kms_head *h, const struct drm_display_mode *mode,
				 struct drm_framebuffer *fb, struct BsxeKmsPlan *plan)
{
	struct bsxe_kms_req r = { .kind = BSXE_KMS_MODESET, .mode = mode, .fb = fb, .plan = plan,
				  .active = !h->power_off };
	struct drm_crtc *crtc;
	uint32_t free_crtcs, before, joiner = 0;
	bool enabled = false;
	int ret = -ENOSPC;

	bsxe_kms_vbl_stop(h);
	before = bsxe_kms_head_pipes(h);
	if (READ_ONCE(bsxe_kms.ext_joiner))
		r.joiner = &joiner;
	if (h->crtc) {
		bool warm;

		r.crtc = READ_ONCE(bsxe_kms.ext_joiner) ? bsxe_kms_lit_target(h, mode, &r.old_crtc) : h->crtc;
		warm = bsxe_kms_fec_warm(h, &r);
		r.enabled = &enabled;
		ret = bsxe_kms_atomic(h, &r);
		if (warm)
			bsxe_kms_fec_warm_done(h, ret);
		if (r.old_crtc)
			bsxe_kms_join_moved(h, r.old_crtc, r.crtc, ret);
		if (!ret && r.old_crtc)
			h->crtc = r.crtc;
		if (!ret)
			WRITE_ONCE(h->hold_off, false);
		if (!ret && r.active)
			h->standby_off = false;	/* lit by the mode set after a failed standby relight: nothing is owed */
		if (h->crtc->state->active)
			bsxe_kms_vbl_attach(h, h->crtc);	/* lit with the new mode, or still with the old one */
		if (!ret && enabled)
			bsxe_kms_sync_arm(h);
		if (!ret && r.joiner)
			h->join.mode_joiner = joiner;
		if (!ret)
			WRITE_ONCE(h->declined, false);
		bsxe_kms_join_changed(h, before);
		return ret;
	}
	free_crtcs = bsxe_kms_free_crtcs(h);
	while ((crtc = bsxe_kms_first_crtc(h, &free_crtcs))) {
		r.crtc = crtc;
		r.check_only = true;
		r.plan = NULL;
		ret = bsxe_kms_atomic(h, &r);
		if (ret)
			continue;
		r.check_only = false;
		r.plan = plan;
		ret = bsxe_kms_atomic(h, &r);
		if (!ret) {
			h->crtc = crtc;
			if (r.active)
				bsxe_kms_vbl_attach(h, crtc);
			bsxe_kms_sync_arm(h);
		}
		break;
	}
	if (ret)
		pr_err("bsxe_kms: slot %u: no CRTC takes %dx%d (%d)\n", h->slot, mode->hdisplay, mode->vdisplay, ret);
	else if (r.joiner)
		h->join.mode_joiner = joiner;
	if (!ret)
		WRITE_ONCE(h->declined, false);
	bsxe_kms_join_changed(h, before);
	return ret;
}

static int bsxe_kms_light(struct bsxe_kms_head *h, const struct drm_display_mode *mode, struct drm_framebuffer *fb,
			  struct BsxeKmsPlan *plan)
{
	int ret;

	mutex_lock(&bsxe_kms_crtc_lock);
	ret = bsxe_kms_light_locked(h, mode, fb, plan);
	mutex_unlock(&bsxe_kms_crtc_lock);
	return ret;
}

/* Head mutex held: CRTC off, connector and plane detached; a pending flip's event is sent by the engine. */
static int bsxe_kms_off(struct bsxe_kms_head *h)
{
	struct bsxe_kms_req r = { .kind = BSXE_KMS_DISABLE, .crtc = h->crtc };
	uint32_t before;
	int ret;

	if (!h->crtc)
		return 0;
	bsxe_kms_vbl_stop(h);
	before = bsxe_kms_head_pipes(h);
	ret = bsxe_kms_atomic(h, &r);
	if (ret) {
		bsxe_kms_vbl_attach(h, h->crtc);
		return ret;
	}
	h->crtc = NULL;
	WRITE_ONCE(h->hold_off, false);
	h->standby_off = false;	/* no CRTC is left for the standby exit to relight */
	h->back_armed = false;
	bsxe_kms_join_changed(h, before);
	return 0;
}

/* ---------------------------------------------------------------------------------------------- VRR (#839) */

/* Head mutex held: the CRTC's vrr_enabled to `on` in a fastset of that property alone, as a KMS client sets
 * VRR_ENABLED without ALLOW_MODESET. With VRR already on and a floor other than the committed one (F2's fixed mode
 * to the twin and back), the same fastset recomputes Linux's vrr.* (vmax) with the new floor. Nothing to do without
 * a lit CRTC (a power-on or the next light syncs it again) or when the committed value is already `on` with the
 * floor it was computed with. #968 VRR12: joined pipes take the same commit; the property is the head's CRTC's (the
 * joiner primary), Linux copies the computed vrr.* to the secondaries and fork edit E-DISP-VRR-JOINER keeps the
 * transcoder's VRR registers and the push with the primary. */
static int bsxe_kms_vrr_apply(struct bsxe_kms_head *h, bool on)
{
	struct bsxe_kms_req r = { .kind = BSXE_KMS_VRR, .crtc = h->crtc, .vrr_on = on };
	char pairs[160];
	int ret;

	if (!h->crtc || !h->crtc->state->active)
		return 0;
	r.vrr_recompute = on && h->crtc->state->vrr_enabled && h->vrr_floor_done != READ_ONCE(h->vrr.floor_hz);
	if (h->crtc->state->vrr_enabled == on && !r.vrr_recompute)
		return 0;
	ret = bsxe_kms_atomic(h, &r);
	h->vrr.commits++;
	if (ret == -EINVAL) {
		h->vrr.failed++;
		r.vrr_modeset = true;	/* as a KMS client retries the property with ALLOW_MODESET */
		bsxe_kms_vbl_stop(h);	/* as before any commit that may modeset the head's CRTC */
		ret = bsxe_kms_atomic(h, &r);
		if (h->crtc->state->active)
			bsxe_kms_vbl_attach(h, h->crtc);
		if (!ret) {
			h->vrr.modesets++;
			bsxe_kms_sync_arm(h);
		}
	} else if (ret) {
		h->vrr.failed++;
	}
	h->vrr.ret = ret;
	h->vrr.on = h->crtc->state->vrr_enabled;
	if (!ret && h->vrr.on)
		h->vrr_floor_done = READ_ONCE(h->vrr.floor_hz);
	memset(&h->vrr.linux_state, 0, sizeof(h->vrr.linux_state));
	if (h->vrr.on)
		bsxe_kms_vrr_state(h->crtc, &h->vrr.linux_state);
	/* The frame limits a flip set belong to the VRR state they were set in: after a change the window is the mode's
	 * own [vmin, vmax] again, as Apple's hwSetMode programs it from the timing (hwEnableVRR, ICL framebuffer). */
	h->vrr.limits_set = h->vrr.limit_min_lines = h->vrr.limit_max_lines = 0;
	snprintf(pairs, sizeof(pairs), "what=kms-vrr slot=%u on=%d floor=%u enable=%u vmin=%u vmax=%u flipline=%u "
		 "guardband=%u", h->slot, on, h->vrr.floor_hz, h->vrr.linux_state.enable, h->vrr.linux_state.vmin,
		 h->vrr.linux_state.vmax, h->vrr.linux_state.flipline, h->vrr.linux_state.guardband);
	bsxe_log_v1("step", ret, pairs);
	return ret;
}

/* Head mutex held: what the head's commits want (the twin macOS set, or F2 for this slot) and the floor F2 passes
 * Linux, then the CRTC's vrr_enabled to match. No-op on a boot without the VRR boot arguments. */
static void bsxe_kms_vrr_sync(struct bsxe_kms_head *h)
{
	bool f2 = (READ_ONCE(bsxe_kms.vrr_f2) >> h->slot) & 1;
	uint32_t floor = bsxe_kms_vrr_f2_floor_hz((uint32_t)h->mode.clock, (uint32_t)h->mode.htotal,
						  (uint32_t)h->mode.vtotal);	/* #977: the head's mode, set before this */

	if (!READ_ONCE(bsxe_kms_vrr_any))
		return;
	h->vrr.offer = READ_ONCE(bsxe_kms.vrr_offer) != 0;
	h->vrr.f2 = f2;
	h->vrr.want = h->vrr.twin || f2;
	WRITE_ONCE(h->vrr.floor_hz, !h->vrr.twin && f2 ? floor : 0);
	bsxe_kms_vrr_apply(h, h->vrr.want);
}

/* #838: a mode of the snapshot may carry BSXE_KMS_MODE_VRR: the offer is on and Linux calls the sink capable
 * (#968 VRR12: also a mode on joined pipes). */
static bool bsxe_kms_vrr_offered(const struct bsxe_kms_head *h)
{
	return READ_ONCE(bsxe_kms.vrr_offer) && (h->snap.vrr & BSXE_KMS_VRR_CAPABLE);
}

int bsxe_kms_vrr_floor_hz(const struct drm_connector *connector)
{
	int i;

	for (i = 0; i < BSXE_KMS_SLOTS; i++)
		if (bsxe_kms.heads[i].connector == connector)
			return (int)READ_ONCE(bsxe_kms.heads[i].vrr.floor_hz);
	return 0;
}

/* ---------------------------------------------------------------------------------------------- claim, check */

static uint32_t bsxe_kms_refresh_mhz(const struct drm_display_mode *m)
{
	uint64_t pixels = (uint64_t)m->htotal * m->vtotal;

	return pixels ? (uint32_t)(((uint64_t)m->clock * 1000000ull + pixels / 2) / pixels) : 0;
}

/* The snapshot mode the claim commits: the adopted mode when it is listed, else the listed mode of the same size
 * with the closest refresh, first wins (Linux's fixed-mode choice, intel_panel.c:66-97); the firmware's 60 Hz
 * timing (355,501 kHz) is not the EDID's (355,500 kHz), PLAN-xe-internal section 1.3. -1: none of that size. */
static int bsxe_kms_claim_index(const struct bsxe_kms_head *h)
{
	uint32_t want = bsxe_kms_refresh_mhz(&h->mode), best_diff = ~0u, i;
	int best = bsxe_kms_mode_index(h);

	if (best >= 0)
		return best;
	for (i = 0; i < h->snap.modeCount; i++) {
		uint32_t r = bsxe_kms_refresh_mhz(&h->modes[i]);
		uint32_t diff = r > want ? r - want : want - r;

		if (h->modes[i].hdisplay != h->mode.hdisplay || h->modes[i].vdisplay != h->mode.vdisplay ||
		    diff >= best_diff)
			continue;
		best = (int)i;
		best_diff = diff;
	}
	return best;
}

/* Head mutex held. G11: drm_atomic_check_only of snapshot mode `index` with the head buffer when its size fits
 * (else no plane), on the head's CRTC or the first free one, in setMode's order (bsxe_kms_first_crtc), whose check
 * passes. Nothing is committed. #121 B2b: the
 * CRTC's active state is the one setMode would commit (bsxe_kms_light: inactive while DPMS off was asked), so a
 * check while the display sleeps no longer counts the wake as the mode change's modeset (active_changed). */
/* note: the #121 fastset note and the #127 joiner record of the check op; a snapshot's planning check has neither. */
static int bsxe_kms_check_noted(struct bsxe_kms_head *h, uint32_t index, struct BsxeKmsPlan *out, bool note)
{
	struct bsxe_kms_req r = { .kind = BSXE_KMS_MODESET, .active = !h->power_off, .check_only = true, .plan = out,
				  .note = note };
	struct drm_crtc *crtc;
	uint32_t free_crtcs;
	int ret = -ENOSPC;

	if (!h->snap.connected)
		return -ENODEV;
	if (index >= h->snap.modeCount)
		return -EINVAL;
	r.mode = &h->modes[index];
	if (h->buffer && h->buffer->width == (u32)r.mode->hdisplay && h->buffer->height == (u32)r.mode->vdisplay)
		r.fb = h->buffer;
	if (note && READ_ONCE(bsxe_kms.ext_joiner)) {
		h->join.check_joiner = 0;
		r.joiner = &h->join.check_joiner;
	}
	if (h->crtc) {
		/* #127 X4: the CRTC setMode would take, so the check sees the move a joined mode needs */
		r.crtc = READ_ONCE(bsxe_kms.ext_joiner) ? bsxe_kms_lit_target(h, r.mode, &r.old_crtc) : h->crtc;
		return bsxe_kms_atomic(h, &r);
	}
	free_crtcs = bsxe_kms_free_crtcs(h);
	while ((crtc = bsxe_kms_first_crtc(h, &free_crtcs))) {
		r.crtc = crtc;
		ret = bsxe_kms_atomic(h, &r);
		if (!ret)
			break;
	}
	return ret;
}

static int bsxe_kms_check(struct bsxe_kms_head *h, uint32_t index, struct BsxeKmsPlan *out)
{
	return bsxe_kms_check_noted(h, index, out, true);
}

/* #128 X5b-3, head mutex held: a deep head's planned pipe depth for each listed mode (the check op's plan, forced as
 * a modeset would be), computed once per snapshot epoch; 0 for a mode Linux refuses. */
static void bsxe_kms_mode_bpps(struct bsxe_kms_head *h, struct BsxeKmsSnapshot *out)
{
	uint32_t i;

	if (!h->deep || !h->snap.connected)
		return;
	if (!h->bpp_valid || h->bpp_epoch != h->snap.epoch) {
		for (i = 0; i < h->snap.modeCount && i < BSXE_KMS_MAX_MODES; i++) {
			struct BsxeKmsPlan plan = { 0 };

			h->mode_bpp[i] = bsxe_kms_check_noted(h, i, &plan, false) ? 0 : (uint8_t)plan.pipeBpp;
		}
		h->bpp_epoch = h->snap.epoch;
		h->bpp_valid = true;
	}
	for (i = 0; i < out->modeCount && i < BSXE_KMS_MAX_MODES; i++)
		out->modes[i].pipeBpp = h->mode_bpp[i];
}

/* ---------------------------------------------------------------------------------------------- ops */

/* #120 A1: the snapshot mode the rate policy wants at the claim, read the way drm_connector_pick_cmdline_mode reads
 * video=WxH@R (drm_client_modeset.c:168-215): the first listed mode of the adopted size whose refresh rounds to
 * claim_hz; claim_hz 0 (no boot-arg): the highest refresh listed at that size, first wins. -1: none. */
static int bsxe_kms_wanted_index(const struct bsxe_kms_head *h)
{
	uint32_t want_hz = READ_ONCE(bsxe_kms.claim_hz), best_r = 0, i;
	int best = -1;

	for (i = 0; i < h->snap.modeCount; i++) {
		uint32_t r = bsxe_kms_refresh_mhz(&h->modes[i]);

		if (h->modes[i].hdisplay != h->mode.hdisplay || h->modes[i].vdisplay != h->mode.vdisplay)
			continue;
		if (want_hz && (r + 500) / 1000 == want_hz)
			return (int)i;
		if (!want_hz && r > best_r) {
			best = (int)i;
			best_r = r;
		}
	}
	return best;
}

/* Head mutex held. G1a: the claim of a CRTC xe adopted lit from the firmware, one blocking commit on the head buffer
 * (the adopted RAM-block framebuffer, or one over the bind's memory), modeset allowed. A head without an adopted
 * CRTC, or one already committed, has nothing to claim. #120 A1: the commit takes the wanted mode when Linux's check
 * of it passes (nothing written); a refused check or a failed commit claims the adopted mode's index instead, in
 * the same call (PLAN-seamless-120 section 1.4 items 1-2). */
static int bsxe_kms_claim(struct bsxe_kms_head *h)
{
	struct bsxe_kms_claim_record *c = &bsxe_kms.claim;
	struct drm_framebuffer *fb;
	ktime_t t0;
	int index, fallback;
	bool lit = false;

	if (!h->crtc || h->claimed)
		return 0;
	fb = h->buffer;
	if (!fb) {
		pr_err("bsxe_kms: slot %u: claim: no head buffer\n", h->slot);
		return -ENOENT;
	}
	fallback = bsxe_kms_claim_index(h);
	memset(c, 0, sizeof(*c));
	c->slot = h->slot;
	c->wanted = bsxe_kms_wanted_index(h);
	index = fallback;
	t0 = ktime_get();
	if (c->wanted >= 0 && c->wanted != fallback) {
		c->check_rc = bsxe_kms_check(h, (uint32_t)c->wanted, &c->plan);
		if (!c->check_rc) {
			c->commit_rc = bsxe_kms_light(h, &h->modes[c->wanted], fb, &c->plan);
			lit = !c->commit_rc;
			if (lit)
				index = c->wanted;
		}
	}
	c->mode = index;
	if (!lit)
		c->ret = bsxe_kms_light(h, index >= 0 ? &h->modes[index] : &h->mode, fb, &c->plan);
	c->us = (uint64_t)ktime_to_ns(ktime_sub(ktime_get(), t0)) / 1000;
	c->count++;
	pr_info("bsxe_kms: slot %u: claim %dx%d mode %d (wanted %d, check %d, commit %d): %d, %s, %u kHz x%u, %u bpp, "
		"cdclk %u (%llu us)\n", h->slot, h->mode.hdisplay, h->mode.vdisplay, index, c->wanted, c->check_rc,
		c->commit_rc, c->ret, c->plan.modeset ? "modeset" : "fastset", c->plan.portClockKHz, c->plan.lanes,
		c->plan.pipeBpp, c->plan.cdclkKHz, (unsigned long long)c->us);
	if (c->ret)
		return c->ret;
	if (index >= 0)
		drm_mode_copy(&h->mode, &h->modes[index]);
	drm_mode_copy(&h->default_mode, &h->mode);
	h->has_default = true;
	h->claimed = true;
	h->recovering = h->dead = false;
	bsxe_kms_vrr_sync(h);	/* #839: F2 turns VRR on once the claim has the CRTC */
	return 0;
}

static void bsxe_kms_pm_count(uint32_t *counter)
{
	mutex_lock(&bsxe_kms_pm_lock);
	(*counter)++;
	mutex_unlock(&bsxe_kms_pm_lock);
}

/* #684 H2.3: while the bridge is suspended an op waits here, outside the head mutex, until the resume (bounded); the
 * head works (gamma, sync check) pass wait false and are skipped instead, since bsxe_kms_pm_suspend cancels them
 * synchronously. Linux has user space frozen across the transition; this wait is the freezer for the framebuffer's
 * calls. */
static struct bsxe_kms_head *bsxe_kms_lock_head_pm(void *head, bool wait)
{
	struct bsxe_kms_head *h = head;
	bool waited = false;

	mutex_lock(&h->lock);
	while (READ_ONCE(bsxe_kms.pm_suspended)) {
		mutex_unlock(&h->lock);
		if (!wait)
			return NULL;
		if (!wait_event_timeout(bsxe_kms.pm_wq, !READ_ONCE(bsxe_kms.pm_suspended),
					msecs_to_jiffies(BSXE_KMS_PM_WAIT_MS))) {
			bsxe_kms_pm_count(&bsxe_kms.pm.timeouts);
			return NULL;
		}
		waited = true;
		mutex_lock(&h->lock);
	}
	if (waited)
		bsxe_kms_pm_count(&bsxe_kms.pm.waits);
	h->pm_waited = waited;
	if (h->bound && !bsxe_kms.gone)
		return h;
	mutex_unlock(&h->lock);
	return NULL;
}

static struct bsxe_kms_head *bsxe_kms_lock_head(void *head)
{
	return bsxe_kms_lock_head_pm(head, true);
}

static int bsxe_kms_op_snapshot(void *head, struct BsxeKmsSnapshot *out)
{
	struct bsxe_kms_head *h = bsxe_kms_lock_head(head);
	int current_index;
	uint32_t i;

	if (!h)
		return -ENODEV;
	*out = h->snap;
	current_index = bsxe_kms_mode_index(h);
	if (current_index >= 0)
		out->modes[current_index].flags |= BSXE_KMS_MODE_FLAG_CURRENT;
	for (i = 0; h->has_default && i < out->modeCount; i++)
		if (drm_mode_equal(&h->modes[i], &h->default_mode)) {
			out->modes[i].flags |= BSXE_KMS_MODE_FLAG_DEFAULT;
			break;
		}
	bsxe_kms_mode_bpps(h, out);
	/* contract version 11: HDR10 needs ten bits per colour in the pipe, as Linux forces for HDR (bsxe_kms_hdr_offered) */
	for (i = 0; bsxe_kms_hdr_offered(h) && i < out->modeCount; i++)
		if (out->modes[i].pipeBpp >= 30)
			out->modes[i].flags |= BSXE_KMS_MODE_FLAG_HDR10;
	mutex_unlock(&h->lock);
	return 0;
}

/* Head mutex held: #47 R3's record of one setMode and its ring line (the commit kind and link plan Linux computed). */
static void bsxe_kms_mode_account(struct bsxe_kms_head *h, uint32_t index, int ret, ktime_t t0,
				  const struct BsxeKmsPlan *plan, bool kept, uint32_t commits)
{
	struct bsxe_kms_mode_record *m = &h->modesets;
	ktime_t done = ktime_get();
	uint64_t us = (uint64_t)ktime_to_ns(ktime_sub(done, t0)) / 1000;
	const char *kind = ret ? "none" : !commits ? "same" : plan->modeset ? "modeset" : "fastset";
	char pairs[200];

	m->count++;
	if (ret)
		m->failed++;
	m->mode = (int32_t)index;
	m->ret = ret;
	m->us = us;
	m->at_ns = (uint64_t)ktime_to_ns(done);
	if (us > m->max_us)
		m->max_us = us;
	m->plan = *plan;
	m->kept = kept;
	m->commits = commits;
	if (kept)
		m->kept_count++;
	snprintf(pairs, sizeof(pairs), "what=kms-mode slot=%u index=%u kind=%s plane=%s commits=%u us=%llu port-clock=%u "
		 "lanes=%u bpp=%u dsc=%u cdclk=%u vtotal=%d", h->slot, index, kind, kept ? "kept" : ret ? "none" : "ram",
		 commits, (unsigned long long)us, plan->portClockKHz, plan->lanes, plan->pipeBpp, plan->dsc,
		 plan->cdclkKHz, ret ? 0 : h->mode.vtotal);
	bsxe_log_v1("step", ret, pairs);
}

/* Head mutex held. The head buffer can be lit with mode `m` as it is: it has the mode's active size, or it is a
 * scaled source (#1043) and `m` has the active size of the mode the source is scaled to. */
static bool bsxe_kms_buffer_fits(const struct bsxe_kms_head *h, const struct drm_display_mode *m)
{
	if (!h->buffer)
		return false;
	if (h->src_w)
		return m->hdisplay == h->mode.hdisplay && m->vdisplay == h->mode.vdisplay;
	return h->buffer->width == (u32)m->hdisplay && h->buffer->height == (u32)m->vdisplay;
}

/* Head mutex held. #121 B2: mode `index` may keep the plane: the head is lit and claimed (no inherited state, link
 * not dead, no DPMS off or hold), the mode has the current size, and memory/pitch are the current head buffer's.
 * #1043: width x height is the request's buffer size (the mode's own for setMode and setModeFormat), which must be
 * the head buffer's too: the same memory at another size is another framebuffer. */
static bool bsxe_kms_rate_only(const struct bsxe_kms_head *h, uint32_t index, void *memory, uint64_t pitch,
			       uint32_t format, uint32_t width, uint32_t height)
{
	const struct drm_display_mode *m = &h->modes[index];

	return h->crtc && h->claimed && !h->dead && !h->power_off && !h->hold_off && h->crtc->state->active &&
	       h->buffer && memory && memory == h->memory && pitch == h->pitch && format == h->format &&
	       h->buffer->width == width && h->buffer->height == height &&
	       m->hdisplay == h->mode.hdisplay && m->vdisplay == h->mode.vdisplay;
}

/* #121 B2: a mode of the current size on the current head buffer is first one commit of the CRTC's mode alone with
 * no modeset allowed; the current mode again is no commit. Linux refusing it (-EINVAL: it needs a modeset) leads to
 * today's path; another error is returned with the head as it was. The kept path stops nothing: the plane keeps its
 * surface (the plane state's framebuffer reference keeps it alive, bsxe_kms_nub.cpp) and the vblank work stays
 * scheduled on the same CRTC. Version 3 callers get 1 for it. #128 X5b-1: setMode is setModeFormat with 'BGRA'; a new
 * format on the same mode is a new head buffer in today's blocking commit, which Linux makes a plane update (PLAN-x5b
 * section 5.4: mode and connector unchanged, so no modeset is computed).
 * Contract version 11: BSXE_KMS_MODE_HDR10 in `mode` is the HDR10 state the head has after the call. A request whose
 * state is not the one the pipe signals never takes the rate-only path, which leaves the connector state alone: it
 * goes through bsxe_kms_light, whose modeset request carries the properties (bsxe_kms_hdr_fill). The new state is
 * stored before that commit, so the bridge's own later modesets carry it, and taken back when the commit fails. */
static int bsxe_kms_set_mode(void *head, uint32_t epoch, uint32_t mode, void *memory, uint64_t pitch, uint32_t format,
			     uint32_t src_w, uint32_t src_h)
{
	struct bsxe_kms_head *h = bsxe_kms_lock_head(head);
	struct BsxeKmsPlan plan = { 0 };
	struct drm_framebuffer *fb;
	ktime_t t0 = ktime_get();
	uint32_t commits = 0, index = mode & ~(BSXE_KMS_MODE_VRR | BSXE_KMS_MODE_HDR10);
	bool kept = false, vrr = (mode & BSXE_KMS_MODE_VRR) != 0, hdr = (mode & BSXE_KMS_MODE_HDR10) != 0;
	struct drm_property_blob *hdr_blob = NULL;
	struct hdr_output_metadata hdr_meta = { 0 };	/* bsxe_kms_hdr_blob fills it for an HDR10 request; read only then */
	int ret;

	if (!h)
		return -ENODEV;
	if (epoch != h->snap.epoch)
		ret = -ESTALE;
	else if (!h->snap.connected)
		ret = -ENODEV;
	else if (index >= h->snap.modeCount)
		ret = -EINVAL;
	else if (vrr && !bsxe_kms_vrr_offered(h)) {
		ret = -EINVAL;	/* #838: a twin the bridge did not offer */
		h->vrr.refused++;
		h->vrr.ret = ret;
	} else if (hdr && !(bsxe_kms_hdr_offered(h) && h->mode_bpp[index] >= 30 && h->bpp_valid &&
			    h->bpp_epoch == h->snap.epoch)) {
		ret = -EINVAL;	/* a mode the snapshot did not flag BSXE_KMS_MODE_FLAG_HDR10 */
		h->hdr.refused++;
	} else if (hdr && IS_ERR(hdr_blob = bsxe_kms_hdr_blob(h, &hdr_meta))) {
		ret = (int)PTR_ERR(hdr_blob);
		hdr_blob = NULL;
	} else {
		/* the HDR10 state and blob before the request; one of the two blobs is dropped at the end */
		const bool hdr_was = h->hdr.on, hdr_same = hdr == h->hdr.sent;
		struct drm_property_blob *hdr_old = h->hdr.blob;
		/* #1043: the buffer's size, the mode's own unless setModeSource gave another (a scaled source) */
		const bool scaled = src_w && src_h && (src_w != (uint32_t)h->modes[index].hdisplay ||
						       src_h != (uint32_t)h->modes[index].vdisplay);
		const uint32_t width = scaled ? src_w : (uint32_t)h->modes[index].hdisplay;
		const uint32_t height = scaled ? src_h : (uint32_t)h->modes[index].vdisplay;

		ret = -EINVAL;
		h->hdr.on = hdr;
		h->hdr.blob = hdr_blob;
		/* #839: VRR goes off in its own fastset before any commit of another mode or buffer, on again after */
		if (!(hdr_same && bsxe_kms_rate_only(h, index, memory, pitch, format, width, height) &&
		      drm_mode_equal(&h->modes[index], &h->mode)))
			bsxe_kms_vrr_apply(h, false);
		if (hdr_same && bsxe_kms_rate_only(h, index, memory, pitch, format, width, height)) {
			struct bsxe_kms_req r = { .kind = BSXE_KMS_RATE, .crtc = h->crtc, .mode = &h->modes[index],
						  .plan = &plan, .note = true };

			ret = 0;
			if (!drm_mode_equal(&h->modes[index], &h->mode)) {
				ret = bsxe_kms_atomic(h, &r);
				commits++;
			}
			kept = !ret;
			if (kept)
				drm_mode_copy(&h->mode, &h->modes[index]);
		}
		if (ret == -EINVAL) {
			memset(&plan, 0, sizeof(plan));
			fb = bsxe_kms_fb_create(memory, width, height, pitch, format, &ret);
			if (fb) {
				commits++;
				ret = bsxe_kms_light(h, &h->modes[index], fb, &plan);
			}
			if (fb && ret)
				bsxe_kms_fb_put(fb);
			else if (fb) {
				if (h->buffer)
					bsxe_kms_fb_put(h->buffer);
				h->buffer = fb;
				h->memory = memory;
				h->pitch = pitch;
				h->format = format;
				h->src_w = scaled ? width : 0;
				h->src_h = scaled ? height : 0;
				drm_mode_copy(&h->mode, &h->modes[index]);
				h->claimed = true;
				h->recovering = h->dead = false;
			}
		}
		if (!ret)
			h->vrr.twin = vrr;
		if (ret) {
			h->hdr.on = hdr_was;
			h->hdr.blob = hdr_old;
			drm_property_blob_put(hdr_blob);
		} else {
			drm_property_blob_put(hdr_old);
			if (hdr) {
				h->hdr.meta = hdr_meta;
				h->sdp.valid = 0;	/* the GMP slot is Linux's while HDR10 is on (contract version 11) */
			}
			if (hdr != hdr_was)
				h->hdr.changes++;
		}
		bsxe_kms_vrr_sync(h);	/* the new mode's VRR, or the old one's again after a failure */
	}
	if (!ret && commits && h->back_armed) {
		/* #650: the first mode WindowServer sets once the joined mode is withheld; another one is a mode picked
		 * by hand, which the return leaves alone */
		if (!h->back_forced) {
			h->back_forced = true;
			drm_mode_copy(&h->back_forced_mode, &h->mode);
		} else if (!drm_mode_equal(&h->back_forced_mode, &h->mode)) {
			h->back_armed = false;
		}
	}
	bsxe_kms_mode_account(h, index, ret, t0, &plan, kept, commits);
	mutex_unlock(&h->lock);
	return !ret && kept && h->version >= 3 ? 1 : ret;
}

static int bsxe_kms_op_set_mode(void *head, uint32_t epoch, uint32_t index, void *memory, uint64_t pitch)
{
	return bsxe_kms_set_mode(head, epoch, index, memory, pitch, BSXE_KMS_FORMAT_BGRA, 0, 0);
}

/* #128 X5b-1 (version 5) */
static int bsxe_kms_op_set_mode_format(void *head, uint32_t epoch, uint32_t index, void *memory, uint64_t pitch,
				       uint32_t format)
{
	return bsxe_kms_set_mode(head, epoch, index, memory, pitch, format, 0, 0);
}

/* #1043 (version 9): the head buffer has width x height pixels instead of the mode's active size. bsxe_kms_plane
 * commits it with the whole buffer as the source and the whole mode as the destination, so Linux assigns the pipe's
 * plane scaler (skl_update_scaler_plane) and its check enforces the source size and ratio limits; a refusal comes
 * back as that check's error with the head as it was. */
static int bsxe_kms_op_set_mode_source(void *head, uint32_t epoch, uint32_t index, void *memory, uint64_t pitch,
				       uint32_t format, uint32_t width, uint32_t height)
{
	if (!width || !height)
		return -EINVAL;
	return bsxe_kms_set_mode(head, epoch, index, memory, pitch, format, width, height);
}

static int bsxe_kms_op_disable(void *head)
{
	struct bsxe_kms_head *h = bsxe_kms_lock_head(head);
	bool declined;
	int ret;

	if (!h)
		return -ENODEV;
	/* #650 X8b: a lit, reported head the framebuffer turns off needs no pipe while its sink stays. Not the offline
	 * mode set on an unlit or unreported head (BigSurfHeadFramebuffer::setModeGated): a waiting head still needs
	 * one, and a framebuffer that does not want an unlit head says so with bsxe_kms_op_reclaim (want 0). Set before
	 * the off, whose pipe change runs the pass that reads it. */
	declined = h->declined;
	if (h->crtc && h->snap.connected)
		WRITE_ONCE(h->declined, true);
	ret = bsxe_kms_off(h);
	if (ret)
		WRITE_ONCE(h->declined, declined);
	mutex_unlock(&h->lock);
	return ret;
}

/* Version 10 `reclaim`: the framebuffer says whether it wants a head that is not lit while its sink is connected
 * (the panel's, from the lid; the bridge has no lid input). Called on the framebuffer's work loop before it raises
 * its connect change; sleeps on the head mutex behind a modeset or the hotplug pass. Runs no commit and no detect
 * (test_lid_open_reclaims_pipe holds that count).
 *
 * want != 0, the head is wanted lit again (the lid opened). It ends the decline (which implies the newest pass read
 * the sink connected), so bsxe_kms_join_reserved counts the head again, and the pass scheduled here withdraws the
 * joined modes that leave it no pipe. When such a mode holds every pipe the head could take
 * (bsxe_kms_join_blocked), the head is held unreported, as a sink plugged in that state is; a pass since the joined
 * mode was lit holds it already (bsxe_kms_join_settle, which also ends the wait and reports the head), and the
 * wait's clock and bound restart here, where something first waits for the pipe. A head no pass has held yet gets
 * its disconnected snapshot here and not from the scheduled pass, because the caller's connect change follows at
 * once: WindowServer must latch a disconnected head, and a setMode from the snapshot it still holds must answer
 * -ESTALE, not find every CRTC taken. Returns 1 while the head is held, else 0.
 *
 * want == 0, the unlit head is not wanted (the lid closed again before the panel was lit, or while it was held). The
 * decline is recorded as bsxe_kms_op_disable records it for a lit head: bsxe_kms_join_reserved stops counting the
 * head, bsxe_kms_yield_crtc moves nothing for it, and the pass scheduled here lists the other heads' joined modes
 * again (bsxe_kms_join_back returns a head to the joined mode it gave up). Without it the head would stay counted
 * until its next light, which a closed lid never asks for, and a monitor would stay without its joined mode for as
 * long as the lid is closed. bsxe_kms_op_disable cannot record this for an unlit head: the framebuffer's offline mode
 * set also reaches a head it still wants (one latched disconnected while it waits for a pipe, lid open), and a
 * decline there would stop the count that makes the other head give the pipe up, so the panel would stay dark with
 * the lid open. `waiting` is left as it is: while a joined mode has the head's pipes the pass keeps it unreported,
 * and reports it when a pipe is free, as it does for a head disabled while lit. A lit head is not changed; its
 * disable follows. Returns 0. */
static int bsxe_kms_op_reclaim(void *head, uint32_t want)
{
	struct bsxe_kms_head *h = bsxe_kms_lock_head(head);
	char line[96] = "";
	bool changed = false;
	int ret = 0;

	if (!h)
		return -ENODEV;
	if (!want) {
		if (!h->crtc && h->present && !h->declined) {
			WRITE_ONCE(h->declined, true);
			changed = true;
		}
	} else {
		if (!h->crtc && h->declined) {
			WRITE_ONCE(h->declined, false);
			if (bsxe_kms_join_blocked(h)) {
				bsxe_kms_join_wait_begin(h, line, sizeof(line));
				if (h->snap.connected)
					bsxe_kms_snap_absent(h);
			}
			changed = true;
		}
		ret = h->waiting;
	}
	/* without joined modes no other head's list depends on this one */
	if (changed && READ_ONCE(bsxe_kms.ext_joiner))
		mod_delayed_work(system_wq, &bsxe_kms.recheck, 0);
	mutex_unlock(&h->lock);
	if (line[0])
		bsxe_log_v1("step", 0, line);
	return ret;
}

/* Head mutex held: the power request's commit (bsxe_kms_op_power, a power-off recorded while suspended, and the
 * standby's off and relight). `fb`, for a power-on, is a framebuffer the same commit puts on the primary plane in
 * place of the one it shows: one DRM atomic request may set a CRTC's ACTIVE and a plane's FB_ID together, and
 * Linux's enable then lights the pipe on that framebuffer. NULL keeps the plane's framebuffer. A commit refused
 * with `fb` runs once more without it and *fb_rc takes that refusal: a framebuffer Linux's plane check does not
 * take costs the newer frame, never the relight. The caller sets *fb_rc to 0 beforehand; it is not written when
 * `fb` is NULL. */
static int bsxe_kms_power_fb_locked(struct bsxe_kms_head *h, uint32_t on, struct drm_framebuffer *fb, int *fb_rc)
{
	struct bsxe_kms_req r = { .kind = BSXE_KMS_POWER, .active = on != 0, .fb = on ? fb : NULL };
	int ret = on ? -ENODEV : 0;

	if (h->crtc) {
		bool was_active = h->crtc->state->active;

		r.crtc = h->crtc;
		/* #45 G7: the request is recorded before the commit, so a wake whose commit fails still counts as wanted
		 * on (the dark timer's guard); a failed off leaves the panel lit and is no request. The request also
		 * ends a hold's release (#107 ext3): the framebuffer's power state is the one wanted from here on. */
		WRITE_ONCE(h->power_off, !r.active);
		WRITE_ONCE(h->hold_off, false);
		bsxe_kms_vbl_stop(h);
		if (r.active && h->fail_wake) {
			/* #290: the operator's failed wake; the CRTC keeps the old (inactive) state, as after a refused commit */
			h->fail_wake = false;
			ret = -ETIMEDOUT;
			pr_info("bsxe_kms: slot %u: wake commit failed on request (%d)\n", h->slot, ret);
		} else {
			ret = bsxe_kms_atomic(h, &r);
			if (ret && r.fb) {
				*fb_rc = ret;
				r.fb = NULL;
				ret = bsxe_kms_atomic(h, &r);
			}
		}
		if (ret && !r.active)
			WRITE_ONCE(h->power_off, false);
		if (ret ? was_active : r.active)
			bsxe_kms_vbl_attach(h, h->crtc);
		if (!ret && r.active && !was_active)
			bsxe_kms_sync_arm(h);
		if (!ret && r.active)
			bsxe_kms_vrr_sync(h);	/* #839: a CRTC asleep at the last sync */
	}
	return ret;
}

static int bsxe_kms_power_locked(struct bsxe_kms_head *h, uint32_t on)
{
	return bsxe_kms_power_fb_locked(h, on, NULL, NULL);
}

/* Head mutex held: the framebuffer stated the power state it wants, which ends a standby hold on the head. Linux has
 * one DPMS owner, the compositor; here the standby controller turned the head off without it, so the framebuffer's
 * later request is the newer one and the standby exit must not undo it. */
static void bsxe_kms_standby_fb_request(struct bsxe_kms_head *h)
{
	if (!h->standby_off)
		return;
	h->standby_off = false;
	mutex_lock(&bsxe_kms_pm_lock);
	bsxe_kms.standby.fb_ended++;
	mutex_unlock(&bsxe_kms_pm_lock);
}

/* #684: a power-off while the bridge is suspended needs no wait: Linux's suspend already turned every CRTC off. It is
 * recorded (the request counts from here on, as a committed off would) and committed by bsxe_kms_pm_resume after
 * Linux restored its saved state, before any op that waited. True when recorded. */
static bool bsxe_kms_pm_defer_off(struct bsxe_kms_head *h)
{
	bool deferred = false;

	mutex_lock(&h->lock);
	if (READ_ONCE(bsxe_kms.pm_suspended) && h->bound && !bsxe_kms.gone) {
		h->pm_off = true;
		WRITE_ONCE(h->power_off, true);
		WRITE_ONCE(h->hold_off, false);
		bsxe_kms_standby_fb_request(h);
		deferred = true;
	}
	mutex_unlock(&h->lock);
	if (deferred)
		bsxe_kms_pm_count(&bsxe_kms.pm.offs);
	return deferred;
}

/* The awake edge of macOS display sleep (bsxe_kms_internal.h struct bsxe_kms_sleep_record): a framebuffer asks for
 * a head's power back, or the device leaves (bsxe_kms_client_unregister) and no framebuffer can ask any more.
 * Called by bsxe_kms_op_power before the relight's commit and before it takes the head mutex,
 * so the watcher learns of the wake while the commit, with its link training, is still ahead; the GT is put back
 * by the watcher's side meanwhile and no part of the power op waits for that. True when this request is the edge.
 *
 * Linux resumes the GT inside the compositor's own commit (intel_atomic_commit takes intel_display_rpm_get, which
 * runs xe_pm_runtime_resume to its end first). That order is needed there because the runtime-suspended GT has its
 * GuC stopped and its interrupts off. The standby stops neither: it leaves the GT with host RC6 enabled and no
 * forcewake reference held, which is the state Linux commits and submits in all the time, so the commit below
 * depends on nothing the watcher does. */
static bool bsxe_kms_sleep_wake(void)
{
	bool edge;

	mutex_lock(&bsxe_kms_pm_lock);
	edge = bsxe_kms.sleep.asleep;
	if (edge) {
		void (*watch)(uint32_t) = __atomic_load_n(&bsxe_kms.sleep_watch, __ATOMIC_ACQUIRE);

		bsxe_kms.sleep.asleep = 0;
		bsxe_kms.sleep.wakes++;
		bsxe_kms.sleep.wake_rc = 0;
		bsxe_kms.sleep.wake_us = 0;
		if (watch)
			watch(0);
	}
	mutex_unlock(&bsxe_kms_pm_lock);
	return edge;
}

/* The asleep edge: a framebuffer's power-off commit succeeded, and the caller (bsxe_kms_op_power) has released the
 * head mutex. The display is asleep when that leaves no head with an active CRTC; a head the standby holds off or
 * a held Type-C head is dark as well. Each head is read under its own mutex, one at a time, so the walk waits for
 * at most the commit another head is in. A head lit by another thread right after its turn makes the edge stale
 * by that one event; bsxe_kms_standby_asleep reads the heads again before the standby acts on it. */
static void bsxe_kms_sleep_note(void)
{
	int slot;

	for (slot = 0; slot < BSXE_KMS_SLOTS; slot++) {
		struct bsxe_kms_head *h = &bsxe_kms.heads[slot];
		bool lit;

		mutex_lock(&h->lock);
		lit = h->crtc && h->crtc->state->active;
		mutex_unlock(&h->lock);
		if (lit)
			return;
	}
	mutex_lock(&bsxe_kms_pm_lock);
	if (!bsxe_kms.sleep.asleep) {
		void (*watch)(uint32_t) = __atomic_load_n(&bsxe_kms.sleep_watch, __ATOMIC_ACQUIRE);

		bsxe_kms.sleep.asleep = 1;
		bsxe_kms.sleep.sleeps++;
		if (watch)
			watch(1);
	}
	mutex_unlock(&bsxe_kms_pm_lock);
}

/* The framebuffer's power op: IOFramebuffer's kIOPowerAttribute through the framebuffer's own work loop, on the
 * family's power thread, and the framebuffer's unbind. It blocks for the head mutex and one commit. For macOS
 * display sleep it is also where the standby learns of the two edges (bsxe_kms_sleep_note, bsxe_kms_sleep_wake);
 * neither waits for the standby, so the op takes no longer with a watcher than without one. */
static int bsxe_kms_op_power(void *head, uint32_t on)
{
	struct bsxe_kms_head *h;
	ktime_t start = ktime_get();
	bool wake;
	int ret;

	if (!on && READ_ONCE(bsxe_kms.pm_suspended) && bsxe_kms_pm_defer_off(head))
		return 0;
	wake = on && bsxe_kms_sleep_wake();
	h = bsxe_kms_lock_head(head);
	if (!h)
		ret = -ENODEV;
	else {
		bsxe_kms_standby_fb_request(h);
		ret = bsxe_kms_power_locked(h, on);
		/* The wake's relight of the internal panel starts the first-flip record, as the standby's own does. */
		if (wake && !ret && h->slot == 0)
			h->standby_first = true;
	}
	if ((on && h && h->pm_waited) || wake) {
		s64 ns = ktime_to_ns(ktime_sub(ktime_get(), start));

		mutex_lock(&bsxe_kms_pm_lock);
		if (h && h->pm_waited) {	/* #684 readout: a power-on issued while suspended */
			bsxe_kms.pm.power_on_waits++;
			bsxe_kms.pm.power_on_rc = ret;
		}
		if (wake) {
			bsxe_kms.sleep.wake_rc = ret;
			bsxe_kms.sleep.wake_us = ns > 0 ? (uint64_t)ns / 1000 : 0;
			if (!ret && h->slot == 0) {
				bsxe_kms.standby.first_flip = 0;
				bsxe_kms.standby.first_flip_rc = 0;
				bsxe_kms.standby.first_flip_us = 0;
				bsxe_kms.standby_lit = ktime_get();
			}
		}
		mutex_unlock(&bsxe_kms_pm_lock);
	}
	if (!h)
		return ret;
	mutex_unlock(&h->lock);
	if (!on && !ret)
		bsxe_kms_sleep_note();
	return ret;
}

/* #108 R2: the marks of the flip being timed (E-KMS-MARK/-PIN in intel_atomic_commit and xe's pin). Run
 * 20261112T103611 put the whole arm in the commit call (commit mean 68 ms, the waits on earlier commits 0), so the
 * commit is split at its own steps. Only bsxe_kms_op_flip sets bsxe_kms_marking, under the head mutex; flips are
 * serialized by it, and a commit of another thread meanwhile can only overwrite a mark of this one. */
static ktime_t bsxe_kms_marks[BSXE_KMS_MARKS_ALL];
static bool bsxe_kms_marking;

/* #702: where the timed flip's fill ran, for its slow-check record: at the idle point t1 (0) and at the fill mark
 * (1) the CPU, E-NMX-RUNCACHE's hit and miss counters (nmx_page.c) and the backoff count. One CPU read and three
 * loads per point; nothing is computed unless the flip turns out slow. */
int nmx_curcpu(void);
extern unsigned long long nmx_run_cache_stats[3];
static struct bsxe_kms_fill_point {
	int cpu;
	unsigned long long hits, misses;
	uint32_t backoffs;
} bsxe_kms_fill_at[2];

static void bsxe_kms_fill_point(int i)
{
	bsxe_kms_fill_at[i].cpu = nmx_curcpu();
	bsxe_kms_fill_at[i].hits = __atomic_load_n(&nmx_run_cache_stats[0], __ATOMIC_RELAXED);
	bsxe_kms_fill_at[i].misses = __atomic_load_n(&nmx_run_cache_stats[1], __ATOMIC_RELAXED);
	bsxe_kms_fill_at[i].backoffs = READ_ONCE(bsxe_kms_backoffs);
}

void bsxe_kms_mark(int mark)
{
	if (READ_ONCE(bsxe_kms_marking) && mark >= 0 && mark < BSXE_KMS_MARKS_ALL) {
		bsxe_kms_marks[mark] = ktime_get();
		if (mark == BSXE_KMS_MARK_FILLED)
			bsxe_kms_fill_point(1);
	}
}

static uint8_t bsxe_kms_u8(unsigned long long v)
{
	return v > 255 ? 255 : (uint8_t)v;
}

/* #702: one flip with a slow check step into the head's ring (head mutex held, the flipping thread) */
static void bsxe_kms_slow_check(struct bsxe_kms_flip_record *f, ktime_t t1, int step, uint64_t step_us,
				uint64_t fill_us, uint64_t check_us)
{
	struct bsxe_kms_slow_check *e = &f->slow[f->slow_recorded++ % BSXE_KMS_SLOW_CHECKS];
	const struct bsxe_kms_fill_point *a = &bsxe_kms_fill_at[0], *b = &bsxe_kms_fill_at[1];
	bool filled = bsxe_kms_marks[BSXE_KMS_MARK_FILLED] != 0;

	memset(e, 0, sizeof(*e));
	e->tick = bsxe_kms_tick(t1);
	e->tid = bsxe_kms_thread_id();
	e->seq = f->count + 1;
	e->step = (uint8_t)step;
	e->step_us = (uint32_t)min_t(uint64_t, step_us, 0xffffffffu);
	e->fill_us = (uint32_t)min_t(uint64_t, fill_us, 0xffffffffu);
	e->check_us = (uint32_t)min_t(uint64_t, check_us, 0xffffffffu);
	e->cpu_start = bsxe_kms_u8((unsigned long long)a->cpu);
	e->cpu_filled = filled ? bsxe_kms_u8((unsigned long long)b->cpu) : 255;
	e->cpu_end = bsxe_kms_u8((unsigned long long)nmx_curcpu());
	if (filled) {
		e->run_hits = bsxe_kms_u8(b->hits - a->hits);
		e->run_misses = bsxe_kms_u8(b->misses - a->misses);
	}
	e->backoffs = bsxe_kms_u8(READ_ONCE(bsxe_kms_backoffs) - a->backoffs);
}

/* Head mutex held. t0: entry, t1: idle (head mutex taken, armed flip latched), t2: commit returned. A mark that did
 * not fire takes the one before it, so its part counts 0. */
static void bsxe_kms_flip_account(struct bsxe_kms_head *h, ktime_t t0, ktime_t t1, ktime_t t2, uint64_t flush_ns,
				  int ret)
{
	static const uint8_t sample_part[BSXE_KMS_FLIP_PARTS] = {
		BSXE_KMS_SAMPLE_WAIT, BSXE_KMS_SAMPLE_CHECK, BSXE_KMS_SAMPLE_ENTER, BSXE_KMS_SAMPLE_PIN,
		BSXE_KMS_SAMPLE_PIN, BSXE_KMS_SAMPLE_PIN, BSXE_KMS_SAMPLE_PIN, BSXE_KMS_SAMPLE_PREPARE,
		BSXE_KMS_SAMPLE_SETUP, BSXE_KMS_SAMPLE_SWAP, BSXE_KMS_SAMPLE_QUEUE,
	};
	struct bsxe_kms_flip_record *f = &h->flips;
	struct bsxe_kms_flip_sample *s = NULL;
	ktime_t t[BSXE_KMS_FLIP_PARTS + 1];
	int i;

	if (ret) {
		f->failed++;
		return;
	}
	f->flush_us += flush_ns / 1000;
	if (flush_ns / 1000 > f->flush_max_us)
		f->flush_max_us = flush_ns / 1000;
	t[0] = t0;
	t[1] = t1;
	for (i = 0; i < BSXE_KMS_MARKS; i++)	/* parts check .. swap end at marks 0 .. 8 */
		t[i + 2] = bsxe_kms_marks[i] ? bsxe_kms_marks[i] : t[i + 1];
	t[BSXE_KMS_FLIP_PARTS] = t2;
	/* #702: the check part (t[1] .. t[2]) at its own marks; a mark that did not fire takes the one before it */
	{
		static const uint8_t check_mark[BSXE_KMS_CHECK_STEPS - 1] = {
			BSXE_KMS_MARK_FILLED, BSXE_KMS_MARK_CHECK_ENTER, BSXE_KMS_MARK_CHECK_MODESET,
			BSXE_KMS_MARK_CHECK_PLANES, BSXE_KMS_MARK_CHECK_GLOBAL, BSXE_KMS_MARK_CHECK_CRTCS,
			BSXE_KMS_MARK_CHECK_DONE,
		};
		ktime_t c = t[1], next;
		uint64_t slow_us = 0, fill_us = 0, check_sum = 0;
		int slow_step = -1;

		for (i = 0; i < BSXE_KMS_CHECK_STEPS; i++) {
			int64_t ns;
			uint64_t us;

			next = i < BSXE_KMS_CHECK_STEPS - 1 ? bsxe_kms_marks[check_mark[i]] : t[2];
			if (!next || next < c)
				next = c;
			ns = ktime_to_ns(ktime_sub(next, c));
			us = ns > 0 ? (uint64_t)ns / 1000 : 0;
			f->check_us[i] += us;
			if (us > f->check_max_us[i])
				f->check_max_us[i] = us;
			if (us >= BSXE_KMS_CHECK_SLOW_US) {
				f->check_slow[i]++;
				if (us > slow_us) {
					slow_us = us;
					slow_step = i;
				}
			}
			if (i == BSXE_KMS_CHECK_FILL)
				fill_us = us;
			check_sum += us;
			c = next;
		}
		if (slow_step >= 0)
			bsxe_kms_slow_check(f, t[1], slow_step, slow_us, fill_us, check_sum);
	}
	f->count++;
	h->last_tick = bsxe_kms_tick(t0);
	if (h->slot == 0) {
		int64_t total = ktime_to_ns(ktime_sub(t2, t0));

		s = &bsxe_kms.samples[bsxe_kms.sampled++ % BSXE_KMS_FLIP_SAMPLES];
		memset(s, 0, sizeof(*s));
		s->tick = h->last_tick;
		s->seq = f->count;
		s->total_us = total > 0 ? (uint32_t)min_t(uint64_t, (uint64_t)total / 1000, 0xffffffffu) : 0;
	}
	for (i = 0; i < BSXE_KMS_FLIP_PARTS; i++) {
		int64_t ns = ktime_to_ns(ktime_sub(t[i + 1], t[i]));
		uint64_t us = ns > 0 ? (uint64_t)ns / 1000 : 0;

		f->sum_us[i] += us;
		if (us > f->max_us[i])
			f->max_us[i] = us;
		if (s) {
			uint16_t *p = &s->part_us[sample_part[i]];

			*p = (uint16_t)min_t(uint64_t, (uint64_t)*p + us, 65535);
		}
	}
}

/* Section 2.2: geometry must equal the head's mode and pitch (else -EINVAL: the caller copies); a flip that
 * arrives while one is armed waits for that latch, at most two frame periods, else -EBUSY (refused). #128 X5b-1
 * (PLAN-x5b.md section 5.3): the framebuffer shown must be of the request's format (BGRA for a version-1..4 head, so
 * such a head flips XRGB8888 pins only); for a version-5 head the pin's own pitch must be the request's and the
 * head's pitch is compared only for pin == NULL (the head buffer); version 1-4 heads keep today's pitch rule. A
 * format other than the plane's is the same non-modeset commit: Linux's plane check takes it. */
static bool bsxe_kms_flip_ok(const struct bsxe_kms_head *h, const struct BsxeKmsFlip *request,
			     const struct drm_framebuffer *fb)
{
	uint32_t format = h->version >= 5 ? request->format : BSXE_KMS_FORMAT_BGRA;
	bool pitch_ok = h->version >= 5 && request->pin ? true : request->pitch == h->pitch;

	/* #1043: under a scaled source the plane's source rectangle is that buffer's size, and a flip keeps it */
	uint32_t width = h->src_w ? h->src_w : (uint32_t)h->mode.hdisplay;
	uint32_t height = h->src_h ? h->src_h : (uint32_t)h->mode.vdisplay;

	return request->width == width && request->height == height && pitch_ok &&
	       fb->width == request->width && fb->height == request->height && fb->pitches[0] == request->pitch &&
	       bsxe_kms_fb_format(fb) == format && request->done;
}

/* Head mutex held: the request's CRTC and framebuffer, checked; a flip in flight is waited for (section 2.3). */
static int bsxe_kms_flip_ready(struct bsxe_kms_head *h, const struct BsxeKmsFlip *request, struct bsxe_kms_req *r)
{
	r->crtc = h->crtc;
	r->fb = request->pin ? request->pin : h->buffer;
	if (!r->crtc || !r->crtc->state->active || !r->fb)
		return -ENODEV;
	if (!bsxe_kms_flip_ok(h, request, r->fb))
		return -EINVAL;
	if (!bsxe_kms_idle(h)) {
		/* The flip waited for may have its push kept for a later latch, and the timer that sends it needs
		 * the head mutex held here. */
		bsxe_kms_hold_push_now(h);
		if (!wait_event_timeout(h->flip_wq, bsxe_kms_idle(h), bsxe_kms_two_frames(h)))
			return -EBUSY;
	}
	return 0;
}

/* #841 VRR9: `lines` lines of the head's mode in mach units. */
static uint64_t bsxe_kms_lines_abs(const struct bsxe_kms_head *h, uint64_t lines)
{
	uint64_t abs = 0;

	nanoseconds_to_absolutetime(lines * (uint64_t)h->mode.htotal * 1000000ull / (uint64_t)h->mode.clock, &abs);
	return abs;
}

static void bsxe_kms_present_count(struct bsxe_kms_head *h, uint32_t outcome)
{
	switch (outcome) {
	case BSXE_KMS_PRESENT_FREE: h->vrr.present_free++; break;
	case BSXE_KMS_PRESENT_HONOURED: h->vrr.present_honoured++; break;
	case BSXE_KMS_PRESENT_PAST: h->vrr.present_past++; break;
	case BSXE_KMS_PRESENT_CLAMP_MAX: h->vrr.present_clamp_max++; break;
	case BSXE_KMS_PRESENT_CLAMP_MIN: h->vrr.present_clamp_min++; break;
	case BSXE_KMS_PRESENT_NO_FRAME: h->vrr.present_no_frame++; break;
	}
}

/* A push is left to hold.fine only when sending it with the commit would latch more than this before the aimed
 * latch: half of the 500 us within which BigSurfAccel's readout counts a latch as on time (VrrPresent.hpp
 * kOnTimeTicks). */
#define BSXE_KMS_HOLD_MIN_NS 250000ull

/* Head mutex held, on the VRR twin, before the flip's commit is queued. `aim` is the latch the flip asks for (mach
 * units, 0: none); `flipline` the latch a push gives when it is sent before the current frame's flipline (0: the
 * frame's start is not known); `latest` the latch of a frame nobody pushes, its end at vmax. A push sent with the
 * commit latches at `flipline`, or one guardband after it is sent once the flipline has passed (the vblank's end,
 * which is what DRM stamps and the flip's done carries). When that is earlier than `aim`, the commit is asked to
 * leave its push (hold, in struct bsxe_kms_head) and hold.fine sends it one guardband before `aim`: the call runs up
 * to BSXE_KMS_FINE_SLACK_NS plus its thread's dispatch after that, so the latch is at `aim` or that much later,
 * never earlier. An aim the timer could not reach before the frame ends at vmax by itself gets no timer: a push
 * sent after that end would shorten the next frame instead.
 * Linux has nothing like it: intel_pipe_update_end always pushes with the commit, because a KMS commit names no
 * time. Apple's framebuffer lands the latch on the requested time by programming the frame's length for it
 * (AppleIntelICLLPGraphicsFramebuffer computeTimestampsForTransaction, 25G241); only the time of Linux's own push
 * moves here, the transcoder's VRR registers stay as Linux computed them. */
static void bsxe_kms_hold_ask(struct bsxe_kms_head *h, uint64_t aim, uint64_t now, uint64_t flipline, uint64_t latest)
{
	const uint64_t guard = bsxe_kms_lines_abs(h, h->vrr.linux_state.guardband);
	uint64_t at_once = now + guard, min = 0, slack = 0, ns = 0;
	bool ask, timed;

	if (flipline > at_once)
		at_once = flipline;
	nanoseconds_to_absolutetime(BSXE_KMS_HOLD_MIN_NS, &min);
	nanoseconds_to_absolutetime(BSXE_KMS_FINE_SLACK_NS, &slack);
	ask = h->hold.fine && aim > at_once + min;
	timed = ask && aim + slack < latest;
	spin_lock(&h->flip_lock);
	h->hold.state = ask ? BSXE_KMS_HOLD_ASKED : BSXE_KMS_HOLD_NONE;
	h->hold.seq++;
	h->hold.at = timed ? aim - guard : 0;
	h->hold.until = ask ? latest - guard : 0;
	spin_unlock(&h->flip_lock);
	if (!timed)
		return;
	/* Armed before the commit is queued: a call that runs before the commit reaches its push finds ASKED, clears
	 * it, and the commit sends its own push. */
	absolutetime_to_nanoseconds(aim - guard - now, &ns);
	bsxe_kms_fine_arm(h->hold.fine, ns);
}

/* bsxe_kms_internal.h. Fork edit E-DISP-VRR-PUSH calls it from intel_vrr_send_push: the commit's thread (the flip
 * op's caller or Linux's commit worker), inside intel_pipe_update_end's vblank evasion, no head mutex. flip_lock is
 * the only lock taken; in this shim a spinlock is a mutex and the evasion runs with interrupts on (E-DISP-EVADE),
 * and its other holders keep it for a few assignments. */
bool bsxe_kms_push_held(struct drm_crtc *crtc)
{
	bool kept = false;
	int i;

	for (i = 0; i < BSXE_KMS_SLOTS; i++) {
		struct bsxe_kms_head *h = &bsxe_kms.heads[i];

		if (!crtc || h->crtc != crtc)	/* a head that was never bound has no CRTC and no lock yet */
			continue;
		spin_lock(&h->flip_lock);
		/* Past `until` the frame the flip aimed into has ended at vmax without it; kept now, the push would
		 * wait for a timer that has run, or for another longest frame. */
		kept = h->hold.state == BSXE_KMS_HOLD_ASKED && mach_absolute_time() < h->hold.until;
		/* Any other commit's push on this CRTC latches the flip's registers too, so nothing stays owed. */
		h->hold.state = kept ? BSXE_KMS_HOLD_KEPT : BSXE_KMS_HOLD_NONE;
		h->hold.kept += kept;
		spin_unlock(&h->flip_lock);
		break;
	}
	return kept;
}

/* Linux's push for the committed state of the head's CRTC, sent now (bsxe_kms_vrr_push: intel_vrr_send_push through
 * bsxe_intel_vrr_cursor_push, which bsxe_kms_push_held never holds back). Head mutex held. */
static void bsxe_kms_hold_push(struct drm_crtc *crtc)
{
	if (crtc->state->active && crtc->state->vrr_enabled)
		bsxe_kms_vrr_push(crtc);
}

/* Head mutex held, CRTC lock not held, before the caller waits for the head's armed flip (a blocking commit in
 * bsxe_kms_atomic_once, a joined CRTC's pointer move in bsxe_kms_cursor_move, the next flip in
 * bsxe_kms_flip_ready): a kept push is sent now, so the flip latches as Linux's commit would have latched it, at
 * the flipline or one guardband from here once that has passed, and the caller's wait is that long. A flip whose
 * commit has not reached its push yet (ASKED) is left to push itself. */
static void bsxe_kms_hold_push_now(struct bsxe_kms_head *h)
{
	struct drm_crtc *crtc = h->crtc;
	bool kept;

	if (!h->hold.fine)	/* no push is ever kept, and a head before its first bind has no flip_lock yet */
		return;
	spin_lock(&h->flip_lock);
	kept = h->hold.state == BSXE_KMS_HOLD_KEPT;
	h->hold.state = BSXE_KMS_HOLD_NONE;
	spin_unlock(&h->flip_lock);
	if (!kept || !crtc)
		return;
	drm_modeset_lock(&crtc->mutex, NULL);
	bsxe_kms_hold_push(crtc);
	drm_modeset_unlock(&crtc->mutex);
}

/* hold.fine's call (bsxe_kms_fine_alloc): a thread, no lock held. Sends the push a commit left to it, as
 * bsxe_kms_cursor_settle sends the pointer's: Linux's intel_vrr_send_push on the committed state under the head
 * mutex and the CRTC's lock. Either lock can be held for milliseconds by another op, and the flip can latch (at
 * vmax, or on that op's push) and the next flip be armed meanwhile, so the state is read again under the locks:
 * a push sent for a flip that already latched would end the next frame at its flipline. A suspended bridge is
 * skipped; the suspend's own commits push. */
static void bsxe_kms_hold_fine_fn(void *arg, uint64_t entered, uint64_t due, uint64_t soft)
{
	struct bsxe_kms_head *h = arg;
	uint64_t now = mach_absolute_time(), min = 0;
	struct drm_crtc *crtc;
	uint32_t seq;
	bool kept;

	(void)entered; (void)due; (void)soft;
	nanoseconds_to_absolutetime(BSXE_KMS_HOLD_MIN_NS, &min);
	spin_lock(&h->flip_lock);
	/* A call that an earlier flip's arm started can run after the next flip's ask: that flip's push is not due
	 * yet (its own call follows), or it has none. */
	if (!h->hold.at || now + min < h->hold.at) {
		spin_unlock(&h->flip_lock);
		return;
	}
	seq = h->hold.seq;
	if (h->hold.state == BSXE_KMS_HOLD_ASKED)
		h->hold.state = BSXE_KMS_HOLD_NONE;
	kept = h->hold.state == BSXE_KMS_HOLD_KEPT;
	spin_unlock(&h->flip_lock);
	if (!kept || !bsxe_kms_lock_head_pm(h, false))
		return;
	crtc = h->crtc;
	if (crtc) {
		drm_modeset_lock(&crtc->mutex, NULL);
		spin_lock(&h->flip_lock);
		kept = h->hold.state == BSXE_KMS_HOLD_KEPT && h->hold.seq == seq;
		if (kept) {
			h->hold.state = BSXE_KMS_HOLD_NONE;
			h->hold.timed += crtc->state->active && crtc->state->vrr_enabled;
		}
		spin_unlock(&h->flip_lock);
		if (kept)
			bsxe_kms_hold_push(crtc);
		drm_modeset_unlock(&crtc->mutex);
	}
	mutex_unlock(&h->lock);
}

/* The answer to a version-8 flip's present request (bsxe_kms.h, BsxeKmsFlipVrr). Head mutex held, the flip ready;
 * reads the clock and the CRTC's last vblank stamp, and never sleeps: the caller commits the flip right after it,
 * whatever the answer.
 * Linux has no present time in KMS. drm_atomic_nonblocking_commit returns without waiting for a time, and the
 * transcoder places the latch: the commit's intel_vrr_send_push (intel_pipe_update_end) ends the frame at the flipline
 * when it is sent before it and at once past it, and a frame nobody pushes ends at vmax. So a request for a time at or
 * before the flipline, the usual one from WindowServer, latches where it asked with Linux's commit as it is.
 * Not a wait in this call until the requested time: the caller is BigSurfAccel's display pipe (WindowServer's
 * submitting thread or the pipe work loop) inside the framebuffer's gate, which pointer moves, copies and gamma also
 * take, so every waited millisecond stalls all of them. A request later than the flipline is committed at once all
 * the same, and only its push waits, in bsxe_kms_hold_ask's timer.
 * What is reported and what is aimed at are two things, as in Apple's framebuffer (AppleIntelICLLPGraphicsFramebuffer
 * 25G241):
 *  - minFrame and maxFrame are the mode's own shortest and longest frame, Linux's vmin and vmax, for every flip.
 *    Apple's stamps carry getMinFrameTime(1) and getMaxFrameTime(1), the timing's limits, whatever the transaction
 *    asked (reportVRRTimeStampInfoInInterrupt; computeTimestampsForTransaction 0x41fa4-0x42014). WindowServer takes
 *    its display's shortest and longest frame from them at every report and calls the display variable-rate only
 *    while they differ (SkyLight CDDisplay::evaluate_vrr), so a window that followed the request would switch that
 *    off whenever WindowServer asked for one fixed length.
 *  - `target` is the requested time clamped into this frame's [start + shortest, start + longest], where shortest
 *    and longest come from the limits a flip last set and stay until a flip sets others (Apple's
 *    Validate_Populate_OS_Req_Min_Max keeps them in the framebuffer, written only under the transaction's limits
 *    bit): shortest = vmin + minLines unless outside [vmin, longest], longest = vmin + maxLines unless outside
 *    [shortest, vmax]; before any limits, the mode's [vmin, vmax]. start is the CRTC's last vblank.
 *  - The latch aimed at is the requested time itself, bounded by what the transcoder can do: this frame's
 *    [start + vmin, start + vmax], or the request (at most one vmax ahead) when the frame's start is not known.
 *    Not `target`: WindowServer asks for limits (0, 0), one fixed frame length, on every variable-rate flip and for
 *    a time two frames ahead when it skips a refresh; aimed at `target`, that flip would latch at the first
 *    flipline when it arrives before it and at the requested time when it arrives after (NO_FRAME, the window
 *    already over). No register follows the limits here, so the frame can always run to the requested time. */
static void bsxe_kms_present(struct bsxe_kms_head *h, const struct BsxeKmsFlip *request)
{
	struct BsxeKmsFlipVrr *v = h->version >= 8 ? request->vrr : NULL;
	uint64_t vmin, vmax, lo, hi, now, start, earliest, latest, aim = 0, flipline = 0, end = 0;
	ktime_t ts = 0;

	if (!v)
		return;
	v->vrr = 0;
	v->outcome = BSXE_KMS_PRESENT_NONE;
	v->minFrame = v->maxFrame = v->target = 0;
	vmin = h->vrr.linux_state.vmin;
	vmax = h->vrr.linux_state.vmax;
	if (!h->vrr.twin || !h->vrr.on || !h->vrr.linux_state.enable || vmax <= vmin || h->mode.clock <= 0)
		return;
	if (v->limits) {
		h->vrr.limits_set = 1;
		h->vrr.limit_min_lines = v->minLines;
		h->vrr.limit_max_lines = v->maxLines;
	}
	lo = vmin + (h->vrr.limits_set ? h->vrr.limit_min_lines : 0);
	hi = h->vrr.limits_set ? vmin + h->vrr.limit_max_lines : vmax;
	if (lo > hi)
		lo = vmin;
	if (hi < lo || hi > vmax)
		hi = vmax;
	if (lo > hi)	/* both past vmax */
		lo = vmin;
	v->vrr = 1;
	v->minFrame = bsxe_kms_lines_abs(h, vmin);
	v->maxFrame = bsxe_kms_lines_abs(h, vmax);
	now = mach_absolute_time();
	drm_crtc_vblank_count_and_time(h->crtc, &ts);
	/* Inside a vblank DRM's stamp is the projected end of that vblank, ahead of the clock; the frame's window is
	 * then measured from the request's arrival. Published timestamps keep the projected edge. */
	start = bsxe_kms_tick(ts);
	if (start > now)
		start = now;
	earliest = start + bsxe_kms_lines_abs(h, lo);
	latest = start + bsxe_kms_lines_abs(h, hi);
	if (!v->present) {
		v->outcome = BSXE_KMS_PRESENT_FREE;
	} else if (v->present <= now) {
		v->outcome = BSXE_KMS_PRESENT_PAST;
	} else if (!start || latest <= now) {
		v->outcome = BSXE_KMS_PRESENT_NO_FRAME;
		/* No frame to clamp into; an unpushed frame ends within vmax of now. */
		end = now + v->maxFrame;
		aim = v->present < end ? v->present : end;
	} else {
		v->target = v->present < earliest ? earliest : v->present > latest ? latest : v->present;
		v->outcome = v->present < earliest ? BSXE_KMS_PRESENT_CLAMP_MIN :
			     v->present > latest ? BSXE_KMS_PRESENT_CLAMP_MAX : BSXE_KMS_PRESENT_HONOURED;
		flipline = start + v->minFrame;
		end = start + v->maxFrame;
		aim = v->present < flipline ? flipline : v->present > end ? end : v->present;
	}
	bsxe_kms_present_count(h, v->outcome);
	bsxe_kms_hold_ask(h, aim, now, flipline, end);
}

static int bsxe_kms_op_flip(void *head, const struct BsxeKmsFlip *request)
{
	struct bsxe_kms_req r = { .kind = BSXE_KMS_FLIP, .nonblock = true, .flip = request };
	ktime_t t0 = ktime_get(), t1;
	struct bsxe_kms_head *h;
	int ret;

	h = bsxe_kms_lock_head(head);
	if (!h)
		return -ENODEV;
	ret = bsxe_kms_flip_ready(h, request, &r);
	/* The standby holds the head dark and the framebuffer asks for the head buffer on the plane: the frame is in
	 * that buffer already (bsxe_kms_standby_frame). Only a request the lit head would have taken is recorded. */
	if (ret == -ENODEV && h->standby_off && !request->pin && h->buffer && bsxe_kms_flip_ok(h, request, h->buffer))
		h->standby_ram = true;
	if (!ret) {
		uint64_t flush_ns = 0;
		uint32_t flushes = 0;

		bsxe_kms_present(h, request);
		memset(bsxe_kms_marks, 0, sizeof(bsxe_kms_marks));
		t1 = ktime_get();
		bsxe_kms_fill_point(0);	/* #702: where the fill starts */
		bsxe_kms_flush_timing(1, NULL, NULL);
		WRITE_ONCE(bsxe_kms_marking, true);
		ret = bsxe_kms_atomic(h, &r);
		WRITE_ONCE(bsxe_kms_marking, false);
		if (ret) {	/* no commit will reach its push, so none is left to hold.fine */
			spin_lock(&h->flip_lock);
			h->hold.state = BSXE_KMS_HOLD_NONE;
			spin_unlock(&h->flip_lock);
		}
		bsxe_kms_flush_timing(0, &flush_ns, &flushes);
		bsxe_kms_flip_account(h, t0, t1, ktime_get(), flush_ns, ret);
	}
	if (h->pm_first) {	/* #684 readout: slot 0's first flip after a resume, whatever its result */
		int64_t ns;

		h->pm_first = false;
		mutex_lock(&bsxe_kms_pm_lock);
		ns = ktime_to_ns(ktime_sub(ktime_get(), bsxe_kms.pm_resumed));
		bsxe_kms.pm.first_flip = 1;
		bsxe_kms.pm.first_flip_rc = ret;
		bsxe_kms.pm.first_flip_us = ns > 0 ? (uint64_t)ns / 1000 : 0;
		mutex_unlock(&bsxe_kms_pm_lock);
	}
	if (h->standby_first) {	/* slot 0's first flip after a standby exit relit it, whatever its result */
		int64_t ns;

		h->standby_first = false;
		mutex_lock(&bsxe_kms_pm_lock);
		ns = ktime_to_ns(ktime_sub(ktime_get(), bsxe_kms.standby_lit));
		bsxe_kms.standby.first_flip = 1;
		bsxe_kms.standby.first_flip_rc = ret;
		bsxe_kms.standby.first_flip_us = ns > 0 ? (uint64_t)ns / 1000 : 0;
		mutex_unlock(&bsxe_kms_pm_lock);
	}
	mutex_unlock(&h->lock);
	return ret;
}

/* Also from the vblank event (no head mutex, see bsxe_kms_vbl_fn). Off ends the chain at its next callback. */
static int bsxe_kms_op_vblank(void *head, uint32_t on)
{
	struct bsxe_kms_head *h = head;
	struct drm_crtc *crtc;
	bool arm;

	spin_lock(&h->vbl_lock);
	h->vbl_on = on != 0;
	crtc = h->vbl_crtc;
	arm = h->vbl_on && crtc && !h->vbl_armed;
	if (arm)
		h->vbl_armed = true;
	spin_unlock(&h->vbl_lock);
	if (arm)
		return bsxe_kms_vbl_arm(h, crtc);
	/* #684: suspended, the head has no chain until bsxe_kms_pm_resume attaches it again with the wish kept here */
	return on && !crtc && !READ_ONCE(bsxe_kms.pm_suspended) ? -ENODEV : 0;
}

static int bsxe_kms_op_backlight(void *head, uint32_t set, uint32_t *level, uint32_t *max)
{
	struct bsxe_kms_head *h = bsxe_kms_lock_head(head);
	int ret;

	if (!h)
		return -ENODEV;
	ret = h->slot == 0 && h->connector ? bsxe_kms_backlight(h->connector, set, level, max) : -ENODEV;
	mutex_unlock(&h->lock);
	return ret;
}

static int bsxe_kms_op_check(void *head, uint32_t epoch, uint32_t index, struct BsxeKmsPlan *out)
{
	struct bsxe_kms_head *h = bsxe_kms_lock_head(head);
	int ret;

	if (!h)
		return -ENODEV;
	ret = epoch != h->snap.epoch ? -ESTALE : bsxe_kms_check(h, index, out);
	mutex_unlock(&h->lock);
	return ret;
}

static int bsxe_kms_op_backlight_info(void *head, struct BsxeKmsBacklight *out)
{
	struct bsxe_kms_head *h = bsxe_kms_lock_head(head);
	int ret;

	if (!h)
		return -ENODEV;
	ret = h->slot == 0 && h->connector ? bsxe_kms_backlight_info(h->connector, out) : -ENODEV;
	mutex_unlock(&h->lock);
	return ret;
}

/* #128 X6e (version 4): bytes 36 keeps the packet and sends it when lit; 0 forgets it and clears the GMP enable. */
static int bsxe_kms_op_sdp(void *head, const uint8_t *packet, uint32_t bytes)
{
	struct bsxe_kms_head *h = bsxe_kms_lock_head(head);
	int ret = 0;

	if (!h)
		return -ENODEV;
	if (!h->slot || (bytes && (bytes != BSXE_KMS_SDP_BYTES || !packet))) {
		ret = -EINVAL;
	} else if (h->hdr.on) {
		/* contract version 11: the GMP slot carries Linux's HDR infoframe; a packet written or a GMP enable
		 * cleared here would take HDR10 off the wire while the pixels stay ST 2084 */
		ret = -EBUSY;
	} else if (bytes) {
		memcpy(h->sdp.packet, packet, BSXE_KMS_SDP_BYTES);
		h->sdp.valid = 1;
		bsxe_kms_sdp_send(h, h->crtc);
		ret = h->sdp.ret;
	} else {
		h->sdp.valid = 0;
		if (h->crtc && h->connector)
			ret = bsxe_kms_sdp_write(h->connector, h->crtc, NULL);
	}
	mutex_unlock(&h->lock);
	return ret;
}

/* #604: entry i of channel c of a table of 3 x BSXE_KMS_GAMMA_ENTRIES (c 0 red, 1 green, 2 blue). */
static const uint16_t bsxe_kms_gamma_pick[3] = { 0, 511, 1023 };

/* #604: the colour commit, from the system workqueue (contract version 6 `gamma` queues it). Under the head mutex: a
 * CRTC-only atomic request with the table and color_mgmt_changed, without allowing a modeset, committed blocking.
 * It holds no plane, so Linux's update_planes stays 0 and use_dsb false (intel_display.c intel_atomic_dsb_finish);
 * the LUT then loads by MMIO from Linux's vblank work (intel_crtc.c intel_crtc_vblank_work -> icl_load_luts), or
 * before the commit's arm writes when the old state had no LUT (preload_luts, intel_can_preload_luts). It is never
 * folded into a flip: a flip updates the primary plane, so on a head without PSR, scalers or VRR its commit runs on
 * the DSB, and this tree builds intel_color_prepare_commit without its DSB colour load (the __FreeBSD__ return), so
 * the colour state would be armed with the old LUT left in the palette (intel_crtc_needs_vblank_work requires
 * !use_dsb). Mainline loads it from that DSB (dsb_color) instead. drm_atomic_commit returns after the commit's
 * vblank and Linux's vblank works (intel_wait_for_vblank_workers), so a flip after it waits on the head mutex for
 * at most that frame. An unlit head keeps the table pending for its next modeset (bsxe_kms_gamma_fill_head). */
static void bsxe_kms_gamma_fn(struct work_struct *work)
{
	struct bsxe_kms_head *h = container_of(work, struct bsxe_kms_head, gamma.work.work);
	struct bsxe_kms_req r = { .kind = BSXE_KMS_COLOR };
	int ret;

	if (!bsxe_kms_lock_head_pm(h, false))	/* #684: suspended, the resume queues a pending table again */
		return;
	if (h->gamma.pending && h->crtc && h->crtc->state->active) {
		r.crtc = h->crtc;
		ret = bsxe_kms_atomic_once(h, &r);
		h->gamma.ret = ret;
		if (ret)
			h->gamma.failures++;
		else
			h->gamma.commits++;
		h->gamma.pending = false;	/* a failed table waits for the next gamma call or commit of the head */
	}
	mutex_unlock(&h->lock);
}

/* #127, #675: on the Studio Display XDR, a boot's first 5K60 enable (30 bpp DSC with FEC, HBR2 x4 through the
 * Thunderbolt DP tunnel and one LTTPR) can train with 0x202-0x205 = 77 77 01 00: every lane has CR, EQ and symbol
 * lock, interlane alignment is done, FEC runs (0x280 = 05), DSC reports no error (0x20f = 0), but the receive-port
 * sync bit is clear and the display stays dark until a full modeset changes the status to 77 77 01 05. Pinned Linux
 * v7.3 keeps that 8b/10b link: intel_dp_link_ok and intel_dp_needs_link_retrain use channel EQ, not the receive-port
 * bit (intel_dp_link_training.c:2413-2437,2475-2520), and drm_dp_channel_eq_ok checks lane EQ plus interlane alignment
 * (drm_dp_helper.c:92-108). The sink also raises no service IRQ (0x201 = 00, 0x204 bit 7 clear).
 * When channel EQ itself is lost without an HPD short pulse, bsxe_kms_dp_check_link queues Linux's
 * intel_dp_check_link_state -> intel_dp_retrain_link. When channel EQ is good and receive-port 0 is out of sync, this
 * check runs one full same-mode modeset (BSXE_KMS_RECOVER with connectors_changed, deep-forced like the bridge's other
 * commits) and reads again; if the retrain fails or the reread is still unsynchronized, the head is marked dead and
 * BSXE_KMS_DEAD_LINK is delivered so Display reports the head dark rather than bound (#675). */
static void bsxe_kms_sync_fn(struct work_struct *work)
{
	struct bsxe_kms_head *h = container_of(work, struct bsxe_kms_head, sync_work.work);
	struct bsxe_kms_req r = { .kind = BSXE_KMS_RECOVER, .retrain = true };
	void (*dead_fn)(void *ctx, int32_t reason) = NULL;
	struct bsxe_kms_sync_record *y;
	struct BsxeKmsEvents ev = { 0 };
	uint8_t st[4] = { 0 };
	bool link_ok = false, died = false;
	int ret;

	if (!bsxe_kms_lock_head_pm(h, false))	/* #684: skipped while suspended */
		return;
	y = &h->sync;
	if (!h->crtc || !h->crtc->state->active || h->power_off)
		goto out;
	ret = bsxe_kms_dp_sync_status(h->connector, st, &link_ok);
	y->checks++;
	y->check_rc = ret;
	y->check_ns = (uint64_t)ktime_to_ns(ktime_get());
	if (ret)
		goto out;
	memcpy(y->last, st, sizeof(y->last));
	if (link_ok && (st[3] & DP_RECEIVE_PORT_0_STATUS))
		goto out;
	if (READ_ONCE(bsxe_kms.sync_read_only)) {
		y->unsynced++;
		goto out;
	}
	if (h->sync_spent) {
		y->unsynced++;
		if (!h->dead) {
			h->dead = true;
			died = h->bound;
		}
		goto out;
	}
	h->sync_spent = true;
	memcpy(y->trigger, st, sizeof(y->trigger));
	if (!link_ok) {
		bsxe_kms_dp_check_link(h->connector);
		mod_delayed_work(system_wq, &h->sync_work, msecs_to_jiffies(BSXE_KMS_SYNC_CHECK_MS));
		goto out;
	}
	r.crtc = h->crtc;
	bsxe_kms_vrr_apply(h, false);
	bsxe_kms_vbl_stop(h);
	y->retrain_rc = bsxe_kms_atomic(h, &r);
	y->retrain_ns = (uint64_t)ktime_to_ns(ktime_get());
	y->retrains++;
	if (h->crtc->state->active)
		bsxe_kms_vbl_attach(h, h->crtc);
	bsxe_kms_vrr_sync(h);
	if (!y->retrain_rc) {
		mod_delayed_work(system_wq, &h->sync_work, msecs_to_jiffies(BSXE_KMS_SYNC_CHECK_MS));
	} else if (!h->dead) {
		h->dead = true;
		died = h->bound;
	}
out:
	if (died) {
		ev = h->events;
		dead_fn = h->dead_fn;
	}
	mutex_unlock(&h->lock);
	if (died)
		pr_err("bsxe_kms: slot %u: sink out of sync after the retrain\n", h->slot);
	if (died && dead_fn)
		dead_fn(ev.ctx, BSXE_KMS_DEAD_LINK);
}

/* #604, contract version 6: keep the table (a new blob replaces the held one) and queue the colour commit. */
static int bsxe_kms_op_gamma(void *head, const uint16_t *lut, uint32_t entries)
{
	struct drm_property_blob *blob = NULL;
	struct bsxe_kms_head *h;
	uint32_t c, i;

	if ((entries && entries != BSXE_KMS_GAMMA_ENTRIES) || (entries && !lut))
		return -EINVAL;
	h = bsxe_kms_lock_head(head);
	if (!h)
		return -ENODEV;
	if (entries) {
		struct drm_color_lut *out;

		blob = drm_property_create_blob(bsxe_kms.drm, sizeof(*out) * BSXE_KMS_GAMMA_ENTRIES, NULL);
		if (IS_ERR(blob)) {
			h->gamma.failures++;
			mutex_unlock(&h->lock);
			return -ENOMEM;
		}
		out = blob->data;
		/* #604 fill (pasted into tests/kms/gamma/GammaLut.c) */
		for (i = 0; i < BSXE_KMS_GAMMA_ENTRIES; i++) {
			out[i].red = lut[i];
			out[i].green = lut[BSXE_KMS_GAMMA_ENTRIES + i];
			out[i].blue = lut[2 * BSXE_KMS_GAMMA_ENTRIES + i];
			out[i].reserved = 0;
		}
		/* end of the #604 fill */
	}
	drm_property_blob_put(h->gamma.blob);
	h->gamma.blob = blob;
	for (c = 0; c < 3; c++)
		for (i = 0; i < 3; i++)
			h->gamma.want[c][i] = entries ? lut[c * BSXE_KMS_GAMMA_ENTRIES + bsxe_kms_gamma_pick[i]] : 0;
	h->gamma.used = true;
	WRITE_ONCE(bsxe_kms_gamma_any, true);
	h->gamma.sets++;
	h->gamma.pending = true;
	mod_delayed_work(system_wq, &h->gamma.work, 0);
	mutex_unlock(&h->lock);
	return 0;
}

/* #967: with VRR on, the transcoder ends a frame at a push or at vmax (the panel's twin: 30 Hz; F2's floor: 60 Hz), and
 * the cursor registers latch at that frame start. Linux's push is intel_pipe_update_end's, after a commit's plane
 * writes; the fast path writes the cursor registers without a commit and sends none (a Linux compositor's own flip
 * carries it). WindowServer flips nothing for a pointer move, so on a pipe it is not flipping the bridge sends the
 * same push after the fast path's writes (intel_vrr_send_push: the frame ends at once past the flipline, at the
 * flipline before it).
 * While WindowServer flips, its flips carry the pointer, as a compositor's do on Linux, and the move sends no push:
 * a push ends the frame at the flipline, and the frame after it cannot end for one vmin frame, so a flip that
 * arrives just past that flipline waits a whole frame where it would have latched at once (run 1121i, k1121i: the
 * drag's flips armed 0.19 ms after the last latch and waited 8.14 ms, against 6.67 and 1.68 ms in k1121g), and
 * WindowServer stays that frame behind until it drops one. The pipe is flip-driven while a flip is in flight or the
 * last one latched less than bsxe_kms_late_ns ago (#977: F2's longest frame, 18.52 ms on the panel): a 120 Hz
 * stream's late flip and its flip after one skipped frame (k1121g's drag: 12 of 296 latch intervals over one frame,
 * 11 of them under 15.5 ms) both arrive inside that. A move in that time is owed: cursor.push runs when that time
 * ends and sends the push if neither a flip nor the frame's own end at vmax (F2) latched after the move's write, so
 * the pointer is shown at most that long after the last flip. */
static uint64_t bsxe_kms_vmin_ns(const struct bsxe_kms_head *h)
{
	uint64_t clock = h->mode.clock > 0 ? (uint64_t)h->mode.clock : 1;
	uint64_t lines = h->vrr.linux_state.flipline ? h->vrr.linux_state.flipline : (uint64_t)h->mode.vtotal;

	return (uint64_t)h->mode.htotal * lines * 1000000ull / clock;
}

/* #977: how long after a flip's frame start WindowServer's next flip can still be the one for the frame it skipped:
 * the longest frame F2 runs (the mode's lines at BSXE_KMS_VRR_FLOOR_HZ, Linux's vmax with that floor, intel_vrr.c
 * E-DISP-VRR-FLOOR), and at least two vmin frames. On F2 this is the head's vmax, so the pointer's wait for a flip ends
 * where the frame ends by itself; on the twin (vmax at the EDID minimum) it is the same time. */
static uint64_t bsxe_kms_late_ns(const struct bsxe_kms_head *h)
{
	uint64_t clock = h->mode.clock > 0 ? (uint64_t)h->mode.clock : 1;
	uint64_t htotal = h->mode.htotal > 0 ? (uint64_t)h->mode.htotal : 1;
	uint64_t lines = clock * 1000ull / (htotal * BSXE_KMS_VRR_FLOOR_HZ);
	uint64_t ns = htotal * lines * 1000000ull / clock, two = 2 * bsxe_kms_vmin_ns(h);

	return ns > two ? ns : two;
}

#define BSXE_KMS_TX_DEADLINE_NS 6000000ull
#define BSXE_KMS_TX_GUARD_NS 300000ull

static bool bsxe_kms_cursor_tx_policy(const struct bsxe_kms_head *h, uint64_t vmin)
{
	return h->vrr.f2 && !h->vrr.twin && h->cursor.fine && vmin > BSXE_KMS_TX_DEADLINE_NS + BSXE_KMS_TX_GUARD_NS;
}

/* *left: ns until the pipe stops being flip-driven if no further flip comes (a flip in flight has no latch yet: one
 * vmin frame, and cursor.push looks again). *start: the frame start that took the newest flip's registers, 0 before
 * any flip.
 * The flip event's timestamp is not that instant: DRM stamps a vblank with its end, the start of scanout of the frame's
 * first line (drm_vblank.c:786-797), which with VRR is the guardband after the vblank start that latched the
 * registers (the timing mode's vblank runs from the vmin vblank start to vmax, intel_vblank.c:528-535, and a
 * terminated frame's vblank is its last guardband lines). The event's callback runs right after the vblank start, so
 * for the guardband (the panel: 80 lines, 0.34 ms) the timestamp is ahead of the clock. Such a flip is the newest
 * there is: #976, run 1121l: a move in that time counted as on a still pipe, pushed, and ended the frame at its
 * flipline; every drag flip armed past that flipline with such a move behind it waited for the next frame (5 of 5;
 * 14 of 14 without one latched at once), and WindowServer stayed a frame behind. */
static bool bsxe_kms_flip_driven(struct bsxe_kms_head *h, uint64_t *left, ktime_t *start)
{
	const uint64_t clock = h->mode.clock > 0 ? (uint64_t)h->mode.clock : 1;
	const uint64_t frame = bsxe_kms_vmin_ns(h), late = bsxe_kms_late_ns(h);
	ktime_t latch, previous;
	bool armed, announced;
	int64_t age;

	spin_lock(&h->flip_lock);
	armed = h->armed;
	latch = h->flip_latch;
	previous = h->previous_flip_latch;
	announced = h->tx.seen;
	spin_unlock(&h->flip_lock);
	*start = latch ? latch - (ktime_t)((uint64_t)h->mode.htotal * h->vrr.linux_state.guardband * 1000000ull / clock) : 0;
	*left = frame;
	if (armed)
		return true;
	if (!latch)
		return false;
	/* The isolated desktop primaries in the still sweep arrived at least 300 ms apart. Keep the legacy
	 * flip-driven window across short drag gaps, and let the F2 transaction policy decide at the flipline
	 * after a primary with at least eight longest frames since its predecessor. */
	if (announced && bsxe_kms_cursor_tx_policy(h, frame) && previous && latch > previous &&
	    (uint64_t)ktime_to_ns(ktime_sub(latch, previous)) > 8 * late)
		return false;
	age = ktime_to_ns(ktime_sub(ktime_get(), *start));
	if (age < 0)
		age = 0;
	if ((uint64_t)age >= late)
		return false;
	*left = late - (uint64_t)age;
	return true;
}

static void bsxe_kms_cursor_owe(struct bsxe_kms_head *h, uint64_t left)
{
	mod_delayed_work(system_wq, &h->cursor.push, nsecs_to_jiffies(left) + 1);	/* a tick is 1 ms: never early */
}

/* #989: BigSurfAccel announces each WindowServer transaction that will flip a head when it begins, before it waits
 * for the surface's fence (bsxe_kms_transaction; BigSurfPipe's trace event 1). The bridge otherwise sees a flip only
 * when it is armed, and a push it sent meanwhile cannot be withdrawn: run 1121n (k1121n, second drag), the pointer's
 * push 9.37 ms before the drag's first flip ended the frame at its flipline 1.97 ms before that flip, which then
 * waited 6.36 ms for the next one; WindowServer had the following frame ready before that latch and 91 flips each
 * waited a whole frame. On an F2 head that has had such an announcement since its bind:
 *  - a move while a transaction is open (announced, none of the head's flips armed since, younger than
 *    BSXE_KMS_TX_DEADLINE_NS) is left to that transaction's flip, which latches on arrival past the flipline and
 *    takes the pointer with it;
 *  - a move in a frame younger than vmin sends no push yet (it could only end the frame at the flipline): the look is
 *    taken BSXE_KMS_TX_GUARD_NS before the flipline, and leaves the move to a transaction open by then or sends the
 *    push, which ends the frame at the flipline as the move's own push did;
 *  - any other move sends the push at once, as before.
 * The deadline bounds the first case: an announced transaction that arms no flip within it (its fence is late, it was
 * copied, it was abandoned) has the owed move pushed, counted in tx_expired. 6 ms: of the panel's 12797 transactions
 * of k1121n, k1121n2 and k1121k that did not begin within 1 ms of the previous latch, begin to arm took 1.73 ms at
 * the median, 5.04 ms at the 99th percentile and 14.12 ms at most (the surface's fence in every long one), and 12720
 * (99.4 %) armed within 6 ms; it stays under the 8.33 ms frame, so the pointer is never held past the frame it would
 * have ended. The guard is the room the look and its push need before the flipline and the latest a transaction is
 * still seen: k1121n's third drag began 0.69 ms before the flipline its pointer push ended the frame at.
 * A head with a shortest frame of at most the deadline and the guard, the VRR twin and a head whose BigSurfAccel
 * announces nothing decide as before. */
#define BSXE_KMS_CURSOR_IDLE_MS 1000	/* the pointer's vblank reference ends this long after its last move */

/* The look needs the start of the frame the pipe is in. DRM stamps a frame start only while the CRTC's vblank
 * interrupt is on (a reference is held), so the bridge holds one from a move until the pointer has rested. */
static void bsxe_kms_cursor_vbl_hold(struct bsxe_kms_head *h, struct drm_crtc *crtc, ktime_t now)
{
	h->cursor.seen = now;
	if (h->cursor.vbl == crtc)
		return;
	bsxe_kms_cursor_vbl_drop(h);
	if (!drm_crtc_vblank_get(crtc)) {
		h->cursor.vbl = crtc;
		mod_delayed_work(system_wq, &h->cursor.idle, msecs_to_jiffies(BSXE_KMS_CURSOR_IDLE_MS));
	}
}

static void bsxe_kms_cursor_idle_fn(struct work_struct *work)
{
	struct bsxe_kms_head *h = container_of(work, struct bsxe_kms_head, cursor.idle.work);

	if (!bsxe_kms_lock_head_pm(h, false))	/* suspended or unbound: bsxe_kms_vbl_stop dropped the reference */
		return;
	if (h->cursor.vbl) {
		if (h->cursor.owed || ktime_to_ns(ktime_sub(ktime_get(), h->cursor.seen)) < BSXE_KMS_CURSOR_IDLE_MS * 1000000ll)
			mod_delayed_work(system_wq, &h->cursor.idle, msecs_to_jiffies(BSXE_KMS_CURSOR_IDLE_MS));
		else
			bsxe_kms_cursor_vbl_drop(h);
	}
	mutex_unlock(&h->lock);
}

/* *start: when the frame the pipe is in took its registers (the stamp less the guardband, as bsxe_kms_flip_driven).
 * False without the reference, and for the stamp DRM makes when the reference turns the interrupt on inside a vblank
 * (drm_vblank_enable, drm_update_vblank_count): computed from the scanline for a vblank that runs to vmax, it lies
 * ahead of the clock. The next frame start replaces it. */
static bool bsxe_kms_cursor_frame(const struct bsxe_kms_head *h, struct drm_crtc *crtc, ktime_t now, ktime_t *start)
{
	const uint64_t clock = h->mode.clock > 0 ? (uint64_t)h->mode.clock : 1;
	ktime_t ts = 0;

	if (h->cursor.vbl != crtc)
		return false;
	drm_crtc_vblank_count_and_time(crtc, &ts);
	*start = ts - (ktime_t)((uint64_t)h->mode.htotal * h->vrr.linux_state.guardband * 1000000ull / clock);
	return ts && *start <= now;
}

enum {
	BSXE_KMS_LOOK_BEFORE,	/* not an announced F2 head: #967's decision */
	BSXE_KMS_LOOK_PUSH,
	BSXE_KMS_LOOK_WAIT,	/* *at: look again then */
	BSXE_KMS_LOOK_LATCHED,	/* a frame start took the owed move's registers */
};

/* #989 (above). move: for a move just written; otherwise for the owed one. Head mutex held; not flip-driven. */
static int bsxe_kms_cursor_look(struct bsxe_kms_head *h, struct drm_crtc *crtc, ktime_t now, bool move, ktime_t *at)
{
	const uint64_t vmin = bsxe_kms_vmin_ns(h);
	bool seen, open, expired = false;
	ktime_t begun, start;

	if (!bsxe_kms_cursor_tx_policy(h, vmin))
		return BSXE_KMS_LOOK_BEFORE;
	spin_lock(&h->flip_lock);
	seen = h->tx.seen;
	open = h->tx.open;
	begun = h->tx.begun;
	if (open && ktime_to_ns(ktime_sub(now, begun)) >= (int64_t)BSXE_KMS_TX_DEADLINE_NS) {
		open = h->tx.open = false;
		expired = true;
	}
	spin_unlock(&h->flip_lock);
	if (!seen)
		return BSXE_KMS_LOOK_BEFORE;
	if (move)
		bsxe_kms_cursor_vbl_hold(h, crtc, now);
	else if (bsxe_kms_cursor_frame(h, crtc, now, &start) && start > h->cursor.moved)
		return BSXE_KMS_LOOK_LATCHED;	/* the frame ended at vmax, or at another push */
	if (open) {
		if (move || !h->cursor.tx_owed)
			h->cursor.record.tx_deferred++;
		h->cursor.tx_owed = true;
		h->cursor.flipline = 0;
		*at = begun + (ktime_t)BSXE_KMS_TX_DEADLINE_NS;
		return BSXE_KMS_LOOK_WAIT;
	}
	if (h->cursor.owed && h->cursor.tx_owed) {	/* the transaction the owed move was left to armed no flip */
		h->cursor.record.tx_expired += expired;
		h->cursor.tx_owed = false;
		return BSXE_KMS_LOOK_PUSH;
	}
	h->cursor.tx_owed = false;
	if (bsxe_kms_cursor_frame(h, crtc, now, &start) &&
	    ktime_to_ns(ktime_sub(now, start)) + (int64_t)BSXE_KMS_TX_GUARD_NS < (int64_t)vmin) {
		h->cursor.flipline = start + (ktime_t)vmin;
		*at = h->cursor.flipline - (ktime_t)BSXE_KMS_TX_GUARD_NS;
		return BSXE_KMS_LOOK_WAIT;
	}
	return BSXE_KMS_LOOK_PUSH;
}

/* The owed move, looked at again by cursor.push (a tick late at most) or cursor.fine. Head mutex held. */
static void bsxe_kms_cursor_settle(struct bsxe_kms_head *h, uint64_t entered, uint64_t due, uint64_t soft)
{
	struct drm_crtc *crtc = h->crtc;
	const ktime_t now = ktime_get();
	ktime_t start, at = 0;
	uint64_t left;
	bool driven, push = true;
	int look;

	if (!h->cursor.owed || !crtc)
		return;
	driven = bsxe_kms_flip_driven(h, &left, &start);
	if (start > h->cursor.moved) {		/* a flip's frame start took the registers */
		h->cursor.owed = false;
		return;
	}
	if (driven) {
		bsxe_kms_cursor_owe(h, left);
		return;
	}
	look = bsxe_kms_cursor_look(h, crtc, now, false, &at);
	if (look == BSXE_KMS_LOOK_WAIT) {
		bsxe_kms_fine_arm(h->cursor.fine, (uint64_t)ktime_to_ns(ktime_sub(at, now)));
		return;
	}
	if (look == BSXE_KMS_LOOK_BEFORE) {
		const uint64_t clock = h->mode.clock > 0 ? (uint64_t)h->mode.clock : 1;
		const uint64_t vmax = (uint64_t)h->mode.htotal * h->vrr.linux_state.vmax * 1000000ull / clock;
		const uint64_t guard = (uint64_t)h->mode.htotal * h->vrr.linux_state.guardband * 1000000ull / clock;
		const int64_t wrote = ktime_to_ns(ktime_sub(h->cursor.moved, start));

		/* #977: no flip and no push since `start`, so that frame ran to vmax and its end took a move written
		 * before it. On F2 the wait ends there (bsxe_kms_late_ns) and the pointer needs no push, which would
		 * only cut the next frame at its flipline under a flip that arrives later. A move stamped within a
		 * guardband of that frame end keeps the push: `start` is computed from a scanline. */
		push = !(start && vmax && wrote + (int64_t)guard < (int64_t)vmax &&
			 ktime_to_ns(ktime_sub(now, start)) >= (int64_t)vmax);
	}
	if (push && look != BSXE_KMS_LOOK_LATCHED) {
		drm_modeset_lock(&crtc->mutex, NULL);
		if (crtc->state->active && crtc->state->vrr_enabled) {
			bsxe_kms_vrr_push(crtc);
			if (look == BSXE_KMS_LOOK_BEFORE) {
				h->cursor.record.vrr_late_pushes++;
			} else if (h->cursor.flipline) {
				const int64_t late = ktime_to_ns(ktime_sub(now, h->cursor.flipline));

				/* the look ran past the flipline: this push ended the frame late by that much */
				h->cursor.record.tx_flipline++;
				if (late >= 0) {
					struct bsxe_kms_cursor_record *record = &h->cursor.record;
					struct bsxe_kms_cursor_late_event *event =
						&record->tx_late_events[record->tx_late++ % BSXE_KMS_CURSOR_LATE_EVENTS];

					*event = (struct bsxe_kms_cursor_late_event){
						bsxe_kms_tick(h->cursor.moved), bsxe_kms_tick(h->cursor.flipline),
						bsxe_kms_tick(now), bsxe_kms_tick(ktime_get()), entered, due, soft,
					};
					if ((uint64_t)late / 1000 > h->cursor.record.tx_late_max_us)
						h->cursor.record.tx_late_max_us = (uint32_t)((uint64_t)late / 1000);
				}
			}
		}
		drm_modeset_unlock(&crtc->mutex);
	}
	h->cursor.flipline = 0;
	h->cursor.owed = false;
}

static void bsxe_kms_cursor_push_fn(struct work_struct *work)
{
	struct bsxe_kms_head *h = container_of(work, struct bsxe_kms_head, cursor.push.work);
	const uint64_t entered = mach_absolute_time();

	if (!bsxe_kms_lock_head_pm(h, false))	/* suspended: the suspend dropped the owed move, the resume commits */
		return;
	bsxe_kms_cursor_settle(h, entered, 0, 0);
	mutex_unlock(&h->lock);
}

/* cursor.fine's call (bsxe_kms_fine_alloc): a thread, no lock held. */
static void bsxe_kms_cursor_fine_fn(void *arg, uint64_t entered, uint64_t due, uint64_t soft)
{
	struct bsxe_kms_head *h = arg;

	if (!bsxe_kms_lock_head_pm(h, false))
		return;
	bsxe_kms_cursor_settle(h, entered, due, soft);
	mutex_unlock(&h->lock);
}

/* bsxe_kms_internal.h. From BigSurfAccel's display pipe (its work loop): a spinlock, no wait. A transaction announced
 * while an earlier one is open and younger than the deadline keeps that one's time, so announcements that never arm a
 * flip cannot hold a move longer than one deadline. */
int bsxe_kms_transaction(uint32_t slot)
{
	struct bsxe_kms_head *h;
	ktime_t now;
	int ret = -ENODEV;

	if (slot >= BSXE_KMS_SLOTS)
		return -EINVAL;
	if (!READ_ONCE(bsxe_kms.started))
		return -ENODEV;
	h = &bsxe_kms.heads[slot];
	now = ktime_get();
	spin_lock(&h->flip_lock);
	if (h->tx.bound) {
		if (!h->tx.open || ktime_to_ns(ktime_sub(now, h->tx.begun)) >= (int64_t)BSXE_KMS_TX_DEADLINE_NS)
			h->tx.begun = now;
		h->tx.open = h->tx.seen = true;
		h->tx.hints++;
		ret = 0;
	}
	spin_unlock(&h->flip_lock);
	return ret;
}

/* #946: an update of the shown cursor that keeps it shown, as drm_mode_cursor_common and drm_mode_cursor_universal
 * make it (drm_plane.c) for DRM_MODE_CURSOR_MOVE and, with a new framebuffer, for DRM_MODE_CURSOR_BO: the CRTC and
 * cursor plane locks, then the cursor plane's update_plane with fb, Linux's intel_legacy_cursor_update
 * (intel_cursor.c). Its fast path pins fb, writes the cursor registers after vblank evasion (intel_vblank_evade, at
 * most 1 ms) without a commit, so an armed primary flip does not hold it, and leaves the previous state, with its
 * framebuffer reference and pin, to a vblank work of the next vblank (intel_cursor_unpin_work): the plane reads the
 * previous image until then. It takes the slow path itself (drm_atomic_helper_update_plane: a blocking commit with
 * the CRTC) when the pipe is inactive, needs a modeset or fastset, is joined, a commit on the plane has not reached
 * hw_done, or the plane's crtc, size or framebuffer presence changes.
 * __setplane_check is not repeated: fb is the head's image, which passed drm_atomic_plane_check in the commit that
 * set it, or a new image of that image's format and size (bsxe_kms_cursor_fb_create; the caller compares the size),
 * for which the check's answers are the same. *fast: served without a commit (the plane's state is a duplicate no
 * commit owns). Head mutex held.
 * #967 (above): *pushed: the move sent the VRR push; *owed: it was left to WindowServer's flips, or (#989) to an
 * announced transaction or to the look before the flipline. */
static int bsxe_kms_cursor_move(struct bsxe_kms_head *h, struct drm_framebuffer *fb, int32_t x, int32_t y, bool *fast,
				bool *pushed, bool *owed)
{
	struct drm_crtc *crtc = h->crtc;
	struct drm_plane *plane = crtc->cursor;
	struct drm_modeset_acquire_ctx ctx;
	uint64_t left;
	ktime_t start;
	int ret;

	/* On a joined CRTC update_plane always takes its slow path, a blocking commit that waits for the armed flip
	 * as bsxe_kms_atomic_once's commits do, so a kept push is sent first. Before the context's locks, because
	 * bsxe_kms_hold_push_now takes the CRTC lock without a context. Not on a single pipe: the fast path there
	 * does not wait for the flip, and the push would give up the flip's requested latch in every frame with a
	 * pointer move. */
	if (h->join.pipes & (h->join.pipes - 1))
		bsxe_kms_hold_push_now(h);
	drm_modeset_acquire_init(&ctx, 0);
retry:
	ret = drm_modeset_lock(&crtc->mutex, &ctx);
	if (!ret)
		ret = drm_modeset_lock(&plane->mutex, &ctx);
	if (!ret)
		ret = plane->funcs->update_plane(plane, crtc, fb, x, y, fb->width, fb->height, 0, 0, fb->width << 16,
						 fb->height << 16, &ctx);
	if (ret == -EDEADLK) {
		WRITE_ONCE(bsxe_kms_backoffs, bsxe_kms_backoffs + 1);
		drm_modeset_backoff(&ctx);
		goto retry;
	}
	*fast = !ret && !plane->state->commit;
	*pushed = *owed = false;
	if (*fast && crtc->state->vrr_enabled) {
		const ktime_t now = ktime_get();
		ktime_t at = 0;

		if (bsxe_kms_flip_driven(h, &left, &start)) {
			*owed = true;
			h->cursor.moved = now;
			if (!h->cursor.owed)
				bsxe_kms_cursor_owe(h, left);
			h->cursor.owed = true;
			h->cursor.tx_owed = false;	/* #989: cursor.fine, when pending, hands over to cursor.push */
			h->cursor.flipline = 0;
		} else if (bsxe_kms_cursor_look(h, crtc, now, true, &at) == BSXE_KMS_LOOK_WAIT) {
			*owed = true;
			h->cursor.moved = now;
			h->cursor.owed = true;
			bsxe_kms_fine_arm(h->cursor.fine, (uint64_t)ktime_to_ns(ktime_sub(at, now)));
		} else {
			bsxe_kms_vrr_push(crtc);
			*pushed = true;
			h->cursor.owed = false;
			h->cursor.flipline = 0;
		}
	} else if (!ret) {
		h->cursor.owed = false;	/* the slow path's commit latched the cursor, or VRR is off */
	}
	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);
	return ret;
}

/* #761: same head/PM gate as modeset and power. Import once per image, never per motion. The
 * saved desired state changes only after the blocking commit or #946's legacy update succeeds (or while offline, no
 * commit).
 * An atomic state owns any scanout reference independently of our saved-image reference.
 * Which update a request gets on a lit head (with bigsurf-xe-cursor-legacy=0 every one is the blocking commit):
 *   - a move of the shown image, and a new image of the shown size for a cursor that stays shown (a shape change):
 *     Linux's legacy cursor update, bsxe_kms_cursor_move. No commit and no wait for a vblank, so the caller's gate
 *     (the framebuffer's work loop, which a flip also takes) is held for the register write only (#1045);
 *   - show, hide, and an image of another size: the blocking cursor-only commit. Linux's update takes its slow
 *     path for these too. */
static int bsxe_kms_op_cursor(void *head, const struct BsxeKmsCursor *request)
{
	struct bsxe_kms_head *h;
	struct drm_framebuffer *fb = NULL;
	struct bsxe_kms_cursor_record *rec;
	bool imported = false, lit, move, image;
	uint64_t motion_tick = 0;
	int ret = 0;

	if (!head || !(h = bsxe_kms_lock_head(head)))
		return -ENODEV;
	rec = &h->cursor.record;
	rec->requests++;
	if (h->version < 7) {
		ret = -EOPNOTSUPP;
		goto out;
	}
	if (!request || request->visible > 1) {
		ret = -EINVAL;
		goto out;
	}
	if (h->crtc && !h->crtc->cursor) {
		ret = -EOPNOTSUPP;
		goto out;
	}
	fb = h->cursor.fb;
	if (request->memory) {
		fb = bsxe_kms_cursor_fb_create(request->memory, request->size, &ret);
		if (!fb)
			goto out;
		imported = true;
	}
	if (request->visible && !fb) {
		ret = -EINVAL;
		goto out;
	}
	lit = h->crtc && h->crtc->state->active && h->snap.connected && !h->dead &&
	      !h->power_off && !h->hold_off;
	/* #946: the image and its visibility stay: Linux's legacy cursor update, as the cursor ioctl's move */
	move = !imported && request->visible && rec->visible;
	/* #1045: a shape change. rec->size is the shown image's side; the import above made fb square and ARGB8888. */
	image = imported && request->visible && rec->visible && fb->width == rec->size;
	if (lit && (move || image) && !READ_ONCE(bsxe_kms.cursor_atomic)) {
		bool fast, pushed, owed;

		ret = bsxe_kms_cursor_move(h, bsxe_kms_cursor_shows(h, fb), request->x, request->y, &fast, &pushed,
					   &owed);
		if (ret)
			goto out;
		if (image) {
			rec->image_legacy++;
			rec->image_fast += fast;
		} else {
			rec->legacy++;
			rec->legacy_fast += fast;
			rec->motion_commits++;
		}
		rec->vrr_pushes += pushed;
		rec->vrr_owed += owed;
	} else if (lit) {
		struct bsxe_kms_req r = { .kind = BSXE_KMS_CURSOR, .crtc = h->crtc, .fb = fb, .cursor = request };

		if (request->visible)
			bsxe_kms_cursor_shows(h, fb);
		ret = bsxe_kms_atomic(h, &r);
		if (ret)
			goto out;
		rec->image_commits += imported;
		h->cursor.owed = false;	/* #967: the commit latched the cursor */
	}
	if (lit) {
		rec->commits++;
		const uint64_t commit_tick = bsxe_kms_tick(ktime_get());
		h->cursor.times[h->cursor.times_written++ % BSXE_KMS_CURSOR_TIMES] = commit_tick;
		/* #373: hardware cursor motion bypasses BigSurfAccel's primary-frame boost mark. */
		if (move && (request->x != rec->x || request->y != rec->y))
			motion_tick = commit_tick;
	} else {
		rec->deferred++;
	}
	if (imported) {
		bsxe_kms_fb_put(h->cursor.fb);
		h->cursor.fb = fb;
		rec->uploads++;
		imported = false;   /* transfer the import's reference to the head */
	}
	h->cursor.used = true;
	rec->size = fb ? fb->width : 0;
	rec->x = request->x;
	rec->y = request->y;
	rec->visible = request->visible;
out:
	if (imported)
		bsxe_kms_fb_put(fb);
	rec->ret = ret;
	if (ret)
		rec->failures++;
	mutex_unlock(&h->lock);
	if (motion_tick)
		bsxe_kms_cursor_motion_mark(motion_tick);
	return ret;
}

static int32_t bsxe_kms_clip(int32_t v, int32_t size)
{
	return v < 0 ? 0 : v > size ? size : v;
}

/* #986: the head's cursor plane as committed: its framebuffer, and the part of the CRTC's mode the plane covers
 * (crtc_x/y/w/h clipped to the mode, as drm_atomic_helper_check_plane_state clips dst). Under the head's lock, which
 * every commit of this plane holds. */
static void bsxe_kms_cursor_plane_read(const struct bsxe_kms_head *h, struct bsxe_kms_cursor_record *out)
{
	const struct drm_plane_state *ps = h->crtc && h->crtc->cursor ? h->crtc->cursor->state : NULL;
	const struct drm_display_mode *mode;

	if (!ps || !ps->fb || ps->crtc != h->crtc)
		return;
	mode = &h->crtc->state->mode;
	out->plane_fb = ps->fb->base.id;
	out->plane_width = ps->fb->width;
	out->plane_height = ps->fb->height;
	out->plane_pitch = ps->fb->pitches[0];
	out->plane_format = ps->fb->format->format;
	out->plane_x1 = bsxe_kms_clip(ps->crtc_x, mode->hdisplay);
	out->plane_y1 = bsxe_kms_clip(ps->crtc_y, mode->vdisplay);
	out->plane_x2 = bsxe_kms_clip(ps->crtc_x + (int32_t)ps->crtc_w, mode->hdisplay);
	out->plane_y2 = bsxe_kms_clip(ps->crtc_y + (int32_t)ps->crtc_h, mode->vdisplay);
}

void bsxe_kms_cursor_result(uint32_t slot, struct bsxe_kms_cursor_record *out)
{
	memset(out, 0, sizeof(*out));
	mutex_lock(&bsxe_kms_lock);
	if (bsxe_kms.started && slot < BSXE_KMS_SLOTS) {
		struct bsxe_kms_head *h = &bsxe_kms.heads[slot];

		mutex_lock(&h->lock);
		*out = h->cursor.record;
		spin_lock(&h->flip_lock);
		out->tx_hints = h->tx.hints;
		spin_unlock(&h->flip_lock);
		bsxe_kms_cursor_plane_read(h, out);
		mutex_unlock(&h->lock);
	}
	mutex_unlock(&bsxe_kms_lock);
	out->legacy_on = !READ_ONCE(bsxe_kms.cursor_atomic);
}

/* #118/#123: the newest cursor-only commit ticks, oldest first, and the total written; 0 before the bridge starts. */
uint32_t bsxe_kms_cursor_times(uint32_t slot, uint64_t *out, uint32_t max, uint64_t *recorded)
{
	uint32_t n = 0;

	*recorded = 0;
	mutex_lock(&bsxe_kms_lock);
	if (bsxe_kms.started && slot < BSXE_KMS_SLOTS) {
		struct bsxe_kms_head *h = &bsxe_kms.heads[slot];

		mutex_lock(&h->lock);
		const uint64_t total = h->cursor.times_written;
		const uint32_t have = (uint32_t)min_t(uint64_t, total, BSXE_KMS_CURSOR_TIMES);

		n = min_t(uint32_t, have, max);
		for (uint32_t i = 0; i < n; i++)
			out[i] = h->cursor.times[(total - n + i) % BSXE_KMS_CURSOR_TIMES];
		*recorded = total;
		mutex_unlock(&h->lock);
	}
	mutex_unlock(&bsxe_kms_lock);
	return n;
}

static const struct BsxeKmsHeadOps bsxe_kms_ops = {
	.snapshot = bsxe_kms_op_snapshot,
	.setMode = bsxe_kms_op_set_mode,
	.disable = bsxe_kms_op_disable,
	.power = bsxe_kms_op_power,
	.flip = bsxe_kms_op_flip,
	.vblankEnable = bsxe_kms_op_vblank,
	.backlight = bsxe_kms_op_backlight,
	.check = bsxe_kms_op_check,
	.backlightInfo = bsxe_kms_op_backlight_info,
	.sdp = bsxe_kms_op_sdp,
	.setModeFormat = bsxe_kms_op_set_mode_format,
	.gamma = bsxe_kms_op_gamma,
	.cursor = bsxe_kms_op_cursor,
	.setModeSource = bsxe_kms_op_set_mode_source,
	.reclaim = bsxe_kms_op_reclaim,
};

/* ---------------------------------------------------------------------------------------------- client */

/* #108: one ring line per new snapshot (the first hotplug pass included): connector state, mode count, size and the
 * first eight modes' refresh rates in mHz, in list order (preferred first), so a boot shows what the bridge offers.
 * Ring values allow no ',' (LogLine valueChar drops the pair), so the rates are separated by '/'. */
static void bsxe_kms_log_snapshot(uint32_t slot, const struct BsxeKmsSnapshot *s, uint32_t diff, int at, long probe_ms)
{
	char pairs[192];
	int n = snprintf(pairs, sizeof(pairs),
			 "what=kms-snapshot slot=%u epoch=%u connected=%u modes=%u diff=0x%x at=%d probe-ms=%ld", slot, s->epoch,
			 s->connected, s->modeCount, diff, at, probe_ms);
	uint32_t i;

	if (s->modeCount && n > 0 && n < (int)sizeof(pairs))
		n += snprintf(pairs + n, sizeof(pairs) - (size_t)n, " size=%ux%u refresh-mhz=", s->modes[0].hActive,
			      s->modes[0].vActive);
	for (i = 0; i < s->modeCount && i < 8 && n > 0 && n < (int)sizeof(pairs) - 12; i++)
		n += snprintf(pairs + n, sizeof(pairs) - (size_t)n, "%s%u", i ? "/" : "", s->modes[i].refreshMilliHz);
	bsxe_log_v1("step", 0, pairs);
}

/* #107 ext2: how long a lit head's sink may read disconnected before the pass reports it gone. Linux gives a
 * Type-C sink whose HPD was deasserted and reasserted without an unplug 5 s for its AUX to come back (5 retries of
 * HPD_RETRY_DELAY, intel_ddi.c:4806-4816, intel_hotplug.c:103), and keeps the CRTC lit meanwhile: the TC link reset
 * (intel_tc.c:1752-1760) and the retrain on the long pulse (intel_ddi.c:4781-4788) recommit it, nothing disables it.
 * The SKG H27P3 on TC1 pulses HPD 2.4 s and 0.26 s about 2.5 s after its first lighting.
 * #107 ext2b: one 5 s window was too short: in an earlier capture the same monitor stayed
 * away 5.46 s. Linux's window restarts with every HPD event (intel_hotplug.c:466-469 resets hotplug_retries), so a
 * sink that pulses again gets another 5 retries; this pass sees no event while the sink is away, so the hold runs
 * BSXE_KMS_HOLD_ROUNDS such rounds: the pass again every HPD_RETRY_DELAY, and a sink still away after 15 s is
 * reported gone.
 * #650: the hold is for a sink whose cable is still in, and the Type-C port says whether it is: Linux's TC code takes
 * a port with no live HPD as one without a partner and moves it to the disconnected (TBT-alt) mode
 * (intel_tc.c:1538-1541, 1842-1853, hpd_mask_to_target_mode). TCSS_DDI_STATUS reads 0 only with no live HPD in
 * either mode, the PHY not ready and no pin assignment. Rings: the XDR unplugged read 0 on every pass from the first;
 * the SKG unplugged read 0x8 for 1 s, then 0 from 2.1 s, after Linux's link reset; the SKG dropping
 * with its cable in read 0x8, once 0 at 2.3 s right after that reset, and live HPD again from 2.3-3.3 s.
 * So a port that reads 0 on every pass for BSXE_KMS_HOLD_RETRY_MS
 * ends the hold at once: the head is reported gone, as Linux reports a disconnected connector on that detect. */
#define BSXE_KMS_HOLD_RETRY_MS 1000	/* HPD_RETRY_DELAY */
#define BSXE_KMS_HOLD_RETRIES 5		/* per round: intel_ddi.c:4814, Type-C */
#define BSXE_KMS_HOLD_ROUNDS 3
#define BSXE_KMS_HOLD_MS (BSXE_KMS_HOLD_ROUNDS * BSXE_KMS_HOLD_RETRIES * BSXE_KMS_HOLD_RETRY_MS)

/* Head mutex held. A lit head whose sink reads disconnected keeps its CRTC and its snapshot (no epoch, no connect)
 * for BSXE_KMS_HOLD_MS, or until its Type-C port has read no partner for BSXE_KMS_HOLD_RETRY_MS. Returns the ms to
 * the next pass of the hold (BSXE_KMS_HOLD_RETRY_MS or what is left; the pass skips the head), 0 when the head is
 * not held. *started: this pass began the hold; *back_ms: the sink came back after that many ms of a hold, else -1;
 * *gone_ms: the port ended the hold after that many ms, else -1. */
static long bsxe_kms_hold(struct bsxe_kms_head *h, bool connected, bool *started, long *back_ms, long *gone_ms)
{
	long held_ms;
	ktime_t now;

	*started = false;
	*back_ms = -1;
	*gone_ms = -1;
	if (connected || !h->crtc || !h->snap.connected) {
		if (h->absent && connected)
			*back_ms = (long)(ktime_to_ns(ktime_sub(ktime_get(), h->absent_since)) / 1000000);
		h->absent = false;
		return 0;
	}
	if (!h->absent) {
		h->absent = *started = true;
		h->absent_since = ktime_get();
		h->hold_retries = 0;
		h->tc_empty = false;
	} else {
		h->hold_retries++;
	}
	now = ktime_get();
	h->hold_tcss = bsxe_kms_tc_status(h->connector);
	if (h->hold_tcss) {
		h->tc_empty = false;
	} else if (!h->tc_empty) {
		h->tc_empty = true;
		h->tc_empty_since = now;
	}
	held_ms = (long)(ktime_to_ns(ktime_sub(now, h->absent_since)) / 1000000);
	if (h->tc_empty && ktime_to_ns(ktime_sub(now, h->tc_empty_since)) / 1000000 >= BSXE_KMS_HOLD_RETRY_MS) {
		*gone_ms = held_ms;
		return 0;
	}
	if (held_ms >= BSXE_KMS_HOLD_MS)
		return 0;
	return min_t(long, BSXE_KMS_HOLD_MS - held_ms, BSXE_KMS_HOLD_RETRY_MS);
}

/* #107 ext3: in observed SKG H27P3 drops (HPD away 2.3-3.3 s), from 3.3 s
 * TCSS showed it live again, yet Linux's detect read disconnected for the remaining 11.7 s of the hold. Linux's own
 * handling ran (the port's HPD interrupt reaches i915_hotplug_work_func): on the drop intel_ddi_hotplug
 * (intel_ddi.c:4779-4789) queued the TC link reset, which 2 s later, the sink still away, recommitted the lit pipe
 * (intel_tc.c:1731-1760, 1670-1705). That modeset's enable takes the link again with the PHY reset to the target
 * mode of an absent sink, TBT-alt (intel_ddi.c:3686-3690; intel_tc.c:1774-1790, 1463-1474, 1383-1419). While the
 * lit pipe holds that link reference the mode is never updated again (intel_tc.c:1783: only without a link
 * reference), so the returned DP-alt sink fails intel_tc_port_connected's BIT(tc->mode) test (intel_tc.c:1632-1645)
 * and the link reset no longer applies (it wants mode DP-alt, intel_tc.c:1647-1660). Linux leaves the rest to its
 * client: on the disconnected connector userspace disables the CRTC, the disable drops the link reference
 * (intel_ddi.c:3303-3313) and the next detect reconnects the PHY in DP-alt (intel_tc.c:1781-1784) - the 0.4 s
 * returns after the bridge's off in the earlier runs. The hold does the client's part without telling WindowServer:
 * when Linux's live HPD shows a sink the port's current mode does not admit (bsxe_kms_tc_stale), the CRTC goes
 * inactive (crtc_state->active, keeping mode, connector and plane), detect runs again, and the sink back with the
 * same EDID gets the CRTC active again on the same mode (bsxe_kms_hold_relight). A sink live in the mode the link
 * still has (back before the reset's 2 s) is left to Linux's own retries for its AUX (intel_ddi.c:4807-4816).
 * Head mutex held; 0 when released, 1 when not applicable, else the commit's error. */
static int bsxe_kms_hold_release(struct bsxe_kms_head *h)
{
	struct bsxe_kms_req r = { .kind = BSXE_KMS_POWER, .crtc = h->crtc, .active = false };
	int ret;

	if (h->hold_off || h->power_off || !h->crtc->state->active || !bsxe_kms_tc_stale(h->connector))
		return 1;
	bsxe_kms_vbl_stop(h);
	ret = bsxe_kms_atomic(h, &r);
	if (ret) {
		bsxe_kms_vbl_attach(h, h->crtc);
		return ret;
	}
	WRITE_ONCE(h->hold_off, true);
	return 0;
}

/* Head mutex held: the released CRTC active again on its mode, its link taken in the mode Linux's detect just
 * reconnected (intel_ddi.c:3686-3690). */
static int bsxe_kms_hold_relight(struct bsxe_kms_head *h)
{
	struct bsxe_kms_req r = { .kind = BSXE_KMS_POWER, .crtc = h->crtc, .active = true };
	int ret = bsxe_kms_atomic(h, &r);

	WRITE_ONCE(h->hold_off, false);
	if (h->crtc->state->active)
		bsxe_kms_vbl_attach(h, h->crtc);
	return ret;
}

static void bsxe_kms_log_release(const struct bsxe_kms_head *h, int rc, long ms, bool detect)
{
	char pairs[96];

	snprintf(pairs, sizeof(pairs), "what=kms-hold-release slot=%u ms=%ld detect=%u", h->slot, ms, detect);
	bsxe_log_v1("step", rc, pairs);
}

/* #650 X8b: how long a head may wait unreported for a joined head to release its pipe before the wait is counted
 * expired: the joined head's connect, WindowServer applying a listed mode and that modeset (120-326 ms on the XDR,
 * #127). An expired head still waits; the release, whenever it comes, reports it. */
#define BSXE_KMS_JOIN_WAIT_MS 5000

static long bsxe_kms_join_waited(const struct bsxe_kms_head *h)
{
	return (long)(ktime_to_ns(ktime_sub(ktime_get(), h->wait_since)) / 1000000);
}

/* #650 X8b, head mutex held, after the probe and the hold: records whether the sink is present, and holds a head that
 * bsxe_kms_join_blocked finds blocked unreported (s becomes a disconnected snapshot, so WindowServer is not offered a
 * display no pipe can light). The other heads' probes count it (bsxe_kms_join_reserved), so the joined head's next
 * snapshot leaves out its joined modes; the modeset WindowServer then makes releases the secondary pipe, which reruns
 * the pass (bsxe_kms_join_changed) and reports this head. A head its framebuffer disabled is held the same way but
 * not counted, so nothing is withdrawn for it until bsxe_kms_op_reclaim, which restarts its wait; that wait continues
 * and ends here. *left: ms to the wait's bound, 0 none. Returns true when the
 * pass must run again for the heads probed before this one (the sink came or went, or the wait began). */
static bool bsxe_kms_join_settle(struct bsxe_kms_head *h, struct BsxeKmsSnapshot *s, struct bsxe_kms_join_probe *jp,
				 char *line, size_t cap, long *left)
{
	bool joiner = READ_ONCE(bsxe_kms.ext_joiner) != 0;
	bool again = joiner && h->bound && h->present != (s->connected != 0);
	long ms;

	*left = 0;
	WRITE_ONCE(h->present, s->connected != 0);
	if (!s->connected)
		WRITE_ONCE(h->declined, false);
	if (s->connected && bsxe_kms_join_blocked(h)) {
		if (!h->waiting) {
			bsxe_kms_join_wait_begin(h, line, cap);
			again = true;
		}
		ms = bsxe_kms_join_waited(h);
		if (!h->wait_expired)
			*left = ms < BSXE_KMS_JOIN_WAIT_MS ? BSXE_KMS_JOIN_WAIT_MS - ms : 1;
		memset(s, 0, sizeof(*s));
		s->version = BSXE_KMS_VERSION;
		memset(jp, 0, sizeof(*jp));
		jp->join_pipe = -1;
		return again;
	}
	if (h->waiting) {
		ms = bsxe_kms_join_waited(h);
		h->waiting = false;
		h->join.waiting = 0;
		h->join.wait_ms = (uint32_t)ms;
		if (s->connected)
			h->join.wait_reported++;
		snprintf(line, cap, "what=kms-join-wait-end slot=%u ms=%ld reported=%u expired=%u", h->slot, ms,
			 s->connected != 0, h->wait_expired);
	}
	return again;
}

/* #650 X8b: a wait that reached its bound is counted once; nothing else changes (no probe, no commit). */
static void bsxe_kms_join_wait_fn(struct work_struct *work)
{
	long left = 0;
	int slot;

	(void)work;
	mutex_lock(&bsxe_kms_hp_lock);
	for (slot = 0; slot < BSXE_KMS_SLOTS && !bsxe_kms.gone; slot++) {
		struct bsxe_kms_head *h = &bsxe_kms.heads[slot];
		char pairs[80] = "";
		long ms;

		mutex_lock(&h->lock);
		if (h->waiting && !h->wait_expired) {
			ms = bsxe_kms_join_waited(h);
			if (ms >= BSXE_KMS_JOIN_WAIT_MS) {
				h->wait_expired = true;
				h->join.wait_expired++;
				snprintf(pairs, sizeof(pairs), "what=kms-join-wait-expired slot=%u ms=%ld", h->slot, ms);
			} else if (!left || BSXE_KMS_JOIN_WAIT_MS - ms < left) {
				left = BSXE_KMS_JOIN_WAIT_MS - ms;
			}
		}
		mutex_unlock(&h->lock);
		if (pairs[0])
			bsxe_log_v1("step", -ETIMEDOUT, pairs);
	}
	if (left && !bsxe_kms.gone)
		mod_delayed_work(system_wq, &bsxe_kms.join_wait, msecs_to_jiffies((uint64_t)left));
	mutex_unlock(&bsxe_kms_hp_lock);
}

/* #650: a joined head that gave its pipe to another head goes back to its joined mode when that mode is listed again.
 * WindowServer moves the head to a listed mode when its joined mode is withheld (CoreDisplay's default, the
 * highest 5K refresh below 86 Hz without a default-resolution override: 69 Hz, runP), and when the mode list grows
 * again it sets the head's current mode once more (runP/NOTES.txt: four fastsets of the 69 Hz timing after the
 * relist), so nothing returns it; the bridge's Default flag does not count (IOFBBuildModeList clears it).
 * So the pass that lists the joined mode again lights it on
 * the head buffer before the connect it raises, which then reports it current; this is once, and only while the head
 * still runs the mode WindowServer set when the joined one went away (a mode picked by hand since, bsxe_kms_set_mode,
 * is kept). Head mutex held, changed: the pass's snapshot is new. Returns the return's result, 1 when none ran. */
static int bsxe_kms_join_back(struct bsxe_kms_head *h, bool changed, const struct bsxe_kms_join_probe *jp,
			      int *index, struct BsxeKmsPlan *plan)
{
	int i, ret;

	*index = -1;
	if (!changed || !h->crtc)
		return 1;
	if (!h->back_armed) {
		if (jp->withheld && bsxe_kms_mode_pipes(h, &h->mode) > 1 && bsxe_kms_mode_index(h) < 0) {
			h->back_armed = true;
			h->back_forced = false;
			drm_mode_copy(&h->back_mode, &h->mode);
		}
		return 1;
	}
	for (i = 0; i < (int)h->snap.modeCount; i++)
		if (drm_mode_equal(&h->modes[i], &h->back_mode))
			break;
	if (i == (int)h->snap.modeCount)
		return 1;
	/* jp->reserved was read by the probe, before this head's mutex and without the other heads' (bsxe_kms_probe).
	 * A head that began to need a pipe since then (the panel's reclaim as the lid opens: bsxe_kms_op_reclaim takes
	 * only the panel's mutex, found a pipe free and answered 0) is not in that count, and the joined mode would
	 * take the pipe it was promised: the panel's mode set would find no CRTC. The return stays armed; the pass
	 * that head scheduled probes with it counted and decides. */
	if (bsxe_kms_join_reserved(h) > jp->reserved)
		return 1;
	h->back_armed = false;
	if (!h->back_forced || !drm_mode_equal(&h->mode, &h->back_forced_mode) || !h->crtc->state->active ||
	    h->power_off || h->hold_off || h->dead || !bsxe_kms_buffer_fits(h, &h->modes[i]))
		return 1;
	*index = i;
	ret = bsxe_kms_light(h, &h->modes[i], h->buffer, plan);
	if (!ret)
		drm_mode_copy(&h->mode, &h->modes[i]);
	return ret;
}

/* Section 1.3 hotplug callback, modelled on drm_fb_helper_hotplug_event: probe every slot, raise connect on a
 * changed snapshot, disable a head whose sink went away (a lit head's after the hold above), and recommit a mode
 * whose link went BAD once per event when the mode is still listed (drm_atomic_uapi.c:724-737). Always 0: a failing
 * hotplug callback is never called again (drm_client_event.c:84-86). */
static int bsxe_kms_client_hotplug(struct drm_client_dev *client)
{
	struct BsxeKmsSnapshot *s = kmalloc(sizeof(*s), GFP_KERNEL);
	struct drm_display_mode *modes = kmalloc_array(BSXE_KMS_MAX_MODES, sizeof(*modes), GFP_KERNEL);
	long recheck_ms = 0, join_ms = 0;
	bool again = false;
	int slot;
	/* #650: the pass line: time waiting for the lock, the whole pass, each slot's probe and HPD interrupts */
	ktime_t pass_t0 = ktime_get(), locked_t0;
	long slot_probe_ms[BSXE_KMS_SLOTS], slot_hpd_ago[BSXE_KMS_SLOTS];
	uint32_t slot_hpd[BSXE_KMS_SLOTS], fresh_count = 0;
	bool slot_hpd_long[BSXE_KMS_SLOTS];
	char pass_line[192];
	int pn;

	if (!s || !modes) {
		kfree(s);
		kfree(modes);
		return 0;
	}
	for (slot = 0; slot < BSXE_KMS_SLOTS; slot++) {
		slot_probe_ms[slot] = slot_hpd_ago[slot] = -1;
		slot_hpd[slot] = 0;
		slot_hpd_long[slot] = false;
	}
	mutex_lock(&bsxe_kms_hp_lock);
	if (READ_ONCE(bsxe_kms.pm_suspended)) {	/* #684: bsxe_kms_pm_resume runs one */
		mutex_unlock(&bsxe_kms_hp_lock);
		bsxe_kms_pm_count(&bsxe_kms.pm.passes);
		kfree(modes);
		kfree(s);
		return 0;
	}
	locked_t0 = ktime_get();
	/* Linux adds and removes MST stream connectors before its client hotplug callback. Reconcile the three external
	 * framebuffer slots first, so this pass probes the stream connectors rather than their physical SST roots. */
	bsxe_kms_map_slots(bsxe_kms.drm);
	for (slot = 0; slot < BSXE_KMS_SLOTS && !bsxe_kms.gone; slot++) {
		struct bsxe_kms_head *h = &bsxe_kms.heads[slot];
		struct BsxeKmsEvents ev;
		void (*dead_fn)(void *ctx, int32_t reason);
		bool link_bad, changed, fresh, died = false, relit = false;
		uint32_t lrr;
		struct BsxeKmsPlan relight_plan = { 0 };
		int relight_rc = 0;
		uint32_t epoch;
		bool hold_started;
		long hold_ms, back_ms, gone_ms, held = 0, probe_ms;
		ktime_t probe_t0;
		int release_rc = 1, relight_hold_rc = 1, relit_index = -1, back_rc, back_index;
		struct BsxeKmsPlan back_plan = { 0 };
		char pairs[120], held_line[120] = "", wait_line[96] = "";
		struct bsxe_kms_join_probe jp;
		long wait_left;
		uint32_t diff;
		int diff_at;

		if (!h->connector) {
			/* A topology can expose fewer streams than external framebuffer slots. Publish an ordinary disconnected
			 * snapshot, so removing one MST stream does not disturb the slot that owns another stream. */
			mutex_lock(&h->lock);
			changed = h->connector_changed || !h->snap.epoch || h->snap.connected || h->snap.modeCount ||
				  h->snap.edidBytes;
			if (changed)
				bsxe_kms_snap_absent(h);
			h->connector_changed = false;
			epoch = h->snap.epoch;
			ev = h->events;
			changed = changed && h->bound;
			mutex_unlock(&h->lock);
			if (changed) {
				bsxe_kms_log_snapshot(h->slot, &h->snap, BSXE_KMS_DIFF_CONNECTED, -1, 0);
				if (ev.connect)
					ev.connect(ev.ctx, epoch);
			}
			continue;
		}
		probe_t0 = ktime_get();
		lrr = bsxe_kms_probe(h, s, modes, &link_bad, &jp);
		/* #650: Linux's detect and fill_modes for this head (AUX, EDID), on the snapshot line */
		probe_ms = (long)(ktime_to_ns(ktime_sub(ktime_get(), probe_t0)) / 1000000);
		slot_probe_ms[slot] = probe_ms;
		slot_hpd[slot] = bsxe_kms_hpd_irqs(h->connector, &slot_hpd_ago[slot], &slot_hpd_long[slot]);
		mutex_lock(&h->lock);
		hold_ms = bsxe_kms_hold(h, s->connected, &hold_started, &back_ms, &gone_ms);
		if (gone_ms >= 0)	/* #650: the port has no partner: reported now */
			snprintf(held_line, sizeof(held_line), "what=kms-hold-gone slot=%u n=%u ms=%ld tcss=0x%x", h->slot,
				 h->hold_retries, gone_ms, h->hold_tcss);
		if (hold_ms) {
			held = (long)(ktime_to_ns(ktime_sub(ktime_get(), h->absent_since)) / 1000000);
			/* what Linux's detect read and the port's TCSS_DDI_STATUS, at the start and at each retry */
			if (hold_started)
				snprintf(held_line, sizeof(held_line), "what=kms-hold slot=%u hold-ms=%u detect=%u tcss=0x%x",
					 h->slot, BSXE_KMS_HOLD_MS, s->connected, h->hold_tcss);
			else
				snprintf(held_line, sizeof(held_line),
					 "what=kms-hold-retry slot=%u n=%u ms=%ld detect=%u tcss=0x%x", h->slot,
					 h->hold_retries, held, s->connected, h->hold_tcss);
			/* #107 ext3: the sink live again behind a link Linux reset for an absent sink: release, detect again */
			release_rc = bsxe_kms_hold_release(h);
			if (!release_rc) {
				bsxe_kms_probe(h, s, modes, &link_bad, &jp);
				if (s->connected)
					hold_ms = bsxe_kms_hold(h, true, &hold_started, &back_ms, &gone_ms);
			}
		}
		if (hold_ms) {
			mutex_unlock(&h->lock);
			if (!recheck_ms || hold_ms < recheck_ms)
				recheck_ms = hold_ms;
			bsxe_log_v1("step", 0, held_line);
			if (release_rc != 1)
				bsxe_kms_log_release(h, release_rc, held, s->connected);
			continue;
		}
		if (bsxe_kms_join_settle(h, s, &jp, wait_line, sizeof(wait_line), &wait_left))
			again = true;
		if (h->waiting) {
			lrr = 0;
			link_bad = false;
		}
		if (wait_left && (!join_ms || wait_left < join_ms))
			join_ms = wait_left;
		diff = bsxe_kms_snap_differs(s, &h->snap, &diff_at);
		if (h->connector_changed)
			diff |= BSXE_KMS_DIFF_IDENTITY;
		changed = !h->snap.epoch || diff;
		fresh = changed;
		if (changed) {
			s->epoch = h->snap.epoch + 1;
			h->snap = *s;
			memcpy(h->modes, modes, s->modeCount * sizeof(*modes));
			h->lrr_modes = lrr;
		}
		h->connector_changed = false;
		h->join.joined_modes = jp.joined;	/* the listed modes are h->modes either way (same list if unchanged) */
		h->join.listed = jp.listed;
		h->join.withheld = jp.withheld;
		h->join.join_pipe = jp.join_pipe;
		h->join.reserved = jp.reserved;
		back_rc = bsxe_kms_join_back(h, changed, &jp, &back_index, &back_plan);
		/* #107 ext3: the same sink back after the hold's release: its CRTC active again on the held mode. Another
		 * sink stays inactive for the mode WindowServer picks on the connect (bsxe_kms_light ends the release). */
		if (h->crtc && h->hold_off && h->snap.connected && !fresh && !h->power_off) {
			relight_hold_rc = bsxe_kms_hold_relight(h);
			relit_index = bsxe_kms_mode_index(h);
			if (relight_hold_rc && !h->dead)
				died = h->dead = true;
		}
		if (h->crtc && h->snap.connected && h->vrr.twin && !bsxe_kms_vrr_offered(h)) {
			h->vrr.twin = false;
			bsxe_kms_vrr_sync(h);
		}
		if (h->crtc && !h->snap.connected) {
			bsxe_kms_off(h);
		} else if (h->crtc && link_bad && bsxe_kms_mode_index(h) >= 0) {
			struct bsxe_kms_req r = { .kind = BSXE_KMS_RECOVER, .crtc = h->crtc };
			struct drm_property_blob *hdr_old = h->hdr.blob;
			bool hdr_was = h->hdr.on, drop_hdr = false;

			/* Linux already fell back (intel_dp_queue_modeset_retry_work); one recommit, then dead.
			 * When fallback lowers pipeBpp below 30 or HDR10 is no longer offered, reset connector
			 * HDR10 properties in the recovery commit so wire metadata matches the 24 bpp pipe (#675). */
			if (!h->recovering) {
				if (hdr_was) {
					struct bsxe_kms_req p = { .kind = BSXE_KMS_RECOVER, .crtc = h->crtc,
								  .check_only = true, .plan = &relight_plan };

					drop_hdr = !bsxe_kms_hdr_offered(h) || bsxe_kms_atomic(h, &p) ||
						   (relight_plan.pipeBpp && relight_plan.pipeBpp < 30);
				}
				if (drop_hdr) {
					h->hdr.on = false;
					h->hdr.blob = NULL;
					r.hdr_reset = true;
				}
				bsxe_kms_vrr_apply(h, false);
				relight_rc = bsxe_kms_atomic(h, &r);
				if (!relight_rc) {
					if (drop_hdr) {
						drm_property_blob_put(hdr_old);
						h->hdr.changes++;
					}
					h->recovering = true;
					/* A fallback can lower the available depth while the timings and EDID still
					 * match. Invalidate bpp_valid and let Display latch the replanned depths. */
					if (h->deep) {
						h->bpp_valid = false;
						if (!changed) {
							++h->snap.epoch;
							changed = true;
						}
					}
				} else if (drop_hdr) {
					h->hdr.on = hdr_was;
					h->hdr.blob = hdr_old;
				}
				bsxe_kms_vrr_sync(h);
			} else {
				relight_rc = -EIO;
			}
			if (relight_rc && !h->dead)
				died = h->dead = true;
		} else if (h->crtc && link_bad && h->claimed) {
			struct drm_property_blob *hdr_old = h->hdr.blob;
			bool hdr_was = h->hdr.on, vrr_was = h->vrr.twin;

			/* #120 A1: the fallback pruned the head's mode (a 120 Hz claim the lowered link cannot carry); one
			 * modeset of the preferred mode on the head buffer, what Linux asks of a client on BAD (re-probe,
			 * set a mode still listed; intel_dp.c:6498-6517), then dead as above. Relighting modes[0] clears
			 * HDR10 and VRR twin state from the pruned mode (#675). */
			relit = !h->recovering && h->snap.modeCount && bsxe_kms_buffer_fits(h, &h->modes[0]);
			if (relit) {
				bsxe_kms_vrr_apply(h, false);
				h->vrr.twin = false;
				h->hdr.on = false;
				h->hdr.blob = NULL;
			}
			relight_rc = relit ? bsxe_kms_light(h, &h->modes[0], h->buffer, &relight_plan) : -ENOENT;
			if (!relight_rc) {
				drm_property_blob_put(hdr_old);
				if (hdr_was)
					h->hdr.changes++;
				if (h->deep)
					h->bpp_valid = false;
				drm_mode_copy(&h->mode, &h->modes[0]);
				drm_mode_copy(&h->default_mode, &h->mode);
				h->has_default = true;
				h->recovering = true;
				h->dead = false;
				bsxe_kms_vrr_sync(h);
			} else {
				if (relit) {
					h->hdr.on = hdr_was;
					h->hdr.blob = hdr_old;
					h->vrr.twin = vrr_was;
					bsxe_kms_vrr_sync(h);
				}
				if (!h->dead)
					died = h->dead = true;
			}
		} else if (!link_bad) {
			h->recovering = false;
			if (h->crtc && h->snap.connected && h->hdr.on && !bsxe_kms_hdr_offered(h)) {
				struct bsxe_kms_req r = { .kind = BSXE_KMS_RECOVER, .crtc = h->crtc, .hdr_reset = true };
				struct drm_property_blob *hdr_old = h->hdr.blob;

				h->hdr.on = false;
				h->hdr.blob = NULL;
				bsxe_kms_vrr_apply(h, false);
				if (!bsxe_kms_atomic(h, &r)) {
					drm_property_blob_put(hdr_old);
					h->hdr.changes++;
				} else {
					h->hdr.on = true;
					h->hdr.blob = hdr_old;
				}
				bsxe_kms_vrr_sync(h);
			}
		}
		epoch = h->snap.epoch;
		ev = h->events;
		dead_fn = h->dead_fn;
		changed = changed && h->bound;
		died = died && h->bound;
		mutex_unlock(&h->lock);
		if (held_line[0])
			bsxe_log_v1("step", 0, held_line);
		if (wait_line[0])
			bsxe_log_v1("step", 0, wait_line);
		if (release_rc != 1)
			bsxe_kms_log_release(h, release_rc, held, s->connected);
		if (back_ms >= 0) {
			/* same=1: the snapshot held through the drop still matches; 0: another sink, or the hold had already
			 * reported this one gone (then it is compared with the disconnected snapshot) */
			snprintf(pairs, sizeof(pairs), "what=kms-hold-back slot=%u ms=%ld same=%u", h->slot, back_ms, !fresh);
			bsxe_log_v1("step", 0, pairs);
		}
		fresh_count += fresh;
		if (fresh)
			bsxe_kms_log_snapshot(h->slot, s, diff, diff_at, probe_ms);
		if (relight_hold_rc != 1) {
			snprintf(pairs, sizeof(pairs), "what=kms-hold-relit slot=%u index=%d", h->slot, relit_index);
			bsxe_log_v1("step", relight_hold_rc, pairs);
		}
		if (back_rc != 1) {
			snprintf(pairs, sizeof(pairs), "what=kms-join-back slot=%u index=%d port-clock=%u lanes=%u cdclk=%u",
				 h->slot, back_index, back_plan.portClockKHz, back_plan.lanes, back_plan.cdclkKHz);
			bsxe_log_v1("step", back_rc, pairs);
		}
		if (relit) {
			snprintf(pairs, sizeof(pairs), "what=kms-relight slot=%u index=0 port-clock=%u lanes=%u cdclk=%u",
				 h->slot, relight_plan.portClockKHz, relight_plan.lanes, relight_plan.cdclkKHz);
			bsxe_log_v1("step", relight_rc, pairs);
		}
		if (died)
			pr_err("bsxe_kms: slot %u: link status BAD after the recommit\n", h->slot);
		if (died && dead_fn)
			dead_fn(ev.ctx, BSXE_KMS_DEAD_LINK);
		if (changed && ev.connect)
			ev.connect(ev.ctx, epoch);
	}
	/* a held sink that stays away raises no further hotplug event: this pass runs again when its hold ends */
	/* #650 X8b: again first, so a hold's later delay does not replace it (the hold re-arms on that pass) */
	if (again)
		mod_delayed_work(system_wq, &bsxe_kms.recheck, 0);
	else if (recheck_ms)
		mod_delayed_work(system_wq, &bsxe_kms.recheck, msecs_to_jiffies((uint64_t)recheck_ms));
	if (join_ms)
		mod_delayed_work(system_wq, &bsxe_kms.join_wait, msecs_to_jiffies((uint64_t)join_ms));
	/* fresh=0: the pass found nothing new; hpd=<interrupts on the slot's pin>:<ms since the newest>:<L long, S short>; no @, LogLine.hpp:7 rejects it */
	pn = snprintf(pass_line, sizeof(pass_line), "what=kms-pass wait-ms=%ld ms=%ld fresh=%u probe-ms=",
		      (long)(ktime_to_ns(ktime_sub(locked_t0, pass_t0)) / 1000000),
		      (long)(ktime_to_ns(ktime_sub(ktime_get(), locked_t0)) / 1000000), fresh_count);
	for (slot = 0; slot < BSXE_KMS_SLOTS && pn > 0 && pn < (int)sizeof(pass_line); slot++)
		pn += snprintf(pass_line + pn, sizeof(pass_line) - (size_t)pn, "%s%ld", slot ? "/" : "", slot_probe_ms[slot]);
	for (slot = 0; slot < BSXE_KMS_SLOTS && pn > 0 && pn < (int)sizeof(pass_line); slot++)
		pn += snprintf(pass_line + pn, sizeof(pass_line) - (size_t)pn, "%s%u:%ld:%c", slot ? "/" : " hpd=",
			       slot_hpd[slot], slot_hpd_ago[slot], slot_hpd_long[slot] ? 'L' : 'S');
	bsxe_log_v1("step", 0, pass_line);
	mutex_unlock(&bsxe_kms_hp_lock);
	kfree(modes);
	kfree(s);
	return 0;
}

static void bsxe_kms_recheck_fn(struct work_struct *work)
{
	(void)work;
	bsxe_kms_client_hotplug(&bsxe_kms.client);
}

/* drm_dev_unregister -> drm_client_dev_unregister (drm_drv.c:1040), clientlist_mutex held. Ops answer -ENODEV
 * from here on; the records stay (framebuffers may still hold head pointers). */
static void bsxe_kms_client_unregister(struct drm_client_dev *client)
{
	int slot;

	mutex_lock(&bsxe_kms_hp_lock);
	WRITE_ONCE(bsxe_kms.gone, true);
	/* The device leaves while macOS has the display asleep. Every later power op is refused before it could
	 * report the wake, so the watcher is told now that the sleep it follows is over. */
	(void)bsxe_kms_sleep_wake();
	for (slot = 0; slot < BSXE_KMS_SLOTS; slot++) {
		struct bsxe_kms_head *h = &bsxe_kms.heads[slot];

		mutex_lock(&h->lock);
		bsxe_kms_vbl_stop(h);
		h->vbl_on = false;
		if (h->buffer)
			bsxe_kms_fb_put(h->buffer);
		h->buffer = NULL;
		h->src_w = h->src_h = 0;
		bsxe_kms_fb_put(h->cursor.fb);
		h->cursor.fb = NULL;
		h->cursor.used = false;
		h->cursor.owed = false;
		h->cursor.record.visible = h->cursor.record.size = 0;
		h->format = 0;
		h->crtc = NULL;
		h->hold_off = false;
		if (h->connector)
			drm_connector_put(h->connector);
		h->connector = NULL;
		mutex_unlock(&h->lock);
	}
	mutex_unlock(&bsxe_kms_hp_lock);
	/* A capture leaves on gone or the current vblank wait's existing timeout. */
	mutex_lock(&bsxe_kms_sample_lock);
	mutex_unlock(&bsxe_kms_sample_lock);
	cancel_delayed_work_sync(&bsxe_kms.recheck);	/* a pass it runs from here on sees gone and arms nothing */
	cancel_delayed_work_sync(&bsxe_kms.join_wait);
	for (slot = 0; slot < BSXE_KMS_SLOTS; slot++) {	/* #989: a call it runs from here on sees gone as well */
		if (bsxe_kms.heads[slot].cursor.fine)
			bsxe_kms_fine_cancel(bsxe_kms.heads[slot].cursor.fine);
		if (bsxe_kms.heads[slot].hold.fine)
			bsxe_kms_fine_cancel(bsxe_kms.heads[slot].hold.fine);
	}
	drm_client_release(client);
}

static const struct drm_client_funcs bsxe_kms_client_funcs = {
	.owner = THIS_MODULE,
	.unregister = bsxe_kms_client_unregister,
	.hotplug = bsxe_kms_client_hotplug,
};

static bool bsxe_kms_connector_present(struct drm_device *dev, const struct drm_connector *wanted)
{
	struct drm_connector_list_iter iter;
	struct drm_connector *c;
	bool found = false;

	drm_connector_list_iter_begin(dev, &iter);
	drm_for_each_connector_iter(c, &iter)
		if (c == wanted) {
			found = true;
			break;
		}
	drm_connector_list_iter_end(&iter);
	return found;
}

static bool bsxe_kms_port_has_stream(struct drm_device *dev, const struct drm_connector *root)
{
	struct drm_connector_list_iter iter;
	struct drm_connector *c;
	bool found = false;

	drm_connector_list_iter_begin(dev, &iter);
	drm_for_each_connector_iter(c, &iter)
		if (bsxe_kms_connector_mst(c) && bsxe_kms_connector_same_port(root, c)) {
			found = true;
			break;
		}
	drm_connector_list_iter_end(&iter);
	return found;
}

static int bsxe_kms_root_slot(struct drm_device *dev, const struct drm_connector *root)
{
	struct drm_connector_list_iter iter;
	struct drm_connector *c;
	int slot = 1;

	drm_connector_list_iter_begin(dev, &iter);
	drm_for_each_connector_iter(c, &iter) {
		if (c->connector_type != DRM_MODE_CONNECTOR_DisplayPort || bsxe_kms_connector_mst(c))
			continue;
		if (c == root)
			break;
		slot++;
	}
	drm_connector_list_iter_end(&iter);
	return slot < BSXE_KMS_SLOTS ? slot : -1;
}

static bool bsxe_kms_slot_has(struct drm_connector *const wanted[BSXE_KMS_SLOTS], const struct drm_connector *c)
{
	int slot;

	for (slot = 0; slot < BSXE_KMS_SLOTS; slot++)
		if (wanted[slot] == c)
			return true;
	return false;
}

static int bsxe_kms_empty_slot(struct drm_connector *const wanted[BSXE_KMS_SLOTS])
{
	int slot;

	for (slot = 1; slot < BSXE_KMS_SLOTS; slot++)
		if (!wanted[slot])
			return slot;
	return -1;
}

static void bsxe_kms_want(struct drm_connector *wanted[BSXE_KMS_SLOTS], struct drm_connector *c, int preferred)
{
	int slot = preferred > 0 && preferred < BSXE_KMS_SLOTS && !wanted[preferred] ? preferred :
		   bsxe_kms_empty_slot(wanted);

	if (slot < 0 || bsxe_kms_slot_has(wanted, c))
		return;
	drm_connector_get(c);
	wanted[slot] = c;
}

static void bsxe_kms_reset_connector(struct bsxe_kms_head *h)
{
	h->claimed = h->recovering = h->dead = h->absent = h->tc_empty = h->hold_off = false;
	h->hold_retries = h->hold_tcss = 0;
	h->waiting = h->back_armed = h->back_forced = false;
	h->bpp_valid = false;
	h->has_default = false;
	memset(&h->join, 0, sizeof(h->join));
	h->join.primary = h->join.join_pipe = h->join.moved_from = h->join.moved_to = -1;
}

/* Adopt a connector left active by firmware before any framebuffer owns this slot. Dynamic MST streams are inactive
 * when Linux adds them, so a later remap keeps the framebuffer's own buffer and waits for its first setMode. */
static void bsxe_kms_adopt_connector(struct bsxe_kms_head *h, struct drm_connector *c)
{
	struct drm_crtc *crtc;

	if (h->bound)
		return;
	drm_modeset_lock_all(c->dev);
	crtc = c->state->crtc;
	if (!crtc || !crtc->state->active)
		goto out;
	h->crtc = crtc;
	drm_mode_copy(&h->mode, &crtc->state->mode);
	if (crtc->primary->state->crtc == crtc && crtc->primary->state->fb) {
		h->buffer = crtc->primary->state->fb;
		h->src_w = h->src_h = 0;
		drm_framebuffer_get(h->buffer);
		h->pitch = h->buffer->pitches[0];
		h->format = bsxe_kms_fb_format(h->buffer); /* XRGB8888: TakeoverChecks admits no other */
	}
	drm_vblank_work_init(&h->vbl_work, crtc, bsxe_kms_vbl_fn);
	h->vbl_work_crtc = crtc;
	h->vbl_crtc = crtc;
out:
	drm_modeset_unlock_all(c->dev);
}

/* The external framebuffers are a three-slot pool, not permanent references to the three physical DP roots. Linux
 * creates a connector for every MST stream after topology discovery (intel_dp_mst.c:mst_topology_add_connector), and
 * keeps the physical root connected as well. A stream shadows its root; connected SST roots keep their current slot;
 * additional streams take otherwise idle root slots. This is the same resource order Linux exposes to a compositor:
 * connector discovery first, then an atomic CRTC/link/PLL/bandwidth check for each selected stream.
 *
 * The hotplug pass holds bsxe_kms_hp_lock and all head mutexes while publishing a new ownership map. It disables
 * every changed active head before transferring any connector reference. A disable failure may leave an earlier
 * head dark, but every slot keeps its old connector; the next hotplug pass retries without duplicate ownership. */
static void bsxe_kms_map_slots(struct drm_device *dev)
{
	struct drm_connector *wanted[BSXE_KMS_SLOTS] = { 0 };
	struct drm_connector_list_iter iter;
	struct drm_connector *c;
	int slot, pass, ret = 0, failed_slot = -1;
	uint32_t failed_old = 0, failed_new = 0, failed_mst = 0;
	char pairs[112];

	/* The panel never participates in external slot reassignment. */
	if (bsxe_kms.heads[0].connector && bsxe_kms_connector_present(dev, bsxe_kms.heads[0].connector)) {
		drm_connector_get(bsxe_kms.heads[0].connector);
		wanted[0] = bsxe_kms.heads[0].connector;
	} else {
		drm_connector_list_iter_begin(dev, &iter);
		drm_for_each_connector_iter(c, &iter)
			if (c->connector_type == DRM_MODE_CONNECTOR_eDP) {
				drm_connector_get(c);
				wanted[0] = c;
				break;
			}
		drm_connector_list_iter_end(&iter);
	}

	/* Preserve connected stream and SST ownership first. A registered but disconnected dynamic object is retained only
	 * after every connected output has a slot, so a stale branch port cannot hide a newly connected sink. */
	for (slot = 1; slot < BSXE_KMS_SLOTS; slot++) {
		c = bsxe_kms.heads[slot].connector;
		if (c && c->status == connector_status_connected && bsxe_kms_connector_mst(c) &&
		    bsxe_kms_connector_present(dev, c))
			bsxe_kms_want(wanted, c, slot);
	}
	for (slot = 1; slot < BSXE_KMS_SLOTS; slot++) {
		c = bsxe_kms.heads[slot].connector;
		if (c && !bsxe_kms_connector_mst(c) && c->status == connector_status_connected &&
		    bsxe_kms_connector_present(dev, c) && !bsxe_kms_port_has_stream(dev, c))
			bsxe_kms_want(wanted, c, slot);
	}
	for (pass = 0; pass < 2; pass++) {
		drm_connector_list_iter_begin(dev, &iter);
		drm_for_each_connector_iter(c, &iter) {
			struct drm_connector_list_iter roots;
			struct drm_connector *root;
			int preferred = -1;

			if (c->connector_type != DRM_MODE_CONNECTOR_DisplayPort ||
			    c->status != connector_status_connected || bsxe_kms_slot_has(wanted, c) ||
			    bsxe_kms_connector_mst(c) != (pass == 1) ||
			    (!bsxe_kms_connector_mst(c) && bsxe_kms_port_has_stream(dev, c)))
				continue;
			if (bsxe_kms_connector_mst(c)) {
				drm_connector_list_iter_begin(dev, &roots);
				drm_for_each_connector_iter(root, &roots)
					if (!bsxe_kms_connector_mst(root) && bsxe_kms_connector_same_port(root, c)) {
						preferred = bsxe_kms_root_slot(dev, root);
						break;
					}
				drm_connector_list_iter_end(&roots);
			} else {
				preferred = bsxe_kms_root_slot(dev, c);
			}
			bsxe_kms_want(wanted, c, preferred);
		}
		drm_connector_list_iter_end(&iter);
	}
	/* Retain disconnected stream objects only in capacity left by connected roots and streams. Existing objects keep
	 * their old slot when possible, then any remaining topology object may take an empty slot. */
	for (slot = 1; slot < BSXE_KMS_SLOTS; slot++) {
		c = bsxe_kms.heads[slot].connector;
		if (c && c->status != connector_status_connected && bsxe_kms_connector_mst(c) &&
		    bsxe_kms_connector_present(dev, c))
			bsxe_kms_want(wanted, c, slot);
	}
	drm_connector_list_iter_begin(dev, &iter);
	drm_for_each_connector_iter(c, &iter) {
		if (bsxe_kms_connector_mst(c) && c->status != connector_status_connected)
			bsxe_kms_want(wanted, c, -1);
	}
	drm_connector_list_iter_end(&iter);
	/* Unused physical roots keep empty framebuffer slots ready for a later SST hotplug, after every live stream has
	 * an owner. Roots shadowed by an MST topology remain out of the pool. */
	drm_connector_list_iter_begin(dev, &iter);
	drm_for_each_connector_iter(c, &iter) {
		int preferred;

		if (c->connector_type != DRM_MODE_CONNECTOR_DisplayPort || bsxe_kms_connector_mst(c) ||
		    bsxe_kms_port_has_stream(dev, c) || bsxe_kms_slot_has(wanted, c))
			continue;
		preferred = bsxe_kms_root_slot(dev, c);
		bsxe_kms_want(wanted, c, preferred);
	}
	drm_connector_list_iter_end(&iter);

	/* Connector ownership changes as one transaction. Holding every head mutex prevents a framebuffer operation from
	 * relighting a head between the disable phase and the reference-transfer phase. */
	for (slot = 0; slot < BSXE_KMS_SLOTS; slot++)
		mutex_lock(&bsxe_kms.heads[slot].lock);
	for (slot = 0; slot < BSXE_KMS_SLOTS; slot++) {
		struct bsxe_kms_head *h = &bsxe_kms.heads[slot];

		if (h->connector == wanted[slot] || !h->crtc)
			continue;
		ret = bsxe_kms_off(h);
		if (!ret)
			continue;
		failed_slot = slot;
		failed_old = h->connector ? h->connector->base.id : 0;
		failed_new = wanted[slot] ? wanted[slot]->base.id : 0;
		failed_mst = wanted[slot] ? bsxe_kms_connector_mst(wanted[slot]) : 0;
		goto abort;
	}
	for (slot = 0; slot < BSXE_KMS_SLOTS; slot++) {
		struct bsxe_kms_head *h = &bsxe_kms.heads[slot];
		struct drm_connector *old = h->connector;

		if (old == wanted[slot]) {
			if (wanted[slot])
				drm_connector_put(wanted[slot]);
			wanted[slot] = NULL;
			continue;
		}
		h->connector = wanted[slot];
		wanted[slot] = NULL; /* transfer the candidate map's connector reference to the head */
		h->connector_changed = true;
		bsxe_kms_reset_connector(h);
		if (h->connector) {
			if (slot && READ_ONCE(bsxe_kms.ext_dsc))
				bsxe_kms_force_dsc(h->connector, true);
			bsxe_kms_adopt_connector(h, h->connector);
		}
		snprintf(pairs, sizeof(pairs), "what=kms-slot slot=%d old=%u new=%u mst=%u", slot,
			 old ? old->base.id : 0, h->connector ? h->connector->base.id : 0,
			 h->connector ? bsxe_kms_connector_mst(h->connector) : 0);
		if (old)
			drm_connector_put(old);
		bsxe_log_v1("step", 0, pairs);
	}
	for (slot = BSXE_KMS_SLOTS - 1; slot >= 0; slot--)
		mutex_unlock(&bsxe_kms.heads[slot].lock);
	return;

abort:
	for (slot = 0; slot < BSXE_KMS_SLOTS; slot++)
		if (wanted[slot])
			drm_connector_put(wanted[slot]);
	for (slot = BSXE_KMS_SLOTS - 1; slot >= 0; slot--)
		mutex_unlock(&bsxe_kms.heads[slot].lock);
	snprintf(pairs, sizeof(pairs), "what=kms-slot slot=%d old=%u new=%u mst=%u", failed_slot,
		 failed_old, failed_new, failed_mst);
	bsxe_log_v1("step", ret, pairs);
}

/* bsxe_kms_lock held. The bridge starts with the first bind: the nub exists only after xe_device_probe returned
 * (stage gate open), so this is the "after probe with probe_display" point of section 1.2. */
static int bsxe_kms_start(void)
{
	struct drm_device *dev;
	uint32_t slot;
	int ret;

	if (bsxe_kms.started)
		return bsxe_kms.gone ? -ENODEV : 0;
	dev = bsxe_kms_drm();
	if (!dev)
		return -EOPNOTSUPP;
	for (slot = 0; slot < BSXE_KMS_SLOTS; slot++) {
		struct bsxe_kms_head *h = &bsxe_kms.heads[slot];

		h->slot = slot;
		mutex_init(&h->lock);
		INIT_DELAYED_WORK(&h->gamma.work, bsxe_kms_gamma_fn);	/* #604 */
		INIT_DELAYED_WORK(&h->cursor.push, bsxe_kms_cursor_push_fn);	/* #967 */
		INIT_DELAYED_WORK(&h->cursor.idle, bsxe_kms_cursor_idle_fn);	/* #989 */
		if (!h->cursor.fine)	/* kept for the kext's life; null: #967's decision stays */
			h->cursor.fine = bsxe_kms_fine_alloc(bsxe_kms_cursor_fine_fn, h);
		if (!h->hold.fine)	/* kept for the kext's life; null: every push goes with its commit */
			h->hold.fine = bsxe_kms_fine_alloc(bsxe_kms_hold_fine_fn, h);
		INIT_DELAYED_WORK(&h->sync_work, bsxe_kms_sync_fn);	/* #127 */
		h->sync.retrain_rc = 1;
		spin_lock_init(&h->flip_lock);
		spin_lock_init(&h->vbl_lock);
		init_waitqueue_head(&h->flip_wq);
		h->join.primary = h->join.join_pipe = h->join.moved_from = h->join.moved_to = -1;
	}
	bsxe_kms.drm = dev;
	init_waitqueue_head(&bsxe_kms.pm_wq);	/* #684 */
	INIT_DELAYED_WORK(&bsxe_kms.recheck, bsxe_kms_recheck_fn);
	INIT_DELAYED_WORK(&bsxe_kms.join_wait, bsxe_kms_join_wait_fn);
	ret = drm_client_init(dev, &bsxe_kms.client, "bsxe-kms", &bsxe_kms_client_funcs);
	if (ret)
		return ret;
	bsxe_kms_map_slots(dev);
	bsxe_kms.started = true;
	drm_client_register(&bsxe_kms.client);	/* runs the first hotplug pass: snapshots, epoch 1 */
	return 0;
}

/* ---------------------------------------------------------------------------------------------- #684 S4 */

/* bsxe_kms_internal.h. The suspend's thread (the service's power thread) holds no bridge lock. */
int bsxe_kms_pm_suspend(void)
{
	uint32_t flip_waits = 0, flip_stuck = 0, vbl_stops = 0;
	int slot;

	mutex_lock(&bsxe_kms_lock);
	if (!bsxe_kms.started || bsxe_kms.gone) {
		mutex_unlock(&bsxe_kms_lock);
		return 0;
	}
	mutex_lock(&bsxe_kms_pm_lock);
	WRITE_ONCE(bsxe_kms.pm_suspended, true);
	mutex_unlock(&bsxe_kms_pm_lock);
	mutex_unlock(&bsxe_kms_lock);
	/* a pass that already holds the hotplug lock ends first; later ones see pm_suspended and are deferred */
	mutex_lock(&bsxe_kms_hp_lock);
	mutex_unlock(&bsxe_kms_hp_lock);
	for (slot = 0; slot < BSXE_KMS_SLOTS; slot++) {
		struct bsxe_kms_head *h = &bsxe_kms.heads[slot];

		mutex_lock(&h->lock);	/* the op in flight ends; the next one waits in bsxe_kms_lock_head */
		if (!bsxe_kms_idle(h)) {	/* a flip in flight completes as in bsxe_kms_op_flip's wait */
			flip_waits++;
			if (!wait_event_timeout(h->flip_wq, bsxe_kms_idle(h), bsxe_kms_two_frames(h)))
				flip_stuck++;
		}
		/* before Linux disables the CRTC: drm_crtc_vblank_off would drop the scheduled work without its callback
		 * and leave our vblank reference taken; vbl_on (the framebuffer's wish) stays for the resume */
		if (h->vbl_crtc)
			vbl_stops++;
		bsxe_kms_vbl_stop(h);
		h->cursor.owed = false;	/* #967: the resume's commit shows the cursor */
		mutex_unlock(&h->lock);
		cancel_delayed_work_sync(&h->cursor.push);
		cancel_delayed_work_sync(&h->cursor.idle);
		if (h->cursor.fine)
			bsxe_kms_fine_cancel(h->cursor.fine);
		if (h->hold.fine)	/* a push it would have sent: the frame ends at vmax, the suspend's commits push */
			bsxe_kms_fine_cancel(h->hold.fine);
		cancel_delayed_work_sync(&h->gamma.work);
		cancel_delayed_work_sync(&h->sync_work);
	}
	cancel_delayed_work_sync(&bsxe_kms.recheck);
	cancel_delayed_work_sync(&bsxe_kms.join_wait);
	mutex_lock(&bsxe_kms_pm_lock);
	bsxe_kms.pm.suspends++;
	bsxe_kms.pm.flip_waits += flip_waits;
	bsxe_kms.pm.flip_stuck += flip_stuck;
	bsxe_kms.pm.vbl_stops += vbl_stops;
	mutex_unlock(&bsxe_kms_pm_lock);
	return 0;
}

void bsxe_kms_pm_resume(void)
{
	int slot;

	mutex_lock(&bsxe_kms_lock);
	if (!bsxe_kms.started || !READ_ONCE(bsxe_kms.pm_suspended)) {
		mutex_unlock(&bsxe_kms_lock);
		return;
	}
	for (slot = 0; slot < BSXE_KMS_SLOTS; slot++) {
		struct bsxe_kms_head *h = &bsxe_kms.heads[slot];
		bool gamma;

		mutex_lock(&h->lock);
		if (h->pm_off) {
			h->pm_off = false;
			if (h->bound && !bsxe_kms.gone)
				(void)bsxe_kms_power_locked(h, 0);	/* restarts no chain: the CRTC goes inactive */
		} else if (h->crtc && h->crtc->state->active && !bsxe_kms.gone) {
			bsxe_kms_vbl_attach(h, h->crtc);	/* arms when the framebuffer has vblank on */
		}
		gamma = h->gamma.pending && h->bound && !bsxe_kms.gone;
		h->pm_first = slot == 0;
		mutex_unlock(&h->lock);
		if (gamma)
			mod_delayed_work(system_wq, &h->gamma.work, 0);
	}
	mutex_lock(&bsxe_kms_pm_lock);
	WRITE_ONCE(bsxe_kms.pm_suspended, false);
	bsxe_kms.pm.resumes++;
	bsxe_kms.pm.first_flip = 0;
	bsxe_kms.pm.first_flip_rc = 0;
	bsxe_kms.pm.first_flip_us = 0;
	bsxe_kms.pm_resumed = ktime_get();
	mutex_unlock(&bsxe_kms_pm_lock);
	wake_up_all(&bsxe_kms.pm_wq);
	mutex_unlock(&bsxe_kms_lock);
	/* One pass, deferred or not: it re-derives the hold, recheck and join timers the suspend cancelled, and reads
	 * sinks that changed while the machine was off (Linux's resume polls the outputs the same way). */
	if (!bsxe_kms.gone)
		mod_delayed_work(system_wq, &bsxe_kms.recheck, 0);
}

void bsxe_kms_pm_result(struct bsxe_kms_pm_record *out)
{
	mutex_lock(&bsxe_kms_pm_lock);
	*out = bsxe_kms.pm;
	mutex_unlock(&bsxe_kms_pm_lock);
}

/* ------------------------------------------------------------------------------------- runtime standby (#1041) */

/* bsxe_kms_internal.h. The standby turns every lit head off with the commit the framebuffer's power op uses, and
 * records the request the same way (power_off), so each later framebuffer op behaves as after a display sleep: a flip
 * is refused at once (-ENODEV, bsxe_kms_flip_ready), a mode set commits the CRTC inactive, the cursor and gamma are
 * kept for the relight, and the dark timer stands down (bsxe_kms_dpms_off). The bridge is not suspended: no op waits
 * on pm_wq and the hotplug pass keeps running.
 *
 * Linux reaches xe_display_pm_runtime_suspend only after the last display power reference is dropped, which follows
 * the compositor's own DPMS off. Here the standby controller is that requester. bsxe_kms_lock is held across the
 * walk, as bsxe_kms_pm_resume holds it, so a system suspend starts before or after the walk and never between two
 * heads. A system suspend already in progress refuses the call (-EBUSY) and no head changes. */
int bsxe_kms_standby_enter(struct bsxe_kms_standby_call *out)
{
	int slot, ret = 0;

	memset(out, 0, sizeof(*out));
	mutex_lock(&bsxe_kms_lock);
	if (!bsxe_kms.started || bsxe_kms.gone || READ_ONCE(bsxe_kms.pm_suspended)) {
		ret = !bsxe_kms.started || bsxe_kms.gone ? -ENODEV : -EBUSY;
		mutex_unlock(&bsxe_kms_lock);
		return ret;
	}
	for (slot = 0; !ret && slot < BSXE_KMS_SLOTS; slot++) {
		struct bsxe_kms_head *h = &bsxe_kms.heads[slot];

		mutex_lock(&h->lock);
		/* A head the framebuffer already turned off, a held Type-C head and an unlit head have no active CRTC
		 * and stay the framebuffer's or the hold's. */
		if (h->crtc && h->crtc->state->active) {
			ret = bsxe_kms_power_locked(h, 0);
			if (!ret) {
				h->standby_off = true;
				h->standby_first = false;
				h->standby_ram = false;
				out->changed++;
			}
		}
		mutex_unlock(&h->lock);
	}
	/* A head refused its off (the commit failed: a flip that never latched, an AUX or panel-power timeout). The
	 * heads already off are lit again so the display is whole or the entry is refused; one that stays dark keeps
	 * its hold with the request on, so bsxe_kms_standby_exit retries it and the dark timer guards it. */
	for (slot = 0; ret && slot < BSXE_KMS_SLOTS; slot++) {
		struct bsxe_kms_head *h = &bsxe_kms.heads[slot];

		mutex_lock(&h->lock);
		if (h->standby_off && h->crtc) {
			int relit = bsxe_kms_power_locked(h, 1);

			if (!relit)
				h->standby_off = false;
			else if (!out->recovery_rc)
				out->recovery_rc = relit;
		}
		mutex_unlock(&h->lock);
	}
	for (slot = 0; slot < BSXE_KMS_SLOTS; slot++)
		out->held += READ_ONCE(bsxe_kms.heads[slot].standby_off);
	mutex_lock(&bsxe_kms_pm_lock);
	bsxe_kms.standby.enters++;
	bsxe_kms.standby.enter_rc = ret;
	bsxe_kms.standby.heads_off = out->changed;
	bsxe_kms.standby.held = out->held;
	mutex_unlock(&bsxe_kms_pm_lock);
	mutex_unlock(&bsxe_kms_lock);
	return ret;
}

/* Head mutex held, the head held dark by the standby: the framebuffer the relight puts on the plane, or NULL to
 * keep the plane's own.
 *
 * WindowServer is not told of the standby's off and keeps presenting. BigSurfAccel's present (kexts/BigSurfAccel
 * Presentation.cpp) gets each flip to a surface refused for the dark CRTC, copies that frame into the framebuffer's
 * memory instead, and then asks for a flip without a pin, which is refused too and recorded in standby_ram. The
 * copy lands in the memory object the framebuffer bound or set the mode with (BigSurfIntelFramebuffer's copy
 * handler, drivers/Display), which is the head buffer's. So with standby_ram the head buffer holds the newest frame
 * and the plane still points at the surface flipped last before the off, which WindowServer has since been free to
 * draw into. Without it nothing was presented during the hold and the plane's framebuffer is still the newest.
 *
 * The commit keeps the plane's rectangles, so the head buffer must have the size of the plane's source. A plane
 * without a framebuffer is left alone, and a mode set during the hold has put its own head buffer on the plane. */
static struct drm_framebuffer *bsxe_kms_standby_frame(const struct bsxe_kms_head *h)
{
	const struct drm_plane_state *ps = h->crtc->primary->state;

	if (!h->standby_ram || !h->buffer || !ps->fb || ps->fb == h->buffer)
		return NULL;
	if (ps->src_w != h->buffer->width << 16 || ps->src_h != h->buffer->height << 16)
		return NULL;
	return h->buffer;
}

/* Relights every head the standby still holds, with the framebuffer power op's wake commit: Linux trains the link,
 * enables the backlight at the kept level and restarts vblank in it. The same commit puts the head buffer on the
 * plane when it holds a newer frame than the plane's framebuffer (bsxe_kms_standby_frame), so the panel does not
 * relight on a frame from before the standby. 0 when no hold remains. A failed commit keeps
 * the head's hold (out->held) with the power request on, for the caller's retry; the dark timer guards the same
 * head. -EBUSY while the system suspend owns the bridge: nothing changes and the caller retries after the resume. */
int bsxe_kms_standby_exit(struct bsxe_kms_standby_call *out)
{
	int slot, ret = 0, frame_rc = 0;
	uint32_t frames = 0;

	memset(out, 0, sizeof(*out));
	mutex_lock(&bsxe_kms_lock);
	if (!bsxe_kms.started) {	/* the head mutexes exist from bsxe_kms_start on */
		mutex_unlock(&bsxe_kms_lock);
		return -ENODEV;
	}
	if (bsxe_kms.gone)
		ret = -ENODEV;
	else if (READ_ONCE(bsxe_kms.pm_suspended))
		ret = -EBUSY;
	for (slot = 0; ret != -EBUSY && slot < BSXE_KMS_SLOTS; slot++) {
		struct bsxe_kms_head *h = &bsxe_kms.heads[slot];
		struct drm_framebuffer *frame;
		int relit, refused = 0;

		mutex_lock(&h->lock);
		if (!h->standby_off) {
			mutex_unlock(&h->lock);
			continue;
		}
		if (!h->crtc || bsxe_kms.gone) {
			h->standby_off = false;	/* the sink or the bridge left: nothing to relight */
			mutex_unlock(&h->lock);
			continue;
		}
		frame = bsxe_kms_standby_frame(h);
		relit = bsxe_kms_power_fb_locked(h, 1, frame, &refused);
		if (refused && !frame_rc)
			frame_rc = refused;
		if (!relit) {
			h->standby_off = false;
			h->standby_ram = false;
			out->changed++;
			frames += frame && !refused;
			if (slot == 0) {
				h->standby_first = true;
				mutex_lock(&bsxe_kms_pm_lock);
				bsxe_kms.standby.first_flip = 0;
				bsxe_kms.standby.first_flip_rc = 0;
				bsxe_kms.standby.first_flip_us = 0;
				bsxe_kms.standby_lit = ktime_get();
				mutex_unlock(&bsxe_kms_pm_lock);
			}
		} else if (!ret) {
			ret = relit;
		}
		mutex_unlock(&h->lock);
	}
	for (slot = 0; slot < BSXE_KMS_SLOTS; slot++)
		out->held += READ_ONCE(bsxe_kms.heads[slot].standby_off);
	mutex_lock(&bsxe_kms_pm_lock);
	if (ret != -EBUSY)	/* a refused call reached no head: the first-flip record stays the last relight's */
		bsxe_kms.standby.exits++;
	bsxe_kms.standby.exit_rc = ret;
	bsxe_kms.standby.heads_on = out->changed;
	bsxe_kms.standby.relight_fb = frames;
	bsxe_kms.standby.relight_fb_rc = frame_rc;
	bsxe_kms.standby.held = out->held;
	mutex_unlock(&bsxe_kms_pm_lock);
	mutex_unlock(&bsxe_kms_lock);
	return ret;
}

uint32_t bsxe_kms_standby_asleep(void)
{
	uint32_t asleep = 0;
	bool lit = false;
	int slot;

	mutex_lock(&bsxe_kms_lock);
	for (slot = 0; bsxe_kms.started && !bsxe_kms.gone && slot < BSXE_KMS_SLOTS; slot++) {
		struct bsxe_kms_head *h = &bsxe_kms.heads[slot];

		mutex_lock(&h->lock);
		if (h->crtc && h->crtc->state->active)
			lit = true;
		else if (h->crtc && h->bound && h->power_off && !h->standby_off)
			asleep++;
		mutex_unlock(&h->lock);
	}
	mutex_unlock(&bsxe_kms_lock);
	return lit ? 0 : asleep;
}

int bsxe_kms_dark_expected(void)
{
	struct drm_crtc *crtc;
	bool wanted = false;
	int slot;

	if (!bsxe_port_ready())
		return 0;
	mutex_lock(&bsxe_kms_sample_lock);
	mutex_lock(&bsxe_kms_lock);
	if (!bsxe_kms.started || READ_ONCE(bsxe_kms.gone) || READ_ONCE(bsxe_kms.pm_suspended)) {
		mutex_unlock(&bsxe_kms_lock);
		mutex_unlock(&bsxe_kms_sample_lock);
		return 0;
	}
	for (slot = 0; !wanted && slot < BSXE_KMS_SLOTS; slot++) {
		struct bsxe_kms_head *h = &bsxe_kms.heads[slot];

		mutex_lock(&h->lock);
		if (h->crtc && (h->crtc->state->active || (!h->power_off && !h->hold_off)))
			wanted = true;
		mutex_unlock(&h->lock);
	}
	drm_for_each_crtc(crtc, bsxe_kms.drm) {
		if (wanted)
			break;
		drm_modeset_lock(&crtc->mutex, NULL);
		if (crtc->state->enable && !bsxe_kms_dpms_off(crtc))
			wanted = true;
		drm_modeset_unlock(&crtc->mutex);
	}
	mutex_unlock(&bsxe_kms_lock);
	mutex_unlock(&bsxe_kms_sample_lock);
	return !wanted;
}

void bsxe_kms_sleep_result(struct bsxe_kms_sleep_record *out)
{
	mutex_lock(&bsxe_kms_pm_lock);
	*out = bsxe_kms.sleep;
	mutex_unlock(&bsxe_kms_pm_lock);
}

/* Linux's DEFINE_MUTEX is statically initialised in .data; NullMoth's lowers to SX_SYSINIT, which runs in stage 1's
 * nmx_port_start after BigSurfXe::start has already called registerService() (#1041). Storing the pointer atomically
 * avoids bsxe_kms_pm_lock here while bsxe_kms_sleep_wake and bsxe_kms_sleep_note still call it under that lock. */
void bsxe_kms_sleep_watch(void (*fn)(uint32_t asleep))
{
	__atomic_store_n(&bsxe_kms.sleep_watch, fn, __ATOMIC_RELEASE);
}

void bsxe_kms_flip_counts(uint32_t slot, uint32_t *count, uint32_t *failed)
{
	*count = *failed = 0;
	mutex_lock(&bsxe_kms_lock);
	if (bsxe_kms.started && slot < BSXE_KMS_SLOTS) {
		struct bsxe_kms_head *h = &bsxe_kms.heads[slot];

		mutex_lock(&h->lock);
		*count = h->flips.count;
		*failed = h->flips.failed;
		mutex_unlock(&h->lock);
	}
	mutex_unlock(&bsxe_kms_lock);
}

void bsxe_kms_standby_result(struct bsxe_kms_standby_record *out)
{
	mutex_lock(&bsxe_kms_pm_lock);
	*out = bsxe_kms.standby;
	mutex_unlock(&bsxe_kms_pm_lock);
}

void bsxe_kms_pm_ggtt_note(uint32_t fbs, uint32_t dropped, int32_t ret)
{
	mutex_lock(&bsxe_kms_pm_lock);
	bsxe_kms.pm.ggtt_fbs = fbs;
	bsxe_kms.pm.ggtt_dropped = dropped;
	bsxe_kms.pm.ggtt_ret = ret;
	mutex_unlock(&bsxe_kms_pm_lock);
}

/* Head mutex held, from bsxe_kms_bind: the head buffer is a scaled source that an earlier bind's setModeSource made
 * (#1043). bsxe_kms_unbind keeps it, the plane's rectangles and the plane scaler, as Linux keeps a plane's state
 * when its client goes, and a flip is checked against the kept source size as drm_mode_page_flip_ioctl checks a new
 * framebuffer against the plane's source rectangle (drm_plane.c). The new bind knows none of that: its memory has
 * the current mode's own size, and the snapshot names that mode as current, so every flip it sends would be refused
 * (bsxe_kms_flip_ok) until its first setMode. It takes the head over as a Linux client takes a CRTC over with its
 * own framebuffer (drm_client_modeset_commit_atomic through __drm_atomic_helper_set_config, drm_atomic.c: source and
 * destination are the mode's size): one blocking commit of the current mode on a framebuffer over the bind's
 * memory, which frees the plane scaler. VRR goes off first and is synced after, as in bsxe_kms_set_mode. The head
 * is claimed: only setModeSource leaves a source size, and it claims. Only a lit head with a live link is
 * committed: any other keeps the scaled source until its caller's setMode, as does one whose commit is refused. */
static void bsxe_kms_bind_unscaled(struct bsxe_kms_head *h, void *memory, uint64_t pitch, uint32_t format)
{
	struct BsxeKmsPlan plan = { 0 };
	struct drm_framebuffer *fb;
	int ret = 0;

	if (h->dead || !h->crtc->state->active)
		return;
	fb = bsxe_kms_fb_create(memory, h->mode.hdisplay, h->mode.vdisplay, pitch, format, &ret);
	if (!fb)
		return;
	bsxe_kms_vrr_apply(h, false);
	ret = bsxe_kms_light(h, &h->mode, fb, &plan);
	if (ret) {
		pr_err("bsxe_kms: slot %u: bind: scaled source %ux%u kept, commit %d\n", h->slot, h->src_w, h->src_h, ret);
		bsxe_kms_fb_put(fb);
	} else {
		bsxe_kms_fb_put(h->buffer);
		h->buffer = fb;
		h->memory = memory;
		h->pitch = pitch;
		h->format = format;
		h->src_w = h->src_h = 0;
	}
	bsxe_kms_vrr_sync(h);
}

int bsxe_kms_bind(struct BsxeKmsBind *b)
{
	struct bsxe_kms_head *h;
	uint32_t format;
	int ret;

	if (!b || b->version < 1 || b->version > BSXE_KMS_VERSION || b->slot >= BSXE_KMS_SLOTS)
		return -EINVAL;
	format = b->version >= 5 ? b->format : BSXE_KMS_FORMAT_BGRA;	/* #128 X5b-1: a version-4 bind has no field */
	mutex_lock(&bsxe_kms_lock);
	/* #684: the bind's claim commit would reach a suspended device; pm_suspended changes under this lock */
	ret = READ_ONCE(bsxe_kms.pm_suspended) ? -EBUSY : bsxe_kms_start();
	if (ret)
		goto out;
	h = &bsxe_kms.heads[b->slot];
	mutex_lock(&bsxe_kms_hp_lock);
	mutex_lock(&h->lock);
	if (bsxe_kms.gone)
		ret = -ENODEV;
	else if (h->bound)
		ret = -EBUSY;
	if (!ret && h->crtc && !h->buffer && b->memory) {
		h->buffer = bsxe_kms_fb_create(b->memory, h->mode.hdisplay, h->mode.vdisplay, b->pitch, format, &ret);
		h->memory = h->buffer ? b->memory : NULL;
		h->pitch = b->pitch;
		h->format = h->buffer ? format : 0;
	} else if (!ret && h->crtc && h->buffer && h->src_w && b->memory) {
		bsxe_kms_bind_unscaled(h, b->memory, b->pitch, format);
	} else if (!ret && h->crtc && h->buffer && b->memory && b->pitch == h->pitch && format == h->format) {
		/* #121 B2: an adopted plane scans DisplayEarly's RAM block (E-DISP-INIT keeps no other), which is the
		 * memory slot 0's framebuffer binds with (its aperture); a buffer made from an earlier bind's memory
		 * belongs to this one's when the pitch matches, as setMode's own rule asks */
		h->memory = b->memory;
	}
	if (!ret && bsxe_kms_claim(h))
		ret = -EIO;				/* the nub answers kIOReturnError; the head stays unbound */
	if (!ret) {
		char wait_line[96] = "";

		if (h->crtc && !h->vbl_crtc)
			bsxe_kms_vbl_attach(h, h->crtc);	/* vblank stays off until vblankEnable */
		spin_lock(&h->vbl_lock);
		h->events = b->events;
		h->dead_fn = b->version >= 2 ? b->dead : NULL;
		spin_unlock(&h->vbl_lock);
		h->version = b->version;
		spin_lock(&h->flip_lock);
		h->tx.bound = true;		/* #989: seen and open were cleared by the unbind */
		spin_unlock(&h->flip_lock);
		h->deep = b->version >= 5 && b->deep && h != &bsxe_kms.heads[0];	/* #128 X5b-3: the panel stays 8-bit */
		h->bpp_valid = false;
		h->bound = true;
		h->declined = false;
		h->back_armed = false;
		b->ops = &bsxe_kms_ops;
		b->head = h;
		/* #650 X8b, #626: a bound head with its sink present needs a pipe (bsxe_kms_join_reserved); if another
		 * head's joined mode already holds all remaining pipes at bind time (boot with two externals attached
		 * where slot 1 lit a joined mode before slot 2 bound), hold this head disconnected immediately so
		 * finishBind does not expose an unlightable display before recheck withdraws the joined mode. */
		if (READ_ONCE(bsxe_kms.ext_joiner)) {
			if (h->present && bsxe_kms_join_blocked(h)) {
				bsxe_kms_join_wait_begin(h, wait_line, sizeof(wait_line));
				if (h->snap.connected)
					bsxe_kms_snap_absent(h);
			}
			mod_delayed_work(system_wq, &bsxe_kms.recheck, 0);
		}
		mutex_unlock(&h->lock);
		mutex_unlock(&bsxe_kms_hp_lock);
		mutex_unlock(&bsxe_kms_lock);
		if (wait_line[0])
			bsxe_log_v1("step", 0, wait_line);
		return 0;
	}
	mutex_unlock(&h->lock);
	mutex_unlock(&bsxe_kms_hp_lock);
out:
	mutex_unlock(&bsxe_kms_lock);
	return ret;
}

/* Section 2.3: an unbound head is parked on its head buffer with a blocking commit, which waits for an armed flip
 * (its done runs once); then vblank stops and no event callback runs any more. */
void bsxe_kms_unbind(void *head)
{
	struct bsxe_kms_head *h = head;
	bool cursor_stale = false;

	if (!h)
		return;
	/* #604: a queued colour commit runs or is dropped first; it takes the head mutex. The table stays on the CRTC
	 * and with the head: the next framebuffer's own gamma call replaces it. */
	cancel_delayed_work_sync(&h->gamma.work);
	cancel_delayed_work_sync(&h->sync_work);	/* #127: a check runs or is dropped first; it takes the head mutex */
	cancel_delayed_work_sync(&h->cursor.push);	/* #967: the same */
	cancel_delayed_work_sync(&h->cursor.idle);	/* #989: and these two */
	if (h->cursor.fine)
		bsxe_kms_fine_cancel(h->cursor.fine);
	if (h->hold.fine)	/* the same: its call takes the head mutex */
		bsxe_kms_fine_cancel(h->hold.fine);
	mutex_lock(&bsxe_kms_lock);
	mutex_lock(&bsxe_kms_hp_lock);
	mutex_lock(&h->lock);
	if (h->bound && !bsxe_kms.gone && h->crtc && h->cursor.used) {
		const struct BsxeKmsCursor hidden = { 0 };
		struct bsxe_kms_req r = { .kind = BSXE_KMS_CURSOR, .crtc = h->crtc, .cursor = &hidden };
		int ret = bsxe_kms_atomic(h, &r);

		h->cursor.record.ret = ret;
		if (ret) {
			h->cursor.record.failures++;
			cursor_stale = true;
		} else {
			h->cursor.record.commits++;
		}
	}
	/* A refused detach leaves DRM's reference alive. Keep a cleanup flag so the next modeset
	 * or power transition detaches that image even when its next consumer has no cursor support. */
	bsxe_kms_fb_put(h->cursor.fb);
	h->cursor.fb = NULL;
	h->cursor.used = cursor_stale;
	h->cursor.record.visible = h->cursor.record.size = 0;
	/* The framebuffer leaves while the standby holds its head off. It lights a head it turned off itself before
	 * it unbinds (BigSurfIntelFramebuffer::kmsAction), because nothing can light the panel afterwards; it does not
	 * know of the standby's off, so that relight is done here. A failure leaves the request on, as a failed
	 * wake does. */
	if (h->standby_off && h->bound && !bsxe_kms.gone) {
		h->standby_off = false;
		(void)bsxe_kms_power_locked(h, 1);
		mutex_lock(&bsxe_kms_pm_lock);
		bsxe_kms.standby.fb_ended++;
		mutex_unlock(&bsxe_kms_pm_lock);
	}
	if (h->bound && !bsxe_kms.gone && h->crtc && h->crtc->state->active) {
		struct bsxe_kms_req r = { .kind = BSXE_KMS_FLIP, .crtc = h->crtc };

		r.fb = h->buffer ? h->buffer : h->crtc->primary->state->fb;
		if (r.fb)
			bsxe_kms_atomic(h, &r);
	}
	bsxe_kms_vbl_stop(h);
	spin_lock(&h->vbl_lock);
	h->vbl_on = false;
	memset(&h->events, 0, sizeof(h->events));
	h->dead_fn = NULL;
	spin_unlock(&h->vbl_lock);
	h->memory = NULL;			/* the next bind names its own (bsxe_kms_bind) */
	WRITE_ONCE(h->power_off, false);	/* nobody can turn it on now: the dark timer guards an inactive CRTC */
	WRITE_ONCE(h->hold_off, false);
	h->standby_off = false;
	h->fail_wake = false;
	h->sdp.valid = 0;			/* #128 X6e: the packet was the framebuffer's; the next commit clears the slot */
	h->deep = false;			/* #128 X5b: the depth offer was the framebuffer's */
	/* contract version 11: so was HDR10. The pipe signals it until the next modeset of the head; hdr.sent keeps
	 * saying so, which makes the next setMode a modeset whatever its buffer. */
	h->hdr.on = false;
	drm_property_blob_put(h->hdr.blob);
	h->hdr.blob = NULL;
	h->cursor.owed = false;			/* #989: nothing looks at an owed move of an unbound head */
	spin_lock(&h->flip_lock);
	h->tx.bound = h->tx.seen = h->tx.open = false;	/* #989: the next bind's BigSurfAccel announces, or does not */
	spin_unlock(&h->flip_lock);
	h->vrr.twin = false;			/* #838: so was the VRR twin; the CRTC keeps its vrr_enabled until the
						 * next bind's first commit syncs it */
	h->bpp_valid = false;
	WRITE_ONCE(h->bound, false);
	if (READ_ONCE(bsxe_kms.ext_joiner) && !bsxe_kms.gone)
		mod_delayed_work(system_wq, &bsxe_kms.recheck, 0);	/* #650 X8b: it reserves no pipe any more */
	mutex_unlock(&h->lock);
	mutex_unlock(&bsxe_kms_hp_lock);
	mutex_unlock(&bsxe_kms_lock);
}

/* #45 G7, from the display sample under crtc's modeset lock. The head mutex is not taken: the power op holds it
 * across its commit, which takes that lock, so taking it here would invert the order; the flag is written before
 * that commit. */
int bsxe_kms_dpms_off(const struct drm_crtc *crtc)
{
	int i;

	for (i = 0; i < BSXE_KMS_SLOTS; i++)
		if (READ_ONCE(bsxe_kms.heads[i].crtc) == crtc &&
		    (READ_ONCE(bsxe_kms.heads[i].power_off) || READ_ONCE(bsxe_kms.heads[i].hold_off)))
			return 1;
	return 0;
}

/* The operator's claim and check (sysctls of glue/xnu/display): the same work as a bound head's, on the slot's
 * record whether or not a framebuffer bound it. */
/* bsxe_kms_lock held; takes the hotplug lock and the head mutex (the order of bind) when it returns a head. */
static struct bsxe_kms_head *bsxe_kms_slot_locked(uint32_t slot, int *ret)
{
	struct bsxe_kms_head *h;

	*ret = slot < BSXE_KMS_SLOTS ? bsxe_kms_start() : -EINVAL;	/* its first hotplug pass takes hp_lock */
	if (*ret)
		return NULL;
	h = &bsxe_kms.heads[slot];
	mutex_lock(&bsxe_kms_hp_lock);
	mutex_lock(&h->lock);
	if (!bsxe_kms.gone && h->connector && !READ_ONCE(bsxe_kms.pm_suspended))
		return h;
	mutex_unlock(&h->lock);
	mutex_unlock(&bsxe_kms_hp_lock);
	*ret = READ_ONCE(bsxe_kms.pm_suspended) ? -EBUSY : -ENODEV;	/* #684: the operator's commits wait for none */
	return NULL;
}

int bsxe_kms_claim_slot(uint32_t slot)
{
	struct bsxe_kms_head *h;
	int ret;

	mutex_lock(&bsxe_kms_lock);
	h = bsxe_kms_slot_locked(slot, &ret);
	if (h) {
		ret = bsxe_kms_claim(h);
		mutex_unlock(&h->lock);
		mutex_unlock(&bsxe_kms_hp_lock);
	}
	mutex_unlock(&bsxe_kms_lock);
	return ret;
}

int bsxe_kms_fail_wake_slot(uint32_t slot)
{
	struct bsxe_kms_head *h;
	int ret;

	mutex_lock(&bsxe_kms_lock);
	h = bsxe_kms_slot_locked(slot, &ret);
	if (h) {
		h->fail_wake = true;
		mutex_unlock(&h->lock);
		mutex_unlock(&bsxe_kms_hp_lock);
	}
	mutex_unlock(&bsxe_kms_lock);
	return ret;
}

int bsxe_kms_check_slot(uint32_t slot, uint32_t index, struct BsxeKmsPlan *out)
{
	struct bsxe_kms_head *h;
	int ret;

	mutex_lock(&bsxe_kms_lock);
	h = bsxe_kms_slot_locked(slot, &ret);
	if (h) {
		ret = bsxe_kms_check(h, index, out);
		mutex_unlock(&h->lock);
		mutex_unlock(&bsxe_kms_hp_lock);
	}
	mutex_unlock(&bsxe_kms_lock);
	return ret;
}

void bsxe_kms_claim_result(struct bsxe_kms_claim_record *out)
{
	mutex_lock(&bsxe_kms_lock);
	*out = bsxe_kms.claim;
	mutex_unlock(&bsxe_kms_lock);
}

void bsxe_kms_flip_result(uint32_t slot, struct bsxe_kms_flip_record *out)
{
	memset(out, 0, sizeof(*out));
	mutex_lock(&bsxe_kms_lock);
	if (bsxe_kms.started && slot < BSXE_KMS_SLOTS) {
		struct bsxe_kms_head *h = &bsxe_kms.heads[slot];

		mutex_lock(&h->lock);
		*out = h->flips;
		spin_lock(&h->flip_lock);
		out->sequenced_latches = h->sequenced_latches;
		out->out_of_order_latches = h->out_of_order_latches;
		spin_unlock(&h->flip_lock);
		mutex_unlock(&h->lock);
	}
	mutex_unlock(&bsxe_kms_lock);
}

void bsxe_kms_flip_heads(struct bsxe_kms_flip_head out[BSXE_KMS_SLOTS])
{
	uint32_t slot;

	memset(out, 0, sizeof(*out) * BSXE_KMS_SLOTS);
	mutex_lock(&bsxe_kms_lock);
	if (bsxe_kms.started) {
		for (slot = 0; slot < BSXE_KMS_SLOTS; slot++) {
			struct bsxe_kms_head *h = &bsxe_kms.heads[slot];

			mutex_lock(&h->lock);
			out[slot].count = h->flips.count;
			out[slot].failed = h->flips.failed;
			out[slot].last_tick = h->last_tick;
			mutex_unlock(&h->lock);
		}
	}
	mutex_unlock(&bsxe_kms_lock);
}

uint32_t bsxe_kms_flip_samples(struct bsxe_kms_flip_sample *out, uint32_t cap, uint64_t *recorded)
{
	uint32_t n = 0;

	*recorded = 0;
	mutex_lock(&bsxe_kms_lock);
	if (bsxe_kms.started) {
		struct bsxe_kms_head *h = &bsxe_kms.heads[0];
		uint64_t first, i;

		mutex_lock(&h->lock);
		*recorded = bsxe_kms.sampled;
		first = bsxe_kms.sampled > BSXE_KMS_FLIP_SAMPLES ? bsxe_kms.sampled - BSXE_KMS_FLIP_SAMPLES : 0;
		if (bsxe_kms.sampled - first > cap)
			first = bsxe_kms.sampled - cap;
		for (i = first; i < bsxe_kms.sampled; i++)
			out[n++] = bsxe_kms.samples[i % BSXE_KMS_FLIP_SAMPLES];
		mutex_unlock(&h->lock);
	}
	mutex_unlock(&bsxe_kms_lock);
	return n;
}

void bsxe_kms_mode_result(uint32_t slot, struct bsxe_kms_mode_record *out)
{
	memset(out, 0, sizeof(*out));
	mutex_lock(&bsxe_kms_lock);
	if (bsxe_kms.started && slot < BSXE_KMS_SLOTS) {
		struct bsxe_kms_head *h = &bsxe_kms.heads[slot];

		mutex_lock(&h->lock);
		*out = h->modesets;
		mutex_unlock(&h->lock);
	}
	mutex_unlock(&bsxe_kms_lock);
}

uint32_t bsxe_kms_edid(uint32_t slot, uint8_t *out, uint32_t cap)
{
	uint32_t n = 0;

	mutex_lock(&bsxe_kms_lock);
	if (bsxe_kms.started && slot < BSXE_KMS_SLOTS) {
		struct bsxe_kms_head *h = &bsxe_kms.heads[slot];

		mutex_lock(&h->lock);
		if (h->snap.connected) {
			n = min_t(uint32_t, h->snap.edidBytes, cap);
			memcpy(out, h->snap.edid, n);
		}
		mutex_unlock(&h->lock);
	}
	mutex_unlock(&bsxe_kms_lock);
	return n;
}

uint32_t bsxe_kms_modes(uint32_t slot, struct BsxeKmsMode *out, uint32_t cap)
{
	uint32_t n = 0;

	mutex_lock(&bsxe_kms_lock);
	if (bsxe_kms.started && slot < BSXE_KMS_SLOTS) {
		struct bsxe_kms_head *h = &bsxe_kms.heads[slot];

		mutex_lock(&h->lock);
		if (h->snap.connected) {
			n = min_t(uint32_t, h->snap.modeCount, cap);
			memcpy(out, h->snap.modes, n * sizeof(*out));
		}
		mutex_unlock(&h->lock);
	}
	mutex_unlock(&bsxe_kms_lock);
	return n;
}

struct drm_connector *bsxe_kms_slot_connector_get(uint32_t slot)
{
	struct drm_connector *c = NULL;

	mutex_lock(&bsxe_kms_lock);
	if (bsxe_kms.started && !bsxe_kms.gone && slot < BSXE_KMS_SLOTS) {
		struct bsxe_kms_head *h = &bsxe_kms.heads[slot];

		/* Topology remap holds the same mutex while transferring and dropping the slot's reference. */
		mutex_lock(&h->lock);
		c = h->connector;
		if (c)
			drm_connector_get(c);
		mutex_unlock(&h->lock);
	}
	mutex_unlock(&bsxe_kms_lock);
	return c;
}

void bsxe_kms_slot_connector_put(struct drm_connector *connector)
{
	if (connector)
		drm_connector_put(connector);
}

/* Called once from the service's start, before xe probes and the first bind starts the bridge. */
void bsxe_kms_set_ext_max_khz(uint32_t khz)
{
	WRITE_ONCE(bsxe_kms.ext_max_khz, khz);
}

/* As bsxe_kms_set_ext_max_khz. */
void bsxe_kms_set_ext_dsc(uint32_t on)
{
	WRITE_ONCE(bsxe_kms.ext_dsc, on);
}

/* As bsxe_kms_set_ext_max_khz. */
void bsxe_kms_set_cursor_legacy(uint32_t on)
{
	WRITE_ONCE(bsxe_kms.cursor_atomic, !on);
}

/* As bsxe_kms_set_ext_max_khz. */
void bsxe_kms_set_ext_joiner(uint32_t on)
{
	WRITE_ONCE(bsxe_kms.ext_joiner, on);
}

void bsxe_kms_gamma_result(uint32_t slot, struct bsxe_kms_gamma_record *out)
{
	memset(out, 0, sizeof(*out));
	mutex_lock(&bsxe_kms_lock);
	if (bsxe_kms.started && slot < BSXE_KMS_SLOTS) {
		struct bsxe_kms_head *h = &bsxe_kms.heads[slot];

		mutex_lock(&h->lock);
		out->used = h->gamma.used;
		out->on = h->gamma.blob != NULL;
		out->sets = h->gamma.sets;
		out->commits = h->gamma.commits;
		out->failures = h->gamma.failures;
		out->pending = h->gamma.pending;
		out->ret = h->gamma.ret;
		memcpy(out->want, h->gamma.want, sizeof(out->want));
		if (h->gamma.used && h->crtc && h->crtc->state->active)
			out->read = bsxe_display_gamma_read(h->crtc, &out->mode, &out->lut_read, out->lut) == 1;
		mutex_unlock(&h->lock);
	}
	mutex_unlock(&bsxe_kms_lock);
}

void bsxe_kms_sdp_result(uint32_t slot, struct bsxe_kms_sdp_record *out)
{
	memset(out, 0, sizeof(*out));
	mutex_lock(&bsxe_kms_lock);
	if (bsxe_kms.started && slot < BSXE_KMS_SLOTS) {
		mutex_lock(&bsxe_kms.heads[slot].lock);
		*out = bsxe_kms.heads[slot].sdp;
		mutex_unlock(&bsxe_kms.heads[slot].lock);
	}
	mutex_unlock(&bsxe_kms_lock);
}

void bsxe_kms_hdr_result(uint32_t slot, struct bsxe_kms_hdr_record *out)
{
	memset(out, 0, sizeof(*out));
	mutex_lock(&bsxe_kms_lock);
	if (bsxe_kms.started && slot < BSXE_KMS_SLOTS) {
		struct bsxe_kms_head *h = &bsxe_kms.heads[slot];
		const struct hdr_metadata_infoframe *t = &h->hdr.meta.hdmi_metadata_type1;

		mutex_lock(&h->lock);
		out->offered = bsxe_kms_hdr_offered(h);
		out->sink = READ_ONCE(h->hdr_sink);
		out->on = h->hdr.on;
		out->sent = h->hdr.sent;
		out->changes = h->hdr.changes;
		out->refused = h->hdr.refused;
		out->max_nits = t->max_cll;
		out->fall_nits = t->max_fall;
		out->min_units = t->min_display_mastering_luminance;
		mutex_unlock(&h->lock);
	}
	mutex_unlock(&bsxe_kms_lock);
}

void bsxe_kms_head_format(uint32_t slot, uint32_t *format, uint32_t *deep, uint32_t *forced)
{
	*format = *deep = *forced = 0;
	mutex_lock(&bsxe_kms_lock);
	if (bsxe_kms.started && slot < BSXE_KMS_SLOTS) {
		mutex_lock(&bsxe_kms.heads[slot].lock);
		*format = bsxe_kms.heads[slot].format;
		*deep = bsxe_kms.heads[slot].deep;
		*forced = bsxe_kms.heads[slot].deep_forced;
		mutex_unlock(&bsxe_kms.heads[slot].lock);
	}
	mutex_unlock(&bsxe_kms_lock);
}

void bsxe_kms_join_result(uint32_t slot, struct bsxe_kms_join_record *out)
{
	memset(out, 0, sizeof(*out));
	out->primary = out->join_pipe = out->moved_from = out->moved_to = -1;
	mutex_lock(&bsxe_kms_lock);
	if (bsxe_kms.started && slot < BSXE_KMS_SLOTS) {
		struct bsxe_kms_head *h = &bsxe_kms.heads[slot];

		mutex_lock(&h->lock);
		bsxe_kms_head_pipes(h);
		*out = h->join;
		if (h->waiting)
			out->wait_ms = (uint32_t)bsxe_kms_join_waited(h);	/* #650 X8b: the wait so far */
		mutex_unlock(&h->lock);
	}
	out->on = READ_ONCE(bsxe_kms.ext_joiner);
	mutex_unlock(&bsxe_kms_lock);
}

void bsxe_kms_set_fec_warm(uint32_t mode, uint32_t ms)
{
	WRITE_ONCE(bsxe_kms.fec_warm_ms, ms > 10000 ? 10000 : ms);
	WRITE_ONCE(bsxe_kms.fec_warm, mode);
}

void bsxe_kms_fec_warm_result(uint32_t slot, struct bsxe_kms_fec_warm_record *out)
{
	memset(out, 0, sizeof(*out));
	mutex_lock(&bsxe_kms_lock);
	if (bsxe_kms.started && slot < BSXE_KMS_SLOTS) {
		struct bsxe_kms_head *h = &bsxe_kms.heads[slot];

		mutex_lock(&h->lock);
		*out = h->fec_warm;
		mutex_unlock(&h->lock);
	}
	out->mode = READ_ONCE(bsxe_kms.fec_warm);
	out->ms = READ_ONCE(bsxe_kms.fec_warm_ms);
	mutex_unlock(&bsxe_kms_lock);
}

void bsxe_kms_set_sync_retrain(uint32_t mode)
{
	WRITE_ONCE(bsxe_kms.sync_read_only, mode == 0);
}

void bsxe_kms_sync_result(uint32_t slot, struct bsxe_kms_sync_record *out)
{
	memset(out, 0, sizeof(*out));
	out->retrain_rc = 1;
	mutex_lock(&bsxe_kms_lock);
	if (bsxe_kms.started && slot < BSXE_KMS_SLOTS) {
		struct bsxe_kms_head *h = &bsxe_kms.heads[slot];

		mutex_lock(&h->lock);
		*out = h->sync;
		mutex_unlock(&h->lock);
	}
	out->mode = !READ_ONCE(bsxe_kms.sync_read_only);
	mutex_unlock(&bsxe_kms_lock);
}

/* As bsxe_kms_set_ext_max_khz. */
void bsxe_kms_why(char *out, uint32_t cap)
{
	if (!cap)
		return;
	mutex_lock(&bsxe_kms_note_lock);
	snprintf(out, cap, "%s", bsxe_kms.why);
	mutex_unlock(&bsxe_kms_note_lock);
}

void bsxe_kms_set_lrr(uint32_t on)
{
	WRITE_ONCE(bsxe_kms.no_lrr, !on);
}

void bsxe_kms_set_vrr(uint32_t offer, uint32_t f2_slots)
{
	WRITE_ONCE(bsxe_kms.vrr_offer, offer);
	WRITE_ONCE(bsxe_kms.vrr_f2, f2_slots & ((1u << BSXE_KMS_SLOTS) - 1));
	WRITE_ONCE(bsxe_kms_vrr_any, offer || bsxe_kms.vrr_f2);
}

void bsxe_kms_vrr_result(uint32_t slot, struct bsxe_kms_vrr_record *out)
{
	struct bsxe_kms_head *h;

	memset(out, 0, sizeof(*out));
	if (slot >= BSXE_KMS_SLOTS)
		return;
	h = &bsxe_kms.heads[slot];
	mutex_lock(&bsxe_kms_lock);
	if (bsxe_kms.started) {
		mutex_lock(&h->lock);
		*out = h->vrr;
		if (h->bound) {	/* flip_lock exists from the first bind */
			spin_lock(&h->flip_lock);
			out->push_kept = h->hold.kept;
			out->push_timed = h->hold.timed;
			spin_unlock(&h->flip_lock);
		}
		mutex_unlock(&h->lock);
	}
	mutex_unlock(&bsxe_kms_lock);
	out->offer = READ_ONCE(bsxe_kms.vrr_offer) != 0;
	out->f2 = (READ_ONCE(bsxe_kms.vrr_f2) >> slot) & 1;
}

uint32_t bsxe_kms_lrr_modes(uint32_t slot)
{
	struct bsxe_kms_head *h;
	uint32_t n = 0;

	if (slot >= BSXE_KMS_SLOTS)
		return 0;
	h = &bsxe_kms.heads[slot];
	mutex_lock(&bsxe_kms_lock);
	if (bsxe_kms.started) {
		mutex_lock(&h->lock);
		n = h->lrr_modes;
		mutex_unlock(&h->lock);
	}
	mutex_unlock(&bsxe_kms_lock);
	return n;
}

void bsxe_kms_set_claim_hz(uint32_t rate_hz)
{
	WRITE_ONCE(bsxe_kms.claim_hz, rate_hz);
}

/* The CRTC is taken under the head mutex, which is then dropped so flips and modesets go on; our vblank reference
 * keeps the interrupt on. A modeset that turns the pipe off meanwhile ends the sample at its first timed-out wait
 * (drm_crtc_wait_one_vblank waits 100 ms). CRTCs live as long as the device, which outlives every sysctl. */
/* Arm only on the active panel. Caller serializes this with the blocking BSXV sampler. */
int bsxe_kms_cursor_phase(struct bsxe_vblank_capture *native, struct bsxe_vrr_push_capture *pushes)
{
	struct bsxe_kms_head *h = &bsxe_kms.heads[0];
	int ret = 0;

	mutex_lock(&bsxe_kms_lock);
	if (!bsxe_kms.started) {
		ret = native ? -ENODEV : -ESTALE;
		goto out;
	}
	mutex_lock(&h->lock);
	if (!native) {
		ret = h->phase_crtc ? 0 : -ESTALE;
		bsxe_kms_cursor_phase_stop(h);
	} else if (h->phase_crtc) {
		ret = -EBUSY;
	} else if (READ_ONCE(bsxe_kms.gone) || !h->bound || !h->crtc || !h->crtc->state->active) {
		ret = -ENODEV;
	} else {
		h->phase_crtc = h->crtc;
		bsxe_drm_vblank_capture(h->phase_crtc, native);
		bsxe_display_vrr_capture(pushes);
	}
	mutex_unlock(&h->lock);
out:
	mutex_unlock(&bsxe_kms_lock);
	return ret;
}

int bsxe_kms_vblank_sample(uint32_t slot, uint32_t n, struct bsxe_kms_vbl_sample *out,
			   struct bsxe_vblank_capture *capture)
{
	struct drm_crtc *crtc = NULL;
	uint64_t last;
	uint32_t i;
	int ret = -ENODEV;

	if (slot >= BSXE_KMS_SLOTS || !n || n > BSXE_KMS_VBL_SAMPLES)
		return -EINVAL;
	mutex_lock(&bsxe_kms_sample_lock);
	mutex_lock(&bsxe_kms_lock);
	if (bsxe_kms.started && !READ_ONCE(bsxe_kms.gone)) {
		struct bsxe_kms_head *h = &bsxe_kms.heads[slot];

		mutex_lock(&h->lock);
		if (!READ_ONCE(bsxe_kms.gone) && h->crtc && h->crtc->state->active) {
			crtc = h->crtc;
			ret = drm_crtc_vblank_get(crtc);
		}
		mutex_unlock(&h->lock);
	}
	mutex_unlock(&bsxe_kms_lock);
	if (!crtc || ret)
		goto out;
	if (capture)
		bsxe_drm_vblank_capture(crtc, capture);
	last = drm_crtc_vblank_count(crtc);
	for (i = 0; i < n && !READ_ONCE(bsxe_kms.gone); i++) {
		ktime_t ts;
		uint64_t count;

		drm_crtc_wait_one_vblank(crtc);
		count = drm_crtc_vblank_count_and_time(crtc, &ts);
		if (READ_ONCE(bsxe_kms.gone) || count == last)
			break;
		out[i].ns = (uint64_t)ktime_to_ns(ts);
		out[i].tick = bsxe_kms_tick(ts);
		out[i].count = count;
		last = count;
	}
	if (capture)
		bsxe_drm_vblank_capture(crtc, NULL);
	drm_crtc_vblank_put(crtc);
	ret = (int)i;
out:
	mutex_unlock(&bsxe_kms_sample_lock);
	return ret;
}
