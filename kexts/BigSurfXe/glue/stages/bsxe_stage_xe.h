/* SPDX-License-Identifier: MIT */
/*
 * C ABI between the stage bodies' freestanding core (StageCore.cpp, C++) and the xe-side stage calls
 * (bsxe_stage_xe.c, an xe-group C unit built with xe's flags and headers). PLAN.md section 7.2 X13; glue-plan.md
 * section 2.1 stages 3-5, R and 6.3/7.3/7.4. Plain C types only, so the same text serves both languages.
 *
 * Threading: every call runs on the glue worker thread, outside any shim bus lock, except where noted
 * (bsxe_sx_quiesce: the power-message thread while the worker is idle). The device is the one bsxe_xe_device()
 * (bsxe_hooks.h) names; with none, every call returns -BSXE_ENODEV (19) and fills nothing.
 *
 * Return values: 0, or a negative errno as xe units see it (bsxe_hooks.h D29 values: -5 EIO, -16 EBUSY, -19
 * ENODEV, -34 ERANGE; xe's own -ETIME 60 / -ENOMEM 12 pass through). Results that are measurements, not
 * failures of the call (a wrong readback, a fence that missed its deadline), are reported in the out structs.
 */
#ifndef BSXE_STAGE_XE_H
#define BSXE_STAGE_XE_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define BSXE_SX_ENGINES_MAX 16u
#define BSXE_SX_NAME_MAX 16u

/* xe->info at G2 (mirrors bsxe::XeInfoObserved). */
struct bsxe_sx_info {
	unsigned int graphics_verx100, media_verx100, dma_bits, tiles, gts;
	unsigned long long ggtt_bytes;	/* tile 0 ggtt->size */
	int has_flat_ccs;
};

/* uC state of one GT (gt->uc). status values are enum xe_uc_fw_status (RUNNING = 10, DISABLED = 1,
 * NOT_SUPPORTED = -1). */
struct bsxe_sx_uc {
	int guc_status;
	unsigned int guc_major, guc_minor, guc_patch;
	int submission;			/* gt->uc.guc.submission_state.enabled */
	int ct;				/* xe_guc_ct_enabled */
	int huc_status, gsc_status;
	unsigned int guc_hw_status;	/* GUC_STATUS 0xc000 under XE_FW_GT; 0 when the forcewake failed */
	int wedged;			/* xe_device_wedged */
	unsigned int huc_major, huc_minor, huc_patch;	/* #112 K1: huc.fw versions.found[RELEASE] (0 until parsed) */
	unsigned int huc_load_info;	/* HUC_KERNEL_LOAD_INFO 0xc1dc under XE_FW_GT (bit 0: authenticated) */
};

/* PAT readback of one GT against xe->pat.table (both GTs carry the xe2 table, xe_pat.c:306-323). */
struct bsxe_sx_pat {
	unsigned int entries, mismatches;
	unsigned int first_bad, got, want;	/* the first mismatching index; zero when none */
};

/* One uabi engine (xe_hw_engine_is_reserved() engines are left out). cls and instance are the uabi values
 * (xe_query.c:30 class table, logical_instance), which the store value encodes. */
struct bsxe_sx_engine {
	char name[BSXE_SX_NAME_MAX];
	unsigned int cls, instance, gt, hw_class, hw_instance;
};

struct bsxe_sx_clear {
	unsigned int bytes;
	unsigned long long ns;		/* submit to signal */
	int fence_err;			/* dma_fence_wait_timeout < 0, or the fence's error */
	int timed_out;			/* the deadline passed; the BO is parked until bsxe_sx_drain */
	unsigned int nonzero;		/* 32-bit words that did not read back 0 */
	unsigned int first_nonzero;	/* byte offset of the first, when nonzero > 0 */
};

/* Read-only snapshot of a store whose fence missed its deadline (A55), taken before the queue is put. Engine
 * registers are at hwe->mmio_base (regs/xe_engine_regs.h), GUC_STATUS on the engine's GT, all read under
 * XE_FORCEWAKE_ALL (the stage-4 hold, or a reference taken for the read when it is not held: R). */
