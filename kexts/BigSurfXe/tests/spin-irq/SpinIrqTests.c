/* SPDX-License-Identifier: MIT */
/*
 * NullMoth's thread and process registry (bsdcompat/src/nmx_kernel.c, fork edits applied) against the doubles in
 * SpinIrqDoubles.c: nmx_thread_lock must be taken and dropped with interrupts off from every caller, the caller's
 * interrupt state must come back unchanged, and the registry allocation stays outside the lock with the caller's
 * state. The first case is the panic's path: kmalloc -> lkpi_fpu_safe_exec -> curthread from a work-loop thread
 * with interrupts on (Kernel-2026-11-13-033005). Run by tools/tests/test_xe_spin_irq.py.
 */
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include "stubs/spin_env.h"

extern _Thread_local int hk_irq_on;
extern atomic_int hk_lock_irq_on, hk_unlock_irq_on, hk_alloc_irq_off, hk_double_hold;
extern int hk_proc_on;
extern atomic_int hk_task_gets, hk_task_wakes, hk_wake_irq_off;

int nmx_kernel_init(void);
void nmx_kernel_fini(void);
int nmx_thread_enter(void);
void nmx_thread_leave(int created);
int nmx_thread_records(void);
struct thread *tdfind(lwpid_t tid, pid_t pid);
struct task_struct *nmx_proc_any_task(struct proc *p, bool get);
void nmx_threads_release_all(void (*release)(struct thread *));
void nmx_thread_abort_wait(void *xnu_thread, unsigned long long tid, int (*still)(void *ctx), void *ctx);
void nmx_thread_abort_clear(void);

static int failures;

static void expect(int ok, const char *what)
{
    if (!ok) {
        printf("FAIL %s (lock with interrupts on %d, unlock with interrupts on %d, alloc with interrupts off %d)\n",
               what, atomic_load(&hk_lock_irq_on), atomic_load(&hk_unlock_irq_on), atomic_load(&hk_alloc_irq_off));
        failures++;
    }
}

static int clean(void)
{
    return atomic_load(&hk_lock_irq_on) == 0 && atomic_load(&hk_unlock_irq_on) == 0 &&
           atomic_load(&hk_alloc_irq_off) == 0 && atomic_load(&hk_double_hold) == 0;
}

static void *worker(void *arg)
{
    int n = (int)(intptr_t)arg;
    (void)nmx_curthread();      /* the record is made with interrupts on, so the allocation count stays the fix's */
    for (int i = 0; i < 2000; i++) {
        if ((i + n) % 2)
            nmx_critical_enter();               /* inside a spin_lock section: interrupts off */
        struct thread *td = nmx_curthread();
        if (td == NULL || td->td_xnu != current_thread())
            atomic_fetch_add(&hk_double_hold, 1);
        if ((i + n) % 2)
            nmx_critical_exit();
        if (!hk_irq_on)
            atomic_fetch_add(&hk_double_hold, 1);  /* the caller's state must come back on */
    }
    int created = nmx_thread_enter();
    nmx_thread_leave(created);
    return NULL;
}

static void release(struct thread *td) { td->td_lkpi_task = NULL; }
static int still_in_flight(void *ctx) { return *(int *)ctx; }
static int pending(struct thread *td) { return (td->td_siglist & sigmask(SIGINT)) != 0; }

int main(void)
{
    expect(nmx_kernel_init() == 0, "nmx_kernel_init");

    /* 1. the panic's path: the first curthread of a thread with interrupts on creates its record */
    struct thread *td = nmx_curthread();
    expect(td != NULL && td->td_xnu == current_thread(), "curthread record");
    expect(nmx_curthread() == td, "curthread finds its record");
    expect(hk_irq_on == 1, "interrupts back on after curthread");
    expect(clean(), "curthread with interrupts on takes nmx_thread_lock with interrupts off");

    /* 2. curthread inside a critical section (spin_lock, FPU section): interrupts stay off until its exit */
    nmx_critical_enter();
    expect(nmx_curthread() == td, "curthread in a critical section");
    expect(hk_irq_on == 0, "interrupts stay off inside the critical section");
    nmx_critical_exit();
    expect(hk_irq_on == 1, "interrupts back on after the critical section");

    /* 3. a process record (the slow path allocates between the two lock sections) */
    hk_proc_on = 1;
    struct proc *p = nmx_curproc();
    expect(p != NULL && p->p_pid == 4242 && nmx_curproc() == p, "process record");
    expect(hk_irq_on == 1 && clean(), "process record with interrupts on");

    /* 4. system-call entry and exit, lookups and the unload walk */
    int records = nmx_thread_records();
    int created = nmx_thread_enter();
    nmx_thread_leave(created);
    expect(nmx_thread_records() == records, "transient record dropped");
    expect(tdfind(td->td_tid, -1) == td, "tdfind");
    expect(nmx_proc_any_task(p, false) == NULL, "no task_struct yet");
    nmx_threads_release_all(release);
    expect(hk_irq_on == 1 && clean(), "lookups with interrupts on");

    /* 5. eight threads, half of the calls inside critical sections */
    pthread_t t[8];
    for (int i = 0; i < 8; i++)
        pthread_create(&t[i], NULL, worker, (void *)(intptr_t)i);
    for (int i = 0; i < 8; i++)
        pthread_join(t[i], NULL);
    expect(clean(), "concurrent callers, inside and outside critical sections");

    /* 6. #948 E-S4-WAITABORT: the S4 drain's fake signal for a Wait in flight, and its clear, take the lock too */
    int in_flight = 0;
    td->td_lkpi_task = (struct task_struct *)&in_flight;    /* an opaque token: the doubles never read it */
    nmx_thread_abort_wait(current_thread(), thread_tid(current_thread()), still_in_flight, &in_flight);
    expect(!pending(td) && atomic_load(&hk_task_wakes) == 0, "an entry that left the gate is not aborted");
    in_flight = 1;
    nmx_thread_abort_wait(current_thread(), thread_tid(current_thread()), still_in_flight, &in_flight);
    expect(pending(td), "the abort sets the pending signal in the waiter's record");
    expect(atomic_load(&hk_task_gets) == 1 && atomic_load(&hk_task_wakes) == 1 && atomic_load(&hk_wake_irq_off) == 0,
           "the waiter is woken once, after the lock is dropped");
    nmx_thread_abort_clear();
    expect(!pending(td), "the clear drops the pending signal");
    td->td_lkpi_task = NULL;
    nmx_thread_abort_wait(current_thread(), thread_tid(current_thread()), still_in_flight, &in_flight);
    expect(!pending(td) && atomic_load(&hk_task_wakes) == 1, "a record without a task is not aborted");
    expect(hk_irq_on == 1 && clean(), "wait abort and clear with interrupts on");

    nmx_kernel_fini();
    if (failures) {
        printf("spin irq %d FAIL\n", failures);
        return 1;
    }
    printf("spin irq all PASS\n");
    return 0;
}
