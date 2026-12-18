/* SPDX-License-Identifier: MIT */
/*
 * Host doubles of the FreeBSD and LinuxKPI declarations NullMoth's override/src/linux_rcu.c uses, so the work copy
 * of that file (fork edits applied) compiles unchanged on the Mac (tools/tests/test_xe_rcu.py). struct thread,
 * `curthread`, sched_pin and the critical section are the real ones: bsdcompat/src/nmx_kernel.c is linked in, with
 * the XNU doubles of ../../spin-irq. The task queue that runs call_rcu's callbacks is one host thread per enqueue
 * (RcuTests.c).
 */
#pragma once

#include <sys/queue.h>
#include <stdatomic.h>
#include <stdlib.h>
#include "spin_env.h"

typedef unsigned int u_int;
#define unlikely(x) __builtin_expect(!!(x), 0)
#define __aligned(n) __attribute__((aligned(n)))
#ifndef __unused
#define __unused __attribute__((unused))
#endif
#define CACHE_LINE_SIZE 64
#define CTASSERT(x) _Static_assert(x, #x)
#define MPASS(x) ((void)0)
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define SCHEDULER_STOPPED() 0
#define kdb_active 0
#define WITNESS_WARN(...) ((void)0)
#define DROP_GIANT() ((void)0)
#define PICKUP_GIANT() ((void)0)
#define thread_lock(td) ((void)(td))
#define thread_unlock(td) ((void)(td))
#define SWT_RELINQUISH 0
#define LINUX_KFREE_RCU_OFFSET_MAX 4096
#define kfree(p) free(p)

/* per-CPU data: one host thread is one CPU (SpinIrqDoubles.c cpu_number) */
int cpu_number(void);
extern int mp_ncpus, hz;
#define curcpu cpu_number()
#define PCPU_GET(member) cpu_number()
#define CPU_FOREACH(i) for ((i) = 0; (i) < mp_ncpus; (i)++)
#define DPCPU_DEFINE_STATIC(t, n) static struct { t n; } rcu_dpcpu[MAXCPU]
#define DPCPU_ID_GET(i, n) (rcu_dpcpu[i].n)
#define DPCPU_GET(n) DPCPU_ID_GET(cpu_number(), n)

/* nmx_kernel.c */
int nmx_ticks(void);
#define ticks nmx_ticks()
#define curthread nmx_curthread()
#define critical_enter() nmx_critical_enter()
#define critical_exit() nmx_critical_exit()
void sched_pin(void);
void sched_unpin(void);
void sched_prio(struct thread *td, u_char prio);
int sched_is_bound(struct thread *td);
void sched_bind(struct thread *td, int cpu);
void sched_unbind(struct thread *td);
extern void (*nmx_rcu_thread_exit_hook)(struct thread *td);
void rcu_test_pause(void);                      /* pause("W", 1): one tick asleep */
#define pause(wmesg, timo) rcu_test_pause()

#define atomic_cmpset_acq_int(p, o, n) __sync_bool_compare_and_swap(p, o, n)
#define atomic_store_rel_int(p, v) __atomic_store_n(p, v, __ATOMIC_RELEASE)
#define atomic_fetchadd_int(p, v) __atomic_fetch_add(p, v, __ATOMIC_SEQ_CST)
#define cpu_spinwait() __asm__ __volatile__("pause")

/* SYSINIT: RcuTests.c calls rcu_sysinit_<name>() in order */
#undef SYSINIT
#define SYSINIT(name, sub, order, func, arg) void rcu_sysinit_##name(void) { func(arg); }

/* linux/llist.h: the lock-free push and take-all that call_rcu uses */
struct llist_node { struct llist_node *next; };
struct llist_head { struct llist_node *_Atomic first; };
static inline void init_llist_head(struct llist_head *h) { atomic_store(&h->first, NULL); }
static inline void llist_add(struct llist_node *n, struct llist_head *h)
{
    n->next = atomic_load(&h->first);
    while (!atomic_compare_exchange_weak(&h->first, &n->next, n))
        ;
}
static inline struct llist_node *llist_del_all(struct llist_head *h) { return atomic_exchange(&h->first, NULL); }
#define llist_for_each_safe(pos, n, node) \
    for ((pos) = (node); (pos) != NULL && ((n) = (pos)->next, 1); (pos) = (n))

/* sys/taskqueue.h */
struct task { void (*ta_func)(void *, int); void *ta_context; atomic_int ta_busy; };
struct taskqueue;
extern struct taskqueue *linux_irq_work_tq;
#define TASK_INIT(t, prio, fn, ctx) do { (t)->ta_func = (fn); (t)->ta_context = (ctx); (t)->ta_busy = 0; } while (0)
int taskqueue_enqueue(struct taskqueue *tq, struct task *t);
void taskqueue_drain(struct taskqueue *tq, struct task *t);

/* linux/rcupdate.h, linux/sched.h, linux/srcu.h: the fields and sizes linux_rcu.c asserts */
#define RCU_TYPE_REGULAR 0
#define RCU_TYPE_SLEEPABLE 1
#define RCU_TYPE_MAX 2
#define TS_RCU_TYPE_MAX 2
struct rcu_head { void *raw[2]; };
typedef void (*rcu_callback_t)(struct rcu_head *);
struct task_struct {
    struct thread *task_thread;
    TAILQ_ENTRY(task_struct) rcu_entry[TS_RCU_TYPE_MAX];
    int rcu_recurse[TS_RCU_TYPE_MAX];
    unsigned rcu_section[TS_RCU_TYPE_MAX];
};
struct task_struct *rcu_test_current(void);     /* the calling host thread's task, made on first use */
#define current rcu_test_current()
#define __current_unallocated(td) 0
struct srcu_struct { int unused; };

void linux_rcu_read_lock(unsigned type);
void linux_rcu_read_unlock(unsigned type);
void linux_synchronize_rcu(unsigned type);
void linux_rcu_barrier(unsigned type);
void linux_call_rcu(unsigned type, struct rcu_head *ptr, rcu_callback_t func);
bool linux_rcu_read_lock_held(unsigned type);
