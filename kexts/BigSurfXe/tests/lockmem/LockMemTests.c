/* SPDX-License-Identifier: MIT */
/*
 * NullMoth's FreeBSD mutex, sx and rwlock (shim/nullmoth/bsdcompat/src/nmx_lock.c and the bsdcompat lock headers,
 * fork edits applied as the build applies them) against the xnu lck_* doubles in LockMemDoubles.c. Run by
 * tools/tests/test_xe_lockmem.py.
 *
 * The fault is what Linux code does on the device: it frees an object holding a spinlock_t (struct mtx, MTX_DEF) or a
 * struct mutex (struct sx) without a destroy call, because in Linux those own nothing. Every such free must leave no
 * xnu lock allocated and no lock-group reference taken. The other cases hold the lock behaviour that callers rely on:
 * ownership, recursion, trylock, sleep release and re-acquire, the panic on a lock used before init, and a spin mutex
 * that still allocates its lck_spin and frees it in mtx_destroy.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/lock.h>
#include <sys/mutex.h>
#include <sys/sx.h>
#include <sys/rwlock.h>
#include <sys/proc.h>
#include "lockmem.h"

#define N 1000

/* ---- run on another thread: the result says whether that thread got the lock ---- */

static int other_mtx_trylock(void *m)
{
	int r = mtx_trylock((struct mtx *)m);
	if (r)
		mtx_unlock((struct mtx *)m);
	return r;
}

static int other_mtx_owned(void *m) { return mtx_owned((struct mtx *)m); }

static int other_sx_try_xlock(void *sx)
{
	int r = sx_try_xlock((struct sx *)sx);
	if (r)
		sx_xunlock((struct sx *)sx);
	return r;
}

static int other_sx_try_slock(void *sx)
{
	int r = sx_try_slock((struct sx *)sx);
	if (r)
		sx_sunlock((struct sx *)sx);
	return r;
}

static int other_rw_try_wlock(void *rw)
{
	int r = rw_try_wlock((struct rwlock *)rw);
	if (r)
		rw_wunlock((struct rwlock *)rw);
	return r;
}

static int other_rw_try_rlock(void *rw)
{
	int r = rw_try_rlock((struct rwlock *)rw);
	if (r)
		rw_runlock((struct rwlock *)rw);
	return r;
}

static void lock_mtx(void *m) { mtx_lock((struct mtx *)m); }
static void lock_sx(void *sx) { sx_xlock((struct sx *)sx); }
static void lock_rw(void *rw) { rw_wlock((struct rwlock *)rw); }
static void assert_mtx_owned(void *m) { nmx_mtx_assert((struct mtx *)m, MA_OWNED, __FILE__, __LINE__); }

/* N objects of each kind, each with its lock initialised, used once and freed without a destroy */
static void case_free_without_destroy(void)
{
	long refs = lockmem_grp_refs(), out = lockmem_outstanding();

	for (int i = 0; i < N; i++) {
		struct mtx *m = lockmem_alloc(sizeof(*m));
		mtx_init(m, "spinlock_t", NULL, MTX_DEF);
		mtx_lock(m);
		mtx_unlock(m);
		lockmem_free(m, sizeof(*m));

		struct sx *sx = lockmem_alloc(sizeof(*sx));
		sx_init_flags(sx, "struct mutex", SX_NOWITNESS);
		sx_xlock(sx);
		sx_xunlock(sx);
		sx_slock(sx);
		sx_sunlock(sx);
		lockmem_free(sx, sizeof(*sx));

		struct rwlock *rw = lockmem_alloc(sizeof(*rw));
		rw_init_flags(rw, "rwlock_t", 0);
		rw_wlock(rw);
		rw_wunlock(rw);
		lockmem_free(rw, sizeof(*rw));
	}
	lockmem_check(lockmem_outstanding() == out, "freeing 1000 each of mtx, sx, rwlock without destroy leaves no xnu lock allocated");
	lockmem_check(lockmem_grp_refs() == refs, "freeing 1000 each of mtx, sx, rwlock without destroy leaves the group at its base reference");
}

