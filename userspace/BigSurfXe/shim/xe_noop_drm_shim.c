/*
 * xe noop drm-shim adapter (PLAN §5.7 B2, host only, never shipped): Mesa ANV's xe backend on T1's fake xe.
 *
 * Mesa bffd919's intel_noop_drm_shim.c answers i915 only (A-B1-5). This adapter gives each open of the shimmed
 * /dev/dri/renderD128 its own fake xe drm_file (fake/fake_xe.{h,c}, unchanged) and forwards every ioctl there, except
 * the parts of the Linux 6.14 xe uAPI that ANV uses and the fake does not model. Those are implemented here, each
 * counted under a feature name in the report, because each is something the real kext must also accept:
 *
 *   syncobjs      binary and timeline syncobjs (CREATE/DESTROY/WAIT/RESET/SIGNAL/TIMELINE_WAIT/QUERY/TRANSFER/
 *                 TIMELINE_SIGNAL) and the syncobj/timeline syncs of VM_BIND and EXEC; the fake has binary syncobjs
 *                 only. User-fence out-syncs are written when the job completes.
 *   vm-bind       DRM_XE_VM_BIND_OP_UNMAP_ALL (translated to UNMAP of every range the object is bound at, which
 *                 this file tracks; strict mode forwards it to the fake, which models it), num_binds == 0
 *                 (signal-only) and VM_BIND-class bind queues. Bind ops and flags (DUMPABLE included) otherwise reach
 *                 the fake unchanged, so its E-D2-BINDFLAGS rule (A-K2-2) refuses PREFETCH with EOPNOTSUPP as the
 *                 kext does (MAP_USERPTR is xe's own path since D3).
 *   exec-queue    SET_PROPERTY extensions (PRIORITY, TIMESLICE, as 6.14 checks them), virtual placements (reduced
 *                 to the first instance), parallel queues (width > 1, logically contiguous instances, created on
 *                 the fake on the first slot's engine), GET_PROPERTY BAN.
 *   exec          num_batch_buffer == 0, width batches for a parallel queue (address points at them; =fake runs
 *                 them one after another), and the batch itself: BSXE_XE_SHIM_EXEC=noexec (default, the plan's no-execute
 *                 mode) completes every job at once without running it; =fake runs it on the fake, which interprets
 *                 MI_NOOP, MI_STORE_DATA_IMM and MI_BATCH_BUFFER_END only, so a real ANV batch hangs, the job times
 *                 out and the fake wedges (OD4), which ANV then sees as a lost device.
 *   queries       GT_TOPOLOGY, ENGINE_CYCLES, UC_FW_VERSION, OA_UNITS with 6.14 sizes and argument checks; the values
 *                 are placeholders (assumptions listed in the report), not hardware data.
 *
 *   ioctl size    drm_ioctl's size rule: a DRM word under another size runs as its row on a zero-extended copy.
 *
 * Everything else, including the §5.2.3 command filter for unknown and refused commands, is the fake's. Waits use
 * real time on the kernel clock (A-K2-8): deadlines are absolute on CLOCK_UPTIME_RAW (mach_absolute_time, NullMoth's
 * ktime_get), which Mesa's BigSurf 9001 patch computes them on; a wait that nothing can end sleeps to its deadline,
 * at most 2 s, and returns ETIME. Not modelled: sharing objects between files, fences
 * captured at submit when a waited syncobj is later reset (waits look at the syncobj's state when they are checked).
 *
 * The report's "binds_by_pat" counts the MAP and MAP_USERPTR ops the fake accepted, by what is bound (a BO created
 * write-back, a BO created write-combined, a userptr) and the op's PAT index, with the largest range of each: the
 * pairing xe checks at bind (xe_vm_bind_ioctl_validate_bo) and the one that decides whether the GPU snoops the
 * CPU caches for that memory.
 *
 * Environment: BSXE_XE_SHIM_HUC=M.m.p (UC_FW_VERSION answers HuC with that version instead of ENODEV), BSXE_XE_SHIM_EXEC=noexec|fake, BSXE_XE_SHIM_FAKE=<fake spec, fake_xe.h>, BSXE_XE_SHIM_REPORT=<path>
 * (JSON written at exit), BSXE_XE_SHIM_BAN_AT=N (the Nth batch exec is accepted and its syncs signal, then its
 * queue is banned as xe's TDR leaves it: later execs on it get ECANCELED, GET_PROPERTY BAN reads 1; other queues and
 * new queues on the same VM run on), BSXE_XE_SHIM_ENOMEM_AT=N[:K] (batch exec attempts N to N+K-1, K 1 when left out, return ENOMEM and
 * leave nothing behind, as xe_exec_ioctl does when validation cannot place the VM's BOs: no job, no sync signalled;
 * an attempt is every exec with a batch that reaches validation, failed ones included), BSXE_XE_SHIM_TRACE=1 (one stderr line per ioctl), BSXE_XE_SHIM_STRICT_BIND_FLAGS=1 (every
 * bind op, UNMAP_ALL included, goes to the fake untranslated: the kext's bind rules, nothing rewritten). The trace's extra field is the query id for DEVICE_QUERY, the batch count
 * for EXEC and, for VM_BIND, a bit per op (1 << op) or'ed with the op flags << 8.
 */
#include "xe_shim.h"

#include <errno.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioccom.h>
#include <time.h>
#include <unistd.h>

#include "../fake/fake_xe.h"
#include "../include/bsxe_drm_uapi.h"
#include "../include/uapi/drm/drm.h"
#include "../include/uapi/drm/xe_drm.h"

#define XS_MAX_SYNCS 64u
#define XS_MAX_BINDS 512u
#define XS_FAKE_BINDS 16u               /* fake_xe.c's vector limit per VM_BIND */
#define XS_BIND_QUEUE_BASE 0x40000000u  /* bind queue ids live above anything the fake hands out */
#define XS_WAIT_CAP_NS 2000000000ll
#define XS_TRACE_MAX 1500u
#define XS_DEADLINE_SAMPLES 16u
#define XS_BATCH_SAMPLES 4u
#define XS_MAX_INSTANCE 9u              /* XE_HW_ENGINE_MAX_INSTANCE: width * num_placements at most */
#define XS_BATCH_DWORDS 16u
#define XS_CAP_SYNCOBJ_TIMELINE 0x14u

/* ---- report state (global, under xs_lock) ------------------------------------------------------------------------ */

enum xs_route { XS_FAKE, XS_ADAPTED, XS_SHIM };
static const char *const xs_route_names[] = {"fake", "adapted", "shim"};

struct xs_cmd_stat {
    unsigned long cmd;
    enum xs_route route;
    unsigned count;
    unsigned errnos[8][2];              /* (errno, count), first eight distinct errnos */
};

enum xs_feature {
    F_SYNCOBJ_CREATE, F_SYNCOBJ_TIMELINE_OP, F_SYNC_TIMELINE_IN, F_SYNC_TIMELINE_OUT, F_SYNC_BINARY_IN,
    F_SYNC_BINARY_OUT, F_SYNC_UFENCE_OUT, F_JOB_DEFERRED, F_WAIT_CAPPED, F_UNMAP_ALL, F_UNMAP_ALL_RANGES,
    F_BIND_ZERO_OPS, F_BIND_QUEUE_CREATE, F_BIND_ON_QUEUE, F_BIND_SPLIT_CALLS, F_QUEUE_EXT_PRIORITY,
    F_QUEUE_EXT_TIMESLICE, F_QUEUE_VIRTUAL_REDUCED, F_QUEUE_GET_BAN, F_EXEC_NO_BB, F_EXEC_NOEXEC, F_EXEC_FAKE,
    F_EXEC_FAKE_HANG, F_QUERY_TOPOLOGY, F_QUERY_ENGINE_CYCLES, F_QUERY_ENGINE_CYCLES_BADCLOCK, F_QUERY_UC_GUC,
    F_QUERY_UC_HUC, F_QUERY_OA_UNITS, F_MMAP_SYSCALL, F_BIND_DUMPABLE, F_BIND_STRICT, F_QUEUE_CREATE,
    F_QUEUE_DESTROY, F_QUEUE_BANNED, F_EXEC_BANNED, F_QUEUE_PARALLEL, F_EXEC_PARALLEL, F_IOCTL_SIZE_VARIANT, F_USERPTR_RO, F_USERPTR_EPERM, F_USERPTR_MAP, F_EXEC_ENOMEM, F_COUNT
};
static const char *const xs_feature_names[F_COUNT] = {
    "syncobj-create", "syncobj-timeline-op", "sync-timeline-in", "sync-timeline-out", "sync-binary-in",
    "sync-binary-out", "sync-ufence-out", "job-deferred", "wait-capped", "vm-bind-unmap-all",
    "vm-bind-unmap-all-ranges", "vm-bind-zero-ops", "bind-queue-create", "vm-bind-on-bind-queue",
    "vm-bind-split-calls", "exec-queue-ext-priority", "exec-queue-ext-timeslice", "exec-queue-virtual-reduced",
    "exec-queue-get-ban", "exec-no-batch", "exec-noexec", "exec-on-fake", "exec-on-fake-hang", "query-gt-topology",
    "query-engine-cycles", "query-engine-cycles-bad-clockid", "query-uc-fw-guc", "query-uc-fw-huc",
    "query-oa-units", "mmap-syscall", "vm-bind-flag-dumpable", "vm-bind-strict-forward", "exec-queue-create",
    "exec-queue-destroy", "exec-queue-banned", "exec-on-banned-queue", "exec-queue-parallel", "exec-parallel",
    "ioctl-size-variant", "vm-bind-userptr-readonly", "vm-bind-userptr-eperm", "vm-bind-userptr-accepted", "exec-enomem",
};

struct xs_trace {
    unsigned long cmd;
    int rc;
    unsigned file;
    unsigned extra;                     /* query id, bind op set, or exec batch count, depending on cmd */
};

struct xs_deadline {
    unsigned long cmd;
    int64_t timeout_nsec, vs_monotonic, vs_uptime_raw, vs_continuous;
};

struct xs_batch {
    uint64_t address;
    unsigned dwords;
    uint32_t dw[XS_BATCH_DWORDS];
    int first_unmodelled;               /* index of the first dword the fake would treat as a hang, or -1 */
};

enum { XS_BIND_WB, XS_BIND_WC, XS_BIND_USERPTR, XS_BIND_KINDS };
#define XS_PAT_ENTRIES 32u              /* the PAT indices the fake accepts (fake_xe.c FX_PAT_ENTRIES) */

static struct {
    pthread_mutex_t lock;
    int inited;
    int exec_fake, trace, strict_bind_flags;
    char fake_spec[512];
    const char *report_path;
    struct xs_cmd_stat cmds[96];
    unsigned ncmds;
    unsigned features[F_COUNT];
    struct xs_trace trace_log[XS_TRACE_MAX];
    unsigned ntrace, trace_dropped;
    struct xs_deadline deadlines[XS_DEADLINE_SAMPLES];
    unsigned ndeadlines;
    struct xs_batch batches[XS_BATCH_SAMPLES];
    unsigned nbatches;
    struct xs_batch hang;
    int hung;
    unsigned files_opened, files_closed, open_refused, next_file;
    int64_t jobs;
    int64_t ban_at;                     /* BSXE_XE_SHIM_BAN_AT: the batch exec (jobs count) that bans its queue */
    int64_t exec_attempts;              /* batch execs that reached validation; jobs plus the ENOMEM ones */
    int64_t enomem_at, enomem_count;    /* BSXE_XE_SHIM_ENOMEM_AT=N:K: attempts N..N+K-1 fail */
    struct { unsigned count, errnos[4][2]; } queries[16];
    struct { unsigned count; uint64_t largest; } binds[XS_BIND_KINDS][XS_PAT_ENTRIES];   /* accepted MAP ops */
    int clockids[8];
    unsigned nclockids;
    struct { unsigned file; struct bsxe_stats before; } closes[8];
    unsigned ncloses;
    unsigned long long mmap_offset;
} xs = {.lock = PTHREAD_MUTEX_INITIALIZER};

