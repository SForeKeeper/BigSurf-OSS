/* SPDX-License-Identifier: MIT */
/*
 * The self-test's port: the primitives the cases need besides the shim API under test (glue-plan.md §8.9).
 *
 * Two implementations, same contract:
 *   kernel  glue/selftest/bsxe_port_kern.c (a LinuxKPI unit: NullMoth kthread_add, ktime, msleep, bsxe_log_v1);
 *   host    tests/selftest/host/bsxe_port_host.c (pthreads; a virtual CPU number per thread).
 *
 * None of these may change the calling task's LinuxKPI state (task->state): the lost-wakeup cases call
 * bsxe_port_relax()/bsxe_port_now_ns() while the task is TASK_UNINTERRUPTIBLE. bsxe_port_sleep_ms() is only
 * called outside such windows.
 */
#ifndef BSXE_PORT_H
#define BSXE_PORT_H

#ifdef __cplusplus
extern "C" {
#endif

struct bsxe_port_thread;

/* Monotonic nanoseconds. */
unsigned long long bsxe_port_now_ns(void);

/*
 * Starts fn(arg) on a new thread that can call LinuxKPI (it has a `current`). Returns 0 or a negative errno.
 * The thread must not touch `arg` after fn returns.
 */
int bsxe_port_thread_start(struct bsxe_port_thread **out, void (*fn)(void *), void *arg, const char *name);

/*
 * Waits up to timeout_ms for the thread's fn to return. 0: returned (the handle is freed). Negative: still
 * running; the handle is intentionally leaked, because the thread may still use it.
 */
int bsxe_port_thread_join(struct bsxe_port_thread *t, unsigned timeout_ms);

/* One spin-wait iteration (cpu_relax / yield). Never sleeps through LinuxKPI. */
void bsxe_port_relax(void);

/* Sleeps about ms milliseconds. May use LinuxKPI sleeping; not inside a lost-wakeup window. */
void bsxe_port_sleep_ms(unsigned ms);

/* The CPU the caller runs on (a hint in the kernel: it may change right after). */
int bsxe_port_cpu(void);

/*
 * Tries to let the caller resume on a CPU other than `from` while it may be inside a sleepable section:
 * kernel: up to `tries` 1 ms sleeps until the CPU number differs; host: moves the thread to the next virtual
 * CPU after one short sleep. Returns the new CPU, or -1 when no migration was observed.
 */
int bsxe_port_migrate(int from, unsigned tries);

/* One finished subtest: kernel bsxe_log_v1("step", rc, pairs); host prints a v1 line. */
void bsxe_port_emit(int rc, const char *pairs);

/* Zeroed allocation for case state shared with threads (kzalloc/kfree; host calloc/free). */
void *bsxe_port_zalloc(unsigned long size);
void bsxe_port_free(void *p);

#ifdef __cplusplus
}
#endif
#endif
