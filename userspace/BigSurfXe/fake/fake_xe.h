/*
 * Host fake of the BigSurfXe render node (host only, never shipped): one drm_file of an xe Lunar Lake
 * device behind the uAPI gate. It is an oracle for the tool's own logic, never for hardware behaviour.
 *
 * Modelled: the uAPI command filter and errnos (by command word from the vendored headers) as the kext's gate
 * applies them (glue/core/UapiFilter.cpp, glue/xnu/uapi/bsxe_devfs.cpp bsxeIoctl: DEBUG_DUMP's root rule and
 * GEM_MMAP_OFFSET's flags check are gate refusals; `ioctls` counts calls passed to the driver, once per restart
 * too, `ioctl-refused` the gate's refusals), XNU's copy-in/copy-out rule (an IOC_IN argument is copied in before
 * the gate, EFAULT for NULL; arguments copied out only on success, so a restarted wait sees its original relative
 * timeout), VERSION, GET_CAP (render-only caps), GET_PCIINFO, DEVICE_QUERY (config, engines, mem regions, GT list,
 * hwconfig), GEM create/close/mmap-offset, the 'N' MMAP/MUNMAP pair with NullMoth's argument rules
 * (nmx_linux_cdev.c), VM create/destroy, VM_BIND MAP/UNMAP/UNMAP_ALL (every 6.14 flag, DUMPABLE included) and
 * num_binds == 0 (the syncs only) with xe's argument, alignment, PAT/coherency and overlap (split/replace) rules,
 * checking only the fields 6.14 checks, plus the D2 refusals as the fork edits place them (E-D2-USERPTR
 * MAP_USERPTR, E-D2-BINDFLAGS PREFETCH, E-D2-VMFLAGS FAULT_MODE: EOPNOTSUPP), exec queues, EXEC with no batch (the
 * syncs only) or one batch interpreting MI_NOOP, MI_STORE_DATA_IMM (dword and qword, PPGTT) and MI_BATCH_BUFFER_END
 * through the bind table (anything else, an unmapped or read-only target, or a runaway batch is a hang: job timeout,
 * then the device wedges, matching wedged_mode=2), syncobj create/destroy/reset/signal/wait (absolute deadlines,
 * WAIT_FOR_SUBMIT) and user fences (signal on bind/exec, WAIT_USER_FENCE absolute or relative), a virtual clock, and
 * the 32-bit refusal at open. Live counters use the BigSurfXeUapi names.
 *
 * Not modelled (ENOSYS where a call reaches it): timeline syncobjs, syncobj transfer/query, exec-queue properties
 * and extensions, VM_BIND queues, LR VMs, MMAP_FIXED, VRAM, multi-BB, parallel or virtual queues, GPU caches and WC
 * behaviour, the page guard, the gate's window states (ENXIO), more than one open, threads, signals other than the
 * injected restart. Fake limits: 16 bind ops, 8 syncs, 64 syncobj handles per call.
 *
 * Fault injection (spec, comma-separated): enomem-at=N (the Nth object allocation fails ENOMEM), efault-at=N (the Nth
 * nested user copy fails EFAULT), etime-at=N (the Nth wait times out at its deadline), erestart-at=N (the Nth wait is
 * interrupted after restart-ms, or halfway when it would end sooner, and re-run with its copied-in arguments, as
 * XNU restarts a syscall),
 * corrupt-at=N (bit 0 of the Nth stored dword is flipped), caller32 (open refused EINVAL), root (DEBUG_DUMP allowed),
 * tick-ns=N (every ioctl advances the clock), job-timeout-ms=N, restart-ms=N, mem-mib=N (GEM budget),
 * teardown-lag-ms=N (VM_DESTROY leaves one bo-live and one execq-live count, xe's own page-table object and kernel
 * queue, for N ms of fake time, as xe's asynchronous teardown did on b19: 22/2 against 21/1 settled),
 * engines=rcs0+ccs0+... (replaces the LNL engine list).
 */
#ifndef FAKE_XE_H
#define FAKE_XE_H

#include <stddef.h>
#include <stdint.h>

#include "../xetool/bsxe_io.h"

#define FAKE_XE_MAX_ENGINES 16u

struct fake_xe_engine {
    uint16_t engine_class;
    uint16_t engine_instance;
    uint16_t gt_id;
};

struct fake_xe_opts {
    unsigned enomem_at, efault_at, etime_at, erestart_at, corrupt_at;
    int caller32, root;
    uint64_t tick_ns, job_timeout_ns, restart_ns, mem_bytes, teardown_lag_ns;
    unsigned engine_count;
    struct fake_xe_engine engines[FAKE_XE_MAX_ENGINES];
};

struct fake_xe;

/* 0, or EINVAL with a message. An empty or NULL spec is the default LNL model. */
int fake_xe_parse(const char *spec, struct fake_xe_opts *opts, char *err, size_t errlen);
/* NULL on allocation failure. */
struct fake_xe *fake_xe_new(const struct fake_xe_opts *opts);
/* The node open: 0 or the errno the gate returns (EINVAL for a 32-bit caller, EBUSY for a second open). */
int fake_xe_open(struct fake_xe *x);
/* One ioctl with the caller's argument block: 0 or a positive errno. */
int fake_xe_ioctl(struct fake_xe *x, unsigned long cmd, void *arg);
uint64_t fake_xe_now(const struct fake_xe *x);
void fake_xe_advance(struct fake_xe *x, uint64_t ns);
void fake_xe_stats(const struct fake_xe *x, struct bsxe_stats *out);
/* drm_file release: frees everything still live. */
void fake_xe_close(struct fake_xe *x);
void fake_xe_free(struct fake_xe *x);

#endif
