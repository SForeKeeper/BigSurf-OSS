/* SPDX-License-Identifier: MIT */
/*
 * Host doubles for NullMoth's nmx_kernel.c (tools/tests/test_xe_spin_irq.py). The interrupt flag is per host thread
 * (one host thread stands for one CPU running one XNU thread). lck_spin_lock and lck_spin_unlock record whether
 * they ran with that flag on: XNU must never see a lock that code with interrupts off takes held with interrupts on,
 * because the holder can then be stopped in a rendezvous IPI while another CPU spins on the lock with interrupts
 * off (panic Kernel-2026-11-13-033005).
 */
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "stubs/spin_env.h"

struct hk_spin { pthread_mutex_t m; atomic_int held; };
struct hk_grp { int unused; };
struct hk_xthread { uint64_t tid; };

_Thread_local int hk_irq_on = 1;
_Thread_local int hk_in_irq;
static _Thread_local struct hk_xthread hk_self;
atomic_int hk_lock_irq_on, hk_unlock_irq_on, hk_alloc_irq_off, hk_double_hold;
int hk_proc_on;                    /* current_proc returns a process (1) or NULL, the kernel (0) */
static char hk_proc_token;

boolean_t ml_set_interrupts_enabled(boolean_t enable)
{
    boolean_t was = hk_irq_on;
    hk_irq_on = enable != 0;
    return was;
}

boolean_t ml_at_interrupt_context(void) { return hk_in_irq; }
/* One host thread is one CPU: nmx_kernel.c keeps per-CPU state that only the CPU itself touches with interrupts
 * off, which two host threads sharing a number would break. A test moves a thread by writing hk_cpu. */
_Thread_local int hk_cpu = -1;
static atomic_int hk_next_cpu;
int cpu_number(void)
{
    if (hk_cpu < 0)
        hk_cpu = atomic_fetch_add(&hk_next_cpu, 1) % MAXCPU;
    return hk_cpu;
}
atomic_int hk_spin_locks, hk_clock_reads;   /* every lck_spin_lock; every mach_absolute_time */
uint64_t mach_absolute_time(void)
{
    atomic_fetch_add(&hk_clock_reads, 1);
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

lck_grp_t *lck_grp_alloc_init(const char *name, void *attr) { (void)name; (void)attr; return calloc(1, sizeof(lck_grp_t)); }
void lck_grp_free(lck_grp_t *grp) { free(grp); }

lck_spin_t *lck_spin_alloc_init(lck_grp_t *grp, void *attr)
{
    (void)grp; (void)attr;
    lck_spin_t *l = calloc(1, sizeof(*l));
    pthread_mutex_init(&l->m, NULL);
    return l;
}

void lck_spin_free(lck_spin_t *lck, lck_grp_t *grp) { (void)grp; pthread_mutex_destroy(&lck->m); free(lck); }

void lck_spin_lock(lck_spin_t *lck)
{
    atomic_fetch_add(&hk_spin_locks, 1);
    if (hk_irq_on)
        atomic_fetch_add(&hk_lock_irq_on, 1);
    pthread_mutex_lock(&lck->m);
    if (atomic_fetch_add(&lck->held, 1) != 0)
        atomic_fetch_add(&hk_double_hold, 1);
}

void lck_spin_unlock(lck_spin_t *lck)
{
    if (hk_irq_on)
        atomic_fetch_add(&hk_unlock_irq_on, 1);
    atomic_fetch_sub(&lck->held, 1);
    pthread_mutex_unlock(&lck->m);
}

thread_t current_thread(void)
{
    if (hk_self.tid == 0)
        pthread_threadid_np(NULL, &hk_self.tid);
    return &hk_self;
}

uint64_t thread_tid(thread_t th) { return th->tid; }

/* xnu's thread_policy_set as nmx_kernel.c rtp_to_pri calls it (fork edit E-NMX-FIFO-PRI): the request is kept for
 * the test, and hk_policy_kr is the kern_return_t xnu gives (37, KERN_TERMINATED, for a thread that has exited). */
int hk_policy_calls, hk_policy_importance, hk_policy_kr;
unsigned int hk_policy_flavor, hk_policy_count;
thread_t hk_policy_thread;
int thread_policy_set(thread_t thread, unsigned int flavor, int *policy_info, unsigned int count)
{
    hk_policy_calls++;
    hk_policy_thread = thread;
    hk_policy_flavor = flavor;
    hk_policy_importance = count ? policy_info[0] : 0;
    hk_policy_count = count;
    return hk_policy_kr;
}
wait_result_t assert_wait_deadline(event_t ev, int intr, uint64_t deadline) { (void)ev; (void)intr; (void)deadline; return 0; }
wait_result_t thread_block(void *cont) { (void)cont; return 0; }
void clock_interval_to_deadline(uint32_t interval, uint32_t scale, uint64_t *deadline) { *deadline = (uint64_t)interval * scale; }
void clock_timebase_info(mach_timebase_info_data_t *info) { info->numer = 1; info->denom = 1; }

void *IOMallocZero(size_t size)
{
    if (!hk_irq_on)
        atomic_fetch_add(&hk_alloc_irq_off, 1);
    return calloc(1, size);
}

void IOFree(void *p, size_t size) { (void)size; free(p); }
void *current_proc(void) { return hk_proc_on ? &hk_proc_token : NULL; }
int proc_pid(void *p) { return p == &hk_proc_token ? 4242 : 0; }
void proc_name(int pid, char *buf, int size) { snprintf(buf, (size_t)size, "pid%d", pid); }
proc_t proc_find(int pid) { return pid == 4242 ? &hk_proc_token : NULL; }
int proc_rele(proc_t p) { (void)p; return 0; }
int proc_exiting(proc_t p) { (void)p; return 0; }
int proc_issignal(int pid, sigset_t mask) { (void)pid; (void)mask; return 0; }
void proc_signal(int pid, int signum) { (void)pid; (void)signum; }
void preempt_disable(void) {}
/* override/src/linux_current.c (E-S4-WAITABORT-WAKE, #948): the reference is taken under nmx_thread_lock, the wakeup
 * and the put come after it is dropped, with the caller's interrupt state back */
atomic_int hk_task_gets, hk_task_wakes, hk_wake_irq_off;
void nmx_task_get(struct task_struct *ts) { (void)ts; atomic_fetch_add(&hk_task_gets, 1); }
void nmx_task_wake_put(struct task_struct *ts)
{
    (void)ts;
    atomic_fetch_add(&hk_task_wakes, 1);
    if (!hk_irq_on)
        atomic_fetch_add(&hk_wake_irq_off, 1);
}

void panic(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    abort();
}
