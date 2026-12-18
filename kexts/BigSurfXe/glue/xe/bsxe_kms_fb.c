// SPDX-License-Identifier: MIT
/*
 * #107 S2 B3: framebuffers for scanout from imported pages, and the KMS bridge's xe/i915 calls
 * Build profile disp only.
 *
 * A framebuffer over macOS memory (an IOSurface pin, a head's CPU buffer, the firmware RAM block at takeover):
 *   1. the pages' device addresses: bsxe_kms_memory_map (glue/xnu/uapi/bsxe_kms_nub.cpp), with the descriptor
 *      retained and prepared by the mapping itself;
 *   2. dma_buf_export with ops whose map_dma_buf returns an sg_table of those runs (the shim's in-kernel dma-buf,
 *      shim/nullmoth/override/src/nmx_dma_buf.c);
 *   3. xe_gem_prime_import: an sg-type xe_bo whose pages come through the attachment (xe_dma_buf.c:209-229,
 *      xe_bo.c:579-590);
 *   4. intel_framebuffer_create(format, pitch, linear) (intel_fb.c:2196), which marks the BO scanout; the format is
 *      the contract's (#128 X5b-1: XRGB8888, XRGB2101010 or XBGR16161616F, bsxe_kms_formats).
 * Pinning is the engine's: every commit's intel_plane_pin_fb takes a GGTT node and writes the PTEs (xe_fb_pin.c).
 * The last drm_framebuffer reference frees the BO, which detaches and drops the dma-buf, whose release unmaps the
 * pages and releases the descriptor.
 */
#include <linux/dma-buf.h>
#include <linux/err.h>
#include <linux/ktime.h>
#include <linux/mutex.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>

#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem.h>
#include <drm/drm_modeset_lock.h>
#include <drm/drm_print.h>

#include "i915_reg.h"
#include "intel_atomic.h"
#include "intel_backlight.h"
#include "intel_cdclk.h"
#include "intel_crtc.h"
#include "intel_de.h"
#include "intel_display.h"
#include "intel_display_power.h"
#include "intel_display_types.h"
#include "intel_dp.h"
#include "intel_dp_link_training.h"
#include "intel_fb.h"
#include "intel_pipe_crc_regs.h"
#include "intel_psr.h"
#include "intel_tc.h"
#include "intel_vrr.h"
#include "xe_bo.h"
#include "xe_device.h"
#include "xe_dma_buf.h"
#include "xe_ggtt.h"

#include "bsxe_hooks.h"
int bsxe_vsnprintf(char *buf, size_t size, const char *fmt, va_list ap);	/* bsxe_printf.c, handles %pV */
#include "bsxe_kms_internal.h"

struct bsxe_kms_buf {
	void *cookie;				/* bsxe_kms_memory_map's record */
	const struct bsxe_kms_run *runs;
	uint32_t count;
	bool flushed;				/* #986: bsxe_kms_memory_flush wrote the image to memory */
};

static struct sg_table *bsxe_kms_buf_map(struct dma_buf_attachment *attach, enum dma_data_direction dir)
{
	struct bsxe_kms_buf *buf = attach->dmabuf->priv;
	struct sg_table *sgt = kzalloc(sizeof(*sgt), GFP_KERNEL);
	struct scatterlist *sg;
	unsigned int i;

	if (!sgt)
		return ERR_PTR(-ENOMEM);
	if (sg_alloc_table(sgt, buf->count, GFP_KERNEL)) {
		kfree(sgt);
		return ERR_PTR(-ENOMEM);
	}
	for_each_sg(sgt->sgl, sg, buf->count, i) {
		sg->offset = 0;
		sg_dma_address(sg) = buf->runs[i].addr;
		sg_dma_len(sg) = (unsigned int)buf->runs[i].bytes;
	}
	return sgt;
}

static void bsxe_kms_buf_unmap(struct dma_buf_attachment *attach, struct sg_table *sgt, enum dma_data_direction dir)
{
	sg_free_table(sgt);
	kfree(sgt);
}

static void bsxe_kms_buf_release(struct dma_buf *dmabuf)
{
	struct bsxe_kms_buf *buf = dmabuf->priv;

	bsxe_kms_memory_unmap(buf->cookie);
	kfree(buf);
}

static const struct dma_buf_ops bsxe_kms_buf_ops = {
	.map_dma_buf = bsxe_kms_buf_map,
	.unmap_dma_buf = bsxe_kms_buf_unmap,
	.release = bsxe_kms_buf_release,
};

/* The BO over an already mapped buffer; consumes buf (freed by the dma-buf's release from here on). */
static struct drm_gem_object *bsxe_kms_import(struct drm_device *dev, struct bsxe_kms_buf *buf, uint64_t bytes)
{
	DEFINE_DMA_BUF_EXPORT_INFO(info);
	struct drm_gem_object *obj;
	struct dma_buf *dmabuf;

	info.ops = &bsxe_kms_buf_ops;
	info.size = bytes;
	info.priv = buf;
	info.exp_name = "bsxe-kms";
	dmabuf = dma_buf_export(&info);
	if (IS_ERR(dmabuf)) {
		bsxe_kms_memory_unmap(buf->cookie);
		kfree(buf);
		return ERR_CAST(dmabuf);
	}
	obj = xe_gem_prime_import(dev, dmabuf);	/* takes its own dma-buf reference */
	dma_buf_put(dmabuf);
	return obj;
}

static struct drm_gem_object *bsxe_kms_bo(struct drm_device *dev, void *memory, uint64_t physical, uint64_t bytes)
{
	struct bsxe_kms_buf *buf = kzalloc(sizeof(*buf), GFP_KERNEL);
	int ret;

	if (!buf)
		return ERR_PTR(-ENOMEM);
	ret = bsxe_kms_memory_map(memory, physical, bytes, &buf->cookie, &buf->runs, &buf->count);
	if (ret) {
		kfree(buf);
		return ERR_PTR(ret);
	}
	return bsxe_kms_import(dev, buf, bytes);
}

