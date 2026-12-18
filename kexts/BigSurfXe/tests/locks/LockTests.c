/* SPDX-License-Identifier: MIT */
/*
 * What a LinuxKPI lock or RCU operation does to the calling thread in NullMoth's bsdcompat/src/nmx_kernel.c (fork
 * edits applied), against the doubles in ../spin-irq/SpinIrqDoubles.c (one host thread is one CPU running one XNU
 * thread). The functions called here are the ones the Linux forms reach: spin_lock and its _irq/_irqsave forms are
 * mtx_lock plus local_bh_disable, which is sched_pin; rcu_read_lock is `current` plus sched_pin; preempt_disable,
 * spin mutexes and the epoch record work are nmx_critical_enter. Run by tools/tests/test_xe_locks.py, whose control
 * compiles nmx_kernel.c without the #1045 edits (LOCKS_CONTROL) and expects the first three cases to fail.
 */
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <unistd.h>
#include "stubs/spin_env.h"

extern _Thread_local int hk_irq_on, hk_cpu;
extern atomic_int hk_lock_irq_on, hk_unlock_irq_on, hk_double_hold, hk_spin_locks, hk_clock_reads;
extern int mp_ncpus;
#ifdef LOCKS_CONTROL
static int nmx_crit_timing;     /* the control has no switch: its sections are always timed */
#else
extern int nmx_crit_timing;
#endif
void nmx_crit_stats(unsigned long long *max_us, unsigned long long *over_1ms);

boolean_t ml_set_interrupts_enabled(boolean_t enable);
void sched_pin(void);
void sched_unpin(void);
int nmx_in_critical(void);
int nmx_kernel_init(void);
void nmx_kernel_fini(void);
int nmx_thread_enter(void);
void nmx_thread_leave(int created);
int nmx_thread_records(void);
int rtp_to_pri(struct rtprio *rtp, struct thread *td);
void nmx_fifo_counts(unsigned long long out[3]);
extern int hk_policy_calls, hk_policy_importance, hk_policy_kr;
extern unsigned int hk_policy_flavor, hk_policy_count;
extern thread_t hk_policy_thread;

static atomic_int failures;

static void expect(int ok, const char *what)
{
    if (!ok) {
        printf("FAIL %s\n", what);
        atomic_fetch_add(&failures, 1);
    }
}

/* 1. spin_lock / rcu_read_lock: the section is a count on the thread, with interrupts as the caller had them */
static void case_pin(void)
{
    (void)nmx_curthread();
    sched_pin();                                    /* spin_lock(&a) */
    expect(hk_irq_on == 1, "a spin_lock or rcu_read_lock section runs with interrupts on");
    expect(nmx_in_critical(), "a thread inside a spin_lock section may not sleep");
    sched_pin();                                    /* rcu_read_lock() inside it */
    sched_unpin();
    expect(nmx_in_critical(), "an inner unlock leaves the outer section open");
    nmx_critical_enter();                           /* spin_lock_irqsave(&b) on a spin mutex, or preempt_disable */
    expect(hk_irq_on == 0, "a critical section turns interrupts off");
    nmx_critical_exit();
    expect(hk_irq_on == 1, "the critical section's exit restores interrupts inside a spin_lock section");
    sched_unpin();
    expect(!nmx_in_critical() && hk_irq_on == 1, "the outermost unlock ends the section");
}

/* 2. irqsave: the outermost exit restores what the outermost entry found, whatever the unlock order */
static void case_irqsave(void)
{
    nmx_critical_enter();
    nmx_critical_enter();
    nmx_critical_exit();
    expect(hk_irq_on == 0 && nmx_in_critical(), "a nested exit keeps interrupts off");
    nmx_critical_exit();
    expect(hk_irq_on == 1 && !nmx_in_critical(), "the outermost exit turns interrupts back on");

    (void)ml_set_interrupts_enabled(FALSE);         /* a caller that already had them off */
    nmx_critical_enter();
    nmx_critical_exit();
    expect(hk_irq_on == 0, "a caller with interrupts off gets them back off");
    (void)ml_set_interrupts_enabled(TRUE);

    for (int i = 0; i < 3000; i++) {                /* more sections than the table has slots, one after another */
        nmx_critical_enter();
        nmx_critical_exit();
    }
    expect(hk_irq_on == 1 && !nmx_in_critical(), "a slot is free again after its section");
}

/* 3. no global lock on the paths every lock and RCU operation takes, and no clock read without the stats boot */
static void case_no_global_lock(void)
{
    (void)nmx_curthread();
    const int locks = atomic_load(&hk_spin_locks), reads = atomic_load(&hk_clock_reads);
    for (int i = 0; i < 1000; i++) {
        (void)nmx_curthread();
        sched_pin();
        nmx_critical_enter();
        nmx_critical_exit();
        sched_unpin();
    }
    expect(atomic_load(&hk_spin_locks) == locks, "current, spin_lock and rcu_read_lock take no registry lock");
    expect(atomic_load(&hk_clock_reads) == reads, "a critical section reads no clock without bigsurf-gpu-stats");
#ifndef LOCKS_CONTROL
    unsigned long long max_us = 0, over = 0;
    nmx_crit_timing = 1;                            /* bigsurf-gpu-stats=1 */
    nmx_critical_enter();
    usleep(2000);
    nmx_critical_exit();
    nmx_crit_timing = 0;
    nmx_crit_stats(&max_us, &over);
    expect(max_us >= 2000 && over == 1, "with bigsurf-gpu-stats a 2 ms section is the longest and counted once");
#endif
}

/* 4. two threads inside sections at the same time, then eight: each keeps its own depth and interrupt state */
static atomic_int parked, release;

