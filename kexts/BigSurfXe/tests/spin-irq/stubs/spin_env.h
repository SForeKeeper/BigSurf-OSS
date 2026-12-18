/* SPDX-License-Identifier: MIT */
/*
 * Host doubles of the XNU and bsdcompat declarations NullMoth's bsdcompat/src/nmx_kernel.c uses, so the work copy
 * of that file (fork edits applied) compiles unchanged on the Mac (tools/tests/test_xe_spin_irq.py). The doubles
 * themselves are in ../SpinIrqDoubles.c; the interrupt flag is per host thread, as it is per CPU on XNU.
 */
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>
#include <errno.h>
#include <signal.h>

int printf(const char *fmt, ...);
__attribute__((noreturn)) void panic(const char *fmt, ...);

typedef int boolean_t;
#ifndef TRUE
#define TRUE 1
#define FALSE 0
#endif
typedef unsigned char u_char;
typedef int lwpid_t;
typedef int64_t sbintime_t;
#define SBT_1S ((sbintime_t)1 << 32)
#define NSEC_PER_USEC 1000ull

/* XNU */
typedef struct hk_xthread *thread_t;
typedef void *proc_t;
typedef struct hk_spin lck_spin_t;
typedef struct hk_grp lck_grp_t;
#define LCK_ATTR_NULL ((void *)0)
#define LCK_GRP_ATTR_NULL ((void *)0)
lck_grp_t *lck_grp_alloc_init(const char *name, void *attr);
void lck_grp_free(lck_grp_t *grp);
lck_spin_t *lck_spin_alloc_init(lck_grp_t *grp, void *attr);
void lck_spin_free(lck_spin_t *lck, lck_grp_t *grp);
void lck_spin_lock(lck_spin_t *lck);
void lck_spin_unlock(lck_spin_t *lck);
thread_t current_thread(void);
uint64_t thread_tid(thread_t th);
typedef void *event_t;
typedef int wait_result_t;
#define THREAD_UNINT 0
#define THREAD_CONTINUE_NULL ((void *)0)
wait_result_t assert_wait_deadline(event_t ev, int intr, uint64_t deadline);
wait_result_t thread_block(void *cont);
void clock_interval_to_deadline(uint32_t interval, uint32_t scale, uint64_t *deadline);
typedef struct { uint32_t numer, denom; } mach_timebase_info_data_t;
void clock_timebase_info(mach_timebase_info_data_t *info);
uint64_t mach_absolute_time(void);
void *IOMallocZero(size_t size);
void IOFree(void *p, size_t size);
int proc_pid(void *p);
void proc_name(int pid, char *buf, int size);
proc_t proc_find(int pid);
int proc_rele(proc_t p);
int proc_exiting(proc_t p);
void preempt_disable(void);
int sysctlbyname(const char *, void *, size_t *, void *, size_t);
#define do_cpuid(leaf, r) memset((r), 0, 4 * sizeof(unsigned))
#define cpuid_count(leaf, sub, r) memset((r), 0, 4 * sizeof(unsigned))
#define CPU_VENDOR_INTEL 0x8086
#define CPU_VENDOR_AMD 0x1022
#define CPU_VENDOR_HYGON 0x1d94

/* bsdcompat */
#define MAXCPU 64
#define CPU_SETSIZE MAXCPU
typedef struct { uint64_t bits; } cpuset_t;
#define CPU_ZERO(s) ((s)->bits = 0)
#define CPU_SET(i, s) ((s)->bits |= 1ull << (i))
#define OSRELEASELEN 32
#define PZERO 22
#define PRI_MIN_REALTIME 48
#define SW_VOL 1
#define MAXCOMLEN 16
#define MOD_LOAD 0
struct task_struct;
struct proc {
    int p_pid;
    char p_comm[MAXCOMLEN + 1];
    void *nmx_xnu;
    sigset_t p_siglist;
};
struct thread {
    thread_t td_xnu;
    struct proc *td_proc;
    struct task_struct *td_lkpi_task;
    int td_tid;
    u_char td_priority;
    u_char td_base_pri;
    int td_intr_nesting_level;
    int td_pinned;              /* as bsdcompat/include/sys/proc.h: sched_pin's count (E-NMX-PIN) */
    int td_rcu_cpu[2];          /* as bsdcompat/include/sys/proc.h: the reader's epoch record (linux_rcu.c) */
    void *td_rcu_ra[2];
    sigset_t td_siglist;        /* as bsdcompat/include/sys/proc.h: E-S4-WAITABORT's fake signal (#948) */
};
#define RTP_PRIO_FIFO 2             /* as bsdcompat/include/sys/rtprio.h */
#define RTP_PRIO_MAX 31
struct rtprio { int type, prio; };
struct sysinit {
    unsigned subsystem, order;
    void (*func)(const void *);
    const void *udata;
    int uninit;
};
struct module;
typedef struct {
    const char *name;
    int (*evhand)(struct module *, int, void *);
    void *priv;
} moduledata_t;
int proc_issignal(int pid, sigset_t mask);
void proc_signal(int pid, int signum);
void nmx_critical_enter(void);
void nmx_critical_exit(void);
void mi_switch(int flags);
struct thread *nmx_curthread(void);
struct proc *nmx_curproc(void);