/* ---- per-file state ----------------------------------------------------------------------------------------------- */

struct xs_sync {
    struct xs_sync *next;
    uint32_t handle;
    int has_fence, signaled;
    uint64_t value;                     /* last signalled timeline point */
};

struct xs_queue {
    struct xs_queue *next;
    uint32_t id;
    int bind;
    int banned;                         /* xe reset_status: set by the BAN_AT exec, never cleared */
    uint16_t engine_class;
    uint16_t width;                     /* LRCs per job: num_batch_buffer of every exec on it */
};

struct xs_range {
    struct xs_range *next;
    uint64_t addr, range, obj_offset;
    uint32_t handle;
};

struct xs_vm {
    struct xs_vm *next;
    uint32_t id;
    struct xs_range *ranges;
};

struct xs_bo {
    struct xs_bo *next;
    uint32_t handle;
    uint64_t size, mmap_offset;
    uint16_t caching;                   /* DRM_XE_GEM_CPU_CACHING_* of its GEM_CREATE */
    uint8_t *cpu;                       /* the fake's backing store, once an 'N' MMAP returned it */
};

struct xs_point {
    uint32_t handle;
    uint64_t point;
};

struct xs_job {
    struct xs_job *next;
    unsigned nwait, nsignal, nufence;
    struct xs_point wait[XS_MAX_SYNCS], signal[XS_MAX_SYNCS];
    uint64_t ufence_addr[XS_MAX_SYNCS], ufence_value[XS_MAX_SYNCS];
};

struct xe_shim_file {
    unsigned id;
    struct fake_xe *x;
    struct xs_sync *syncs;
    uint32_t next_sync, next_bind_queue, fake_probe_sync;
    struct xs_queue *queues;
    struct xs_vm *vms;
    struct xs_bo *bos;
    struct xs_job *pending;
    struct drm_xe_query_engines *engines;
};

/* ---- helpers -------------------------------------------------------------------------------------------------- */

static int64_t xs_clock(clockid_t id)
{
    struct timespec ts;
    clock_gettime(id, &ts);
    return (int64_t)ts.tv_sec * 1000000000ll + ts.tv_nsec;
}

/* The kernel clock (A-K2-8): NullMoth ktime_get = mach_absolute_time in ns = Darwin CLOCK_UPTIME_RAW. */
static int64_t xs_kernel_now(void)
{
    return (int64_t)clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static int xs_copyin(void *dst, uint64_t uptr, size_t n)
{
    if (n && !uptr)
        return EFAULT;
    if (n)
        memcpy(dst, (const void *)(uintptr_t)uptr, n);
    return 0;
}

static int xs_copyout(uint64_t uptr, const void *src, size_t n)
{
    if (n && !uptr)
        return EFAULT;
    if (n)
        memcpy((void *)(uintptr_t)uptr, src, n);
    return 0;
}

static void xs_feature(enum xs_feature f)
{
    xs.features[f]++;
}

static int64_t xs_fake_stat(const struct fake_xe *x, const char *name)
{
    struct bsxe_stats s;
    fake_xe_stats(x, &s);
    for (unsigned i = 0; i < s.count; i++)
        if (!strcmp(s.items[i].name, name))
            return s.items[i].value;
    return 0;
}

static void xs_name(unsigned long cmd, char *buf, size_t len)
{
    static const struct { unsigned long cmd; const char *name; } names[] = {
        {DRM_IOCTL_VERSION, "VERSION"}, {DRM_IOCTL_GEM_CLOSE, "GEM_CLOSE"}, {DRM_IOCTL_GET_CAP, "GET_CAP"},
        {DRM_IOCTL_SET_CLIENT_CAP, "SET_CLIENT_CAP"}, {DRM_IOCTL_GET_PCIINFO, "GET_PCIINFO"},
        {DRM_IOCTL_PRIME_HANDLE_TO_FD, "PRIME_HANDLE_TO_FD"}, {DRM_IOCTL_PRIME_FD_TO_HANDLE, "PRIME_FD_TO_HANDLE"},
        {DRM_IOCTL_SYNCOBJ_CREATE, "SYNCOBJ_CREATE"}, {DRM_IOCTL_SYNCOBJ_DESTROY, "SYNCOBJ_DESTROY"},
        {DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, "SYNCOBJ_HANDLE_TO_FD"}, {DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, "SYNCOBJ_FD_TO_HANDLE"},
        {DRM_IOCTL_SYNCOBJ_WAIT, "SYNCOBJ_WAIT"}, {DRM_IOCTL_SYNCOBJ_RESET, "SYNCOBJ_RESET"},
        {DRM_IOCTL_SYNCOBJ_SIGNAL, "SYNCOBJ_SIGNAL"}, {DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, "SYNCOBJ_TIMELINE_WAIT"},
        {DRM_IOCTL_SYNCOBJ_QUERY, "SYNCOBJ_QUERY"}, {DRM_IOCTL_SYNCOBJ_TRANSFER, "SYNCOBJ_TRANSFER"},
        {DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, "SYNCOBJ_TIMELINE_SIGNAL"}, {DRM_IOCTL_SYNCOBJ_EVENTFD, "SYNCOBJ_EVENTFD"},
        {DRM_IOCTL_XE_DEVICE_QUERY, "XE_DEVICE_QUERY"}, {DRM_IOCTL_XE_GEM_CREATE, "XE_GEM_CREATE"},
        {DRM_IOCTL_XE_GEM_MMAP_OFFSET, "XE_GEM_MMAP_OFFSET"}, {DRM_IOCTL_XE_VM_CREATE, "XE_VM_CREATE"},
        {DRM_IOCTL_XE_VM_DESTROY, "XE_VM_DESTROY"}, {DRM_IOCTL_XE_VM_BIND, "XE_VM_BIND"},
        {DRM_IOCTL_XE_EXEC_QUEUE_CREATE, "XE_EXEC_QUEUE_CREATE"}, {DRM_IOCTL_XE_EXEC_QUEUE_DESTROY, "XE_EXEC_QUEUE_DESTROY"},
        {DRM_IOCTL_XE_EXEC_QUEUE_GET_PROPERTY, "XE_EXEC_QUEUE_GET_PROPERTY"}, {DRM_IOCTL_XE_EXEC, "XE_EXEC"},
        {DRM_IOCTL_XE_WAIT_USER_FENCE, "XE_WAIT_USER_FENCE"}, {DRM_IOCTL_XE_OBSERVATION, "XE_OBSERVATION"},
        {NMX_DRM_IOCTL_MMAP, "NMX_MMAP"}, {NMX_DRM_IOCTL_MUNMAP, "NMX_MUNMAP"},
        {NMX_DRM_IOCTL_SYSFS_GET, "NMX_SYSFS_GET"}, {NMX_DRM_IOCTL_SYSFS_PUT, "NMX_SYSFS_PUT"},
        {NMX_DRM_IOCTL_DEBUG_DUMP, "NMX_DEBUG_DUMP"},
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (names[i].cmd == cmd) {
            snprintf(buf, len, "%s", names[i].name);
            return;
        }
    }
    /* not in the 6.14 headers: group, number and size identify it (e.g. a newer Mesa ioctl) */
    snprintf(buf, len, "unknown '%c' 0x%02lx size %lu dir %s%s", (int)((cmd >> 8) & 0xff), cmd & 0xff,
             (unsigned long)IOCPARM_LEN(cmd), (cmd & IOC_IN) ? "w" : "", (cmd & IOC_OUT) ? "r" : "");
}

static struct xs_cmd_stat *xs_stat_slot(unsigned long cmd, enum xs_route route)
{
    for (unsigned i = 0; i < xs.ncmds; i++)
        if (xs.cmds[i].cmd == cmd && xs.cmds[i].route == route)
            return &xs.cmds[i];
    if (xs.ncmds == sizeof(xs.cmds) / sizeof(xs.cmds[0]))
        return NULL;
    struct xs_cmd_stat *s = &xs.cmds[xs.ncmds++];
    s->cmd = cmd;
    s->route = route;
    return s;
}

static void xs_account(const struct xe_shim_file *f, unsigned long cmd, enum xs_route route, int rc, unsigned extra)
{
    struct xs_cmd_stat *s = xs_stat_slot(cmd, route);
    if (s) {
        s->count++;
        if (rc) {
            for (unsigned i = 0; i < 8; i++) {
                if (s->errnos[i][0] == (unsigned)rc || s->errnos[i][1] == 0) {
                    s->errnos[i][0] = (unsigned)rc;
                    s->errnos[i][1]++;
                    break;
                }
            }
        }
    }
    if (cmd == DRM_IOCTL_XE_DEVICE_QUERY && extra < 16) {
        xs.queries[extra].count++;
        for (unsigned i = 0; rc && i < 4; i++) {
            if (xs.queries[extra].errnos[i][0] == (unsigned)rc || xs.queries[extra].errnos[i][1] == 0) {
                xs.queries[extra].errnos[i][0] = (unsigned)rc;
                xs.queries[extra].errnos[i][1]++;
                break;
            }
        }
    }
    if (xs.ntrace < XS_TRACE_MAX)
        xs.trace_log[xs.ntrace++] = (struct xs_trace){cmd, rc, f ? f->id : 0, extra};
    else
        xs.trace_dropped++;
    if (xs.trace) {
        char name[96];
        xs_name(cmd, name, sizeof(name));
        fprintf(stderr, "bsxe-xe-shim: file %u %s (%s, %u) -> %d\n", f ? f->id : 0, name, xs_route_names[route],
                extra, rc);
    }
}

static void xs_note_deadline(unsigned long cmd, int64_t timeout_nsec)
{
    if (xs.ndeadlines >= XS_DEADLINE_SAMPLES || timeout_nsec <= 0 || timeout_nsec == INT64_MAX)
        return;
    xs.deadlines[xs.ndeadlines++] = (struct xs_deadline){
        cmd, timeout_nsec, timeout_nsec - xs_clock(CLOCK_MONOTONIC), timeout_nsec - xs_kernel_now(),
        timeout_nsec - (int64_t)clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW)};
}

/* ---- syncobjs and jobs (all under xs.lock) ------------------------------------------------------------------- */

static struct xs_sync *xs_sync_find(struct xe_shim_file *f, uint32_t handle)
{
    for (struct xs_sync *s = f->syncs; s; s = s->next)
        if (s->handle == handle)
            return s;
    return NULL;
}

static int xs_satisfied(const struct xs_sync *s, uint64_t point)
{
    return point ? s->value >= point : (s->has_fence && s->signaled);
}

