// SPDX-License-Identifier: MIT
/*
 * xnu's thread and wait calls that nmx_page.c's pool refill worker makes (pool_thread_main, pool_start, pool_stop),
 * for host tests that compile the pool. The tests never start the worker: they run its pass, pool_refill, on the test
 * thread, and its tick, pool_tick, too. A wakeup is counted (pool_wakeups); starting a thread fails; a wait aborts,
 * because nothing here may block; the clock stands at 0.
 */
#ifndef POOL_THREAD_DOUBLE_H
#define POOL_THREAD_DOUBLE_H

#include <stdint.h>
#include <stdlib.h>

typedef void *thread_t;
typedef void *event_t;
typedef int wait_result_t;
#define THREAD_UNINT 0
#define THREAD_AWAKENED 0
#define THREAD_CONTINUE_NULL NULL
#define KERN_SUCCESS 0

static int pool_wakeups;
static int thread_wakeup_prim(event_t event, int one_thread, int result)
{
    (void)event; (void)one_thread; (void)result;
    pool_wakeups++;
    return 0;
}
static int kernel_thread_start(void (*fn)(void *, wait_result_t), void *arg, thread_t *th)
{
    (void)fn; (void)arg; (void)th;
    return 1;
}
static void thread_set_thread_name(thread_t th, const char *name) { (void)th; (void)name; }
static void thread_deallocate(thread_t th) { (void)th; }
static void thread_terminate(thread_t th) { (void)th; abort(); }
static thread_t current_thread(void) { return NULL; }
static int assert_wait(event_t event, int interruptible) { (void)event; (void)interruptible; abort(); }
static int assert_wait_deadline(event_t event, int interruptible, uint64_t deadline)
{
    (void)event; (void)interruptible; (void)deadline;
    abort();
}
static int thread_block(void *continuation) { (void)continuation; abort(); }
static uint64_t mach_absolute_time(void) { return 0; }
static void clock_interval_to_deadline(uint32_t interval, uint32_t scale, uint64_t *deadline)
{
    (void)interval; (void)scale;
    *deadline = 0;
}

#endif
