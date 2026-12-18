/* SPDX-License-Identifier: MIT */
/*
 * irq_work on the interrupt thread: glue/xe/bsxe_irq_work.c and LinuxKPI's <linux/irq_work.h> with fork edit
 * E-LKPI-IRQWORK-HERE applied, compiled as the build compiles them, against stubs/irq_work_env.h. A host thread
 * that calls handler_call() stands for a vector's work-loop thread inside irq_action (glue/xnu/platform/bsxe_pci.cpp):
 * bsxe_irq_work_enter, the driver's handler, bsxe_irq_work_leave. Run by tools/tests/test_xe_irq_work.py; the control
 * compiles the header without the edit's irq_work_queue hook and expects cases 1 and 2 to fail.
 */
#include <fcntl.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include <linux/irq_work.h>
#include "bsxe_hooks.h"

/* ---- the kernel's side ---- */
static struct workqueue_struct hk_wq;
struct workqueue_struct *system_wq = &hk_wq;
static atomic_int hk_tq_enqueued;       /* works handed to the taskqueue */
static _Thread_local int hk_rcu_depth;
static _Thread_local void *hk_rcu_free[16];
static _Thread_local int hk_rcu_frees;

void *current_thread(void) { return (void *)pthread_self(); }
int taskqueue_enqueue_flags(struct taskqueue *q, struct task *t, int flags)
{
    (void)q; (void)t; (void)flags;
    atomic_fetch_add(&hk_tq_enqueued, 1);
    return 0;
}
void taskqueue_drain(struct taskqueue *q, struct task *t) { (void)q; (void)t; }
void linux_irq_work_fn(void *context, int pending) { (void)context; (void)pending; }
void rcu_read_lock(void) { hk_rcu_depth++; }
void rcu_read_unlock(void)
{
    if (--hk_rcu_depth == 0)
        while (hk_rcu_frees)
            free(hk_rcu_free[--hk_rcu_frees]);
}
void synchronize_rcu(void) {}
void hk_free_rcu(void *p) { hk_rcu_free[hk_rcu_frees++] = p; }
void msleep(unsigned int ms) { usleep(ms * 1000); }

/* ---- the tests ---- */
static atomic_int failures;

static void expect(int ok, const char *what)
{
    if (!ok) {
        printf("FAIL %s\n", what);
        atomic_fetch_add(&failures, 1);
    }
}

static unsigned long long count(int which)
{
    unsigned long long n[3];

    bsxe_irq_work_counts(n);
    return n[which];
}

/* irq_action's bracket around the driver's handler */
static void handler_call(void (*handler)(void *), void *arg)
{
    struct bsxe_irq_frame frame;

    bsxe_irq_work_enter(&frame);
    handler(arg);
    bsxe_irq_work_leave(&frame);
}

/* A fence interrupt as xe makes one: the handler queues the hardware fence work; that work's function, as
 * dma_fence_array's callback does when its last fence signals, queues the array's work. */
struct fence_irq {
    struct irq_work hw, array;
    pthread_mutex_t lock;       /* xe_hw_fence_irq.lock: xe_hw_fence_enable_signaling queues `hw` under it */
    pthread_t ran_on[2];
    int in_handler, hw_runs, array_runs, order_ok, lock_ok, queue_twice, requeue;
    bool first, second;
};

static void hw_fn(struct irq_work *work)
{
    struct fence_irq *f = (struct fence_irq *)((char *)work - offsetof(struct fence_irq, hw));

    f->lock_ok = pthread_mutex_lock(&f->lock) == 0;     /* hw_fence_irq_run_cb takes irq->lock */
    f->order_ok = !f->in_handler && f->array_runs == 0;
    f->ran_on[0] = pthread_self();
    f->hw_runs++;
    if (f->requeue-- > 0)
        irq_work_queue(&f->hw);
    else
        irq_work_queue(&f->array);
    pthread_mutex_unlock(&f->lock);
}

static void array_fn(struct irq_work *work)
{
    struct fence_irq *f = (struct fence_irq *)((char *)work - offsetof(struct fence_irq, array));

    f->ran_on[1] = pthread_self();
    f->array_runs++;
}

static void fence_handler(void *arg)
{
    struct fence_irq *f = arg;

    f->in_handler = 1;
    pthread_mutex_lock(&f->lock);
    f->first = irq_work_queue(&f->hw);
    if (f->queue_twice)
        f->second = irq_work_queue(&f->hw);
    pthread_mutex_unlock(&f->lock);
    f->in_handler = 0;
}