/* Some pending job will signal (handle, >= point), i.e. the point is submitted but not yet signalled. */
static int xs_pending_for(const struct xe_shim_file *f, uint32_t handle, uint64_t point)
{
    for (const struct xs_job *j = f->pending; j; j = j->next)
        for (unsigned i = 0; i < j->nsignal; i++)
            if (j->signal[i].handle == handle && (point ? j->signal[i].point >= point : j->signal[i].point == 0))
                return 1;
    return 0;
}

static int xs_available(const struct xe_shim_file *f, const struct xs_sync *s, uint64_t point)
{
    return xs_satisfied(s, point) || xs_pending_for(f, s->handle, point) || (!point && s->has_fence);
}

static void xs_signal(struct xs_sync *s, uint64_t point)
{
    if (point && point > s->value)
        s->value = point;
    s->has_fence = 1;
    s->signaled = 1;
}

static void xs_complete(struct xe_shim_file *f, const struct xs_job *j)
{
    for (unsigned i = 0; i < j->nsignal; i++) {
        struct xs_sync *s = xs_sync_find(f, j->signal[i].handle);
        if (s)
            xs_signal(s, j->signal[i].point);
    }
    for (unsigned i = 0; i < j->nufence; i++)
        memcpy((void *)(uintptr_t)j->ufence_addr[i], &j->ufence_value[i], sizeof(uint64_t));
}

static int xs_job_ready(struct xe_shim_file *f, const struct xs_job *j)
{
    for (unsigned i = 0; i < j->nwait; i++) {
        const struct xs_sync *s = xs_sync_find(f, j->wait[i].handle);
        if (s && !xs_satisfied(s, j->wait[i].point))
            return 0;                   /* a destroyed syncobj no longer blocks: its fence was captured at submit */
    }
    return 1;
}

static void xs_run_pending(struct xe_shim_file *f)
{
    for (int progress = 1; progress;) {
        progress = 0;
        for (struct xs_job **p = &f->pending; *p;) {
            struct xs_job *j = *p;
            if (!xs_job_ready(f, j)) {
                p = &j->next;
                continue;
            }
            *p = j->next;
            xs_complete(f, j);
            free(j);
            progress = 1;
        }
    }
}

/* Takes ownership of j: completes it now or keeps it pending until its waits are satisfied. */
static void xs_submit(struct xe_shim_file *f, struct xs_job *j)
{
    if (xs_job_ready(f, j)) {
        xs_complete(f, j);
        free(j);
        xs_run_pending(f);
        return;
    }
    xs_feature(F_JOB_DEFERRED);
    for (unsigned i = 0; i < j->nsignal; i++) {
        struct xs_sync *s = xs_sync_find(f, j->signal[i].handle);
        if (s && j->signal[i].point == 0) {
            s->has_fence = 1;           /* drm_syncobj_replace_fence at submit: an unsignalled fence */
            s->signaled = 0;
        }
    }
    j->next = f->pending;
    f->pending = j;
}

/* xe_sync_entry_parse subset for VM_BIND and EXEC: fills j, or returns the errno xe would. */
static int xs_parse_syncs(struct xe_shim_file *f, uint64_t uptr, uint32_t num, int allow_ufence, struct xs_job *j)
{
    if (num > XS_MAX_SYNCS)
        return EINVAL;
    struct drm_xe_sync syncs[XS_MAX_SYNCS];
    int rc = xs_copyin(syncs, uptr, sizeof(syncs[0]) * num);
    if (rc)
        return rc;
    for (uint32_t i = 0; i < num; i++) {
        const struct drm_xe_sync *s = &syncs[i];
        int signal = (s->flags & DRM_XE_SYNC_FLAG_SIGNAL) != 0;
        if (s->extensions || s->reserved[0] || s->reserved[1] || (s->flags & ~(uint32_t)DRM_XE_SYNC_FLAG_SIGNAL))
            return EINVAL;
        if (s->type == DRM_XE_SYNC_TYPE_SYNCOBJ || s->type == DRM_XE_SYNC_TYPE_TIMELINE_SYNCOBJ) {
            int timeline = s->type == DRM_XE_SYNC_TYPE_TIMELINE_SYNCOBJ;
            uint64_t point = timeline ? s->timeline_value : 0;
            if (timeline && !point)
                return EINVAL;
            struct xs_sync *so = xs_sync_find(f, s->handle);
            if (!so)
                return ENOENT;
            if (signal) {
                j->signal[j->nsignal++] = (struct xs_point){s->handle, point};
                xs_feature(timeline ? F_SYNC_TIMELINE_OUT : F_SYNC_BINARY_OUT);
            } else {
                if (!xs_available(f, so, point))
                    return EINVAL;      /* no fence for that point (drm_syncobj_fence_get / chain lookup) */
                j->wait[j->nwait++] = (struct xs_point){s->handle, point};
                xs_feature(timeline ? F_SYNC_TIMELINE_IN : F_SYNC_BINARY_IN);
            }
        } else if (s->type == DRM_XE_SYNC_TYPE_USER_FENCE) {
            if (!signal)
                return EOPNOTSUPP;      /* a user fence cannot be waited on in a submission */
            if (!allow_ufence)
                return EINVAL;          /* SYNC_PARSE_FLAG_DISALLOW_USER_FENCE (VM_BIND with num_binds == 0) */
            if (s->addr & 7u)
                return EINVAL;
            j->ufence_addr[j->nufence] = s->addr;
            j->ufence_value[j->nufence++] = s->timeline_value;
            xs_feature(F_SYNC_UFENCE_OUT);
        } else {
            return EINVAL;
        }
    }
    return 0;
}

/* CPU wait loop: cond(f, ctx) under the lock; sleeps 1 ms at a time with the lock dropped. */
typedef int (*xs_cond)(struct xe_shim_file *f, const void *ctx);

static int xs_wait(struct xe_shim_file *f, int64_t deadline, xs_cond cond, const void *ctx)
{
    int64_t start = xs_kernel_now();
    for (;;) {
        if (cond(f, ctx))
            return 0;
        int64_t now = xs_kernel_now();
        if (now >= deadline)
            return ETIME;
        if (now - start >= XS_WAIT_CAP_NS) {
            xs_feature(F_WAIT_CAPPED);
            return ETIME;
        }
        pthread_mutex_unlock(&xs.lock);
        usleep(1000);
        pthread_mutex_lock(&xs.lock);
    }
}

struct xs_wait_ctx {
    uint32_t count, flags;
    const uint32_t *handles;
    const uint64_t *points;             /* NULL: binary view (point 0) */
    uint32_t first;
};

static int xs_wait_cond(struct xe_shim_file *f, const void *ctx_)
{
    struct xs_wait_ctx *ctx = (struct xs_wait_ctx *)(uintptr_t)ctx_;
    int all = (ctx->flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) != 0;
    int avail = (ctx->flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE) != 0;
    unsigned done = 0;
    for (uint32_t i = 0; i < ctx->count; i++) {
        const struct xs_sync *s = xs_sync_find(f, ctx->handles[i]);
        uint64_t point = ctx->points ? ctx->points[i] : 0;
        int ok = s && (avail ? xs_available(f, s, point) : xs_satisfied(s, point));
        if (ok && !done)
            ctx->first = i;
        done += ok != 0;
    }
    return all ? done == ctx->count : done > 0;
}

static int xs_syncobj_waitish(struct xe_shim_file *f, unsigned long cmd, const uint32_t *handles,
                              const uint64_t *points, uint32_t count, uint32_t flags, int64_t timeout,
                              uint32_t *first)
{
    const uint32_t known = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT |
                           DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_DEADLINE;
    if ((flags & ~known) || count == 0 || count > XS_MAX_SYNCS)
        return EINVAL;
    for (uint32_t i = 0; i < count; i++) {
        const struct xs_sync *s = xs_sync_find(f, handles[i]);
        if (!s)
            return ENOENT;
        uint64_t point = points ? points[i] : 0;
        if (!(flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT) && !xs_available(f, s, point))
            return EINVAL;              /* drm_syncobj_array_wait_timeout: no fence and not waiting for submit */
    }
    xs_note_deadline(cmd, timeout);
    /* drm_timeout_abs_to_jiffies: absolute; <= 0 or already past polls once; INT64_MAX is forever */
    int64_t deadline = timeout <= 0 ? 0 : timeout;
    struct xs_wait_ctx ctx = {count, flags, handles, points, 0};
    int rc = xs_wait(f, deadline, xs_wait_cond, &ctx);
    if (!rc && first)
        *first = ctx.first;
    return rc;
}

