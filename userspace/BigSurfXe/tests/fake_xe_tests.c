/*
 * Unit tests of the host fake xe itself (PLAN §5.6), independent of bsxe-xe: the §5.2.3 filter on real command
 * words, XNU's copy-out rule, xe's VM_BIND argument/alignment/PAT/overlap rules, the batch interpreter, hangs and
 * the wedge, syncobj and user-fence waits on the virtual clock, the open refusals and live counters. Expected values
 * are literals from the cited xe/drm source, not from the fake. Prints one JSON line {"PASS":n,"FAIL":m}.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioccom.h>
#include <sys/mman.h>

#include "../fake/fake_xe.h"
#include "../include/bsxe_drm_uapi.h"
#include "../include/uapi/drm/drm.h"
#include "../include/uapi/drm/xe_drm.h"

static unsigned pass_count, fail_count;

#define CHECK(cond)                                                                                                    \
    do {                                                                                                               \
        if (cond) {                                                                                                    \
            pass_count++;                                                                                              \
        } else {                                                                                                       \
            fail_count++;                                                                                              \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                            \
        }                                                                                                              \
    } while (0)

#define CHECK_EQ(a, b) CHECK((long long)(a) == (long long)(b))

static struct fake_xe *open_fake(const char *spec)
{
    struct fake_xe_opts o;
    char err[128];
    if (fake_xe_parse(spec, &o, err, sizeof(err)))
        return NULL;
    struct fake_xe *x = fake_xe_new(&o);
    if (x && fake_xe_open(x)) {
        fake_xe_free(x);
        return NULL;
    }
    return x;
}

static int64_t stat_of(struct fake_xe *x, const char *name)
{
    struct bsxe_stats s;
    fake_xe_stats(x, &s);
    return bsxe_stats_get(&s, name, -999);
}

int64_t bsxe_stats_get(const struct bsxe_stats *stats, const char *name, int64_t def)
{
    for (unsigned i = 0; i < stats->count; i++)
        if (!strcmp(stats->items[i].name, name))
            return stats->items[i].value;
    return def;
}

static uint32_t gem(struct fake_xe *x, uint64_t size, uint16_t caching)
{
    struct drm_xe_gem_create c;
    memset(&c, 0, sizeof(c));
    c.size = size;
    c.placement = 1;
    c.cpu_caching = caching;
    return fake_xe_ioctl(x, DRM_IOCTL_XE_GEM_CREATE, &c) ? 0 : c.handle;
}

static void *map(struct fake_xe *x, uint32_t handle, uint64_t size)
{
    struct drm_xe_gem_mmap_offset mo;
    memset(&mo, 0, sizeof(mo));
    mo.handle = handle;
    if (fake_xe_ioctl(x, DRM_IOCTL_XE_GEM_MMAP_OFFSET, &mo))
        return NULL;
    struct nmx_drm_mmap m = {mo.offset, size, PROT_READ | PROT_WRITE, 0, 0};
    return fake_xe_ioctl(x, NMX_DRM_IOCTL_MMAP, &m) ? NULL : (void *)(uintptr_t)m.addr;
}

static uint32_t vm_new(struct fake_xe *x)
{
    struct drm_xe_vm_create c;
    memset(&c, 0, sizeof(c));
    return fake_xe_ioctl(x, DRM_IOCTL_XE_VM_CREATE, &c) ? 0 : c.vm_id;
}

static int bind(struct fake_xe *x, uint32_t vm, uint32_t obj, uint64_t offset, uint64_t addr, uint64_t range,
                uint16_t pat, uint32_t op, uint32_t flags, uint32_t syncobj)
{
    struct drm_xe_sync s;
    memset(&s, 0, sizeof(s));
    s.type = DRM_XE_SYNC_TYPE_SYNCOBJ;
    s.flags = DRM_XE_SYNC_FLAG_SIGNAL;
    s.handle = syncobj;
    struct drm_xe_vm_bind b;
    memset(&b, 0, sizeof(b));
    b.vm_id = vm;
    b.num_binds = 1;
    b.bind.obj = obj;
    b.bind.obj_offset = offset;
    b.bind.addr = addr;
    b.bind.range = range;
    b.bind.pat_index = pat;
    b.bind.op = op;
    b.bind.flags = flags;
    b.num_syncs = syncobj ? 1 : 0;
    b.syncs = (uint64_t)(uintptr_t)&s;
    return fake_xe_ioctl(x, DRM_IOCTL_XE_VM_BIND, &b);
}

static uint32_t syncobj_new(struct fake_xe *x)
{
    struct drm_syncobj_create c = {0, 0};
    return fake_xe_ioctl(x, DRM_IOCTL_SYNCOBJ_CREATE, &c) ? 0 : c.handle;
}

static int syncobj_wait(struct fake_xe *x, uint32_t handle, uint64_t deadline, uint32_t flags)
{
    struct drm_syncobj_wait w;
    memset(&w, 0, sizeof(w));
    w.handles = (uint64_t)(uintptr_t)&handle;
    w.count_handles = 1;
    w.timeout_nsec = (int64_t)deadline;
    w.flags = flags;
    return fake_xe_ioctl(x, DRM_IOCTL_SYNCOBJ_WAIT, &w);
}

static uint32_t queue_new(struct fake_xe *x, uint32_t vm, uint16_t cls, uint16_t inst, uint16_t gt)
{
    struct drm_xe_engine_class_instance eci = {cls, inst, gt, 0};
    struct drm_xe_exec_queue_create c;
    memset(&c, 0, sizeof(c));
    c.width = 1;
    c.num_placements = 1;
    c.vm_id = vm;
    c.instances = (uint64_t)(uintptr_t)&eci;
    return fake_xe_ioctl(x, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, &c) ? 0 : c.exec_queue_id;
}

static int exec(struct fake_xe *x, uint32_t queue, uint64_t address, uint32_t syncobj)
{
    struct drm_xe_sync s;
    memset(&s, 0, sizeof(s));
    s.type = DRM_XE_SYNC_TYPE_SYNCOBJ;
    s.flags = DRM_XE_SYNC_FLAG_SIGNAL;
    s.handle = syncobj;
    struct drm_xe_exec e;
    memset(&e, 0, sizeof(e));
    e.exec_queue_id = queue;
    e.num_syncs = 1;
    e.syncs = (uint64_t)(uintptr_t)&s;
    e.address = address;
    e.num_batch_buffer = 1;
    return fake_xe_ioctl(x, DRM_IOCTL_XE_EXEC, &e);
}

static void test_filter(void)
{
    struct fake_xe *x = open_fake(NULL);
    static uint8_t big[8192];
    /* §5.2.3 rules 5, 7, 9 (unreachable through rule 1 for the 4168-byte SYSFS struct), 10, 11 */
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_PRIME_HANDLE_TO_FD, big), EOPNOTSUPP);
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, big), EOPNOTSUPP);
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_SYNCOBJ_EVENTFD, big), EOPNOTSUPP);
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_XE_OBSERVATION, big), EACCES);
    CHECK_EQ(IOCPARM_LEN(NMX_DRM_IOCTL_SYSFS_GET), 4168);
    CHECK_EQ(fake_xe_ioctl(x, NMX_DRM_IOCTL_SYSFS_GET, big), ENOTTY);
    CHECK_EQ(fake_xe_ioctl(x, NMX_DRM_IOCTL_DEBUG_DUMP, NULL), EPERM);
    CHECK_EQ(fake_xe_ioctl(x, _IOWR('d', 0x7f, uint64_t), big), ENOTTY);
    CHECK_EQ(fake_xe_ioctl(x, (DRM_IOCTL_XE_GEM_CREATE & ~(unsigned long)IOC_DIRMASK) | IOC_IN, big), ENOTTY);
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_XE_GEM_CREATE + (8ul << 16), big), ENOTTY);
    CHECK_EQ(stat_of(x, "ioctl-refused"), 9);         /* DEBUG_DUMP's EPERM is a gate refusal (rule 10) */
    CHECK_EQ(stat_of(x, "ioctls"), 0);                  /* bsxe_devfs.cpp: only calls passed to the driver count */
    /* the BSD encoding the kernel and userspace share (§5.2.6): IOC_INOUT | size << 16 | 'd' << 8 | nr */
    CHECK_EQ(DRM_IOCTL_XE_DEVICE_QUERY, 0xc0286440ul);
    CHECK_EQ(DRM_IOCTL_XE_VM_BIND, 0x80886445ul);
    CHECK_EQ(NMX_DRM_IOCTL_MMAP, 0xc0204e40ul);
    CHECK_EQ(NMX_DRM_IOCTL_MUNMAP, 0x80104e41ul);
    CHECK_EQ(NMX_DRM_IOCTL_DEBUG_DUMP, 0x20004e44ul);
    fake_xe_free(x);
    x = open_fake("root");
    CHECK_EQ(fake_xe_ioctl(x, NMX_DRM_IOCTL_DEBUG_DUMP, NULL), 0);
    fake_xe_free(x);
}

