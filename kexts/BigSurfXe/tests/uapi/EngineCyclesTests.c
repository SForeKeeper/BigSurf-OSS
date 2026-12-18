/*
 * #100 D4a item 1: DRM_XE_DEVICE_QUERY_ENGINE_CYCLES as ANV issues it, run through xe_query.c's forked
 * query_engine_cycles (pasted in by tools/tests/test_xe_query_engine_cycles.py) with the kext's CLOCK_* values.
 * Doubles: one GT with one render engine, the RING_TIMESTAMP pair, forcewake, and the kernel clocks.
 */
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <drm/xe_drm.h>

typedef uint64_t u64;
typedef uint32_t u32;
typedef uint16_t u16;
typedef int bsxe_clockid_t;
#define clockid_t bsxe_clockid_t
#define __user
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define u64_to_user_ptr(x) ((void *)(uintptr_t)(x))
#define XE_IOCTL_DBG(xe, cond) ((void)(xe), (cond))
#define GRAPHICS_VER(xe) ((xe)->graphics_ver)
#define XE_MAX_GT_PER_TILE 2

/* the kext's clock ids (FreeBSD <sys/time.h> on xnu, nmx_xe_compat.h) */
// ACTUAL_CLOCK_IDS

enum xe_engine_class {
    XE_ENGINE_CLASS_RENDER = 0, XE_ENGINE_CLASS_VIDEO_DECODE = 1, XE_ENGINE_CLASS_VIDEO_ENHANCE = 2,
    XE_ENGINE_CLASS_COPY = 3, XE_ENGINE_CLASS_OTHER = 4, XE_ENGINE_CLASS_COMPUTE = 5,
};
enum { XE_FORCEWAKE_ALL = 0xff };

struct xe_reg { u32 addr; };
#define XE_REG(r) ((struct xe_reg){ .addr = (r) })
#define RING_TIMESTAMP(base) XE_REG((base) + 0x358)
#define RING_TIMESTAMP_UDW(base) XE_REG((base) + 0x358 + 4)

struct xe_mmio { int unused; };
struct xe_force_wake { int unused; };
struct xe_gt { struct xe_mmio mmio; struct xe_force_wake fw; };
struct xe_hw_engine { struct xe_gt *gt; u32 mmio_base; };
struct xe_device { int graphics_ver; struct xe_gt gt; struct xe_hw_engine rcs; };
struct drm_xe_device_query;

/* hardware: a 64-bit engine timestamp read as two halves; the low half can wrap between them */
static u64 ts_now = 0x00000001fffffff0ull;
static int ts_wrap_after_lower;
static int fw_fails;
static u64 mono_ns = 1000000, raw_ns = 2000000, real_ns = 3000000, boot_ns = 4000000;

static u32 xe_mmio_read32(struct xe_mmio *mmio, struct xe_reg reg)
{
    (void)mmio;
    if (reg.addr == 0x2000 + 0x358) {
        u32 lo = (u32)ts_now;
        if (ts_wrap_after_lower) { ts_now += 0x20; ts_wrap_after_lower = 0; }
        return lo;
    }
    if (reg.addr == 0x2000 + 0x358 + 4)
        return (u32)(ts_now >> 32);
    return 0xdeadbeef;
}

static u64 local_clock(void) { return 77; }
static u64 nmx_ktime_get_ns(void) { return mono_ns; }
static u64 nmx_ktime_get_raw_ns(void) { return raw_ns; }
static u64 nmx_ktime_get_real_ns(void) { return real_ns; }
static u64 nmx_ktime_get_boottime_ns(void) { return boot_ns; }
static u64 nmx_ktime_get_clocktai_ns(void) { return real_ns; }