/* #128 X5b-1: the contract's scanout formats (PLAN-x5b.md section 5.1), the formats of icl_hdr_plane_formats that
 * macOS display surfaces have (skl_universal_plane.c:137-151, the primary plane of every pipe on display 20):
 *   'BGRA' bytes B, G, R, X                          = XRGB8888, PLANE_CTL format XRGB_8888
 *   'l10r' [31:0] x:R:G:B 2:10:10:10 little endian   = XRGB2101010 (drm_fourcc.h:203), XRGB_2101010
 *   'RGhA' [63:0] x:B:G:R 16:16:16:16 half float     = XBGR16161616F (drm_fourcc.h:226), XRGB_16161616F + RGBX order
 * The X variants: the primary plane ignores the surface's alpha, as today's XRGB8888 does. The host tests cut this
 * block (tools/tests/test_xe_kms.py). */
static const struct {
	uint32_t format, drm, cpp;
} bsxe_kms_formats[] = {
	{ BSXE_KMS_FORMAT_BGRA, DRM_FORMAT_XRGB8888, 4 },
	{ BSXE_KMS_FORMAT_L10R, DRM_FORMAT_XRGB2101010, 4 },
	{ BSXE_KMS_FORMAT_RGHA, DRM_FORMAT_XBGR16161616F, 8 },
};

uint32_t bsxe_kms_format_drm(uint32_t format)
{
	for (size_t i = 0; i < ARRAY_SIZE(bsxe_kms_formats); i++)
		if (bsxe_kms_formats[i].format == format)
			return bsxe_kms_formats[i].drm;
	return 0;
}

int bsxe_kms_format_cpp(uint32_t format)
{
	for (size_t i = 0; i < ARRAY_SIZE(bsxe_kms_formats); i++)
		if (bsxe_kms_formats[i].format == format)
			return (int)bsxe_kms_formats[i].cpp;
	return 0;
}

uint32_t bsxe_kms_fb_format(const struct drm_framebuffer *fb)
{
	for (size_t i = 0; fb && fb->format && i < ARRAY_SIZE(bsxe_kms_formats); i++)
		if (bsxe_kms_formats[i].drm == fb->format->format)
			return bsxe_kms_formats[i].format;
	return 0;
}

/* The geometry bsxe_kms_fb_create takes: a known format, a non-empty size, a pitch of at least cpp x width that is
 * 64-byte aligned (the linear stride alignment, intel_fb.c intel_fb_stride_alignment) and fits the command's u32. */
int bsxe_kms_fb_geometry(uint32_t format, uint32_t width, uint32_t height, uint64_t pitch)
{
	int cpp = bsxe_kms_format_cpp(format);

	return cpp && width && height && pitch >= (uint64_t)cpp * width && !(pitch & 63) && pitch <= U32_MAX ? 0 : -EINVAL;
}
/* end of bsxe_kms formats */

static void bsxe_kms_fb_cmd(struct drm_mode_fb_cmd2 *cmd, uint32_t width, uint32_t height, uint64_t pitch,
			    uint32_t format)
{
	memset(cmd, 0, sizeof(*cmd));
	cmd->pixel_format = format;   /* DRM FourCC: primary X formats or cursor ARGB8888 */
	cmd->width = width;
	cmd->height = height;
	cmd->pitches[0] = (uint32_t)pitch;
	cmd->modifier[0] = DRM_FORMAT_MOD_LINEAR;
	cmd->flags = DRM_MODE_FB_MODIFIERS;
}

struct drm_device *bsxe_kms_drm(void)
{
	struct xe_device *xe = bsxe_xe_device();

	return xe && xe->info.probe_display ? &xe->drm : NULL;
}

int bsxe_kms_display_probed(void)
{
	return bsxe_kms_drm() != NULL;
}

/* ---- #108 R2: one GGTT bind per scanout framebuffer ---------------------------------------------------------- */

static DEFINE_MUTEX(bsxe_kms_bind_lock);
static struct bsxe_kms_bind_record bsxe_kms_binds;

void bsxe_kms_bind_result(struct bsxe_kms_bind_record *out)
{
	mutex_lock(&bsxe_kms_bind_lock);
	*out = bsxe_kms_binds;
	mutex_unlock(&bsxe_kms_bind_lock);
}

/* The framebuffer's BO gets its GGTT node, as xe gives one to a BO created with XE_BO_FLAG_GGTT (xe_bo.c
 * __xe_bo_create_locked -> xe_ggtt_insert_bo, under the BO's lock): __xe_pin_fb_vma_ggtt then takes the node
 * (xe_fb_pin.c:216-217) and writes nothing, and __xe_unpin_fb_vma leaves it (xe_fb_pin.c:350-354). The node lives
 * as long as the BO: xe_ttm_bo_destroy removes it (xe_bo.c:1217-1218; xe_ggtt_node_remove clears the PTEs to
 * scratch under ggtt->lock, without a TLB invalidation, as the display pin's own removal does: no GT engine reads
 * these entries). The PTEs keep pointing at the right pages while the BO is unpinned between flips: an imported
 * BO's pages are the exporter's, wired by bsxe_kms_memory_map until the dma-buf's release, which follows the BO's
 * destruction; a TTM move only rebuilds the same sg table. drm_mm places the node in a hole, never in the firmware
 * balloons (E-GGTT-1) or the RAM block's adopted node. A failed insert leaves the per-flip pin. */
static void bsxe_kms_ggtt_bind(struct drm_gem_object *obj)
{
	struct xe_bo *bo = gem_to_xe_bo(obj);
	struct xe_ggtt *ggtt = xe_device_get_root_tile(xe_bo_device(bo))->mem.ggtt;
	ktime_t t0 = ktime_get();
	uint64_t us, flush_ns = 0;
	uint32_t writes = 0;
	int ret;

	bsxe_kms_flush_timing(1, NULL, NULL);
	ret = xe_bo_lock(bo, false);
	if (!ret) {
		ret = xe_ggtt_insert_bo(ggtt, bo);
		xe_bo_unlock(bo);
	}
	bsxe_kms_flush_timing(0, &flush_ns, &writes);
	us = (uint64_t)ktime_to_ns(ktime_sub(ktime_get(), t0)) / 1000;
	mutex_lock(&bsxe_kms_bind_lock);
	if (ret) {
		bsxe_kms_binds.failed++;
	} else {
		bsxe_kms_binds.count++;
		bsxe_kms_binds.sum_us += us;
		if (us > bsxe_kms_binds.max_us)
			bsxe_kms_binds.max_us = us;
		bsxe_kms_binds.flush_us += flush_ns / 1000;
		bsxe_kms_binds.flush_writes += writes;
	}
	mutex_unlock(&bsxe_kms_bind_lock);
}
/* end of bsxe_kms_ggtt_bind */