struct bsxe_sx_store_diag {
	int valid;			/* 1: the fields below were filled (the store timed out or its wait failed) */
	int regs;			/* 1: the registers were read (forcewake held); 0: they are 0 */
	unsigned int lrc_seqno;		/* xe_sched_job_lrc_seqno, captured between arm and push */
	unsigned int lrc_start_seqno;	/* xe_lrc_start_seqno(q->lrc[0]): the ring started the job's batch */
	unsigned int lrc_seqno_now;	/* xe_lrc_seqno(q->lrc[0]): the last seqno the ring wrote */
	unsigned int guc_state;		/* atomic_read(&q->guc->state) (EXEC_QUEUE_STATE_* bits) */
	unsigned int guc_id;		/* q->guc->id */
	unsigned int lrc_ggtt;		/* xe_lrc_ggtt_addr(q->lrc[0]) */
	unsigned int ring_head, ring_tail, ring_start, ring_ctl;
	unsigned int acthd, ipehr, eir, esr, mi_mode, bbaddr, execlist_lo;
	unsigned int guc_status;	/* GUC_STATUS of the engine's GT */
};

struct bsxe_sx_store {
	unsigned int want, got;		/* got: the word read back, also after a timeout (the diag read) */
	unsigned long long ns;
	int fence_err;
	int timed_out;
	int park_slot;			/* the parked work's slot (bsxe_sx_late_wait), -1 when nothing was parked */
	struct bsxe_sx_store_diag diag;
};

#define BSXE_SX_PARK_MAX 32u	/* every engine twice (stage 5) plus the clears, with room (agy review 3, F) */

/* One parked fence after bsxe_sx_late_wait (park order; slot = index). */
struct bsxe_sx_late {
	int signalled;			/* 1: the fence signalled by the end of the wait */
	unsigned int ms;		/* submission to the first sweep that saw it signalled; 0 when still pending */
	int error;			/* fence->error once signalled (-ETIME 62 ban, -ECANCELED 125, ...); 0 pending */
};

/* bsxe_sx_drain's report. */
struct bsxe_sx_drain_report {
	unsigned int pending;		/* still parked + untracked (the return value) */
	unsigned int drained;		/* fences that signalled and were freed by this call */
	int errors[BSXE_SX_PARK_MAX];	/* fence->error of each drained fence, in park order */
	int wedged;			/* xe_device_wedged after the wait */
};

/* 1 when bsxe_xe_device() names a device. */
int bsxe_sx_present(void);
int bsxe_sx_read_info(struct bsxe_sx_info *out);
int bsxe_sx_read_uc(unsigned int gt, struct bsxe_sx_uc *out);
int bsxe_sx_read_pat(unsigned int gt, struct bsxe_sx_pat *out);
/* Fills at most cap entries in a stable order (GT, then hw engine id); *count is the number of uabi engines. */
int bsxe_sx_engines(struct bsxe_sx_engine *out, unsigned int cap, unsigned int *count);
/* XE_FORCEWAKE_ALL on every GT (on = 1) or its release (on = 0). Holding twice: -BSXE_EBUSY; releasing
 * nothing: 0. A partial acquisition is released again and fails -BSXE_EIO. */
int bsxe_sx_hold(int on);
int bsxe_sx_holding(void);
/* xe_migrate_clear(XE_MIGRATE_CLEAR_FLAG_FULL) of a new pinned system BO of `bytes` after a CPU fill with 0xa5,
 * then the CPU readback (glue-plan section 2.1 stage 4). */
int bsxe_sx_migrate_clear(unsigned int bytes, unsigned int timeout_ms, struct bsxe_sx_clear *out);
int bsxe_sx_tlb_ggtt(unsigned int gt);
/* One MI_STORE_DATA_IMM (GGTT) of `value` by engine `engine` (bsxe_sx_engines order) into a new GGTT-pinned
 * system BO, WC (wc = 1, the XE_BO_FLAG_PAGETABLE caching path, xe_bo.c:388-392) or WB (wc = 0). */
int bsxe_sx_run_store(unsigned int engine, int wc, unsigned int value, unsigned int timeout_ms, struct bsxe_sx_store *out);
/* xe_gt_idle_enable_c6 / xe_gt_idle_disable_c6 on every GT, each under XE_FW_GT (5 s hysteresis for stage R). */
int bsxe_sx_c6(int enable);
/* Runtime standby GT step on every GT under XE_FW_GT (#1041): on enter, lowers GTs without active SLPC to the
 * efficient frequency RPe (or rpn_freq if RPe is zero), enables host RC6, and programs 1.00 ms RC_IDLE_HYSTERSIS
 * (0x30D) before latching RC_CONTROL; on exit, disables RC6 and restores rp0_freq before relight. Worker thread; may
 * sleep. */
