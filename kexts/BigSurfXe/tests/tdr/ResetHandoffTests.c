// Compile the built xe TDR, restart and worker against an ordered workqueue, one pending job
// and two engines. The GuC can leave a job unstarted or lose a schedule-disable acknowledgement.
#include <assert.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <sys/types.h>
typedef uint32_t u32;
typedef uint64_t u64;
#ifdef RESET_DRILL
typedef int atomic_t;
#define ATOMIC_INIT(x) (x)
static int atomic_cmpxchg(int *v, int expected, int value)
{ int old = *v; if (old == expected) *v = value; return old; }
#endif
#define container_of(ptr, type, member) ((type *)((char *)(ptr) - offsetof(type, member)))
enum xe_hw_engine_id { ENGINE0, ENGINE1, ENGINES };
enum drm_gpu_sched_stat { DRM_GPU_SCHED_STAT_NOMINAL };
struct xe_hw_engine { unsigned reg_sr; };
struct xe_uc { int wopcm; };
struct work_struct { bool pending; };
struct xe_gt {
    struct xe_uc uc;
    unsigned reg_sr;
    struct xe_hw_engine engines[ENGINES];
    struct { struct work_struct worker; } reset;
};
struct xe_device { struct { bool captured; } devcoredump; bool wedged; };
struct xe_guc { int id; };
struct xe_gpu_scheduler { int starts; };
struct xe_file { const char *process_name; pid_t pid; };
struct xe_vm { struct xe_file *xef; };
struct xe_exec_queue {
    struct xe_gt *gt;
    struct { struct xe_gpu_scheduler sched; int id; } *guc;
    struct xe_vm *vm;
    struct { unsigned job_timeout_ms; } sched_props;
    unsigned flags, refs, logical_mask;
    bool banned, cleanup, destroyed, registered, checking, reset;
};
struct drm_sched_job { int karma; };
struct xe_sched_job {
    struct drm_sched_job drm;
    struct xe_exec_queue *q;
    bool started;
    int error;
    u64 sample_timestamp;
};