/* #986: an image the framebuffer's owner wrote with the CPU (the hardware cursor image) is written from the CPU's
 * caches to memory before its framebuffer exists: display scanout reads memory and is never coherent with the CPU
 * cache (xe_bo.c xe_ttm_tt_create; Linux maps scanout pages write-combined, and i915 clflushes a CPU-written
 * object in i915_gem_object_pin_to_display_plane). Without it a plane showed the pages' older contents wherever a
 * line had not left the cache yet: strips and dashes of garbage in the pointer's plane after a new image. */
static int bsxe_kms_bo_flush(struct drm_gem_object *obj)
{
	struct bsxe_kms_buf *buf = obj->import_attach ? obj->import_attach->dmabuf->priv : NULL;
	int ret = buf ? bsxe_kms_memory_flush(buf->cookie) : -EINVAL;

	if (!ret)
		buf->flushed = true;
	return ret;
}

int bsxe_kms_fb_flushed(const struct drm_framebuffer *fb)
{
	const struct drm_gem_object *obj = fb ? fb->obj[0] : NULL;
	const struct bsxe_kms_buf *buf = obj && obj->import_attach ? obj->import_attach->dmabuf->priv : NULL;

	return buf && buf->flushed;
}

/* Both callers validated their geometry. The descriptor is wired/retained by bsxe_kms_bo until the
 * imported GEM object's dma-buf is released; an atomic plane state can keep the framebuffer after its
 * caller drops its reference. A cursor image must not be overwritten while such a state can read it. */
static struct drm_framebuffer *bsxe_kms_fb_import(struct drm_device *dev, void *memory, uint32_t width,
						uint32_t height, uint64_t pitch, uint32_t format, bool cpu_image,
						int *err)
{
	struct drm_mode_fb_cmd2 cmd;
	struct drm_framebuffer *fb;
	struct drm_gem_object *obj;
	uint64_t bytes = pitch * height;
	int ret;

	obj = bsxe_kms_bo(dev, memory, 0, round_up(bytes, PAGE_SIZE));
	if (IS_ERR(obj)) {
		*err = (int)PTR_ERR(obj);
		return NULL;
	}
	ret = cpu_image ? bsxe_kms_bo_flush(obj) : 0;	/* #986: before a framebuffer can reach a plane */
	if (ret) {
		drm_gem_object_put(obj);
		*err = ret;
		return NULL;
	}
	bsxe_kms_fb_cmd(&cmd, width, height, pitch, format);
	fb = intel_framebuffer_create(obj, &cmd);	/* marks the BO scanout */
	if (!IS_ERR(fb))
		bsxe_kms_ggtt_bind(obj);
	drm_gem_object_put(obj);	/* the framebuffer holds its own (intel_fb_bo_framebuffer_init) */
	if (IS_ERR(fb)) {
		*err = (int)PTR_ERR(fb);
		return NULL;
	}
	return fb;
}

struct drm_framebuffer *bsxe_kms_fb_create(void *memory, uint32_t width, uint32_t height, uint64_t pitch,
					   uint32_t format, int *err)
{
	struct drm_device *dev = bsxe_kms_drm();

	*err = 0;
	if (!dev) {
		*err = -ENODEV;
		return NULL;
	}
	if (!memory || bsxe_kms_fb_geometry(format, width, height, pitch)) {
		*err = -EINVAL;
		return NULL;
	}
	/* a head's surface: written by the GPU or through the aperture's write-combined mapping */
	return bsxe_kms_fb_import(dev, memory, width, height, pitch, bsxe_kms_format_drm(format), false, err);
}

/* #297 cursor stage 1: a padded square image, not a new primary scanout format. intel_cursor.c
 * i9xx_cursor_size_ok admits widths 64/128/256; square images also work without CUR_FBC. The
 * cursor's stride must be exactly width * 4 (i9xx_check_cursor). Transparent padding belongs to
 * the uploader; memory bytes are B,G,R,A, DRM_FORMAT_ARGB8888, not primary's alpha-ignoring XRGB. */
struct drm_framebuffer *bsxe_kms_cursor_fb_create(void *memory, uint32_t size, int *err)
{
	struct drm_device *dev = bsxe_kms_drm();

	*err = 0;
	if (!dev) {
		*err = -ENODEV;
		return NULL;
	}
	if (!memory || (size != 64 && size != 128 && size != 256)) {
		*err = -EINVAL;
		return NULL;
	}
	return bsxe_kms_fb_import(dev, memory, size, size, (uint64_t)size * 4, DRM_FORMAT_ARGB8888, true, err);
}

void bsxe_kms_fb_put(struct drm_framebuffer *fb)
{
	if (fb)
		drm_framebuffer_put(fb);
}

/* #479: a level set while the panel's connector has no CRTC is kept for its next enable. intel_backlight_set_acpi
 * drops it (intel_backlight.c:313: no CRTC only happens during init on Linux), but here the panel is offline with the
 * lid closed and an external online (#572: BSXE_KMS_DISABLE clears the connector's CRTC, bsxe_kms_bridge.c:627), and
 * AppleBacklightDisplay's dsyp On after the lid opens arrives before WindowServer's modeset relights the panel. The
 * dsyp Off before it left backlight.level 0, and __intel_backlight_enable lights the panel at backlight.level
 * (intel_backlight.c:777), so without the stored level the panel came back dark. The level is clamp_user_to_hw's. */
static void bsxe_kms_backlight_apply(const struct drm_connector_state *cs, u32 level, u32 max)
{
	struct intel_connector *c = to_intel_connector(cs->connector);
	struct intel_display *display = to_intel_display(cs->connector->dev);
	struct intel_panel *panel = &c->panel;
	u64 hw;

	if (cs->crtc || !max) {
		intel_backlight_set_acpi(cs, level, max);	/* as intel_opregion.c:524 */
		return;
	}
	mutex_lock(&display->backlight.lock);
	hw = DIV_ROUND_CLOSEST_ULL(mul_u32_u32(level < max ? level : max, panel->backlight.max), max);
	panel->backlight.level = clamp((u32)hw, panel->backlight.min, panel->backlight.max);
	mutex_unlock(&display->backlight.lock);
}
/* end of bsxe_kms_backlight_apply */