static void fence_irq_init(struct fence_irq *f)
{
    pthread_mutexattr_t a;

    *f = (struct fence_irq){ 0 };
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_ERRORCHECK);    /* a relock by its holder fails, as it would hang */
    pthread_mutex_init(&f->lock, &a);
    init_irq_work(&f->hw, hw_fn);
    init_irq_work(&f->array, array_fn);
}

/* 1. The works a handler queues run on its thread once it has returned, the works they queue included, and none
 * reaches the taskqueue. Budget per fence interrupt: two function calls, no taskqueue enqueue. */
static void case_handler(void)
{
    struct fence_irq f;
    const int tq = atomic_load(&hk_tq_enqueued);
    const unsigned long long here = count(0);

    fence_irq_init(&f);
    handler_call(fence_handler, &f);
    expect(f.first && f.hw_runs == 1 && f.array_runs == 1, "a handler's fence work and the array work it queues both run");
    expect(pthread_equal(f.ran_on[0], pthread_self()) && pthread_equal(f.ran_on[1], pthread_self()),
           "they run on the interrupt thread");
    expect(f.order_ok && f.lock_ok, "the fence work runs after the handler returned, without the handler's lock");
    expect(atomic_load(&hk_tq_enqueued) == tq && count(0) == here + 2, "no work of the handler went to the taskqueue");
}

/* 2. Queued twice in one handler call it runs once; queued again by its own function it runs again in the same pass. */
static void case_pending(void)
{
    struct fence_irq f;

    fence_irq_init(&f);
    f.queue_twice = 1;
    handler_call(fence_handler, &f);
    expect(f.first && !f.second && f.hw_runs == 1, "a work that is already pending is not queued again");
    fence_irq_init(&f);
    f.requeue = 3;
    handler_call(fence_handler, &f);
    expect(f.hw_runs == 4 && f.array_runs == 1, "a work queued again by its function runs again before the handler call ends");
}

/* 3. Outside a handler call the work goes to the taskqueue, as before. */
static void case_outside(void)
{
    struct fence_irq f;
    const int tq = atomic_load(&hk_tq_enqueued);
    const unsigned long long queued = count(1);

    fence_irq_init(&f);
    expect(irq_work_queue(&f.hw) && f.hw_runs == 0 && atomic_load(&hk_tq_enqueued) == tq + 1 && count(1) == queued + 1,
           "a work queued outside a handler call is handed to the taskqueue");
}

/* 4. dma_fence_chain_irq_work drops the last reference of the fence that holds its work; the fence is freed after a
 * grace period. Nothing reads the work once its RCU read section has ended (the sanitizer reports a read). */
struct chain { struct irq_work work; int *runs; };

static void chain_fn(struct irq_work *work)
{
    struct chain *c = (struct chain *)work;

    (*c->runs)++;
    hk_free_rcu(c);
}

static void chain_handler(void *arg) { irq_work_queue(arg); }

static void case_freed_by_its_function(void)
{
    int runs = 0;

    for (int i = 0; i < 3; i++) {
        struct chain *c = malloc(sizeof(*c));

        c->runs = &runs;
        init_irq_work(&c->work, chain_fn);
        handler_call(chain_handler, &c->work);
    }
    expect(runs == 3, "a work whose function frees it runs once per queue");
}

/* 5. Two vectors: each interrupt thread runs its own works while a third thread queues to the taskqueue. */
struct vector { struct fence_irq f; int rounds, bad; };

static void *vector_thread(void *arg)
{
    struct vector *v = arg;

    for (int i = 0; i < v->rounds; i++) {
        handler_call(fence_handler, &v->f);
        if (!pthread_equal(v->f.ran_on[0], pthread_self()) || !pthread_equal(v->f.ran_on[1], pthread_self()))
            v->bad++;
    }
    return NULL;
}

static void *outside_thread(void *arg)
{
    struct fence_irq *f = arg;

    for (int i = 0; i < 20000; i++)
        irq_work_queue(&f->hw);
    return NULL;
}

static void case_two_vectors(void)
{
    struct vector v[2];
    struct fence_irq other;
    pthread_t t[3];
    const int tq = atomic_load(&hk_tq_enqueued);

    fence_irq_init(&other);
    for (int i = 0; i < 2; i++) {
        fence_irq_init(&v[i].f);
        v[i].rounds = 20000;
        v[i].bad = 0;
        pthread_create(&t[i], NULL, vector_thread, &v[i]);
    }
    pthread_create(&t[2], NULL, outside_thread, &other);
    for (int i = 0; i < 3; i++)
        pthread_join(t[i], NULL);
    expect(v[0].bad == 0 && v[1].bad == 0 && v[0].f.hw_runs == 20000 && v[1].f.array_runs == 20000,
           "each vector's works run on that vector's thread");
    expect(other.hw_runs == 0 && atomic_load(&hk_tq_enqueued) == tq + 20000,
           "a thread outside a handler call never takes a vector's frame");
}

