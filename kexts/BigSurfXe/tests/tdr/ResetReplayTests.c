// A GT reset interrupts two parallel copy jobs after their scheduler callbacks are attached.
// The GuC and engines consume the published work items and ring words from the rebuilt driver.
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
enum { MAX_JOB_SIZE_DW = 64, RING_SIZE = 4096, XE_HW_ENGINE_MAX_INSTANCE = 2 };
#define __packed __attribute__((packed))
#define GENMASK(hi,lo) ((UINT32_MAX >> (31 - (hi))) & (UINT32_MAX << (lo)))
#define FIELD_PREP(mask,v) (((u32)(v) << __builtin_ctz(mask)) & (mask))
#define BIT(n) (1u << (n))
#define REG_BIT BIT
#define REG_FIELD_PREP FIELD_PREP
#define REG_GENMASK GENMASK
#define _XE_REG_DEFS_H_
#include "instructions/xe_mi_commands.h"
#include "scratch.inc"

struct dma_fence;
struct dma_fence_cb { void (*func)(struct dma_fence *, struct dma_fence_cb *); };
struct dma_fence { bool signaled; int error; struct dma_fence_cb *cb; };
struct drm_sched_job { struct dma_fence_cb cb; struct dma_fence finished; };
struct xe_lrc {
    struct { u32 size, tail; } ring;
    u32 desc, head, context_tail, words[RING_SIZE / 4];
};
struct xe_sched_job {
    struct drm_sched_job drm;
    struct xe_sched_job *next;
    struct xe_exec_queue *q;
    struct { u64 batch_addr; u32 head; } ptrs[2];
    struct { bool used; u64 addr, value; } user_fence;
    bool ring_ops_flush_tlb;
    struct dma_fence *fence;
    u32 seqno;
};
struct drm_sched_backend_ops { struct dma_fence *(*run_job)(struct drm_sched_job *); };
struct xe_gpu_scheduler {
    struct {
        struct xe_sched_job *pending_list;
        const struct drm_sched_backend_ops *ops;
        bool pause_submit;
    } base;
    unsigned starts, resumes;
};
struct xe_guc_exec_queue { struct xe_gpu_scheduler sched; u32 wqi_tail, id; u64 resume_time; };
struct xe_exec_queue {
    struct xe_gt *gt;
    struct xe_guc_exec_queue *guc;
    struct xe_lrc *lrc[2];
    struct { void (*emit_job)(struct xe_sched_job *); } *ring_ops;
    int width;
    bool banned, registered, enabled;
};
struct xe_guc { int ct; };
struct xe_device { int unused; };
static struct xe_guc guc_double;
static struct xe_device xe_double;
static struct guc_submit_parallel_scratch scratch;
static unsigned kicks;
struct iosys_map { u8 *vaddr; };

