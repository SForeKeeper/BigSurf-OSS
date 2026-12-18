/*
 * bsxe-xe: raw xe-uAPI tool for the BigSurfXe uAPI. No libdrm: the 6.14 xe uAPI and the drm.h
 * subset in ../include are the only ABI, and every call goes through the bsxe_io transport.
 *
 * Every run prints one JSON line and exits 0 pass, 2 usage, 3 setup failure, 4 timeout (ETIME), 5 wrong data
 * (including a refusal errno that differs from the expected table, a deadline overrun or a leaked live counter), 6 refused
 * (the gate refused a call the test needs).
 *
 * Waits always use absolute deadlines on the kernel's ktime_get() clock: XNU copies ioctl arguments out only on
 * success, so a wait restarted after ERESTART would lose xe's in-place relative-time update. `timeout
 * --relative` exists to show that loss.
 */
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioccom.h>
#include <sys/mman.h>
#include <unistd.h>

#include "../include/bsxe_drm_uapi.h"
#include "../include/uapi/drm/drm.h"
#include "../include/uapi/drm/xe_drm.h"
#include "bsxe_io.h"
#include "bsxe_json.h"

enum {
    EXIT_PASS = 0,
    EXIT_USAGE = 2,
    EXIT_SETUP = 3,
    EXIT_TIMEOUT = 4,
    EXIT_DATA = 5,
    EXIT_REFUSED = 6,
};

#define TOOL_VERSION 1
#define NS_PER_MS 1000000ull
#define WAIT_MS 2000ull                 /* every fence wait: 2 s absolute deadline */
#define STORE_BO_SIZE (64u << 10)
#define BATCH_VA 0x100000ull
#define TARGET_VA 0x200000ull
#define STORE_DWORDS 16u
/* The EXEC user fence: a GPU VA in the VM (xe_drm.h drm_xe_sync.addr: "via exec IOCTL this is a GPU address in the
 * VM", stored by the ring after the batch, xe_ring_ops.c:265-270), so it lives in the target BO, past the checked
 * dwords. The wait reads the same qword through the CPU mapping (drm_xe_wait_user_fence.addr is a user pointer). */
#define UFENCE_OFFSET 0x800u
#define POISON 0x5a5a5a5au
#define PRESSURE_VA 0x40000000ull
#define PRESSURE_CHUNK (4ull << 20)
#define PRESSURE_MAX_MIB 1024u          /* at most 1 GiB of BOs per run */
#define PRESSURE_MAX_ROUNDS 16u
#define RUN_BUDGET_MS 60000ull          /* at most 60 s per run */
#define TIMEOUT_SLACK_MS 50ull
#define MAX_ENGINES 32u

/* Xe2 PAT indices (xe_pat.c xe2_pat_table): 1 is WB with 1-way coherency, required for a WB object
 * (xe_vm_bind_ioctl_validate_bo); 3 is uncached with no coherency, used for a WC object. */
#define PAT_WB_COHERENT 1u
#define PAT_UC 3u

/* MI commands (xe instructions/xe_mi_commands.h) */
#define MI_NOOP 0x00000000u
#define MI_BATCH_BUFFER_END (0x0au << 23)
#define MI_STORE_DATA_IMM (0x20u << 23)
#define MI_SDI_NUM_DW(n) ((n) + 3u - 2u)
#define MI_SDI_NUM_QW(n) ((2u * (n) + 3u - 2u) | (1u << 21))

enum fence_kind { FENCE_SYNCOBJ, FENCE_UFENCE };
enum mutation { MUTATE_NONE, MUTATE_OPCODE, MUTATE_LEN, MUTATE_VALUE, MUTATE_ADDR, MUTATE_LEAK };

struct options {
    const char *command;
    const char *device;
    int iokit;
    const char *fake;
    const char *engine;
    uint16_t caching;
    enum fence_kind fence;
    int qword;
    unsigned repeat;
    unsigned ms;
    int relative;
    unsigned mib, rounds;
    enum mutation mutate;
};

struct ctx {
    struct bsxe_io *io;
    const struct options *opt;
    struct bsxe_json j;
    int exit_code;
    const char *failed_op;
    int failed_errno;
    char reason[96];
    unsigned cleanup_errors;
    unsigned eintr_retries;
    uint32_t sysmem_placement;
    /* VM_BIND user-fence word (a CPU pointer): xe writes it from a worker into this process, so it outlives every
     * queue and the node. EXEC user fences are GPU stores into the target BO (UFENCE_OFFSET). */
    _Alignas(8) volatile uint64_t ufence[1];
};

/* ---- failure bookkeeping ----------------------------------------------------------------------------------------- */

static int errno_exit(int err)
{
    switch (err) {
    case ETIME:
        return EXIT_TIMEOUT;
    case EPERM:
    case EACCES:
    case ENXIO:
    case ENOTTY:
    case EOPNOTSUPP:
    case ENOTSUP:
        return EXIT_REFUSED;
    default:
        return EXIT_SETUP;
    }
}

/* Records the first failure; later failures keep the first one's exit code and reason. */
static void fail(struct ctx *c, int code, const char *op, int err, const char *reason)
{
    if (c->exit_code != EXIT_PASS)
        return;
    c->exit_code = code;
    c->failed_op = op;
    c->failed_errno = err;
    if (!reason)
        reason = err == ETIME ? "ETIME (101): the deadline passed" : err ? strerror(err) : "";
    snprintf(c->reason, sizeof(c->reason), "%s", reason);
}

static int is_wait(unsigned long cmd)
{
    return cmd == DRM_IOCTL_SYNCOBJ_WAIT || cmd == DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT ||
           cmd == DRM_IOCTL_XE_WAIT_USER_FENCE;
}

/* One ioctl without failure bookkeeping. Waits are retried on EINTR: their deadlines are absolute. */
static int raw_ioctl(struct ctx *c, unsigned long cmd, void *arg)
{
    for (;;) {
        int rc = c->io->ops->ioctl(c->io, cmd, arg);
        if (rc != EINTR || !is_wait(cmd))
            return rc;
        c->eintr_retries++;
    }
}

static int xioctl(struct ctx *c, const char *op, unsigned long cmd, void *arg)
{
    int rc = raw_ioctl(c, cmd, arg);
    if (rc)
        fail(c, errno_exit(rc), op, rc, NULL);
    return rc;
}

/* Teardown calls: a failure is reported (and fails a passing run) but never hides the first failure. */
static void cleanup_ioctl(struct ctx *c, const char *op, unsigned long cmd, void *arg)
{
    int rc = raw_ioctl(c, cmd, arg);
    if (!rc)
        return;
    c->cleanup_errors++;
    fail(c, EXIT_SETUP, op, rc, "teardown failed");
}

static uint64_t now_ns(struct ctx *c)
{
    return c->io->ops->now_ns(c->io);
}

/* ---- device query ------------------------------------------------------------------------------------------------ */

/* Two-call DEVICE_QUERY: returns a malloc'd answer and its size, or NULL after recording the failure. */
static void *device_query(struct ctx *c, uint32_t query, uint32_t *size_out)
{
    struct drm_xe_device_query q;
    memset(&q, 0, sizeof(q));
    q.query = query;
    if (xioctl(c, "DEVICE_QUERY", DRM_IOCTL_XE_DEVICE_QUERY, &q))
        return NULL;
    if (q.size == 0) {
        fail(c, EXIT_SETUP, "DEVICE_QUERY", 0, "empty query answer");
        return NULL;
    }
    void *data = calloc(1, q.size);
    if (!data) {
        fail(c, EXIT_SETUP, "DEVICE_QUERY", ENOMEM, NULL);
        return NULL;
    }
    q.data = (uint64_t)(uintptr_t)data;
    if (xioctl(c, "DEVICE_QUERY", DRM_IOCTL_XE_DEVICE_QUERY, &q)) {
        free(data);
        return NULL;
    }
    *size_out = q.size;
    return data;
}

struct engine_list {
    unsigned count;
    struct drm_xe_engine_class_instance e[MAX_ENGINES];
};

