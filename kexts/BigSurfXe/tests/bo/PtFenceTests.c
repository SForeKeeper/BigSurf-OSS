// SPDX-License-Identifier: MIT
/* The production callback may release its input before the queued worker starts.
 * Reuse parent storage between those steps to exercise the ownership contract. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
/* PT trace layout */

typedef uint64_t u64;
typedef uint32_t u32;
struct dma_fence_ops { int type; };
static const struct dma_fence_ops scheduler_ops = {1}, invalidation_fence_ops = {2};
struct dma_fence {
	const struct dma_fence_ops *ops;
	u64 context, seqno, timestamp;
	unsigned long flags;
	int error, puts;
};
struct drm_sched_fence { struct dma_fence scheduled, finished; };
struct dma_fence_cb { void (*fn)(struct dma_fence *, struct dma_fence_cb *); };
struct work_struct { void (*fn)(struct work_struct *); };
struct xe_device { int dummy; };
struct xe_gt { unsigned char id; struct xe_device xe; };
struct xe_gt_tlb_invalidation_fence {
	struct dma_fence base;
	struct bsxe_pt_trace *bsxe_pt;
	u64 bsxe_request_time, invalidation_time;
	unsigned int seqno;
	unsigned char bsxe_origin_gt;
};
struct invalidation_fence {
	struct xe_gt_tlb_invalidation_fence base;
	struct bsxe_pt_trace bsxe_trace;
	struct xe_gt *gt;
	struct dma_fence *fence;
	struct dma_fence_cb cb;
	struct work_struct work;
	u64 start, end;
	u32 asid;
};
#define DMA_FENCE_FLAG_TIMESTAMP_BIT 1
#define test_bit(bit, ptr) ((*(ptr) & (1UL << (bit))) != 0)
#define READ_ONCE(val) (val)
#define ktime_to_ns(val) (val)
#define container_of(ptr, type, member) ((type *)((char *)(ptr)-offsetof(type,member)))
#define xe_gt_assert(gt, expression) assert(expression)
#define INIT_WORK(work, callback) ((work)->fn = callback)
#define trace_xe_gt_tlb_invalidation_fence_cb(...) ((void)0)
#define trace_xe_gt_tlb_invalidation_fence_create(...) ((void)0)
#define trace_xe_gt_tlb_invalidation_fence_work_func(...) ((void)0)
static struct xe_device *gt_to_xe(struct xe_gt *gt) { return &gt->xe; }
static struct drm_sched_fence *to_drm_sched_fence(struct dma_fence *parent)
{
	return parent->ops == &scheduler_ops ? container_of(parent, struct drm_sched_fence, finished) : NULL;
}
int bsxe_gpu_stats = 1;
static unsigned clock_reads;
static u64 now;
static u64 ktime_get_ns(void) { clock_reads++; return now; }
static int system_wq, callback_result, queued, sends, signalled;
static struct work_struct *pending_work;
static void queue_work(int q, struct work_struct *w)
{
	assert(q == system_wq && !pending_work);
	pending_work = w;
	queued++;
}
static int dma_fence_add_callback(struct dma_fence *f, struct dma_fence_cb *cb,
				  void (*fn)(struct dma_fence *, struct dma_fence_cb *))
{
	cb->fn = fn;
	return callback_result;
}
static void dma_fence_put(struct dma_fence *f) { f->puts++; }
static void xe_gt_tlb_invalidation_fence_init(struct xe_gt *gt,
					      struct xe_gt_tlb_invalidation_fence *f, bool stack)
{
	assert(!stack);
	f->base.ops = &invalidation_fence_ops;
	f->bsxe_origin_gt = gt->id;
	f->bsxe_pt = NULL;
}
static void xe_gt_tlb_invalidation_fence_signal(struct xe_gt_tlb_invalidation_fence *f)
{
	assert(f->base.error);
	signalled++;
}
static void xe_gt_tlb_invalidation_range(struct xe_gt *gt, struct xe_gt_tlb_invalidation_fence *f,
					 u64 start, u64 end, u32 asid)
{
	assert(gt->id == 0 && start == 0x1000 && end == 0x3000 && asid == 53);
	f->bsxe_request_time = now + 4;
	sends++;
}

