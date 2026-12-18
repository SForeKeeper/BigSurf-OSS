/* SPDX-License-Identifier: MIT */
/* What LockMemTests.c reads from and asks of the host side (LockMemDoubles.c), with no host header in between. */
#ifndef LOCKMEM_H
#define LOCKMEM_H

void lockmem_setup(void);               /* nmx_lck_grp from lck_grp_alloc_init: one base reference */
long lockmem_grp_refs(void);            /* nmx_lck_grp's reference count */
long lockmem_outstanding(void);         /* xnu lock objects allocated and not yet freed */
int lockmem_crit_nest(void);            /* this thread's nmx_critical_enter depth */
void *lockmem_alloc(unsigned long size);            /* host memory, filled with 0xa5 as reused kernel memory is */
void lockmem_free(void *p, unsigned long size);     /* fills with 0x5a, then frees: the object is gone */
int lockmem_on_other_thread(int (*fn)(void *), void *arg);    /* fn's result, run on a new host thread */
int lockmem_panics(void (*fn)(void *), void *arg);  /* 1 when fn called panic */
void lockmem_check(int ok, const char *what);
int lockmem_finish(void);               /* the process exit status: 0 when every check passed */

#endif
