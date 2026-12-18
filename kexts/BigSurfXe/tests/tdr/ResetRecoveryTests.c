/*
 * Production xe reset functions with deterministic hardware doubles. The runner inserts the fork-edited GuC reset
 * notification/failure handlers, GT reset sequence, and GuC queue stop/start functions. Doubles return the outcomes
 * the hardware can produce: context reset success/failure and GT reset/restart success/failure. No GPU command runs.
 */
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint32_t u32;
typedef uint8_t u8;
#define unlikely(x) (x)
#define READ_ONCE(x) (x)
#define BSXE_D2_ONLY(...) __VA_ARGS__
#define XE_FORCEWAKE_ALL 0xffu
#define EXEC_QUEUE_FLAG_KERNEL (1u << 0)
#define EXEC_QUEUE_FLAG_VM (1u << 1)
#define EXEC_QUEUE_STATE_WEDGED (1u << 2)
#define EXEC_QUEUE_STATE_BANNED (1u << 3)
#define EXEC_QUEUE_STATE_KILLED (1u << 4)
#define EXEC_QUEUE_STATE_DESTROYED (1u << 5)
#define EXEC_QUEUE_STATE_SUSPENDED (1u << 6)
#define ERR_PTR(e) ((void *)(intptr_t)(e))
#define XE_WARN_ON(x) ((void)(x))
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "CHECK failed line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
#define CHECK_EQ(a,b) CHECK((a) == (b))

struct xe_device { int wedged, uc_enabled, display_owner; };
struct xe_uc { int dummy; };
struct xe_gt { struct xe_device *xe; struct xe_uc uc; };
struct xe_sched_job { int started, completed, invalidates; struct { unsigned head; } ptrs[1]; };
struct xe_gpu_scheduler {
    struct { bool pause_submit; } base;
    struct xe_sched_job *first;
    int stopped, started, cleanups, resubmits, tdr_resumes;
};
struct xe_lrc { struct { unsigned tail; } ring; int idle; unsigned head, context_tail; };
struct xe_guc_exec_queue {
    struct xe_gpu_scheduler sched;
    int id, suspend_pending;
    unsigned state;
    uint64_t resume_time;
};
struct xe_exec_queue {
    struct xe_gt *gt;
    struct xe_guc_exec_queue *guc;
    struct xe_lrc *lrc[1];
    unsigned class, logical_mask, flags;
    int width;
    int reset, banned, registered, extra_ref, destroyed, is_lr, suspended;
    int refs, finis, cleanup_calls, suspend_signals;
};
struct xe_guc { struct xe_gt *gt; };

static struct xe_exec_queue *lookup[256];
static int engine_resets, engine_reset_failures, gt_resets, gt_reset_failures;
static int gt_async, forcewake_gets, forcewake_puts, pm_gets, pm_puts, wedged_declares, uc_starts;
static int fault_gt_reset, forcewake_ok = 1, reset_error, restart_error;
static char order[128];
static size_t order_n;

static void mark(char c) { if (order_n + 1 < sizeof order) order[order_n++] = c; order[order_n] = 0; }
static void reset_doubles(void)
{
    memset(lookup, 0, sizeof lookup);
    engine_resets = engine_reset_failures = gt_resets = gt_reset_failures = 0;
    gt_async = forcewake_gets = forcewake_puts = pm_gets = pm_puts = wedged_declares = uc_starts = 0;
    fault_gt_reset = reset_error = restart_error = 0;
    forcewake_ok = 1;
    order_n = 0;
    order[0] = 0;
}