/* init, destroy, init again; and init over memory that still holds a live lock (freed and reused without destroy) */
static void case_reinit(void)
{
	long refs = lockmem_grp_refs(), out = lockmem_outstanding();
	struct mtx *m = lockmem_alloc(sizeof(*m));
	struct sx *sx = lockmem_alloc(sizeof(*sx));
	struct rwlock *rw = lockmem_alloc(sizeof(*rw));

	mtx_init(m, "m", NULL, MTX_DEF);
	sx_init(sx, "sx");
	rw_init(rw, "rw");
	mtx_destroy(m);
	sx_destroy(sx);
	rw_destroy(rw);
	lockmem_check(!mtx_initialized(m) && !lock_initialized(&sx->lock_object) && !rw_initialized(rw),
		      "destroy marks mtx, sx and rwlock uninitialised");
	lockmem_check(lockmem_panics(lock_mtx, m), "mtx_lock after mtx_destroy panics");
	lockmem_check(lockmem_panics(lock_sx, sx), "sx_xlock after sx_destroy panics");
	lockmem_check(lockmem_panics(lock_rw, rw), "rw_wlock after rw_destroy panics");
	mtx_destroy(m);
	sx_destroy(sx);
	rw_destroy(rw);

	mtx_init(m, "m", NULL, MTX_DEF);
	sx_init(sx, "sx");
	rw_init(rw, "rw");
	mtx_lock(m);
	lockmem_check(mtx_owned(m) && lockmem_on_other_thread(other_mtx_trylock, m) == 0, "mtx re-initialised after destroy locks");
	mtx_unlock(m);
	sx_xlock(sx);
	lockmem_check(sx_xlocked(sx) && lockmem_on_other_thread(other_sx_try_xlock, sx) == 0, "sx re-initialised after destroy locks");
	sx_xunlock(sx);
	rw_wlock(rw);
	lockmem_check(rw_wowned(rw) && lockmem_on_other_thread(other_rw_try_rlock, rw) == 0, "rwlock re-initialised after destroy locks");
	rw_wunlock(rw);

	/* the memory still holds the initialised locks: the next object placed there initialises them again */
	mtx_init(m, "m2", NULL, MTX_RECURSE);
	sx_init(sx, "sx2");
	rw_init(rw, "rw2");
	mtx_lock(m);
	mtx_unlock(m);
	lockmem_check(lockmem_on_other_thread(other_mtx_trylock, m) == 1 && lockmem_on_other_thread(other_sx_try_xlock, sx) == 1 &&
		      lockmem_on_other_thread(other_rw_try_wlock, rw) == 1, "locks initialised again over live ones are free");
	lockmem_free(m, sizeof(*m));
	lockmem_free(sx, sizeof(*sx));
	lockmem_free(rw, sizeof(*rw));
	lockmem_check(lockmem_outstanding() == out && lockmem_grp_refs() == refs,
		      "init, destroy and init again leave no xnu lock and no group reference");
}

/* zeroed memory never passed to init */
static void case_never_initialised(void)
{
	struct mtx *m = lockmem_alloc(sizeof(*m));
	struct sx *sx = lockmem_alloc(sizeof(*sx));
	struct rwlock *rw = lockmem_alloc(sizeof(*rw));
	bzero(m, sizeof(*m));
	bzero(sx, sizeof(*sx));
	bzero(rw, sizeof(*rw));
	lockmem_check(lockmem_panics(lock_mtx, m), "mtx_lock on a zeroed, never initialised mutex panics");
	lockmem_check(lockmem_panics(lock_sx, sx), "sx_xlock on a zeroed, never initialised sx panics");
	lockmem_check(lockmem_panics(lock_rw, rw), "rw_wlock on a zeroed, never initialised rwlock panics");
	lockmem_free(m, sizeof(*m));
	lockmem_free(sx, sizeof(*sx));
	lockmem_free(rw, sizeof(*rw));
}

