/* SPDX-License-Identifier: MIT
 * #297 cursor stage 1: production import entry points on GEM/framebuffer doubles.
 * Budget: one BO import, one framebuffer creation, one GGTT bind, no atomic commit per image.
 * Failure budgets: no allocation for invalid geometry; no bind on import/framebuffer failure.
 * #986: a cursor image is written from the CPU cache to memory once, after its pages are mapped and before its
 * framebuffer exists; a failed write makes no framebuffer; a head's surface is not flushed.
 */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "bsxe_kms.h"

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define U32_MAX UINT32_MAX
#define PAGE_SIZE 4096ull
#define round_up(x, a) (((x) + (a) - 1) & ~((a) - 1))
#define ERR_PTR(e) ((void *)(intptr_t)(e))
#define PTR_ERR(p) ((intptr_t)(p))
#define IS_ERR(p) ((uintptr_t)(p) >= (uintptr_t)-4095)
#define DRM_FORMAT_XRGB8888 0x34325258u
#define DRM_FORMAT_ARGB8888 0x34325241u
#define DRM_FORMAT_XRGB2101010 0x30335258u
#define DRM_FORMAT_XBGR16161616F 0x48344258u
#define DRM_FORMAT_MOD_LINEAR 0
#define DRM_MODE_FB_MODIFIERS 2

struct drm_device { int dummy; } device;
struct drm_format_info { uint32_t format; } info;
// ACTUAL_BUF
struct dma_buf { void *priv; } dmabuf;
struct dma_buf_attachment { struct dma_buf *dmabuf; } attachment = { &dmabuf };
struct drm_gem_object { unsigned refs; struct dma_buf_attachment *import_attach; } object;
struct drm_framebuffer { struct drm_format_info *format; unsigned refs; struct drm_gem_object *obj[4]; } framebuffer;
static struct bsxe_kms_buf buf;
static int cookie;
struct drm_mode_fb_cmd2 {
    uint32_t width, height, pixel_format, flags, pitches[4];
    uint64_t modifier[4];
};
struct memory { uint64_t bytes; bool retained; } memory;
static struct drm_mode_fb_cmd2 seen;
static bool present = true;
static int import_error, framebuffer_error, flush_error;
static unsigned imports, creates, binds, gem_puts, releases, flushes;

static struct drm_device *bsxe_kms_drm(void) { return present ? &device : NULL; }
static struct drm_gem_object *bsxe_kms_bo(struct drm_device *dev, void *md, uint64_t physical, uint64_t bytes)
{
    assert(dev == &device && md == &memory && physical == 0);
    imports++;
    if (bytes > memory.bytes) return ERR_PTR(-EINVAL); /* memory_map's descriptor length check */
    if (import_error) return ERR_PTR(import_error);
    assert(!object.refs && !memory.retained);
    memory.retained = true;
    object.refs = 1;
    buf = (struct bsxe_kms_buf){ .cookie = &cookie };
    dmabuf.priv = &buf;
    object.import_attach = &attachment;
    return &object;
}
/* glue/xnu/uapi/bsxe_kms_nub.cpp: clflush of every line of the mapping's descriptor */
static int bsxe_kms_memory_flush(void *c)
{
    assert(c == &cookie && memory.retained && !creates); /* the mapped pages, before any framebuffer */
    flushes++;
    return flush_error;
}
static struct drm_framebuffer *intel_framebuffer_create(struct drm_gem_object *obj, const struct drm_mode_fb_cmd2 *cmd)
{
    assert(obj == &object && object.refs == 1);
    creates++;
    seen = *cmd;
    if (framebuffer_error) return ERR_PTR(framebuffer_error);
    object.refs++; /* intel_fb_bo_framebuffer_init retains the BO */
    info.format = cmd->pixel_format;
    framebuffer.format = &info;
    framebuffer.obj[0] = obj;
    framebuffer.refs = 1;
    return &framebuffer;
}
static void bsxe_kms_ggtt_bind(struct drm_gem_object *obj) { assert(obj == &object); binds++; }
static void drm_gem_object_put(struct drm_gem_object *obj)
{
    assert(obj == &object && object.refs);
    gem_puts++;
    if (!--object.refs) { memory.retained = false; releases++; }
}
static void drm_framebuffer_put(struct drm_framebuffer *fb)
{
    assert(fb == &framebuffer && fb->refs);
    if (!--fb->refs) drm_gem_object_put(&object);
}

// ACTUAL_FORMATS
// ACTUAL_FB_CMD
// ACTUAL_FB_IMPORT

