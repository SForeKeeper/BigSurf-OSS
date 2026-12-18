/* SPDX-License-Identifier: MIT */
/*
 * Host side of tests/lockmem: the xnu lck_* KPI of stubs/kern/locks.h, panic, the current thread, the interrupts-off
 * nesting nmx_critical_enter keeps, and the fork-edit stall hooks (disarmed). Compiled on its own, without the stub
 * include path, so the host headers here see the host's sys/types.h.
 *
 * Group accounting follows xnu-12377 (refs/xnu osfmk/kern/lock_group.c): lck_grp_alloc_init gives the group one base
 * reference; lck_mtx_init, lck_rw_init and lck_spin_init each take one (lck_grp_reference); lck_*_destroy and
 * lck_grp_free each drop one (lck_grp_deallocate). Dropping the last one destroys the group, which while the kext
 * runs is a use-after-free in xnu; here it is a failed check. lck_*_alloc_init and lck_*_free are a zone allocation
 * plus init, and destroy plus free, as in locks_i386.c and lock_rw_old.c.
 */
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "stubs/kern/locks.h"
#include "lockmem.h"

#define MTX_MAGIC 0x6d74786d74786d74ULL
#define RW_MAGIC 0x72777277727772ULL

struct lockmem_grp { long refs; };
struct lockmem_spin { volatile int word; };

static struct lockmem_grp grp;
lck_grp_t *nmx_lck_grp;
static long outstanding;
static int failures;
static __thread char thread_id_byte;
static __thread int crit_nest;
static __thread jmp_buf *panic_catch;

int bsxe_stall_locks;   /* the fork edit's lock-time readout stays disarmed */
uint64_t bsxe_stall_now(void) { return 0; }
void bsxe_stall_note(unsigned int row, uint64_t t0, uint64_t t1, uint64_t size, uintptr_t site, uintptr_t other,
                     const char *name)
{
	(void)row; (void)t0; (void)t1; (void)size; (void)site; (void)other; (void)name;
}