void bsxe_cnt_engine_reset(void) { ++engine_resets; }
void bsxe_cnt_engine_reset_failure(void) { ++engine_reset_failures; }
void bsxe_cnt_gt_reset(void) { ++gt_resets; }
void bsxe_cnt_gt_reset_failure(void) { ++gt_reset_failures; }
static struct xe_gt *guc_to_gt(struct xe_guc *guc) { return guc->gt; }
static struct xe_exec_queue *g2h_exec_queue_lookup(struct xe_guc *guc, u32 id) { (void)guc; return id < 256 ? lookup[id] : NULL; }
static const char *xe_hw_engine_class_to_str(unsigned c) { (void)c; return "rcs"; }
static void xe_gt_info(struct xe_gt *gt, const char *fmt, ...) { (void)gt; (void)fmt; }
static void xe_gt_err(struct xe_gt *gt, const char *fmt, ...) { (void)gt; (void)fmt; }
static void trace_xe_exec_queue_reset(struct xe_exec_queue *q) { (void)q; }
static void trace_xe_exec_queue_stop(struct xe_exec_queue *q) { (void)q; }
static void trace_xe_exec_queue_resubmit(struct xe_exec_queue *q) { (void)q; }
static void set_exec_queue_reset(struct xe_exec_queue *q) { q->reset = 1; }
static int exec_queue_banned(struct xe_exec_queue *q) { return q->banned; }
static void set_exec_queue_banned(struct xe_exec_queue *q) { q->banned = 1; q->guc->state |= EXEC_QUEUE_STATE_BANNED; }
static void xe_guc_exec_queue_trigger_cleanup(struct xe_exec_queue *q) { ++q->cleanup_calls; ++q->guc->sched.cleanups; }
static void xe_gt_reset_async(struct xe_gt *gt) { (void)gt; ++gt_async; }

static void xe_sched_submission_stop(struct xe_gpu_scheduler *s) { s->base.pause_submit = true; ++s->stopped; }
static int exec_queue_registered(struct xe_exec_queue *q) { return q->registered; }
static int exec_queue_extra_ref(struct xe_exec_queue *q) { return q->extra_ref; }
static int xe_exec_queue_is_lr(struct xe_exec_queue *q) { return q->is_lr; }
static void xe_exec_queue_put(struct xe_exec_queue *q) { --q->refs; }
static int exec_queue_destroyed(struct xe_exec_queue *q) { return q->destroyed; }
static void __guc_exec_queue_fini(struct xe_guc *guc, struct xe_exec_queue *q) { (void)guc; ++q->finis; }
static void set_exec_queue_suspended(struct xe_exec_queue *q) { q->suspended = 1; }
static void suspend_fence_signal(struct xe_exec_queue *q) { ++q->suspend_signals; }
static void atomic_and(unsigned mask, unsigned *p) { *p &= mask; }
static struct xe_sched_job *xe_sched_first_pending_job(struct xe_gpu_scheduler *s) { return s->first; }
static int xe_sched_job_started(struct xe_sched_job *j) { return j->started; }
static int xe_sched_job_completed(struct xe_sched_job *j) { return j->completed; }
static int xe_sched_invalidate_job(struct xe_sched_job *j, int limit) { (void)limit; return ++j->invalidates > 2; }
static void trace_xe_sched_job_ban(struct xe_sched_job *j) { (void)j; }
static int xe_lrc_ring_is_idle(struct xe_lrc *lrc) { return lrc->idle; }
static int exec_queue_killed_or_banned_or_wedged(struct xe_exec_queue *q) { return q->banned; }
static unsigned xe_lrc_ring_head(struct xe_lrc *lrc) { return lrc->head; }
static void xe_lrc_set_ring_tail(struct xe_lrc *lrc, unsigned tail) { lrc->context_tail = tail; }
static void xe_sched_resubmit_jobs(struct xe_gpu_scheduler *s) { ++s->resubmits; }
static void xe_sched_submission_start(struct xe_gpu_scheduler *s) { s->base.pause_submit = false; ++s->started; }
static void xe_sched_submission_resume_tdr(struct xe_gpu_scheduler *s) { ++s->tdr_resumes; }