static void test_open_and_copyout(void)
{
    struct fake_xe_opts o;
    char err[128];
    CHECK_EQ(fake_xe_parse("caller32", &o, err, sizeof(err)), 0);
    struct fake_xe *x = fake_xe_new(&o);
    CHECK_EQ(fake_xe_open(x), EINVAL);          /* §2.1: 32-bit callers are refused at open */
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_VERSION, &o), EBADF);
    fake_xe_free(x);
    CHECK_EQ(fake_xe_parse("nonsense", &o, err, sizeof(err)), EINVAL);
    CHECK_EQ(fake_xe_parse("enomem-at=0", &o, err, sizeof(err)), EINVAL);
    CHECK_EQ(fake_xe_parse("engines=ccs0+qcs1", &o, err, sizeof(err)), EINVAL);
    x = open_fake(NULL);
    CHECK_EQ(fake_xe_open(x), EBUSY);
    /* copy-out only on success: a refused GEM_CREATE leaves the caller's block untouched */
    struct drm_xe_gem_create c;
    memset(&c, 0, sizeof(c));
    c.size = 4096;
    c.placement = 1;
    c.cpu_caching = 3;
    c.handle = 0xabcd;
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_XE_GEM_CREATE, &c), EINVAL);
    CHECK_EQ(c.handle, 0xabcd);
    c.cpu_caching = DRM_XE_GEM_CPU_CACHING_WB;
    c.size = 4096 + 512;
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_XE_GEM_CREATE, &c), EINVAL);   /* size not page aligned */
    c.size = 4096;
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_XE_GEM_CREATE, &c), EINVAL);   /* the handle is out only (xe_bo.c:2166) */
    CHECK_EQ(c.handle, 0xabcd);
    c.handle = 0;
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_XE_GEM_CREATE, &c), 0);
    CHECK(c.handle != 0xabcd && c.handle != 0);
    struct drm_pciinfo pci;
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_GET_PCIINFO, &pci), 0);
    CHECK_EQ(pci.vendor_id, 0x8086);
    CHECK_EQ(pci.device_id, 0x64a0);
    fake_xe_close(x);
    CHECK_EQ(stat_of(x, "bo-live"), 0);
    CHECK_EQ(stat_of(x, "opens-live"), 0);
    CHECK_EQ(stat_of(x, "suballocs"), 0);               /* stats v2 names are present (stat_of defaults to -999) */
    CHECK_EQ(stat_of(x, "suballoc-fences"), 0);
    fake_xe_free(x);
    /* VERSION updates the lengths in the kernel copy, then the name copy faults: nothing reaches the caller */
    x = open_fake("efault-at=1");
    char name[8] = {0};
    struct drm_version v;
    memset(&v, 0, sizeof(v));
    v.name_len = 1;
    v.name = name;
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_VERSION, &v), EFAULT);
    CHECK_EQ(v.name_len, 1);
    CHECK_EQ(v.version_major, 0);
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_VERSION, &v), 0);
    CHECK_EQ(v.name_len, 2);
    CHECK_EQ(name[0], 'x');
    CHECK_EQ(v.version_major, 1);
    fake_xe_free(x);
}