static int xs_syncobj_ioctl(struct xe_shim_file *f, unsigned long cmd, void *arg)
{
    switch (cmd) {
    case DRM_IOCTL_SYNCOBJ_CREATE: {
        struct drm_syncobj_create *c = arg;
        if (c->flags & ~(uint32_t)DRM_SYNCOBJ_CREATE_SIGNALED)
            return EINVAL;
        struct xs_sync *s = calloc(1, sizeof(*s));
        if (!s)
            return ENOMEM;
        s->handle = f->next_sync++;
        s->has_fence = s->signaled = (c->flags & DRM_SYNCOBJ_CREATE_SIGNALED) != 0;
        s->next = f->syncs;
        f->syncs = s;
        c->handle = s->handle;
        xs_feature(F_SYNCOBJ_CREATE);
        return 0;
    }
    case DRM_IOCTL_SYNCOBJ_DESTROY: {
        struct drm_syncobj_destroy *d = arg;
        if (d->pad)
            return EINVAL;
        for (struct xs_sync **p = &f->syncs; *p; p = &(*p)->next) {
            if ((*p)->handle == d->handle) {
                struct xs_sync *s = *p;
                *p = s->next;
                free(s);
                xs_run_pending(f);
                return 0;
            }
        }
        return EINVAL;                  /* drm_syncobj_destroy: no such handle */
    }
    case DRM_IOCTL_SYNCOBJ_WAIT: {
        struct drm_syncobj_wait *w = arg;
        if (w->pad || w->count_handles > XS_MAX_SYNCS)
            return EINVAL;
        uint32_t handles[XS_MAX_SYNCS];
        int rc = xs_copyin(handles, w->handles, sizeof(handles[0]) * w->count_handles);
        if (rc)
            return rc;
        return xs_syncobj_waitish(f, cmd, handles, NULL, w->count_handles, w->flags, w->timeout_nsec,
                                  &w->first_signaled);
    }
    case DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT: {
        struct drm_syncobj_timeline_wait *w = arg;
        if (w->pad || w->count_handles > XS_MAX_SYNCS)
            return EINVAL;
        uint32_t handles[XS_MAX_SYNCS];
        uint64_t points[XS_MAX_SYNCS];
        int rc = xs_copyin(handles, w->handles, sizeof(handles[0]) * w->count_handles);
        if (!rc)
            rc = xs_copyin(points, w->points, sizeof(points[0]) * w->count_handles);
        if (rc)
            return rc;
        xs_feature(F_SYNCOBJ_TIMELINE_OP);
        return xs_syncobj_waitish(f, cmd, handles, points, w->count_handles, w->flags, w->timeout_nsec,
                                  &w->first_signaled);
    }
    case DRM_IOCTL_SYNCOBJ_RESET:
    case DRM_IOCTL_SYNCOBJ_SIGNAL: {
        struct drm_syncobj_array *a = arg;
        if (a->pad || a->count_handles == 0 || a->count_handles > XS_MAX_SYNCS)
            return EINVAL;
        uint32_t handles[XS_MAX_SYNCS];
        int rc = xs_copyin(handles, a->handles, sizeof(handles[0]) * a->count_handles);
        if (rc)
            return rc;
        for (uint32_t i = 0; i < a->count_handles; i++)
            if (!xs_sync_find(f, handles[i]))
                return ENOENT;
        for (uint32_t i = 0; i < a->count_handles; i++) {
            struct xs_sync *s = xs_sync_find(f, handles[i]);
            if (cmd == DRM_IOCTL_SYNCOBJ_SIGNAL) {
                xs_signal(s, 0);
            } else {
                s->has_fence = s->signaled = 0;
                s->value = 0;
            }
        }
        xs_run_pending(f);
        return 0;
    }
    case DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL:
    case DRM_IOCTL_SYNCOBJ_QUERY: {
        struct drm_syncobj_timeline_array *a = arg;
        if (a->count_handles == 0 || a->count_handles > XS_MAX_SYNCS)
            return EINVAL;
        if (cmd == DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL ? a->flags != 0
                                                    : (a->flags & ~(uint32_t)DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED))
            return EINVAL;
        uint32_t handles[XS_MAX_SYNCS];
        uint64_t points[XS_MAX_SYNCS];
        int rc = xs_copyin(handles, a->handles, sizeof(handles[0]) * a->count_handles);
        if (!rc)
            rc = xs_copyin(points, a->points, sizeof(points[0]) * a->count_handles);
        if (rc)
            return rc;
        for (uint32_t i = 0; i < a->count_handles; i++)
            if (!xs_sync_find(f, handles[i]))
                return ENOENT;
        xs_feature(F_SYNCOBJ_TIMELINE_OP);
        for (uint32_t i = 0; i < a->count_handles; i++) {
            struct xs_sync *s = xs_sync_find(f, handles[i]);
            if (cmd == DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL) {
                xs_signal(s, points[i]);
            } else {
                uint64_t v = s->value;
                if (a->flags & DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED)
                    for (const struct xs_job *j = f->pending; j; j = j->next)
                        for (unsigned k = 0; k < j->nsignal; k++)
                            if (j->signal[k].handle == s->handle && j->signal[k].point > v)
                                v = j->signal[k].point;
                points[i] = v;
            }
        }
        if (cmd == DRM_IOCTL_SYNCOBJ_QUERY)
            return xs_copyout(a->points, points, sizeof(points[0]) * a->count_handles);
        xs_run_pending(f);
        return 0;
    }
    case DRM_IOCTL_SYNCOBJ_TRANSFER: {
        struct drm_syncobj_transfer *t = arg;
        if (t->pad || (t->flags & ~(uint32_t)DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT))
            return EINVAL;
        struct xs_sync *src = xs_sync_find(f, t->src_handle), *dst = xs_sync_find(f, t->dst_handle);
        if (!src || !dst)
            return ENOENT;
        if (!(t->flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT) && !xs_available(f, src, t->src_point))
            return EINVAL;
        xs_feature(F_SYNCOBJ_TIMELINE_OP);
        struct xs_job *j = calloc(1, sizeof(*j));
        if (!j)
            return ENOMEM;
        j->wait[j->nwait++] = (struct xs_point){t->src_handle, t->src_point};
        j->signal[j->nsignal++] = (struct xs_point){t->dst_handle, t->dst_point};
        if (!t->dst_point) {
            dst->has_fence = 1;         /* the binary destination takes the source's (maybe unsignalled) fence */
            dst->signaled = 0;
        }
        xs_submit(f, j);
        return 0;
    }
    default:
        return ENOTTY;
    }
}

/* ---- objects, VMs and the bind table -------------------------------------------------------------------------- */

static struct xs_bo *xs_bo_find(struct xe_shim_file *f, uint32_t handle);

/* One accepted bind op into "binds_by_pat". NULL binds and unbinds map no memory and are not counted. */
static void xs_bind_count(struct xe_shim_file *f, const struct drm_xe_vm_bind_op *op)
{
    unsigned kind;
    if (op->op == DRM_XE_VM_BIND_OP_MAP_USERPTR) {
        kind = XS_BIND_USERPTR;
    } else if (op->op == DRM_XE_VM_BIND_OP_MAP && op->obj) {
        const struct xs_bo *bo = xs_bo_find(f, op->obj);
        if (!bo)
            return;
        kind = bo->caching == DRM_XE_GEM_CPU_CACHING_WC ? XS_BIND_WC : XS_BIND_WB;
    } else {
        return;
    }
    if (op->pat_index >= XS_PAT_ENTRIES)
        return;
    xs.binds[kind][op->pat_index].count++;
    if (op->range > xs.binds[kind][op->pat_index].largest)
        xs.binds[kind][op->pat_index].largest = op->range;
}

static struct xs_bo *xs_bo_find(struct xe_shim_file *f, uint32_t handle)
{
    for (struct xs_bo *b = f->bos; b; b = b->next)
        if (b->handle == handle)
            return b;
    return NULL;
}

static struct xs_vm *xs_vm_find(struct xe_shim_file *f, uint32_t id)
{
    for (struct xs_vm *v = f->vms; v; v = v->next)
        if (v->id == id)
            return v;
    return NULL;
}

static struct xs_queue *xs_queue_find(struct xe_shim_file *f, uint32_t id)
{
    for (struct xs_queue *q = f->queues; q; q = q->next)
        if (q->id == id)
            return q;
    return NULL;
}

/* Removes [a, a + r) from the tracked bindings; 0 or ENOMEM (a split needs one record). */
static int xs_ranges_remove(struct xs_vm *vm, uint64_t a, uint64_t r)
{
    uint64_t end = a + r;
    for (struct xs_range **p = &vm->ranges; *p;) {
        struct xs_range *b = *p;
        uint64_t bend = b->addr + b->range;
        if (bend <= a || b->addr >= end) {
            p = &b->next;
            continue;
        }
        if (b->addr >= a && bend <= end) {
            *p = b->next;
            free(b);
            continue;
        }
        if (b->addr < a && bend > end) {
            struct xs_range *tail = malloc(sizeof(*tail));
            if (!tail)
                return ENOMEM;
            *tail = *b;
            tail->addr = end;
            tail->range = bend - end;
            tail->obj_offset = b->obj_offset + (end - b->addr);
            b->range = a - b->addr;
            tail->next = b->next;
            b->next = tail;
            p = &tail->next;
            continue;
        }
        if (b->addr < a) {
            b->range = a - b->addr;
        } else {
            b->obj_offset += end - b->addr;
            b->range = bend - end;
            b->addr = end;
        }
        p = &b->next;
    }
    return 0;
}

static void xs_ranges_apply(struct xs_vm *vm, const struct drm_xe_vm_bind_op *op)
{
    if (op->op == DRM_XE_VM_BIND_OP_UNMAP_ALL) {        /* forwarded untranslated in strict mode */
        for (struct xs_range **p = &vm->ranges; *p;) {
            struct xs_range *b = *p;
            if (b->handle != op->obj) {
                p = &b->next;
                continue;
            }
            *p = b->next;
            free(b);
        }
        return;
    }
    if (xs_ranges_remove(vm, op->addr, op->range))
        return;
    if (op->op != DRM_XE_VM_BIND_OP_MAP || !op->obj)
        return;
    struct xs_range *b = calloc(1, sizeof(*b));
    if (!b)
        return;
    b->addr = op->addr;
    b->range = op->range;
    b->obj_offset = op->obj_offset;
    b->handle = op->obj;
    b->next = vm->ranges;
    vm->ranges = b;
}

/* Reads GPU VA through the bind table and the CPU view of the object (only objects the process mapped). */
static int xs_gpu_read(struct xe_shim_file *f, const struct xs_vm *vm, uint64_t va, uint32_t *out)
{
    for (const struct xs_range *b = vm->ranges; b; b = b->next) {
        if (va < b->addr || va + 4 > b->addr + b->range)
            continue;
        const struct xs_bo *bo = xs_bo_find(f, b->handle);
        if (!bo || !bo->cpu)
            return -1;
        memcpy(out, bo->cpu + b->obj_offset + (va - b->addr), 4);
        return 0;
    }
    return -1;
}

/* Copies the first dwords of a batch and finds the first one fake_xe.c's interpreter would not model. */
static void xs_sample_batch(struct xe_shim_file *f, const struct xs_vm *vm, uint64_t address, struct xs_batch *out)
{
    memset(out, 0, sizeof(*out));
    out->address = address;
    out->first_unmodelled = -1;
    for (unsigned i = 0; i < XS_BATCH_DWORDS; i++) {
        if (xs_gpu_read(f, vm, address + 4ull * i, &out->dw[i]))
            break;
        out->dwords = i + 1;
    }
    for (unsigned i = 0; i < out->dwords;) {
        uint32_t hdr = out->dw[i];
        uint32_t opcode = (hdr >> 23) & 0x3fu;
        if ((hdr >> 29) != 0 || (opcode != 0x00 && opcode != 0x0a && opcode != 0x20)) {
            out->first_unmodelled = (int)i;
            break;
        }
        if (opcode == 0x0a)
            break;
        i += opcode == 0x20 ? (hdr & 0x3ffu) + 2u : 1u;
    }
}

/*
 * xe's userptr rule (6.14 xe_vma_userptr_pin_pages -> hmm_range_fault with HMM_PFN_REQ_WRITE unless the VMA is
 * read-only): a writable GPU binding over memory this process maps without write permission fails with -EPERM. The
 * shim runs in the calling process, so mach_vm_region sees the same mappings the kernel would. Unmapped gaps are not
 * judged (the fake never dereferences a userptr). BSXE_XE_SHIM_USERPTR_EPERM_ONCE=1 (test only, read at each bind,
 * cleared when used) refuses the next writable userptr bind as if its range had turned read-only after the caller's
 * own check.
 */
static int xs_userptr_writable_ok(uint64_t addr, uint64_t range)
{
    const char *once = getenv("BSXE_XE_SHIM_USERPTR_EPERM_ONCE");
    if (once && !strcmp(once, "1")) {
        unsetenv("BSXE_XE_SHIM_USERPTR_EPERM_ONCE");
        return 0;
    }
    mach_vm_address_t cur = addr;
    const mach_vm_address_t end = addr + range;
    while (cur < end) {
        mach_vm_address_t ra = cur;
        mach_vm_size_t rs = 0;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t obj;
        if (mach_vm_region(mach_task_self(), &ra, &rs, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &cnt,
                           &obj) != KERN_SUCCESS || ra >= end)
            break;
        if (!(info.protection & VM_PROT_WRITE))
            return 0;
        cur = ra + rs;
    }
    return 1;
}

/* Host tests and in-process plugin tests: how many userptr binds were accepted read-only and refused with EPERM. */
static void (*xs_on_retry)(void);
__attribute__((visibility("default"))) void xe_shim_on_exec_retry(void (*callback)(void))
{
    pthread_mutex_lock(&xs.lock);
    xs_on_retry = callback;
    pthread_mutex_unlock(&xs.lock);
}

__attribute__((visibility("default"))) void xe_shim_userptr_counts(unsigned long long out[2])
{
    pthread_mutex_lock(&xs.lock);
    out[0] = xs.features[F_USERPTR_RO];
    out[1] = xs.features[F_USERPTR_EPERM];
    pthread_mutex_unlock(&xs.lock);
}

