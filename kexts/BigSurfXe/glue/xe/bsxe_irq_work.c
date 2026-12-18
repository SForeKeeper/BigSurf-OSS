// SPDX-License-Identifier: MIT
/*
 * irq_work that runs on the interrupt thread (fork edit E-LKPI-IRQWORK-HERE in <linux/irq_work.h>).
 *
 * Linux runs an irq_work in interrupt context on the CPU that queued it; queued from a hard interrupt handler, it
 * runs as soon as that handler returns (kernel/irq_work.c irq_work_queue and irq_work_run). xe signals its hardware
 * fences from one (xe_hw_fence.c xe_hw_fence_irq_run, called by xe_hw_engine_handle_irq), and dma-fence-array and
 * dma-fence-chain signal their composite fence from one, so the thread that waits for a job is woken straight from
 * the interrupt.
 *
 * Here xe's handler runs on a thread, the vector's IOInterruptEventSource work loop (irq_action in
 * glue/xnu/platform/bsxe_pci.cpp), and LinuxKPI's irq_work_queue hands the work to a taskqueue thread: the waiter
 * was woken by the third thread after the interrupt (#1045). With this file a work queued while irq_action runs
 * the handler is kept on that call's frame and run by bsxe_irq_work_leave once the handler has returned: on the
 * interrupt thread, with none of the handler's locks held, and together with the works those runs queue (a
 * hardware fence's callback queues the fence array's work). A work queued on any other thread still goes to the
 * taskqueue.
 *
 * Not a call from inside irq_work_queue: xe_hw_fence_enable_signaling queues the fence work under the lock its
 * function takes, and dma_fence_array's callback runs under the lock of the fence that signalled.
 *
 * State. A frame and its list belong to one thread. A slot of bsxe_iw_slot names the thread whose irq_action call
 * is open and is written by that thread only; other threads only compare its thread with their own. A work's
 * bsxe_state follows Linux's flags: PENDING while it is on a frame, BUSY from the claim until its function has
 * returned. As on Linux, a work claimed again while its function runs is run again, possibly on another interrupt
 * thread at the same time, so a function takes its own lock (hw_fence_irq_run_cb does).
 *
 * A work that is pending on the taskqueue and is then queued on an interrupt thread runs once in each place. The
 * three irq_work functions in the build allow it: xe's fence work looks at its pending list under its lock each
 * time, and a dma-fence-array or dma-fence-chain work is queued once per run of its function.
 */
#include <linux/delay.h>
#include <linux/irq_work.h>
#include <linux/rcupdate.h>

#include "bsxe_hooks.h"

void *bsxe_iw_thread(void) __asm("_current_thread");

#define BSXE_IW_PENDING	1u	/* on a frame's list; bsxe_next is the list's */
#define BSXE_IW_BUSY	2u	/* claimed, and its function has not returned since */

/* One per vector: bsxe_pci.cpp keeps at most kIrqSlots (8) vectors, each with a work-loop thread of its own. */
#define BSXE_IW_SLOTS	8

static struct {
	void *thread;			/* xnu thread inside irq_action's handler call, or NULL */
	struct bsxe_irq_frame *frame;	/* that call's frame; read by `thread` only */
} bsxe_iw_slot[BSXE_IW_SLOTS];

/* debug.bigsurfxe_wake_path: works run on an interrupt thread, works handed to the taskqueue, and handler calls
 * that found every slot taken (their works went to the taskqueue; more vectors than BSXE_IW_SLOTS). */
static unsigned long long bsxe_iw_here, bsxe_iw_queued, bsxe_iw_no_slot;

static struct bsxe_irq_frame *bsxe_iw_frame(void)
{
	void *self = bsxe_iw_thread();

	for (int i = 0; i < BSXE_IW_SLOTS; i++)
		if (__atomic_load_n(&bsxe_iw_slot[i].thread, __ATOMIC_RELAXED) == self)
			return bsxe_iw_slot[i].frame;
	return NULL;
}

/*
 * irq_work_queue's first step, on any thread, under any lock (it takes none and does not sleep). 1: the work was put
 * on the calling interrupt thread's frame. 0: it was already on a frame, Linux's "already pending". -1: the caller
 * is not inside an interrupt handler call and queues the work on the taskqueue.
 */
