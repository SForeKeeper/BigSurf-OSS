// SPDX-License-Identifier: MIT
/*
 * #625 / #728: a job timeout keeps a capture of the hung job, read as debug.bigsurfxe_tdr_capture (ServiceSysctl.cpp)
 * and written to the evidence spool by user space (tools/xe-hang `save`), never by the kernel.
 *
 * The model is Linux's xe_devcoredump (xe_devcoredump.c devcoredump_snapshot) on the job-timeout path of
 * guc_exec_queue_timedout_job (xe_guc_submit.c), in Linux's two phases:
 *
 *   1. bsxe_tdr_capture_begin, from bsxe_tdr_report right after xe_sched_submission_stop, where Linux takes its
 *      manual engine capture (xe_engine_snapshot_capture_for_queue) before disable_scheduling switches the context
 *      out: the GT's frequency and C-state (read before the forcewake, which would wake the GT), under
 *      XE_FORCEWAKE_ALL the engine-instance registers of xe_guc_capture.c COMMON_BASE_ENGINE_INSTANCE, the class
 *      register RCU_MODE (render/compute, xe_hpg_rc_class_regs) and FORCEWAKE_GT (xe_lp_global_regs); the queue as
 *      xe_guc_exec_queue_snapshot_capture (id, class, mask, width, refcount, scheduler timeout, timeslice, preempt
 *      timeout, state, flags, pending jobs under job_list_lock), the job as xe_sched_job_snapshot_capture
 *      (batch_addr), the LRC as xe_lrc_snapshot_capture (descriptor, ring and indirect addresses, head, both tails,
 *      seqnos, timestamps); the first 64 dwords of the context register state and up to 128 ring dwords from head
 *      to tail, both from the LRC BO's pinned kernel map; and the VMA that holds ACTHD (else the job's batch start),
 *      found under vm->snap_mutex as xe_vm_snapshot_capture walks the tree, with a reference on its BO.
 *   2. bsxe_tdr_capture_decide, from bsxe_tdr_verdict: a re-arm (check_timeout found the job within its time)
 *      drops the staging, as Linux discards its manual capture when no devcoredump follows; any other verdict
 *      queues the deferred work on system_unbound_wq (Linux xe_devcoredump_deferred_snap_work), which reads the
 *      64 batch dwords around ACTHD with xe_bo_read (it reserves the BO, so it may wait, which the TDR must not)
 *      and drops the reference.
 *
 * As Linux: no capture for a killed queue (timedout_job's !exec_queue_killed(q)), and the first capture is kept
 * until it is read and cleared (devcoredump's data file: a write frees it), here debug.bigsurfxe_tdr_capture_clear=1.
 * Later timeouts while one is kept are counted (skipped=).
 *
 * Left out of Linux's set, with the reason:
 *   - the GuC log (xe_guc_log_snapshot_capture): 1.1 MB on a release build (CRASH 8K + DEBUG 64K + CAPTURE 1M,
 *     xe_guc_log.h), over this bound, and it needs Intel's decoder; the GuC's own state is the CT pointers of the
 *     what=job-timeout line (h2g/g2h heads and tails, g2h-outstanding);
 *   - the GuC CT snapshot (xe_guc_ct_snapshot_capture): the CT buffers' contents; the line has their pointers;
 *   - GuC-side capture nodes (xe_guc_capture_get_matching_and_lock): the GuC fills them only when it resets an
 *     engine itself (an engine-reset G2H), which a TDR is not; the manual read covers the same register list;
 *   - the per-DSS steered INSTDONE registers (guc_capture_alloc_steered_lists: SAMPLER/ROW/GEOM_SVG per DSS):
 *     they say which subslice is busy, not which instruction; ACTHD and the batch around it name the instruction;
 *   - every DUMPABLE VMA's contents (xe_vm_snapshot_capture): unbounded (the client's whole marked memory); kept to
 *     the 64 dwords around ACTHD of the one VMA that holds it;
 *   - the full LRC image (xe_lrc_snapshot_capture_delayed: PPHWSP to the end of the BO, tens of KB for render): the
 *     first 64 register-state dwords hold CONTEXT_CONTROL, the ring and batch registers and the PDPs;
 *   - parallel queues' work queue (guc_exec_queue_wq_snapshot_capture) and lrc[1..]: width > 1 queues come from
 *     DRM_XE_EXEC_QUEUE_CREATE with width > 1, which neither ANV nor our plugin creates; width is recorded;
 *   - the batch BO's GEM handle: it lives in the owner's drm_file idr, which the TDR cannot hold against a
 *     concurrent close (Linux records none either); the batch is named by its GPU VA, VMA range and BO size;
 *   - a userptr VMA's contents (Linux copies them in the worker through the owner's mm): not read, where=userptr.
 *
 * #731, added to Linux's set: the owner's breadcrumb (glue/include/bsxe_tdr_crumb.h). A process names one buffer in
 * its VM with BSXE_DRM_IOCTL_TDR_CRUMB (bsxe_tdr_crumb_register: up to BSXE_CRUMB_PROCS processes, by xef->pid, the
 * process Linux's devcoredump names); phase 1 finds that address's VMA in the hung queue's VM under the same
 * snap_mutex hold as the batch and takes a reference on its BO, phase 2 reads it with the batch, and the text names
 * the slot the GPU had started (owner-batch) and the slots submitted after it (owner-queued): the owner's command
 * buffer, the last pipeline it bound, that pipeline's function name and variant key. The batch's GEM handle stays
 * out (above); the owner names the batch by its command buffer handle.
 */