/* PT producer functions */
/* Held TLB reader */

static struct bsxe_pt_trace read_pt(struct dma_fence *f, bool completed, int expected_gt)
{
	struct bsxe_pt_trace out;
	unsigned int seq;
	unsigned long long request, pending_ns;
	memset(&out, 0xaf, sizeof(out));
	assert(bsxe_fault_tlb_object(f, completed, &seq, &request, &pending_ns, &out) == expected_gt);
	return out;
}

int main(void)
{
	struct xe_gt gt = {};
	struct drm_sched_fence job = {
		.scheduled = { .timestamp = 31, .flags = 2 },
		.finished = { .ops = &scheduler_ops, .context = 53, .seqno = 299, .timestamp = 123, .flags = 2 },
	};
	struct invalidation_fence pt = {};
	invalidation_fence_init(&gt, &pt, &job.finished, 0x1000, 0x3000, 53);
	assert(!queued && !sends && !job.finished.puts && !read_pt(&pt.base.base, false, 0).path);
	now = 130;
	pt.cb.fn(&job.finished, &pt.cb);
	assert(queued == 1 && !sends && job.finished.puts == 1);
	memset(&job, 0, sizeof(job));
	now = 180;
	pending_work->fn(pending_work);
	pending_work = NULL;
	struct bsxe_pt_trace a = read_pt(&pt.base.base, true, 0);
	assert(a.path == BSXE_PT_DEFERRED && a.sched_finished && a.context == 53 && a.seqno == 299);
	assert(a.scheduled_ns == 31 && a.finished_ns == 123 && a.enqueue_ns == 130 && a.work_ns == 180);
	assert(sends == 1 && pt.base.bsxe_request_time == 184);

	struct dma_fence stub = { .context = 91, .timestamp = 9, .flags = 2 };
	struct invalidation_fence immediate = {};
	callback_result = -ENOENT;
	now = 205;
	invalidation_fence_init(&gt, &immediate, &stub, 0x1000, 0x3000, 53);
	a = read_pt(&immediate.base.base, true, 0);
	assert(a.path == BSXE_PT_INLINE && !a.sched_finished && !a.scheduled_ns && a.context == 91);
	assert(a.finished_ns == 9 && !a.enqueue_ns && a.work_ns == 205 && stub.puts == 1);
	assert(queued == 1 && sends == 2);

	struct invalidation_fence failed = {};
	struct dma_fence error = { .context = 92, .error = -EIO };
	callback_result = 0;
	invalidation_fence_init(&gt, &failed, &error, 0x1000, 0x3000, 53);
	failed.cb.fn(&error, &failed.cb);
	a = read_pt(&failed.base.base, true, 0);
	assert(a.path == BSXE_PT_DEFERRED && !a.finished_ns && !a.work_ns && !a.enqueue_ns);
	assert(failed.base.base.error == -EIO && signalled == 1 && error.puts == 1 && sends == 2);

	struct xe_gt_tlb_invalidation_fence direct = {.base.ops = &invalidation_fence_ops};
	assert(!read_pt(&direct.base, true, 0).path && !read_pt(&stub, true, -1).path);
	assert(!read_pt(&pt.base.base, false, 0).path);

	/* A disabled observer still dispatches and drops the parent's reference on the native path. */
	bsxe_gpu_stats = 0;
	unsigned clocks = clock_reads;
	struct invalidation_fence quiet = {};
	struct dma_fence parent = { .context = 95 };
	invalidation_fence_init(&gt, &quiet, &parent, 0x1000, 0x3000, 53);
	quiet.cb.fn(&parent, &quiet.cb);
	assert(pending_work && parent.puts == 1 && queued == 2);
	pending_work->fn(pending_work);
	assert(sends == 3 && !quiet.base.bsxe_pt && !quiet.bsxe_trace.path && clock_reads == clocks);
	return 0;
}