static int query_engines(struct ctx *c, struct engine_list *out)
{
    uint32_t size = 0;
    struct drm_xe_query_engines *q = device_query(c, DRM_XE_DEVICE_QUERY_ENGINES, &size);
    if (!q)
        return -1;
    if (size < sizeof(*q) || q->num_engines > (size - sizeof(*q)) / sizeof(q->engines[0]) ||
        q->num_engines > MAX_ENGINES || q->num_engines == 0) {
        free(q);
        fail(c, EXIT_SETUP, "DEVICE_QUERY", 0, "engine list malformed or empty");
        return -1;
    }
    out->count = q->num_engines;
    for (unsigned i = 0; i < q->num_engines; i++)
        out->e[i] = q->engines[i].instance;
    free(q);
    return 0;
}

/* Placement bit of the system-memory region (the only region LNL lists). */
static int query_sysmem(struct ctx *c)
{
    uint32_t size = 0;
    struct drm_xe_query_mem_regions *q = device_query(c, DRM_XE_DEVICE_QUERY_MEM_REGIONS, &size);
    if (!q)
        return -1;
    int rc = -1;
    if (size >= sizeof(*q) && q->num_mem_regions <= (size - sizeof(*q)) / sizeof(q->mem_regions[0])) {
        for (uint32_t i = 0; i < q->num_mem_regions; i++) {
            if (q->mem_regions[i].mem_class == DRM_XE_MEM_REGION_CLASS_SYSMEM && q->mem_regions[i].instance < 32) {
                c->sysmem_placement = 1u << q->mem_regions[i].instance;
                rc = 0;
                break;
            }
        }
    }
    free(q);
    if (rc)
        fail(c, EXIT_SETUP, "DEVICE_QUERY", 0, "no system memory region");
    return rc;
}

static const char *class_name(uint16_t cls)
{
    switch (cls) {
    case DRM_XE_ENGINE_CLASS_RENDER:
        return "rcs";
    case DRM_XE_ENGINE_CLASS_COPY:
        return "bcs";
    case DRM_XE_ENGINE_CLASS_VIDEO_DECODE:
        return "vcs";
    case DRM_XE_ENGINE_CLASS_VIDEO_ENHANCE:
        return "vecs";
    case DRM_XE_ENGINE_CLASS_COMPUTE:
        return "ccs";
    case DRM_XE_ENGINE_CLASS_VM_BIND:
        return "bind";
    default:
        return "unknown";
    }
}

static void engine_name(const struct drm_xe_engine_class_instance *e, char *buf, size_t n)
{
    snprintf(buf, n, "%s%u", class_name(e->engine_class), (unsigned)e->engine_instance);
}

/* ---- buffer objects ---------------------------------------------------------------------------------------------- */

struct bo {
    uint32_t handle;
    uint64_t size;
    void *map;
};

/* GEM_CREATE, GEM_MMAP_OFFSET and the 'N' MMAP ioctl; on failure whatever was made stays in *bo for bo_release. */
static int bo_create(struct ctx *c, struct bo *bo, uint64_t size, uint16_t caching)
{
    struct drm_xe_gem_create gc;
    memset(&gc, 0, sizeof(gc));
    gc.size = size;
    gc.placement = c->sysmem_placement;
    gc.cpu_caching = caching;
    if (xioctl(c, "GEM_CREATE", DRM_IOCTL_XE_GEM_CREATE, &gc))
        return -1;
    bo->handle = gc.handle;
    bo->size = size;
    struct drm_xe_gem_mmap_offset mo;
    memset(&mo, 0, sizeof(mo));
    mo.handle = bo->handle;
    if (xioctl(c, "GEM_MMAP_OFFSET", DRM_IOCTL_XE_GEM_MMAP_OFFSET, &mo))
        return -1;
    struct nmx_drm_mmap mm;
    memset(&mm, 0, sizeof(mm));
    mm.offset = mo.offset;
    mm.size = size;
    mm.prot = PROT_READ | PROT_WRITE;
    if (xioctl(c, "NMX_MMAP", NMX_DRM_IOCTL_MMAP, &mm))
        return -1;
    if (!mm.addr) {
        fail(c, EXIT_SETUP, "NMX_MMAP", 0, "mapping at address 0");
        return -1;
    }
    bo->map = (void *)(uintptr_t)mm.addr;
    return 0;
}

static void bo_unmap(struct ctx *c, struct bo *bo)
{
    if (!bo->map)
        return;
    struct nmx_drm_munmap mu = {(uint64_t)(uintptr_t)bo->map, bo->size};
    cleanup_ioctl(c, "NMX_MUNMAP", NMX_DRM_IOCTL_MUNMAP, &mu);
    bo->map = NULL;
}

static void bo_close(struct ctx *c, struct bo *bo)
{
    if (!bo->handle)
        return;
    struct drm_gem_close gc = {bo->handle, 0};
    cleanup_ioctl(c, "GEM_CLOSE", DRM_IOCTL_GEM_CLOSE, &gc);
    bo->handle = 0;
}

static int syncobj_create(struct ctx *c, uint32_t *handle)
{
    struct drm_syncobj_create sc = {0, 0};
    if (xioctl(c, "SYNCOBJ_CREATE", DRM_IOCTL_SYNCOBJ_CREATE, &sc))
        return -1;
    *handle = sc.handle;
    return 0;
}

static void syncobj_destroy(struct ctx *c, uint32_t *handle)
{
    if (!*handle)
        return;
    struct drm_syncobj_destroy sd = {*handle, 0};
    cleanup_ioctl(c, "SYNCOBJ_DESTROY", DRM_IOCTL_SYNCOBJ_DESTROY, &sd);
    *handle = 0;
}

static int vm_create(struct ctx *c, uint32_t *vm)
{
    struct drm_xe_vm_create vc;
    memset(&vc, 0, sizeof(vc));
    if (xioctl(c, "VM_CREATE", DRM_IOCTL_XE_VM_CREATE, &vc))
        return -1;
    *vm = vc.vm_id;
    return 0;
}

static void vm_destroy(struct ctx *c, uint32_t *vm)
{
    if (!*vm)
        return;
    struct drm_xe_vm_destroy vd;
    memset(&vd, 0, sizeof(vd));
    vd.vm_id = *vm;
    cleanup_ioctl(c, "VM_DESTROY", DRM_IOCTL_XE_VM_DESTROY, &vd);
    *vm = 0;
}

/* ---- syncs and waits --------------------------------------------------------------------------------------------- */

/* The out-sync of one bind or exec: a syncobj, or a user fence that xe writes `value` into. `word` is the CPU view
 * the wait reads; `addr` is what the sync carries: the CPU pointer for VM_BIND, the word's GPU VA for EXEC. */
struct out_fence {
    enum fence_kind kind;
    uint32_t syncobj;
    volatile uint64_t *word;
    uint64_t value;
    uint64_t addr;
};

static void fill_sync(const struct out_fence *f, struct drm_xe_sync *s)
{
    memset(s, 0, sizeof(*s));
    s->flags = DRM_XE_SYNC_FLAG_SIGNAL;
    if (f->kind == FENCE_SYNCOBJ) {
        s->type = DRM_XE_SYNC_TYPE_SYNCOBJ;
        s->handle = f->syncobj;
    } else {
        s->type = DRM_XE_SYNC_TYPE_USER_FENCE;
        s->addr = f->addr;
        s->timeline_value = f->value;
    }
}

static int wait_fence(struct ctx *c, const char *op, const struct out_fence *f, uint64_t deadline)
{
    if (f->kind == FENCE_SYNCOBJ) {
        uint32_t handle = f->syncobj;
        struct drm_syncobj_wait w;
        memset(&w, 0, sizeof(w));
        w.handles = (uint64_t)(uintptr_t)&handle;
        w.count_handles = 1;
        w.timeout_nsec = (int64_t)deadline;
        w.flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL;
        return xioctl(c, op, DRM_IOCTL_SYNCOBJ_WAIT, &w);
    }
    struct drm_xe_wait_user_fence w;
    memset(&w, 0, sizeof(w));
    w.addr = (uint64_t)(uintptr_t)f->word;
    w.op = DRM_XE_UFENCE_WAIT_OP_EQ;
    w.flags = DRM_XE_UFENCE_WAIT_FLAG_ABSTIME;
    w.value = f->value;
    w.mask = ~0ull;
    w.timeout = (int64_t)deadline;
    return xioctl(c, op, DRM_IOCTL_XE_WAIT_USER_FENCE, &w);
}

