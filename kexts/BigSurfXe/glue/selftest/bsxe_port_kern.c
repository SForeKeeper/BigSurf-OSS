/* SPDX-License-Identifier: MIT */
/*
 * Kernel implementation of bsxe_port.h, a LinuxKPI unit of the kext. Threads are NullMoth kernel threads via
 * kthread_add (they get a lazily allocated `current` like xe's own; see bsxe_port_kthread), the clock is ktime, sleeps are msleep, records go to the v1 log through the
 * service's bsxe_log_v1 (glue/include/bsxe_hooks.h). Nothing here changes the caller's task->state except
 * bsxe_port_sleep_ms (msleep), which the cases never call inside a lost-wakeup window.
 */
#include <linux/kernel.h>
#include <linux/kthread.h>
#include <linux/sched.h>
#include <linux/delay.h>
#include <linux/ktime.h>
#include <linux/slab.h>
#include <linux/smp.h>
#include <linux/err.h>

#include "bsxe_hooks.h"
#include "bsxe_port.h"

struct bsxe_port_thread {
	void (*fn)(void *);
	void *arg;
	volatile int done;
};

unsigned long long bsxe_port_now_ns(void)
{
	return (unsigned long long)ktime_get_ns();
}

/*
 * A NullMoth kernel thread, not kthread_run (first Surface run, b1 stage 1 hang): NullMoth's kthread_add
 * (bsdcompat/src/nmx_misc.c) starts the thread at once and returns no struct thread (*newtdp = NULL), so the
 * LinuxKPI kthread_run macro hands NULL to linux_kthread_setup_and_run() (NULL->td_lkpi_task on the caller) while
 * the new thread calls through a never-set task_fn. The thread gets its `current` on first use (__lkpi_current)
 * and NullMoth's kthread_exit path releases it.
 */
static void bsxe_port_kthread(void *p)
{
	struct bsxe_port_thread *t = p;

	t->fn(t->arg);
	/* last access to t: the joiner may free it as soon as it sees done */
	__atomic_store_n(&t->done, 1, __ATOMIC_RELEASE);
}

int bsxe_port_thread_start(struct bsxe_port_thread **out, void (*fn)(void *), void *arg, const char *name)
{
	struct bsxe_port_thread *t = kzalloc(sizeof(*t), GFP_KERNEL);
	int err;

	if (t == NULL)
		return -ENOMEM;
	t->fn = fn;
	t->arg = arg;
	err = kthread_add(bsxe_port_kthread, t, NULL, NULL, 0, 0, "%s", name);
	if (err != 0) {
		kfree(t);
		return -err;
	}
	*out = t;
	return 0;
}

int bsxe_port_thread_join(struct bsxe_port_thread *t, unsigned timeout_ms)
{
	unsigned long long end = bsxe_port_now_ns() + (unsigned long long)timeout_ms * 1000000ULL;

	while (!__atomic_load_n(&t->done, __ATOMIC_ACQUIRE)) {
		if (bsxe_port_now_ns() > end)
			return -ETIMEDOUT;
		msleep(1);
	}
	kfree(t);
	return 0;
}

void bsxe_port_relax(void)
{
	cpu_relax();
}

void bsxe_port_sleep_ms(unsigned ms)
{
	msleep(ms);
}

int bsxe_port_cpu(void)
{
	return (int)smp_processor_id();
}

int bsxe_port_migrate(int from, unsigned tries)
{
	for (unsigned i = 0; i < tries; i++) {
		int cpu;

		msleep(1);
		cpu = bsxe_port_cpu();
		if (cpu != from)
			return cpu;
	}
	return -1;
}

void bsxe_port_emit(int rc, const char *pairs)
{
	bsxe_log_v1("step", rc, pairs);
}

void *bsxe_port_zalloc(unsigned long size)
{
	return kzalloc(size, GFP_KERNEL);
}

void bsxe_port_free(void *p)
{
	kfree(p);
}
