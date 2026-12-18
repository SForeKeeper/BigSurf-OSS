/* SPDX-License-Identifier: MIT */
/*
 * Host fake of the kernel environment the self-test's host-runnable subjects compile against.
 *
 * Subjects compiled on the host, unchanged: FreeBSD linux_schedule.c (pristine and fork-edited), NullMoth
 * bsdcompat nmx_sleep.c (sleepqueue/msleep/cv on XNU event waits), NullMoth bsdcompat nmx_task.c (callouts and
 * taskqueues on XNU kernel threads), NullMoth override linux_rcu.c, FreeBSD
 * ck_epoch.c, plus the real LinuxKPI headers rcupdate.h, srcu.h, pm_runtime.h and NullMoth's machine/atomic.h
 * (kinclude/ pass-through files). Everything else those files include resolves here, in kinclude/.
 *
 * Fidelity rules: every macro that changes the behaviour under test is written as the real header writes it
 * (the line it mirrors is named), and tests/selftest/run_host.py checks those real lines still read that way
 * (fidelity check). Types only need the members the subjects touch; layouts are not part of any test.
 * XNU primitives map onto host_os.h: assert_wait/thread_block/thread_wakeup_prim keep XNU's "asserted
 * before block is never lost" rule; lck_spin_t and mtx are pthread mutexes; CPUs are virtual (one number per
 * thread, moved by bsxe_port_migrate) and there is no preemption control, as on XNU (sched_pin cannot pin).
 */
#ifndef BSXE_HOSTKPI_H
#define BSXE_HOSTKPI_H

#ifndef BSXE_KENV
#error "hostkpi.h is for kenv translation units only (wrappers in tests/selftest/host/kenv_*.c define BSXE_KENV)"
#endif

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <limits.h>
#include <string.h>
#include <strings.h>      /* bzero */
#include <errno.h>
#include <sys/types.h>
#include <sys/queue.h>
#include <sys/signal.h>   /* the SDK sigset_t first; the fake renames its own below */

#include "../host_os.h"

/* ---- sys/cdefs, sys/param, sys/systm (bsdcompat sys/param.h:29 MAXCPU 256) -------------------------------- */
#ifndef __unused
#define __unused __attribute__((unused))
#endif
#ifndef __aligned
#define __aligned(x) __attribute__((aligned(x)))
#endif
#define __diagused __attribute__((unused))
#define __always_inline inline __attribute__((always_inline))
#define likely(x) __builtin_expect(!!(x), 1)
#define unlikely(x) __builtin_expect(!!(x), 0)
#undef MAXCPU
#define MAXCPU 256
#undef PAGE_SIZE
#undef PAGE_SHIFT
#undef PAGE_MASK
#define PAGE_SHIFT 12
#define PAGE_SIZE 4096
#define PAGE_MASK (PAGE_SIZE - 1)
#undef CACHE_LINE_SIZE
#define CACHE_LINE_SIZE 64
#ifndef howmany
#define howmany(x, y) (((x) + ((y) - 1)) / (y))
#endif
#ifndef nitems
#define nitems(x) (sizeof((x)) / sizeof((x)[0]))
#endif
#define CTASSERT(x) _Static_assert(x, "compile-time assertion failed")
#define MPASS(ex) do { if (!(ex)) hos_panic("MPASS " #ex); } while (0)
#define KASSERT(exp, msg) do { if (!(exp)) hos_panic("KASSERT " #exp); } while (0)
#define SCHEDULER_STOPPED() 0              /* bsdcompat sys/systm.h:63 */
#define kdb_active 0                       /* bsdcompat sys/kdb.h:3 */
#define WITNESS_WARN(flags, lock, fmt, ...) do { } while (0)
#define WARN_GIANTOK 0x01
#define WARN_SLEEPOK 0x02
#define DROP_GIANT() do { } while (0)
#define PICKUP_GIANT() do { } while (0)
#define cpu_spinwait() hos_yield()
#ifndef ERESTART
#define ERESTART (-1)                      /* XNU/FreeBSD kernel value; user errno.h hides it */
#endif

int hk_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#define printf hk_printf
#define panic(...) hos_panic("panic")

typedef int64_t sbintime_t;

