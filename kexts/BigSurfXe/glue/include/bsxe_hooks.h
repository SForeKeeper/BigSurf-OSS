/* SPDX-License-Identifier: MIT */
/*
 * BigSurfXe C ABI between the fork edits in vendored xe, the xe-side glue (glue/xe) and the XNU glue
 * (glue/xnu). Declarations fixed by PLAN.md section 4.1 and addendum A1; callers and callees code against
 * this file only.
 *
 * BSXE_E* (D29): the error numbers xe units see. xe includes <linux/errno.h> (vendored LinuxKPI), which
 * includes <sys/errno.h>; that resolves to the shim's bsdcompat/include/sys/errno.h, whose
 * `#include_next <sys/errno.h>` reaches XNU's header in MacKernelSDK/Headers (vendor/freebsd-src/sys holds
 * no sys/errno.h). The values are therefore XNU's, not FreeBSD's, checked 2026-11-03 against MacKernelSDK
 * 3f750085 Headers/sys/errno.h and by preprocessing an xe-group unit:
 *   EIO 5, E2BIG 7, EBUSY 16, ENODEV 19, ERANGE 34 (same in XNU and FreeBSD), ECANCELED 89 (XNU; FreeBSD
 *   has 85). Addendum A19 added BSXE_EBUSY, bsxe_flr_suppressed_count and the int bsxe_ggtt_assert_reserved.
 * bsxe_xe_hooks.c asserts each against the errno.h that xe units see.
 */