int bsxe_kms_backlight(struct drm_connector *connector, uint32_t set, uint32_t *level, uint32_t *max)
{
	struct intel_connector *c = to_intel_connector(connector);
	struct drm_modeset_acquire_ctx ctx;
	int ret;

	if (!c->panel.backlight.present)
		return -ENODEV;
	drm_modeset_acquire_init(&ctx, 0);
retry:
	ret = drm_modeset_lock(&connector->dev->mode_config.connection_mutex, &ctx);
	if (ret == -EDEADLK) {
		drm_modeset_backoff(&ctx);
		goto retry;
	}
	if (!ret) {
		if (set)
			bsxe_kms_backlight_apply(connector->state, *level, *max);
		*level = c->panel.backlight.level;
		*max = c->panel.backlight.max;
	}
	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);
	return ret;
}

/* #126 X3: Linux's DSC debug switch (intel_display_debugfs.c:1033-1126). The fields are read by the next compute:
 * force_dsc_en takes the DSC path and caps the compressed rate at 18 bpp (intel_dp.c:2044, 2627), force_dsc_bpc = 10
 * asks for 30 bpp input where the pipe limits allow it (intel_dp.c:2193-2212). The pipe input depth is independent of
 * the XRGB8888 plane: the pipe widens 8-bit pixels itself. */
int bsxe_kms_force_dsc(struct drm_connector *connector, bool on)
{
	struct intel_connector *c = to_intel_connector(connector);
	struct intel_dp *dp;

	if (DISPLAY_VER(to_intel_display(connector->dev)) < 11 ||
	    connector->connector_type != DRM_MODE_CONNECTOR_DisplayPort || c->mst_port)
		return -ENODEV;
	dp = intel_attached_dp(c);
	if (!dp)
		return -ENODEV;
	dp->force_dsc_en = on;
	dp->force_dsc_bpc = on ? 10 : 0;
	return 0;
}

/* #128 X5b-3: whether forcing DSC can apply (intel_dp.c:1372-1390, read by intel_dp_compute_config's DSC path). */
bool bsxe_kms_sink_dsc(struct drm_connector *connector)
{
	const struct intel_connector *c = to_intel_connector(connector);

	return connector->connector_type == DRM_MODE_CONNECTOR_DisplayPort && !c->mst_port && intel_dp_has_dsc(c);
}

bool bsxe_kms_vsc_colorimetry(struct drm_connector *connector)
{
	struct intel_connector *c = to_intel_connector(connector);
	struct intel_dp *dp;

	if (connector->connector_type != DRM_MODE_CONNECTOR_DisplayPort || c->mst_port)
		return false;
	dp = intel_attached_dp(c);
	return dp && dp->colorimetry_support;
}

/* Looked up in the object's property list, as drm_object_property_get_default_value finds a property; the public
 * getter WARNs on an atomic driver. */
bool bsxe_kms_connector_has_hdr_metadata(const struct drm_connector *connector)
{
	const struct drm_property *wanted = connector->dev->mode_config.hdr_output_metadata_property;
	const struct drm_object_properties *props = connector->base.properties;
	int i;

	for (i = 0; wanted && props && i < props->count; i++)
		if (props->properties[i] == wanted)
			return true;
	return false;
}

bool bsxe_kms_connector_mst(const struct drm_connector *connector)
{
	return connector && connector->connector_type == DRM_MODE_CONNECTOR_DisplayPort &&
	       to_intel_connector(connector)->mst_port;
}

bool bsxe_kms_connector_same_port(const struct drm_connector *a, const struct drm_connector *b)
{
	struct intel_dp *adp, *bdp;

	if (!a || !b || a->connector_type != DRM_MODE_CONNECTOR_DisplayPort ||
	    b->connector_type != DRM_MODE_CONNECTOR_DisplayPort)
		return false;
	adp = intel_attached_dp(to_intel_connector(a));
	bdp = intel_attached_dp(to_intel_connector(b));
	return adp && adp == bdp;
}

/* Returns the minimum joined-pipe count that the vendored i915 computes for this DisplayPort mode. Its SST mode
 * validation and MST stream configuration both call intel_dp_num_joined_pipes with hdisplay and clock. Pinned Linux
 * v7.3 instead iterates for_each_joiner_candidate from one and validates each count before link and payload admission. */
int bsxe_kms_joined_pipes(struct drm_connector *connector, const struct drm_display_mode *mode)
{
	struct intel_connector *c;
	struct intel_dp *dp;

	if (connector->connector_type != DRM_MODE_CONNECTOR_DisplayPort)
		return 1;
	c = to_intel_connector(connector);
	dp = intel_attached_dp(c);
	return dp ? intel_dp_num_joined_pipes(dp, c, mode->hdisplay, mode->clock) : 1;
}

static uint32_t bsxe_kms_pipes_to_crtcs(struct intel_display *display, uint32_t pipes)
{
	struct intel_crtc *crtc;
	uint32_t mask = 0;

	for_each_intel_crtc_in_pipe_mask(display->drm, crtc, pipes)
		mask |= drm_crtc_mask(&crtc->base);
	return mask;
}

/* The committed state is swapped under the CRTC's lock (drm_atomic_helper_swap_state); the caller holds no modeset
 * lock (the bridge calls it between its own atomic requests), so a NULL context is a plain lock. */
uint32_t bsxe_kms_crtc_pipes(struct drm_crtc *crtc, uint32_t *pipe_mask)
{
	struct intel_display *display = to_intel_display(crtc->dev);
	const struct intel_crtc_state *cs;
	uint32_t pipes;

	drm_modeset_lock(&crtc->mutex, NULL);
	cs = to_intel_crtc_state(crtc->state);
	pipes = cs->hw.enable ? intel_crtc_joined_pipe_mask(cs) : 1u << to_intel_crtc(crtc)->pipe;
	drm_modeset_unlock(&crtc->mutex);
	if (pipe_mask)
		*pipe_mask = pipes;
	return bsxe_kms_pipes_to_crtcs(display, pipes);
}