/* ---- sys/kernel.h (bsdcompat:75-80): hz 1000, ticks counted in milliseconds ----------------------------- */
extern int hz;
int hk_ticks(void);
#define ticks hk_ticks()
struct sysinit_fake;
#define SI_SUB_CPU 0
#define SI_ORDER_ANY 0
#define SYSINIT(uniq, sub, order, func, ident)                                                                  \
	static void __attribute__((constructor)) hk_sysinit_##uniq(void) { func(ident); }
#define SYSUNINIT(uniq, sub, order, func, ident)

/* ---- sys/time.h (bsdcompat:17-28) ------------------------------------------------------------------------ */
#define SBT_1S ((sbintime_t)1 << 32)
#define SBT_1MS (SBT_1S / 1000)
#define SBT_1US (SBT_1S / 1000000)
extern sbintime_t tick_sbt;
static inline sbintime_t mstosbt(int64_t ms) { return ((sbintime_t)(ms / 1000) << 32) + (sbintime_t)((((uint64_t)(ms % 1000)) << 32) / 1000); }
static inline int64_t sbttons(sbintime_t sbt) { return (int64_t)((sbt >> 32) * 1000000000LL) + (int64_t)(((uint64_t)(sbt & 0xffffffffLL) * 1000000000ULL) >> 32); }
sbintime_t sbinuptime(void);
/* sys/callout.h (bsdcompat:20-22) */
#define C_CATCH 0x0200
#define C_ABSOLUTE 0x0400
#define C_HARDCLOCK 0x0800

/* ---- XNU kern/locks.h, kern/clock.h, kern/sched_prim.h (as nmx_sleep.c uses them) ------------------------ */
typedef int wait_result_t;
typedef int wait_interrupt_t;
typedef void *event_t;
typedef int boolean_t_hk;
#ifndef TRUE
#define TRUE 1
#define FALSE 0
#endif
#define THREAD_WAITING (-1)
#define THREAD_AWAKENED 0
#define THREAD_TIMED_OUT 1
#define THREAD_INTERRUPTED 2
#define THREAD_RESTART 3
#define THREAD_UNINT 0
#define THREAD_INTERRUPTIBLE 1
#define THREAD_ABORTSAFE 2
#define THREAD_CONTINUE_NULL ((void *)0)
#define NSEC_PER_SEC 1000000000ULL
#define NSEC_PER_USEC 1000ULL
#define NSEC_PER_MSEC 1000000ULL
wait_result_t assert_wait(event_t event, wait_interrupt_t interruptible);
wait_result_t assert_wait_deadline(event_t event, wait_interrupt_t interruptible, uint64_t deadline);
wait_result_t thread_block(void *continuation);
int thread_wakeup_prim(event_t event, int one_thread, wait_result_t result);
void clock_interval_to_deadline(uint32_t interval, uint64_t scale_factor, uint64_t *result);
void nanoseconds_to_absolutetime(uint64_t nanoseconds, uint64_t *result);
uint64_t hk_mach_absolute_time(void);
#define mach_absolute_time hk_mach_absolute_time
typedef struct hk_spin lck_spin_t;
typedef struct hk_grp lck_grp_t;
#define LCK_ATTR_NULL ((void *)0)
extern lck_grp_t *nmx_lck_grp;
lck_spin_t *lck_spin_alloc_init(lck_grp_t *grp, void *attr);
void lck_spin_free(lck_spin_t *lck, lck_grp_t *grp);
void lck_spin_lock(lck_spin_t *lck);
void lck_spin_unlock(lck_spin_t *lck);

/* ---- sys/lock.h, sys/mutex.h (bsdcompat lock.h:24-56) ----------------------------------------------------- */
struct lock_object {
	const char *lo_name;
	u_int lo_flags;
	void *lo_impl;                 /* host mutex */
};
struct mtx {
	struct lock_object lock_object;
};
#define MTX_DEF 0x0000
#define MTX_SPIN 0x0001
#define MTX_NEW 0x0004
#define MTX_NOWITNESS 0x0008
void mtx_init(struct mtx *m, const char *name, const char *type, int opts);
void mtx_destroy(struct mtx *m);
void mtx_lock(struct mtx *m);
void mtx_unlock(struct mtx *m);
#define mtx_lock_spin(m) mtx_lock(m)
#define mtx_unlock_spin(m) mtx_unlock(m)
uintptr_t nmx_lock_release(struct lock_object *lo);
void nmx_lock_reacquire(struct lock_object *lo, uintptr_t how);