static void test_bind_rules(void)
{
    struct fake_xe *x = open_fake(NULL);
    uint32_t vm = vm_new(x), wb = gem(x, 65536, DRM_XE_GEM_CPU_CACHING_WB), wc = gem(x, 65536, DRM_XE_GEM_CPU_CACHING_WC);
    CHECK(vm && wb && wc);
    /* vm_bind_ioctl_check_args / xe_vm_bind_ioctl_validate_bo (xe_vm.c 6.14) */
    CHECK_EQ(bind(x, vm, wb, 0, 0x100800, 4096, 1, DRM_XE_VM_BIND_OP_MAP, 0, 0), EINVAL);     /* addr & ~PAGE_MASK */
    CHECK_EQ(bind(x, vm, wb, 0, 0x100000, 0, 1, DRM_XE_VM_BIND_OP_MAP, 0, 0), EINVAL);        /* !range */
    CHECK_EQ(bind(x, vm, wb, 4096, 0x100000, 65536, 1, DRM_XE_VM_BIND_OP_MAP, 0, 0), EINVAL); /* offset > size - range */
    CHECK_EQ(bind(x, vm, wb, 0, 0x100000, 4096, 16, DRM_XE_VM_BIND_OP_MAP, 0, 0), EINVAL);    /* reserved PAT entry */
    CHECK_EQ(bind(x, vm, wb, 0, 0x100000, 4096, 32, DRM_XE_VM_BIND_OP_MAP, 0, 0), EINVAL);    /* >= n_entries */
    CHECK_EQ(bind(x, vm, wb, 0, 0x100000, 4096, 3, DRM_XE_VM_BIND_OP_MAP, 0, 0), EINVAL);     /* WB with COH_NONE */
    CHECK_EQ(bind(x, vm, wc, 0, 0x100000, 4096, 3, DRM_XE_VM_BIND_OP_MAP, 0, 0), 0);          /* WC may be COH_NONE */
    CHECK_EQ(bind(x, vm, 0, 0, 0x100000, 4096, 1, DRM_XE_VM_BIND_OP_MAP, 0, 0), EINVAL);      /* MAP without object */
    CHECK_EQ(bind(x, vm, wb, 0, 0x100000, 4096, 1, DRM_XE_VM_BIND_OP_UNMAP, 0, 0), EINVAL);   /* UNMAP with object */
    CHECK_EQ(bind(x, vm, 99, 0, 0x100000, 4096, 1, DRM_XE_VM_BIND_OP_MAP, 0, 0), ENOENT);
    CHECK_EQ(bind(x, 77, wb, 0, 0x100000, 4096, 1, DRM_XE_VM_BIND_OP_MAP, 0, 0), EINVAL);     /* no such VM */
    CHECK_EQ(bind(x, vm, wb, 0, 0x300000, 4096, 1, DRM_XE_VM_BIND_OP_MAP, 1u << 4, 0), EINVAL);  /* unknown flag */
    CHECK_EQ(bind(x, vm, wb, 0, 0x300000, 4096, 1, 5, 0, 0), EINVAL);                         /* op > PREFETCH */
    CHECK_EQ(bind(x, vm, 0, 0, 0x300000, 4096, 1, DRM_XE_VM_BIND_OP_MAP, DRM_XE_VM_BIND_FLAG_NULL, 0), 0); /* NULL */
    CHECK_EQ(bind(x, vm, 0, 0, 0x300000, 4096, 1, DRM_XE_VM_BIND_OP_UNMAP, DRM_XE_VM_BIND_FLAG_NULL, 0), EINVAL);
    CHECK_EQ(bind(x, vm, 0, 0, 0x300000, 4096, 1, DRM_XE_VM_BIND_OP_UNMAP, 0, 0), 0);
    /* MAP_USERPTR is xe's own path since D3 (E-D2-USERPTR dropped): it binds and unbinds, with xe's checks */
    CHECK_EQ(bind(x, vm, 0, 0x7f0000010000ull, 0x300000, 4096, 1, DRM_XE_VM_BIND_OP_MAP_USERPTR, 0, 0), 0);
    CHECK_EQ(bind(x, vm, 0, 0, 0x300000, 4096, 1, DRM_XE_VM_BIND_OP_UNMAP, 0, 0), 0);
    CHECK_EQ(bind(x, vm, 0, 0, 0x300000, 4096, 32, DRM_XE_VM_BIND_OP_MAP_USERPTR, 0, 0), EINVAL);   /* xe's pat check */
    CHECK_EQ(bind(x, vm, wb, 0, 0x300000, 4096, 1, DRM_XE_VM_BIND_OP_MAP_USERPTR, 0, 0), EINVAL);   /* obj given */
    CHECK_EQ(bind(x, vm, 0, 0x7f0000010000ull, 0x300000, 4096, 0, DRM_XE_VM_BIND_OP_MAP_USERPTR, 0, 0), EINVAL);  /* COH_NONE */
    /* the Xe2 compressed entry (9) is COH_NONE: a write-combined BO only */
    CHECK_EQ(bind(x, vm, wc, 0, 0x400000, 4096, 9, DRM_XE_VM_BIND_OP_MAP, 0, 0), 0);
    CHECK_EQ(bind(x, vm, wb, 0, 0x500000, 4096, 9, DRM_XE_VM_BIND_OP_MAP, 0, 0), EINVAL);
    CHECK_EQ(bind(x, vm, 0, 0x7f0000010000ull, 0x500000, 4096, 9, DRM_XE_VM_BIND_OP_MAP_USERPTR, 0, 0), EINVAL);
    /* the D2 refusal as the fork edit places it: ahead of xe's own checks, so a PAT xe would reject still gets it */
    CHECK_EQ(bind(x, vm, 0, 0, 0x300000, 4096, 1, DRM_XE_VM_BIND_OP_PREFETCH, 0, 0), EOPNOTSUPP);  /* E-D2-BINDFLAGS */
    CHECK_EQ(bind(x, vm, wb, 0x800, 0x300800, 4096, 32, DRM_XE_VM_BIND_OP_PREFETCH, 1u << 4, 0), EOPNOTSUPP);
    /* E-D2-BINDFLAGS keeps every 6.14 flag: DUMPABLE (ANV's capture BOs) and READONLY|IMMEDIATE map */
    CHECK_EQ(bind(x, vm, wb, 0, 0x300000, 4096, 1, DRM_XE_VM_BIND_OP_MAP, DRM_XE_VM_BIND_FLAG_DUMPABLE, 0), 0);
    CHECK_EQ(bind(x, vm, wb, 4096, 0x310000, 8192, 1, DRM_XE_VM_BIND_OP_MAP,
                  DRM_XE_VM_BIND_FLAG_READONLY | DRM_XE_VM_BIND_FLAG_IMMEDIATE | DRM_XE_VM_BIND_FLAG_DUMPABLE, 0), 0);
    /* UNMAP_ALL (ANV's unbind of a whole BO): xe's argument rules, then every binding of the object goes */
    CHECK_EQ(bind(x, vm, 0, 0, 0, 0, 1, DRM_XE_VM_BIND_OP_UNMAP_ALL, 0, 0), EINVAL);             /* !obj */
    CHECK_EQ(bind(x, vm, wb, 0, 0x300000, 0, 1, DRM_XE_VM_BIND_OP_UNMAP_ALL, 0, 0), EINVAL);     /* addr */
    CHECK_EQ(bind(x, vm, wb, 0, 0, 4096, 1, DRM_XE_VM_BIND_OP_UNMAP_ALL, 0, 0), EINVAL);         /* range */
    CHECK_EQ(bind(x, vm, wb, 0, 0, 0, 1, DRM_XE_VM_BIND_OP_UNMAP_ALL, DRM_XE_VM_BIND_FLAG_NULL, 0), EINVAL);
    CHECK_EQ(bind(x, vm, 99, 0, 0, 0, 1, DRM_XE_VM_BIND_OP_UNMAP_ALL, 0, 0), ENOENT);
    uint32_t spare = gem(x, 8192, DRM_XE_GEM_CPU_CACHING_WB);
    CHECK(spare != 0);
    CHECK_EQ(bind(x, vm, spare, 0, 0x320000, 8192, 1, DRM_XE_VM_BIND_OP_MAP, 0, 0), 0);
    CHECK_EQ(bind(x, vm, spare, 4096, 0x330000, 4096, 1, DRM_XE_VM_BIND_OP_MAP, DRM_XE_VM_BIND_FLAG_DUMPABLE, 0), 0);
    CHECK_EQ(bind(x, vm, 0, 0, 0x321000, 4096, 1, DRM_XE_VM_BIND_OP_UNMAP, 0, 0), 0);   /* trims the first one */
    struct drm_gem_close sc = {spare, 0};
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_GEM_CLOSE, &sc), 0);
    CHECK_EQ(stat_of(x, "bo-live"), 3);                 /* the bindings keep the closed object alive */
    CHECK_EQ(bind(x, vm, spare, 0, 0, 0, 1, DRM_XE_VM_BIND_OP_UNMAP_ALL, 0, 0), ENOENT); /* handle gone */
    CHECK_EQ(bind(x, vm, 0, 0, 0x320000, 0x20000, 1, DRM_XE_VM_BIND_OP_UNMAP, 0, 0), 0);
    CHECK_EQ(stat_of(x, "bo-live"), 2);
    spare = gem(x, 8192, DRM_XE_GEM_CPU_CACHING_WB);
    CHECK(spare != 0);
    CHECK_EQ(bind(x, vm, spare, 0, 0x320000, 8192, 1, DRM_XE_VM_BIND_OP_MAP, 0, 0), 0);
    CHECK_EQ(bind(x, vm, spare, 0, 0x340000, 4096, 1, DRM_XE_VM_BIND_OP_MAP, DRM_XE_VM_BIND_FLAG_DUMPABLE, 0), 0);
    CHECK_EQ(bind(x, vm, spare, 0, 0, 0, 1, DRM_XE_VM_BIND_OP_UNMAP_ALL, DRM_XE_VM_BIND_FLAG_DUMPABLE, 0), 0);
    sc.handle = spare;
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_GEM_CLOSE, &sc), 0);
    CHECK_EQ(stat_of(x, "bo-live"), 2);                 /* both mappings went with UNMAP_ALL; wb's did not */
    /* E-D2-VMFLAGS: any FAULT_MODE VM, ahead of xe's own LR_MODE and reserved-field checks */
    struct drm_xe_vm_create vc;
    memset(&vc, 0, sizeof(vc));
    vc.flags = DRM_XE_VM_CREATE_FLAG_LR_MODE | DRM_XE_VM_CREATE_FLAG_FAULT_MODE;
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_XE_VM_CREATE, &vc), EOPNOTSUPP);
    vc.flags = DRM_XE_VM_CREATE_FLAG_FAULT_MODE;
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_XE_VM_CREATE, &vc), EOPNOTSUPP);
    vc.reserved[0] = 1;
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_XE_VM_CREATE, &vc), EOPNOTSUPP);
    vc.extensions = 1;
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_XE_VM_CREATE, &vc), EINVAL);           /* extensions come first */
    /* GEM_CLOSE while bound: the binding keeps the object until the VM goes */
    CHECK_EQ(stat_of(x, "bo-live"), 2);
    struct drm_gem_close gc = {wc, 0};
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_GEM_CLOSE, &gc), 0);
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_GEM_CLOSE, &gc), ENOENT);
    CHECK_EQ(stat_of(x, "bo-live"), 2);
    struct drm_xe_vm_destroy vd;
    memset(&vd, 0, sizeof(vd));
    vd.vm_id = vm;
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_XE_VM_DESTROY, &vd), 0);
    CHECK_EQ(stat_of(x, "bo-live"), 1);
    CHECK_EQ(stat_of(x, "vm-live"), 0);
    fake_xe_free(x);
}