static void case_mtx(void)
{
	struct mtx *m = lockmem_alloc(sizeof(*m));

	mtx_init(m, "plain", NULL, MTX_DEF);
	mtx_lock(m);
	lockmem_check(mtx_owned(m) && !lockmem_on_other_thread(other_mtx_owned, m), "mtx_owned is true for the holder only");
	lockmem_check(lockmem_on_other_thread(other_mtx_trylock, m) == 0, "mtx_trylock by another thread fails while held");
	lockmem_check(mtx_trylock(m) == 0, "mtx_trylock by the holder of a non-recursive mutex fails");
	lockmem_check(!lockmem_panics(assert_mtx_owned, m), "mtx_assert(MA_OWNED) holds for the holder");
	mtx_unlock(m);
	lockmem_check(!mtx_owned(m) && lockmem_panics(assert_mtx_owned, m), "mtx_assert(MA_OWNED) panics after unlock");
	lockmem_check(lockmem_on_other_thread(other_mtx_trylock, m) == 1, "mtx_trylock by another thread succeeds once free");
	lockmem_check(mtx_trylock(m) == 1 && mtx_owned(m), "mtx_trylock on a free mutex takes it");
	mtx_unlock(m);

	mtx_init(m, "recursive", NULL, MTX_DEF | MTX_RECURSE);
	mtx_lock(m);
	mtx_lock(m);
	lockmem_check(mtx_recursed(m) && mtx_trylock(m) == 1, "a recursive mutex recurses on lock and trylock");
	mtx_unlock(m);
	mtx_unlock(m);
	lockmem_check(mtx_owned(m) && !mtx_recursed(m) && lockmem_on_other_thread(other_mtx_trylock, m) == 0,
		      "a recursive mutex stays held until the outermost unlock");
	mtx_unlock(m);
	lockmem_check(lockmem_on_other_thread(other_mtx_trylock, m) == 1, "a recursive mutex is free after the outermost unlock");

	/* a sleep releases the whole recursion and gives it back (nmx_sleep, cv_wait) */
	mtx_lock(m);
	mtx_lock(m);
	mtx_lock(m);
	uintptr_t how = nmx_lock_release(&m->lock_object);
	lockmem_check(how == 2 && !mtx_owned(m) && lockmem_on_other_thread(other_mtx_trylock, m) == 1,
		      "nmx_lock_release frees a mutex held three deep and reports depth 2");
	nmx_lock_reacquire(&m->lock_object, how);
	lockmem_check(mtx_owned(m) && mtx_recursed(m), "nmx_lock_reacquire restores the holder and the depth");
	mtx_unlock(m);
	mtx_unlock(m);
	mtx_unlock(m);
	lockmem_check(lockmem_on_other_thread(other_mtx_trylock, m) == 1, "the mutex is free after three unlocks");
	lockmem_free(m, sizeof(*m));
}

static void case_sx(void)
{
	struct sx *sx = lockmem_alloc(sizeof(*sx));

	sx_init(sx, "plain");
	sx_xlock(sx);
	lockmem_check(sx_xlocked(sx) && sx_xholder(sx) == curthread, "sx_xlocked and the owner word name the holder");
	lockmem_check(lockmem_on_other_thread(other_sx_try_xlock, sx) == 0 && lockmem_on_other_thread(other_sx_try_slock, sx) == 0,
		      "an exclusively held sx refuses other threads' try_xlock and try_slock");
	lockmem_check(sx_try_xlock(sx) == 0, "sx_try_xlock by the holder of a non-recursive sx fails");
	sx_downgrade(sx);
	lockmem_check(!sx_xlocked(sx) && lockmem_on_other_thread(other_sx_try_slock, sx) == 1 &&
		      lockmem_on_other_thread(other_sx_try_xlock, sx) == 0, "sx_downgrade leaves a shared hold");
	sx_unlock(sx);
	lockmem_check(lockmem_on_other_thread(other_sx_try_xlock, sx) == 1, "sx_unlock of the shared hold frees the sx");
	sx_slock(sx);
	lockmem_check(sx_try_slock(sx) == 1, "a second shared hold is granted");
	sx_sunlock(sx);
	lockmem_check(sx_try_upgrade(sx) == 0 && lockmem_on_other_thread(other_sx_try_xlock, sx) == 0,
		      "sx_try_upgrade reports failure and keeps the caller's shared hold");
	sx_sunlock(sx);

	sx_init_flags(sx, "recursive", SX_RECURSE);
	sx_xlock(sx);
	lockmem_check(sx_try_xlock(sx) == 1, "a recursive sx recurses on try_xlock");
	sx_xunlock(sx);
	lockmem_check(sx_xlocked(sx) && lockmem_on_other_thread(other_sx_try_xlock, sx) == 0,
		      "a recursive sx stays held until the outermost unlock");
	uintptr_t how = nmx_lock_release(&sx->lock_object);
	lockmem_check(how == 0 && lockmem_on_other_thread(other_sx_try_xlock, sx) == 1, "nmx_lock_release frees an exclusive sx");
	nmx_lock_reacquire(&sx->lock_object, how);
	lockmem_check(sx_xlocked(sx), "nmx_lock_reacquire takes the sx back exclusively");
	sx_xunlock(sx);
	lockmem_check(lockmem_on_other_thread(other_sx_try_xlock, sx) == 1, "the sx is free after the last unlock");
	lockmem_free(sx, sizeof(*sx));
}

