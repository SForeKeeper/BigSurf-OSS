/* SPDX-License-Identifier: MIT */
/* Host side of host_os.h: pthreads, libc. */
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <sched.h>

#include "host_os.h"

static pthread_mutex_t hos_wait_lock = PTHREAD_MUTEX_INITIALIZER;

struct hos_waiter {
	const void *event;
	unsigned long long deadline;
	int registered;                /* on the wait list */
	int woken;
	int cond_ready;
	pthread_cond_t cond;
	struct hos_waiter *next;
};

static struct hos_waiter *hos_waiters;
static __thread struct hos_waiter hos_me;
static __thread void *hos_tls;
static __thread int hos_tid;
static int hos_next_tid;

unsigned long long hos_now_ns(void)
{
	static unsigned long long base;
	struct timespec ts;
	unsigned long long now;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	now = (unsigned long long)ts.tv_sec * 1000000000ULL + (unsigned long long)ts.tv_nsec;
	if (__atomic_load_n(&base, __ATOMIC_ACQUIRE) == 0) {
		unsigned long long zero = 0;
		(void)__atomic_compare_exchange_n(&base, &zero, now - 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
	}
	return now - __atomic_load_n(&base, __ATOMIC_ACQUIRE);
}

/* caller holds hos_wait_lock */
static void hos_unlink(struct hos_waiter *w)
{
	struct hos_waiter **pp = &hos_waiters;

	while (*pp != NULL && *pp != w)
		pp = &(*pp)->next;
	if (*pp == w)
		*pp = w->next;
	w->next = NULL;
	w->registered = 0;
}

void hos_assert_wait(const void *event, unsigned long long deadline_ns)
{
	struct hos_waiter *w = &hos_me;

	pthread_mutex_lock(&hos_wait_lock);
	if (!w->cond_ready) {
		pthread_cond_init(&w->cond, NULL);
		w->cond_ready = 1;
	}
	if (w->registered)
		hos_unlink(w);
	w->event = event;
	w->deadline = deadline_ns;
	w->woken = 0;
	w->registered = 1;
	w->next = hos_waiters;
	hos_waiters = w;
	pthread_mutex_unlock(&hos_wait_lock);
}

int hos_block(void)
{
	struct hos_waiter *w = &hos_me;
	int timed_out = 0;

	pthread_mutex_lock(&hos_wait_lock);
	while (!w->woken) {
		if (!w->registered)
			break;                 /* nothing asserted: XNU returns at once */
		if (w->deadline != 0) {
			unsigned long long now = hos_now_ns();
			struct timespec rel;

			if (now >= w->deadline) {
				timed_out = 1;
				break;
			}
			rel.tv_sec = (time_t)((w->deadline - now) / 1000000000ULL);
			rel.tv_nsec = (long)((w->deadline - now) % 1000000000ULL);
			(void)pthread_cond_timedwait_relative_np(&w->cond, &hos_wait_lock, &rel);
		} else {
			pthread_cond_wait(&w->cond, &hos_wait_lock);
		}
	}
	if (w->registered)
		hos_unlink(w);
	if (w->woken)
		timed_out = 0;
	w->woken = 0;
	pthread_mutex_unlock(&hos_wait_lock);
	return timed_out;
}

int hos_wakeup(const void *event, int one)
{
	struct hos_waiter **pp = &hos_waiters;
	int n = 0;

	pthread_mutex_lock(&hos_wait_lock);
	while (*pp != NULL) {
		struct hos_waiter *w = *pp;

		if (w->event == event) {
			*pp = w->next;
			w->next = NULL;
			w->registered = 0;
			w->woken = 1;
			pthread_cond_signal(&w->cond);
			n++;
			if (one)
				break;
			continue;
		}
		pp = &w->next;
	}
	pthread_mutex_unlock(&hos_wait_lock);
	return n;
}

void *hos_lock_alloc(void)
{
	pthread_mutex_t *m = calloc(1, sizeof(*m));

	if (m != NULL)
		pthread_mutex_init(m, NULL);
	return m;
}

void hos_lock_free(void *l)
{
	if (l == NULL)
		return;
	pthread_mutex_destroy(l);
	free(l);
}

void hos_lock(void *l)
{
	pthread_mutex_lock(l);
}

void hos_unlock(void *l)
{
	pthread_mutex_unlock(l);
}

void *hos_tls_get(void)
{
	return hos_tls;
}

void hos_tls_set(void *p)
{
	hos_tls = p;
}

int hos_thread_id(void)
{
	if (hos_tid == 0)
		hos_tid = __atomic_add_fetch(&hos_next_tid, 1, __ATOMIC_RELAXED);
	return hos_tid;
}

void hos_yield(void)
{
	sched_yield();
}

void hos_sleep_ns(unsigned long long ns)
{
	struct timespec ts = { (time_t)(ns / 1000000000ULL), (long)(ns % 1000000000ULL) };

	while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
		;
}

struct hos_spawn_arg {
	void (*fn)(void *);
	void *arg;
};

static void *hos_spawn_main(void *p)
{
	struct hos_spawn_arg a = *(struct hos_spawn_arg *)p;

	free(p);
	a.fn(a.arg);
	return NULL;
}

int hos_spawn(void (*fn)(void *), void *arg)
{
	struct hos_spawn_arg *a = malloc(sizeof(*a));
	pthread_t t;

	if (a == NULL)
		return -1;
	a->fn = fn;
	a->arg = arg;
	if (pthread_create(&t, NULL, hos_spawn_main, a) != 0) {
		free(a);
		return -1;
	}
	pthread_detach(t);
	return 0;
}

void *hos_calloc(unsigned long n)
{
	return calloc(1, n ? n : 1);
}

void hos_free(void *p)
{
	free(p);
}

int hos_vlog(const char *fmt, __builtin_va_list ap)
{
	return vfprintf(stderr, fmt, ap);
}

void hos_panic(const char *msg)
{
	fprintf(stderr, "hostkpi panic: %s\n", msg);
	abort();
}