static void reset(void)
{
    assert(!object.refs && !framebuffer.refs && !memory.retained);
    present = true;
    import_error = framebuffer_error = flush_error = 0;
    imports = creates = binds = gem_puts = releases = flushes = 0;
    memory.bytes = 256 * 256 * 4;
}
static void successful_image(uint32_t size)
{
    reset();
    int err = -999;
    struct drm_framebuffer *fb = bsxe_kms_cursor_fb_create(&memory, size, &err);
    assert(fb == &framebuffer && !err);
    assert(seen.width == size && seen.height == size && seen.pitches[0] == size * 4);
    assert(seen.pixel_format == DRM_FORMAT_ARGB8888);
    assert(seen.modifier[0] == DRM_FORMAT_MOD_LINEAR && seen.flags == DRM_MODE_FB_MODIFIERS);
    assert(!bsxe_kms_fb_format(fb)); /* never accepted as a primary BGRA surface */
    assert(imports == 1 && creates == 1 && binds == 1 && gem_puts == 1 && !releases);
    assert(flushes == 1 && bsxe_kms_fb_flushed(fb)); /* #986: in memory before a plane can show it */
    assert(memory.retained && object.refs == 1);
    fb->refs++; /* a plane state can outlive the uploader's framebuffer reference */
    bsxe_kms_fb_put(fb);
    assert(memory.retained && fb->refs == 1 && !releases);
    bsxe_kms_fb_put(fb);
    assert(!memory.retained && releases == 1 && gem_puts == 2);
}
int main(void)
{
    successful_image(64);
    successful_image(128);
    successful_image(256);
    const uint32_t invalid[] = {0, 1, 32, 63, 65, 127, 129, 255, 257, UINT32_MAX};
    for (unsigned i = 0; i < ARRAY_SIZE(invalid); i++) {
        reset();
        int err = 0;
        assert(!bsxe_kms_cursor_fb_create(&memory, invalid[i], &err) && err == -EINVAL);
        assert(!imports && !creates && !binds && !gem_puts);
    }
    reset();
    int err = 0;
    assert(!bsxe_kms_cursor_fb_create(NULL, 64, &err) && err == -EINVAL && !imports);
    present = false;
    assert(!bsxe_kms_cursor_fb_create(&memory, 64, &err) && err == -ENODEV && !imports);
    assert(!bsxe_kms_fb_create(NULL, 0, 0, 0, 0, &err) && err == -ENODEV && !imports);
    reset();
    memory.bytes = 64 * 64 * 4 - 1;
    assert(!bsxe_kms_cursor_fb_create(&memory, 64, &err) && err == -EINVAL);
    assert(imports == 1 && !creates && !binds && !gem_puts && !memory.retained);
    const int failures[] = {-ENOMEM, -EIO, -EINVAL};
    for (unsigned i = 0; i < ARRAY_SIZE(failures); i++) {
        reset();
        import_error = failures[i];
        assert(!bsxe_kms_cursor_fb_create(&memory, 128, &err) && err == failures[i]);
        assert(imports == 1 && !creates && !binds && !gem_puts && !memory.retained);
        reset();
        framebuffer_error = failures[i];
        assert(!bsxe_kms_cursor_fb_create(&memory, 128, &err) && err == failures[i]);
        assert(imports == 1 && creates == 1 && !binds && gem_puts == 1 && releases == 1 && !memory.retained);
        reset();
        flush_error = failures[i]; /* #986: an image that could not be written to memory is never a framebuffer */
        assert(!bsxe_kms_cursor_fb_create(&memory, 128, &err) && err == failures[i]);
        assert(imports == 1 && flushes == 1 && !creates && !binds && gem_puts == 1 && releases == 1);
        assert(!memory.retained);
    }
    const uint32_t formats[] = {BSXE_KMS_FORMAT_BGRA, BSXE_KMS_FORMAT_L10R, BSXE_KMS_FORMAT_RGHA};
    const uint32_t drm[] = {DRM_FORMAT_XRGB8888, DRM_FORMAT_XRGB2101010, DRM_FORMAT_XBGR16161616F};
    for (unsigned i = 0; i < ARRAY_SIZE(formats); i++) {
        reset();
        unsigned pitch = i == 2 ? 512 : 256;
        struct drm_framebuffer *fb = bsxe_kms_fb_create(&memory, 64, 64, pitch, formats[i], &err);
        assert(fb && !err && seen.pixel_format == drm[i] && bsxe_kms_fb_format(fb) == formats[i]);
        assert(imports == 1 && creates == 1 && binds == 1 && gem_puts == 1);
        assert(!flushes && !bsxe_kms_fb_flushed(fb)); /* a head's surface has no CPU-cached writer */
        bsxe_kms_fb_put(fb);
    }
    reset();
    assert(!bsxe_kms_fb_create(&memory, 64, 64, 256, DRM_FORMAT_ARGB8888, &err) && err == -EINVAL);
    assert(!bsxe_kms_fb_create(&memory, 64, 64, 255, BSXE_KMS_FORMAT_BGRA, &err) && err == -EINVAL);
    assert(!imports && !creates && !binds);
    bsxe_kms_fb_put(NULL);
    puts("cursor fb PASS");
    return 0;
}
