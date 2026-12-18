/* SPDX-License-Identifier: MIT */
/*
 * Internal to glue/selftest: the case table, the per-case context and the helpers cases use to record detail.
 * No LinuxKPI or libc dependency, so the runner builds unchanged in the kext and on the host.
 */
#ifndef BSXE_ST_CASE_H
#define BSXE_ST_CASE_H

#include "bsxe_selftest.h"
#include "bsxe_port.h"

#ifdef __cplusplus
extern "C" {
#endif

struct bsxe_st_ctx {
	struct bsxe_st_record *rec;
	const struct bsxe_st_env *env;
	unsigned dlen;                 /* bytes used in rec->detail */
	int overflow;                  /* a note did not fit; recorded as detail-cut=1 by the runner */
};

typedef int (*bsxe_st_fn)(struct bsxe_st_ctx *ctx);

/* Detail pairs. Keys are [a-z][a-z0-9_.-]; string values are sanitised to [A-Za-z0-9_.:/+-] ('_' otherwise). */
void bsxe_st_note_int(struct bsxe_st_ctx *ctx, const char *key, long long value);
void bsxe_st_note_hex(struct bsxe_st_ctx *ctx, const char *key, unsigned long long value);
void bsxe_st_note_str(struct bsxe_st_ctx *ctx, const char *key, const char *value);

/* Milliseconds between two bsxe_port_now_ns() readings (0 if b < a). */
unsigned bsxe_st_ms_between(unsigned long long a, unsigned long long b);

/*
 * Spin (bsxe_port_relax) until *flag == want or timeout_ms passes; 0 or -1. Used inside lost-wakeup windows,
 * where sleeping through LinuxKPI would rewrite task->state.
 */
int bsxe_st_spin_until(const volatile int *flag, int want, unsigned timeout_ms);
/* Sleep-poll (bsxe_port_sleep_ms(1)) until *flag == want or timeout_ms passes; 0 or -1. */
int bsxe_st_poll_until(const volatile int *flag, int want, unsigned timeout_ms);

static inline int bsxe_st_load(const volatile int *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static inline void bsxe_st_store(volatile int *p, int v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }
static inline int bsxe_st_inc(volatile int *p) { return __atomic_add_fetch(p, 1, __ATOMIC_ACQ_REL); }

/*
 * The case table, in run order: X(symbol, "name", "class", required, where).
 * Shared cases build on the host too; device cases need the kext (see tests/selftest/README.md).
 * Order: cheap state checks first, then cases that start threads, the taskqueue case, RCU migration last among
 * the shared cases (a failure there can leave a grace period stuck), mappings and asynchronous primitives after.
 */
#define BSXE_ST_CASES_SHARED(X)                                                                         \
	X(bsxe_st_pm_if_active, "pm-get-if-active", "pm-runtime", 1, BSXE_ST_HOST_AND_DEVICE)              \
	X(bsxe_st_pm_if_in_use, "pm-get-if-in-use", "pm-runtime", 1, BSXE_ST_HOST_AND_DEVICE)              \
	X(bsxe_st_pm_sync, "pm-get-sync", "pm-runtime", 1, BSXE_ST_HOST_AND_DEVICE)                        \
	X(bsxe_st_pm_first_on, "pm-first-on", "power-on-resume", 1, BSXE_ST_HOST_AND_DEVICE)               \
	X(bsxe_st_sched_timeout, "sched-timeout", "lost-wakeup", 1, BSXE_ST_HOST_AND_DEVICE)               \
	X(bsxe_st_sched_wake_asleep, "sched-wake-asleep", "lost-wakeup", 1, BSXE_ST_HOST_AND_DEVICE)       \
	X(bsxe_st_sched_window_autoremove, "sched-window-autoremove", "lost-wakeup", 1,                    \
	  BSXE_ST_HOST_AND_DEVICE)                                                                          \
	X(bsxe_st_sched_window_wait_woken, "sched-window-wait-woken", "lost-wakeup", 1,                    \
	  BSXE_ST_HOST_AND_DEVICE)                                                                          \
	X(bsxe_st_sched_window_woken, "sched-window-woken", "lost-wakeup", 1, BSXE_ST_HOST_AND_DEVICE)     \
	X(bsxe_st_rcu_sync_idle, "rcu-sync-idle", "rcu", 1, BSXE_ST_HOST_AND_DEVICE)                       \
	X(bsxe_st_rcu_gp_waits, "rcu-gp-waits", "rcu", 1, BSXE_ST_HOST_AND_DEVICE)                         \
	X(bsxe_st_rcu_call, "rcu-call", "rcu", 1, BSXE_ST_HOST_AND_DEVICE)                                 \
	X(bsxe_st_taskq_drain_busy, "taskq-drain-busy", "taskqueue", 1, BSXE_ST_HOST_AND_DEVICE)           \
	X(bsxe_st_g2h_fence_wait, "g2h-fence-wait", "g2h-fence", 1, BSXE_ST_HOST_AND_DEVICE)              \
	X(bsxe_st_rcu_srcu_migrate, "rcu-srcu-migrate", "rcu-migration", 1, BSXE_ST_HOST_AND_DEVICE)

#define BSXE_ST_CASES_DEVICE(X)                                                                         \
	X(bsxe_st_clock, "clock-jiffies", "time", 1, BSXE_ST_DEVICE_ONLY)                                  \
	X(bsxe_st_kmalloc_align, "kmalloc-align", "allocator", 1, BSXE_ST_DEVICE_ONLY)                     \
	X(bsxe_st_drmm_free_type, "drmm-free-type", "allocator", 1, BSXE_ST_DEVICE_ONLY)                   \
	X(bsxe_st_vmap_runs, "vmap-multi-run", "kernel-mapping", 1, BSXE_ST_DEVICE_ONLY)                   \
	X(bsxe_st_vmap_wc_runs, "vmap-wc-multi-run", "kernel-mapping", 1, BSXE_ST_DEVICE_ONLY)             \
	X(bsxe_st_wc_page, "wc-page-attr", "wc-writeback", 1, BSXE_ST_DEVICE_ONLY)                         \
	X(bsxe_st_workqueue, "workqueue", "workqueue", 1, BSXE_ST_DEVICE_ONLY)                             \
	X(bsxe_st_delayed_work, "delayed-work", "workqueue", 1, BSXE_ST_DEVICE_ONLY)                       \
	X(bsxe_st_taskq_cancel_busy, "taskq-cancel-busy", "workqueue", 1, BSXE_ST_DEVICE_ONLY)             \
	X(bsxe_st_completion, "completion", "completion", 1, BSXE_ST_DEVICE_ONLY)                          \
	X(bsxe_st_timer, "timer", "timer", 1, BSXE_ST_DEVICE_ONLY)                                         \
	X(bsxe_st_dma_fence, "dma-fence", "dma-fence", 1, BSXE_ST_DEVICE_ONLY)                             \
	X(bsxe_st_printk_pe, "printk-pe", "format", 0, BSXE_ST_DEVICE_ONLY)

#define BSXE_ST_DECLARE(sym, name, cls, req, where) int sym(struct bsxe_st_ctx *ctx);
BSXE_ST_CASES_SHARED(BSXE_ST_DECLARE)
#ifndef BSXE_ST_HOST
BSXE_ST_CASES_DEVICE(BSXE_ST_DECLARE)
#endif
#undef BSXE_ST_DECLARE

#ifdef __cplusplus
}
#endif
#endif