#include <linux/kernel.h>
#include <linux/kref.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/workqueue.h>
#include <drm/drm_gpuvm.h>

#include "regs/xe_engine_regs.h"
#include "regs/xe_gt_regs.h"
#include "regs/xe_reg_defs.h"
#include "xe_bo.h"
#include "xe_device.h"
#include "xe_device_types.h"
#include "xe_exec_queue_types.h"
#include "xe_force_wake.h"
#include "xe_gt.h"
#include "xe_gt_idle_types.h"
#include "xe_guc_exec_queue_types.h"
#include "xe_guc_pc.h"
#include "xe_hw_engine.h"
#include "xe_lrc.h"
#include "xe_lrc_types.h"
#include "xe_map.h"
#include "xe_mmio.h"
#include "xe_sched_job.h"
#include "xe_vm.h"
#include "xe_vm_types.h"

#include "bsxe_hooks.h"
#include "bsxe_tdr_crumb.h"

/* xe_guc_submit.c:65 (file-local there); tools/tests/test_xe_tdr_capture.py checks the value against it */
#define BSXE_EXEC_QUEUE_STATE_KILLED	(1 << 7)

#define BSXE_CAP_CTX_DW		64u
#define BSXE_CAP_RING_DW	128u
#define BSXE_CAP_BATCH_DW	64u
#define BSXE_CAP_PENDING	8u
#define BSXE_CAP_VA_MASK	((1ull << 48) - 1)

enum bsxe_cap_where {
	BSXE_CAP_NONE,		/* not looked up (no VM) */
	BSXE_CAP_RING,		/* ACTHD in the LRC's ring (GGTT) */
	BSXE_CAP_BO,		/* a BO VMA holds ACTHD */
	BSXE_CAP_BO_JOB,	/* no VMA holds ACTHD; the job's batch start's VMA */
	BSXE_CAP_USERPTR,	/* a userptr VMA: not read */
	BSXE_CAP_SPARSE,	/* a NULL (sparse) VMA: nothing to read */
	BSXE_CAP_NO_VMA,	/* neither ACTHD nor the batch start is mapped */
};
static const char *const bsxe_cap_where_name[] = { "none", "ring", "bo", "bo-job-start", "userptr", "sparse",
						   "no-vma" };

/* xe_guc_capture.c COMMON_BASE_ENGINE_INSTANCE, 64-bit pairs low dword first */
static const struct {
	struct xe_reg reg;
	const char *name;
} bsxe_cap_engine_regs[] = {
	{ RING_HWSTAM(0), "hwstam" },		{ RING_HWS_PGA(0), "hws-pga" },
	{ RING_HEAD(0), "head" },		{ RING_TAIL(0), "tail" },
	{ RING_CTL(0), "ctl" },			{ RING_MI_MODE(0), "mi-mode" },
	{ RING_MODE(0), "mode" },		{ RING_ESR(0), "esr" },
	{ RING_EMR(0), "emr" },			{ RING_EIR(0), "eir" },
	{ RING_IMR(0), "imr" },			{ RING_IPEHR(0), "ipehr" },
	{ RING_INSTDONE(0), "instdone" },	{ INDIRECT_RING_STATE(0), "indirect-ring-state" },
	{ RING_ACTHD(0), "acthd-lo" },		{ RING_ACTHD_UDW(0), "acthd-hi" },
	{ RING_BBADDR(0), "bbaddr-lo" },	{ RING_BBADDR_UDW(0), "bbaddr-hi" },
	{ RING_START(0), "start-lo" },		{ RING_START_UDW(0), "start-hi" },
	{ RING_DMA_FADD(0), "dma-fadd-lo" },	{ RING_DMA_FADD_UDW(0), "dma-fadd-hi" },
	{ RING_EXECLIST_STATUS_LO(0), "execlist-status-lo" },	{ RING_EXECLIST_STATUS_HI(0), "execlist-status-hi" },
	{ RING_EXECLIST_SQ_CONTENTS_LO(0), "execlist-sq-lo" },	{ RING_EXECLIST_SQ_CONTENTS_HI(0), "execlist-sq-hi" },
};
#define BSXE_CAP_NREGS	(sizeof(bsxe_cap_engine_regs) / sizeof(bsxe_cap_engine_regs[0]))
#define BSXE_CAP_ACTHD_LO	14
#define BSXE_CAP_ACTHD_HI	15