static int xs_vm_bind(struct xe_shim_file *f, void *arg, unsigned *summary)
{
    struct drm_xe_vm_bind *a = arg;
    if (a->extensions || a->pad || a->pad2 || a->reserved[0] || a->reserved[1])
        return EINVAL;
    if (a->num_binds > XS_MAX_BINDS)
        return ENOBUFS;
    struct xs_vm *vm = xs_vm_find(f, a->vm_id);
    if (!vm)
        return EINVAL;
    if (a->exec_queue_id) {
        struct xs_queue *q = xs_queue_find(f, a->exec_queue_id);
        if (!q)
            return ENOENT;
        if (!q->bind)
            return EINVAL;
        xs_feature(F_BIND_ON_QUEUE);
    }
    struct xs_job *j = calloc(1, sizeof(*j));
    if (!j)
        return ENOMEM;
    int rc = xs_parse_syncs(f, a->syncs, a->num_syncs, a->num_binds != 0, j);
    if (rc) {
        free(j);
        return rc;
    }
    if (a->num_binds == 0) {           /* 6.14: -ENODATA internally, then vm_bind_ioctl_signal_fences */
        xs_feature(F_BIND_ZERO_OPS);
        xs_submit(f, j);
        return 0;
    }
    struct drm_xe_vm_bind_op *ops = calloc(a->num_binds, sizeof(*ops));
    struct drm_xe_vm_bind_op *out = calloc(XS_MAX_BINDS, sizeof(*out));
    if (!ops || !out) {
        free(ops);
        free(out);
        free(j);
        return ENOMEM;
    }
    if (a->num_binds > 1)
        rc = xs_copyin(ops, a->vector_of_binds, sizeof(ops[0]) * a->num_binds);
    else
        ops[0] = a->bind;
    unsigned n = 0;
    for (uint32_t i = 0; !rc && i < a->num_binds; i++) {
        struct drm_xe_vm_bind_op *op = &ops[i];
        *summary |= (1u << (op->op & 7u)) | ((op->flags & 0xffu) << 8);
        /*
         * ANV marks the VMAs of ANV_BO_ALLOC_CAPTURE objects (batch, workaround, shader heap, ...) DUMPABLE, so
         * that a devcoredump would include them. 6.14 and E-D2-BINDFLAGS (A-K2-2) accept it, and so does the fake.
         */
        if (op->flags & DRM_XE_VM_BIND_FLAG_DUMPABLE)
            xs_feature(F_BIND_DUMPABLE);
        if (op->op == DRM_XE_VM_BIND_OP_UNMAP_ALL)
            xs_feature(F_UNMAP_ALL);
        if (op->op == DRM_XE_VM_BIND_OP_MAP_USERPTR) {
            if (op->flags & DRM_XE_VM_BIND_FLAG_READONLY) {
                xs_feature(F_USERPTR_RO);
            } else if (!xs_userptr_writable_ok(op->userptr, op->range)) {
                xs_feature(F_USERPTR_EPERM);
                rc = EPERM;
                break;
            }
        }
        /* strict: the fake's vm_bind_ioctl_check_args and D2 edits judge every op exactly as ANV issued it */
        if (op->op != DRM_XE_VM_BIND_OP_UNMAP_ALL || xs.strict_bind_flags) {
            if (xs.strict_bind_flags)
                xs_feature(F_BIND_STRICT);
            if (n == XS_MAX_BINDS)
                rc = ENOBUFS;
            else
                out[n++] = *op;
            continue;
        }
        /* vm_bind_ioctl_check_args for UNMAP_ALL, then the object lookup */
        if (!op->obj || op->addr || op->range || (op->flags & DRM_XE_VM_BIND_FLAG_NULL)) {
            rc = EINVAL;
            break;
        }
        if (!xs_bo_find(f, op->obj)) {
            rc = ENOENT;
            break;
        }
        for (const struct xs_range *b = vm->ranges; b; b = b->next) {
            if (b->handle != op->obj)
                continue;
            if (n == XS_MAX_BINDS) {
                rc = ENOBUFS;
                break;
            }
            out[n++] = (struct drm_xe_vm_bind_op){.addr = b->addr, .range = b->range, .op = DRM_XE_VM_BIND_OP_UNMAP,
                                                  .pat_index = op->pat_index};
            xs_feature(F_UNMAP_ALL_RANGES);
        }
    }
    /* the fake takes at most 16 ops per call and has no bind queues or timeline syncs: forward without them */
    for (unsigned done = 0; !rc && done < n;) {
        unsigned chunk = n - done < XS_FAKE_BINDS ? n - done : XS_FAKE_BINDS;
        struct drm_xe_vm_bind fa = {.vm_id = a->vm_id, .num_binds = chunk};
        if (chunk == 1)
            fa.bind = out[done];
        else
            fa.vector_of_binds = (uint64_t)(uintptr_t)&out[done];
        if (done)
            xs_feature(F_BIND_SPLIT_CALLS);
        rc = fake_xe_ioctl(f->x, DRM_IOCTL_XE_VM_BIND, &fa);
        for (unsigned k = 0; !rc && k < chunk; k++) {
            xs_ranges_apply(vm, &out[done + k]);
            if (out[done + k].op == DRM_XE_VM_BIND_OP_MAP_USERPTR)
                xs_feature(F_USERPTR_MAP); /* #461: actual accepted binds, not descriptor intent. */
            xs_bind_count(f, &out[done + k]);
        }
        done += chunk;
    }
    free(ops);
    free(out);
    if (rc) {
        free(j);
        return rc;
    }
    xs_submit(f, j);
    return 0;
}

/* ---- exec queues and exec ----------------------------------------------------------------------------------- */

static int xs_engine_known(const struct xe_shim_file *f, const struct drm_xe_engine_class_instance *eci);

static int xs_queue_ext(struct xe_shim_file *f, uint64_t ext_ptr)
{
    (void)f;
    for (int n = 0; ext_ptr; n++) {
        if (n >= 16)
            return E2BIG;
        struct drm_xe_ext_set_property ext;
        int rc = xs_copyin(&ext, ext_ptr, sizeof(ext));
        if (rc)
            return rc;
        if (ext.base.pad || ext.base.name != DRM_XE_EXEC_QUEUE_EXTENSION_SET_PROPERTY)
            return EINVAL;
        if (ext.pad || (ext.property != DRM_XE_EXEC_QUEUE_SET_PROPERTY_PRIORITY &&
                        ext.property != DRM_XE_EXEC_QUEUE_SET_PROPERTY_TIMESLICE))
            return EINVAL;
        if (ext.property == DRM_XE_EXEC_QUEUE_SET_PROPERTY_PRIORITY) {
            if (ext.value > 2)          /* XE_EXEC_QUEUE_PRIORITY_HIGH */
                return EINVAL;
            xs_feature(F_QUEUE_EXT_PRIORITY);
        } else {
            xs_feature(F_QUEUE_EXT_TIMESLICE);
        }
        ext_ptr = ext.base.next_extension;
    }
    return 0;
}

static int xs_exec_queue_create(struct xe_shim_file *f, void *arg)
{
    struct drm_xe_exec_queue_create *c = arg;
    if (c->flags || c->reserved[0] || c->reserved[1])
        return EINVAL;
    uint32_t len = (uint32_t)c->width * c->num_placements;
    if (!len || len > XS_MAX_INSTANCE)
        return EINVAL;
    struct drm_xe_engine_class_instance eci[16];
    int rc = xs_copyin(eci, c->instances, sizeof(eci[0]) * len);
    if (rc)
        return rc;
    if (eci[0].gt_id >= 2)
        return EINVAL;
    if (eci[0].engine_class == DRM_XE_ENGINE_CLASS_VM_BIND) {
        if (c->width != 1 || c->num_placements != 1 || eci[0].engine_instance != 0)
            return EINVAL;
        if (!xs_vm_find(f, c->vm_id))
            return ENOENT;
        struct xs_queue *q = calloc(1, sizeof(*q));
        if (!q)
            return ENOMEM;
        q->id = f->next_bind_queue++;
        q->bind = 1;
        q->engine_class = DRM_XE_ENGINE_CLASS_VM_BIND;
        q->next = f->queues;
        f->queues = q;
        c->exec_queue_id = q->id;
        xs_feature(F_BIND_QUEUE_CREATE);
        return 0;
    }
    rc = xs_queue_ext(f, c->extensions);
    if (rc)
        return rc;
    for (uint32_t i = 1; i < len; i++)
        if (eci[i].engine_class != eci[0].engine_class || eci[i].gt_id != eci[0].gt_id)
            return EINVAL;
    /* 6.14 calc_validate_logical_mask: every placement names an engine the query listed (logical instances), and
     * the instances of slot i are those of slot i-1 shifted by one (parallel submission is logically contiguous) */
    uint32_t prev = 0;
    for (uint32_t i = 0; i < c->width; i++) {
        uint32_t cur = 0;
        for (uint32_t j = 0; j < c->num_placements; j++) {
            const struct drm_xe_engine_class_instance *e = &eci[j * c->width + i];
            if ((f->engines && !xs_engine_known(f, e)) || e->engine_instance >= 32)
                return EINVAL;
            cur |= 1u << e->engine_instance;
        }
        if (i && cur != prev << 1)
            return EINVAL;
        prev = cur;
    }
    /* The fake runs one LRC: a parallel queue (width > 1) is created there on its first slot's engine; its jobs
     * carry width batch addresses (xs_exec). */
    if (c->width > 1)
        xs_feature(F_QUEUE_PARALLEL);
    else if (c->num_placements > 1)
        xs_feature(F_QUEUE_VIRTUAL_REDUCED);
    struct drm_xe_exec_queue_create fc = *c;
    fc.extensions = 0;
    fc.width = 1;
    fc.num_placements = 1;
    fc.instances = (uint64_t)(uintptr_t)&eci[0];
    rc = fake_xe_ioctl(f->x, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, &fc);
    if (rc)
        return rc;
    struct xs_queue *q = calloc(1, sizeof(*q));
    if (!q)
        return ENOMEM;
    q->id = fc.exec_queue_id;
    q->engine_class = eci[0].engine_class;
    q->width = c->width;
    q->next = f->queues;
    f->queues = q;
    c->exec_queue_id = q->id;
    xs_feature(F_QUEUE_CREATE);
    return 0;
}

static int xs_exec_queue_destroy(struct xe_shim_file *f, void *arg)
{
    struct drm_xe_exec_queue_destroy *d = arg;
    if (d->pad || d->reserved[0] || d->reserved[1])
        return EINVAL;
    for (struct xs_queue **p = &f->queues; *p; p = &(*p)->next) {
        struct xs_queue *q = *p;
        if (q->id != d->exec_queue_id)
            continue;
        if (!q->bind) {
            int rc = fake_xe_ioctl(f->x, DRM_IOCTL_XE_EXEC_QUEUE_DESTROY, d);
            if (rc)
                return rc;
            xs_feature(F_QUEUE_DESTROY);
        }
        *p = q->next;
        free(q);
        return 0;
    }
    return ENOENT;
}

static int xs_exec_queue_get_property(struct xe_shim_file *f, void *arg)
{
    struct drm_xe_exec_queue_get_property *g = arg;
    if (g->reserved[0] || g->reserved[1] || g->property != DRM_XE_EXEC_QUEUE_GET_PROPERTY_BAN)
        return EINVAL;
    const struct xs_queue *q = xs_queue_find(f, g->exec_queue_id);
    if (!q)
        return ENOENT;
    g->value = q->banned || xs_fake_stat(f->x, "wedged") ? 1 : 0;
    xs_feature(F_QUEUE_GET_BAN);
    return 0;
}