/* ---- sys/condvar.h (bsdcompat condvar.h:5-26), sys/sema.h ------------------------------------------------ */
struct cv {
	const char *cv_description;
	int cv_waiters;
};
void cv_init(struct cv *cvp, const char *desc);
void cv_destroy(struct cv *cvp);
void _cv_wait(struct cv *cvp, struct lock_object *lock);
void _cv_wait_unlock(struct cv *cvp, struct lock_object *lock);
int _cv_wait_sig(struct cv *cvp, struct lock_object *lock);
int _cv_timedwait_sbt(struct cv *cvp, struct lock_object *lock, sbintime_t sbt, sbintime_t pr, int flags);
int _cv_timedwait_sig_sbt(struct cv *cvp, struct lock_object *lock, sbintime_t sbt, sbintime_t pr, int flags);
void cv_signal(struct cv *cvp);
void cv_broadcastpri(struct cv *cvp, int pri);
#define cv_wait(cvp, lock) _cv_wait((cvp), &(lock)->lock_object)
#define cv_timedwait(cvp, lock, timo) _cv_timedwait_sbt((cvp), &(lock)->lock_object, tick_sbt * (timo), 0, C_HARDCLOCK)
struct sema {
	struct mtx sema_mtx;
	struct cv sema_cv;
	int sema_waiters;
	int sema_value;
};

/* ---- sys/sleepqueue.h (bsdcompat sleepqueue.h:9-33) ------------------------------------------------------ */
#define SLEEPQ_SLEEP 0x00
#define SLEEPQ_INTERRUPTIBLE 0x100
struct thread;
void sleepq_lock(const void *wchan);
void sleepq_release(const void *wchan);
void sleepq_add(const void *wchan, struct lock_object *lock, const char *wmesg, int flags, int queue);
void sleepq_set_timeout_sbt(const void *wchan, sbintime_t sbt, sbintime_t pr, int flags);
#define sleepq_set_timeout(wchan, timo) sleepq_set_timeout_sbt((wchan), tick_sbt * (timo), 0, C_HARDCLOCK)
u_int sleepq_sleepcnt(const void *wchan, int queue);
int sleepq_signal(const void *wchan, int flags, int pri, int queue);
int sleepq_broadcast(const void *wchan, int flags, int pri, int queue);
void sleepq_wait(const void *wchan, int pri);
int sleepq_wait_sig(const void *wchan, int pri);
int sleepq_timedwait(const void *wchan, int pri);
int sleepq_timedwait_sig(const void *wchan, int pri);
void sleepq_remove(struct thread *td, const void *wchan);
int sleepq_type(const void *wchan);
int pause(const char *wmesg, int timo);
int pause_sbt(const char *wmesg, sbintime_t sbt, sbintime_t pr, int flags);
/* sys/param.h priority flags */
#define PCATCH 0x100
#define PDROP 0x200

/* ---- sys/proc.h, sys/signalvar.h (bsdcompat proc.h:25-50; only the members the subjects touch) ---------- */
typedef struct { uint32_t bits[4]; } hk_sigset_t;
#define sigset_t hk_sigset_t
#define HK_SIGBIT(sig) ((sig) - 1)
#define SIGISMEMBER(set, sig) (((set).bits[HK_SIGBIT(sig) >> 5] >> (HK_SIGBIT(sig) & 31)) & 1)
#define SIGISEMPTY(set) (((set).bits[0] | (set).bits[1] | (set).bits[2] | (set).bits[3]) == 0)
#define SIGSETOR(set1, set2) do { for (int hk_i = 0; hk_i < 4; hk_i++) (set1).bits[hk_i] |= (set2).bits[hk_i]; } while (0)
#define SIGSETNAND(set1, set2) do { for (int hk_i = 0; hk_i < 4; hk_i++) (set1).bits[hk_i] &= ~(set2).bits[hk_i]; } while (0)
#ifndef SIGKILL
#define SIGKILL 9
#endif
struct proc {
	sigset_t p_siglist;
	int p_pid;
};
struct task_struct;
typedef struct hk_xthread *thread_t;       /* XNU thread_t: the host's kernel-thread record (hostkpi_k.c) */
struct thread {
	thread_t td_xnu;                   /* bsdcompat sys/proc.h:26 */
	struct proc *td_proc;
	struct task_struct *td_lkpi_task;
	int td_tid;
	u_char td_priority;
	int td_pinned;
	sigset_t td_siglist;
	sigset_t td_sigmask;
	int td_rcu_cpu[2];
	void *td_rcu_ra[2];
};
#define PROC_LOCK(p) do { (void)(p); } while (0)
#define PROC_UNLOCK(p) do { (void)(p); } while (0)
void tdsignal(struct thread *td, int sig);
#define thread_lock(td) do { } while (0)       /* bsdcompat proc.h */
#define thread_unlock(td) do { } while (0)
extern void (*nmx_rcu_thread_exit_hook)(struct thread *td);