struct bsxe_cap {
	unsigned long long seq, t_ms;
	char owner[96], engine[16], verdict[16];
	u32 gt, guc_id, cls, logical_mask, width, qstate, refcount, timeslice_us, preempt_timeout_us;
	unsigned long qflags;
	long sched_timeout;
	u32 job_seqno, job_lrc_seqno;
	u64 batch_addr;
	u32 pending_total, pending_n, pending_seqno[BSXE_CAP_PENDING], pending_signaled[BSXE_CAP_PENDING];
	u32 act_freq, cstate;
	u64 rc6;
	int fw_ok;
	u32 regs[BSXE_CAP_NREGS], rcu_mode, forcewake_gt;
	int has_rcu_mode;
	u32 ctx_desc, ring_ggtt, ring_size, indirect, head, tail_internal, tail_memory;
	s32 start_seqno, seqno;
	u32 ctx_ts, job_ts;
	u32 ctx[BSXE_CAP_CTX_DW];
	u32 ring_words, ring_pending_words, ring[BSXE_CAP_RING_DW];
	enum bsxe_cap_where where;
	u64 acthd, vma_start, vma_size, bo_size, win_addr, win_bo_offset;
	u32 win_words;
	int read_rc;
	u32 batch[BSXE_CAP_BATCH_DW];
	/* #731: the owner's breadcrumb; crumb_where BSXE_CAP_NONE when the owner registered none */
	u64 crumb_addr, crumb_bo_offset;
	enum bsxe_cap_where crumb_where;
	int crumb_rc;
	struct bsxe_tdr_crumb crumb;
	struct xe_bo *crumb_bo;		/* phase 2's reference */
	struct xe_bo *bo;		/* phase 2's reference */
	const struct xe_exec_queue *owner_q;
};

/* 0 empty, 1 staging (phase 1 done, verdict pending), 2 reading (phase 2 queued to keep it), 3 discarding
 * (phase 2 queued to drop it), 4 complete */
enum { BSXE_CAP_EMPTY, BSXE_CAP_STAGING, BSXE_CAP_READING, BSXE_CAP_DISCARDING, BSXE_CAP_COMPLETE };
static struct bsxe_cap bsxe_cap;
static int bsxe_cap_state;
static unsigned long long bsxe_cap_seq, bsxe_cap_skipped;
static struct work_struct bsxe_cap_work;

/* #731: the processes' breadcrumb addresses, by pid; a new process takes an empty entry, else the oldest */
#define BSXE_CRUMB_PROCS	16u
static struct {
	int pid;
	u64 addr;
	unsigned long long stamp;
} bsxe_crumb_procs[BSXE_CRUMB_PROCS];
static unsigned long long bsxe_crumb_stamp;
static DEFINE_SPINLOCK(bsxe_crumb_lock);

static int bsxe_crumb_set(int pid, const struct bsxe_tdr_crumb_register *arg)
{
	u32 i, pick = BSXE_CRUMB_PROCS;

	if (arg->flags || arg->size != sizeof(struct bsxe_tdr_crumb) || (arg->address & 7) ||
	    arg->address > BSXE_CAP_VA_MASK - sizeof(struct bsxe_tdr_crumb))
		return EINVAL;
	if (pid <= 0)
		return ENOENT;
	spin_lock(&bsxe_crumb_lock);
	for (i = 0; i < BSXE_CRUMB_PROCS; i++)
		if (bsxe_crumb_procs[i].pid == pid)
			pick = i;
	if (pick == BSXE_CRUMB_PROCS && arg->address) {
		pick = 0;
		for (i = 0; i < BSXE_CRUMB_PROCS; i++) {
			if (!bsxe_crumb_procs[i].pid) {
				pick = i;
				break;
			}
			if (bsxe_crumb_procs[i].stamp < bsxe_crumb_procs[pick].stamp)
				pick = i;
		}
	}
	if (pick < BSXE_CRUMB_PROCS) {
		bsxe_crumb_procs[pick].pid = arg->address ? pid : 0;
		bsxe_crumb_procs[pick].addr = arg->address;
		bsxe_crumb_procs[pick].stamp = ++bsxe_crumb_stamp;
	}
	spin_unlock(&bsxe_crumb_lock);
	return 0;
}

/* BSXE_DRM_IOCTL_TDR_CRUMB on any of the process's DRM files: the process is the file's owner (bsxe_file_owner) */
int bsxe_tdr_crumb_register(struct drm_file *file, const struct bsxe_tdr_crumb_register *arg)
{
	const struct xe_file *xef = file ? to_xe_file(file) : NULL;

	return bsxe_crumb_set(xef ? (int)xef->pid : 0, arg);
}