static void *parker(void *arg)
{
    (void)arg;
    nmx_critical_enter();
    sched_pin();
    atomic_store(&parked, 1);
    while (!atomic_load(&release))
        usleep(100);
    expect(hk_irq_on == 0 && nmx_in_critical(), "a parked section is untouched by another thread's sections");
    sched_unpin();
    nmx_critical_exit();
    expect(hk_irq_on == 1 && !nmx_in_critical(), "the parked thread leaves its section");
    return NULL;
}

static void *churn(void *arg)
{
    int bad = 0;
    (void)arg;
    for (int i = 0; i < 20000; i++) {
        struct thread *td = nmx_curthread();
        nmx_critical_enter();
        sched_pin();
        nmx_critical_enter();
        bad += hk_irq_on != 0 || nmx_curthread() != td;
        nmx_critical_exit();
        bad += hk_irq_on != 0;
        nmx_critical_exit();
        bad += hk_irq_on != 1 || !nmx_in_critical();
        sched_unpin();
        bad += nmx_in_critical();
    }
    expect(bad == 0, "a thread's sections nest and unwind on their own under contention");
    return NULL;
}

static void case_two_threads(void)
{
    pthread_t a, t[8];
    pthread_create(&a, NULL, parker, NULL);
    while (!atomic_load(&parked))
        usleep(100);
    expect(hk_irq_on == 1 && !nmx_in_critical(), "another thread's section does not put this one in a section");
    churn(NULL);
    for (int i = 0; i < 8; i++)
        pthread_create(&t[i], NULL, churn, NULL);
    for (int i = 0; i < 8; i++)
        pthread_join(t[i], NULL);
    atomic_store(&release, 1);
    pthread_join(a, NULL);
    expect(atomic_load(&hk_lock_irq_on) == 0 && atomic_load(&hk_unlock_irq_on) == 0 && atomic_load(&hk_double_hold) == 0,
           "the registry lock is still taken with interrupts off, by one holder");
}

/* 5. a system-call thread's record is freed at exit: no CPU it ran on hands the freed record out afterwards */
static void *syscall_thread(void *arg)
{
    (void)arg;
    const int created = nmx_thread_enter();
    struct thread *td = nmx_curthread();
    const int home = hk_cpu, records = nmx_thread_records();
    hk_cpu = 40;                                    /* the thread is moved to another CPU */
    expect(created == 1 && nmx_curthread() == td, "the record follows the thread to another CPU");
    nmx_thread_leave(created);
    expect(nmx_thread_records() == records - 1, "the exit frees the record");
    hk_cpu = home;                                  /* and back: the first CPU remembered the freed record */
    td = nmx_curthread();
    td->td_priority = 1;                            /* a write the address sanitizer rejects in a freed record */
    expect(nmx_thread_records() == records, "the next entry gets a fresh record on the first CPU");
    hk_cpu = 40;
    expect(nmx_curthread() == td, "and the same fresh record on the second");
    nmx_thread_leave(1);
    return NULL;
}

/* 6. LinuxKPI's sched_set_fifo (rtp_to_pri, fork edit E-NMX-FIFO-PRI): the worker's xnu thread is raised with one
 * precedence request, 12 above the kernel base and 11 for the lowest FIFO priority; a request that is not FIFO
 * changes nothing; a thread xnu reports as terminated is counted as refused. */
static void case_fifo(void)
{
    struct thread *td = nmx_curthread();
    struct rtprio fifo = { .type = RTP_PRIO_FIFO, .prio = 15 };    /* sched_set_fifo: (RTP_PRIO_MIN + RTP_PRIO_MAX) / 2 */
    struct rtprio low = { .type = RTP_PRIO_FIFO, .prio = RTP_PRIO_MAX };    /* sched_set_fifo_low */
    struct rtprio normal = { .type = 3, .prio = 0 };               /* RTP_PRIO_NORMAL */
    unsigned long long n[3];

    expect(rtp_to_pri(&fifo, td) == 0 && hk_policy_calls == 1 && hk_policy_thread == td->td_xnu &&
           hk_policy_flavor == 3 && hk_policy_count == 1 && hk_policy_importance == 12,
           "sched_set_fifo raises the thread by 12 with one precedence request");
    expect(rtp_to_pri(&low, td) == 0 && hk_policy_calls == 2 && hk_policy_importance == 11,
           "sched_set_fifo_low raises the thread by 11");
    expect(rtp_to_pri(&normal, td) == 0 && rtp_to_pri(NULL, td) == 0 && rtp_to_pri(&fifo, NULL) == 0 &&
           hk_policy_calls == 2, "a request that is not FIFO, or has no thread, asks xnu for nothing");
    hk_policy_kr = 37;                              /* KERN_TERMINATED: the worker exited before the request */
    expect(rtp_to_pri(&fifo, td) == EINVAL && hk_policy_calls == 3, "a refused request is an error to the caller");
    hk_policy_kr = 0;
    nmx_fifo_counts(n);
    expect(n[0] == 2 && n[1] == 1 && n[2] == 37, "the readout counts two raised threads and the refusal");
}

int main(void)
{
    pthread_t s;
    if (nmx_kernel_init() != 0) {
        printf("FAIL init\n");
        return 1;
    }
    mp_ncpus = MAXCPU;                              /* every host thread's CPU number has an entry */
    nmx_crit_timing = 0;
    case_pin();
    case_irqsave();
    case_no_global_lock();
    case_two_threads();
    case_fifo();
    pthread_create(&s, NULL, syscall_thread, NULL);
    pthread_join(s, NULL);
    nmx_kernel_fini();
    if (atomic_load(&failures)) {
        printf("locks %d FAIL\n", atomic_load(&failures));
        return 1;
    }
    printf("locks all PASS\n");
    return 0;
}