static struct xe_device dev;
static struct xe_guc guc_double;
static struct xe_sched_job *pending;
static int refs, resets, failed_resets, attempts, restart_stages, wait_count, lost_reply, reset_prepared;
static u32 saved_clock = 5000, switched_out_clock = 5000;
static int stop_on_wait, reset_on_sample, enables, wedge_policy_checks;
int xe_guc_exec_queue_reset_handler(struct xe_guc *, u32 *, u32);
#define BSXE_D2_ONLY(...) __VA_ARGS__
#define EXEC_QUEUE_FLAG_KERNEL 1ul
#define EXEC_QUEUE_FLAG_VM 2ul
#define gt_to_xe(gt) (&dev)
#define guc_to_xe(guc) (&dev)
#define guc_to_gt(guc) (pending->q->gt)
#define exec_queue_to_guc(q) (&guc_double)
#define xe_device_wedged(xe) ((xe)->wedged)
#define xe_device_uc_enabled(xe) 1
#define xe_fault_inject_gt_reset() 0
#define xe_uc_reset_prepare(uc) reset_prepared
#define xe_pm_runtime_get_noresume(xe) (++refs)
#define xe_pm_runtime_put(xe) assert(refs-- > 0)
static bool queue_reset_work(struct work_struct *w)
{ bool was_pending = w->pending; w->pending = true; return !was_pending; }
#define queue_work(wq,w) queue_reset_work(w)
#define IS_SRIOV_VF(xe) 0
#define IS_SRIOV_PF(xe) 0
#define vf_gt_restart(gt) 0
#define xe_gt_is_media_type(gt) 0
#define xe_lmtt_init_hw(lmtt) ((void)0)
#define xe_gt_sriov_pf_init_hw(gt) ((void)0)
#define xe_gt_sriov_pf_restart(gt) ((void)0)
#define xe_pat_init(gt) ((void)0)
#define xe_gt_enable_host_l2_vram(gt) ((void)0)
#define xe_gt_mcr_set_implicit_defaults(gt) ((void)0)
#define for_each_hw_engine(hwe,gt,id) for (id = ENGINE0; id < ENGINES && ((hwe) = &(gt)->engines[id]); id++)
#define xe_hw_engine_enable_ring(hwe) ((void)0)
#define xe_wopcm_init(wopcm) 0
#define xe_uc_sanitize_reset(uc) 0
#define xe_uc_init_hw(uc) 0
#define xe_mocs_init(gt) ((void)0)
#define xe_reg_sr_apply_mmio(sr,gt) (++*(sr))
#define xe_gt_apply_ccs_mode(gt) (++restart_stages)
#define xe_gt_sanitize_freq(gt) ((void)0)
static int resume_guc(struct xe_gt *gt)
{
    assert(refs == 1 && restart_stages == resets);
    for (unsigned i = 0; i < ENGINES; i++)
        assert(gt->engines[i].reg_sr == (unsigned)resets);
    return 0;
}
#define xe_uc_start(unit) resume_guc(container_of(unit, struct xe_gt, uc))
#define xe_gt_sanitize(gt) assert(refs == 1)
#define XE_FORCEWAKE_ALL 1
#define xe_force_wake_get(fw,domains) 1u
#define xe_force_wake_ref_has_domain(ref,domain) ((ref) == (domain))
#define xe_force_wake_put(fw,ref) ((void)(ref))
#define xe_uc_gucrc_disable(uc) ((void)0)
#define xe_uc_stop_prepare(uc) ((void)0)
#define xe_gt_pagefault_reset(gt) ((void)0)
#define xe_uc_stop(uc) ((void)0)
#define xe_gt_tlb_invalidation_reset(gt) ((void)0)
#define do_gt_reset(gt) (++resets, 0)
#define XE_WARN_ON(expr) ((void)(expr))
#define bsxe_cnt_gt_reset() (++attempts)
#define bsxe_cnt_gt_reset_failure() (++failed_resets)
#define xe_device_declare_wedged(xe) (assert(pending->q->cleanup && pending->error), (xe)->wedged = true)
static void note(const void *source, const char *fmt, ...) { (void)source; (void)fmt; }
#define xe_gt_info note
#define xe_gt_notice note
#define xe_gt_warn note
#define xe_gt_err note
#define xe_gt_dbg note
#define xe_gt_WARN(gt,cond,msg) ((void)(cond))
#define ERR_PTR(err) ((void *)(intptr_t)(err))
#define bsxe_tdr_report(q,job) ((void)0)
#define bsxe_tdr_verdict(q,what,ban) ((void)0)
#define bsxe_cnt_job_timeout() ((void)0)
#define to_xe_sched_job(j) container_of(j,struct xe_sched_job,drm)
#define test_bit(bit,ptr) 0
#define xe_sched_add_pending_job(s,j) (pending = (j))
#define xe_sched_submission_start(s) (++(s)->starts)
#define xe_sched_submission_stop(s) ((void)0)
#define exec_queue_reset(q) ((q)->reset)
#define unlikely(x) (x)
#define g2h_exec_queue_lookup(guc,id) (pending->q)
#define xe_hw_engine_class_to_str(class) "render"
#define trace_xe_exec_queue_reset(q) ((void)0)
#define bsxe_cnt_engine_reset() ((void)0)
#define set_exec_queue_reset(q) ((q)->reset = true)
#define exec_queue_banned(q) ((q)->banned)
#define exec_queue_killed_or_banned_or_wedged(q) ((q)->banned || dev.wedged)
#define exec_queue_destroyed(q) ((q)->destroyed)
#define exec_queue_killed(q) 0
#define exec_queue_registered(q) ((q)->registered)
#define xe_guc_capture_get_matching_and_lock(q) 0
#define xe_engine_snapshot_capture_for_queue(q) ((void)0)
#define guc_submit_hint_wedged(guc) (++wedge_policy_checks, dev.wedged)
#define wait_event_timeout(wq,cond,t) (++wait_count == 2 && lost_reply ? 0 : 1)
#define xe_guc_read_stopped(guc) ((void)(guc), reset_prepared || (stop_on_wait && wait_count == stop_on_wait))
#define set_exec_queue_check_timeout(q) ((q)->checking = true)
#define clear_exec_queue_check_timeout(q) ((q)->checking = false)
static u32 read_saved_clock(void)
{
    struct xe_exec_queue *q = pending->q;
    // The notification lands after TDR sampled RESET but before it clears CHECK_TIMEOUT.
    if (q->checking && reset_on_sample) {
        u32 id = q->guc->id;
        reset_on_sample = 0;
        assert(xe_guc_exec_queue_reset_handler(&guc_double, &id, 1) == 0);
        assert(q->cleanup);
    }
    return saved_clock;
}
#define disable_scheduling(q,skip) (saved_clock = switched_out_clock)
#define enable_scheduling(q) (++enables)
#define smp_rmb() ((void)0)
#define xe_devcoredump(...) ((void)0)
#define set_exec_queue_extra_ref(q) ((void)0)
#define xe_exec_queue_get(q) (++(q)->refs)
#define xe_sched_tdr_queue_imm(s) ((void)0)
#define xe_sched_job_started(j) ((j)->started)
#define xe_sched_job_seqno(j) 2u
#define xe_sched_job_lrc_seqno(j) 1u
#define xe_lrc_ctx_timestamp(lrc) read_saved_clock()
#define xe_lrc_ctx_job_timestamp(lrc) 0u
#define xe_gt_assert(gt,cond) assert(cond)
#define MSEC_PER_SEC 1000u
#define U32_MAX UINT32_MAX
#define xe_gt_clock_interval_to_ms(gt,d) (d)
#define mul_u64_u32_div(a,b,c) ((uint64_t)(a)*(b)/(c))
#define trace_xe_sched_job_timedout(j) ((void)0)
#define xe_sched_invalidate_job(j,threshold) (++(j)->drm.karma > (threshold))
#define set_exec_queue_banned(q) ((q)->banned = true)
#define __deregister_exec_queue(guc,q) ((q)->destroyed = true)
#define xe_hw_fence_irq_stop(irq) ((void)0)
#define xe_hw_fence_irq_start(irq) ((void)0)
#define xe_guc_exec_queue_trigger_cleanup(q) ((q)->cleanup = true)
#define spin_lock(lock) ((void)0)
#define spin_unlock(lock) ((void)0)
#define list_for_each_entry(j,head,member) for ((j) = pending; (j); (j) = NULL)
#define xe_sched_job_set_error(j,e) ((j)->error = (e))