/* ---- store ------------------------------------------------------------------------------------------------------- */

static uint32_t store_value(const struct drm_xe_engine_class_instance *e, unsigned rep, unsigned i)
{
    return 0xb5e00000u | ((uint32_t)(e->engine_class & 0xfu) << 16) | ((uint32_t)(e->engine_instance & 0xfu) << 12) |
           ((rep & 0xffu) << 4) | (i & 0xfu);
}

/* Writes the batch: MI_STORE_DATA_IMM of value(i) to TARGET_VA + 4i for i < 16 (dword or qword form), then
 * MI_BATCH_BUFFER_END, padded with MI_NOOP to an even dword count. Returns the dword count. */
static unsigned write_batch(uint32_t *b, const struct drm_xe_engine_class_instance *e, unsigned rep, int qword,
                            enum mutation mutate)
{
    unsigned n = 0;
    uint32_t opcode = mutate == MUTATE_OPCODE ? (0x21u << 23) : MI_STORE_DATA_IMM;
    uint64_t base = TARGET_VA + (mutate == MUTATE_ADDR ? 4u : 0u);
    unsigned step = qword ? 2u : 1u;
    for (unsigned i = 0; i < STORE_DWORDS; i += step) {
        uint32_t len = qword ? MI_SDI_NUM_QW(1u) : MI_SDI_NUM_DW(1u);
        if (mutate == MUTATE_LEN && i == 0)
            len += 1u;
        uint64_t addr = base + 4ull * i;
        b[n++] = opcode | len;
        b[n++] = (uint32_t)addr;
        b[n++] = (uint32_t)(addr >> 32);
        for (unsigned k = 0; k < step; k++) {
            uint32_t v = store_value(e, rep, i + k);
            if (mutate == MUTATE_VALUE && i + k == 7)
                v += 1u;
            b[n++] = v;
        }
    }
    b[n++] = MI_BATCH_BUFFER_END;
    if (n & 1u)
        b[n++] = MI_NOOP;
    return n;
}