/* Overlapping MAP replaces (drm_gpuvm remap): a 4 KiB bind of B inside A's 64 KiB splits A in three pieces. */
static void test_overlap_and_batches(void)
{
    struct fake_xe *x = open_fake(NULL);
    uint32_t vm = vm_new(x), s = syncobj_new(x);
    uint32_t a = gem(x, 65536, DRM_XE_GEM_CPU_CACHING_WB), b = gem(x, 4096, DRM_XE_GEM_CPU_CACHING_WB);
    uint32_t batch = gem(x, 4096, DRM_XE_GEM_CPU_CACHING_WB);
    uint32_t *pa = map(x, a, 65536), *pb = map(x, b, 4096), *pbatch = map(x, batch, 4096);
    CHECK(pa && pb && pbatch);
    CHECK_EQ(stat_of(x, "umaps-live"), 3);
    CHECK_EQ(bind(x, vm, a, 0, 0x200000, 65536, 1, DRM_XE_VM_BIND_OP_MAP, 0, s), 0);
    CHECK_EQ(bind(x, vm, b, 0, 0x208000, 4096, 1, DRM_XE_VM_BIND_OP_MAP, 0, s), 0);
    CHECK_EQ(bind(x, vm, batch, 0, 0x100000, 4096, 1, DRM_XE_VM_BIND_OP_MAP, 0, s), 0);
    CHECK_EQ(syncobj_wait(x, s, fake_xe_now(x) + 1000000, 0), 0);
    uint32_t q = queue_new(x, vm, DRM_XE_ENGINE_CLASS_COMPUTE, 0, 0);
    CHECK(q != 0);
    CHECK_EQ(queue_new(x, vm, DRM_XE_ENGINE_CLASS_COMPUTE, 1, 0), 0);  /* no ccs1 on LNL */
    unsigned n = 0;
    /* dword stores at 0x207ffc (A head), 0x208000 (B), 0x209000 (A tail); one qword store at 0x200000 */
    const uint64_t dst[3] = {0x207ffc, 0x208000, 0x209000};
    for (unsigned i = 0; i < 3; i++) {
        pbatch[n++] = 0x10000002u;                      /* MI_STORE_DATA_IMM | MI_SDI_NUM_DW(1) */
        pbatch[n++] = (uint32_t)dst[i];
        pbatch[n++] = 0;
        pbatch[n++] = 0x11110000u + i;
    }
    pbatch[n++] = 0x10200003u;                          /* MI_STORE_DATA_IMM | MI_SDI_NUM_QW(1) */
    pbatch[n++] = 0x200000;
    pbatch[n++] = 0;
    pbatch[n++] = 0xaaaa0001u;
    pbatch[n++] = 0xaaaa0002u;
    pbatch[n++] = 0x00000000u;                          /* MI_NOOP */
    pbatch[n++] = 0x05000000u;                          /* MI_BATCH_BUFFER_END */
    CHECK_EQ(exec(x, q, 0x100000, s), 0);
    CHECK_EQ(syncobj_wait(x, s, fake_xe_now(x) + 1000000, 0), 0);
    CHECK_EQ(pa[0x7ffc / 4], 0x11110000u);
    CHECK_EQ(pb[0], 0x11110001u);
    CHECK_EQ(pa[0x8000 / 4], 0);                        /* A's own page under B is not written */
    CHECK_EQ(pa[0x9000 / 4], 0x11110002u);
    CHECK_EQ(pa[0], 0xaaaa0001u);
    CHECK_EQ(pa[1], 0xaaaa0002u);
    CHECK_EQ(stat_of(x, "jobs-done"), 1);

    /* an UNMAP of the middle leaves the head and tail bound */
    CHECK_EQ(bind(x, vm, 0, 0, 0x208000, 4096, 1, DRM_XE_VM_BIND_OP_UNMAP, 0, s), 0);
    pbatch[0] = 0x10000002u;
    pbatch[1] = 0x208000;
    pbatch[2] = 0;
    pbatch[3] = 1;
    pbatch[4] = 0x05000000u;
    CHECK_EQ(exec(x, q, 0x100000, s), 0);               /* the store faults: a hang */
    CHECK_EQ(syncobj_wait(x, s, fake_xe_now(x) + 2000000000ull, 0), ETIME);
    CHECK_EQ(stat_of(x, "wedged"), 0);
    CHECK_EQ(exec(x, q, 0x100000, s), EBUSY);
    fake_xe_advance(x, 3000000000ull);                  /* past xe's 5 s job timeout: wedged (OD4) */
    CHECK_EQ(stat_of(x, "wedged"), 1);
    CHECK_EQ(stat_of(x, "job-timeouts"), 1);
    CHECK_EQ(syncobj_wait(x, s, fake_xe_now(x), 0), 0); /* the fence ends with an error, signalled */
    CHECK_EQ(exec(x, q, 0x100000, s), ECANCELED);
    /* MUNMAP must match the mapping exactly */
    struct nmx_drm_munmap mu = {(uint64_t)(uintptr_t)pa, 4096};
    CHECK_EQ(fake_xe_ioctl(x, NMX_DRM_IOCTL_MUNMAP, &mu), EINVAL);
    mu.size = 65536;
    CHECK_EQ(fake_xe_ioctl(x, NMX_DRM_IOCTL_MUNMAP, &mu), 0);
    CHECK_EQ(stat_of(x, "umaps-live"), 2);
    fake_xe_close(x);
    CHECK_EQ(stat_of(x, "umaps-live"), 0);
    CHECK_EQ(stat_of(x, "bo-live"), 0);
    CHECK_EQ(stat_of(x, "execq-live"), 0);
    CHECK_EQ(stat_of(x, "syncobj-live"), 0);
    fake_xe_free(x);
}