/* #839: the committed crtc_state->vrr, as intel_vrr_compute_config and _late computed it. */
void bsxe_kms_vrr_state(struct drm_crtc *crtc, struct bsxe_kms_vrr_state *out)
{
	const struct intel_crtc_state *cs;

	drm_modeset_lock(&crtc->mutex, NULL);
	cs = to_intel_crtc_state(crtc->state);
	out->enable = cs->vrr.enable;
	out->vmin = (uint32_t)cs->vrr.vmin;
	out->vmax = (uint32_t)cs->vrr.vmax;
	out->flipline = (uint32_t)cs->vrr.flipline;
	out->guardband = (uint32_t)cs->vrr.guardband;
	drm_modeset_unlock(&crtc->mutex);
}

/* #967: the push intel_pipe_update_end sends after a commit's plane writes, for the cursor registers Linux's legacy
 * cursor update wrote without one. */
void bsxe_intel_vrr_cursor_push(const struct intel_crtc_state *crtc_state);

void bsxe_kms_vrr_push(struct drm_crtc *crtc)
{
	bsxe_intel_vrr_cursor_push(to_intel_crtc_state(crtc->state));
}

/* intel_dp_compute_config's joiner_pipes = GENMASK(pipe + n - 1, pipe). A pipe of that range without a CRTC is outside
 * DISPLAY_RUNTIME_INFO()->pipe_mask (one CRTC per pipe of the mask, intel_crtc_init), which intel_atomic_check_joiner
 * refuses through joiner_pipes() (intel_display.c:6273-6280; static there); display 20 allows A-D as primaries. */
uint32_t bsxe_kms_joined_crtcs(struct drm_crtc *crtc, int pipes)
{
	struct intel_display *display = to_intel_display(crtc->dev);
	enum pipe pipe = to_intel_crtc(crtc)->pipe;
	uint32_t mask = 0;
	int i;

	for (i = 0; i < pipes; i++) {
		struct intel_crtc *c = pipe + i < I915_MAX_PIPES ? intel_crtc_for_pipe(display, pipe + i) : NULL;

		if (!c)
			return 0;
		mask |= drm_crtc_mask(&c->base);
	}
	return mask;
}

uint32_t bsxe_kms_plan_joiner(struct drm_atomic_state *state, struct drm_crtc *crtc)
{
	const struct intel_crtc_state *cs = intel_atomic_get_new_crtc_state(to_intel_atomic_state(state),
									      to_intel_crtc(crtc));

	return cs ? cs->joiner_pipes : 0;
}

/* #127 X4, bigsurf-fec-warm (bsxe_kms_bridge.c bsxe_kms_fec_warm). */
bool bsxe_kms_plan_fec(struct drm_atomic_state *state, struct drm_crtc *crtc)
{
	const struct intel_crtc_state *cs = intel_atomic_get_new_crtc_state(to_intel_atomic_state(state),
									      to_intel_crtc(crtc));

	return cs && cs->fec_enable;
}

struct drm_dp_aux *bsxe_kms_dp_aux(struct drm_connector *connector)
{
	struct intel_connector *c = to_intel_connector(connector);
	struct intel_dp *dp;

	if (connector->connector_type != DRM_MODE_CONNECTOR_DisplayPort || c->mst_port)
		return NULL;
	dp = intel_attached_dp(c);
	return dp ? &dp->aux : NULL;
}

/* intel_dp_detect runs it under connection_mutex (drm_helper_probe_detect); so does this, which keeps a detect
 * from reading lttpr_common_caps halfway. The caller holds no modeset lock: a NULL context is a plain lock. */
int bsxe_kms_dp_caps_init(struct drm_connector *connector)
{
	struct drm_mode_config *config = &connector->dev->mode_config;
	int ret;

	if (!bsxe_kms_dp_aux(connector))
		return -ENODEV;
	drm_modeset_lock(&config->connection_mutex, NULL);
	ret = intel_dp_init_lttpr_and_dprx_caps(intel_attached_dp(to_intel_connector(connector)));
	drm_modeset_unlock(&config->connection_mutex);
	return ret;
}

/* #127: what intel_dp_needs_link_retrain reads and decides (intel_dp.c:5063-5108, 4910-4934), plus 0x205, which
 * Linux reads for 8b/10b nowhere. */
int bsxe_kms_dp_sync_status(struct drm_connector *connector, uint8_t st[4], bool *link_ok)
{
	struct drm_mode_config *config = &connector->dev->mode_config;
	u8 link_status[DP_LINK_STATUS_SIZE];
	struct intel_dp *dp;
	int ret;

	if (!bsxe_kms_dp_aux(connector))
		return 1;
	dp = intel_attached_dp(to_intel_connector(connector));
	drm_modeset_lock(&config->connection_mutex, NULL);
	if (!dp->link_trained || intel_psr_enabled(dp)) {
		ret = 1;
	} else {
		ret = drm_dp_dpcd_read_phy_link_status(&dp->aux, DP_PHY_DPRX, link_status);
		if (!ret) {
			memcpy(st, link_status, 4);
			*link_ok = dp->link_rate >= 1000000 ?
				   drm_dp_128b132b_lane_channel_eq_done(link_status, dp->lane_count) :
				   drm_dp_channel_eq_ok(link_status, dp->lane_count);
		}
	}
	drm_modeset_unlock(&config->connection_mutex);
	return ret;
}

/* Queues Linux's link-check work (intel_dp.c intel_dp_check_link_state -> intel_dp_retrain_link) when the post-enable
 * status read observes lost channel EQ on a sink that raised no HPD short pulse (#675). Thread context. */
void bsxe_kms_dp_check_link(struct drm_connector *connector)
{
	struct intel_dp *dp;

	if (!bsxe_kms_dp_aux(connector))
		return;
	dp = intel_attached_dp(to_intel_connector(connector));
	if (dp)
		intel_dp_check_link_state(dp);
}

int bsxe_kms_crtc_pipe(struct drm_crtc *crtc)
{
	return to_intel_crtc(crtc)->pipe;
}