int bsxe_sx_standby_c6(int enable);
/* GT_GFX_RC6 (primary GT) or MTL_MEDIA_MC6 (media GT) through xe_guc_pc_rc6/mc6_residency. */
int bsxe_sx_residency(unsigned int gt, unsigned long long *out);
/* Never blocks (called under the display's pipe gate through the nub's "bsxeGtFreq", #100): freq[0] = actual MHz
 * of GT gt; with limits also freq[1..4] = min, max (the GuC's task state at its last query), RPe, RP0 MHz. RPe and
 * RP0 are filled with or without SLPC. 0, -ENODEV, -ERANGE, or -EAGAIN when SLPC holds no limits (GPU power level 0,
 * or a start that fell back before pc_init_freqs): min and max are then 0, as Linux's min_freq and max_freq answer
 * -EAGAIN while freq_ready is clear. */
int bsxe_sx_gt_freq(unsigned int gt, int limits, unsigned int *freq);

/* One frequency sample of a GT for debug.bigsurfxe_gt_freq (#1045): the values Linux xe's sysfs
 * device/tile0/gt<n>/freq0, throttle and gtidle directories show (xe_gt_freq.c, xe_gt_throttle.c, xe_gt_idle.c);
 * frequencies in MHz. */
struct bsxe_sx_gt_sample {
	unsigned int act;		/* act_freq: the frequency the GT runs at; 0 while it is in RC6 */
	unsigned int cur;		/* cur_freq: RPNSWREQ, the host's request (without SLPC the fixed request) */
	unsigned int rpn, rpe, rp0;	/* rpn_freq, rpe_freq (pcode's live RPe register), rp0_freq */
	unsigned int min, max;		/* min_freq, max_freq: SLPC task state at the GuC's last query; 0 with minmax_err */
	int minmax_err;			/* 0, or -EAGAIN while SLPC holds no limits (freq_ready clear) */
	unsigned int reasons;		/* throttle/status: GT0_PERF_LIMIT_REASONS (media: MTL_MEDIA_) & 0xde3 */
	unsigned int c_state;		/* gtidle idle_status: xe_guc_pc_c_status, 0 C0, 1 C6, 2 unknown */
};
/* Fills *out for GT gt. Thread context inside a uAPI gate entry (the caller keeps the device bound); may sleep:
 * cur takes XE_FW_GT as xe_guc_pc_get_cur_freq does. 0, -ENODEV, -ERANGE, or cur's -ETIMEDOUT (cur 0, the rest
 * filled). Sends no H2G. */
int bsxe_sx_gt_read(unsigned int gt, struct bsxe_sx_gt_sample *out);
/* Waits up to timeout_ms for work whose deadline passed earlier, frees what signalled, and returns how many
 * jobs are still pending (their BOs stay allocated: the GPU may still write them). out (may be NULL) gets the
 * error of each drained fence and xe_device_wedged. */
unsigned int bsxe_sx_drain(unsigned int timeout_ms, struct bsxe_sx_drain_report *out);
/* A55: one wait of at most timeout_ms (one deadline for all) on every parked fence, observing only: nothing is
 * freed (bsxe_sx_drain does that). out[i] is park slot i (cap entries at most); *count = parked fences;
 * *wedged = xe_device_wedged after the wait. Returns how many are still pending. */
unsigned int bsxe_sx_late_wait(unsigned int timeout_ms, struct bsxe_sx_late *out, unsigned int cap,
			       unsigned int *count, int *wedged);
/* glue-plan section 7.4: releases the hold, then xe_device_shutdown (E-FLR-1: the no-FLR branch: IRQ suspend and
 * a GT reset per GT). Power-message thread, worker idle. */
int bsxe_sx_quiesce(void);

#if BSXE_UAPI
/* D2 sub-stage U (profile d2 only). drm_dev_register(&xe->drm, 0):
 * the render and primary minors and their device nodes (drm_dev_alias). *nodes = the minors that got a node.
 * Worker thread, xe probed and idle, uAPI gate not yet open. */
