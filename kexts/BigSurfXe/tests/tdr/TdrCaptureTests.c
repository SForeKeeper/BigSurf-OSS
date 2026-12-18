// SPDX-License-Identifier: MIT
/*
 * #625 / #728: the job-timeout capture. Compiled as it is, without its includes: glue/xe/bsxe_tdr_capture.c
 * (phase 1 in the TDR, the verdict's decision, phase 2 in the deferred work, the sysctl text), against doubles of the
 * engine and GT registers, the GuC PC readouts, the LRC and its ring, the VM's gpuva tree and BO reads. The register
 * offsets are the vendored headers' own (tools/tests/test_xe_tdr_capture.py inserts them at // ACTUAL_REGS).
 *
 * Faults are the ones the hardware and the TDR's surroundings produce: a forcewake that does not ack, a ring whose
 * pending part wraps, ACTHD in the ring, ACTHD on no mapping (fetch from an unmapped address), ACTHD at a VMA's end,
 * a userptr batch, a BO read that fails (the reservation interrupted), a killed queue, a re-armed timeout, a second
 * timeout while one capture is kept, another GT's verdict. Budgets: register reads, forcewake, locks and BO reads
 * per phase; the TDR phase never reads a user BO.
 *
 * #731: the owner's breadcrumb (glue/include/bsxe_tdr_crumb.h, inserted with -I glue/include): registration by the
 * file's process, the crumb's VMA in the hung queue's VM, its read with the batch in phase 2, a crumb that is
 * unmapped, torn (a slot reused before the timeout) or not ours (wrong magic), and owner-written names.
 */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include "bsxe_tdr_crumb.h"

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef int32_t s32;
typedef uint64_t u64;

#define min_t(t, a, b) ((t)(a) < (t)(b) ? (t)(a) : (t)(b))
#define max_t(t, a, b) ((t)(a) > (t)(b) ? (t)(a) : (t)(b))
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#include <stddef.h>
static size_t strscpy(char *d, const char *s, size_t n)
{
	size_t l = strlen(s);
	if (l >= n)
		l = n - 1;
	memcpy(d, s, l);
	d[l] = 0;
	return l;
}

/* operation counts: the budgets */
static struct {
	unsigned engine_reads, gt_reads, pc_reads, fw_get, fw_put, mutex_lock, mutex_unlock, spin_lock, spin_unlock;
	unsigned ring_copies, bo_get, bo_put, bo_reads, bo_read_bytes, works_queued;
	u64 bo_read_offset;
} ops;

typedef struct { int counter; } atomic_t;
#define atomic_read(a) ((a)->counter)
struct kref { unsigned r; };
static unsigned kref_read(const struct kref *k) { return k->r; }
struct list_head { struct list_head *next, *prev; };
static void list_init(struct list_head *h) { h->next = h->prev = h; }
static void list_add_tail(struct list_head *n, struct list_head *h)
{
	n->prev = h->prev; n->next = h; h->prev->next = n; h->prev = n;
}
#define list_for_each_entry(pos, head, member)						\
	for (pos = container_of((head)->next, __typeof__(*pos), member); &pos->member != (head);	\
	     pos = container_of(pos->member.next, __typeof__(*pos), member))
typedef struct { int held; } spinlock_t;
#define DEFINE_SPINLOCK(x) spinlock_t x = { 0 }
static void spin_lock(spinlock_t *l) { if (l->held++) abort(); ops.spin_lock++; }
static void spin_unlock(spinlock_t *l) { if (!l->held--) abort(); ops.spin_unlock++; }
struct mutex { int held; };
static void mutex_lock(struct mutex *m) { if (m->held++) abort(); ops.mutex_lock++; }
static void mutex_unlock(struct mutex *m) { if (!m->held--) abort(); ops.mutex_unlock++; }
#define DMA_FENCE_FLAG_SIGNALED_BIT 0
static int test_bit(int b, const unsigned long *f) { return (int)((*f >> b) & 1); }
struct dma_fence { unsigned long flags; };

/* workqueue: queue_work records the item; the test runs it when it wants (it runs after the TDR returns) */
struct work_struct { void (*fn)(struct work_struct *); };
struct workqueue_struct { int x; };
static struct workqueue_struct the_unbound_wq;
#define system_unbound_wq (&the_unbound_wq)
#define INIT_WORK(w, f) ((w)->fn = (f))
static struct work_struct *queued_work;
static int queue_work(struct workqueue_struct *wq, struct work_struct *w)
{
	(void)wq;
	if (queued_work)
		abort();
	queued_work = w;
	ops.works_queued++;
	return 1;
}
static void run_work(void)
{
	struct work_struct *w = queued_work;
	queued_work = NULL;
	if (w)
		w->fn(w);
}

/* registers */
struct xe_reg { u32 addr; };
#define XE_REG_OPTION_MASKED 1
#define XE_REG(a, ...) ((const struct xe_reg){ .addr = (a) })
// ACTUAL_REGS