#ifndef BSXE_HOOKS_H
#define BSXE_HOOKS_H
#ifdef __cplusplus
extern "C" {
#endif
/* Immutable after service startup. Explicit PID and lock captures have their own arming paths. */
extern int bsxe_gpu_stats;
unsigned long long bsxe_stall_userptr_tick(void);
unsigned long long bsxe_stall_now(void);
struct xe_device; struct xe_gt; struct xe_ggtt;

/* Error values as seen by xe units (bsdcompat sys/errno.h); asserted in bsxe_xe_hooks.c (D29). */
#define BSXE_ENODEV    19
#define BSXE_EIO        5
#define BSXE_ERANGE    34
#define BSXE_E2BIG      7
#define BSXE_EBUSY     16   /* A19: publishing while a list is in use */
#define BSXE_ECANCELED 89   /* XNU value via bsdcompat's #include_next (FreeBSD's is 85); confirmed by X5 */

/* glue/xnu/service (X6) */
enum { BSXE_GATE_2 = 2, BSXE_GATE_3 = 3 };
int  bsxe_gate(int gate);               /* worker parks; 0 = continue, -BSXE_ECANCELED = abort */
int  bsxe_current_stage(void);
void bsxe_log_v1(const char *ev, int rc, const char *pairs);   /* pairs "k=v k=v", validated by core LogLine */
unsigned long long bsxe_log_now_ms(void);   /* the v1 log's t_ms clock (ms since the service started) */
int  bsxe_tunable(const char *key, int dflt);                   /* debug.bigsurfxe_env, e.g. "xe.pg" */
/* #112 K1 (ServiceEnv.cpp): HuC on the media GT wanted; env xe.huc > boot-arg bigsurf-xe-huc > BSXE_HUC_DEFAULT.
 * Read once, by the xe module init (glue/xe/bsxe_xe_module.c), before the PCI driver registers. */
#ifndef BSXE_HUC_DEFAULT
#define BSXE_HUC_DEFAULT 0
#endif
int  bsxe_huc_wanted(void);
/* E-LKPI-KMSG (glue/xe/bsxe_kmsg.c): a formatted Linux message at level 0-5 (LOG_EMERG..LOG_NOTICE) for the log
 * ring; who is the newbus nameunit or NULL. Any context; it never blocks where preemption is off (skipped there). */
void bsxe_log_kmsg(int level, const char *who, const char *text);

/* glue/xe (X5); data published by glue/xnu/probe (X12) */
struct ttm_buffer_object;
/* Called with the GEM reservation held, immediately before pinning an XNU user mapping. */
int bsxe_mmap_validate_placement(struct ttm_buffer_object *tbo);
struct bsxe_range { unsigned long long start, end; };           /* GGTT byte offsets [start, end) */
int  bsxe_ggtt_publish(const struct bsxe_range *r, unsigned n); /* n == 0 is "explicitly empty"; -BSXE_EBUSY in use */
int  bsxe_ggtt_reserve(struct xe_ggtt *ggtt);                   /* E-GGTT-1; -BSXE_ENODEV if unpublished */
int  bsxe_ggtt_assert_reserved(struct xe_ggtt *ggtt);           /* E-GGTT-2; loss: WARN + wedge, -BSXE_EIO */
struct bsxe_pat_baseline { int published; unsigned index; unsigned fw_value_gt; unsigned fw_value_media; };
int  bsxe_pat_publish(const struct bsxe_pat_baseline *b);
int  bsxe_pat_precheck(struct xe_gt *gt);                       /* E-PAT-1 before xe_pat_init */
int  bsxe_pat_verify(struct xe_gt *gt);                         /* E-PAT-1 after xe_pat_init (readback) */
unsigned bsxe_pat_failures(void);                              /* A53: failed prechecks/verifies (stage-3 rc) */
void bsxe_flr_suppressed(struct xe_device *xe, int needed);     /* E-FLR-3 */
unsigned bsxe_flr_suppressed_count(void);                      /* A19: registry flr-suppressed-count */
int  bsxe_powergate_enabled(void);                              /* E-PG-1 */
/* X13 (stage bodies, glue/stages): the xe device whose GGTT holds the BigSurf reservations, from the successful
 * bsxe_ggtt_reserve (xe_ggtt_init_early, before G2) until its drmm release; NULL outside. Worker thread only. */
struct xe_device *bsxe_xe_device(void);
/* glue/xnu/platform (X7) */
struct bsxe_cfg_stats { unsigned long long reads, writes, cached, refused, over_1ms, max_ns, buckets[6]; };
void bsxe_cfg_stats(struct bsxe_cfg_stats *out);                /* buckets: <10us,<100us,<1ms,<10ms,<100ms,>=100ms */
void bsxe_dma_set_policy(int mode);                             /* 0 refuse, 1 device-mapped, 2 qualified identity */
/* Addendum A1 (X7, glue/xnu/platform/bsxe_firmware.cpp): embedded firmware table; 0 = hit with data and size set.
 * __SIZE_TYPE__ is size_t without an include, so the same text serves xe C units and XNU C++ (E-SHIM-FW
 * declares it with size_t). */
int  bsxe_fw_lookup(const char *name, const void **data, __SIZE_TYPE__ *size);

#if BSXE_UAPI
/* D2 (profile d2): counters the shim keeps (fork edits E-D2-CRIT and E-D2-THREC in bsdcompat/src/nmx_kernel.c,
 * plus NullMoth's own nmx_thread_records), read by the service for BigSurfXeUapi. Lock-free reads, any thread.
 * crit: the longest outermost nmx_critical_enter..exit (interrupts off on this CPU) in microseconds, and how
 * many lasted 1 ms or more, since the shim started. Sections are timed only in a boot with bigsurf-gpu-stats=1;
 * both read 0 otherwise. */
void nmx_crit_stats(unsigned long long *max_us, unsigned long long *over_1ms);
int  nmx_thread_records(void);                                  /* live per-thread records (lkpi-thread-records) */
int  nmx_proc_records(void);                                    /* live per-process records (lkpi-proc-records) */
/* #948 (fork edit E-S4-WAITABORT, bsdcompat/src/nmx_kernel.c): the S4 drain's abort of a Wait in flight, Linux's
 * freezer fake signal. abort_wait marks the pending-signal bit of the thread record (xnu thread, thread id) while
 * still(ctx) holds, under the registry lock, and wakes its interruptible sleep (wake_up_state TASK_INTERRUPTIBLE);
 * signal_pending(current) is then true and the wait returns -ERESTARTSYS. abort_clear drops the calling thread's bit
 * after its Wait left the gate; two atomic loads when no abort is pending. */
void nmx_thread_abort_wait(void *xnu_thread, unsigned long long tid, int (*still)(void *ctx), void *ctx);
void nmx_thread_abort_clear(void);
/* Object counters moved by the E-D2-CNT-* fork hooks, kept as relaxed atomics in bsxe_uapi.cpp and published in
 * BigSurfXeUapi. Calls may arrive on scheduler, GuC CT, reset-worker, ioctl, or teardown threads and never block.
 * drm-kmod and TTM units without the glue include path declare the hooks they call in their fork edit. */
void bsxe_cnt_bo(int delta, unsigned long long bytes);          /* bo-live, bo-bytes-live: xe_bo init / destroy */
void bsxe_cnt_vm(int delta);                                    /* vm-live: xe_vm_create / its kfree */
void bsxe_cnt_execq(int delta);                                 /* execq-live: __xe_exec_queue_alloc / _free */
void bsxe_cnt_syncobj(int delta);                               /* syncobj-live: drm_syncobj_create / _free */
void bsxe_cnt_xe_file(int delta);                               /* xe-files-live: xe_file_open / xe_file_destroy */
void bsxe_cnt_job_submitted(void);                              /* jobs-submitted: xe_sched_job_push */
void bsxe_cnt_job_done(void);                                   /* jobs-done: drm_sched free_job */
void bsxe_cnt_job_timeout(void);                                /* job-timeouts: guc_exec_queue_timedout_job */
void bsxe_cnt_wedged(void);                                     /* wedged: xe_device_declare_wedged (first time) */
void bsxe_cnt_gt_reset(void);                                   /* gt-resets: gt_reset entry (each GT reset run) */
void bsxe_cnt_engine_reset(void);                               /* engine-resets: GuC context-reset notification */
void bsxe_cnt_engine_reset_failure(void);                       /* engine-reset-failures: GuC engine-failure notification */
void bsxe_cnt_gt_reset_failure(void);                           /* gt-reset-failures: gt_reset err_fail before wedge */
/* suballocs, suballoc-fences (E-D2-CNT-SA, drm_suballoc.c): entries allocated and not yet freed, and the fences
 * those entries hold until the suballocator frees them (drm_suballoc_new / _free / _remove_locked) */
void bsxe_cnt_suballoc(int entries, int fences);
long bsxe_ttm_pages_live(void);                                 /* E-D2-CNT-TTM: ttm_tt.c ttm_pages_allocated */
int  bsxe_page_owned(unsigned long long pa);                    /* E-D2-PAGEOWN: a registered, non-fictitious page */
unsigned long long nmx_pages_live(void);                        /* NullMoth page pool pages handed out (nmx_page.c) */
/* glue/xnu/uapi/bsxe_uapi_lkpi.c: bytes in use per NullMoth malloc type (malloc-inuse); returns the entries filled */
int  bsxe_uapi_malloc_types(const char **names, unsigned long long *inuse, int max);
#endif

/* #109 GPU power (PLAN-gpu-power.md), appended so the decl_line of every declaration above (DWARF call-site info of
 * the xe objects) stays as it was. glue/xnu/service: the session's level 0-3, fixed when the machine is armed; any thread.
 * BSXE_GPU_POWER_DEFAULT is the compiled default (no boot-arg bigsurf-gpu-power, no env xe.power, no power guard). */
#ifndef BSXE_GPU_POWER_DEFAULT
#define BSXE_GPU_POWER_DEFAULT 0
#endif
int  bsxe_gpu_power_level(void);
/* glue/xe (bsxe_xe_hooks.c): the fork edits' view of the level. E-PC-1: SLPC at level >= 1; E-PC-4: GuC RC6 at
 * level >= 2 (each logs its answer). E-PC-3: a failed xe_guc_pc_start of GT gt fell back to the fixed request
 * (err 0: SLPC never reached RUNNING); bsxe_guc_pc_fallback reads it back for the stage record and the report:
 * 0 none, 1 never RUNNING, else the negative errno. Any thread. */
#define BSXE_GPU_POWER_GTS 2
int  bsxe_gpu_power_slpc(void);
int  bsxe_gpu_power_rc6(void);
void bsxe_guc_pc_start_failed(unsigned int gt, int err);
int  bsxe_guc_pc_fallback(unsigned int gt);
/* BigSurfPowerStandbyABI.h: one bounded read-only sample of the display's state and every GT's RC6 residency
 * (glue/xe/bsxe_xe_hooks.c; the display half in glue/xe/bsxe_display_xe.c), and the flush that lets the display
 * engine settle in its DC state after the standby turned the heads off. Thread context, may sleep. */
struct bsxe_standby_snapshot;
/* Display profile only, under the service gate with KMS open. */
void bsxe_display_idle_text(char *buf, __SIZE_TYPE__ size);
int  bsxe_display_standby_snapshot(struct bsxe_standby_snapshot *out);
int  bsxe_standby_snapshot(struct bsxe_standby_snapshot *out);
void bsxe_display_standby_idle(void);
/* The standby's display off and on (glue/xe/bsxe_xe_hooks.c). 0 or a negative errno: -EBUSY while a system suspend
 * owns the display (nothing changed), -ENODEV without a started display, else the failed commit's error. *held:
 * heads the standby holds off, or still owes a relight, at the return. */
int  bsxe_standby_display_off(uint32_t *changed, uint32_t *held, int32_t *recovery_rc);
int  bsxe_standby_display_on(uint32_t *changed, uint32_t *held);
uint32_t bsxe_standby_display_asleep(void);
int  bsxe_standby_display_watch(void (*fn)(uint32_t asleep));
/* #100 E-D2-TDR (glue/xe/bsxe_tdr.c): one ring line with the timed-out job's state, from
 * guc_exec_queue_timedout_job after the queue's scheduler is stopped (d2 only). */
struct xe_exec_queue;
struct xe_sched_job;
void bsxe_tdr_report(struct xe_exec_queue *q, struct xe_sched_job *job);
/* #105 N4 E-D2-TDR: the TDR's decision for the queue (rearm, gt-reset, ban, ban-gt-reset) as a second ring line
 * naming the owner, written where xe_guc_submit.c takes it (d2 only). */
void bsxe_tdr_verdict(struct xe_exec_queue *q, const char *verdict, int ban);
/* #105 N4 E-NM-3 (glue/xe/bsxe_tdr.c): xe_file_open's owner, Linux's xef->pid and xef->process_name, from the
 * opening BSD process (drm-kmod's drm_file.pid is the opening thread's id on this port, not a process id). */
struct xe_file;
void bsxe_file_owner(struct xe_file *xef);
/* #1050 (glue/xnu/uapi/bsxe_clients.c, d2 only): GPU busy time for macOS's registry readers, from xe's per-file run
 * ticks. E-1050-GONE calls bsxe_clients_file_gone from xe_file_destroy so the device's sum keeps a closed file's
 * time; bsxe_clients_busy is the reading (minor and result as struct BsxeClientBusy, glue/include/bsxe_busy.h),
 * called inside a uAPI gate entry. */
struct bsxe_busy_reading;
void bsxe_clients_file_gone(struct xe_file *xef);
int  bsxe_clients_busy(int minor, struct bsxe_busy_reading *reading);
/* #100 (ServiceEnv.cpp): xe's wedged_mode; env xe.wedged_mode > boot-arg bigsurf-xe-wedged-mode > dflt, unvalidated.
 * Read once, by the xe module init (glue/xe/bsxe_xe_module.c), which keeps BSXE_WEDGED_MODE_DEFAULT outside 0-2. */
#ifndef BSXE_WEDGED_MODE_DEFAULT
#define BSXE_WEDGED_MODE_DEFAULT 1
#endif
int  bsxe_wedged_mode_wanted(int dflt);
/* #624 stage 5 (glue/xnu/uapi/bsxe_kill_queue.c, d2 only): xe_exec_queue_kill on every render queue of process pid,
 * one ring line what=queue-kill-injected each; root is the writer's kauth_cred_issuser. 0 when at least one was
 * killed, else an XNU errno with nothing touched: EINVAL pid <= 0, EPERM not root, ENODEV no device, ECANCELED
 * wedged, ESRCH no open file of pid, ENOENT no render queue. Caller inside a uAPI gate entry. */
int  bsxe_kill_queue(int pid, int root);
/* #416 (glue/xe/bsxe_exec_phase.c): per-phase timing of xe_exec_ioctl (E-EXEC-PHASE) and of xe_drm_ioctl's
 * runtime-PM get for DRM_IOCTL_XE_EXEC, read through debug.bigsurfxe_exec_phases. A call's marks live on its stack;
 * a mark costs one mach_absolute_time and one cpu_number, the end adds the call with relaxed atomics. The phases of
 * one call add up to its total. Phase k is closed by bsxe_ep_mark(ep, k): args (queue lookup, sync parse), mode
 * (hw engine group mode_sem), vm-lock (vm->lock, userptr repin), exec-lock (drm_gpuvm_exec_lock with validation),
 * job-create, deps (resv, sync and last-fence dependencies, notifier_lock), arm-push (arm, fences, push, LRU),
 * unlock (notifier_lock, drm_exec_fini, vm->lock, group, syncs, queue put; also a retry's unwinding). */
enum { BSXE_EP_ARGS, BSXE_EP_MODE, BSXE_EP_VMLOCK, BSXE_EP_EXECLOCK, BSXE_EP_JOB, BSXE_EP_DEPS, BSXE_EP_PUSH,
       BSXE_EP_UNLOCK, BSXE_EP_NPHASE };
#define BSXE_EP_PM BSXE_EP_NPHASE           /* row of xe_drm_ioctl's xe_pm_runtime_get_ioctl for exec */
#define BSXE_EP_TOTAL (BSXE_EP_NPHASE + 1)  /* row of the whole xe_exec_ioctl */
#define BSXE_EP_ROWS (BSXE_EP_NPHASE + 2)
struct bsxe_ep {
	unsigned long long t0, t, d[BSXE_EP_NPHASE];
	unsigned int cpu, moved, touched, retries;
};
unsigned long long bsxe_ep_now(void);
unsigned int bsxe_ep_cpu(void);
void bsxe_ep_begin(struct bsxe_ep *ep);
void bsxe_ep_mark(struct bsxe_ep *ep, int phase);
void bsxe_ep_retry(struct bsxe_ep *ep);              /* closes unlock and counts a retry */
void bsxe_ep_end(struct bsxe_ep *ep, int err);       /* closes unlock and adds the call to the table */
void bsxe_ep_pm(unsigned long long t0, unsigned int cpu0);
/* Always on, written only when xe_exec_ioctl's drm_gpuvm_exec_lock fails (fork edits E-EXEC-NOMEM and E-EXEC-NOMEM-VM, #1044): which step
 * of xe_vm_validate_rebind refused and with which errno, and for a refused BO its size, where it is placed and how
 * full the XE_PL_TT manager is. xe retries -ENOMEM in the kernel for 1 s (xe_vm_validate_should_retry), then Mesa's
 * xe_gem_exec_ioctl retries the ioctl 80 times, so a refusal that persists holds the submitting thread for about
 * 97 s. The step hooks return err so a call replaces `return ret` without moving a vendored line. A step mark is
 * global, not per thread: the rebind worker reaches the same steps, so the step a failed lock reports can be the
 * worker's when both fail within the same retry. No clock read, no lock: relaxed atomics. */
enum { BSXE_XF_VALIDATE, BSXE_XF_REBIND, BSXE_XF_RESERVE, BSXE_XF_NSTEP };
int  bsxe_xf_step(int step, int err);
/* a BO ttm_bo_validate refused: bytes, its current ttm mem_type (-1 none), XE_PL_TT manager bytes used and limit */
int  bsxe_xf_bo(int err, unsigned long long bytes, int mem_type, unsigned long long tt_used,
                unsigned long long tt_size);
/* err is drm_gpuvm_exec_lock's, retried is xe_vm_validate_should_retry's answer (after its 20 ms sleep) and is
 * returned unchanged; when it is 0 the ioctl returns err to userspace */
int  bsxe_xf_lock(int err, int retried);
void bsxe_ep_reset(void);
/* xe_exec_ioctl calls that returned since boot or the last bsxe_ep_reset; any context */
unsigned long long bsxe_ep_calls(void);
/* Which processes called xe_exec_ioctl in the current counting period, for the standby report (#1041): the standby
 * holds the GT in RC6 only while nothing submits, and its exec count alone does not say who did. A period starts
 * at bsxe_ep_clients_begin, which the service calls when a standby interval takes the GT, and counting stops at
 * bsxe_ep_clients_end, which it calls when the interval gives the GT back; the rows stay readable until the next
 * begin. Outside a period a call costs one load in bsxe_ep_end and is not counted. Counted in bsxe_ep_end, so
 * only while bigsurf-gpu-stats is on. The
 * first BSXE_EP_CLIENTS processes to call in a period get a row each (pid, calls saturating at 1048575, and the
 * process name as proc_selfname gives it, NUL-terminated); every later process adds to `other`.
 * bsxe_ep_clients_copy fills all BSXE_EP_CLIENTS rows, unused ones zeroed, and *last_ns with the uptime in
 * nanoseconds at which the newest counted call of any period returned (0: none). Both run in any context;
 * neither takes a lock. */
#define BSXE_EP_CLIENTS 6
#define BSXE_EP_COMM 16
struct bsxe_ep_client {
	unsigned int pid, calls;
	char comm[BSXE_EP_COMM];
};
void bsxe_ep_clients_begin(void);
void bsxe_ep_clients_end(void);
void bsxe_ep_clients_copy(struct bsxe_ep_client *out, unsigned int *other, unsigned long long *last_ns);
/* the sysctl text; cache = nmx_page_cache_stats (E-NMX-PAGECACHE: hits, misses, full) when ncache >= 3 */
int  bsxe_ep_format(char *buf, unsigned long size, const unsigned long long *cache, int ncache);
/* #880 (glue/xe/bsxe_wait.c): the time of the BO calls a frame can reach, by cause (E-BO-WAIT), read through
 * debug.bigsurfxe_waits. A span is t0 = bsxe_wt_now() before and bsxe_wt_add(row, t0) after. */
enum { BSXE_WT_CREATE, BSXE_WT_CREATE_RESV, BSXE_WT_MAP, BSXE_WT_MAP_SEM, BSXE_WT_MAP_RESV, BSXE_WT_MAP_KFENCE,
       BSXE_WT_MAP_USER, BSXE_WT_BIND, BSXE_WT_BIND_VMLOCK, BSXE_WT_SA, BSXE_WT_FREE_PAGES,
       BSXE_WT_POOL_GROW, BSXE_WT_ROWS };
unsigned long long bsxe_wt_now(void);
#include "bsxe_bind_probe.h"
void bsxe_wt_add(int row, unsigned long long t0);
void bsxe_wt_map(unsigned long long t0);             /* the rows of the callers outside xe */
void bsxe_wt_map_sem(unsigned long long t0);
struct bsxe_fault_fence;
void bsxe_wt_map_kfence(unsigned long long t0, const struct bsxe_fault_fence *f, unsigned long long bytes,
                        int caching, int shared, int mem_type);
void bsxe_wt_map_user(unsigned long long t0);
void bsxe_wt_pool_grow(unsigned long long t0);
void bsxe_wt_clear(int wb);                          /* xe_bo_move called xe_migrate_clear; wb: a WB BO */
void bsxe_wt_freed(unsigned long pages);             /* pages a free-pages span gave back */
void bsxe_wt_read(int row, unsigned long long out[5]);   /* count, total ns, max ns, over 1 ms, over 8 ms */
void bsxe_wt_head(unsigned long long out[3]);        /* clears of WB BOs, of other BOs, pages freed */
void bsxe_wt_reset(void);
unsigned long bsxe_wt_snapshot_size(void);
int  bsxe_wt_format(char *buf, unsigned long size, void *snapshot);  /* the sysctl text */
/* Where a DRM file close spends its time (glue/xnu/uapi/bsxe_devfs.cpp, profiles with the userspace window; fork
 * edits E-CLOSE-PHASE call these inside #if BSXE_UAPI), read through debug.bigsurfxe_slow_close. A span is
 * t0 = bsxe_close_t0() before and bsxe_close_span(phase, t0) after, on the thread that runs the close.
 * bsxe_close_t0 returns 0 without reading the clock when the calling thread is not closing a DRM file, and
 * bsxe_close_span does nothing for a t0 of 0, so the same code reached from an ioctl or a worker is not timed.
 * The phases are core ClosePhase (glue/core/UapiClose.hpp), which describes each. */
enum { BSXE_CLOSE_INFLIGHT_WAIT, BSXE_CLOSE_USERPTR_QUIESCE, BSXE_CLOSE_VM, BSXE_CLOSE_GEM, BSXE_CLOSE_PHASES };
unsigned long long bsxe_close_t0(void);
void bsxe_close_span(int phase, unsigned long long t0);
/* #1045 (glue/xe/bsxe_irq_work.c): irq_work queued inside an interrupt handler call runs on the interrupt thread
 * when the handler has returned. irq_action (glue/xnu/platform/bsxe_pci.cpp) brackets the handler with enter and
 * leave on one frame of its own stack; the frame's fields are bsxe_irq_work.c's. counts: works run on an interrupt
 * thread, works handed to the taskqueue, handler calls without a free slot. */
struct irq_work;
struct bsxe_irq_frame { struct irq_work *head, **tail; int slot; };
void bsxe_irq_work_enter(struct bsxe_irq_frame *frame);
void bsxe_irq_work_leave(struct bsxe_irq_frame *frame);
void bsxe_irq_work_counts(unsigned long long out[3]);
#ifdef __cplusplus
}
#endif
#endif