static u64 bsxe_crumb_lookup(int pid)
{
	u64 addr = 0;
	u32 i;

	if (pid <= 0)
		return 0;
	spin_lock(&bsxe_crumb_lock);
	for (i = 0; i < BSXE_CRUMB_PROCS; i++)
		if (bsxe_crumb_procs[i].pid == pid)
			addr = bsxe_crumb_procs[i].addr;
	spin_unlock(&bsxe_crumb_lock);
	return addr;
}

/* the breadcrumb's VMA: a BO VMA that holds all of it */
static enum bsxe_cap_where bsxe_cap_crumb_vma(struct xe_vm *vm, struct bsxe_cap *c)
{
	const u64 size = sizeof(struct bsxe_tdr_crumb);
	struct drm_gpuva *gpuva;
	struct xe_vma *vma;
	struct xe_bo *bo;
	u64 start;

	if (c->crumb_addr >= vm->size)
		return BSXE_CAP_NO_VMA;
	gpuva = drm_gpuva_find_first(&vm->gpuvm, c->crumb_addr, size);
	if (!gpuva)
		return BSXE_CAP_NO_VMA;
	vma = gpuva_to_vma(gpuva);
	start = xe_vma_start(vma);
	if (xe_vma_is_null(vma))
		return BSXE_CAP_SPARSE;
	if (xe_vma_is_userptr(vma))
		return BSXE_CAP_USERPTR;
	bo = xe_vma_bo(vma);
	if (!bo || c->crumb_addr < start || c->crumb_addr + size > start + xe_vma_size(vma))
		return BSXE_CAP_NO_VMA;
	c->crumb_bo_offset = c->crumb_addr - start + xe_vma_bo_offset(vma);
	c->crumb_bo = xe_bo_get(bo);
	return BSXE_CAP_BO;
}

static void bsxe_cap_ring_copy(struct xe_device *xe, struct xe_lrc *lrc, u32 from, u32 words, u32 *dst)
{
	u32 size = lrc->ring.size, first;

	from &= size - 1;
	first = min_t(u32, words, (size - from) / 4);
	/* the ring is at offset 0 of the LRC BO (xe_lrc.c __xe_lrc_ring_offset), pinned and mapped at creation */
	xe_map_memcpy_from(xe, dst, &lrc->bo->vmap, from, first * 4);
	if (first < words)
		xe_map_memcpy_from(xe, dst + first, &lrc->bo->vmap, 0, (words - first) * 4);
}

/* The VMA at addr: 0 and the window set up (bo referenced for phase 2), or the where of what was found. */
static enum bsxe_cap_where bsxe_cap_vma(struct xe_vm *vm, u64 addr, struct bsxe_cap *c)
{
	struct drm_gpuva *gpuva;
	struct xe_vma *vma;
	struct xe_bo *bo;
	u64 start, end, win;

	if (addr >= vm->size)
		return BSXE_CAP_NO_VMA;
	gpuva = drm_gpuva_find_first(&vm->gpuvm, addr, 4);
	if (!gpuva)
		return BSXE_CAP_NO_VMA;
	vma = gpuva_to_vma(gpuva);
	start = xe_vma_start(vma);
	end = start + xe_vma_size(vma);
	c->vma_start = start;
	c->vma_size = end - start;
	if (xe_vma_is_null(vma))
		return BSXE_CAP_SPARSE;
	if (xe_vma_is_userptr(vma))
		return BSXE_CAP_USERPTR;
	bo = xe_vma_bo(vma);
	if (!bo)
		return BSXE_CAP_NO_VMA;
	/* 64 dwords, ACTHD the 33rd, inside the VMA */
	win = addr & ~3ull;
	win = win - start >= BSXE_CAP_BATCH_DW / 2 * 4 ? win - BSXE_CAP_BATCH_DW / 2 * 4 : start;
	if (end - start < BSXE_CAP_BATCH_DW * 4)
		win = start;
	else if (win + BSXE_CAP_BATCH_DW * 4 > end)
		win = end - BSXE_CAP_BATCH_DW * 4;
	c->win_addr = win;
	c->win_words = (u32)(min_t(u64, end - win, BSXE_CAP_BATCH_DW * 4) / 4);
	c->win_bo_offset = win - start + xe_vma_bo_offset(vma);
	c->bo_size = bo->size;
	c->bo = xe_bo_get(bo);
	return BSXE_CAP_BO;
}

