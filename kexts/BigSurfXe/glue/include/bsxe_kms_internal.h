/* SPDX-License-Identifier: MIT */
/*
 * #107 S2 B3/B4: functions between the KMS bridge's units, all compiled in build profile disp only:
 *   glue/xe/bsxe_kms_bridge.c    heads, drm_client, atomic states (DRM core calls only; host-tested on a DRM double)
 *   glue/xe/bsxe_kms_fb.c        imported-page framebuffers, backlight, E-DISP-INIT's initial plane (xe and i915 types)
 *   glue/xnu/uapi/bsxe_kms_nub.cpp  the nub selectors, the descriptor side of a framebuffer, DisplayEarly's RAM block
 * Errors are negative errno values unless noted. Plain C with <stdint.h> types.
 */
#ifndef BSXE_KMS_INTERNAL_H
#define BSXE_KMS_INTERNAL_H

#include <stdint.h>

#include "bsxe_kms.h"

struct drm_atomic_state;
struct drm_connector;
struct drm_crtc;
struct drm_device;
struct drm_display_mode;
struct drm_framebuffer;

/* One device-visible run of a framebuffer's pages: DMA address and length, both 4 KiB multiples. */
struct bsxe_kms_run {
	uint64_t addr, bytes;
};

/* DisplayEarly's RAM scanout block as BigSurfDisplayEarly publishes it (the facts ProbeXnu::ramScanout reads,
 * glue/xnu/probe/ProbeXnu.cpp:305-329): GGTT address and physical base of one contiguous block of `bytes`, and
 * #103's second binding of the same pages (`alias`, 0 when absent; #104's daily HiDPI mode scans it) inside the
 * boot-arg GGTT window [window_base, window_base + window_bytes). */
struct bsxe_kms_ram {
	uint64_t gpu, physical, bytes;
	uint64_t alias, window_base, window_bytes;
};

/* [base, base + size) inside the binding [binding, binding + bytes): 1 with *offset = base - binding. */
static inline int bsxe_kms_in_binding(uint64_t binding, uint64_t bytes, uint64_t base, uint64_t size,
				      uint64_t *offset)
{
	if (!binding || base < binding || base - binding >= bytes || size > bytes - (base - binding))
		return 0;
	*offset = base - binding;
	return 1;
}

/* E-DISP-INIT's test (section 4 T1; PLAN-xe-internal G2): 1 when the plane surface [base, base + size) lies inside
 * one binding of the published block, with *offset its offset into the block (both bindings map the same pages from
 * the block's start); 0 for an unpublished block (bytes 0), a base outside both bindings, an empty or unaligned
 * surface, or one that runs past the block's end. The alias counts only when the whole binding lies inside the
 * boot-arg window, as the stage-2 probe requires of it (ProbeCore.cpp ram-window). */
static inline int bsxe_kms_initial_match(const struct bsxe_kms_ram *ram, uint64_t base, uint64_t size,
					 uint64_t *offset)
{
	if (!ram->bytes || !size || (base & 4095))
		return 0;
	if (bsxe_kms_in_binding(ram->gpu, ram->bytes, base, size, offset))
		return 1;
	return ram->alias && ram->alias >= ram->window_base && ram->window_bytes >= ram->bytes &&
	       ram->alias - ram->window_base <= ram->window_bytes - ram->bytes &&
	       bsxe_kms_in_binding(ram->alias, ram->bytes, base, size, offset);
}