uint32_t bsxe_kms_tc_status(struct drm_connector *connector)
{
	struct intel_display *display = to_intel_display(connector->dev);
	struct intel_dp *dp = intel_attached_dp(to_intel_connector(connector));
	struct intel_encoder *encoder = dp ? &dp_to_dig_port(dp)->base : NULL;
	intel_wakeref_t wf;
	uint32_t v = ~0u;

	if (!encoder || !intel_encoder_is_tc(encoder))
		return v;
	with_intel_display_power(to_xe_device(connector->dev), POWER_DOMAIN_DISPLAY_CORE, wf)
		v = intel_de_read(display, TCSS_DDI_STATUS(intel_encoder_to_tc(encoder)));
	return v;
}

uint32_t bsxe_kms_hpd_irqs(struct drm_connector *connector, long *ago_ms, bool *long_pulse)
{
	struct intel_display *display = to_intel_display(connector->dev);
	struct intel_encoder *encoder = intel_attached_encoder(to_intel_connector(connector));
	uint32_t n;
	u64 at;

	*ago_ms = -1;
	*long_pulse = false;
	if (!encoder || encoder->hpd_pin == HPD_NONE)
		return 0;
	n = READ_ONCE(display->hotplug.stats[encoder->hpd_pin].bsxe_irqs);
	at = READ_ONCE(display->hotplug.stats[encoder->hpd_pin].bsxe_irq_ns);
	if (n) {
		*ago_ms = (long)(((u64)ktime_get_ns() - at) / 1000000);
		*long_pulse = READ_ONCE(display->hotplug.stats[encoder->hpd_pin].bsxe_irq_long);
	}
	return n;
}

/* #107 ext3. The live bits as xelpdp_tc_phy_hpd_live_status reads them (intel_tc.c:959-984, the phy ops of display
 * version 14 and later, intel_tc.c:1897-1898; that function is static): the port's DP-alt or TBT bit in
 * PICAINTERRUPT_ISR. The mode test is Linux's own intel_tc_port_connected (intel_tc.c:1632-1645). */
bool bsxe_kms_tc_stale(struct drm_connector *connector)
{
	struct intel_display *display = to_intel_display(connector->dev);
	struct intel_dp *dp = intel_attached_dp(to_intel_connector(connector));
	struct intel_encoder *encoder = dp ? &dp_to_dig_port(dp)->base : NULL;
	intel_wakeref_t wf;
	u32 bits, isr = 0;

	if (!encoder || !intel_encoder_is_tc(encoder) || DISPLAY_VER(display) < 14)
		return false;
	bits = display->hotplug.hpd[encoder->hpd_pin] & (XELPDP_DP_ALT_HOTPLUG_MASK | XELPDP_TBT_HOTPLUG_MASK);
	with_intel_display_power(to_xe_device(connector->dev), POWER_DOMAIN_DISPLAY_CORE, wf)
		isr = intel_de_read(display, PICAINTERRUPT_ISR);
	return (isr & bits) && !intel_tc_port_connected(encoder);
}

/* Fork edit E-DISP-BLKIND (#47 I2): which functions intel_backlight_init_funcs installed. */
/* #128 X6e: Apple's EDR SDP on the wire (PLAN-edr.md 1.4). Modelled on Linux's link retrain (intel_dp_retrain_link via
 * intel_dp_get_active_pipes, intel_dp.c:5160-5205), the one Linux path that programs a lit DP transcoder outside an
 * atomic commit: connection_mutex and the CRTC's lock through an acquire context, the committed crtc state, hw.active,
 * the connector's last commit at hw_done. The write is the one intel_ddi_update_pipe_dp's intel_dp_set_infoframes ->
 * intel_write_dp_sdp makes for the same slot in a fastset (hsw_write_infoframe, GMP type): it toggles only
 * VIDEO_DIP_ENABLE_GMP_HSW in VIDEO_DIP_CTL, so the PPS SDP's VDIP_ENABLE_PPS (DSC) and Linux's other enables stay.
 * Holding both locks orders it against every commit of this pipe (their state swap takes the same locks) and the
 * hw_done wait against a commit still finishing, so the transcoder and its cpu_transcoder cannot change under it.
 * The domain reference is taken only when the transcoder is already powered (POWER_DOMAIN_TRANSCODER, what the
 * commit holds for an active pipe): it powers nothing up and satisfies the runtime-PM wakeref the register access
 * asserts. Linux's own HDR metadata never uses the slot here: the bridge sets no HDR_OUTPUT_METADATA, so
 * crtc_state->infoframes.enable has no GMP bit and intel_dp_set_infoframes only clears it. */
/* #128 X5b-1: the pipe CRC of a lit head (PLAN-x5b.md stage X5b-1 item 8). Linux's CRC code is not in the vendored
 * tree (intel_pipe_crc.h stubs without debugfs), so the glue writes the two registers with Linux's definitions: CRC
 * control = enable | DMUX source (the "pipe" source of display 9+, intel_pipe_crc_regs.h:13-18), and reads the result
 * register Linux's display-8+ handler reads (PIPE_CRC_RES_1_IVB, :118-120). Per pipe: 2 writes, n reads, n + 2
 * vblank waits (the first two let the CRC start on a whole frame). The waits are on the head's own CRTC: a joiner
 * secondary runs in step with its primary and has no vblank of its own. -ENODEV: the head is not lit; nothing is
 * written then. The host tests cut this block (tools/tests/test_xe_kms.py). */
static void bsxe_kms_crc_pipe(struct intel_display *display, struct intel_crtc *crtc, enum pipe pipe, uint32_t n,
			      uint32_t *out)
{
	uint32_t i;

	intel_de_write(display, PIPE_CRC_CTL(display, pipe), PIPE_CRC_ENABLE | PIPE_CRC_SOURCE_DMUX_SKL);
	intel_crtc_wait_for_next_vblank(crtc);
	intel_crtc_wait_for_next_vblank(crtc);
	for (i = 0; i < n; i++) {
		intel_crtc_wait_for_next_vblank(crtc);
		out[i] = intel_de_read(display, PIPE_CRC_RES_1_IVB(pipe));
	}
	intel_de_write(display, PIPE_CRC_CTL(display, pipe), 0);
}

