/*
 * Host unit tests of the xe drm-shim adapter (xe_noop_drm_shim.c on the fake xe), without Mesa: the parts the
 * adapter adds on top of the fake, each against the Linux 6.14 rule it implements (drm_syncobj.c, xe_vm.c
 * vm_bind_ioctl_check_args, xe_exec_queue.c, xe_query.c). Prints one JSON line {"PASS": n, "FAIL": m}.
 */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

#include "../../include/bsxe_drm_uapi.h"
#include "../../include/uapi/drm/drm.h"
#include "../../include/uapi/drm/xe_drm.h"
#include "../xe_shim.h"

static unsigned pass, fail;

#define CHECK(cond, ...)                                                                                              \
    do {                                                                                                              \
        if (cond) {                                                                                                   \
            pass++;                                                                                                   \
        } else {                                                                                                      \
            fail++;                                                                                                   \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                                                      \
            fprintf(stderr, __VA_ARGS__);                                                                             \
            fputc('\n', stderr);                                                                                      \
        }                                                                                                             \
    } while (0)

#define EQ(got, want) CHECK((long long)(got) == (long long)(want), "%s = %lld, want %lld", #got, (long long)(got), \
                            (long long)(want))

static struct xe_shim_file *F;

static int io(unsigned long cmd, void *arg)
{
    return xe_shim_ioctl(F, cmd, arg);
}

static uint64_t U(const void *p)
{
    return (uint64_t)(uintptr_t)p;
}

