// SPDX-License-Identifier: MIT
/*
 * #100: one ring line per TDR invocation (fork edit E-D2-TDR, xe_guc_submit.c
 * guc_exec_queue_timedout_job, after the scheduler is stopped and before xe decides anything), so a job timeout
 * says by itself which of the hang's candidates it was:
 *
 *   - the job ran and finished but its fence never signalled (a lost user interrupt): hw-seqno >= lrc-seqno;
 *   - the job never started (GuC did not schedule the context): started=0, start-seqno < lrc-seqno;
 *   - the job is on the engine and the engine is stuck: started=1, head != tail, ACTHD inside the ring or a
 *     batch, ctx-ts - job-ts the time the context ran;
 *   - the GuC stopped answering: g2h-outstanding > 0, the GuC's H2G head behind our tail (h2g-desc-head vs
 *     h2g-tail), or G2H the GuC wrote and nobody read (g2h-desc-tail vs g2h-head);
 *   - interrupts stopped arriving: irq-total compared with the previous line or report.
 *
 * Plus the display's DC state (DC_STATE_EN) and the DMC's DC3->DC5 entry count when xe display is probed, to put
 * the hang next to the display power transitions (#100: two-head display off/on). Everything here is register
 * and memory reads; the line is written once per TDR, which xe runs at most once per job_timeout_ms per queue.
 *
 * #105 N4: the line names the queue's owner, pid= and comm= (Linux's xef->pid and xef->process_name, which
 * bsxe_file_owner fills once per DRM file open from the opening BSD process), the queue's id in its file (eq-id,
 * the DRM_XE_EXEC_QUEUE_CREATE id; none for a kernel queue or one already destroyed), the jobs armed on it so far
 * (jobs) and the timed-out job's number among them (job-nr). The TDR's decision follows as a second line,
 * what=job-timeout-verdict (bsxe_tdr_verdict), written where xe_guc_submit.c takes it. file-tid is drm_file.pid,
 * on this port the low 31 bits of the XNU thread id of the thread that opened the file.
 *
 * #677 (runW: one queue's TDR re-ran every ~25 us for minutes and its two lines overwrote the ring): both lines
 * pass a limiter with Linux's printk defaults (DEFAULT_RATELIMIT_INTERVAL 5 s, DEFAULT_RATELIMIT_BURST 10, as
 * xe_gt_*_ratelimited); the first line after a window that dropped lines carries suppressed=<n>. The first
 * what=job-timeout line of the boot is also kept, with its t-ms, outside the ring: debug.bigsurfxe_first_tdr
 * (bsxe_tdr_first_copy), so the first timeout's state survives a flood of the ring. t-ms is the v1 log's t_ms
 * clock (bsxe_log_now_ms), not jiffies, which start at stage 1 (nmx_kernel_init, after the framebuffer is up):
 * runZ3's first TDR, jiffies 478012, ran after the quarantine at t_ms 510881 (BigSurfXeUapi, last published by
 * the quarantine, still read job-timeouts 0, and the counter is taken before this line is written).
 */
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/xarray.h>
#include <sys/proc.h>

#include "abi/guc_communication_ctb_abi.h"
#include "regs/xe_engine_regs.h"
#include "regs/xe_reg_defs.h"
#include "xe_device.h"
#include "xe_device_types.h"
#include "xe_exec_queue_types.h"
#include "xe_force_wake.h"
#include "xe_gt.h"
#include "xe_guc_exec_queue_types.h"
#include "xe_hw_engine.h"
#include "xe_hw_fence.h"
#include "xe_lrc.h"
#include "xe_map.h"
#include "xe_mmio.h"
#include "xe_sched_job.h"
#include "xe_vm_types.h"

#include "bsxe_hooks.h"

int bsxe_irq_counters(unsigned long long *delivered, unsigned *vectors);	/* glue/xnu/platform/bsxe_pci.cpp */
/* #625/#728 glue/xe/bsxe_tdr_capture.c: Linux's devcoredump capture, phase 1 here, kept or dropped by the verdict */
void bsxe_tdr_capture_begin(struct xe_exec_queue *q, struct xe_sched_job *job, const char *owner);
void bsxe_tdr_capture_decide(struct xe_exec_queue *q, const char *verdict);

#define BSXE_DC_STATE_EN	XE_REG(0x45504)		/* intel_display_regs DC_STATE_EN */
#define BSXE_DMC_DC5_COUNT	XE_REG(0x134154)	/* DG1_DMC_DEBUG_DC5_COUNT (display ver >= 14, intel_dmc.c) */

/* Linux lib/ratelimit.c ___ratelimit with the printk defaults.
 * TDRs of different GTs run on different threads: a race only miscounts a diagnostic line. */