/* ---- sys/pcpu.h (bsdcompat pcpu.h:6-19), sys/smp.h, sys/sched.h --------------------------------------- */
int nmx_curcpu(void);
#define curcpu nmx_curcpu()
#define PCPU_GET(member) nmx_pcpu_##member()
#define nmx_pcpu_cpuid() nmx_curcpu()
struct thread *nmx_curthread(void);
#define curthread nmx_curthread()
#define DPCPU_DEFINE_STATIC(t, n) static t nmx_dpcpu_##n[256]
#define DPCPU_GET(n) (nmx_dpcpu_##n[curcpu])
#define DPCPU_ID_GET(i, n) (nmx_dpcpu_##n[(i)])
extern int mp_ncpus;
extern int mp_maxid;
#define CPU_FOREACH(i) for ((i) = 0; (i) <= mp_maxid; (i)++)
void nmx_critical_enter(void);
void nmx_critical_exit(void);
#define critical_enter() nmx_critical_enter()
#define critical_exit() nmx_critical_exit()
void sched_pin(void);
void sched_unpin(void);
void sched_prio(struct thread *td, u_char prio);
int sched_is_bound(struct thread *td);
void sched_bind(struct thread *td, int cpu);
void sched_unbind(struct thread *td);
void mi_switch(int flags);
#define SW_VOL 0x0100
#define SWT_RELINQUISH 23
int cpu_number(void);

/* ---- sys/_callout.h, sys/callout.h (bsdcompat; nmx_task.c is compiled here, so layouts are the port's) ---- */
struct callout {
	struct callout *c_next;
	void (*c_func)(void *);
	void *c_arg;
	struct lock_object *c_lock;
	volatile int c_flags;
	volatile uint32_t c_gen;
	volatile int c_running;
	int c_cpu;
	uint64_t c_deadline;
};
#define CALLOUT_ACTIVE 0x0002
#define CALLOUT_PENDING 0x0004
#define CALLOUT_MPSAFE 0x0008
#define CALLOUT_RETURNUNLOCKED 0x0010
#define CALLOUT_SHAREDLOCK 0x0020
#define CS_DRAIN 0x0001
void callout_init(struct callout *c, int mpsafe);
void _callout_init_lock(struct callout *c, struct lock_object *lock, int flags);
int callout_reset_sbt_on(struct callout *c, sbintime_t sbt, sbintime_t prec, void (*func)(void *), void *arg, int cpu,
                         int flags);
#define callout_reset_sbt(c, sbt, pr, fn, arg, flags) callout_reset_sbt_on((c), (sbt), (pr), (fn), (arg), -1, (flags))
int _callout_stop_safe(struct callout *c, int flags);
void nmx_lock_acquire(struct lock_object *lo, int shared);   /* bsdcompat sys/lock.h:58-59 */
void nmx_lock_drop(struct lock_object *lo);

