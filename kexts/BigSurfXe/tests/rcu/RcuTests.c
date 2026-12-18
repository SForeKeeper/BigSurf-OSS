/* SPDX-License-Identifier: MIT */
/*
 * RCU grace periods in the port: NullMoth's override/src/linux_rcu.c (fork edits applied) on the ck_epoch.c the
 * kext links, with the real pin, critical section and `current` of bsdcompat/src/nmx_kernel.c underneath and the
 * XNU doubles of ../spin-irq (one host thread is one CPU running one XNU thread). The cases are what a preemptible
 * read section must still give: synchronize_rcu waits for a reader that is inside (nested, and one that resumes on
 * another CPU before its unlock), and a call_rcu callback runs only after that reader left.
 * Run by tools/tests/test_xe_rcu.py; its control links nmx_kernel.c without the #1045 edits, where the read section
 * runs with interrupts off and the first expectation fails.
 */
#include <pthread.h>
#include <stdio.h>
#include <unistd.h>
#include "rcu_env.h"

extern _Thread_local int hk_irq_on, hk_cpu;
int nmx_kernel_init(void);
void rcu_sysinit_linux_rcu_runtime(void);
void rcu_sysinit_linux_rcu_thread_exit(void);

static atomic_int failures;

static void expect(int ok, const char *what)
{
    if (!ok) {
        printf("FAIL %s\n", what);
        atomic_fetch_add(&failures, 1);
    }
}

/* linux_irq_work_tq: a task runs once on a host thread of its own; an enqueue while it runs is dropped, which the
 * cases below never do */
struct taskqueue *linux_irq_work_tq;

static void *task_run(void *arg)
{
    struct task *t = arg;
    t->ta_func(t->ta_context, 1);
    atomic_store(&t->ta_busy, 0);
    return NULL;
}

int taskqueue_enqueue(struct taskqueue *tq, struct task *t)
{
    int idle = 0;
    pthread_t th;
    (void)tq;
    if (atomic_compare_exchange_strong(&t->ta_busy, &idle, 1)) {
        pthread_create(&th, NULL, task_run, t);
        pthread_detach(th);
    }
    return 0;
}

void taskqueue_drain(struct taskqueue *tq, struct task *t)
{
    (void)tq;
    while (atomic_load(&t->ta_busy))
        usleep(200);
}

void rcu_test_pause(void) { usleep(1000); }

struct task_struct *rcu_test_current(void)
{
    static _Thread_local struct task_struct ts;
    ts.task_thread = nmx_curthread();
    return &ts;
}

static atomic_int inside, sync_started, sync_done, leaving, irq_in_section;

/* arg != NULL: the reader is preempted inside its section and resumes on CPU 50 before the outer unlock */
static void *reader(void *arg)
{
    linux_rcu_read_lock(RCU_TYPE_REGULAR);
    linux_rcu_read_lock(RCU_TYPE_REGULAR);
    atomic_store(&irq_in_section, hk_irq_on);
    atomic_store(&inside, 1);
    while (!atomic_load(&sync_started))
        usleep(200);
    usleep(50000);
    expect(!atomic_load(&sync_done), "synchronize_rcu waits while a reader is inside");
    linux_rcu_read_unlock(RCU_TYPE_REGULAR);
    usleep(30000);
    expect(!atomic_load(&sync_done), "the inner rcu_read_unlock does not end the read section");
    if (arg)
        hk_cpu = 50;
    atomic_store(&leaving, 1);
    linux_rcu_read_unlock(RCU_TYPE_REGULAR);
    return NULL;
}

static void *syncer(void *arg)
{
    (void)arg;
    while (!atomic_load(&inside))
        usleep(200);
    atomic_store(&sync_started, 1);
    linux_synchronize_rcu(RCU_TYPE_REGULAR);
    expect(atomic_load(&leaving), "synchronize_rcu returns only after the reader left");
    atomic_store(&sync_done, 1);
    return NULL;
}

static void case_synchronize(void *migrate)
{
    pthread_t r, s;
    atomic_store(&inside, 0);
    atomic_store(&sync_started, 0);
    atomic_store(&sync_done, 0);
    atomic_store(&leaving, 0);
    pthread_create(&r, NULL, reader, migrate);
    pthread_create(&s, NULL, syncer, NULL);
    pthread_join(r, NULL);
    pthread_join(s, NULL);
    expect(atomic_load(&sync_done), "synchronize_rcu returns once no reader is inside");
}

static atomic_int inside2, release2, cb_ran;
static struct rcu_head cb_head;

static void cb(struct rcu_head *h)
{
    expect(h == &cb_head && atomic_load(&release2), "the call_rcu callback runs after the reader left");
    atomic_fetch_add(&cb_ran, 1);
}

static void *reader2(void *arg)
{
    (void)arg;
    linux_rcu_read_lock(RCU_TYPE_REGULAR);
    atomic_store(&inside2, 1);
    while (!atomic_load(&release2))
        usleep(200);
    linux_rcu_read_unlock(RCU_TYPE_REGULAR);
    return NULL;
}

static void case_call_rcu(void)
{
    pthread_t r;
    pthread_create(&r, NULL, reader2, NULL);
    while (!atomic_load(&inside2))
        usleep(200);
    linux_call_rcu(RCU_TYPE_REGULAR, &cb_head, cb);
    usleep(50000);
    expect(atomic_load(&cb_ran) == 0, "a call_rcu callback waits for a reader that was inside when it was queued");
    atomic_store(&release2, 1);
    pthread_join(r, NULL);
    linux_rcu_barrier(RCU_TYPE_REGULAR);
    expect(atomic_load(&cb_ran) == 1, "rcu_barrier returns after the callback ran once");
}

int main(void)
{
    static char migrate;
    if (nmx_kernel_init() != 0) {
        printf("FAIL init\n");
        return 1;
    }
    mp_ncpus = MAXCPU;                      /* an epoch record for every host thread's CPU number */
    rcu_sysinit_linux_rcu_runtime();
    rcu_sysinit_linux_rcu_thread_exit();
    case_synchronize(NULL);
    expect(atomic_load(&irq_in_section) == 1, "an RCU read section runs with interrupts on");
    case_synchronize(&migrate);
    case_call_rcu();
    if (atomic_load(&failures)) {
        printf("rcu %d FAIL\n", atomic_load(&failures));
        return 1;
    }
    printf("rcu all PASS\n");
    return 0;
}