#define container_of(p,t,m) ((t *)((char *)(p) - offsetof(t,m)))
#define to_xe_sched_job(j) container_of(j,struct xe_sched_job,drm)
#define READ_ONCE(x) (x)
#define list_for_each_entry(job,list,member) for ((job) = *(list); (job); (job) = (job)->next)
#define dma_fence_is_signaled(f) ((f)->signaled)
static void drm_sched_job_done(struct drm_sched_job *j, int err)
{
    assert(!j->finished.signaled && err == 0);
    j->finished.signaled = true;
}
#define xe_gt_assert(gt, cond) ((void)(gt), assert(cond))
#define xe_assert xe_gt_assert
#define xe_lrc_ring_head(lrc) ((lrc)->head)
#define xe_lrc_set_ring_tail(lrc,t) ((lrc)->context_tail = (t))
#define exec_queue_killed_or_banned_or_wedged(q) ((q)->banned)
#define xe_sched_submission_start(s) ((s)->base.pause_submit = false, ++(s)->starts)
#define xe_sched_submission_resume_tdr(s) (++(s)->resumes)
#define trace_xe_exec_queue_resubmit(q) ((void)0)
#define xe_sched_job_is_migration(q) false
#define emit_migration_job_gen12(...) assert(false)
#define xe_sched_job_lrc_seqno(job) ((job)->seqno)
#define get_ppgtt_flag(job) BIT(8)
#define lower_32_bits(x) ((u32)(x))
#define upper_32_bits(x) ((u32)((u64)(x) >> 32))
#define xe_lrc_ctx_job_timestamp_ggtt_addr(lrc) ((lrc)->desc + 64)
#define xe_lrc_ctx_timestamp_ggtt_addr(lrc) ((lrc)->desc + 68)
#define xe_lrc_start_seqno_ggtt_addr(lrc) ((lrc)->desc + 72)
#define xe_lrc_seqno_ggtt_addr(lrc) ((lrc)->desc + 76)
#define xe_lrc_descriptor(lrc) ((lrc)->desc)
#define ALIGN(n,a) (((n) + (a) - 1) & ~((a) - 1))
#define IS_ALIGNED(n,a) (!((n) % (a)))
#define lrc_to_xe(lrc) (&xe_double)
#define guc_to_xe(guc) ((void)(guc), &xe_double)
#define guc_to_gt(guc) ((void)(guc), NULL)
#define exec_queue_to_guc(q) (&guc_double)
#define __xe_lrc_ring_map(lrc) ((struct iosys_map){(u8 *)(lrc)->words})
#define xe_lrc_parallel_map(lrc) ((struct iosys_map){(u8 *)&scratch})
#define iosys_map_incr(map,off) ((map)->vaddr += (off))
#define xe_map_memcpy_to(xe,map,off,src,n) ((void)(xe), memcpy((map)->vaddr + (off), src, n))
#define parallel_write(xe,map,field,val) (((struct guc_submit_parallel_scratch *)(map).vaddr)->field = (val))
#define xe_device_wmb(xe) ((void)0)
#define wq_space_until_wrap(q) (WQ_SIZE - (q)->guc->wqi_tail)
#define wq_wait_for_space(q,n) 0
#define wq_noop_append(q) (assert(false), -1)
#define xe_exec_queue_is_parallel(q) ((q)->width > 1)
#define xe_exec_queue_is_lr(q) false
#define exec_queue_registered(q) ((q)->registered)
#define exec_queue_enabled(q) ((q)->enabled)
#define exec_queue_destroyed(q) false
#define exec_queue_pending_disable(q) false
#define exec_queue_banned(q) ((q)->banned)
#define exec_queue_suspended(q) false
#define xe_sched_job_is_error(job) ((job)->fence->error)
#define xe_sched_job_set_error(job,e) ((job)->fence->error = (e))
#define dma_fence_put(f) assert(false)
#define set_exec_queue_pending_enable(q) ((void)0)
#define set_exec_queue_enabled(q) ((q)->enabled = true)
#define trace_xe_exec_queue_scheduling_enable(q) ((void)0)
#define trace_xe_exec_queue_submit(q) ((void)0)
#define trace_xe_sched_job_run(job) ((void)0)
enum { XE_GUC_ACTION_SCHED_CONTEXT = 0x1000, XE_GUC_ACTION_SCHED_CONTEXT_MODE_SET = 0x1001,
       GUC_CONTEXT_ENABLE = 1, G2H_LEN_DW_SCHED_CONTEXT_MODE_SET = 4 };

static void register_exec_queue(struct xe_exec_queue *q)
{
    for (int i = 0; i < q->width; ++i)
        assert(q->lrc[i]->context_tail == q->lrc[i]->head);
    q->registered = true;
}
static void xe_guc_ct_send(int *ct, u32 *action, int len, u32 reply_len, u32 replies)
{
    assert(action[1] == 7);
    if (action[0] == XE_GUC_ACTION_SCHED_CONTEXT) {
        assert(len == 2 && !replies);
        ++kicks;
    } else {
        assert(action[0] == XE_GUC_ACTION_SCHED_CONTEXT_MODE_SET && len == 3);
        assert(action[2] == GUC_CONTEXT_ENABLE && replies == 1);
    }
}

#include "replay.inc"

static u32 ring_word(struct xe_lrc *lrc, u32 byte_offset, unsigned index)
{
    return lrc->words[(byte_offset / 4 + index) % (RING_SIZE / 4)];
}

// The copy job's posted write and completion seqno precede its interrupt. Read them from
// the published span on each engine before signaling the pre-reset hardware fence.
static void consume_job(struct xe_sched_job *job, const u32 *item, const u32 start[2])
{
    assert(item[0] == (WQ_TYPE_MULTI_LRC | (4u << 16)) && item[1] == job->q->lrc[0]->desc);
    assert((item[2] & 0xffff) == job->q->guc->id && !item[3]);
    const u32 tails[] = {((item[2] >> 18) & 0x7ff) * 8, item[4] * 8};
    for (int i = 0; i < job->q->width; ++i) {
        struct xe_lrc *lrc = job->q->lrc[i];
        u32 offset = start[i];
        assert(job->ptrs[i].head == offset);
        // Six timestamp dwords and four start-seqno dwords precede MI_BATCH_BUFFER_START.
        assert(ring_word(lrc, offset, 10) == (MI_BATCH_BUFFER_START | BIT(8) | XE_INSTR_NUM_DW(3)));
        assert(ring_word(lrc, offset, 11) == job->ptrs[i].batch_addr);
        assert(ring_word(lrc, offset, 17) == (MI_STORE_DATA_IMM | MI_SDI_NUM_QW(1)));
        assert(ring_word(lrc, offset, 18) == job->user_fence.addr);
        assert(ring_word(lrc, offset, 20) == job->user_fence.value);
        assert(ring_word(lrc, offset, 22) == (MI_FLUSH_DW | MI_FLUSH_DW_OP_STOREDW | MI_FLUSH_IMM_DW));
        assert(ring_word(lrc, offset, 23) == (xe_lrc_seqno_ggtt_addr(lrc) | MI_FLUSH_DW_USE_GTT));
        assert(ring_word(lrc, offset, 25) == job->seqno && ring_word(lrc, offset, 26) == MI_USER_INTERRUPT);
        assert(tails[i] == (offset + 30 * 4) % RING_SIZE);
    }
    struct dma_fence *f = job->fence;
    assert(!f->signaled && !job->drm.finished.signaled && f->cb == &job->drm.cb);
    f->signaled = true;
    f->cb->func(f, f->cb);
    assert(job->drm.finished.signaled);
}