/* ---- sys/_task.h, sys/taskqueue.h, sys/gtaskqueue.h (bsdcompat, the port's NullMoth taskqueue) ------------- */
typedef void task_fn_t(void *context, int pending);
struct task {
	STAILQ_ENTRY(task) ta_link;
	uint16_t ta_pending;
	uint8_t ta_priority;
	uint8_t ta_flags;
	task_fn_t *ta_func;
	void *ta_context;
};
#define TASK_ENQUEUED 0x1
#define TASK_NOENQUEUE 0x2
struct taskqueue;
struct timeout_task {
	struct taskqueue *q;
	struct task t;
	struct callout c;
	int f;
};
#define TASKQUEUE_FAIL_IF_PENDING (1 << 0)
#define TASKQUEUE_FAIL_IF_CANCELING (1 << 1)
typedef void (*taskqueue_enqueue_fn)(void *context);
typedef void (*taskqueue_callback_fn)(void *context);
enum taskqueue_callback_type { TASKQUEUE_CALLBACK_TYPE_INIT, TASKQUEUE_CALLBACK_TYPE_SHUTDOWN };
struct taskqueue *taskqueue_create(const char *name, int mflags, taskqueue_enqueue_fn enqueue, void *context);
struct taskqueue *taskqueue_create_fast(const char *name, int mflags, taskqueue_enqueue_fn enqueue, void *context);
int taskqueue_start_threads(struct taskqueue **tqp, int count, int pri, const char *name, ...);
int taskqueue_enqueue(struct taskqueue *queue, struct task *task);
int taskqueue_enqueue_flags(struct taskqueue *queue, struct task *task, int flags);
int taskqueue_enqueue_timeout_sbt(struct taskqueue *queue, struct timeout_task *timeout_task, sbintime_t sbt,
                                  sbintime_t pr, int flags);
int taskqueue_poll_is_busy(struct taskqueue *queue, struct task *task);
int taskqueue_cancel(struct taskqueue *queue, struct task *task, u_int *pendp);
void taskqueue_drain(struct taskqueue *queue, struct task *task);
void taskqueue_drain_all(struct taskqueue *queue);
void taskqueue_free(struct taskqueue *queue);
void taskqueue_thread_enqueue(void *context);
#define TASK_INIT_FLAGS(task, priority, func, context, flags) do { \
    (task)->ta_pending = 0; (task)->ta_priority = (priority); (task)->ta_flags = (flags); \
    (task)->ta_func = (func); (task)->ta_context = (context); } while (0)
#define TASK_INIT(t, p, f, c) TASK_INIT_FLAGS(t, p, f, c, 0)
extern struct taskqueue *taskqueue_thread;
extern struct taskqueue *taskqueue_fast;
extern struct taskqueue *taskqueue_swi;
extern struct taskqueue *taskqueue_swi_giant;
extern struct taskqueue *linux_irq_work_tq;  /* LinuxKPI linux/irq_work.h:62; hostkpi_start() creates it */
typedef void gtask_fn_t(void *context);
struct gtask {
	struct task gt_task;
	gtask_fn_t *gt_fn;
	void *gt_arg;
};
struct grouptask {
	struct gtask gtask;
	void *gt_taskqueue;
	int gt_cpu;
	char gt_name[32];
};
struct taskqgroup;
/* nmx_sleep.c's msleep/wakeup, as bsdcompat sys/mutex.h:62 and sys/proc.h:78-79 name them */
int nmx_sleep(const void *chan, struct lock_object *lock, int pri, const char *wmesg, int timo);
void nmx_wakeup(const void *chan);
void nmx_wakeup_one(const void *chan);
#define msleep(chan, mtx, pri, wmesg, timo) nmx_sleep((chan), ((mtx) ? &(mtx)->lock_object : NULL), (pri), (wmesg), (timo))
#define wakeup(chan) nmx_wakeup(chan)
#define wakeup_one(chan) nmx_wakeup_one(chan)
#define PWAIT (80 + 28)                    /* bsdcompat sys/priority.h:26 (PRI_MIN_KERN 80) */
#define M_NOWAIT 0x0001                    /* bsdcompat sys/malloc.h:16-19 */
#define M_WAITOK 0x0002
#define M_ZERO 0x0100

/* ---- XNU kernel threads (kern/thread.h): pthreads; the continuation returning ends the thread ------------- */
typedef int kern_return_t;
#define KERN_SUCCESS 0
#define KERN_FAILURE 5
typedef void (*thread_continue_t)(void *parameter, wait_result_t wresult);
kern_return_t kernel_thread_start(thread_continue_t continuation, void *parameter, thread_t *new_thread);
void thread_set_thread_name(thread_t th, const char *name);
void thread_deallocate(thread_t th);
thread_t current_thread(void);
void thread_terminate(thread_t th);

