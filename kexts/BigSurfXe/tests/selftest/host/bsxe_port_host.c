/* SPDX-License-Identifier: MIT */
/*
 * Host implementation of glue/selftest/bsxe_port.h: pthreads with a LinuxKPI record per thread
 * (hostkpi_thread_enter/leave), host_os.h clock and sleeps, virtual CPUs for bsxe_port_migrate.
 */
#include <pthread.h>
#include <stdlib.h>

#include "host_os.h"
#include "../../../glue/selftest/bsxe_port.h"

void bsxe_host_emit(int rc, const char *pairs);    /* bsxe_st_host_main.cpp: validates and records the line */

struct bsxe_port_thread {
	void (*fn)(void *);
	void *arg;
	const char *name;
	volatile int done;
};

static void *bsxe_port_tramp(void *p)
{
	struct bsxe_port_thread *t = p;

	hostkpi_thread_enter(t->name);
	t->fn(t->arg);
	hostkpi_thread_leave();
	__atomic_store_n(&t->done, 1, __ATOMIC_RELEASE);
	return NULL;
}

unsigned long long bsxe_port_now_ns(void)
{
	return hos_now_ns();
}

int bsxe_port_thread_start(struct bsxe_port_thread **out, void (*fn)(void *), void *arg, const char *name)
{
	struct bsxe_port_thread *t = calloc(1, sizeof(*t));
	pthread_t th;

	if (t == NULL)
		return -12;
	t->fn = fn;
	t->arg = arg;
	t->name = name;
	if (pthread_create(&th, NULL, bsxe_port_tramp, t) != 0) {
		free(t);
		return -11;
	}
	pthread_detach(th);
	*out = t;
	return 0;
}

int bsxe_port_thread_join(struct bsxe_port_thread *t, unsigned timeout_ms)
{
	unsigned long long end = hos_now_ns() + (unsigned long long)timeout_ms * 1000000ULL;

	while (!__atomic_load_n(&t->done, __ATOMIC_ACQUIRE)) {
		if (hos_now_ns() > end)
			return -60;
		hos_sleep_ns(200000ULL);
	}
	free(t);
	return 0;
}

void bsxe_port_relax(void)
{
	hos_yield();
}

void bsxe_port_sleep_ms(unsigned ms)
{
	hos_sleep_ns((unsigned long long)ms * 1000000ULL);
}

int bsxe_port_cpu(void)
{
	return hostkpi_vcpu_get();
}

int bsxe_port_migrate(int from, unsigned tries)
{
	int to;

	(void)from;
	(void)tries;
	hos_sleep_ns(1000000ULL);              /* the reader blocks, as it would before XNU moves it */
	to = hostkpi_vcpu_fresh();
	hostkpi_vcpu_set(to);
	return to;
}

void bsxe_port_emit(int rc, const char *pairs)
{
	bsxe_host_emit(rc, pairs);
}

void *bsxe_port_zalloc(unsigned long size)
{
	return calloc(1, size ? size : 1);
}

void bsxe_port_free(void *p)
{
	free(p);
}