/* Runs one batch on the fake and waits (in the fake's virtual time) until it ends or its job times out. */
static int xs_exec_on_fake(struct xe_shim_file *f, const struct xs_queue *q, const struct xs_vm *vm, uint64_t addr)
{
    struct drm_xe_sync sync = {.type = DRM_XE_SYNC_TYPE_SYNCOBJ, .flags = DRM_XE_SYNC_FLAG_SIGNAL,
                               .handle = f->fake_probe_sync};
    struct drm_xe_exec e = {.exec_queue_id = q->id, .num_syncs = 1, .syncs = (uint64_t)(uintptr_t)&sync,
                            .address = addr, .num_batch_buffer = 1};
    int64_t timeouts = xs_fake_stat(f->x, "job-timeouts");
    int rc = fake_xe_ioctl(f->x, DRM_IOCTL_XE_EXEC, &e);
    if (rc)
        return rc;
    xs_feature(F_EXEC_FAKE);
    struct drm_syncobj_wait w = {.handles = (uint64_t)(uintptr_t)&f->fake_probe_sync, .count_handles = 1,
                                 .timeout_nsec = (int64_t)(fake_xe_now(f->x) + 60000000000ull)};
    rc = fake_xe_ioctl(f->x, DRM_IOCTL_SYNCOBJ_WAIT, &w);
    if (rc)
        return rc;
    struct drm_syncobj_array r = {.handles = (uint64_t)(uintptr_t)&f->fake_probe_sync, .count_handles = 1};
    fake_xe_ioctl(f->x, DRM_IOCTL_SYNCOBJ_RESET, &r);
    if (xs_fake_stat(f->x, "job-timeouts") != timeouts) {
        xs_feature(F_EXEC_FAKE_HANG);
        if (!xs.hung) {
            xs_sample_batch(f, vm, addr, &xs.hang);
            xs.hung = 1;
        }
    }
    return 0;
}

static int xs_exec(struct xe_shim_file *f, void *arg)
{
    struct drm_xe_exec *e = arg;
    if (e->extensions || e->reserved[0] || e->reserved[1] || e->pad[0] || e->pad[1] || e->pad[2])
        return EINVAL;
    struct xs_queue *q = xs_queue_find(f, e->exec_queue_id);
    if (!q || q->bind)
        return q ? EINVAL : ENOENT;
    /* 6.14 xe_exec_ioctl: a job carries one batch per LRC; for a parallel queue address points at width u64s */
    if (e->num_batch_buffer && e->num_batch_buffer != q->width)
        return EINVAL;
    uint64_t addresses[XS_MAX_INSTANCE] = {e->address};
    if (q->width > 1 && e->num_batch_buffer) {
        int crc = xs_copyin(addresses, e->address, sizeof(uint64_t) * q->width);
        if (crc)
            return crc;
    }
    if (q->banned) {
        xs_feature(F_EXEC_BANNED);
        return ECANCELED;
    }
    if (xs_fake_stat(f->x, "wedged"))
        return ECANCELED;
    if (e->num_batch_buffer) {
        /* Linux xe_exec_ioctl: xe_validation_exec_lock fails with -ENOMEM when TT cannot hold the VM's BOs and the
           exec leaves through err_unlock_list, before xe_sched_job_create and before any sync is signalled */
        xs.exec_attempts++;
        if (xs_on_retry && xs.enomem_at && xs.exec_attempts == xs.enomem_at + 1) {
            xs_on_retry();
            xs_on_retry = NULL;
        }
        if (xs.enomem_at && xs.exec_attempts >= xs.enomem_at && xs.exec_attempts < xs.enomem_at + xs.enomem_count) {
            xs_feature(F_EXEC_ENOMEM);
            return ENOMEM;
        }
    }
    struct xs_job *j = calloc(1, sizeof(*j));
    if (!j)
        return ENOMEM;
    int rc = xs_parse_syncs(f, e->syncs, e->num_syncs, 1, j);
    if (rc) {
        free(j);
        return rc;
    }
    if (e->num_batch_buffer) {
        struct xs_vm *vm = NULL;
        for (struct xs_vm *v = f->vms; v; v = v->next)
            vm = v;                     /* ANV uses one VM per device; queues carry it in the fake */
        xs.jobs++;
        if (xs.jobs == xs.ban_at) {
            q->banned = 1;              /* xe TDR: the job's fences still signal, later execs get ECANCELED */
            xs_feature(F_QUEUE_BANNED);
        }
        if (vm && xs.nbatches < XS_BATCH_SAMPLES)
            xs_sample_batch(f, vm, addresses[0], &xs.batches[xs.nbatches++]);
        if (q->width > 1)
            xs_feature(F_EXEC_PARALLEL);
        if (xs.exec_fake) {
            /* the fake has one LRC: a parallel job runs its batches one after another on it */
            for (uint32_t b = 0; !rc && b < q->width; b++)
                rc = vm ? xs_exec_on_fake(f, q, vm, addresses[b]) : EINVAL;
            if (rc) {
                free(j);
                return rc;
            }
        } else {
            xs_feature(F_EXEC_NOEXEC);
        }
    } else {
        xs_feature(F_EXEC_NO_BB);
    }
    xs_submit(f, j);
    return 0;
}

/* ---- DEVICE_QUERY additions ------------------------------------------------------------------------------------- */

static int xs_query_answer(struct drm_xe_device_query *q, const void *data, size_t size)
{
    if (q->size == 0) {
        q->size = (uint32_t)size;
        return 0;
    }
    if (q->size != size)
        return EINVAL;
    return xs_copyout(q->data, data, size);
}

/*
 * LNL placeholder topology in 6.14's layout (xe_query.c query_gt_topology, calc_topo_query_size): per GT, the
 * geometry and compute DSS masks (xe_dss_mask_t, 16 bytes), the L3 bank mask (8 bytes; no_media_l3 applies only
 * from media 30.00) and the EU mask (xe_eu_mask_t, 8 bytes; SIMD16 type on Xe2). GT 0: 8 DSS (0xff), 8 SIMD16 EUs
 * per DSS, 8 L3 banks; GT 1 (media): all zero. These are assumptions, not fuse values.
 */
static size_t xs_topology(uint8_t *buf)
{
    static const struct { uint16_t type; uint32_t bytes; uint8_t gt0; } items[] = {
        {DRM_XE_TOPO_DSS_GEOMETRY, 16, 0xff}, {DRM_XE_TOPO_DSS_COMPUTE, 16, 0xff},
        {DRM_XE_TOPO_L3_BANK, 8, 0xff}, {DRM_XE_TOPO_SIMD16_EU_PER_DSS, 8, 0xff},
    };
    size_t n = 0;
    for (uint16_t gt = 0; gt < 2; gt++) {
        for (size_t i = 0; i < sizeof(items) / sizeof(items[0]); i++) {
            struct drm_xe_query_topology_mask hdr = {.gt_id = gt, .type = items[i].type,
                                                     .num_bytes = items[i].bytes};
            if (gt == 1 && items[i].type == DRM_XE_TOPO_SIMD16_EU_PER_DSS)
                hdr.type = DRM_XE_TOPO_EU_PER_DSS;      /* media GT: no compute EUs, eu_type stays SIMD8 */
            memcpy(buf + n, &hdr, sizeof(hdr));
            n += sizeof(hdr);
            memset(buf + n, 0, items[i].bytes);
            if (gt == 0)
                buf[n] = items[i].gt0;
            n += items[i].bytes;
        }
    }
    return n;
}

static int xs_engine_known(const struct xe_shim_file *f, const struct drm_xe_engine_class_instance *eci)
{
    if (!f->engines)
        return 0;
    for (uint32_t i = 0; i < f->engines->num_engines; i++) {
        const struct drm_xe_engine_class_instance *e = &f->engines->engines[i].instance;
        if (e->engine_class == eci->engine_class && e->engine_instance == eci->engine_instance &&
            e->gt_id == eci->gt_id)
            return 1;
    }
    return 0;
}

static int xs_device_query(struct xe_shim_file *f, void *arg, unsigned *query_id, int *handled)
{
    struct drm_xe_device_query *q = arg;
    *query_id = q->query;
    *handled = 1;
    if (q->extensions || q->reserved[0] || q->reserved[1])
        return EINVAL;
    switch (q->query) {
    case DRM_XE_DEVICE_QUERY_GT_TOPOLOGY: {
        uint8_t buf[256];
        xs_feature(F_QUERY_TOPOLOGY);
        return xs_query_answer(q, buf, xs_topology(buf));
    }
    case DRM_XE_DEVICE_QUERY_ENGINE_CYCLES: {
        struct drm_xe_query_engine_cycles r;
        xs_feature(F_QUERY_ENGINE_CYCLES);
        if (q->size == 0) {
            q->size = sizeof(r);
            return 0;
        }
        if (q->size != sizeof(r))
            return EINVAL;
        int rc = xs_copyin(&r, q->data, sizeof(r));
        if (rc)
            return rc;
        /* __clock_id_to_func takes Linux clock ids: REALTIME 0, MONOTONIC 1, MONOTONIC_RAW 4, BOOTTIME 7, TAI 11 */
        if (xs.nclockids < 8)
            xs.clockids[xs.nclockids++] = r.clockid;
        int64_t cpu;
        switch (r.clockid) {
        case 0: case 11: cpu = xs_clock(CLOCK_REALTIME); break;
        case 1: case 4: cpu = xs_kernel_now(); break;                                   /* NullMoth ktime_get */
        case 7: cpu = (int64_t)clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW); break;        /* includes sleep */
        default:
            xs_feature(F_QUERY_ENGINE_CYCLES_BADCLOCK);
            return EINVAL;
        }
        if (r.eci.engine_class > DRM_XE_ENGINE_CLASS_COMPUTE || !xs_engine_known(f, &r.eci))
            return EINVAL;
        r.width = 64;                   /* GRAPHICS_VER >= 20 */
        r.cpu_timestamp = (uint64_t)cpu;
        r.cpu_delta = 1000;
        r.engine_cycles = (uint64_t)cpu / 625u * 12u;    /* 19.2 MHz reference clock, as the fake's GT list */
        return xs_copyout(q->data, &r, sizeof(r));
    }
    case DRM_XE_DEVICE_QUERY_UC_FW_VERSION: {
        struct drm_xe_query_uc_fw_version r;
        if (q->size == 0) {
            q->size = sizeof(r);
            return 0;
        }
        if (q->size != sizeof(r))
            return EINVAL;
        int rc = xs_copyin(&r, q->data, sizeof(r));
        if (rc)
            return rc;
        if (r.pad || r.pad2 || r.reserved)
            return EINVAL;
        if (r.uc_type == XE_QUERY_UC_TYPE_GUC_SUBMISSION) {
            /* GuC submission interface version: placeholder at the minimum ANV accepts (1.1.3) */
            xs_feature(F_QUERY_UC_GUC);
            r.branch_ver = 0;
            r.major_ver = 1;
            r.minor_ver = 1;
            r.patch_ver = 3;
            return xs_copyout(q->data, &r, sizeof(r));
        }
        if (r.uc_type == XE_QUERY_UC_TYPE_HUC) {
            xs_feature(F_QUERY_UC_HUC);
            /* D1 loads no HuC, so huc->fw.status is not RUNNING. BSXE_XE_SHIM_HUC=M.m.p answers as an authenticated
               HuC of that version would (#112 K1: Lunar Lake's 9.4.13), which is what ANV's has_huc asks */
            const char *huc = getenv("BSXE_XE_SHIM_HUC");
            unsigned maj, min, pat;
            if (!huc || sscanf(huc, "%u.%u.%u", &maj, &min, &pat) != 3)
                return ENODEV;
            r.branch_ver = 0;
            r.major_ver = maj;
            r.minor_ver = min;
            r.patch_ver = pat;
            return xs_copyout(q->data, &r, sizeof(r));
        }
        return EINVAL;
    }
    case DRM_XE_DEVICE_QUERY_OA_UNITS: {
        struct drm_xe_query_oa_units r = {0};
        xs_feature(F_QUERY_OA_UNITS);
        return xs_query_answer(q, &r, sizeof(r));     /* OA not initialised: no units */
    }
    default:
        *handled = 0;
        return fake_xe_ioctl(f->x, DRM_IOCTL_XE_DEVICE_QUERY, arg);
    }
}