/* ---- sys/malloc.h / linux/slab.h ---------------------------------------------------------------------------- */
void kfree(const void *p);
void *kzalloc_hk(size_t n);

/* ---- linux/compiler.h, linux/types.h, linux/kernel.h, linux/err.h ------------------------------------------- */
#define READ_ONCE(x) (*(const volatile __typeof(x) *)&(x))
#define WRITE_ONCE(x, v) do { *(volatile __typeof(x) *)&(x) = (v); } while (0)
#define barrier() __asm__ __volatile__("" ::: "memory")
#define WARN_ONCE(c, ...) (c)
#ifndef container_of
#define container_of(ptr, type, member) ((type *)(void *)((char *)(ptr) - offsetof(type, member)))
#endif
#define MAX_SCHEDULE_TIMEOUT LONG_MAX      /* LinuxKPI linux/sched.h */
#define ERESTARTSYS 512                    /* LinuxKPI linux/errno.h */
struct list_head {
	struct list_head *next;
	struct list_head *prev;
};
struct rcu_head {                          /* LinuxKPI linux/types.h:90-92 */
	void *raw[2];
} __aligned(sizeof(void *));
typedef void (*rcu_callback_t)(struct rcu_head *head);
typedef int linux_task_fn_t(void *data);
typedef struct { volatile int counter; } atomic_t;
#define atomic_read(v) __atomic_load_n(&(v)->counter, __ATOMIC_SEQ_CST)
#define atomic_set(v, i) __atomic_store_n(&(v)->counter, (i), __ATOMIC_SEQ_CST)
#define DEFINE_LOCK_GUARD_0(...)           /* linux/cleanup.h: no scoped guards needed here */
extern int linuxkpi_rcu_debug;

/* ---- linux/list.h (LinuxKPI semantics) ------------------------------------------------------------------- */
#define LINUX_LIST_HEAD_INIT(name) { &(name), &(name) }
static inline void INIT_LIST_HEAD(struct list_head *l) { l->next = l; l->prev = l; }
static inline int list_empty(const struct list_head *h) { return h->next == h; }
static inline void hk_list_link(struct list_head *n, struct list_head *prev, struct list_head *next)
{
	next->prev = n;
	n->next = next;
	n->prev = prev;
	prev->next = n;
}
static inline void list_add(struct list_head *n, struct list_head *h) { hk_list_link(n, h, h->next); }
static inline void list_add_tail(struct list_head *n, struct list_head *h) { hk_list_link(n, h->prev, h); }
static inline void list_del(struct list_head *e)
{
	e->next->prev = e->prev;
	e->prev->next = e->next;
	e->next = (struct list_head *)(uintptr_t)0x100;
	e->prev = (struct list_head *)(uintptr_t)0x200;
}
static inline void list_del_init(struct list_head *e)
{
	e->next->prev = e->prev;
	e->prev->next = e->next;
	INIT_LIST_HEAD(e);
}
#define list_entry(ptr, type, field) container_of(ptr, type, field)
#define list_for_each_entry_safe(p, n, h, field)                                                            \
	for (p = list_entry((h)->next, __typeof(*p), field), n = list_entry((p)->field.next, __typeof(*p), field); \
	     &(p)->field != (h); p = n, n = list_entry((n)->field.next, __typeof(*n), field))

/* ---- linux/llist.h (LinuxKPI semantics) ------------------------------------------------------------------- */
struct llist_node {
	struct llist_node *next;
};
struct llist_head {
	struct llist_node *first;
};
static inline void init_llist_head(struct llist_head *h) { h->first = NULL; }
static inline bool llist_add(struct llist_node *n, struct llist_head *h)
{
	struct llist_node *first = __atomic_load_n(&h->first, __ATOMIC_RELAXED);

	do {
		n->next = first;
	} while (!__atomic_compare_exchange_n(&h->first, &first, n, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED));
	return first == NULL;
}
static inline struct llist_node *llist_del_all(struct llist_head *h)
{
	return __atomic_exchange_n(&h->first, NULL, __ATOMIC_ACQUIRE);
}
#define llist_for_each_safe(pos, n, node) for ((pos) = (node); (pos) && ((n) = (pos)->next, 1); (pos) = (n))