static void run_one(const uint32_t *words, unsigned count, int expect_hang)
{
    struct fake_xe *x = open_fake("job-timeout-ms=100");
    uint32_t vm = vm_new(x), s = syncobj_new(x);
    uint32_t t = gem(x, 4096, DRM_XE_GEM_CPU_CACHING_WC), bb = gem(x, 4096, DRM_XE_GEM_CPU_CACHING_WC);
    uint32_t *pb = map(x, bb, 4096);
    memcpy(pb, words, count * 4u);
    CHECK_EQ(bind(x, vm, t, 0, 0x200000, 4096, 3, DRM_XE_VM_BIND_OP_MAP, 0, 0), 0);
    CHECK_EQ(bind(x, vm, bb, 0, 0x100000, 4096, 3, DRM_XE_VM_BIND_OP_MAP, DRM_XE_VM_BIND_FLAG_READONLY, 0), 0);
    uint32_t q = queue_new(x, vm, DRM_XE_ENGINE_CLASS_RENDER, 0, 0);
    CHECK_EQ(exec(x, q, 0x100000, s), 0);
    CHECK_EQ(syncobj_wait(x, s, fake_xe_now(x) + 50000000ull, 0), expect_hang ? ETIME : 0);
    struct drm_xe_exec_queue_destroy qd;
    memset(&qd, 0, sizeof(qd));
    qd.exec_queue_id = q;
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_XE_EXEC_QUEUE_DESTROY, &qd), 0);
    fake_xe_advance(x, 1000000000ull);
    CHECK_EQ(stat_of(x, "wedged"), 0);                  /* a killed queue does not wedge the device */
    fake_xe_free(x);
}

/* An EXEC user fence is a GPU VA in the VM (xe_drm.h drm_xe_sync.addr), stored by the ring after the batch
 * (xe_ring_ops.c:265-270): a VM-bound address gets the value, a CPU pointer the VM does not map faults (the HW3
 * b16 store-all --fence ufence hang: ETIME at the tool's 2 s wait, then the TDR wedges under OD4). */
static int exec_ufence(struct fake_xe *x, uint32_t queue, uint64_t address, uint64_t fence_addr, uint64_t value)
{
    struct drm_xe_sync s;
    memset(&s, 0, sizeof(s));
    s.type = DRM_XE_SYNC_TYPE_USER_FENCE;
    s.flags = DRM_XE_SYNC_FLAG_SIGNAL;
    s.addr = fence_addr;
    s.timeline_value = value;
    struct drm_xe_exec e;
    memset(&e, 0, sizeof(e));
    e.exec_queue_id = queue;
    e.num_syncs = 1;
    e.syncs = (uint64_t)(uintptr_t)&s;
    e.address = address;
    e.num_batch_buffer = 1;
    return fake_xe_ioctl(x, DRM_IOCTL_XE_EXEC, &e);
}

static int wait_ufence(struct fake_xe *x, volatile uint64_t *word, uint64_t value, uint64_t ns)
{
    struct drm_xe_wait_user_fence w;
    memset(&w, 0, sizeof(w));
    w.addr = (uint64_t)(uintptr_t)word;
    w.op = DRM_XE_UFENCE_WAIT_OP_EQ;
    w.flags = DRM_XE_UFENCE_WAIT_FLAG_ABSTIME;
    w.value = value;
    w.mask = ~0ull;
    w.timeout = (int64_t)(fake_xe_now(x) + ns);
    return fake_xe_ioctl(x, DRM_IOCTL_XE_WAIT_USER_FENCE, &w);
}

static void test_exec_user_fence_is_a_gpu_store(void)
{
    struct fake_xe *x = open_fake(NULL);
    uint32_t vm = vm_new(x);
    uint32_t t = gem(x, 4096, DRM_XE_GEM_CPU_CACHING_WB), bb = gem(x, 4096, DRM_XE_GEM_CPU_CACHING_WB);
    uint32_t *pt = map(x, t, 4096), *pb = map(x, bb, 4096);
    const uint32_t ok[] = {0x10000002u, 0x200000, 0, 7, 0x05000000u};
    memcpy(pb, ok, sizeof(ok));
    CHECK_EQ(bind(x, vm, t, 0, 0x200000, 4096, 1, DRM_XE_VM_BIND_OP_MAP, 0, 0), 0);
    CHECK_EQ(bind(x, vm, bb, 0, 0x100000, 4096, 1, DRM_XE_VM_BIND_OP_MAP, DRM_XE_VM_BIND_FLAG_READONLY, 0), 0);
    uint32_t q = queue_new(x, vm, DRM_XE_ENGINE_CLASS_RENDER, 0, 0);
    volatile uint64_t *gpu_word = (volatile uint64_t *)(pt + 0x800 / 4);
    *gpu_word = 0;
    CHECK_EQ(exec_ufence(x, q, 0x100000, 0x200800, 0xb5e2e0ec00000001ull), 0);
    CHECK_EQ(wait_ufence(x, gpu_word, 0xb5e2e0ec00000001ull, 1000000000ull), 0);
    CHECK_EQ(*gpu_word, 0xb5e2e0ec00000001ull);
    CHECK_EQ(pt[0], 7u);
    CHECK_EQ(stat_of(x, "jobs-done"), 1);
    /* the pre-fix tool: the CPU address of a word in its own memory, which the VM does not map */
    static _Alignas(8) volatile uint64_t cpu_word;
    cpu_word = 0;
    CHECK_EQ(exec_ufence(x, q, 0x100000, (uint64_t)(uintptr_t)&cpu_word, 0xb5e2e0ec00000002ull), 0);
    CHECK_EQ(wait_ufence(x, &cpu_word, 0xb5e2e0ec00000002ull, 2000000000ull), ETIME);
    CHECK_EQ(cpu_word, 0);
    CHECK_EQ(stat_of(x, "jobs-done"), 1);              /* the job never completed */
    fake_xe_advance(x, 4000000000ull);                  /* past xe's 5 s job timeout: wedged (OD4) */
    CHECK_EQ(stat_of(x, "job-timeouts"), 1);
    CHECK_EQ(stat_of(x, "wedged"), 1);
    CHECK_EQ(cpu_word, 0);                              /* the hang does not write the fence either */
    fake_xe_free(x);
}

