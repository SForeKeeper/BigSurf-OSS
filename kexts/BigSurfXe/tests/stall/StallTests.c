// SPDX-License-Identifier: MIT
/*
 * #741: the shim's mutex hold and contended-wait readout (fork edit E-NMX-LOCKTIME) with the actual lock text:
 * nmx_lock.c's mutex functions (tools/tests/test_xe_stall.py pastes them, edited or pristine, at ACTUAL_LOCK_SOURCES)
 * and glue/xe/bsxe_stall.c, between the doubles below. xnu's lck_mtx is a 16-byte word lock, initialised in place
 * (fork edit E-NMX-LOCKVAL: the mutex holds it as nmx_lck_storage) or allocated (the pristine text), lck_spin a
 * pthread mutex, mach_absolute_time a clock the cases move (nanoseconds, as on x86_64), thread_tid a per-thread
 * number.
 */
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

typedef int boolean_t;
typedef unsigned int u_int;
typedef struct { volatile uint64_t held; uint64_t pad; } lck_mtx_t;
typedef struct { pthread_mutex_t m; } lck_spin_t;
struct nmx_lck_storage { uint64_t nls_word[2]; };
_Static_assert(sizeof(lck_mtx_t) == sizeof(struct nmx_lck_storage), "lck_mtx_t double fits the mutex's storage");
#define LCK_ATTR_NULL NULL
enum { NMX_LC_NONE = 0, NMX_LC_MTX, NMX_LC_SPIN, NMX_LC_SX, NMX_LC_RW };
struct lock_object { const char *lo_name; u_int lo_class; u_int lo_flags; };
#define LO_INITIALIZED 0x00010000
#define LO_RECURSABLE 0x00080000
#define LO_SLEEPABLE 0x00100000
#define MTX_SPIN 0x00000001
#define MTX_RECURSE 0x00000004
#define MTX_DEF 0
static void *nmx_lck_grp;

/* ---- the clock, threads and lck_mtx ---- */
static uint64_t clock_ns = 1000000;
static __thread uint64_t my_tid;
static int test_pid, test_cpu;
int nmx_curcpu(void) { return test_cpu; }
int bsxe_gpu_stats;
int proc_selfpid(void) { return test_pid; }
static int contended;	/* a thread is about to block in lck_mtx_lock */

uint64_t mach_absolute_time(void) { return __atomic_load_n(&clock_ns, __ATOMIC_SEQ_CST); }
void absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *result) { *result = abstime; }
void *current_thread(void) { return (void *)pthread_self(); }
uint64_t thread_tid(void *thread) { (void)thread; return my_tid; }
static void advance(uint64_t ns) { __atomic_fetch_add(&clock_ns, ns, __ATOMIC_SEQ_CST); }

