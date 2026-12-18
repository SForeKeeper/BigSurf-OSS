/* Host fake of the BigSurfXe render node; the contract and what is modelled are in fake_xe.h. */
#include "fake_xe.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioccom.h>
#include <sys/mman.h>

#include "../include/bsxe_drm_uapi.h"
#include "../include/uapi/drm/drm.h"
#include "../include/uapi/drm/xe_drm.h"

#define FX_ERESTART (-1)              /* XNU's kernel-internal ERESTART: the syscall is re-run, never seen by userspace */
#define FX_NEVER UINT64_MAX
#define FX_PAGE 4096ull
#define FX_VA_LIMIT (1ull << 48)
#define FX_BIND_NS 10000ull           /* a bind completes 10 us after submission */
#define FX_JOB_NS 20000ull            /* a job that ends with MI_BATCH_BUFFER_END completes 20 us after submission */
#define FX_MAX_BATCH_DW 4096u         /* longer than this is a runaway batch, i.e. a hang */
#define FX_PAT_ENTRIES 32u
#define FX_HANG_SYNCS 4u
#define FX_DEVICE_ID 0x64a0u
#define FX_REVISION 0x04u

/* Xe2 PAT coherency (xe_pat.c xe2_pat_table): 0 reserved, 1 XE_COH_NONE, 2 XE_COH_AT_LEAST_1WAY. */
static const uint8_t fx_xe2_coh[FX_PAT_ENTRIES] = {
    1, 2, 2, 1, 2, 2, 1, 2, 1, 1, 1, 1, 1, 1, 1, 1,
    0, 0, 0, 0, 1, 1, 2, 2, 1, 1, 2, 2, 1, 1, 2, 2,
};

struct fbo {
    struct fbo *next;
    uint32_t handle;
    int handle_open;
    unsigned refs;
    uint64_t size;
    uint16_t caching;
    uint8_t *mem;
    uint64_t offset;
};

struct fbind {
    struct fbind *next;
    uint64_t addr, range, obj_offset;
    struct fbo *bo;     /* NULL for a NULL binding (reads 0, writes dropped) */
    int readonly;
};

struct fvm {
    struct fvm *next;
    uint32_t id;
    int open;
    unsigned refs;
    struct fbind *binds;
};

struct fsyncobj {
    struct fsyncobj *next;
    uint32_t handle;
    int has_fence;
    uint64_t signal_at;
};

struct fhang {
    int active;
    uint64_t at;
    unsigned nsync, nufence;
    uint32_t syncobjs[FX_HANG_SYNCS];
    uint64_t ufence_addr[FX_HANG_SYNCS], ufence_value[FX_HANG_SYNCS];
};

struct fqueue {
    struct fqueue *next;
    uint32_t id;
    struct fvm *vm;
    struct drm_xe_engine_class_instance eci;
    struct fhang hang;
};

struct fmap {
    struct fmap *next;
    uint64_t addr, size;
    struct fbo *bo;
};

struct fevent {     /* a user-fence write at a future time */
    struct fevent *next;
    uint64_t at, addr, value;
    struct fvm *vm;     /* EXEC: addr is a GPU VA in this VM (the ring's store); NULL: a CPU pointer (VM_BIND) */
};

struct fake_xe {
    struct fake_xe_opts o;
    int opened, closed, wedged;
    uint64_t now;
    unsigned allocs, copies, waits, stores;
    uint32_t next_handle, next_vm, next_queue, next_syncobj;
    uint64_t bo_bytes;
    struct fbo *bos;
    struct fvm *vms;
    struct fqueue *queues;
    struct fsyncobj *syncobjs;
    struct fmap *maps;
    struct fevent *events;
    int64_t opens_total, ioctls, ioctl_refused, ioctl_etime, ioctl_restart, umaps_total;
    int64_t bo_live, vm_live, execq_live, syncobj_live, umaps_live, umap_bytes_live;
    int64_t jobs_submitted, jobs_done, job_timeouts;
    /* teardown-lag-ms: objects of a destroyed VM (xe's page-table BO and kernel exec queue) still counted */
    int64_t lag_bo, lag_execq;
    uint64_t lag_until;
};

/* ---- options ---------------------------------------------------------------------------------------------------- */

/* xe's engine query reports logical instances (xe_query.c:212, hwe->logical_instance), so LNL's vcs0 and vcs2 are
 * VIDEO_DECODE 0 and 1. */
static const struct fake_xe_engine fx_lnl_engines[] = {
    {DRM_XE_ENGINE_CLASS_RENDER, 0, 0},       {DRM_XE_ENGINE_CLASS_COPY, 0, 0},
    {DRM_XE_ENGINE_CLASS_COMPUTE, 0, 0},      {DRM_XE_ENGINE_CLASS_VIDEO_DECODE, 0, 1},
    {DRM_XE_ENGINE_CLASS_VIDEO_DECODE, 1, 1}, {DRM_XE_ENGINE_CLASS_VIDEO_ENHANCE, 0, 1},
};

static int fx_parse_engine(const char *text, size_t len, struct fake_xe_engine *out)
{
    static const struct { const char *name; uint16_t cls; uint16_t gt; } classes[] = {
        {"vecs", DRM_XE_ENGINE_CLASS_VIDEO_ENHANCE, 1}, {"rcs", DRM_XE_ENGINE_CLASS_RENDER, 0},
        {"bcs", DRM_XE_ENGINE_CLASS_COPY, 0},           {"vcs", DRM_XE_ENGINE_CLASS_VIDEO_DECODE, 1},
        {"ccs", DRM_XE_ENGINE_CLASS_COMPUTE, 0},
    };
    for (size_t i = 0; i < sizeof(classes) / sizeof(classes[0]); i++) {
        size_t n = strlen(classes[i].name);
        if (len <= n || len > n + 2 || strncmp(text, classes[i].name, n) != 0)
            continue;
        unsigned inst = 0;
        for (size_t k = n; k < len; k++) {
            if (text[k] < '0' || text[k] > '9')
                return EINVAL;
            inst = inst * 10u + (unsigned)(text[k] - '0');
        }
        out->engine_class = classes[i].cls;
        out->engine_instance = (uint16_t)inst;
        out->gt_id = classes[i].gt;
        return 0;
    }
    return EINVAL;
}

static int fx_number(const char *value, uint64_t max, uint64_t *out)
{
    if (!value || !*value)
        return EINVAL;
    uint64_t v = 0;
    for (const char *p = value; *p; p++) {
        if (*p < '0' || *p > '9' || v > (max - (uint64_t)(*p - '0')) / 10u)
            return EINVAL;
        v = v * 10u + (uint64_t)(*p - '0');
    }
    *out = v;
    return 0;
}

int fake_xe_parse(const char *spec, struct fake_xe_opts *o, char *err, size_t errlen)
{
    memset(o, 0, sizeof(*o));
    o->job_timeout_ns = 5000000000ull;      /* xe's default job timeout (5 s per engine class) */
    o->restart_ns = 60000000ull;
    o->mem_bytes = 4096ull << 20;
    o->engine_count = sizeof(fx_lnl_engines) / sizeof(fx_lnl_engines[0]);
    memcpy(o->engines, fx_lnl_engines, sizeof(fx_lnl_engines));
    if (!spec)
        return 0;
    char buf[512];
    if (strlen(spec) >= sizeof(buf)) {
        snprintf(err, errlen, "fake spec too long");
        return EINVAL;
    }
    strcpy(buf, spec);
    for (char *save = NULL, *item = strtok_r(buf, ",", &save); item; item = strtok_r(NULL, ",", &save)) {
        char *value = strchr(item, '=');
        if (value)
            *value++ = '\0';
        uint64_t v = 0;
        int rc = 0;
        if (!strcmp(item, "caller32") && !value) {
            o->caller32 = 1;
        } else if (!strcmp(item, "root") && !value) {
            o->root = 1;
        } else if (!strcmp(item, "enomem-at") || !strcmp(item, "efault-at") || !strcmp(item, "etime-at") ||
                   !strcmp(item, "erestart-at") || !strcmp(item, "corrupt-at")) {
            rc = fx_number(value, 1000000u, &v);
            if (!rc && v == 0)
                rc = EINVAL;
            unsigned *slot = !strcmp(item, "enomem-at") ? &o->enomem_at
                           : !strcmp(item, "efault-at") ? &o->efault_at
                           : !strcmp(item, "etime-at") ? &o->etime_at
                           : !strcmp(item, "erestart-at") ? &o->erestart_at : &o->corrupt_at;
            *slot = (unsigned)v;
        } else if (!strcmp(item, "tick-ns")) {
            rc = fx_number(value, 1000000000000ull, &o->tick_ns);
        } else if (!strcmp(item, "job-timeout-ms") || !strcmp(item, "restart-ms")) {
            rc = fx_number(value, 3600000u, &v);
            if (!rc && v == 0)
                rc = EINVAL;
            *(item[0] == 'j' ? &o->job_timeout_ns : &o->restart_ns) = v * 1000000ull;
        } else if (!strcmp(item, "teardown-lag-ms")) {
            rc = fx_number(value, 3600000u, &v);
            o->teardown_lag_ns = v * 1000000ull;
        } else if (!strcmp(item, "mem-mib")) {
            rc = fx_number(value, 65536u, &v);
            o->mem_bytes = v << 20;
        } else if (!strcmp(item, "engines") && value) {
            o->engine_count = 0;
            for (const char *p = value; *p;) {
                size_t len = strcspn(p, "+");
                if (o->engine_count == FAKE_XE_MAX_ENGINES ||
                    fx_parse_engine(p, len, &o->engines[o->engine_count]) != 0) {
                    rc = EINVAL;
                    break;
                }
                o->engine_count++;
                p += len;
                if (*p == '+')
                    p++;
            }
        } else {
            rc = EINVAL;
        }
        if (rc) {
            snprintf(err, errlen, "bad fake option '%s'", item);
            return EINVAL;
        }
    }
    return 0;
}