static void test_hangs(void)
{
    const uint32_t ok[] = {0x10000002u, 0x200000, 0, 7, 0x05000000u};
    const uint32_t ggtt[] = {0x10400002u, 0x200000, 0, 7, 0x05000000u};
    const uint32_t reserved[] = {0x10000402u, 0x200000, 0, 7, 0x05000000u};
    const uint32_t qword_odd[] = {0x10200002u, 0x200000, 0, 7, 0x05000000u};
    const uint32_t qword_unaligned[] = {0x10200003u, 0x200004, 0, 7, 8, 0x05000000u};
    const uint32_t not_mi[] = {0x7a000003u, 0, 0, 0, 0x05000000u};
    const uint32_t store_to_batch[] = {0x10000002u, 0x100000, 0, 7, 0x05000000u};  /* read-only binding */
    const uint32_t runaway[] = {0, 0, 0, 0};          /* MI_NOOP to the end of the bound page, then a fault */
    run_one(ok, 5, 0);
    run_one(ggtt, 5, 1);
    run_one(reserved, 5, 1);
    run_one(qword_odd, 5, 1);
    run_one(qword_unaligned, 6, 1);
    run_one(not_mi, 5, 1);
    run_one(store_to_batch, 5, 1);
    run_one(runaway, 4, 1);
}

static void test_waits(void)
{
    struct fake_xe *x = open_fake("erestart-at=2,restart-ms=30");
    uint32_t s = syncobj_new(x);
    uint64_t t0 = fake_xe_now(x);
    /* drm_syncobj_array_wait: no fence and no WAIT_FOR_SUBMIT is EINVAL; with it the wait times out (ETIME 101) */
    CHECK_EQ(syncobj_wait(x, s, t0 + 100000000ull, 0), EINVAL);
    CHECK_EQ(syncobj_wait(x, s, t0 + 100000000ull, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT), ETIME);
    CHECK_EQ(fake_xe_now(x) - t0, 100000000ull);        /* the restart at 30 ms kept the absolute deadline */
    CHECK_EQ(stat_of(x, "ioctl-restart"), 1);
    CHECK_EQ(stat_of(x, "ioctl-etime"), 1);
    struct drm_syncobj_create sc = {0, DRM_SYNCOBJ_CREATE_SIGNALED};
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_SYNCOBJ_CREATE, &sc), 0);
    CHECK_EQ(syncobj_wait(x, sc.handle, 0, 0), 0);      /* a past deadline polls once */
    /* user fence, relative: a successful wait reports the remaining time (copied out on success only) */
    static _Alignas(8) uint64_t word;
    word = 5;
    struct drm_xe_wait_user_fence w;
    memset(&w, 0, sizeof(w));
    w.addr = (uint64_t)(uintptr_t)&word;
    w.op = DRM_XE_UFENCE_WAIT_OP_GTE;
    w.value = 5;
    w.mask = ~0ull;
    w.timeout = 1000;
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_XE_WAIT_USER_FENCE, &w), 0);
    CHECK_EQ(w.timeout, 1000);
    w.addr += 4;
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_XE_WAIT_USER_FENCE, &w), EINVAL);   /* addr & 7 */
    w.addr -= 4;
    w.op = DRM_XE_UFENCE_WAIT_OP_LTE + 1;
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_XE_WAIT_USER_FENCE, &w), EINVAL);
    w.op = DRM_XE_UFENCE_WAIT_OP_EQ;
    w.value = 6;
    w.timeout = -1;                                     /* infinite and nothing pending: the fake refuses */
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_XE_WAIT_USER_FENCE, &w), EDEADLK);
    /* a user fence on a bind is written when the bind completes */
    uint32_t vm = vm_new(x), bo = gem(x, 4096, DRM_XE_GEM_CPU_CACHING_WB);
    word = 0;
    struct drm_xe_sync us;
    memset(&us, 0, sizeof(us));
    us.type = DRM_XE_SYNC_TYPE_USER_FENCE;
    us.flags = DRM_XE_SYNC_FLAG_SIGNAL;
    us.addr = (uint64_t)(uintptr_t)&word;
    us.timeline_value = 42;
    struct drm_xe_vm_bind b;
    memset(&b, 0, sizeof(b));
    b.vm_id = vm;
    b.num_binds = 1;
    b.bind.obj = bo;
    b.bind.addr = 0x100000;
    b.bind.range = 4096;
    b.bind.pat_index = 1;
    b.bind.op = DRM_XE_VM_BIND_OP_MAP;
    b.num_syncs = 1;
    b.syncs = (uint64_t)(uintptr_t)&us;
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_XE_VM_BIND, &b), 0);
    CHECK_EQ(word, 0);
    w.value = 42;
    w.flags = DRM_XE_UFENCE_WAIT_FLAG_ABSTIME;
    w.timeout = (int64_t)(fake_xe_now(x) + 1000000ull);
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_XE_WAIT_USER_FENCE, &w), 0);
    CHECK_EQ(word, 42);
    us.flags = 0;                                       /* a user fence must signal (xe_sync_entry_parse) */
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_XE_VM_BIND, &b), EOPNOTSUPP);
    fake_xe_free(x);
}

static void test_injection(void)
{
    struct fake_xe *x = open_fake("enomem-at=2,efault-at=1");
    struct drm_xe_device_query q;
    memset(&q, 0, sizeof(q));
    q.query = DRM_XE_DEVICE_QUERY_ENGINES;
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_XE_DEVICE_QUERY, &q), 0);  /* the size call copies nothing */
    uint8_t buf[512];
    CHECK_EQ(q.size, 8 + 6 * 32);                       /* header 8 bytes, six LNL engines of 32 bytes */
    q.data = (uint64_t)(uintptr_t)buf;
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_XE_DEVICE_QUERY, &q), EFAULT);
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_XE_DEVICE_QUERY, &q), 0);
    CHECK_EQ(vm_new(x) != 0, 1);
    CHECK_EQ(syncobj_new(x), 0);                        /* allocation 2 fails */
    CHECK_EQ(stat_of(x, "syncobj-live"), 0);
    CHECK_EQ(syncobj_new(x) != 0, 1);
    fake_xe_free(x);
    x = open_fake("engines=ccs0+vecs1,mem-mib=1");
    q.size = 0;
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_XE_DEVICE_QUERY, &q), 0);
    CHECK_EQ(q.size, 8 + 2 * 32);
    CHECK_EQ(gem(x, 2u << 20, DRM_XE_GEM_CPU_CACHING_WB), 0);   /* over the GEM budget */
    fake_xe_free(x);
}