/* engine register file (offsets from the engine base) and the GT's */
static u32 eng_regs[0x600 / 4];
static int fw_acks = 1;		/* 0: the forcewake does not ack; reads return what an unpowered well returns, 0 */
#define XE_FORCEWAKE_ALL 0xffffu
struct xe_force_wake { int x; };
static struct xe_force_wake the_fw;
struct xe_device { int x; };
struct xe_guc_pc { u32 act, cstate; u64 rc6; };
struct xe_mmio { int x; };
struct xe_gt {
	struct { unsigned id; } info;
	struct { struct { struct xe_guc_pc pc; } guc; } uc;
	struct xe_mmio mmio;
	struct xe_device *xe;
};
static struct xe_device *gt_to_xe(struct xe_gt *gt) { return gt->xe; }
static struct xe_force_wake *gt_to_fw(struct xe_gt *gt) { (void)gt; return &the_fw; }
static unsigned xe_force_wake_get(struct xe_force_wake *fw, unsigned d)
{
	(void)fw;
	ops.fw_get++;
	return fw_acks ? d : 0;
}
static int xe_force_wake_ref_has_domain(unsigned ref, unsigned d) { return (ref & d) == d; }
static void xe_force_wake_put(struct xe_force_wake *fw, unsigned ref) { (void)fw; (void)ref; ops.fw_put++; }
enum xe_engine_class { XE_ENGINE_CLASS_RENDER = 0, XE_ENGINE_CLASS_COPY = 3, XE_ENGINE_CLASS_COMPUTE = 5 };
struct xe_hw_engine { const char *name; enum xe_engine_class class; };
static u32 xe_hw_engine_mmio_read32(struct xe_hw_engine *h, struct xe_reg r)
{
	(void)h;
	ops.engine_reads++;
	return fw_acks && r.addr < sizeof(eng_regs) ? eng_regs[r.addr / 4] : 0;
}
static u32 xe_mmio_read32(struct xe_mmio *m, struct xe_reg r)
{
	(void)m;
	ops.gt_reads++;
	return fw_acks ? 0x10000u | (r.addr & 0xffff) : 0;
}
enum xe_gt_idle_state { GT_IDLE_C0, GT_IDLE_C6, GT_IDLE_UNKNOWN };
static u32 xe_guc_pc_get_act_freq(struct xe_guc_pc *pc) { ops.pc_reads++; return pc->act; }
static enum xe_gt_idle_state xe_guc_pc_c_status(struct xe_guc_pc *pc) { ops.pc_reads++; return pc->cstate; }
static u64 xe_guc_pc_rc6_residency(struct xe_guc_pc *pc) { ops.pc_reads++; return pc->rc6; }

/* BOs: a kernel map (the LRC's) or user memory read through xe_bo_read */
struct iosys_map { void *vaddr; };
struct xe_bo { u64 size; struct iosys_map vmap; u32 ggtt; int refs; u32 *data; int read_err; };
static u32 xe_bo_ggtt_addr(struct xe_bo *bo) { return bo->ggtt; }
static struct xe_bo *xe_bo_get(struct xe_bo *bo) { bo->refs++; ops.bo_get++; return bo; }
static void xe_bo_put(struct xe_bo *bo) { if (bo->refs-- <= 0) abort(); ops.bo_put++; }
static int xe_bo_read(struct xe_bo *bo, u64 off, void *dst, int size)
{
	ops.bo_reads++;
	ops.bo_read_bytes += (unsigned)size;
	ops.bo_read_offset = off;
	if (bo->read_err)
		return bo->read_err;
	if (size < 1 || off + (u64)size > bo->size)
		abort();	/* ttm_bo_access's -EIO; the capture must never ask for it */
	memcpy(dst, (char *)bo->data + off, (size_t)size);
	return 0;
}
static void xe_map_memcpy_from(struct xe_device *xe, void *dst, const struct iosys_map *m, size_t off, size_t len)
{
	(void)xe;
	ops.ring_copies++;
	memcpy(dst, (char *)m->vaddr + off, len);
}

/* LRC: ring at offset 0 of its BO */
#define RING_SIZE 0x4000u
struct xe_lrc { struct xe_bo *bo; struct { u32 size, tail; } ring; u32 head, tail_mem; s32 seqno, start_seqno; u32 regs[96]; };
static u32 xe_lrc_ggtt_addr(struct xe_lrc *l) { return l->bo->ggtt + RING_SIZE; }
static u32 xe_lrc_indirect_ring_ggtt_addr(struct xe_lrc *l) { (void)l; return 0; }
static u32 xe_lrc_ring_head(struct xe_lrc *l) { return l->head; }
static u32 xe_lrc_ring_tail(struct xe_lrc *l) { return l->tail_mem; }
static s32 xe_lrc_start_seqno(struct xe_lrc *l) { return l->start_seqno; }
static s32 xe_lrc_seqno(struct xe_lrc *l) { return l->seqno; }
static u32 xe_lrc_ctx_timestamp(struct xe_lrc *l) { (void)l; return 0x7000; }
static u32 xe_lrc_ctx_job_timestamp(struct xe_lrc *l) { (void)l; return 0x1000; }
static u32 xe_lrc_read_ctx_reg(struct xe_lrc *l, int i) { return l->regs[i]; }