int main(void)
{
    static const struct drm_sched_backend_ops ops = {guc_exec_queue_run_job};
    struct xe_guc_exec_queue ge = {.sched.base.ops = &ops, .id = 7};
    struct xe_lrc rings[2] = {{.ring = {RING_SIZE, RING_SIZE - 192}, .desc = 0x1000},
                              {.ring = {RING_SIZE, 128}, .desc = 0x2000}};
    struct xe_exec_queue q = {.guc = &ge, .width = 2, .lrc = {&rings[0], &rings[1]}};
    typeof(*q.ring_ops) ring_ops = {emit_job_gen12_copy};
    q.ring_ops = &ring_ops;
    struct dma_fence original_fences[3] = {0};
    struct xe_sched_job jobs[3] = {0};
    u32 starts[3][2], saved_head[2];
    for (int j = 0; j < 3; ++j) {
        struct xe_sched_job *job = &jobs[j];
        job->q = &q;
        job->next = j < 2 ? &jobs[j + 1] : NULL;
        job->fence = &original_fences[j];
        job->seqno = j + 1;
        job->user_fence = (typeof(job->user_fence)){true, 0x8000 + 8u * j, 0xa0u + j};
        for (int i = 0; i < 2; ++i) {
            starts[j][i] = rings[i].ring.tail;
            job->ptrs[i].batch_addr = 0x10000 * (j + 1) + 0x1000 * i;
        }
        struct dma_fence *submitted = ops.run_job(&job->drm);
        assert(submitted == &original_fences[j]);
        submitted->cb = &job->drm.cb;
        submitted->cb->func = drm_sched_job_done_cb;
    }
    consume_job(&jobs[0], scratch.wq, starts[0]);
    ge.sched.base.pending_list = jobs;
    assert(starts[2][0] < starts[1][0] && starts[2][1] > starts[1][1]);
    for (int i = 0; i < 2; ++i) {
        // Hardware saved its head in the signaled job's final instructions. Invalidate the
        // outstanding ring words so that an omitted replay cannot execute the original copy.
        rings[i].head = saved_head[i] = starts[1][i] - 8;
        for (u32 off = starts[1][i]; off != rings[i].ring.tail; off = (off + 4) % RING_SIZE)
            rings[i].words[off / 4] = UINT32_MAX;
    }
    guc_exec_queue_start(&q);
    assert(kicks == 3 && !ge.sched.starts && !ge.sched.resumes);
    q.registered = q.enabled = false;
    memset(&scratch, 0, sizeof(scratch));
    ge.wqi_tail = 0;
    ge.sched.base.pause_submit = true;
    assert(xe_sched_first_pending_job(&ge.sched) == &jobs[1]);
    guc_exec_queue_start(&q);
    assert(kicks == 5 && scratch.wq_desc.tail == 10 * sizeof(u32));
    for (int i = 0; i < 2; ++i)
        assert(rings[i].head == saved_head[i] && rings[i].context_tail == saved_head[i]);

    q.banned = true;
    ge.sched.base.pause_submit = true;
    guc_exec_queue_start(&q);
    assert(kicks == 5);
    q.banned = false;
    for (int j = 1; j < 3; ++j) {
        assert(jobs[j].fence == &original_fences[j]);
        consume_job(&jobs[j], &scratch.wq[(j - 1) * 5], starts[j]);
    }
    ge.sched.base.pause_submit = true;
    assert(!xe_sched_first_pending_job(&ge.sched));
    guc_exec_queue_start(&q);
    assert(kicks == 5 && ge.sched.starts == 3 && ge.sched.resumes == 3);
    puts("parallel GuC work items replayed two rings across wrap and completed both original scheduler fences");
}