/* b19: VM_DESTROY returned while xe still held the VM's own bo and exec queue (22/2 read, 21/1 settled). */
static void test_teardown_lag(void)
{
    struct fake_xe *x = open_fake("teardown-lag-ms=200");
    int64_t bo = stat_of(x, "bo-live"), execq = stat_of(x, "execq-live");
    struct drm_xe_vm_destroy d;
    memset(&d, 0, sizeof(d));
    d.vm_id = vm_new(x);
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_XE_VM_DESTROY, &d), 0);
    CHECK_EQ(stat_of(x, "vm-live"), 0);
    CHECK_EQ(stat_of(x, "bo-live"), bo + 1);
    CHECK_EQ(stat_of(x, "execq-live"), execq + 1);
    fake_xe_advance(x, 199000000ull);
    CHECK_EQ(stat_of(x, "bo-live"), bo + 1);
    fake_xe_advance(x, 1000000ull);
    CHECK_EQ(stat_of(x, "bo-live"), bo);
    CHECK_EQ(stat_of(x, "execq-live"), execq);
    fake_xe_free(x);
}

/* The gate as the kext applies it (glue/core/UapiFilter.cpp, glue/xnu/uapi/bsxe_devfs.cpp bsxeIoctl), NullMoth's
 * 'N' MMAP/MUNMAP rules (nmx_linux_cdev.c) and the 6.14/drm-kmod argument checks the T1 fake had wrong. */
