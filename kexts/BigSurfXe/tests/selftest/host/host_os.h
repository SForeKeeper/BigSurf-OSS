/* SPDX-License-Identifier: MIT */
/*
 * Plain-C boundary between the two kinds of host translation units:
 *   - "kenv" units (kenv_*.c wrappers: they define BSXE_KENV and #include one vendored shim file or self-test
 *     case file, plus hostkpi_k.c) see the fake kernel headers in kinclude/;
 *   - host units (host_os.c, bsxe_port_host.c, the C++ main, X3's LogLine.cpp) are plain hosted code; the
 *     kinclude/ files that shadow SDK headers fall through to the SDK header for them (#include_next).
 * Only primitive types cross this boundary, so neither side needs the other's headers.
 */
#ifndef BSXE_HOST_OS_H
#define BSXE_HOST_OS_H

#ifdef __cplusplus
extern "C" {
#endif

/* Monotonic clock, nanoseconds since the first call. */
unsigned long long hos_now_ns(void);

/*
 * XNU event waits (osfmk/kern/sched_prim.c semantics): hos_assert_wait() registers the calling thread on
 * `event` (deadline 0 = none, else absolute hos_now_ns() time); a hos_wakeup() after that point and before or
 * during hos_block() is never lost. hos_block() returns 0 when woken, 1 on timeout. hos_wakeup() wakes one or
 * all threads registered on the event and returns how many it woke.
 */
void hos_assert_wait(const void *event, unsigned long long deadline_ns);
int hos_block(void);
int hos_wakeup(const void *event, int one);

/* Mutex used for every kernel spin lock and mutex of the fake (pthread mutex; TSan sees it). */
void *hos_lock_alloc(void);
void hos_lock_free(void *l);
void hos_lock(void *l);
void hos_unlock(void *l);

/* Per-thread pointer the kenv side keeps its task/thread record in. */
void *hos_tls_get(void);
void hos_tls_set(void *p);
/* A small stable id for the calling thread (1, 2, ...). */
int hos_thread_id(void);

void hos_yield(void);
void hos_sleep_ns(unsigned long long ns);

/* Detached thread (the fake's XNU kernel threads); 0 or -1. */
int hos_spawn(void (*fn)(void *), void *arg);

void *hos_calloc(unsigned long n);
void hos_free(void *p);

/* stderr; printf-style. */
int hos_vlog(const char *fmt, __builtin_va_list ap);
void hos_panic(const char *msg) __attribute__((noreturn));

/* kenv side (hostkpi_k.c): give the calling pthread a LinuxKPI task/thread record, and drop it again. */
void hostkpi_thread_enter(const char *name);
void hostkpi_thread_leave(void);
/* kenv side: the calling thread's virtual CPU (bsxe_port_migrate moves it). */
int hostkpi_vcpu_get(void);
void hostkpi_vcpu_set(int cpu);
int hostkpi_ncpu(void);
/* kenv side: a CPU number no live thread uses (the target of a host migration). */
int hostkpi_vcpu_fresh(void);
/* kenv side: create what the port creates before its users run (LinuxKPI linux_irq_work_tq). Call once, first. */
void hostkpi_start(void);
/* kenv side: the i-th printf format seen, how often it ran, and how often inside a critical section or pinned
 * (interrupts off on NullMoth). 0, or -1 past the last format. */
int hostkpi_console_stat(unsigned i, const char **fmt, unsigned *total, unsigned *irqoff);

#ifdef __cplusplus
}
#endif
#endif