/* ---- linux/spinlock.h (LinuxKPI spinlock.h:46-147: spinlock_t is struct mtx) ------------------------------ */
typedef struct mtx spinlock_t;
#define spin_lock(l) mtx_lock(l)
#define spin_unlock(l) mtx_unlock(l)
#define spin_lock_irq(l) mtx_lock(l)
#define spin_unlock_irq(l) mtx_unlock(l)
#define spin_lock_init(l) mtx_init((l), "lnxspin", NULL, MTX_DEF | MTX_NOWITNESS)
#define spin_lock_destroy(l) mtx_destroy(l)

/* ---- linux/sched.h (LinuxKPI sched.h:58-63, 66-112, 161, 188-189) --------------------------------------- */
#define TASK_RUNNING 0x0000
#define TASK_INTERRUPTIBLE 0x0001
#define TASK_UNINTERRUPTIBLE 0x0002
#define TASK_NORMAL (TASK_INTERRUPTIBLE | TASK_UNINTERRUPTIBLE)
#define TASK_WAKING 0x0100
#define TASK_PARKED 0x0200
#define TS_RCU_TYPE_MAX 2
struct task_struct {
	struct thread *task_thread;
	atomic_t state;
	int pid;
	const char *comm;
	int bsd_interrupt_value;
	TAILQ_ENTRY(task_struct) rcu_entry[TS_RCU_TYPE_MAX];
	int rcu_recurse[TS_RCU_TYPE_MAX];
	unsigned rcu_section[TS_RCU_TYPE_MAX];
};
struct task_struct *__lkpi_current(void);
#define current (__lkpi_current())
#define set_task_state(task, x) atomic_set(&(task)->state, (x))
#define __set_task_state(task, x) ((task)->state.counter = (x))
#define set_current_state(x) set_task_state(current, x)
#define __set_current_state(x) __set_task_state(current, x)
long linux_schedule_timeout(long timeout);
#define schedule_timeout(timeout) linux_schedule_timeout(timeout)
void linux_schedule_save_interrupt_value(struct task_struct *task, int value);
bool linux_signal_pending(struct task_struct *task);
bool linux_fatal_signal_pending(struct task_struct *task);
bool linux_signal_pending_state(long state, struct task_struct *task);
void linux_send_sig(int signo, struct task_struct *task);
unsigned int linux_msleep_interruptible(unsigned int ms);

/* ---- linux/jiffies.h (NullMoth override jiffies.h:74; with hz = 1000 a jiffy is a millisecond) ---------- */
#define jiffies ticks
static inline unsigned long msecs_to_jiffies(uint64_t msec) { return (unsigned long)(msec * (uint64_t)hz / 1000); }

/* ---- linux/wait.h (LinuxKPI wait.h:46-310) ------------------------------------------------------------- */
struct wait_queue;
struct wait_queue_head;
typedef struct wait_queue wait_queue_t;
typedef struct wait_queue wait_queue_entry_t;
typedef struct wait_queue_head wait_queue_head_t;
typedef int wait_queue_func_t(wait_queue_t *, unsigned int, int, void *);
#define WQ_FLAG_WOKEN 0x02
struct wait_queue {
	unsigned int flags;
	void *private;
	wait_queue_func_t *func;
	union {
		struct list_head task_list;
		struct list_head entry;
	};
};
struct wait_queue_head {
	spinlock_t lock;
	union {
		struct list_head task_list;
		struct list_head head;
	};
};
wait_queue_func_t autoremove_wake_function;
wait_queue_func_t default_wake_function;
wait_queue_func_t woken_wake_function;
long linux_wait_woken(wait_queue_t *wq, unsigned state, long timeout);
#define wait_woken(wq, state, timeout) linux_wait_woken((wq), (state), (timeout))
#define DEFINE_WAIT_FUNC(name, function)                                                                    \
	wait_queue_t name = {                                                                                   \
		.private = current,                                                                             \
		.func = function,                                                                               \
		.task_list = LINUX_LIST_HEAD_INIT(name.task_list)                                               \
	}