static void case_rw(void)
{
	struct rwlock *rw = lockmem_alloc(sizeof(*rw));

	rw_init(rw, "plain");
	rw_wlock(rw);
	lockmem_check(rw_wowned(rw) && lockmem_on_other_thread(other_rw_try_rlock, rw) == 0 &&
		      lockmem_on_other_thread(other_rw_try_wlock, rw) == 0, "a write-held rwlock refuses other threads");
	lockmem_check(rw_try_wlock(rw) == 0, "rw_try_wlock by the writer of a non-recursive rwlock fails");
	rw_downgrade(rw);
	lockmem_check(!rw_wowned(rw) && lockmem_on_other_thread(other_rw_try_rlock, rw) == 1 &&
		      lockmem_on_other_thread(other_rw_try_wlock, rw) == 0, "rw_downgrade leaves a read hold");
	rw_unlock(rw);
	lockmem_check(lockmem_on_other_thread(other_rw_try_wlock, rw) == 1, "rw_unlock of the read hold frees the rwlock");

	rw_init_flags(rw, "recursive", RW_RECURSE);
	rw_wlock(rw);
	rw_wlock(rw);
	rw_wunlock(rw);
	lockmem_check(rw_wowned(rw) && lockmem_on_other_thread(other_rw_try_rlock, rw) == 0,
		      "a recursive rwlock stays write-held until the outermost unlock");
	rw_wunlock(rw);
	lockmem_check(lockmem_on_other_thread(other_rw_try_wlock, rw) == 1, "the rwlock is free after the last unlock");
	lockmem_free(rw, sizeof(*rw));
}

static void case_spin(void)
{
	long refs = lockmem_grp_refs(), out = lockmem_outstanding();
	struct mtx *m = lockmem_alloc(sizeof(*m));

	mtx_init(m, "spin", NULL, MTX_SPIN);
	lockmem_check(lockmem_outstanding() == out + 1 && lockmem_grp_refs() == refs + 1,
		      "a spin mutex allocates one lck_spin holding one group reference");
	mtx_lock_spin(m);
	lockmem_check(mtx_owned(m) && lockmem_crit_nest() == 1 && lockmem_on_other_thread(other_mtx_trylock, m) == 0,
		      "a held spin mutex is owned, refused to others, and inside a critical section");
	mtx_unlock_spin(m);
	lockmem_check(lockmem_crit_nest() == 0, "unlocking the spin mutex leaves the critical section");
	mtx_destroy(m);
	lockmem_check(lockmem_outstanding() == out && lockmem_grp_refs() == refs && !mtx_initialized(m),
		      "mtx_destroy frees the lck_spin and its group reference");
	mtx_destroy(m);
	lockmem_check(lockmem_outstanding() == out && lockmem_grp_refs() == refs, "a second mtx_destroy does nothing");
	lockmem_free(m, sizeof(*m));
}

int main(void)
{
	lockmem_setup();
	case_free_without_destroy();
	case_reinit();
	case_never_initialised();
	case_mtx();
	case_sx();
	case_rw();
	case_spin();
	lockmem_check(lockmem_grp_refs() == 1 && lockmem_outstanding() == 0, "the group ends at its base reference with no lock allocated");
	return lockmem_finish();
}