int bsxe_irq_work_queue(struct irq_work *work)
{
	struct bsxe_irq_frame *frame = bsxe_iw_frame();

	if (!frame) {
		__atomic_fetch_add(&bsxe_iw_queued, 1, __ATOMIC_RELAXED);
		return -1;
	}
	if (__atomic_fetch_or(&work->bsxe_state, BSXE_IW_PENDING | BSXE_IW_BUSY, __ATOMIC_ACQ_REL) & BSXE_IW_PENDING)
		return 0;
	work->bsxe_next = NULL;
	*frame->tail = work;
	frame->tail = &work->bsxe_next;
	return 1;
}

/*
 * irq_action, on the vector's work-loop thread, before it calls the driver's handler. `frame` lives on that call's
 * stack until bsxe_irq_work_leave. Without a free slot the frame stays unregistered and the handler's works go to
 * the taskqueue.
 */
void bsxe_irq_work_enter(struct bsxe_irq_frame *frame)
{
	void *self = bsxe_iw_thread();

	frame->head = NULL;
	frame->tail = &frame->head;
	frame->slot = -1;
	for (int i = 0; i < BSXE_IW_SLOTS; i++) {
		void *none = NULL;

		if (__atomic_compare_exchange_n(&bsxe_iw_slot[i].thread, &none, self, false, __ATOMIC_ACQ_REL,
						__ATOMIC_RELAXED)) {
			bsxe_iw_slot[i].frame = frame;
			frame->slot = i;
			return;
		}
	}
	__atomic_fetch_add(&bsxe_iw_no_slot, 1, __ATOMIC_RELAXED);
}

/*
 * irq_action, after the handler returned: runs the frame's works in the order they were queued, those queued by the
 * runs included, then closes the frame. May sleep (the functions take the port's mutex-backed spinlocks).
 *
 * The function runs in an RCU read section, as LinuxKPI's linux_irq_work_fn runs it, and BUSY is cleared inside the
 * same section: dma_fence_chain_irq_work drops the last reference of the fence its work is part of, and a fence is
 * freed after a grace period (dma_fence_free).
 */
void bsxe_irq_work_leave(struct bsxe_irq_frame *frame)
{
	struct irq_work *work;

	if (frame->slot < 0)
		return;
	while ((work = frame->head) != NULL) {
		unsigned int busy = BSXE_IW_BUSY;

		frame->head = work->bsxe_next;
		if (!frame->head)
			frame->tail = &frame->head;
		/* from here the work may be claimed again: bsxe_next is free for the next frame */
		__atomic_fetch_and(&work->bsxe_state, ~BSXE_IW_PENDING, __ATOMIC_ACQ_REL);
		rcu_read_lock();
		work->func(work);
		/* stays BUSY when the work was claimed again meanwhile (kernel/irq_work.c irq_work_single) */
		__atomic_compare_exchange_n(&work->bsxe_state, &busy, 0, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
		rcu_read_unlock();
		__atomic_fetch_add(&bsxe_iw_here, 1, __ATOMIC_RELAXED);
	}
	__atomic_store_n(&bsxe_iw_slot[frame->slot].thread, NULL, __ATOMIC_RELEASE);
}

/*
 * irq_work_sync's second step, after it drained the taskqueue: returns when the work is on no frame and its function
 * is not running on an interrupt thread. Sleeps; not from an interrupt handler call, which would wait for itself.
 * 1 ms between looks: no caller is on a frame path (the build has no irq_work_sync call).
 */
void bsxe_irq_work_sync(struct irq_work *work)
{
	while (__atomic_load_n(&work->bsxe_state, __ATOMIC_ACQUIRE))
		msleep(1);
}

void bsxe_irq_work_counts(unsigned long long out[3])
{
	out[0] = __atomic_load_n(&bsxe_iw_here, __ATOMIC_RELAXED);
	out[1] = __atomic_load_n(&bsxe_iw_queued, __ATOMIC_RELAXED);
	out[2] = __atomic_load_n(&bsxe_iw_no_slot, __ATOMIC_RELAXED);
}