static void write_barrier(void)
{
#if defined(__x86_64__)
    __asm__ volatile("sfence" ::: "memory");     /* drain WC buffers before the GPU reads the batch */
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

struct store_run {
    const struct drm_xe_engine_class_instance *engine;
    uint16_t caching;
    unsigned repeat;
    /* results */
    unsigned runs, mismatches, first_bad_index;
    uint32_t first_bad_value, first_bad_expected;
};

static void store_once(struct ctx *c, struct store_run *r)
{
    const struct options *o = c->opt;
    struct bo batch = {0}, target = {0};
    uint32_t vm = 0, queue = 0, sync_bind = 0, sync_exec = 0;
    uint16_t pat = r->caching == DRM_XE_GEM_CPU_CACHING_WB ? PAT_WB_COHERENT : PAT_UC;

    if (vm_create(c, &vm) || bo_create(c, &batch, STORE_BO_SIZE, r->caching) ||
        bo_create(c, &target, STORE_BO_SIZE, r->caching))
        goto out;
    if (o->fence == FENCE_SYNCOBJ && (syncobj_create(c, &sync_bind) || syncobj_create(c, &sync_exec)))
        goto out;
    volatile uint32_t *t = target.map;
    for (unsigned i = 0; i < STORE_BO_SIZE / 4u; i++)
        t[i] = POISON;

    struct drm_xe_vm_bind_op ops[2];
    memset(ops, 0, sizeof(ops));
    ops[0].obj = batch.handle;
    ops[0].range = STORE_BO_SIZE;
    ops[0].addr = BATCH_VA;
    ops[0].op = DRM_XE_VM_BIND_OP_MAP;
    ops[0].pat_index = pat;
    ops[1] = ops[0];
    ops[1].obj = target.handle;
    ops[1].addr = TARGET_VA;
    struct out_fence bind_fence = {o->fence, sync_bind, &c->ufence[0], 0xb5e2b1d000000001ull,
                                   (uint64_t)(uintptr_t)&c->ufence[0]};
    c->ufence[0] = 0;
    struct drm_xe_sync bind_sync;
    fill_sync(&bind_fence, &bind_sync);
    struct drm_xe_vm_bind vb;
    memset(&vb, 0, sizeof(vb));
    vb.vm_id = vm;
    vb.num_binds = 2;
    vb.vector_of_binds = (uint64_t)(uintptr_t)ops;
    vb.num_syncs = 1;
    vb.syncs = (uint64_t)(uintptr_t)&bind_sync;
    if (xioctl(c, "VM_BIND", DRM_IOCTL_XE_VM_BIND, &vb) ||
        wait_fence(c, "VM_BIND wait", &bind_fence, now_ns(c) + WAIT_MS * NS_PER_MS))
        goto out;

    struct drm_xe_exec_queue_create qc;
    memset(&qc, 0, sizeof(qc));
    struct drm_xe_engine_class_instance eci = *r->engine;
    qc.width = 1;
    qc.num_placements = 1;
    qc.vm_id = vm;
    qc.instances = (uint64_t)(uintptr_t)&eci;
    if (xioctl(c, "EXEC_QUEUE_CREATE", DRM_IOCTL_XE_EXEC_QUEUE_CREATE, &qc))
        goto out;
    queue = qc.exec_queue_id;

    for (unsigned rep = 0; rep < r->repeat; rep++) {
        if (rep) {
            for (unsigned i = 0; i < STORE_DWORDS + 1u; i++)
                t[i] = POISON;
        }
        volatile uint64_t *exec_word = (volatile uint64_t *)((uint8_t *)target.map + UFENCE_OFFSET);
        *exec_word = 0;
        write_batch(batch.map, r->engine, rep, o->qword, o->mutate);
        write_barrier();
        struct out_fence exec_fence = {o->fence, sync_exec, exec_word, 0xb5e2e0ec00000000ull | (rep + 1u),
                                       TARGET_VA + UFENCE_OFFSET};
        struct drm_xe_sync exec_sync;
        fill_sync(&exec_fence, &exec_sync);
        struct drm_xe_exec ex;
        memset(&ex, 0, sizeof(ex));
        ex.exec_queue_id = queue;
        ex.num_syncs = 1;
        ex.syncs = (uint64_t)(uintptr_t)&exec_sync;
        ex.address = BATCH_VA;
        ex.num_batch_buffer = 1;
        if (xioctl(c, "EXEC", DRM_IOCTL_XE_EXEC, &ex) ||
            wait_fence(c, "EXEC wait", &exec_fence, now_ns(c) + WAIT_MS * NS_PER_MS))
            goto out;
        if (o->fence == FENCE_UFENCE && *exec_word != exec_fence.value) {
            fail(c, EXIT_DATA, "ufence readback", 0, "the CPU mapping does not show the GPU's user-fence store");
            goto out;
        }
        r->runs++;
        for (unsigned i = 0; i <= STORE_DWORDS; i++) {
            uint32_t want = i < STORE_DWORDS ? store_value(r->engine, rep, i) : POISON;  /* dword 16: no overrun */
            uint32_t got = t[i];
            if (got == want)
                continue;
            if (!r->mismatches) {
                r->first_bad_index = i;
                r->first_bad_value = got;
                r->first_bad_expected = want;
            }
            r->mismatches++;
        }
        if (r->mismatches) {
            fail(c, EXIT_DATA, "readback", 0, "target dwords differ from the stored values");
            goto out;
        }
    }
out:
    /* §1 step 7 order: MUNMAP x2, GEM_CLOSE x2, EXEC_QUEUE_DESTROY, VM_DESTROY (plus the syncobjs) */
    bo_unmap(c, &batch);
    bo_unmap(c, &target);
    bo_close(c, &batch);
    if (o->mutate != MUTATE_LEAK)       /* the leak control keeps the target's handle open */
        bo_close(c, &target);
    if (queue) {
        struct drm_xe_exec_queue_destroy qd;
        memset(&qd, 0, sizeof(qd));
        qd.exec_queue_id = queue;
        cleanup_ioctl(c, "EXEC_QUEUE_DESTROY", DRM_IOCTL_XE_EXEC_QUEUE_DESTROY, &qd);
    }
    vm_destroy(c, &vm);
    syncobj_destroy(c, &sync_bind);
    syncobj_destroy(c, &sync_exec);
}

static void json_store_run(struct ctx *c, const struct store_run *r, int exit_code)
{
    char name[16];
    engine_name(r->engine, name, sizeof(name));
    bsxe_json_string(&c->j, "engine", name);
    bsxe_json_uint(&c->j, "gt", r->engine->gt_id);
    bsxe_json_string(&c->j, "caching", r->caching == DRM_XE_GEM_CPU_CACHING_WB ? "wb" : "wc");
    bsxe_json_uint(&c->j, "runs", r->runs);
    bsxe_json_uint(&c->j, "mismatches", r->mismatches);
    if (r->mismatches) {
        bsxe_json_uint(&c->j, "first_bad_index", r->first_bad_index);
        bsxe_json_hex(&c->j, "first_bad_value", r->first_bad_value);
        bsxe_json_hex(&c->j, "first_bad_expected", r->first_bad_expected);
    }
    if (exit_code >= 0)
        bsxe_json_int(&c->j, "exit", exit_code);
}

static int find_engine(const struct engine_list *list, const char *name)
{
    for (unsigned i = 0; i < list->count; i++) {
        char n[16];
        engine_name(&list->e[i], n, sizeof(n));
        if (!strcmp(n, name))
            return (int)i;
    }
    return -1;
}

static void cmd_store(struct ctx *c)
{
    struct engine_list engines;
    if (query_engines(c, &engines) || query_sysmem(c))
        return;
    int index = find_engine(&engines, c->opt->engine);
    if (index < 0) {
        fail(c, EXIT_SETUP, "DEVICE_QUERY", 0, "engine not listed by DEVICE_QUERY");
        return;
    }
    struct store_run r = {&engines.e[index], c->opt->caching, c->opt->repeat, 0, 0, 0, 0, 0};
    store_once(c, &r);
    json_store_run(c, &r, -1);          /* the record's own "exit" is the run's */
}

static void cmd_store_all(struct ctx *c)
{
    struct engine_list engines;
    if (query_engines(c, &engines) || query_sysmem(c))
        return;
    static const uint16_t cachings[2] = {DRM_XE_GEM_CPU_CACHING_WB, DRM_XE_GEM_CPU_CACHING_WC};
    unsigned passed = 0, total = 0;
    bsxe_json_begin_array(&c->j, "runs");
    for (unsigned i = 0; i < engines.count; i++) {
        if (engines.e[i].engine_class == DRM_XE_ENGINE_CLASS_VM_BIND)
            continue;
        for (unsigned k = 0; k < 2; k++) {
            /* each engine and caching is its own run: the first failure is kept, later runs still execute */
            int saved = c->exit_code, saved_errno = c->failed_errno;
            const char *saved_op = c->failed_op;
            char saved_reason[sizeof(c->reason)];
            memcpy(saved_reason, c->reason, sizeof(saved_reason));
            c->exit_code = EXIT_PASS;
            struct store_run r = {&engines.e[i], cachings[k], 1, 0, 0, 0, 0, 0};
            store_once(c, &r);
            int run_exit = c->exit_code;
            total++;
            passed += run_exit == EXIT_PASS;
            bsxe_json_begin_object(&c->j, NULL);
            json_store_run(c, &r, run_exit);
            bsxe_json_end_object(&c->j);
            if (saved != EXIT_PASS) {
                c->exit_code = saved;
                c->failed_errno = saved_errno;
                c->failed_op = saved_op;
                memcpy(c->reason, saved_reason, sizeof(saved_reason));
            }
            if (run_exit == EXIT_TIMEOUT)
                goto done;              /* a stuck engine: the device wedges at the job timeout; stop here */
        }
    }
done:
    bsxe_json_end_array(&c->j);
    bsxe_json_uint(&c->j, "passed", passed);
    bsxe_json_uint(&c->j, "total", total);
}

/* ---- query ------------------------------------------------------------------------------------------------------- */

static void cmd_query(struct ctx *c)
{
    char name[64] = {0}, date[64] = {0}, desc[128] = {0};
    struct drm_version v;
    memset(&v, 0, sizeof(v));
    if (xioctl(c, "VERSION", DRM_IOCTL_VERSION, &v))
        return;
    v.name_len = v.name_len < sizeof(name) - 1 ? v.name_len : sizeof(name) - 1;
    v.date_len = v.date_len < sizeof(date) - 1 ? v.date_len : sizeof(date) - 1;
    v.desc_len = v.desc_len < sizeof(desc) - 1 ? v.desc_len : sizeof(desc) - 1;
    v.name = name;
    v.date = date;
    v.desc = desc;
    if (xioctl(c, "VERSION", DRM_IOCTL_VERSION, &v))
        return;
    bsxe_json_begin_object(&c->j, "version");
    bsxe_json_int(&c->j, "major", v.version_major);
    bsxe_json_int(&c->j, "minor", v.version_minor);
    bsxe_json_int(&c->j, "patch", v.version_patchlevel);
    bsxe_json_string(&c->j, "name", name);
    bsxe_json_string(&c->j, "date", date);
    bsxe_json_string(&c->j, "desc", desc);
    bsxe_json_end_object(&c->j);

    struct drm_pciinfo pci;
    memset(&pci, 0, sizeof(pci));
    if (xioctl(c, "GET_PCIINFO", DRM_IOCTL_GET_PCIINFO, &pci))
        return;
    char bdf[32], id[16], sub[16];
    snprintf(bdf, sizeof(bdf), "%04x:%02x:%02x.%x", pci.domain, pci.bus, pci.dev, pci.func);
    snprintf(id, sizeof(id), "%04x:%04x", pci.vendor_id, pci.device_id);
    snprintf(sub, sizeof(sub), "%04x:%04x", pci.subvendor_id, pci.subdevice_id);
    bsxe_json_begin_object(&c->j, "pci");
    bsxe_json_string(&c->j, "bdf", bdf);
    bsxe_json_string(&c->j, "id", id);
    bsxe_json_string(&c->j, "subsystem", sub);
    bsxe_json_uint(&c->j, "revision", pci.revision_id);
    bsxe_json_end_object(&c->j);

    uint32_t size = 0;
    struct drm_xe_query_config *cfg = device_query(c, DRM_XE_DEVICE_QUERY_CONFIG, &size);
    if (!cfg)
        return;
    bsxe_json_begin_object(&c->j, "config");
    static const char *const config_names[] = {"rev_and_device_id", "flags", "min_alignment", "va_bits",
                                               "max_exec_queue_priority"};
    for (uint32_t i = 0; i < cfg->num_params && i < (size - sizeof(*cfg)) / sizeof(uint64_t); i++) {
        if (i < sizeof(config_names) / sizeof(config_names[0]))
            bsxe_json_hex(&c->j, config_names[i], cfg->info[i]);
    }
    bsxe_json_end_object(&c->j);
    free(cfg);

    struct engine_list engines;
    if (query_engines(c, &engines))
        return;
    bsxe_json_begin_array(&c->j, "engines");
    for (unsigned i = 0; i < engines.count; i++) {
        char n[16];
        engine_name(&engines.e[i], n, sizeof(n));
        bsxe_json_begin_object(&c->j, NULL);
        bsxe_json_string(&c->j, "name", n);
        bsxe_json_uint(&c->j, "class", engines.e[i].engine_class);
        bsxe_json_uint(&c->j, "instance", engines.e[i].engine_instance);
        bsxe_json_uint(&c->j, "gt", engines.e[i].gt_id);
        bsxe_json_end_object(&c->j);
    }
    bsxe_json_end_array(&c->j);

    struct drm_xe_query_mem_regions *mem = device_query(c, DRM_XE_DEVICE_QUERY_MEM_REGIONS, &size);
    if (!mem)
        return;
    bsxe_json_begin_array(&c->j, "mem_regions");
    for (uint32_t i = 0; i < mem->num_mem_regions && i < (size - sizeof(*mem)) / sizeof(mem->mem_regions[0]); i++) {
        const struct drm_xe_mem_region *m = &mem->mem_regions[i];
        bsxe_json_begin_object(&c->j, NULL);
        bsxe_json_string(&c->j, "class", m->mem_class == DRM_XE_MEM_REGION_CLASS_SYSMEM ? "sysmem" : "vram");
        bsxe_json_uint(&c->j, "instance", m->instance);
        bsxe_json_uint(&c->j, "min_page_size", m->min_page_size);
        bsxe_json_uint(&c->j, "total_size", m->total_size);
        bsxe_json_uint(&c->j, "used", m->used);
        bsxe_json_end_object(&c->j);
    }
    bsxe_json_end_array(&c->j);
    free(mem);

    struct drm_xe_query_gt_list *gts = device_query(c, DRM_XE_DEVICE_QUERY_GT_LIST, &size);
    if (!gts)
        return;
    bsxe_json_begin_array(&c->j, "gts");
    for (uint32_t i = 0; i < gts->num_gt && i < (size - sizeof(*gts)) / sizeof(gts->gt_list[0]); i++) {
        const struct drm_xe_gt *g = &gts->gt_list[i];
        char ip[24];
        snprintf(ip, sizeof(ip), "%u.%02u.%u", (unsigned)g->ip_ver_major, (unsigned)g->ip_ver_minor,
                 (unsigned)g->ip_ver_rev);
        bsxe_json_begin_object(&c->j, NULL);
        bsxe_json_uint(&c->j, "gt", g->gt_id);
        bsxe_json_string(&c->j, "type", g->type == DRM_XE_QUERY_GT_TYPE_MEDIA ? "media" : "main");
        bsxe_json_uint(&c->j, "tile", g->tile_id);
        bsxe_json_uint(&c->j, "reference_clock", g->reference_clock);
        bsxe_json_hex(&c->j, "near_mem_regions", g->near_mem_regions);
        bsxe_json_string(&c->j, "ip", ip);
        bsxe_json_end_object(&c->j);
    }
    bsxe_json_end_array(&c->j);
    free(gts);

    struct drm_xe_device_query q;
    memset(&q, 0, sizeof(q));
    q.query = DRM_XE_DEVICE_QUERY_HWCONFIG;
    if (xioctl(c, "DEVICE_QUERY", DRM_IOCTL_XE_DEVICE_QUERY, &q))
        return;
    bsxe_json_uint(&c->j, "hwconfig_size", q.size);
}

/* ---- timeout ----------------------------------------------------------------------------------------------------- */

static void cmd_timeout(struct ctx *c)
{
    const struct options *o = c->opt;
    uint32_t syncobj = 0;
    uint64_t budget = (uint64_t)o->ms * NS_PER_MS;
    int rc;
    uint64_t start;
    if (o->fence == FENCE_SYNCOBJ) {
        if (syncobj_create(c, &syncobj))
            return;
        struct drm_syncobj_wait w;
        memset(&w, 0, sizeof(w));
        w.handles = (uint64_t)(uintptr_t)&syncobj;
        w.count_handles = 1;
        /* no fence will ever be attached: WAIT_FOR_SUBMIT makes the wait block instead of failing EINVAL */
        w.flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT;
        start = now_ns(c);
        w.timeout_nsec = (int64_t)(start + budget);
        rc = raw_ioctl(c, DRM_IOCTL_SYNCOBJ_WAIT, &w);
    } else {
        c->ufence[0] = 0;
        struct drm_xe_wait_user_fence w;
        memset(&w, 0, sizeof(w));
        w.addr = (uint64_t)(uintptr_t)&c->ufence[0];
        w.op = DRM_XE_UFENCE_WAIT_OP_EQ;
        w.value = 1;
        w.mask = ~0ull;
        start = now_ns(c);
        w.flags = o->relative ? 0 : DRM_XE_UFENCE_WAIT_FLAG_ABSTIME;
        w.timeout = (int64_t)(o->relative ? budget : start + budget);
        rc = raw_ioctl(c, DRM_IOCTL_XE_WAIT_USER_FENCE, &w);
    }
    uint64_t elapsed = now_ns(c) - start;
    bsxe_json_string(&c->j, "fence", o->fence == FENCE_SYNCOBJ ? "syncobj" : "ufence");
    bsxe_json_string(&c->j, "deadline", o->relative ? "relative" : "absolute");
    bsxe_json_uint(&c->j, "timeout_ms", o->ms);
    bsxe_json_uint(&c->j, "elapsed_us", elapsed / 1000u);
    bsxe_json_int(&c->j, "wait_errno", rc);
    if (rc == 0)
        fail(c, EXIT_DATA, "wait", 0, "a wait on a fence nothing signals returned 0");
    else if (rc != ETIME)
        fail(c, errno_exit(rc), "wait", rc, "expected ETIME (101)");
    else if (elapsed + 2u * NS_PER_MS < budget)
        fail(c, EXIT_DATA, "wait", rc, "ETIME before the deadline");
    else if (elapsed > budget + TIMEOUT_SLACK_MS * NS_PER_MS)
        fail(c, EXIT_DATA, "wait", rc, "deadline-overrun");
    syncobj_destroy(c, &syncobj);
}

/* ---- refusals ---------------------------------------------------------------------------------------------------- */

struct refusal {
    const char *name;
    unsigned long cmd;
    void *arg;
    int expected;
};

static void cmd_refusals(struct ctx *c)
{
    uint32_t vm = 0, syncobj = 0;
    struct bo bo = {0};
    void *page = NULL;
    if (query_sysmem(c) || vm_create(c, &vm) || syncobj_create(c, &syncobj) ||
        bo_create(c, &bo, 4096, DRM_XE_GEM_CPU_CACHING_WB))
        goto out;
    if (posix_memalign(&page, 4096, 4096)) {
        page = NULL;
        fail(c, EXIT_SETUP, "posix_memalign", ENOMEM, NULL);
        goto out;
    }
    memset(page, 0, 4096);

    struct drm_xe_vm_bind userptr;
    memset(&userptr, 0, sizeof(userptr));
    userptr.vm_id = vm;
    userptr.num_binds = 1;
    userptr.bind.op = DRM_XE_VM_BIND_OP_MAP_USERPTR;
    userptr.bind.userptr = (uint64_t)(uintptr_t)page;
    userptr.bind.range = 4096;
    userptr.bind.addr = 0x300000;
    userptr.bind.pat_index = PAT_WB_COHERENT;
    /* E-D2-BINDFLAGS refuses only PREFETCH (DUMPABLE, UNMAP_ALL and NULL binds are allowed, as ANV needs them) */
    struct drm_xe_vm_bind prefetch;
    memset(&prefetch, 0, sizeof(prefetch));
    prefetch.vm_id = vm;
    prefetch.num_binds = 1;
    prefetch.bind.op = DRM_XE_VM_BIND_OP_PREFETCH;
    prefetch.bind.range = 4096;
    prefetch.bind.addr = 0x400000;
    prefetch.bind.pat_index = PAT_WB_COHERENT;
    /* E-D2-VMFLAGS: a fault-mode VM (LR_MODE too, so stock xe's only objection would be has_usm) */
    struct drm_xe_vm_create fault_vm;
    memset(&fault_vm, 0, sizeof(fault_vm));
    fault_vm.flags = DRM_XE_VM_CREATE_FLAG_LR_MODE | DRM_XE_VM_CREATE_FLAG_FAULT_MODE;
    struct drm_xe_observation_param observation;
    memset(&observation, 0, sizeof(observation));
    struct drm_prime_handle prime = {bo.handle, 0, -1};
    struct drm_prime_handle prime_in = {0, 0, -1};
    struct drm_syncobj_handle sync_fd = {syncobj, 0, -1, 0};
    struct drm_syncobj_eventfd eventfd = {syncobj, 0, 0, -1, 0};
    static _Alignas(8) uint8_t big[8192];
    memset(big, 0, sizeof(big));
    /* commands the vendored headers do not define: oversized, direction-flipped, size+8, unknown numbers */
    const unsigned long query_word = DRM_IOCTL_XE_DEVICE_QUERY;
    const unsigned long oversized = _IOWR(DRM_IOCTL_BASE, DRM_COMMAND_BASE + DRM_XE_DEVICE_QUERY, uint8_t[4104]);
    const unsigned long flipped = (query_word & ~(unsigned long)IOC_DIRMASK) | IOC_OUT;
    const unsigned long size_plus_8 = (query_word & ~((unsigned long)IOCPARM_MASK << 16)) |
                                      ((unsigned long)(IOCPARM_LEN(query_word) + 8u) << 16);
    const unsigned long unknown_xe = _IOWR(DRM_IOCTL_BASE, DRM_COMMAND_BASE + 0x3f, struct drm_xe_device_query);
    const unsigned long unknown_n = _IOWR('N', 0x47, struct nmx_drm_munmap);

    /* §5.2.3 in rule order. SYSFS_GET/PUT carry a 4168-byte struct, so rule 1 (size > 4096: ENOTTY) answers them
     * before rule 9 (ENOTSUP) is reached; see the T1 report's addendum proposal. */
    const struct refusal cases[] = {
        {"vm-bind-userptr", DRM_IOCTL_XE_VM_BIND, &userptr, 0},   /* xe's own path since D3 (no E-D2-USERPTR) */
        {"vm-bind-prefetch", DRM_IOCTL_XE_VM_BIND, &prefetch, EOPNOTSUPP},
        {"vm-create-fault-mode", DRM_IOCTL_XE_VM_CREATE, &fault_vm, EOPNOTSUPP},
        {"observation", DRM_IOCTL_XE_OBSERVATION, &observation, EACCES},
        {"prime-handle-to-fd", DRM_IOCTL_PRIME_HANDLE_TO_FD, &prime, EOPNOTSUPP},
        {"prime-fd-to-handle", DRM_IOCTL_PRIME_FD_TO_HANDLE, &prime_in, EOPNOTSUPP},
        {"syncobj-handle-to-fd", DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &sync_fd, EOPNOTSUPP},
        {"syncobj-eventfd", DRM_IOCTL_SYNCOBJ_EVENTFD, &eventfd, EOPNOTSUPP},
        {"sysfs-get", NMX_DRM_IOCTL_SYSFS_GET, big, ENOTTY},
        {"sysfs-put", NMX_DRM_IOCTL_SYSFS_PUT, big, ENOTTY},
        {"oversized", oversized, big, ENOTTY},
        {"direction-flipped", flipped, big, ENOTTY},
        {"size-plus-8", size_plus_8, big, ENOTTY},
        {"unknown-xe", unknown_xe, big, ENOTTY},
        {"unknown-n", unknown_n, big, ENOTTY},
    };
    unsigned matched = 0, total = (unsigned)(sizeof(cases) / sizeof(cases[0]));
    bsxe_json_begin_array(&c->j, "cases");
    for (unsigned i = 0; i < total; i++) {
        int rc = raw_ioctl(c, cases[i].cmd, cases[i].arg);
        bsxe_json_begin_object(&c->j, NULL);
        bsxe_json_string(&c->j, "name", cases[i].name);
        bsxe_json_hex(&c->j, "cmd", cases[i].cmd);
        bsxe_json_int(&c->j, "expected", cases[i].expected);
        bsxe_json_int(&c->j, "errno", rc);
        bsxe_json_end_object(&c->j);
        if (rc == 0 && cases[i].arg == &userptr) {
            /* the host-memory bind WindowServer makes: it must unbind too, before the page is freed */
            struct drm_xe_vm_bind ub = userptr;
            ub.bind.op = DRM_XE_VM_BIND_OP_UNMAP;
            ub.bind.userptr = 0;
            int urc = raw_ioctl(c, DRM_IOCTL_XE_VM_BIND, &ub);
            if (urc)
                fail(c, errno_exit(urc), "vm-bind-userptr unmap", urc, "the userptr binding did not unbind");
        }
        if (rc == cases[i].expected) {
            matched++;
            continue;
        }
        if (rc == 0 && cases[i].arg == &prime && prime.fd >= 0)
            close(prime.fd);            /* an fd the kernel was not supposed to make */
        if (rc == 0 && cases[i].arg == &sync_fd && sync_fd.fd >= 0)
            close(sync_fd.fd);
        if (rc == 0 && cases[i].arg == &fault_vm)
            vm_destroy(c, &fault_vm.vm_id);     /* a VM the D2 rule was supposed to refuse */
        if (cases[i].arg == &userptr)
            fail(c, errno_exit(rc), cases[i].name, rc, "the userptr bind failed");   /* an ioctl error, not a refusal */
        else
            fail(c, EXIT_DATA, cases[i].name, rc, "errno differs from §5.2.3");
    }
    bsxe_json_end_array(&c->j);
    bsxe_json_uint(&c->j, "matched", matched);
    bsxe_json_uint(&c->j, "total", total);
out:
    bo_unmap(c, &bo);
    bo_close(c, &bo);
    vm_destroy(c, &vm);         /* also drops any binding a refusal failed to refuse */
    syncobj_destroy(c, &syncobj);
    free(page);
}

/* ---- pressure ---------------------------------------------------------------------------------------------------- */

/* §8.3: every *-live counter must return to its value; the TTM page and page-pool counters may grow after the
 * first round (pools and caches), which the harness's multi-round rule judges, not this check. */
static int live_counters_equal(const struct bsxe_stats *a, const struct bsxe_stats *b, const char **which)
{
    for (unsigned i = 0; i < a->count; i++) {
        size_t n = strlen(a->items[i].name);
        if (n < 5 || strcmp(a->items[i].name + n - 5, "-live") != 0 ||
            !strcmp(a->items[i].name, "ttm-pages-live") || !strcmp(a->items[i].name, "page-pool-live"))
            continue;
        if (bsxe_stats_get(b, a->items[i].name, INT64_MIN) != a->items[i].value) {
            *which = a->items[i].name;
            return 0;
        }
    }
    return 1;
}

/* Counters after the last change: a lagging source (the registry dictionary) is read again after its lag. */
static int snapshot(struct ctx *c, struct bsxe_stats *out)
{
    int rc = c->io->ops->stats(c->io, out);
    if (rc || !out->lag_ms)
        return rc;
    c->io->ops->sleep_ms(c->io, out->lag_ms);
    return c->io->ops->stats(c->io, out);
}

/* xe frees a destroyed VM's own objects (page tables, its kernel queue) from a worker, so the counters read right
 * after VM_DESTROY can still be above the round's start (b19: bo-live 22, execq-live 2 against 21/1 once settled).
 * Poll until they return to the starting values, up to SETTLE_MS in SETTLE_STEP_MS steps; the verdict is the last
 * read, a leak only if they never settle. */
#define SETTLE_MS 2000u
#define SETTLE_STEP_MS 50u
static int settle(struct ctx *c, const struct bsxe_stats *base, struct bsxe_stats *now, const char **which)
{
    int rc = snapshot(c, now);
    if (rc)
        return rc;
    for (unsigned waited = 0; waited < SETTLE_MS && !live_counters_equal(base, now, which); waited += SETTLE_STEP_MS) {
        c->io->ops->sleep_ms(c->io, SETTLE_STEP_MS);
        if ((rc = snapshot(c, now)))
            return rc;
    }
    return 0;
}

static void cmd_pressure(struct ctx *c)
{
    const struct options *o = c->opt;
    uint64_t total = (uint64_t)o->mib << 20;
    unsigned chunks = (unsigned)((total + PRESSURE_CHUNK - 1) / PRESSURE_CHUNK);
    struct bo *bos = calloc(chunks, sizeof(*bos));
    unsigned *bound = calloc(chunks, sizeof(*bound));
    struct bsxe_stats base;
    int have_base = 0;
    unsigned rounds_done = 0;
    uint64_t start = now_ns(c);
    if (!bos || !bound) {
        fail(c, EXIT_SETUP, "calloc", ENOMEM, NULL);
        goto done;
    }
    if (query_sysmem(c))
        goto done;
    have_base = snapshot(c, &base) == 0;
    bsxe_json_begin_array(&c->j, "rounds");
    for (unsigned round = 0; round < o->rounds && c->exit_code == EXIT_PASS; round++) {
        uint32_t vm = 0, sync = 0;
        unsigned made = 0;
        if (vm_create(c, &vm) || syncobj_create(c, &sync))
            goto round_end;
        for (; made < chunks; made++) {
            uint64_t size = total - (uint64_t)made * PRESSURE_CHUNK;
            size = size < PRESSURE_CHUNK ? size : PRESSURE_CHUNK;
            if (bo_create(c, &bos[made], size, DRM_XE_GEM_CPU_CACHING_WB)) {
                made++;                 /* a partly made object still needs its teardown */
                goto round_end;
            }
            struct drm_xe_sync s;
            struct out_fence f = {FENCE_SYNCOBJ, sync, NULL, 0, 0};
            fill_sync(&f, &s);
            struct drm_xe_vm_bind vb;
            memset(&vb, 0, sizeof(vb));
            vb.vm_id = vm;
            vb.num_binds = 1;
            vb.bind.obj = bos[made].handle;
            vb.bind.range = size;
            vb.bind.addr = PRESSURE_VA + (uint64_t)made * PRESSURE_CHUNK;
            vb.bind.op = DRM_XE_VM_BIND_OP_MAP;
            vb.bind.pat_index = PAT_WB_COHERENT;
            vb.num_syncs = 1;
            vb.syncs = (uint64_t)(uintptr_t)&s;
            if (xioctl(c, "VM_BIND", DRM_IOCTL_XE_VM_BIND, &vb)) {
                made++;
                goto round_end;
            }
            bound[made] = 1;
            if (wait_fence(c, "VM_BIND wait", &f, now_ns(c) + WAIT_MS * NS_PER_MS)) {
                made++;
                goto round_end;
            }
            /* touch: one dword per page, then read every one back */
            volatile uint32_t *p = bos[made].map;
            for (uint64_t off = 0; off < size; off += 4096)
                p[off / 4] = (uint32_t)((round << 24) ^ (made << 12) ^ (off >> 12));
            for (uint64_t off = 0; off < size; off += 4096) {
                if (p[off / 4] != (uint32_t)((round << 24) ^ (made << 12) ^ (off >> 12))) {
                    fail(c, EXIT_DATA, "touch", 0, "CPU readback of a mapped object differs");
                    made++;
                    goto round_end;
                }
            }
            if ((now_ns(c) - start) / NS_PER_MS > RUN_BUDGET_MS) {
                fail(c, EXIT_TIMEOUT, "pressure", 0, "run-budget");
                made++;
                goto round_end;
            }
        }
    round_end:
        for (unsigned k = 0; k < made; k++) {
            if (bound[k]) {
                struct drm_xe_vm_bind ub;
                memset(&ub, 0, sizeof(ub));
                ub.vm_id = vm;
                ub.num_binds = 1;
                ub.bind.op = DRM_XE_VM_BIND_OP_UNMAP;
                ub.bind.range = bos[k].size;
                ub.bind.addr = PRESSURE_VA + (uint64_t)k * PRESSURE_CHUNK;
                ub.bind.pat_index = PAT_WB_COHERENT;
                cleanup_ioctl(c, "VM_BIND unmap", DRM_IOCTL_XE_VM_BIND, &ub);
                bound[k] = 0;
            }
            bo_unmap(c, &bos[k]);
            bo_close(c, &bos[k]);
        }
        vm_destroy(c, &vm);
        syncobj_destroy(c, &sync);
        if (c->exit_code == EXIT_PASS)
            rounds_done++;
        struct bsxe_stats now;
        const char *which = NULL;
        int have_now = have_base && settle(c, &base, &now, &which) == 0;
        int steady = !have_now || live_counters_equal(&base, &now, &which);
        bsxe_json_begin_object(&c->j, NULL);
        bsxe_json_uint(&c->j, "round", round);
        bsxe_json_uint(&c->j, "objects", made);
        if (have_now) {
            bsxe_json_int(&c->j, "bo_bytes_live", bsxe_stats_get(&now, "bo-bytes-live", -1));
            bsxe_json_bool(&c->j, "live_steady", steady);
        }
        bsxe_json_end_object(&c->j);
        if (!steady)
            fail(c, EXIT_DATA, "pressure", 0, which);
    }
    bsxe_json_end_array(&c->j);
done:
    bsxe_json_uint(&c->j, "mib", o->mib);
    bsxe_json_uint(&c->j, "rounds_requested", o->rounds);
    bsxe_json_uint(&c->j, "rounds_done", rounds_done);
    bsxe_json_uint(&c->j, "chunk_bytes", PRESSURE_CHUNK);
    free(bos);
    free(bound);
}

/* ---- command line ------------------------------------------------------------------------------------------------ */

static const char usage_text[] =
    "usage: bsxe-xe [--device PATH | --iokit"
#ifdef BSXE_WITH_FAKE
    " | --fake SPEC"
#endif
    "] COMMAND [options]\n"
    "  query\n"
    "  store --engine <rcs|bcs|vcs|vecs|ccs><n> --caching wb|wc [--fence syncobj|ufence] [--sdi dword|qword]"
    " [--repeat N]\n"
    "  store-all [--fence syncobj|ufence] [--sdi dword|qword]\n"
    "  timeout [--fence syncobj|ufence] [--ms 1..1000] [--relative]   (--relative: ufence only)\n"
    "  pressure --mib 1..1024 --rounds 1..16\n"
    "  refusals\n"
#ifdef BSXE_WITH_FAKE
    "  store/store-all: [--mutate opcode|len|value|addr|leak] (mutation controls, fake builds only)\n"
#endif
    ;

static int parse_uint(const char *text, unsigned min, unsigned max, unsigned *out)
{
    if (!text || !*text)
        return -1;
    char *end = NULL;
    errno = 0;
    unsigned long v = strtoul(text, &end, 10);
    if (errno || *end || text[0] == '-' || v < min || v > max)
        return -1;
    *out = (unsigned)v;
    return 0;
}

/* 0, or -1 with a message in why. */
static int parse_args(int argc, char **argv, struct options *o, const char **why)
{
    memset(o, 0, sizeof(*o));
    o->device = "/dev/dri/renderD128";
    o->repeat = 1;
    o->ms = 100;
    o->fence = FENCE_SYNCOBJ;
    int i = 1;
    for (; i < argc && argv[i][0] == '-'; i++) {
        if (!strcmp(argv[i], "--device") && i + 1 < argc) {
            o->device = argv[++i];
        } else if (!strcmp(argv[i], "--iokit")) {
            o->iokit = 1;
#ifdef BSXE_WITH_FAKE
        } else if (!strcmp(argv[i], "--fake") && i + 1 < argc) {
            o->fake = argv[++i];
#endif
        } else {
            *why = "unknown global option";
            return -1;
        }
    }
    if (i >= argc) {
        *why = "no command";
        return -1;
    }
    o->command = argv[i++];
    static const char *const commands[] = {"query", "store", "store-all", "timeout", "pressure", "refusals"};
    int known = 0;
    for (size_t k = 0; k < sizeof(commands) / sizeof(commands[0]); k++)
        known |= !strcmp(o->command, commands[k]);
    if (!known) {
        *why = "unknown command";
        return -1;
    }
    int is_store = !strcmp(o->command, "store"), is_all = !strcmp(o->command, "store-all");
    int is_timeout = !strcmp(o->command, "timeout"), is_pressure = !strcmp(o->command, "pressure");
    int have_fence = 0;
    for (; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (is_store && !strcmp(a, "--engine") && v) {
            o->engine = v;
        } else if (is_store && !strcmp(a, "--caching") && v) {
            if (!strcmp(v, "wb"))
                o->caching = DRM_XE_GEM_CPU_CACHING_WB;
            else if (!strcmp(v, "wc"))
                o->caching = DRM_XE_GEM_CPU_CACHING_WC;
            else
                return *why = "--caching takes wb or wc", -1;
        } else if ((is_store || is_all || is_timeout) && !strcmp(a, "--fence") && v) {
            if (!strcmp(v, "syncobj"))
                o->fence = FENCE_SYNCOBJ;
            else if (!strcmp(v, "ufence"))
                o->fence = FENCE_UFENCE;
            else
                return *why = "--fence takes syncobj or ufence", -1;
            have_fence = 1;
        } else if ((is_store || is_all) && !strcmp(a, "--sdi") && v) {
            if (!strcmp(v, "dword") || !strcmp(v, "qword"))
                o->qword = v[0] == 'q';
            else
                return *why = "--sdi takes dword or qword", -1;
        } else if (is_store && !strcmp(a, "--repeat") && v) {
            if (parse_uint(v, 1, 100, &o->repeat))
                return *why = "--repeat takes 1..100", -1;
        } else if (is_timeout && !strcmp(a, "--ms") && v) {
            if (parse_uint(v, 1, 1000, &o->ms))
                return *why = "--ms takes 1..1000", -1;
        } else if (is_timeout && !strcmp(a, "--relative")) {
            o->relative = 1;
            continue;
        } else if (is_pressure && !strcmp(a, "--mib") && v) {
            if (parse_uint(v, 1, PRESSURE_MAX_MIB, &o->mib))
                return *why = "--mib takes 1..1024", -1;
        } else if (is_pressure && !strcmp(a, "--rounds") && v) {
            if (parse_uint(v, 1, PRESSURE_MAX_ROUNDS, &o->rounds))
                return *why = "--rounds takes 1..16", -1;
#ifdef BSXE_WITH_FAKE
        } else if ((is_store || is_all) && !strcmp(a, "--mutate") && v) {
            o->mutate = !strcmp(v, "opcode") ? MUTATE_OPCODE : !strcmp(v, "len") ? MUTATE_LEN
                      : !strcmp(v, "value") ? MUTATE_VALUE : !strcmp(v, "addr") ? MUTATE_ADDR
                      : !strcmp(v, "leak") ? MUTATE_LEAK : MUTATE_NONE;
            if (o->mutate == MUTATE_NONE)
                return *why = "--mutate takes opcode, len, value, addr or leak", -1;
#endif
        } else {
            *why = "unknown or incomplete option";
            return -1;
        }
        i++;                            /* every option but --relative takes a value */
    }
    if (is_store && (!o->engine || !o->caching))
        return *why = "store needs --engine and --caching", -1;
    if (is_pressure && (!o->mib || !o->rounds))
        return *why = "pressure needs --mib and --rounds", -1;
    if (o->relative && (!have_fence || o->fence != FENCE_UFENCE))
        return *why = "--relative needs --fence ufence (syncobj waits are always absolute)", -1;
    if (o->iokit && o->fake)
        return *why = "--iokit and --fake exclude each other", -1;
    return 0;
}

static void json_stats(struct bsxe_json *j, const char *key, const struct bsxe_stats *s)
{
    bsxe_json_begin_object(j, key);
    for (unsigned i = 0; i < s->count; i++)
        bsxe_json_int(j, s->items[i].name, s->items[i].value);
    bsxe_json_end_object(j);
}

static int emit(struct ctx *c)
{
    static const char *const results[] = {"pass", "?", "usage", "setup", "timeout", "wrong-data", "refused"};
    bsxe_json_string(&c->j, "result", results[c->exit_code]);
    bsxe_json_int(&c->j, "exit", c->exit_code);
    if (c->exit_code != EXIT_PASS) {
        bsxe_json_string(&c->j, "failed_op", c->failed_op ? c->failed_op : "");
        bsxe_json_int(&c->j, "errno", c->failed_errno);
        bsxe_json_string(&c->j, "reason", c->reason);
    }
    bsxe_json_end_object(&c->j);
    const char *text = bsxe_json_finish(&c->j);
    if (text)
        printf("%s\n", text);
    else
        printf("{\"tool\":\"bsxe-xe\",\"result\":\"setup\",\"exit\":3,\"reason\":\"result record lost\"}\n");
    fflush(stdout);
    bsxe_json_free(&c->j);
    return text ? c->exit_code : EXIT_SETUP;
}

int main(int argc, char **argv)
{
    static struct ctx c;                /* static: the user-fence words must outlive the node */
    struct options opt;
    const char *why = NULL;
    bsxe_json_init(&c.j);
    bsxe_json_begin_object(&c.j, NULL);
    bsxe_json_string(&c.j, "tool", "bsxe-xe");
    bsxe_json_int(&c.j, "tool_version", TOOL_VERSION);
    if (parse_args(argc, argv, &opt, &why)) {
        fputs(usage_text, stderr);
        bsxe_json_string(&c.j, "cmd", argc > 1 ? argv[argc - 1] : "");
        fail(&c, EXIT_USAGE, "args", 0, why);
        return emit(&c);
    }
    c.opt = &opt;
    bsxe_json_string(&c.j, "cmd", opt.command);
    const char *transport = opt.fake ? "fake" : opt.iokit ? "iokit" : "fd";
    bsxe_json_string(&c.j, "transport", transport);
    if (!opt.fake && !opt.iokit)
        bsxe_json_string(&c.j, "node", opt.device);
    if (opt.mutate != MUTATE_NONE) {
        static const char *const names[] = {"none", "opcode", "len", "value", "addr", "leak"};
        bsxe_json_string(&c.j, "mutate", names[opt.mutate]);
    }
    int rc;
#ifdef BSXE_WITH_FAKE
    char err[128] = {0};
    if (opt.fake) {
        rc = bsxe_io_open_fake(opt.fake, &c.io, err, sizeof(err));
        if (rc == EINVAL && err[0]) {
            fail(&c, EXIT_USAGE, "args", 0, err);
            return emit(&c);
        }
    } else
#endif
        rc = opt.iokit ? bsxe_io_open_iokit(&c.io) : bsxe_io_open_fd(opt.device, &c.io);
    if (rc) {
        fail(&c, errno_exit(rc), "open", rc, NULL);
        return emit(&c);
    }
    struct bsxe_stats before, after;
    int have_stats = snapshot(&c, &before) == 0;
    uint64_t start = now_ns(&c);
    if (!strcmp(opt.command, "query"))
        cmd_query(&c);
    else if (!strcmp(opt.command, "store"))
        cmd_store(&c);
    else if (!strcmp(opt.command, "store-all"))
        cmd_store_all(&c);
    else if (!strcmp(opt.command, "timeout"))
        cmd_timeout(&c);
    else if (!strcmp(opt.command, "pressure"))
        cmd_pressure(&c);
    else
        cmd_refusals(&c);
    bsxe_json_uint(&c.j, "run_us", (now_ns(&c) - start) / 1000u);
    if (!strcmp(opt.command, "store") || !strcmp(opt.command, "store-all")) {
        bsxe_json_string(&c.j, "fence", opt.fence == FENCE_SYNCOBJ ? "syncobj" : "ufence");
        bsxe_json_string(&c.j, "sdi", opt.qword ? "qword" : "dword");
    }
    bsxe_json_uint(&c.j, "cleanup_errors", c.cleanup_errors);
    bsxe_json_uint(&c.j, "eintr_retries", c.eintr_retries);
    if (have_stats && snapshot(&c, &after) == 0) {
        const char *which = NULL;
        int steady = live_counters_equal(&before, &after, &which);
        json_stats(&c.j, "stats_before", &before);
        json_stats(&c.j, "stats_after", &after);
        bsxe_json_bool(&c.j, "leak", !steady);
        if (!steady)
            fail(&c, EXIT_DATA, "leak", 0, which);
    }
    c.io->ops->close(c.io);
    return emit(&c);
}