/* ---- lifetime ---------------------------------------------------------------------------------------------------- */

struct fake_xe *fake_xe_new(const struct fake_xe_opts *opts)
{
    struct fake_xe *x = calloc(1, sizeof(*x));
    if (!x)
        return NULL;
    x->o = *opts;
    x->now = 1000000000000ull;      /* uptime 1000 s, so a deadline of 0 is in the past */
    x->next_handle = x->next_vm = x->next_queue = x->next_syncobj = 1;
    return x;
}

int fake_xe_open(struct fake_xe *x)
{
    if (x->o.caller32)
        return EINVAL;              /* §2.1: proc_is64bit false */
    if (x->opened || x->closed)
        return EBUSY;
    x->opened = 1;
    x->opens_total++;
    return 0;
}

uint64_t fake_xe_now(const struct fake_xe *x)
{
    return x->now;
}

/* ---- allocation and user copies (fault injection points) ------------------------------------------------------- */

static void *fx_alloc(struct fake_xe *x, size_t n)
{
    x->allocs++;
    if (x->o.enomem_at && x->allocs == x->o.enomem_at)
        return NULL;
    return calloc(1, n);
}

static int fx_copyin(struct fake_xe *x, void *dst, uint64_t uptr, size_t n)
{
    x->copies++;
    if ((x->o.efault_at && x->copies == x->o.efault_at) || (!uptr && n))
        return EFAULT;
    if (n)
        memcpy(dst, (const void *)(uintptr_t)uptr, n);
    return 0;
}

static int fx_copyout(struct fake_xe *x, uint64_t uptr, const void *src, size_t n)
{
    x->copies++;
    if ((x->o.efault_at && x->copies == x->o.efault_at) || (!uptr && n))
        return EFAULT;
    if (n)
        memcpy((void *)(uintptr_t)uptr, src, n);
    return 0;
}

/* ---- objects ----------------------------------------------------------------------------------------------------- */

static struct fbo *fx_bo(struct fake_xe *x, uint32_t handle)
{
    for (struct fbo *b = x->bos; b; b = b->next)
        if (b->handle_open && b->handle == handle)
            return b;
    return NULL;
}

static void fx_bo_unref(struct fake_xe *x, struct fbo *bo)
{
    if (--bo->refs)
        return;
    for (struct fbo **p = &x->bos; *p; p = &(*p)->next) {
        if (*p == bo) {
            *p = bo->next;
            break;
        }
    }
    munmap(bo->mem, (size_t)bo->size);
    x->bo_bytes -= bo->size;
    x->bo_live--;
    free(bo);
}

static void fx_bind_free(struct fake_xe *x, struct fbind *b)
{
    if (b->bo)
        fx_bo_unref(x, b->bo);
    free(b);
}

static struct fvm *fx_vm(struct fake_xe *x, uint32_t id)
{
    for (struct fvm *v = x->vms; v; v = v->next)
        if (v->open && v->id == id)
            return v;
    return NULL;
}

static void fx_vm_unref(struct fake_xe *x, struct fvm *vm)
{
    if (--vm->refs)
        return;
    for (struct fvm **p = &x->vms; *p; p = &(*p)->next) {
        if (*p == vm) {
            *p = vm->next;
            break;
        }
    }
    while (vm->binds) {
        struct fbind *b = vm->binds;
        vm->binds = b->next;
        fx_bind_free(x, b);
    }
    for (struct fevent **p = &x->events; *p;) {     /* a pending ring store into this VM has nowhere to go */
        struct fevent *e = *p;
        if (e->vm == vm) {
            *p = e->next;
            free(e);
        } else {
            p = &e->next;
        }
    }
    x->vm_live--;
    free(vm);
}

static struct fqueue *fx_queue(struct fake_xe *x, uint32_t id)
{
    for (struct fqueue *q = x->queues; q; q = q->next)
        if (q->id == id)
            return q;
    return NULL;
}

static struct fsyncobj *fx_syncobj(struct fake_xe *x, uint32_t handle)
{
    for (struct fsyncobj *s = x->syncobjs; s; s = s->next)
        if (s->handle == handle)
            return s;
    return NULL;
}

/* ---- virtual time ------------------------------------------------------------------------------------------------ */

static int fx_gpu_access(struct fvm *vm, uint64_t va, uint32_t *value, int write);

static void fx_write_ufence(uint64_t addr, uint64_t value)
{
    /* xe writes the user fence into the waiting process with copy_to_user from a worker; here the same process */
    memcpy((void *)(uintptr_t)addr, &value, sizeof(value));
}

static void fx_resolve_hang(struct fake_xe *x, struct fqueue *q, int timed_out)
{
    for (unsigned i = 0; i < q->hang.nsync; i++) {
        struct fsyncobj *s = fx_syncobj(x, q->hang.syncobjs[i]);
        if (s)
            s->signal_at = x->now;      /* signalled with an error, which a syncobj wait does not report */
    }
    for (unsigned i = 0; i < q->hang.nufence; i++)
        fx_write_ufence(q->hang.ufence_addr[i], q->hang.ufence_value[i]);
    if (timed_out) {
        x->job_timeouts++;
        x->wedged = 1;                  /* wedged_mode=2, no engine or GT reset */
    }
    memset(&q->hang, 0, sizeof(q->hang));
}

/* The earliest pending event (ufence write or hang deadline) at or before limit, or FX_NEVER. */
static uint64_t fx_next_event(const struct fake_xe *x, uint64_t limit)
{
    uint64_t at = FX_NEVER;
    for (const struct fevent *e = x->events; e; e = e->next)
        if (e->at <= limit && e->at < at)
            at = e->at;
    for (const struct fqueue *q = x->queues; q; q = q->next)
        if (q->hang.active && q->hang.at <= limit && q->hang.at < at)
            at = q->hang.at;
    return at;
}

static void fx_advance_to(struct fake_xe *x, uint64_t t)
{
    for (;;) {
        uint64_t at = fx_next_event(x, t);
        if (at == FX_NEVER)
            break;
        if (at > x->now)
            x->now = at;
        for (struct fevent **p = &x->events; *p;) {
            struct fevent *e = *p;
            if (e->at <= x->now) {
                if (e->vm) {
                    uint32_t lo = (uint32_t)e->value, hi = (uint32_t)(e->value >> 32);
                    (void)fx_gpu_access(e->vm, e->addr, &lo, 1);   /* writable when the job was submitted */
                    (void)fx_gpu_access(e->vm, e->addr + 4, &hi, 1);
                } else {
                    fx_write_ufence(e->addr, e->value);
                }
                *p = e->next;
                free(e);
            } else {
                p = &e->next;
            }
        }
        for (struct fqueue *q = x->queues; q; q = q->next)
            if (q->hang.active && q->hang.at <= x->now)
                fx_resolve_hang(x, q, 1);
    }
    if (t > x->now)
        x->now = t;
}

void fake_xe_advance(struct fake_xe *x, uint64_t ns)
{
    fx_advance_to(x, ns > FX_NEVER - x->now ? FX_NEVER - 1 : x->now + ns);
}

/* ---- syncs (xe_sync_entry_parse subset) -------------------------------------------------------------------------- */

struct fx_syncs {
    unsigned count;
    struct drm_xe_sync s[8];
};

/*
 * xe_sync_entry_parse (xe_sync.c:113-205) per entry, then the callers' num_ufence > 1 rule (xe_exec.c:173,
 * xe_vm.c:3108). extensions is not checked by 6.14; no_ufence is SYNC_PARSE_FLAG_DISALLOW_USER_FENCE (VM_BIND with
 * num_binds == 0). More than 8 syncs is this fake's own limit.
 */
static int fx_parse_syncs(struct fake_xe *x, uint64_t uptr, uint32_t num, int no_ufence, struct fx_syncs *out,
                          uint64_t *ready_at)
{
    if (num > 8)
        return EINVAL;
    out->count = num;
    if (num) {
        int rc = fx_copyin(x, out->s, uptr, sizeof(out->s[0]) * num);
        if (rc)
            return rc;
    }
    unsigned ufences = 0;
    for (unsigned i = 0; i < num; i++) {
        const struct drm_xe_sync *s = &out->s[i];
        if (s->reserved[0] || s->reserved[1] || (s->flags & ~(uint32_t)DRM_XE_SYNC_FLAG_SIGNAL))
            return EINVAL;
        int signal = (s->flags & DRM_XE_SYNC_FLAG_SIGNAL) != 0;
        if (s->type == DRM_XE_SYNC_TYPE_SYNCOBJ) {
            if (s->addr >> 32)
                return EINVAL;          /* upper_32_bits(sync_in.addr) */
            struct fsyncobj *so = fx_syncobj(x, s->handle);
            if (!so)
                return ENOENT;
            if (!signal) {
                if (!so->has_fence)
                    return EINVAL;
                if (so->signal_at != FX_NEVER && so->signal_at > *ready_at)
                    *ready_at = so->signal_at;
                if (so->signal_at == FX_NEVER)
                    *ready_at = FX_NEVER;
            }
        } else if (s->type == DRM_XE_SYNC_TYPE_USER_FENCE) {
            if (no_ufence || !signal)
                return EOPNOTSUPP;
            if (s->addr & 7u)
                return EINVAL;
            ufences++;
        } else if (s->type == DRM_XE_SYNC_TYPE_TIMELINE_SYNCOBJ) {
            return ENOSYS;              /* valid in 6.14, not modelled */
        } else {
            return EINVAL;
        }
    }
    return ufences > 1 ? EINVAL : 0;
}

