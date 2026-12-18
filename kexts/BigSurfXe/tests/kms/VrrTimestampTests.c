// SPDX-License-Identifier: MIT
/* Exercise the Intel scanline, DRM precision retries and the public timestamp result with
 * register and clock doubles. BSXS retained the signed position, not the frame-age register.
 * The age below selects the branch consistent with each captured observation. */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include "bsxe_vblank_capture.h"

typedef int64_t ktime_t;
typedef uint64_t u64;
struct timespec64 { long tv_sec, tv_nsec; };
struct drm_display_mode { int crtc_clock, crtc_htotal, crtc_vtotal, crtc_hsync_start, start; };
struct drm_vblank_crtc { struct drm_display_mode hwmode; };
struct drm_device { unsigned num_crtcs; struct drm_vblank_crtc vblank[1]; };
struct drm_crtc;
typedef bool (*timestamp_fn)(struct drm_crtc *, int *, ktime_t *, bool, struct bsxe_vblank_source_sample *);
struct drm_crtc_funcs { timestamp_fn get_vblank_timestamp; };
struct drm_crtc { struct drm_device *dev; unsigned index; struct drm_display_mode hwmode; struct drm_crtc_funcs *funcs; };
enum pipe { PIPE_A };
struct intel_display { struct drm_device *drm; struct { bool g4x; } platform; };
struct intel_crtc { struct drm_crtc base; enum pipe pipe; unsigned mode_flags; int vmax_vblank_start; };
typedef bool (*drm_vblank_get_scanout_position_func)(struct drm_crtc *, bool, int *, int *, ktime_t *, ktime_t *,
                                                     const struct drm_display_mode *, bool *, struct bsxe_vblank_source_sample *);
static struct intel_display mock_display;
static const int drm_timestamp_precision = 20;
#define I915_MODE_FLAG_VRR 1
#define I915_MODE_FLAG_USE_SCANLINE_COUNTER 2
#define DRM_TIMESTAMP_MAXRETRIES 3
#define DISPLAY_VER(d) 20
#define to_intel_display(d) (&mock_display)
#define to_intel_crtc(c) ((struct intel_crtc *)(c))
#define intel_mode_vtotal(m) ((m)->crtc_vtotal)
#define intel_mode_vblank_start(m) ((m)->start)
#define intel_mode_vblank_end(m) ((m)->crtc_vtotal)
#define local_irq_save(i) ((void)0)
#define local_irq_restore(i) ((void)0)
#define intel_vblank_section_enter(d) ((void)0)
#define intel_vblank_section_exit(d) ((void)0)
#define drm_WARN_ON(d,v) (v)
#define drm_WARN_ON_ONCE(d,v) ((void)0)
#define drm_dbg(...) ((void)0)
#define drm_dbg_core(...) ((void)0)
#define drm_dbg_vbl(dev,...) ((void)sizeof(printf(__VA_ARGS__)))
#define drm_err(...) ((void)0)
#define drm_drv_uses_atomic_modeset(d) true
#define drm_debug_enabled(d) false
#define min(a,b) ((a) < (b) ? (a) : (b))
#define intel_de_read_fw(d,reg) 0
#define PIPE_PIXEL_MASK 0
#define PIPE_PIXEL_SHIFT 0
#define ktime_to_ns(t) (t)
#define div_s64(a,b) ((a)/(b))
#define ktime_sub_ns(a,b) ((a)-(b))
#define ktime_to_timespec64(t) ((struct timespec64){0})
struct query { int raw, age; ktime_t begin, end; };
static struct query query[3];
static unsigned clock_reads;
static ktime_t ktime_get(void) {
    unsigned i = clock_reads++;
    if (i >= 6) return 999;
    return i % 2 ? query[i/2].end : query[i/2].begin;
}
static int intel_crtc_scanlines_since_frame_timestamp(struct intel_crtc *c) { return query[clock_reads/2].age; }
static int __intel_get_crtc_scanline(struct intel_crtc *c, struct bsxe_vblank_source_sample *s) {
    int raw = query[clock_reads/2].raw;
    if (s) {
        s->raw_position = raw;
        s->position_kind = BSXE_POS_SCANLINE;
    }
    return (raw + 1) % c->base.dev->vblank[0].hwmode.crtc_vtotal;
}

// ACTUAL_TIMESTAMP

int main(void) {
    struct drm_crtc_funcs funcs = {intel_crtc_get_vblank_timestamp};
    struct drm_device dev = {1, {{{715201, 2980, 4444, 0, 1920}}}};
    struct intel_crtc crtc = {{&dev, 0, {}, &funcs}, PIPE_A, I915_MODE_FLAG_VRR, 4364};
    struct bsxe_vblank_source_sample s = {};
    struct query elastic = {2401, 2402, 382526288266, 382526304503};
    struct query guard = {1932, 12, 382534651714, 382534661531};
    ktime_t out;
    for (int armed = 0; armed <= 1; ++armed) {
        struct bsxe_vblank_source_sample *capture = armed ? &s : NULL;
        query[0] = elastic; clock_reads = 0;
        assert(!drm_crtc_get_last_vbltimestamp(&crtc.base, &out, true, capture));
        assert(out == 0 && clock_reads == 2);
        if (armed) assert(s.raw_position == 2401 && s.vpos == -2042 && s.end_ns == 382526304503);
        query[0] = guard; clock_reads = 0;
        assert(drm_crtc_get_last_vbltimestamp(&crtc.base, &out, true, capture));
        assert(out == 382534944863 && clock_reads == 2);
        if (armed) assert(s.raw_position == 1932 && s.vpos == -68);
    }
    /* A precision retry can cross the decision. Only the final paired query survives. */
    query[0] = elastic; query[0].begin -= 30000; query[1] = guard; clock_reads = 0;
    assert(drm_crtc_get_last_vbltimestamp(&crtc.base, &out, true, &s));
    assert(clock_reads == 4 && out == 382534944863 && s.raw_position == 1932);
    /* The same scanline on a nominal fixed mode has a known end. */
    crtc.mode_flags = 0; query[0] = elastic; clock_reads = 0;
    assert(drm_crtc_get_last_vbltimestamp(&crtc.base, &out, true, NULL));
    assert(out == 382534812824 && clock_reads == 2);
    /* An ordinary unsupported query retains DRM's clock fallback. */
    funcs.get_vblank_timestamp = NULL; clock_reads = 0;
    assert(!drm_crtc_get_last_vbltimestamp(&crtc.base, &out, true, NULL));
    assert(out == elastic.begin && clock_reads == 1);
    puts("VRR timestamp PASS");
}
