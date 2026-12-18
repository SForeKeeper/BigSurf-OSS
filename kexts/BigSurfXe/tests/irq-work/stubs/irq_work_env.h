/* SPDX-License-Identifier: MIT */
/*
 * The host environment of ../IrqWorkTests.c: what LinuxKPI's <linux/irq_work.h> (compiled with its fork edits) and
 * glue/xe/bsxe_irq_work.c take from the kernel. One host thread is one xnu thread. The taskqueue is a counter: a
 * work handed to it is recorded and never run, so a test sees which works left the interrupt thread.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct task { void (*ta_func)(void *, int); void *ta_context; };
struct taskqueue;
struct workqueue_struct { struct taskqueue *taskqueue; };
extern struct workqueue_struct *system_wq;
#define TASK_INIT(t, pri, fn, ctx) do { (t)->ta_func = (fn); (t)->ta_context = (ctx); } while (0)
#define TASK_INITIALIZER(pri, fn, ctx) { .ta_func = (fn), .ta_context = (ctx) }
#define TASKQUEUE_FAIL_IF_PENDING 1
int taskqueue_enqueue_flags(struct taskqueue *q, struct task *t, int flags);
void taskqueue_drain(struct taskqueue *q, struct task *t);

struct llist_node { struct llist_node *next; };

/* An RCU read section per host thread; memory given to hk_free_rcu is freed when the calling thread's outermost
 * section ends, as kfree_rcu frees a dma_fence after a grace period. */
void rcu_read_lock(void);
void rcu_read_unlock(void);
void synchronize_rcu(void);
void hk_free_rcu(void *p);

void msleep(unsigned int ms);