/* Signals every out-sync at time `at` (FX_NEVER: when the hang on q resolves). Allocations were done by the caller.
 * exec: the call is an EXEC, whose user fence addr is a GPU VA in exec_vm that the job's ring stores to when the job
 * completes (xe_sync.c:191-192 keeps only the address, xe_ring_ops.c:265-270 emits the store after the batch). A job
 * that hangs, or an EXEC without a job (exec_vm NULL), writes nothing. VM_BIND's user fence is a CPU pointer that
 * xe's worker writes once the bind fence signals (xe_sync.c:76-97). */
static void fx_signal_syncs(struct fake_xe *x, const struct fx_syncs *syncs, uint64_t at, struct fqueue *hung,
                            struct fevent **spare, int exec, struct fvm *exec_vm)
{
    for (unsigned i = 0; i < syncs->count; i++) {
        const struct drm_xe_sync *s = &syncs->s[i];
        if (!(s->flags & DRM_XE_SYNC_FLAG_SIGNAL))
            continue;
        if (exec && s->type == DRM_XE_SYNC_TYPE_USER_FENCE && (hung || !exec_vm))
            continue;
        if (s->type == DRM_XE_SYNC_TYPE_SYNCOBJ) {
            struct fsyncobj *so = fx_syncobj(x, s->handle);
            so->has_fence = 1;
            so->signal_at = at;
            if (hung && hung->hang.nsync < FX_HANG_SYNCS)
                hung->hang.syncobjs[hung->hang.nsync++] = s->handle;
        } else if (hung) {
            if (hung->hang.nufence < FX_HANG_SYNCS) {
                hung->hang.ufence_addr[hung->hang.nufence] = s->addr;
                hung->hang.ufence_value[hung->hang.nufence++] = s->timeline_value;
            }
        } else {
            struct fevent *e = *spare;
            *spare = e->next;
            e->next = x->events;
            e->at = at;
            e->addr = s->addr;
            e->value = s->timeline_value;
            e->vm = exec ? exec_vm : NULL;
            x->events = e;
        }
    }
}

/* Allocates one event record per out user fence up front, so the ioctl fails before any state changes. */
static int fx_alloc_events(struct fake_xe *x, const struct fx_syncs *syncs, struct fevent **list)
{
    *list = NULL;
    for (unsigned i = 0; i < syncs->count; i++) {
        if (syncs->s[i].type != DRM_XE_SYNC_TYPE_USER_FENCE)
            continue;
        struct fevent *e = fx_alloc(x, sizeof(*e));
        if (!e) {
            while (*list) {
                struct fevent *n = (*list)->next;
                free(*list);
                *list = n;
            }
            return ENOMEM;
        }
        e->next = *list;
        *list = e;
    }
    return 0;
}

static void fx_free_events(struct fevent *list)
{
    while (list) {
        struct fevent *n = list->next;
        free(list);
        list = n;
    }
}

/* ---- handlers ---------------------------------------------------------------------------------------------------- */

struct fx_call {
    uint64_t interrupt_at;      /* a wait blocking past this returns FX_ERESTART; FX_NEVER for none */
    int force_etime;
};

typedef int (*fx_handler)(struct fake_xe *x, void *arg, const struct fx_call *call);

static int fx_copy_string(struct fake_xe *x, uint64_t uptr, __kernel_size_t *len, const char *value)
{
    size_t n = strlen(value);
    size_t copy = *len < n ? *len : n;
    *len = n;
    return copy ? fx_copyout(x, uptr, value, copy) : 0;
}

static int fx_version(struct fake_xe *x, void *arg, const struct fx_call *call)
{
    (void)call;
    struct drm_version *v = arg;
    v->version_major = 1;
    v->version_minor = 1;
    v->version_patchlevel = 0;
    int rc = fx_copy_string(x, (uint64_t)(uintptr_t)v->name, &v->name_len, "xe");
    if (!rc)
        rc = fx_copy_string(x, (uint64_t)(uintptr_t)v->date, &v->date_len, "0");
    if (!rc)
        rc = fx_copy_string(x, (uint64_t)(uintptr_t)v->desc, &v->desc_len, "Intel Xe2 Graphics");
    return rc;
}

static int fx_get_cap(struct fake_xe *x, void *arg, const struct fx_call *call)
{
    (void)x;
    (void)call;
    struct drm_get_cap *c = arg;
    /* drm_getcap (drm-kmod drm_ioctl.c:244-265): the render-only caps; the KMS caps after them are not modelled */
    c->value = 0;
    switch (c->capability) {
    case 0x6:                           /* DRM_CAP_TIMESTAMP_MONOTONIC */
    case DRM_CAP_SYNCOBJ:
    case 0x14:                          /* DRM_CAP_SYNCOBJ_TIMELINE */
        c->value = 1;
        return 0;
    case 0x5:                           /* DRM_CAP_PRIME: IMPORT | EXPORT, although the gate refuses PRIME_* (rule 5) */
        c->value = 0x3;
        return 0;
    default:
        return EINVAL;
    }
}

static int fx_pciinfo(struct fake_xe *x, void *arg, const struct fx_call *call)
{
    (void)x;
    (void)call;
    struct drm_pciinfo *p = arg;
    memset(p, 0, sizeof(*p));
    p->dev = 2;
    p->vendor_id = 0x8086;
    p->device_id = FX_DEVICE_ID;
    p->subvendor_id = 0x1414;
    p->subdevice_id = 0x0093;
    p->revision_id = FX_REVISION;
    return 0;
}

static int fx_unmodelled(struct fake_xe *x, void *arg, const struct fx_call *call)
{
    (void)x;
    (void)arg;
    (void)call;
    return ENOSYS;
}

static int fx_gem_close(struct fake_xe *x, void *arg, const struct fx_call *call)
{
    (void)call;
    struct drm_gem_close *c = arg;     /* drm_gem_close_ioctl (drm-kmod drm_gem.c:833-845) ignores pad */
    struct fbo *bo = fx_bo(x, c->handle);
    if (!bo)
        return ENOENT;
    bo->handle_open = 0;
    fx_bo_unref(x, bo);
    return 0;
}

static int fx_syncobj_create(struct fake_xe *x, void *arg, const struct fx_call *call)
{
    (void)call;
    struct drm_syncobj_create *c = arg;
    if (c->flags & ~(uint32_t)DRM_SYNCOBJ_CREATE_SIGNALED)
        return EINVAL;
    struct fsyncobj *s = fx_alloc(x, sizeof(*s));
    if (!s)
        return ENOMEM;
    s->handle = x->next_syncobj++;
    s->has_fence = (c->flags & DRM_SYNCOBJ_CREATE_SIGNALED) != 0;
    s->signal_at = 0;
    s->next = x->syncobjs;
    x->syncobjs = s;
    x->syncobj_live++;
    c->handle = s->handle;
    return 0;
}

static void fx_syncobj_free(struct fake_xe *x, struct fsyncobj *s)
{
    for (struct fsyncobj **p = &x->syncobjs; *p; p = &(*p)->next) {
        if (*p == s) {
            *p = s->next;
            break;
        }
    }
    x->syncobj_live--;
    free(s);
}

static int fx_syncobj_destroy(struct fake_xe *x, void *arg, const struct fx_call *call)
{
    (void)call;
    struct drm_syncobj_destroy *d = arg;
    if (d->pad)
        return EINVAL;
    struct fsyncobj *s = fx_syncobj(x, d->handle);
    if (!s)
        return ENOENT;
    fx_syncobj_free(x, s);
    return 0;
}

static int fx_syncobj_array(struct fake_xe *x, const struct drm_syncobj_array *a, int signal)
{
    if (a->pad || a->count_handles == 0 || a->count_handles > 64)
        return EINVAL;
    uint32_t handles[64];
    int rc = fx_copyin(x, handles, a->handles, sizeof(handles[0]) * a->count_handles);
    if (rc)
        return rc;
    for (uint32_t i = 0; i < a->count_handles; i++)
        if (!fx_syncobj(x, handles[i]))
            return ENOENT;
    for (uint32_t i = 0; i < a->count_handles; i++) {
        struct fsyncobj *s = fx_syncobj(x, handles[i]);
        s->has_fence = signal;
        s->signal_at = 0;
    }
    return 0;
}

static int fx_syncobj_reset(struct fake_xe *x, void *arg, const struct fx_call *call)
{
    (void)call;
    return fx_syncobj_array(x, arg, 0);
}

static int fx_syncobj_signal(struct fake_xe *x, void *arg, const struct fx_call *call)
{
    (void)call;
    return fx_syncobj_array(x, arg, 1);
}

/* Common end of a wait whose condition becomes true at `ready` (FX_NEVER: not before something else happens). */
static int fx_wait_until(struct fake_xe *x, uint64_t ready, uint64_t deadline, const struct fx_call *call)
{
    if (call->force_etime) {
        if (deadline != FX_NEVER)
            fx_advance_to(x, deadline);
        return ETIME;
    }
    if (ready <= x->now)
        return 0;
    uint64_t stop = ready < deadline ? ready : deadline;
    uint64_t interrupt = call->interrupt_at;
    if (interrupt != FX_NEVER && stop != FX_NEVER && interrupt >= stop)
        interrupt = x->now + (stop - x->now) / 2;   /* an armed restart always lands before the wait ends */
    if (interrupt < stop) {
        fx_advance_to(x, interrupt);
        return FX_ERESTART;
    }
    if (stop == FX_NEVER)
        return EDEADLK;                 /* an infinite wait nothing can end: the real call would block forever */
    fx_advance_to(x, stop);
    return ready <= deadline ? 0 : ETIME;
}