#define BSXE_TDR_RL_INTERVAL_MS	5000u
#define BSXE_TDR_RL_BURST	10u
struct bsxe_tdr_rl {
	unsigned long begin;
	unsigned int printed;
	unsigned int missed;
};
static struct bsxe_tdr_rl bsxe_tdr_rl_report, bsxe_tdr_rl_verdict;

/* 1: print, with *missed the lines dropped since the last printed one (0 when none); 0: drop. */
static int bsxe_tdr_rl_pass(struct bsxe_tdr_rl *rl, unsigned int *missed)
{
	unsigned long now = jiffies;

	*missed = 0;
	if (rl->begin == 0 || now - rl->begin >= msecs_to_jiffies(BSXE_TDR_RL_INTERVAL_MS)) {
		rl->begin = now ? now : 1;
		rl->printed = 0;
	}
	if (rl->printed >= BSXE_TDR_RL_BURST) {
		rl->missed++;
		return 0;
	}
	rl->printed++;
	*missed = rl->missed;
	rl->missed = 0;
	return 1;
}

static char bsxe_tdr_first[720];
static int bsxe_tdr_first_state;	/* 0 empty, 1 being written, 2 complete */

/* debug.bigsurfxe_first_tdr: the boot's first what=job-timeout pairs and t-ms, or "" when no TDR ran yet. */
int bsxe_tdr_first_copy(char *buf, size_t n)
{
	if (n == 0)
		return -1;
	buf[0] = '\0';
	if (__atomic_load_n(&bsxe_tdr_first_state, __ATOMIC_ACQUIRE) == 2)
		strscpy(buf, bsxe_tdr_first, n);
	return (int)strlen(buf);
}

/* E-NM-3, xe_file_open in the opener's thread (devfs open or BigSurfXeAccel::newUserClient, both on the caller):
 * Linux's get_pid_task(file->pid) fills these; drm-kmod's file->pid is a thread id here, so they come from the
 * shim's record of the current BSD process (proc_pid/proc_name, nmx_kernel.c nmx_proc_for). */
void bsxe_file_owner(struct xe_file *xef)
{
	struct proc *p = curproc;

	xef->pid = p->p_pid;
	xef->process_name = kstrdup(p->p_comm, GFP_KERNEL);
}

/* "pid=.. comm=.. eq-id=.. jobs=.. job-nr=..": a ring value has no blank or '=', so those in comm become '_'. */
static void bsxe_tdr_owner(struct xe_exec_queue *q, struct xe_sched_job *job, char *buf, size_t n)
{
	struct xe_file *xef = q->vm ? q->vm->xef : NULL;
	struct xe_exec_queue *eq;
	unsigned long idx;
	char comm[MAXCOMLEN + 1] = "none", id[24] = "none";
	u32 jobs = q->lrc[0]->fence_ctx.next_seqno - (u32)XE_FENCE_INITIAL_SEQNO;
	size_t i;
	int len;

	if (xef && xef->process_name) {
		strscpy(comm, xef->process_name, sizeof(comm));
		for (i = 0; comm[i]; i++)
			if ((unsigned char)comm[i] <= ' ' || comm[i] == '=' || comm[i] == 0x7f)
				comm[i] = '_';
	}
	if (xef) {
		xa_for_each(&xef->exec_queue.xa, idx, eq)
			if (eq == q) {
				snprintf(id, sizeof(id), "%lu", idx);
				break;
			}
	}
	len = snprintf(buf, n, "pid=%d comm=%s eq-id=%s jobs=%u", xef ? xef->pid : -1, comm, id, jobs);
	if (job && len > 0 && (size_t)len < n)
		snprintf(buf + len, n - (size_t)len, " job-nr=%u", xe_sched_job_lrc_seqno(job) - (u32)XE_FENCE_INITIAL_SEQNO + 1);
}