void bsxe_tdr_capture_begin(struct xe_exec_queue *q, struct xe_sched_job *job, const char *owner)
{
	struct xe_gt *gt = q->gt;
	struct xe_device *xe = gt_to_xe(gt);
	struct xe_hw_engine *hwe = q->hwe;
	struct xe_lrc *lrc = q->lrc[0];
	struct xe_gpu_scheduler *sched = &q->guc->sched;
	struct xe_sched_job *it;
	struct bsxe_cap *c = &bsxe_cap;
	unsigned int fw_ref;
	u32 ring_ggtt, i;
	int expect = BSXE_CAP_EMPTY;

	if (atomic_read(&q->guc->state) & BSXE_EXEC_QUEUE_STATE_KILLED)
		return;
	if (!__atomic_compare_exchange_n(&bsxe_cap_state, &expect, BSXE_CAP_STAGING, 0, __ATOMIC_ACQ_REL,
					 __ATOMIC_ACQUIRE)) {
		__atomic_fetch_add(&bsxe_cap_skipped, 1, __ATOMIC_RELAXED);
		return;
	}
	memset(c, 0, sizeof(*c));
	c->owner_q = q;
	c->t_ms = bsxe_log_now_ms();
	strscpy(c->owner, owner, sizeof(c->owner));
	strscpy(c->engine, hwe->name, sizeof(c->engine));
	c->gt = gt->info.id;
	c->guc_id = q->guc->id;
	c->cls = q->class;
	c->logical_mask = q->logical_mask;
	c->width = q->width;
	c->refcount = kref_read(&q->refcount);
	c->sched_timeout = sched->base.timeout;
	c->timeslice_us = q->sched_props.timeslice_us;
	c->preempt_timeout_us = q->sched_props.preempt_timeout_us;
	c->qstate = (u32)atomic_read(&q->guc->state);
	c->qflags = q->flags;
	c->job_seqno = xe_sched_job_seqno(job);
	c->job_lrc_seqno = xe_sched_job_lrc_seqno(job);
	c->batch_addr = job->ptrs[0].batch_addr;

	spin_lock(&sched->base.job_list_lock);
	list_for_each_entry(it, &sched->base.pending_list, drm.list) {
		if (c->pending_n < BSXE_CAP_PENDING) {
			c->pending_seqno[c->pending_n] = xe_sched_job_seqno(it);
			c->pending_signaled[c->pending_n] = test_bit(DMA_FENCE_FLAG_SIGNALED_BIT, &it->fence->flags);
			c->pending_n++;
		}
		c->pending_total++;
	}
	spin_unlock(&sched->base.job_list_lock);

	/* before the forcewake: with it held the GT reads C0 */
	c->act_freq = xe_guc_pc_get_act_freq(&gt->uc.guc.pc);
	c->cstate = xe_guc_pc_c_status(&gt->uc.guc.pc);
	c->rc6 = xe_guc_pc_rc6_residency(&gt->uc.guc.pc);

	/* keep going if the forcewake fails, as devcoredump_snapshot */
	fw_ref = xe_force_wake_get(gt_to_fw(gt), XE_FORCEWAKE_ALL);
	c->fw_ok = xe_force_wake_ref_has_domain(fw_ref, XE_FORCEWAKE_ALL);
	for (i = 0; i < BSXE_CAP_NREGS; i++)
		c->regs[i] = xe_hw_engine_mmio_read32(hwe, bsxe_cap_engine_regs[i].reg);
	if (hwe->class == XE_ENGINE_CLASS_RENDER || hwe->class == XE_ENGINE_CLASS_COMPUTE) {
		c->rcu_mode = xe_mmio_read32(&gt->mmio, RCU_MODE);
		c->has_rcu_mode = 1;
	}
	c->forcewake_gt = xe_mmio_read32(&gt->mmio, FORCEWAKE_GT);
	xe_force_wake_put(gt_to_fw(gt), fw_ref);

	c->ctx_desc = xe_lrc_ggtt_addr(lrc);
	ring_ggtt = xe_bo_ggtt_addr(lrc->bo);	/* __xe_lrc_ring_ggtt_addr: ring offset 0 */
	c->ring_ggtt = ring_ggtt;
	c->ring_size = lrc->ring.size;
	c->indirect = xe_lrc_indirect_ring_ggtt_addr(lrc);
	c->head = xe_lrc_ring_head(lrc);
	c->tail_internal = lrc->ring.tail;
	c->tail_memory = xe_lrc_ring_tail(lrc);
	c->start_seqno = xe_lrc_start_seqno(lrc);
	c->seqno = xe_lrc_seqno(lrc);
	c->ctx_ts = xe_lrc_ctx_timestamp(lrc);
	c->job_ts = xe_lrc_ctx_job_timestamp(lrc);
	for (i = 0; i < BSXE_CAP_CTX_DW; i++)
		c->ctx[i] = xe_lrc_read_ctx_reg(lrc, (int)i);
	c->ring_pending_words = ((c->tail_internal - c->head) & (c->ring_size - 1)) / 4;
	c->ring_words = min_t(u32, c->ring_pending_words, BSXE_CAP_RING_DW);
	if (c->ring_words)
		bsxe_cap_ring_copy(xe, lrc, c->head, c->ring_words, c->ring);

	c->acthd = (((u64)c->regs[BSXE_CAP_ACTHD_HI] << 32) | c->regs[BSXE_CAP_ACTHD_LO]) & BSXE_CAP_VA_MASK & ~3ull;
	if (c->acthd >= ring_ggtt && c->acthd < (u64)ring_ggtt + c->ring_size) {
		u32 off = (u32)(c->acthd - ring_ggtt);
		u32 from = (off - BSXE_CAP_BATCH_DW / 2 * 4) & (c->ring_size - 1);

		c->where = BSXE_CAP_RING;
		c->win_addr = (u64)ring_ggtt + from;
		c->win_words = BSXE_CAP_BATCH_DW;
		bsxe_cap_ring_copy(xe, lrc, from, BSXE_CAP_BATCH_DW, c->batch);
	} else if (q->vm) {
		mutex_lock(&q->vm->snap_mutex);
		c->where = bsxe_cap_vma(q->vm, c->acthd, c);
		if (c->where == BSXE_CAP_NO_VMA && c->batch_addr &&
		    bsxe_cap_vma(q->vm, c->batch_addr, c) == BSXE_CAP_BO) {
			/* the window starts at the batch's first dword */
			c->win_bo_offset -= c->win_addr - max_t(u64, c->batch_addr & ~3ull, c->vma_start);
			c->win_addr = max_t(u64, c->batch_addr & ~3ull, c->vma_start);
			c->win_words = (u32)min_t(u64, (c->vma_start + c->vma_size - c->win_addr) / 4, BSXE_CAP_BATCH_DW);
			c->where = BSXE_CAP_BO_JOB;
		}
		mutex_unlock(&q->vm->snap_mutex);
	}
	if (q->vm && q->vm->xef)
		c->crumb_addr = bsxe_crumb_lookup((int)q->vm->xef->pid);
	if (c->crumb_addr) {
		mutex_lock(&q->vm->snap_mutex);
		c->crumb_where = bsxe_cap_crumb_vma(q->vm, c);
		mutex_unlock(&q->vm->snap_mutex);
	}
}