static struct xe_gt *xe_device_get_gt(struct xe_device *xe, unsigned id) { return id == 0 ? &xe->gt : NULL; }
static struct xe_device *the_xe;
static struct xe_hw_engine *xe_gt_hw_engine(struct xe_gt *gt, enum xe_engine_class cls, u16 inst, int logical)
{
    (void)gt; (void)logical;
    return cls == XE_ENGINE_CLASS_RENDER && inst == 0 ? &the_xe->rcs : NULL;
}
#define gt_to_fw(gt) (&(gt)->fw)
static unsigned xe_force_wake_get(struct xe_force_wake *fw, int domains)
{
    (void)fw;
    return fw_fails ? 0 : (unsigned)domains;
}
static int xe_force_wake_ref_has_domain(unsigned ref, int domains) { return (ref & (unsigned)domains) == (unsigned)domains; }
static void xe_force_wake_put(struct xe_force_wake *fw, unsigned ref) { (void)fw; (void)ref; }
static int copy_from_user(void *to, const void *from, size_t n) { memcpy(to, from, n); return 0; }
#define put_user(v, p) (*(p) = (v), 0)

// ACTUAL_XE_QUERY

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

/* ANV (intel_gem.c xe_gem_read_correlate_cpu_gpu_timestamp + BigSurf 9001): one call, size = sizeof, clockid 1 */
static int anv_query(struct xe_device *xe, struct drm_xe_query_engine_cycles *ec, int clockid)
{
    memset(ec, 0, sizeof(*ec));
    ec->eci.engine_class = DRM_XE_ENGINE_CLASS_RENDER;
    ec->eci.engine_instance = 0;
    ec->eci.gt_id = 0;
    ec->clockid = clockid;
    struct drm_xe_device_query q = { .query = DRM_XE_DEVICE_QUERY_ENGINE_CYCLES, .size = sizeof(*ec),
                                     .data = (uintptr_t)ec };
    return query_engine_cycles(xe, &q);
}

int main(void)
{
    static struct xe_device xe = { .graphics_ver = 20 };
    xe.rcs.gt = &xe.gt;
    xe.rcs.mmio_base = 0x2000;
    the_xe = &xe;
    struct drm_xe_query_engine_cycles ec;

    /* size probe as Linux defines it */
    struct drm_xe_device_query probe = { .query = DRM_XE_DEVICE_QUERY_ENGINE_CYCLES };
    CHECK(query_engine_cycles(&xe, &probe) == 0 && probe.size == sizeof(ec));

    /* ANV's query: Linux CLOCK_MONOTONIC (1) is ktime_get */
    CHECK(anv_query(&xe, &ec, 1) == 0);
    CHECK(ec.cpu_timestamp == mono_ns);
    CHECK(ec.engine_cycles == 0x00000001fffffff0ull);
    CHECK(ec.width == 64);
    CHECK(ec.cpu_delta == 0);
    CHECK(ec.clockid == 1 && ec.eci.engine_class == DRM_XE_ENGINE_CLASS_RENDER);   /* inputs left as given */

    /* the other uAPI clocks, in Linux numbering */
    CHECK(anv_query(&xe, &ec, 4) == 0 && ec.cpu_timestamp == raw_ns);    /* CLOCK_MONOTONIC_RAW */
    CHECK(anv_query(&xe, &ec, 0) == 0 && ec.cpu_timestamp == real_ns);   /* CLOCK_REALTIME */
    CHECK(anv_query(&xe, &ec, 7) == 0 && ec.cpu_timestamp == boot_ns);   /* CLOCK_BOOTTIME */
    CHECK(anv_query(&xe, &ec, 11) == 0 && ec.cpu_timestamp == real_ns);  /* CLOCK_TAI */
    /* Darwin's CLOCK_MONOTONIC (6) is Linux CLOCK_MONOTONIC_COARSE, which xe refuses */
    CHECK(anv_query(&xe, &ec, 6) == -EINVAL);

    /* the low half wraps between the two upper reads: the retry reads the new upper */
    ts_now = 0x00000001fffffff0ull;
    ts_wrap_after_lower = 1;
    CHECK(anv_query(&xe, &ec, 1) == 0);
    CHECK(ec.engine_cycles == 0x0000000200000010ull);

    /* forcewake not acked */
    fw_fails = 1;
    CHECK(anv_query(&xe, &ec, 1) == -EIO);
    fw_fails = 0;

    if (failures)
        return 1;
    printf("engine cycles PASS\n");
    return 0;
}