#include "production.inc"

static void run_worker(struct xe_gt *gt)
{
    assert(gt->reset.worker.pending && refs == 1);
    gt->reset.worker.pending = false;
    gt_reset_worker(&gt->reset.worker);
    assert(refs == 0);
}

// A running 6.14 context may advance its saved clock only when GuC switches it out.
// Compare separate watchdogs on the same job, including reset_prepare waking a pending wait.
static void test_watchdog_samples(void)
{
    struct xe_gt gt = {0};
    struct xe_exec_queue q = {.gt = &gt, .registered = true, .sched_props.job_timeout_ms = 5000};
    typeof(*q.guc) ge = {0};
    q.guc = &ge;
    struct xe_sched_job job = {.q = &q, .started = true, .sample_timestamp = UINT64_MAX};
    pending = &job;
    saved_clock = switched_out_clock = 0;
    guc_exec_queue_timedout_job(&job.drm);
    assert(wait_count == 0 && !q.banned && job.sample_timestamp == 0);
    saved_clock = 1000;
    guc_exec_queue_timedout_job(&job.drm);
    assert(wait_count == 0 && !q.banned && job.sample_timestamp == 1000);
    reset_prepared = 1;
    guc_exec_queue_timedout_job(&job.drm);
    assert(wait_count == 0 && !q.banned && !job.error);
    reset_prepared = 0;

    for (int reply = 1; reply <= 2; ++reply) {
        wait_count = 0;
        stop_on_wait = reply;
        switched_out_clock = 1000;
        guc_exec_queue_timedout_job(&job.drm);
        assert(wait_count == reply && !q.banned && !q.cleanup && !q.refs);
        assert(!gt.reset.worker.pending && !job.drm.karma && !job.error);
        // GT stop clears transient scheduling bits before restart.
        q.checking = false;
    }
    stop_on_wait = 0;
    switched_out_clock = 1100;
    guc_exec_queue_timedout_job(&job.drm);
    assert(enables == 1 && !q.banned && !job.drm.karma && job.sample_timestamp == 1100);
    assert(wedge_policy_checks == 0);

    guc_exec_queue_timedout_job(&job.drm);
    assert(q.banned && q.cleanup && job.drm.karma == 1 && job.error == -ETIME);
}