static int bsxe_kms_crc_run(struct intel_display *display, struct intel_crtc *crtc, const struct intel_crtc_state *cs,
			    uint32_t n, struct bsxe_kms_crc *out)
{
	enum pipe pipe;
	uint8_t pipes;

	if (!cs->hw.active || !n || n > BSXE_KMS_CRC_MAX)
		return !cs->hw.active ? -ENODEV : -EINVAL;
	pipes = intel_crtc_joined_pipe_mask(cs);
	for (pipe = PIPE_A; pipe < I915_MAX_PIPES && out->count < 2; pipe++) {
		intel_wakeref_t wf;

		if (!(pipes & BIT(pipe)))
			continue;
		with_intel_display_power_if_enabled(to_xe_device(display->drm), POWER_DOMAIN_PIPE(pipe), wf) {
			out->pipe[out->count] = (int32_t)pipe;
			bsxe_kms_crc_pipe(display, crtc, pipe, n, out->crc[out->count]);
			out->count++;
		}
	}
	out->n = n;
	return out->count ? 0 : -ENODEV;
}
/* end of bsxe_kms_crc */

int bsxe_kms_pipe_crc(struct drm_connector *connector, uint32_t n, struct bsxe_kms_crc *out)
{
	struct drm_modeset_acquire_ctx ctx;
	struct drm_crtc *crtc = NULL;
	int ret;

	memset(out, 0, sizeof(*out));
	out->pipe[0] = out->pipe[1] = -1;
	if (!connector)
		return -ENODEV;
	drm_modeset_acquire_init(&ctx, 0);
retry:
	ret = drm_modeset_lock(&connector->dev->mode_config.connection_mutex, &ctx);
	if (!ret) {
		crtc = connector->state->crtc;
		ret = crtc ? drm_modeset_lock(&crtc->mutex, &ctx) : -ENODEV;
	}
	if (ret == -EDEADLK) {
		drm_modeset_backoff(&ctx);
		goto retry;
	}
	if (!ret) {
		const struct drm_connector_state *conn_state = connector->state;

		if (conn_state->crtc != crtc)
			ret = -ENODEV;
		else {
			if (conn_state->commit)
				wait_for_completion_timeout(&conn_state->commit->hw_done, msecs_to_jiffies(5000));
			ret = bsxe_kms_crc_run(to_intel_display(connector->dev), to_intel_crtc(crtc),
					       to_intel_crtc_state(crtc->state), n, out);
		}
	}
	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);
	return ret;
}

int bsxe_kms_sdp_write(struct drm_connector *connector, struct drm_crtc *crtc, const uint8_t *packet)
{
	struct intel_connector *c = to_intel_connector(connector);
	struct drm_modeset_acquire_ctx ctx;
	struct intel_digital_port *dig_port;
	struct intel_display *display;
	struct intel_dp *dp;
	intel_wakeref_t wf;
	int ret;

	if (connector->connector_type != DRM_MODE_CONNECTOR_DisplayPort || c->mst_port || !crtc)
		return -ENODEV;
	dp = intel_attached_dp(c);
	if (!dp)
		return -ENODEV;
	dig_port = dp_to_dig_port(dp);
	display = to_intel_display(connector->dev);
	drm_modeset_acquire_init(&ctx, 0);
retry:
	ret = drm_modeset_lock(&connector->dev->mode_config.connection_mutex, &ctx);
	if (!ret)
		ret = drm_modeset_lock(&crtc->mutex, &ctx);
	if (ret == -EDEADLK) {
		drm_modeset_backoff(&ctx);
		goto retry;
	}
	if (!ret) {
		const struct drm_connector_state *conn_state = connector->state;
		const struct intel_crtc_state *cs = to_intel_crtc_state(crtc->state);

		ret = -ENODEV;
		if (conn_state->crtc == crtc && cs->hw.active && intel_crtc_has_dp_encoder(cs)) {
			if (conn_state->commit)
				wait_for_completion_timeout(&conn_state->commit->hw_done, msecs_to_jiffies(5000));
			with_intel_display_power_if_enabled(to_xe_device(connector->dev),
							    POWER_DOMAIN_TRANSCODER(cs->cpu_transcoder), wf) {
				if (packet)
					dig_port->write_infoframe(&dig_port->base, cs, HDMI_PACKET_TYPE_GAMUT_METADATA, packet,
								  BSXE_KMS_SDP_BYTES);
				else
					intel_de_rmw(display, HSW_TVIDEO_DIP_CTL(display, cs->cpu_transcoder),
						     VIDEO_DIP_ENABLE_GMP_HSW, 0);
				ret = 0;
			}
		}
	}
	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);
	return ret;
}

bool bsxe_backlight_is_pwm(const struct intel_panel *panel);	/* intel_backlight.c: pwm_bl_funcs */
int bsxe_backlight_aux_kind(const struct intel_panel *panel);	/* intel_dp_aux_backlight.c: 2 VESA, 3 HDR, 0 */

int bsxe_kms_backlight_info(struct drm_connector *connector, struct BsxeKmsBacklight *out)
{
	struct intel_connector *c = to_intel_connector(connector);
	const struct intel_panel *panel = &c->panel;
	struct drm_modeset_acquire_ctx ctx;
	int ret;

	memset(out, 0, sizeof(*out));
	if (!panel->backlight.present)
		return -ENODEV;
	drm_modeset_acquire_init(&ctx, 0);
retry:
	ret = drm_modeset_lock(&connector->dev->mode_config.connection_mutex, &ctx);
	if (ret == -EDEADLK) {
		drm_modeset_backoff(&ctx);
		goto retry;
	}
	if (!ret) {
		int aux = bsxe_backlight_aux_kind(panel);

		out->level = panel->backlight.level;
		out->max = panel->backlight.max;
		out->enabled = panel->backlight.enabled;
		out->kind = bsxe_backlight_is_pwm(panel) ? BSXE_KMS_BACKLIGHT_PWM :
			    aux == 2 ? BSXE_KMS_BACKLIGHT_VESA_AUX : aux == 3 ? BSXE_KMS_BACKLIGHT_INTEL_AUX :
			    BSXE_KMS_BACKLIGHT_OTHER;
	}
	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);
	return ret;
}

/* #47 I2 (G11): the link plan Linux computed into a checked (or committed) state; CDCLK from the state's new CDCLK
 * state when the commit changes it, else the hardware's current one. */
