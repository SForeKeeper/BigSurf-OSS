/*
 * Host doubles for glue/xe/bsxe_boost.c: a manual clock (ktime_get_ns), jiffies of 1 ms (nullmoth hz = 1000), a
 * spinlock that counts acquisitions, one delayed work with LinuxKPI's queue semantics (queueing a queued work keeps its
 * deadline and returns false; a running work can queue itself again) that the test runs when its deadline is reached,
 * the GuC PC getters and setter, and runtime-PM references. The setter's results are scripted by the test.
 */
#ifndef BOOST_ENV_H
#define BOOST_ENV_H

#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;

#define READ_ONCE(x) (*(volatile __typeof__(x) *)&(x))
#define WRITE_ONCE(x, v) (*(volatile __typeof__(x) *)&(x) = (v))
#define __printf(a, b) __attribute__((format(printf, a, b)))
#define NSEC_PER_USEC 1000ull
#define NSEC_PER_MSEC 1000000ull

static u64 clock_ns;
static inline int64_t ktime_get_ns(void) { return (int64_t)clock_ns; }   /* s64, as LinuxKPI */
static inline unsigned long nsecs_to_jiffies(u64 ns) { return (unsigned long)((ns + NSEC_PER_MSEC - 1) / NSEC_PER_MSEC); }

/* inited models the shim: a static spinlock is a SYSINIT, and nmx_mtx_lock panics on one taken before it ran */
typedef struct { int held; unsigned taken; int inited; } spinlock_t;
#define DEFINE_SPINLOCK(l) spinlock_t l = { 0, 0, 0 }
static inline void spin_lock(spinlock_t *l) { assert(l->inited); assert(!l->held); l->held = 1; ++l->taken; }
static inline void spin_unlock(spinlock_t *l) { assert(l->held); l->held = 0; }

struct work_struct { int unused; };
struct delayed_work {
	struct work_struct work;
	void (*fn)(struct work_struct *);
	bool queued, running;
	u64 due;
};
struct workqueue_struct { int live; };
static struct workqueue_struct the_wq;
static int wq_allocs, wq_destroys;
#define INIT_DELAYED_WORK(dw, f) do { memset((dw), 0, sizeof(*(dw))); (dw)->fn = (f); } while (0)
static inline struct workqueue_struct *alloc_ordered_workqueue(const char *name, int flags)
{
	(void)name; (void)flags;
	assert(!the_wq.live);
	++wq_allocs;
	the_wq.live = 1;
	return &the_wq;
}
static inline void destroy_workqueue(struct workqueue_struct *wq)
{
	assert(wq == &the_wq && wq->live);
	++wq_destroys;
	wq->live = 0;
}
static inline bool queue_delayed_work(struct workqueue_struct *wq, struct delayed_work *dw, unsigned long delay)
{
	assert(wq == &the_wq && wq->live && dw->fn);
	if (dw->queued)
		return false;
	dw->queued = true;
	dw->due = clock_ns + delay * NSEC_PER_MSEC;
	return true;
}
static inline bool cancel_delayed_work_sync(struct delayed_work *dw)
{
	bool was = dw->queued;
	assert(!dw->running);
	dw->queued = false;
	return was;
}

struct mutex { bool held; };
#define DEFINE_MUTEX(name) struct mutex name
static inline int mutex_trylock(struct mutex *m) { if (m->held) return 0; m->held = true; return 1; }
static inline void mutex_lock(struct mutex *m) { assert(mutex_trylock(m)); }
static inline void mutex_unlock(struct mutex *m) { assert(m->held); m->held = false; }
static inline void usleep_range(unsigned lo, unsigned hi) { (void)hi; clock_ns += lo * NSEC_PER_USEC; }

/* xe: GT0's GuC PC */
struct xe_guc_pc { u32 rp0, rpe, user_requested_min; struct mutex freq_lock; bool freq_ready; };
struct xe_guc_ct { struct mutex lock; };
struct xe_gt { struct { struct { struct xe_guc_pc pc; struct xe_guc_ct ct; } guc; } uc; };
struct xe_device { struct { u8 skip_guc_pc; } info; struct xe_gt gt0; };
static inline struct xe_gt *xe_device_get_gt(struct xe_device *xe, u8 id) { assert(id == 0); return &xe->gt0; }

static void (*pm_wakeup)(void);
static int pm_refs, pm_gets, getter_calls;
static inline void xe_pm_runtime_get(struct xe_device *xe) { (void)xe; ++pm_refs; ++pm_gets; if (pm_wakeup) pm_wakeup(); }
static inline bool xe_pm_runtime_get_if_active(struct xe_device *xe) { xe_pm_runtime_get(xe); return true; }
static inline void xe_pm_runtime_put(struct xe_device *xe) { (void)xe; assert(pm_refs > 0); --pm_refs; }
static inline u32 xe_guc_pc_get_rp0_freq(struct xe_guc_pc *pc) { ++getter_calls; return pc->rp0; }
static inline u32 xe_guc_pc_get_rpe_freq(struct xe_guc_pc *pc) { ++getter_calls; return pc->rpe; }
u32 xe_guc_pc_get_act_freq(struct xe_guc_pc *pc);

#endif