static struct xe_device *gt_to_xe(struct xe_gt *gt) { return gt->xe; }
static int xe_device_wedged(struct xe_device *xe) { return xe->wedged; }
static int xe_device_uc_enabled(struct xe_device *xe) { return xe->uc_enabled; }
static void xe_pm_runtime_get(struct xe_device *xe) { (void)xe; ++pm_gets; mark('P'); }
static void xe_pm_runtime_put(struct xe_device *xe) { (void)xe; ++pm_puts; mark('p'); }
static int xe_fault_inject_gt_reset(void) { return fault_gt_reset; }
static void xe_gt_sanitize(struct xe_gt *gt) { (void)gt; mark('S'); }
static void *gt_to_fw(struct xe_gt *gt) { return gt; }
static unsigned xe_force_wake_get(void *fw, unsigned domains) { (void)fw; (void)domains; ++forcewake_gets; mark('F'); return forcewake_ok ? XE_FORCEWAKE_ALL : 0; }
static int xe_force_wake_ref_has_domain(unsigned ref, unsigned domains) { return (ref & domains) == domains; }
static void xe_force_wake_put(void *fw, unsigned ref) { (void)fw; (void)ref; ++forcewake_puts; mark('f'); }
static void xe_uc_gucrc_disable(struct xe_uc *uc) { (void)uc; mark('R'); }
static void xe_uc_stop_prepare(struct xe_uc *uc) { (void)uc; mark('Q'); }
static void xe_gt_pagefault_reset(struct xe_gt *gt) { (void)gt; mark('A'); }
static void xe_uc_stop(struct xe_uc *uc) { (void)uc; mark('U'); }
static void xe_gt_tlb_invalidation_reset(struct xe_gt *gt) { (void)gt; mark('T'); }
static int do_gt_reset(struct xe_gt *gt) { (void)gt; mark('G'); return reset_error; }
static int do_gt_restart(struct xe_gt *gt) { (void)gt; mark('D'); return restart_error; }
static int xe_uc_start(struct xe_uc *uc) { (void)uc; ++uc_starts; mark('u'); return 0; }
static void xe_device_declare_wedged(struct xe_device *xe) { xe->wedged = 1; ++wedged_declares; mark('W'); }

// ACTUAL_RESET_HANDLER
// ACTUAL_RESET_FAILURE_HANDLER
// ACTUAL_GT_RESET
// ACTUAL_QUEUE_STOP
// ACTUAL_QUEUE_START

static void init_queue(struct xe_exec_queue *q, struct xe_guc_exec_queue *g, struct xe_lrc *lrc, struct xe_gt *gt, int id)
{
    memset(q, 0, sizeof *q);
    memset(g, 0, sizeof *g);
    memset(lrc, 0, sizeof *lrc);
    q->gt = gt;
    q->guc = g;
    q->lrc[0] = lrc;
    q->width = 1;
    q->registered = 1;
    q->refs = 1;
    g->id = id;
    lrc->idle = 1;
    lrc->ring.tail = 99;
}

static void test_engine_reset_notification(void)
{
    reset_doubles();
    struct xe_device xe = {.uc_enabled = 1, .display_owner = 77};
    struct xe_gt gt = {.xe = &xe};
    struct xe_guc guc = {.gt = &gt};
    struct xe_exec_queue guilty, other;
    struct xe_guc_exec_queue gg, og;
    struct xe_lrc gl, ol;
    init_queue(&guilty, &gg, &gl, &gt, 9);
    init_queue(&other, &og, &ol, &gt, 10);
    lookup[9] = &guilty;
    lookup[10] = &other;
    u32 msg[] = {9};
    CHECK_EQ(xe_guc_exec_queue_reset_handler(&guc, msg, 1), 0);
    CHECK_EQ(engine_resets, 1);
    CHECK(guilty.reset);
    CHECK_EQ(guilty.cleanup_calls, 1);
    CHECK(!other.reset && !other.banned && other.cleanup_calls == 0);
    CHECK_EQ(xe.display_owner, 77);

    guilty.banned = 1;
    guilty.reset = 0;
    guilty.cleanup_calls = 0;
    CHECK_EQ(xe_guc_exec_queue_reset_handler(&guc, msg, 1), 0);
    CHECK_EQ(engine_resets, 2);
    CHECK(guilty.reset);
    CHECK_EQ(guilty.cleanup_calls, 0);
    CHECK_EQ(xe_guc_exec_queue_reset_handler(&guc, msg, 0), -EPROTO);
    CHECK_EQ(engine_resets, 2);
}

static void test_engine_reset_failure_escalates(void)
{
    reset_doubles();
    struct xe_device xe = {.uc_enabled = 1, .display_owner = 55};
    struct xe_gt gt = {.xe = &xe};
    struct xe_guc guc = {.gt = &gt};
    u32 msg[] = {0, 0, 0x1234};
    CHECK_EQ(xe_guc_exec_queue_reset_failure_handler(&guc, msg, 3), 0);
    CHECK_EQ(engine_reset_failures, 1);
    CHECK_EQ(gt_async, 1);
    CHECK_EQ(xe.display_owner, 55);
    CHECK_EQ(xe_guc_exec_queue_reset_failure_handler(&guc, msg, 2), -EPROTO);
    CHECK_EQ(engine_reset_failures, 1);
}