/* VM: a sorted array stands for the gpuva tree */
struct drm_gpuva { u64 start, size; };
struct xe_vma { struct drm_gpuva gpuva; struct xe_bo *bo; u64 bo_offset; int userptr, null; };
struct drm_gpuvm { struct xe_vma *vmas; int n; };
struct xe_file { int pid; };
struct drm_file { void *driver_priv; };
static struct xe_file *to_xe_file(const struct drm_file *f) { return f->driver_priv; }
struct xe_vm { u64 size; struct drm_gpuvm gpuvm; struct mutex snap_mutex; struct xe_file *xef; };
static struct drm_gpuva *drm_gpuva_find_first(struct drm_gpuvm *g, u64 addr, u64 range)
{
	for (int i = 0; i < g->n; i++)
		if (addr < g->vmas[i].gpuva.start + g->vmas[i].gpuva.size && addr + range > g->vmas[i].gpuva.start)
			return &g->vmas[i].gpuva;
	return NULL;
}
#define gpuva_to_vma(g) container_of(g, struct xe_vma, gpuva)
static u64 xe_vma_start(struct xe_vma *v) { return v->gpuva.start; }
static u64 xe_vma_size(struct xe_vma *v) { return v->gpuva.size; }
static int xe_vma_is_null(struct xe_vma *v) { return v->null; }
static int xe_vma_is_userptr(struct xe_vma *v) { return v->userptr; }
static struct xe_bo *xe_vma_bo(struct xe_vma *v) { return v->null || v->userptr ? NULL : v->bo; }
static u64 xe_vma_bo_offset(struct xe_vma *v) { return v->bo_offset; }

/* queue, scheduler, job */
struct xe_sched_job {
	struct { u64 batch_addr; } ptrs[1];
	struct dma_fence *fence;
	struct { struct list_head list; } drm;
	u32 seqno, lrc_seqno;
};
static u32 xe_sched_job_seqno(struct xe_sched_job *j) { return j->seqno; }
static u32 xe_sched_job_lrc_seqno(struct xe_sched_job *j) { return j->lrc_seqno; }
struct xe_gpu_scheduler { struct { long timeout; spinlock_t job_list_lock; struct list_head pending_list; } base; };
struct xe_guc_exec_queue { u32 id; atomic_t state; struct xe_gpu_scheduler sched; };
struct xe_exec_queue {
	struct xe_gt *gt; struct xe_hw_engine *hwe; struct xe_lrc *lrc[1]; struct xe_guc_exec_queue *guc; struct xe_vm *vm;
	enum xe_engine_class class; u32 logical_mask; u16 width; struct kref refcount;
	struct { u32 timeslice_us, preempt_timeout_us; } sched_props;
	unsigned long flags;
};
static unsigned long long bsxe_log_now_ms(void) { return 61234; }

// ACTUAL_CAPTURE

/* ---- the scenario ---- */
#define BATCH_VA 0x100000ull
#define BATCH_SIZE 0x10000ull
static struct xe_device xe;
static struct xe_gt gt;
static struct xe_hw_engine rcs = { "rcs0", XE_ENGINE_CLASS_RENDER };
static u32 ring_mem[(RING_SIZE + 0x1000) / 4];
static struct xe_bo lrc_bo, batch_bo;
static u32 batch_mem[BATCH_SIZE / 4];
static struct xe_lrc lrc;
static struct xe_vma vmas[3];
#define CRUMB_VA 0x200040ull	/* inside the crumb BO's VMA at 0x200000 */
static struct xe_bo crumb_bo;
static struct bsxe_tdr_crumb crumb_mem[2];
static struct xe_file owner_file = { 611 };
static struct xe_vm vm;
static struct xe_guc_exec_queue gq;
static struct xe_exec_queue q;
static struct dma_fence fences[3];
static struct xe_sched_job jobs[3];
static char out[8192];
static int failures;