static void test_kext_fidelity(void)
{
    struct fake_xe *x = open_fake(NULL);
    uint32_t bo = gem(x, 8192, DRM_XE_GEM_CPU_CACHING_WB);
    CHECK(bo != 0);
    CHECK_EQ(stat_of(x, "ioctls"), 1);
    /* GEM_MMAP_OFFSET with flags: EINVAL at the gate (checkArgs), counted as a refusal, not as an ioctl */
    struct drm_xe_gem_mmap_offset mo;
    memset(&mo, 0, sizeof(mo));
    mo.handle = bo;
    mo.flags = 1;
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_XE_GEM_MMAP_OFFSET, &mo), EINVAL);
    CHECK_EQ(stat_of(x, "ioctl-refused"), 1);
    CHECK_EQ(stat_of(x, "ioctls"), 1);
    /* XNU copies an IOC_IN argument in before the gate: a NULL one is EFAULT and moves no counter */
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_XE_GEM_MMAP_OFFSET, NULL), EFAULT);
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_PRIME_HANDLE_TO_FD, NULL), EFAULT);
    CHECK_EQ(stat_of(x, "ioctl-refused"), 1);
    CHECK_EQ(stat_of(x, "ioctls"), 1);
    /* 'N' MMAP: prot is masked, not checked; FIXED needs a page-aligned non-zero address (then: not modelled) */
    mo.flags = 0;
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_XE_GEM_MMAP_OFFSET, &mo), 0);
    struct nmx_drm_mmap m = {mo.offset, 4000, PROT_READ | PROT_WRITE | PROT_EXEC, 0, 0};
    CHECK_EQ(fake_xe_ioctl(x, NMX_DRM_IOCTL_MMAP, &m), 0);
    CHECK(m.addr != 0);
    struct nmx_drm_mmap fixed = {mo.offset, 4096, PROT_READ, NMX_DRM_MMAP_FIXED, 0};
    CHECK_EQ(fake_xe_ioctl(x, NMX_DRM_IOCTL_MMAP, &fixed), EINVAL);
    fixed.addr = 0x10000800;
    CHECK_EQ(fake_xe_ioctl(x, NMX_DRM_IOCTL_MMAP, &fixed), EINVAL);
    struct nmx_drm_mmap huge = {mo.offset, (1ull << 40) + 4096, PROT_READ, 0, 0};
    CHECK_EQ(fake_xe_ioctl(x, NMX_DRM_IOCTL_MMAP, &huge), EINVAL);
    /* 'N' MUNMAP matches the page-rounded size the mapping was made with */
    struct nmx_drm_munmap u = {m.addr, 8192};
    CHECK_EQ(fake_xe_ioctl(x, NMX_DRM_IOCTL_MUNMAP, &u), EINVAL);
    u.size = 1;
    CHECK_EQ(fake_xe_ioctl(x, NMX_DRM_IOCTL_MUNMAP, &u), 0);
    CHECK_EQ(stat_of(x, "umaps-live"), 0);
    /* GEM_CREATE: the handle is out only; SCANOUT cannot be WB (xe_bo.c) */
    struct drm_xe_gem_create c;
    memset(&c, 0, sizeof(c));
    c.size = 4096;
    c.placement = 1;
    c.cpu_caching = DRM_XE_GEM_CPU_CACHING_WB;
    c.handle = 7;
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_XE_GEM_CREATE, &c), EINVAL);
    c.handle = 0;
    c.flags = DRM_XE_GEM_CREATE_FLAG_SCANOUT;
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_XE_GEM_CREATE, &c), EINVAL);
    c.cpu_caching = DRM_XE_GEM_CPU_CACHING_WC;
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_XE_GEM_CREATE, &c), 0);
    /* GET_CAP: drm_getcap's render-only caps */
    struct drm_get_cap cap = {0x6, 0};                  /* DRM_CAP_TIMESTAMP_MONOTONIC */
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_GET_CAP, &cap), 0);
    CHECK_EQ(cap.value, 1);
    cap.capability = 0x5;                               /* DRM_CAP_PRIME */
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_GET_CAP, &cap), 0);
    CHECK_EQ(cap.value, 3);
    /* GEM_CLOSE: pad is not checked (drm_gem_close_ioctl) */
    struct drm_gem_close gc = {c.handle, 0x55};
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_GEM_CLOSE, &gc), 0);
    /* SYNCOBJ_WAIT: no handles succeeds, WAIT_AVAILABLE is TIMELINE_WAIT's, pad is not checked */
    uint32_t so = syncobj_new(x);
    struct drm_syncobj_array sa = {(uint64_t)(uintptr_t)&so, 1, 0};
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_SYNCOBJ_SIGNAL, &sa), 0);
    struct drm_syncobj_wait w;
    memset(&w, 0, sizeof(w));
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_SYNCOBJ_WAIT, &w), 0);
    w.handles = (uint64_t)(uintptr_t)&so;
    w.count_handles = 1;
    w.flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE;
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_SYNCOBJ_WAIT, &w), EINVAL);
    w.flags = 0;
    w.pad = 1;
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_SYNCOBJ_WAIT, &w), 0);
    /* VM_BIND: the op's pad/reserved/extensions are not checked; num_binds == 0 only signals the syncs */
    uint32_t vm = vm_new(x), out = syncobj_new(x);
    struct drm_xe_vm_bind b;
    memset(&b, 0, sizeof(b));
    b.vm_id = vm;
    b.num_binds = 1;
    b.bind.obj = bo;
    b.bind.addr = 0x100000;
    b.bind.range = 4096;
    b.bind.pat_index = 1;
    b.bind.op = DRM_XE_VM_BIND_OP_MAP;
    b.bind.pad = 1;
    b.bind.reserved[0] = 1;
    b.bind.extensions = 1;
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_XE_VM_BIND, &b), 0);
    struct drm_xe_sync syncs[2];
    memset(syncs, 0, sizeof(syncs));
    syncs[0].type = DRM_XE_SYNC_TYPE_SYNCOBJ;
    syncs[0].handle = so;                               /* in: signalled */
    syncs[1].type = DRM_XE_SYNC_TYPE_SYNCOBJ;
    syncs[1].flags = DRM_XE_SYNC_FLAG_SIGNAL;
    syncs[1].handle = out;
    syncs[1].extensions = 9;                            /* xe_sync_entry_parse does not look at it */
    memset(&b, 0, sizeof(b));
    b.vm_id = vm;
    b.num_syncs = 2;
    b.syncs = (uint64_t)(uintptr_t)syncs;
    CHECK_EQ(syncobj_wait(x, out, 0, 0), EINVAL);       /* no fence yet */
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_XE_VM_BIND, &b), 0);
    CHECK_EQ(syncobj_wait(x, out, fake_xe_now(x), 0), 0);
    uint64_t word = 0;
    syncs[1].type = DRM_XE_SYNC_TYPE_USER_FENCE;        /* SYNC_PARSE_FLAG_DISALLOW_USER_FENCE */
    syncs[1].addr = (uint64_t)(uintptr_t)&word;
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_XE_VM_BIND, &b), EOPNOTSUPP);
    syncs[1].type = DRM_XE_SYNC_TYPE_SYNCOBJ;
    syncs[1].addr = 1ull << 32;                         /* upper_32_bits of a syncobj sync */
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_XE_VM_BIND, &b), EINVAL);
    syncs[1].addr = 0;
    b.exec_queue_id = 99;
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_XE_VM_BIND, &b), ENOENT);
    uint32_t q = queue_new(x, vm, DRM_XE_ENGINE_CLASS_COMPUTE, 0, 0);
    CHECK(q != 0);
    b.exec_queue_id = q;                                /* an engine queue is not a bind queue */
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_XE_VM_BIND, &b), EINVAL);
    b.exec_queue_id = 99;
    b.vm_id = 77;                                       /* the queue lookup comes before the VM's */
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_XE_VM_BIND, &b), ENOENT);
    /* two user fences in one call: num_ufence > 1 */
    uint64_t w2 = 0;
    struct drm_xe_sync uf[2];
    memset(uf, 0, sizeof(uf));
    for (int i = 0; i < 2; i++) {
        uf[i].type = DRM_XE_SYNC_TYPE_USER_FENCE;
        uf[i].flags = DRM_XE_SYNC_FLAG_SIGNAL;
        uf[i].addr = (uint64_t)(uintptr_t)(i ? &w2 : &word);
    }
    /* EXEC with no batch: no job, the out-syncs signal; two user fences are EINVAL */
    struct drm_xe_exec e;
    memset(&e, 0, sizeof(e));
    e.exec_queue_id = q;
    e.num_syncs = 2;
    e.syncs = (uint64_t)(uintptr_t)uf;
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_XE_EXEC, &e), EINVAL);
    e.num_syncs = 1;
    uf[0].timeline_value = 5;
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_XE_EXEC, &e), 0);
    CHECK_EQ(stat_of(x, "jobs-submitted"), 0);
    fake_xe_advance(x, 1);
    CHECK_EQ(word, 0);      /* an EXEC user fence is a GPU store by a job (xe_sync.c:191-192); no job, no write */
    e.num_batch_buffer = 2;
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_XE_EXEC, &e), EINVAL);
    /* EXEC_QUEUE_CREATE: eci.pad is not checked; SET_PROPERTY extensions are valid but not modelled */
    struct drm_xe_engine_class_instance eci = {DRM_XE_ENGINE_CLASS_COPY, 0, 0, 0x77};
    struct drm_xe_exec_queue_create qc;
    memset(&qc, 0, sizeof(qc));
    qc.width = 1;
    qc.num_placements = 1;
    qc.vm_id = vm;
    qc.instances = (uint64_t)(uintptr_t)&eci;
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, &qc), 0);
    qc.extensions = 1;
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, &qc), ENOSYS);
    qc.extensions = 0;
    qc.width = 0;
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, &qc), EINVAL);
    fake_xe_free(x);
}

/* An ERESTART re-runs the syscall: the gate passes it (and counts it as an ioctl) once per run. */
static void test_restart_counts(void)
{
    struct fake_xe *x = open_fake("erestart-at=1");
    uint32_t so = syncobj_new(x);
    struct drm_syncobj_array sa = {(uint64_t)(uintptr_t)&so, 1, 0};
    CHECK_EQ(fake_xe_ioctl(x, DRM_IOCTL_SYNCOBJ_SIGNAL, &sa), 0);
    CHECK_EQ(syncobj_wait(x, so, fake_xe_now(x) + 1000000ull, 0), 0);
    CHECK_EQ(stat_of(x, "ioctl-restart"), 0);           /* already signalled: nothing to interrupt */
    uint32_t pending = syncobj_new(x);
    CHECK_EQ(syncobj_wait(x, pending, fake_xe_now(x) + 1000000ull, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT), ETIME);
    CHECK_EQ(stat_of(x, "ioctl-restart"), 0);           /* the armed restart is the first wait's only */
    fake_xe_free(x);
    x = open_fake("erestart-at=1");
    pending = syncobj_new(x);
    CHECK_EQ(syncobj_wait(x, pending, fake_xe_now(x) + 1000000ull, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT), ETIME);
    CHECK_EQ(stat_of(x, "ioctl-restart"), 1);
    CHECK_EQ(stat_of(x, "ioctls"), 3);                  /* SYNCOBJ_CREATE, the wait, its restarted run */
    fake_xe_free(x);
}

int main(void)
{
    test_filter();
    test_open_and_copyout();
    test_bind_rules();
    test_overlap_and_batches();
    test_hangs();
    test_exec_user_fence_is_a_gpu_store();
    test_waits();
    test_injection();
    test_teardown_lag();
    test_kext_fidelity();
    test_restart_counts();
    printf("{\"suite\":\"fake_xe\",\"PASS\":%u,\"FAIL\":%u}\n", pass_count, fail_count);
    return fail_count ? 1 : 0;
}