void lockmem_check(int ok, const char *what)
{
	printf("%s %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok)
		failures++;
}

void panic(const char *fmt, ...)
{
	if (panic_catch)
		longjmp(*panic_catch, 1);
	va_list ap;
	va_start(ap, fmt);
	fputs("panic: ", stdout);
	vprintf(fmt, ap);
	va_end(ap);
	putchar('\n');
	exit(2);
}

int lockmem_panics(void (*fn)(void *), void *arg)
{
	jmp_buf here;
	int panicked = 0;
	if (setjmp(here) == 0) {
		panic_catch = &here;
		fn(arg);
	} else {
		panicked = 1;
	}
	panic_catch = NULL;
	return panicked;
}

thread_t current_thread(void) { return (thread_t)(void *)&thread_id_byte; }
struct thread *lockmem_curthread(void) { return (struct thread *)(void *)(&thread_id_byte + 1); }
void nmx_critical_enter(void) { crit_nest++; }
void nmx_critical_exit(void) { crit_nest--; }
int lockmem_crit_nest(void) { return crit_nest; }

void lockmem_setup(void)
{
	grp.refs = 1;
	nmx_lck_grp = &grp;
}

long lockmem_grp_refs(void) { return __atomic_load_n(&grp.refs, __ATOMIC_SEQ_CST); }
long lockmem_outstanding(void) { return __atomic_load_n(&outstanding, __ATOMIC_SEQ_CST); }

static void grp_reference(lck_grp_t *g) { __atomic_fetch_add(&g->refs, 1, __ATOMIC_SEQ_CST); }

void lck_grp_free(lck_grp_t *g)
{
	if (__atomic_sub_fetch(&g->refs, 1, __ATOMIC_SEQ_CST) == 0)
		lockmem_check(0, "the lock group lost its last reference while the kext runs");
}

void *lockmem_alloc(unsigned long size)
{
	void *p = malloc(size);
	memset(p, 0xa5, size);
	return p;
}

void lockmem_free(void *p, unsigned long size)
{
	memset(p, 0x5a, size);
	free(p);
}

struct other { int (*fn)(void *); void *arg; int result; };

static void *other_main(void *v)
{
	struct other *o = v;
	o->result = o->fn(o->arg);
	return NULL;
}

int lockmem_on_other_thread(int (*fn)(void *), void *arg)
{
	struct other o = { fn, arg, -1 };
	pthread_t t;
	pthread_create(&t, NULL, other_main, &o);
	pthread_join(t, NULL);
	return o.result;
}

int lockmem_finish(void)
{
	if (failures == 0)
		printf("lockmem all PASS\n");
	return failures ? 1 : 0;
}

static void need(int ok, const char *what)
{
	if (!ok) {
		printf("FAIL %s\n", what);
		exit(3);
	}
}

/* ---- lck_mtx ---- */

void lck_mtx_init(lck_mtx_t *l, lck_grp_t *g, lck_attr_t *attr)
{
	(void)attr;
	*l = (lck_mtx_t){ .word = 0, .magic = MTX_MAGIC };
	grp_reference(g);
}

lck_mtx_t *lck_mtx_alloc_init(lck_grp_t *g, lck_attr_t *attr)
{
	lck_mtx_t *l = calloc(1, sizeof(*l));
	__atomic_fetch_add(&outstanding, 1, __ATOMIC_SEQ_CST);
	lck_mtx_init(l, g, attr);
	return l;
}

void lck_mtx_destroy(lck_mtx_t *l, lck_grp_t *g)
{
	need(l->magic == MTX_MAGIC && l->word == 0, "lck_mtx_destroy of a live, unheld lck_mtx");
	l->magic = 0;
	lck_grp_free(g);
}

void lck_mtx_free(lck_mtx_t *l, lck_grp_t *g)
{
	lck_mtx_destroy(l, g);
	free(l);
	__atomic_fetch_sub(&outstanding, 1, __ATOMIC_SEQ_CST);
}

boolean_t lck_mtx_try_lock(lck_mtx_t *l)
{
	need(l->magic == MTX_MAGIC, "lck_mtx used after lck_mtx_init");
	uint64_t expect = 0;
	return __atomic_compare_exchange_n(&l->word, &expect, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

void lck_mtx_lock(lck_mtx_t *l)
{
	while (!lck_mtx_try_lock(l))
		sched_yield();
}

void lck_mtx_unlock(lck_mtx_t *l)
{
	need(l->magic == MTX_MAGIC && l->word == 1, "lck_mtx_unlock of a held lck_mtx");
	__atomic_store_n(&l->word, 0, __ATOMIC_RELEASE);
}

/* ---- lck_rw ---- */

void lck_rw_init(lck_rw_t *l, lck_grp_t *g, lck_attr_t *attr)
{
	(void)attr;
	*l = (lck_rw_t){ .word = 0, .magic = RW_MAGIC };
	grp_reference(g);
}

lck_rw_t *lck_rw_alloc_init(lck_grp_t *g, lck_attr_t *attr)
{
	lck_rw_t *l = calloc(1, sizeof(*l));
	__atomic_fetch_add(&outstanding, 1, __ATOMIC_SEQ_CST);
	lck_rw_init(l, g, attr);
	return l;
}

void lck_rw_destroy(lck_rw_t *l, lck_grp_t *g)
{
	need(l->magic == RW_MAGIC && l->word == 0, "lck_rw_destroy of a live, unheld lck_rw");
	l->magic = 0;
	lck_grp_free(g);
}

void lck_rw_free(lck_rw_t *l, lck_grp_t *g)
{
	lck_rw_destroy(l, g);
	free(l);
	__atomic_fetch_sub(&outstanding, 1, __ATOMIC_SEQ_CST);
}

boolean_t lck_rw_try_lock(lck_rw_t *l, lck_rw_type_t type)
{
	need(l->magic == RW_MAGIC, "lck_rw used after lck_rw_init");
	int64_t w = __atomic_load_n(&l->word, __ATOMIC_RELAXED);
	if (type == LCK_RW_TYPE_EXCLUSIVE) {
		int64_t expect = 0;
		return __atomic_compare_exchange_n(&l->word, &expect, -1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
	}
	while (w >= 0)
		if (__atomic_compare_exchange_n(&l->word, &w, w + 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
			return 1;
	return 0;
}

void lck_rw_lock_shared(lck_rw_t *l)
{
	while (!lck_rw_try_lock(l, LCK_RW_TYPE_SHARED))
		sched_yield();
}

void lck_rw_lock_exclusive(lck_rw_t *l)
{
	while (!lck_rw_try_lock(l, LCK_RW_TYPE_EXCLUSIVE))
		sched_yield();
}

void lck_rw_unlock_shared(lck_rw_t *l)
{
	need(l->magic == RW_MAGIC && l->word > 0, "lck_rw_unlock_shared of a shared-held lck_rw");
	__atomic_fetch_sub(&l->word, 1, __ATOMIC_RELEASE);
}

void lck_rw_unlock_exclusive(lck_rw_t *l)
{
	need(l->magic == RW_MAGIC && l->word == -1, "lck_rw_unlock_exclusive of an exclusive-held lck_rw");
	__atomic_store_n(&l->word, 0, __ATOMIC_RELEASE);
}

void lck_rw_lock_exclusive_to_shared(lck_rw_t *l)
{
	need(l->magic == RW_MAGIC && l->word == -1, "lck_rw_lock_exclusive_to_shared of an exclusive-held lck_rw");
	__atomic_store_n(&l->word, 1, __ATOMIC_RELEASE);
}

/* ---- lck_spin: only ever allocated, as xnu's 80-byte lck_spin_t is ---- */

lck_spin_t *lck_spin_alloc_init(lck_grp_t *g, lck_attr_t *attr)
{
	(void)attr;
	lck_spin_t *l = calloc(1, sizeof(*l));
	__atomic_fetch_add(&outstanding, 1, __ATOMIC_SEQ_CST);
	grp_reference(g);
	return l;
}

void lck_spin_free(lck_spin_t *l, lck_grp_t *g)
{
	need(l->word == 0, "lck_spin_free of an unheld lck_spin");
	free(l);
	lck_grp_free(g);
	__atomic_fetch_sub(&outstanding, 1, __ATOMIC_SEQ_CST);
}

boolean_t lck_spin_try_lock(lck_spin_t *l)
{
	int expect = 0;
	return __atomic_compare_exchange_n(&l->word, &expect, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

void lck_spin_lock(lck_spin_t *l)
{
	while (!lck_spin_try_lock(l))
		sched_yield();
}

void lck_spin_unlock(lck_spin_t *l)
{
	need(l->word == 1, "lck_spin_unlock of a held lck_spin");
	__atomic_store_n(&l->word, 0, __ATOMIC_RELEASE);
}