void bsxe_tdr_report(struct xe_exec_queue *q, struct xe_sched_job *job)
{
	struct xe_gt *gt = q->gt;
	struct xe_device *xe = gt_to_xe(gt);
	struct xe_guc_ct *ct = &gt->uc.guc.ct;
	struct xe_lrc *lrc = q->lrc[0];
	struct xe_hw_engine *hwe = q->hwe;
	u32 rhead = 0, rtail = 0, acthd = 0, eir = 0, mode = 0, dc = 0, dc5 = 0;
	u32 h2g_desc_head = 0, g2h_desc_tail = 0;
	unsigned long long irqs = 0;
	unsigned int vectors = 0, fw_ref;
	int fw_ok = 0, file_tid = -1;
	unsigned int missed;
	char owner[96], pairs[680];

	fw_ref = xe_force_wake_get(gt_to_fw(gt), hwe->domain);
	if (xe_force_wake_ref_has_domain(fw_ref, hwe->domain)) {
		fw_ok = 1;
		rhead = xe_hw_engine_mmio_read32(hwe, RING_HEAD(0));
		rtail = xe_hw_engine_mmio_read32(hwe, RING_TAIL(0));
		acthd = xe_hw_engine_mmio_read32(hwe, RING_ACTHD(0));
		eir = xe_hw_engine_mmio_read32(hwe, RING_EIR(0));
		mode = xe_hw_engine_mmio_read32(hwe, RING_MI_MODE(0));
	}
	xe_force_wake_put(gt_to_fw(gt), fw_ref);

	if (xe->info.probe_display) {
		dc = xe_mmio_read32(xe_root_tile_mmio(xe), BSXE_DC_STATE_EN);
		dc5 = xe_mmio_read32(xe_root_tile_mmio(xe), BSXE_DMC_DC5_COUNT);
	}
	if (ct->state == XE_GUC_CT_STATE_ENABLED) {
		h2g_desc_head = xe_map_rd_field(xe, &ct->ctbs.h2g.desc, 0, struct guc_ct_buffer_desc, head);
		g2h_desc_tail = xe_map_rd_field(xe, &ct->ctbs.g2h.desc, 0, struct guc_ct_buffer_desc, tail);
	}
	if (bsxe_irq_counters(&irqs, &vectors) != 0)
		irqs = 0;
	if (q->vm && q->vm->xef && q->vm->xef->drm)
		file_tid = q->vm->xef->drm->pid;
	bsxe_tdr_owner(q, job, owner, sizeof(owner));

	snprintf(pairs, sizeof(pairs),
		 "what=job-timeout gt=%u engine=%s guc-id=%u flags=0x%lx width=%u lrc-seqno=%u hw-seqno=%d "
		 "start-seqno=%d started=%d completed=%d lrc-head=0x%x lrc-tail=0x%x ctx-ts=0x%x job-ts=0x%x "
		 "q-state=0x%x fw=%d ring-head=0x%x ring-tail=0x%x acthd=0x%x eir=0x%x mi-mode=0x%x "
		 "ct-state=%d g2h-outstanding=%u h2g-tail=0x%x h2g-desc-head=0x%x g2h-head=0x%x g2h-desc-tail=0x%x "
		 "irq-total=%llu file-tid=%d %s wedged-mode=%d dc-state=0x%x dc5-count=%u",
		 gt->info.id, hwe->name, q->guc->id, q->flags, q->width, xe_sched_job_lrc_seqno(job),
		 xe_lrc_seqno(lrc), xe_lrc_start_seqno(lrc), xe_sched_job_started(job), xe_sched_job_completed(job),
		 xe_lrc_ring_head(lrc), lrc->ring.tail, xe_lrc_ctx_timestamp(lrc), xe_lrc_ctx_job_timestamp(lrc),
		 atomic_read(&q->guc->state), fw_ok, rhead, rtail, acthd, eir, mode, ct->state, ct->g2h_outstanding,
		 ct->ctbs.h2g.info.tail, h2g_desc_head, ct->ctbs.g2h.info.head, g2h_desc_tail, irqs, file_tid,
		 owner, xe->wedged.mode, dc, dc5);
	{
		int expect = 0;

		if (__atomic_compare_exchange_n(&bsxe_tdr_first_state, &expect, 1, 0, __ATOMIC_ACQ_REL,
						__ATOMIC_ACQUIRE)) {
			snprintf(bsxe_tdr_first, sizeof(bsxe_tdr_first), "t-ms=%llu %s", bsxe_log_now_ms(), pairs);
			__atomic_store_n(&bsxe_tdr_first_state, 2, __ATOMIC_RELEASE);
		}
	}
	bsxe_tdr_capture_begin(q, job, owner);
	if (bsxe_tdr_rl_pass(&bsxe_tdr_rl_report, &missed)) {
		if (missed)
			snprintf(pairs + strlen(pairs), sizeof(pairs) - strlen(pairs), " suppressed=%u", missed);
		bsxe_log_v1("step", 0, pairs);
	}
}

void bsxe_tdr_verdict(struct xe_exec_queue *q, const char *verdict, int ban)
{
	char owner[96], pairs[216];
	unsigned int missed;

	bsxe_tdr_capture_decide(q, verdict);	/* before the limiter: every verdict settles its capture */
	if (!bsxe_tdr_rl_pass(&bsxe_tdr_rl_verdict, &missed))
		return;
	bsxe_tdr_owner(q, NULL, owner, sizeof(owner));
	snprintf(pairs, sizeof(pairs), "what=job-timeout-verdict gt=%u engine=%s guc-id=%u verdict=%s ban=%d %s",
		 q->gt->info.id, q->hwe->name, q->guc->id, verdict, ban, owner);
	if (missed)
		snprintf(pairs + strlen(pairs), sizeof(pairs) - strlen(pairs), " suppressed=%u", missed);
	bsxe_log_v1("step", 0, pairs);
}