/* ---- dispatch -------------------------------------------------------------------------------------------------- */

static int xs_fake(struct xe_shim_file *f, unsigned long cmd, void *arg)
{
    return fake_xe_ioctl(f->x, cmd, arg);
}

/*
 * drm_ioctl's size rule, as the kext admits it (UapiFilter::match): a word with a DRM row's group, number and
 * direction but another size up to 4096 runs as that row on an argument zero-extended to the row's size, and the
 * caller's size is copied back (only on success: XNU's ioctl(2) copies out only then). The port's own words
 * (GET_PCIINFO, the 'N' group) compare exactly and are not listed.
 */
static const unsigned long xs_drm_rows[] = {
    DRM_IOCTL_VERSION, DRM_IOCTL_GET_CAP, DRM_IOCTL_SET_CLIENT_CAP, DRM_IOCTL_GEM_CLOSE, DRM_IOCTL_SYNCOBJ_CREATE,
    DRM_IOCTL_SYNCOBJ_DESTROY, DRM_IOCTL_SYNCOBJ_RESET, DRM_IOCTL_SYNCOBJ_SIGNAL, DRM_IOCTL_SYNCOBJ_QUERY,
    DRM_IOCTL_SYNCOBJ_TRANSFER, DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, DRM_IOCTL_SYNCOBJ_WAIT,
    DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, DRM_IOCTL_XE_WAIT_USER_FENCE, DRM_IOCTL_PRIME_HANDLE_TO_FD,
    DRM_IOCTL_PRIME_FD_TO_HANDLE, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE,
    DRM_IOCTL_SYNCOBJ_EVENTFD, DRM_IOCTL_XE_DEVICE_QUERY, DRM_IOCTL_XE_GEM_CREATE, DRM_IOCTL_XE_GEM_MMAP_OFFSET,
    DRM_IOCTL_XE_VM_CREATE, DRM_IOCTL_XE_VM_DESTROY, DRM_IOCTL_XE_VM_BIND, DRM_IOCTL_XE_EXEC_QUEUE_CREATE,
    DRM_IOCTL_XE_EXEC_QUEUE_DESTROY, DRM_IOCTL_XE_EXEC_QUEUE_GET_PROPERTY, DRM_IOCTL_XE_EXEC,
    DRM_IOCTL_XE_OBSERVATION,
};

static unsigned long xs_drm_row(unsigned long cmd)
{
    if (IOCGROUP(cmd) != 'd' || IOCPARM_LEN(cmd) > 4096)
        return 0;
    for (size_t i = 0; i < sizeof(xs_drm_rows) / sizeof(xs_drm_rows[0]); i++) {
        unsigned long w = xs_drm_rows[i];
        if (w != cmd && (w & 0xffff) == (cmd & 0xffff) && (w & IOC_DIRMASK) == (cmd & IOC_DIRMASK))
            return w;
    }
    return 0;
}

static int xs_ioctl(struct xe_shim_file *f, unsigned long cmd, void *arg);

int xe_shim_ioctl(struct xe_shim_file *f, unsigned long cmd, void *arg)
{
    unsigned long row = xs_drm_row(cmd);
    if (!row)
        return xs_ioctl(f, cmd, arg);
    size_t usize = IOCPARM_LEN(cmd);
    if (usize && !arg)
        return EFAULT;
    _Alignas(16) uint8_t k[4096];
    memset(k, 0, sizeof(k));
    if ((cmd & IOC_IN) && usize)
        memcpy(k, arg, usize);
    int rc = xs_ioctl(f, row, k);
    pthread_mutex_lock(&xs.lock);
    xs_feature(F_IOCTL_SIZE_VARIANT);
    pthread_mutex_unlock(&xs.lock);
    if (!rc && (cmd & IOC_OUT) && usize)
        memcpy(arg, k, usize);
    return rc;
}

static int xs_ioctl(struct xe_shim_file *f, unsigned long cmd, void *arg)
{
    pthread_mutex_lock(&xs.lock);
    int rc;
    unsigned extra = 0;
    enum xs_route route = XS_ADAPTED;
    switch (cmd) {
    case DRM_IOCTL_SYNCOBJ_CREATE: case DRM_IOCTL_SYNCOBJ_DESTROY: case DRM_IOCTL_SYNCOBJ_WAIT:
    case DRM_IOCTL_SYNCOBJ_RESET: case DRM_IOCTL_SYNCOBJ_SIGNAL: case DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT:
    case DRM_IOCTL_SYNCOBJ_QUERY: case DRM_IOCTL_SYNCOBJ_TRANSFER: case DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL:
        route = XS_SHIM;
        rc = xs_syncobj_ioctl(f, cmd, arg);
        break;
    case DRM_IOCTL_XE_DEVICE_QUERY: {
        int handled;
        rc = xs_device_query(f, arg, &extra, &handled);
        route = handled ? XS_SHIM : XS_FAKE;
        break;
    }
    case DRM_IOCTL_XE_VM_BIND:
        rc = xs_vm_bind(f, arg, &extra);
        break;
    case DRM_IOCTL_XE_EXEC_QUEUE_CREATE:
        rc = xs_exec_queue_create(f, arg);
        break;
    case DRM_IOCTL_XE_EXEC_QUEUE_DESTROY:
        rc = xs_exec_queue_destroy(f, arg);
        break;
    case DRM_IOCTL_XE_EXEC_QUEUE_GET_PROPERTY:
        route = XS_SHIM;
        rc = xs_exec_queue_get_property(f, arg);
        break;
    case DRM_IOCTL_XE_EXEC:
        extra = ((struct drm_xe_exec *)arg)->num_batch_buffer;
        rc = xs_exec(f, arg);
        break;
    case DRM_IOCTL_XE_GEM_CREATE: {
        route = XS_FAKE;
        rc = xs_fake(f, cmd, arg);
        const struct drm_xe_gem_create *c = arg;
        struct xs_bo *bo = rc ? NULL : calloc(1, sizeof(*bo));
        if (bo) {
            bo->handle = c->handle;
            bo->size = c->size;
            bo->caching = c->cpu_caching;
            bo->next = f->bos;
            f->bos = bo;
        }
        break;
    }
    case DRM_IOCTL_GEM_CLOSE: {
        route = XS_FAKE;
        rc = xs_fake(f, cmd, arg);
        uint32_t handle = ((const struct drm_gem_close *)arg)->handle;
        for (struct xs_bo **p = &f->bos; !rc && *p; p = &(*p)->next) {
            if ((*p)->handle == handle) {
                struct xs_bo *bo = *p;
                *p = bo->next;
                free(bo);
                break;
            }
        }
        break;
    }
    case DRM_IOCTL_XE_GEM_MMAP_OFFSET: {
        route = XS_FAKE;
        rc = xs_fake(f, cmd, arg);
        const struct drm_xe_gem_mmap_offset *m = arg;
        struct xs_bo *bo = rc ? NULL : xs_bo_find(f, m->handle);
        if (bo)
            bo->mmap_offset = m->offset;
        break;
    }
    case NMX_DRM_IOCTL_MMAP: {
        route = XS_FAKE;
        rc = xs_fake(f, cmd, arg);
        const struct nmx_drm_mmap *m = arg;
        for (struct xs_bo *bo = f->bos; !rc && bo; bo = bo->next)
            if (bo->mmap_offset == m->offset)
                bo->cpu = (uint8_t *)(uintptr_t)m->addr;      /* the fake returns its backing store */
        break;
    }
    case DRM_IOCTL_XE_VM_CREATE: {
        route = XS_FAKE;
        rc = xs_fake(f, cmd, arg);
        struct xs_vm *vm = rc ? NULL : calloc(1, sizeof(*vm));
        if (vm) {
            vm->id = ((const struct drm_xe_vm_create *)arg)->vm_id;
            vm->next = f->vms;
            f->vms = vm;
        }
        break;
    }
    case DRM_IOCTL_XE_VM_DESTROY: {
        route = XS_FAKE;
        rc = xs_fake(f, cmd, arg);
        uint32_t id = ((const struct drm_xe_vm_destroy *)arg)->vm_id;
        for (struct xs_vm **p = &f->vms; !rc && *p; p = &(*p)->next) {
            if ((*p)->id == id) {
                struct xs_vm *vm = *p;
                *p = vm->next;
                xs_ranges_remove(vm, 0, UINT64_MAX);
                free(vm);
                break;
            }
        }
        break;
    }
    default:
        route = XS_FAKE;
        rc = xs_fake(f, cmd, arg);
        break;
    }
    xs_account(f, cmd, route, rc, extra);
    pthread_mutex_unlock(&xs.lock);
    return rc;
}

/* ---- lifetime ----------------------------------------------------------------------------------------------- */

void xe_shim_init(void)
{
    pthread_mutex_lock(&xs.lock);
    if (!xs.inited) {
        const char *mode = getenv("BSXE_XE_SHIM_EXEC");
        if (mode && strcmp(mode, "noexec") != 0 && strcmp(mode, "fake") != 0) {
            fprintf(stderr, "bsxe-xe-shim: BSXE_XE_SHIM_EXEC=%s, expected noexec or fake\n", mode);
            exit(78);
        }
        xs.exec_fake = mode && !strcmp(mode, "fake");
        const char *strict = getenv("BSXE_XE_SHIM_STRICT_BIND_FLAGS");
        xs.strict_bind_flags = strict && !strcmp(strict, "1");
        const char *trace = getenv("BSXE_XE_SHIM_TRACE");
        xs.trace = trace && !strcmp(trace, "1");
        const char *spec = getenv("BSXE_XE_SHIM_FAKE");
        snprintf(xs.fake_spec, sizeof(xs.fake_spec), "%s", spec ? spec : "");
        xs.report_path = getenv("BSXE_XE_SHIM_REPORT");
        const char *ban = getenv("BSXE_XE_SHIM_BAN_AT");
        char *end = NULL;
        xs.ban_at = ban ? strtoll(ban, &end, 10) : 0;
        if (ban && (!*ban || *end || xs.ban_at < 1)) {
            fprintf(stderr, "bsxe-xe-shim: BSXE_XE_SHIM_BAN_AT=%s, expected a batch exec number >= 1\n", ban);
            exit(78);
        }
        const char *enomem = getenv("BSXE_XE_SHIM_ENOMEM_AT");
        end = NULL;
        xs.enomem_at = enomem ? strtoll(enomem, &end, 10) : 0;
        xs.enomem_count = enomem && end && *end == ':' ? strtoll(end + 1, &end, 10) : 1;
        if (enomem && (!*enomem || *end || xs.enomem_at < 1 || xs.enomem_count < 1)) {
            fprintf(stderr, "bsxe-xe-shim: BSXE_XE_SHIM_ENOMEM_AT=%s, expected N or N:K with N, K >= 1\n", enomem);
            exit(78);
        }
        xs.next_file = 1;
        xs.inited = 1;
        atexit(xe_shim_report);
    }
    pthread_mutex_unlock(&xs.lock);
}

