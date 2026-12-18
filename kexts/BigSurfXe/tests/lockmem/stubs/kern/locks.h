/* SPDX-License-Identifier: MIT */
/*
 * Host double of xnu's <kern/locks.h> for tests/lockmem: the lck_* KPI that nmx_lock.c calls. LockMemDoubles.c
 * implements it with the lock-group accounting of xnu-12377 (refs/xnu osfmk/kern/lock_group.c): every lck_*_init,
 * including the one inside lck_*_alloc_init, takes one group reference; lck_*_destroy and lck_grp_free drop one.
 * The two in-place lock types have the 16-byte size of xnu's on x86_64, so a lock that writes past the storage the
 * bsdcompat structs give it shows up under AddressSanitizer or in the owner word that follows.
 */
#ifndef LOCKMEM_KERN_LOCKS_H
#define LOCKMEM_KERN_LOCKS_H

typedef int boolean_t;
typedef struct lockmem_grp lck_grp_t;
typedef struct lockmem_attr lck_attr_t;
typedef struct lockmem_spin lck_spin_t;
typedef struct lockmem_thread *thread_t;
typedef unsigned int lck_rw_type_t;
#define LCK_ATTR_NULL ((lck_attr_t *)0)
#define LCK_RW_TYPE_SHARED 0x01
#define LCK_RW_TYPE_EXCLUSIVE 0x02

/* word: 0 free, 1 held. magic: set by init, cleared by destroy; any other value is a lock never initialised. */
typedef struct { volatile __UINT64_TYPE__ word; __UINT64_TYPE__ magic; } lck_mtx_t;
/* word: 0 free, -1 held exclusive, n > 0 held shared n times */
typedef struct { volatile __INT64_TYPE__ word; __UINT64_TYPE__ magic; } lck_rw_t;

thread_t current_thread(void);
void lck_grp_free(lck_grp_t *grp);

void lck_mtx_init(lck_mtx_t *lck, lck_grp_t *grp, lck_attr_t *attr);
lck_mtx_t *lck_mtx_alloc_init(lck_grp_t *grp, lck_attr_t *attr);
void lck_mtx_destroy(lck_mtx_t *lck, lck_grp_t *grp);
void lck_mtx_free(lck_mtx_t *lck, lck_grp_t *grp);
void lck_mtx_lock(lck_mtx_t *lck);
boolean_t lck_mtx_try_lock(lck_mtx_t *lck);
void lck_mtx_unlock(lck_mtx_t *lck);

void lck_rw_init(lck_rw_t *lck, lck_grp_t *grp, lck_attr_t *attr);
lck_rw_t *lck_rw_alloc_init(lck_grp_t *grp, lck_attr_t *attr);
void lck_rw_destroy(lck_rw_t *lck, lck_grp_t *grp);
void lck_rw_free(lck_rw_t *lck, lck_grp_t *grp);
void lck_rw_lock_shared(lck_rw_t *lck);
void lck_rw_lock_exclusive(lck_rw_t *lck);
void lck_rw_unlock_shared(lck_rw_t *lck);
void lck_rw_unlock_exclusive(lck_rw_t *lck);
boolean_t lck_rw_try_lock(lck_rw_t *lck, lck_rw_type_t type);
void lck_rw_lock_exclusive_to_shared(lck_rw_t *lck);

lck_spin_t *lck_spin_alloc_init(lck_grp_t *grp, lck_attr_t *attr);
void lck_spin_free(lck_spin_t *lck, lck_grp_t *grp);
void lck_spin_lock(lck_spin_t *lck);
boolean_t lck_spin_try_lock(lck_spin_t *lck);
void lck_spin_unlock(lck_spin_t *lck);

#endif