/* The kernel clock deadlines are absolute on (A-K2-8): CLOCK_UPTIME_RAW = mach_absolute_time = NullMoth ktime_get. */
static int64_t now_kernel(void)
{
    return (int64_t)clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static uint32_t syncobj(uint32_t flags)
{
    struct drm_syncobj_create c = {.flags = flags};
    EQ(io(DRM_IOCTL_SYNCOBJ_CREATE, &c), 0);
    return c.handle;
}

static int tl_signal(uint32_t h, uint64_t point)
{
    struct drm_syncobj_timeline_array a = {.handles = U(&h), .points = U(&point), .count_handles = 1};
    return io(DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, &a);
}

static uint64_t tl_query(uint32_t h)
{
    uint64_t point = ~0ull;
    struct drm_syncobj_timeline_array a = {.handles = U(&h), .points = U(&point), .count_handles = 1};
    EQ(io(DRM_IOCTL_SYNCOBJ_QUERY, &a), 0);
    return point;
}

static int tl_wait(uint32_t h, uint64_t point, int64_t timeout, uint32_t flags)
{
    struct drm_syncobj_timeline_wait w = {.handles = U(&h), .points = U(&point), .timeout_nsec = timeout,
                                          .count_handles = 1, .flags = flags};
    return io(DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, &w);
}

static int bin_wait(uint32_t h, int64_t timeout, uint32_t flags)
{
    struct drm_syncobj_wait w = {.handles = U(&h), .timeout_nsec = timeout, .count_handles = 1, .flags = flags};
    return io(DRM_IOCTL_SYNCOBJ_WAIT, &w);
}

static long long fake(const char *name)
{
    long long v = -1;
    EQ(xe_shim_fake_stat(F, name, &v), 0);
    return v;
}

static void test_syncobjs(void)
{
    uint32_t s = syncobj(0);
    EQ(tl_query(s), 0);
    EQ(tl_signal(s, 5), 0);
    EQ(tl_query(s), 5);
    EQ(tl_wait(s, 3, 0, 0), 0);
    EQ(tl_wait(s, 5, 0, 0), 0);
    EQ(tl_wait(s, 7, 0, 0), EINVAL);                                   /* not submitted, no WAIT_FOR_SUBMIT */
    EQ(tl_wait(s, 7, 0, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT), ETIME); /* past deadline: polled once */
    int64_t t0 = now_kernel();
    EQ(tl_wait(s, 7, t0 + 20000000, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT), ETIME); /* waits ~20 ms */
    int64_t waited = now_kernel() - t0;
    /* on the kernel clock: not cut short, and not stretched to the 2 s cap by another clock's offset */
    CHECK(waited >= 20000000 && waited < 1000000000, "20 ms kernel-clock deadline waited %lld ns", (long long)waited);

    uint32_t b = syncobj(0);
    EQ(bin_wait(b, 0, 0), EINVAL);                                     /* no fence */
    EQ(bin_wait(b, 0, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT), ETIME);
    struct drm_syncobj_array arr = {.handles = U(&b), .count_handles = 1};
    EQ(io(DRM_IOCTL_SYNCOBJ_SIGNAL, &arr), 0);
    EQ(bin_wait(b, INT64_MAX, 0), 0);
    EQ(io(DRM_IOCTL_SYNCOBJ_RESET, &arr), 0);
    EQ(bin_wait(b, 0, 0), EINVAL);
    uint32_t c = syncobj(DRM_SYNCOBJ_CREATE_SIGNALED);
    EQ(bin_wait(c, 0, 0), 0);
    uint32_t two[2] = {b, c};
    struct drm_syncobj_wait any = {.handles = U(two), .count_handles = 2,
                                   .flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT};
    EQ(io(DRM_IOCTL_SYNCOBJ_WAIT, &any), 0);
    EQ(any.first_signaled, 1);
    any.flags |= DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL;
    EQ(io(DRM_IOCTL_SYNCOBJ_WAIT, &any), ETIME);

    /* transfer: timeline point 5 into binary b, then a deferred transfer of point 10 */
    struct drm_syncobj_transfer t = {.src_handle = s, .dst_handle = b, .src_point = 5};
    EQ(io(DRM_IOCTL_SYNCOBJ_TRANSFER, &t), 0);
    EQ(bin_wait(b, 0, 0), 0);
    t.src_point = 10;
    EQ(io(DRM_IOCTL_SYNCOBJ_TRANSFER, &t), EINVAL);                    /* point 10 not submitted */
    t.flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT;
    EQ(io(DRM_IOCTL_SYNCOBJ_TRANSFER, &t), 0);                         /* pending job */
    EQ(bin_wait(b, 0, 0), ETIME);                                      /* fence present, unsignalled */
    EQ(tl_signal(s, 10), 0);
    EQ(bin_wait(b, 0, 0), 0);

    struct drm_syncobj_destroy d = {.handle = 999};
    EQ(io(DRM_IOCTL_SYNCOBJ_DESTROY, &d), EINVAL);
    uint32_t handles[3] = {s, b, c};
    for (int i = 0; i < 3; i++) {
        d.handle = handles[i];
        EQ(io(DRM_IOCTL_SYNCOBJ_DESTROY, &d), 0);
    }
}

static uint32_t vm_create(void)
{
    struct drm_xe_vm_create c = {0};
    EQ(io(DRM_IOCTL_XE_VM_CREATE, &c), 0);
    return c.vm_id;
}

static uint32_t bo_create(uint64_t size)
{
    struct drm_xe_gem_create c = {.size = size, .placement = 1, .cpu_caching = DRM_XE_GEM_CPU_CACHING_WB};
    EQ(io(DRM_IOCTL_XE_GEM_CREATE, &c), 0);
    return c.handle;
}

static int bind1(uint32_t vm, uint32_t queue, struct drm_xe_vm_bind_op op, const struct drm_xe_sync *syncs,
                 uint32_t nsyncs)
{
    struct drm_xe_vm_bind a = {.vm_id = vm, .exec_queue_id = queue, .num_binds = 1, .bind = op,
                               .num_syncs = nsyncs, .syncs = U(syncs)};
    return io(DRM_IOCTL_XE_VM_BIND, &a);
}

static struct drm_xe_vm_bind_op map_op(uint32_t bo, uint64_t addr, uint64_t range)
{
    return (struct drm_xe_vm_bind_op){.obj = bo, .addr = addr, .range = range, .op = DRM_XE_VM_BIND_OP_MAP,
                                      .pat_index = 1};
}

static struct drm_xe_vm_bind_op unmap_all_op(uint32_t bo)
{
    return (struct drm_xe_vm_bind_op){.obj = bo, .op = DRM_XE_VM_BIND_OP_UNMAP_ALL, .pat_index = 1};
}

static void test_vm_bind(void)
{
    uint32_t vm = vm_create();
    uint32_t tl = syncobj(0);
    uint32_t bo = bo_create(0x10000);
    struct drm_xe_sync out = {.type = DRM_XE_SYNC_TYPE_TIMELINE_SYNCOBJ, .flags = DRM_XE_SYNC_FLAG_SIGNAL,
                              .handle = tl, .timeline_value = 1};
    EQ(bind1(vm, 0, map_op(bo, 0x100000, 0x10000), &out, 1), 0);
    EQ(tl_query(tl), 1);
    /* a second mapping of the same object, DUMPABLE (allowed by E-D2-BINDFLAGS, forwarded unchanged) */
    struct drm_xe_vm_bind_op op = map_op(bo, 0x200000, 0x4000);
    op.flags = DRM_XE_VM_BIND_FLAG_DUMPABLE;
    out.timeline_value = 2;
    EQ(bind1(vm, 0, op, &out, 1), 0);
    EQ(tl_query(tl), 2);
    struct drm_xe_vm_bind_op bad = unmap_all_op(bo);
    bad.addr = 0x100000;
    EQ(bind1(vm, 0, bad, NULL, 0), EINVAL);                            /* addr && UNMAP_ALL */
    EQ(bind1(vm, 0, unmap_all_op(777), NULL, 0), ENOENT);
    EQ(bind1(vm, 0, unmap_all_op(0), NULL, 0), EINVAL);                /* !obj && UNMAP_ALL */
    /* the fake's D2 refusal reaches ANV's ioctls through the shim: E-D2-BINDFLAGS (PREFETCH only); MAP_USERPTR
     * (xe's own path since D3) binds and unbinds */
    struct drm_xe_vm_bind_op refused = {.addr = 0x600000, .range = 0x1000, .op = DRM_XE_VM_BIND_OP_PREFETCH,
                                        .pat_index = 1};
    EQ(bind1(vm, 0, refused, NULL, 0), EOPNOTSUPP);
    refused.op = DRM_XE_VM_BIND_OP_MAP_USERPTR;
    refused.obj_offset = 0x7f0000010000ull;
    EQ(bind1(vm, 0, refused, NULL, 0), 0);
    refused.op = DRM_XE_VM_BIND_OP_UNMAP;
    refused.obj_offset = 0;
    EQ(bind1(vm, 0, refused, NULL, 0), 0);
    /* xe's userptr rule: a writable binding over memory mapped without write permission is -EPERM, a READONLY one binds */
    {
        const size_t pg = 0x4000;
        char *m = mmap(NULL, 2 * pg, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
        CHECK(m != MAP_FAILED, "mmap");
        unsigned long long c0[2], c1[2];
        struct drm_xe_vm_bind_op u = {.addr = 0xa00000, .range = pg, .op = DRM_XE_VM_BIND_OP_MAP_USERPTR, .pat_index = 1};
        u.userptr = (uint64_t)(uintptr_t)m;
        xe_shim_userptr_counts(c0);
        EQ(bind1(vm, 0, u, NULL, 0), 0);                                /* writable memory, writable bind */
        EQ(mprotect(m + pg, pg, PROT_READ), 0);
        u.range = 2 * pg;                                               /* only its second page is read-only */
        EQ(bind1(vm, 0, u, NULL, 0), EPERM);
        u.userptr = (uint64_t)(uintptr_t)(m + pg);
        u.range = pg;
        EQ(bind1(vm, 0, u, NULL, 0), EPERM);
        u.flags = DRM_XE_VM_BIND_FLAG_READONLY;
        EQ(bind1(vm, 0, u, NULL, 0), 0);
        u.userptr = (uint64_t)(uintptr_t)m;
        u.range = 2 * pg;
        EQ(bind1(vm, 0, u, NULL, 0), 0);                                /* READONLY over a mixed range */
        u.flags = 0;
        u.range = pg;
        EQ(bind1(vm, 0, u, NULL, 0), 0);                                /* the writable first page alone */
        setenv("BSXE_XE_SHIM_USERPTR_EPERM_ONCE", "1", 1);              /* test switch: the next writable bind is refused once */
        EQ(bind1(vm, 0, u, NULL, 0), EPERM);
        EQ(bind1(vm, 0, u, NULL, 0), 0);
        xe_shim_userptr_counts(c1);
        EQ(c1[0] - c0[0], 2);
        EQ(c1[1] - c0[1], 3);
        u.op = DRM_XE_VM_BIND_OP_UNMAP;
        u.userptr = 0;
        u.range = 2 * pg;
        EQ(bind1(vm, 0, u, NULL, 0), 0);
        munmap(m, 2 * pg);
    }
    EQ(fake("bo-live"), 1);
    struct drm_gem_close close = {.handle = bo};
    EQ(bind1(vm, 0, unmap_all_op(bo), NULL, 0), 0);
    EQ(io(DRM_IOCTL_GEM_CLOSE, &close), 0);
    EQ(fake("bo-live"), 0);                                            /* both ranges really unmapped in the fake */

    /* control: without UNMAP_ALL the binding keeps the object alive after GEM_CLOSE */
    uint32_t bo2 = bo_create(0x10000);
    EQ(bind1(vm, 0, map_op(bo2, 0x400000, 0x10000), NULL, 0), 0);
    close.handle = bo2;
    EQ(io(DRM_IOCTL_GEM_CLOSE, &close), 0);
    EQ(fake("bo-live"), 1);

    /* num_binds == 0 signals its syncs; a user fence is not allowed there */
    uint32_t b = syncobj(0);
    struct drm_xe_sync bs = {.type = DRM_XE_SYNC_TYPE_SYNCOBJ, .flags = DRM_XE_SYNC_FLAG_SIGNAL, .handle = b};
    struct drm_xe_vm_bind zero = {.vm_id = vm, .num_syncs = 1, .syncs = U(&bs)};
    EQ(io(DRM_IOCTL_XE_VM_BIND, &zero), 0);
    EQ(bin_wait(b, 0, 0), 0);
    uint64_t fence_word = 0;
    struct drm_xe_sync uf = {.type = DRM_XE_SYNC_TYPE_USER_FENCE, .flags = DRM_XE_SYNC_FLAG_SIGNAL,
                             .addr = U(&fence_word), .timeline_value = 0x1234};
    zero.syncs = U(&uf);
    EQ(io(DRM_IOCTL_XE_VM_BIND, &zero), EINVAL);
    /* a user fence on a real bind is written when the bind completes */
    uint32_t bo3 = bo_create(0x10000);
    EQ(bind1(vm, 0, map_op(bo3, 0x800000, 0x10000), &uf, 1), 0);
    EQ(fence_word, 0x1234);
    uf.flags = 0;
    EQ(bind1(vm, 0, map_op(bo3, 0x900000, 0x10000), &uf, 1), EOPNOTSUPP);   /* waiting on a user fence */

    /* bind queues */
    struct drm_xe_engine_class_instance bind_eci = {.engine_class = DRM_XE_ENGINE_CLASS_VM_BIND};
    struct drm_xe_exec_queue_create qc = {.width = 1, .num_placements = 1, .vm_id = vm, .instances = U(&bind_eci)};
    EQ(io(DRM_IOCTL_XE_EXEC_QUEUE_CREATE, &qc), 0);
    CHECK(qc.exec_queue_id >= 0x40000000u, "bind queue id %u", qc.exec_queue_id);
    EQ(bind1(vm, qc.exec_queue_id, map_op(bo3, 0xa00000, 0x10000), NULL, 0), 0);
    EQ(bind1(vm, 12345, map_op(bo3, 0xb00000, 0x10000), NULL, 0), ENOENT);
    struct drm_xe_exec ex = {.exec_queue_id = qc.exec_queue_id, .num_batch_buffer = 1, .address = 0xa00000};
    EQ(io(DRM_IOCTL_XE_EXEC, &ex), EINVAL);                            /* not an exec queue */
    struct drm_xe_exec_queue_destroy qd = {.exec_queue_id = qc.exec_queue_id};
    EQ(io(DRM_IOCTL_XE_EXEC_QUEUE_DESTROY, &qd), 0);
    EQ(io(DRM_IOCTL_XE_EXEC_QUEUE_DESTROY, &qd), ENOENT);
}

static void test_exec_queues(void)
{
    uint32_t vm = vm_create();
    struct drm_xe_engine_class_instance ccs = {.engine_class = DRM_XE_ENGINE_CLASS_COMPUTE};
    struct drm_xe_ext_set_property prio = {.base.name = DRM_XE_EXEC_QUEUE_EXTENSION_SET_PROPERTY,
                                           .property = DRM_XE_EXEC_QUEUE_SET_PROPERTY_PRIORITY, .value = 1};
    struct drm_xe_exec_queue_create qc = {.extensions = U(&prio), .width = 1, .num_placements = 1, .vm_id = vm,
                                          .instances = U(&ccs)};
    EQ(io(DRM_IOCTL_XE_EXEC_QUEUE_CREATE, &qc), 0);
    uint32_t q = qc.exec_queue_id;
    prio.value = 3;                                                    /* KERNEL priority */
    EQ(io(DRM_IOCTL_XE_EXEC_QUEUE_CREATE, &qc), EINVAL);
    prio.value = 1;
    prio.property = 2;                                                 /* PXP_TYPE: newer than 6.14 */
    EQ(io(DRM_IOCTL_XE_EXEC_QUEUE_CREATE, &qc), EINVAL);
    struct drm_xe_exec_queue_get_property gp = {.exec_queue_id = q, .property = DRM_XE_EXEC_QUEUE_GET_PROPERTY_BAN,
                                                .value = 7};
    EQ(io(DRM_IOCTL_XE_EXEC_QUEUE_GET_PROPERTY, &gp), 0);
    EQ(gp.value, 0);
    gp.property = 1;
    EQ(io(DRM_IOCTL_XE_EXEC_QUEUE_GET_PROPERTY, &gp), EINVAL);

    /* noexec: a timeline out-sync completes at once; a wait on an unsubmitted point is refused */
    uint32_t tl = syncobj(0);
    struct drm_xe_sync syncs[2] = {
        {.type = DRM_XE_SYNC_TYPE_TIMELINE_SYNCOBJ, .flags = DRM_XE_SYNC_FLAG_SIGNAL, .handle = tl, .timeline_value = 4},
    };
    struct drm_xe_exec ex = {.exec_queue_id = q, .num_syncs = 1, .syncs = U(syncs), .num_batch_buffer = 1,
                             .address = 0x100000};
    EQ(io(DRM_IOCTL_XE_EXEC, &ex), 0);
    EQ(tl_query(tl), 4);
    syncs[1] = (struct drm_xe_sync){.type = DRM_XE_SYNC_TYPE_TIMELINE_SYNCOBJ, .handle = tl, .timeline_value = 9};
    syncs[0].timeline_value = 5;
    ex.num_syncs = 2;
    EQ(io(DRM_IOCTL_XE_EXEC, &ex), EINVAL);
    syncs[1].timeline_value = 4;
    ex.num_batch_buffer = 0;                                           /* queue-idle form */
    EQ(io(DRM_IOCTL_XE_EXEC, &ex), 0);
    EQ(tl_query(tl), 5);
    ex.num_batch_buffer = 2;
    EQ(io(DRM_IOCTL_XE_EXEC, &ex), EINVAL);
    struct drm_xe_exec_queue_destroy qd = {.exec_queue_id = q};
    EQ(io(DRM_IOCTL_XE_EXEC_QUEUE_DESTROY, &qd), 0);
}

static void test_queue_ban(void)                     /* BSXE_XE_SHIM_BAN_AT=2, run before any other batch exec */
{
    uint32_t vm = vm_create();
    struct drm_xe_engine_class_instance rcs = {.engine_class = DRM_XE_ENGINE_CLASS_RENDER};
    struct drm_xe_exec_queue_create qc = {.width = 1, .num_placements = 1, .vm_id = vm, .instances = U(&rcs)};
    EQ(io(DRM_IOCTL_XE_EXEC_QUEUE_CREATE, &qc), 0);
    uint32_t a = qc.exec_queue_id;
    EQ(io(DRM_IOCTL_XE_EXEC_QUEUE_CREATE, &qc), 0);
    uint32_t b = qc.exec_queue_id;
    uint32_t tl = syncobj(0);
    struct drm_xe_sync sync = {.type = DRM_XE_SYNC_TYPE_TIMELINE_SYNCOBJ, .flags = DRM_XE_SYNC_FLAG_SIGNAL,
                               .handle = tl, .timeline_value = 1};
    struct drm_xe_exec ex = {.exec_queue_id = a, .num_syncs = 1, .syncs = U(&sync), .num_batch_buffer = 1,
                             .address = 0x100000};
    struct drm_xe_exec_queue_get_property gp = {.exec_queue_id = a, .property = DRM_XE_EXEC_QUEUE_GET_PROPERTY_BAN};
    EQ(io(DRM_IOCTL_XE_EXEC, &ex), 0);                                 /* batch exec 1 */
    sync.timeline_value = 2;
    EQ(io(DRM_IOCTL_XE_EXEC, &ex), 0);                                 /* batch exec 2: accepted, then banned */
    EQ(tl_query(tl), 2);                                               /* its out-sync signalled */
    EQ(io(DRM_IOCTL_XE_EXEC_QUEUE_GET_PROPERTY, &gp), 0);
    EQ(gp.value, 1);
    sync.timeline_value = 3;
    EQ(io(DRM_IOCTL_XE_EXEC, &ex), ECANCELED);
    ex.num_batch_buffer = 0;
    EQ(io(DRM_IOCTL_XE_EXEC, &ex), ECANCELED);                         /* the queue-idle form too */
    EQ(tl_query(tl), 2);

    ex.num_batch_buffer = 1;                                           /* a second queue is unaffected */
    ex.exec_queue_id = gp.exec_queue_id = b;
    EQ(io(DRM_IOCTL_XE_EXEC_QUEUE_GET_PROPERTY, &gp), 0);
    EQ(gp.value, 0);
    EQ(io(DRM_IOCTL_XE_EXEC, &ex), 0);
    EQ(tl_query(tl), 3);

    EQ(io(DRM_IOCTL_XE_EXEC_QUEUE_CREATE, &qc), 0);                    /* a replacement on the same VM runs */
    uint32_t c = qc.exec_queue_id;
    CHECK(c != a && c != b, "new queue id %u", c);
    ex.exec_queue_id = gp.exec_queue_id = c;
    sync.timeline_value = 4;
    EQ(io(DRM_IOCTL_XE_EXEC, &ex), 0);
    EQ(tl_query(tl), 4);
    EQ(io(DRM_IOCTL_XE_EXEC_QUEUE_GET_PROPERTY, &gp), 0);
    EQ(gp.value, 0);

    for (unsigned i = 0; i < 3; i++) {
        struct drm_xe_exec_queue_destroy qd = {.exec_queue_id = i == 0 ? a : i == 1 ? b : c};
        EQ(io(DRM_IOCTL_XE_EXEC_QUEUE_DESTROY, &qd), 0);              /* a banned queue is destroyed as usual */
    }
}

static void test_queries(void)
{
    struct drm_xe_device_query q = {.query = DRM_XE_DEVICE_QUERY_GT_TOPOLOGY};
    EQ(io(DRM_IOCTL_XE_DEVICE_QUERY, &q), 0);
    EQ(q.size, 2 * (4 * 8 + 16 + 16 + 8 + 8));                         /* calc_topo_query_size for two GTs */
    uint8_t buf[512];
    q.data = U(buf);
    q.size -= 1;
    EQ(io(DRM_IOCTL_XE_DEVICE_QUERY, &q), EINVAL);                     /* size must match exactly */
    q.size += 1;
    EQ(io(DRM_IOCTL_XE_DEVICE_QUERY, &q), 0);
    unsigned items = 0, gt0_dss = 0, gt0_eu = 0;
    for (size_t off = 0; off < q.size; items++) {
        struct drm_xe_query_topology_mask *m = (struct drm_xe_query_topology_mask *)(buf + off);
        if (m->gt_id == 0 && m->type == DRM_XE_TOPO_DSS_GEOMETRY)
            gt0_dss = m->mask[0];
        if (m->gt_id == 0 && m->type == DRM_XE_TOPO_SIMD16_EU_PER_DSS)
            gt0_eu = m->mask[0];
        off += sizeof(*m) + m->num_bytes;
    }
    EQ(items, 8);
    EQ(gt0_dss, 0xff);
    EQ(gt0_eu, 0xff);

    struct drm_xe_query_engine_cycles ec = {.eci = {.engine_class = DRM_XE_ENGINE_CLASS_RENDER}, .clockid = 1};
    q = (struct drm_xe_device_query){.query = DRM_XE_DEVICE_QUERY_ENGINE_CYCLES, .size = sizeof(ec), .data = U(&ec)};
    EQ(io(DRM_IOCTL_XE_DEVICE_QUERY, &q), 0);
    EQ(ec.width, 64);
    CHECK(ec.engine_cycles > 0 && ec.cpu_timestamp > 0, "engine cycles %llu cpu %llu",
          (unsigned long long)ec.engine_cycles, (unsigned long long)ec.cpu_timestamp);
    ec.clockid = 6;                                                    /* Darwin's CLOCK_MONOTONIC */
    EQ(io(DRM_IOCTL_XE_DEVICE_QUERY, &q), EINVAL);
    ec.clockid = 1;
    ec.eci.engine_class = DRM_XE_ENGINE_CLASS_COMPUTE;
    ec.eci.engine_instance = 3;
    EQ(io(DRM_IOCTL_XE_DEVICE_QUERY, &q), EINVAL);                     /* no ccs3 */
    q.size = sizeof(ec) + 8;
    EQ(io(DRM_IOCTL_XE_DEVICE_QUERY, &q), EINVAL);

    struct drm_xe_query_uc_fw_version uc = {.uc_type = XE_QUERY_UC_TYPE_GUC_SUBMISSION};
    q = (struct drm_xe_device_query){.query = DRM_XE_DEVICE_QUERY_UC_FW_VERSION, .size = sizeof(uc), .data = U(&uc)};
    EQ(io(DRM_IOCTL_XE_DEVICE_QUERY, &q), 0);
    EQ((uc.major_ver << 16) | (uc.minor_ver << 8) | uc.patch_ver, 0x010103);
    uc.uc_type = XE_QUERY_UC_TYPE_HUC;
    EQ(io(DRM_IOCTL_XE_DEVICE_QUERY, &q), ENODEV);
    uc.uc_type = 2;
    EQ(io(DRM_IOCTL_XE_DEVICE_QUERY, &q), EINVAL);
    uc.uc_type = XE_QUERY_UC_TYPE_GUC_SUBMISSION;
    uc.reserved = 1;                                                   /* MBZ */
    EQ(io(DRM_IOCTL_XE_DEVICE_QUERY, &q), EINVAL);

    q = (struct drm_xe_device_query){.query = DRM_XE_DEVICE_QUERY_OA_UNITS};
    EQ(io(DRM_IOCTL_XE_DEVICE_QUERY, &q), 0);
    EQ(q.size, sizeof(struct drm_xe_query_oa_units));
    q = (struct drm_xe_device_query){.query = 9};                      /* PXP_STATUS: newer than 6.14 */
    EQ(io(DRM_IOCTL_XE_DEVICE_QUERY, &q), EINVAL);
    q = (struct drm_xe_device_query){.query = DRM_XE_DEVICE_QUERY_CONFIG};
    EQ(io(DRM_IOCTL_XE_DEVICE_QUERY, &q), 0);                          /* the fake's own answer */

    /* the fake's §5.2.3 filter stays in front of everything else */
    EQ(io(_IOWR('d', 0x4c, struct drm_xe_vm_destroy), buf), ENOTTY);  /* an ioctl number past 6.14 */
    EQ(io(NMX_DRM_IOCTL_SYSFS_GET, buf), ENOTTY);                      /* A-T1-1: size rule first */
    EQ(io(DRM_IOCTL_PRIME_HANDLE_TO_FD, buf), EOPNOTSUPP);
}

int main(void)
{
    setenv("BSXE_XE_SHIM_BAN_AT", "2", 1);
    xe_shim_init();
    for (int round = 0; round < 2; round++) {          /* a second file: state is per file, nothing leaks across */
        EQ(xe_shim_file_open(&F), 0);
        if (round == 0)
            test_queue_ban();
        test_syncobjs();
        test_vm_bind();
        test_exec_queues();
        test_queries();
        xe_shim_file_close(F);
    }
    printf("{\"PASS\": %u, \"FAIL\": %u}\n", pass, fail);
    return fail ? 1 : 0;
}