int xe_shim_file_open(struct xe_shim_file **out)
{
    struct fake_xe_opts opts;
    char err[128];
    int rc = fake_xe_parse(xs.fake_spec, &opts, err, sizeof(err));
    if (rc) {
        fprintf(stderr, "bsxe-xe-shim: %s\n", err);
        return rc;
    }
    struct xe_shim_file *f = calloc(1, sizeof(*f));
    if (!f)
        return ENOMEM;
    f->x = fake_xe_new(&opts);
    if (!f->x) {
        free(f);
        return ENOMEM;
    }
    rc = fake_xe_open(f->x);
    pthread_mutex_lock(&xs.lock);
    if (rc) {
        xs.open_refused++;
        pthread_mutex_unlock(&xs.lock);
        fake_xe_free(f->x);
        free(f);
        return rc;
    }
    f->id = xs.next_file++;
    xs.files_opened++;
    f->next_sync = 1;
    f->next_bind_queue = XS_BIND_QUEUE_BASE;
    /* the fake's own syncobj used to wait for a batch run on the fake (BSXE_XE_SHIM_EXEC=fake) */
    struct drm_syncobj_create sc = {0};
    if (!fake_xe_ioctl(f->x, DRM_IOCTL_SYNCOBJ_CREATE, &sc))
        f->fake_probe_sync = sc.handle;
    /* the engine list, for ENGINE_CYCLES argument checks */
    struct drm_xe_device_query q = {.query = DRM_XE_DEVICE_QUERY_ENGINES};
    if (!fake_xe_ioctl(f->x, DRM_IOCTL_XE_DEVICE_QUERY, &q) && (f->engines = calloc(1, q.size))) {
        q.data = (uint64_t)(uintptr_t)f->engines;
        if (fake_xe_ioctl(f->x, DRM_IOCTL_XE_DEVICE_QUERY, &q)) {
            free(f->engines);
            f->engines = NULL;
        }
    }
    pthread_mutex_unlock(&xs.lock);
    *out = f;
    return 0;
}

void xe_shim_file_close(struct xe_shim_file *f)
{
    pthread_mutex_lock(&xs.lock);
    /* the fake's counters before the release frees what the file still holds: what ANV left behind */
    if (xs.ncloses < 8) {
        xs.closes[xs.ncloses].file = f->id;
        fake_xe_stats(f->x, &xs.closes[xs.ncloses++].before);
    }
    fake_xe_close(f->x);
    xs.files_closed++;
    fake_xe_free(f->x);
    while (f->syncs) {
        struct xs_sync *s = f->syncs;
        f->syncs = s->next;
        free(s);
    }
    while (f->queues) {
        struct xs_queue *q = f->queues;
        f->queues = q->next;
        free(q);
    }
    while (f->vms) {
        struct xs_vm *vm = f->vms;
        f->vms = vm->next;
        xs_ranges_remove(vm, 0, UINT64_MAX);
        free(vm);
    }
    while (f->bos) {
        struct xs_bo *bo = f->bos;
        f->bos = bo->next;
        free(bo);
    }
    while (f->pending) {
        struct xs_job *j = f->pending;
        f->pending = j->next;
        free(j);
    }
    free(f->engines);
    free(f);
    pthread_mutex_unlock(&xs.lock);
}

int xe_shim_fake_stat(struct xe_shim_file *f, const char *name, long long *out)
{
    struct bsxe_stats s;
    pthread_mutex_lock(&xs.lock);
    fake_xe_stats(f->x, &s);
    pthread_mutex_unlock(&xs.lock);
    for (unsigned i = 0; i < s.count; i++) {
        if (!strcmp(s.items[i].name, name)) {
            *out = s.items[i].value;
            return 0;
        }
    }
    return ENOENT;
}

void xe_shim_note_mmap(unsigned long long offset, unsigned long long length)
{
    (void)length;
    pthread_mutex_lock(&xs.lock);
    xs_feature(F_MMAP_SYSCALL);
    xs.mmap_offset = offset;
    pthread_mutex_unlock(&xs.lock);
}

/* ---- report ------------------------------------------------------------------------------------------------- */

static void xs_json_batch(FILE *o, const struct xs_batch *b)
{
    fprintf(o, "{\"address\": %llu, \"first_unmodelled_dword\": %d, \"dwords\": [", (unsigned long long)b->address,
            b->first_unmodelled);
    for (unsigned i = 0; i < b->dwords; i++)
        fprintf(o, "%s\"0x%08x\"", i ? ", " : "", b->dw[i]);
    fprintf(o, "]}");
}

void xe_shim_report(void)
{
    pthread_mutex_lock(&xs.lock);
    if (!xs.report_path) {
        pthread_mutex_unlock(&xs.lock);
        return;
    }
    FILE *o = fopen(xs.report_path, "w");
    if (!o) {
        pthread_mutex_unlock(&xs.lock);
        return;
    }
    char name[96];
    fprintf(o, "{\n  \"schema\": \"bsxe-xe-shim-report/1\",\n  \"exec_mode\": \"%s\",\n  \"fake_spec\": \"%s\",\n"
               "  \"strict_bind_flags\": %s,\n",
            xs.exec_fake ? "fake" : "noexec", xs.fake_spec, xs.strict_bind_flags ? "true" : "false");
    fprintf(o, "  \"files_opened\": %u, \"files_closed\": %u, \"opens_refused\": %u, \"jobs_with_batch\": %lld,\n"
               "  \"mmap_syscall_last_offset\": %llu, \"ban_at\": %lld,\n"
               "  \"exec_attempts\": %lld, \"enomem_at\": %lld, \"enomem_count\": %lld,\n",
            xs.files_opened, xs.files_closed, xs.open_refused, (long long)xs.jobs, xs.mmap_offset,
            (long long)xs.ban_at, (long long)xs.exec_attempts, (long long)xs.enomem_at, (long long)xs.enomem_count);
    fprintf(o, "  \"commands\": [");
    for (unsigned i = 0; i < xs.ncmds; i++) {
        const struct xs_cmd_stat *s = &xs.cmds[i];
        xs_name(s->cmd, name, sizeof(name));
        fprintf(o, "%s\n    {\"name\": \"%s\", \"cmd\": \"0x%08lx\", \"route\": \"%s\", \"count\": %u, \"errnos\": {",
                i ? "," : "", name, s->cmd, xs_route_names[s->route], s->count);
        for (unsigned k = 0, first = 1; k < 8 && s->errnos[k][1]; k++, first = 0)
            fprintf(o, "%s\"%u\": %u", first ? "" : ", ", s->errnos[k][0], s->errnos[k][1]);
        fprintf(o, "}}");
    }
    fprintf(o, "\n  ],\n  \"features\": {");
    for (unsigned i = 0, first = 1; i < F_COUNT; i++) {
        if (!xs.features[i])
            continue;
        fprintf(o, "%s\"%s\": %u", first ? "" : ", ", xs_feature_names[i], xs.features[i]);
        first = 0;
    }
    fprintf(o, "},\n  \"queries\": {");
    for (unsigned i = 0, first = 1; i < 16; i++) {
        if (!xs.queries[i].count)
            continue;
        fprintf(o, "%s\"%u\": {\"count\": %u, \"errnos\": {", first ? "" : ", ", i, xs.queries[i].count);
        for (unsigned k = 0; k < 4 && xs.queries[i].errnos[k][1]; k++)
            fprintf(o, "%s\"%u\": %u", k ? ", " : "", xs.queries[i].errnos[k][0], xs.queries[i].errnos[k][1]);
        fprintf(o, "}}");
        first = 0;
    }
    fprintf(o, "},\n  \"engine_cycles_clockids\": [");
    for (unsigned i = 0; i < xs.nclockids; i++)
        fprintf(o, "%s%d", i ? ", " : "", xs.clockids[i]);
    fprintf(o, "],\n  \"deadlines\": [");
    for (unsigned i = 0; i < xs.ndeadlines; i++) {
        const struct xs_deadline *d = &xs.deadlines[i];
        xs_name(d->cmd, name, sizeof(name));
        fprintf(o, "%s\n    {\"cmd\": \"%s\", \"timeout_nsec\": %lld, \"ahead_of_monotonic_ns\": %lld, "
                   "\"ahead_of_uptime_raw_ns\": %lld, \"ahead_of_monotonic_raw_ns\": %lld}",
                i ? "," : "", name, (long long)d->timeout_nsec, (long long)d->vs_monotonic,
                (long long)d->vs_uptime_raw, (long long)d->vs_continuous);
    }
    fprintf(o, "\n  ],\n  \"binds_by_pat\": [");
    {
        static const char *const kinds[XS_BIND_KINDS] = {"wb", "wc", "userptr"};
        unsigned listed = 0;
        for (unsigned k = 0; k < XS_BIND_KINDS; k++)
            for (unsigned p = 0; p < XS_PAT_ENTRIES; p++)
                if (xs.binds[k][p].count)
                    fprintf(o, "%s\n    {\"backing\": \"%s\", \"pat\": %u, \"count\": %u, \"largest\": %llu}",
                            listed++ ? "," : "", kinds[k], p, xs.binds[k][p].count,
                            (unsigned long long)xs.binds[k][p].largest);
    }
    fprintf(o, "\n  ],\n  \"batches\": [");
    for (unsigned i = 0; i < xs.nbatches; i++) {
        fprintf(o, "%s\n    ", i ? "," : "");
        xs_json_batch(o, &xs.batches[i]);
    }
    fprintf(o, "\n  ],\n  \"fake_hang\": ");
    if (xs.hung)
        xs_json_batch(o, &xs.hang);
    else
        fprintf(o, "null");
    fprintf(o, ",\n  \"fake_stats_at_close\": [");
    for (unsigned c = 0; c < xs.ncloses; c++) {
        fprintf(o, "%s\n    {\"file\": %u", c ? "," : "", xs.closes[c].file);
        for (unsigned i = 0; i < xs.closes[c].before.count; i++)
            fprintf(o, ", \"%s\": %lld", xs.closes[c].before.items[i].name,
                    (long long)xs.closes[c].before.items[i].value);
        fprintf(o, "}");
    }
    fprintf(o, "\n  ],\n  \"trace_dropped\": %u,\n  \"trace\": [", xs.trace_dropped);
    for (unsigned i = 0; i < xs.ntrace; i++) {
        const struct xs_trace *t = &xs.trace_log[i];
        xs_name(t->cmd, name, sizeof(name));
        fprintf(o, "%s\n    [%u, \"%s\", %u, %d]", i ? "," : "", t->file, name, t->extra, t->rc);
    }
    fprintf(o, "\n  ]\n}\n");
    fclose(o);
    pthread_mutex_unlock(&xs.lock);
}