static int fx_syncobj_wait(struct fake_xe *x, void *arg, const struct fx_call *call)
{
    struct drm_syncobj_wait *w = arg;
    /* drm_syncobj_wait_ioctl (drm-kmod drm_syncobj.c:1346-1354): pad is not checked, WAIT_AVAILABLE belongs to
     * TIMELINE_WAIT only, and no handles is an immediate success; more than 64 is this fake's own limit */
    const uint32_t known = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT |
                           DRM_SYNCOBJ_WAIT_FLAGS_WAIT_DEADLINE;
    if (w->flags & ~known)
        return EINVAL;
    if (w->count_handles == 0)
        return 0;
    if (w->count_handles > 64)
        return EINVAL;
    uint32_t handles[64];
    int rc = fx_copyin(x, handles, w->handles, sizeof(handles[0]) * w->count_handles);
    if (rc)
        return rc;
    int all = (w->flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) != 0;
    uint64_t ready = all ? 0 : FX_NEVER;
    uint32_t first = 0;
    for (uint32_t i = 0; i < w->count_handles; i++) {
        struct fsyncobj *s = fx_syncobj(x, handles[i]);
        if (!s)
            return ENOENT;
        if (!s->has_fence && !(w->flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT))
            return EINVAL;              /* drm_syncobj_array_wait: no fence and not waiting for submit */
        uint64_t at = s->has_fence ? s->signal_at : FX_NEVER;
        if (all ? at > ready : at < ready) {
            ready = at;
            first = i;
        }
    }
    /* drm_timeout_abs_to_jiffies: the timeout is absolute on ktime_get(); a past deadline polls once */
    uint64_t deadline = w->timeout_nsec <= 0 ? 0 : (uint64_t)w->timeout_nsec;
    if (deadline < x->now)
        deadline = x->now;
    rc = fx_wait_until(x, ready, deadline, call);
    if (rc == 0 && !all)
        w->first_signaled = first;
    return rc;
}

/* DEVICE_QUERY ---------------------------------------------------------------------------------------------------- */

static int fx_query_answer(struct fake_xe *x, struct drm_xe_device_query *q, const void *data, size_t size)
{
    if (q->size == 0) {
        q->size = (uint32_t)size;
        return 0;
    }
    if (q->size < size)
        return EINVAL;
    int rc = fx_copyout(x, q->data, data, size);
    if (!rc)
        q->size = (uint32_t)size;
    return rc;
}

static int fx_device_query(struct fake_xe *x, void *arg, const struct fx_call *call)
{
    (void)call;
    struct drm_xe_device_query *q = arg;
    if (q->extensions || q->reserved[0] || q->reserved[1])
        return EINVAL;
    union {
        uint8_t bytes[2048];
        struct drm_xe_query_config config;
        struct drm_xe_query_engines engines;
        struct drm_xe_query_mem_regions regions;
        struct drm_xe_query_gt_list gts;
        uint64_t align;
    } u;
    memset(&u, 0, sizeof(u));
    size_t size;
    switch (q->query) {
    case DRM_XE_DEVICE_QUERY_ENGINES:
        u.engines.num_engines = x->o.engine_count;
        for (unsigned i = 0; i < x->o.engine_count; i++) {
            u.engines.engines[i].instance.engine_class = x->o.engines[i].engine_class;
            u.engines.engines[i].instance.engine_instance = x->o.engines[i].engine_instance;
            u.engines.engines[i].instance.gt_id = x->o.engines[i].gt_id;
        }
        size = sizeof(u.engines) + sizeof(u.engines.engines[0]) * x->o.engine_count;
        break;
    case DRM_XE_DEVICE_QUERY_MEM_REGIONS:
        u.regions.num_mem_regions = 1;
        u.regions.mem_regions[0].mem_class = DRM_XE_MEM_REGION_CLASS_SYSMEM;
        u.regions.mem_regions[0].instance = 0;
        u.regions.mem_regions[0].min_page_size = (uint32_t)FX_PAGE;
        u.regions.mem_regions[0].total_size = x->o.mem_bytes;
        u.regions.mem_regions[0].used = x->bo_bytes;
        size = sizeof(u.regions) + sizeof(u.regions.mem_regions[0]);
        break;
    case DRM_XE_DEVICE_QUERY_CONFIG:
        u.config.num_params = 5;
        u.config.info[DRM_XE_QUERY_CONFIG_REV_AND_DEVICE_ID] = ((uint64_t)FX_REVISION << 16) | FX_DEVICE_ID;
        u.config.info[DRM_XE_QUERY_CONFIG_FLAGS] = 0;
        u.config.info[DRM_XE_QUERY_CONFIG_MIN_ALIGNMENT] = FX_PAGE;
        u.config.info[DRM_XE_QUERY_CONFIG_VA_BITS] = 48;
        u.config.info[DRM_XE_QUERY_CONFIG_MAX_EXEC_QUEUE_PRIORITY] = 2;
        size = sizeof(u.config) + 5 * sizeof(uint64_t);
        break;
    case DRM_XE_DEVICE_QUERY_GT_LIST:
        u.gts.num_gt = 2;
        for (uint16_t i = 0; i < 2; i++) {
            struct drm_xe_gt *gt = &u.gts.gt_list[i];
            gt->type = i ? DRM_XE_QUERY_GT_TYPE_MEDIA : DRM_XE_QUERY_GT_TYPE_MAIN;
            gt->gt_id = i;
            gt->reference_clock = 19200000;
            gt->near_mem_regions = 1;
            gt->ip_ver_major = 20;
            gt->ip_ver_minor = i ? 0 : 4;
        }
        size = sizeof(u.gts) + 2 * sizeof(u.gts.gt_list[0]);
        break;
    case DRM_XE_DEVICE_QUERY_HWCONFIG:
        size = 768;                     /* contents are not modelled; the tool records the size only */
        break;
    default:
        return EINVAL;
    }
    return fx_query_answer(x, q, u.bytes, size);
}

/* GEM ------------------------------------------------------------------------------------------------------------- */