static void test_gt_reset_success_and_failure_policy(void)
{
    reset_doubles();
    struct xe_device xe = {.uc_enabled = 1, .display_owner = 42};
    struct xe_gt gt = {.xe = &xe};
    CHECK_EQ(gt_reset(&gt), 0);
    CHECK_EQ(gt_resets, 1);
    CHECK_EQ(gt_reset_failures, 0);
    CHECK_EQ(pm_gets, 0);
    CHECK_EQ(pm_puts, 0);
    CHECK_EQ(forcewake_gets, 1);
    CHECK_EQ(forcewake_puts, 1);
    CHECK_EQ(strcmp(order, "SFRQAUTGDf"), 0);
    CHECK(!xe.wedged);
    CHECK_EQ(xe.display_owner, 42);

    reset_doubles();
    xe.wedged = 0;
    xe.uc_enabled = 1;
    xe.display_owner = 43;
    reset_error = -EIO;
    CHECK_EQ(gt_reset(&gt), -EIO);
    CHECK_EQ(gt_resets, 1);
    CHECK_EQ(gt_reset_failures, 1);
    CHECK_EQ(wedged_declares, 1);
    CHECK_EQ(pm_gets, 0);
    CHECK_EQ(pm_puts, 0);
    CHECK_EQ(uc_starts, 1);
    CHECK(xe.wedged);
    CHECK_EQ(xe.display_owner, 43);

    reset_doubles();
    xe.wedged = 0;
    xe.uc_enabled = 1;
    forcewake_ok = 0;
    CHECK_EQ(gt_reset(&gt), -ETIMEDOUT);
    CHECK_EQ(gt_reset_failures, 1);
    CHECK_EQ(wedged_declares, 1);
    CHECK_EQ(forcewake_puts, 1);
}

static void test_gt_reset_queue_ban_and_unrelated_continuity(void)
{
    reset_doubles();
    struct xe_device xe = {.uc_enabled = 1, .display_owner = 81};
    struct xe_gt gt = {.xe = &xe};
    struct xe_guc guc = {.gt = &gt};
    struct xe_exec_queue guilty, other;
    struct xe_guc_exec_queue gg, og;
    struct xe_lrc gl, ol;
    struct xe_sched_job hung = {.started = 1, .completed = 0};
    // The other queue has been submitted to GuC but has not started executing.
    struct xe_sched_job waiting = {.ptrs = {{.head = 0x40}}};
    init_queue(&guilty, &gg, &gl, &gt, 1);
    init_queue(&other, &og, &ol, &gt, 2);
    guilty.guc->sched.first = &hung;
    other.guc->sched.first = &waiting;
    ol.head = 0x38;
    ol.context_tail = ol.ring.tail = 0xa0;

    guc_exec_queue_stop(&guc, &guilty);
    guc_exec_queue_stop(&guc, &other);
    CHECK(guilty.banned);
    CHECK_EQ(guilty.cleanup_calls, 1);
    CHECK(!other.banned);
    CHECK_EQ(other.cleanup_calls, 0);

    guc_exec_queue_start(&guilty);
    guc_exec_queue_start(&other);
    CHECK_EQ(guilty.guc->sched.resubmits, 0);
    CHECK_EQ(other.guc->sched.resubmits, 1);
    CHECK_EQ(ol.head, 0x38);
    CHECK_EQ(ol.context_tail, ol.head);
    CHECK_EQ(ol.ring.tail, waiting.ptrs[0].head);
    CHECK_EQ(other.guc->sched.started, 1);
    CHECK_EQ(other.guc->sched.tdr_resumes, 1);
    CHECK_EQ(xe.display_owner, 81);
}

int main(void)
{
    test_engine_reset_notification();
    test_engine_reset_failure_escalates();
    test_gt_reset_success_and_failure_policy();
    test_gt_reset_queue_ban_and_unrelated_continuity();
    puts("reset recovery production paths: pass");
    return 0;
}