#define DEFINE_WAIT(name) DEFINE_WAIT_FUNC(name, autoremove_wake_function)
#define init_waitqueue_head(wqh) do {                                                                       \
	mtx_init(&(wqh)->lock, "wqhead", NULL, MTX_DEF | MTX_NEW | MTX_NOWITNESS);                              \
	INIT_LIST_HEAD(&(wqh)->task_list);                                                                      \
} while (0)
void linux_init_wait_entry(wait_queue_t *, int);
void linux_wake_up(wait_queue_head_t *, unsigned int, int, bool);
#define wake_up(wqh) linux_wake_up(wqh, TASK_NORMAL, 1, false)
#define wake_up_all(wqh) linux_wake_up(wqh, TASK_NORMAL, 0, false)
int linux_wait_event_common(wait_queue_head_t *, wait_queue_t *, long, unsigned int, spinlock_t *);
static inline void __add_wait_queue(wait_queue_head_t *wqh, wait_queue_t *wq) { list_add(&wq->task_list, &wqh->task_list); }
static inline void add_wait_queue(wait_queue_head_t *wqh, wait_queue_t *wq)
{
	spin_lock(&wqh->lock);
	__add_wait_queue(wqh, wq);
	spin_unlock(&wqh->lock);
}
static inline void __remove_wait_queue(wait_queue_head_t *wqh, wait_queue_t *wq) { (void)wqh; list_del(&wq->task_list); }
static inline void remove_wait_queue(wait_queue_head_t *wqh, wait_queue_t *wq)
{
	spin_lock(&wqh->lock);
	__remove_wait_queue(wqh, wq);
	spin_unlock(&wqh->lock);
}
bool linux_waitqueue_active(wait_queue_head_t *);
void linux_prepare_to_wait(wait_queue_head_t *, wait_queue_t *, int);
void linux_finish_wait(wait_queue_head_t *, wait_queue_t *);
#define prepare_to_wait(wqh, wq, state) linux_prepare_to_wait(wqh, wq, state)
#define finish_wait(wqh, wq) linux_finish_wait(wqh, wq)
/* #109 g2h-fence-wait: LinuxKPI linux/wait.h's __wait_event_common and wait_event_timeout, as they read there
 * (run_host.py FIDELITY), and asm/barrier.h's smp_mb */
#define smp_mb() __atomic_thread_fence(__ATOMIC_SEQ_CST)
#define __wait_event_common(wqh, cond, timeout, state, lock) ({                                             \
	DEFINE_WAIT(__wq);                                                                                      \
	const long __timeout = ((long)(timeout)) < 1 ? 1 : (timeout);                                           \
	long __start = jiffies;                                                                                 \
	long __ret = 0;                                                                                         \
	for (;;) {                                                                                              \
		linux_prepare_to_wait(&(wqh), &__wq, state);                                                    \
		if (cond)                                                                                       \
			break;                                                                                  \
		__ret = linux_wait_event_common(&(wqh), &__wq, __timeout, state, lock);                         \
		if (__ret != 0)                                                                                 \
			break;                                                                                  \
	}                                                                                                       \
	linux_finish_wait(&(wqh), &__wq);                                                                       \
	if (__timeout != MAX_SCHEDULE_TIMEOUT) {                                                                \
		if (__ret == -EWOULDBLOCK)                                                                      \
			__ret = !!(cond);                                                                       \
		else if (__ret != -ERESTARTSYS) {                                                               \
			__ret = __timeout + __start - jiffies;                                                  \
			if (__ret < 1)                                                                          \
				__ret = 1;                                                                      \
			else if (__ret > __timeout)                                                             \
				__ret = __timeout;                                                              \
		}                                                                                               \
	}                                                                                                       \
	__ret;                                                                                                  \
})
#define wait_event_timeout(wqh, cond, timeout) ({ __wait_event_common(wqh, cond, timeout, TASK_UNINTERRUPTIBLE, NULL); })
void linux_wake_up_bit(void *, int);
int linux_wait_on_bit_timeout(unsigned long *, int, unsigned int, long);
void linux_wake_up_atomic_t(atomic_t *);
int linux_wait_on_atomic_t(atomic_t *, unsigned int);
bool linux_wake_up_state(struct task_struct *, unsigned int);
#define wake_up_process(task) linux_wake_up_state(task, TASK_NORMAL)

/* ---- linux/device.h, linux/pm.h: the runtime-PM stubs take a device and ignore it ------------------------ */
struct device {
	void *driver_data;
	int power_runtime_status;
};

#endif