static int fx_gem_create(struct fake_xe *x, void *arg, const struct fx_call *call)
{
    (void)call;
    struct drm_xe_gem_create *c = arg;
    const uint32_t known = DRM_XE_GEM_CREATE_FLAG_DEFER_BACKING | DRM_XE_GEM_CREATE_FLAG_SCANOUT |
                           DRM_XE_GEM_CREATE_FLAG_NEEDS_VISIBLE_VRAM;
    if (c->extensions || c->reserved[0] || c->reserved[1] || c->pad[0] || c->pad[1] || c->pad[2])
        return EINVAL;
    if ((c->flags & ~known) || (c->flags & DRM_XE_GEM_CREATE_FLAG_NEEDS_VISIBLE_VRAM))
        return EINVAL;                  /* no VRAM on LNL */
    if (c->placement == 0 || (c->placement & ~1u))
        return EINVAL;
    if (c->handle)
        return EINVAL;                  /* xe_gem_create_ioctl (xe_bo.c:2166): the handle is out only */
    if (c->size == 0 || (c->size & (FX_PAGE - 1)))
        return EINVAL;
    if (c->cpu_caching != DRM_XE_GEM_CPU_CACHING_WB && c->cpu_caching != DRM_XE_GEM_CPU_CACHING_WC)
        return EINVAL;
    if ((c->flags & DRM_XE_GEM_CREATE_FLAG_SCANOUT) && c->cpu_caching == DRM_XE_GEM_CPU_CACHING_WB)
        return EINVAL;                  /* xe_bo.c:2209-2211 */
    if (c->vm_id && !fx_vm(x, c->vm_id))
        return ENOENT;
    if (c->size > x->o.mem_bytes - x->bo_bytes)
        return ENOSPC;
    struct fbo *bo = fx_alloc(x, sizeof(*bo));
    if (!bo)
        return ENOMEM;
    void *mem = mmap(NULL, (size_t)c->size, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (mem == MAP_FAILED) {
        free(bo);
        return ENOMEM;
    }
    bo->mem = mem;
    bo->handle = x->next_handle++;
    bo->handle_open = 1;
    bo->refs = 1;
    bo->size = c->size;
    bo->caching = c->cpu_caching;
    bo->offset = (uint64_t)bo->handle << 32;    /* a fake mmap offset, page aligned and unique per object */
    bo->next = x->bos;
    x->bos = bo;
    x->bo_bytes += bo->size;
    x->bo_live++;
    c->handle = bo->handle;
    return 0;
}

static int fx_gem_mmap_offset(struct fake_xe *x, void *arg, const struct fx_call *call)
{
    (void)call;
    struct drm_xe_gem_mmap_offset *m = arg;
    /* flags != 0 never gets here: the gate refuses it (fx_check_args); xe_bo.c:2262-2267 checks it again */
    if (m->extensions || m->flags || m->reserved[0] || m->reserved[1])
        return EINVAL;
    struct fbo *bo = fx_bo(x, m->handle);
    if (!bo)
        return ENOENT;
    m->offset = bo->offset;
    return 0;
}

static int fx_nmx_mmap(struct fake_xe *x, void *arg, const struct fx_call *call)
{
    (void)call;
    struct nmx_drm_mmap *m = arg;
    /* NullMoth nmx_mmap (kexts/BigSurfXe/shim/nullmoth/override/src/nmx_linux_cdev.c:549-556): prot is masked to
     * read/write, not checked; a FIXED request needs a non-zero page-aligned address */
    uint64_t fixed = (m->flags & NMX_DRM_MMAP_FIXED) ? m->addr : 0;
    m->addr = 0;
    if ((m->flags & ~(uint32_t)NMX_DRM_MMAP_FIXED) || (m->offset & (FX_PAGE - 1)) || m->size == 0 ||
        m->size > (1ull << 40) || (fixed & (FX_PAGE - 1)) || ((m->flags & NMX_DRM_MMAP_FIXED) && !fixed))
        return EINVAL;
    if (m->flags & NMX_DRM_MMAP_FIXED)
        return ENOSYS;                  /* not modelled */
    struct fbo *bo = NULL;
    for (struct fbo *b = x->bos; b; b = b->next)
        if (b->handle_open && b->offset == m->offset)
            bo = b;
    if (!bo)
        return EINVAL;
    uint64_t size = (m->size + FX_PAGE - 1) & ~(FX_PAGE - 1);
    if (size > bo->size)
        return EINVAL;
    struct fmap *map = fx_alloc(x, sizeof(*map));
    if (!map)
        return ENOMEM;
    map->addr = (uint64_t)(uintptr_t)bo->mem;
    map->size = m->size;
    map->bo = bo;
    bo->refs++;                         /* the record pins the object until MUNMAP or close */
    map->next = x->maps;
    x->maps = map;
    x->umaps_live++;
    x->umaps_total++;
    x->umap_bytes_live += (int64_t)size;
    m->addr = map->addr;
    return 0;
}

static void fx_map_free(struct fake_xe *x, struct fmap *map)
{
    x->umaps_live--;
    x->umap_bytes_live -= (int64_t)((map->size + FX_PAGE - 1) & ~(FX_PAGE - 1));
    fx_bo_unref(x, map->bo);
    free(map);
}

static int fx_nmx_munmap(struct fake_xe *x, void *arg, const struct fx_call *call)
{
    (void)call;
    const struct nmx_drm_munmap *u = arg;
    /* nmx_munmap (nmx_linux_cdev.c:638-645): the address and the page-rounded size the mapping was made with */
    const uint64_t size = (u->size + FX_PAGE - 1) & ~(FX_PAGE - 1);
    for (struct fmap **p = &x->maps; *p; p = &(*p)->next) {
        struct fmap *map = *p;
        if (map->addr == u->addr && ((map->size + FX_PAGE - 1) & ~(FX_PAGE - 1)) == size) {
            *p = map->next;
            fx_map_free(x, map);
            return 0;
        }
    }
    return EINVAL;
}

static int fx_debug_dump(struct fake_xe *x, void *arg, const struct fx_call *call)
{
    (void)x;
    (void)arg;
    (void)call;
    return 0;                           /* nmx_cdev_ioctl runs the dump (nmx_linux_cdev.c:396-398); root: the gate */
}

/* VM -------------------------------------------------------------------------------------------------------------- */

static int fx_vm_create(struct fake_xe *x, void *arg, const struct fx_call *call)
{
    (void)call;
    struct drm_xe_vm_create *c = arg;
    const uint32_t known = DRM_XE_VM_CREATE_FLAG_SCRATCH_PAGE | DRM_XE_VM_CREATE_FLAG_LR_MODE |
                           DRM_XE_VM_CREATE_FLAG_FAULT_MODE;
    /* xe_vm_create_ioctl: extensions first, then E-D2-VMFLAGS ahead of xe's own FAULT_MODE checks */
    if (c->extensions)
        return EINVAL;
    if (c->flags & DRM_XE_VM_CREATE_FLAG_FAULT_MODE)
        return EOPNOTSUPP;              /* E-D2-VMFLAGS */
    if (c->reserved[0] || c->reserved[1] || (c->flags & ~known))
        return EINVAL;
    if (c->flags & DRM_XE_VM_CREATE_FLAG_LR_MODE)
        return ENOSYS;                  /* LR VMs are not modelled */
    struct fvm *vm = fx_alloc(x, sizeof(*vm));
    if (!vm)
        return ENOMEM;
    vm->id = x->next_vm++;
    vm->open = 1;
    vm->refs = 1;
    vm->next = x->vms;
    x->vms = vm;
    x->vm_live++;
    c->vm_id = vm->id;
    return 0;
}

static int fx_vm_destroy(struct fake_xe *x, void *arg, const struct fx_call *call)
{
    (void)call;
    struct drm_xe_vm_destroy *d = arg;
    if (d->pad || d->reserved[0] || d->reserved[1])
        return EINVAL;
    struct fvm *vm = fx_vm(x, d->vm_id);
    if (!vm)
        return ENOENT;
    vm->open = 0;
    fx_vm_unref(x, vm);
    if (x->o.teardown_lag_ns) {         /* xe frees the VM's own objects from a worker, after the ioctl returned */
        if (x->now >= x->lag_until)
            x->lag_bo = x->lag_execq = 0;
        x->lag_bo++;
        x->lag_execq++;
        x->lag_until = x->now + x->o.teardown_lag_ns;
    }
    return 0;
}

/* Does an existing binding strictly contain [a, a + r), so that removing the range splits it in two? */
static int fx_needs_split(const struct fvm *vm, uint64_t a, uint64_t r)
{
    for (const struct fbind *b = vm->binds; b; b = b->next)
        if (b->addr < a && a + r < b->addr + b->range)
            return 1;
    return 0;
}

/* Removes [a, a + r) from the VM (drm_gpuvm remap/unmap): whole bindings go, partial ones are trimmed or split. */
static void fx_vm_remove(struct fake_xe *x, struct fvm *vm, uint64_t a, uint64_t r, struct fbind **spare)
{
    uint64_t end = a + r;
    for (struct fbind **p = &vm->binds; *p;) {
        struct fbind *b = *p;
        uint64_t bend = b->addr + b->range;
        if (bend <= a || b->addr >= end) {
            p = &b->next;
            continue;
        }
        if (b->addr >= a && bend <= end) {
            *p = b->next;
            fx_bind_free(x, b);
            continue;
        }
        if (b->addr < a && bend > end) {
            struct fbind *tail = *spare ? *spare : calloc(1, sizeof(*tail));
            *spare = NULL;
            if (!tail)
                abort();                /* host fake: an earlier op of the same ioctl created the split */
            *tail = *b;
            tail->addr = end;
            tail->range = bend - end;
            tail->obj_offset = b->obj_offset + (end - b->addr);
            if (tail->bo)
                tail->bo->refs++;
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
}

/* UNMAP_ALL (drm_gpuvm_bo_unmap): every binding of the object in this VM goes; no split is needed. */
static void fx_vm_remove_bo(struct fake_xe *x, struct fvm *vm, const struct fbo *bo)
{
    for (struct fbind **p = &vm->binds; *p;) {
        struct fbind *b = *p;
        if (b->bo != bo) {
            p = &b->next;
            continue;
        }
        *p = b->next;
        fx_bind_free(x, b);
    }
}

static int fx_vm_bind(struct fake_xe *x, void *arg, const struct fx_call *call)
{
    (void)call;
    struct drm_xe_vm_bind *a = arg;
    struct drm_xe_vm_bind_op ops[16];
    if (a->pad || a->pad2 || a->reserved[0] || a->reserved[1] || a->extensions)
        return EINVAL;
    if (a->num_binds > 16)
        return ENOBUFS;                 /* this fake's vector limit (6.14: ENOBUFS only when kvmalloc fails) */
    if (a->num_binds > 1) {
        int rc = fx_copyin(x, ops, a->vector_of_binds, sizeof(ops[0]) * a->num_binds);
        if (rc)
            return rc;
    } else {
        ops[0] = a->bind;
    }
    /*
     * vm_bind_ioctl_check_args, with the D2 fork edits at the top of the per-op loop, as fork_edits.py places them:
     * E-D2-BINDFLAGS (PREFETCH), -EOPNOTSUPP before xe's own checks (MAP_USERPTR is xe's since D3). Every
     * other op (MAP, MAP_USERPTR, UNMAP, UNMAP_ALL) and every 6.14 flag (READONLY, IMMEDIATE, NULL, DUMPABLE) keeps xe's rules;
     * an unknown op or flag is xe's -EINVAL.
     */
    const uint32_t supported_flags = DRM_XE_VM_BIND_FLAG_READONLY | DRM_XE_VM_BIND_FLAG_IMMEDIATE |
                                     DRM_XE_VM_BIND_FLAG_NULL | DRM_XE_VM_BIND_FLAG_DUMPABLE;
    for (uint32_t i = 0; i < a->num_binds; i++) {
        const struct drm_xe_vm_bind_op *op = &ops[i];
        if (op->op == DRM_XE_VM_BIND_OP_PREFETCH)
            return EOPNOTSUPP;          /* E-D2-BINDFLAGS */
        int is_null = (op->flags & DRM_XE_VM_BIND_FLAG_NULL) != 0;
        int unmap_all = op->op == DRM_XE_VM_BIND_OP_UNMAP_ALL;
        /* the op's extensions, pad, pad2 and reserved[] are not checked by 6.14 (xe_vm.c:2820-2885) */
        if (op->pat_index >= FX_PAT_ENTRIES || fx_xe2_coh[op->pat_index] == 0)
            return EINVAL;
        if (op->op > DRM_XE_VM_BIND_OP_PREFETCH || (op->flags & ~supported_flags) || (op->obj && is_null) ||
            (op->obj_offset && is_null) || (op->op != DRM_XE_VM_BIND_OP_MAP && is_null) ||
            (!op->obj && op->op == DRM_XE_VM_BIND_OP_MAP && !is_null) || (!op->obj && unmap_all) ||
            (op->addr && unmap_all) || (op->range && unmap_all) || op->prefetch_mem_region_instance ||
            (op->obj && op->op == DRM_XE_VM_BIND_OP_UNMAP) || (op->obj && op->op == DRM_XE_VM_BIND_OP_MAP_USERPTR) ||
            /* a userptr's pages are the task's, mapped write-back: no XE_COH_NONE index, compressed ones included */
            (fx_xe2_coh[op->pat_index] == 1 && op->op == DRM_XE_VM_BIND_OP_MAP_USERPTR))
            return EINVAL;
        if ((op->obj_offset & (FX_PAGE - 1)) || (op->addr & (FX_PAGE - 1)) || (op->range & (FX_PAGE - 1)) ||
            (!op->range && !unmap_all))
            return EINVAL;
    }
    /* xe_vm_bind_ioctl (xe_vm.c:3004-3041): the queue first (bind queues are not modelled, so an existing queue is
     * an engine queue: EINVAL), then the VM (lookup failure is EINVAL), then each range against the VM size */
    if (a->exec_queue_id)
        return fx_queue(x, a->exec_queue_id) ? EINVAL : ENOENT;
    struct fvm *vm = fx_vm(x, a->vm_id);
    if (!vm)
        return EINVAL;
    for (uint32_t i = 0; i < a->num_binds; i++)
        if (ops[i].range > FX_VA_LIMIT || ops[i].addr > FX_VA_LIMIT - ops[i].range)
            return EINVAL;
    struct fbo *bos[16] = {0};
    for (uint32_t i = 0; i < a->num_binds; i++) {
        const struct drm_xe_vm_bind_op *op = &ops[i];
        if (!op->obj)
            continue;
        bos[i] = fx_bo(x, op->obj);
        if (!bos[i])
            return ENOENT;
        /* xe_vm_bind_ioctl_validate_bo */
        if (op->range > bos[i]->size || op->obj_offset > bos[i]->size - op->range)
            return EINVAL;
        if (fx_xe2_coh[op->pat_index] == 1 && bos[i]->caching == DRM_XE_GEM_CPU_CACHING_WB)
            return EINVAL;
    }
    uint64_t ready = x->now;
    struct fx_syncs syncs;
    int rc = fx_parse_syncs(x, a->syncs, a->num_syncs, a->num_binds == 0, &syncs, &ready);
    if (rc)
        return rc;
    if (a->num_binds == 0) {
        /* -ENODATA inside xe, then vm_bind_ioctl_signal_fences (xe_vm.c:3113-3116, 3171-3172, 2899-2920): the
         * out-syncs signal once the in-syncs have, and the ioctl returns 0 (no user fences here: refused above) */
        struct fevent *none = NULL;
        fx_signal_syncs(x, &syncs, ready, NULL, &none, 0, NULL);
        return 0;
    }
    /* every allocation before the first state change, so a failure leaves the VM untouched */
    struct fbind *fresh[16] = {0}, *spares[16] = {0};
    struct fevent *events = NULL;
    rc = fx_alloc_events(x, &syncs, &events);
    for (uint32_t i = 0; !rc && i < a->num_binds; i++) {
        if ((ops[i].op == DRM_XE_VM_BIND_OP_MAP || ops[i].op == DRM_XE_VM_BIND_OP_MAP_USERPTR) &&
            !(fresh[i] = fx_alloc(x, sizeof(*fresh[i]))))
            rc = ENOMEM;
        if (!rc && fx_needs_split(vm, ops[i].addr, ops[i].range) && !(spares[i] = fx_alloc(x, sizeof(*spares[i]))))
            rc = ENOMEM;                /* the split of an existing binding needs a second record */
    }
    if (rc) {
        for (uint32_t i = 0; i < a->num_binds; i++) {
            free(fresh[i]);
            free(spares[i]);
        }
        fx_free_events(events);
        return rc;
    }
    for (uint32_t i = 0; i < a->num_binds; i++) {
        const struct drm_xe_vm_bind_op *op = &ops[i];
        if (op->op == DRM_XE_VM_BIND_OP_UNMAP_ALL) {
            fx_vm_remove_bo(x, vm, bos[i]);
            continue;
        }
        fx_vm_remove(x, vm, op->addr, op->range, &spares[i]);
        free(spares[i]);
        if (op->op == DRM_XE_VM_BIND_OP_MAP || op->op == DRM_XE_VM_BIND_OP_MAP_USERPTR) {   /* a userptr has no BO */
            struct fbind *b = fresh[i];
            b->addr = op->addr;
            b->range = op->range;
            b->obj_offset = op->obj_offset;
            b->bo = bos[i];
            b->readonly = (op->flags & DRM_XE_VM_BIND_FLAG_READONLY) != 0;
            if (b->bo)
                b->bo->refs++;
            b->next = vm->binds;
            vm->binds = b;
        }
    }
    uint64_t at = ready == FX_NEVER ? FX_NEVER : ready + FX_BIND_NS;
    fx_signal_syncs(x, &syncs, at, NULL, &events, 0, NULL);
    fx_free_events(events);
    return 0;
}

/* Exec queues and exec -------------------------------------------------------------------------------------------- */

static int fx_exec_queue_create(struct fake_xe *x, void *arg, const struct fx_call *call)
{
    (void)call;
    struct drm_xe_exec_queue_create *c = arg;
    /* xe_exec_queue_create_ioctl (xe_exec_queue.c:556-614); eci.pad is not checked */
    if (c->reserved[0] || c->reserved[1] || c->flags)
        return EINVAL;
    if (c->width * c->num_placements == 0)
        return EINVAL;
    if (c->width != 1 || c->num_placements != 1)
        return ENOSYS;                  /* parallel and virtual queues are not modelled */
    struct drm_xe_engine_class_instance eci;
    int rc = fx_copyin(x, &eci, c->instances, sizeof(eci));
    if (rc)
        return rc;
    int found = 0;
    for (unsigned i = 0; i < x->o.engine_count; i++)
        found |= x->o.engines[i].engine_class == eci.engine_class &&
                 x->o.engines[i].engine_instance == eci.engine_instance && x->o.engines[i].gt_id == eci.gt_id;
    if (!found)
        return EINVAL;
    struct fvm *vm = fx_vm(x, c->vm_id);
    if (!vm)
        return ENOENT;
    if (c->extensions)
        return ENOSYS;                  /* SET_PROPERTY extensions are valid in 6.14 but not modelled */
    struct fqueue *q = fx_alloc(x, sizeof(*q));
    if (!q)
        return ENOMEM;
    q->id = x->next_queue++;
    q->vm = vm;
    vm->refs++;
    q->eci = eci;
    q->next = x->queues;
    x->queues = q;
    x->execq_live++;
    c->exec_queue_id = q->id;
    return 0;
}

static void fx_queue_free(struct fake_xe *x, struct fqueue *q)
{
    for (struct fqueue **p = &x->queues; *p; p = &(*p)->next) {
        if (*p == q) {
            *p = q->next;
            break;
        }
    }
    if (q->hang.active)
        fx_resolve_hang(x, q, 0);       /* xe kills the queue: its jobs end with an error, the device is not wedged */
    fx_vm_unref(x, q->vm);
    x->execq_live--;
    free(q);
}

static int fx_exec_queue_destroy(struct fake_xe *x, void *arg, const struct fx_call *call)
{
    (void)call;
    struct drm_xe_exec_queue_destroy *d = arg;
    if (d->pad || d->reserved[0] || d->reserved[1])
        return EINVAL;
    struct fqueue *q = fx_queue(x, d->exec_queue_id);
    if (!q)
        return ENOENT;
    fx_queue_free(x, q);
    return 0;
}

/* GPU-side access through the VM's bind table: 0, or -1 for a fault (unmapped, read-only write, crossing a binding). */
static int fx_gpu_access(struct fvm *vm, uint64_t va, uint32_t *value, int write)
{
    for (struct fbind *b = vm->binds; b; b = b->next) {
        if (va < b->addr || va + 4 > b->addr + b->range)
            continue;
        if (write && b->readonly)
            return -1;
        if (!b->bo) {
            if (!write)
                *value = 0;
            return 0;
        }
        uint8_t *p = b->bo->mem + b->obj_offset + (va - b->addr);
        if (write)
            memcpy(p, value, 4);
        else
            memcpy(value, p, 4);
        return 0;
    }
    return -1;
}

/* Runs a batch: 0 when it ends with MI_BATCH_BUFFER_END, -1 for a hang. Stores take effect immediately. */
static int fx_run_batch(struct fake_xe *x, struct fvm *vm, uint64_t pc)
{
    for (unsigned steps = 0; steps < FX_MAX_BATCH_DW; steps++) {
        uint32_t hdr;
        if (fx_gpu_access(vm, pc, &hdr, 0))
            return -1;
        if (hdr >> 29)
            return -1;                  /* not an MI command */
        uint32_t opcode = (hdr >> 23) & 0x3fu;
        if (opcode == 0x00) {           /* MI_NOOP */
            pc += 4;
            continue;
        }
        if (opcode == 0x0a)             /* MI_BATCH_BUFFER_END */
            return 0;
        if (opcode != 0x20)             /* only MI_STORE_DATA_IMM is modelled */
            return -1;
        if (hdr & (1u << 22))
            return -1;                  /* GGTT stores are privileged */
        if (hdr & 0x001ffc00u)
            return -1;                  /* reserved header bits (20:10) */
        uint32_t total = (hdr & 0x3ffu) + 2u;
        if (total < 4)
            return -1;
        uint32_t lo, hi;
        if (fx_gpu_access(vm, pc + 4, &lo, 0) || fx_gpu_access(vm, pc + 8, &hi, 0))
            return -1;
        uint64_t addr = ((uint64_t)hi << 32) | lo;
        uint32_t n = total - 3;
        if ((lo & 3u) || ((hdr & (1u << 21)) && ((n & 1u) || (lo & 7u))))
            return -1;
        for (uint32_t k = 0; k < n; k++) {
            uint32_t v;
            if (fx_gpu_access(vm, pc + 12 + 4ull * k, &v, 0))
                return -1;
            x->stores++;
            if (x->o.corrupt_at && x->stores == x->o.corrupt_at)
                v ^= 1u;
            if (fx_gpu_access(vm, addr + 4ull * k, &v, 1))
                return -1;
        }
        pc += 4ull * total;
    }
    return -1;
}

/* 0 when the GPU may write the dword at va (bound, not read-only), -1 for a fault; nothing is written. */
static int fx_gpu_writable(const struct fvm *vm, uint64_t va)
{
    for (const struct fbind *b = vm->binds; b; b = b->next)
        if (va >= b->addr && va + 4 <= b->addr + b->range)
            return b->readonly ? -1 : 0;
    return -1;
}

/* The ring's user-fence store after the batch (xe_ring_ops.c:265-270, emit_store_imm_ppgtt_posted): a qword
 * PPGTT store of timeline_value to the sync's addr, a GPU VA in the queue's VM (xe_drm.h:1236-1242), done when the
 * job completes (fx_signal_syncs schedules it). An address the VM does not map faults like a batch store: the job
 * never completes and its fences wait for the TDR. */
static int fx_exec_ufence(const struct fvm *vm, const struct fx_syncs *syncs)
{
    for (unsigned i = 0; i < syncs->count; i++) {
        const struct drm_xe_sync *s = &syncs->s[i];
        if (s->type != DRM_XE_SYNC_TYPE_USER_FENCE)
            continue;
        if (fx_gpu_writable(vm, s->addr) || fx_gpu_writable(vm, s->addr + 4))
            return -1;
    }
    return 0;
}

static int fx_exec(struct fake_xe *x, void *arg, const struct fx_call *call)
{
    (void)call;
    struct drm_xe_exec *e = arg;
    if (e->extensions || e->reserved[0] || e->reserved[1] || e->pad[0] || e->pad[1] || e->pad[2])
        return EINVAL;
    struct fqueue *q = fx_queue(x, e->exec_queue_id);
    if (!q)
        return ENOENT;
    /* xe_exec_ioctl (xe_exec.c:131-176): a batch count other than the queue's width (1), then the wedged check,
     * then the syncs; num_batch_buffer == 0 is allowed */
    if (e->num_batch_buffer > 1)
        return EINVAL;
    if (x->wedged)
        return ECANCELED;
    uint64_t ready = x->now;
    struct fx_syncs syncs;
    int rc = fx_parse_syncs(x, e->syncs, e->num_syncs, 0, &syncs, &ready);
    if (rc)
        return rc;
    struct fevent *events = NULL;
    rc = fx_alloc_events(x, &syncs, &events);
    if (rc)
        return rc;
    if (e->num_batch_buffer == 0) {
        /* xe_exec.c:216-237: no job; the out-syncs signal once the in-syncs have (an exec user fence has no
         * xe_user_fence, so xe_sync_entry_signal writes nothing for it) */
        fx_signal_syncs(x, &syncs, ready, NULL, &events, 1, NULL);
        fx_free_events(events);
        return 0;
    }
    if (q->hang.active) {
        fx_free_events(events);
        return EBUSY;                   /* one job in flight per queue is all the fake models */
    }
    void *job = fx_alloc(x, 64);        /* xe_sched_job_create */
    if (!job) {
        fx_free_events(events);
        return ENOMEM;
    }
    free(job);
    x->jobs_submitted++;
    if (ready != FX_NEVER && fx_run_batch(x, q->vm, e->address) == 0 && fx_exec_ufence(q->vm, &syncs) == 0) {
        x->jobs_done++;
        fx_signal_syncs(x, &syncs, ready + FX_JOB_NS, NULL, &events, 1, q->vm);
    } else {
        q->hang.active = 1;
        q->hang.at = x->now + x->o.job_timeout_ns;
        fx_signal_syncs(x, &syncs, q->hang.at, q, &events, 1, q->vm);
    }
    fx_free_events(events);
    return 0;
}

static int fx_wait_user_fence(struct fake_xe *x, void *arg, const struct fx_call *call)
{
    struct drm_xe_wait_user_fence *w = arg;
    if (w->extensions || w->reserved[0] || w->reserved[1] || w->pad || w->pad2)
        return EINVAL;
    if (w->op > DRM_XE_UFENCE_WAIT_OP_LTE || (w->flags & ~(uint16_t)DRM_XE_UFENCE_WAIT_FLAG_ABSTIME) || (w->addr & 7u))
        return EINVAL;
    if (w->exec_queue_id && !fx_queue(x, w->exec_queue_id))
        return ENOENT;
    uint64_t start = x->now;
    uint64_t deadline;
    if (w->timeout < 0)
        deadline = FX_NEVER;
    else if (w->flags & DRM_XE_UFENCE_WAIT_FLAG_ABSTIME)
        deadline = (uint64_t)w->timeout < x->now ? x->now : (uint64_t)w->timeout;
    else
        deadline = x->now + (uint64_t)w->timeout;
    for (;;) {
        uint64_t value;
        int rc = fx_copyin(x, &value, w->addr, sizeof(value));
        if (rc)
            return rc;
        uint64_t v = value & w->mask, want = w->value & w->mask;
        int pass = w->op == DRM_XE_UFENCE_WAIT_OP_EQ ? v == want : w->op == DRM_XE_UFENCE_WAIT_OP_NEQ ? v != want
                 : w->op == DRM_XE_UFENCE_WAIT_OP_GT ? v > want : w->op == DRM_XE_UFENCE_WAIT_OP_GTE ? v >= want
                 : w->op == DRM_XE_UFENCE_WAIT_OP_LT ? v < want : v <= want;
        if (pass && !call->force_etime)
            break;
        uint64_t next = call->force_etime ? FX_NEVER : fx_next_event(x, deadline);
        rc = fx_wait_until(x, next, deadline, call);
        if (rc)
            return rc;
    }
    if (!(w->flags & DRM_XE_UFENCE_WAIT_FLAG_ABSTIME)) {
        /* xe updates the remaining relative time in place; XNU copies it out only because the call succeeded */
        uint64_t used = x->now - start;
        w->timeout = (uint64_t)w->timeout > used ? w->timeout - (int64_t)used : 0;
    }
    return 0;
}

/* ---- the §5.2.3 filter and dispatch ------------------------------------------------------------------------------ */

/*
 * The kext's gate is the authority: kexts/BigSurfXe/glue/core/UapiFilter.cpp (UapiFilter::classify :98-135,
 * checkArgs :137-141) as kexts/BigSurfXe/glue/xnu/uapi/bsxe_devfs.cpp bsxeIoctl (:306-349) applies it. FX_ROOT is
 * rule 10 (DEBUG_DUMP: EPERM unless the caller is root, decided at the gate).
 */
enum fx_kind { FX_ALLOW, FX_WAIT, FX_MMAP, FX_REFUSE, FX_ROOT };

struct fx_cmd {
    unsigned long cmd;
    enum fx_kind kind;
    int refusal;                        /* errno for FX_REFUSE (and FX_ROOT without root) */
    fx_handler fn;
};

static const struct fx_cmd fx_cmds[] = {
    {DRM_IOCTL_VERSION, FX_ALLOW, 0, fx_version},
    {DRM_IOCTL_GET_CAP, FX_ALLOW, 0, fx_get_cap},
    {DRM_IOCTL_SET_CLIENT_CAP, FX_ALLOW, 0, fx_unmodelled},
    {DRM_IOCTL_GEM_CLOSE, FX_ALLOW, 0, fx_gem_close},
    {DRM_IOCTL_GET_PCIINFO, FX_ALLOW, 0, fx_pciinfo},
    {DRM_IOCTL_SYNCOBJ_CREATE, FX_ALLOW, 0, fx_syncobj_create},
    {DRM_IOCTL_SYNCOBJ_DESTROY, FX_ALLOW, 0, fx_syncobj_destroy},
    {DRM_IOCTL_SYNCOBJ_RESET, FX_ALLOW, 0, fx_syncobj_reset},
    {DRM_IOCTL_SYNCOBJ_SIGNAL, FX_ALLOW, 0, fx_syncobj_signal},
    {DRM_IOCTL_SYNCOBJ_QUERY, FX_ALLOW, 0, fx_unmodelled},
    {DRM_IOCTL_SYNCOBJ_TRANSFER, FX_ALLOW, 0, fx_unmodelled},
    {DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, FX_ALLOW, 0, fx_unmodelled},
    {DRM_IOCTL_SYNCOBJ_WAIT, FX_WAIT, 0, fx_syncobj_wait},
    {DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, FX_WAIT, 0, fx_unmodelled},
    {DRM_IOCTL_XE_WAIT_USER_FENCE, FX_WAIT, 0, fx_wait_user_fence},
    {DRM_IOCTL_PRIME_HANDLE_TO_FD, FX_REFUSE, EOPNOTSUPP, NULL},
    {DRM_IOCTL_PRIME_FD_TO_HANDLE, FX_REFUSE, EOPNOTSUPP, NULL},
    {DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, FX_REFUSE, EOPNOTSUPP, NULL},
    {DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, FX_REFUSE, EOPNOTSUPP, NULL},
    {DRM_IOCTL_SYNCOBJ_EVENTFD, FX_REFUSE, EOPNOTSUPP, NULL},
    {DRM_IOCTL_XE_DEVICE_QUERY, FX_ALLOW, 0, fx_device_query},
    {DRM_IOCTL_XE_GEM_CREATE, FX_ALLOW, 0, fx_gem_create},
    {DRM_IOCTL_XE_GEM_MMAP_OFFSET, FX_ALLOW, 0, fx_gem_mmap_offset},
    {DRM_IOCTL_XE_VM_CREATE, FX_ALLOW, 0, fx_vm_create},
    {DRM_IOCTL_XE_VM_DESTROY, FX_ALLOW, 0, fx_vm_destroy},
    {DRM_IOCTL_XE_VM_BIND, FX_ALLOW, 0, fx_vm_bind},
    {DRM_IOCTL_XE_EXEC_QUEUE_CREATE, FX_ALLOW, 0, fx_exec_queue_create},
    {DRM_IOCTL_XE_EXEC_QUEUE_DESTROY, FX_ALLOW, 0, fx_exec_queue_destroy},
    {DRM_IOCTL_XE_EXEC_QUEUE_GET_PROPERTY, FX_ALLOW, 0, fx_unmodelled},
    {DRM_IOCTL_XE_EXEC, FX_ALLOW, 0, fx_exec},
    {DRM_IOCTL_XE_OBSERVATION, FX_REFUSE, EACCES, NULL},
    {NMX_DRM_IOCTL_MMAP, FX_MMAP, 0, fx_nmx_mmap},
    {NMX_DRM_IOCTL_MUNMAP, FX_MMAP, 0, fx_nmx_munmap},
    {NMX_DRM_IOCTL_SYSFS_GET, FX_REFUSE, ENOTSUP, NULL},
    {NMX_DRM_IOCTL_SYSFS_PUT, FX_REFUSE, ENOTSUP, NULL},
    {NMX_DRM_IOCTL_DEBUG_DUMP, FX_ROOT, EPERM, fx_debug_dump},
};

/*
 * Rule order of UapiFilter.cpp: size, or a known group/number under another word, first (rule 1,
 * ENOTTY: the exact-word table below cannot match such a word either), then the exact command word; anything else
 * is ENOTTY (rule 11). SYSFS_GET/PUT (4168 bytes) are answered by rule 1, never by their ENOTSUP row.
 */
static int fx_filter(const struct fake_xe *x, unsigned long cmd, const struct fx_cmd **out)
{
    if (IOCPARM_LEN(cmd) > 4096)
        return ENOTTY;
    for (size_t i = 0; i < sizeof(fx_cmds) / sizeof(fx_cmds[0]); i++) {
        if (fx_cmds[i].cmd != cmd)
            continue;
        if (fx_cmds[i].kind == FX_REFUSE || (fx_cmds[i].kind == FX_ROOT && !x->o.root))
            return fx_cmds[i].refusal;
        *out = &fx_cmds[i];
        return 0;
    }
    return ENOTTY;
}

/* Rule 6's argument check on the kernel copy (UapiFilter::checkArgs, :137-141): GEM_MMAP_OFFSET flags must be 0. */
static int fx_check_args(unsigned long cmd, const void *kbuf)
{
    if (cmd != DRM_IOCTL_XE_GEM_MMAP_OFFSET)
        return 0;
    return ((const struct drm_xe_gem_mmap_offset *)kbuf)->flags ? EINVAL : 0;
}

int fake_xe_ioctl(struct fake_xe *x, unsigned long cmd, void *arg)
{
    if (!x->opened)
        return EBADF;
    if (x->o.tick_ns)
        fake_xe_advance(x, x->o.tick_ns);
    else
        fx_advance_to(x, x->now);
    size_t len = IOCPARM_LEN(cmd);
    /* XNU's ioctl() copies an IOC_IN argument in before the driver (here: the gate) sees the call */
    if ((cmd & IOC_IN) && len && !arg)
        return EFAULT;
    const struct fx_cmd *c = NULL;
    int rc = fx_filter(x, cmd, &c);
    if (rc) {
        x->ioctl_refused++;             /* bsxe_devfs.cpp:319-323: a refusal is not an ioctl passed to the driver */
        return rc;
    }
    _Alignas(16) uint8_t kbuf[4096];
    struct fx_call call = {FX_NEVER, 0};
    if (c->kind == FX_WAIT) {
        x->waits++;
        if (x->o.erestart_at && x->waits == x->o.erestart_at)
            call.interrupt_at = x->now + x->o.restart_ns;
        call.force_etime = x->o.etime_at && x->waits == x->o.etime_at;
    }
    for (;;) {
        /* XNU's ioctl(): copy the argument in (IOC_IN) or zero it, run, copy out (IOC_OUT) only on success */
        if (cmd & IOC_IN)
            memcpy(kbuf, arg, len);
        else
            memset(kbuf, 0, len);
        rc = fx_check_args(cmd, kbuf);
        if (rc) {
            x->ioctl_refused++;         /* bsxe_devfs.cpp:318-323 */
            return rc;
        }
        x->ioctls++;                    /* bsxe_devfs.cpp:340: once per call the gate passes to the driver */
        rc = c->fn(x, kbuf, &call);
        if (rc != FX_ERESTART)
            break;
        /* ERESTART: XNU re-runs the syscall, which passes the gate (and counts as an ioctl) again */
        x->ioctl_restart++;
        call.interrupt_at = FX_NEVER;
    }
    if (rc == ETIME)
        x->ioctl_etime++;
    if (rc == 0 && (cmd & IOC_OUT) && len) {
        if (!arg)
            return EFAULT;              /* XNU's copyout after a successful call */
        memcpy(arg, kbuf, len);
    }
    return rc;
}

/* ---- counters and close ------------------------------------------------------------------------------------------ */

static void fx_stat(struct bsxe_stats *s, const char *name, int64_t value)
{
    if (s->count >= BSXE_STATS_MAX)
        return;
    snprintf(s->items[s->count].name, sizeof(s->items[s->count].name), "%s", name);
    s->items[s->count++].value = value;
}

void fake_xe_stats(const struct fake_xe *x, struct bsxe_stats *s)
{
    int live = x->opened && !x->closed;
    int lagging = x->now < x->lag_until;
    s->count = 0;
    s->lag_ms = 0;
    fx_stat(s, "opens-live", live);
    fx_stat(s, "opens-total", x->opens_total);
    fx_stat(s, "ioctls", x->ioctls);
    fx_stat(s, "ioctl-refused", x->ioctl_refused);
    fx_stat(s, "ioctl-etime", x->ioctl_etime);
    fx_stat(s, "ioctl-restart", x->ioctl_restart);
    fx_stat(s, "umaps-live", x->umaps_live);
    fx_stat(s, "umap-bytes-live", x->umap_bytes_live);
    fx_stat(s, "umaps-total", x->umaps_total);
    fx_stat(s, "xe-files-live", live);
    fx_stat(s, "bo-live", x->bo_live + (lagging ? x->lag_bo : 0));
    fx_stat(s, "bo-bytes-live", (int64_t)x->bo_bytes);
    fx_stat(s, "vm-live", x->vm_live);
    fx_stat(s, "execq-live", x->execq_live + (lagging ? x->lag_execq : 0));
    fx_stat(s, "syncobj-live", x->syncobj_live);
    fx_stat(s, "jobs-submitted", x->jobs_submitted);
    fx_stat(s, "jobs-done", x->jobs_done);
    fx_stat(s, "job-timeouts", x->job_timeouts);
    fx_stat(s, "wedged", x->wedged);
    fx_stat(s, "gt-resets", 0);
    /* The fake has neither a drm_suballoc manager nor hardware reset notifications; current appended counters stay 0. */
    fx_stat(s, "suballocs", 0);
    fx_stat(s, "suballoc-fences", 0);
    fx_stat(s, "engine-resets", 0);
    fx_stat(s, "engine-reset-failures", 0);
    fx_stat(s, "gt-reset-failures", 0);
}

void fake_xe_close(struct fake_xe *x)
{
    if (!x->opened || x->closed)
        return;
    /* xe_file_close/drm_release order: maps, exec queues (kills jobs), VMs, GEM handles, syncobjs */
    while (x->maps) {
        struct fmap *m = x->maps;
        x->maps = m->next;
        fx_map_free(x, m);
    }
    while (x->queues)
        fx_queue_free(x, x->queues);
    for (struct fvm *v = x->vms, *next; v; v = next) {
        next = v->next;
        if (v->open) {
            v->open = 0;
            fx_vm_unref(x, v);
        }
    }
    for (struct fbo *b = x->bos, *next; b; b = next) {
        next = b->next;
        if (b->handle_open) {
            b->handle_open = 0;
            fx_bo_unref(x, b);
        }
    }
    while (x->syncobjs)
        fx_syncobj_free(x, x->syncobjs);
    fx_free_events(x->events);
    x->events = NULL;
    x->closed = 1;
}

void fake_xe_free(struct fake_xe *x)
{
    if (!x)
        return;
    fake_xe_close(x);
    free(x);
}