static void test_notification_during_rearm(void)
{
    struct xe_gt gt = {0};
    struct xe_exec_queue q = {.gt = &gt, .registered = true, .sched_props.job_timeout_ms = 5000};
    typeof(*q.guc) ge = {0};
    q.guc = &ge;
    struct xe_sched_job job = {.q = &q, .started = true, .sample_timestamp = UINT64_MAX};
    pending = &job;
    saved_clock = switched_out_clock = 1000;
    guc_exec_queue_timedout_job(&job.drm);
    reset_on_sample = 1;
    switched_out_clock += 100;
    guc_exec_queue_timedout_job(&job.drm);
    assert(!reset_on_sample && q.reset && q.cleanup && !q.banned);
    guc_exec_queue_timedout_job(&job.drm);
    assert(q.banned && job.error == -EIO);
    saved_clock = switched_out_clock = 5000;
    wait_count = 0;
}

int main(void)
{
    test_watchdog_samples();
    test_notification_during_rearm();
    struct xe_gt gt = {0};
    struct xe_file file = { .process_name = "ordinary-client" };
    struct xe_vm vm = { .xef = &file };
    struct xe_exec_queue q = { .gt = &gt, .registered = true, .vm = &vm, .sched_props.job_timeout_ms = 5000 };
    typeof(*q.guc) ge = {0};
    q.guc = &ge;
    struct xe_sched_job job = { .q = &q };
    pending = &job;
    guc_exec_queue_timedout_job(&job.drm);
    assert(!q.banned && job.drm.karma == 1 && gt.reset.worker.pending);
    xe_gt_reset_async(&gt);
    assert(refs == 1);
    run_worker(&gt);
    assert(resets == 1 && attempts == 1 && failed_resets == 0);
    reset_prepared = 1;
    xe_gt_reset_async(&gt);
    assert(!gt.reset.worker.pending && refs == 0);
    reset_prepared = 0;

    q.flags = EXEC_QUEUE_FLAG_VM;
    q.banned = true;
    guc_exec_queue_timedout_job(&job.drm);
    assert(!gt.reset.worker.pending && q.cleanup && job.error == -ETIME);

    q.flags = EXEC_QUEUE_FLAG_KERNEL;
    q.banned = q.destroyed = q.cleanup = false;
    job.drm.karma = 2;
    job.started = true;
    guc_exec_queue_timedout_job(&job.drm);
    assert(q.banned && q.cleanup && dev.wedged && !gt.reset.worker.pending);

    dev.wedged = false;
    q.flags = 0;
    q.banned = q.destroyed = q.cleanup = false;
    wait_count = 0;
#ifdef RESET_DRILL
    file.process_name = "xe-timeout-clien";
#else
    lost_reply = 1;
#endif
    guc_exec_queue_timedout_job(&job.drm);
    assert(q.banned && q.refs && gt.reset.worker.pending);
    run_worker(&gt);
    assert(resets == 2 && attempts == 2 && !failed_resets && !dev.wedged);
    xe_gt_reset_async(&gt);
    dev.wedged = true;
    run_worker(&gt);
    assert(resets == 2 && refs == 0);
    puts("unstarted dispatch, banned VM, exhausted kernel job, lost disable reply and reset PM handoff passed");
}
