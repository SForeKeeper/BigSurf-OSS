/* SPDX-License-Identifier: MIT */
/* host stub: curthread, one distinct struct thread * per host thread (LockMemDoubles.c) */
#ifndef LOCKMEM_SYS_PROC_H
#define LOCKMEM_SYS_PROC_H
struct thread;
struct thread *lockmem_curthread(void);
#define curthread lockmem_curthread()
#endif