static void bsxe_cap_work_fn(struct work_struct *w)
{
	struct bsxe_cap *c = &bsxe_cap;
	struct xe_bo *bo = c->bo, *crumb_bo = c->crumb_bo;
	int keep = __atomic_load_n(&bsxe_cap_state, __ATOMIC_ACQUIRE) == BSXE_CAP_READING;

	(void)w;
	if (keep && bo)
		c->read_rc = xe_bo_read(bo, c->win_bo_offset, c->batch, (int)(c->win_words * 4));
	if (keep && crumb_bo)
		c->crumb_rc = xe_bo_read(crumb_bo, c->crumb_bo_offset, &c->crumb, (int)sizeof(c->crumb));
	c->bo = NULL;
	c->crumb_bo = NULL;
	if (bo)
		xe_bo_put(bo);
	if (crumb_bo)
		xe_bo_put(crumb_bo);
	if (keep)
		c->seq = __atomic_add_fetch(&bsxe_cap_seq, 1, __ATOMIC_RELAXED);
	__atomic_store_n(&bsxe_cap_state, keep ? BSXE_CAP_COMPLETE : BSXE_CAP_EMPTY, __ATOMIC_RELEASE);
}

void bsxe_tdr_capture_decide(struct xe_exec_queue *q, const char *verdict)
{
	struct bsxe_cap *c = &bsxe_cap;
	int keep = strcmp(verdict, "rearm") != 0;

	if (__atomic_load_n(&bsxe_cap_state, __ATOMIC_ACQUIRE) != BSXE_CAP_STAGING || c->owner_q != q)
		return;
	strscpy(c->verdict, verdict, sizeof(c->verdict));
	c->owner_q = NULL;
	if (!c->bo && !c->crumb_bo) {
		/* nothing to read: ring windows were copied in phase 1 */
		if (keep)
			c->seq = __atomic_add_fetch(&bsxe_cap_seq, 1, __ATOMIC_RELAXED);
		__atomic_store_n(&bsxe_cap_state, keep ? BSXE_CAP_COMPLETE : BSXE_CAP_EMPTY, __ATOMIC_RELEASE);
		return;
	}
	__atomic_store_n(&bsxe_cap_state, keep ? BSXE_CAP_READING : BSXE_CAP_DISCARDING, __ATOMIC_RELEASE);
	INIT_WORK(&bsxe_cap_work, bsxe_cap_work_fn);
	queue_work(system_unbound_wq, &bsxe_cap_work);
}

/* debug.bigsurfxe_tdr_capture_clear=1: frees a complete capture for the next timeout (devcoredump's write). */
int bsxe_tdr_capture_clear(void)
{
	int expect = BSXE_CAP_COMPLETE;

	return __atomic_compare_exchange_n(&bsxe_cap_state, &expect, BSXE_CAP_EMPTY, 0, __ATOMIC_ACQ_REL,
					   __ATOMIC_ACQUIRE) ? 0 : -1;
}