/* 6. irq_work_sync returns only when the function an interrupt thread is running has returned. */
struct slow { struct irq_work work; sem_t *entered, *release; atomic_int done; };

static void slow_fn(struct irq_work *work)
{
    struct slow *s = (struct slow *)work;

    sem_post(s->entered);
    sem_wait(s->release);
    atomic_store(&s->done, 1);
}

static void slow_handler(void *arg) { irq_work_queue(arg); }
static void *slow_thread(void *arg) { handler_call(slow_handler, arg); return NULL; }
static void *sync_thread(void *arg)
{
    struct slow *s = arg;

    irq_work_sync(&s->work);
    return (void *)(intptr_t)atomic_load(&s->done);
}

static void case_sync(void)
{
    struct slow s = { .done = 0 };
    pthread_t irq, sync;
    void *done_at_return;

    sem_unlink("/bsxe-iw-entered");
    sem_unlink("/bsxe-iw-release");
    s.entered = sem_open("/bsxe-iw-entered", O_CREAT, 0600, 0);
    s.release = sem_open("/bsxe-iw-release", O_CREAT, 0600, 0);
    init_irq_work(&s.work, slow_fn);
    pthread_create(&irq, NULL, slow_thread, &s);
    sem_wait(s.entered);
    pthread_create(&sync, NULL, sync_thread, &s);
    usleep(20000);                                  /* the sync thread is in its wait by now */
    sem_post(s.release);
    pthread_join(sync, &done_at_return);
    pthread_join(irq, NULL);
    expect(done_at_return != NULL, "irq_work_sync waits for a function running on an interrupt thread");
    sem_close(s.entered);
    sem_close(s.release);
    sem_unlink("/bsxe-iw-entered");
    sem_unlink("/bsxe-iw-release");
}

/* 7. More open handler calls than slots (bsxe_pci.cpp registers at most 8 vectors): the ninth call's works take the
 * taskqueue and the call is counted. */
static sem_t *hold_entered, *hold_release;

static void hold_handler(void *arg) { (void)arg; sem_post(hold_entered); sem_wait(hold_release); }
static void *hold_thread(void *arg) { handler_call(hold_handler, arg); return NULL; }

static void case_no_slot(void)
{
    pthread_t t[8];
    struct fence_irq f;
    const int tq = atomic_load(&hk_tq_enqueued);
    const unsigned long long none = count(2);

    sem_unlink("/bsxe-iw-hold-entered");
    sem_unlink("/bsxe-iw-hold-release");
    hold_entered = sem_open("/bsxe-iw-hold-entered", O_CREAT, 0600, 0);
    hold_release = sem_open("/bsxe-iw-hold-release", O_CREAT, 0600, 0);
    for (int i = 0; i < 8; i++)
        pthread_create(&t[i], NULL, hold_thread, NULL);
    for (int i = 0; i < 8; i++)
        sem_wait(hold_entered);
    fence_irq_init(&f);
    handler_call(fence_handler, &f);
    expect(f.hw_runs == 0 && atomic_load(&hk_tq_enqueued) == tq + 1 && count(2) == none + 1,
           "a handler call without a free slot hands its works to the taskqueue");
    for (int i = 0; i < 8; i++)
        sem_post(hold_release);
    for (int i = 0; i < 8; i++)
        pthread_join(t[i], NULL);
    fence_irq_init(&f);
    handler_call(fence_handler, &f);
    expect(f.hw_runs == 1 && f.array_runs == 1, "a slot is free again when its handler call has ended");
    sem_close(hold_entered);
    sem_close(hold_release);
    sem_unlink("/bsxe-iw-hold-entered");
    sem_unlink("/bsxe-iw-hold-release");
}

int main(void)
{
    case_handler();
    case_pending();
#ifndef IRQWORK_CONTROL     /* the control's works never run, and the cases below wait for them */
    case_outside();
    case_freed_by_its_function();
    case_two_vectors();
    case_sync();
    case_no_slot();
#endif
    if (atomic_load(&failures)) {
        printf("irq-work %d FAIL\n", atomic_load(&failures));
        return 1;
    }
    printf("irq-work all PASS\n");
    return 0;
}