void bsxe_kms_plan(struct drm_atomic_state *state, struct drm_crtc *crtc, struct BsxeKmsPlan *out)
{
	struct intel_atomic_state *s = to_intel_atomic_state(state);
	const struct intel_crtc_state *cs = intel_atomic_get_new_crtc_state(s, to_intel_crtc(crtc));
	const struct intel_cdclk_state *cd = intel_atomic_get_new_cdclk_state(s);
	struct intel_display *display = to_intel_display(state->dev);

	if (!cs)
		return;
	out->portClockKHz = (uint32_t)cs->port_clock;
	out->lanes = cs->lane_count;
	out->pipeBpp = (uint32_t)cs->pipe_bpp;
	out->dsc = cs->dsc.compression_enable;
	out->cdclkKHz = (uint32_t)(cd ? cd->actual.cdclk : display->cdclk.hw.cdclk);
}

/* #121 B2b, fork edit E-DISP-FASTSET: while the bridge notes one of its checks or rate commits (under its note
 * mutex, one at a time), intel_pipe_config_compare's fastset printer also writes the mismatch lines into the note
 * and intel_crtc_check_fastset records the LRR inputs. Outside a note the printer is Linux's own, unchanged. */
static struct {
	bool on;
	struct drm_printer inner;		/* Linux's drm_dbg printer of the compare in progress */
	char text[160];
	int lrr[3];				/* old in_range, new in_range, update_lrr; -1: not reached */
} bsxe_fastset;

static void bsxe_fastset_printfn(struct drm_printer *p, struct va_format *vaf)
{
	size_t len = strnlen(bsxe_fastset.text, sizeof(bsxe_fastset.text));
	va_list ap;

	if (len + 1 < sizeof(bsxe_fastset.text)) {
		va_copy(ap, *vaf->va);
		bsxe_vsnprintf(bsxe_fastset.text + len, sizeof(bsxe_fastset.text) - len, vaf->fmt, ap);
		va_end(ap);
	}
	if (bsxe_fastset.inner.printfn)
		bsxe_fastset.inner.printfn(&bsxe_fastset.inner, vaf);
}

struct drm_printer bsxe_kms_fastset_printer(struct drm_printer inner)
{
	struct drm_printer p = inner;

	if (!READ_ONCE(bsxe_fastset.on))
		return inner;
	bsxe_fastset.inner = inner;
	p.printfn = bsxe_fastset_printfn;
	p.puts = NULL;
	return p;
}

void bsxe_kms_fastset_vrr(int old_in_range, int new_in_range, int update_lrr)
{
	if (!READ_ONCE(bsxe_fastset.on))
		return;
	bsxe_fastset.lrr[0] = old_in_range;
	bsxe_fastset.lrr[1] = new_in_range;
	bsxe_fastset.lrr[2] = update_lrr;
}

void bsxe_kms_fastset_note(int on, char *out, uint32_t cap)
{
	if (on) {
		bsxe_fastset.text[0] = 0;
		bsxe_fastset.lrr[0] = bsxe_fastset.lrr[1] = bsxe_fastset.lrr[2] = -1;
		WRITE_ONCE(bsxe_fastset.on, true);
		return;
	}
	WRITE_ONCE(bsxe_fastset.on, false);
	if (out && cap)
		snprintf(out, cap, "lrr=%d/%d/%d miss=%s", bsxe_fastset.lrr[0], bsxe_fastset.lrr[1], bsxe_fastset.lrr[2],
			 bsxe_fastset.text[0] ? bsxe_fastset.text : "none");
}

/*
 * #107 S2 B4, fork edit E-DISP-INIT (xe_plane_initial.c intel_alloc_initial_plane_obj, before initial_plane_bo):
 * the firmware plane at takeover scans DisplayEarly's RAM block, not stolen memory, so Linux's initial_plane_bo
 * would return NULL (Wa_22019338487_display, xe_plane_initial.c:110-111) and the plane would be disabled. When the
 * plane's base lies in the published block (section 4 T1), the block's pages become an imported BO and the
 * framebuffer is initialised on them; the old GGTT address keeps scanning the same pages until the plane is
 * repinned. The balloons of E-GGTT-1 are not touched. false: Linux's path continues unchanged.
 * Each outcome is a notice (dev_notice reaches the log ring, E-LKPI-KMSG; drm_info does not), with one reason word
 * for the tests before the import: the hook runs only with display probed, i.e. an admitted takeover.
 */
bool bsxe_initial_plane_fb(struct xe_device *xe, struct intel_initial_plane_config *plane_config,
			   struct drm_framebuffer *fb, struct drm_mode_fb_cmd2 *mode_cmd)
{
	struct bsxe_kms_ram ram;
	struct drm_gem_object *obj;
	uint64_t offset = 0, bytes = 0;
	const char *why = NULL;
	int ret;

	if (bsxe_kms_ram_block(&ram))
		why = "no-block";
	else if (plane_config->size <= 0 ||
		 !bsxe_kms_initial_match(&ram, plane_config->base, (uint64_t)plane_config->size, &offset))
		why = "outside";
	else if (mode_cmd->modifier[0] != DRM_FORMAT_MOD_LINEAR || mode_cmd->pixel_format != DRM_FORMAT_XRGB8888)
		why = "format";
	else if ((bytes = round_up((uint64_t)plane_config->size, PAGE_SIZE)) > ram.bytes - offset)
		why = "past-block";
	if (why) {
		drm_notice(&xe->drm, "BigSurf: initial fb not adopted: %s base 0x%x size %d\n", why,
			   plane_config->base, plane_config->size);
		return false;
	}
	obj = bsxe_kms_bo(&xe->drm, NULL, ram.physical + offset, bytes);
	if (IS_ERR(obj)) {
		drm_notice(&xe->drm, "BigSurf: initial fb not adopted: import %ld\n", PTR_ERR(obj));
		return false;
	}
	ret = intel_framebuffer_init(to_intel_framebuffer(fb), obj, mode_cmd);
	drm_gem_object_put(obj);	/* the framebuffer holds its own (intel_fb_bo_framebuffer_init) */
	if (ret) {
		drm_notice(&xe->drm, "BigSurf: initial fb not adopted: framebuffer %d\n", ret);
		return false;
	}
	drm_notice(&xe->drm, "BigSurf: initial fb adopted: base 0x%x, %d bytes of the RAM block at +0x%llx\n",
		   plane_config->base, plane_config->size, (unsigned long long)offset);
	return true;
}