/* snprintf at *len; past the end *len becomes n and later puts do nothing */
#define BSXE_CAP_PUT(buf, n, len, ...)								\
	do {											\
		if (*(len) < (n)) {								\
			int r_ = snprintf((buf) + *(len), (n) - *(len), __VA_ARGS__);		\
			*(len) = r_ < 0 || (size_t)r_ >= (n) - *(len) ? (n) : *(len) + (size_t)r_;	\
		}										\
	} while (0)

static void bsxe_cap_words(char *buf, size_t n, size_t *len, const char *tag, const u32 *w, u32 count)
{
	u32 i;

	BSXE_CAP_PUT(buf, n, len, "%s", tag);
	for (i = 0; i < count; i++)
		BSXE_CAP_PUT(buf, n, len, "%s%08x", i % 8 ? " " : (i ? "\n  " : " "), w[i]);
	BSXE_CAP_PUT(buf, n, len, "\n");
}

static void bsxe_cap_crumb_slot(const struct bsxe_tdr_crumb_slot *s, const char *tag, char *buf, size_t n,
				size_t *len)
{
	static const char *const kind[] = { "none", "render", "compute" };
	char fn[BSXE_TDR_CRUMB_NAME];
	u32 i;

	/* the owner wrote these bytes: one token, printable, no '=' */
	for (i = 0; i + 1 < sizeof(fn) && s->function[i]; i++)
		fn[i] = s->function[i] > ' ' && s->function[i] < 0x7f && s->function[i] != '=' ? s->function[i] : '_';
	fn[i] = '\0';
	BSXE_CAP_PUT(buf, n, len, "%s seq=%u cmdbuf=0x%llx kind=%s pipeline=0x%llx variant-key=%ux%ux%u function=%s\n",
		     tag, s->seq, (unsigned long long)s->cmdbuf, s->kind < 3 ? kind[s->kind] : "unknown",
		     (unsigned long long)s->pipeline, s->variant[0], s->variant[1], s->variant[2], i ? fn : "-");
}

/* #731: "owner-crumb" and the owner's started and queued command buffers */
static void bsxe_cap_crumb_text(const struct bsxe_cap *c, char *buf, size_t n, size_t *len)
{
	const struct bsxe_tdr_crumb *k = &c->crumb;
	u32 i, shown = 0;

	if (!c->crumb_addr) {
		BSXE_CAP_PUT(buf, n, len, "owner-crumb none\n");
		return;
	}
	BSXE_CAP_PUT(buf, n, len, "owner-crumb addr=0x%llx where=%s", (unsigned long long)c->crumb_addr,
		     bsxe_cap_where_name[c->crumb_where]);
	if (c->crumb_where != BSXE_CAP_BO) {
		BSXE_CAP_PUT(buf, n, len, "\n");
		return;
	}
	BSXE_CAP_PUT(buf, n, len, " read=%d", c->crumb_rc);
	if (c->crumb_rc || k->magic != BSXE_TDR_CRUMB_MAGIC || k->version != BSXE_TDR_CRUMB_VERSION) {
		BSXE_CAP_PUT(buf, n, len, " magic=0x%x version=%u\n", c->crumb_rc ? 0 : k->magic,
			     c->crumb_rc ? 0 : k->version);
		return;
	}
	BSXE_CAP_PUT(buf, n, len, " started=%u submitted=%u\n", k->started, k->submitted);
	if (k->started && k->slot[k->started % BSXE_TDR_CRUMB_SLOTS].seq == k->started)
		bsxe_cap_crumb_slot(&k->slot[k->started % BSXE_TDR_CRUMB_SLOTS], "owner-batch", buf, n, len);
	else
		BSXE_CAP_PUT(buf, n, len, "owner-batch none\n");
	/* what the owner had queued behind it: at most 4, each still in its slot */
	for (i = 1; i < BSXE_TDR_CRUMB_SLOTS && i <= k->submitted - k->started && shown < 4; i++) {
		const u32 seq = k->started + i;
		const struct bsxe_tdr_crumb_slot *s = &k->slot[seq % BSXE_TDR_CRUMB_SLOTS];

		if (s->seq != seq)
			continue;
		bsxe_cap_crumb_slot(s, "owner-queued", buf, n, len);
		shown++;
	}
}