int bsxe_sx_uapi_register(unsigned int *nodes);
/* drm_dev_unregister(&xe->drm) after the gate was revoked: minors and nodes go; opens already made keep their cdev. */
int bsxe_sx_uapi_unregister(void);
#endif

/* #109, appended: one GT's power state for debug.bigsurfxe_gpu_power.
 * Never sleeps, takes no forcewake and sends no H2G, so it never wakes the GT: registers the GT reads without
 * forcewake (0xc60, the 0x138xxx pcode mirrors), the SLPC shared page (task state at the GuC's last query) and xe's
 * cached values. The caller keeps the device alive (the service's gate with no stage running). */
struct bsxe_sx_power {
	int media;			/* the GT is the media GT */
	int slpc;			/* xe started the GuC with SLPC (skip_guc_pc clear) */
	int freq_ready;			/* pc_init_freqs completed */
	int fallback;			/* bsxe_guc_pc_fallback: 0, 1 never RUNNING, or the negative errno */
	unsigned int global_state;	/* shared page header.global_state (3 RUNNING); 0 without SLPC */
	unsigned int min_mhz, max_mhz;	/* task state min/max unslice frequency; 0 without SLPC */
	unsigned int act_mhz;		/* xe_guc_pc_get_act_freq: 0 in RC6 */
	unsigned int c_state;		/* xe_guc_pc_c_status: 0 C0, 1 C6, 2 unknown */
	unsigned int rpn_mhz, rpe_mhz, rp0_mhz;	/* cached by xe (rpe only once pc_init_freqs ran) */
	unsigned int rpe_live_mhz;	/* MTL_GT_RPE_FREQUENCY / MTL_MPE_FREQUENCY, written by pcode */
	unsigned int residency;		/* GT_GFX_RC6 or MTL_MEDIA_MC6 (1.28 us units, 32 bits) */
	unsigned int limit_reasons;	/* GT0_PERF_LIMIT_REASONS / MTL_MEDIA_PERF_LIMIT_REASONS */
};
/* 0, -ENODEV (no device), -ERANGE (no such GT). */
int bsxe_sx_power(unsigned int gt, struct bsxe_sx_power *out);

/* System PM (glue/stages/bsxe_stage_pm.c): on the service's power thread with the uAPI gate
 * drained and the stage worker idle (StageMachine::suspendBegin admitted it). Linux xe_pci_suspend/xe_pci_resume
 * with the glue's additions.
 * suspend: waitboost off, forcewake hold released, the KMS bridge parked, sleep target selected, xe_pm_suspend. On an error
 *   each step is undone in reverse (the device stays live) and the error returned. -EBUSY when already suspended.
 * resume: the bridge's framebuffer GGTT nodes rewritten, xe_pm_resume, then every GT's GuC
 *   submission checked (the vendored xe_pm_resume ignores xe_gt_resume's result), ACPI target S0. A failure declares
 *   the device wedged (ioctls answer -ECANCELED). The bridge resumes either way; the hold and the waitboost come back
 *   only on success. -EINVAL when not suspended. */
struct bsxe_sx_pm {
	int xe_rc;			/* xe_pm_suspend or xe_pm_resume */
	int guc_rc;			/* resume: -EIO when a GT's GuC submission is not enabled after xe_pm_resume */
	unsigned int guc_gts;		/* resume: GT ids (bits) whose GuC submission is enabled after xe_pm_resume */
	int fb_rc;			/* resume: bsxe_kms_fb_ggtt_restore's result */
	unsigned int fbs;		/* resume: framebuffer GGTT nodes rewritten */
	int held, boosted;		/* the hold and the waitboost were on at the suspend */
	int wedged;			/* resume: the device was declared wedged */
	int unwind_rc;			/* error restoring device state after failed suspend */
	uint64_t flips;			/* S0ix: internal flip samples recorded before reopening the KMS bridge */
};
enum bsxe_sx_sleep { BSXE_SX_AWAKE, BSXE_SX_S4, BSXE_SX_S0IX };
int bsxe_sx_suspend(enum bsxe_sx_sleep target, struct bsxe_sx_pm *out);
int bsxe_sx_resume(struct bsxe_sx_pm *out);

#ifdef __cplusplus
}
#endif
#endif