#define CHECK(c)										\
	do {											\
		if (!(c)) {									\
			fprintf(stderr, "%s:%d: CHECK(%s)\n%s\n", __FILE__, __LINE__, #c, out);	\
			failures++;								\
		}										\
	} while (0)

static void setup(void)
{
	memset(&ops, 0, sizeof(ops));
	fw_acks = 1;
	gt.xe = &xe;
	gt.uc.guc.pc = (struct xe_guc_pc){ 1950, GT_IDLE_C0, 123456 };
	for (u32 i = 0; i < sizeof(eng_regs) / 4; i++)
		eng_regs[i] = 0xe0000000u | i * 4;
	for (u32 i = 0; i < sizeof(ring_mem) / 4; i++)
		ring_mem[i] = 0x7a000000u | i;
	for (u32 i = 0; i < BATCH_SIZE / 4; i++)
		batch_mem[i] = 0xba000000u | i;
	lrc_bo = (struct xe_bo){ RING_SIZE + 0x1000, { ring_mem }, 0x00fe0000u, 1, ring_mem, 0 };
	batch_bo = (struct xe_bo){ BATCH_SIZE, { NULL }, 0, 1, batch_mem, 0 };
	lrc = (struct xe_lrc){ &lrc_bo, { RING_SIZE, 0x2648 }, 0x260c, 0x2648, 10179, 10180, { 0 } };
	for (int i = 0; i < 96; i++)
		lrc.regs[i] = 0xc0000000u | (u32)i;
	vmas[0] = (struct xe_vma){ { BATCH_VA, BATCH_SIZE }, &batch_bo, 0, 0, 0 };
	vmas[1] = (struct xe_vma){ { 0x800000, 0x1000 }, NULL, 0, 1, 0 };	/* a userptr page */
	vm = (struct xe_vm){ 1ull << 48, { vmas, 2 }, { 0 }, NULL };
	gq = (struct xe_guc_exec_queue){ 2, { 0x3 }, { { 5000, { 0 }, { 0 } } } };
	list_init(&gq.sched.base.pending_list);
	for (int i = 0; i < 3; i++) {
		fences[i].flags = i == 0;
		jobs[i] = (struct xe_sched_job){ { { BATCH_VA + 0x1000 } }, &fences[i], { { 0 } }, 10180 + (u32)i, 10180 + (u32)i };
		list_add_tail(&jobs[i].drm.list, &gq.sched.base.pending_list);
	}
	q = (struct xe_exec_queue){ &gt, &rcs, { &lrc }, &gq, &vm, XE_ENGINE_CLASS_RENDER, 1, 1, { 3 }, { 1000, 640000 }, 0 };
	/* ACTHD inside the batch BO at offset 0x1100 */
	eng_regs[RING_ACTHD(0).addr / 4] = (u32)(BATCH_VA + 0x1100);
	eng_regs[RING_ACTHD_UDW(0).addr / 4] = 0;
}

static void reset_capture(void)
{
	bsxe_cap_state = BSXE_CAP_EMPTY;
	bsxe_cap_seq = 0;
	bsxe_cap_skipped = 0;
	queued_work = NULL;
}

static const char *line(const char *tag)
{
	static char buf[2048];
	const char *p = strstr(out, tag);
	if (!p)
		return "";
	size_t n = strcspn(p, "\n");
	memcpy(buf, p, n < sizeof(buf) - 1 ? n : sizeof(buf) - 1);
	buf[n < sizeof(buf) - 1 ? n : sizeof(buf) - 1] = 0;
	return buf;
}

/* one TDR: phase 1, the verdict, phase 2; returns the capture text */
static void tdr(const char *verdict)
{
	bsxe_tdr_capture_begin(&q, &jobs[0], "pid=611 comm=bsxe-hang eq-id=1 jobs=1 job-nr=1");
	bsxe_tdr_capture_decide(&q, verdict);
}

/* phase 1 budget: 26 engine registers, RCU_MODE and FORCEWAKE_GT, 3 PC reads, one forcewake pair, one
 * job_list_lock pair, at most one snap_mutex pair, at most 4 ring copies (pending ring and ACTHD window, each wrapping
 * at most once), at most one BO reference, and no user-BO read */
static void check_phase1_budget(int vma_lookup)
{
	CHECK(ops.engine_reads == 26);
	CHECK(ops.gt_reads == 2);
	CHECK(ops.pc_reads == 3);
	CHECK(ops.fw_get == 1 && ops.fw_put == 1);
	CHECK(ops.spin_lock == 1 && ops.spin_unlock == 1);
	CHECK(ops.mutex_lock == (unsigned)vma_lookup && ops.mutex_unlock == (unsigned)vma_lookup);
	CHECK(ops.ring_copies <= 4);
	CHECK(ops.bo_get <= 1);
	CHECK(ops.bo_reads == 0);
}

static void test_bo(void)
{
	setup();
	reset_capture();
	bsxe_tdr_capture_begin(&q, &jobs[0], "pid=611 comm=bsxe-hang eq-id=1 jobs=1 job-nr=1");
	check_phase1_budget(1);
	CHECK(bsxe_tdr_capture_copy(out, sizeof(out)) == 0);	/* staging: nothing to read yet */
	bsxe_tdr_capture_decide(&q, "ban");
	CHECK(ops.works_queued == 1 && ops.bo_reads == 0);
	CHECK(bsxe_tdr_capture_copy(out, sizeof(out)) == 0);	/* reading: still nothing */
	run_work();
	CHECK(ops.bo_reads == 1 && ops.bo_read_bytes == 256 && ops.bo_read_offset == 0x1100 - 128);
	CHECK(batch_bo.refs == 1 && ops.bo_get == ops.bo_put);
	int n = bsxe_tdr_capture_copy(out, sizeof(out));
	CHECK(n > 0 && n < 6144);
	CHECK(strstr(out, "tdr-capture seq=1 t-ms=61234 skipped=0 verdict=ban gt=0 engine=rcs0 guc-id=2 pid=611 "));
	CHECK(strstr(line("batch "), "where=bo acthd=0x101100 vma=0x100000+0x10000 bo-size=0x10000 "
				     "bo-offset=0x1080 read=0 from=0x101080 words=64"));
	/* ACTHD's dword is the window's 33rd: offset 0x1100 / 4 = 0x440 */
	CHECK(strstr(out, " ba000420 ") && strstr(out, " ba000440 ") && strstr(out, " ba00045f\n"));
	CHECK(!strstr(out, " ba00041f ") && !strstr(out, " ba000460"));
	CHECK(strstr(out, "\npending 10180:signaled 10181:open 10182:open\n"));
	CHECK(strstr(line("job "), "batch-addr=0x101000"));
	CHECK(strstr(line("gt "), "act-freq-mhz=1950 c-state=c0 rc6-residency=123456"));
	CHECK(strstr(line("engine "), "fw=1 hwstam=0xe0000098 ") && strstr(line("engine "), " acthd-lo=0x101100 ") &&
	      strstr(line("engine "), " rcu-mode=0x14800 forcewake-gt=0x1a188"));
	CHECK(strstr(line("lrc "), "head=0x260c tail-internal=0x2648 tail-memory=0x2648 start-seqno=10180 seqno=10179"));
	/* ring head..tail: 0x3c bytes = 15 dwords from 0x260c */
	CHECK(strstr(out, "ring from=0x260c words=15 of=15 7a000983 ") && strstr(out, " 7a000991\n"));
}

static void test_kept_and_clear(void)
{
	/* a second timeout while the first capture is kept reads nothing */
	memset(&ops, 0, sizeof(ops));
	tdr("ban");
	CHECK(ops.engine_reads == 0 && ops.gt_reads == 0 && ops.mutex_lock == 0 && ops.works_queued == 0);
	bsxe_tdr_capture_copy(out, sizeof(out));
	CHECK(strstr(out, "tdr-capture seq=1 ") && strstr(out, " skipped=1 "));
	CHECK(bsxe_tdr_capture_clear() == 0);
	CHECK(bsxe_tdr_capture_copy(out, sizeof(out)) == 0 && out[0] == 0);
	CHECK(bsxe_tdr_capture_clear() == -1);
	tdr("ban-gt-reset");
	run_work();
	bsxe_tdr_capture_copy(out, sizeof(out));
	CHECK(strstr(out, "tdr-capture seq=2 ") && strstr(out, " verdict=ban-gt-reset "));
}

static void test_rearm(void)
{
	setup();
	reset_capture();
	tdr("rearm");
	CHECK(ops.works_queued == 1);
	run_work();
	CHECK(ops.bo_reads == 0 && batch_bo.refs == 1);
	CHECK(bsxe_tdr_capture_copy(out, sizeof(out)) == 0);
	tdr("ban");	/* the next timeout of the same job is captured */
	run_work();
	CHECK(bsxe_tdr_capture_copy(out, sizeof(out)) > 0 && strstr(out, "seq=1 "));
}

static void test_killed(void)
{
	setup();
	reset_capture();
	gq.state.counter |= BSXE_EXEC_QUEUE_STATE_KILLED;
	tdr("ban");
	CHECK(ops.engine_reads == 0 && ops.fw_get == 0 && ops.bo_get == 0 && ops.works_queued == 0);
	CHECK(bsxe_tdr_capture_copy(out, sizeof(out)) == 0);
	CHECK(bsxe_cap_skipped == 0);
}

static void test_forcewake_fails(void)
{
	setup();
	reset_capture();
	fw_acks = 0;
	tdr("ban");
	check_phase1_budget(1);	/* devcoredump_snapshot keeps going */
	run_work();
	bsxe_tdr_capture_copy(out, sizeof(out));
	CHECK(strstr(line("engine "), "engine fw=0 hwstam=0x0 "));
	/* ACTHD read 0: no VMA there, the job's batch start is captured instead */
	CHECK(strstr(line("batch "), "where=bo-job-start acthd=0x0 vma=0x100000+0x10000 bo-size=0x10000 "
				     "bo-offset=0x1000 read=0 from=0x101000 words=64"));
	CHECK(ops.bo_read_offset == 0x1000);
}

static void test_ring_wrap_and_acthd_in_ring(void)
{
	setup();
	reset_capture();
	lrc.head = RING_SIZE - 0x10;	/* 4 dwords before the end, 6 after */
	lrc.ring.tail = 0x18;
	eng_regs[RING_ACTHD(0).addr / 4] = lrc_bo.ggtt + 0x40;	/* in the ring: the window wraps back */
	tdr("ban");
	check_phase1_budget(0);
	CHECK(ops.works_queued == 0 && ops.bo_get == 0);	/* nothing left to read */
	bsxe_tdr_capture_copy(out, sizeof(out));
	CHECK(strstr(out, "ring from=0x3ff0 words=10 of=10 7a000ffc 7a000ffd 7a000ffe 7a000fff 7a000000 7a000001 "
			  "7a000002 7a000003\n  7a000004 7a000005\n"));
	CHECK(strstr(line("batch "), "where=ring acthd=0xfe0040 from=0xfe3fc0 words=64 7a000ff0 "));
	CHECK(strstr(out, " 7a000010 ") && strstr(out, " 7a00002f\n"));
}

static void test_vma_end(void)
{
	setup();
	reset_capture();
	eng_regs[RING_ACTHD(0).addr / 4] = (u32)(BATCH_VA + BATCH_SIZE - 8);
	tdr("ban");
	run_work();
	bsxe_tdr_capture_copy(out, sizeof(out));
	CHECK(ops.bo_read_offset == BATCH_SIZE - 256 && ops.bo_read_bytes == 256);
	CHECK(strstr(line("batch "), "where=bo acthd=0x10fff8 ") && strstr(out, " ba003fff\n"));
}

static void test_userptr_and_read_error(void)
{
	setup();
	reset_capture();
	eng_regs[RING_ACTHD(0).addr / 4] = 0x800040;
	tdr("ban");
	CHECK(ops.bo_get == 0 && ops.works_queued == 0);
	bsxe_tdr_capture_copy(out, sizeof(out));
	CHECK(!strcmp(line("batch "), "batch where=userptr acthd=0x800040 vma=0x800000+0x1000"));

	setup();
	reset_capture();
	batch_bo.read_err = -4;	/* ttm_bo_reserve interrupted */
	tdr("ban");
	run_work();
	bsxe_tdr_capture_copy(out, sizeof(out));
	CHECK(!strcmp(line("batch "), "batch where=bo acthd=0x101100 vma=0x100000+0x10000 bo-size=0x10000 "
				      "bo-offset=0x1080 read=-4"));
	CHECK(batch_bo.refs == 1);
}

static void test_other_gt_verdict(void)
{
	setup();
	reset_capture();
	struct xe_exec_queue other = q;
	bsxe_tdr_capture_begin(&q, &jobs[0], "pid=611");
	bsxe_tdr_capture_decide(&other, "ban");	/* the media GT's TDR of another queue */
	CHECK(ops.works_queued == 0 && bsxe_cap_state == BSXE_CAP_STAGING);
	bsxe_tdr_capture_decide(&q, "ban");
	run_work();
	CHECK(bsxe_tdr_capture_copy(out, sizeof(out)) > 0);
}

static void crumb_slot(u32 seq, u32 kind, const char *fn)
{
	struct bsxe_tdr_crumb_slot *s = &crumb_mem[1].slot[seq % BSXE_TDR_CRUMB_SLOTS];

	*s = (struct bsxe_tdr_crumb_slot){ seq, kind, 0xc0b0000ull + seq, 0x9000ull + seq,
					   { kind == BSXE_TDR_CRUMB_KIND_COMPUTE ? 8u : 0u,
					     kind == BSXE_TDR_CRUMB_KIND_COMPUTE ? 4u : 0u,
					     kind == BSXE_TDR_CRUMB_KIND_COMPUTE ? 1u : 0u }, 0, { 0 } };
	strncpy(s->function, fn, sizeof(s->function));
}

/* the crumb BO: 0x1000 bytes at 0x200000, the crumb 0x40 into it (crumb_mem[1] starts 0x5a0 into the BO data) */
static void crumb_setup(void)
{
	memset(crumb_mem, 0, sizeof(crumb_mem));
	crumb_mem[1].magic = BSXE_TDR_CRUMB_MAGIC;
	crumb_mem[1].version = BSXE_TDR_CRUMB_VERSION;
	crumb_mem[1].started = 23;
	crumb_mem[1].submitted = 25;
	crumb_slot(23, BSXE_TDR_CRUMB_KIND_RENDER, "wsVertex/wsBlur");
	crumb_slot(24, BSXE_TDR_CRUMB_KIND_COMPUTE, "reduce");
	crumb_slot(25, BSXE_TDR_CRUMB_KIND_RENDER, "a b=c\nfake-line");
	crumb_slot(22, BSXE_TDR_CRUMB_KIND_RENDER, "done-before");
	crumb_bo = (struct xe_bo){ sizeof(crumb_mem), { NULL }, 0, 1, (u32 *)(void *)crumb_mem, 0 };
	/* the VMA maps the BO from offset sizeof(crumb) - 0x40, so CRUMB_VA is crumb_mem[1] */
	vmas[2] = (struct xe_vma){ { 0x200000, 0x1000 }, &crumb_bo, sizeof(struct bsxe_tdr_crumb) - 0x40, 0, 0 };
	vm.gpuvm.n = 3;
	vm.xef = &owner_file;
}

static int crumb_register(int pid, u64 addr, u32 size, u32 flags)
{
	struct xe_file f = { pid };
	struct drm_file df = { &f };
	const struct bsxe_tdr_crumb_register r = { addr, size, flags };

	return bsxe_tdr_crumb_register(&df, &r);
}

static void test_crumb_register(void)
{
	const u32 sz = sizeof(struct bsxe_tdr_crumb);

	CHECK(sz == 32 + 16 * 88);
	CHECK(BSXE_DRM_IOCTL_TDR_CRUMB == _IOW('N', 0x49, struct bsxe_tdr_crumb_register));
	CHECK(sizeof(struct bsxe_tdr_crumb_register) == 16);
	CHECK(crumb_register(611, CRUMB_VA, sz, 1) == EINVAL);
	CHECK(crumb_register(611, CRUMB_VA, sz - 8, 0) == EINVAL);
	CHECK(crumb_register(611, CRUMB_VA + 4, sz, 0) == EINVAL);
	CHECK(crumb_register(611, 1ull << 48, sz, 0) == EINVAL);
	CHECK(crumb_register(0, CRUMB_VA, sz, 0) == ENOENT);
	CHECK(crumb_register(611, CRUMB_VA, sz, 0) == 0 && bsxe_crumb_lookup(611) == CRUMB_VA);
	CHECK(crumb_register(611, CRUMB_VA + 8, sz, 0) == 0 && bsxe_crumb_lookup(611) == CRUMB_VA + 8);
	CHECK(crumb_register(611, 0, sz, 0) == 0 && bsxe_crumb_lookup(611) == 0);
	/* 16 processes fit; a 17th takes the entry registered longest ago */
	for (int pid = 1000; pid < 1016; pid++)
		CHECK(crumb_register(pid, 0x1000ull * (u64)pid, sz, 0) == 0);
	CHECK(bsxe_crumb_lookup(1000) == 0x1000ull * 1000 && bsxe_crumb_lookup(1015) == 0x1000ull * 1015);
	CHECK(crumb_register(1016, 0x2000, sz, 0) == 0);
	CHECK(bsxe_crumb_lookup(1000) == 0 && bsxe_crumb_lookup(1001) == 0x1000ull * 1001 &&
	      bsxe_crumb_lookup(1016) == 0x2000);
	for (int pid = 1001; pid <= 1016; pid++)
		crumb_register(pid, 0, sz, 0);
}

static void test_crumb(void)
{
	const u32 sz = sizeof(struct bsxe_tdr_crumb);

	/* no registration: phase 1 as before, one line says so */
	setup();
	reset_capture();
	vm.xef = &owner_file;
	tdr("ban");
	CHECK(ops.spin_lock == 2 && ops.mutex_lock == 1 && ops.bo_get == 1);	/* the lookup's lock only */
	run_work();
	bsxe_tdr_capture_copy(out, sizeof(out));
	CHECK(!strcmp(line("owner-crumb"), "owner-crumb none"));

	/* registered and mapped: one more lock pair and BO reference in phase 1, one more read in phase 2 */
	setup();
	reset_capture();
	crumb_setup();
	CHECK(crumb_register(611, CRUMB_VA, sz, 0) == 0);
	memset(&ops, 0, sizeof(ops));
	bsxe_tdr_capture_begin(&q, &jobs[0], "pid=611 comm=WindowServer eq-id=1 jobs=1 job-nr=1");
	CHECK(ops.spin_lock == 2 && ops.mutex_lock == 2 && ops.bo_get == 2 && ops.bo_reads == 0);
	CHECK(crumb_bo.refs == 2);
	bsxe_tdr_capture_decide(&q, "ban");
	run_work();
	CHECK(ops.bo_reads == 2 && ops.bo_read_bytes == 256 + sz && ops.bo_read_offset == sz);
	CHECK(crumb_bo.refs == 1 && batch_bo.refs == 1 && ops.bo_get == ops.bo_put);
	int n = bsxe_tdr_capture_copy(out, sizeof(out));
	CHECK(n > 0 && (size_t)n < sizeof(out));
	CHECK(!strcmp(line("owner-crumb"), "owner-crumb addr=0x200040 where=bo read=0 started=23 submitted=25"));
	CHECK(!strcmp(line("owner-batch"), "owner-batch seq=23 cmdbuf=0xc0b0017 kind=render pipeline=0x9017 "
					    "variant-key=0x0x0 function=wsVertex/wsBlur"));
	CHECK(strstr(out, "\nowner-queued seq=24 cmdbuf=0xc0b0018 kind=compute pipeline=0x9018 variant-key=8x4x1 "
			  "function=reduce\nowner-queued seq=25 cmdbuf=0xc0b0019 kind=render pipeline=0x9019 "
			  "variant-key=0x0x0 function=a_b_c_fake-line\n"));
	CHECK(!strstr(out, "done-before") && !strstr(out, "\nfake-line"));

	/* the slot the GPU started was reused before the timeout (16 submits later): no owner-batch */
	CHECK(bsxe_tdr_capture_clear() == 0);
	setup();
	reset_capture();
	crumb_setup();
	crumb_slot(23 + BSXE_TDR_CRUMB_SLOTS, BSXE_TDR_CRUMB_KIND_RENDER, "later");
	tdr("ban");
	run_work();
	bsxe_tdr_capture_copy(out, sizeof(out));
	CHECK(!strcmp(line("owner-batch"), "owner-batch none"));

	/* not a crumb (another buffer at that address now) and a failed read */
	CHECK(bsxe_tdr_capture_clear() == 0);
	setup();
	reset_capture();
	crumb_setup();
	crumb_mem[1].magic = 0xdeadbeef;
	tdr("ban");
	run_work();
	bsxe_tdr_capture_copy(out, sizeof(out));
	CHECK(!strcmp(line("owner-crumb"), "owner-crumb addr=0x200040 where=bo read=0 magic=0xdeadbeef version=1"));
	CHECK(!strstr(out, "owner-batch"));
	CHECK(bsxe_tdr_capture_clear() == 0);
	setup();
	reset_capture();
	crumb_setup();
	crumb_bo.read_err = -4;
	tdr("ban");
	run_work();
	bsxe_tdr_capture_copy(out, sizeof(out));
	CHECK(!strcmp(line("owner-crumb"), "owner-crumb addr=0x200040 where=bo read=-4 magic=0x0 version=0"));
	CHECK(crumb_bo.refs == 1);

	/* unmapped (the process freed it), straddling the VMA's end, and a userptr: no reference, no read */
	CHECK(bsxe_tdr_capture_clear() == 0);
	setup();
	reset_capture();
	crumb_setup();
	CHECK(crumb_register(611, 0x300000, sz, 0) == 0);
	tdr("ban");
	CHECK(crumb_bo.refs == 1);
	run_work();
	bsxe_tdr_capture_copy(out, sizeof(out));
	CHECK(!strcmp(line("owner-crumb"), "owner-crumb addr=0x300000 where=no-vma"));
	CHECK(bsxe_tdr_capture_clear() == 0);
	setup();
	reset_capture();
	crumb_setup();
	CHECK(crumb_register(611, 0x200ff8, sz, 0) == 0);
	tdr("ban");
	CHECK(crumb_bo.refs == 1);
	run_work();
	bsxe_tdr_capture_copy(out, sizeof(out));
	CHECK(!strcmp(line("owner-crumb"), "owner-crumb addr=0x200ff8 where=no-vma"));
	CHECK(bsxe_tdr_capture_clear() == 0);
	setup();
	reset_capture();
	crumb_setup();
	CHECK(crumb_register(611, 0x800100, sz, 0) == 0);
	tdr("ban");
	run_work();
	bsxe_tdr_capture_copy(out, sizeof(out));
	CHECK(!strcmp(line("owner-crumb"), "owner-crumb addr=0x800100 where=userptr"));

	/* a re-armed timeout drops both references unread; another process's queue does not see this crumb */
	CHECK(bsxe_tdr_capture_clear() == 0);
	setup();
	reset_capture();
	crumb_setup();
	CHECK(crumb_register(611, CRUMB_VA, sz, 0) == 0);
	tdr("rearm");
	run_work();
	CHECK(ops.bo_reads == 0 && crumb_bo.refs == 1 && batch_bo.refs == 1 && bsxe_cap_state == BSXE_CAP_EMPTY);
	struct xe_file other_file = { 612 };
	vm.xef = &other_file;
	tdr("ban");
	run_work();
	bsxe_tdr_capture_copy(out, sizeof(out));
	CHECK(!strcmp(line("owner-crumb"), "owner-crumb none"));
	CHECK(bsxe_tdr_capture_clear() == 0);

	/* only the crumb to read (ACTHD in the ring): phase 2 still runs */
	setup();
	reset_capture();
	crumb_setup();
	eng_regs[RING_ACTHD(0).addr / 4] = lrc_bo.ggtt + 0x2610;
	tdr("ban");
	CHECK(ops.works_queued == 1);
	run_work();
	bsxe_tdr_capture_copy(out, sizeof(out));
	CHECK(strstr(line("batch "), "where=ring") && strstr(line("owner-batch"), "seq=23 "));
	CHECK(bsxe_tdr_capture_clear() == 0);
	crumb_register(611, 0, sz, 0);
}

static void test_bound(void)
{
	/* the largest capture: a full ring window and pending list fits the sysctl's 8 KiB; a small buffer is refused */
	setup();
	reset_capture();
	lrc.head = 0;
	lrc.ring.tail = RING_SIZE - 4;
	tdr("ban");
	run_work();
	int n = bsxe_tdr_capture_copy(out, sizeof(out));
	CHECK(n > 0 && (size_t)n < sizeof(out));
	CHECK(strstr(out, "ring from=0x0 words=128 of=4095 "));
	char small[512];
	CHECK(bsxe_tdr_capture_copy(small, sizeof(small)) == -1);
	/* with the owner's crumb: the started slot and 4 queued ones, each with a full-length name */
	CHECK(bsxe_tdr_capture_clear() == 0);
	setup();
	reset_capture();
	lrc.head = 0;
	lrc.ring.tail = RING_SIZE - 4;
	crumb_setup();
	CHECK(crumb_register(611, CRUMB_VA, sizeof(struct bsxe_tdr_crumb), 0) == 0);
	crumb_mem[1].started = 0xfffffff0u;
	crumb_mem[1].submitted = 0xfffffffeu;
	for (u32 seq = 0xfffffff0u; seq <= 0xfffffffeu; seq++) {
		crumb_slot(seq, BSXE_TDR_CRUMB_KIND_COMPUTE, "");
		memset(crumb_mem[1].slot[seq % BSXE_TDR_CRUMB_SLOTS].function, 'n', BSXE_TDR_CRUMB_NAME);
		crumb_mem[1].slot[seq % BSXE_TDR_CRUMB_SLOTS].cmdbuf = ~0ull;
		crumb_mem[1].slot[seq % BSXE_TDR_CRUMB_SLOTS].pipeline = ~0ull;
	}
	tdr("ban");
	run_work();
	n = bsxe_tdr_capture_copy(out, sizeof(out));
	CHECK(n > 0 && (size_t)n < sizeof(out));
	CHECK(strstr(out, "owner-queued seq=4294967284 ") && !strstr(out, "owner-queued seq=4294967285 "));
	crumb_register(611, 0, sizeof(struct bsxe_tdr_crumb), 0);
	printf("max-bytes=%d\n", n);
}

int main(void)
{
	test_bo();
	test_kept_and_clear();
	test_rearm();
	test_killed();
	test_forcewake_fails();
	test_ring_wrap_and_acthd_in_ring();
	test_vma_end();
	test_userptr_and_read_error();
	test_other_gt_verdict();
	test_crumb_register();
	test_crumb();
	test_bound();
	if (failures)
		return 1;
	printf("tdr-capture PASS\n");
	return 0;
}