/* debug.bigsurfxe_tdr_capture: the kept capture as text, "" when there is none; -1 when buf is too small. */
int bsxe_tdr_capture_copy(char *buf, size_t n)
{
	const struct bsxe_cap *c = &bsxe_cap;
	size_t len = 0;
	u32 i;

	if (n == 0)
		return -1;
	buf[0] = '\0';
	if (__atomic_load_n(&bsxe_cap_state, __ATOMIC_ACQUIRE) != BSXE_CAP_COMPLETE)
		return 0;
	BSXE_CAP_PUT(buf, n, &len, "tdr-capture seq=%llu t-ms=%llu skipped=%llu verdict=%s gt=%u engine=%s guc-id=%u %s\n",
		     c->seq, c->t_ms, __atomic_load_n(&bsxe_cap_skipped, __ATOMIC_RELAXED), c->verdict, c->gt, c->engine,
		     c->guc_id, c->owner);
	BSXE_CAP_PUT(buf, n, &len, "queue class=%u logical-mask=0x%x width=%u refcount=%u flags=0x%lx state=0x%x "
		     "sched-timeout=%ld timeslice-us=%u preempt-timeout-us=%u pending=%u\n", c->cls, c->logical_mask,
		     c->width, c->refcount, c->qflags, c->qstate, c->sched_timeout, c->timeslice_us,
		     c->preempt_timeout_us, c->pending_total);
	BSXE_CAP_PUT(buf, n, &len, "pending");
	for (i = 0; i < c->pending_n; i++)
		BSXE_CAP_PUT(buf, n, &len, " %u:%s", c->pending_seqno[i], c->pending_signaled[i] ? "signaled" : "open");
	BSXE_CAP_PUT(buf, n, &len, "\njob seqno=%u lrc-seqno=%u batch-addr=0x%llx\n", c->job_seqno, c->job_lrc_seqno,
		     (unsigned long long)c->batch_addr);
	BSXE_CAP_PUT(buf, n, &len, "gt act-freq-mhz=%u c-state=%s rc6-residency=%llu\n", c->act_freq,
		     c->cstate == GT_IDLE_C0 ? "c0" : c->cstate == GT_IDLE_C6 ? "c6" : "unknown",
		     (unsigned long long)c->rc6);
	BSXE_CAP_PUT(buf, n, &len, "engine fw=%d", c->fw_ok);
	for (i = 0; i < BSXE_CAP_NREGS; i++)
		BSXE_CAP_PUT(buf, n, &len, " %s=0x%x", bsxe_cap_engine_regs[i].name, c->regs[i]);
	if (c->has_rcu_mode)
		BSXE_CAP_PUT(buf, n, &len, " rcu-mode=0x%x", c->rcu_mode);
	BSXE_CAP_PUT(buf, n, &len, " forcewake-gt=0x%x\n", c->forcewake_gt);
	BSXE_CAP_PUT(buf, n, &len, "lrc context-desc=0x%x ring-addr=0x%x ring-size=0x%x indirect=0x%x head=0x%x "
		     "tail-internal=0x%x tail-memory=0x%x start-seqno=%d seqno=%d ctx-ts=0x%x job-ts=0x%x\n",
		     c->ctx_desc, c->ring_ggtt, c->ring_size, c->indirect, c->head, c->tail_internal, c->tail_memory,
		     c->start_seqno, c->seqno, c->ctx_ts, c->job_ts);
	bsxe_cap_words(buf, n, &len, "ctx-regs", c->ctx, BSXE_CAP_CTX_DW);
	BSXE_CAP_PUT(buf, n, &len, "ring from=0x%x words=%u of=%u", c->head, c->ring_words, c->ring_pending_words);
	bsxe_cap_words(buf, n, &len, "", c->ring, c->ring_words);
	BSXE_CAP_PUT(buf, n, &len, "batch where=%s acthd=0x%llx", bsxe_cap_where_name[c->where],
		     (unsigned long long)c->acthd);
	if (c->where == BSXE_CAP_BO || c->where == BSXE_CAP_BO_JOB || c->where == BSXE_CAP_USERPTR ||
	    c->where == BSXE_CAP_SPARSE)
		BSXE_CAP_PUT(buf, n, &len, " vma=0x%llx+0x%llx", (unsigned long long)c->vma_start,
			     (unsigned long long)c->vma_size);
	if (c->where == BSXE_CAP_BO || c->where == BSXE_CAP_BO_JOB)
		BSXE_CAP_PUT(buf, n, &len, " bo-size=0x%llx bo-offset=0x%llx read=%d", (unsigned long long)c->bo_size,
			     (unsigned long long)c->win_bo_offset, c->read_rc);
	if (c->where == BSXE_CAP_RING || ((c->where == BSXE_CAP_BO || c->where == BSXE_CAP_BO_JOB) && !c->read_rc)) {
		BSXE_CAP_PUT(buf, n, &len, " from=0x%llx words=%u", (unsigned long long)c->win_addr, c->win_words);
		bsxe_cap_words(buf, n, &len, "", c->batch, c->win_words);
	} else {
		BSXE_CAP_PUT(buf, n, &len, "\n");
	}
	bsxe_cap_crumb_text(c, buf, n, &len);
	return len >= n ? -1 : (int)len;
}