#ifdef __cplusplus
extern "C" {
#endif

/* glue/xe/bsxe_kms_bridge.c. Thread context that may block. */
int bsxe_kms_bind(struct BsxeKmsBind *b);	/* 0, -EINVAL, -EOPNOTSUPP (display not probed), -EBUSY, -ENOMEM */
void bsxe_kms_unbind(void *head);		/* returns after the head's last event callback has returned */
/* glue/xnu/display/bsxe_display_xnu.cpp, from the nub after each bsxe_kms_bind (no bridge lock held): slot 0's
 * bind is logged with the claim record and the report is rewritten. */
void bsxe_display_head_bind(uint32_t slot, int ret);
/* PLAN-xe-internal G1/G11 for an operator without a bound framebuffer (glue/xnu/display, sysctls): the claim commit
 * of a slot's adopted head (0 also when there is nothing to claim), and the check of mode `index` of the slot's
 * newest snapshot. Both start the bridge when needed. -EOPNOTSUPP without display, -EINVAL slot or index. */
int bsxe_kms_claim_slot(uint32_t slot);
/* #290: the slot's next power-on request fails as a refused commit (-ETIMEDOUT, nothing committed), once, so the
 * dark timer sees the panel dark with the CRTC wanted on. -EOPNOTSUPP, -EINVAL, -ENODEV as the claim. */
int bsxe_kms_fail_wake_slot(uint32_t slot);
int bsxe_kms_check_slot(uint32_t slot, uint32_t index, struct BsxeKmsPlan *out);
/* The last claim commit (count 0: none ran): slot, snapshot mode index (-1: the adopted mode, unlisted), result,
 * duration and what Linux computed for it (plan.modeset 0: a fastset). #120: wanted, the index the rate policy
 * chose (-1: none listed); check_rc, the check of `wanted` before the commit (0 also when none ran); commit_rc, the
 * first commit's result when it failed and `mode` is the fallback's. */
struct bsxe_kms_claim_record {
	uint32_t slot, count;
	int32_t mode, ret;
	int32_t wanted, check_rc, commit_rc;
	uint64_t us;
	struct BsxeKmsPlan plan;
};
void bsxe_kms_claim_result(struct bsxe_kms_claim_record *out);
/* #108 R2: where a slot's committed flips spent their time, sums and maxima in microseconds. wait: head mutex and
 * the wait for the armed flip's latch; check: the state's fill, drm_atomic_check_only (intel_atomic_check) and
 * intel_atomic_commit up to prepare_commit (its runtime PM get; #702 splits it); enter: prepare_planes up to the
 * framebuffer pin; pin-bo: ttm reserve, validate,
 * ttm pin; pin-node: GGTT lock and node insert; pin-ptes: the PTE writes; pin-end: unlock, PM put, L2 flush;
 * prepare: the rest of prepare_planes (implicit fences); setup: drm_atomic_helper_setup_commit (stall_checks) and the
 * global state setup; swap: drm_atomic_helper_swap_state (hw_done waits), frontbuffer tracking; queue: queueing the
 * tail and returning. The marks come from fork edits E-KMS-MARK/-PIN (bsxe_kms_mark); a part whose mark did not fire
 * (a pin that reused a node) counts 0. failed: commits that returned an error. */
enum { BSXE_KMS_FLIP_WAIT, BSXE_KMS_FLIP_CHECK, BSXE_KMS_FLIP_ENTER, BSXE_KMS_FLIP_PIN_BO, BSXE_KMS_FLIP_PIN_NODE,
       BSXE_KMS_FLIP_PIN_PTES, BSXE_KMS_FLIP_PIN_END, BSXE_KMS_FLIP_PREPARE, BSXE_KMS_FLIP_SETUP, BSXE_KMS_FLIP_SWAP,
       BSXE_KMS_FLIP_QUEUE, BSXE_KMS_FLIP_PARTS };
/* bsxe_kms_mark ids, in commit order (the numbers the fork edits pass): commit entered, pin entered, BO pinned,
 * node inserted, PTEs written, pin returns, planes prepared, setup done, state swapped. */
enum { BSXE_KMS_MARK_COMMIT, BSXE_KMS_MARK_PIN, BSXE_KMS_MARK_PIN_BO, BSXE_KMS_MARK_PIN_NODE, BSXE_KMS_MARK_PIN_PTES,
       BSXE_KMS_MARK_PIN_END, BSXE_KMS_MARK_PREPARED, BSXE_KMS_MARK_SETUP, BSXE_KMS_MARK_SWAPPED, BSXE_KMS_MARKS };
/* #702: marks inside the check part, after the commit marks (E-KMS-MARK in intel_atomic_check passes 9-14, the
 * bridge 15): intel_atomic_check entered; before intel_atomic_check_planes (drm_atomic_helper_check_modeset, the
 * async-flip, config/link, joiner and fastset loops done); before intel_compute_global_watermarks (planes checked);
 * before intel_pmdemand_atomic_check (global watermarks, bandwidth, cdclk and, on a modeset, the modeset checks
 * done); before intel_fbc_atomic_check (pmdemand and intel_atomic_check_crtcs done); intel_atomic_check returns 0;
 * the bridge's state filled (CRTC and plane states taken with their locks, event and fence armed). */
enum { BSXE_KMS_MARK_CHECK_ENTER = BSXE_KMS_MARKS, BSXE_KMS_MARK_CHECK_MODESET, BSXE_KMS_MARK_CHECK_PLANES,
       BSXE_KMS_MARK_CHECK_GLOBAL, BSXE_KMS_MARK_CHECK_CRTCS, BSXE_KMS_MARK_CHECK_DONE, BSXE_KMS_MARK_FILLED,
       BSXE_KMS_MARKS_ALL };
/* #702: the check part (idle to commit entered) split at those marks. fill: state allocation and bsxe_kms_fill
 * (drm_atomic_get_crtc_state/get_plane_state take the CRTC and plane locks); core: drm_atomic_check_only up to the
 * driver's check; modeset, planes, global, crtcs: the intel_atomic_check steps above; tail: fbc and the last loop of
 * intel_atomic_check; commit: the rest of drm_atomic_check_only and intel_atomic_commit up to mark 0 (its
 * intel_runtime_pm_get). slow counts the flips whose step took at least BSXE_KMS_CHECK_SLOW_US. */
enum { BSXE_KMS_CHECK_FILL, BSXE_KMS_CHECK_CORE, BSXE_KMS_CHECK_MODESET, BSXE_KMS_CHECK_PLANES, BSXE_KMS_CHECK_GLOBAL,
       BSXE_KMS_CHECK_CRTCS, BSXE_KMS_CHECK_TAIL, BSXE_KMS_CHECK_COMMIT, BSXE_KMS_CHECK_STEPS };
#define BSXE_KMS_CHECK_SLOW_US 1000
void bsxe_kms_mark(int mark);	/* from the commit path; records only while the bridge times a flip */
/* #702: the newest BSXE_KMS_SLOW_CHECKS flips with a check step of at least BSXE_KMS_CHECK_SLOW_US, written by
 * bsxe_kms_flip_account only for such a flip. tick: the idle point t1 (mach_absolute_time units); seq: flip-count
 * after it; step: the slowest step (BSXE_KMS_CHECK_*) and its time; fill: the fill step's time; check: the check part.
 * cpu: the CPU at t1, at the fill mark and when the commit returned. run_hits, run_misses: the change of E-NMX-RUNCACHE's
 * counters (every thread's two-page kmallocs) from t1 to the fill mark; backoffs: -EDEADLK backoffs of the flip's
 * atomic request; tid: the flipping thread. Counts saturate at 255. */
#define BSXE_KMS_SLOW_CHECKS 8
struct bsxe_kms_slow_check {
	uint64_t tick, tid;
	uint32_t seq, step_us, fill_us, check_us;
	uint8_t step, cpu_start, cpu_filled, cpu_end, run_hits, run_misses, backoffs, pad;
};
struct bsxe_kms_flip_record {
	uint32_t count, failed;
	uint32_t sequenced_latches, out_of_order_latches;
	uint64_t sum_us[BSXE_KMS_FLIP_PARTS], max_us[BSXE_KMS_FLIP_PARTS];
	uint64_t flush_us, flush_max_us;	/* of pin-ptes: the GGTT write-flush writes (E-KMS-FLUSH) */
	uint64_t check_us[BSXE_KMS_CHECK_STEPS], check_max_us[BSXE_KMS_CHECK_STEPS];	/* #702 */
	uint32_t check_slow[BSXE_KMS_CHECK_STEPS];
	uint32_t slow_recorded;		/* #702: slow-check flips recorded; slow[(slow_recorded - 1) % 8] is the newest */
	struct bsxe_kms_slow_check slow[BSXE_KMS_SLOW_CHECKS];
};
/* the flipping thread's id (thread_tid of current_thread), from the xnu glue */
uint64_t bsxe_kms_thread_id(void);
/* #373: a successful visible cursor motion commit, delivered after the head lock is released. */
void bsxe_kms_cursor_motion_mark(uint64_t tick);
/* #108 R2 (run 20261112T113501: pin-ptes 69.6 of 70.7 ms per flip): every scanout framebuffer gets its GGTT node
 * once, at creation (bsxe_kms_fb_create, xe_ggtt_insert_bo: bo->ggtt_node), so xe_fb_pin's reuse branch writes no
 * PTE per flip; the node goes with the BO (xe_ttm_bo_destroy -> xe_ggtt_remove_bo). The record: binds, refusals
 * (the framebuffer then pins per flip as before), their time, and of it the write-flush writes. */
struct bsxe_kms_bind_record {
	uint32_t count, failed, flush_writes;
	uint64_t sum_us, max_us, flush_us;
};
void bsxe_kms_bind_result(struct bsxe_kms_bind_record *out);
/* E-KMS-FLUSH in xe_ggtt.c ggtt_update_access_counter: begin 1 before, 0 after the dummy GMD_ID write. */
void bsxe_kms_ggtt_flush(int begin);
/* Starts (on) or stops the flush accounting; stop returns the time and the number of flush writes since start. */
void bsxe_kms_flush_timing(int on, uint64_t *ns, uint32_t *writes);
void bsxe_kms_flip_result(uint32_t slot, struct bsxe_kms_flip_record *out);	/* zeros before the bridge starts */
/* #118: slot 0's committed flips one by one, in a ring of the newest BSXE_KMS_FLIP_SAMPLES (the D4a workload is a
 * few thousand), written by bsxe_kms_flip_account under the head mutex the flip already holds. tick: the flip's
 * entry in mach_absolute_time units; seq: flip-count after it; total: entry to the commit's return; parts as the
 * record's, the four pin parts summed, each saturating at 65535. */
#define BSXE_KMS_FLIP_SAMPLES 8192
enum { BSXE_KMS_SAMPLE_WAIT, BSXE_KMS_SAMPLE_CHECK, BSXE_KMS_SAMPLE_ENTER, BSXE_KMS_SAMPLE_PIN, BSXE_KMS_SAMPLE_PREPARE,
       BSXE_KMS_SAMPLE_SETUP, BSXE_KMS_SAMPLE_SWAP, BSXE_KMS_SAMPLE_QUEUE, BSXE_KMS_SAMPLE_PARTS };
struct bsxe_kms_flip_sample {
	uint64_t tick;
	uint32_t seq, total_us;
	uint16_t part_us[BSXE_KMS_SAMPLE_PARTS];
};
/* Copies up to cap samples, oldest first, and returns how many; *recorded: samples written since the bridge started
 * (recorded - returned were overwritten). 0 before the bridge starts. */
uint32_t bsxe_kms_flip_samples(struct bsxe_kms_flip_sample *out, uint32_t cap, uint64_t *recorded);
/* #705: every slot's committed and failed flip counts and its newest committed flip's entry (mach_absolute_time
 * units, 0 before any), slot 0 first, each head read under its own mutex. Zeros before the bridge starts. */
struct bsxe_kms_flip_head {
	uint32_t count, failed;
	uint64_t last_tick;
};
void bsxe_kms_flip_heads(struct bsxe_kms_flip_head out[BSXE_KMS_SLOTS]);
/* #47 R3: n consecutive vblanks of a slot's lit CRTC, taken with drm_crtc_wait_one_vblank outside the head mutex
 * (flips go on meanwhile): DRM's vblank timestamp in ns, the same in mach_absolute_time units, and the vblank
 * counter (a step of 2 is a missed wakeup, not a missed vblank). Stops at the first wait that times out. Returns
 * the number taken; -ENODEV no lit CRTC, -EINVAL slot or n, or drm_crtc_vblank_get's error. Blocks n frames. */
#define BSXE_KMS_VBL_SAMPLES 2048
struct bsxe_kms_vbl_sample {
	uint64_t ns, tick, count;
};
struct bsxe_vblank_capture;
struct bsxe_vrr_push_capture;
int bsxe_kms_cursor_phase(struct bsxe_vblank_capture *native, struct bsxe_vrr_push_capture *pushes);
int bsxe_kms_vblank_sample(uint32_t slot, uint32_t n, struct bsxe_kms_vbl_sample *out,
			   struct bsxe_vblank_capture *capture);
/* #47 R3: a slot's setMode calls (count; failed: those that returned an error) and the last one: snapshot mode
 * index, result, duration, the longest duration, and what Linux computed for its commit (plan.modeset 0: a fastset;
 * all zero when the commit failed). Zeros before the bridge starts. */
struct bsxe_kms_mode_record {
	uint32_t count, failed;
	int32_t mode, ret;
	uint64_t us, max_us;
	uint64_t at_ns;			/* monotonic completion time of the last setMode call */
	struct BsxeKmsPlan plan;
	uint32_t kept;			/* #121 B2: the last setMode left the plane and the vblank chain alone */
	uint32_t commits;		/* atomic commits it made: 0 same mode, 1 fastset or modeset, 2 refused + modeset */
	uint32_t kept_count;		/* setMode calls so far that kept the plane */
	uint32_t reserved;
};
void bsxe_kms_mode_result(uint32_t slot, struct bsxe_kms_mode_record *out);
/* #107: the EDID of a slot's newest snapshot; bytes copied, 0 when it is disconnected, has none or the bridge has
 * not started. */
uint32_t bsxe_kms_edid(uint32_t slot, uint8_t *out, uint32_t cap);
/* #107: the modes of a slot's newest snapshot, in its order; count copied, 0 as bsxe_kms_edid. */
uint32_t bsxe_kms_modes(uint32_t slot, struct BsxeKmsMode *out, uint32_t cap);
/* #107: boot-arg bigsurf-ext-max-khz, set before the bridge starts: the snapshots of slots 1..3 leave out modes
 * whose pixel clock is above khz (0: every mode). Slot 0 is never filtered. */
void bsxe_kms_set_ext_max_khz(uint32_t khz);
/* #126 X3: boot-arg bigsurf-ext-dsc, before the bridge starts. Non-zero: when the bridge maps a DisplayPort connector
 * to slot 1..3 it calls bsxe_kms_force_dsc on it before any commit of its own; 0: the connectors are left alone. */
void bsxe_kms_set_ext_dsc(uint32_t on);
/* #127 X4: boot-arg bigsurf-ext-joiner, before the bridge starts. 0: today's behaviour (the mode list, the free CRTCs
 * and a lit head's CRTC as without the switch). Non-zero, on slots 1..3: a mode Linux runs on joined pipes
 * (intel_dp_num_joined_pipes > 1) is listed only while a CRTC whose joined pipes are all free (or the head's own) exists,
 * the free CRTCs leave out every lit head's joined pipes, a head moves to such a CRTC in its modeset when its own
 * cannot be the joiner primary, and a change of a head's pipes runs the hotplug pass for new snapshots. #650 X8b: a
 * joined mode is also left out while it would leave no pipe for another bound head whose sink is present and unlit,
 * and such a head is held unreported while a joined head holds the pipe it needs, until that pipe is released. */
void bsxe_kms_set_ext_joiner(uint32_t on);
/* #946: boot-arg bigsurf-xe-cursor-legacy, before the bridge starts. Non-zero (the default, the boot-arg absent): a
 * position-only cursor update of a shown, unchanged image calls the cursor plane's update_plane (Linux's
 * intel_legacy_cursor_update), which does not wait for the primary flip; 0: every cursor update is a blocking atomic
 * commit with the CRTC, as before. */
void bsxe_kms_set_cursor_legacy(uint32_t on);
/* #127 X4: per slot, for the display report. Pipes are Linux's pipe numbers (0 = A), masks are pipe bits. */
struct bsxe_kms_join_record {
	uint32_t on;			/* bigsurf-ext-joiner */
	uint32_t pipes;			/* the lit CRTC's committed intel_crtc_joined_pipe_mask, 0 unlit */
	int32_t primary;		/* the lit CRTC's pipe, -1 unlit */
	uint32_t listed, withheld;	/* joined modes in the newest snapshot; joined modes it left out (no free pipes) */
	int32_t join_pipe;		/* the primary a joined mode would take at that snapshot, -1 none */
	uint64_t joined_modes;		/* bit i: mode i of the newest snapshot runs on joined pipes */
	uint32_t check_joiner;		/* joiner_pipes Linux computed in the last check of this slot */
	uint32_t mode_joiner;		/* joiner_pipes of the last setMode's commit */
	uint32_t moves, move_failed;	/* modesets that moved the head to another CRTC: for a joined mode, or off the
					 * first CRTC for the panel (bsxe_kms_yield_crtc) */
	int32_t moved_from, moved_to, move_rc;	/* the last such move's pipes and result; -1 none */
	uint32_t rechecks;		/* hotplug passes this head's pipe change scheduled */
	/* #650 X8b */
	uint32_t reserved;		/* other heads the newest snapshot left a pipe for (bsxe_kms_join_reserved) */
	uint32_t waiting;		/* 1 while the sink is present and held unreported: no pipe left by a joined head */
	uint32_t waits, wait_expired;	/* waits begun, and restarted by the head's reclaim; waits that passed
					 * BSXE_KMS_JOIN_WAIT_MS */
	uint32_t wait_reported;		/* waits that ended with the head reported */
	uint32_t wait_ms;		/* the wait so far while waiting, else the last wait's length */
};
void bsxe_kms_join_result(uint32_t slot, struct bsxe_kms_join_record *out);
/* #127 X4: bigsurf-fec-warm and bigsurf-fec-warm-ms (and their sysctls, any time). A modeset of a lit head on slots
 * 1..3 that Linux plans with FEC from a live link (its CRTC active) first turns the CRTC off (Linux's disable: sink
 * D3, link off) and holds the link down for ms before the modeset enables it, as the boot's first enable finds it.
 * 1: that alone. 2: also DP_PHY_REPEATER_MODE transparent right after the link went off (DP 2.0 3.6.7: the LTTPR
 * resets its state), and after the hold sink D0 (three tries 1 ms apart, as intel_dp_set_power) and Linux's detect
 * step intel_dp_init_lttpr_and_dprx_caps. 0 (default): Linux's single modeset. ms is capped at 10000. */
void bsxe_kms_set_fec_warm(uint32_t mode, uint32_t ms);
struct bsxe_kms_fec_warm_record {
	uint32_t mode, ms;		/* the settings now */
	uint32_t runs;			/* modesets that went through the warm path */
	uint32_t used, used_ms;		/* the last run's option and hold setting */
	int32_t off_rc;			/* its off commit; on an error the modeset ran as Linux's single one */
	int32_t lttpr_rc;		/* option 2: the DP_PHY_REPEATER_MODE write (1 written, -errno; 0 not run) */
	uint32_t d0_tries;		/* option 2: DP_SET_POWER D0 writes (1..3; 3 with d0_rc != 1 failed) */
	int32_t d0_rc, caps_rc;		/* option 2: the last D0 write; intel_dp_init_lttpr_and_dprx_caps (LTTPRs) */
	int32_t mode_rc;		/* the modeset that followed */
	int32_t restore_rc;		/* after a failed modeset: the old mode on again (0; 1 not needed) */
	uint64_t hold_us;		/* link-off to the modeset, measured */
};
void bsxe_kms_fec_warm_result(uint32_t slot, struct bsxe_kms_fec_warm_record *out);
/* #127: the sink's in-sync check after an enable (bigsurf-sync-retrain). BSXE_KMS_SYNC_CHECK_MS after a bridge
 * modeset or power-on that lit an SST DisplayPort head, the bridge reads 0x202-0x207 with Linux's guards of
 * intel_dp_needs_link_retrain (link trained, no PSR). Channel EQ and interlane align good (intel_dp_link_ok) with
 * DP_RECEIVE_PORT_0_STATUS clear in 0x205 is a link Linux keeps but whose sink shows no stream: mode 1 (default)
 * then runs one full modeset of the head on the same mode, as Linux's intel_modeset_commit_pipes does for a
 * retrain (connectors_changed), and reads again after the same delay; it never retrains twice for one enable.
 * 0: read and record only. A link that is not ok is left to Linux's own link check. */
#define BSXE_KMS_SYNC_CHECK_MS 1000
void bsxe_kms_set_sync_retrain(uint32_t mode);
struct bsxe_kms_sync_record {
	uint32_t mode;			/* the setting now */
	uint32_t checks;		/* status reads that ran (after an enable or after a retrain) */
	uint32_t retrains;		/* full modesets the check ran */
	uint32_t unsynced;		/* reads that found the sink out of sync and left it (retrain spent or mode 0) */
	int32_t check_rc;		/* the last read: 0, -errno, 1 not applicable (not trained, PSR, not SST DP) */
	int32_t retrain_rc;		/* the last retrain commit (0, -errno; 1 none yet) */
	uint64_t check_ns, retrain_ns;	/* monotonic completion times; retrain_ns is zero until a retrain runs */
	uint8_t last[4];		/* 0x202-0x205 at the last read */
	uint8_t trigger[4];		/* 0x202-0x205 of the read that ran the last retrain */
};
void bsxe_kms_sync_result(uint32_t slot, struct bsxe_kms_sync_record *out);
/* #128 X6e: the head's EDR SDP (contract version 4 `sdp`): the packet it holds, how many writes reached Linux's
 * write_infoframe and how many did not (the head not lit: kept for its next commit), the last result. */
struct bsxe_kms_sdp_record {
	uint32_t valid, writes, skipped, failed;
	int32_t ret;
	uint64_t at_ns;			/* monotonic completion time of the last write or skipped attempt */
	uint8_t packet[BSXE_KMS_SDP_BYTES];
};
void bsxe_kms_sdp_result(uint32_t slot, struct bsxe_kms_sdp_record *out);
/* HDR10 on the head (contract version 11). offered: a version-11 deep head whose sink takes HDR10; sink: bit 31
 * that sink fact alone, bits 16-23, 8-15 and 0-7 the coded maximum, frame-average and minimum luminance of its EDID's
 * HDR static metadata block; on: the head's modesets carry Colorspace BT2020_RGB and HDR_OUTPUT_METADATA; sent: the
 * newest committed modeset did; changes: setModes that turned it on or off; refused: HDR10 mode indexes refused;
 * max_nits, fall_nits (cd/m2) and min_units (0.0001 cd/m2): the luminances of the metadata last set. */
struct bsxe_kms_hdr_record {
	uint32_t offered, sink, on, sent, changes, refused;
	uint32_t max_nits, fall_nits, min_units;
};
void bsxe_kms_hdr_result(uint32_t slot, struct bsxe_kms_hdr_record *out);
/* #604: the head's post-CSC gamma table (contract version 6 `gamma`). used: the head's framebuffer called gamma
 * since the bridge started (only then are the keys published); on: the table held is a LUT (0: gamma off); sets,
 * commits and failures of the CRTC-only colour commit and its last result; pending: set, not committed. read: the
 * head was lit with its pipe powered and Linux's own readout (intel_color_get_config: GAMMA_MODE, then
 * icl_read_luts) ran under the head mutex; mode is that readout's gamma_mode, lut entries 0, 511 and 1023 of red,
 * green and blue (lut_read 0: the readout found no post-CSC LUT); want the same entries of the table held. */
struct bsxe_kms_gamma_record {
	uint32_t used, on, sets, commits, failures, pending;
	int32_t ret;
	uint32_t read, mode, lut_read;
	uint16_t lut[3][3], want[3][3];
};
void bsxe_kms_gamma_result(uint32_t slot, struct bsxe_kms_gamma_record *out);
#define BSXE_KMS_CURSOR_LATE_EVENTS 4
/* Mach ticks. moved is after the last cursor register update; pushed is after the VRR push call. */
struct bsxe_kms_cursor_late_event {
	uint64_t moved, flipline, looked, pushed;
	/* Callout entry, armed target and most recent XNU soft deadline. Deadlines are zero for delayed work. */
	uint64_t entered, armed_due, soft_deadline;
};
/* #761: cursor-only requests/commits, separate from primary flips and modesets. visible/x/y/size describe
 * the saved desired state, restored on modeset/power-on; deferred counts requests saved while not lit.
 * commits counts only standalone cursor commits (not cursor state restored within another operation).
 * motion_commits counts position-only updates (any head) using legacy cursor commit semantics.
 * failures includes refused requests and failed commits; ret is the last cursor operation/detach result.
 * #946: legacy counts the position-only updates that went through Linux's intel_legacy_cursor_update (they are also
 * in commits and motion_commits); legacy_fast those it served on its fast path, without a commit; legacy_on is the
 * bigsurf-xe-cursor-legacy switch. */
struct bsxe_kms_cursor_record {
	uint32_t requests, uploads, commits, motion_commits, failures, deferred;
	uint32_t size, visible;
	int32_t x, y, ret;
	uint32_t legacy, legacy_fast, legacy_on;
	/* #1045: new images shown through Linux's legacy cursor update (a shape change at the shown size); of those,
	 * the ones served without a commit; and new images shown by the blocking cursor-only commit (the first image,
	 * an image of another size, or one that arrives with a show). */
	uint32_t image_legacy, image_fast, image_commits;
	uint32_t vrr_pushes;	/* #967: legacy updates (moves and images) that sent Linux's VRR push */
	uint32_t vrr_owed;	/* #967: legacy updates left to WindowServer's flips (flip in flight or within two frames) */
	uint32_t vrr_late_pushes;	/* #967: pushes for an owed move no flip latched */
	/* #989 (an F2 head whose BigSurfAccel announces its transactions): announcements received; moves left to an
	 * announced transaction's flip; of those, moves pushed because the transaction armed no flip within the
	 * deadline; pushes sent at the look before the flipline; of those, looks that ran past the flipline (the push
	 * then ended the frame late) and the longest such delay. */
	uint32_t tx_hints, tx_deferred, tx_expired, tx_flipline, tx_late, tx_late_max_us;
	/* Debug report only: newest events indexed by (tx_late - 1) modulo the ring size. */
	struct bsxe_kms_cursor_late_event tx_late_events[BSXE_KMS_CURSOR_LATE_EVENTS];
	/* #986: plane updates (a commit that shows the image, or a legacy move) issued with an image that was not
	 * written to memory first; and the cursor plane's committed state when the record is read: framebuffer id,
	 * size, pitch and fourcc (0 without one), and the rectangle of the CRTC it covers (x1 == x2: none). */
	uint32_t unflushed;
	uint32_t plane_fb, plane_width, plane_height, plane_pitch, plane_format;
	int32_t plane_x1, plane_y1, plane_x2, plane_y2;
};
void bsxe_kms_cursor_result(uint32_t slot, struct bsxe_kms_cursor_record *out);
/* #989, the nub's "bsxeKmsTransaction" (bsxe_kms.h): a WindowServer transaction that will flip `slot`'s plane has
 * begun. 0; -ENODEV before the bridge starts and for a head that is not bound; -EINVAL for slot >= BSXE_KMS_SLOTS.
 * Takes a spinlock only. */
int bsxe_kms_transaction(uint32_t slot);
/* #989: a one-shot timer for a time finer than a tick, from the xnu glue. Delayed work rounds up to a 1 ms tick, and
 * every timer of the shim (callouts, so LinuxKPI's hrtimers too) is a wait of its softclock thread, which XNU may
 * end late by 1/8 of its length, at most 1 ms (timer_call_slop for a kernel thread: i386_timer.c
 * timer_coalesce_kt_shift 3, timer_coalesce_kt_ns_max 1 ms; the kext KPIs have no wait or thread call without it).
 * This one asks for each wake 8/9 of the way to the end of its window (bsxe_kms_fine_wake), which that rule cannot
 * carry past the window, and looks again when it wakes early: fn runs between `ns` and
 * `ns` + BSXE_KMS_FINE_SLACK_NS after the arm, plus the dispatch of its thread (a thread call of
 * THREAD_CALL_PRIORITY_KERNEL_HIGH), after at most two wakes for a time within 12 ms.
 * alloc: fn runs on a thread and may sleep; null without memory. arm replaces a pending time. cancel returns when no
 * call is pending or running: not from fn, and not under a lock fn takes. */
#define BSXE_KMS_FINE_SLACK_NS 150000ull
void *bsxe_kms_fine_alloc(void (*fn)(void *arg, uint64_t entered, uint64_t due, uint64_t soft), void *arg);
void bsxe_kms_fine_arm(void *timer, uint64_t ns);
void bsxe_kms_fine_cancel(void *timer);
/* The wake to ask for at `now` for a call due from `due` to `due` + slack (one clock, any unit): 0 when it is due. */
static inline uint64_t bsxe_kms_fine_wake(uint64_t now, uint64_t due, uint64_t slack)
{
	return now >= due ? 0 : now + (due + slack - now) / 9 * 8;
}
/* #118/#123: the tick (mach_absolute_time units) of each standalone cursor-only commit, newest
 * BSXE_KMS_CURSOR_TIMES kept in a ring. A pointer move served by the cursor plane starts no primary-plane frame
 * (#763), so this is what lets a measurement count it as an on-time response. `recorded` is the total commits. */
#define BSXE_KMS_CURSOR_TIMES 1024
uint32_t bsxe_kms_cursor_times(uint32_t slot, uint64_t *out, uint32_t max, uint64_t *recorded);
/* #120: bigsurf-xe-display-hz, the refresh the claim wants (0: the highest listed at the adopted size); before the
 * first bind. */
void bsxe_kms_set_claim_hz(uint32_t rate_hz);
/* #121 B1: bigsurf-xe-display-lrr (absent or non-zero: on), before the first bind. On: a VRR-capable eDP panel lists
 * its lower rates as its highest rate's timing with a longer vtotal (Linux's LRR fastset between them). */
void bsxe_kms_set_lrr(uint32_t on);
/* #121 B2b: why the last bridge check or rate commit was (or was not) a modeset: "slot=S what=check|rate rc=R
 * mode=M active=A conn=C crtcs=N lrr=.. miss=.." (the panel CRTC's mode_changed, active_changed, connectors_changed
 * after Linux's check, the CRTCs in the state, the E-DISP-FASTSET note); empty before the first. */
void bsxe_kms_why(char *out, uint32_t cap);
/* #121 B1: how many modes of a slot's newest snapshot are derived that way; 0 before the bridge starts. */
uint32_t bsxe_kms_lrr_modes(uint32_t slot);
/* #838/#839 (VRR6/VRR7), before the first bind: offer is boot-arg bigsurf-vrr (the
 * snapshots carry `vrr` and BSXE_KMS_MODE_FLAG_JOINED, and setMode takes BSXE_KMS_MODE_VRR); f2_slots is
 * bigsurf-xe-display-vrr, a slot mask (1: the panel): those heads run with Linux's VRR on (the CRTC's vrr_enabled) and
 * the floor of bsxe_kms_vrr_f2_floor_hz for the mode macOS sets (F2, late frames latch on arrival). Both 0 (absent): no commit
 * touches vrr_enabled and the snapshots are as before. VRR goes on and off in a commit of the CRTC's vrr_enabled alone,
 * first without a modeset allowed and, when Linux refuses that (-EINVAL: on an Adaptive-Sync SDP sink the infoframe
 * change needs one), once more with a modeset allowed, as a KMS client retries with ALLOW_MODESET; off before any mode
 * change and on after it, and never on a CRTC whose committed state runs on joined pipes (Linux's
 * intel_vrr_compute_config returns early there). */
/* F2's floor, and with it the longest frame a head runs before it starts one by itself (vmax: the mode's lines at
 * this rate; the panel's 120 Hz timing: 4444 lines, 18.52 ms). #977: WindowServer's flip after one frame it skipped
 * arrives where the second 120 Hz frame ends, and a flip armed after the frame ended at vmax waits for the next
 * frame's flipline. With a 60 Hz floor (vmax exactly two frames, 16.67 ms) the cut was 16.50 ms after the previous
 * flip's completion tick: of the flips armed 14-16.45 ms after it none waited, of those armed 16.55-24.6 ms 127 of 129
 * waited until 25.0 ms (k1121g/k/l, the #118 workload in the fixed mode), and a drag whose flip did ran a frame behind
 * (k1121l: 75 flips). 90 of the 127 were armed before 17.69 ms (the skipped frame's flip), the rest spread at about
 * 4 per ms out to 24.6 ms (late renders). The cut moves with vmax: 56 Hz takes 90, 55 Hz 94, 54 Hz 98 (armed up to
 * 18.35 ms), 53 Hz 100, 52 Hz 103, 50 Hz 106. 54 Hz is the band's end plus the 0.17 ms, the guardband (0.34 ms) and
 * 0.33 ms; each Hz below it adds 2-3 flips of the tail and moves the latch of every flip that still misses 0.33 ms
 * later (vmax plus one frame). */
#define BSXE_KMS_VRR_FLOOR_HZ 54
/* #977: F2 gives a range only to a mode faster than this rate. A mode at or under it keeps this rate as its floor, as
 * before #977: Linux's vmax is then no longer than the mode's own frame, so it computes no range and VRR stays off
 * (the panel at 60 Hz, vtotal 4000; the XDR's 5K60). */
#define BSXE_KMS_VRR_F2_ABOVE_HZ 60
/* The floor F2 passes Linux for a mode (clock in kHz); the rate rounded as drm_mode_vrefresh rounds it. */
static inline uint32_t bsxe_kms_vrr_f2_floor_hz(uint32_t clock, uint32_t htotal, uint32_t vtotal)
{
	uint64_t frame = (uint64_t)htotal * vtotal;

	return frame && ((uint64_t)clock * 1000 + frame / 2) / frame > BSXE_KMS_VRR_F2_ABOVE_HZ ?
	       BSXE_KMS_VRR_FLOOR_HZ : BSXE_KMS_VRR_F2_ABOVE_HZ;
}
void bsxe_kms_set_vrr(uint32_t offer, uint32_t f2_slots);
/* E-DISP-VRR-FLOOR (intel_vrr_compute_config, inside a commit the bridge made): the floor in Hz Linux computes vmax
 * with for the connector's head while F2 applies to it without the VRR twin; 0 (Linux's EDID minimum) otherwise. */
int bsxe_kms_vrr_floor_hz(const struct drm_connector *connector);
/* Linux's committed crtc_state->vrr of a CRTC (bsxe_kms_fb.c, under the CRTC's lock): enable, vmin, vmax, flipline,
 * guardband as intel_vrr_compute_config and _late left them. */
struct bsxe_kms_vrr_state {
	uint32_t enable, vmin, vmax, flipline, guardband;
};
void bsxe_kms_vrr_state(struct drm_crtc *crtc, struct bsxe_kms_vrr_state *out);
/* #967: Linux's intel_vrr_send_push on the CRTC's committed state (bsxe_kms_fb.c): TRANS_PUSH's send bit, which ends
 * the frame at once past the flipline and at the flipline before it; nothing unless crtc_state->vrr.enable. The
 * caller holds the CRTC's lock. */
void bsxe_kms_vrr_push(struct drm_crtc *crtc);
/* #839: per slot, for the display report (head mutex). */
struct bsxe_kms_vrr_record {
	uint32_t offer, f2;		/* bigsurf-vrr; this slot's bit of bigsurf-xe-display-vrr */
	uint32_t twin;			/* the last successful setMode asked for BSXE_KMS_MODE_VRR */
	uint32_t want, floor_hz;	/* VRR wanted (twin or F2); the floor passed to Linux (0: Linux's) */
	uint32_t on;			/* the CRTC's committed vrr_enabled as the bridge last set it */
	uint32_t commits, failed;	/* VRR fastsets made; of them refused by Linux */
	uint32_t refused;		/* twin requests the bridge did not offer (setMode -EINVAL) */
	uint32_t modesets;		/* VRR changes Linux took only as a modeset (the fastset refused, -EINVAL) */
	int32_t ret;			/* the last VRR request's result */
	struct bsxe_kms_vrr_state linux_state;	/* after the last VRR fastset (enable 0 when off) */
	/* #841 VRR9: version-8 flips on the VRR twin, by BSXE_KMS_PRESENT_* outcome (free: no requested time; the rest
	 * carried one) */
	uint32_t present_free, present_honoured, present_past, present_clamp_max, present_clamp_min;
	uint32_t present_no_frame;
	/* The frame limits a flip last set on the VRR twin (BsxeKmsFlipVrr limits): lines over Linux's vmin of the
	 * shortest and the longest frame, kept until a flip sets others or a VRR fastset; limits_set 0: none since
	 * then, the window is the mode's [vmin, vmax]. */
	uint32_t limits_set, limit_min_lines, limit_max_lines;
	/* Flips whose push the commit left to the bridge's timer because they asked for a latch later than the push
	 * would give at once, and the pushes that timer sent; the difference latched another way (the frame's end
	 * at vmax, which is the aim of a request that far ahead, or a blocking commit's push). */
	uint32_t push_kept, push_timed;
};
void bsxe_kms_vrr_result(uint32_t slot, struct bsxe_kms_vrr_record *out);
/* Fork edit E-DISP-VRR-PUSH (intel_vrr_send_push with vrr.enable, the push intel_pipe_update_end sends after a
 * commit's plane writes): true when the bridge sends this commit's push itself, later, for a flip that asked for a
 * latch after the frame's flipline (bsxe_kms_hold_ask in bsxe_kms_bridge.c); the caller then writes no push. False
 * for every other commit and CRTC. Any thread, no bridge lock held by the caller; takes one spinlock. */
bool bsxe_kms_push_held(struct drm_crtc *crtc);
/* Returns an owned reference to the connector currently assigned to a framebuffer slot. The accessor takes the head
 * mutex used by topology remap, so replacement cannot drop the bridge's last dynamic-MST reference before the caller
 * acquires its own. NULL means the bridge is unavailable or the slot is empty. The caller releases the reference after
 * every report, CRC or other operation that dereferences the connector. */
struct drm_connector;
struct drm_connector *bsxe_kms_slot_connector_get(uint32_t slot);
void bsxe_kms_slot_connector_put(struct drm_connector *connector);
/* #45 G7: 1 when a head on crtc has DPMS off requested by its framebuffer (the power op, until power on or unbind). */
struct drm_crtc;
int bsxe_kms_dpms_off(const struct drm_crtc *crtc);

/* glue/xe/bsxe_kms_fb.c. Thread context that may block. */
struct drm_device *bsxe_kms_drm(void);		/* xe's drm_device when xe probed display, else NULL */
int bsxe_kms_display_probed(void);		/* 1 when xe probed display */
/* A drm_framebuffer (linear, of the contract format BSXE_KMS_FORMAT_*) over the pages of an IOMemoryDescriptor,
 * holding one reference; NULL with *err set (-EINVAL format, geometry or descriptor, -ENOMEM, -EIO DMA, or the
 * import's error). */
struct drm_framebuffer *bsxe_kms_fb_create(void *memory, uint32_t width, uint32_t height, uint64_t pitch,
					   uint32_t format, int *err);
/* #297 cursor stage 1: import one immutable, padded square B,G,R,A image as DRM_FORMAT_ARGB8888.
 * size is 64, 128 or 256, pitch is size * 4. The descriptor covers the whole square and is retained/prepared
 * through the existing dma-buf import until the last framebuffer/GEM reference retires. Caller holds one
 * framebuffer reference (drop with bsxe_kms_fb_put); never overwrite its pixels while a plane can read them.
 * NULL with *err: -ENODEV without display, -EINVAL descriptor/size, or the shared import's error. This is not
 * a primary scanout format: bsxe_kms_fb_format returns 0 for it. No plane update or visibility change here. */
struct drm_framebuffer *bsxe_kms_cursor_fb_create(void *memory, uint32_t size, int *err);
/* #986: 1 when the framebuffer's image was written to memory (bsxe_kms_memory_flush) before the framebuffer existed,
 * as bsxe_kms_cursor_fb_create does for every cursor image; 0 for a framebuffer that was not. */
int bsxe_kms_fb_flushed(const struct drm_framebuffer *fb);
/* #128 X5b-1, the contract formats (bsxe_kms_fb.c bsxe_kms_formats): the DRM FourCC of a contract format, its bytes
 * per pixel, the contract format of a framebuffer (all 0: not a scanout format), and bsxe_kms_fb_create's geometry
 * rule (0 or -EINVAL). Any context. */
uint32_t bsxe_kms_format_drm(uint32_t format);
int bsxe_kms_format_cpp(uint32_t format);
struct drm_framebuffer;
uint32_t bsxe_kms_fb_format(const struct drm_framebuffer *fb);
int bsxe_kms_fb_geometry(uint32_t format, uint32_t width, uint32_t height, uint64_t pitch);
void bsxe_kms_fb_put(struct drm_framebuffer *fb);
/* #126 X3 (bsxe_kms_fb.c): what writing 1 to the connector's debugfs i915_dsc_fec_support and 10 to i915_dsc_bpc does
 * (intel_dp->force_dsc_en, ->force_dsc_bpc; intel_display_debugfs.c:1033-1126), on an SST DisplayPort connector,
 * the files' own condition (:1416-1418); #128 X5b-3: on = false writes 0 to both. 0 done, -ENODEV for any other
 * connector. */
int bsxe_kms_force_dsc(struct drm_connector *connector, bool on);
/* #128 X5b-3 (bsxe_kms_fb.c): Linux's intel_dp_has_dsc for an SST DisplayPort connector (source and sink DSC);
 * false for any other connector. */
bool bsxe_kms_sink_dsc(struct drm_connector *connector);
/* #128 X5b-1 (bsxe_kms_fb.c): n (1..BSXE_KMS_CRC_MAX) pipe CRCs of each pipe the connector's lit CRTC runs on (two
 * for a joined head), source DMUX, one per frame, under the connection and CRTC locks. 0, -ENODEV (not lit: nothing
 * written), -EINVAL (n). Blocks n + 2 frames per pipe. */
#define BSXE_KMS_CRC_MAX 16
struct bsxe_kms_crc {
	uint32_t count, n;		/* pipes sampled, values per pipe */
	int32_t pipe[2];		/* Linux's pipe numbers, -1 unused */
	uint32_t crc[2][BSXE_KMS_CRC_MAX];
};
int bsxe_kms_pipe_crc(struct drm_connector *connector, uint32_t n, struct bsxe_kms_crc *out);
/* #128 X5b-1 (bridge): the slot's head buffer format (BSXE_KMS_FORMAT_*, 0 none) and its framebuffer's `deep`;
 * #128 X5b-3: the commits and checks the bridge ran with DSC forced for the deep head. */
void bsxe_kms_head_format(uint32_t slot, uint32_t *format, uint32_t *deep, uint32_t *forced);
/* Connector topology facts from Intel's connector objects (bsxe_kms_fb.c). Linux creates one dynamic connector per
 * MST stream (intel_dp_mst.c:mst_topology_add_connector); connector_mst identifies those stream connectors, and
 * connector_same_port is true when two DP connectors share the same physical intel_dp link. */
bool bsxe_kms_connector_mst(const struct drm_connector *connector);
bool bsxe_kms_connector_same_port(const struct drm_connector *a, const struct drm_connector *b);
/* Joiner helpers expose the pipe allocation that the bridge must reserve before Linux performs its final atomic link
 * and topology checks. The vendored intel_dp_mode_valid and mst_stream_compute_config paths call
 * intel_dp_num_joined_pipes with the mode's hdisplay and clock. Pinned Linux v7.3 instead iterates candidates from one
 * with intel_dp_joiner_candidate_valid. bsxe_kms_crtc_pipes reads the committed joined-pipe mask under the CRTC lock;
 * pipe_mask may be NULL. bsxe_kms_joined_crtcs converts a consecutive pipe count into a CRTC mask and returns zero if
 * the device lacks one of those CRTCs. bsxe_kms_plan_joiner reads joiner_pipes from a checked or committed new state,
 * and bsxe_kms_crtc_pipe returns the CRTC's Linux pipe number. */
int bsxe_kms_joined_pipes(struct drm_connector *connector, const struct drm_display_mode *mode);
uint32_t bsxe_kms_crtc_pipes(struct drm_crtc *crtc, uint32_t *pipe_mask);
uint32_t bsxe_kms_joined_crtcs(struct drm_crtc *crtc, int pipes);
uint32_t bsxe_kms_plan_joiner(struct drm_atomic_state *state, struct drm_crtc *crtc);
int bsxe_kms_crtc_pipe(struct drm_crtc *crtc);
/* #127 X4 (bsxe_kms_fb.c), for bigsurf-fec-warm:
 * bsxe_kms_plan_fec: crtc_state->fec_enable of crtc's new state in a checked or committed state.
 * bsxe_kms_dp_aux: the AUX channel of an SST DisplayPort connector's intel_dp, NULL for any other connector.
 * bsxe_kms_dp_caps_init: intel_dp_init_lttpr_and_dprx_caps under connection_mutex, as intel_dp_detect runs it
 * (LTTPR count, or -errno; -ENODEV for a connector bsxe_kms_dp_aux refuses). Thread context that may block. */
bool bsxe_kms_plan_fec(struct drm_atomic_state *state, struct drm_crtc *crtc);
struct drm_dp_aux;
struct drm_dp_aux *bsxe_kms_dp_aux(struct drm_connector *connector);
int bsxe_kms_dp_caps_init(struct drm_connector *connector);
/* #127, #675: 0x202-0x205 into st and Linux's intel_dp_link_ok verdict on 0x202-0x207 (8b/10b drm_dp_channel_eq_ok, UHBR
 * drm_dp_128b132b_lane_channel_eq_done) into *link_ok, under connection_mutex as intel_dp_retrain_link reads it.
 * 0 read; 1 not applicable (not SST DP, link not trained, PSR enabled: intel_dp_needs_link_retrain's guards); -errno
 * from the AUX read. Thread context that may block.
 * bsxe_kms_dp_check_link queues Linux's intel_dp_check_link_state when the post-enable read sees channel EQ lost
 * without an HPD short pulse (#675). */
int bsxe_kms_dp_sync_status(struct drm_connector *connector, uint8_t st[4], bool *link_ok);
void bsxe_kms_dp_check_link(struct drm_connector *connector);
/* Backlight of an eDP connector through intel_backlight_set_acpi (set) and the panel's level/max, under
 * connection_mutex. -ENODEV without a backlight. */
int bsxe_kms_backlight(struct drm_connector *connector, uint32_t set, uint32_t *level, uint32_t *max);
/* #107 ext2b: TCSS_DDI_STATUS of the connector's Type-C port (HPD live ALT bit 0, TBT bit 1, READY bit 2) under the
 * display core power domain, as lnl_tc_port_get_max_lane_count and xelpdp_tc_phy_hpd_live_status read it; ~0 when the
 * connector is not on a Type-C port. Thread context that may block. */
uint32_t bsxe_kms_tc_status(struct drm_connector *connector);
/* #107 ext3: true when the connector's Type-C port has a live sink (Linux's hpd_live_status, the DP-alt or TBT bit)
 * that intel_tc_port_connected refuses because the port's current mode is another one: the link a lit pipe holds
 * was reset for an absent sink. Only while that pipe is active (it holds the port's link reference, the
 * precondition intel_tc_port_connected asserts); false for a port that is not Type-C. Thread context. */
bool bsxe_kms_tc_stale(struct drm_connector *connector);
/* #650: the HPD interrupts of the connector's HPD pin so far (fork edit E-DISP-HPDSTAMP) and how many ms ago the
 * newest came (-1 none), *long_pulse its kind. Read without the irq lock: a readout. */
uint32_t bsxe_kms_hpd_irqs(struct drm_connector *connector, long *ago_ms, bool *long_pulse);
/* #128 X6e: the 36-byte SDP into the GMP data-island slot of the transcoder `crtc` drives for `connector`, through
 * Linux's dig_port->write_infoframe(HDMI_PACKET_TYPE_GAMUT_METADATA) (hsw_write_infoframe: GMP enable off, nine data
 * words, GMP enable on, posting read), or with packet NULL the GMP enable cleared. Under connection_mutex and the
 * CRTC's lock, on the committed state after the connector's last commit reached hw_done, as Linux's link retrain
 * takes the pipe (intel_dp_get_active_pipes). -ENODEV: not SST DisplayPort, or the CRTC is not active on it, or the
 * transcoder is not powered. Thread context that may block. */
int bsxe_kms_sdp_write(struct drm_connector *connector, struct drm_crtc *crtc, const uint8_t *packet);
/* Contract version 11: the connector is SST DisplayPort and its sink takes colorimetry in the VSC SDP (Linux's
 * intel_dp->colorimetry_support: DPCD 0x2210 bit 3 on a DPCD 1.4 sink, read at detect). mode_config.mutex held. */
bool bsxe_kms_vsc_colorimetry(struct drm_connector *connector);
/* The connector object carries the device's HDR_OUTPUT_METADATA property (intel_dp_add_properties attaches it to a
 * DisplayPort connector whose port has the GMP data island). */
bool bsxe_kms_connector_has_hdr_metadata(const struct drm_connector *connector);
/* The same panel's level, max, enabled flag and the kind of functions Linux installed, under connection_mutex. */
int bsxe_kms_backlight_info(struct drm_connector *connector, struct BsxeKmsBacklight *out);
/* After a successful drm_atomic_check_only of `state`: link rate, lanes, pipe bpp, DSC and CDCLK Linux computed for
 * `crtc` (BsxeKmsPlan; the bridge fills `modeset` from DRM's own state). */
void bsxe_kms_plan(struct drm_atomic_state *state, struct drm_crtc *crtc, struct BsxeKmsPlan *out);
/* #121 B2b (fork edit E-DISP-FASTSET): on 1 starts a note of Linux's fastset decision, on 0 ends it and writes
 * "lrr=<old in_range>/<new in_range>/<update_lrr> miss=<the compare's first mismatch line, or none>" (-1: the compare
 * was not reached) into out. Callers serialize notes. */
void bsxe_kms_fastset_note(int on, char *out, uint32_t cap);
/* #604 (glue/xe/bsxe_display_xe.c): Linux's readout of crtc's colour state into a scratch crtc state
 * (intel_color_get_config: skl_get_config's GAMMA_MODE, icl_read_luts' post-CSC LUT), under the pipe's power domain
 * if it is on. 1 read with *mode set and, when the readout found a 1024-entry post-CSC LUT, entries 0, 511 and 1023
 * of red, green and blue in lut (*lut_read 1); 0 the pipe is not powered. Callers hold the head mutex, which orders
 * it after the bridge's own colour commits (they return after Linux's vblank work loaded the LUT). */
int bsxe_display_gamma_read(struct drm_crtc *crtc, uint32_t *mode, uint32_t *lut_read, uint16_t lut[3][3]);

/* #684 H2.3: the bridge across an S4 suspend. Called by
 * bsxe_sx_suspend/bsxe_sx_resume (glue/stages/bsxe_stage_pm.c) around xe_pm_suspend/xe_pm_resume; no-ops before the
 * bridge started. suspend: ops entering from here on wait in bsxe_kms_lock_head (up to BSXE_KMS_PM_WAIT_MS, then
 * -ENODEV) except a power-off, which is recorded and committed after the resume; each head's op in flight and flip in
 * flight end first, its vblank chain stops (the framebuffer's vblank wish stays), the head works are cancelled and a
 * hotplug pass that starts meanwhile is deferred. resume: after xe_pm_resume recommitted Linux's saved state: the
 * vblank chains of lit heads restart, waiting ops enter, recorded power-offs commit, a pending gamma table is queued
 * and one hotplug pass runs. */
struct bsxe_kms_pm_record {
	uint32_t suspends, resumes;
	uint32_t waits;			/* ops that waited for the resume and entered */
	uint32_t timeouts;		/* ops that gave up waiting (-ENODEV) */
	uint32_t offs;			/* power-offs recorded while suspended */
	uint32_t passes;		/* hotplug passes deferred while suspended */
	uint32_t ggtt_fbs;		/* framebuffer nodes rewritten by the last bsxe_kms_fb_ggtt_restore */
	uint32_t ggtt_dropped;		/* framebuffer nodes it removed (the BO could not be validated) */
	int32_t ggtt_ret;		/* its result */
	/* readouts of the suspend's head loop (counted over every suspend): heads with a flip armed at the suspend,
	 * those still armed after the two-frame wait, vblank chains stopped */
	uint32_t flip_waits, flip_stuck, vbl_stops;
	uint32_t power_on_waits;	/* power-ons that waited for the resume and entered */
	int32_t power_on_rc;		/* the last such power-on's result */
	/* slot 0 (the internal panel): its first flip after the last resume. first_flip 1 once it ran; rc its result
	 * (-EBUSY: the two-frame latch wait, -ENODEV: no lit CRTC, else the commit's); us from the resume's end to its
	 * return */
	uint32_t first_flip;
	int32_t first_flip_rc;
	uint64_t first_flip_us;
};
#define BSXE_KMS_PM_WAIT_MS 60000
int bsxe_kms_pm_suspend(void);
void bsxe_kms_pm_resume(void);
void bsxe_kms_pm_result(struct bsxe_kms_pm_record *out);
void bsxe_kms_pm_ggtt_note(uint32_t fbs, uint32_t dropped, int32_t ret);

/* Runtime standby (#1041): the display off and on again while the system, the bridge and user space keep running.
 * Called by the service's standby platform function, one call at a time; thread context, each blocks for the
 * commits it makes (an eDP panel-power cycle is the longest part) and for no other wait. */
struct bsxe_kms_standby_call {
	uint32_t changed;		/* heads this call turned off (enter) or relit (exit) */
	uint32_t held;			/* heads the standby holds off, or still owes a relight, at the return */
	int32_t recovery_rc;		/* enter only: the first failed relight of the rollback after a refused off */
};
struct bsxe_kms_standby_record {
	uint32_t enters, exits;		/* calls that reached the heads */
	int32_t enter_rc, exit_rc;	/* the last call's result */
	uint32_t heads_off, heads_on;	/* heads the last enter turned off, the last exit relit */
	uint32_t held;			/* as bsxe_kms_standby_call.held, after the last call */
	uint32_t fb_ended;		/* holds ended by a framebuffer power request or its unbind */
	uint32_t relight_fb;		/* heads the last exit relit with the head buffer put on the plane, because a
					 * flip without a pin was refused during the hold */
	int32_t relight_fb_rc;		/* the last exit's first commit refused with the head buffer (the head was then
					 * relit on the plane's own framebuffer); 0 when none */
	/* slot 0 (the internal panel): its first flip after the last exit that relit it, or after the relight of the
	 * last display wake (struct bsxe_kms_sleep_record), as bsxe_kms_pm_record's */
	uint32_t first_flip;
	int32_t first_flip_rc;
	uint64_t first_flip_us;
};
int bsxe_kms_standby_enter(struct bsxe_kms_standby_call *out);
int bsxe_kms_standby_exit(struct bsxe_kms_standby_call *out);
void bsxe_kms_standby_result(struct bsxe_kms_standby_record *out);
/* macOS display sleep as the bridge sees it (#1041): the framebuffers' own power ops (bsxe_kms_op_power), which
 * IOFramebuffer issues on its power thread once WindowServer acknowledged the change. Two edges are recorded and
 * told to the watcher: asleep, when a power-off commit has left no head with an active CRTC, and awake, when a
 * power-on request arrives in that state, before its commit. */
struct bsxe_kms_sleep_record {
	uint32_t asleep;		/* 1 from the asleep edge until the awake edge */
	uint32_t sleeps, wakes;		/* edges since the bridge started */
	int32_t wake_rc;		/* the last awake edge's relight commit; 0 while it runs */
	uint64_t wake_us;		/* that commit's duration; 0 while it runs */
};
void bsxe_kms_sleep_result(struct bsxe_kms_sleep_record *out);
/* Registers the function told of each edge, NULL for none. Stored atomically without taking a shim lock, so a
 * call before stage 1's nmx_port_start (when DEFINE_MUTEX locks are uninitialised) or after nmx_port_stop cannot
 * fault (#1041). The calls themselves run on the power op's thread under bsxe_kms_pm_lock so that they keep the
 * order of the edges: the function must return at once, must not call into the bridge, and must outlive the bridge. */
void bsxe_kms_sleep_watch(void (*fn)(uint32_t asleep));
/* For the standby's entry, one call at a time like the two above: the heads with a CRTC that their framebuffer's
 * power request keeps dark, or 0 when any head is lit (the display is not asleep, whatever the edges said a moment
 * ago). Takes bsxe_kms_lock and each head mutex; changes nothing. */
uint32_t bsxe_kms_standby_asleep(void);
/* For the 10 s dark sampler (glue/xnu/display/bsxe_display_xnu.cpp timerSample, thread-call context; may block on
 * RAM locks, makes no commit and touches no register or power domain): 1 when the bridge is started, active and not
 * system-suspended, and no head or CRTC wants scanout on (every head with a CRTC is inactive under power_off or
 * hold_off, and no enabled CRTC lacks bsxe_kms_dpms_off), matching bsxe_display_sample's crtc_wanted == 0 without
 * taking intel_pps_lock's POWER_DOMAIN_DISPLAY_CORE (DC_OFF) reference (#1041). 0 before bsxe_port_ready(), before
 * the bridge starts, while suspended or gone, or when any head or CRTC wants scanout (including a refused wake). */
int bsxe_kms_dark_expected(void);
/* The two counters of bsxe_kms_flip_result without the record's copy; zeros before the bridge starts. Takes
 * bsxe_kms_lock and the head mutex, so the caller holds no DRM modeset lock. */
void bsxe_kms_flip_counts(uint32_t slot, uint32_t *count, uint32_t *failed);
/* glue/display/bsxe_kms_pm.c: before xe_pm_resume, every framebuffer whose BO the bridge gave a GGTT node at
 * creation (bsxe_kms_ggtt_bind; not on xe's pinned list, so xe_bo_restore_kernel skips it) is validated back into TT
 * and its PTEs written again, as xe_bo_restore_kernel does for a pinned BO (xe_bo_evict.c:155-165). 0 or the first
 * error; *fbs = nodes rewritten. */
int bsxe_kms_fb_ggtt_restore(uint32_t *fbs);

/* glue/xnu/uapi/bsxe_kms_nub.cpp. Thread context that may block. */
/* Maps a framebuffer's pages for the device: the IOMemoryDescriptor `memory` (retained and prepared for the
 * mapping's lifetime) or, with memory NULL, the physical range [physical, physical + bytes). 0 with *cookie, *runs
 * and *count set; -EINVAL (no pages, unaligned, shorter than bytes), -ENOMEM, -EIO (refused by the DMA layer). */
int bsxe_kms_memory_map(void *memory, uint64_t physical, uint64_t bytes, void **cookie,
			const struct bsxe_kms_run **runs, uint32_t *count);
void bsxe_kms_memory_unmap(void *cookie);
/* #986: writes every CPU cache line of a descriptor mapping to memory (clflush), for an image its owner wrote through
 * the cache and a plane will scan out. 0, or -EINVAL for a mapping without a descriptor, -ENOMEM. */
int bsxe_kms_memory_flush(void *cookie);
/* DisplayEarly's published RAM block; 0, or -ENOENT when none is published (out zeroed). */
int bsxe_kms_ram_block(struct bsxe_kms_ram *out);

#ifdef __cplusplus
}
#endif

#endif