static void panic(const char *fmt, ...) { fprintf(stderr, "panic: %s\n", fmt); abort(); }
static void lck_mtx_init(lck_mtx_t *l, void *grp, void *attr) { (void)grp; (void)attr; l->held = 0; }
static void lck_grp_free(void *grp) { (void)grp; }
static lck_mtx_t *lck_mtx_alloc_init(void *grp, void *attr)
{
	lck_mtx_t *l = calloc(1, sizeof(*l));
	lck_mtx_init(l, grp, attr);
	return l;
}
static void lck_mtx_free(lck_mtx_t *l, void *grp) { (void)grp; free(l); }
static lck_spin_t *lck_spin_alloc_init(void *grp, void *attr)
{
	lck_spin_t *l = calloc(1, sizeof(*l));
	(void)grp; (void)attr;
	pthread_mutex_init(&l->m, NULL);
	return l;
}
static void lck_spin_free(lck_spin_t *l, void *grp) { (void)grp; pthread_mutex_destroy(&l->m); free(l); }
static boolean_t lck_mtx_try_lock(lck_mtx_t *l)
{
	uint64_t free_word = 0;
	return __atomic_compare_exchange_n(&l->held, &free_word, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}
static void lck_mtx_lock(lck_mtx_t *l)
{
	__atomic_store_n(&contended, 1, __ATOMIC_SEQ_CST);
	while (!lck_mtx_try_lock(l))
		usleep(10);
}
static void lck_mtx_unlock(lck_mtx_t *l) { __atomic_store_n(&l->held, 0, __ATOMIC_RELEASE); }
static void lck_spin_lock(lck_spin_t *l) { pthread_mutex_lock(&l->m); }
static void lck_spin_unlock(lck_spin_t *l) { pthread_mutex_unlock(&l->m); }
static boolean_t lck_spin_try_lock(lck_spin_t *l) { return pthread_mutex_trylock(&l->m) == 0; }
static void nmx_critical_enter(void) {}
static void nmx_critical_exit(void) {}

// MUTEX_STRUCT

// ACTUAL_LOCK_SOURCES

#include "bsxe_stall.h"

static struct mtx lock;

static void dump(const char *what)
{
	static char buf[4096];

	if (bsxe_stall_format(buf, sizeof(buf)) < 0) {
		printf("%s: format overflow\n", what);
		exit(1);
	}
	printf("== %s\n%s== end\n", what, buf);
}

/* the event loop's thread holds the lock 3.1 ms; a 50 us hold under the floor is not noted */
static void case_hold(void)
{
	my_tid = 0x111;
	mtx_init(&lock, "lnxspin-test", NULL, MTX_DEF);
	nmx_mtx_lock(&lock);
	advance(50000);
	nmx_mtx_unlock(&lock);
	nmx_mtx_lock(&lock);
	advance(3100000);
	nmx_mtx_unlock(&lock);
	dump("hold");
}

static int held;

static void *hold_then_release(void *arg)
{
	(void)arg;
	my_tid = 0x222;
	nmx_mtx_lock(&lock);
	__atomic_store_n(&contended, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n(&held, 1, __ATOMIC_SEQ_CST);
	while (!__atomic_load_n(&contended, __ATOMIC_SEQ_CST))
		usleep(100);	/* the worker reached lck_mtx_lock */
	usleep(1000);
	advance(2500000);	/* 2.5 ms while the worker waits */
	nmx_mtx_unlock(&lock);
	return NULL;
}

/* the commit worker waits 2.5 ms for a mutex another thread holds: the wait names the worker and the holder's site */
static void case_wait(void)
{
	pthread_t t;

	mtx_init(&lock, "lnxspin-test", NULL, MTX_DEF);
	pthread_create(&t, NULL, hold_then_release, NULL);
	while (!__atomic_load_n(&held, __ATOMIC_SEQ_CST))
		usleep(100);
	my_tid = 0x333;
	nmx_mtx_lock(&lock);
	nmx_mtx_unlock(&lock);
	pthread_join(t, NULL);
	dump("wait");
}

static void case_userptr(void)
{
	struct bsxe_bind_probe storage;
	my_tid = 123;
	test_pid = 202;
	assert(!bsxe_bind_probe_begin(&storage));
	assert(!bsxe_stall_userptr_tick());
	const uint64_t prior = mach_absolute_time() - 500;
	assert(bsxe_stall_capture_userptr(test_pid));
	const uint64_t start = mach_absolute_time();
	advance(200000);
	bsxe_stall_note(BSXE_STALL_USERPTR_PREPARE, prior, mach_absolute_time(), 5400, 0, 0, NULL);
	assert(userptr_capture.count[0] == 0);
	bsxe_stall_note(BSXE_STALL_USERPTR_PREPARE, start, mach_absolute_time(), 5400, 0, 0, NULL);
	assert(userptr_capture.count[0] == 1 && userptr_capture.rows[0][0].ns == 200000);
	test_pid = 999;
	assert(!bsxe_bind_probe_begin(&storage));
	assert(!bsxe_stall_userptr_tick());
	bsxe_stall_userptr_bind(start, 5400, NULL);
	assert(!userptr_capture.count[4]);
	bsxe_stall_note(BSXE_STALL_USERPTR_WALK, start, mach_absolute_time(), 37, 0, 0, NULL);
	assert(userptr_capture.count[1] == 0);
	test_pid = 202;
	bsxe_stall_note(BSXE_STALL_USERPTR_WALK, start, mach_absolute_time(), 37, 0, 0, NULL);
	for (unsigned i = 0; i <= USERPTR_CAPTURE_RING; i++) {
		const uint64_t t0 = mach_absolute_time();
		advance(200000);
		bsxe_stall_userptr_registry(t0, 50000, mach_absolute_time(), 5400, i);
	}
	assert(userptr_capture.count[1] == 1 && userptr_capture.count[2] == USERPTR_CAPTURE_RING + 1);
	const struct bsxe_stall_event *last = &userptr_capture.rows[2][0];
	assert(last->tid == 123 && last->ns == 200000 && last->site == 50000 && last->other == USERPTR_CAPTURE_RING);
	assert(stall_rows[BSXE_STALL_USERPTR_REGISTRY].slow == 0);
	test_cpu = 3;
	assert(bsxe_bind_probe_begin(&storage) == &storage && storage.cpu_start == 3);
	assert(!storage.wait && !storage.gpu);
	const uint64_t sg = bsxe_stall_userptr_tick();
	advance(10);
	const uint64_t dma = mach_absolute_time();
	advance(20);
	const uint64_t mapped = mach_absolute_time();
	advance(30);
	bsxe_stall_userptr_sg(sg, dma, mapped, 5400);
	advance(40);
	bsxe_stall_userptr_bind(start, 5400, NULL);
	storage.prepared = mapped;
	test_cpu = 6;
	bsxe_stall_userptr_bind(start, 5400, &storage);
	assert(userptr_capture.binds[1].prepared == mapped && userptr_capture.binds[1].cpu_end == 6);
	assert(!userptr_capture.binds[0].parsed);
	const struct bsxe_stall_event *map = &userptr_capture.rows[3][0];
	const struct bsxe_stall_event *bind = &userptr_capture.rows[4][0];
	assert(map->size == 5400 && map->site == dma && map->other == mapped && map->ns == 60);
	assert(map->tid == bind->tid && bind->size == 5400 && bind->tick == map->tick + 40);
	/* A later unprofiled success reuses the slot without inheriting the previous ioctl's path. */
	for (unsigned int i = 0; i < USERPTR_CAPTURE_RING; i++)
		bsxe_stall_userptr_bind(start, 5400, NULL);
	assert(!userptr_capture.binds[1].parsed);
	advance(USERPTR_CAPTURE_NS);
	assert(!bsxe_stall_userptr_tick());
	bsxe_stall_userptr_bind(start, 5400, NULL);
	assert(userptr_capture.count[4] == USERPTR_CAPTURE_RING + 2 && !bsxe_bind_probe_begin(&storage));
	bsxe_stall_note(BSXE_STALL_USERPTR_WALK, start, mach_absolute_time(), 37, 0, 0, NULL);
	assert(userptr_capture.count[1] == 1);
	assert(bsxe_stall_capture_userptr(0));
	assert(userptr_capture.count[1] == 1);
	assert(bsxe_stall_capture_userptr(202));
	assert(userptr_capture.count[1] == 0);
}

/* Replay the five timestamps of one successful 2,715-page Surface bind. Each offset is from
 * its ioctl entry in debug.bigsurfxe_userptr_capture on 25G241. The gap after SG is 3.695 ms. */
static uint64_t replay_slow_bind(uint64_t extra_ns, struct bsxe_bind_probe *probe)
{
	const uint64_t start = mach_absolute_time();

	advance(1281263);
	bsxe_stall_note(BSXE_STALL_USERPTR_PREPARE, start + 287982, mach_absolute_time(), 2715, 0, 0, NULL);
	advance(24835);
	bsxe_stall_note(BSXE_STALL_USERPTR_WALK, start + 1282071, mach_absolute_time(), 2715, 0, 0, NULL);
	advance(701116);
	bsxe_stall_userptr_registry(start + 1306368, 26981, mach_absolute_time(), 2715, 2715);
	advance(60492);
	bsxe_stall_userptr_sg(start + 2019336, start + 2038685, start + 2062336, 2715);
	advance(3694902 + extra_ns);
	bsxe_stall_userptr_bind(start, 2715, probe);
	return start;
}

static void replay_small_bind(void)
{
	const uint64_t start = mach_absolute_time();

	advance(4000);
	bsxe_stall_note(BSXE_STALL_USERPTR_PREPARE, start, mach_absolute_time(), 1, 0, 0, NULL);
	advance(1000);
	bsxe_stall_note(BSXE_STALL_USERPTR_WALK, start + 4000, mach_absolute_time(), 1, 0, 0, NULL);
	advance(1000);
	bsxe_stall_userptr_registry(start + 5000, 100, mach_absolute_time(), 1, 1);
	advance(1000);
	bsxe_stall_userptr_sg(start + 6000, start + 6200, start + 6700, 1);
	advance(18000);
	bsxe_stall_userptr_bind(start, 1, NULL);
}

/* After the slow ioctl, one-page maps overwrite all five ordinary rings between two reads.
 * Each promoted stage must keep its own serial even when another thread advances just one stream. */
static void case_retained_userptr(void)
{
	test_pid = 201;
	my_tid = 950;
	assert(bsxe_stall_capture_userptr(test_pid));
	for (unsigned int i = 0; i < 4; i++)
		replay_small_bind();
	my_tid = 947;
	const uint64_t failed = mach_absolute_time();
	advance(1000);
	bsxe_stall_userptr_registry(failed, 50, mach_absolute_time(), 2715, BSXE_STALL_REGISTRY_FAILED);
	my_tid = 950;
	const uint64_t entry = mach_absolute_time();
	struct bsxe_bind_probe probe = { .parsed = entry + 2067800, .execute = entry + 2070000,
	    .prepare = entry + 2100000, .prepared = entry + 2240000, .update = entry + 2400000,
	    .checked = entry + 2500000, .updated = entry + 5600000, .cpu_start = 2 };
	test_cpu = 5;
	const uint64_t start = replay_slow_bind(0, &probe);
	const unsigned int bind = BSXE_CAPTURE_USERPTR_BIND - BSXE_STALL_USERPTR_PREPARE;
	const unsigned int sg = BSXE_CAPTURE_USERPTR_SG - BSXE_STALL_USERPTR_PREPARE;
	const unsigned int registry = BSXE_STALL_USERPTR_REGISTRY - BSXE_STALL_USERPTR_PREPARE;
	const struct userptr_saved_bind *saved = &userptr_capture.slow[0];
	for (unsigned int i = 0; i < 200; i++)
		replay_small_bind();
	for (unsigned int i = 0; i < USERPTR_CAPTURE_ROWS; i++) {
		assert(saved->stages[i].serial == (i == registry ? 5 : 4));
		assert(saved->stages[i].event.tid == 950);
		assert(userptr_capture.rows[i][4].size == 1);
	}
	assert(saved->stages[bind].event.tick == start + 5762608);
	assert(saved->stages[bind].event.tick - saved->stages[sg].event.tick == 3694902);
	assert(saved->stages[sg].event.other == start + 2062336);
	assert(saved->detail.parsed == probe.parsed && saved->detail.updated == probe.updated);
	assert(saved->detail.cpu_start == 2 && saved->detail.cpu_end == 5);
	assert(!userptr_capture.binds[saved->stages[bind].serial % USERPTR_CAPTURE_RING].parsed);
	assert(saved->stages[registry].event.other == 2715);

	/* A successful bind can lack a fresh walk, and a dropped phase can sit beside another
	 * caller's complete map. Neither supplies a complete group for this caller. */
	my_tid = 947;
	bsxe_stall_userptr_bind(start, 2715, NULL);
	assert(!userptr_capture.slow[1].stages[bind].event.ns);
	for (unsigned int i = 1; i <= USERPTR_SLOW_BINDS; i++)
		replay_slow_bind(i * 1000, NULL);
	for (unsigned int i = 0; i < USERPTR_SLOW_BINDS; i++)
		assert(userptr_capture.slow[i].stages[bind].event.ns > 5762608);
	const uint64_t old = mach_absolute_time();
	advance(1);
	assert(bsxe_stall_capture_userptr(test_pid));
	assert(bsxe_stall_import_start() == mach_absolute_time());
	advance(2000000);
	bsxe_stall_userptr_bind(old, 2715, NULL);
	assert(!userptr_capture.count[bind] && !userptr_capture.slow[0].stages[bind].event.ns);
	assert(!userptr_capture.slow[0].detail.parsed);
}

int main(int argc, char **argv)
{
	if (argc != 2)
		return 2;
	assert(!bsxe_stall_import_start());
	bsxe_gpu_stats = 1;
	assert(bsxe_stall_import_start() == mach_absolute_time());
	bsxe_gpu_stats = 0;
	bsxe_stall_arm();
	if (!strcmp(argv[1], "hold"))
		case_hold();
	else if (!strcmp(argv[1], "wait"))
		case_wait();
	else if (!strcmp(argv[1], "retained-userptr"))
		case_retained_userptr();
	else if (!strcmp(argv[1], "userptr"))
		case_userptr();
	else
		return 2;
	return 0;
}
