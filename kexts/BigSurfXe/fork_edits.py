# BigSurfXe fork edits: the single list of build-time changes to the pristine vendored sources.
#
# Data only. tools/fork-xe.py loads this file with runpy and supplies Edit and Cut; nothing here is imported or run
# on its own. Paths are kext-relative (vendor/..., shim/...), as the build lays them out under <work>/src.
#
#   Edit(id, path, old, new, count, reason, source)
#       `old` must occur exactly `count` times in the file (after the edits listed before it); every occurrence
#       becomes `new`. One id may span several Edit rows on the same file (several anchors, one change).
#   Cut(id, path, start, end, replacement, reason, source)
#       `start` and `end` each occur once, `start` first; text from `start` up to (not including) `end` becomes
#       `replacement`.
#
# Every `new` and `replacement` carries the marker "/* BigSurf <id>: <reason> */" so a reader of the work tree
# sees each change. Ids, anchors and counts are those of PLAN.md section 5 (Lane D D0, issue #96), plus
# E-NMX-41 (NullMoth-Xe 0041, added by the coordinator as a proposed section 5.3 row).

XE = "vendor/linux-6.14/drivers/gpu/drm/xe/"
LKPI = "vendor/freebsd-src/sys/compat/linuxkpi/common/src/"
SHIM = "shim/nullmoth/"
LKPI_INC = "vendor/freebsd-src/sys/compat/linuxkpi/common/include/linux/"
DRM = "vendor/drm-kmod/drivers/gpu/drm/"

EDITS = [
    # #974: retain the selected source beside each committed DRM timestamp during an armed capture.
    Edit("E-DISP-VBL-CAPTURE-STATE", "vendor/drm-kmod/include/drm/drm_vblank.h",
         'struct drm_vblank_crtc {\n',
         '/* BigSurf E-DISP-VBL-CAPTURE-STATE: selected vblank source. */ struct bsxe_vblank_capture;\n'
         'struct bsxe_vblank_source_sample;\n'
         'struct drm_vblank_crtc {\n'
         '\tstruct bsxe_vblank_capture *bsxe_capture;\n',
         1, "join selected vblank source to bounded capture", "#974"),
    Edit("E-DISP-VBL-CAPTURE-STATE", "vendor/drm-kmod/include/drm/drm_vblank.h",
         'struct drm_vblank_crtc *drm_crtc_vblank_crtc(struct drm_crtc *crtc);',
         '/* BigSurf E-DISP-VBL-CAPTURE-STATE: selected vblank source. */ struct drm_vblank_crtc *drm_crtc_vblank_crtc(struct drm_crtc *crtc);\n'
         'void bsxe_drm_vblank_capture(struct drm_crtc *crtc, struct bsxe_vblank_capture *capture);',
         1, "join selected vblank source to bounded capture", "#974"),
    Edit("E-DISP-VBL-CAPTURE-STATE", "vendor/drm-kmod/include/drm/drm_vblank.h",
         'drm_vblank_get_scanout_position_func get_scanout_position)',
         '/* BigSurf E-DISP-VBL-CAPTURE-STATE: selected vblank source. */ drm_vblank_get_scanout_position_func get_scanout_position,\n'
         '\tstruct bsxe_vblank_source_sample *source)',
         1, "join selected vblank source to bounded capture", "#974"),
    Edit("E-DISP-VBL-CAPTURE-STATE", "vendor/drm-kmod/include/drm/drm_vblank.h",
         'bool drm_crtc_vblank_helper_get_vblank_timestamp(struct drm_crtc *crtc,\n'
         '\t\t\t\t\t\t int *max_error,\n'
         '\t\t\t\t\t\t ktime_t *vblank_time,\n'
         '\t\t\t\t\t\t bool in_vblank_irq)',
         '/* BigSurf E-DISP-VBL-CAPTURE-STATE: selected vblank source. */ bool drm_crtc_vblank_helper_get_vblank_timestamp(struct drm_crtc *crtc,\n'
         '\t\t\t\t\t\t int *max_error,\n'
         '\t\t\t\t\t\t ktime_t *vblank_time,\n'
         '\t\t\t\t\t\t bool in_vblank_irq,\n'
         '\t\t\t\t\t\t struct bsxe_vblank_source_sample *source)',
         1, "join selected vblank source to bounded capture", "#974"),
    Edit("E-DISP-VBL-CAPTURE-STATE", "vendor/drm-kmod/include/drm/drm_vblank.h",
         'typedef bool (*drm_vblank_get_scanout_position_func)(struct drm_crtc *crtc,\n'
         '\t\t\t\t\t\t     bool in_vblank_irq,\n'
         '\t\t\t\t\t\t     int *vpos, int *hpos,\n'
         '\t\t\t\t\t\t     ktime_t *stime,\n'
         '\t\t\t\t\t\t     ktime_t *etime,\n'
         '\t\t\t\t\t\t     const struct drm_display_mode *mode)',
         '/* BigSurf E-DISP-VBL-CAPTURE-STATE: selected vblank source. */ typedef bool (*drm_vblank_get_scanout_position_func)(struct drm_crtc *crtc,\n'
         '\t\t\t\t\t\t     bool in_vblank_irq,\n'
         '\t\t\t\t\t\t     int *vpos, int *hpos,\n'
         '\t\t\t\t\t\t     ktime_t *stime,\n'
         '\t\t\t\t\t\t     ktime_t *etime,\n'
         '\t\t\t\t\t\t     const struct drm_display_mode *mode,\n'
         '\t\t\t\t\t     bool *edge_known, struct bsxe_vblank_source_sample *source)',
         1, "join selected vblank source to bounded capture", "#974"),
    Edit("E-DISP-VBL-CAPTURE-CRTC", "vendor/drm-kmod/include/drm/drm_crtc.h",
         'struct drm_crtc_funcs {',
         '/* BigSurf E-DISP-VBL-CAPTURE-CRTC: selected vblank source. */ struct bsxe_vblank_source_sample;\n'
         'struct drm_crtc_funcs {',
         1, "join selected vblank source to bounded capture", "#974"),
    Edit("E-DISP-VBL-CAPTURE-CRTC", "vendor/drm-kmod/include/drm/drm_crtc.h",
         '\t\t\t\t     bool in_vblank_irq);',
         '/* BigSurf E-DISP-VBL-CAPTURE-CRTC: selected vblank source. */ \t\t\t\t     bool in_vblank_irq,\n'
         '\t\t\t\t     struct bsxe_vblank_source_sample *source);',
         1, "join selected vblank source to bounded capture", "#974"),
    Edit("E-DISP-VBL-CAPTURE-HELPER", "vendor/drm-kmod/include/drm/drm_modeset_helper_vtables.h",
         'struct drm_crtc_helper_funcs {',
         '/* BigSurf E-DISP-VBL-CAPTURE-HELPER: selected vblank source. */ struct bsxe_vblank_source_sample;\n'
         'struct drm_crtc_helper_funcs {',
         1, "join selected vblank source to bounded capture", "#974"),
    Edit("E-DISP-VBL-CAPTURE-HELPER", "vendor/drm-kmod/include/drm/drm_modeset_helper_vtables.h",
         'bool (*get_scanout_position)(struct drm_crtc *crtc,\n'
         '\t\t\t\t     bool in_vblank_irq, int *vpos, int *hpos,\n'
         '\t\t\t\t     ktime_t *stime, ktime_t *etime,\n'
         '\t\t\t\t     const struct drm_display_mode *mode)',
         '/* BigSurf E-DISP-VBL-CAPTURE-HELPER: selected vblank source. */ bool (*get_scanout_position)(struct drm_crtc *crtc,\n'
         '\t\t\t\t     bool in_vblank_irq, int *vpos, int *hpos,\n'
         '\t\t\t\t     ktime_t *stime, ktime_t *etime,\n'
         '\t\t\t\t     const struct drm_display_mode *mode,\n'
         '\t\t\t\t\t     bool *edge_known, struct bsxe_vblank_source_sample *source)',
         1, "join selected vblank source to bounded capture", "#974"),
    Edit("E-DISP-VBL-CAPTURE-INTEL-H", "vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_vblank.h",
         'bool intel_crtc_get_vblank_timestamp(',
         '/* BigSurf E-DISP-VBL-CAPTURE-INTEL-H: selected vblank source. */ struct bsxe_vblank_source_sample;\n'
         'bool intel_crtc_get_vblank_timestamp(',
         1, "join selected vblank source to bounded capture", "#974"),
    Edit("E-DISP-VBL-CAPTURE-INTEL-H", "vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_vblank.h",
         'ktime_t *vblank_time, bool in_vblank_irq)',
         '/* BigSurf E-DISP-VBL-CAPTURE-INTEL-H: selected vblank source. */ ktime_t *vblank_time, bool in_vblank_irq,\n'
         '\t\t\t\t     struct bsxe_vblank_source_sample *source)',
         1, "join selected vblank source to bounded capture", "#974"),
    Edit("E-DISP-VBL-CAPTURE-DRM", "vendor/drm-kmod/drivers/gpu/drm/drm_vblank.c",
         'drm_vblank_get_scanout_position_func get_scanout_position)',
         '/* BigSurf E-DISP-VBL-CAPTURE-DRM: selected vblank source. */ drm_vblank_get_scanout_position_func get_scanout_position,\n'
         '\tstruct bsxe_vblank_source_sample *source)',
         1, "join selected vblank source to bounded capture", "#974"),
    Edit("E-DISP-VBL-CAPTURE-DRM", "vendor/drm-kmod/drivers/gpu/drm/drm_vblank.c",
         'bool drm_crtc_vblank_helper_get_vblank_timestamp(struct drm_crtc *crtc,\n'
         '\t\t\t\t\t\t int *max_error,\n'
         '\t\t\t\t\t\t ktime_t *vblank_time,\n'
         '\t\t\t\t\t\t bool in_vblank_irq)',
         '/* BigSurf E-DISP-VBL-CAPTURE-DRM: selected vblank source. */ bool drm_crtc_vblank_helper_get_vblank_timestamp(struct drm_crtc *crtc,\n'
         '\t\t\t\t\t\t int *max_error,\n'
         '\t\t\t\t\t\t ktime_t *vblank_time,\n'
         '\t\t\t\t\t\t bool in_vblank_irq,\n'
         '\t\t\t\t\t\t struct bsxe_vblank_source_sample *source)',
         1, "join selected vblank source to bounded capture", "#974"),
    Edit("E-DISP-VBL-CAPTURE-DRM", "vendor/drm-kmod/drivers/gpu/drm/drm_vblank.c",
         '#include <drm/drm_vblank.h>',
         '/* BigSurf E-DISP-VBL-CAPTURE-DRM: selected vblank source. */\n'
         '#include <drm/drm_vblank.h>\n'
         '#include "../../../../../glue/include/bsxe_vblank_capture.h"',
         1, "join selected vblank source to bounded capture", "#974"),
    Edit("E-DISP-VBL-CAPTURE-DRM", "vendor/drm-kmod/drivers/gpu/drm/drm_vblank.c",
         'EXPORT_SYMBOL(drm_crtc_vblank_crtc);',
         '/* BigSurf E-DISP-VBL-CAPTURE-DRM: selected vblank source. */ EXPORT_SYMBOL(drm_crtc_vblank_crtc);\n'
         '\n'
         'void bsxe_drm_vblank_capture(struct drm_crtc *crtc, struct bsxe_vblank_capture *capture)\n'
         '{\n'
         '\tunsigned long flags;\n'
         '\n'
         '\tspin_lock_irqsave(&crtc->dev->vblank_time_lock, flags);\n'
         '\tdrm_crtc_vblank_crtc(crtc)->bsxe_capture = capture;\n'
         '\tspin_unlock_irqrestore(&crtc->dev->vblank_time_lock, flags);\n'
         '}',
         1, "join selected vblank source to bounded capture", "#974"),
    Edit("E-DISP-VBL-CAPTURE-DRM", "vendor/drm-kmod/drivers/gpu/drm/drm_vblank.c",
         '\tstore_vblank(dev, pipe, 1, t_vblank, cur_vblank);',
         '/* BigSurf E-DISP-VBL-CAPTURE-DRM: selected vblank source. */ \tstore_vblank(dev, pipe, 1, t_vblank, cur_vblank);\n'
         '\tstruct drm_vblank_crtc *vblank = drm_vblank_crtc(dev, pipe);\n'
         '\tif (bsxe_vblank_capture_open(vblank->bsxe_capture)) {\n'
         '\t\tstruct bsxe_vblank_source_sample reset = {\n'
         '\t\t\t.count = atomic64_read(&vblank->count), .ns = ktime_to_ns(t_vblank),\n'
         '\t\t\t.hardware_before = cur_vblank, .pipe = pipe, .source = BSXE_VBL_RESET,\n'
         '\t\t};\n'
         '\n'
         '\t\tbsxe_vblank_capture_record(vblank->bsxe_capture, reset);\n'
         '\t}',
         1, "join selected vblank source to bounded capture", "#974"),
    Edit("E-DISP-VBL-CAPTURE-DRM", "vendor/drm-kmod/drivers/gpu/drm/drm_vblank.c",
         '\tu32 cur_vblank, diff;',
         '/* BigSurf E-DISP-VBL-CAPTURE-DRM: selected vblank source. */ \tu32 cur_vblank, after, diff;\n'
         '\tstruct bsxe_vblank_source_sample source;\n'
         '\tstruct bsxe_vblank_capture *capture = vblank->bsxe_capture;\n'
         '\tif (!bsxe_vblank_capture_open(capture))\n\t\tcapture = NULL;',
         1, "join selected vblank source to bounded capture", "#974"),
    Edit("E-DISP-VBL-CAPTURE-DRM", "vendor/drm-kmod/drivers/gpu/drm/drm_vblank.c",
         '\t\trc = drm_get_last_vbltimestamp(dev, pipe, &t_vblank, in_vblank_irq);\n'
         '\t} while (cur_vblank != __get_vblank_counter(dev, pipe) && --count > 0);',
         '/* BigSurf E-DISP-VBL-CAPTURE-DRM: selected vblank source. */ \t\tif (capture)\n'
         '\t\t\tmemset(&source, 0, sizeof(source));\n'
         '\t\trc = drm_get_last_vbltimestamp(dev, pipe, &t_vblank, in_vblank_irq,\n'
         '\t\t\t\t\t       capture ? &source : NULL);\n'
         '\t\tafter = __get_vblank_counter(dev, pipe);\n'
         '\t} while (cur_vblank != after && --count > 0);',
         1, "join selected vblank source to bounded capture", "#974"),
    Edit("E-DISP-VBL-CAPTURE-DRM", "vendor/drm-kmod/drivers/gpu/drm/drm_vblank.c",
         '\tstore_vblank(dev, pipe, diff, t_vblank, cur_vblank);',
         '/* BigSurf E-DISP-VBL-CAPTURE-DRM: selected vblank source. */ \tstore_vblank(dev, pipe, diff, t_vblank, cur_vblank);\n'
         '\tif (capture) {\n'
         '\t\tsource.count = atomic64_read(&vblank->count);\n'
         '\t\tsource.ns = ktime_to_ns(t_vblank);\n'
         '\t\tsource.hardware_before = cur_vblank;\n'
         '\t\tsource.hardware_after = after;\n'
         '\t\tsource.hardware_mask = max_vblank_count;\n'
         '\t\tsource.pipe = pipe;\n'
         '\t\tsource.irq = in_vblank_irq;\n'
         '\t\tsource.source = !rc ? (t_vblank ? BSXE_VBL_CLOCK : BSXE_VBL_INVALID) :\n'
         '\t\t\t(source.end_ns - source.start_ns > (u64)source.limit_ns ?\n'
         '\t\t\t BSXE_VBL_NOISY_SCANOUT : BSXE_VBL_SCANOUT);\n'
         '\t\tbsxe_vblank_capture_record(capture, source);\n'
         '\t}',
         1, "join selected vblank source to bounded capture", "#974"),
    Edit("E-DISP-VBL-CAPTURE-DRM", "vendor/drm-kmod/drivers/gpu/drm/drm_vblank.c",
         'ktime_t *tvblank, bool in_vblank_irq)',
         '/* BigSurf E-DISP-VBL-CAPTURE-DRM: selected vblank source. */ ktime_t *tvblank, bool in_vblank_irq,\n'
         '\t\t\t  struct bsxe_vblank_source_sample *source)',
         2, "join selected vblank source to bounded capture", "#974"),
    Edit("E-DISP-VBL-CAPTURE-DRM", "vendor/drm-kmod/drivers/gpu/drm/drm_vblank.c",
         'bool in_vblank_irq)\n'
         '{\n'
         '\tbool ret = false;',
         '/* BigSurf E-DISP-VBL-CAPTURE-DRM: selected vblank source. */ bool in_vblank_irq, struct bsxe_vblank_source_sample *source)\n'
         '{\n'
         '\tbool ret = false;',
         1, "join selected vblank source to bounded capture", "#974"),
    Edit("E-DISP-VBL-CAPTURE-DRM", "vendor/drm-kmod/drivers/gpu/drm/drm_vblank.c",
         '\tint max_error = (int) drm_timestamp_precision * 1000;',
         '/* BigSurf E-DISP-VBL-CAPTURE-DRM: selected vblank source. */ \tint max_error = (int) drm_timestamp_precision * 1000;\n'
         '\n'
         '\tif (source)\n'
         '\t\tsource->limit_ns = max_error;',
         1, "join selected vblank source to bounded capture", "#974"),
    Edit("E-DISP-VBL-CAPTURE-DRM", "vendor/drm-kmod/drivers/gpu/drm/drm_vblank.c",
         'tvblank, in_vblank_irq);',
         '/* BigSurf E-DISP-VBL-CAPTURE-DRM: selected vblank source. */ tvblank, in_vblank_irq, source);',
         2, "join selected vblank source to bounded capture", "#974"),
    Edit("E-DISP-VBL-CAPTURE-DRM", "vendor/drm-kmod/drivers/gpu/drm/drm_vblank.c",
         'drm_get_last_vbltimestamp(dev, pipe, &t_vblank, false);',
         '/* BigSurf E-DISP-VBL-CAPTURE-DRM: selected vblank source. */ drm_get_last_vbltimestamp(dev, pipe, &t_vblank, false, NULL);',
         2, "join selected vblank source to bounded capture", "#974"),
    Edit("E-DISP-VBL-CAPTURE-DRM", "vendor/drm-kmod/drivers/gpu/drm/drm_vblank.c",
         'drm_crtc_get_last_vbltimestamp(crtc, vblanktime, false)',
         '/* BigSurf E-DISP-VBL-CAPTURE-DRM: selected vblank source. */ drm_crtc_get_last_vbltimestamp(crtc, vblanktime, false, NULL)',
         1, "join selected vblank source to bounded capture", "#974"),
    Edit("E-DISP-VBL-CAPTURE-DRM", "vendor/drm-kmod/drivers/gpu/drm/drm_vblank.c",
         '\t\t\t\t\t\t  mode);',
         '/* BigSurf E-DISP-VBL-CAPTURE-DRM: selected vblank source. */ \t\t\t\t\t\t  mode, &edge_known, source);',
         1, "join selected vblank source to bounded capture", "#974"),
    Edit("E-DISP-VBL-CAPTURE-DRM", "vendor/drm-kmod/drivers/gpu/drm/drm_vblank.c",
         '\t*max_error = duration_ns;',
         '/* BigSurf E-DISP-VBL-CAPTURE-DRM: selected vblank source. */ \t*max_error = duration_ns;\n'
         '\tif (source) {\n'
         '\t\tsource->start_ns = ktime_to_ns(stime);\n'
         '\t\tsource->end_ns = ktime_to_ns(etime);\n'
         '\t\tsource->vpos = vpos;\n'
         '\t\tsource->hpos = hpos;\n'
         '\t\tsource->clock_khz = mode->crtc_clock;\n'
         '\t\tsource->htotal = mode->crtc_htotal;\n'
         '\t\tsource->vtotal = mode->crtc_vtotal;\n'
         '\t}',
         1, "join selected vblank source to bounded capture", "#974"),
    Edit("E-DISP-VBL-CAPTURE-DRM", "vendor/drm-kmod/drivers/gpu/drm/drm_vblank.c",
         '\t\tcrtc->helper_private->get_scanout_position);',
         '/* BigSurf E-DISP-VBL-CAPTURE-DRM: selected vblank source. */ \t\tcrtc->helper_private->get_scanout_position, source);',
         1, "join selected vblank source to bounded capture", "#974"),
    Edit("E-DISP-VBL-CAPTURE-INTEL", "vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_vblank.c",
         'ktime_t *vblank_time, bool in_vblank_irq)',
         '/* BigSurf E-DISP-VBL-CAPTURE-INTEL: selected vblank source. */ ktime_t *vblank_time, bool in_vblank_irq,\n'
         '\t\t\t\t     struct bsxe_vblank_source_sample *source)',
         1, "join selected vblank source to bounded capture", "#974"),
    Edit("E-DISP-VBL-CAPTURE-INTEL", "vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_vblank.c",
         'static bool i915_get_crtc_scanoutpos(struct drm_crtc *_crtc,\n'
         '\t\t\t\t     bool in_vblank_irq,\n'
         '\t\t\t\t     int *vpos, int *hpos,\n'
         '\t\t\t\t     ktime_t *stime, ktime_t *etime,\n'
         '\t\t\t\t     const struct drm_display_mode *mode)',
         '/* BigSurf E-DISP-VBL-CAPTURE-INTEL: selected vblank source. */ static bool i915_get_crtc_scanoutpos(struct drm_crtc *_crtc,\n'
         '\t\t\t\t     bool in_vblank_irq,\n'
         '\t\t\t\t     int *vpos, int *hpos,\n'
         '\t\t\t\t     ktime_t *stime, ktime_t *etime,\n'
         '\t\t\t\t     const struct drm_display_mode *mode,\n'
         '\t\t\t\t\t     bool *edge_known, struct bsxe_vblank_source_sample *source)',
         1, "join selected vblank source to bounded capture", "#974"),
    Edit("E-DISP-VBL-CAPTURE-INTEL", "vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_vblank.c",
         '#include "intel_vblank.h"',
         '/* BigSurf E-DISP-VBL-CAPTURE-INTEL: selected vblank source. */\n'
         '#include "intel_vblank.h"\n'
         '#include "bsxe_vblank_capture.h"',
         1, "join selected vblank source to bounded capture", "#974"),
    Edit("E-DISP-VBL-CAPTURE-INTEL", "vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_vblank.c",
         'static int __intel_get_crtc_scanline(struct intel_crtc *crtc)',
         '/* BigSurf E-DISP-VBL-CAPTURE-INTEL: selected vblank source. */ static int __intel_get_crtc_scanline(struct intel_crtc *crtc,\n'
         '\t\t\t\t     struct bsxe_vblank_source_sample *source)',
         1, "join selected vblank source to bounded capture", "#974"),
    Edit("E-DISP-VBL-CAPTURE-INTEL", "vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_vblank.c",
         '\tif (crtc->mode_flags & I915_MODE_FLAG_GET_SCANLINE_FROM_TIMESTAMP)\n'
         '\t\treturn __intel_get_crtc_scanline_from_timestamp(crtc);',
         '/* BigSurf E-DISP-VBL-CAPTURE-INTEL: selected vblank source. */ \tif (crtc->mode_flags & I915_MODE_FLAG_GET_SCANLINE_FROM_TIMESTAMP) {\n'
         '\t\tposition = __intel_get_crtc_scanline_from_timestamp(crtc);\n'
         '\t\tif (source) {\n'
         '\t\t\tsource->position_kind = BSXE_POS_TIMESTAMP;\n'
         '\t\t\tsource->raw_position = position;\n'
         '\t\t}\n'
         '\t\treturn position;\n'
         '\t}',
         1, "join selected vblank source to bounded capture", "#974"),
    Edit("E-DISP-VBL-CAPTURE-INTEL", "vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_vblank.c",
         '\treturn (position + vtotal + crtc->scanline_offset) % vtotal;',
         '/* BigSurf E-DISP-VBL-CAPTURE-INTEL: selected vblank source. */ \tif (source) {\n'
         '\t\tsource->position_kind = BSXE_POS_SCANLINE;\n'
         '\t\tsource->raw_position = position;\n'
         '\t}\n'
         '\treturn (position + vtotal + crtc->scanline_offset) % vtotal;',
         1, "join selected vblank source to bounded capture", "#974"),
    Edit("E-DISP-VBL-CAPTURE-INTEL", "vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_vblank.c",
         '\t\tposition = __intel_get_crtc_scanline(crtc);',
         '/* BigSurf E-DISP-VBL-CAPTURE-INTEL: selected vblank source. */ \t\tposition = __intel_get_crtc_scanline(crtc, source);',
         2, "join selected vblank source to bounded capture", "#974"),
    Edit("E-DISP-VBL-CAPTURE-INTEL", "vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_vblank.c",
         '\n'
         'int intel_get_crtc_scanline(struct intel_crtc *crtc)\n'
         '{\n'
         '\tstruct intel_display *display = to_intel_display(crtc);\n'
         '\tunsigned long irqflags;\n'
         '\tint position;\n'
         '\n'
         '\tlocal_irq_save(irqflags);\n'
         '\tintel_vblank_section_enter(display);\n'
         '\n'
         '\tposition = __intel_get_crtc_scanline(crtc);\n'
         '\n'
         '\tintel_vblank_section_exit(display);\n'
         '\tlocal_irq_restore(irqflags);\n'
         '\n'
         '\treturn position;',
         '/* BigSurf E-DISP-VBL-CAPTURE-INTEL: selected vblank source. */ \n'
         'int intel_get_crtc_scanline(struct intel_crtc *crtc)\n'
         '{\n'
         '\tstruct intel_display *display = to_intel_display(crtc);\n'
         '\tunsigned long irqflags;\n'
         '\tint position;\n'
         '\n'
         '\tlocal_irq_save(irqflags);\n'
         '\tintel_vblank_section_enter(display);\n'
         '\n'
         '\tposition = __intel_get_crtc_scanline(crtc, NULL);\n'
         '\n'
         '\tintel_vblank_section_exit(display);\n'
         '\tlocal_irq_restore(irqflags);\n'
         '\n'
         '\treturn position;',
         1, "join selected vblank source to bounded capture", "#974"),
    Edit("E-DISP-VBL-CAPTURE-INTEL", "vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_vblank.c",
         '\n'
         '\t\t/* convert to pixel counts */',
         '/* BigSurf E-DISP-VBL-CAPTURE-INTEL: selected vblank source. */ \n'
         '\t\tif (source) {\n'
         '\t\t\tsource->position_kind = BSXE_POS_PIXEL;\n'
         '\t\t\tsource->raw_position = position;\n'
         '\t\t}\n'
         '\n'
         '\t\t/* convert to pixel counts */',
         1, "join selected vblank source to bounded capture", "#974"),
    Edit("E-DISP-VBL-CAPTURE-INTEL", "vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_vblank.c",
         '\t\ti915_get_crtc_scanoutpos);',
         '/* BigSurf E-DISP-VBL-CAPTURE-INTEL: selected vblank source. */ \t\ti915_get_crtc_scanoutpos, source);',
         1, "join selected vblank source to bounded capture", "#974"),
    Edit("E-DISP-VRR-EDGE", "vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_vblank.c",
         '\t\t\tposition = min(crtc->vmax_vblank_start + scanlines, vtotal - 1);',
         '\t\t\tposition = min(crtc->vmax_vblank_start + scanlines, vtotal - 1);\n'
         '\t\telse if (position >= vbl_start && position < crtc->vmax_vblank_start)\n'
         '\t\t\t/* BigSurf E-DISP-VRR-EDGE: a later SEND can still shorten the blank. */\n'
         '\t\t\t*edge_known = false;',
         1, "distinguish the adjustable blank from its final guardband", "#976/#989"),
    Edit("E-DISP-VRR-QUERY", "vendor/drm-kmod/drivers/gpu/drm/drm_vblank.c",
         '\tbool vbl_status;',
         '\t/* BigSurf E-DISP-VRR-QUERY: availability belongs to the final selected scanout read. */\n'
         '\tbool vbl_status, edge_known;',
         1, "propagate an unresolved frame edge through the existing timestamp query", "#976/#989"),
    Edit("E-DISP-VRR-QUERY", "vendor/drm-kmod/drivers/gpu/drm/drm_vblank.c",
         '\t\tvbl_status = get_scanout_position(',
         '\t\tedge_known = true; /* BigSurf E-DISP-VRR-QUERY: each precision retry starts afresh. */\n'
         '\t\tvbl_status = get_scanout_position(',
         1, "propagate an unresolved frame edge through the existing timestamp query", "#976/#989"),
    Edit("E-DISP-VRR-QUERY", "vendor/drm-kmod/drivers/gpu/drm/drm_vblank.c",
         '\t/* Convert scanout position into elapsed time at raw_time query',
         '\t/* BigSurf E-DISP-VRR-QUERY: retain the raw observation but publish no projected edge. */\n'
         '\tif (!edge_known) {\n'
         '\t\t*max_error = -ENODATA;\n'
         '\t\treturn false;\n'
         '\t}\n\n'
         '\t/* Convert scanout position into elapsed time at raw_time query',
         1, "propagate an unresolved frame edge through the existing timestamp query", "#976/#989"),
    Edit("E-DISP-VRR-UNKNOWN", "vendor/drm-kmod/drivers/gpu/drm/drm_vblank.c",
         '\t\t*tvblank = ktime_get();',
         '\t\t/* BigSurf E-DISP-VRR-UNKNOWN: the IRQ clock cannot date an as-yet undecided active edge. */\n'
         '\t\t*tvblank = max_error == -ENODATA ? 0 : ktime_get();',
         1, "retain the hardware count with the DRM missing-timestamp value", "#976/#989"),
    Edit("E-DISP-FENCE-TIME", "vendor/drm-kmod/drivers/gpu/drm/drm_file.c",
         '\t\t\t   struct drm_pending_event *e, ktime_t timestamp)\n'
         '{\n'
         '\tassert_spin_locked',
         '\t\t\t   struct drm_pending_event *e, const ktime_t *timestamp)\n'
         '{\n'
         '\t/* BigSurf E-DISP-FENCE-TIME: an explicitly undated vblank still signals the fence. */\n'
         '\tassert_spin_locked',
         1, "preserve a missing explicit timestamp through the CRTC fence", "#976/#989"),
    Edit("E-DISP-FENCE-TIME", "vendor/drm-kmod/drivers/gpu/drm/drm_file.c",
         'dma_fence_signal_timestamp(e->fence, timestamp);',
         '/* BigSurf E-DISP-FENCE-TIME: explicit event time. */ dma_fence_signal_timestamp(e->fence, *timestamp);',
         1, "preserve a missing explicit timestamp through the CRTC fence", "#976/#989"),
    Edit("E-DISP-FENCE-TIME", "vendor/drm-kmod/drivers/gpu/drm/drm_file.c",
         'drm_send_event_helper(dev, e, timestamp);',
         '/* BigSurf E-DISP-FENCE-TIME: explicit event time. */ drm_send_event_helper(dev, e, &timestamp);',
         1, "preserve a missing explicit timestamp through the CRTC fence", "#976/#989"),
    Edit("E-DISP-FENCE-TIME", "vendor/drm-kmod/drivers/gpu/drm/drm_file.c",
         'drm_send_event_helper(dev, e, 0);',
         '/* BigSurf E-DISP-FENCE-TIME: explicit event time. */ drm_send_event_helper(dev, e, NULL);',
         2, "preserve a missing explicit timestamp through the CRTC fence", "#976/#989"),
    # ---- 5.1 BigSurf coexistence and staging edits -----------------------------------------------------------------
    # #47 I3 (PLAN-xe-internal.md 2.5 G3): Linux's rule in profile disp, where the stage-2 display pre-checks set
    # xe_modparam.probe_display (glue/xnu/display); without CONFIG_DRM_XE_DISPLAY (d0-d2) the line folds to 0 as
    # before, on the same two lines.
    Edit("E-DISP-1", XE + "xe_pci.c",
         "\txe->info.probe_display = IS_ENABLED(CONFIG_DRM_XE_DISPLAY) &&\n"
         "\t\t\t\t xe_modparam.probe_display &&\n"
         "\t\t\t\t desc->has_display;\n",
         "\t/* BigSurf E-DISP-1: the display stays with macOS unless profile disp's pre-checks set probe_display */\n"
         "\txe->info.probe_display = IS_ENABLED(CONFIG_DRM_XE_DISPLAY) && xe_modparam.probe_display && desc->has_display;\n",
         1, "display stays with macOS unless the disp pre-checks admit it", "PLAN 5.1; BP:484; GP:616; #47 I3"),
    Edit("E-STOLEN-1", XE + "xe_ttm_stolen_mgr.c",
         "\tif (IS_SRIOV_VF(xe))\n\t\tstolen_size = 0;\n\telse if (IS_DGFX(xe))\n",
         "\t/* BigSurf E-STOLEN-1: no stolen-memory manager; the scanout lives there (#36) */\n"
         "\tif (BSXE_NO_STOLEN || IS_SRIOV_VF(xe))\n\t\tstolen_size = 0;\n\telse if (IS_DGFX(xe))\n",
         1, "no stolen-memory manager", "PLAN 5.1; BP:485"),
    Edit("E-STOLEN-2", XE + "xe_ttm_stolen_mgr.c",
         "\tif (io_size)\n\t\tmgr->mapping = devm_ioremap_wc(&pdev->dev, mgr->io_base, io_size);\n",
         "\t/* BigSurf E-STOLEN-2: no BAR2 CPU mapping (#36) */\n"
         "\tmgr->mapping = NULL;\n\t(void)io_size; (void)pdev;\n",
         1, "no BAR2 CPU mapping", "PLAN 5.1; BP:486"),
    # E-STOLEN-2 drops the manager's own BAR2 mapping; E-STOLEN-3 also keeps TTM from making one (REVIEW-1 R3-F3):
    # no CPU-visible stolen range is registered and stolen io_mem_reserve always fails, whatever BSXE_NO_STOLEN is.
    Edit("E-STOLEN-3", XE + "xe_ttm_stolen_mgr.c",
         "\tio_size = 0;\n\tif (mgr->io_base && !xe_ttm_stolen_cpu_access_needs_ggtt(xe))\n\t\tio_size = stolen_size;\n",
         "\t/* BigSurf E-STOLEN-3: no CPU-visible stolen range; BAR2 belongs to the boot framebuffer (#36) */\n"
         "\tio_size = 0;\n",
         1, "no CPU-visible stolen range, no BAR2 bus address", "REVIEW-1 R3-F3; issue #36"),
    Edit("E-STOLEN-3", XE + "xe_ttm_stolen_mgr.c",
         "\tif (!mgr || !mgr->io_base)\n\t\treturn -EIO;\n\n"
         "\tif (xe_ttm_stolen_cpu_access_needs_ggtt(xe))\n"
         "\t\treturn __xe_ttm_stolen_io_mem_reserve_stolen(xe, mgr, mem);\n"
         "\telse\n"
         "\t\treturn __xe_ttm_stolen_io_mem_reserve_bar2(xe, mgr, mem);\n",
         "\t/* BigSurf E-STOLEN-3: TTM never gets a BAR2 bus address for stolen memory (#36); the two helpers stay\n"
         "\t * referenced so -Wunused-function stays quiet */\n"
         "\t(void)mgr;\n"
         "\t(void)mem;\n"
         "\t(void)__xe_ttm_stolen_io_mem_reserve_stolen;\n"
         "\t(void)__xe_ttm_stolen_io_mem_reserve_bar2;\n"
         "\treturn -EIO;\n",
         1, "no CPU-visible stolen range, no BAR2 bus address", "REVIEW-1 R3-F3; issue #36"),
    Edit("E-FW-GSC", XE + "xe_uc_fw.c",
         "\tfw_def(LUNARLAKE,\tmajor_ver(xe,\tgsc,\tlnl,\t104, 1, 0)) \\\n",
         "\t/* BigSurf E-FW-GSC: no GSC firmware on LNL (its BO is in stolen memory) */ \\\n",
         1, "no GSC firmware on LNL", "PLAN 5.1; BP:488; GP:604-607"),
    Edit("E-GGTT-1", XE + "xe_ggtt.c",
         "\tif (IS_SRIOV_VF(xe)) {\n\t\terr = xe_gt_sriov_vf_prepare_ggtt(xe_tile_get_gt(ggtt->tile, 0));\n",
         "\t/* BigSurf E-GGTT-1: reserve the firmware's GGTT ranges before any GGTT BO */\n"
         "\terr = bsxe_ggtt_reserve(ggtt);\n\tif (err)\n\t\treturn err;\n\n"
         "\tif (IS_SRIOV_VF(xe)) {\n\t\terr = xe_gt_sriov_vf_prepare_ggtt(xe_tile_get_gt(ggtt->tile, 0));\n",
         1, "reserve the firmware's GGTT ranges", "PLAN 5.1, D11; BP:489; GP:553-556"),
    Edit("E-GGTT-2", XE + "xe_ggtt.c",
         "\txe_map_memset(xe, &ggtt->scratch->vmap, 0, 0, ggtt->scratch->size);\n\n\txe_ggtt_initial_clear(ggtt);\n",
         "\txe_map_memset(xe, &ggtt->scratch->vmap, 0, 0, ggtt->scratch->size);\n\n"
         "\t/* BigSurf E-GGTT-2: a lost reservation fails init before the initial clear can touch it */\n"
         "\terr = bsxe_ggtt_assert_reserved(ggtt);\n\tif (err)\n\t\tgoto err;\n"
         "\txe_ggtt_initial_clear(ggtt);\n",
         1, "re-check the GGTT reservations", "PLAN 5.1, D11; BP:490; addendum A19 (int hook; goto xe_ggtt_init's err label, which clears ggtt->scratch)"),
    Edit("E-PAT-1", XE + "xe_gt.c",
         "\txe_gt_mcr_init_early(gt);\n\txe_pat_init(gt);\n\n\terr = xe_uc_init(&gt->uc);\n",
         "\txe_gt_mcr_init_early(gt);\n"
         "\t/* BigSurf E-PAT-1: the scanout's PAT entry must keep the firmware value */\n"
         "\terr = bsxe_pat_precheck(gt);\n\tif (err)\n\t\tgoto out_fw;\n"
         "\txe_pat_init(gt);\n"
         "\terr = bsxe_pat_verify(gt);\n\tif (err)\n\t\tgoto out_fw;\n\n"
         "\terr = xe_uc_init(&gt->uc);\n",
         1, "PAT pre-check and readback", "PLAN 5.1, D16"),
    Edit("G2", XE + "xe_device.c",
         "\tfor_each_gt(gt, xe, id) {\n\t\terr = xe_gt_init_hwconfig(gt);\n",
         "\t/* BigSurf G2: stage gate before the first GT hardware access */\n"
         "\terr = bsxe_gate(BSXE_GATE_2);\n\tif (err)\n\t\treturn err;\n\n"
         "\tfor_each_gt(gt, xe, id) {\n\t\terr = xe_gt_init_hwconfig(gt);\n",
         1, "stage gate 2", "PLAN 5.1, D15; GP:214"),
    Edit("G3", XE + "xe_device.c",
         "\t\terr = xe_gt_init(gt);\n\t\tif (err)\n\t\t\tgoto err_fini_gt;\n",
         "\t\terr = xe_gt_init(gt);\n\t\tif (err)\n\t\t\tgoto err_fini_gt;\n"
         "\t\t/* BigSurf G3: stage gate after GT0 init; on abort GT0 is removed */\n"
         "\t\tif (id == 0) {\n\t\t\terr = bsxe_gate(BSXE_GATE_3);\n\t\t\tif (err) {\n"
         "\t\t\t\tlast_gt = id + 1;\n\t\t\t\tgoto err_fini_gt;\n\t\t\t}\n\t\t}\n",
         1, "stage gate 3", "PLAN 5.1, D15; GP:215"),
    Edit("E-DRM-1", XE + "xe_device.c",
         "\terr = drm_dev_register(&xe->drm, 0);\n\tif (err)\n\t\tgoto err_fini_display;\n\n"
         "\txe_display_register(xe);\n\n\txe_oa_register(xe);\n\n\txe_debugfs_register(xe);\n\n"
         "\txe_hwmon_register(xe);\n",
         "\t/* BigSurf E-DRM-1: no DRM device registration until D2 (BSXE_REGISTER) */\n"
         "\terr = BSXE_REGISTER ? drm_dev_register(&xe->drm, 0) : 0;\n\tif (err)\n\t\tgoto err_fini_display;\n\n"
         "\tif (BSXE_REGISTER) {\n\t\txe_display_register(xe);\n\t\txe_oa_register(xe);\n"
         "\t\txe_debugfs_register(xe);\n\t\txe_hwmon_register(xe);\n\t}\n",
         1, "no drm_dev_register in D0/D1", "PLAN 5.1, D14; GP:712-714"),
    Edit("E-FLR-1", XE + "xe_device.c",
         "static bool xe_driver_flr_disabled(struct xe_device *xe)\n{\n"
         "\treturn xe_mmio_read32(xe_root_tile_mmio(xe), GU_CNTL_PROTECTED) & DRIVERINT_FLR_DIS;\n}\n",
         "static bool xe_driver_flr_disabled(struct xe_device *xe)\n{\n"
         "\t/* BigSurf E-FLR-1: never FLR; scanout and stolen memory are owned outside xe */\n"
         "\t(void)xe;\n\treturn true;\n}\n",
         1, "driver FLR suppressed", "PLAN 5.1, D17; BP:491; GP:702-705"),
    Edit("E-FLR-2", XE + "xe_device.c",
         "\t\tdrm_info_once(&xe->drm, \"BIOS Disabled Driver-FLR\\n\");\n",
         "\t\t/* BigSurf E-FLR-2: the message names the real reason */\n"
         "\t\tdrm_info_once(&xe->drm, \"BigSurf: driver FLR suppressed (scanout and stolen memory are owned outside xe)\\n\");\n",
         1, "FLR message", "PLAN 5.1; BP:492"),
    Edit("E-FLR-3", XE + "xe_device.c",
         "\tif (xe->needs_flr_on_fini)\n\t\txe_driver_flr(xe);\n",
         "\t/* BigSurf E-FLR-3: report each suppressed FLR to the glue */\n"
         "\tbsxe_flr_suppressed(xe, xe->needs_flr_on_fini);\n"
         "\tif (xe->needs_flr_on_fini)\n\t\txe_driver_flr(xe);\n",
         1, "count suppressed FLRs", "PLAN 5.1, D17"),
    # #109: GuC SLPC from GPU power level 1 (bsxe_gpu_power_slpc); level 0
    # keeps skip_guc_pc and E-PC-2's branch, today's state. One line, as before.
    Edit("E-PC-1", XE + "xe_pci.c",
         "\txe->info.skip_guc_pc = desc->skip_guc_pc;\n",
         "\txe->info.skip_guc_pc = desc->skip_guc_pc || !bsxe_gpu_power_slpc(); /* BigSurf E-PC-1: SLPC from GPU power level 1 */\n",
         1, "SLPC from GPU power level 1", "PLAN 5.1, D12; PLAN-gpu-power 3.1, D1"),
    Edit("E-PC-BOOST-CT", XE + "xe_guc_ct.c",
         "static void kick_reset(struct xe_guc_ct *ct)\n",
         '#include "abi/guc_actions_slpc_abi.h"\n'
         '/* BigSurf E-PC-BOOST-CT: transient i915 slpc_force_min_freq, one CT attempt under the policy and CT locks. */\n'
         'int bsxe_guc_min_once_locked(struct xe_guc_ct *ct, u32 mhz);\n'
         'int bsxe_guc_min_once_locked(struct xe_guc_ct *ct, u32 mhz)\n'
         '{\n'
         '\tconst u32 action[] = { GUC_ACTION_HOST2GUC_PC_SLPC_REQUEST,\n'
         '\t\tFIELD_PREP(HOST2GUC_PC_SLPC_REQUEST_MSG_1_EVENT_ID, SLPC_EVENT_PARAMETER_SET) |\n'
         '\t\tFIELD_PREP(HOST2GUC_PC_SLPC_REQUEST_MSG_1_EVENT_ARGC, 2),\n'
         '\t\tSLPC_PARAM_GLOBAL_MIN_GT_UNSLICE_FREQ_MHZ, mhz };\n'
         '\treturn __guc_ct_send_locked(ct, action, ARRAY_SIZE(action), 0, 0, NULL);\n'
         '}\n\nstatic void kick_reset(struct xe_guc_ct *ct)\n',
         1, "send the temporary GT minimum without CT credit backoff", "#319"),
    Edit("E-PC-2", XE + "xe_guc_pc.c",
         "\tif (xe->info.skip_guc_pc) {\n\t\tif (xe->info.platform != XE_PVC)\n\t\t\txe_gt_idle_enable_c6(gt);\n\n"
         "\t\t/* Request max possible since dynamic freq mgmt is not enabled */\n"
         "\t\tpc_set_cur_freq(pc, UINT_MAX);\n",
         "\tif (xe->info.skip_guc_pc) {\n"
         "\t\t/* BigSurf E-PC-2: RC6 off, no max-frequency request */\n"
         "\t\txe_gt_idle_disable_c6(gt);\n",
         1, "RC6 off, no max-frequency request", "PLAN 5.1, D12; BP:494; GP:617-622"),
    # #109 PLAN-gpu-power 3.1, D2: a failed GuC PC start (SLPC never RUNNING, a CT send error, a QUERY timeout, a failed
    # parameter set) leaves E-PC-2's state: host RC6 off and the RP0 request of xe_guc_pc_raise_unslice, and GT start
    # continues. It sends no H2G (a rejected one would escalate to a GT reset). XE_FW_GT is held at out:.
    Edit("E-PC-3", XE + "xe_guc_pc.c",
         "\tret = pc_action_setup_gucrc(pc, GUCRC_FIRMWARE_CONTROL);\n\nout:\n\txe_force_wake_put(gt_to_fw(gt), fw_ref);\n",
         "\tret = pc_action_setup_gucrc(pc, GUCRC_FIRMWARE_CONTROL);\n\nout:\n"
         "\t/* BigSurf E-PC-3: a failed GuC PC start leaves the fixed request and RC6 off; GT start continues */\n"
         "\tif (!xe->info.skip_guc_pc && (ret || !pc->freq_ready)) {\n"
         "\t\tbsxe_guc_pc_start_failed(gt->info.id, ret);\t/* ret 0: SLPC never reached RUNNING */\n"
         "\t\txe_gt_idle_disable_c6(gt);\t\t\t/* E-PC-2's state */\n"
         "\t\tpc_set_cur_freq(pc, pc_max_freq_cap(pc));\t/* the request of xe_guc_pc_raise_unslice */\n"
         "\t\tret = 0;\n"
         "\t}\n"
         "\txe_force_wake_put(gt_to_fw(gt), fw_ref);\n",
         1, "failed GuC PC start falls back to the fixed request, GT start continues", "PLAN-gpu-power 3.1, D2"),
    # #109 PLAN-gpu-power 3.1, D1 level 1: SLPC with RC6 kept by the host (off), Linux's PVC branch.
    Edit("E-PC-4", XE + "xe_guc_pc.c",
         "\tif (xe->info.platform == XE_PVC) {\n\t\txe_guc_pc_gucrc_disable(pc);\n",
         "\t/* BigSurf E-PC-4: GuC RC6 from GPU power level 2; below it Linux's PVC branch (RC6 with the host, off) */\n"
         "\tif (xe->info.platform == XE_PVC || !bsxe_gpu_power_rc6()) {\n\t\txe_guc_pc_gucrc_disable(pc);\n",
         1, "GuC RC6 from GPU power level 2", "PLAN-gpu-power 3.1, D1"),
    # #780: without SLPC (level 0, or E-PC-3's failed start) the fixed request is xe_guc_pc_raise_unslice's, which
    # Wa_22019338487 caps at 800 MHz on the LNL media GT (RP0 1200) "until the driver loads". Linux lifts that cap here
    # once the load is done (SLPC gets its stashed range back); without SLPC the same point raises the fixed request to
    # RP0, which is what Linux's skip branch asks for ("Request max possible"; its UINT_MAX wraps to ratio 0 in
    # encode_freq, so the explicit RP0 is the working form). GT0 already sits at RP0 and gets the same value again.
    Edit("E-PC-5", XE + "xe_guc_pc.c",
         "\tif (IS_SRIOV_VF(pc_to_xe(pc)) || pc_to_xe(pc)->info.skip_guc_pc)\n\t\treturn 0;\n",
         "\tif (IS_SRIOV_VF(pc_to_xe(pc)))\n\t\treturn 0;\n"
         "\t/* BigSurf E-PC-5: without SLPC the fixed request rises from the MERT cap to RP0 after the load */\n"
         "\tif (pc_to_xe(pc)->info.skip_guc_pc || !pc->freq_ready) {\n"
         "\t\tstruct xe_gt *gt = pc_to_gt(pc);\n"
         "\t\tunsigned int fw_ref = xe_force_wake_get(gt_to_fw(gt), XE_FW_GT);\n\n"
         "\t\tif (!xe_force_wake_ref_has_domain(fw_ref, XE_FW_GT)) {\n"
         "\t\t\txe_force_wake_put(gt_to_fw(gt), fw_ref);\n"
         "\t\t\treturn -ETIMEDOUT;\n"
         "\t\t}\n"
         "\t\tpc_set_cur_freq(pc, pc->rp0_freq);\n"
         "\t\txe_force_wake_put(gt_to_fw(gt), fw_ref);\n"
         "\t\treturn 0;\n"
         "\t}\n",
         1, "no SLPC: the fixed request rises from the MERT cap to RP0 after the load", "#780; PLAN-gpu-power 3.1"),
    Edit("E-PG-1", XE + "xe_gt_idle.c",
         "\tunsigned int fw_ref;\n\tint i, j;\n\n\tif (IS_SRIOV_VF(xe))\n\t\treturn;\n",
         "\tunsigned int fw_ref;\n\tint i, j;\n\n"
         "\t/* BigSurf E-PG-1: power gating only when enabled (xe.pg, default off) */\n"
         "\tif (!bsxe_powergate_enabled() || IS_SRIOV_VF(xe))\n\t\treturn;\n",
         1, "power gating behind a switch", "PLAN 5.1, D13; BP:495; GP:623-624"),
    Edit("E-LKPI-1", LKPI + "linux_schedule.c",
         "\twq->flags |= WQ_FLAG_WOKEN;\n\tsleepq_signal(wchan, SLEEPQ_SLEEP, 0, 0);\n",
         "\twq->flags |= WQ_FLAG_WOKEN;\n"
         "\t/* BigSurf E-LKPI-1: lost-wakeup fix found by VedCloud (Meteor-Lake-Xe-LPG-Metal-Graphics), text as WTL xkpi */\n"
         "\t/*\n"
         "\t * A waiter that sleeps through schedule_timeout() only skips the sleep\n"
         "\t * when it sees TASK_WAKING under this lock, as wake_up_task() sets it.\n"
         "\t */\n"
         "\tif ((atomic_read(&((struct task_struct *)wchan)->state) & state) != 0)\n"
         "\t\tset_task_state((struct task_struct *)wchan, TASK_WAKING);\n"
         "\tsleepq_signal(wchan, SLEEPQ_SLEEP, 0, 0);\n",
         1, "lost-wakeup fix", "PLAN 5.1; BP:496; GP:416-418; refs/wtlintelgfx/xkpi/src/lkpi/linux_schedule.c:256-261"),

    # ---- 5.2 NullMoth fork_xe.py edits (refs/nullmoth-gpuport/gpu-port/xkpi/fork_xe.py, d96eaca) --------------------
    Cut("E-NM-1", XE + "xe_vram.c",
        "static void\n_resize_bar(struct xe_device *xe, int resno, resource_size_t size)\n",
        "static bool resource_is_valid(struct pci_dev *pdev, int bar)\n",
        "/* BigSurf E-NM-1: no BAR resize; IOPCIFamily owns the BARs */\n\n",
        "no BAR resize", "PLAN 5.2; fork_xe.py:28-29; BP:514"),
    Edit("E-NM-2", XE + "xe_vram.c",
         "\tresize_vram_bar(xe);\n",
         "\t/* BigSurf E-NM-2: the BAR stays the size the firmware gave it */\n",
         1, "no BAR resize call", "PLAN 5.2; fork_xe.py:30; BP:515"),
    Edit("E-NM-3", XE + "xe_device.c",
         "get_pid_task(rcu_access_pointer(file->pid), PIDTYPE_PID)",
         "NULL; bsxe_file_owner(xef) /* BigSurf E-NM-3: drm-kmod drm_file.pid is the opening thread's id here; "
         "pid and process_name come from the opening BSD process (glue/xe/bsxe_tdr.c) */",
         1, "drm-kmod pid_t", "PLAN 5.2; fork_xe.py:35; BP:516"),
    Edit("E-NM-4", XE + "xe_device.c",
         "\t\t\t      xe->drm.anon_inode->i_mapping,\n",
         "\t\t\t      NULL, /* BigSurf E-NM-4: drm-kmod TTM takes no address_space */\n",
         1, "drm-kmod TTM", "PLAN 5.2; fork_xe.py:36; BP:517"),
    Edit("E-NM-5", XE + "xe_sync.c",
         "\t\tkthread_use_mm(ufence->mm);\n"
         "\t\tif (copy_to_user(ufence->addr, &ufence->value, sizeof(ufence->value)))\n",
         "\t\t/* BigSurf E-NM-5: copy into the owning process's memory (nmx_mm_copy.c) */\n"
         "\t\tif (nmx_mm_copy_to_user(ufence->mm, ufence->addr, &ufence->value, sizeof(ufence->value)))\n",
         1, "user-fence copy", "PLAN 5.2; fork_xe.py:42-44; BP:518"),
    Edit("E-NM-5", XE + "xe_sync.c",
         "\t\tkthread_unuse_mm(ufence->mm);\n",
         "\t\t/* BigSurf E-NM-5: no kthread_unuse_mm (see above) */\n",
         1, "user-fence copy", "PLAN 5.2; fork_xe.py:42-44; BP:518"),
    Edit("E-NM-6", XE + "xe_vm.c",
         "\t\t\tkthread_use_mm(snap->snap[i].mm);\n"
         "\t\t\tif (!copy_from_user(snap->snap[i].data, userptr, snap->snap[i].len))\n",
         "\t\t\t/* BigSurf E-NM-6: copy from the owning process's memory (nmx_mm_copy.c) */\n"
         "\t\t\tif (!nmx_mm_copy_from_user(snap->snap[i].mm, snap->snap[i].data, userptr, snap->snap[i].len))\n",
         1, "VM snapshot copy", "PLAN 5.2; fork_xe.py:47-49; BP:519"),
    Edit("E-NM-6", XE + "xe_vm.c",
         "\t\t\tkthread_unuse_mm(snap->snap[i].mm);\n",
         "\t\t\t/* BigSurf E-NM-6: no kthread_unuse_mm (see above) */\n",
         1, "VM snapshot copy", "PLAN 5.2; fork_xe.py:47-49; BP:519"),
    Edit("E-NM-7", XE + "xe_query.c",
         "\t\treturn &ktime_get_",
         "\t\treturn /* BigSurf E-NM-7: u64 clock helpers */ &nmx_ktime_get_",
         5, "u64 clock helpers", "PLAN 5.2; fork_xe.py:53; BP:520"),
    Edit("E-UAPI-CLOCKID", XE + "xe_query.c",
         "\tswitch (clk_id) {\n\tcase CLOCK_MONOTONIC:\n",
         "\t/* BigSurf E-UAPI-CLOCKID: clk_id is the uAPI value, in Linux's numbering (uapi/linux/time.h); the CLOCK_*\n"
         "\t * names here carry FreeBSD's values for LinuxKPI's timers (CLOCK_MONOTONIC is 4) */\n"
         "\tswitch (clk_id) {\n\tcase 1: /* CLOCK_MONOTONIC */\n",
         1, "uAPI clockids in Linux numbering", "#100 D4a item 1; Linux 6.14 include/uapi/linux/time.h"),
    Edit("E-UAPI-CLOCKID", XE + "xe_query.c",
         "\tcase CLOCK_MONOTONIC_RAW:\n",
         "\tcase 4: /* BigSurf E-UAPI-CLOCKID: CLOCK_MONOTONIC_RAW */\n",
         1, "uAPI clockids in Linux numbering", "#100 D4a item 1; Linux 6.14 include/uapi/linux/time.h"),
    Edit("E-UAPI-CLOCKID", XE + "xe_query.c",
         "\tcase CLOCK_REALTIME:\n",
         "\tcase 0: /* BigSurf E-UAPI-CLOCKID: CLOCK_REALTIME */\n",
         1, "uAPI clockids in Linux numbering", "#100 D4a item 1; Linux 6.14 include/uapi/linux/time.h"),
    Edit("E-UAPI-CLOCKID", XE + "xe_query.c",
         "\tcase CLOCK_BOOTTIME:\n",
         "\tcase 7: /* BigSurf E-UAPI-CLOCKID: CLOCK_BOOTTIME */\n",
         1, "uAPI clockids in Linux numbering", "#100 D4a item 1; Linux 6.14 include/uapi/linux/time.h"),
    Edit("E-UAPI-CLOCKID", XE + "xe_query.c",
         "\tcase CLOCK_TAI:\n",
         "\tcase 11: /* BigSurf E-UAPI-CLOCKID: CLOCK_TAI */\n",
         1, "uAPI clockids in Linux numbering", "#100 D4a item 1; Linux 6.14 include/uapi/linux/time.h"),
    Edit("E-NM-8", XE + "xe_pm.c",
         "\treturn dev->power.runtime_status == RPM_SUSPENDING ||\n"
         "\t\tdev->power.runtime_status == RPM_RESUMING ||\n"
         "\t\tpm_suspend_target_state != PM_SUSPEND_ON;\n",
         "\t/* BigSurf E-NM-8: no per-device runtime-PM state on macOS */\n"
         "\t(void)dev;\n\treturn false;\n",
         1, "no runtime-PM state", "PLAN 5.2; fork_xe.py:57-59; BP:521"),
    Edit("E-NM-9", XE + "xe_pci.c",
         "\t.sriov_configure = xe_pci_sriov_configure,\n",
         "\t/* BigSurf E-NM-9: LinuxKPI's pci_driver has no sriov_configure */\n",
         1, "no sriov_configure", "PLAN 5.2; fork_xe.py:63; BP:522"),
    Edit("E-NM-10", XE + "xe_pm.c",
         "\tif (!bridge->driver) {\n"
         "\t\tdrm_warn(&xe->drm, \"unbounded parent pci bridge, device won't support any PM support.\\n\");\n"
         "\t\tdevice_set_pm_not_required(&pdev->dev);\n\t}\n",
         "\t/* BigSurf E-NM-10: the bridge is IOPCIFamily's, always bound */\n",
         1, "bridge always bound", "PLAN 5.2; fork_xe.py:65-67; BP:523"),

    # ---- 5.3 NullMoth-Xe edits (refs/nullmoth-xe/NullMoth-Xe/patches/xkpi/) -----------------------------------------
    Edit("E-NMX-6", XE + "xe_pci.c",
         "static struct pci_driver xe_pci_driver = {\n\t.name = DRIVER_NAME,\n",
         "static struct pci_driver xe_pci_driver = {\n"
         "\t.name = \"drmn\",\t/* BigSurf E-NMX-6: LinuxKPI offers vgapci only to a driver named drmn */\n",
         1, "PCI driver name drmn", "PLAN 5.3; NullMoth-Xe 0006; BP:531"),
    Edit("E-NMX-11", XE + "xe_pm.c",
         "\treturn pm_runtime_get_if_active(xe->drm.dev) > 0;\n",
         "\t/* BigSurf E-NMX-11: no runtime PM, the device is always active (LinuxKPI's helper is a -EINVAL stub) */\n"
         "\tpm_runtime_get_noresume(xe->drm.dev);\n\treturn true;\n",
         1, "runtime-PM get always succeeds", "PLAN 5.3, D19; NullMoth-Xe 0011; BP:532; GP:638-639"),
    Edit("E-NMX-11", XE + "xe_pm.c",
         "\treturn pm_runtime_get_if_in_use(xe->drm.dev) > 0;\n",
         "\t/* BigSurf E-NMX-11: no runtime PM (see xe_pm_runtime_get_if_active) */\n"
         "\tpm_runtime_get_noresume(xe->drm.dev);\n\treturn true;\n",
         1, "runtime-PM get always succeeds", "PLAN 5.3, D19; NullMoth-Xe 0011; BP:532; GP:638-639"),
    Edit("E-NMX-27", XE + "xe_pci.c",
         "\terr = xe_device_probe(xe);\n\tif (err)\n\t\treturn err;\n",
         "\terr = xe_device_probe(xe);\n\tif (err)\n\t\treturn err;\n"
         "\t/* BigSurf E-NMX-27: on-demand state dump (override/xe/nmx_xe_debug.c) */\n"
         "\t{ void nmx_xe_debug_register(struct xe_device *); nmx_xe_debug_register(xe); }\n",
         1, "state dump registration", "PLAN 5.3; NullMoth-Xe 0027; BP:534"),
    # REVIEW-1 R3-F5 (proposed by X5): E-NMX-27 leaves the dump hook and nmx_xe pointing at a removed device.
    # E-NMX-27U adds the unregister function to the shim; E-NMX-27R calls it from xe_pci_remove, which is both the
    # unbind path and xe_pci_probe's xe_pm_init failure path (err_driver_cleanup).
    Edit("E-NMX-27U", SHIM + "override/xe/nmx_xe_debug.c",
         "\tnmx_xe = xe;\n\tnmx_xnu_set_dump_hook(nmx_xe_dump);\n}\n",
         "\tnmx_xe = xe;\n\tnmx_xnu_set_dump_hook(nmx_xe_dump);\n}\n\n"
         "/* BigSurf E-NMX-27U: drop the hook and the pointer when this device goes away (review R3-F5) */\n"
         "void nmx_xe_debug_unregister(struct xe_device *xe);\n\n"
         "void nmx_xe_debug_unregister(struct xe_device *xe)\n{\n"
         "\tif (nmx_xe != xe)\n\t\treturn;\n\tnmx_xnu_set_dump_hook(NULL);\n\tnmx_xe = NULL;\n}\n",
         1, "clear the state-dump hook on remove", "REVIEW-1 R3-F5; evidence/X5/r1-r3f5-proposed-edit.txt"),
    Edit("E-NMX-27R", XE + "xe_pci.c",
         "\txe = pdev_to_xe_device(pdev);\n\tif (!xe) /* driver load aborted, nothing to cleanup */\n\t\treturn;\n",
         "\txe = pdev_to_xe_device(pdev);\n\tif (!xe) /* driver load aborted, nothing to cleanup */\n\t\treturn;\n\n"
         "\t/* BigSurf E-NMX-27R: unhook the state dump before the device is torn down (review R3-F5) */\n"
         "\t{ void nmx_xe_debug_unregister(struct xe_device *); nmx_xe_debug_unregister(xe); }\n",
         1, "clear the state-dump hook on remove", "REVIEW-1 R3-F5; evidence/X5/r1-r3f5-proposed-edit.txt"),
    # 0041 changes only NullMoth's fork_linux_rcu.py; the vendored linux_rcu.c is that script's output after 0040.
    Edit("E-NMX-41", SHIM + "override/src/linux_rcu.c",
         "static volatile int nmx_rcu_migrations;\n",
         "static volatile int nmx_rcu_migrations[RCU_TYPE_MAX];\t"
         "/* BigSurf E-NMX-41: per type; SRCU's boot-time migrations would hide RCU's */\n",
         1, "RCU migration counters per type", "coordinator addition to PLAN 5.3; NullMoth-Xe 0041"),
    Edit("E-NMX-41", SHIM + "override/src/linux_rcu.c",
         "\t\t\tint n = atomic_fetchadd_int(&nmx_rcu_migrations, 1);\n",
         "\t\t\tint n = atomic_fetchadd_int(&nmx_rcu_migrations[type], 1); /* BigSurf E-NMX-41: per type */\n",
         1, "RCU migration counters per type", "coordinator addition to PLAN 5.3; NullMoth-Xe 0041"),
    Edit("E-NMX-49", XE + "xe_guc_ct.c",
         "ct->g2h_fence_wq, g2h_fence.done, ",
         "ct->g2h_fence_wq, READ_ONCE(g2h_fence.done) /* BigSurf E-NMX-49: Linux 7.2 READ_ONCE */, ",
         1, "G2H fence done flag", "PLAN 5.3; NullMoth-Xe 0049 (count 1 without 0010); BP:533"),
    Edit("E-NMX-49", XE + "xe_guc_ct.c",
         "\t\tif (g2h_fence.done) {\n",
         "\t\tif (READ_ONCE(g2h_fence.done)) { /* BigSurf E-NMX-49: Linux 7.2 READ_ONCE */\n",
         1, "G2H fence done flag", "PLAN 5.3; NullMoth-Xe 0049; BP:533"),
    Edit("E-NMX-49", XE + "xe_guc_ct.c",
         "\tg2h_fence->done = true;\n\tsmp_mb();\n",
         "\tWRITE_ONCE(g2h_fence->done, true); /* BigSurf E-NMX-49: Linux 7.2 WRITE_ONCE */\n\tsmp_mb();\n",
         1, "G2H fence done flag", "PLAN 5.3; NullMoth-Xe 0049; BP:533"),

    # ---- 5.4 Shim (post-series NullMoth xkpi) ------------------------------------------------------------------------
    Cut("E-SHIM-FW", SHIM + "xnu/nmx_platform.cpp",
        "extern \"C\" int nmx_xnu_wait_firmware_root(int max_secs)\n",
        "/* ---- ACPI ",
        "/* BigSurf E-SHIM-FW: firmware comes only from the table embedded in BigSurfXe (glue bsxe_firmware.cpp); no\n"
        " * vnode lookup (the root volume may not be mounted yet) and no OSKextRequestResource. */\n"
        "extern \"C\" int bsxe_fw_lookup(const char *name, const void **data, size_t *size);\n"
        "\n"
        "extern \"C\" int nmx_xnu_wait_firmware_root(int max_secs)\n"
        "{\n"
        "    (void)max_secs;\n"
        "    return 0;\n"
        "}\n"
        "\n"
        "extern \"C\" int nmx_xnu_firmware_load(const char *name, void **data, size_t *size)\n"
        "{\n"
        "    *data = nullptr;\n"
        "    *size = 0;\n"
        "    const void *src = nullptr;\n"
        "    size_t len = 0;\n"
        "    if (name == nullptr || bsxe_fw_lookup(name, &src, &len) != 0 || src == nullptr || len == 0)\n"
        "        return ENOENT;\n"
        "    void *buf = IOMalloc(len);\n"
        "    if (buf == nullptr)\n"
        "        return ENOMEM;\n"
        "    memcpy(buf, src, len);\n"
        "    *data = buf;\n"
        "    *size = len;\n"
        "    return 0;\n"
        "}\n"
        "\n"
        "extern \"C\" void nmx_xnu_firmware_free(void *data, size_t size)\n"
        "{\n"
        "    if (data)\n"
        "        IOFree(data, size);\n"
        "}\n"
        "\n",
        "embedded firmware only", "PLAN 5.4; BP:505; GP:589-594"),
    # PLAN D3 drops IOACPIFamily, so nothing may reference IOACPIPlatformDevice (its metaClass is IOACPIFamily's).
    # The only callers of the namespace and evaluation entry points are in bsdcompat/src/nmx_acpica.c, which is not
    # compiled; the stubs keep the nmx_xnu.h contract with "no such node / object" answers. nmx_xnu_acpi_table
    # (platform expert "ACPI Tables" property) and nmx_xnu_acpi_free stay as they are.
    Cut("E-NM-ACPI", SHIM + "xnu/nmx_platform.cpp",
        "/*\n * ACPI namespace nodes are the IOACPIPlatformDevice entries of the ACPI plane; its root (\"acpi\", the platform\n",
        "extern \"C\" void nmx_xnu_acpi_free(void *p, size_t size)\n",
        "/* BigSurf E-NM-ACPI: no ACPI namespace; BigSurfXe links without IOACPIFamily (PLAN D3), so there is no\n"
        " * IOACPIPlatformDevice. Every node lookup finds nothing and every evaluation reports ENOENT, the answers for a\n"
        " * machine without the object; ACPI tables still come from nmx_xnu_acpi_table above. */\n"
        "extern \"C\" void *nmx_xnu_acpi_node_root(void)\n"
        "{\n"
        "    return nullptr;\n"
        "}\n"
        "\n"
        "extern \"C\" void *nmx_xnu_acpi_node_for_pci(void *pci)\n"
        "{\n"
        "    (void)pci;\n"
        "    return nullptr;\n"
        "}\n"
        "\n"
        "extern \"C\" void nmx_xnu_acpi_node_get(void *node)\n"
        "{\n"
        "    (void)node;\n"
        "}\n"
        "\n"
        "extern \"C\" void nmx_xnu_acpi_node_put(void *node)\n"
        "{\n"
        "    (void)node;\n"
        "}\n"
        "\n"
        "extern \"C\" void *nmx_xnu_acpi_node_parent(void *node)\n"
        "{\n"
        "    (void)node;\n"
        "    return nullptr;\n"
        "}\n"
        "\n"
        "extern \"C\" void *nmx_xnu_acpi_node_next_child(void *parent, void *prev)\n"
        "{\n"
        "    (void)parent;\n"
        "    (void)prev;\n"
        "    return nullptr;\n"
        "}\n"
        "\n"
        "extern \"C\" void *nmx_xnu_acpi_node_child(void *parent, const char *seg)\n"
        "{\n"
        "    (void)parent;\n"
        "    (void)seg;\n"
        "    return nullptr;\n"
        "}\n"
        "\n"
        "extern \"C\" int nmx_xnu_acpi_node_name(void *node, char out[5])\n"
        "{\n"
        "    (void)node;\n"
        "    memset(out, '_', 4);\n"
        "    out[4] = 0;\n"
        "    return 0;\n"
        "}\n"
        "\n"
        "extern \"C\" int nmx_xnu_acpi_has(void *node, const char *name)\n"
        "{\n"
        "    (void)node;\n"
        "    (void)name;\n"
        "    return 0;\n"
        "}\n"
        "\n"
        "extern \"C\" int nmx_xnu_acpi_evaluate(void *node, const char *name, const nmx_acpi_obj *args, int nargs,\n"
        "                                     nmx_acpi_obj **result, size_t *result_size)\n"
        "{\n"
        "    (void)node;\n"
        "    (void)name;\n"
        "    (void)args;\n"
        "    (void)nargs;\n"
        "    if (result)\n"
        "        *result = nullptr;\n"
        "    if (result_size)\n"
        "        *result_size = 0;\n"
        "    return ENOENT;\n"
        "}\n"
        "\n",
        "no ACPI namespace without IOACPIFamily", "addendum A31; PLAN D3; X4 T-KPI __ZN20IOACPIPlatformDevice9metaClassE"),
    # Addendum A39 (REVIEW-1 C2, proposed by X7): LinuxKPI runs a pci_dev's devres list only from the release of its
    # last reference, which drm_dev_init holds until a devres action runs, so devm/drmm never unwound. The glue's
    # bsxe_devres_unwind (glue/xnu/platform/bsxe_pci.cpp) runs the list while the caller still holds its reference, as
    # Linux really_probe/device_release_driver -> devres_release_all do. Pre-series file (d96eaca text).
    Edit("E-LKPI-DEVRES-0", SHIM + "override/src/linux_pci.c",
         "int\nlinux_pci_attach_device(device_t dev, struct pci_driver *pdrv,\n",
         "/* BigSurf E-LKPI-DEVRES-0: explicit devres unwind (review C2; glue bsxe_pci.cpp bsxe_devres_unwind). LinuxKPI\n"
         " * runs devres only on the last pci_dev reference, which drm_dev_init holds until a devres action runs. */\n"
         "void bsxe_devres_unwind(void *dev, void (*release_list)(void *dev), const char *where);\n"
         "static void\n"
         "bsxe_lkpi_devres_release(void *dev)\n"
         "{\n"
         "\tlkpi_devres_release_free_list(dev);\n"
         "}\n"
         "\n"
         "int\nlinux_pci_attach_device(device_t dev, struct pci_driver *pdrv,\n",
         1, "devres unwind helper", "addendum A39; REVIEW-1 C2; evidence/X7/proposed-shim-edits.py"),
    Edit("E-LKPI-DEVRES-1", SHIM + "override/src/linux_pci.c",
         "out_err:\n\tput_device(&pdev->dev);\n\treturn (-error);\n}\n",
         "out_err:\n"
         "\t/* BigSurf E-LKPI-DEVRES-1: as Linux really_probe -> devres_release_all on failure; our ref is still held */\n"
         "\tbsxe_devres_unwind(&pdev->dev, bsxe_lkpi_devres_release, \"probe-fail\");\n"
         "\tput_device(&pdev->dev);\n\treturn (-error);\n}\n",
         1, "devres unwind on probe failure", "addendum A39; REVIEW-1 C2; evidence/X7/proposed-shim-edits.py"),
    Edit("E-LKPI-DEVRES-2", SHIM + "override/src/linux_pci.c",
         "\tif (pdev->pdrv != NULL)\n\t\tpdev->pdrv->remove(pdev);\n\n\tpci_dev_put(pdev);\n",
         "\tif (pdev->pdrv != NULL)\n\t\tpdev->pdrv->remove(pdev);\n\n"
         "\t/* BigSurf E-LKPI-DEVRES-2: as Linux device_release_driver -> devres_release_all after remove */\n"
         "\tbsxe_devres_unwind(&pdev->dev, bsxe_lkpi_devres_release, \"detach\");\n\n"
         "\tpci_dev_put(pdev);\n",
         1, "devres unwind on detach", "addendum A39; REVIEW-1 C2; glue-plan 7.3 step 3"),
    # Addendum A39 (REVIEW-1 C14/F11): the BAR2 ban lived only in the glue's map_bar; the shim's own physical mappers
    # (ioremap, page arrays) could still map the boot framebuffer (#36). nmx_vm.cpp is NullMoth-Xe 0012 text.
    Edit("E-SHIM-BAR2-MAP-1", SHIM + "xnu/nmx_vm.cpp",
         "extern \"C\" void *nmx_xnu_map_phys(uint64_t pa, size_t size, int cache, void **handle)\n{\n    *handle = nullptr;\n",
         "/* BigSurf E-SHIM-BAR2-MAP-1: no kernel mapping of GFX0's BAR2 (#36; review C14/F11; glue bsxe_pci.cpp) */\n"
         "extern \"C\" int bsxe_map_phys_check(uint64_t pa, size_t size);\n"
         "\n"
         "extern \"C\" void *nmx_xnu_map_phys(uint64_t pa, size_t size, int cache, void **handle)\n{\n    *handle = nullptr;\n"
         "    if (bsxe_map_phys_check(pa, size) != 0)\n        return nullptr;\n",
         1, "no BAR2 kernel mapping", "addendum A39; REVIEW-1 C14 F11; issue #36"),
    Edit("E-SHIM-BAR2-MAP-2", SHIM + "xnu/nmx_vm.cpp",
         "    *handle = nullptr;\n    if (npages == 0)\n        return nullptr;\n",
         "    *handle = nullptr;\n    if (npages == 0)\n        return nullptr;\n"
         "    /* BigSurf E-SHIM-BAR2-MAP-2: no page of a page array may lie in GFX0's BAR2 (#36) */\n"
         "    for (size_t i = 0; i < npages; i++)\n"
         "        if (bsxe_map_phys_check(pages[i], PAGE_SIZE) != 0)\n            return nullptr;\n",
         1, "no BAR2 kernel mapping", "addendum A39; REVIEW-1 C14 F11; issue #36"),

    # X13R3-s56 (A51): NullMoth shim fixes found by the stages 5-6 audit; E-NMX-TQBUSY deferred (latent).
    # ---- F5: a taskqueue thread drops its NullMoth thread record before taskqueue_free can return ---------------
    Edit("E-NMX-TQEXIT", SHIM + "bsdcompat/src/nmx_task.c",
         "    taskqueue_run_locked(q);\n    q->tq_alive--;\n    wakeup(&q->tq_alive);\n    mtx_unlock(&q->tq_mutex);\n"
         "    nmx_thread_exit_cleanup();\n    thread_terminate(current_thread());\n",
         "    taskqueue_run_locked(q);\n    mtx_unlock(&q->tq_mutex);\n"
         "    /* BigSurf E-NMX-TQEXIT: the record goes before the freer is woken; it may run on to nmx_kernel_fini,\n"
         "     * which frees nmx_thread_lock and the records. mtx and wakeup use the xnu thread, not the record. */\n"
         "    nmx_thread_exit_cleanup();\n"
         "    mtx_lock(&q->tq_mutex);\n    q->tq_alive--;\n    wakeup(&q->tq_alive);\n    mtx_unlock(&q->tq_mutex);\n"
         "    thread_terminate(current_thread());\n",
         1, "thread record released before taskqueue_free returns", "X13R3-s56 F5; same class as service F10"),

    # ---- F2 (shim half): a refused LinuxKPI detach keeps the softc (struct pci_dev) and the device record ---------
    Edit("E-NMX-DETACH-B", SHIM + "bsdcompat/src/nmx_bus.c",
         "        if (device_detach(c) != 0)\n"
         "            printf(\"NullMoth xkpi: %s: detach refused at removal\\n\", c->nameunit);\n"
         "        set_driver(c, NULL);\n",
         "        if (device_detach(c) != 0) {\n"
         "            /* BigSurf E-NMX-DETACH-B: linux_pci_detach_device returned EBUSY (pci_dev still referenced); freeing\n"
         "             * the softc would free that pci_dev under its holders. Keep it; the stage reports -1016. */\n"
         "            printf(\"NullMoth xkpi: %s: detach refused at removal, kept\\n\", c->nameunit);\n"
         "            continue;\n"
         "        }\n"
         "        set_driver(c, NULL);\n",
         1, "a refused detach frees nothing", "X13R3-s56 F2"),
    Edit("E-NMX-DETACH-P", SHIM + "bsdcompat/src/nmx_port.c",
         "    nmx_bus_remove_device(dev);\n    nmx_device_forget(dev);\n}\n",
         "    nmx_bus_remove_device(dev);\n"
         "    /* BigSurf E-NMX-DETACH-P: a child whose detach was refused keeps its parent record */\n"
         "    device_t *kids = NULL;\n    int n = 0;\n"
         "    if (device_get_children(dev, &kids, &n) == 0 && kids != NULL)\n        free(kids, M_TEMP);\n"
         "    if (n == 0)\n        nmx_device_forget(dev);\n}\n",
         1, "a refused detach frees nothing", "X13R3-s56 F2"),

    # X11R3 (A47, A50/A51): the two deferred NullMoth shim fixes.
    # ---- s4 F3 / s56 F4: per-thread "running" tracking in NullMoth's taskqueue (FreeBSD keeps a tq_active list) ---
    # One tq_running pointer served every thread of a queue: on a multi-thread queue (LinuxKPI system_wq has
    # mp_ncpus + 1 threads) the second task to start overwrote it and the first to finish cleared it, so
    # taskqueue_cancel/taskqueue_drain (LinuxKPI cancel_work_sync/flush_work) returned while the task still ran.
    Edit("E-NMX-TQBUSY", SHIM + "bsdcompat/src/nmx_task.c",
         "struct taskqueue {\n    STAILQ_HEAD(, task) tq_queue;\n",
         "/* BigSurf E-NMX-TQBUSY: one node per thread running a task (on that thread's stack), as FreeBSD's tq_active */\n"
         "struct nmx_tq_busy {\n    struct task *t;\n    struct nmx_tq_busy *next;\n};\n\n"
         "struct taskqueue {\n    STAILQ_HEAD(, task) tq_queue;\n"
         "    struct nmx_tq_busy *tq_busy;    /* BigSurf E-NMX-TQBUSY: every task running now, under tq_mutex */\n",
         1, "every running task tracked, not only the last one started",
         "X11R3; X13R3-s56 F4 (= X13R3-s4 F3 E-NMX-TQRUN); FreeBSD subr_taskqueue.c tq_active/task_is_running"),
    Edit("E-NMX-TQBUSY", SHIM + "bsdcompat/src/nmx_task.c",
         "        q->tq_running = t;\n        q->tq_running_n++;\n        mtx_unlock(&q->tq_mutex);\n"
         "        t->ta_func(t->ta_context, pending);\n        mtx_lock(&q->tq_mutex);\n        q->tq_running_n--;\n"
         "        q->tq_running = NULL;\n",
         "        struct nmx_tq_busy tb = { t, q->tq_busy };   /* BigSurf E-NMX-TQBUSY: this thread's node */\n"
         "        q->tq_busy = &tb;\n"
         "        q->tq_running = t;\n        q->tq_running_n++;\n        mtx_unlock(&q->tq_mutex);\n"
         "        t->ta_func(t->ta_context, pending);\n        mtx_lock(&q->tq_mutex);\n        q->tq_running_n--;\n"
         "        for (struct nmx_tq_busy **pp = &q->tq_busy; *pp != NULL; pp = &(*pp)->next)\n"
         "            if (*pp == &tb) {\n                *pp = tb.next;\n                break;\n            }\n"
         "        q->tq_running = q->tq_busy ? q->tq_busy->t : NULL;   /* drain_all's sleep channel only */\n",
         1, "every running task tracked, not only the last one started", "X11R3; X13R3-s56 F4"),
    Edit("E-NMX-TQBUSY", SHIM + "bsdcompat/src/nmx_task.c",
         "static int task_is_running(struct taskqueue *q, struct task *t)\n{\n    return q->tq_running == t;\n}\n",
         "static int task_is_running(struct taskqueue *q, struct task *t)\n{\n"
         "    /* BigSurf E-NMX-TQBUSY: any thread of a multi-thread queue may be running t */\n"
         "    for (struct nmx_tq_busy *b = q->tq_busy; b != NULL; b = b->next)\n"
         "        if (b->t == t)\n            return 1;\n    return 0;\n}\n",
         1, "every running task tracked, not only the last one started", "X11R3; X13R3-s56 F4"),

    # ---- X11R2: no console printf with interrupts off in linux_rcu_read_unlock ------------------------------------
    # The unlock does its epoch record work inside critical_enter (interrupts off), and a caller may hold a real
    # critical section around the whole read section. XNU's console path refuses console I/O from an
    # interrupts-off context (RELEASE drops the console copy, DEVELOPMENT panics), so both reports of the unlock
    # (no record; reader migrated) are printed after sched_unpin(). The anchors avoid E-NMX-41's rewritten lines.
    Edit("E-NMX-RCUPR", SHIM + "override/src/linux_rcu.c",
         "linux_rcu_read_unlock(unsigned type)\n{\n\tstruct linux_epoch_record *record;\n\tstruct task_struct *ts;\n",
         "linux_rcu_read_unlock(unsigned type)\n{\n\tstruct linux_epoch_record *record;\n\tstruct task_struct *ts;\n"
         "\tint mig_n = 0, mig_from = 0, mig_to = 0;\t/* BigSurf E-NMX-RCUPR: the deferred migration report */\n"
         "\tvoid *mig_ra = NULL;\n",
         1, "unlock reports printed after sched_unpin", "X11R3; X11R2 proposed-shim-edits.md; addendum A47"),
    Edit("E-NMX-RCUPR", SHIM + "override/src/linux_rcu.c",
         "\t\tif (cpu1 == 0) {\n"
         "\t\t\tprintf(\"NullMoth xkpi: rcu_read_unlock(%u) with no record \"\n"
         "\t\t\t    \"(tid %d)\\n\", type, ts->task_thread->td_tid);\n"
         "\t\t\tsched_unpin();\n"
         "\t\t\treturn;\n",
         "\t\tif (cpu1 == 0) {\n"
         "\t\t\t/* BigSurf E-NMX-RCUPR: print after the unpin; XNU console output needs interrupts on */\n"
         "\t\t\tsched_unpin();\n"
         "\t\t\tprintf(\"NullMoth xkpi: rcu_read_unlock(%u) with no record \"\n"
         "\t\t\t    \"(tid %d)\\n\", type, ts->task_thread->td_tid);\n"
         "\t\t\treturn;\n",
         1, "unlock reports printed after sched_unpin", "X11R3; X11R2 proposed-shim-edits.md"),
    Edit("E-NMX-RCUPR", SHIM + "override/src/linux_rcu.c",
         "\t\t\tif (n < NMX_RCU_REPORTS_MAX)\n"
         "\t\t\t\tprintf(\"NullMoth xkpi: RCU(%u) reader tid %d \"\n"
         "\t\t\t\t    \"locked on cpu %d at %p, unlocks on cpu %d \"\n"
         "\t\t\t\t    \"(migration %d)\\n\", type,\n"
         "\t\t\t\t    ts->task_thread->td_tid, cpu1 - 1,\n"
         "\t\t\t\t    ts->task_thread->td_rcu_ra[type], curcpu,\n"
         "\t\t\t\t    n + 1);\n",
         "\t\t\t/* BigSurf E-NMX-RCUPR: reported after sched_unpin() below */\n"
         "\t\t\tif (n < NMX_RCU_REPORTS_MAX) {\n"
         "\t\t\t\tmig_n = n + 1;\n"
         "\t\t\t\tmig_from = cpu1 - 1;\n"
         "\t\t\t\tmig_to = curcpu;\n"
         "\t\t\t\tmig_ra = ts->task_thread->td_rcu_ra[type];\n"
         "\t\t\t}\n",
         1, "unlock reports printed after sched_unpin", "X11R3; X11R2 proposed-shim-edits.md"),
    Edit("E-NMX-RCUPR", SHIM + "override/src/linux_rcu.c",
         "\tcritical_exit();\n\n\tsched_unpin();\n}\n",
         "\tcritical_exit();\n\n\tsched_unpin();\n"
         "\tif (mig_n != 0)\t/* BigSurf E-NMX-RCUPR: the unpin above ended this reader's interrupts-off section */\n"
         "\t\tprintf(\"NullMoth xkpi: RCU(%u) reader tid %d \"\n"
         "\t\t    \"locked on cpu %d at %p, unlocks on cpu %d \"\n"
         "\t\t    \"(migration %d)\\n\", type, ts->task_thread->td_tid,\n"
         "\t\t    mig_from, mig_ra, mig_to, mig_n);\n"
         "}\n",
         1, "unlock reports printed after sched_unpin", "X11R3; X11R2 proposed-shim-edits.md"),

    # ---- E-NMX-KUNMAP-MASK (hardware b5, kit 121, stage 1 panic in bsxe_st_wc_page) --------------------------------
    # highmem.h includes <linux/mm.h>, whose page.h redefines PAGE_MASK Linux-style (~(PAGE_SIZE-1)); the FreeBSD-style
    # `addr & ~PAGE_MASK` then keeps the page offset instead of the page base, so every kunmap of a non-write-back page
    # ran clflush over [offset, offset + 4 KiB) near address 0 (panic CR2=0, pmap_invalidate_cache_range+0x10).
    # xe hits the same path when TTM clears a write-combined pool page through kmap/kunmap.
    Edit("E-NMX-KUNMAP-MASK", SHIM + "override/include/linux/highmem.h",
         "\t\tvm_offset_t va = (vm_offset_t)addr & ~(vm_offset_t)PAGE_MASK;\n",
         "\t\t/* BigSurf E-NMX-KUNMAP-MASK: PAGE_MASK is Linux's here (~(PAGE_SIZE-1), linux/page.h); mask explicitly */\n"
         "\t\tvm_offset_t va = (vm_offset_t)addr & ~(vm_offset_t)(PAGE_SIZE - 1);\n",
         1, "kunmap flush of the page, not the page offset", "hardware b5 panic Kernel-2026-11-04-152032; addendum A52"),

    # ---- D2 K0: shim counters, profile d2 only -------------------------------------------------------------------
    # Every new line is under #if BSXE_UAPI (build-xe.py passes -DBSXE_UAPI=1 to every C unit in profile d2 only), so
    # d0/d1 preprocess to the vendored text plus the marker comments.
    # ---- #1045: critical sections, the pin and `current` without a global lock --------------------------------------
    # NullMoth kept the per-thread nesting of its interrupts-off sections in one table under one test-and-set lock,
    # mapped FreeBSD's sched_pin onto such a section, and found `current` through the registry lock. LinuxKPI's
    # spin_lock is mtx_lock plus local_bh_disable (sched_pin) and rcu_read_lock pins too, so every spinlock_t section
    # and every RCU read section ran with interrupts off and went through both global locks several times.
    # E-D2-CRIT (profile d2): the outermost enter..exit of a thread is timed, the longest (crit-max-us) and the count
    # of 1 ms or more (crit-over-1ms), cumulative. Two clock reads per section are not free on the lock paths, so the
    # timing runs only when the service saw bigsurf-gpu-stats=1 (nmx_crit_timing, glue/xnu/service/BigSurfXe.cpp);
    # otherwise both counters read 0. A section that sleeps counts its sleep too, so the figure is an upper bound.
    Edit("E-D2-CRIT", SHIM + "bsdcompat/src/nmx_kernel.c",
         " * runs on behalf of the interrupted thread, which cannot be inside a section: interrupts were on).\n */\n",
         " * runs on behalf of the interrupted thread, which cannot be inside a section: interrupts were on).\n */\n"
         "/* BigSurf E-D2-CRIT: section timing for nmx_critical_enter/exit below, on only with bigsurf-gpu-stats=1 */\n"
         "#if BSXE_UAPI\n"
         "int nmx_crit_timing;\n"
         "static uint64_t nmx_crit_max_ns, nmx_crit_over_1ms;\n"
         "#define NMX_CRIT_T0() (__builtin_expect(nmx_crit_timing, 0) ? mach_absolute_time() : 0)\n"
         "#define NMX_CRIT_DONE(t0) do { if ((t0) != 0) nmx_crit_timed(t0); } while (0)\n"
         "/* the outermost exit of a timed section; called with interrupts off, takes no lock */\n"
         "static void nmx_crit_timed(uint64_t t0)\n"
         "{\n"
         "    if (nmx_tb.denom == 0)\n"
         "        return;\n"
         "    const uint64_t ns = abs_to_ns(mach_absolute_time() - t0);\n"
         "    uint64_t max = __atomic_load_n(&nmx_crit_max_ns, __ATOMIC_RELAXED);\n"
         "    while (ns > max &&\n"
         "           !__atomic_compare_exchange_n(&nmx_crit_max_ns, &max, ns, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED))\n"
         "        ;\n"
         "    if (ns >= 1000000ULL)\n"
         "        __atomic_fetch_add(&nmx_crit_over_1ms, 1, __ATOMIC_RELAXED);\n"
         "}\n"
         "/* read by the service for BigSurfXeUapi (glue/include/bsxe_hooks.h) */\n"
         "void nmx_crit_stats(unsigned long long *max_us, unsigned long long *over_1ms)\n{\n"
         "    *max_us = __atomic_load_n(&nmx_crit_max_ns, __ATOMIC_RELAXED) / 1000;\n"
         "    *over_1ms = __atomic_load_n(&nmx_crit_over_1ms, __ATOMIC_RELAXED);\n"
         "}\n"
         "#endif\n",
         1, "critical-section duration counters (D2), behind bigsurf-gpu-stats", "PLAN D2 5.4, 6 row 2; #1045 problem 4"),
    # E-NMX-CRIT-THREAD: the table needs no lock. A slot is claimed by its thread with a compare-and-swap and only that
    # thread touches it afterwards; a lookup reads a fixed window after the thread's home slot instead of stopping at
    # the first empty one, so a release is one store and nothing is moved.
    Cut("E-NMX-CRIT-THREAD", SHIM + "bsdcompat/src/nmx_kernel.c",
        "#define NMX_CRIT_SLOTS 1024\n", "int nmx_curcpu(void)\n",
        "/* BigSurf E-NMX-CRIT-THREAD: the table is used without a lock (#1045). A thread claims a free slot with a\n"
        " * compare-and-swap on `th` and is the only one to read or write the slot's other fields until it stores NULL\n"
        " * back; every caller has interrupts off, so an interrupt handler never runs between a thread's steps here. A\n"
        " * thread looks only itself up: it reads the NMX_CRIT_NEAR slots from its home slot, and the whole table only\n"
        " * while some thread sits further out (nmx_crit_far, raised by that thread before its own next lookup).\n"
        " */\n"
        "#define NMX_CRIT_SLOTS 1024\n"
        "#define NMX_CRIT_NEAR 4\n"
        "static struct nmx_crit_slot { thread_t th; int nest; boolean_t saved; uint64_t t0; uint64_t pad; }\n"
        "    nmx_crit[NMX_CRIT_SLOTS] __attribute__((aligned(64)));\n"
        "static int nmx_crit_far;\n"
        "#ifndef NMX_CRIT_T0   /* a profile without the section timing (E-D2-CRIT): t0 stays 0 */\n"
        "#define NMX_CRIT_T0() 0\n"
        "#define NMX_CRIT_DONE(t0) ((void)(t0))\n"
        "#endif\n"
        "\n"
        "static inline unsigned crit_home(thread_t th)\n"
        "{\n"
        "    return (unsigned)(((uintptr_t)th >> 4) % NMX_CRIT_SLOTS);\n"
        "}\n"
        "\n"
        "static int crit_find(thread_t th)\n"
        "{\n"
        "    const unsigned h = crit_home(th);\n"
        "    const unsigned n = __atomic_load_n(&nmx_crit_far, __ATOMIC_ACQUIRE) != 0 ? NMX_CRIT_SLOTS : NMX_CRIT_NEAR;\n"
        "    for (unsigned i = 0; i < n; i++) {\n"
        "        unsigned k = (h + i) % NMX_CRIT_SLOTS;\n"
        "        if (__atomic_load_n(&nmx_crit[k].th, __ATOMIC_RELAXED) == th)\n"
        "            return (int)k;\n"
        "    }\n"
        "    return -1;\n"
        "}\n"
        "\n"
        "static int crit_claim(thread_t me)\n"
        "{\n"
        "    const unsigned h = crit_home(me);\n"
        "    for (unsigned i = 0; i < NMX_CRIT_SLOTS; i++) {\n"
        "        unsigned k = (h + i) % NMX_CRIT_SLOTS;\n"
        "        thread_t none = NULL;\n"
        "        if (__atomic_load_n(&nmx_crit[k].th, __ATOMIC_RELAXED) != NULL ||\n"
        "            !__atomic_compare_exchange_n(&nmx_crit[k].th, &none, me, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))\n"
        "            continue;\n"
        "        if (i >= NMX_CRIT_NEAR)\n"
        "            __atomic_fetch_add(&nmx_crit_far, 1, __ATOMIC_ACQ_REL);\n"
        "        return (int)k;\n"
        "    }\n"
        "    return -1;\n"
        "}\n"
        "\n"
        "static void crit_release(unsigned k, thread_t me)\n"
        "{\n"
        "    const int far = (k + NMX_CRIT_SLOTS - crit_home(me)) % NMX_CRIT_SLOTS >= NMX_CRIT_NEAR;\n"
        "    __atomic_store_n(&nmx_crit[k].th, NULL, __ATOMIC_RELEASE);\n"
        "    if (far)\n"
        "        __atomic_fetch_sub(&nmx_crit_far, 1, __ATOMIC_ACQ_REL);\n"
        "}\n"
        "\n"
        "void nmx_critical_enter(void)\n"
        "{\n"
        "    boolean_t was = ml_set_interrupts_enabled(FALSE);\n"
        "    thread_t me = current_thread();\n"
        "    int k = crit_find(me);\n"
        "    if (k < 0) {\n"
        "        k = crit_claim(me);\n"
        "        if (k < 0)\n"
        "            panic(\"NullMoth xkpi: more than %d threads in critical sections\", NMX_CRIT_SLOTS);\n"
        "        nmx_crit[k].nest = 0;\n"
        "        nmx_crit[k].saved = was;\n"
        "        nmx_crit[k].t0 = NMX_CRIT_T0();\n"
        "    }\n"
        "    nmx_crit[k].nest++;\n"
        "}\n"
        "\n"
        "void nmx_critical_exit(void)\n"
        "{\n"
        "    (void)ml_set_interrupts_enabled(FALSE);\n"
        "    thread_t me = current_thread();\n"
        "    int k = crit_find(me);\n"
        "    if (k < 0)\n"
        "        return;   /* an exit with no entry by this thread: the interrupt state stays as the caller had it (off) */\n"
        "    if (--nmx_crit[k].nest > 0)\n"
        "        return;\n"
        "    boolean_t saved = nmx_crit[k].saved;\n"
        "    NMX_CRIT_DONE(nmx_crit[k].t0);\n"
        "    crit_release((unsigned)k, me);\n"
        "    ml_set_interrupts_enabled(saved);\n"
        "}\n"
        "\n"
        "/* the calling thread's section depth and the interrupt state its outermost entry saved (-1: none) */\n"
        "static void crit_state(int *nest, int *saved)\n"
        "{\n"
        "    boolean_t was = ml_set_interrupts_enabled(FALSE);\n"
        "    int k = crit_find(current_thread());\n"
        "    *nest = k < 0 ? 0 : nmx_crit[k].nest;\n"
        "    *saved = k < 0 ? -1 : nmx_crit[k].saved;\n"
        "    ml_set_interrupts_enabled(was);\n"
        "}\n"
        "\n"
        "/* also 1 for a pinned thread (inside spin_lock or rcu_read_lock): THREAD_CAN_SLEEP reads this */\n"
        "int nmx_in_critical(void)\n"
        "{\n"
        "    int nest, saved;\n"
        "    if (ml_at_interrupt_context())\n"
        "        return 1;\n"
        "    crit_state(&nest, &saved);\n"
        "    return nest > 0 || nmx_curthread()->td_pinned > 0;\n"
        "}\n"
        "\n"
        "/* the device-node glue reads this at system-call exit to find a section left open */\n"
        "void nmx_crit_debug(int *nest, int *saved, void **who, void **self)\n"
        "{\n"
        "    crit_state(nest, saved);\n"
        "    *who = NULL;\n"
        "    *self = (void *)nmx_critical_enter;\n"
        "}\n"
        "\n",
        "critical-section nesting without a global lock", "#1045 problem 4; NullMoth 5f151dee"),
    # E-NMX-PIN: FreeBSD's sched_pin stops migration and nothing else; the port's readers already keep their epoch
    # record by name (td_rcu_cpu) and take a per-record lock, because a thread that blocks inside a section resumes on
    # any CPU. So the pin is a per-thread count: a spinlock_t section (an xnu mutex, every Linux interrupt handler
    # here runs on a work-loop thread) and an RCU read section run with interrupts on, as on PREEMPT_RT Linux and on
    # FreeBSD. critical_enter (preempt_disable, spin mutexes, the FPU section, the epoch record work) is unchanged and
    # still turns interrupts off, so every lck_spin the port takes is still taken with interrupts off everywhere.
    Cut("E-NMX-PIN", SHIM + "bsdcompat/src/nmx_kernel.c",
        "void sched_pin(void)\n", "void sched_prio(struct thread *td, u_char prio)",
        "/* BigSurf E-NMX-PIN: the pin is a count on the calling thread's record and leaves interrupts alone (#1045).\n"
        " * Not an interrupts-off section: a spinlock_t here is an xnu mutex and an RCU reader names its epoch record in\n"
        " * td_rcu_cpu, so neither needs the CPU to itself. nmx_in_critical reports a pinned thread, so\n"
        " * THREAD_CAN_SLEEP is false inside both.\n"
        " */\n"
        "void sched_pin(void)\n"
        "{\n"
        "    nmx_curthread()->td_pinned++;\n"
        "}\n"
        "\n"
        "void sched_unpin(void)\n"
        "{\n"
        "    struct thread *td = nmx_curthread();\n"
        "    if (td->td_pinned > 0)\n"
        "        td->td_pinned--;\n"
        "}\n"
        "\n",
        "sched_pin does not disable interrupts", "#1045 problem 4; FreeBSD sched_pin(9)"),
    # E-NMX-CURTHREAD-CPU: `current` is used several times per lock and RCU operation. Each CPU remembers the record of
    # the thread it last looked up; the registry lock is taken only on a miss (a thread's first use, or after it moved
    # to another CPU).
    Edit("E-NMX-CURTHREAD-CPU", SHIM + "bsdcompat/src/nmx_kernel.c",
         "/* the record for the calling thread, created on first use; 'transient' marks one made by a system-call entry */\n",
         "/* BigSurf E-NMX-CURTHREAD-CPU: one remembered (thread, record) pair per CPU, so `current` takes nmx_thread_lock\n"
         " * only on a miss (#1045). A CPU reads and writes its own entry with interrupts off. The one write from elsewhere\n"
         " * is nmx_thread_hot_forget: the thread that is about to free its record swaps its own `th` out of every entry;\n"
         " * that thread is running there, so no CPU can be matching or storing its `th` at the same time. The thread id is\n"
         " * compared too, because an exited thread's address is reused.\n"
         " */\n"
         "static struct nmx_thread_hot { thread_t th; uint64_t xtid; struct nmx_thread_rec *rec; }\n"
         "    nmx_thread_hot[MAXCPU] __attribute__((aligned(64)));\n"
         "\n"
         "static struct nmx_thread_rec *nmx_thread_hot_get(thread_t xt, uint64_t xtid)\n"
         "{\n"
         "    struct nmx_thread_rec *r = NULL;\n"
         "    boolean_t was = ml_set_interrupts_enabled(FALSE);\n"
         "    const int cpu = cpu_number();\n"
         "    if (cpu >= 0 && cpu < mp_ncpus && cpu < MAXCPU) {\n"
         "        struct nmx_thread_hot *h = &nmx_thread_hot[cpu];\n"
         "        if (__atomic_load_n(&h->th, __ATOMIC_ACQUIRE) == xt && h->xtid == xtid)\n"
         "            r = h->rec;\n"
         "    }\n"
         "    (void)ml_set_interrupts_enabled(was);\n"
         "    return r;\n"
         "}\n"
         "\n"
         "static void nmx_thread_hot_put(thread_t xt, uint64_t xtid, struct nmx_thread_rec *r)\n"
         "{\n"
         "    boolean_t was = ml_set_interrupts_enabled(FALSE);\n"
         "    const int cpu = cpu_number();\n"
         "    if (cpu >= 0 && cpu < mp_ncpus && cpu < MAXCPU) {\n"
         "        struct nmx_thread_hot *h = &nmx_thread_hot[cpu];\n"
         "        __atomic_store_n(&h->th, NULL, __ATOMIC_RELEASE);\n"
         "        h->xtid = xtid;\n"
         "        h->rec = r;\n"
         "        __atomic_store_n(&h->th, xt, __ATOMIC_RELEASE);\n"
         "    }\n"
         "    (void)ml_set_interrupts_enabled(was);\n"
         "}\n"
         "\n"
         "/* called by the thread xt itself, before its record is unlinked and freed */\n"
         "static void nmx_thread_hot_forget(thread_t xt)\n"
         "{\n"
         "    for (int cpu = 0; cpu < mp_ncpus && cpu < MAXCPU; cpu++) {\n"
         "        thread_t mine = xt;\n"
         "        if (__atomic_load_n(&nmx_thread_hot[cpu].th, __ATOMIC_RELAXED) == xt)\n"
         "            (void)__atomic_compare_exchange_n(&nmx_thread_hot[cpu].th, &mine, NULL, 0, __ATOMIC_ACQ_REL,\n"
         "                                              __ATOMIC_RELAXED);\n"
         "    }\n"
         "}\n"
         "\n"
         "/* the record for the calling thread, created on first use; 'transient' marks one made by a system-call entry */\n",
         1, "`current` without the registry lock", "#1045 problem 4"),
    Edit("E-NMX-CURTHREAD-CPU", SHIM + "bsdcompat/src/nmx_kernel.c",
         "    *created = 0;\n"
         "    lck_spin_lock(nmx_thread_lock);\n"
         "    struct nmx_thread_rec *r = nmx_thread_find(xt, xtid);\n"
         "    lck_spin_unlock(nmx_thread_lock);\n"
         "    if (r)\n"
         "        return &r->td;\n",
         "    *created = 0;\n"
         "    /* BigSurf E-NMX-CURTHREAD-CPU: this CPU's remembered record first */\n"
         "    struct nmx_thread_rec *r = nmx_thread_hot_get(xt, xtid);\n"
         "    if (r)\n"
         "        return &r->td;\n"
         "    lck_spin_lock(nmx_thread_lock);\n"
         "    r = nmx_thread_find(xt, xtid);\n"
         "    lck_spin_unlock(nmx_thread_lock);\n"
         "    if (r) {\n"
         "        nmx_thread_hot_put(xt, xtid, r);\n"
         "        return &r->td;\n"
         "    }\n",
         1, "`current` without the registry lock", "#1045 problem 4"),
    Edit("E-NMX-CURTHREAD-CPU", SHIM + "bsdcompat/src/nmx_kernel.c",
         "    return &r->td;\n}\n\nstruct thread *nmx_curthread(void)\n",
         "    nmx_thread_hot_put(xt, xtid, r);   /* BigSurf E-NMX-CURTHREAD-CPU: the new record */\n"
         "    return &r->td;\n}\n\nstruct thread *nmx_curthread(void)\n",
         1, "`current` without the registry lock", "#1045 problem 4"),
    Edit("E-NMX-CURTHREAD-CPU", SHIM + "bsdcompat/src/nmx_kernel.c",
         "    struct nmx_thread_rec *found = NULL;\n    lck_spin_lock(nmx_thread_lock);\n",
         "    struct nmx_thread_rec *found = NULL;\n"
         "    nmx_thread_hot_forget(xt);   /* BigSurf E-NMX-CURTHREAD-CPU: no CPU keeps the record that is freed below */\n"
         "    lck_spin_lock(nmx_thread_lock);\n",
         1, "`current` without the registry lock", "#1045 problem 4"),
    # E-NMX-FIFO-PRI: LinuxKPI's sched_set_fifo reaches rtp_to_pri, which NullMoth made a record of the request. The
    # DRM vblank worker asks for it (drm_vblank_work.c drm_vblank_worker_init), so the thread that delivers every
    # vblank to IOFramebuffer ran at the priority of every other kernel thread. The request now raises the xnu thread.
    Edit("E-NMX-FIFO-PRI", SHIM + "bsdcompat/src/nmx_kernel.c",
         "int rtp_to_pri(struct rtprio *rtp, struct thread *td)\n"
         "{\n"
         "    /* Linux's sched_set_fifo: the request is recorded; xnu schedules kernel threads at kernel priority already */\n"
         "    if (td)\n"
         "        td->td_priority = (u_char)(PRI_MIN_REALTIME + (rtp ? rtp->prio : 0));\n"
         "    return 0;\n"
         "}\n",
         "/* BigSurf E-NMX-FIFO-PRI: a FIFO request raises the xnu thread (#1045). Linux's sched_set_fifo makes the DRM\n"
         " * vblank worker SCHED_FIFO at priority 50 (drm_vblank_work.c drm_vblank_worker_init), above every normal thread.\n"
         " * An xnu kernel thread has a fixed priority already, BASEPRI_KERNEL (81), the same as every other kernel thread\n"
         " * and work loop. THREAD_PRECEDENCE_POLICY adds an importance to that base (thread_policy.c\n"
         " * thread_recompute_priority, clamped to MAXPRI_KERNEL 95): +12 is BASEPRI_PREEMPT_HIGH (93), where xnu runs its\n"
         " * own high-priority thread calls (thread_call.c) and where a wake-up preempts the running thread at once\n"
         " * (sched_prim.c: priorities from BASEPRI_PREEMPT up are urgent); +11, BASEPRI_PREEMPT, for sched_set_fifo_low's\n"
         " * lowest FIFO priority. Not a time-constraint thread (97): that band is ordered by deadline against a declared\n"
         " * computation time, which a worker that runs other code's vblank callbacks cannot state, and the audio I/O\n"
         " * threads live there. Priority values: xnu-12377.121.6 osfmk/kern/sched.h.\n"
         " * Called by the thread that created the worker; thread_policy_set takes the thread's mutex and may sleep.\n"
         " */\n"
         "extern int thread_policy_set(thread_t thread, unsigned int flavor, int *policy_info, unsigned int count);\n"
         "#define NMX_THREAD_PRECEDENCE_POLICY 3  /* <mach/thread_policy.h> THREAD_PRECEDENCE_POLICY: one integer, the importance */\n"
         "#define NMX_FIFO_IMPORTANCE 12          /* BASEPRI_KERNEL 81 + 12 = BASEPRI_PREEMPT_HIGH 93 */\n"
         "static unsigned long long nmx_fifo_raised, nmx_fifo_refused;\n"
         "static int nmx_fifo_kr;\n"
         "\n"
         "/* debug.bigsurfxe_wake_path: threads raised, requests xnu refused, the last thread_policy_set result */\n"
         "void nmx_fifo_counts(unsigned long long out[3])\n"
         "{\n"
         "    out[0] = __atomic_load_n(&nmx_fifo_raised, __ATOMIC_RELAXED);\n"
         "    out[1] = __atomic_load_n(&nmx_fifo_refused, __ATOMIC_RELAXED);\n"
         "    out[2] = (unsigned long long)(unsigned int)__atomic_load_n(&nmx_fifo_kr, __ATOMIC_RELAXED);\n"
         "}\n"
         "\n"
         "int rtp_to_pri(struct rtprio *rtp, struct thread *td)\n"
         "{\n"
         "    int importance, kr;\n"
         "\n"
         "    if (!td)\n"
         "        return 0;\n"
         "    td->td_priority = (u_char)(PRI_MIN_REALTIME + (rtp ? rtp->prio : 0));\n"
         "    if (!rtp || rtp->type != RTP_PRIO_FIFO || !td->td_xnu)\n"
         "        return 0;\n"
         "    importance = rtp->prio >= RTP_PRIO_MAX ? NMX_FIFO_IMPORTANCE - 1 : NMX_FIFO_IMPORTANCE;\n"
         "    kr = thread_policy_set(td->td_xnu, NMX_THREAD_PRECEDENCE_POLICY, &importance, 1);\n"
         "    __atomic_store_n(&nmx_fifo_kr, kr, __ATOMIC_RELAXED);\n"
         "    __atomic_fetch_add(kr ? &nmx_fifo_refused : &nmx_fifo_raised, 1, __ATOMIC_RELAXED);\n"
         "    return kr ? EINVAL : 0;\n"
         "}\n",
         1, "sched_set_fifo raises the xnu thread", "#1045 problem 13; Linux drm_vblank_work.c drm_vblank_worker_init"),
    # E-LKPI-IRQWORK-HERE: LinuxKPI's irq_work is a task on system_wq's taskqueue. Linux runs an irq_work queued by an
    # interrupt handler when the handler returns; xe signals its hardware fences from one, and here its handler runs on
    # the vector's work-loop thread, so the fence was signalled two thread wake-ups later. A work queued inside a
    # handler call now runs on that thread when the handler has returned (glue/xe/bsxe_irq_work.c, called by irq_action
    # in glue/xnu/platform/bsxe_pci.cpp); queued anywhere else it takes the taskqueue as before.
    Edit("E-LKPI-IRQWORK-HERE", LKPI_INC + "irq_work.h",
         "\tirq_work_func_t func;\n};\n",
         "\tirq_work_func_t func;\n"
         "\t/* BigSurf E-LKPI-IRQWORK-HERE: glue/xe/bsxe_irq_work.c's: the next work on an interrupt thread's frame, and\n"
         "\t * Linux's PENDING and BUSY flags for a work queued there (#1045). Zero in a DEFINE_IRQ_WORK. */\n"
         "\tstruct irq_work *bsxe_next;\n"
         "\tunsigned int bsxe_state;\n"
         "};\n"
         "int bsxe_irq_work_queue(struct irq_work *work);\n"
         "void bsxe_irq_work_sync(struct irq_work *work);\n",
         1, "irq_work queued by an interrupt handler runs on the interrupt thread", "#1045 problem 11; Linux kernel/irq_work.c"),
    Edit("E-LKPI-IRQWORK-HERE", LKPI_INC + "irq_work.h",
         "\tTASK_INIT(&irqw->irq_task, 0, linux_irq_work_fn, irqw);\n\tirqw->func = func;\n",
         "\tTASK_INIT(&irqw->irq_task, 0, linux_irq_work_fn, irqw);\n\tirqw->func = func;\n"
         "\tirqw->bsxe_next = NULL;\t/* BigSurf E-LKPI-IRQWORK-HERE: on no frame */\n"
         "\tirqw->bsxe_state = 0;\n",
         1, "irq_work queued by an interrupt handler runs on the interrupt thread", "#1045 problem 11; Linux kernel/irq_work.c"),
    Edit("E-LKPI-IRQWORK-HERE", LKPI_INC + "irq_work.h",
         "\treturn (taskqueue_enqueue_flags(LKPI_IRQ_WORK_TQ, &irqw->irq_task,\n",
         "\t/* BigSurf E-LKPI-IRQWORK-HERE: inside an interrupt handler call the work stays with that thread */\n"
         "\tconst int here = bsxe_irq_work_queue(irqw);\n\n"
         "\tif (here >= 0)\n\t\treturn (here != 0);\n"
         "\treturn (taskqueue_enqueue_flags(LKPI_IRQ_WORK_TQ, &irqw->irq_task,\n",
         1, "irq_work queued by an interrupt handler runs on the interrupt thread", "#1045 problem 11; Linux kernel/irq_work.c"),
    Edit("E-LKPI-IRQWORK-HERE", LKPI_INC + "irq_work.h",
         "\ttaskqueue_drain(LKPI_IRQ_WORK_TQ, &irqw->irq_task);\n",
         "\ttaskqueue_drain(LKPI_IRQ_WORK_TQ, &irqw->irq_task);\n"
         "\tbsxe_irq_work_sync(irqw);\t/* BigSurf E-LKPI-IRQWORK-HERE: and no interrupt thread holds or runs it */\n",
         1, "irq_work queued by an interrupt handler runs on the interrupt thread", "#1045 problem 11; Linux kernel/irq_work.c"),
    # E-D2-THREC: the per-process record count beside NullMoth's own per-thread one (nmx_thread_records), so the
    # leak rule (PLAN D2 8.3) sees both grow. Counters only: K0 found that releasing a thread's record per system call
    # (nmx_thread_enter/leave) is not safe while user fences exist: the record's task_struct holds the process mm's
    # mm_users reference (linux_current.c linux_alloc_current/linux_free_current), and xe_sync.c user_fence_worker
    # writes the fence only if mmget_not_zero(ufence->mm) succeeds, after the ioctl returned (K0 audit, D2-K0).
    Edit("E-D2-THREC", SHIM + "bsdcompat/src/nmx_kernel.c",
         "static struct nmx_proc_rec *nmx_procs[NMX_PROC_BUCKETS];\n",
         "static struct nmx_proc_rec *nmx_procs[NMX_PROC_BUCKETS];\n"
         "#if BSXE_UAPI\n"
         "static volatile int nmx_proc_count;   /* BigSurf E-D2-THREC: linked records, under nmx_thread_lock */\n"
         "#endif\n",
         1, "per-process record counter (D2)", "PLAN D2 5.4, 6 row 11; NullMoth-Xe 0043/0044"),
    Edit("E-D2-THREC", SHIM + "bsdcompat/src/nmx_kernel.c",
         "            stale = (*pp)->p.p_pid;\n            *pp = (*pp)->next;\n",
         "            stale = (*pp)->p.p_pid;\n            *pp = (*pp)->next;\n"
         "#if BSXE_UAPI\n"
         "            nmx_proc_count--;   /* BigSurf E-D2-THREC: unlinked (the record itself stays allocated) */\n"
         "#endif\n",
         1, "per-process record counter (D2)", "PLAN D2 5.4"),
    Edit("E-D2-THREC", SHIM + "bsdcompat/src/nmx_kernel.c",
         "    nr->next = nmx_procs[b];\n    nmx_procs[b] = nr;\n",
         "    nr->next = nmx_procs[b];\n    nmx_procs[b] = nr;\n"
         "#if BSXE_UAPI\n"
         "    nmx_proc_count++;   /* BigSurf E-D2-THREC: linked */\n"
         "#endif\n",
         1, "per-process record counter (D2)", "PLAN D2 5.4"),
    Edit("E-D2-THREC", SHIM + "bsdcompat/src/nmx_kernel.c",
         "int nmx_thread_records(void)\n{\n    return nmx_thread_count;\n}\n",
         "int nmx_thread_records(void)\n{\n    return nmx_thread_count;\n}\n"
         "/* BigSurf E-D2-THREC: read by the service for BigSurfXeUapi (glue/include/bsxe_hooks.h) */\n"
         "#if BSXE_UAPI\n"
         "int nmx_proc_records(void)\n{\n    return nmx_proc_count;\n}\n"
         "#endif\n",
         1, "per-process record counter (D2)", "PLAN D2 5.4"),
    # ---- D2 K2: transport, uAPI limits, counters; d2 only --------------------------------------------------------
    # Same rule as K0: every added line is under #if BSXE_UAPI, the marker inside the block, so d0/d1 preprocess to
    # the vendored text. One id per file.
    # E-D2-CDEV-REF (section 5.2.2): open_find takes a reference that nmx_cdev_ioctl/read/poll drop; nmx_cdev_close
    # (which unlinks the record first, so no new reference can be taken) waits until the count is 0 before it frees
    # the record. The fd path cannot race close with a call (XNU holds a fileproc reference across it); the K3 user
    # client can (clientClose against an external method).
    Edit("E-D2-CDEV-REF", SHIM + "override/src/nmx_linux_cdev.c",
         "    struct vnode vn;                    /* the open's inode: LinuxKPI passes file->f_vnode to the driver's open */\n};\n",
         "    struct vnode vn;                    /* the open's inode: LinuxKPI passes file->f_vnode to the driver's open */\n"
         "#if BSXE_UAPI\n"
         "    int nmx_refs;                       /* BigSurf E-D2-CDEV-REF: entry points in flight on this open */\n"
         "#endif\n"
         "};\n",
         1, "open record reference for entries in flight (D2)", "PLAN D2 5.2.2, 5.4"),
    Edit("E-D2-CDEV-REF", SHIM + "override/src/nmx_linux_cdev.c",
         "            break;\n    mtx_unlock(&opens_mtx);\n    return o;\n}\n",
         "            break;\n"
         "#if BSXE_UAPI\n"
         "    if (o != NULL)   /* BigSurf E-D2-CDEV-REF: taken under opens_mtx, dropped by open_put */\n"
         "        __atomic_fetch_add(&o->nmx_refs, 1, __ATOMIC_ACQ_REL);\n"
         "#endif\n"
         "    mtx_unlock(&opens_mtx);\n    return o;\n}\n"
         "#if BSXE_UAPI\n"
         "/* BigSurf E-D2-CDEV-REF: the reference open_find took */\n"
         "static void open_put(struct nmx_open *o)\n{\n"
         "    __atomic_fetch_sub(&o->nmx_refs, 1, __ATOMIC_ACQ_REL);\n}\n"
         "#endif\n",
         1, "open record reference for entries in flight (D2)", "PLAN D2 5.2.2, 5.4"),
    Edit("E-D2-CDEV-REF", SHIM + "override/src/nmx_linux_cdev.c",
         "    if (o == NULL)\n        return EBADF;\n\n    struct nmx_open *prev = enter(o);\n    umap_release_all(o);\n",
         "    if (o == NULL)\n        return EBADF;\n\n"
         "#if BSXE_UAPI\n"
         "    /* BigSurf E-D2-CDEV-REF: unlinked above, so only entries already in flight hold it; wait for them.\n"
         "     * A wait that happens is the close's in-flight-wait phase (debug.bigsurfxe_slow_close,\n"
         "     * glue/include/bsxe_hooks.h bsxe_close_span); a record with no entry in flight reads no clock. */\n"
         "    if (__atomic_load_n(&o->nmx_refs, __ATOMIC_ACQUIRE) != 0) {\n"
         "        unsigned long long bsxe_close_t0(void);\n"
         "        void bsxe_close_span(int phase, unsigned long long t0);\n"
         "        const unsigned long long bsxe_c0 = bsxe_close_t0();\n"
         "        while (__atomic_load_n(&o->nmx_refs, __ATOMIC_ACQUIRE) != 0)\n"
         "            pause(\"nmxcls\", 1);\n"
         "        bsxe_close_span(0 /* BSXE_CLOSE_INFLIGHT_WAIT */, bsxe_c0);\n"
         "    }\n"
         "#endif\n"
         "    struct nmx_open *prev = enter(o);\n    umap_release_all(o);\n",
         1, "open record reference for entries in flight (D2)", "PLAN D2 5.2.2, 5.4"),
    Edit("E-D2-CDEV-REF", SHIM + "override/src/nmx_linux_cdev.c",
         "        err = sw->d_ioctl ? sw->d_ioctl(o->cdev, cmd, data, fflag, curthread) : ENOTTY;\n    }\n"
         "    leave(prev);\n    return err;\n}\n",
         "        err = sw->d_ioctl ? sw->d_ioctl(o->cdev, cmd, data, fflag, curthread) : ENOTTY;\n    }\n"
         "    leave(prev);\n"
         "#if BSXE_UAPI\n"
         "    open_put(o);   /* BigSurf E-D2-CDEV-REF: drop the open_find reference */\n"
         "#endif\n"
         "    return err;\n}\n",
         1, "open record reference for entries in flight (D2)", "PLAN D2 5.2.2, 5.4"),
    Edit("E-D2-CDEV-REF", SHIM + "override/src/nmx_linux_cdev.c",
         "    if (o->fp->f_ops == NULL || o->fp->f_ops->fo_read == NULL)\n        return ENODEV;\n",
         "#if BSXE_UAPI\n"
         "    if (o->fp->f_ops == NULL || o->fp->f_ops->fo_read == NULL) {\n"
         "        open_put(o);   /* BigSurf E-D2-CDEV-REF: drop the open_find reference */\n"
         "        return ENODEV;\n"
         "    }\n"
         "#else\n"
         "    if (o->fp->f_ops == NULL || o->fp->f_ops->fo_read == NULL)\n        return ENODEV;\n"
         "#endif\n",
         1, "open record reference for entries in flight (D2)", "PLAN D2 5.2.2, 5.4"),
    Edit("E-D2-CDEV-REF", SHIM + "override/src/nmx_linux_cdev.c",
         "    leave(prev);\n    *done = len - (size_t)uio.uio_resid;\n    return err;\n}\n",
         "    leave(prev);\n"
         "#if BSXE_UAPI\n"
         "    open_put(o);   /* BigSurf E-D2-CDEV-REF: drop the open_find reference */\n"
         "#endif\n"
         "    *done = len - (size_t)uio.uio_resid;\n    return err;\n}\n",
         1, "open record reference for entries in flight (D2)", "PLAN D2 5.2.2, 5.4"),
    Edit("E-D2-CDEV-REF", SHIM + "override/src/nmx_linux_cdev.c",
         "    if (o == NULL || o->fp->f_ops == NULL || o->fp->f_ops->fo_poll == NULL)\n        return 0;\n"
         "    struct nmx_open *prev = enter(o);\n    int r = o->fp->f_ops->fo_poll(o->fp, events, NULL, curthread);\n"
         "    leave(prev);\n    return r;\n}\n",
         "#if BSXE_UAPI\n"
         "    if (o == NULL)\n        return 0;\n"
         "    if (o->fp->f_ops == NULL || o->fp->f_ops->fo_poll == NULL) {\n"
         "        open_put(o);   /* BigSurf E-D2-CDEV-REF: drop the open_find reference */\n"
         "        return 0;\n"
         "    }\n"
         "#else\n"
         "    if (o == NULL || o->fp->f_ops == NULL || o->fp->f_ops->fo_poll == NULL)\n        return 0;\n"
         "#endif\n"
         "    struct nmx_open *prev = enter(o);\n    int r = o->fp->f_ops->fo_poll(o->fp, events, NULL, curthread);\n"
         "    leave(prev);\n"
         "#if BSXE_UAPI\n"
         "    open_put(o);   /* BigSurf E-D2-CDEV-REF: drop the open_find reference */\n"
         "#endif\n"
         "    return r;\n}\n",
         1, "open record reference for entries in flight (D2)", "PLAN D2 5.2.2, 5.4"),
    Edit("E-475-MMAP-PLACE", SHIM + "override/src/nmx_drm_os.c",
         "    if (on)\n        ttm_bo_pin(bo);",
         "    if (on) {\n"
         "#if BSXE_UAPI\n"
         "        extern int bsxe_mmap_validate_placement(struct ttm_buffer_object *);\n"
         "        /* BigSurf E-475-MMAP-PLACE: an XNU user mapping cannot refault a BO moved by VM_BIND. */\n"
         "        r = bsxe_mmap_validate_placement(bo);\n"
         "        if (r) {\n            ttm_bo_unreserve(bo);\n            return r;\n        }\n"
         "#endif\n"
         "        ttm_bo_pin(bo);\n    }",
         1, "validate xe placement before a CPU mapping pins its pages", "#475; Linux xe_bo_validate"),
    # E-D4A-FENCE (#100 D4a item 3): the node answers
    # BSXE_DRM_IOCTL_SURFACE_WRITE_FENCE with glue/xnu/uapi/bsxe_surface_fence.c (d2 only, like that unit).
    Edit("E-D4A-FENCE", SHIM + "override/src/nmx_drm_os.c",
         "#include \"nmx_drm_uapi.h\"\n",
         "#include \"nmx_drm_uapi.h\"\n"
         "#if BSXE_UAPI\n"
         "#include \"../../../../glue/include/bsxe_surface_fence.h\"\t/* BigSurf E-D4A-FENCE: the table ioctl */\n"
         "#endif\n",
         1, "per-surface write fence ioctl (D4a)", "PLAN-fence-v2 stage 1"),
    Edit("E-D4A-FENCE", SHIM + "override/src/nmx_drm_os.c",
         "\tif (cmd != DRM_IOCTL_GET_PCIINFO && cmd != NMX_DRM_IOCTL_SYSFS_GET && cmd != NMX_DRM_IOCTL_SYSFS_PUT)\n",
         "#if BSXE_UAPI\n"
         "\tif (cmd == BSXE_DRM_IOCTL_SURFACE_WRITE_FENCE)\t/* BigSurf E-D4A-FENCE: glue/xnu/uapi/bsxe_surface_fence.c */\n"
         "\t\treturn bsxe_surface_fence_set(filp->private_data, data);\n"
         "#endif\n"
         "\tif (cmd != DRM_IOCTL_GET_PCIINFO && cmd != NMX_DRM_IOCTL_SYSFS_GET && cmd != NMX_DRM_IOCTL_SYSFS_PUT)\n",
         1, "per-surface write fence ioctl (D4a)", "PLAN-fence-v2 stage 1"),
    # E-731-CRUMB (#731): the node answers BSXE_DRM_IOCTL_TDR_CRUMB, a process naming its job-timeout breadcrumb,
    # with glue/xe/bsxe_tdr_capture.c (d2 only, like E-D4A-FENCE; anchored apart from that edit's text).
    Edit("E-731-CRUMB", SHIM + "override/src/nmx_drm_os.c",
         "#include \"nmx_vma.h\"\n",
         "#include \"nmx_vma.h\"\n"
         "#if BSXE_UAPI\n"
         "#include \"../../../../glue/include/bsxe_tdr_crumb.h\"\t/* BigSurf E-731-CRUMB: the table ioctl */\n"
         "#endif\n",
         1, "job-timeout breadcrumb ioctl (#731)", "#731"),
    Edit("E-731-CRUMB", SHIM + "override/src/nmx_drm_os.c",
         "\tstruct pci_dev *pdev;\n\n",
         "\tstruct pci_dev *pdev;\n\n"
         "#if BSXE_UAPI\n"
         "\tif (cmd == BSXE_DRM_IOCTL_TDR_CRUMB)\t/* BigSurf E-731-CRUMB: glue/xe/bsxe_tdr_capture.c */\n"
         "\t\treturn bsxe_tdr_crumb_register(filp->private_data, data);\n"
         "#endif\n",
         1, "job-timeout breadcrumb ioctl (#731)", "#731"),
    # E-1050-BUSY (#1050): GPU busy time for macOS's registry readers (glue/xnu/uapi/bsxe_clients.c, d2 only). The
    # node answers the kernel-only BSXE_DRM_IOCTL_CLIENT_BUSY for one open's own file. The unknown-command return
    # becomes a block that tries this command first: the lines above it are E-D4A-FENCE's and E-731-CRUMB's anchors.
    Edit("E-1050-BUSY", SHIM + "override/src/nmx_drm_os.c",
         "#include <drm_os_freebsd.h>\n",
         "#include <drm_os_freebsd.h>\n"
         "#if BSXE_UAPI\n"
         "#include \"../../../../glue/include/bsxe_busy.h\"\t/* BigSurf E-1050-BUSY: the busy-time ioctl */\n"
         "#endif\n",
         1, "per-file GPU busy time (#1050)", "#1050"),
    Edit("E-1050-BUSY", SHIM + "override/src/nmx_drm_os.c",
         "\t\treturn -1;\n\tdf = filp != NULL ? filp->private_data : NULL;\n",
         "\t{\n"
         "#if BSXE_UAPI\n"
         "\t\tif (cmd == BSXE_DRM_IOCTL_CLIENT_BUSY)\t/* BigSurf E-1050-BUSY: glue/xnu/uapi/bsxe_clients.c */\n"
         "\t\t\treturn bsxe_client_busy(filp->private_data, data);\n"
         "#endif\n"
         "\t\treturn -1;\n"
         "\t}\n"
         "\tdf = filp != NULL ? filp->private_data : NULL;\n",
         1, "per-file GPU busy time (#1050)", "#1050"),
    # E-SANDBOX-BOOTARGS (#123 options in sandboxed processes): the node answers BSXE_DRM_IOCTL_BOOT_ARGS, a copy of
    # the boot-args for a process whose sandbox denies the kern.bootargs sysctl (glue/include/bsxe_boot_args.h,
    # glue/xnu/uapi/bsxe_uapi.cpp; d2 only). Each anchor is a whole E-731-CRUMB insertion, kept intact before the
    # new lines, so that edit's own text still checks.
    Edit("E-SANDBOX-BOOTARGS", SHIM + "override/src/nmx_drm_os.c",
         "#if BSXE_UAPI\n"
         "#include \"../../../../glue/include/bsxe_tdr_crumb.h\"\t/* BigSurf E-731-CRUMB: the table ioctl */\n"
         "#endif\n",
         "#if BSXE_UAPI\n"
         "#include \"../../../../glue/include/bsxe_tdr_crumb.h\"\t/* BigSurf E-731-CRUMB: the table ioctl */\n"
         "#endif\n"
         "#if BSXE_UAPI\n"
         "#include \"../../../../glue/include/bsxe_boot_args.h\"\t/* BigSurf E-SANDBOX-BOOTARGS: the boot-args ioctl */\n"
         "#endif\n",
         1, "boot-args for processes denied kern.bootargs", "#123"),
    Edit("E-SANDBOX-BOOTARGS", SHIM + "override/src/nmx_drm_os.c",
         "#if BSXE_UAPI\n"
         "\tif (cmd == BSXE_DRM_IOCTL_TDR_CRUMB)\t/* BigSurf E-731-CRUMB: glue/xe/bsxe_tdr_capture.c */\n"
         "\t\treturn bsxe_tdr_crumb_register(filp->private_data, data);\n"
         "#endif\n",
         "#if BSXE_UAPI\n"
         "\tif (cmd == BSXE_DRM_IOCTL_TDR_CRUMB)\t/* BigSurf E-731-CRUMB: glue/xe/bsxe_tdr_capture.c */\n"
         "\t\treturn bsxe_tdr_crumb_register(filp->private_data, data);\n"
         "#endif\n"
         "#if BSXE_UAPI\n"
         "\tif (cmd == BSXE_DRM_IOCTL_BOOT_ARGS)\t/* BigSurf E-SANDBOX-BOOTARGS: glue/xnu/uapi/bsxe_uapi.cpp */\n"
         "\t\treturn bsxe_boot_args_query(data);\n"
         "#endif\n",
         1, "boot-args for processes denied kern.bootargs", "#123"),
    # E-1050-GONE (#1050): xe_file_destroy hands the file's final run ticks to the device's busy sum
    # (bsxe_clients.c bsxe_clients_file_gone) before the file is freed, so the sum does not fall when a client exits.
    Edit("E-1050-GONE", XE + "xe_device.c",
         "\txe_drm_client_put(xef->client);\n\tkfree(xef->process_name);\n",
         "\tBSXE_D2_ONLY(bsxe_clients_file_gone(xef);) /* BigSurf E-1050-GONE: the device's busy sum keeps a closed"
         " file's run ticks */\n"
         "\txe_drm_client_put(xef->client);\n\tkfree(xef->process_name);\n",
         1, "device GPU busy sum keeps closed files (#1050)", "#1050"),
    # E-CLOSE-PHASE-VM, E-CLOSE-PHASE-GEM (#1044): where a DRM file close spends its time, for
    # debug.bigsurfxe_slow_close (glue/core/UapiClose.hpp, glue/xnu/uapi/bsxe_devfs.cpp). A close has no time limit
    # here, as drm_release has none on Linux, so a slow one is measured instead of stopped. One clock pair per close
    # around each phase: xe_file_close's xe_vm_close_and_put loop, and drm_file_free's drm_gem_release. The other
    # two phases are timed inside existing edits: the wait for entries in flight (E-D2-CDEV-REF) and the userptr
    # wait for the VM's jobs (E-NMX-USERPTR-QUIESCE), which runs inside the VM close and is part of its time.
    # bsxe_close_t0 answers 0 without a clock read on a thread that is not closing a file (drm_file_free also runs
    # for a failed open), and bsxe_close_span ignores a t0 of 0. Linux has no counterpart in the driver: a slow
    # release there is found with the function tracer, which a kext on XNU does not have.
    Edit("E-CLOSE-PHASE-VM", XE + "xe_device.c",
         "\tstruct xe_exec_queue *q;\n\tunsigned long idx;\n\n\txe_pm_runtime_get(xe);\n\n\t/*\n"
         "\t * No need for exec_queue.lock here",
         "\tstruct xe_exec_queue *q;\n\tunsigned long idx;\n"
         "\tBSXE_D2_ONLY(unsigned long long bsxe_c0;) /* BigSurf E-CLOSE-PHASE-VM: start of the VM close span */\n\n"
         "\txe_pm_runtime_get(xe);\n\n\t/*\n"
         "\t * No need for exec_queue.lock here",
         1, "close phase timing: VM close", "#1044"),
    Edit("E-CLOSE-PHASE-VM", XE + "xe_device.c",
         "\txa_for_each(&xef->vm.xa, idx, vm)\n\t\txe_vm_close_and_put(vm);\n",
         "\t/* BigSurf E-CLOSE-PHASE-VM: every VM of the file, one span (debug.bigsurfxe_slow_close vm-close-ms) */\n"
         "\tBSXE_D2_ONLY(bsxe_c0 = bsxe_close_t0();)\n"
         "\txa_for_each(&xef->vm.xa, idx, vm)\n\t\txe_vm_close_and_put(vm);\n"
         "\tBSXE_D2_ONLY(bsxe_close_span(BSXE_CLOSE_VM, bsxe_c0);)\n",
         1, "close phase timing: VM close", "#1044"),
    Edit("E-CLOSE-PHASE-GEM", DRM + "drm_file.c",
         "void drm_file_free(struct drm_file *file)\n{\n\tstruct drm_device *dev;\n",
         "#if BSXE_UAPI\n"
         "/* BigSurf E-CLOSE-PHASE-GEM: glue/include/bsxe_hooks.h (this file does not include it) */\n"
         "unsigned long long bsxe_close_t0(void);\n"
         "void bsxe_close_span(int phase, unsigned long long t0);\n"
         "#endif\n"
         "void drm_file_free(struct drm_file *file)\n{\n\tstruct drm_device *dev;\n"
         "#if BSXE_UAPI\n"
         "\tunsigned long long bsxe_c0;\n"
         "#endif\n",
         1, "close phase timing: GEM release", "#1044"),
    Edit("E-CLOSE-PHASE-GEM", DRM + "drm_file.c",
         "\tif (drm_core_check_feature(dev, DRIVER_GEM))\n\t\tdrm_gem_release(dev, file);\n\n"
         "\tif (drm_is_primary_client(file))\n",
         "#if BSXE_UAPI\n"
         "\t/* BigSurf E-CLOSE-PHASE-GEM: the file's remaining handles, one span (gem-release-ms) */\n"
         "\tbsxe_c0 = bsxe_close_t0();\n"
         "#endif\n"
         "\tif (drm_core_check_feature(dev, DRIVER_GEM))\n\t\tdrm_gem_release(dev, file);\n"
         "#if BSXE_UAPI\n"
         "\tbsxe_close_span(3 /* BSXE_CLOSE_GEM */, bsxe_c0);\n"
         "#endif\n\n"
         "\tif (drm_is_primary_client(file))\n",
         1, "close phase timing: GEM release", "#1044"),
    # E-D2-NODEMODE (OD6): renderD* 0660 root:admin (gid 80) instead of NullMoth's 0666; card* stays 0600 root:wheel.
    # The d2 transport (glue/xnu/uapi/bsxe_devfs.cpp nodePolicy) applies the same table to whatever it is asked.
    Edit("E-D2-NODEMODE", SHIM + "override/src/nmx_drm_os.c",
         "\t\tmajor = DRM_MAJOR, dir = \"dri\", mode = 0666;\n",
         "#if BSXE_UAPI\n"
         "\t\tmajor = DRM_MAJOR, dir = \"dri\", mode = 0660;\t/* BigSurf E-D2-NODEMODE: OD6, group admin */\n"
         "#else\n"
         "\t\tmajor = DRM_MAJOR, dir = \"dri\", mode = 0666;\n"
         "#endif\n",
         1, "OD6 node modes (D2)", "PLAN D2 OD6, 5.4"),
    Edit("E-D2-NODEMODE", SHIM + "override/src/nmx_drm_os.c",
         "\targs.mda_gid = GID_WHEEL;\n",
         "#if BSXE_UAPI\n"
         "\t/* BigSurf E-D2-NODEMODE: OD6, the render node's group is admin (80), the primary node's wheel */\n"
         "\targs.mda_gid = minor->type == DRM_MINOR_RENDER ? 80 : GID_WHEEL;\n"
         "#else\n"
         "\targs.mda_gid = GID_WHEEL;\n"
         "#endif\n",
         1, "OD6 node modes (D2)", "PLAN D2 OD6, 5.4"),
    # E-D2-PAGEOWN (section 5.2.2 page guard, #36): a lookup-only "is this a page of the NullMoth pool" for the d2
    # nmx_xnu_map_user. PHYS_TO_VM_PAGE (nmx_phys_to_page) cannot answer it: on a miss it creates a fictitious
    # record, so asking would allocate for every foreign page.
    Edit("E-D2-PAGEOWN", SHIM + "bsdcompat/src/nmx_page.c",
         "vm_page_t nmx_phys_to_page(vm_paddr_t pa)\n"
         "{\n",
         "#if BSXE_UAPI\n"
         "/* BigSurf E-D2-PAGEOWN: 1 when pa is a registered page of the pool (chunk or run), not a fictitious record */\n"
         "int bsxe_page_owned(unsigned long long pa);\n"
         "int bsxe_page_owned(unsigned long long pa)\n"
         "{\n"
         "    unsigned s = reg_lock((vm_paddr_t)pa >> PAGE_SHIFT);\n"
         "    struct vm_page *m = reg_find_locked((vm_paddr_t)pa >> PAGE_SHIFT);\n"
         "    int owned = m != NULL && (m->flags & PG_FICTITIOUS) == 0;\n"
         "    reg_unlock(s);\n"
         "    return owned;\n"
         "}\n"
         "\n"
         "#endif\n"
         "vm_page_t nmx_phys_to_page(vm_paddr_t pa)\n"
         "{\n",
         1, "page-guard ownership lookup (D2)", "PLAN D2 5.2.2; issue #36"),
    # OD9 refused MAP_USERPTR in D2 (E-D2-USERPTR). D3 WindowServer imports host memory through ANV
    # (VK_EXT_external_memory_host -> MAP_USERPTR), so xe's own userptr path is left as it is: the pages are wired on
    # the binding thread (vm_bind -> new_vma -> xe_vma_userptr_pin_pages, current task) by nmx_xe_hmm.c and held until
    # xe_vma_destroy_late frees the sg table; no notifier fires, so no worker ever repins (E-NMX-FICTITIOUS).
    # E-D2-BINDFLAGS (section 5.4 as amended by the coordinator after B2, 2026-11-04): ANV sets DUMPABLE on its capture
    # BOs and uses UNMAP_ALL, so every 6.14 flag (READONLY, IMMEDIATE, NULL, DUMPABLE) and the MAP, UNMAP and
    # UNMAP_ALL ops stay as xe has them; only PREFETCH (a VRAM migration hint; LNL has no VRAM and no page-fault
    # servicing in D2) is refused. Unknown flags keep xe's own -EINVAL.
    Edit("E-D2-BINDFLAGS", XE + "xe_vm.c",
         "\t\tif (XE_IOCTL_DBG(xe, pat_index >= xe->pat.n_entries)) {\n",
         "\t\tBSXE_D2_ONLY(if (XE_IOCTL_DBG(xe, op == DRM_XE_VM_BIND_OP_PREFETCH)) { err = -EOPNOTSUPP;"
         " goto free_bind_ops; }) /* BigSurf E-D2-BINDFLAGS: MAP/UNMAP/UNMAP_ALL with any 6.14 flag; PREFETCH refused in D2 */"
         " if (XE_IOCTL_DBG(xe, pat_index >= xe->pat.n_entries)) {\n",
         1, "bind ops limited to MAP/UNMAP/UNMAP_ALL (D2)", "PLAN D2 5.4; coordinator B2 amendment"),
    # E-D2-VMFLAGS: no page-fault servicing on LNL in D2, so a fault-mode VM is refused before xe's own checks.
    Edit("E-D2-VMFLAGS", XE + "xe_vm.c",
         "\tif (XE_IOCTL_DBG(xe, args->flags & DRM_XE_VM_CREATE_FLAG_FAULT_MODE &&\n\t\t\t !xe->info.has_usm))\n",
         "\tBSXE_D2_ONLY(if (XE_IOCTL_DBG(xe, args->flags & DRM_XE_VM_CREATE_FLAG_FAULT_MODE)) return -EOPNOTSUPP;)"
         " /* BigSurf E-D2-VMFLAGS: no fault-mode VMs in D2 (no page-fault servicing) */"
         " if (XE_IOCTL_DBG(xe, args->flags & DRM_XE_VM_CREATE_FLAG_FAULT_MODE &&\n\t\t\t !xe->info.has_usm))\n",
         1, "no fault-mode VMs (D2)", "PLAN D2 5.4"),
    # E-D2-CNT-* (section 5.2.7): object counters for BigSurfXeUapi, glue/xnu/uapi/bsxe_uapi.cpp. Counted where the
    # object is allocated and where it is freed, so every error path that frees it is balanced.
    Edit("E-D2-CNT-VM", XE + "xe_vm.c",
         "\tvm = kzalloc(sizeof(*vm), GFP_KERNEL);\n\tif (!vm)\n\t\treturn ERR_PTR(-ENOMEM);\n\n\tvm->xe = xe;\n",
         "\tvm = kzalloc(sizeof(*vm), GFP_KERNEL);\n\tif (!vm)\n\t\treturn ERR_PTR(-ENOMEM);\n\n"
         "\tvm->xe = xe; BSXE_D2_ONLY(bsxe_cnt_vm(1);) /* BigSurf E-D2-CNT-VM: vm-live */\n",
         1, "vm-live counter (D2)", "PLAN D2 5.2.7"),
    Edit("E-D2-CNT-VM", XE + "xe_vm.c",
         "\tttm_lru_bulk_move_fini(&xe->ttm, &vm->lru_bulk_move);\n\tkfree(vm);\n",
         "\tttm_lru_bulk_move_fini(&xe->ttm, &vm->lru_bulk_move);\n"
         "\tBSXE_D2_ONLY(bsxe_cnt_vm(-1);) /* BigSurf E-D2-CNT-VM: vm-live */ kfree(vm);\n",
         1, "vm-live counter (D2)", "PLAN D2 5.2.7"),
    Edit("E-D2-CNT-VM", XE + "xe_vm.c",
         "\tif (vm->xef)\n\t\txe_file_put(vm->xef);\n\n\tkfree(vm);\n",
         "\tif (vm->xef)\n\t\txe_file_put(vm->xef);\n\n"
         "\tBSXE_D2_ONLY(bsxe_cnt_vm(-1);) /* BigSurf E-D2-CNT-VM: vm-live */ kfree(vm);\n",
         1, "vm-live counter (D2)", "PLAN D2 5.2.7"),
    Edit("E-D2-CNT-BO", XE + "xe_bo.c",
         "\tbo->ccs_cleared = false;\n\tbo->tile = tile;\n\tbo->size = size;\n",
         "\tbo->ccs_cleared = false;\n\tbo->tile = tile;\n"
         "\tbo->size = size; BSXE_D2_ONLY(bsxe_cnt_bo(1, size);)"
         " /* BigSurf E-D2-CNT-BO: bo-live/bo-bytes-live; every path from here frees through xe_ttm_bo_destroy */\n",
         1, "bo-live counters (D2)", "PLAN D2 5.2.7"),
    Edit("E-D2-CNT-BO", XE + "xe_bo.c",
         "\tmutex_unlock(&xe->mem_access.vram_userfault.lock);\n\n\tkfree(bo);\n}\n",
         "\tmutex_unlock(&xe->mem_access.vram_userfault.lock);\n\n"
         "\tBSXE_D2_ONLY(bsxe_cnt_bo(-1, bo->size);) /* BigSurf E-D2-CNT-BO: bo-live/bo-bytes-live */ kfree(bo);\n}\n",
         1, "bo-live counters (D2)", "PLAN D2 5.2.7"),
    Edit("E-D2-CNT-EXECQ", XE + "xe_exec_queue.c",
         "\tq = kzalloc(struct_size(q, lrc, width), GFP_KERNEL);\n\tif (!q)\n\t\treturn ERR_PTR(-ENOMEM);\n",
         "\tq = kzalloc(struct_size(q, lrc, width), GFP_KERNEL);\n\tif (!q)\n"
         "\t\treturn ERR_PTR(-ENOMEM); BSXE_D2_ONLY(bsxe_cnt_execq(1);)"
         " /* BigSurf E-D2-CNT-EXECQ: execq-live; every free is __xe_exec_queue_free */\n",
         1, "execq-live counter (D2)", "PLAN D2 5.2.7"),
    Edit("E-D2-CNT-EXECQ", XE + "xe_exec_queue.c",
         "\tif (q->xef)\n\t\txe_file_put(q->xef);\n\n\tkfree(q);\n",
         "\tif (q->xef)\n\t\txe_file_put(q->xef);\n\n"
         "\tBSXE_D2_ONLY(bsxe_cnt_execq(-1);) /* BigSurf E-D2-CNT-EXECQ: execq-live */ kfree(q);\n",
         1, "execq-live counter (D2)", "PLAN D2 5.2.7"),
    Edit("E-D2-CNT-DEV", XE + "xe_device.c",
         "\tfile->driver_priv = xef;\n\tkref_init(&xef->refcount);\n",
         "\tfile->driver_priv = xef;\n"
         "\tkref_init(&xef->refcount); BSXE_D2_ONLY(bsxe_cnt_xe_file(1);)"
         " /* BigSurf E-D2-CNT-DEV: xe-files-live; freed only by xe_file_destroy */\n",
         1, "xe-files-live and wedged counters (D2)", "PLAN D2 5.2.7"),
    Edit("E-D2-CNT-DEV", XE + "xe_device.c",
         "\tkfree(xef->process_name);\n\tkfree(xef);\n",
         "\tkfree(xef->process_name);\n"
         "\tBSXE_D2_ONLY(bsxe_cnt_xe_file(-1);) /* BigSurf E-D2-CNT-DEV: xe-files-live */ kfree(xef);\n",
         1, "xe-files-live and wedged counters (D2)", "PLAN D2 5.2.7"),
    Edit("E-D2-CNT-DEV", XE + "xe_device.c",
         "\tif (!atomic_xchg(&xe->wedged.flag, 1)) {\n\t\txe->needs_flr_on_fini = true;\n",
         "\tif (!atomic_xchg(&xe->wedged.flag, 1)) {\n"
         "\t\tBSXE_D2_ONLY(bsxe_cnt_wedged();) /* BigSurf E-D2-CNT-DEV: wedged (the first declaration only) */"
         " xe->needs_flr_on_fini = true;\n",
         1, "xe-files-live and wedged counters (D2)", "PLAN D2 5.2.7"),
    Edit("E-D2-CNT-JOB", XE + "xe_sched_job.c",
         "\txe_sched_job_get(job);\n\ttrace_xe_sched_job_exec(job);\n",
         "\txe_sched_job_get(job); BSXE_D2_ONLY(bsxe_cnt_job_submitted();) /* BigSurf E-D2-CNT-JOB: jobs-submitted */\n"
         "\ttrace_xe_sched_job_exec(job);\n",
         1, "jobs-submitted counter (D2)", "PLAN D2 5.2.7"),
    Edit("E-D2-CNT-GUC", XE + "xe_guc_submit.c",
         "\ttrace_xe_sched_job_free(job);\n\txe_sched_job_put(job);\n",
         "\ttrace_xe_sched_job_free(job); BSXE_D2_ONLY(bsxe_cnt_job_done();)"
         " /* BigSurf E-D2-CNT-GUC: jobs-done (drm_sched freed a finished job) */\n"
         "\txe_sched_job_put(job);\n",
         1, "jobs-done and job-timeouts counters (D2)", "PLAN D2 5.2.7"),
    Edit("E-D2-CNT-GUC", XE + "xe_guc_submit.c",
         "\tint i = 0;\n\tbool wedged, skip_timeout_check;\n",
         "\tint i = 0;\n\tbool wedged, skip_timeout_check; BSXE_D2_ONLY(bsxe_cnt_job_timeout();)"
         " /* BigSurf E-D2-CNT-GUC: job-timeouts (every TDR invocation) */\n",
         1, "jobs-done and job-timeouts counters (D2)", "PLAN D2 5.2.7"),
    Edit("E-D2-CNT-GT", XE + "xe_gt.c",
         "static int gt_reset(struct xe_gt *gt)\n{\n\tunsigned int fw_ref;\n\tint err;\n",
         "static int gt_reset(struct xe_gt *gt)\n{\n\tunsigned int fw_ref;\n"
         "\tint err; BSXE_D2_ONLY(bsxe_cnt_gt_reset();)"
         " /* BigSurf E-D2-CNT-GT: gt-resets, one per gt_reset run */\n",
         1, "gt-resets counter (D2)", "PLAN D2 OD4, 5.2.7"),
    Edit("E-D2-CNT-RESET", XE + "xe_guc_submit.c",
         "\ttrace_xe_exec_queue_reset(q);\n\n\t/*\n\t * A banned engine is a NOP at this point",
         "\ttrace_xe_exec_queue_reset(q); BSXE_D2_ONLY(bsxe_cnt_engine_reset();)"
         " /* BigSurf E-D2-CNT-RESET: GuC context-reset notification */\n\n\t/*\n\t * A banned engine is a NOP at this point",
         1, "GuC engine-reset outcome counters", "#779; Linux xe_guc_exec_queue_reset_handler"),
    Edit("E-D2-CNT-RESET", XE + "xe_guc_submit.c",
         "\t/* Unexpected failure of a hardware feature, log an actual error */\n"
         "\txe_gt_err(gt, \"GuC engine reset request failed on %d:%d because 0x%08X\",",
         "\t/* Unexpected failure of a hardware feature, log an actual error */\n"
         "\tBSXE_D2_ONLY(bsxe_cnt_engine_reset_failure();)"
         " /* BigSurf E-D2-CNT-RESET: GuC engine-reset failure notification */\n"
         "\txe_gt_err(gt, \"GuC engine reset request failed on %d:%d because 0x%08X\",",
         1, "GuC engine-reset outcome counters", "#779; Linux xe_guc_exec_queue_reset_failure_handler"),
    Edit("E-D2-CNT-GT-FAIL", XE + "xe_gt.c",
         "err_fail:\n\txe_gt_err(gt, \"reset failed (%pe)\\n\", ERR_PTR(err));\n",
         "err_fail:\n\tBSXE_D2_ONLY(bsxe_cnt_gt_reset_failure();)"
         " /* BigSurf E-D2-CNT-GT-FAIL: GT reset reached its failure policy */\n"
         "\txe_gt_err(gt, \"reset failed (%pe)\\n\", ERR_PTR(err));\n",
         1, "GT-reset failure counter", "#779; Linux gt_reset err_fail"),
    # E-D2-TDR (#100): one ring line per TDR invocation with the job's seqnos, the engine's
    # ring registers, the CT's state and the display's DC state (glue/xe/bsxe_tdr.c), before xe decides between
    # re-arm, ban, GT reset and wedge. On the anchor's own line (BSXE_D2_ONLY), so d1's __LINE__ values do not move.
    Edit("E-D2-TDR", XE + "xe_guc_submit.c",
         "\t/* Kill the run_job entry point */\n\txe_sched_submission_stop(sched);\n",
         "\t/* Kill the run_job entry point */\n\txe_sched_submission_stop(sched); BSXE_D2_ONLY(bsxe_tdr_report(q, job);)"
         " /* BigSurf E-D2-TDR: the timed-out job's state on the ring (glue/xe/bsxe_tdr.c) */\n",
         1, "TDR state line (D2)", "#100 wedged/TDR state line"),
    # #105 N4: the TDR's decision as a second line naming the owner (glue/xe/bsxe_tdr.c bsxe_tdr_verdict), each on
    # the decision's own anchor line. The state line above stays where it is: its registers must be read before
    # xe disables scheduling, and the decision comes after up to two 5 s waits.
    Edit("E-D2-TDR", XE + "xe_guc_submit.c",
         "\t\tclear_exec_queue_check_timeout(q);\n\t\tgoto sched_enable;\n",
         "\t\tclear_exec_queue_check_timeout(q); BSXE_D2_ONLY(bsxe_tdr_verdict(q, \"rearm\", 0);)"
         " /* BigSurf E-D2-TDR: decision */\n\t\tgoto sched_enable;\n",
         1, "TDR state line (D2)", "#105 N4"),
    Edit("E-D2-TDR", XE + "xe_guc_submit.c",
         "\t\t\tset_exec_queue_banned(q);\n\t\t\txe_gt_reset_async(q->gt);\n\t\t\txe_sched_tdr_queue_imm(sched);\n",
         "\t\t\tset_exec_queue_banned(q); BSXE_D2_ONLY(bsxe_tdr_verdict(q, \"ban-gt-reset\", 1);)"
         " /* BigSurf E-D2-TDR: decision */\n\t\t\txe_gt_reset_async(q->gt);\n\t\t\txe_sched_tdr_queue_imm(sched);\n",
         1, "TDR state line (D2)", "#105 N4"),
    Edit("E-D2-TDR", XE + "xe_guc_submit.c",
         "\t\t\tclear_exec_queue_check_timeout(q);\n\t\t\txe_gt_reset_async(q->gt);\n\t\t\tgoto rearm;\n",
         "\t\t\tclear_exec_queue_check_timeout(q); BSXE_D2_ONLY(bsxe_tdr_verdict(q, \"gt-reset\", 0);)"
         " /* BigSurf E-D2-TDR: decision */\n\t\t\txe_gt_reset_async(q->gt);\n\t\t\tgoto rearm;\n",
         1, "TDR state line (D2)", "#105 N4"),
    Edit("E-D2-TDR", XE + "xe_guc_submit.c",
         "\t/* Finish cleaning up exec queue via deregister */\n\tset_exec_queue_banned(q);\n",
         "\t/* Finish cleaning up exec queue via deregister */\n"
         "\tset_exec_queue_banned(q); BSXE_D2_ONLY(bsxe_tdr_verdict(q, \"ban\", 1);) /* BigSurf E-D2-TDR: decision */\n",
         1, "TDR state line (D2)", "#105 N4"),
    # drm-kmod and TTM units have no glue include path (no BSXE_D2_ONLY), so the hook is declared in the edit
    # (bsxe_hooks.h has it too) inside #if BSXE_UAPI blocks. drm_syncobj.c has no __LINE__ user (WARN, BUG, pr_*,
    # drm_err) from the first insertion point on, so its d1 code does not move (test_fork_xe checks it).
    Edit("E-D2-CNT-SYNCOBJ", DRM + "drm_syncobj.c",
         "void drm_syncobj_free(struct kref *kref)\n{\n",
         "#if BSXE_UAPI\n"
         "void bsxe_cnt_syncobj(int delta);\t/* BigSurf E-D2-CNT-SYNCOBJ: syncobj-live (glue/include/bsxe_hooks.h) */\n"
         "#endif\n"
         "void drm_syncobj_free(struct kref *kref)\n{\n",
         1, "syncobj-live counter (D2)", "PLAN D2 5.2.7"),
    Edit("E-D2-CNT-SYNCOBJ", DRM + "drm_syncobj.c",
         "\tkfree(syncobj);\n}\nEXPORT_SYMBOL(drm_syncobj_free);\n",
         "#if BSXE_UAPI\n"
         "\tbsxe_cnt_syncobj(-1);\t/* BigSurf E-D2-CNT-SYNCOBJ: syncobj-live */\n"
         "#endif\n"
         "\tkfree(syncobj);\n}\nEXPORT_SYMBOL(drm_syncobj_free);\n",
         1, "syncobj-live counter (D2)", "PLAN D2 5.2.7"),
    Edit("E-D2-CNT-SYNCOBJ", DRM + "drm_syncobj.c",
         "\tsyncobj = kzalloc(sizeof(struct drm_syncobj), GFP_KERNEL);\n\tif (!syncobj)\n\t\treturn -ENOMEM;\n",
         "\tsyncobj = kzalloc(sizeof(struct drm_syncobj), GFP_KERNEL);\n\tif (!syncobj)\n\t\treturn -ENOMEM;\n"
         "#if BSXE_UAPI\n"
         "\tbsxe_cnt_syncobj(1);\t/* BigSurf E-D2-CNT-SYNCOBJ: syncobj-live; freed only by drm_syncobj_free */\n"
         "#endif\n",
         1, "syncobj-live counter (D2)", "PLAN D2 5.2.7"),
    Edit("E-D2-CNT-TTM", DRM + "ttm/ttm_tt.c",
         "unsigned long ttm_tt_pages_limit(void)\n{\n\treturn ttm_pages_limit;\n}\nEXPORT_SYMBOL(ttm_tt_pages_limit);\n",
         "unsigned long ttm_tt_pages_limit(void)\n{\n\treturn ttm_pages_limit;\n}\nEXPORT_SYMBOL(ttm_tt_pages_limit);\n"
         "#if BSXE_UAPI\n"
         "/* BigSurf E-D2-CNT-TTM: last in the file, so no vendored line moves (d1 keeps its __LINE__ values) */\n"
         "/* BigSurf E-D2-CNT-TTM: ttm-pages-live for BigSurfXeUapi (glue/include/bsxe_hooks.h) */\n"
         "long bsxe_ttm_pages_live(void);\n"
         "long bsxe_ttm_pages_live(void)\n{\n\treturn atomic_long_read(&ttm_pages_allocated);\n}\n"
         "#endif\n",
         1, "ttm-pages-live reader (D2)", "PLAN D2 5.2.7"),
    # Addendum A57 (#97 stage 6 panic): LinuxKPI's kobject_add
    # takes no parent reference, so xe's engines kobject (devm action registered after its <class> and .defaults
    # children, xe_hw_engine_class_sysfs.c) was released first, its sysctl_remove_oid(.., 1, 1) freed the children's
    # oids, and the .defaults put freed its oid again (NullMoth "free() of memory malloc() did not return",
    # type sysctloid). As Linux kobject_add_internal / kobject_cleanup: an added kobject holds its parent, and its
    # release drops that reference after its own oid is gone. Never-added kobjects (cdevs) keep their own accounting.
    Edit("E-LKPI-KOBJ-REF", LKPI + "linux_kobject.c",
         "\tif (error != 0)\n\t\tkset_leave(kobj);\n\n\treturn (error);\n}\n",
         "\tif (error != 0)\n\t\tkset_leave(kobj);\n"
         "\t/* BigSurf E-LKPI-KOBJ-REF: an added kobject holds its parent (Linux kobject_add_internal) */\n"
         "\telse\n\t\tkobject_get(kobj->parent);\n\n\treturn (error);\n}\n",
         1, "kobject parent reference", "addendum A57; evidence/S6-HANG/analysis.md R2"),
    Edit("E-LKPI-KOBJ-REF", LKPI + "linux_kobject.c",
         "\tstruct kobject *kobj;\n\tchar *name;\n\n"
         "\tkobj = container_of(kref, struct kobject, kref);\n\tsysfs_remove_dir(kobj);\n\tkset_leave(kobj);\n"
         "\tname = kobj->name;\n\tif (kobj->ktype && kobj->ktype->release)\n\t\tkobj->ktype->release(kobj);\n"
         "\tkfree(name);\n}\n",
         "\tstruct kobject *kobj;\n\tstruct kobject *parent;\n\tchar *name;\n\n"
         "\tkobj = container_of(kref, struct kobject, kref);\n"
         "\t/* BigSurf E-LKPI-KOBJ-REF: only an added kobject (oid set) took the parent reference */\n"
         "\tparent = kobj->oidp != NULL ? kobj->parent : NULL;\n"
         "\tsysfs_remove_dir(kobj);\n\tkset_leave(kobj);\n"
         "\tname = kobj->name;\n\tif (kobj->ktype && kobj->ktype->release)\n\t\tkobj->ktype->release(kobj);\n"
         "\tkfree(name);\n"
         "\t/* BigSurf E-LKPI-KOBJ-REF: the parent goes after this kobject's oid (Linux kobject_cleanup) */\n"
         "\tkobject_put(parent);\n}\n",
         1, "kobject parent reference", "addendum A57; evidence/S6-HANG/analysis.md R2"),
    Edit("E-LKPI-SYSFS-OID", "vendor/freebsd-src/sys/compat/linuxkpi/common/include/linux/sysfs.h",
         "\tif (kobj->oidp == NULL)\n\t\treturn;\n\tsysctl_remove_oid(kobj->oidp, 1, 1);\n}\n",
         "\tif (kobj->oidp == NULL)\n\t\treturn;\n\tsysctl_remove_oid(kobj->oidp, 1, 1);\n"
         "\tkobj->oidp = NULL;\t/* BigSurf E-LKPI-SYSFS-OID: a removed directory is not removed again */\n}\n",
         1, "no second remove of a kobject oid", "addendum A57; evidence/S6-HANG/analysis.md R1"),
    # A57 diagnostic: one v1 line per devres entry before its release runs, so a fault in an unwind names the entry
    # (index from the newest, release function address; the panic report gives the kext load address).
    Edit("E-LKPI-UNWIND-LOG", SHIM + "override/src/linux_devres.c",
         "void\nlkpi_devres_release_free_list(struct device *dev)\n{\n\tstruct devres *dr, *next;\n\tvoid *p;\n\n"
         "\t/* Free any resources allocated on the device. */\n\t/* No need to lock anymore. */\n"
         "\tlist_for_each_entry_safe(dr, next, &dev->devres_head, entry) {\n\t\tp = (void *)(dr+1);\n"
         "\t\tif (dr->release != NULL)\n\t\t\tdr->release(dev, p);\n",
         "/* BigSurf E-LKPI-UNWIND-LOG: v1 log line per devres entry (glue/include/bsxe_hooks.h) */\n"
         "void bsxe_log_v1(const char *ev, int rc, const char *pairs);\n"
         "void\nlkpi_devres_release_free_list(struct device *dev)\n{\n\tstruct devres *dr, *next;\n\tvoid *p;\n"
         "\tunsigned int i = 0;\n\tchar pairs[64];\n\n"
         "\t/* Free any resources allocated on the device. */\n\t/* No need to lock anymore. */\n"
         "\tlist_for_each_entry_safe(dr, next, &dev->devres_head, entry) {\n\t\tp = (void *)(dr+1);\n"
         "\t\t/* BigSurf E-LKPI-UNWIND-LOG: entry index and release function before it runs */\n"
         "\t\tsnprintf(pairs, sizeof(pairs), \"what=devres-entry i=%u fn=0x%lx\", i++,\n"
         "\t\t    (unsigned long)(uintptr_t)dr->release);\n"
         "\t\tbsxe_log_v1(\"step\", 0, pairs);\n"
         "\t\tif (dr->release != NULL)\n\t\t\tdr->release(dev, p);\n",
         1, "devres unwind entry log", "addendum A57"),
    # HW2-WC-HANG (#98): drm-kmod's ttm_pool_type_give zeroes a page it
    # takes back into a write-combined or uncached pool with pmap_zero_page (its __FreeBSD__ branch), not with the
    # clear_page that NullMoth-Xe 0034 (nmx_clear_page) made write the lines out. The kernel view stays write-back on
    # macOS, so the zeroed lines stay dirty in the CPU cache; a non-coherent reader (Xe2 PAT 3, PPGTT walks) and WC
    # writes do not check that cache, and a later eviction lands the zeros on what was written through the WC view.
    Edit("E-NMX-ZERO-FLUSH", SHIM + "bsdcompat/src/nmx_page.c",
         "void pmap_zero_page(vm_page_t m)\n{\n    bzero(m->nmx_kva, PAGE_SIZE);\n}\n",
         "void pmap_zero_page(vm_page_t m)\n{\n    bzero(m->nmx_kva, PAGE_SIZE);\n"
         "    /* BigSurf E-NMX-ZERO-FLUSH: a non-write-back page's zeroed lines leave the cache, as nmx_clear_page */\n"
         "    if (m->md.pat_mode != VM_MEMATTR_WRITE_BACK)\n"
         "        pmap_invalidate_cache_range((vm_offset_t)m->nmx_kva, (vm_offset_t)m->nmx_kva + PAGE_SIZE);\n}\n",
         1, "pool page zeroing writes a non-WB page out of the cache", "HW2-WC-HANG; NullMoth-Xe 0033/0034"),
    # XE-LOG-ROUTING (#98): the unified log keeps nothing this kext
    # prints (os_log from an OpenCore-injected kext: no BigSurfXe line, v1 included, in any log show or log stream),
    # and the message buffer is 128 KiB (msgbuf=4194304 is over XNU's MAX_MSG_BSIZE and ignored), so xe's job-timeout
    # notice and wedge error of b14/b16 were printed but read by nobody. LinuxKPI's level-carrying print macros
    # (dev_emerg..dev_notice, pr_emerg..pr_notice, WARN_ON) go through glue/xe/bsxe_kmsg.c, which prints the same
    # text as before and also copies it into the log ring (`BigSurfXe: kmsg` lines) that the harness reads after
    # every run. dev_info, pr_info, printk and the drm_dbg family are untouched.
    Edit("E-LKPI-KMSG-DEV", "vendor/freebsd-src/sys/compat/linuxkpi/common/include/linux/device.h",
         "#define\tdev_emerg(dev, fmt, ...)\tdevice_printf((dev)->bsddev, fmt, ##__VA_ARGS__)\n"
         "#define\tdev_alert(dev, fmt, ...)\tdevice_printf((dev)->bsddev, fmt, ##__VA_ARGS__)\n"
         "#define\tdev_crit(dev, fmt, ...)\t\tdevice_printf((dev)->bsddev, fmt, ##__VA_ARGS__)\n"
         "#define\tdev_err(dev, fmt, ...)\t\tdevice_printf((dev)->bsddev, fmt, ##__VA_ARGS__)\n"
         "#define\tdev_warn(dev, fmt, ...)\t\tdevice_printf((dev)->bsddev, fmt, ##__VA_ARGS__)\n"
         "#define\tdev_notice(dev, fmt, ...)\tdevice_printf((dev)->bsddev, fmt, ##__VA_ARGS__)\n",
         "/* BigSurf E-LKPI-KMSG-DEV: notice and above also reach the kext log ring (glue/xe/bsxe_kmsg.c) */\n"
         "int bsxe_kmsg_dev(int level, device_t dev, const char *fmt, ...) __printflike(3, 4);\n"
         "#define\tdev_emerg(dev, fmt, ...)\tbsxe_kmsg_dev(0, (dev)->bsddev, fmt, ##__VA_ARGS__)\n"
         "#define\tdev_alert(dev, fmt, ...)\tbsxe_kmsg_dev(1, (dev)->bsddev, fmt, ##__VA_ARGS__)\n"
         "#define\tdev_crit(dev, fmt, ...)\t\tbsxe_kmsg_dev(2, (dev)->bsddev, fmt, ##__VA_ARGS__)\n"
         "#define\tdev_err(dev, fmt, ...)\t\tbsxe_kmsg_dev(3, (dev)->bsddev, fmt, ##__VA_ARGS__)\n"
         "#define\tdev_warn(dev, fmt, ...)\t\tbsxe_kmsg_dev(4, (dev)->bsddev, fmt, ##__VA_ARGS__)\n"
         "#define\tdev_notice(dev, fmt, ...)\tbsxe_kmsg_dev(5, (dev)->bsddev, fmt, ##__VA_ARGS__)\n",
         1, "notice and above also reach the kext log ring", "XE-LOG-ROUTING (#98 b14/b16)"),
    Edit("E-LKPI-KMSG-PR", "vendor/freebsd-src/sys/compat/linuxkpi/common/include/linux/kernel.h",
         "\t\tprintf(\"WARNING %s failed at %s:%d\\n\",",
         "\t\tbsxe_kmsg_log(LOG_WARNING, \"WARNING %s failed at %s:%d\\n\", /* BigSurf E-LKPI-KMSG-PR: ring too */",
         2, "notice and above also reach the kext log ring", "XE-LOG-ROUTING (#98 b14/b16)"),
    Edit("E-LKPI-KMSG-PR", "vendor/freebsd-src/sys/compat/linuxkpi/common/include/linux/kernel.h",
         "#define pr_emerg(fmt, ...) \\\n\tlog(LOG_EMERG, pr_fmt(fmt), ##__VA_ARGS__)\n"
         "#define pr_alert(fmt, ...) \\\n\tlog(LOG_ALERT, pr_fmt(fmt), ##__VA_ARGS__)\n"
         "#define pr_crit(fmt, ...) \\\n\tlog(LOG_CRIT, pr_fmt(fmt), ##__VA_ARGS__)\n"
         "#define pr_err(fmt, ...) \\\n\tlog(LOG_ERR, pr_fmt(fmt), ##__VA_ARGS__)\n",
         "/* BigSurf E-LKPI-KMSG-PR: notice and above also reach the kext log ring (glue/xe/bsxe_kmsg.c); declared\n"
         " * like log(9), which these macros called */\n"
         "void bsxe_kmsg_log(int level, const char *fmt, ...);\n"
         "#define pr_emerg(fmt, ...) \\\n\tbsxe_kmsg_log(LOG_EMERG, pr_fmt(fmt), ##__VA_ARGS__)\n"
         "#define pr_alert(fmt, ...) \\\n\tbsxe_kmsg_log(LOG_ALERT, pr_fmt(fmt), ##__VA_ARGS__)\n"
         "#define pr_crit(fmt, ...) \\\n\tbsxe_kmsg_log(LOG_CRIT, pr_fmt(fmt), ##__VA_ARGS__)\n"
         "#define pr_err(fmt, ...) \\\n\tbsxe_kmsg_log(LOG_ERR, pr_fmt(fmt), ##__VA_ARGS__)\n",
         1, "notice and above also reach the kext log ring", "XE-LOG-ROUTING (#98 b14/b16)"),
    Edit("E-LKPI-KMSG-PR", "vendor/freebsd-src/sys/compat/linuxkpi/common/include/linux/kernel.h",
         "#define pr_warning(fmt, ...) \\\n\tlog(LOG_WARNING, pr_fmt(fmt), ##__VA_ARGS__)\n",
         "#define pr_warning(fmt, ...) /* BigSurf E-LKPI-KMSG-PR: ring too */ \\\n"
         "\tbsxe_kmsg_log(LOG_WARNING, pr_fmt(fmt), ##__VA_ARGS__)\n",
         1, "notice and above also reach the kext log ring", "XE-LOG-ROUTING (#98 b14/b16)"),
    Edit("E-LKPI-KMSG-PR", "vendor/freebsd-src/sys/compat/linuxkpi/common/include/linux/kernel.h",
         "#define pr_notice(fmt, ...) \\\n\tlog(LOG_NOTICE, pr_fmt(fmt), ##__VA_ARGS__)\n",
         "#define pr_notice(fmt, ...) /* BigSurf E-LKPI-KMSG-PR: ring too */ \\\n"
         "\tbsxe_kmsg_log(LOG_NOTICE, pr_fmt(fmt), ##__VA_ARGS__)\n",
         1, "notice and above also reach the kext log ring", "XE-LOG-ROUTING (#98 b14/b16)"),
    # XE-LOG-ROUTING finding 1 (#98): drm_printer callbacks (__drm_printfn_info, __xe_gt_printfn_info) print "%pV"
    # through dev_info/dev_printk, i.e. NullMoth's device_printf, whose XNU vsnprintf prints the va_format pointer
    # and a literal "V". glue/xe/bsxe_printf.c's bsxe_vsnprintf expands %pV (bounded nesting, va_copy, bounded
    # buffer) and hands every other conversion to XNU's vsnprintf; a format without %pV goes there unchanged.
    Edit("E-NMX-KMSG-PV", SHIM + "bsdcompat/src/nmx_bus.c",
         "int device_printf(device_t dev, const char *fmt, ...)\n{\n    char buf[256];\n    va_list ap;\n"
         "    va_start(ap, fmt);\n    vsnprintf(buf, sizeof(buf), fmt, ap);\n",
         "/* BigSurf E-NMX-KMSG-PV: Linux's %pV expanded (glue/xe/bsxe_printf.c) */\n"
         "int bsxe_vsnprintf(char *buf, size_t size, const char *fmt, va_list ap);\n\n"
         "int device_printf(device_t dev, const char *fmt, ...)\n{\n    char buf[256];\n    va_list ap;\n"
         "    va_start(ap, fmt);\n    bsxe_vsnprintf(buf, sizeof(buf), fmt, ap);\n",
         1, "%pV expanded in device_printf", "XE-LOG-ROUTING finding 1 (#98)"),
    # HW6-CRIT (#98): srcu_read_lock() pinned the reader, i.e. on NullMoth
    # an interrupts-off critical section from the lock to the unlock. SRCU readers may sleep (Linux allows it), and
    # drm_dev_enter() is one: xe's ggtt_node_remove() holds it across mutex_lock(&ggtt->lock) and xe_ggtt_invalidate's
    # two synchronous GuC TLB invalidations, so every LRC teardown ran with interrupts off whenever it was on a CPU and
    # counted its sleeps as crit-over-1ms (b19 pressure +4). The record the unlock needs is kept in td_rcu_cpu under
    # the record lock (NullMoth-Xe 0040), so the pin is only needed while a record is touched: a sleepable reader drops
    # it after ck_epoch_begin and takes it again for the unlock's record work. Classic RCU readers stay pinned.
    Edit("E-NMX-SRCU-NOPIN", SHIM + "override/src/linux_rcu.c",
         "\tTAILQ_INSERT_TAIL(&record->ts_head, ts, rcu_entry[type]);\n\tnmx_record_unlock(record);\n"
         "\tcritical_exit();\n}\n",
         "\tTAILQ_INSERT_TAIL(&record->ts_head, ts, rcu_entry[type]);\n\tnmx_record_unlock(record);\n"
         "\tcritical_exit();\n"
         "\t/* BigSurf E-NMX-SRCU-NOPIN: a sleepable reader is not a critical section; td_rcu_cpu names its record */\n"
         "\tif (type == RCU_TYPE_SLEEPABLE)\n\t\tsched_unpin();\n}\n",
         1, "SRCU readers are not interrupts-off sections", "HW6-CRIT (#98 b19); NullMoth-Xe 0040"),
    Edit("E-NMX-SRCU-NOPIN", SHIM + "override/src/linux_rcu.c",
         "\tif (--(ts->rcu_recurse[type]) != 0)\n\t\treturn;\n",
         "\tif (--(ts->rcu_recurse[type]) != 0)\n\t\treturn;\n"
         "\t/* BigSurf E-NMX-SRCU-NOPIN: a sleepable reader pins again for the record work below and its unpin */\n"
         "\tif (type == RCU_TYPE_SLEEPABLE)\n\t\tsched_pin();\n",
         1, "SRCU readers are not interrupts-off sections", "HW6-CRIT (#98 b19)"),
    Edit("E-NMX-SRCU-NOPIN", SHIM + "override/src/linux_rcu.c",
         "\t\tts->rcu_recurse[type] = 0;\n\t\ttd->td_rcu_cpu[type] = 0;\n\t\tsched_unpin();\n",
         "\t\tts->rcu_recurse[type] = 0;\n\t\ttd->td_rcu_cpu[type] = 0;\n"
         "\t\tif (type != RCU_TYPE_SLEEPABLE)\t/* BigSurf E-NMX-SRCU-NOPIN: an open SRCU section holds no pin */\n"
         "\t\t\tsched_unpin();\n",
         1, "SRCU readers are not interrupts-off sections", "HW6-CRIT (#98 b19)"),
    # #98 HW-MALLOC-DEFERRED: live counters for drm_suballoc entries (each a 64 B kmalloc) and the fences they hold
    # (drm_sched_fence + xe_hw_fence, 384 B uma), so the harness's malloc rule needs no inference from job counts.
    # drm_suballoc.c has WARN_ON_ONCE (__LINE__) users after drm_suballoc_remove_locked, so its hooks use the one-line
    # BSXE_D2_ONLY form; drm units have no glue compat header, so drm_suballoc.h (after its last declaration, so no
    # header line that a __LINE__ user follows moves) defines the macro when bsxe_xe_compat.h has not, identically.
    Edit("E-D2-CNT-SA-H", "vendor/drm-kmod/include/drm/drm_suballoc.h",
         "{ }\n\n#endif\n\n#endif /* _DRM_SUBALLOC_H_ */\n",
         "{ }\n\n#endif\n\n"
         "#if BSXE_UAPI\n"
         "/* BigSurf E-D2-CNT-SA-H: suballocs and suballoc-fences for BigSurfXeUapi (glue/include/bsxe_hooks.h) */\n"
         "void bsxe_cnt_suballoc(int entries, int fences);\n"
         "#endif\n"
         "/* BigSurf E-D2-CNT-SA-H: drm units have no glue compat header; xe units define it identically there */\n"
         "#ifndef BSXE_D2_ONLY\n"
         "#if BSXE_UAPI\n#define BSXE_D2_ONLY(...) __VA_ARGS__\n#else\n#define BSXE_D2_ONLY(...)\n#endif\n"
         "#endif\n"
         "\n#endif /* _DRM_SUBALLOC_H_ */\n",
         1, "suballocation counters (D2)", "HW-MALLOC-DEFERRED (#98 b16)"),
    Edit("E-D2-CNT-SA", DRM + "drm_suballoc.c",
         "\tlist_del_init(&sa->flist);\n\tdma_fence_put(sa->fence);\n\tkfree(sa);\n}\n",
         "\tlist_del_init(&sa->flist);\n"
         "\tBSXE_D2_ONLY(bsxe_cnt_suballoc(-1, sa->fence ? -1 : 0);)"
         " /* BigSurf E-D2-CNT-SA: suballocs and suballoc-fences; every handed-out entry leaves here */"
         " dma_fence_put(sa->fence);\n\tkfree(sa);\n}\n",
         1, "suballocation counters (D2)", "HW-MALLOC-DEFERRED (#98 b16)"),
    Edit("E-D2-CNT-SA", DRM + "drm_suballoc.c",
         "\tsa = kmalloc(sizeof(*sa), gfp);\n\tif (!sa)\n\t\treturn ERR_PTR(-ENOMEM);\n\tsa->manager = sa_manager;\n",
         "\tsa = kmalloc(sizeof(*sa), gfp);\n\tif (!sa)\n\t\treturn ERR_PTR(-ENOMEM);\n"
         "\tsa->manager = sa_manager; BSXE_D2_ONLY(bsxe_cnt_suballoc(1, 0);)"
         " /* BigSurf E-D2-CNT-SA: suballocs; freed by drm_suballoc_remove_locked or the failure path */\n",
         1, "suballocation counters (D2)", "HW-MALLOC-DEFERRED (#98 b16)"),
    Edit("E-D2-CNT-SA", DRM + "drm_suballoc.c",
         "\tspin_unlock(&sa_manager->wq.lock);\n\tkfree(sa);\n\treturn ERR_PTR(r);\n",
         "\tspin_unlock(&sa_manager->wq.lock);\n"
         "\tBSXE_D2_ONLY(bsxe_cnt_suballoc(-1, 0);) /* BigSurf E-D2-CNT-SA: suballocs, a failed allocation */"
         " kfree(sa);\n\treturn ERR_PTR(r);\n",
         1, "suballocation counters (D2)", "HW-MALLOC-DEFERRED (#98 b16)"),
    Edit("E-D2-CNT-SA", DRM + "drm_suballoc.c",
         "\t\tsuballoc->fence = dma_fence_get(fence);\n",
         "\t\tsuballoc->fence = dma_fence_get(fence); BSXE_D2_ONLY(bsxe_cnt_suballoc(0, 1);)"
         " /* BigSurf E-D2-CNT-SA: suballoc-fences; put by drm_suballoc_remove_locked */\n",
         1, "suballocation counters (D2)", "HW-MALLOC-DEFERRED (#98 b16)"),
    # E-NMX-USERPTR-QUIESCE: xe_vm_close_and_put (xe_vm.c:1636) destroys every userptr VMA at once, with its PTEs
    # still in the page tables and without waiting for the jobs already submitted on the VM (v6.14 has no "nuke the
    # VM's mappings upon close"). On Linux the pages stay the process's and the MMU notifier holds them until the
    # VM's bookkeep fences signal (vma_userptr_invalidate); here the pin is the only hold and it was dropped at once,
    # so a job still running wrote into pages the process had already given back to xnu. A VMA that goes while still
    # present in the page tables now waits for those fences before its pages are unpinned. Counted either way
    # (debug.bigsurfxe_stale_refs): bound = VMAs released while present in a VM still open (#676: not a VM close,
    # whose release is this order by design), busy = those that had to wait.
    # The unbind that never ran (#676): an unbind whose page-table clear went through the bind queue
    # (xe_pt_vm_dependencies returns -ETIME when the queue is busy or a dependency is pending, xe_pt.c:1131-1135) is
    # committed at once (unbind_op_commit clears tile_present) and executed later. xe_vm_close_and_put kills the VM's
    # bind queue (xe_vm.c:1612-1618) before it walks the VMAs, so that job is cancelled (guc_exec_queue_run_job emits
    # nothing for a killed queue), its fence and the TLB invalidation behind it still signal, and xe_vma_destroy_late
    # unpins a VMA whose PTEs were never cleared while the jobs of the exiting client are still on the engines. The
    # tile_present test let it through. Linux 6.15+ waits for the pending binds in xe_vm_close before the queue is
    # killed and then clears the root table; here a VMA released after its VM closed waits like a bound one. A
    # cancelled job's fence signals after the kill, which follows vm->size = 0, so the unlocked read is enough.
    # Counters nmx_userptr_closed: [0] VMAs unbound earlier and released after the close, [1] those that waited.
    Edit("E-NMX-USERPTR-QUIESCE", SHIM + "override/xe/nmx_xe_hmm.c",
         "/* drops the pins: one put per page, one page per entry */\n",
         "/* BigSurf E-NMX-USERPTR-QUIESCE: a VMA released while its PTEs are present (VM close) holds its pages until\n"
         " * every job already submitted on the VM has ended; counters and the first owner for debug.bigsurfxe_stale_refs */\n"
         "#ifndef NMX_OWNER_PID\n"
         "#define NMX_OWNER_PID() ((int)current->pid)\n"
         "#endif\n"
         "static unsigned long long nmx_userptr_bound, nmx_userptr_busy, nmx_userptr_first[3];\n"
         "/* released after the VM closed with no PTE present ([0]), and those of them that waited ([1]) */\n"
         "extern unsigned long long nmx_userptr_closed[2];\n"
         "unsigned long long nmx_userptr_closed[2];\n"
         "void nmx_userptr_stale(unsigned long long out[5]);\n"
         "void nmx_userptr_stale(unsigned long long out[5])\n"
         "{\n"
         "\tout[0] = __atomic_load_n(&nmx_userptr_bound, __ATOMIC_RELAXED);\n"
         "\tout[1] = __atomic_load_n(&nmx_userptr_busy, __ATOMIC_RELAXED);\n"
         "\tout[2] = nmx_userptr_first[0];\n"
         "\tout[3] = nmx_userptr_first[1];\n"
         "\tout[4] = nmx_userptr_first[2];\n"
         "}\n\n"
         "/* The wait itself. On the thread of a DRM file close it is the close's userptr-quiesce phase\n"
         " * (debug.bigsurfxe_slow_close; glue/include/bsxe_hooks.h bsxe_close_span): one clock pair per VMA that\n"
         " * waits, never per page. On any other thread (an unbind, the destroy worker) bsxe_close_t0 answers 0\n"
         " * without reading the clock. Linux has no wait here to time: its pages stay the process's. */\n"
         "#if BSXE_UAPI\n"
         "unsigned long long bsxe_close_t0(void);\n"
         "void bsxe_close_span(int phase, unsigned long long t0);\n"
         "#endif\n"
         "static void userptr_quiesce_wait(struct xe_vm *vm)\n"
         "{\n"
         "#if BSXE_UAPI\n"
         "\tconst unsigned long long t0 = bsxe_close_t0();\n\n"
         "#endif\n"
         "\tdma_resv_wait_timeout(xe_vm_resv(vm), DMA_RESV_USAGE_BOOKKEEP, false, MAX_SCHEDULE_TIMEOUT);\n"
         "#if BSXE_UAPI\n"
         "\tbsxe_close_span(1 /* BSXE_CLOSE_USERPTR_QUIESCE */, t0);\n"
         "#endif\n"
         "}\n\n"
         "static void userptr_quiesce(struct xe_userptr_vma *uvma)\n"
         "{\n"
         "\tstruct xe_vm *vm = xe_vma_vm(&uvma->vma);\n\n"
         "\tif (uvma->vma.tile_present == 0) {\n"
         "\t\t/* an unbind still queued when the VM closed was cancelled with its PTEs in place */\n"
         "\t\tif (!xe_vm_is_closed(vm))\n"
         "\t\t\treturn;\n"
         "\t\t__atomic_fetch_add(&nmx_userptr_closed[0], 1, __ATOMIC_RELAXED);\n"
         "\t\tif (dma_resv_test_signaled(xe_vm_resv(vm), DMA_RESV_USAGE_BOOKKEEP))\n"
         "\t\t\treturn;\n"
         "\t\t__atomic_fetch_add(&nmx_userptr_closed[1], 1, __ATOMIC_RELAXED);\n"
         "\t\tuserptr_quiesce_wait(vm);\n"
         "\t\treturn;\n"
         "\t}\n"
         "\t/* a VM close releases its bound VMAs by design (E-VM-OWN retired its tables first; the wait below covers its\n"
         "\t * jobs, and a closed VM takes no new ones): counted only for a VM still open */\n"
         "\tif (!xe_vm_is_closed(vm))\n"
         "\t\t__atomic_fetch_add(&nmx_userptr_bound, 1, __ATOMIC_RELAXED);\n"
         "\tif (dma_resv_test_signaled(xe_vm_resv(vm), DMA_RESV_USAGE_BOOKKEEP))\n"
         "\t\treturn;\n"
         "\tif (__atomic_fetch_add(&nmx_userptr_busy, 1, __ATOMIC_RELAXED) == 0) {\n"
         "\t\tnmx_userptr_first[0] = (unsigned long long)NMX_OWNER_PID();\n"
         "\t\tnmx_userptr_first[1] = xe_vma_userptr(&uvma->vma);\n"
         "\t\tnmx_userptr_first[2] = xe_vma_size(&uvma->vma);\n"
         "\t\tprintf(\"xe userptr: pid %d closed a VM with jobs unfinished; 0x%llx + 0x%llx stays pinned until they end\\n\",\n"
         "\t\t       NMX_OWNER_PID(), (unsigned long long)xe_vma_userptr(&uvma->vma),\n"
         "\t\t       (unsigned long long)xe_vma_size(&uvma->vma));\n"
         "\t}\n"
         "\tuserptr_quiesce_wait(vm);\n"
         "}\n\n"
         "/* drops the pins: one put per page, one page per entry */\n",
         1, "userptr pages stay pinned until the VM's submitted jobs end", "#101 memory corruption; xe_vm.c:1636"),
    Edit("E-NMX-USERPTR-QUIESCE", SHIM + "override/xe/nmx_xe_hmm.c",
         "\txe_assert(xe_vma_vm(&uvma->vma)->xe, userptr->sg);\n\txe_hmm_userptr_unmap(uvma);\n",
         "\txe_assert(xe_vma_vm(&uvma->vma)->xe, userptr->sg);\n"
         "\tuserptr_quiesce(uvma); /* BigSurf E-NMX-USERPTR-QUIESCE: wait for the VM's submitted jobs */\n"
         "\txe_hmm_userptr_unmap(uvma);\n",
         1, "userptr pages stay pinned until the VM's submitted jobs end", "#101 memory corruption; xe_vm.c:1636"),
    # E-NMX-STALE-RELEASE: readout only. A pool page that goes back with a user pin entry still on it, or with a
    # reference beyond the one its allocation holds, is still named by someone; counted, first page kept.
    Edit("E-NMX-STALE-RELEASE", SHIM + "bsdcompat/src/nmx_page.c",
         "    struct backing *bk = m->nmx_alloc;\n    if (bk == NULL || bk->kind == BK_FICTITIOUS)\n        return;\n"
         "    lck_spin_lock(pg_lock);\n    pages_live--;\n",
         "    struct backing *bk = m->nmx_alloc;\n    if (bk == NULL || bk->kind == BK_FICTITIOUS)\n        return;\n"
         "    /* BigSurf E-NMX-STALE-RELEASE: released while pinned or referenced (debug.bigsurfxe_stale_refs) */\n"
         "    if (m->nmx_pins != NULL || m->ref_count > 1) {\n"
         "        if (__atomic_fetch_add(&nmx_stale_release[0], 1, __ATOMIC_RELAXED) == 0) {\n"
         "            nmx_stale_release[1] = m->phys_addr;\n"
         "            nmx_stale_release[2] = ((uint64_t)bk->kind << 32) | m->ref_count | (m->nmx_pins != NULL ? 1u << 31 : 0);\n"
         "        }\n"
         "    }\n"
         "    lck_spin_lock(pg_lock);\n    pages_live--;\n",
         1, "count pages released while pinned or referenced", "#101 memory corruption readout"),
    Edit("E-NMX-STALE-RELEASE", SHIM + "bsdcompat/src/nmx_page.c",
         "/* returns one page to its backing; the backing is released when its last page comes back */\n",
         "/* BigSurf E-NMX-STALE-RELEASE: [0] pages released while pinned or referenced, [1] first page, [2] its\n"
         " * backing kind << 32 | pinned << 31 | references */\n"
         "extern uint64_t nmx_stale_release[3];\n"
         "uint64_t nmx_stale_release[3];\n\n"
         "/* returns one page to its backing; the backing is released when its last page comes back */\n",
         1, "count pages released while pinned or referenced", "#101 memory corruption readout"),
    # E-NMX-STALE-CLASS, E-NMX-STALE-VMAP, E-NMX-STALE-PHYS (#676; one id per file): readout only, counted where each
    # candidate class would begin, never on a hot path. A chunk page never goes back to xnu; a run does, and a
    # fictitious record names memory the pool does not own. So a vmap or user mapping can only outlive its pages if it
    # was made over a run or a fictitious record, and a stale page_address() needs a kernel address remembered on a
    # fictitious record: each is counted at creation. Physical ranges mapped outside a BAR resource (ioremap and
    # memremap: the OpRegion and the VBT) are counted, with the first and the last.
    Edit("E-NMX-STALE-CLASS", SHIM + "bsdcompat/src/nmx_page.c",
         "static struct vm_page *single_alloc(void)\n{\n",
         "/* BigSurf E-NMX-STALE-CLASS: [0] kmem_free of an address that is not pool memory (refused), [1] its address,\n"
         " * [2] its size, [3] kernel addresses remembered on fictitious records, [4] user-mapped pages of a run,\n"
         " * [5] vmap pages of a run or a fictitious record, [6] the first one's physical address */\n"
         "extern uint64_t nmx_stale_class[7];\n"
         "uint64_t nmx_stale_class[7];\n"
         "void nmx_page_note_vmap(vm_page_t m);\n"
         "void nmx_page_note_vmap(vm_page_t m)\n"
         "{\n"
         "    struct backing *bk = m->nmx_alloc;\n"
         "    if (bk != NULL && bk->kind == BK_CHUNK)\n"
         "        return;\n"
         "    if (__atomic_fetch_add(&nmx_stale_class[5], 1, __ATOMIC_RELAXED) == 0)\n"
         "        nmx_stale_class[6] = m->phys_addr;\n"
         "}\n"
         "void bsxe_page_note_umap(unsigned long long pa);\n"
         "void bsxe_page_note_umap(unsigned long long pa)\n"
         "{\n"
         "    unsigned s = reg_lock((vm_paddr_t)pa >> PAGE_SHIFT);\n"
         "    struct vm_page *m = reg_find_locked((vm_paddr_t)pa >> PAGE_SHIFT);\n"
         "    int run = m != NULL && m->nmx_alloc != NULL && ((struct backing *)m->nmx_alloc)->kind == BK_RUN;\n"
         "    reg_unlock(s);\n"
         "    if (run)\n"
         "        __atomic_fetch_add(&nmx_stale_class[4], 1, __ATOMIC_RELAXED);\n"
         "}\n"
         "\n"
         "static struct vm_page *single_alloc(void)\n"
         "{\n",
         1, "count mappings made over pages that can go back to xnu", "#676 readout"),
    Edit("E-NMX-STALE-CLASS", SHIM + "bsdcompat/src/nmx_page.c",
         "    vm_page_t m = nmx_phys_to_page(pa);\n"
         "    if (m && m->nmx_kva == NULL)\n"
         "        m->nmx_kva = (void *)trunc_page((uintptr_t)va);\n"
         "    return m;\n",
         "    /* BigSurf E-NMX-STALE-CLASS: remember the kernel address while taking its borrowed hold */\n"
         "    return phys_page_acquire(pa, (void *)trunc_page((uintptr_t)va), false);\n",
         1, "count kernel addresses remembered on fictitious records", "#676 readout; nmx_page.c:566"),
    Edit("E-NMX-STALE-VMAP", SHIM + "override/src/linux_page.c",
         "void *\nvmap(struct page **pages, unsigned int count, unsigned long flags, int prot)\n{\n",
         "void nmx_page_note_vmap(vm_page_t m); /* BigSurf E-NMX-STALE-VMAP: bsdcompat/src/nmx_page.c */\n\n"
         "void *\nvmap(struct page **pages, unsigned int count, unsigned long flags, int prot)\n{\n",
         1, "count vmap pages that can go back to xnu", "#676 readout"),
    Edit("E-NMX-STALE-VMAP", SHIM + "override/src/linux_page.c",
         "\tfor (i = 0; i < count; i++)\n\t\tphys[i] = VM_PAGE_TO_PHYS(pages[i]);\n",
         "\tfor (i = 0; i < count; i++) {\n\t\tphys[i] = VM_PAGE_TO_PHYS(pages[i]);\n"
         "\t\tnmx_page_note_vmap(pages[i]); /* BigSurf E-NMX-STALE-VMAP: a run or a fictitious record is counted */\n"
         "\t}\n",
         1, "count vmap pages that can go back to xnu", "#676 readout"),
    Edit("E-NMX-STALE-PHYS", SHIM + "xnu/nmx_vm.cpp",
         "extern ppnum_t pmap_find_phys(void *pmap, addr64_t va);\n",
         "extern ppnum_t pmap_find_phys(void *pmap, addr64_t va);\n"
         "/* BigSurf E-NMX-STALE-PHYS: [0] physical ranges mapped by address, [1] [2] the first, [3] [4] the last */\n"
         "uint64_t nmx_phys_maps[5];\n",
         1, "list physical ranges mapped outside a BAR resource", "#676 readout"),
    Edit("E-NMX-STALE-PHYS", SHIM + "xnu/nmx_vm.cpp",
         "    uint64_t base = pa & ~(uint64_t)PAGE_MASK;\n",
         "    /* BigSurf E-NMX-STALE-PHYS: every physical range mapped outside a BAR resource; first and last kept */\n"
         "    if (__atomic_fetch_add(&nmx_phys_maps[0], 1, __ATOMIC_RELAXED) == 0) {\n"
         "        nmx_phys_maps[1] = pa;\n"
         "        nmx_phys_maps[2] = size;\n"
         "    }\n"
         "    nmx_phys_maps[3] = pa;\n"
         "    nmx_phys_maps[4] = size;\n"
         "    uint64_t base = pa & ~(uint64_t)PAGE_MASK;\n",
         1, "list physical ranges mapped outside a BAR resource", "#676 readout"),
    # E-NMX-KMEM-FOREIGN (#676): kmem_free looked its address up with nmx_phys_to_page, which makes a one-record
    # fictitious backing for anything the pool does not own (an address freed twice has no translation left, so the
    # lookup was for physical page 0), and vm_page_free_contig then walked npages records from it: past the end of
    # that allocation for a block of two pages or more, taking whatever lay there as page records (a count
    # decremented through a wild pointer, a garbage record put on the free list, or a wild backing released).
    # Every kmalloc above a page is such a block. The address must now be pool memory with npages records from it.
    Edit("E-NMX-KMEM-FOREIGN", SHIM + "bsdcompat/src/nmx_page.c",
         "    vm_page_t m = nmx_phys_to_page(nmx_xnu_kva_to_phys(addr));\n"
         "    if (m)\n        vm_page_free_contig(m, atop(round_page(size)));\n",
         "    /* BigSurf E-NMX-KMEM-FOREIGN: only pool memory, and only as many records as its backing has from here */\n"
         "    vm_paddr_t pa = nmx_xnu_kva_to_phys(addr);\n"
         "    u_long n = atop(round_page(size));\n"
         "    struct vm_page *m = NULL;\n"
         "    int ours = 0;\n"
         "    if (pa != 0) {\n"
         "        unsigned s = reg_lock(pa >> PAGE_SHIFT);\n"
         "        m = reg_find_locked(pa >> PAGE_SHIFT);\n"
         "        struct backing *bk = m != NULL ? m->nmx_alloc : NULL;\n"
         "        ours = bk != NULL && bk->kind != BK_FICTITIOUS && n <= bk->npages - (size_t)(m - bk->pages);\n"
         "        reg_unlock(s);\n"
         "    }\n"
         "    if (!ours) {\n"
         "        if (__atomic_fetch_add(&nmx_stale_class[0], 1, __ATOMIC_RELAXED) == 0) {\n"
         "            nmx_stale_class[1] = (uint64_t)(uintptr_t)addr;\n"
         "            nmx_stale_class[2] = size;\n"
         "        }\n"
         "        return;\n"
         "    }\n"
         "    vm_page_free_contig(m, n);\n",
         1, "kmem_free refuses an address that is not pool memory", "#676; nmx_page.c:619"),
    # E-NMX-USERPTR-RO (#676): nmx_xnu_user_wire fell back to a read-only wiring (kIODirectionOut) when a writable
    # VMA's range could not be wired for writing, and xe then bound those pages writable (write = !xe_vma_read_only,
    # nmx_xe_hmm.c; XE_PAGE_RW, xe_vm.c:1339). The wiring fails with KERN_PROTECTION_FAILURE when the map entry has
    # no VM_PROT_WRITE (vme_allows_upl_write, vm_pageout.c:7658); a read-only UPL (UPL_COPYOUT_FROM) also skips the
    # copy-on-write sync (vm_pageout.c:7535, 7719), so its pages can be a shared file-cache or copy-on-write source.
    # With the IOMMU off the GPU writes them by physical address, past both. Linux's hmm_range_fault with
    # HMM_PFN_REQ_WRITE returns -EPERM on a VMA without VM_WRITE and the bind fails; so does this one now. A
    # read-only VMA is still wired read-only and xe leaves XE_PAGE_RW clear. Counted for debug.bigsurfxe_stale_refs:
    # ro-wired (read-only wirings), ro-bound-writable (a writable request holding a read-only wiring: must stay 0),
    # write-refused (writable binds refused), each with the first pid, address and size.
    Edit("E-NMX-USERPTR-RO", SHIM + "xnu/nmx_mm.cpp",
         "extern \"C\" int nmx_xnu_user_wire(void *mm, uint64_t uaddr, size_t npages, int write, uint64_t *phys, void **handle)\n",
         "/* BigSurf E-NMX-USERPTR-RO: [0] ro-wired, [4] ro-bound-writable, [8] write-refused; each count is followed by\n"
         " * the first pid, address and size (debug.bigsurfxe_stale_refs) */\n"
         "extern \"C\" int proc_selfpid(void);\n"
         "extern \"C\" uint64_t nmx_userptr_ro[12];\n"
         "uint64_t nmx_userptr_ro[12];\n"
         "static void userptr_ro_note(uint64_t *c, uint64_t uaddr, size_t npages)\n"
         "{\n"
         "    if (__atomic_fetch_add(&c[0], 1, __ATOMIC_RELAXED) == 0) {\n"
         "        c[1] = (uint64_t)proc_selfpid();\n"
         "        c[2] = uaddr;\n"
         "        c[3] = npages * PAGE_SIZE;\n"
         "    }\n"
         "}\n\n"
         "extern \"C\" int nmx_xnu_user_wire(void *mm, uint64_t uaddr, size_t npages, int write, uint64_t *phys, void **handle)\n",
         1, "writable userptr binds need pages wired for writing", "#676; Linux hmm_range_fault -EPERM"),
    Edit("E-NMX-USERPTR-RO", SHIM + "xnu/nmx_mm.cpp",
         "    /* the device writes the pages when the mapping is writable (kIODirectionIn), and always reads them */\n"
         "    IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange((mach_vm_address_t)uaddr, npages * PAGE_SIZE,\n"
         "                                                                  write ? kIODirectionOutIn : kIODirectionOut, task);\n"
         "    IOReturn pr = md != nullptr ? md->prepare() : kIOReturnNoMemory;\n"
         "    if (md != nullptr && pr != kIOReturnSuccess && write) {\n"
         "        /*\n"
         "         * A range this task may only read (WindowServer's mapping of a full-screen IOSurface another process renders\n"
         "         * into) cannot be wired for writing; the GPU still needs its pages. Wired for reading, the physical pages are\n"
         "         * the same ones the surface's owner writes.\n"
         "         */\n"
         "        md->release();\n"
         "        md = IOMemoryDescriptor::withAddressRange((mach_vm_address_t)uaddr, npages * PAGE_SIZE, kIODirectionOut, task);\n"
         "        IOReturn pr2 = md != nullptr ? md->prepare() : kIOReturnNoMemory;\n"
         "        IOLog(\"NullMoth GPU: wiring 0x%llx + %lu pages for writing failed (0x%x); for reading: 0x%x\\n\",\n"
         "              (unsigned long long)uaddr, (unsigned long)npages, pr, pr2);\n"
         "        pr = pr2;\n"
         "    }\n"
         "    int err = md == nullptr ? ENOMEM : pr != kIOReturnSuccess ? EFAULT : 0;\n",
        "    /* BigSurf E-NMX-USERPTR-RO: a writable binding needs the pages wired for writing, which resolves copy-on-write\n"
        "     * first; a range the task may only read fails it with EPERM (Linux hmm_range_fault), never a read-only\n"
        "     * wiring the GPU would write by physical address */\n"
        "    const IODirection dir = write ? kIODirectionOutIn : kIODirectionOut;\n"
        "    IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange((mach_vm_address_t)uaddr, npages * PAGE_SIZE, dir, task);\n"
        "    const uint64_t prepare_start = bsxe_stall_import_start();\n"
        "    IOReturn pr = md != nullptr ? md->prepare() : kIOReturnNoMemory;\n"
        "    if (prepare_start)\n        bsxe_stall_note(BSXE_STALL_USERPTR_PREPARE, prepare_start, bsxe_stall_now(), npages, 0, 0, nullptr);\n"
        "    int err = md == nullptr ? ENOMEM : pr == kIOReturnSuccess ? 0\n"
        "              : write && (pr == KERN_PROTECTION_FAILURE || pr == kIOReturnNotWritable) ? EPERM : EFAULT;\n"
        "    if (err == 0 && !write)\n"
        "        userptr_ro_note(&nmx_userptr_ro[0], uaddr, npages);\n"
        "    else if (err == 0 && (dir & kIODirectionIn) == 0)\n"
        "        userptr_ro_note(&nmx_userptr_ro[4], uaddr, npages);\n"
        "    if (err == EPERM) {\n"
        "        userptr_ro_note(&nmx_userptr_ro[8], uaddr, npages);\n"
        "        IOLog(\"NullMoth GPU: pid %d: 0x%llx + %lu pages cannot be wired for writing (0x%x); the writable bind fails\\n\",\n"
        "              proc_selfpid(), (unsigned long long)uaddr, (unsigned long)npages, pr);\n"
        "    }\n",
        1, "writable userptr binds need pages wired for writing", "#676; Linux hmm_range_fault -EPERM"),
    # E-TLB-TIMEOUT-COUNT (#676): readout only. A TLB invalidation the GuC never acknowledged is signalled with
    # -ETIME (as Linux does), and the page-table pages and unbound pages waiting on that fence are then released
    # while the GPU may still hold the translation. Counted under the pending lock the loop already holds.
    Edit("E-TLB-TIMEOUT-COUNT", XE + "xe_gt_tlb_invalidation.c",
         "static void xe_gt_tlb_fence_timeout(struct work_struct *work)\n{\n",
         "/* BigSurf E-TLB-TIMEOUT-COUNT: invalidations signalled by timeout (debug.bigsurfxe_stale_refs) */\n"
         "extern unsigned long long bsxe_tlb_inval_timeouts;\n"
         "unsigned long long bsxe_tlb_inval_timeouts;\n\n"
         "static void xe_gt_tlb_fence_timeout(struct work_struct *work)\n{\n",
         1, "count TLB invalidations signalled by timeout", "#676 readout"),
    Edit("E-TLB-TIMEOUT-COUNT", XE + "xe_gt_tlb_invalidation.c",
         "\t\tfence->base.error = -ETIME;\n",
         "\t\tfence->base.error = -ETIME;\n"
         "\t\tbsxe_tlb_inval_timeouts++; /* BigSurf E-TLB-TIMEOUT-COUNT: released without an acknowledged invalidation */\n",
         1, "count TLB invalidations signalled by timeout", "#676 readout"),
    # E-WA-14025515070: Linux v7.3 (refs.lock) sends GuC KLV 0x900e on GRAPHICS_VERSION(2004) with GuC >= 70.53
    # (xe_guc_ads.c:373, xe_wa_oob.rules:54); 6.14 predates it. Without it rcs0 can load a context whose indirect
    # ring state was left stale at an idle context switch and never fetch its ring (S5 rcs0: head 0, tail 0x98,
    # seqno unchanged, GuC REGISTERED|ENABLED). The rule's condition is written out (primary GT only, as xe_rtp.c
    # matches GRAPHICS_VERSION with standalone media) so the generated OOB table and its pinned hash stay as they are.
    Edit("E-WA-14025515070", XE + "xe_guc_ads.c",
         "\n\tsize = guc_ads_waklv_size(ads) - remain;\n",
         "\n\t/* BigSurf E-WA-14025515070: Linux v7.3 Wa_14025515070, GUC_WA_KLV_CLR_CS_INDIRECT_RING_STATE_IF_IDLE_AT_CTX_REG */\n"
         "\tif (GRAPHICS_VERx100(gt_to_xe(gt)) == 2004 && !xe_gt_is_media_type(gt) &&\n"
         "\t    GUC_FIRMWARE_VER(&gt->uc.guc) >= MAKE_GUC_VER(70, 53, 0))\n"
         "\t\tguc_waklv_enable_simple(ads, 0x900e, &offset, &remain);\n"
         "\n\tsize = guc_ads_waklv_size(ads) - remain;\n",
         1, "GuC clears stale CS indirect ring state at idle context switch (LNL)", "Linux v7.3 Wa_14025515070; D3.15 rcs0 S5 stall (#99)"),
    # E-BO-WB-NO-CCS (#880): Linux v7.3 (refs/linux xe_bo.c:4040-4044) gives a write-back cached BO no CCS pages when
    # the platform has no PAT entry that combines write-back coherency with compression; 6.14 predates the rule. No
    # PAT table of this tree has such an entry (xe_pat.c: every compression entry of xe2_pat_table is XE_COH_NONE),
    # and xe_vm_bind_ioctl refuses an XE_COH_NONE index for a WB BO (xe_vm.c "coh_mode == XE_COH_NONE"), so the GPU
    # never reads CCS state for one. Without the rule every BO created on an iGPU with flat CCS (LNL; Mesa on
    # Darwin creates all of them WB) gets a CCS clear job on the migrate queue in xe_bo_move, its fence goes into
    # the reservation object with DMA_RESV_USAGE_KERNEL (the VM's, shared by all VM-private BOs), and the first CPU
    # fault, which NMX_DRM_IOCTL_MMAP takes for every page inside the ioctl, sleeps in ttm_bo_vm_fault_idle until
    # the GPU has run it: the milliseconds a draw call lost when ANV chained to a batch BO its pool did not hold
    # (WindowServer samples 1121f/1121i: gfx20_CmdDrawIndexed ... anv_batch_bo_create ... xe_gem_mmap).
    Edit("E-BO-WB-NO-CCS", XE + "xe_bo.c",
         "\tif (IS_DGFX(xe) && (bo->flags & XE_BO_FLAG_SYSTEM))\n\t\treturn false;\n\n\treturn true;\n}\n",
         "\tif (IS_DGFX(xe) && (bo->flags & XE_BO_FLAG_SYSTEM))\n\t\treturn false;\n\n"
         "\t/* BigSurf E-BO-WB-NO-CCS: Linux v7.3 xe_bo_needs_ccs_pages; no PAT entry here pairs WB with compression */\n"
         "\tif (bo->cpu_caching == DRM_XE_GEM_CPU_CACHING_WB)\n\t\treturn false;\n\n\treturn true;\n}\n",
         1, "a write-back cached BO has no CCS pages and no CCS clear job", "Linux v7.3 xe_bo_needs_ccs_pages; #880 draw blocked in a batch BO map"),
    # ---- #107 xe display S0b: LinuxKPI headers display is the first user of --------------------------------------
    # iosys_map_wr: `_type val = (_val)` self-initialises when the caller's argument is also named val
    # (xe/display/xe_dsb_buffer.c:22, intel_dsb_buffer_write), so every DSB command word was indeterminate. Linux
    # names its temporaries val_; the in-place rename keeps every line where it was.
    Edit("E-LKPI-IOSYS", LKPI_INC + "iosys-map.h",
         '#define\tiosys_map_rd(_ism, _off, _type) ({\t\t\t\t\\\n\t_type val;\t\t\t\t\t\t\t\\\n\tif ((_ism)->is_iomem) {\t\t\t\t\t\t\\\n\t\tvoid *addr = (_ism)->vaddr_iomem + (_off);\t\t\\\n\t\tval = _Generic(val,\t\t\t\t\t\\\n\t\t    uint8_t : readb(addr),\t\t\t\t\\\n\t\t    uint16_t: readw(addr),\t\t\t\t\\\n\t\t    uint32_t: readl(addr),\t\t\t\t\\\n\t\t    uint64_t: _iosys_map_readq(addr));\t\t\t\\\n\t} else\t\t\t\t\t\t\t\t\\\n\t\tval = READ_ONCE(*(_type *)((_ism)->vaddr + (_off)));\t\\\n\tval;\t\t\t\t\t\t\t\t\\\n})\n#define\tiosys_map_wr(_ism, _off, _type, _val) ({\t\t\t\\\n\t_type val = (_val);\t\t\t\t\t\t\\\n\tif ((_ism)->is_iomem) {\t\t\t\t\t\t\\\n\t\tvoid *addr = (_ism)->vaddr_iomem + (_off);\t\t\\\n\t\t_Generic(val,\t\t\t\t\t\t\\\n\t\t    uint8_t : writeb(val, addr),\t\t\t\\\n\t\t    uint16_t: writew(val, addr),\t\t\t\\\n\t\t    uint32_t: writel(val, addr),\t\t\t\\\n\t\t    uint64_t: _iosys_map_writeq(val, addr));\t\t\\\n\t} else\t\t\t\t\t\t\t\t\\\n\t\tWRITE_ONCE(*(_type *)((_ism)->vaddr + (_off)), val);\t\\\n})\n\n#define\tiosys_map_rd_field(_ism, _off, _type, _field) ({\t\t\\\n\t_type *s;\t\t\t\t\t\t\t\\\n\tiosys_map_rd(_ism, (_off) + offsetof(_type, _field),\t\t\\\n\t    __typeof(s->_field));\t\t\t\t\t\\\n})\n#define\tiosys_map_wr_field(_ism, _off, _type, _field, _val) ({\t\t\\\n\t_type *s;\t\t\t\t\t\t\t\\\n\tiosys_map_wr(_ism, (_off) + offsetof(_type, _field),\t\t\\\n\t    __typeof(s->_field), _val);\t\t\t\t\t\\\n})\n',
         '#define\tiosys_map_rd(_ism, _off, _type) ({ /* BigSurf E-LKPI-IOSYS: temporaries renamed; a caller argument named val, addr or s was shadowed */ \\\n\t_type __iosys_val;\t\t\t\t\t\t\t\\\n\tif ((_ism)->is_iomem) {\t\t\t\t\t\t\\\n\t\tvoid *__iosys_addr = (_ism)->vaddr_iomem + (_off);\t\t\\\n\t\t__iosys_val = _Generic(__iosys_val,\t\t\t\t\t\\\n\t\t    uint8_t : readb(__iosys_addr),\t\t\t\t\\\n\t\t    uint16_t: readw(__iosys_addr),\t\t\t\t\\\n\t\t    uint32_t: readl(__iosys_addr),\t\t\t\t\\\n\t\t    uint64_t: _iosys_map_readq(__iosys_addr));\t\t\t\\\n\t} else\t\t\t\t\t\t\t\t\\\n\t\t__iosys_val = READ_ONCE(*(_type *)((_ism)->vaddr + (_off)));\t\\\n\t__iosys_val;\t\t\t\t\t\t\t\t\\\n})\n#define\tiosys_map_wr(_ism, _off, _type, _val) ({\t\t\t\\\n\t_type __iosys_val = (_val);\t\t\t\t\t\t\\\n\tif ((_ism)->is_iomem) {\t\t\t\t\t\t\\\n\t\tvoid *__iosys_addr = (_ism)->vaddr_iomem + (_off);\t\t\\\n\t\t_Generic(__iosys_val,\t\t\t\t\t\t\\\n\t\t    uint8_t : writeb(__iosys_val, __iosys_addr),\t\t\t\\\n\t\t    uint16_t: writew(__iosys_val, __iosys_addr),\t\t\t\\\n\t\t    uint32_t: writel(__iosys_val, __iosys_addr),\t\t\t\\\n\t\t    uint64_t: _iosys_map_writeq(__iosys_val, __iosys_addr));\t\t\\\n\t} else\t\t\t\t\t\t\t\t\\\n\t\tWRITE_ONCE(*(_type *)((_ism)->vaddr + (_off)), __iosys_val);\t\\\n})\n\n#define\tiosys_map_rd_field(_ism, _off, _type, _field) ({\t\t\\\n\t_type *__iosys_s;\t\t\t\t\t\t\t\\\n\tiosys_map_rd(_ism, (_off) + offsetof(_type, _field),\t\t\\\n\t    __typeof(__iosys_s->_field));\t\t\t\t\t\\\n})\n#define\tiosys_map_wr_field(_ism, _off, _type, _field, _val) ({\t\t\\\n\t_type *__iosys_s;\t\t\t\t\t\t\t\\\n\tiosys_map_wr(_ism, (_off) + offsetof(_type, _field),\t\t\\\n\t    __typeof(__iosys_s->_field), _val);\t\t\t\t\t\\\n})\n',
         1, "iosys_map rd/wr temporaries do not shadow caller arguments", "#107 S0b; clang -Wuninitialized xe_dsb_buffer.c:22"),
    # read_poll_timeout/readx_poll_timeout (intel_ddi.c:2316 FEC status, drm_dp_helper.c:885 MST payload status):
    # the FreeBSD form computed the deadline with microtime + timevaladd, which bound XNU's timevaladd (kpi-allow
    # bans it) on the wall clock, and timed out without the final read Linux makes.
    Edit("E-LKPI-IOPOLL", LKPI_INC + "iopoll.h", '#include <linux/delay.h>\n', '#include <linux/delay.h>\n#include <linux/ktime.h>\t/* BigSurf E-LKPI-IOPOLL: ktime_get for the deadline */\n',
         1, "ktime deadline for read_poll_timeout", "#107 S0b; Linux 6.14 include/linux/iopoll.h semantics"),
    Edit("E-LKPI-IOPOLL", LKPI_INC + "iopoll.h",
         '#define\tread_poll_timeout(_pollfp, _var, _cond, _us, _to, _early_sleep, ...)\t\\\n({\t\t\t\t\t\t\t\t\t\t\\\n\tstruct timeval __now, __end;\t\t\t\t\t\t\\\n\tif (_to) {\t\t\t\t\t\t\t\t\\\n\t\t__end.tv_sec = (_to) / USEC_PER_SEC;\t\t\t\t\\\n\t\t__end.tv_usec = (_to) % USEC_PER_SEC;\t\t\t\t\\\n\t\tmicrotime(&__now);\t\t\t\t\t\t\\\n\t\ttimevaladd(&__end, &__now);\t\t\t\t\t\\\n\t}\t\t\t\t\t\t\t\t\t\\\n\t\t\t\t\t\t\t\t\t\t\\\n\tif ((_early_sleep) && (_us) > 0)\t\t\t\t\t\\\n\t\tusleep_range(_us, _us);\t\t\t\t\t\t\\\n\tdo {\t\t\t\t\t\t\t\t\t\\\n\t\t(_var) = _pollfp(__VA_ARGS__);\t\t\t\t\t\\\n\t\tif (_cond)\t\t\t\t\t\t\t\\\n\t\t\tbreak;\t\t\t\t\t\t\t\\\n\t\tif (_to) {\t\t\t\t\t\t\t\\\n\t\t\tmicrotime(&__now);\t\t\t\t\t\\\n\t\t\tif (timevalcmp(&__now, &__end, >))\t\t\t\\\n\t\t\t\tbreak;\t\t\t\t\t\t\\\n\t\t}\t\t\t\t\t\t\t\t\\\n\t\tif ((_us) != 0)\t\t\t\t\t\t\t\\\n\t\t\tusleep_range(_us, _us);\t\t\t\t\t\\\n\t} while (1);\t\t\t\t\t\t\t\t\\\n\t(_cond) ? 0 : (-ETIMEDOUT);\t\t\t\t\t\t\\\n})\n\n#define readx_poll_timeout(_pollfp, _addr, _var, _cond, _us, _to)\t\t\\\n\tread_poll_timeout(_pollfp, _var, _cond, _us, _to, false, _addr)\n\n#define\tread_poll_timeout_atomic(_pollfp, _var, _cond, _us, _to, _early_sleep, ...)\t\\\n({\t\t\t\t\t\t\t\t\t\t\\\n\tstruct timeval __now, __end;\t\t\t\t\t\t\\\n\tif (_to) {\t\t\t\t\t\t\t\t\\\n\t\t__end.tv_sec = (_to) / USEC_PER_SEC;\t\t\t\t\\\n\t\t__end.tv_usec = (_to) % USEC_PER_SEC;\t\t\t\t\\\n\t\tmicrotime(&__now);\t\t\t\t\t\t\\\n\t\ttimevaladd(&__end, &__now);\t\t\t\t\t\\\n\t}\t\t\t\t\t\t\t\t\t\\\n\t\t\t\t\t\t\t\t\t\t\\\n\tif ((_early_sleep) && (_us) > 0)\t\t\t\t\t\\\n\t\tDELAY(_us);\t\t\t\t\t\t\t\\\n\tdo {\t\t\t\t\t\t\t\t\t\\\n\t\t(_var) = _pollfp(__VA_ARGS__);\t\t\t\t\t\\\n\t\tif (_cond)\t\t\t\t\t\t\t\\\n\t\t\tbreak;\t\t\t\t\t\t\t\\\n\t\tif (_to) {\t\t\t\t\t\t\t\\\n\t\t\tmicrotime(&__now);\t\t\t\t\t\\\n\t\t\tif (timevalcmp(&__now, &__end, >))\t\t\t\\\n\t\t\t\tbreak;\t\t\t\t\t\t\\\n\t\t}\t\t\t\t\t\t\t\t\\\n\t\tif ((_us) != 0)\t\t\t\t\t\t\t\\\n\t\t\tDELAY(_us);\t\t\t\t\t\t\\\n\t} while (1);\t\t\t\t\t\t\t\t\\\n\t(_cond) ? 0 : (-ETIMEDOUT);\t\t\t\t\t\t\\\n})\n\n',
         '/* BigSurf E-LKPI-IOPOLL: Linux semantics. The deadline is on the monotonic clock (ktime_get, not microtime,\n * whose wall-clock steps and XNU timeval ABI the FreeBSD form used through timevaladd), and the condition is read\n * once more after the deadline passes, so a poller delayed past its deadline does not report a timeout for a\n * condition that has become true. sleep_us sleeps between reads; the atomic form busy-waits (udelay). */\n#define\t__bsxe_poll_timeout(_pollfp, _var, _cond, _us, _to, _early, _atomic, ...) ({ \\\n\tuint64_t __bsxe_to_us = (_to);\t\t\t\t\t\t\\\n\tunsigned long __bsxe_us = (_us);\t\t\t\t\t\\\n\tktime_t __bsxe_end = ktime_add_us(ktime_get(), __bsxe_to_us);\t\t\\\n\t\t\t\t\t\t\t\t\t\t\\\n\tif ((_early) && __bsxe_us != 0) {\t\t\t\t\t\\\n\t\tif (_atomic)\t\t\t\t\t\t\t\\\n\t\t\tudelay(__bsxe_us);\t\t\t\t\t\\\n\t\telse\t\t\t\t\t\t\t\t\\\n\t\t\tusleep_range((__bsxe_us >> 2) + 1, __bsxe_us);\t\t\\\n\t}\t\t\t\t\t\t\t\t\t\\\n\tfor (;;) {\t\t\t\t\t\t\t\t\\\n\t\t(_var) = _pollfp(__VA_ARGS__);\t\t\t\t\t\\\n\t\tif (_cond)\t\t\t\t\t\t\t\\\n\t\t\tbreak;\t\t\t\t\t\t\t\\\n\t\tif (__bsxe_to_us != 0 &&\t\t\t\t\t\\\n\t\t    ktime_compare(ktime_get(), __bsxe_end) > 0) {\t\t\\\n\t\t\t(_var) = _pollfp(__VA_ARGS__);\t\t\t\t\\\n\t\t\tbreak;\t\t\t\t\t\t\t\\\n\t\t}\t\t\t\t\t\t\t\t\\\n\t\tif (__bsxe_us != 0) {\t\t\t\t\t\t\\\n\t\t\tif (_atomic)\t\t\t\t\t\t\\\n\t\t\t\tudelay(__bsxe_us);\t\t\t\t\\\n\t\t\telse\t\t\t\t\t\t\t\\\n\t\t\t\tusleep_range((__bsxe_us >> 2) + 1, __bsxe_us);\t\\\n\t\t}\t\t\t\t\t\t\t\t\\\n\t}\t\t\t\t\t\t\t\t\t\\\n\t(_cond) ? 0 : (-ETIMEDOUT);\t\t\t\t\t\t\\\n})\n\n#define\tread_poll_timeout(_pollfp, _var, _cond, _us, _to, _early_sleep, ...)\t\\\n\t__bsxe_poll_timeout(_pollfp, _var, _cond, _us, _to, _early_sleep, 0, ##__VA_ARGS__)\n\n#define readx_poll_timeout(_pollfp, _addr, _var, _cond, _us, _to)\t\t\\\n\tread_poll_timeout(_pollfp, _var, _cond, _us, _to, false, _addr)\n\n#define\tread_poll_timeout_atomic(_pollfp, _var, _cond, _us, _to, _early_sleep, ...)\t\\\n\t__bsxe_poll_timeout(_pollfp, _var, _cond, _us, _to, _early_sleep, 1, ##__VA_ARGS__)\n\n',
         1, "Linux read_poll_timeout semantics on the monotonic clock", "#107 S0b; Linux 6.14 include/linux/iopoll.h semantics"),
    # ---- #107 xe display S1: vblank evasion runs with interrupts on (comment only; intel_crtc.c is built in disp) ---
    Edit("E-DISP-EVADE", DRM + "i915/display/intel_crtc.c",
         '#ifdef __linux__\n\tlocal_irq_disable();\n#endif\n\n\tcrtc->debug.min_vbl = evade.min;\n',
         '\t/* BigSurf E-DISP-EVADE: interrupts stay on here, as drm-kmod builds it (coordinator decision, #107). The\n\t * shim\'s spinlock_t is an XNU lck_mtx (LinuxKPI MTX_DEF, nmx_lock.c), and this window takes event_lock and\n\t * vbl_lock, which the vblank handler thread takes too, so Linux\'s interrupts-off window cannot be reproduced\n\t * without converting DRM core locks shared with d2. Plain plane flips go through the DSB, which evades in\n\t * hardware (intel_display.c use_dsb). intel_pipe_update_end still detects a missed window and logs\n\t * "Atomic update failure on pipe X" with drm_err, which reaches the debug.bigsurfxe_log ring (E-LKPI-KMSG-DEV):\n\t * the count of those lines is the S4 measure. */\n#ifdef __linux__\n\tlocal_irq_disable();\n#endif\n\n\tcrtc->debug.min_vbl = evade.min;\n',
         1, "vblank evasion keeps interrupts on; atomic update failures are logged", "#107 S1 decision 1"),
    # ---- #107 xe display S2 B3: display parameter defaults (header reached by the display code only, profile disp) --
    # intel_display_modparams is static in intel_display_params.c, so the defaults change where they are declared.
    Edit("E-DISP-PARAMS", DRM + "i915/display/intel_display_params.h",
         '\tparam(bool, enable_dp_mst, true, 0600) \\\n',
         '\tparam(bool, enable_dp_mst, false /* BigSurf E-DISP-PARAMS: SST only until S6; connectors stay fixed */, 0600) \\\n',
         1, "MST off: the four framebuffer slots map to fixed connectors", "#107 S2 PLAN-s2-bridge.md 1.4"),
    Edit("E-DISP-PARAMS", DRM + "i915/display/intel_display_params.h",
         '\tparam(int, enable_psr, -1, 0600) \\\n',
         '\tparam(int, enable_psr, 0 /* BigSurf E-DISP-PARAMS: PSR off until S4 decides */, 0600) \\\n',
         1, "PSR off until S4", "#107 S2 PLAN-s2-bridge.md 1.4"),
    # #868: Linux's DRRS stays as it is (intel_dp_drrs_compute_config: a fixed mode with the active timing at a lower
    # clock, seamless VBT, no VRR, no PSR). The panel's modes give it no such mode, so it never engages there; the
    # report counts each switch so a boot shows it (glue/xe/bsxe_display_xe.c bsxe_display_drrs_switched).
    Edit("E-DISP-DRRS-COUNT", DRM + "i915/display/intel_drrs.c",
         '#include "intel_panel.h"\n',
         '#include "intel_panel.h"\n\n'
         '/* BigSurf E-DISP-DRRS-COUNT: the display report\'s DRRS switch counts (glue/xe/bsxe_display_xe.c) */\n'
         'void bsxe_display_drrs_switched(int pipe, int low);\n',
         1, "declaration of the DRRS switch hook", "#868"),
    Edit("E-DISP-DRRS-COUNT", DRM + "i915/display/intel_drrs.c",
         '\tcrtc->drrs.refresh_rate = refresh_rate;\n}\n',
         '\tcrtc->drrs.refresh_rate = refresh_rate;\n'
         '\tbsxe_display_drrs_switched(crtc->pipe, refresh_rate == DRRS_REFRESH_RATE_LOW);\t/* BigSurf E-DISP-DRRS-COUNT: the report\'s switch count */\n}\n',
         1, "count DRRS switches for the display report", "#868"),
    # ---- #107 xe display S2 B4: the firmware plane scans DisplayEarly's RAM block (xe/display, profile disp) --------
    Edit("E-DISP-INIT", XE + "display/xe_plane_initial.c",
         'static bool\nintel_alloc_initial_plane_obj(struct intel_crtc *crtc,\n',
         '/* BigSurf E-DISP-INIT: adopts a plane that scans DisplayEarly\'s RAM block (glue/xe/bsxe_kms_fb.c) */\n'
         'bool bsxe_initial_plane_fb(struct xe_device *xe, struct intel_initial_plane_config *plane_config,\n'
         '\t\t\t   struct drm_framebuffer *fb, struct drm_mode_fb_cmd2 *mode_cmd);\n\n'
         'static bool\nintel_alloc_initial_plane_obj(struct intel_crtc *crtc,\n',
         1, "declaration of the RAM-block adoption hook", "#107 S2 PLAN-s2-bridge.md 4"),
    Edit("E-DISP-INIT", XE + "display/xe_plane_initial.c",
         '\tbo = initial_plane_bo(xe, plane_config);\n\tif (!bo)\n\t\treturn false;\n',
         '\t/* BigSurf E-DISP-INIT: a plane in the published RAM scanout block keeps its pages (section 4 T1) */\n'
         '\tif (bsxe_initial_plane_fb(xe, plane_config, fb, &mode_cmd))\n\t\treturn true;\n\n'
         '\tbo = initial_plane_bo(xe, plane_config);\n\tif (!bo)\n\t\treturn false;\n',
         1, "the firmware plane on DisplayEarly's RAM block is adopted, not dropped", "#107 S2 PLAN-s2-bridge.md 4"),
    # ---- #47 xe internal I2: which backlight functions Linux installed, for the bridge (i915/display, profile disp) --
    # The function tables are static; the bridge's backlightInfo and the display report name the path Linux chose
    # (PLAN-xe-internal.md 4.1: PCH PWM or VESA eDP AUX), so each file answers for its own tables.
    Edit("E-DISP-BLKIND-PWM", DRM + "i915/display/intel_backlight.c",
         '/* Set up chip specific backlight functions */\n',
         '/* BigSurf E-DISP-BLKIND-PWM: true when the panel runs the PWM functions (glue/xe/bsxe_kms_fb.c) */\n'
         'bool bsxe_backlight_is_pwm(const struct intel_panel *panel);\n'
         'bool bsxe_backlight_is_pwm(const struct intel_panel *panel)\n{\n'
         '\treturn panel->backlight.funcs == &pwm_bl_funcs;\n}\n\n'
         '/* Set up chip specific backlight functions */\n',
         1, "names the PWM backlight path for the bridge", "#47 PLAN-xe-internal.md 2.5 I2, 4.1"),
    # ---- #1041: Linux 7.3's DC6-allowed count, which the vendored display code predates ---------------------------
    # Display 14+ has no DC6 entry counter. Linux 7.3 gen9_set_dc_state (intel_display_power_well.c) brackets every
    # span with DC6 enabled by intel_dmc_update_dc6_allowed_count and counts the DC5 entries inside it; the standby
    # snapshot reports that count. Same two call sites and the same order around the DC_STATE_EN write.
    Edit("E-DISP-DC6-ALLOWED", DRM + "i915/display/intel_display_power_well.c",
         'void gen9_set_dc_state(struct intel_display *display, u32 state)\n{\n',
         '/* BigSurf E-DISP-DC6-ALLOWED: Linux 7.3 intel_dmc_update_dc6_allowed_count (glue/xe/bsxe_display_xe.c) */\n'
         'void bsxe_dc6_allowed_update(struct intel_display *display, bool start_tracking);\n'
         'void gen9_set_dc_state(struct intel_display *display, u32 state)\n{\n'
         '\tbool dc6_was_enabled, enable_dc6;\n',
         1, "counts DC5 entries while DC6 is enabled, as Linux 7.3", "#1041 refs/linux intel_display_power_well.c gen9_set_dc_state"),
    Edit("E-DISP-DC6-ALLOWED", DRM + "i915/display/intel_display_power_well.c",
         '\tval &= ~mask;\n\tval |= state;\n\n\tgen9_write_dc_state(display, val);\n\n'
         '\tpower_domains->dc_state = val & mask;\n',
         '\t/* BigSurf E-DISP-DC6-ALLOWED: Linux 7.3 intel_dmc_update_dc6_allowed_count around the write */\n'
         '\tenable_dc6 = state & DC_STATE_EN_UPTO_DC6;\n'
         '\tdc6_was_enabled = power_domains->dc_state & DC_STATE_EN_UPTO_DC6;\n'
         '\tif (!dc6_was_enabled && enable_dc6)\n\t\tbsxe_dc6_allowed_update(display, true);\n\n'
         '\tval &= ~mask;\n\tval |= state;\n\n\tgen9_write_dc_state(display, val);\n\n'
         '\tif (!enable_dc6 && dc6_was_enabled)\n\t\tbsxe_dc6_allowed_update(display, false);\n\n'
         '\tpower_domains->dc_state = val & mask;\n',
         1, "counts DC5 entries while DC6 is enabled, as Linux 7.3", "#1041 refs/linux intel_display_power_well.c gen9_set_dc_state"),
    Edit("E-DISP-BLKIND-AUX", DRM + "i915/display/intel_dp_aux_backlight.c",
         'int intel_dp_aux_init_backlight_funcs(struct intel_connector *connector)\n',
         '/* BigSurf E-DISP-BLKIND-AUX: 2 VESA, 3 Intel HDR DPCD backlight, else 0 (glue/xe/bsxe_kms_fb.c) */\n'
         'int bsxe_backlight_aux_kind(const struct intel_panel *panel);\n'
         'int bsxe_backlight_aux_kind(const struct intel_panel *panel)\n{\n'
         '\treturn panel->backlight.funcs == &intel_dp_vesa_bl_funcs ? 2 :\n'
         '\t       panel->backlight.funcs == &intel_dp_hdr_bl_funcs ? 3 : 0;\n}\n\n'
         'int intel_dp_aux_init_backlight_funcs(struct intel_connector *connector)\n',
         1, "names the DPCD backlight path for the bridge", "#47 PLAN-xe-internal.md 2.5 I2, 4.1"),
    # #627: the XDR's 5K at 69 Hz (8 bpc, one pipe, no DSC) joins the EDID's modes in get_modes, so the probe helper
    # validates it as it validates them (drm_mode_validate_driver, intel_dp_mode_valid). The mode and the sinks that
    # get it are in glue/display/bsxe_ext_modes.c; eDP and other sinks get nothing.
    Edit("E-KMS-EXTRA-MODES", DRM + "i915/display/intel_dp.c",
         'static int intel_dp_get_modes(struct drm_connector *_connector)\n',
         '/* BigSurf E-KMS-EXTRA-MODES: glue/display/bsxe_ext_modes.c, the XDR\'s 5K at 69 Hz (#627) */\n'
         'int bsxe_kms_dp_extra_modes(struct drm_connector *connector);\n\n'
         'static int intel_dp_get_modes(struct drm_connector *_connector)\n',
         1, "declaration of the extra-mode hook", "#627"),
    Edit("E-KMS-EXTRA-MODES", DRM + "i915/display/intel_dp.c",
         '\tnum_modes = drm_edid_connector_add_modes(&connector->base);\n',
         '\tnum_modes = drm_edid_connector_add_modes(&connector->base);\n'
         '\t/* BigSurf E-KMS-EXTRA-MODES: modes the sink runs that its EDID does not list (#627) */\n'
         '\tnum_modes += bsxe_kms_dp_extra_modes(&connector->base);\n',
         1, "the XDR's 5K at 69 Hz after the EDID's modes", "#627"),
    # The VSC SDP's dynamic-range bit for HDR10 (#1028). The vendored intel_dp_compute_vsc_colorimetry marks every stream
    # CTA range (limited, 64-940 at 10 bits). Linux at the commit pinned in refs.lock marks RGB as VESA range (full)
    # unless the pipe runs limited range (intel_dp_compute_vsc_colorimetry, intel_dp.c:3093-3098). With Broadcast
    # RGB at its default, Automatic, the pipe is full range for every mode that is not a CEA mode
    # (intel_dp_limited_color_range), which is each of the XDR's 5K modes, and macOS composes full-range ST 2084
    # pixels. The unedited tree then tells the sink to expand a range the pixels do not have: crushed blacks and
    # clipped highlights. The bit is sent only with colorimetry in the VSC SDP, so only HDR10 heads see the edit.
    Edit("E-DISP-VSC-RANGE", DRM + "i915/display/intel_dp.c",
         '\t/* all YCbCr are always limited range */\n'
         '\tvsc->dynamic_range = DP_DYNAMIC_RANGE_CTA;\n',
         '\t/* BigSurf E-DISP-VSC-RANGE: as Linux at the pinned commit (intel_dp_compute_vsc_colorimetry): RGB is VESA\n'
         '\t * range unless the pipe runs limited range; all YCbCr formats are always limited range (#1028) */\n'
         '\tif (vsc->pixelformat == DP_PIXELFORMAT_RGB)\n'
         '\t\tvsc->dynamic_range = crtc_state->limited_color_range ?\n'
         '\t\t\tDP_DYNAMIC_RANGE_CTA : DP_DYNAMIC_RANGE_VESA;\n'
         '\telse\n'
         '\t\tvsc->dynamic_range = DP_DYNAMIC_RANGE_CTA;\n',
         1, "VSC SDP dynamic range VESA for full-range RGB, as pinned Linux", "#1028"),
    # ---- #47 xe internal I3: display steps for the report, gate GD and the teardown refusal (xe/display, disp) ------
    Edit("E-DISP-STEP", XE + "display/xe_display.c",
         '#include "xe_module.h"\n',
         '#include "xe_module.h"\n'
         '/* BigSurf E-DISP-STEP: display steps for BigSurfXe (glue/xnu/display, glue/include/bsxe_display.h) */\n'
         '#include "bsxe_display.h"\n',
         1, "declaration of the display-step hook", "#47 PLAN-xe-internal.md 2.5 G6-G8"),
    Edit("E-DISP-STEP", XE + "display/xe_display.c",
         '\tif (!xe->info.probe_display)\n\t\treturn 0;\n\n\tintel_display_driver_early_probe(display);\n',
         '\tif (!xe->info.probe_display)\n\t\treturn 0;\n\n'
         '\t/* BigSurf E-DISP-STEP: the first display register writes follow */\n'
         '\tbsxe_display_step(xe, BSXE_DISPLAY_STEP_NOIRQ, 0);\n'
         '\tintel_display_driver_early_probe(display);\n',
         1, "step noirq", "#47 PLAN-xe-internal.md 2.5 G7"),
    Edit("E-DISP-STEP", XE + "display/xe_display.c",
         '\tif (!xe->info.probe_display)\n\t\treturn 0;\n\n\terr = intel_display_driver_probe_nogem(display);\n',
         '\tif (!xe->info.probe_display)\n\t\treturn 0;\n\n'
         '\t/* BigSurf E-DISP-STEP: outputs, readout, sanitize and the initial plane follow */\n'
         '\tbsxe_display_step(xe, BSXE_DISPLAY_STEP_NOACCEL, 0);\n'
         '\terr = intel_display_driver_probe_nogem(display);\n',
         1, "step noaccel", "#47 PLAN-xe-internal.md 2.5 G8"),
    Edit("E-DISP-STEP", XE + "display/xe_display.c",
         '\tif (!xe->info.probe_display)\n\t\treturn 0;\n\n\treturn intel_display_driver_probe(display);\n',
         '\tif (!xe->info.probe_display)\n\t\treturn 0;\n\n'
         '\t/* BigSurf E-DISP-STEP: gate GD (operator hold before the initial commit), then the result */\n'
         '\tbsxe_display_step(xe, BSXE_DISPLAY_STEP_INIT, 0);\n'
         '\treturn bsxe_display_step(xe, BSXE_DISPLAY_STEP_DONE, intel_display_driver_probe(display));\n',
         1, "gate GD and the init result", "#47 PLAN-xe-internal.md 2.5 G6"),
    Edit("E-DISP-STEP", XE + "display/xe_display.c",
         '\tif (!xe->info.probe_display)\n\t\treturn;\n\n\tintel_hpd_poll_fini(xe);\n',
         '\tif (!xe->info.probe_display)\n\t\treturn;\n\n'
         '\t/* BigSurf E-DISP-STEP: Linux tears the display down */\n'
         '\tbsxe_display_step(xe, BSXE_DISPLAY_STEP_FINI, 0);\n'
         '\tintel_hpd_poll_fini(xe);\n',
         1, "step fini", "#47 PLAN-xe-internal.md 2.5 G7"),
    # ---- #108 xe internal: the initial commit's kind for the report (runbook B8 against prediction T9) ------------
    # ---- #108 xe internal R2: where a flip's synchronous commit spends its time (glue/xe/bsxe_kms_bridge.c
    # bsxe_kms_mark: a no-op unless the bridge is timing a flip; mark numbers are enum bsxe_kms_mark_id) ------------
    Edit("E-KMS-MARK", DRM + "i915/display/intel_display.c",
         'int intel_atomic_commit(struct drm_device *dev, struct drm_atomic_state *_state,\n',
         '/* BigSurf E-KMS-MARK: timestamps of a bridge flip\'s commit (glue/xe/bsxe_kms_bridge.c) */\n'
         'void bsxe_kms_mark(int mark);\n\n'
         'int intel_atomic_commit(struct drm_device *dev, struct drm_atomic_state *_state,\n',
         1, "declaration of the flip timing hook", "#108 R2 run 20261112T103611"),
    Edit("E-KMS-MARK", DRM + "i915/display/intel_display.c",
         '\tret = intel_atomic_prepare_commit(state);\n',
         '\t/* BigSurf E-KMS-MARK: commit entered (0), planes prepared (6) */\n'
         '\tbsxe_kms_mark(0);\n\tret = intel_atomic_prepare_commit(state);\n\tbsxe_kms_mark(6);\n',
         1, "marks around prepare_planes", "#108 R2 run 20261112T103611"),
    Edit("E-KMS-MARK", DRM + "i915/display/intel_display.c",
         '\tret = intel_atomic_setup_commit(state, nonblock);\n\tif (!ret)\n\t\tret = intel_atomic_swap_state(state);\n',
         '\tret = intel_atomic_setup_commit(state, nonblock);\n'
         '\t/* BigSurf E-KMS-MARK: setup done (7), state swapped (8) */\n\tbsxe_kms_mark(7);\n'
         '\tif (!ret)\n\t\tret = intel_atomic_swap_state(state);\n\tbsxe_kms_mark(8);\n',
         1, "marks around setup and swap", "#108 R2 run 20261112T103611"),
    # #702: the flip's check part (3 ms p99 against a 56 us median on the internal panel, runs I/J/E/G and R3/R4)
    # split at intel_atomic_check's own steps; mark numbers 9-14 are BSXE_KMS_MARK_CHECK_* (bsxe_kms_internal.h)
    Edit("E-KMS-MARK", DRM + "i915/display/intel_display.c",
         'int intel_atomic_check(struct drm_device *dev,\n',
         '/* BigSurf E-KMS-MARK: timestamps of a bridge flip\'s check (glue/xe/bsxe_kms_bridge.c) */\n'
         'void bsxe_kms_mark(int mark);\n\n'
         'int intel_atomic_check(struct drm_device *dev,\n',
         1, "declaration of the flip timing hook before the check", "#702"),
    Edit("E-KMS-MARK", DRM + "i915/display/intel_display.c",
         '\tif (!intel_display_driver_check_access(display))\n\t\treturn -ENODEV;\n\n'
         '\tfor_each_oldnew_intel_crtc_in_state(state, crtc, old_crtc_state,\n',
         '\tif (!intel_display_driver_check_access(display))\n\t\treturn -ENODEV;\n\n'
         '\tbsxe_kms_mark(9);	/* BigSurf E-KMS-MARK: check entered */\n'
         '\tfor_each_oldnew_intel_crtc_in_state(state, crtc, old_crtc_state,\n',
         1, "mark at the check's entry", "#702"),
    Edit("E-KMS-MARK", DRM + "i915/display/intel_display.c",
         '\tret = intel_atomic_check_planes(state);\n',
         '\tbsxe_kms_mark(10);	/* BigSurf E-KMS-MARK: modeset helper, config and joiner loops done */\n'
         '\tret = intel_atomic_check_planes(state);\n',
         1, "mark before the plane checks", "#702"),
    Edit("E-KMS-MARK", DRM + "i915/display/intel_display.c",
         '\tret = intel_compute_global_watermarks(state);\n',
         '\tbsxe_kms_mark(11);	/* BigSurf E-KMS-MARK: planes checked */\n'
         '\tret = intel_compute_global_watermarks(state);\n',
         1, "mark before the global state checks", "#702"),
    Edit("E-KMS-MARK", DRM + "i915/display/intel_display.c",
         '\tret = intel_pmdemand_atomic_check(state);\n',
         '\tbsxe_kms_mark(12);	/* BigSurf E-KMS-MARK: watermarks, bandwidth, cdclk (and modeset checks) done */\n'
         '\tret = intel_pmdemand_atomic_check(state);\n',
         1, "mark before pmdemand and the CRTC checks", "#702"),
    Edit("E-KMS-MARK", DRM + "i915/display/intel_display.c",
         '\tret = intel_fbc_atomic_check(state);\n',
         '\tbsxe_kms_mark(13);	/* BigSurf E-KMS-MARK: pmdemand and CRTC checks done */\n'
         '\tret = intel_fbc_atomic_check(state);\n',
         1, "mark before the fbc check", "#702"),
    Edit("E-KMS-MARK", DRM + "i915/display/intel_display.c",
         '\t\t\t\t      "modeset" : "fastset");\n\t}\n\n\treturn 0;\n\n fail:\n',
         '\t\t\t\t      "modeset" : "fastset");\n\t}\n\n'
         '\tbsxe_kms_mark(14);	/* BigSurf E-KMS-MARK: check returns 0 */\n'
         '\treturn 0;\n\n fail:\n',
         1, "mark at the check's return", "#702"),
    # #108 R2: xe_ggtt_map_bo encodes each PTE with pte_encode_bo -> xe_bo_addr -> xe_res_first_sg, which walks the
    # BO's sg table from its head for every page: quadratic in the table's length. An imported IOSurface comes in
    # page-sized runs (bsxe_kms_buf_map: one entry per physically contiguous run), so a 2880x1920 buffer (5,400 pages)
    # cost ~14.6M sg steps, ~70 ms (run 20261112T113501 pin-ptes 69.6 ms, the same loop in xe_fb_pin.c). Linux
    # v7.3's xe_ggtt_map_bo (refs/linux xe_ggtt.c:687-715) walks one cursor along the table; this is that walk for
    # system BOs, with the PTE flags taken from the first page's encoding (address and flag bits are disjoint).
    Edit("E-GGTT-MAP-CURSOR", XE + "xe_ggtt.c",
         '#include "xe_pm.h"\n#include "xe_sriov.h"\n',
         '#include "xe_pm.h"\n'
         '#include "xe_res_cursor.h"	/* BigSurf E-GGTT-MAP-CURSOR: the sg cursor of xe_ggtt_map_bo */\n'
         '#include "xe_sriov.h"\n',
         1, "header of the sg cursor", "#108 R2 run 20261112T113501; Linux v7.3 xe_ggtt_map_bo"),
    Edit("E-GGTT-MAP-CURSOR", XE + "xe_ggtt.c",
         '\tstart = bo->ggtt_node[ggtt->tile->id]->base.start;\n\n'
         '\tfor (offset = 0; offset < bo->size; offset += XE_PAGE_SIZE) {\n',
         '\tstart = bo->ggtt_node[ggtt->tile->id]->base.start;\n\n'
         '\t/* BigSurf E-GGTT-MAP-CURSOR: one walk of a system BO\'s sg table, as Linux v7.3 maps it */\n'
         '\tif (!xe_bo_is_vram(bo) && !xe_bo_is_stolen(bo)) {\n'
         '\t\tstruct xe_res_cursor cur;\n'
         '\t\tconst u64 flags = ggtt->pt_ops->pte_encode_bo(bo, 0, pat_index) ^ xe_bo_addr(bo, 0, XE_PAGE_SIZE);\n\n'
         '\t\tfor (xe_res_first_sg(xe_bo_sg(bo), 0, bo->size, &cur); cur.remaining; xe_res_next(&cur, XE_PAGE_SIZE))\n'
         '\t\t\tggtt->pt_ops->ggtt_set_pte(ggtt, start + bo->size - cur.remaining, flags | xe_res_dma(&cur));\n'
         '\t\treturn;\n'
         '\t}\n'
         '\tfor (offset = 0; offset < bo->size; offset += XE_PAGE_SIZE) {\n',
         1, "one sg walk per BO, not one per page", "#108 R2 run 20261112T113501; Linux v7.3 xe_ggtt_map_bo"),
    Edit("E-KMS-FLUSH", XE + "xe_ggtt.c",
         '\tif ((++ggtt->access_count % max_gtt_writes) == 0) {\n\t\txe_mmio_write32(mmio, GMD_ID, 0x0);\n',
         '\tif ((++ggtt->access_count % max_gtt_writes) == 0) {\n'
         '\t\t/* BigSurf E-KMS-FLUSH: the write-flush write timed while the bridge binds or flips */\n'
         '\t\tbsxe_kms_ggtt_flush(1);\n\t\txe_mmio_write32(mmio, GMD_ID, 0x0);\n\t\tbsxe_kms_ggtt_flush(0);\n',
         1, "times the LNL GGTT write-flush write", "#108 R2 run 20261112T113501"),
    Edit("E-KMS-FLUSH", XE + "xe_ggtt.c",
         'static void ggtt_update_access_counter(struct xe_ggtt *ggtt)\n',
         '/* BigSurf E-KMS-FLUSH: glue/xe/bsxe_ggtt_flush.c; a no-op outside the KMS bridge\'s timed binds and flips */\n'
         'void bsxe_kms_ggtt_flush(int begin);\n\n'
         'static void ggtt_update_access_counter(struct xe_ggtt *ggtt)\n',
         1, "declaration of the flush timing hook", "#108 R2 run 20261112T113501"),
    Edit("E-KMS-MARK-PIN", XE + "display/xe_fb_pin.c",
         '#include "xe_pm.h"\n',
         '#include "xe_pm.h"\n\n'
         '/* BigSurf E-KMS-MARK-PIN: timestamps of a bridge flip\'s framebuffer pin (glue/xe/bsxe_kms_bridge.c) */\n'
         'void bsxe_kms_mark(int mark);\n',
         1, "declaration of the flip timing hook", "#108 R2 run 20261112T103611"),
    Edit("E-KMS-MARK-PIN", XE + "display/xe_fb_pin.c",
         '\tret = ttm_bo_reserve(&bo->ttm, false, false, NULL);\n',
         '\t/* BigSurf E-KMS-MARK-PIN: pin entered (1) */\n\tbsxe_kms_mark(1);\n'
         '\tret = ttm_bo_reserve(&bo->ttm, false, false, NULL);\n',
         1, "mark: pin start", "#108 R2 run 20261112T103611"),
    Edit("E-KMS-MARK-PIN", XE + "display/xe_fb_pin.c",
         '\tvma->bo = bo;\n\tif (intel_fb_uses_dpt(&fb->base))\n',
         '\t/* BigSurf E-KMS-MARK-PIN: BO reserved, validated, pinned (2) */\n\tbsxe_kms_mark(2);\n'
         '\tvma->bo = bo;\n\tif (intel_fb_uses_dpt(&fb->base))\n',
         1, "mark: BO validated and pinned", "#108 R2 run 20261112T103611"),
    Edit("E-KMS-MARK-PIN", XE + "display/xe_fb_pin.c",
         '\t\t\tgoto out_unlock;\n\t\t}\n\n\t\tfor (x = 0; x < size; x += XE_PAGE_SIZE) {\n',
         '\t\t\tgoto out_unlock;\n\t\t}\n\n'
         '\t\t/* BigSurf E-KMS-MARK-PIN: GGTT node inserted (3) */\n\t\tbsxe_kms_mark(3);\n'
         '\t\tfor (x = 0; x < size; x += XE_PAGE_SIZE) {\n',
         1, "mark: GGTT node inserted", "#108 R2 run 20261112T103611"),
    Edit("E-KMS-MARK-PIN", XE + "display/xe_fb_pin.c",
         '\t\t\tggtt->pt_ops->ggtt_set_pte(ggtt, vma->node->base.start + x, pte);\n\t\t}\n',
         '\t\t\tggtt->pt_ops->ggtt_set_pte(ggtt, vma->node->base.start + x, pte);\n\t\t}\n'
         '\t\t/* BigSurf E-KMS-MARK-PIN: PTEs written (4) */\n\t\tbsxe_kms_mark(4);\n',
         1, "mark: PTEs written", "#108 R2 run 20261112T103611"),
    Edit("E-KMS-MARK-PIN", XE + "display/xe_fb_pin.c",
         '\txe_device_l2_flush(xe);\n\treturn vma;\n',
         '\txe_device_l2_flush(xe);\n\t/* BigSurf E-KMS-MARK-PIN: pin returns (5) */\n\tbsxe_kms_mark(5);\n\treturn vma;\n',
         1, "mark: pin end", "#108 R2 run 20261112T103611"),
    Edit("E-DISP-COMMIT", DRM + "i915/display/intel_display.c",
         'int intel_initial_commit(struct drm_device *dev)\n{\n',
         '/* BigSurf E-DISP-COMMIT: the initial commit\'s kind and result for BigSurfXe (glue/xe/bsxe_display_xe.c) */\n'
         'void bsxe_display_initial_commit(struct drm_atomic_state *state, int ret);\n\n'
         'int intel_initial_commit(struct drm_device *dev)\n{\n',
         1, "declaration of the initial-commit hook", "#108 PLAN-xe-internal.md 5.3"),
    Edit("E-DISP-COMMIT", DRM + "i915/display/intel_display.c",
         '\t\t\t\t}\n\t\t\t}\n\t\t}\n\t}\n\n\tret = drm_atomic_commit(state);\n\nout:\n',
         '\t\t\t\t}\n\t\t\t}\n\t\t}\n\t}\n\n\tret = drm_atomic_commit(state);\n'
         '\t/* BigSurf E-DISP-COMMIT: what the check decided for the active CRTC, and the result */\n'
         '\tbsxe_display_initial_commit(state, ret);\n\nout:\n',
         1, "records the initial commit kind", "#108 PLAN-xe-internal.md 5.3"),
    # ---- #121 B1: 60 Hz on the 120 Hz panel's timing (PLAN-seamless-120.md 2.3, profile disp) ----------------------
    # Stock 6.14 picks the fixed mode closest in refresh (the 60 Hz DTD, other htotal and clock: a full modeset).
    # Upstream (refs/linux intel_panel.c intel_panel_fixed_mode_vrr) picks the fixed mode that is VRR-compatible with
    # the CRTC's running mode when the commit forbids a modeset. The bridge names that base in the request itself
    # (every timing field and the clock of a fixed mode, a longer vtotal, both rates in the VRR range), so the same
    # choice holds for the claim, a wake and any commit; intel_panel_compute_config then stretches the fixed mode's
    # vtotal to the requested rate as it does today, and intel_vrr_compute_config's LRR makes the change a fastset.
    Edit("E-DISP-LRR", DRM + "i915/display/intel_panel.c",
         '\tconst struct drm_display_mode *fixed_mode, *best_mode = NULL;\n'
         '\tint vrefresh = drm_mode_vrefresh(mode);\n\n'
         '\tlist_for_each_entry(fixed_mode, &connector->panel.fixed_modes, head) {\n'
         '\t\tint fixed_mode_vrefresh = drm_mode_vrefresh(fixed_mode);\n\n'
         '\t\tif (is_best_fixed_mode(connector, vrefresh,\n',
         '\tconst struct drm_display_mode *fixed_mode, *best_mode = NULL;\n'
         '\tint vrefresh = drm_mode_vrefresh(mode);\n\n'
         '\t/* BigSurf E-DISP-LRR: a request that is a fixed mode with a longer vblank names that fixed mode as its\n'
         '\t * base when both rates are in the VRR range (upstream intel_panel_fixed_mode_vrr with the request as the\n'
         '\t * reference mode) */\n'
         '\tlist_for_each_entry(fixed_mode, &connector->panel.fixed_modes, head) {\n'
         '\t\tif (mode->clock == fixed_mode->clock && mode->vtotal > fixed_mode->vtotal &&\n'
         '\t\t    mode->hdisplay == fixed_mode->hdisplay && mode->hsync_start == fixed_mode->hsync_start &&\n'
         '\t\t    mode->hsync_end == fixed_mode->hsync_end && mode->htotal == fixed_mode->htotal &&\n'
         '\t\t    mode->hskew == fixed_mode->hskew && mode->vdisplay == fixed_mode->vdisplay &&\n'
         '\t\t    mode->vsync_start == fixed_mode->vsync_start && mode->vsync_end == fixed_mode->vsync_end &&\n'
         '\t\t    drm_mode_match(mode, fixed_mode, DRM_MODE_MATCH_FLAGS | DRM_MODE_MATCH_3D_FLAGS) &&\n'
         '\t\t    intel_vrr_is_in_range(connector, vrefresh) &&\n'
         '\t\t    intel_vrr_is_in_range(connector, drm_mode_vrefresh(fixed_mode)))\n'
         '\t\t\treturn fixed_mode;\n'
         '\t}\n\n'
         '\tlist_for_each_entry(fixed_mode, &connector->panel.fixed_modes, head) {\n'
         '\t\tint fixed_mode_vrefresh = drm_mode_vrefresh(fixed_mode);\n\n'
         '\t\tif (is_best_fixed_mode(connector, vrefresh,\n',
         1, "a fixed mode with a stretched vblank keeps that fixed mode as its base (LRR fastset)",
         "#121 B1, PLAN-seamless-120.md 2.3"),
    # ---- #121 B2b: why Linux decided modeset for a bridge check or rate change (profile disp) -----------------------
    # intel_pipe_config_compare prints the first field a fastset fails on through drm_dbg_kms only (debug is off on
    # the Surface). While the bridge notes one of its own checks or rate commits (glue/xe/bsxe_kms_fb.c
    # bsxe_kms_fastset_note), the fastset printer also writes into the bridge's note, and intel_crtc_check_fastset
    # records the LRR inputs; otherwise the printer is Linux's own and nothing is recorded.
    Edit("E-DISP-FASTSET", DRM + "i915/display/intel_display.c",
         'static void __printf(5, 6)\npipe_config_mismatch(struct drm_printer *p, bool fastset,\n',
         '/* BigSurf E-DISP-FASTSET: the bridge\'s note of a fastset decision (glue/xe/bsxe_kms_fb.c) */\n'
         'struct drm_printer bsxe_kms_fastset_printer(struct drm_printer inner);\n'
         'void bsxe_kms_fastset_vrr(int old_in_range, int new_in_range, int update_lrr);\n\n'
         'static void __printf(5, 6)\npipe_config_mismatch(struct drm_printer *p, bool fastset,\n',
         1, "declarations of the fastset note hooks", "#121 B2b"),
    Edit("E-DISP-FASTSET", DRM + "i915/display/intel_display.c",
         '\tif (fastset)\n\t\tp = drm_dbg_printer(&dev_priv->drm, DRM_UT_KMS, NULL);\n'
         '\telse\n\t\tp = drm_err_printer(&dev_priv->drm, NULL);\n',
         '\tif (fastset) /* BigSurf E-DISP-FASTSET: the bridge\'s note also gets the fastset mismatch */\n'
         '\t\tp = bsxe_kms_fastset_printer(drm_dbg_printer(&dev_priv->drm, DRM_UT_KMS, NULL));\n'
         '\telse\n\t\tp = drm_err_printer(&dev_priv->drm, NULL);\n',
         1, "the fastset mismatch reaches the bridge's note", "#121 B2b"),
    Edit("E-DISP-FASTSET", DRM + "i915/display/intel_display.c",
         '\t/* only allow LRR when the timings stay within the VRR range */\n'
         '\tif (old_crtc_state->vrr.in_range != new_crtc_state->vrr.in_range)\n'
         '\t\tnew_crtc_state->update_lrr = false;\n',
         '\t/* only allow LRR when the timings stay within the VRR range */\n'
         '\tif (old_crtc_state->vrr.in_range != new_crtc_state->vrr.in_range)\n'
         '\t\tnew_crtc_state->update_lrr = false;\n'
         '\t/* BigSurf E-DISP-FASTSET: the LRR inputs of the compare, for the bridge\'s note */\n'
         '\tbsxe_kms_fastset_vrr(old_crtc_state->vrr.in_range, new_crtc_state->vrr.in_range,\n'
         '\t\t\t     new_crtc_state->update_lrr);\n',
         1, "the LRR inputs reach the bridge's note", "#121 B2b"),
    # ---- #839 VRR7: F2's floor and the push count ----------------------------------------------------------------
    # F2 (bigsurf-xe-display-vrr) runs the panel with VRR on while macOS keeps a fixed 120 Hz; the floor is
    # BSXE_KMS_VRR_FLOOR_HZ (54 Hz, #977), so vmax is that rate's vtotal (4444 lines on the panel's 120 Hz timing)
    # instead of the EDID minimum's (30 Hz, 8000); a mode at or under 60 Hz keeps a 60 Hz floor and so no range. While the bridge names a floor for the connector's head (glue/xe/bsxe_kms_bridge.c bsxe_kms_vrr_floor_hz)
    # and the CRTC has vrr_enabled, vmax is computed with that floor exactly as Linux computes it with min_vfreq; a
    # floor at or below min_vfreq, or none (every boot without the switch, and the macOS VRR twin), leaves Linux's.
    Edit("E-DISP-VRR-FLOOR", DRM + "i915/display/intel_vrr.c",
         '#define FIXED_POINT_PRECISION\t\t100\n',
         '#define FIXED_POINT_PRECISION\t\t100\n'
         '/* BigSurf E-DISP-VRR-FLOOR: the bridge\'s VRR floor for a connector, 0 none (glue/xe/bsxe_kms_bridge.c) */\n'
         'int bsxe_kms_vrr_floor_hz(const struct drm_connector *connector);\n'
         '/* BigSurf E-DISP-VRR-PUSH: counts the pushes per transcoder (glue/xe/bsxe_display_xe.c) */\n'
         'void bsxe_display_vrr_pushed(int transcoder, bool cursor);\n'
         'void bsxe_intel_vrr_cursor_push(const struct intel_crtc_state *crtc_state);\n',
         1, "declarations of the VRR floor and push hooks", "#839 VRR7"),
    Edit("E-DISP-VRR-FLOOR", DRM + "i915/display/intel_vrr.c",
         '\tvmax = adjusted_mode->crtc_clock * 1000 /\n'
         '\t\t(adjusted_mode->crtc_htotal * info->monitor_range.min_vfreq);\n',
         '\tvmax = adjusted_mode->crtc_clock * 1000 /\n'
         '\t\t(adjusted_mode->crtc_htotal * info->monitor_range.min_vfreq);\n'
         '\t/* BigSurf E-DISP-VRR-FLOOR: the bridge\'s floor above the EDID minimum shortens vmax (F2, #839) */\n'
         '\tif (crtc_state->uapi.vrr_enabled &&\n'
         '\t    bsxe_kms_vrr_floor_hz(&connector->base) > info->monitor_range.min_vfreq)\n'
         '\t\tvmax = adjusted_mode->crtc_clock * 1000 /\n'
         '\t\t\t(adjusted_mode->crtc_htotal * bsxe_kms_vrr_floor_hz(&connector->base));\n',
         1, "vmax from the bridge's VRR floor while it names one", "#839 VRR7"),
    # Upstream fixes for VRR on display 20 (refs/linux v7.3),
    # each applied to a CRTC with uapi.vrr_enabled only (not CMRR's vrr.enable), so a boot without the VRR switches
    # programs the VRR timing registers (the LRR path #121 verified) exactly as before.
    # 1: ADL+ has no flipline >= vmin + 1 rule (U intel_vrr.c intel_vrr_vmin_flipline_offset, intel_vrr_compute_vmin,
    # intel_vrr_compute_vrr_timings): vmin is the mode's vtotal and flipline = vmin, so the shortest VRR frame is the
    # 120 Hz frame (2000 lines), not 2001 (119.94 Hz); guardband is U's maximum, flipline - vblank_start (80).
    Edit("E-DISP-VRR-ADL", DRM + "i915/display/intel_vrr.c",
         '\t/* Min vblank actually determined by flipline that is always >=vmin+1 */\n'
         '\treturn crtc_state->vrr.vmin + 1 - intel_vrr_vblank_exit_length(crtc_state);\n',
         '\t/* BigSurf E-DISP-VRR-ADL: min vblank determined by flipline (vmin + 1 without vrr_enabled; a joiner\n'
         '\t * secondary carries the primary\'s request, E-DISP-VRR-JOINER) */\n'
         '\treturn (bsxe_vrr_requested(crtc_state) ? crtc_state->vrr.flipline : crtc_state->vrr.vmin + 1) -\n'
         '\t\tintel_vrr_vblank_exit_length(crtc_state);\n',
         1, "the vmin vblank start from flipline under vrr_enabled", "#839 VRR7, refs/linux intel_vrr.c:169-188"),
    Edit("E-DISP-VRR-ADL", DRM + "i915/display/intel_vrr.c",
         '\tcrtc_state->vrr.vmin = vmin - 1;\n'
         '\tcrtc_state->vrr.vmax = vmax;\n\n'
         '\tcrtc_state->vrr.flipline = crtc_state->vrr.vmin + 1;\n',
         '\t/* BigSurf E-DISP-VRR-ADL: under vrr_enabled on ADL+ vmin is the mode\'s vtotal and flipline = vmin\n'
         '\t * (upstream intel_vrr_compute_vmin, intel_vrr_vmin_flipline_offset) */\n'
         '\tif (DISPLAY_VER(display) >= 13 && crtc_state->uapi.vrr_enabled) {\n'
         '\t\tcrtc_state->vrr.vmin = adjusted_mode->crtc_vtotal;\n'
         '\t\tcrtc_state->vrr.flipline = crtc_state->vrr.vmin;\n'
         '\t} else {\n'
         '\t\tcrtc_state->vrr.vmin = vmin - 1;\n'
         '\t\tcrtc_state->vrr.flipline = crtc_state->vrr.vmin + 1;\n'
         '\t}\n'
         '\tcrtc_state->vrr.vmax = vmax;\n',
         1, "vmin and flipline as upstream under vrr_enabled", "#839 VRR7, refs/linux intel_vrr.c:125-136,255-265,344-355"),
    Edit("E-DISP-VRR-ADL", DRM + "i915/display/intel_vrr.c",
         '\t\tcrtc_state->vrr.guardband =\n'
         '\t\t\tcrtc_state->vrr.vmin + 1 - adjusted_mode->crtc_vblank_start;\n',
         '\t\t/* BigSurf E-DISP-VRR-ADL: upstream\'s maximum guardband under vrr_enabled */\n'
         '\t\tcrtc_state->vrr.guardband =\n'
         '\t\t\t(crtc_state->uapi.vrr_enabled ? crtc_state->vrr.flipline : crtc_state->vrr.vmin + 1) -\n'
         '\t\t\tadjusted_mode->crtc_vblank_start;\n',
         1, "guardband from flipline under vrr_enabled", "#839 VRR7, refs/linux intel_vrr.c:497-514"),
    # 3: display 14+ programs TRANS_VRR_CTL without IGN_MAX_SHIFT (U intel_vrr.c:595-609); here under vrr_enabled.
    Edit("E-DISP-VRR-CTL", DRM + "i915/display/intel_vrr.c",
         '\tif (DISPLAY_VER(display) >= 13)\n'
         '\t\treturn VRR_CTL_IGN_MAX_SHIFT | VRR_CTL_FLIP_LINE_EN |\n',
         '\t/* BigSurf E-DISP-VRR-CTL: no IGN_MAX_SHIFT on display 14+ under vrr_enabled (upstream trans_vrr_ctl) */\n'
         '\tif (DISPLAY_VER(display) >= 14 && crtc_state->uapi.vrr_enabled)\n'
         '\t\treturn VRR_CTL_FLIP_LINE_EN |\n'
         '\t\t\tXELPD_VRR_CTL_VRR_GUARDBAND(crtc_state->vrr.guardband);\n'
         '\telse if (DISPLAY_VER(display) >= 13)\n'
         '\t\treturn VRR_CTL_IGN_MAX_SHIFT | VRR_CTL_FLIP_LINE_EN |\n',
         1, "TRANS_VRR_CTL as display 14+ upstream while VRR is on", "#839 VRR7, refs/linux intel_vrr.c:595-609"),
    # 2: LNL+ double-buffer point and transmission line of the Adaptive-Sync SDP = its vsync start (U intel_vrr.c:670-680,
    # intel_vrr_regs.h:178-181); V sends the AS SDP with VRR on an AS-SDP sink and never programs it.
    Edit("E-DISP-VRR-ASSDP-REG", DRM + "i915/display/intel_vrr_regs.h",
         '#define TRANS_VRR_VSYNC(dev_priv, trans)\t_MMIO_TRANS2(dev_priv, trans, _TRANS_VRR_VSYNC_A)\n',
         '#define TRANS_VRR_VSYNC(dev_priv, trans)\t_MMIO_TRANS2(dev_priv, trans, _TRANS_VRR_VSYNC_A)\n'
         '/* BigSurf E-DISP-VRR-ASSDP-REG: upstream intel_vrr_regs.h:178-181 */\n'
         '#define _EMP_AS_SDP_TL_A\t\t\t0x60204\n'
         '#define EMP_AS_SDP_TL(dev_priv, trans)\t\t_MMIO_TRANS2(dev_priv, trans, _EMP_AS_SDP_TL_A)\n'
         '#define   EMP_AS_SDP_DB_TL_MASK\t\t\tREG_GENMASK(12, 0)\n'
         '#define   EMP_AS_SDP_DB_TL(db_transmit_line)\tREG_FIELD_PREP(EMP_AS_SDP_DB_TL_MASK, (db_transmit_line))\n',
         1, "the AS SDP transmission line register", "#839 VRR7, refs/linux intel_vrr_regs.h:178-181"),
    Edit("E-DISP-VRR-ASSDP", DRM + "i915/display/intel_vrr.c",
         '\tintel_de_write(display, TRANS_VRR_FLIPLINE(display, cpu_transcoder),\n'
         '\t\t       crtc_state->vrr.flipline - 1);\n}\n',
         '\tintel_de_write(display, TRANS_VRR_FLIPLINE(display, cpu_transcoder),\n'
         '\t\t       crtc_state->vrr.flipline - 1);\n'
         '\t/* BigSurf E-DISP-VRR-ASSDP: LNL+ AS SDP double-buffer point and transmission line (upstream), under\n'
         '\t * vrr_enabled */\n'
         '\tif (DISPLAY_VER(display) >= 20 && crtc_state->uapi.vrr_enabled)\n'
         '\t\tintel_de_write(display, EMP_AS_SDP_TL(display, cpu_transcoder),\n'
         '\t\t\t       EMP_AS_SDP_DB_TL(crtc_state->vrr.vsync_start));\n}\n',
         1, "the AS SDP transmission line with VRR on", "#839 VRR7, refs/linux intel_vrr.c:670-680"),
    # ---- #968 VRR12: VRR on joined pipes (the XDR's 5K 120 Hz mode on pipes B+C with DSC) ---------------------------
    # Neither 6.14 nor v7.3 runs VRR with a joiner: 6.14's intel_vrr_compute_config returns on joiner_pipes ("FIXME all
    # joined pipes share the same transcoder. Need to account for that during VRR toggle/push/etc."), v7.3 computes
    # fixed timings only (refs/linux intel_vrr.c:444-453, "#TODO ... correctly sequence transcoder level stuff vs. pipe
    # level stuff in the commit"). No sink, DSC or hardware limit is named; the missing part is the accounting below.
    #   compute: Linux computes vrr.* on the primary's state (intel_dp_compute_config) and copies the whole state to
    #     each secondary except uapi (intel_display.c copy_joiner_crtc_state_modeset), so every joined pipe evades and
    #     timestamps with the same vmin/vmax/flipline/guardband. The early return stays for a CRTC without
    #     uapi.vrr_enabled: a fixed joined mode computes and programs no VRR timings, as before.
    #   toggle and timings: TRANS_VRR_* and TRANS_PUSH belong to the primary's transcoder; intel_vrr_enable, _disable
    #     and _set_transcoder_timings run once per joined pipe in a commit and now write for the primary only (the
    #     modeset path's hsw_configure_cpu_transcoder already runs for the primary alone). Each pipe still updates its
    #     own active timings (intel_crtc_update_active_timings).
    #   push: intel_pipe_update_end sends the push for each pipe as it finishes; sent by a secondary it would end the
    #     vblank before the primary's planes are armed. Both commit loops update the primary after its secondaries
    #     (skl_commit_modeset_enables, "Commit in reverse order to make joiner primary send the uapi events after
    #     secondaries are done"), so the primary's push alone follows every joined pipe's arm.
    #   A secondary's uapi.vrr_enabled is its own (false), so E-DISP-VRR-ADL's flipline rule reads the request through
    #     bsxe_vrr_requested, which on a secondary is the copied vrr.enable (CMRR is not computed on joined pipes).
    Edit("E-DISP-VRR-JOINER", DRM + "i915/display/intel_vrr.c",
         'bool intel_vrr_is_capable(struct intel_connector *connector)\n{\n',
         '/* BigSurf E-DISP-VRR-JOINER: the VRR request of a CRTC state: its own uapi.vrr_enabled, or on a joiner\n'
         ' * secondary (whose state is the primary\'s copy except uapi) the copied vrr.enable */\n'
         'static bool bsxe_vrr_requested(const struct intel_crtc_state *crtc_state)\n'
         '{\n'
         '\treturn crtc_state->uapi.vrr_enabled ||\n'
         '\t\t(intel_crtc_is_joiner_secondary(crtc_state) && crtc_state->vrr.enable);\n'
         '}\n\n'
         'bool intel_vrr_is_capable(struct intel_connector *connector)\n{\n',
         1, "the VRR request as a joiner secondary's state carries it", "#968 VRR12"),
    Edit("E-DISP-VRR-JOINER", DRM + "i915/display/intel_vrr.c",
         '\t/*\n'
         '\t * FIXME all joined pipes share the same transcoder.\n'
         '\t * Need to account for that during VRR toggle/push/etc.\n'
         '\t */\n'
         '\tif (crtc_state->joiner_pipes)\n'
         '\t\treturn;\n',
         '\t/* BigSurf E-DISP-VRR-JOINER: joined pipes run VRR when the CRTC asks for it; the shared transcoder is\n'
         '\t * accounted for in intel_vrr_set_transcoder_timings, _enable, _disable and _send_push. Without the\n'
         '\t * request nothing is computed, as before. */\n'
         '\tif (crtc_state->joiner_pipes && !crtc_state->uapi.vrr_enabled)\n'
         '\t\treturn;\n',
         1, "VRR is computed for joined pipes under vrr_enabled", "#968 VRR12; intel_vrr.c:176-181"),
    Edit("E-DISP-VRR-JOINER", DRM + "i915/display/intel_vrr.c",
         'void intel_vrr_set_transcoder_timings(const struct intel_crtc_state *crtc_state)\n'
         '{\n'
         '\tstruct intel_display *display = to_intel_display(crtc_state);\n'
         '\tenum transcoder cpu_transcoder = crtc_state->cpu_transcoder;\n\n',
         'void intel_vrr_set_transcoder_timings(const struct intel_crtc_state *crtc_state)\n'
         '{\n'
         '\tstruct intel_display *display = to_intel_display(crtc_state);\n'
         '\tenum transcoder cpu_transcoder = crtc_state->cpu_transcoder;\n\n'
         '\t/* BigSurf E-DISP-VRR-JOINER: the transcoder\'s VRR timings are written for the joiner primary */\n'
         '\tif (intel_crtc_is_joiner_secondary(crtc_state))\n'
         '\t\treturn;\n\n',
         1, "VRR timings are written once, for the joiner primary", "#968 VRR12; intel_display.c:7191-7193"),
    Edit("E-DISP-VRR-JOINER", DRM + "i915/display/intel_vrr.c",
         'void intel_vrr_send_push(const struct intel_crtc_state *crtc_state)\n'
         '{\n'
         '\tstruct intel_display *display = to_intel_display(crtc_state);\n'
         '\tenum transcoder cpu_transcoder = crtc_state->cpu_transcoder;\n\n',
         'static void bsxe_send_vrr_push(const struct intel_crtc_state *crtc_state, bool cursor)\n'
         '{\n'
         '\tstruct intel_display *display = to_intel_display(crtc_state);\n'
         '\tenum transcoder cpu_transcoder = crtc_state->cpu_transcoder;\n\n'
         '\t/* BigSurf E-DISP-VRR-JOINER: one push per commit, the joiner primary\'s. The commit updates the primary\n'
         '\t * after its secondaries (intel_display.c skl_commit_modeset_enables), so this push follows every joined\n'
         '\t * pipe\'s plane arm and the pipes latch in the same vblank. */\n'
         '\tif (intel_crtc_is_joiner_secondary(crtc_state))\n'
         '\t\treturn;\n\n',
         1, "the push is sent once, by the joiner primary", "#968 VRR12; intel_crtc.c:709-723, intel_display.c:7427-7446"),
    Edit("E-DISP-VRR-JOINER", DRM + "i915/display/intel_vrr.c",
         'void intel_vrr_enable(const struct intel_crtc_state *crtc_state)\n'
         '{\n'
         '\tstruct intel_display *display = to_intel_display(crtc_state);\n'
         '\tenum transcoder cpu_transcoder = crtc_state->cpu_transcoder;\n\n'
         '\tif (!crtc_state->vrr.enable)\n'
         '\t\treturn;\n\n',
         'void intel_vrr_enable(const struct intel_crtc_state *crtc_state)\n'
         '{\n'
         '\tstruct intel_display *display = to_intel_display(crtc_state);\n'
         '\tenum transcoder cpu_transcoder = crtc_state->cpu_transcoder;\n\n'
         '\tif (!crtc_state->vrr.enable)\n'
         '\t\treturn;\n\n'
         '\t/* BigSurf E-DISP-VRR-JOINER: the transcoder\'s VRR enable is the joiner primary\'s; written for a\n'
         '\t * secondary after the primary\'s update it would also clear the primary\'s pending push */\n'
         '\tif (intel_crtc_is_joiner_secondary(crtc_state))\n'
         '\t\treturn;\n\n',
         1, "VRR is enabled once, for the joiner primary", "#968 VRR12; intel_display.c:7131-7132"),
    Edit("E-DISP-VRR-JOINER", DRM + "i915/display/intel_vrr.c",
         'void intel_vrr_disable(const struct intel_crtc_state *old_crtc_state)\n'
         '{\n'
         '\tstruct intel_display *display = to_intel_display(old_crtc_state);\n'
         '\tenum transcoder cpu_transcoder = old_crtc_state->cpu_transcoder;\n\n'
         '\tif (!old_crtc_state->vrr.enable)\n'
         '\t\treturn;\n\n',
         'void intel_vrr_disable(const struct intel_crtc_state *old_crtc_state)\n'
         '{\n'
         '\tstruct intel_display *display = to_intel_display(old_crtc_state);\n'
         '\tenum transcoder cpu_transcoder = old_crtc_state->cpu_transcoder;\n\n'
         '\tif (!old_crtc_state->vrr.enable)\n'
         '\t\treturn;\n\n'
         '\t/* BigSurf E-DISP-VRR-JOINER: the transcoder\'s VRR disable is the joiner primary\'s (its pre-plane update\n'
         '\t * runs before the secondaries\', intel_display.c skl_commit_modeset_enables and\n'
         '\t * intel_commit_modeset_disables) */\n'
         '\tif (intel_crtc_is_joiner_secondary(old_crtc_state))\n'
         '\t\treturn;\n\n',
         1, "VRR is disabled once, for the joiner primary", "#968 VRR12; intel_display.c:1315-1318"),
    # The display report's vrr-push-count: each push intel_pipe_update_end sends (intel_crtc.c), counted where Linux
    # writes it.
    # The commit's push also asks the bridge first. A flip on the macOS VRR twin names the time it wants to latch at;
    # a KMS commit names none and Linux pushes as soon as the planes are armed, which past the flipline ends the
    # frame at once. For a flip that asks for a later latch the bridge sends the push itself, from its timer
    # (bsxe_kms_hold_ask in glue/xe/bsxe_kms_bridge.c), through bsxe_intel_vrr_cursor_push, which is never held. The
    # plane registers and the vblank evasion before the push are Linux's, unchanged.
    Edit("E-DISP-VRR-PUSH", DRM + "i915/display/intel_vrr.c",
         '\tintel_de_write(display, TRANS_PUSH(display, cpu_transcoder),\n'
         '\t\t       TRANS_PUSH_EN | TRANS_PUSH_SEND);\n}\n',
         '\tintel_de_write(display, TRANS_PUSH(display, cpu_transcoder),\n'
         '\t\t       TRANS_PUSH_EN | TRANS_PUSH_SEND);\n'
         '\tbsxe_display_vrr_pushed(cpu_transcoder, cursor); /* BigSurf E-DISP-VRR-PUSH: count and capture. */\n}\n'
         '\n/* BigSurf E-DISP-VRR-PUSH: the bridge sends this commit\'s push later (glue/xe/bsxe_kms_bridge.c) */\n'
         'bool bsxe_kms_push_held(struct drm_crtc *crtc);\n'
         '\nvoid intel_vrr_send_push(const struct intel_crtc_state *crtc_state)\n'
         '{\n'
         '\t/* BigSurf E-DISP-VRR-PUSH: a flip that asked for a latch after the flipline is pushed by the bridge\'s\n'
         '\t * timer at that time; a frame nobody pushes ends at vmax. Asked only with VRR on, so a commit without\n'
         '\t * it leaves the bridge\'s state alone. */\n'
         '\tif (crtc_state->vrr.enable && bsxe_kms_push_held(crtc_state->uapi.crtc))\n'
         '\t\treturn;\n'
         '\tbsxe_send_vrr_push(crtc_state, false);\n}\n'
         '\nvoid bsxe_intel_vrr_cursor_push(const struct intel_crtc_state *crtc_state)\n'
         '{\n\tbsxe_send_vrr_push(crtc_state, true);\n}\n',
         1, "the report counts the VRR pushes; a flip's push can wait for its requested latch time",
         "#839 VRR7; intel_crtc.c:717 intel_pipe_update_end"),
    # ---- #127 X4: the FEC status wait after the transcoder enable reaches the report ----------------------------------
    # Display 20 makes Linux 6.14's single wait (intel_ddi.c:3545): a timeout is logged and the enable goes on. Mainline's
    # FEC off/on retry (refs/linux intel_ddi.c:2441-2463) runs only on display 30+, right after the FEC enable. Run on
    # display 20 after the transcoder enable (bigsurf-fec-retry, kit 32)
    # it never brought FEC live and the sink lost lane lock (0x202-0x205 00), so Linux's link check retrained the
    # link with a full modeset about every 330 ms, each running the FEC enable and the failing retry again. The retry
    # is gone; a failed wait leaves the head as Linux leaves it (one wait per modeset). The drm_dbg_kms lines are not
    # logged, so the result goes to the report.
    Edit("E-DISP-FECRETRY", DRM + "i915/display/intel_ddi.c",
         'static void intel_ddi_disable_fec(struct intel_encoder *encoder,\n',
         '/* BigSurf E-DISP-FECRETRY: Linux\'s FEC status wait after the transcoder enable; its result goes to the\n'
         ' * report (glue/xe/bsxe_display_xe.c) */\n'
         'void bsxe_display_fec_waited(enum port port, int ret);\n'
         '\n'
         'void bsxe_ddi_wait_for_fec_live(struct intel_encoder *encoder,\n'
         '\t\t\t\tconst struct intel_crtc_state *crtc_state);\n'
         'void bsxe_ddi_wait_for_fec_live(struct intel_encoder *encoder,\n'
         '\t\t\t\tconst struct intel_crtc_state *crtc_state)\n'
         '{\n'
         '\tif (!crtc_state->fec_enable)\n'
         '\t\treturn;\n'
         '\n'
         '\tbsxe_display_fec_waited(encoder->port,\n'
         '\t\t\t\tintel_ddi_wait_for_fec_status(encoder, crtc_state, true));\n'
         '}\n'
         '\n'
         'static void intel_ddi_disable_fec(struct intel_encoder *encoder,\n',
         1, "the FEC wait after the transcoder enable reaches the report", "#127 X4; intel_ddi.c:3545"),
    Edit("E-DISP-FECRETRY", DRM + "i915/display/intel_ddi.c",
         '\tintel_enable_transcoder(crtc_state);\n\n\tintel_ddi_wait_for_fec_status(encoder, crtc_state, true);\n',
         '\tintel_enable_transcoder(crtc_state);\n\n'
         '\t/* BigSurf E-DISP-FECRETRY: the same wait, with the report */\n'
         '\tbsxe_ddi_wait_for_fec_live(encoder, crtc_state);\n',
         1, "the transcoder enable's FEC wait reaches the report", "#127 X4"),
    # ---- #127 X4: the sink's training pattern is cleared before the source leaves training, as mainline does ---------
    # 6.14 cleared DPCD TRAINING_PATTERN_SET (0x102) in intel_dp_stop_link_train, after intel_dp_link_train_all_phys
    # had already switched DP_TP_CTL to the idle pattern, so the DPRX still expected TPS3/TPS4 while idle symbols
    # arrived. Mainline (refs/linux intel_dp_link_training.c:2023-2024, :2263, :1777-1788) writes 0x102 = 0 right
    # after the DPRX phy's training and before set_idle_link_train, at the end of 128b/132b training, and no longer
    # in stop. The three edits move the write exactly there; nothing else in the sequence changes.
    Edit("E-DISP-LTCLEAR", DRM + "i915/display/intel_dp_link_training.c",
         '\tif (ret)\n'
         '\t\tret = intel_dp_link_train_phy(intel_dp, crtc_state, DP_PHY_DPRX);\n'
         '\n'
         '\tif (intel_dp->set_idle_link_train)\n',
         '\tif (ret)\n'
         '\t\tret = intel_dp_link_train_phy(intel_dp, crtc_state, DP_PHY_DPRX);\n'
         '\n'
         '\t/* BigSurf E-DISP-LTCLEAR: the DPRX training pattern is cleared before the idle pattern (mainline) */\n'
         '\tintel_dp_disable_dpcd_training_pattern(intel_dp, DP_PHY_DPRX);\n'
         '\tif (intel_dp->set_idle_link_train)\n',
         1, "8b/10b: DPCD 0x102 cleared before the source's idle pattern", "#127 X4; refs/linux intel_dp_link_training.c:2023"),
    Edit("E-DISP-LTCLEAR", DRM + "i915/display/intel_dp_link_training.c",
         '\t\t\t\t\t\t       DP_PHY_DPRX, DP_TRAINING_PATTERN_2);\n'
         '\n'
         '\treturn passed;\n',
         '\t\t\t\t\t\t       DP_PHY_DPRX, DP_TRAINING_PATTERN_2);\n'
         '\n'
         '\t/* BigSurf E-DISP-LTCLEAR: 128b/132b training ends with the DPRX training pattern cleared (mainline) */\n'
         '\tintel_dp_disable_dpcd_training_pattern(intel_dp, DP_PHY_DPRX);\n'
         '\n'
         '\treturn passed;\n',
         1, "128b/132b: DPCD 0x102 cleared at the end of training", "#127 X4; refs/linux intel_dp_link_training.c:2263"),
    Edit("E-DISP-LTCLEAR", DRM + "i915/display/intel_dp_link_training.c",
         '\tintel_dp->link_trained = true;\n'
         '\n'
         '\tintel_dp_disable_dpcd_training_pattern(intel_dp, DP_PHY_DPRX);\n'
         '\tintel_dp_program_link_training_pattern(intel_dp, crtc_state, DP_PHY_DPRX,\n',
         '\tintel_dp->link_trained = true;\n'
         '\n'
         '\t/* BigSurf E-DISP-LTCLEAR: the DPRX training pattern was cleared when training ended (mainline) */\n'
         '\tintel_dp_program_link_training_pattern(intel_dp, crtc_state, DP_PHY_DPRX,\n',
         1, "stop_link_train no longer writes DPCD 0x102", "#127 X4; refs/linux intel_dp_link_training.c:1777"),
    # ---- #127 X4: the port's HPD pulse handler is blocked during link training, as mainline 7.3 does -------------------
    # The port's hotplug interrupt reaches Linux here as on Linux (xe_irq.c -> xe_display_irq_handler ->
    # xelpdp_pica_irq_handler -> intel_hpd_irq_handler, intel_hotplug_irq.c:546), which queues dig_port_work on
    # hotplug.dp_wq; its short pulse runs intel_dp_hpd_pulse -> intel_dp_short_pulse -> intel_dp_get_dpcd ->
    # intel_dp_init_lttpr_and_dprx_caps with no modeset lock, so in 6.14 it can rewrite DP_PHY_REPEATER_MODE while
    # a commit's link training runs. Mainline (refs/linux intel_hotplug.c:355-388, 395-406, 456-460, 485-491,
    # 625-672, 975-976, 992-1145; intel_dp_link_training.c:2297, :1798; intel_display_core.h stats.blocked_count,
    # long/short_hpd_pin_mask) blocks the pin from intel_dp_start_link_train to intel_dp_stop_link_train and handles
    # a pulse that arrived meanwhile after the unblock. Ported as it stands, in 6.14's drm_i915_private spelling;
    # mainline tracks pulse events per HPD pin instead of per port, which the blocked-pin mask needs.
    Edit("E-DISP-HPDBLOCK-CORE", DRM + "i915/display/intel_display_core.h",
         '\t\tint count;\n\t\tenum {\n',
         '\t\tint count;\n\t\tint blocked_count;\t/* BigSurf E-DISP-HPDBLOCK-CORE: mainline */\n\t\tenum {\n',
         1, "per-pin HPD block count", "#127 X4; refs/linux intel_display_core.h"),
    Edit("E-DISP-HPDBLOCK-CORE", DRM + "i915/display/intel_display_core.h",
         '\tu32 long_port_mask;\n\tu32 short_port_mask;\n',
         '\tu32 long_hpd_pin_mask;\t/* BigSurf E-DISP-HPDBLOCK-CORE: pulse events per HPD pin (mainline) */\n'
         '\tu32 short_hpd_pin_mask;\n',
         1, "HPD pulse events per pin", "#127 X4; refs/linux intel_display_core.h"),
    # ---- #650: the port's HPD interrupts as the bridge's pass line reports them -----------------------------------
    # The ring had no line between a sink's HPD and the first hotplug pass that saw it (run P's replug: 5.84 s from
    # the monitor's USB hub to that pass). Each pin counts its interrupts and keeps the newest one's time and kind;
    # bsxe_kms_hpd_irqs reads them for the pass line (what=kms-pass). Linux keeps no such per-pin record.
    Edit("E-DISP-HPDSTAMP-CORE", DRM + "i915/display/intel_display_core.h",
         '\t\t} state;\n\t} stats[HPD_NUM_PINS];\n',
         '\t\t} state;\n'
         '\t\tunsigned int bsxe_irqs;\t/* BigSurf E-DISP-HPDSTAMP-CORE: interrupts on the pin (#650) */\n'
         '\t\tu64 bsxe_irq_ns;\t\t/* the newest one, ktime_get_ns */\n'
         '\t\tbool bsxe_irq_long;\t/* the newest one was a long pulse */\n'
         '\t} stats[HPD_NUM_PINS];\n',
         1, "per-pin HPD interrupt count and newest time", "#650 replug readout"),
    Edit("E-DISP-HPDSTAMP", DRM + "i915/display/intel_hotplug.c",
         '\t\tif (!(BIT(pin) & pin_mask))\n'
         '\t\t\tcontinue;\n'
         '\n'
         '\t\tif (dev_priv->display.hotplug.stats[pin].state == HPD_DISABLED) {\n',
         '\t\tif (!(BIT(pin) & pin_mask))\n'
         '\t\t\tcontinue;\n'
         '\n'
         '\t\t/* BigSurf E-DISP-HPDSTAMP: the pin\'s interrupt count, time and kind for the pass line (#650) */\n'
         '\t\tdev_priv->display.hotplug.stats[pin].bsxe_irqs++;\n'
         '\t\tdev_priv->display.hotplug.stats[pin].bsxe_irq_ns = ktime_get_ns();\n'
         '\t\tdev_priv->display.hotplug.stats[pin].bsxe_irq_long = (long_mask & BIT(pin)) != 0;\n'
         '\n'
         '\t\tif (dev_priv->display.hotplug.stats[pin].state == HPD_DISABLED) {\n',
         1, "count and stamp each HPD interrupt per pin", "#650 replug readout"),
    Edit("E-DISP-HPDBLOCK", DRM + "i915/display/intel_hotplug.c",
         'static void i915_digport_work_func(struct work_struct *work)\n'
         '{\n'
         '\tstruct drm_i915_private *dev_priv =\n'
         '\t\tcontainer_of(work, struct drm_i915_private, display.hotplug.dig_port_work);\n'
         '\tu32 long_port_mask, short_port_mask;\n'
         '\tstruct intel_encoder *encoder;\n'
         '\tu32 old_bits = 0;\n'
         '\n'
         '\tspin_lock_irq(&dev_priv->irq_lock);\n'
         '\tlong_port_mask = dev_priv->display.hotplug.long_port_mask;\n'
         '\tdev_priv->display.hotplug.long_port_mask = 0;\n'
         '\tshort_port_mask = dev_priv->display.hotplug.short_port_mask;\n'
         '\tdev_priv->display.hotplug.short_port_mask = 0;\n'
         '\tspin_unlock_irq(&dev_priv->irq_lock);\n'
         '\n'
         '\tfor_each_intel_encoder(&dev_priv->drm, encoder) {\n'
         '\t\tstruct intel_digital_port *dig_port;\n'
         '\t\tenum port port = encoder->port;\n'
         '\t\tbool long_hpd, short_hpd;\n'
         '\t\tenum irqreturn ret;\n'
         '\n'
         '\t\tif (!intel_encoder_has_hpd_pulse(encoder))\n'
         '\t\t\tcontinue;\n'
         '\n'
         '\t\tlong_hpd = long_port_mask & BIT(port);\n'
         '\t\tshort_hpd = short_port_mask & BIT(port);\n',
         '/* BigSurf E-DISP-HPDBLOCK: mainline 7.3 hpd_pin_has_pulse, hpd_pin_is_blocked, get_blocked_hpd_pin_mask */\n'
         'static bool hpd_pin_has_pulse(struct drm_i915_private *dev_priv, enum hpd_pin pin)\n'
         '{\n'
         '\tstruct intel_encoder *encoder;\n'
         '\n'
         '\tfor_each_intel_encoder(&dev_priv->drm, encoder) {\n'
         '\t\tif (encoder->hpd_pin != pin)\n'
         '\t\t\tcontinue;\n'
         '\n'
         '\t\tif (intel_encoder_has_hpd_pulse(encoder))\n'
         '\t\t\treturn true;\n'
         '\t}\n'
         '\n'
         '\treturn false;\n'
         '}\n'
         '\n'
         'static bool hpd_pin_is_blocked(struct drm_i915_private *dev_priv, enum hpd_pin pin)\n'
         '{\n'
         '\tlockdep_assert_held(&dev_priv->irq_lock);\n'
         '\n'
         '\treturn dev_priv->display.hotplug.stats[pin].blocked_count;\n'
         '}\n'
         '\n'
         'static u32 get_blocked_hpd_pin_mask(struct drm_i915_private *dev_priv)\n'
         '{\n'
         '\tenum hpd_pin pin;\n'
         '\tu32 hpd_pin_mask = 0;\n'
         '\n'
         '\tfor_each_hpd_pin(pin) {\n'
         '\t\tif (hpd_pin_is_blocked(dev_priv, pin))\n'
         '\t\t\thpd_pin_mask |= BIT(pin);\n'
         '\t}\n'
         '\n'
         '\treturn hpd_pin_mask;\n'
         '}\n'
         '\n'
         'static void i915_digport_work_func(struct work_struct *work)\n'
         '{\n'
         '\tstruct drm_i915_private *dev_priv =\n'
         '\t\tcontainer_of(work, struct drm_i915_private, display.hotplug.dig_port_work);\n'
         '\tstruct intel_hotplug *hotplug = &dev_priv->display.hotplug;\n'
         '\tu32 long_hpd_pin_mask, short_hpd_pin_mask;\n'
         '\tstruct intel_encoder *encoder;\n'
         '\tu32 blocked_hpd_pin_mask;\n'
         '\tu32 old_bits = 0;\n'
         '\n'
         '\tspin_lock_irq(&dev_priv->irq_lock);\n'
         '\n'
         '\t/* BigSurf E-DISP-HPDBLOCK: a blocked pin\'s pulses stay pending until the unblock (mainline) */\n'
         '\tblocked_hpd_pin_mask = get_blocked_hpd_pin_mask(dev_priv);\n'
         '\tlong_hpd_pin_mask = hotplug->long_hpd_pin_mask & ~blocked_hpd_pin_mask;\n'
         '\thotplug->long_hpd_pin_mask &= ~long_hpd_pin_mask;\n'
         '\tshort_hpd_pin_mask = hotplug->short_hpd_pin_mask & ~blocked_hpd_pin_mask;\n'
         '\thotplug->short_hpd_pin_mask &= ~short_hpd_pin_mask;\n'
         '\n'
         '\tspin_unlock_irq(&dev_priv->irq_lock);\n'
         '\n'
         '\tfor_each_intel_encoder(&dev_priv->drm, encoder) {\n'
         '\t\tstruct intel_digital_port *dig_port;\n'
         '\t\tenum hpd_pin pin = encoder->hpd_pin;\n'
         '\t\tbool long_hpd, short_hpd;\n'
         '\t\tenum irqreturn ret;\n'
         '\n'
         '\t\tif (!intel_encoder_has_hpd_pulse(encoder))\n'
         '\t\t\tcontinue;\n'
         '\n'
         '\t\tlong_hpd = long_hpd_pin_mask & BIT(pin);\n'
         '\t\tshort_hpd = short_hpd_pin_mask & BIT(pin);\n',
         1, "dig port work skips blocked pins; pulse events per pin", "#127 X4; refs/linux intel_hotplug.c:355-421"),
    Edit("E-DISP-HPDBLOCK", DRM + "i915/display/intel_hotplug.c",
         '\tspin_lock_irq(&i915->irq_lock);\n'
         '\ti915->display.hotplug.short_port_mask |= BIT(dig_port->base.port);\n'
         '\tspin_unlock_irq(&i915->irq_lock);\n'
         '\n'
         '\tqueue_work(i915->display.hotplug.dp_wq, &i915->display.hotplug.dig_port_work);\n',
         '\tstruct intel_encoder *encoder = &dig_port->base;\n'
         '\n'
         '\t/* BigSurf E-DISP-HPDBLOCK: queued only while the pin is not blocked (mainline) */\n'
         '\tspin_lock_irq(&i915->irq_lock);\n'
         '\n'
         '\ti915->display.hotplug.short_hpd_pin_mask |= BIT(encoder->hpd_pin);\n'
         '\tif (!hpd_pin_is_blocked(i915, encoder->hpd_pin))\n'
         '\t\tqueue_work(i915->display.hotplug.dp_wq, &i915->display.hotplug.dig_port_work);\n'
         '\n'
         '\tspin_unlock_irq(&i915->irq_lock);\n',
         1, "triggered pulse waits for the unblock", "#127 X4; refs/linux intel_hotplug.c:450-461"),
    Edit("E-DISP-HPDBLOCK", DRM + "i915/display/intel_hotplug.c",
         '\tint changed_connectors = 0;\n'
         '\n'
         '\tmutex_lock(&dev_priv->drm.mode_config.mutex);\n'
         '\tdrm_dbg_kms(&dev_priv->drm, "running encoder hotplug functions\\n");\n'
         '\n'
         '\tspin_lock_irq(&dev_priv->irq_lock);\n'
         '\n'
         '\thpd_event_bits = dev_priv->display.hotplug.event_bits;\n'
         '\tdev_priv->display.hotplug.event_bits = 0;\n'
         '\thpd_retry_bits = dev_priv->display.hotplug.retry_bits;\n'
         '\tdev_priv->display.hotplug.retry_bits = 0;\n',
         '\tint changed_connectors = 0;\n'
         '\tu32 blocked_hpd_pin_mask;\n'
         '\n'
         '\tmutex_lock(&dev_priv->drm.mode_config.mutex);\n'
         '\tdrm_dbg_kms(&dev_priv->drm, "running encoder hotplug functions\\n");\n'
         '\n'
         '\tspin_lock_irq(&dev_priv->irq_lock);\n'
         '\n'
         '\t/* BigSurf E-DISP-HPDBLOCK: a blocked pin\'s events stay pending (mainline) */\n'
         '\tblocked_hpd_pin_mask = get_blocked_hpd_pin_mask(dev_priv);\n'
         '\thpd_event_bits = dev_priv->display.hotplug.event_bits & ~blocked_hpd_pin_mask;\n'
         '\tdev_priv->display.hotplug.event_bits &= ~hpd_event_bits;\n'
         '\thpd_retry_bits = dev_priv->display.hotplug.retry_bits & ~blocked_hpd_pin_mask;\n'
         '\tdev_priv->display.hotplug.retry_bits &= ~hpd_retry_bits;\n',
         1, "hotplug work skips blocked pins", "#127 X4; refs/linux intel_hotplug.c:485-491"),
    Edit("E-DISP-HPDBLOCK", DRM + "i915/display/intel_hotplug.c",
         '\tfor_each_intel_encoder(&dev_priv->drm, encoder) {\n'
         '\t\tenum port port = encoder->port;\n'
         '\t\tbool long_hpd;\n',
         '\tfor_each_intel_encoder(&dev_priv->drm, encoder) {\n'
         '\t\tbool long_hpd;\t/* BigSurf E-DISP-HPDBLOCK: per pin, not queued while blocked (mainline) */\n',
         1, "irq handler: per-pin pulse events", "#127 X4; refs/linux intel_hotplug.c:608-635"),
    Edit("E-DISP-HPDBLOCK", DRM + "i915/display/intel_hotplug.c",
         '\t\tqueue_dig = true;\n'
         '\n'
         '\t\tif (long_hpd) {\n'
         '\t\t\tlong_hpd_pulse_mask |= BIT(pin);\n'
         '\t\t\tdev_priv->display.hotplug.long_port_mask |= BIT(port);\n'
         '\t\t} else {\n'
         '\t\t\tshort_hpd_pulse_mask |= BIT(pin);\n'
         '\t\t\tdev_priv->display.hotplug.short_port_mask |= BIT(port);\n'
         '\t\t}\n',
         '\n'
         '\t\tif (!hpd_pin_is_blocked(dev_priv, pin))\t/* BigSurf E-DISP-HPDBLOCK: mainline */\n'
         '\t\t\tqueue_dig = true;\n'
         '\n'
         '\t\tif (long_hpd) {\n'
         '\t\t\tlong_hpd_pulse_mask |= BIT(pin);\n'
         '\t\t\tdev_priv->display.hotplug.long_hpd_pin_mask |= BIT(pin);\n'
         '\t\t} else {\n'
         '\t\t\tshort_hpd_pulse_mask |= BIT(pin);\n'
         '\t\t\tdev_priv->display.hotplug.short_hpd_pin_mask |= BIT(pin);\n'
         '\t\t}\n',
         1, "irq handler: no dig port work for a blocked pin", "#127 X4; refs/linux intel_hotplug.c:625-634"),
    Edit("E-DISP-HPDBLOCK", DRM + "i915/display/intel_hotplug.c",
         '\t\t\tdev_priv->display.hotplug.event_bits |= BIT(pin);\n'
         '\t\t\tlong_hpd = true;\n'
         '\t\t\tqueue_hp = true;\n',
         '\t\t\tdev_priv->display.hotplug.event_bits |= BIT(pin);\n'
         '\t\t\tlong_hpd = true;\n'
         '\n'
         '\t\t\tif (!hpd_pin_is_blocked(dev_priv, pin))\t/* BigSurf E-DISP-HPDBLOCK: mainline */\n'
         '\t\t\t\tqueue_hp = true;\n',
         1, "irq handler: no hotplug work for a blocked pin", "#127 X4; refs/linux intel_hotplug.c:668-672"),
    Edit("E-DISP-HPDBLOCK", DRM + "i915/display/intel_hotplug.c",
         '\tdev_priv->display.hotplug.long_port_mask = 0;\n'
         '\tdev_priv->display.hotplug.short_port_mask = 0;\n',
         '\tdev_priv->display.hotplug.long_hpd_pin_mask = 0;\t/* BigSurf E-DISP-HPDBLOCK: mainline */\n'
         '\tdev_priv->display.hotplug.short_hpd_pin_mask = 0;\n',
         1, "cancel clears the per-pin masks", "#127 X4; refs/linux intel_hotplug.c:975-976"),
    Edit("E-DISP-HPDBLOCK", DRM + "i915/display/intel_hotplug.c",
         'static void queue_work_for_missed_irqs(struct drm_i915_private *i915)\n'
         '{\n'
         '\tbool queue_work = false;\n'
         '\tenum hpd_pin pin;\n'
         '\n'
         '\tlockdep_assert_held(&i915->irq_lock);\n'
         '\n'
         '\tif (i915->display.hotplug.event_bits ||\n'
         '\t    i915->display.hotplug.retry_bits)\n'
         '\t\tqueue_work = true;\n'
         '\n'
         '\tfor_each_hpd_pin(pin) {\n'
         '\t\tswitch (i915->display.hotplug.stats[pin].state) {\n'
         '\t\tcase HPD_MARK_DISABLED:\n'
         '\t\t\tqueue_work = true;\n'
         '\t\t\tbreak;\n'
         '\t\tcase HPD_ENABLED:\n'
         '\t\t\tbreak;\n'
         '\t\tdefault:\n'
         '\t\t\tMISSING_CASE(i915->display.hotplug.stats[pin].state);\n'
         '\t\t}\n'
         '\t}\n'
         '\n'
         '\tif (queue_work)\n'
         '\t\tqueue_delayed_detection_work(i915, &i915->display.hotplug.hotplug_work, 0);\n'
         '}\n',
         '/* BigSurf E-DISP-HPDBLOCK: mainline 7.3 queue_work_for_missed_irqs, intel_hpd_block, intel_hpd_unblock and\n'
         ' * intel_hpd_clear_and_unblock (refs/linux intel_hotplug.c:992-1145) */\n'
         'static void queue_work_for_missed_irqs(struct drm_i915_private *i915)\n'
         '{\n'
         '\tstruct intel_hotplug *hotplug = &i915->display.hotplug;\n'
         '\tbool queue_hp_work = false;\n'
         '\tu32 blocked_hpd_pin_mask;\n'
         '\tenum hpd_pin pin;\n'
         '\n'
         '\tlockdep_assert_held(&i915->irq_lock);\n'
         '\n'
         '\tblocked_hpd_pin_mask = get_blocked_hpd_pin_mask(i915);\n'
         '\tif ((hotplug->event_bits | hotplug->retry_bits) & ~blocked_hpd_pin_mask)\n'
         '\t\tqueue_hp_work = true;\n'
         '\n'
         '\tfor_each_hpd_pin(pin) {\n'
         '\t\tswitch (i915->display.hotplug.stats[pin].state) {\n'
         '\t\tcase HPD_MARK_DISABLED:\n'
         '\t\t\tqueue_hp_work = true;\n'
         '\t\t\tbreak;\n'
         '\t\tcase HPD_DISABLED:\n'
         '\t\tcase HPD_ENABLED:\n'
         '\t\t\tbreak;\n'
         '\t\tdefault:\n'
         '\t\t\tMISSING_CASE(i915->display.hotplug.stats[pin].state);\n'
         '\t\t}\n'
         '\t}\n'
         '\n'
         '\tif ((hotplug->long_hpd_pin_mask | hotplug->short_hpd_pin_mask) & ~blocked_hpd_pin_mask)\n'
         '\t\tqueue_work(hotplug->dp_wq, &hotplug->dig_port_work);\n'
         '\n'
         '\tif (queue_hp_work)\n'
         '\t\tqueue_delayed_detection_work(i915, &i915->display.hotplug.hotplug_work, 0);\n'
         '}\n'
         '\n'
         'static bool block_hpd_pin(struct drm_i915_private *i915, enum hpd_pin pin)\n'
         '{\n'
         '\tstruct intel_hotplug *hotplug = &i915->display.hotplug;\n'
         '\n'
         '\tlockdep_assert_held(&i915->irq_lock);\n'
         '\n'
         '\thotplug->stats[pin].blocked_count++;\n'
         '\n'
         '\treturn hotplug->stats[pin].blocked_count == 1;\n'
         '}\n'
         '\n'
         'static bool unblock_hpd_pin(struct drm_i915_private *i915, enum hpd_pin pin)\n'
         '{\n'
         '\tstruct intel_hotplug *hotplug = &i915->display.hotplug;\n'
         '\n'
         '\tlockdep_assert_held(&i915->irq_lock);\n'
         '\n'
         '\tif (drm_WARN_ON(&i915->drm, hotplug->stats[pin].blocked_count == 0))\n'
         '\t\treturn true;\n'
         '\n'
         '\thotplug->stats[pin].blocked_count--;\n'
         '\n'
         '\treturn hotplug->stats[pin].blocked_count == 0;\n'
         '}\n'
         '\n'
         '/*\n'
         ' * intel_hpd_block - Block handling of HPD IRQs on an HPD pin: on return the pin\'s HPD pulse handler is not\n'
         ' * running; it must be followed by intel_hpd_unblock() or intel_hpd_clear_and_unblock().\n'
         ' */\n'
         'void intel_hpd_block(struct intel_encoder *encoder)\n'
         '{\n'
         '\tstruct drm_i915_private *i915 = to_i915(encoder->base.dev);\n'
         '\tstruct intel_hotplug *hotplug = &i915->display.hotplug;\n'
         '\tbool do_flush = false;\n'
         '\n'
         '\tif (encoder->hpd_pin == HPD_NONE)\n'
         '\t\treturn;\n'
         '\n'
         '\tspin_lock_irq(&i915->irq_lock);\n'
         '\n'
         '\tif (block_hpd_pin(i915, encoder->hpd_pin))\n'
         '\t\tdo_flush = true;\n'
         '\n'
         '\tspin_unlock_irq(&i915->irq_lock);\n'
         '\n'
         '\tif (do_flush && hpd_pin_has_pulse(i915, encoder->hpd_pin))\n'
         '\t\tflush_work(&hotplug->dig_port_work);\n'
         '}\n'
         '\n'
         '/* intel_hpd_unblock - an HPD IRQ raised while the pin was blocked is handled now */\n'
         'void intel_hpd_unblock(struct intel_encoder *encoder)\n'
         '{\n'
         '\tstruct drm_i915_private *i915 = to_i915(encoder->base.dev);\n'
         '\n'
         '\tif (encoder->hpd_pin == HPD_NONE)\n'
         '\t\treturn;\n'
         '\n'
         '\tspin_lock_irq(&i915->irq_lock);\n'
         '\n'
         '\tif (unblock_hpd_pin(i915, encoder->hpd_pin))\n'
         '\t\tqueue_work_for_missed_irqs(i915);\n'
         '\n'
         '\tspin_unlock_irq(&i915->irq_lock);\n'
         '}\n'
         '\n'
         '/* intel_hpd_clear_and_unblock - an HPD IRQ raised while the pin was blocked is dropped */\n'
         'void intel_hpd_clear_and_unblock(struct intel_encoder *encoder)\n'
         '{\n'
         '\tstruct drm_i915_private *i915 = to_i915(encoder->base.dev);\n'
         '\tstruct intel_hotplug *hotplug = &i915->display.hotplug;\n'
         '\tenum hpd_pin pin = encoder->hpd_pin;\n'
         '\n'
         '\tif (pin == HPD_NONE)\n'
         '\t\treturn;\n'
         '\n'
         '\tspin_lock_irq(&i915->irq_lock);\n'
         '\n'
         '\tif (unblock_hpd_pin(i915, pin)) {\n'
         '\t\thotplug->event_bits &= ~BIT(pin);\n'
         '\t\thotplug->retry_bits &= ~BIT(pin);\n'
         '\t\thotplug->short_hpd_pin_mask &= ~BIT(pin);\n'
         '\t\thotplug->long_hpd_pin_mask &= ~BIT(pin);\n'
         '\t}\n'
         '\n'
         '\tspin_unlock_irq(&i915->irq_lock);\n'
         '}\n',
         1, "missed IRQs after an unblock; the block helpers", "#127 X4; refs/linux intel_hotplug.c:992-1145"),
    Edit("E-DISP-HPDBLOCK-H", DRM + "i915/display/intel_hotplug.h",
         'bool intel_hpd_schedule_detection(struct drm_i915_private *i915);\n',
         'bool intel_hpd_schedule_detection(struct drm_i915_private *i915);\n'
         '/* BigSurf E-DISP-HPDBLOCK-H: mainline 7.3 */\n'
         'void intel_hpd_block(struct intel_encoder *encoder);\n'
         'void intel_hpd_unblock(struct intel_encoder *encoder);\n'
         'void intel_hpd_clear_and_unblock(struct intel_encoder *encoder);\n',
         1, "declarations of the HPD block helpers", "#127 X4; refs/linux intel_hotplug.h"),
    Edit("E-DISP-HPDBLOCK-LT", DRM + "i915/display/intel_dp_link_training.c",
         '\tint lttpr_count = intel_dp_init_lttpr_and_dprx_caps(intel_dp);\n'
         '\n'
         '\tif (lttpr_count < 0)\n',
         '\tint lttpr_count;\n'
         '\n'
         '\t/* BigSurf E-DISP-HPDBLOCK-LT: the pin\'s pulse handler waits until stop_link_train (mainline) */\n'
         '\tintel_hpd_block(encoder);\n'
         '\n'
         '\tlttpr_count = intel_dp_init_lttpr_and_dprx_caps(intel_dp);\n'
         '\n'
         '\tif (lttpr_count < 0)\n',
         1, "HPD blocked from the start of link training", "#127 X4; refs/linux intel_dp_link_training.c:2297"),
    Edit("E-DISP-HPDBLOCK-LT", DRM + "i915/display/intel_dp_link_training.c",
         '\t\t\t      const struct intel_crtc_state *crtc_state)\n'
         '{\n'
         '\tintel_dp->link_trained = true;\n',
         '\t\t\t      const struct intel_crtc_state *crtc_state)\n'
         '{\n'
         '\tstruct intel_encoder *encoder = &dp_to_dig_port(intel_dp)->base;\t/* BigSurf E-DISP-HPDBLOCK-LT: mainline */\n'
         '\n'
         '\tintel_dp->link_trained = true;\n',
         1, "stop_link_train's encoder", "#127 X4; refs/linux intel_dp_link_training.c:1777-1782"),
    Edit("E-DISP-HPDBLOCK-LT", DRM + "i915/display/intel_dp_link_training.c",
         '\t\tlt_dbg(intel_dp, DP_PHY_DPRX, "128b/132b intra-hop not clearing\\n");\n'
         '\t}\n'
         '}\n',
         '\t\tlt_dbg(intel_dp, DP_PHY_DPRX, "128b/132b intra-hop not clearing\\n");\n'
         '\t}\n'
         '\n'
         '\t/* BigSurf E-DISP-HPDBLOCK-LT: pulses that arrived during training are handled now (mainline) */\n'
         '\tintel_hpd_unblock(encoder);\n'
         '}\n',
         1, "HPD unblocked when link training stops", "#127 X4; refs/linux intel_dp_link_training.c:1798"),
    # ---- #617: the LUT Linux loads into a pipe's palette reaches the registry ----------------------------------------
    # Every post-CSC LUT load goes through intel_color_load_luts (intel_color_modeset, the fastset preload, the
    # vblank work of a colour commit; this tree never loads colour from a DSB). After the load the glue records the
    # LUT Linux loaded (crtc_state->post_csc_lut: entries, hash, first/middle/last entries, a load counter) and
    # queues its publication, with no register read. A flip without a colour change does not reach it.
    Edit("E-DISP-LUTLOADED", DRM + "i915/display/intel_color.c",
         'void intel_color_load_luts(const struct intel_crtc_state *crtc_state)\n'
         '{\n'
         '\tstruct intel_display *display = to_intel_display(crtc_state);\n'
         '\n'
         '\tif (crtc_state->dsb_color_vblank)\n'
         '\t\treturn;\n'
         '\n'
         '\tdisplay->funcs.color->load_luts(crtc_state);\n'
         '}\n',
         '/* BigSurf E-DISP-LUTLOADED: the loaded LUT goes to the record (glue/xe/bsxe_display_xe.c) */\n'
         'void bsxe_display_lut_loaded(const struct intel_crtc_state *crtc_state);\n'
         '\n'
         'void intel_color_load_luts(const struct intel_crtc_state *crtc_state)\n'
         '{\n'
         '\tstruct intel_display *display = to_intel_display(crtc_state);\n'
         '\n'
         '\tif (crtc_state->dsb_color_vblank)\n'
         '\t\treturn;\n'
         '\n'
         '\tdisplay->funcs.color->load_luts(crtc_state);\n'
         '\tbsxe_display_lut_loaded(crtc_state);\n'
         '}\n',
         1, "the loaded LUT reaches the record", "#617"),
    # ---- #100 D4a panic 2026-11-13: the shim's own spin locks ----------------------------------------------------
    # NullMoth takes its registry and queue lck_spin locks with interrupts as the caller has them. Code with
    # interrupts off takes them too: spin_lock/sched_pin/kernel_fpu_begin run nmx_critical_enter, and `current`,
    # kmalloc and kfree inside such a section reach nmx_thread_lock and big_lock. A holder with interrupts on can be
    # held in a rendezvous IPI (mp_rendezvous_action) while another CPU spins on the lock with interrupts off and never
    # joins the rendezvous: the 2026-11-13 deadlock on nmx_thread_lock (CPU 4 in nmx_thread_get under the lock, CPUs
    # 0, 2, 4 in the rendezvous, the spinner on CPU 7). XNU's rule, and Linux's (an irq-safe lock is taken irq-safe
    # everywhere, xe_hw_fence.c:93): every acquisition with interrupts off. The leaf locks save the holder's state in
    # one variable per lock (written after the lock is taken, read before it is dropped); cc_lock and the sleepqueue
    # chains, spin mutexes in FreeBSD (spinlock_enter), use the port's critical section, which nests per thread.
    Edit("E-NMX-SPINIRQ-THR", SHIM + "bsdcompat/src/nmx_kernel.c",
         "static lck_spin_t *nmx_thread_lock;\n",
         "static lck_spin_t *nmx_thread_lock;\n"
         "/* BigSurf E-NMX-SPINIRQ-THR: nmx_thread_lock is taken with interrupts off; every section is a leaf */\n"
         "static boolean_t nmx_thread_lock_was;\n"
         "#define lck_spin_lock(l) do { boolean_t was_ = ml_set_interrupts_enabled(FALSE); (lck_spin_lock)(l); \\\n"
         "                              nmx_thread_lock_was = was_; } while (0)\n"
         "#define lck_spin_unlock(l) do { boolean_t was_ = nmx_thread_lock_was; (lck_spin_unlock)(l); \\\n"
         "                                (void)ml_set_interrupts_enabled(was_); } while (0)\n",
         1, "the thread and process registry lock is taken with interrupts off",
         "#100 D4a panic Kernel-2026-11-13-033005"),
    Edit("E-NMX-SPINIRQ-BIG", SHIM + "bsdcompat/src/nmx_malloc.c",
         "static lck_spin_t *big_lock;\n",
         "static lck_spin_t *big_lock;\n"
         "/* BigSurf E-NMX-SPINIRQ-BIG: big_lock is taken with interrupts off (kfree and GFP_ATOMIC kmalloc inside\n"
         " * spin_lock sections reach it); every section is a leaf */\n"
         "extern boolean_t ml_set_interrupts_enabled(boolean_t enable);\n"
         "static boolean_t big_lock_was;\n"
         "#define lck_spin_lock(l) do { boolean_t was_ = ml_set_interrupts_enabled(FALSE); (lck_spin_lock)(l); \\\n"
         "                              big_lock_was = was_; } while (0)\n"
         "#define lck_spin_unlock(l) do { boolean_t was_ = big_lock_was; (lck_spin_unlock)(l); \\\n"
         "                                (void)ml_set_interrupts_enabled(was_); } while (0)\n",
         1, "the large-block table lock is taken with interrupts off", "#100 D4a panic Kernel-2026-11-13-033005"),
    Edit("E-NMX-SPINIRQ-PG", SHIM + "bsdcompat/src/nmx_page.c",
         "static lck_spin_t *pg_lock;               /* registry, chunk list and free list */\n",
         "static lck_spin_t *pg_lock;               /* the pool lock (registry comment above) */\n"
         "/* BigSurf E-NMX-SPINIRQ-PG: pg_lock is taken with interrupts off (page allocation and lookup inside spin_lock\n"
         " * sections reach it); every section is a leaf */\n"
         "extern boolean_t ml_set_interrupts_enabled(boolean_t enable);\n"
         "static boolean_t pg_lock_was;\n"
         "#define lck_spin_lock(l) do { boolean_t was_ = ml_set_interrupts_enabled(FALSE); (lck_spin_lock)(l); \\\n"
         "                              pg_lock_was = was_; } while (0)\n"
         "#define lck_spin_unlock(l) do { boolean_t was_ = pg_lock_was; (lck_spin_unlock)(l); \\\n"
         "                                (void)ml_set_interrupts_enabled(was_); } while (0)\n",
         1, "the page registry lock is taken with interrupts off", "#100 D4a panic Kernel-2026-11-13-033005"),
    Edit("E-NMX-SPINIRQ-CC", SHIM + "bsdcompat/src/nmx_task.c",
         "static lck_spin_t *cc_lock;\n",
         "static lck_spin_t *cc_lock;\n"
         "/* BigSurf E-NMX-SPINIRQ-CC: cc_lock is taken inside the port's critical section (interrupts off), as FreeBSD\n"
         " * takes its callout lock as a spin mutex; callout_reset runs inside spin_lock sections */\n"
         "void nmx_critical_enter(void);\n"
         "void nmx_critical_exit(void);\n"
         "#define lck_spin_lock(l) do { nmx_critical_enter(); (lck_spin_lock)(l); } while (0)\n"
         "#define lck_spin_unlock(l) do { (lck_spin_unlock)(l); nmx_critical_exit(); } while (0)\n",
         1, "the callout lock is taken with interrupts off", "#100 D4a panic Kernel-2026-11-13-033005"),
    Edit("E-NMX-SPINIRQ-SQ", SHIM + "bsdcompat/src/nmx_sleep.c",
         "static struct sleepq_chain sc_table[SC_TABLESIZE];\n",
         "static struct sleepq_chain sc_table[SC_TABLESIZE];\n"
         "/* BigSurf E-NMX-SPINIRQ-SQ: a chain lock is taken inside the port's critical section (interrupts off), as\n"
         " * FreeBSD's sleepq_lock is a spin mutex; wake-ups run inside spin_lock sections (dma_fence_signal) */\n"
         "void nmx_critical_enter(void);\n"
         "void nmx_critical_exit(void);\n"
         "#define lck_spin_lock(l) do { nmx_critical_enter(); (lck_spin_lock)(l); } while (0)\n"
         "#define lck_spin_unlock(l) do { (lck_spin_unlock)(l); nmx_critical_exit(); } while (0)\n",
         1, "the sleepqueue chain locks are taken with interrupts off", "#100 D4a panic Kernel-2026-11-13-033005"),
    # #676 ownership instruments (glue/xe/bsxe_own.c, glue/include/bsxe_own_core.h): with the IOMMU off a GPU
    # write lands at whatever physical address its tables hold. Every entry xe writes is checked against the
    # pages the driver owns (nmx_page.c registry) and counted per page; a page leaving the driver while named,
    # or before the TLB invalidation of its last unmapping was acknowledged, is kept; free pool pages carry a
    # pattern checked when handed out. E-PT-POPULATE-CHUNK is mainline's fix of the chunked GPU-path populate.
    Edit("E-NMX-OWN-PAGE", SHIM + "bsdcompat/include/vm/vm_page.h",
         "    void *nmx_pins;                 /* user-page pins this page is held by (see nmx_user_pages_pin) */\n"
         "};\n",
         "    void *nmx_pins;                 /* user-page pins this page is held by (see nmx_user_pages_pin) */\n"
         "    /* BigSurf E-NMX-OWN-PAGE: GPU ownership state (#676, nmx_page.c E-NMX-OWN) */\n"
         "    volatile u_int nmx_gpu_refs;    /* GPU page-table entries naming this page */\n"
         "    volatile u_int nmx_ggtt_refs;   /* of those, GGTT entries */\n"
         "    volatile u_int nmx_ext_refs;    /* scanout and KMS pins of another owner's page */\n"
         "    volatile u_int nmx_own_flags;   /* NMX_OWN_* */\n"
         "    u_int nmx_unmap_seq[2];         /* per-GT TLB invalidation seqno current at the last unmapping, 0: none */\n"
         "};\n",
         1, "per-page GPU entry count, external pins, ownership flags and unmapping seqnos", "#676 ownership instruments"),
    Edit("E-NMX-OWN", SHIM + "bsdcompat/src/nmx_page.c",
         "static uint64_t pages_live;                /* pages currently handed out (all kinds) */\n",
         "static uint64_t pages_live;                /* pages currently handed out (all kinds) */\n"
         "/* BigSurf E-NMX-OWN: ownership instruments (#676), defined after the user-pin section */\n"
         "void nmx_own_pooled(struct vm_page *m);\n"
         "int nmx_own_unpool(struct vm_page *m);\n"
         "void nmx_own_freed(struct vm_page *m, int chunk);\n"
         "int nmx_own_leave(struct vm_page *m, void *caller);\n"
         "static vm_page_t phys_page_acquire(vm_paddr_t pa, void *kva, bool ext);\n"
         "void nmx_page_fill_nt(uint64_t *p, uint64_t v, size_t n);   /* BigSurf E-NMX-OWN-NT */\n"
         "unsigned long long bsxe_wt_now(void);                       /* BigSurf E-BO-WAIT-POOL: glue/xe/bsxe_wait.c */\n"
         "void bsxe_wt_pool_grow(unsigned long long t0);\n",
         1, "ownership of every page the GPU may name, checked at page-table writes and at release", "#676 ownership instruments"),
    Edit("E-NMX-OWN", SHIM + "bsdcompat/src/nmx_page.c",
         "            lck_spin_unlock(pg_lock);\n"
         "            m->plinks.s.ss.sle_next = NULL;\n"
         "            return m;\n",
         "            lck_spin_unlock(pg_lock);\n"
         "            m->plinks.s.ss.sle_next = NULL;\n"
         "            /* BigSurf E-NMX-OWN: a free page something wrote is not handed out (pool-poison) */\n"
         "            if (nmx_own_unpool(m))\n"
         "                continue;\n"
         "            return m;\n",
         1, "ownership of every page the GPU may name, checked at page-table writes and at release", "#676 ownership instruments"),
    Edit("E-NMX-OWN", SHIM + "bsdcompat/src/nmx_page.c",
         "void vm_page_free(vm_page_t m)\n"
         "{\n",
         "static void page_free_now(vm_page_t m);\n"
         "/* BigSurf E-NMX-OWN: a page a GPU entry still names, or whose last unmapping awaits its TLB invalidation, stays\n"
         " * (nmx_own_leave); a chunk page goes on the free list with the pool pattern. page_free_now is the release, also\n"
         " * of a held page once its last entry is gone and acknowledged (nmx_own_drain) */\n"
         "void vm_page_free(vm_page_t m)\n"
         "{\n"
         "    struct backing *bk = m->nmx_alloc;\n"
         "    if (bk == NULL || bk->kind == BK_FICTITIOUS)\n"
         "        return;\n"
         "    if (nmx_own_leave(m, __builtin_return_address(0)))\n"
         "        return;\n"
         "    nmx_own_freed(m, bk->kind == BK_CHUNK);\n"
         "    page_free_now(m);\n"
         "}\n"
         "\n"
         "/* the release itself: the page goes back to its backing, which goes when its last page is back */\n"
         "static void page_free_now(vm_page_t m)\n"
         "{\n",
         1, "ownership of every page the GPU may name, checked at page-table writes and at release", "#676 ownership instruments"),
    Edit("E-NMX-OWN", SHIM + "bsdcompat/src/nmx_page.c",
         "/*\n"
         " * ---- VM objects: anonymous page containers",
         "/* BigSurf E-NMX-OWN: the ownership instruments (#676) */\n"
         "void pmap_invalidate_cache_range(vm_offset_t sva, vm_offset_t eva);\n"
         "/*\n"
         " * BigSurf E-NMX-OWN (#676): what the driver owns, checked where an address enters a GPU page table and where a page\n"
         " * leaves the driver. With the IOMMU off a GPU write lands at whatever physical address its page tables hold.\n"
         " * - nmx_own_kind: whether a physical page is the driver's now: a pool page handed out (1), a run (2), a pinned user\n"
         " *   page (3), a scanout or KMS page (4); or not: no record (-1), a record the pool holds free, held or leaked (-2),\n"
         " *   a record nobody owns (-3: a user page no longer pinned, kmalloc memory reached through virt_to_page).\n"
         " * - nmx_own_swap: glue/xe/bsxe_own.c keeps a shadow of every GPU page-table entry it writes and calls this for each\n"
         " *   change; each page counts the entries naming it, and when the last one goes it keeps the TLB invalidation\n"
         " *   seqnos current then (the invalidation covering that unmapping is issued after it, so it has a seqno >= these).\n"
         " * - own_should_hold: a page leaving the driver (pool free, run free, last userptr pin; a TTM pool page so named is\n"
         " *   freed instead of pooled) while an entry still names it, or whose last entry went before any invalidation\n"
         " *   issued since was acknowledged, is held until its last entry is gone and that is acknowledged (nmx_own_drain,\n"
         " *   kicked from the G2H acknowledgement and when a held page's last entry goes). A page named only by GGTT\n"
         " *   entries is 6.14's order for every GGTT-bound BO, not a stale mapping: ttm_bo_release frees the pages\n"
         " *   (ttm_bo.c:311) before xe_ttm_bo_destroy removes the BO's node (xe_bo.c:1218), and for an imported BO the\n"
         " *   dma-buf goes before it too (xe_bo.c:1211); it counts page-leave-ggtt, a PPGTT entry page-leave-mapped.\n"
         " * - nmx_own_poison / nmx_own_unpool: a free-list page carries a pattern, checked when it is handed out again.\n"
         " * Counters and first occurrences in nmx_own_stats (debug.bigsurfxe_stale_refs). With an IOMMU active device\n"
         " * addresses are not physical addresses and nothing here applies.\n"
         " */\n"
         "#define NMX_OWN_POOLED 0x1u                /* on the free list (chunk) or freed and awaiting its run's release */\n"
         "#define NMX_OWN_POISONED 0x2u              /* filled with NMX_OWN_PATTERN when it went on the free list */\n"
         "#define NMX_OWN_LEAKED 0x8u                /* no memory to hold it, or disturbed while free: never reused */\n"
         "#define NMX_OWN_CLOSED 0x10u               /* its last unmapping was a VM close (6.14 sends no invalidation there) */\n"
         "#define NMX_OWN_PATTERN 0xb16f5eedf00dfaceULL\n"
         "/* nmx_own_stats indices (glue/xnu/service/ServiceSysctl.cpp prints them in this order) */\n"
         "enum {\n"
         "    NMX_OWN_FOREIGN, NMX_OWN_FOREIGN_PA, NMX_OWN_FOREIGN_WHAT, NMX_OWN_FOREIGN_CALLER,\n"
         "    NMX_OWN_MAPPED, NMX_OWN_MAPPED_PA, NMX_OWN_MAPPED_WHAT, NMX_OWN_MAPPED_CALLER,\n"
         "    NMX_OWN_EARLY, NMX_OWN_EARLY_PA, NMX_OWN_EARLY_WHAT, NMX_OWN_EARLY_CALLER,\n"
         "    NMX_OWN_CLOSED_LEAVE, NMX_OWN_CLOSED_PA,\n"
         "    NMX_OWN_POISON, NMX_OWN_POISON_PFN, NMX_OWN_POISON_OFF, NMX_OWN_POISON_B0, NMX_OWN_POISON_B1,\n"
         "    NMX_OWN_UNDERFLOW, NMX_OWN_UNDERFLOW_PA, NMX_OWN_HELD_NOW, NMX_OWN_LEAKED_NOW, NMX_OWN_GGTT_LEAVE, NMX_OWN_NSTATS\n"
         "};\n"
         "extern uint64_t nmx_own_stats[NMX_OWN_NSTATS];\n"
         "uint64_t nmx_own_stats[NMX_OWN_NSTATS];\n"
         "int bsxe_tlb_seq_passed(const u_int seq[2]);\n"
         "void bsxe_own_held_kick(void);\n"
         "int nmx_own_kind(uint64_t pa);\n"
         "int nmx_own_swap(uint64_t npa, u_int nn, uint64_t opa, u_int on, const u_int *seq, int closed, int ggtt,\n"
         "                 uint64_t *bad);\n"
         "void nmx_own_foreign(uint64_t pa, int cls, int where, void *caller);\n"
         "uint64_t nmx_own_quarantine(int table);\n"
         "void nmx_own_drain(void);\n"
         "void nmx_own_ext(uint64_t pa, uint64_t len, int add);\n"
         "int nmx_own_ttm_give(struct vm_page *p, u_int n);\n"
         "void nmx_own_ranges(uint64_t out[8][3]);\n"
         "\n"
         "static vm_page_t own_quarantine_page[2];   /* [0] takes stray leaf entries, [1] stray table entries (stays zero) */\n"
         "static int own_off = -1;                   /* 1 with an IOMMU: device addresses are not physical addresses */\n"
         "\n"
         "static int own_disabled(void)\n"
         "{\n"
         "    if (__builtin_expect(own_off < 0, 0))\n"
         "        own_off = nmx_xnu_iommu_active() != 0;\n"
         "    return own_off;\n"
         "}\n"
         "\n"
         "/*\n"
         " * Two levels. Always (without an IOMMU): every page-table entry is counted on the page it names, and a page\n"
         " * released while an entry still names it, or before its last unmapping is acknowledged, is held back from\n"
         " * reuse (nmx_own_leave, nmx_own_drain). That happens in everyday use: a released framebuffer stays named by its\n"
         " * GGTT entries (own-held 14400 pages for a 5120x2880 one, page-leave-ggtt in the tens of thousands per boot,\n"
         " * Surface Laptop 7, macOS 25G241), and a plane scanning a reused page shows another owner's data.\n"
         " * Only with boot argument bigsurf-xe-own=1 (own_checks): the checks that look for a second owner (#676, whose\n"
         " * cause was the boot loader's memory map): an entry naming a page the driver does not own goes to the\n"
         " * quarantine page, a freed pool page is filled with a pattern and read back when it is handed out again.\n"
         " */\n"
         "int bsxe_own_requested(void);              /* glue/xnu/service/BigSurfXe.cpp: boot argument bigsurf-xe-own */\n"
         "static int own_checks_on = -1;\n"
         "\n"
         "static int own_checks(void)\n"
         "{\n"
         "    if (__builtin_expect(own_checks_on < 0, 0))\n"
         "        own_checks_on = bsxe_own_requested() != 0;\n"
         "    return own_checks_on;\n"
         "}\n"
         "\n"
         "static void own_first(int idx, uint64_t a, uint64_t b, uint64_t c)\n"
         "{\n"
         "    if (__atomic_fetch_add(&nmx_own_stats[idx], 1, __ATOMIC_RELAXED) == 0) {\n"
         "        nmx_own_stats[idx + 1] = a;\n"
         "        nmx_own_stats[idx + 2] = b;\n"
         "        nmx_own_stats[idx + 3] = c;\n"
         "    }\n"
         "}\n"
         "\n"
         "static int own_kind_locked(const struct vm_page *m)\n"
         "{\n"
         "    if (m == NULL)\n"
         "        return -1;\n"
         "    const struct backing *bk = m->nmx_alloc;\n"
         "    u_int f = m->nmx_own_flags;\n"
         "    if (bk == NULL || bk->kind == BK_FICTITIOUS) {\n"
         "        if (m->nmx_pins != NULL)\n"
         "            return 3;\n"
         "        if (m->nmx_ext_refs != 0)\n"
         "            return 4;\n"
         "        return (f & (NMX_OWN_HELD | NMX_OWN_LEAKED)) != 0 ? -2 : -3;\n"
         "    }\n"
         "    if ((f & (NMX_OWN_POOLED | NMX_OWN_HELD | NMX_OWN_LEAKED)) != 0)\n"
         "        return -2;\n"
         "    return bk->kind == BK_CHUNK ? 1 : 2;\n"
         "}\n"
         "\n"
         "int nmx_own_kind(uint64_t pa)\n"
         "{\n"
         "    if (own_disabled() || !own_checks())\n"
         "        return 1;\n"
         "    unsigned s = reg_lock((vm_paddr_t)pa >> PAGE_SHIFT);\n"
         "    int k = own_kind_locked(reg_find_locked((vm_paddr_t)pa >> PAGE_SHIFT));\n"
         "    reg_unlock(s);\n"
         "    return k;\n"
         "}\n"
         "\n"
         "/* nmx_own_swap's check of new pages [pfn, pfn + n) of one leaf, its stripe lock held: the class of the first page,\n"
         " * or of the first that is not the driver's (negative, *bad its address) */\n"
         "static int own_check_locked(vm_paddr_t pfn, u_int n, uint64_t *bad)\n"
         "{\n"
         "    int k = 0;\n"
         "    for (u_int i = 0; i < n; i++) {\n"
         "        int c = own_kind_locked(reg_find_locked(pfn + i));\n"
         "        if (c < 0) {\n"
         "            *bad = (uint64_t)(pfn + i) << PAGE_SHIFT;\n"
         "            return c;\n"
         "        }\n"
         "        if (i == 0)\n"
         "            k = c;\n"
         "    }\n"
         "    return k;\n"
         "}\n"
         "\n"
         "/* nmx_own_swap: an entry now names pages [pfn, pfn + n) of one leaf, its stripe lock held */\n"
         "static void own_count_locked(vm_paddr_t pfn, u_int n, int ggtt)\n"
         "{\n"
         "    pg_stripe[reg_stripe(pfn)].bound += n;\n"
         "    for (u_int i = 0; i < n; i++) {\n"
         "        struct vm_page *m = reg_find_locked(pfn + i);\n"
         "        if (m == NULL)\n"
         "            continue;\n"
         "        __atomic_fetch_add(&m->nmx_gpu_refs, 1, __ATOMIC_RELAXED);\n"
         "        if (ggtt)\n"
         "            __atomic_fetch_add(&m->nmx_ggtt_refs, 1, __ATOMIC_RELAXED);\n"
         "    }\n"
         "}\n"
         "\n"
         "/* nmx_own_swap: an entry stops naming pages [pfn, pfn + n) of one leaf, its stripe lock held */\n"
         "static void own_uncount_locked(vm_paddr_t pfn, u_int n, const u_int *seq, int closed, int ggtt,\n"
         "                               struct backing **retired, int *kick)\n"
         "{\n"
         "    for (u_int i = 0; i < n; i++) {\n"
         "        struct vm_page *m = reg_find_locked(pfn + i);\n"
         "        if (m == NULL)\n"
         "            continue;\n"
         "        if (m->nmx_gpu_refs == 0) {\n"
         "            if (__atomic_fetch_add(&nmx_own_stats[NMX_OWN_UNDERFLOW], 1, __ATOMIC_RELAXED) == 0)\n"
         "                nmx_own_stats[NMX_OWN_UNDERFLOW_PA] = (uint64_t)(pfn + i) << PAGE_SHIFT;\n"
         "            continue;\n"
         "        }\n"
         "        if (ggtt && m->nmx_ggtt_refs != 0)\n"
         "            __atomic_fetch_sub(&m->nmx_ggtt_refs, 1, __ATOMIC_RELAXED);\n"
         "        if (__atomic_sub_fetch(&m->nmx_gpu_refs, 1, __ATOMIC_SEQ_CST) != 0)\n"
         "            continue;\n"
         "        if (seq != NULL) {\n"
         "            m->nmx_unmap_seq[0] = seq[0];\n"
         "            m->nmx_unmap_seq[1] = seq[1];\n"
         "            if (closed)\n"
         "                __atomic_fetch_or(&m->nmx_own_flags, NMX_OWN_CLOSED, __ATOMIC_RELAXED);\n"
         "            else\n"
         "                __atomic_fetch_and(&m->nmx_own_flags, ~NMX_OWN_CLOSED, __ATOMIC_RELAXED);\n"
         "        }\n"
         "        if (__atomic_load_n(&m->nmx_own_flags, __ATOMIC_SEQ_CST) & NMX_OWN_HELD)\n"
         "            *kick = 1;\n"
         "        else\n"
         "            fictitious_retire_locked(m, retired);\n"
         "    }\n"
         "}\n"
         "\n"
         "/* pages from pfn up to n, or to the end of pfn's leaf if that comes first */\n"
         "static u_int reg_leaf_span(vm_paddr_t pfn, u_int n)\n"
         "{\n"
         "    u_int room = REG_LEAF_PAGES - (u_int)(pfn & (REG_LEAF_PAGES - 1));\n"
         "    return n < room ? n : room;\n"
         "}\n"
         "\n"
         "/*\n"
         " * One page-table entry changes from naming the nold pages at opa to naming the nn pages at npa (a count of 0: none).\n"
         " * The new pages are counted only when every one is the driver's; otherwise the class of the first that is not is\n"
         " * returned and *bad is its address. An old page whose count reaches 0 keeps seq (when given) as the invalidation\n"
         " * that must be acknowledged before it may leave, and whether that unmapping was a VM close. ggtt: a GGTT entry. A\n"
         " * held page whose last entry goes is offered to nmx_own_drain.\n"
         " * The counts change under the stripe lock of each page's leaf. xe aligns a 4 KiB, 64 KiB or 2 MiB entry's pages to\n"
         " * the entry's size, so each side of a call lies in one leaf: the new pages are checked and counted under one hold,\n"
         " * and the old pages uncounted under one (the same hold when both lie in one stripe). A 1 GiB entry spans 512 leaves:\n"
         " * its pages are checked leaf by leaf, then counted leaf by leaf, one hold at a time.\n"
         " */\n"
         "int nmx_own_swap(uint64_t npa, u_int nn, uint64_t opa, u_int on, const u_int *seq, int closed, int ggtt,\n"
         "                 uint64_t *bad)\n"
         "{\n"
         "    vm_paddr_t npfn = (vm_paddr_t)npa >> PAGE_SHIFT, opfn = (vm_paddr_t)opa >> PAGE_SHIFT;\n"
         "    struct backing *retired = NULL;\n"
         "    int k = 0, kick = 0;\n"
         "    if (own_disabled())\n"
         "        return 1;\n"
         "    /* without own_checks the new pages are counted with one lookup each and no ownership class is looked at */\n"
         "    const int checks = own_checks();\n"
         "    if (nn != 0 && reg_leaf_span(npfn, nn) == nn) {\n"
         "        unsigned s = reg_lock(npfn);\n"
         "        k = checks ? own_check_locked(npfn, nn, bad) : 1;\n"
         "        if (k > 0)\n"
         "            own_count_locked(npfn, nn, ggtt);\n"
         "        if (on != 0 && reg_leaf_span(opfn, on) == on && reg_stripe(opfn) == s) {\n"
         "            own_uncount_locked(opfn, on, seq, closed, ggtt, &retired, &kick);\n"
         "            on = 0;\n"
         "        }\n"
         "        reg_unlock(s);\n"
         "    } else if (nn != 0) {\n"
         "        k = 1;\n"
         "        for (u_int i = 0; checks && i < nn && k > 0;) {\n"
         "            u_int n = reg_leaf_span(npfn + i, nn - i);\n"
         "            unsigned s = reg_lock(npfn + i);\n"
         "            int c = own_check_locked(npfn + i, n, bad);\n"
         "            reg_unlock(s);\n"
         "            if (c < 0 || i == 0)\n"
         "                k = c;\n"
         "            i += n;\n"
         "        }\n"
         "        for (u_int i = 0; k > 0 && i < nn;) {\n"
         "            u_int n = reg_leaf_span(npfn + i, nn - i);\n"
         "            unsigned s = reg_lock(npfn + i);\n"
         "            own_count_locked(npfn + i, n, ggtt);\n"
         "            reg_unlock(s);\n"
         "            i += n;\n"
         "        }\n"
         "    }\n"
         "    for (u_int i = 0; i < on;) {\n"
         "        u_int n = reg_leaf_span(opfn + i, on - i);\n"
         "        unsigned s = reg_lock(opfn + i);\n"
         "        own_uncount_locked(opfn + i, n, seq, closed, ggtt, &retired, &kick);\n"
         "        reg_unlock(s);\n"
         "        i += n;\n"
         "    }\n"
         "    fictitious_free_list(retired);\n"
         "    if (kick)\n"
         "        bsxe_own_held_kick();\n"
         "    return k;\n"
         "}\n"
         "\n"
         "/* an entry about to name a page the driver does not own; where: 1 PPGTT write, 2 PPGTT encode, 3 GGTT write */\n"
         "void nmx_own_foreign(uint64_t pa, int cls, int where, void *caller)\n"
         "{\n"
         "    own_first(NMX_OWN_FOREIGN, pa, ((uint64_t)(uint32_t)-cls << 8) | (uint64_t)where, (uint64_t)(uintptr_t)caller);\n"
         "}\n"
         "\n"
         "/* a zeroed page of the pool's own that takes a stray entry instead of the page it named (0: none could be had) */\n"
         "uint64_t nmx_own_quarantine(int table)\n"
         "{\n"
         "    vm_page_t *slot = &own_quarantine_page[table != 0];\n"
         "    vm_page_t q = __atomic_load_n(slot, __ATOMIC_ACQUIRE);\n"
         "    if (q == NULL) {\n"
         "        vm_page_t prev = NULL;\n"
         "        q = vm_page_alloc_noobj(VM_ALLOC_WIRED | VM_ALLOC_ZERO);\n"
         "        if (q == NULL)\n"
         "            return 0;\n"
         "        if (!__atomic_compare_exchange_n(slot, &prev, q, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {\n"
         "            vm_page_free(q);\n"
         "            q = prev;\n"
         "        }\n"
         "    }\n"
         "    return q->phys_addr;\n"
         "}\n"
         "\n"
         "void nmx_own_pooled(struct vm_page *m)\n"
         "{\n"
         "    m->nmx_own_flags = NMX_OWN_POOLED;\n"
         "}\n"
         "\n"
         "/* page_free_now: a chunk page goes on the free list with the pattern, written past the CPU caches so that a\n"
         " * device write that bypasses them is seen (E-NMX-OWN-NT: non-temporal stores, which evict the lines they\n"
         " * write; the 64 clflush per page they replace made a 10 MB free 23 ms of its caller, #880); a run page is\n"
         " * freed until its run goes back */\n"
         "void nmx_own_freed(struct vm_page *m, int chunk)\n"
         "{\n"
         "    if (!chunk || !own_checks()) {   /* no pattern without own_checks, so nmx_own_unpool reads nothing */\n"
         "        __atomic_fetch_or(&m->nmx_own_flags, NMX_OWN_POOLED, __ATOMIC_RELEASE);\n"
         "        return;\n"
         "    }\n"
         "    nmx_page_fill_nt(m->nmx_kva, NMX_OWN_PATTERN, PAGE_SIZE / sizeof(uint64_t));\n"
         "    m->nmx_unmap_seq[0] = m->nmx_unmap_seq[1] = 0;\n"
         "    __atomic_store_n(&m->nmx_own_flags, NMX_OWN_POOLED | NMX_OWN_POISONED, __ATOMIC_RELEASE);\n"
         "}\n"
         "\n"
         "/* single_alloc took m off the free list: 1 when its pattern was disturbed (m is kept out of use) */\n"
         "int nmx_own_unpool(struct vm_page *m)\n"
         "{\n"
         "    u_int f = __atomic_exchange_n(&m->nmx_own_flags, 0, __ATOMIC_ACQ_REL);\n"
         "    if ((f & NMX_OWN_POISONED) == 0)\n"
         "        return 0;\n"
         "    const uint64_t *p = m->nmx_kva;\n"
         "    for (size_t i = 0; i < PAGE_SIZE / sizeof(uint64_t); i++) {\n"
         "        if (p[i] == NMX_OWN_PATTERN)\n"
         "            continue;\n"
         "        if (__atomic_fetch_add(&nmx_own_stats[NMX_OWN_POISON], 1, __ATOMIC_RELAXED) == 0) {\n"
         "            size_t off = (i * sizeof(uint64_t)) & ~(size_t)15;\n"
         "            nmx_own_stats[NMX_OWN_POISON_PFN] = m->phys_addr >> PAGE_SHIFT;\n"
         "            nmx_own_stats[NMX_OWN_POISON_OFF] = off;\n"
         "            memcpy(&nmx_own_stats[NMX_OWN_POISON_B0], (const char *)p + off, 16);\n"
         "        }\n"
         "        m->nmx_own_flags = NMX_OWN_LEAKED;\n"
         "        __atomic_fetch_add(&nmx_own_stats[NMX_OWN_LEAKED_NOW], 1, __ATOMIC_RELAXED);\n"
         "        return 1;\n"
         "    }\n"
         "    return 0;\n"
         "}\n"
         "\n"
         "/*\n"
         " * Whether a page with no GPU entry left may go now: no unmapping awaits an acknowledged invalidation, or its last\n"
         " * unmapping was a VM close (6.14 sends none; counted). Clears the unmapping record when it may.\n"
         " */\n"
         "static int own_unmapped(struct vm_page *m)\n"
         "{\n"
         "    u_int seq[2] = { m->nmx_unmap_seq[0], m->nmx_unmap_seq[1] };\n"
         "    u_int closed = m->nmx_own_flags & NMX_OWN_CLOSED;\n"
         "    int passed = (seq[0] | seq[1]) == 0 || bsxe_tlb_seq_passed(seq);\n"
         "    if (!passed && !closed)\n"
         "        return 0;\n"
         "    if (!passed && __atomic_fetch_add(&nmx_own_stats[NMX_OWN_CLOSED_LEAVE], 1, __ATOMIC_RELAXED) == 0)\n"
         "        nmx_own_stats[NMX_OWN_CLOSED_PA] = m->phys_addr;\n"
         "    m->nmx_unmap_seq[0] = m->nmx_unmap_seq[1] = 0;\n"
         "    __atomic_fetch_and(&m->nmx_own_flags, ~NMX_OWN_CLOSED, __ATOMIC_RELAXED);\n"
         "    return 1;\n"
         "}\n"
         "\n"
         "/* BigSurf E-NMX-FICTITIOUS: classify the last release while holding the page's stripe lock\n"
         " * for user pins, so the registry and the deferred hold change together. */\n"
         "static int own_should_hold(vm_page_t m, uint64_t kind, void *caller)\n"
         "{\n"
         "    u_int refs = __atomic_load_n(&m->nmx_gpu_refs, __ATOMIC_ACQUIRE);\n"
         "    if (refs > __atomic_load_n(&m->nmx_ggtt_refs, __ATOMIC_ACQUIRE))\n"
         "        own_first(NMX_OWN_MAPPED, m->phys_addr, kind << 32 | refs, (uint64_t)(uintptr_t)caller);\n"
         "    else if (refs != 0)\n"
         "        __atomic_fetch_add(&nmx_own_stats[NMX_OWN_GGTT_LEAVE], 1, __ATOMIC_RELAXED);\n"
         "    else if (own_unmapped(m))\n"
         "        return 0;\n"
         "    else\n"
         "        own_first(NMX_OWN_EARLY, m->phys_addr, kind, (uint64_t)(uintptr_t)caller);\n"
         "    return 1;\n"
         "}\n"
         "\n"
         "/* h->m is held back from reuse; the stripe lock of its pfn is held, and pg_lock is taken inside it for own_held */\n"
         "static bool own_hold_locked(struct pin_ref *h)\n"
         "{\n"
         "    __atomic_fetch_or(&h->m->nmx_own_flags, NMX_OWN_HELD, __ATOMIC_SEQ_CST);\n"
         "    lck_spin_lock(pg_lock);\n"
         "    h->next = own_held;\n"
         "    own_held = h;\n"
         "    lck_spin_unlock(pg_lock);\n"
         "    __atomic_fetch_add(&nmx_own_stats[NMX_OWN_HELD_NOW], 1, __ATOMIC_RELAXED);\n"
         "    /* The ack path can run between the first readiness check and publication of this hold. */\n"
         "    return h->m->nmx_gpu_refs == 0 &&\n"
         "           ((h->m->nmx_unmap_seq[0] | h->m->nmx_unmap_seq[1]) == 0 || bsxe_tlb_seq_passed(h->m->nmx_unmap_seq));\n"
         "}\n"
         "\n"
         "/* A pool or run page awaiting invalidation stays on the existing hold list. */\n"
         "int nmx_own_leave(struct vm_page *m, void *caller)\n"
         "{\n"
         "    const struct backing *bk = m->nmx_alloc;\n"
         "    if (!own_should_hold(m, bk != NULL && bk->kind == BK_RUN ? 2 : 1, caller))\n"
         "        return 0;\n"
         "    struct pin_ref *h = malloc(sizeof(*h), M_NMXPAGE, M_NOWAIT);\n"
         "    if (h == NULL) {\n"
         "        __atomic_fetch_or(&m->nmx_own_flags, NMX_OWN_LEAKED, __ATOMIC_RELEASE);\n"
         "        __atomic_fetch_add(&nmx_own_stats[NMX_OWN_LEAKED_NOW], 1, __ATOMIC_RELAXED);\n"
         "        return 1;\n"
         "    }\n"
         "    h->m = m;\n"
         "    h->pin = NULL;\n"
         "    unsigned s = reg_lock(page_pfn(m));\n"
         "    bool ready = own_hold_locked(h);\n"
         "    reg_unlock(s);\n"
         "    if (ready)\n"
         "        bsxe_own_held_kick();\n"
         "    return 1;\n"
         "}\n"
         "\n"
         "/* thread context: releases pages after their last unmapping is acknowledged */\n"
         "void nmx_own_drain(void)\n"
         "{\n"
         "    lck_spin_lock(pg_lock);\n"
         "    struct pin_ref *h = own_held;\n"
         "    own_held = NULL;\n"
         "    lck_spin_unlock(pg_lock);\n"
         "    while (h != NULL) {\n"
         "        struct pin_ref *next = h->next;\n"
         "        struct vm_page *m = h->m;\n"
         "        struct user_pin *pin = h->pin;\n"
         "        struct backing *retired = NULL;\n"
         "        unsigned s = reg_lock(page_pfn(m));\n"
         "        bool ready = m->nmx_gpu_refs == 0 && own_unmapped(m);\n"
         "        if (ready) {\n"
         "            __atomic_fetch_and(&m->nmx_own_flags, ~(NMX_OWN_HELD | NMX_OWN_CLOSED), __ATOMIC_RELEASE);\n"
         "            __atomic_fetch_sub(&nmx_own_stats[NMX_OWN_HELD_NOW], 1, __ATOMIC_RELAXED);\n"
         "            if (pin != NULL)\n"
         "                fictitious_retire_locked(m, &retired);\n"
         "        } else {\n"
         "            lck_spin_lock(pg_lock);\n"
         "            h->next = own_held;\n"
         "            own_held = h;\n"
         "            lck_spin_unlock(pg_lock);\n"
         "        }\n"
         "        reg_unlock(s);\n"
         "        if (ready) {\n"
         "            if (pin != NULL) {\n"
         "                pin_put(pin);\n"
         "                fictitious_free_list(retired);\n"
         "            } else {\n"
         "                nmx_own_freed(m, ((struct backing *)m->nmx_alloc)->kind == BK_CHUNK);\n"
         "                page_free_now(m);\n"
         "                free(h, M_NMXPAGE);\n"
         "            }\n"
         "        }\n"
         "        h = next;\n"
         "    }\n"
         "}\n"
         "\n"
         "/* scanout and KMS memory (glue/xnu/uapi): pages a different owner wires */\n"
         "void nmx_own_ext(uint64_t pa, uint64_t len, int add)\n"
         "{\n"
         "    if (own_disabled())\n"
         "        return;\n"
         "    for (uint64_t off = 0; off < len; off += PAGE_SIZE) {\n"
         "        if (add) {\n"
         "            phys_page_acquire(pa + off, NULL, true);\n"
         "            continue;\n"
         "        }\n"
         "        struct backing *retired = NULL;\n"
         "        unsigned s = reg_lock((vm_paddr_t)(pa + off) >> PAGE_SHIFT);\n"
         "        vm_page_t m = reg_find_locked((vm_paddr_t)(pa + off) >> PAGE_SHIFT);\n"
         "        if (m != NULL && m->nmx_ext_refs != 0 && --m->nmx_ext_refs == 0) {\n"
         "            /* An overlapping user pin already covers the page. Otherwise\n"
         "             * count any entries left by the owner before retiring the record. */\n"
         "            if (m->nmx_gpu_refs != 0 && m->nmx_pins == NULL && (m->nmx_own_flags & NMX_OWN_HELD) == 0) {\n"
         "                if (m->nmx_gpu_refs > m->nmx_ggtt_refs)\n"
         "                    own_first(NMX_OWN_MAPPED, m->phys_addr, 4ULL << 32 | m->nmx_gpu_refs,\n"
         "                              (uint64_t)(uintptr_t)__builtin_return_address(0));\n"
         "                else\n"
         "                    __atomic_fetch_add(&nmx_own_stats[NMX_OWN_GGTT_LEAVE], 1, __ATOMIC_RELAXED);\n"
         "            }\n"
         "            fictitious_retire_locked(m, &retired);\n"
         "        }\n"
         "        reg_unlock(s);\n"
         "        fictitious_free_list(retired);\n"
         "    }\n"
         "}\n"
         "\n"
         "/* TTM's pool takes a freed BO's pages for its next BO: 1 when one is still named or unacknowledged, so TTM frees\n"
         " * the pages instead (ttm_pool_free_page, whose vm_page_free holds them) */\n"
         "int nmx_own_ttm_give(struct vm_page *p, u_int n)\n"
         "{\n"
         "    if (own_disabled())\n"
         "        return 0;\n"
         "    for (u_int i = 0; i < n; i++) {\n"
         "        struct vm_page *m = p + i;\n"
         "        if (m->nmx_gpu_refs != 0 || ((m->nmx_unmap_seq[0] | m->nmx_unmap_seq[1]) != 0 &&\n"
         "                                     !(m->nmx_own_flags & NMX_OWN_CLOSED) && !bsxe_tlb_seq_passed(m->nmx_unmap_seq)))\n"
         "            return 1;\n"
         "    }\n"
         "    return 0;\n"
         "}\n"
         "\n"
         "/* pool_release (E-NMX-BUDDY): whether page m of a wholly free chunk may go back to xnu with its record; its stripe\n"
         " * lock is held. Nothing may still hold the record or the memory: no user pin, ext ref, GPU entry, hold or borrowed\n"
         " * lookup, each taken under that lock; no wiring beyond the one its last owner may have left, since a free page\n"
         " * keeps 0 or 1 (kmem_free and vm_page_free_contig free pages still wired once, and page_free_now counts more as a\n"
         " * stale release); it lies free in the pool; and its last GPU entry's unmapping is acknowledged or was a VM close,\n"
         " * the rule own_unmapped and nmx_own_ttm_give apply before a page is used again, so no GPU TLB still names it. */\n"
         "static int own_page_idle_locked(struct vm_page *m)\n"
         "{\n"
         "    u_int f = __atomic_load_n(&m->nmx_own_flags, __ATOMIC_ACQUIRE);\n"
         "    if (__atomic_load_n(&m->ref_count, __ATOMIC_RELAXED) > 1 || m->nmx_pins != NULL || m->nmx_ext_refs != 0 ||\n"
         "        m->nmx_gpu_refs != 0 || (f & (NMX_OWN_HELD | NMX_OWN_LOOKUP | NMX_OWN_LEAKED)) != 0 ||\n"
         "        (f & NMX_OWN_POOLED) == 0)\n"
         "        return 0;\n"
         "    return (m->nmx_unmap_seq[0] | m->nmx_unmap_seq[1]) == 0 || (f & NMX_OWN_CLOSED) != 0 ||\n"
         "           bsxe_tlb_seq_passed(m->nmx_unmap_seq);\n"
         "}\n"
         "\n"
         "static void own_range_add(uint64_t out[8][3], int slot, uint64_t pfn)\n"
         "{\n"
         "    if (out[slot][0]++ == 0 || pfn < out[slot][1])\n"
         "        out[slot][1] = pfn;\n"
         "    if (pfn > out[slot][2])\n"
         "        out[slot][2] = pfn;\n"
         "}\n"
         "\n"
         "static void own_range_page(uint64_t out[8][3], const struct vm_page *m, uint64_t pfn)\n"
         "{\n"
         "    u_int f = m->nmx_own_flags;\n"
         "    int k = own_kind_locked(m);\n"
         "    int slot = k > 0 ? k - 1 : (f & NMX_OWN_HELD) ? 5 : (f & NMX_OWN_LEAKED) ? 6 : (f & NMX_OWN_POOLED) ? 4 : -1;\n"
         "    if (slot >= 0)\n"
         "        own_range_add(out, slot, pfn);\n"
         "    if (m->nmx_gpu_refs != 0)\n"
         "        own_range_add(out, 7, pfn);\n"
         "}\n"
         "\n"
         "/* debug.bigsurfxe_owned_ranges: [kind][0] pages, [1] lowest pfn, [2] highest pfn; kinds: pool, run, userptr, ext,\n"
         " * free, held, leaked, named by a GPU entry. One stripe hold per leaf (512 slots with interrupts off), then one per\n"
         " * stripe for its hash chains (every shadowed and above-bound record). */\n"
         "void nmx_own_ranges(uint64_t out[8][3])\n"
         "{\n"
         "    memset(out, 0, sizeof(uint64_t) * 8 * 3);\n"
         "    for (vm_paddr_t base = 0; base < reg_bound; base += REG_LEAF_PAGES) {\n"
         "        if (reg_leaf(base) == NULL)\n"
         "            continue;\n"
         "        unsigned s = reg_lock(base);\n"
         "        const uintptr_t *leaf = reg_leaf(base);\n"
         "        for (u_int i = 0; i < REG_LEAF_PAGES; i++)\n"
         "            if (leaf[i] != 0)\n"
         "                own_range_page(out, (const struct vm_page *)(leaf[i] & ~REG_SHADOWED), base + i);\n"
         "        reg_unlock(s);\n"
         "    }\n"
         "    for (unsigned s = 0; s < REG_STRIPES; s++) {\n"
         "        (void)reg_lock((vm_paddr_t)s << REG_LEAF_BITS);\n"
         "        for (unsigned b = s; b < REG_BUCKETS; b += REG_STRIPES)\n"
         "            for (struct reg_entry *e = reg_table[b]; e != NULL; e = e->next)\n"
         "                own_range_page(out, e->m, e->pfn);\n"
         "        reg_unlock(s);\n"
         "    }\n"
         "}\n"
         "\n"
         "/* debug.bigsurfxe_stale_refs: reg-lookups, reg-steps (hash entries visited), pages-bound, pages-pinned,\n"
         " * pages-unpinned, each since load. Read without the locks: a total may miss increments still in flight. */\n"
         "void nmx_reg_counts(uint64_t out[5]);\n"
         "void nmx_reg_counts(uint64_t out[5])\n"
         "{\n"
         "    memset(out, 0, sizeof(uint64_t) * 5);\n"
         "    for (unsigned s = 0; s < REG_STRIPES; s++) {\n"
         "        out[0] += __atomic_load_n(&pg_stripe[s].lookups, __ATOMIC_RELAXED);\n"
         "        out[1] += __atomic_load_n(&pg_stripe[s].steps, __ATOMIC_RELAXED);\n"
         "        out[2] += __atomic_load_n(&pg_stripe[s].bound, __ATOMIC_RELAXED);\n"
         "    }\n"
         "    out[3] = __atomic_load_n(&pages_pinned, __ATOMIC_RELAXED);\n"
         "    out[4] = __atomic_load_n(&pages_unpinned, __ATOMIC_RELAXED);\n"
         "}\n"
         "\n"
         "/*\n"
         " * ---- VM objects: anonymous page containers",
         1, "ownership of every page the GPU may name, checked at page-table writes and at release", "#676 ownership instruments"),
    Edit("E-PT-OWN-TYPES", XE + "xe_pt_types.h",
         "\tbool rebind;\n"
         "\tbool is_compact;\n",
         "\tbool rebind;\n"
         "\tbool is_compact;\n"
         "\t/* BigSurf E-PT-OWN-TYPES: the entries as written, counted against the pages they name (#676,\n"
         "\t * glue/xe/bsxe_own.c); NULL for the migrate VM. bsxe_seq: TLB invalidation seqnos current when the entry\n"
         "\t * linking this table went */\n"
         "\tu64 *bsxe_shadow;\n"
         "\tu32 bsxe_seq[2];\n"
         "\tbool bsxe_seq_set;\n",
         1, "a shadow of each page table's entries and its unlink seqnos", "#676 ownership instruments"),
    Edit("E-PT-POPULATE-CHUNK", XE + "xe_pt.c",
         "\tstruct xe_pt_entry *ptes = update->pt_entries;\n"
         "\tu64 *ptr = data;\n"
         "\tu32 i;\n"
         "\n",
         "\tstruct xe_pt_entry *ptes = update->pt_entries;\n"
         "\tu64 *ptr = data;\n"
         "\tu32 i;\n"
         "\n"
         "\t/* BigSurf E-PT-POPULATE-CHUNK: qword_ofs is absolute and ptes is indexed from update->ofs; write_pgtable\n"
         "\t * calls this once per MAX_PTE_PER_SDI (510) entries, so the second chunk of a 511-entry update wrote ptes[0] */\n"
         "\tptes += qword_ofs - update->ofs;\n",
         1, "a chunked GPU page-table update writes each chunk's own entries", "Linux mainline xe_pt.c xe_vm_populate_pgtable (refs/linux xe_pt.c:1104-1113)"),
    Edit("E-PT-OWN", XE + "xe_pt.c",
         "static void xe_pt_free(struct xe_pt *pt)\n"
         "{\n",
         "/* BigSurf E-PT-OWN: page-table entries checked and counted where xe writes them (#676, glue/xe/bsxe_own.c) */\n"
         "void bsxe_pt_shadow_new(struct xe_vm *vm, struct xe_pt *pt);\n"
         "void bsxe_pt_shadow_free(struct xe_pt *pt);\n"
         "u64 bsxe_pt_write(struct xe_pt *pt, unsigned int idx, u64 val, struct xe_pt *old_child);\n"
         "void bsxe_pt_inherit(struct xe_pt *child, const struct xe_pt *parent);\n"
         "void bsxe_pt_retire(struct xe_pt *pt, int closed);\n"
         "void bsxe_pt_retire_tree(struct xe_pt *pt);\n"
         "\n"
         "static struct xe_pt *bsxe_pt_old_child(struct xe_pt *pt, struct xe_ptw *w)\n"
         "{\n"
         "\treturn pt->level && w ? container_of(w, struct xe_pt, base) : NULL;\n"
         "}\n"
         "\n"
         "/* a closing VM's tables stop counting (6.14 frees them without clearing them or invalidating the TLB) */\n"
         "void bsxe_pt_retire_tree(struct xe_pt *pt)\n"
         "{\n"
         "\tunsigned int i;\n"
         "\n"
         "\tif (!pt)\n"
         "\t\treturn;\n"
         "\tif (pt->level)\n"
         "\t\tfor (i = 0; i < XE_PDES; i++)\n"
         "\t\t\tif (as_xe_pt_dir(pt)->children[i])\n"
         "\t\t\t\tbsxe_pt_retire_tree(container_of(as_xe_pt_dir(pt)->children[i], struct xe_pt, base));\n"
         "\tbsxe_pt_retire(pt, 1);\n"
         "}\n"
         "\n"
         "static void xe_pt_free(struct xe_pt *pt)\n"
         "{\n"
         "\tbsxe_pt_shadow_free(pt);\n",
         1, "every page-table entry xe writes is checked and counted against the pages the driver owns", "#676 ownership instruments"),
    Edit("E-PT-OWN", XE + "xe_pt.c",
         "\tpt->bo = bo;\n"
         "\tpt->base.children = level ? as_xe_pt_dir(pt)->children : NULL;\n",
         "\tpt->bo = bo;\n"
         "\tbsxe_pt_shadow_new(vm, pt); /* BigSurf E-PT-OWN: counted as written */\n"
         "\tpt->base.children = level ? as_xe_pt_dir(pt)->children : NULL;\n",
         1, "every page-table entry xe writes is checked and counted against the pages the driver owns", "#676 ownership instruments"),
    Edit("E-PT-OWN", XE + "xe_pt.c",
         "\t\txe_map_memset(vm->xe, map, 0, 0, SZ_4K);\n"
         "\t} else {\n"
         "\t\tempty = __xe_pt_empty_pte(tile, vm, pt->level);\n"
         "\t\tfor (i = 0; i < XE_PDES; i++)\n"
         "\t\t\txe_pt_write(vm->xe, map, i, empty);\n"
         "\t}\n",
         "\t\txe_map_memset(vm->xe, map, 0, 0, SZ_4K);\n"
         "\t\tfor (i = 0; i < XE_PDES; i++)\n"
         "\t\t\tbsxe_pt_write(pt, i, 0, NULL); /* BigSurf E-PT-OWN: counted as written */\n"
         "\t} else {\n"
         "\t\tempty = __xe_pt_empty_pte(tile, vm, pt->level);\n"
         "\t\tfor (i = 0; i < XE_PDES; i++)\n"
         "\t\t\txe_pt_write(vm->xe, map, i, bsxe_pt_write(pt, i, empty, NULL)); /* BigSurf E-PT-OWN: counted as written */\n"
         "\t}\n",
         1, "every page-table entry xe writes is checked and counted against the pages the driver owns", "#676 ownership instruments"),
    Edit("E-PT-OWN", XE + "xe_pt.c",
         "\tif (!pt)\n"
         "\t\treturn;\n"
         "\n"
         "\tXE_WARN_ON(!list_empty(&pt->bo->ttm.base.gpuva.list));\n",
         "\tif (!pt)\n"
         "\t\treturn;\n"
         "\n"
         "\tbsxe_pt_retire(pt, 0); /* BigSurf E-PT-OWN: before the table's BO can go */\n"
         "\tXE_WARN_ON(!list_empty(&pt->bo->ttm.base.gpuva.list));\n",
         1, "every page-table entry xe writes is checked and counted against the pages the driver owns", "#676 ownership instruments"),
    Edit("E-PT-OWN", XE + "xe_pt.c",
         "\t\t\tif (xe_pt_entry_staging(pt_dir, i))\n"
         "\t\t\t\txe_pt_destroy(xe_pt_entry_staging(pt_dir, i), flags,\n"
         "\t\t\t\t\t      deferred);\n",
         "\t\t\tif (xe_pt_entry_staging(pt_dir, i)) {\n"
         "\t\t\t\tbsxe_pt_inherit(xe_pt_entry_staging(pt_dir, i), pt); /* BigSurf E-PT-OWN: counted as written */\n"
         "\t\t\t\txe_pt_destroy(xe_pt_entry_staging(pt_dir, i), flags,\n"
         "\t\t\t\t\t      deferred);\n"
         "\t\t\t}\n",
         1, "every page-table entry xe writes is checked and counted against the pages the driver owns", "#676 ownership instruments"),
    Edit("E-PT-OWN", XE + "xe_pt.c",
         "\t\txe_pt_write(xe_walk->vm->xe, map, offset, pte);\n",
         "\t\txe_pt_write(xe_walk->vm->xe, map, offset, bsxe_pt_write(parent, offset, pte, NULL)); /* BigSurf E-PT-OWN: counted as written */\n",
         1, "every page-table entry xe writes is checked and counted against the pages the driver owns", "#676 ownership instruments"),
    Edit("E-PT-OWN", XE + "xe_pt.c",
         "\t\txe_map_memset(tile_to_xe(xe_walk->tile), &xe_child->bo->vmap,\n"
         "\t\t\t      offset * sizeof(u64), 0,\n"
         "\t\t\t      (end_offset - offset) * sizeof(u64));\n",
         "\t\txe_map_memset(tile_to_xe(xe_walk->tile), &xe_child->bo->vmap,\n"
         "\t\t\t      offset * sizeof(u64), 0,\n"
         "\t\t\t      (end_offset - offset) * sizeof(u64));\n"
         "\t\t/* BigSurf E-PT-OWN: counted as written */\n"
         "\t\tfor (pgoff_t z = offset; z < end_offset; z++)\n"
         "\t\t\tbsxe_pt_write(xe_child, z, 0, xe_child->level ?\n"
         "\t\t\t\t      bsxe_pt_old_child(xe_child, as_xe_pt_dir(xe_child)->children[z]) : NULL);\n",
         1, "every page-table entry xe writes is checked and counted against the pages the driver owns", "#676 ownership instruments"),
    Edit("E-PT-OWN", XE + "xe_pt.c",
         "\tfor (i = 0; i < num_qwords; i++) {\n"
         "\t\tif (map)\n"
         "\t\t\txe_map_wr(tile_to_xe(tile), map, (qword_ofs + i) *\n"
         "\t\t\t\t  sizeof(u64), u64, ptes[i].pte);\n"
         "\t\telse\n"
         "\t\t\tptr[i] = ptes[i].pte;\n"
         "\t}\n",
         "\tfor (i = 0; i < num_qwords; i++) {\n"
         "\t\t/* BigSurf E-PT-OWN: before a directory entry is committed, ptes[i].pt is the table it named */\n"
         "\t\tu64 pte = bsxe_pt_write(update->pt, qword_ofs + i, ptes[i].pte,\n"
         "\t\t\t\t\t update->pt->level ? ptes[i].pt : NULL);\n"
         "\n"
         "\t\tif (map)\n"
         "\t\t\txe_map_wr(tile_to_xe(tile), map, (qword_ofs + i) *\n"
         "\t\t\t\t  sizeof(u64), u64, pte);\n"
         "\t\telse\n"
         "\t\t\tptr[i] = pte;\n"
         "\t}\n",
         1, "every page-table entry xe writes is checked and counted against the pages the driver owns", "#676 ownership instruments"),
    Edit("E-PT-OWN", XE + "xe_pt.c",
         "\tu64 empty = __xe_pt_empty_pte(tile, vm, update->pt->level);\n"
         "\tint i;\n"
         "\n",
         "\tu64 empty = __xe_pt_empty_pte(tile, vm, update->pt->level);\n"
         "\tint i;\n"
         "\n"
         "\t/* BigSurf E-PT-OWN: before the unbind is committed, pt_entries[].pt is the table each entry named */\n"
         "\tfor (i = 0; i < num_qwords; ++i) {\n"
         "\t\tbsxe_pt_write(update->pt, qword_ofs + i, empty, update->pt->level ?\n"
         "\t\t\t      update->pt_entries[qword_ofs - update->ofs + i].pt : NULL);\n"
         "\t}\n",
         1, "every page-table entry xe writes is checked and counted against the pages the driver owns", "#676 ownership instruments"),
    Edit("E-VM-OWN", XE + "xe_vm.c",
         "static u64 xelp_pde_encode_bo(struct xe_bo *bo, u64 bo_offset,\n",
         "/* BigSurf E-VM-OWN: a system-memory address encoded into an entry is the driver's (#676, glue/xe/bsxe_own.c) */\n"
         "u64 bsxe_own_encode(u64 addr, int table);\n"
         "void bsxe_pt_retire(struct xe_pt *pt, int closed);\n"
         "void bsxe_pt_retire_tree(struct xe_pt *pt);\n"
         "\n"
         "static u64 xelp_pde_encode_bo(struct xe_bo *bo, u64 bo_offset,\n",
         1, "addresses encoded outside a client VM's shadow are checked; a closing VM's tables stop counting", "#676 ownership instruments"),
    Edit("E-VM-OWN", XE + "xe_vm.c",
         "\tpde = xe_bo_addr(bo, bo_offset, XE_PAGE_SIZE);\n",
         "\tpde = xe_bo_addr(bo, bo_offset, XE_PAGE_SIZE);\n"
         "\tif (!xe_bo_is_vram(bo))\n"
         "\t\tpde = bsxe_own_encode(pde, 1); /* BigSurf E-VM-OWN: an owned page */\n",
         1, "addresses encoded outside a client VM's shadow are checked; a closing VM's tables stop counting", "#676 ownership instruments"),
    Edit("E-VM-OWN", XE + "xe_vm.c",
         "\tpte = xe_bo_addr(bo, bo_offset, XE_PAGE_SIZE);\n",
         "\tpte = xe_bo_addr(bo, bo_offset, XE_PAGE_SIZE);\n"
         "\tif (!xe_bo_is_vram(bo) && !xe_bo_is_stolen_devmem(bo))\n"
         "\t\tpte = bsxe_own_encode(pte, 0); /* BigSurf E-VM-OWN: an owned page */\n",
         1, "addresses encoded outside a client VM's shadow are checked; a closing VM's tables stop counting", "#676 ownership instruments"),
    Edit("E-VM-OWN", XE + "xe_vm.c",
         "\tpte = addr;\n"
         "\tpte |= XE_PAGE_PRESENT | XE_PAGE_RW;\n",
         "\tpte = devmem ? addr : bsxe_own_encode(addr, 0); /* BigSurf E-VM-OWN: an owned page */\n"
         "\tpte |= XE_PAGE_PRESENT | XE_PAGE_RW;\n",
         1, "addresses encoded outside a client VM's shadow are checked; a closing VM's tables stop counting", "#676 ownership instruments"),
    Edit("E-VM-OWN", XE + "xe_vm.c",
         "\tdown_write(&vm->lock);\n"
         "\txe_vm_lock(vm, false);\n"
         "\tdrm_gpuvm_for_each_va_safe(gpuva, next, &vm->gpuvm) {\n",
         "\tdown_write(&vm->lock);\n"
         "\txe_vm_lock(vm, false);\n"
         "\t/* BigSurf E-VM-OWN: the tables stop counting before the VMAs and the scratch tables go; their pages'\n"
         "\t * unmappings are marked as a VM close (mainline's xe_vm_close clears the root and invalidates the TLB) */\n"
         "\tfor_each_tile(tile, xe, id) {\n"
         "\t\tu32 bsxe_l;\n"
         "\n"
         "\t\tbsxe_pt_retire_tree(vm->pt_root[id]);\n"
         "\t\tfor (bsxe_l = 0; bsxe_l < XE_VM_MAX_LEVEL; bsxe_l++)\n"
         "\t\t\tif (vm->scratch_pt[id][bsxe_l])\n"
         "\t\t\t\tbsxe_pt_retire(vm->scratch_pt[id][bsxe_l], 1);\n"
         "\t}\n"
         "\tdrm_gpuvm_for_each_va_safe(gpuva, next, &vm->gpuvm) {\n",
         1, "addresses encoded outside a client VM's shadow are checked; a closing VM's tables stop counting", "#676 ownership instruments"),
    Edit("E-GGTT-OWN", XE + "xe_ggtt.c",
         "static void xe_ggtt_set_pte(struct xe_ggtt *ggtt, u64 addr, u64 pte)\n"
         "{\n",
         "/* BigSurf E-GGTT-OWN: every GGTT entry is checked and counted as written (#676, glue/xe/bsxe_own.c) */\n"
         "u64 bsxe_ggtt_write(struct xe_ggtt *ggtt, u64 addr, u64 pte);\n"
         "\n"
         "static void xe_ggtt_set_pte(struct xe_ggtt *ggtt, u64 addr, u64 pte)\n"
         "{\n",
         1, "every GGTT entry is checked and counted where xe writes it", "#676 ownership instruments"),
    Edit("E-GGTT-OWN", XE + "xe_ggtt.c",
         "\twriteq(pte, &ggtt->gsm[addr >> XE_PTE_SHIFT]);\n",
         "\twriteq(bsxe_ggtt_write(ggtt, addr, pte), &ggtt->gsm[addr >> XE_PTE_SHIFT]); /* BigSurf E-GGTT-OWN: checked and counted */\n",
         1, "every GGTT entry is checked and counted where xe writes it", "#676 ownership instruments"),
    Edit("E-TLB-OWN", XE + "xe_gt_tlb_invalidation.c",
         "void xe_gt_tlb_invalidation_reset(struct xe_gt *gt)\n"
         "{\n",
         "/* BigSurf E-TLB-OWN: glue/xe/bsxe_own.c releases pages held until an invalidation was acknowledged (#676) */\n"
         "void bsxe_own_tlb_acked(void);\n"
         "\n"
         "void xe_gt_tlb_invalidation_reset(struct xe_gt *gt)\n"
         "{\n",
         1, "pages held for a TLB invalidation are released once seqno_recv moves", "#676 ownership instruments"),
    Edit("E-TLB-OWN", XE + "xe_gt_tlb_invalidation.c",
         "\tspin_unlock_irq(&gt->tlb_invalidation.pending_lock);\n"
         "\tmutex_unlock(&gt->uc.guc.ct.lock);\n"
         "}\n",
         "\tspin_unlock_irq(&gt->tlb_invalidation.pending_lock);\n"
         "\tmutex_unlock(&gt->uc.guc.ct.lock);\n"
         "\tbsxe_own_tlb_acked(); /* BigSurf E-TLB-OWN: held pages may go */\n"
         "}\n",
         1, "pages held for a TLB invalidation are released once seqno_recv moves", "#676 ownership instruments"),
    Edit("E-TLB-OWN", XE + "xe_gt_tlb_invalidation.c",
         "\t\tcancel_delayed_work(&gt->tlb_invalidation.fence_tdr);\n"
         "\n"
         "\tspin_unlock_irqrestore(&gt->tlb_invalidation.pending_lock, flags);\n",
         "\t\tcancel_delayed_work(&gt->tlb_invalidation.fence_tdr);\n"
         "\n"
         "\tspin_unlock_irqrestore(&gt->tlb_invalidation.pending_lock, flags);\n"
         "\tbsxe_own_tlb_acked(); /* BigSurf E-TLB-OWN: held pages may go */\n",
         1, "pages held for a TLB invalidation are released once seqno_recv moves", "#676 ownership instruments"),
    Edit("E-TTM-OWN", DRM + "ttm/ttm_pool.c",
         "static void ttm_pool_type_give(struct ttm_pool_type *pt, struct page *p)\n"
         "{\n"
         "\tunsigned int i, num_pages = 1 << pt->order;\n"
         "\n",
         "/* BigSurf E-TTM-OWN: a page a GPU entry still names, or whose unmapping awaits the TLB invalidation, is not\n"
         " * pooled for the next BO but freed, and the page layer holds it until it is unmapped (#676, nmx_page.c\n"
         " * E-NMX-OWN) */\n"
         "int nmx_own_ttm_give(struct page *p, unsigned int n);\n"
         "\n"
         "static void ttm_pool_type_give(struct ttm_pool_type *pt, struct page *p)\n"
         "{\n"
         "\tunsigned int i, num_pages = 1 << pt->order;\n"
         "\n"
         "\tif (nmx_own_ttm_give(p, num_pages)) {\n"
         "\t\tttm_pool_free_page(pt->pool, pt->caching, pt->order, p);\n"
         "\t\treturn;\n"
         "\t}\n",
         1, "a pooled TTM page is checked as it leaves its BO", "#676 ownership instruments"),
    # #1066: TTM keeps freed write-combined BO pages for reuse up to page_pool_size, half of RAM on Linux
    # (ttm_device.c ttm_global_init), where the MM shrinker trims the pool under memory pressure. Here the pages are
    # wired kernel memory xnu cannot reclaim and only the polled vm_lowmem call (nmx_page.c nmx_page_tick) reaches the
    # shrinker, so the pool is capped at 1 GiB; ttm_pool_free trims past it as on Linux. Counters for
    # debug.bigsurfxe_stale_refs: pages the pool gave back (budget trims and shrinker) and pages it holds.
    Edit("E-TTM-POOL-BOUND", DRM + "ttm/ttm_pool.c",
         "static atomic_long_t allocated_pages;\n",
         "static atomic_long_t allocated_pages;\n"
         "/* BigSurf E-TTM-POOL-BOUND: pages ttm_pool_shrink gave back, for bsxe_ttm_pool_counts */\n"
         "static atomic_long_t bsxe_ttm_pool_trimmed;\n"
         "void bsxe_ttm_pool_counts(unsigned long long out[2]);\n"
         "void bsxe_ttm_pool_counts(unsigned long long out[2])\n"
         "{\n"
         "\tout[0] = atomic_long_read(&allocated_pages);\n"
         "\tout[1] = atomic_long_read(&bsxe_ttm_pool_trimmed);\n"
         "}\n",
         1, "pages the pool holds and gave back", "#1066"),
    Edit("E-TTM-POOL-BOUND", DRM + "ttm/ttm_pool.c",
         "\t\tnum_pages = 1 << pt->order;\n\t} else {\n",
         "\t\tnum_pages = 1 << pt->order;\n"
         "\t\tatomic_long_add(num_pages, &bsxe_ttm_pool_trimmed); /* BigSurf E-TTM-POOL-BOUND: counted */\n"
         "\t} else {\n",
         1, "pages the pool holds and gave back", "#1066"),
    Edit("E-TTM-POOL-BOUND", DRM + "ttm/ttm_pool.c",
         "\tif (!page_pool_size)\n\t\tpage_pool_size = num_pages;\n",
         "\t/* BigSurf E-TTM-POOL-BOUND: at most 1 GiB (262144 pages) of the half of RAM ttm_global_init passes: pooled\n"
         "\t * pages are wired kernel memory here, and xnu's reclaim calls no shrinker; only the shim's poll of xnu's free\n"
         "\t * pages does, when they run short (nmx_page.c pool_tick) */\n"
         "\tif (!page_pool_size)\n\t\tpage_pool_size = min_t(unsigned long, num_pages, 262144UL);\n",
         1, "the pool is capped at 1 GiB", "#1066"),
    # #416: a one-page malloc (kmalloc/kvmalloc of 2049..4096 bytes) was IOMallocAligned, which for a page is
    # kernel_memory_allocate on kernel_map (VA under the map lock, a wired page, a pmap entry), and its free was
    # IOFreeAligned, kmem_free (the map lock again, pmap_remove and a TLB shootdown). Linux takes such a block from
    # the kmalloc-4k slab cache. Every exec ioctl does one pair (drm_exec_init's kvmalloc_array of PAGE_SIZE,
    # drm_exec.c:85, and its kvfree in drm_exec_fini) while holding vm->lock. Freed one-page blocks now stay in a
    # bounded cache, the slab's role: still page-aligned, with no header, and recorded in the table as before.
    Edit("E-NMX-PAGECACHE", SHIM + "bsdcompat/src/nmx_malloc.c",
         "static unsigned big_bucket(const void *p)\n{",
         "/* BigSurf E-NMX-PAGECACHE: freed one-page blocks are kept for the next one-page malloc, as Linux's kmalloc-4k\n"
         " * slab keeps them, instead of a kernel_map allocation and a kmem_free with its TLB shootdown per pair. The\n"
         " * cache holds whole records (block and its big_rec) under big_lock; at most NMX_PAGE_CACHE_MAX (256 KiB). */\n"
         "#define NMX_PAGE_CACHE_MAX 64\n"
         "static struct big_rec *page_cache;\n"
         "static unsigned page_cache_n;\n"
         "unsigned long long nmx_page_cache_stats[3];   /* hits, misses, puts refused (cache full) */\n"
         "\n"
         "static struct big_rec *page_cache_take(void)\n"
         "{\n"
         "    lck_spin_lock(big_lock);\n"
         "    struct big_rec *r = page_cache;\n"
         "    if (r) {\n"
         "        page_cache = r->next;\n"
         "        page_cache_n--;\n"
         "    }\n"
         "    lck_spin_unlock(big_lock);\n"
         "    __atomic_fetch_add(&nmx_page_cache_stats[r ? 0 : 1], 1, __ATOMIC_RELAXED);\n"
         "    return r;\n"
         "}\n"
         "\n"
         "static int page_cache_put(struct big_rec *r)\n"
         "{\n"
         "    int kept = 0;\n"
         "    if (r->size != PAGE_SIZE || r->contig)\n"
         "        return 0;\n"
         "    lck_spin_lock(big_lock);\n"
         "    if (page_cache_n < NMX_PAGE_CACHE_MAX) {\n"
         "        r->type = NULL;\n"
         "        r->next = page_cache;\n"
         "        page_cache = r;\n"
         "        page_cache_n++;\n"
         "        kept = 1;\n"
         "    }\n"
         "    lck_spin_unlock(big_lock);\n"
         "    if (!kept)\n"
         "        __atomic_fetch_add(&nmx_page_cache_stats[2], 1, __ATOMIC_RELAXED);\n"
         "    return kept;\n"
         "}\n"
         "\n"
         "static unsigned big_bucket(const void *p)\n{",
         1, "freed one-page blocks are cached as Linux's kmalloc-4k slab caches them", "#416 submit path cost"),
    Edit("E-NMX-PAGECACHE", SHIM + "bsdcompat/src/nmx_malloc.c",
         "        size_t rounded = round_page(size);\n"
         "        struct big_rec *rec = IOMalloc(sizeof(*rec));\n"
         "        if (rec == NULL)\n"
         "            return NULL;\n"
         "        void *p = IOMallocAligned(rounded, PAGE_SIZE);\n"
         "        if (p == NULL) {\n"
         "            IOFree(rec, sizeof(*rec));\n"
         "            return NULL;\n"
         "        }\n",
         "        size_t rounded = round_page(size);\n"
         "        /* BigSurf E-NMX-PAGECACHE: a one-page block comes from the cache when it holds one */\n"
         "        struct big_rec *rec = rounded == PAGE_SIZE ? page_cache_take() : NULL;\n"
         "        void *p = rec ? rec->addr : NULL;\n"
         "        if (rec == NULL) {\n"
         "            rec = IOMalloc(sizeof(*rec));\n"
         "            if (rec == NULL)\n"
         "                return NULL;\n"
         "            p = IOMallocAligned(rounded, PAGE_SIZE);\n"
         "            if (p == NULL) {\n"
         "                IOFree(rec, sizeof(*rec));\n"
         "                return NULL;\n"
         "            }\n"
         "        }\n",
         1, "a one-page malloc takes a cached block first", "#416 submit path cost"),
    Edit("E-NMX-PAGECACHE", SHIM + "bsdcompat/src/nmx_malloc.c",
         "            if (r->contig)\n"
         "                kmem_free(r->addr, r->size);\n"
         "            else\n"
         "                IOFreeAligned(r->addr, r->size);\n"
         "            IOFree(r, sizeof(*r));\n"
         "            return;\n",
         "            if (r->contig)\n"
         "                kmem_free(r->addr, r->size);\n"
         "            else if (page_cache_put(r)) /* BigSurf E-NMX-PAGECACHE: a one-page block stays cached */\n"
         "                return;\n"
         "            else\n"
         "                IOFreeAligned(r->addr, r->size);\n"
         "            IOFree(r, sizeof(*r));\n"
         "            return;\n",
         1, "a freed one-page block goes to the cache while it has room", "#416 submit path cost"),
    Edit("E-NMX-PAGECACHE", SHIM + "bsdcompat/src/nmx_malloc.c",
         "    lck_spin_free(big_lock, nmx_lck_grp);\n"
         "    big_lock = NULL;\n",
         "    /* BigSurf E-NMX-PAGECACHE: the cached blocks go back at unload */\n"
         "    while (page_cache) {\n"
         "        struct big_rec *r = page_cache;\n"
         "        page_cache = r->next;\n"
         "        IOFreeAligned(r->addr, r->size);\n"
         "        IOFree(r, sizeof(*r));\n"
         "    }\n"
         "    page_cache_n = 0;\n"
         "    lck_spin_free(big_lock, nmx_lck_grp);\n"
         "    big_lock = NULL;\n",
         1, "the cached one-page blocks are freed at unload", "#416 submit path cost"),
    # #416: xe_exec_ioctl's phases (glue/xe/bsxe_exec_phase.c, debug.bigsurfxe_exec_phases): each mark closes the
    # phase named in it; a mark is one mach_absolute_time and one cpu_number, the end adds the call with relaxed
    # atomics. Nothing moves, no call changes: the result and the order of xe's calls are those of 6.14.
    Edit("E-EXEC-PHASE", XE + "xe_exec.c",
         '\tenum xe_hw_engine_group_execution_mode mode, previous_mode;\n\n\tif (XE_IOCTL_DBG(xe, args->extensions) ||',
         "\tenum xe_hw_engine_group_execution_mode mode, previous_mode;\n\tstruct bsxe_ep bsxe_ep; /* BigSurf E-EXEC-PHASE: the call's phase marks (glue/xe/bsxe_exec_phase.c) */\n\n\tif (bsxe_gpu_stats)\n\t\tbsxe_ep_begin(&bsxe_ep);\n\tif (XE_IOCTL_DBG(xe, args->extensions) ||",
         1, 'per-phase timing of the exec ioctl', "#416 submit path cost"),
    Edit("E-EXEC-PHASE", XE + "xe_exec.c",
         '\tgroup = q->hwe->hw_engine_group;\n',
         '\tif (bsxe_gpu_stats)\n\t\tbsxe_ep_mark(&bsxe_ep, BSXE_EP_ARGS); /* BigSurf E-EXEC-PHASE: queue lookup, sync parse */\n\tgroup = q->hwe->hw_engine_group;\n',
         1, 'per-phase timing of the exec ioctl', "#416 submit path cost"),
    Edit("E-EXEC-PHASE", XE + "xe_exec.c",
         'retry:\n\tif (!xe_vm_in_lr_mode(vm) && xe_vm_userptr_check_repin(vm)) {',
         '\tif (bsxe_gpu_stats)\n\t\tbsxe_ep_mark(&bsxe_ep, BSXE_EP_MODE); /* BigSurf E-EXEC-PHASE: hw engine group mode */\nretry:\n\tif (!xe_vm_in_lr_mode(vm) && xe_vm_userptr_check_repin(vm)) {',
         1, 'per-phase timing of the exec ioctl', "#416 submit path cost"),
    Edit("E-EXEC-PHASE", XE + "xe_exec.c",
         '\tif (!args->num_batch_buffer) {\n\t\terr = xe_vm_lock(vm, true);',
         '\tif (bsxe_gpu_stats)\n\t\tbsxe_ep_mark(&bsxe_ep, BSXE_EP_VMLOCK); /* BigSurf E-EXEC-PHASE: vm->lock, userptr repin */\n\tif (!args->num_batch_buffer) {\n\t\terr = xe_vm_lock(vm, true);',
         1, 'per-phase timing of the exec ioctl', "#416 submit path cost"),
    Edit("E-EXEC-PHASE", XE + "xe_exec.c",
         '\t\t\t\terr = -EAGAIN;\n\t\t\tgoto err_unlock_list;\n',
         '\t\t\t\terr = -EAGAIN;\n\t\t\tif (bsxe_gpu_stats)\n\t\t\t\tbsxe_ep_mark(&bsxe_ep, BSXE_EP_EXECLOCK); /* BigSurf E-EXEC-PHASE: a failed lock is exec-lock */\n\t\t\tgoto err_unlock_list;\n',
         1, "a failed drm_gpuvm_exec_lock counts as exec-lock", "#416 submit path cost"),
    Edit("E-EXEC-PHASE", XE + "xe_exec.c",
         '\tif (xe_vm_is_closed_or_banned(q->vm)) {',
         '\tif (bsxe_gpu_stats)\n\t\tbsxe_ep_mark(&bsxe_ep, BSXE_EP_EXECLOCK); /* BigSurf E-EXEC-PHASE: drm_gpuvm_exec_lock and validation */\n\tif (xe_vm_is_closed_or_banned(q->vm)) {',
         1, 'per-phase timing of the exec ioctl', "#416 submit path cost"),
    Edit("E-EXEC-PHASE", XE + "xe_exec.c",
         '\t/* Wait behind rebinds */\n',
         '\tif (bsxe_gpu_stats)\n\t\tbsxe_ep_mark(&bsxe_ep, BSXE_EP_JOB); /* BigSurf E-EXEC-PHASE: xe_sched_job_create */\n\t/* Wait behind rebinds */\n',
         1, 'per-phase timing of the exec ioctl', "#416 submit path cost"),
    Edit("E-EXEC-PHASE", XE + "xe_exec.c",
         '\t/*\n\t * Point of no return',
         '\tif (bsxe_gpu_stats)\n\t\tbsxe_ep_mark(&bsxe_ep, BSXE_EP_DEPS); /* BigSurf E-EXEC-PHASE: dependencies, notifier_lock */\n\t/*\n\t * Point of no return',
         1, 'per-phase timing of the exec ioctl', "#416 submit path cost"),
    Edit("E-EXEC-PHASE", XE + "xe_exec.c",
         '\nerr_repin:\n',
         '\n\tif (bsxe_gpu_stats)\n\t\tbsxe_ep_mark(&bsxe_ep, BSXE_EP_PUSH); /* BigSurf E-EXEC-PHASE: arm, fences, push, LRU */\nerr_repin:\n',
         1, 'per-phase timing of the exec ioctl', "#416 submit path cost"),
    Edit("E-EXEC-PHASE", XE + "xe_exec.c",
         '\tif (err == -EAGAIN && !skip_retry)\n\t\tgoto retry;\n',
         '\tif (err == -EAGAIN && !skip_retry) {\n\t\tif (bsxe_gpu_stats)\n\t\t\tbsxe_ep_retry(&bsxe_ep); /* BigSurf E-EXEC-PHASE: the unwinding counts as unlock */\n\t\tgoto retry;\n\t}\n',
         1, 'per-phase timing of the exec ioctl', "#416 submit path cost"),
    Edit("E-EXEC-PHASE", XE + "xe_exec.c",
         '\txe_exec_queue_put(q);\n\n\treturn err;\n}',
         '\txe_exec_queue_put(q);\n\n\tif (bsxe_gpu_stats)\n\t\tbsxe_ep_end(&bsxe_ep, err); /* BigSurf E-EXEC-PHASE: unlock closed, the call added to the table */\n\treturn err;\n}',
         1, 'per-phase timing of the exec ioctl', "#416 submit path cost"),
    # #1044: WindowServer's main thread sat in Mesa's xe_gem_exec_ioctl ENOMEM loop (80 tries) with each try spending
    # XE_VM_REBIND_RETRY_TIMEOUT_MS in xe_vm_validate_should_retry, until the userspace watchdog killed it; the stackshot
    # could not say which step of the validation refused. These hooks record it (glue/xe/bsxe_exec_phase.c, the
    # lock-fail line of debug.bigsurfxe_exec_phases). They run only on a failure, change no result and move no line.
    # The xe_exec.c hook wraps the retry decision instead of following it, because E-EXEC-PHASE's text starts at the
    # next line and T-FORK requires every edit's text to be present unchanged.
    Edit("E-EXEC-NOMEM", XE + "xe_exec.c",
         '\t\t\tif (xe_vm_validate_should_retry(exec, err, &end))\n',
         '\t\t\tif (bsxe_xf_lock(err, xe_vm_validate_should_retry(exec, err, &end))) /* BigSurf E-EXEC-NOMEM: counts the failure, returns the retry decision */\n',
         1, "a failed drm_gpuvm_exec_lock is counted with its outcome", "#1044 exec ENOMEM stall"),
    Edit("E-EXEC-NOMEM-VM", XE + "xe_vm.c",
         '\tret = xe_bo_validate(gem_to_xe_bo(vm_bo->obj), vm, false);\n\tif (ret)\n\t\treturn ret;\n',
         '\tret = xe_bo_validate(gem_to_xe_bo(vm_bo->obj), vm, false);\n'
         '\tif (ret) /* BigSurf E-EXEC-NOMEM-VM: the refused BO, its placement and the XE_PL_TT manager\'s fill */\n'
         '\t\treturn bsxe_xf_bo(ret, gem_to_xe_bo(vm_bo->obj)->size, gem_to_xe_bo(vm_bo->obj)->ttm.resource ? (int)gem_to_xe_bo(vm_bo->obj)->ttm.resource->mem_type : -1, ttm_resource_manager_usage(ttm_manager_type(&vm->xe->ttm, XE_PL_TT)), (u64)ttm_manager_type(&vm->xe->ttm, XE_PL_TT)->size << PAGE_SHIFT);\n',
         1, "a BO that validation refuses is recorded", "#1044 exec ENOMEM stall"),
    Edit("E-EXEC-NOMEM-VM", XE + "xe_vm.c",
         '\t\tret = xe_vm_rebind(vm, false);\n\t\tif (ret)\n\t\t\treturn ret;\n',
         '\t\tret = xe_vm_rebind(vm, false);\n\t\tif (ret) /* BigSurf E-EXEC-NOMEM-VM: the rebind refused */\n'
         '\t\t\treturn bsxe_xf_step(BSXE_XF_REBIND, ret);\n',
         1, "a failed rebind is recorded", "#1044 exec ENOMEM stall"),
    Edit("E-EXEC-NOMEM-VM", XE + "xe_vm.c",
         '\t\tret = dma_resv_reserve_fences(obj->resv, num_fences);\n\t\tif (ret)\n\t\t\treturn ret;\n',
         '\t\tret = dma_resv_reserve_fences(obj->resv, num_fences);\n\t\tif (ret) /* BigSurf E-EXEC-NOMEM-VM: no fence slot */\n'
         '\t\t\treturn bsxe_xf_step(BSXE_XF_RESERVE, ret);\n',
         1, "a failed fence-slot reservation is recorded", "#1044 exec ENOMEM stall"),
    Edit("E-EXEC-PHASE-PM", XE + "xe_device.c",
         '\tret = xe_pm_runtime_get_ioctl(xe);\n\tif (ret >= 0)\n\t\tret = drm_ioctl(file, cmd, arg);\n',
         '\t{ /* BigSurf E-EXEC-PHASE-PM: the runtime-PM get of DRM_IOCTL_XE_EXEC is timed (glue/xe/bsxe_exec_phase.c) */\n\t\tconst int bsxe_ex = bsxe_gpu_stats && cmd == DRM_IOCTL_XE_EXEC;\n\t\tconst unsigned long long bsxe_t0 = bsxe_ex ? bsxe_ep_now() : 0;\n\t\tconst unsigned int bsxe_cpu0 = bsxe_ex ? bsxe_ep_cpu() : 0;\n\n\t\tret = xe_pm_runtime_get_ioctl(xe);\n\t\tif (bsxe_ex)\n\t\t\tbsxe_ep_pm(bsxe_t0, bsxe_cpu0);\n\t}\n\tif (ret >= 0)\n\t\tret = drm_ioctl(file, cmd, arg);\n',
         1, "the runtime-PM get of an exec ioctl is timed", "#416 submit path cost"),
    # #677 (runW, kit 60): a work queued again while it runs goes to the tail of its queue, as Linux's workqueue
    # puts it (kernel/workqueue.c __queue_work: a running work is inserted as a new pending item). LinuxKPI instead
    # unblocks the running executor, which calls the work again in place before anything queued meanwhile. On an
    # ordered queue that starves every other work: xe's TDR (drm_sched work_tdr on gt->ordered_wq,
    # xe_guc_submit.c guc_exec_queue_init) queues the GT reset (xe_gt_reset_async, gt->ordered_wq) and re-arms
    # itself with delay 0 (xe_sched_tdr_queue_imm); the reset never ran and the TDR ran every ~25 us for minutes.
    # The state the requeue set (TASK, TIMER or CANCEL) stays; the next run of the task takes it, a cancel meanwhile
    # (IDLE) makes that run a no-op.
    Edit("E-LKPI-WORK-TAIL", LKPI + "linux_work.c",
         "\t\t\tif (exec.target != work) {\n\t\t\t\t/* reapply block */\n\t\t\t\texec.target = work;\n\t\t\t\tbreak;\n\t\t\t}\n",
         "\t\t\tif (exec.target != work) {\n"
         "\t\t\t\t/* BigSurf E-LKPI-WORK-TAIL: requeued while it ran: to the queue's tail, as Linux does */\n"
         "\t\t\t\ttaskqueue_enqueue(wq->taskqueue, &work->work_task);\n\t\t\t\tgoto done;\n\t\t\t}\n",
         1, "a work requeued while it runs goes to the queue's tail", "#677 runW TDR loop"),
    # #677: Linux 7.3 xe_gt_reset_async (xe_gt.c:982-993) prints only when it queues a reset; 6.14 printed "trying
    # reset" on every call, also each one refused because a reset is in flight. Same line count as 6.14.
    Edit("E-XE-RESET-QUEUED", XE + "xe_gt.c",
         "\txe_gt_info(gt, \"trying reset from %ps\\n\", __builtin_return_address(0));\n",
         "\t/* BigSurf E-XE-RESET-QUEUED: Linux 7.3: no line for a call refused while a reset is in flight */\n",
         1, "one line per GT reset queued", "#677; Linux 7.3 xe_gt.c xe_gt_reset_async"),
    Edit("E-XE-RESET-QUEUED", XE + "xe_gt.c",
         "\txe_gt_info(gt, \"reset queued\\n\");\n",
         "\txe_gt_info(gt, \"reset queued from %ps\\n\", __builtin_return_address(0)); /* BigSurf E-XE-RESET-QUEUED: 7.3 */\n",
         1, "one line per GT reset queued", "#677; Linux 7.3 xe_gt.c xe_gt_reset_async"),
    Edit("E-XE-JOB-RING-HEAD", XE + "xe_sched_job_types.h",
         "\tu64 batch_addr;\n",
         "\tu64 batch_addr;\n"
         "\tu32 head; /* BigSurf E-XE-JOB-RING-HEAD: byte offset where this job begins in this LRC. */\n",
         1, "remember original ring placement per hardware instance", "#779; Linux v7.3 xe_job_ptrs"),
    Edit("E-XE-RING-EMIT-HEAD", XE + "xe_ring_ops.c",
         "u64 batch_addr, u32 seqno)\n",
         "u64 batch_addr, u32 *head, u32 seqno) /* BigSurf E-XE-RING-EMIT-HEAD: per-instance job offset. */\n",
         3, "pass each engine's job offset to its emitter", "#779; Linux v7.3 xe_ring_ops.c"),
    Edit("E-XE-RING-EMIT-HEAD", XE + "xe_ring_ops.c",
         "struct xe_lrc *lrc, u32 seqno)\n",
         "struct xe_lrc *lrc, u32 *head, u32 seqno) /* BigSurf E-XE-RING-EMIT-HEAD: migration uses LRC 0. */\n",
         1, "include the kernel migration ring", "#779; Linux v7.3 emit_migration_job_gen12"),
    Edit("E-XE-RING-EMIT-HEAD", XE + "xe_ring_ops.c",
         "\ti = emit_copy_timestamp(lrc, dw, i);\n",
         "\t/* BigSurf E-XE-RING-EMIT-HEAD: a GT reset must rewrite this job at its original ring offset. */\n"
         "\t*head = lrc->ring.tail;\n"
         "\ti = emit_copy_timestamp(lrc, dw, i);\n",
         4, "record the start before emitting any ring commands", "#779; Linux v7.3 xe_ring_ops.c"),
    Edit("E-XE-RING-EMIT-HEAD", XE + "xe_ring_ops.c",
         "job->ptrs[i].batch_addr,\n",
         "job->ptrs[i].batch_addr, &job->ptrs[i].head, /* BigSurf E-XE-RING-EMIT-HEAD: same LRC. */\n",
         3, "keep independent offsets for parallel jobs", "#779; Linux v7.3 xe_ring_ops.c"),
    Edit("E-XE-RING-EMIT-HEAD", XE + "xe_ring_ops.c",
         "job->ptrs[0].batch_addr,\n",
         "job->ptrs[0].batch_addr, &job->ptrs[0].head, /* BigSurf E-XE-RING-EMIT-HEAD: GSC ring. */\n",
         1, "record the single GSC ring offset", "#779; Linux v7.3 emit_job_gen12_gsc"),
    Edit("E-XE-RING-EMIT-HEAD", XE + "xe_ring_ops.c",
         "emit_migration_job_gen12(job, job->q->lrc[0],\n",
         "emit_migration_job_gen12(job, job->q->lrc[0], &job->ptrs[0].head, /* BigSurf E-XE-RING-EMIT-HEAD: one ring for both batches. */\n",
         1, "record the migration job once", "#779; Linux v7.3 emit_job_gen12_copy"),
    Edit("E-XE-RESET-PENDING", XE + "xe_gpu_scheduler.h",
         "\tdrm_sched_resubmit_jobs(&sched->base);\n",
         "\tstruct xe_sched_job *job;\n\n"
         "\t/* BigSurf E-XE-RESET-PENDING: submission and retirement work are stopped. The original hardware\n"
         "\t * fence and its scheduler callback still belong to the job across GuC re-registration. */\n"
         "\tlist_for_each_entry(job, &sched->base.pending_list, drm.list)\n"
         "\t\tif (!dma_fence_is_signaled(job->fence))\n"
         "\t\t\tsched->base.ops->run_job(&job->drm);\n",
         1, "replay outstanding jobs in order with their existing fences", "#779; Linux v7.3 xe_sched_resubmit_jobs"),
    Edit("E-XE-RESET-PENDING", XE + "xe_gpu_scheduler.h",
         "\tspin_lock(&sched->base.job_list_lock);\n"
         "\tjob = list_first_entry_or_null(&sched->base.pending_list,\n"
         "\t\t\t\t       struct xe_sched_job, drm.list);\n"
         "\tspin_unlock(&sched->base.job_list_lock);\n\n\treturn job;\n",
         "\t/* BigSurf E-XE-RESET-PENDING: both GuC reset callers have stopped the scheduler.\n"
         "\t * A completed job awaiting retirement can precede the hung job on this list. */\n"
         "\tlist_for_each_entry(job, &sched->base.pending_list, drm.list)\n"
         "\t\tif (!dma_fence_is_signaled(job->fence))\n"
         "\t\t\treturn job;\n\n\treturn NULL;\n",
         1, "inspect the first outstanding job for ban and replay", "#779; Linux v7.3 xe_sched_first_pending_job"),
    Edit("E-XE-RESET-RING", XE + "xe_guc_submit.c",
         "static void guc_exec_queue_start(struct xe_exec_queue *q)\n{\n"
         "\tstruct xe_gpu_scheduler *sched = &q->guc->sched;\n",
         "static void guc_exec_queue_start(struct xe_exec_queue *q)\n{\n"
         "\tstruct xe_gpu_scheduler *sched = &q->guc->sched;\n\n"
         "\t/* BigSurf E-XE-RESET-RING: a forcewake timeout reaches xe_uc_start before xe_uc_stop.\n"
         "\t * Its live queues still own their rings and the scheduler may be retiring jobs. */\n"
         "\tif (!READ_ONCE(sched->base.pause_submit))\n"
         "\t\treturn;\n",
         1, "leave running queues alone on early reset failure", "#779; gt_reset err_out, Linux v7.3 drm_sched_pending_job_iter"),
    Edit("E-XE-RESET-RING", XE + "xe_guc_submit.c",
         "\t\tint i;\n\n\t\ttrace_xe_exec_queue_resubmit(q);\n"
         "\t\tfor (i = 0; i < q->width; ++i)\n"
         "\t\t\txe_lrc_set_ring_head(q->lrc[i], q->lrc[i]->ring.tail);\n",
         "\t\tstruct xe_sched_job *job = xe_sched_first_pending_job(sched);\n"
         "\t\tint i;\n\n\t\ttrace_xe_exec_queue_resubmit(q);\n"
         "\t\t/* BigSurf E-XE-RESET-RING: the GuC context is unregistered. Keep the hardware head,\n"
         "\t\t * start it with an empty ring, and rewrite pending jobs at their original offsets. */\n"
         "\t\tif (job) {\n"
         "\t\t\tfor (i = 0; i < q->width; ++i) {\n"
         "\t\t\t\tstruct xe_lrc *lrc = q->lrc[i];\n\n"
         "\t\t\t\tlrc->ring.tail = job->ptrs[i].head;\n"
         "\t\t\t\txe_lrc_set_ring_tail(lrc, xe_lrc_ring_head(lrc));\n"
         "\t\t\t}\n\t\t}\n",
         1, "resume surviving queues at the saved hardware position", "#779; Linux v7.3 guc_exec_queue_start"),
    Edit("E-XE-RESET-RESTART", XE + "xe_gt.c",
         "\txe_mocs_init(gt);\n"
         "\terr = xe_uc_start(&gt->uc);\n"
         "\tif (err)\n"
         "\t\treturn err;\n"
         "\n"
         "\tfor_each_hw_engine(hwe, gt, id)\n"
         "\t\txe_reg_sr_apply_mmio(&hwe->reg_sr, gt);\n"
         "\n"
         "\t/* Get CCS mode in sync between sw/hw */\n"
         "\txe_gt_apply_ccs_mode(gt);\n"
         "\n",
         "\txe_mocs_init(gt);\n"
         "\tfor_each_hw_engine(hwe, gt, id)\n"
         "\t\txe_reg_sr_apply_mmio(&hwe->reg_sr, gt);\n"
         "\n"
         "\t/* Get CCS mode in sync between sw/hw */\n"
         "\txe_gt_apply_ccs_mode(gt);\n"
         "\n"
         "\t/* BigSurf E-XE-RESET-RESTART: surviving queues require the restored engine MMIO and CCS mode. */\n"
         "\terr = xe_uc_start(&gt->uc);\n"
         "\tif (err)\n"
         "\t\treturn err;\n"
         "\n",
         1, "restore engine configuration before GuC resumes queues", "#779; Linux v7.3 do_gt_restart"),
    Edit("E-XE-RESET-PM", XE + "xe_gt.c",
         "\tgt_reset(gt);\n",
         "\tgt_reset(gt);\n"
         "\txe_pm_runtime_put(gt_to_xe(gt)); /* BigSurf E-XE-RESET-PM: paired with enqueue, including early exits. */\n",
         1, "release queued reset reference", "#779; Linux v7.3 gt_reset_worker"),
    Edit("E-XE-RESET-PM", XE + "xe_gt.c",
         "\tqueue_work(gt->ordered_wq, &gt->reset.worker);\n",
         "\t/* BigSurf E-XE-RESET-PM: hand the caller's runtime PM protection to the queued worker. */\n"
         "\txe_pm_runtime_get_noresume(gt_to_xe(gt));\n"
         "\tif (!queue_work(gt->ordered_wq, &gt->reset.worker))\n"
         "\t\txe_pm_runtime_put(gt_to_xe(gt));\n",
         1, "pin power across asynchronous reset", "#779; Linux v7.3 xe_gt_reset_async"),
    Edit("E-XE-RESET-PM", XE + "xe_gt.c",
         "\txe_pm_runtime_get(gt_to_xe(gt));\n"
         "\n"
         "\tif (xe_fault_inject_gt_reset())",
         "\t/* BigSurf E-XE-RESET-PM: the worker already owns a runtime PM reference. */\n"
         "\tif (xe_fault_inject_gt_reset())",
         1, "use the worker reference for the entire reset", "#779; Linux v7.3 gt_reset_worker"),
    Edit("E-XE-RESET-PM", XE + "xe_gt.c",
         "\txe_pm_runtime_put(gt_to_xe(gt));\n"
         "\n"
         "\txe_gt_info(gt, \"reset done",
         "\t/* BigSurf E-XE-RESET-PM: the worker drops its reference on return. */\n"
         "\n"
         "\txe_gt_info(gt, \"reset done",
         1, "use the worker reference for the entire reset", "#779; Linux v7.3 gt_reset_worker"),
    Edit("E-XE-RESET-PM", XE + "xe_gt.c",
         "\txe_device_declare_wedged(gt_to_xe(gt));\n"
         "\txe_pm_runtime_put(gt_to_xe(gt));",
         "\txe_device_declare_wedged(gt_to_xe(gt)); /* BigSurf E-XE-RESET-PM: worker owns the PM reference. */",
         1, "use the worker reference for the entire reset", "#779; Linux v7.3 gt_reset_worker"),
    Edit("E-XE-TDR-SAMPLE-FIELD", XE + "xe_sched_job_types.h",
         "\tbool ring_ops_flush_tlb;\n",
         "\tbool ring_ops_flush_tlb;\n\tu64 sample_timestamp; /* BigSurf E-XE-TDR-SAMPLE-FIELD: last under-budget LRC sample. */\n",
         1, "keep watchdog progress with the job across rearm", "#779; Linux v7.3 xe_sched_job"),
    Edit("E-XE-TDR-SAMPLE-INIT", XE + "xe_sched_job.c",
         "\tjob->q = q;\n",
         "\tjob->q = q;\n\tjob->sample_timestamp = U64_MAX; /* BigSurf E-XE-TDR-SAMPLE-INIT: outside the 32-bit clock range. */\n",
         1, "allow zero as the first timestamp", "#779; Linux v7.3 xe_sched_job_create"),
    Edit("E-XE-TDR-SAMPLE", XE + "xe_guc_submit.c",
         "\tint err = -ETIME;\n",
         "\tint err = -ETIME;\n\tbool confirm_stall = false; /* BigSurf E-XE-TDR-SAMPLE: LRC needs a context save. */\n",
         1, "track whether a second clock reading is needed", "#779; Linux v7.3 check_timeout"),
    Edit("E-XE-TDR-SAMPLE", XE + "xe_guc_submit.c",
         "static bool check_timeout(struct xe_exec_queue *q, struct xe_sched_job *job)\n",
         "/* BigSurf E-XE-TDR-SAMPLE: 6.14 updates the saved LRC clock on switch-out.\n"
         " * On the first read request a context save for a repeat. NULL means GuC has acknowledged disable. */\n"
         "static bool check_timeout(struct xe_exec_queue *q, struct xe_sched_job *job, bool *confirm_stall)\n",
         1, "confirm stalls against the saved context", "#779; Linux v7.3 check_timeout, xe_lrc_context_timestamp"),
    Edit("E-XE-TDR-SAMPLE", XE + "xe_guc_submit.c",
         "\tctx_timestamp = xe_lrc_ctx_timestamp(q->lrc[0]);\n",
         "\tctx_timestamp = xe_lrc_ctx_timestamp(q->lrc[0]);\n"
         "\tif (ctx_timestamp == job->sample_timestamp) { /* BigSurf E-XE-TDR-SAMPLE: same job across watchdogs. */\n"
         "\t\tif (confirm_stall) {\n\t\t\t*confirm_stall = true;\n\t\t\treturn true;\n\t\t}\n"
         "\t\treturn xe_sched_invalidate_job(job, 0);\n\t}\n",
         1, "invalidate a stalled job on its first confirmed repeat", "#779; Linux v7.3 check_timeout"),
    Edit("E-XE-TDR-SAMPLE", XE + "xe_guc_submit.c",
         "\tif (ctx_timestamp < ctx_job_timestamp)\n\t\tdiff = ctx_timestamp + U32_MAX - ctx_job_timestamp;\n"
         "\telse\n\t\tdiff = ctx_timestamp - ctx_job_timestamp;\n",
         "\tdiff = ctx_timestamp - ctx_job_timestamp; /* BigSurf E-XE-TDR-SAMPLE: modulo 2^32 ticks. */\n",
         1, "include the wrap tick in GPU runtime", "#779; Linux v7.3 check_timeout"),
    Edit("E-XE-TDR-SAMPLE", XE + "xe_guc_submit.c",
         "\treturn running_time_ms >= timeout_ms;\n",
         "\tif (running_time_ms >= timeout_ms)\n\t\treturn true;\n"
         "\tjob->sample_timestamp = ctx_timestamp; /* BigSurf E-XE-TDR-SAMPLE: baseline for the next watchdog. */\n"
         "\treturn false;\n",
         1, "remember the progress that earned a rearm", "#779; Linux v7.3 check_timeout"),
    Edit("E-XE-TDR-SAMPLE", XE + "xe_guc_submit.c",
        "\t/*\n\t * XXX: Sampling timeout doesn't work in wedged mode as we have to\n"
        "\t * modify scheduling state to read timestamp. We could read the\n"
        "\t * timestamp from a register to accumulate current running time but this\n"
        "\t * doesn't work for SRIOV. For now assuming timeouts in wedged mode are\n"
        "\t * genuine timeouts.\n\t */\n"
        "\twedged = guc_submit_hint_wedged(exec_queue_to_guc(q));\n",
        "\t/* BigSurf E-XE-TDR-SAMPLE: a stopped GuC is already handing registered queues to reset.\n"
        "\t * An advancing under-budget context can continue without disabling scheduling. */\n"
        "\twedged = xe_device_wedged(xe);\n"
        "\tif (exec_queue_registered(q) && !wedged) {\n"
        "\t\tif (xe_guc_read_stopped(guc))\n\t\t\tgoto rearm;\n"
        "\t\tif (!skip_timeout_check && !check_timeout(q, job, &confirm_stall)) {\n"
        "\t\t\tBSXE_D2_ONLY(bsxe_tdr_verdict(q, \"rearm\", 0);)\n\t\t\tgoto rearm;\n\t\t}\n\t}\n"
        "\tif (!wedged && !confirm_stall && !exec_queue_killed(q))\n"
        "\t\twedged = guc_submit_hint_wedged(guc);\n",
        1, "classify running jobs before the GuC waits and wedge policy", "#779; Linux v7.3 guc_exec_queue_timedout_job"),
    Edit("E-XE-TDR-SAMPLE", XE + "xe_guc_submit.c",
         "trigger_reset:\n\t\t\tif (!ret)\n",
         "trigger_reset:\n\t\t\t/* BigSurf E-XE-TDR-SAMPLE: reset_prepare also wakes both G2H waits. */\n"
         "\t\t\tif (xe_guc_read_stopped(guc))\n\t\t\t\tgoto rearm;\n\t\t\tif (!ret)\n",
         1, "leave guilt attribution to the reset worker when reset interrupts a wait", "#779; guc_exec_queue_stop"),
    Edit("E-XE-TDR-SAMPLE", XE + "xe_guc_submit.c",
         "\t\t\tset_exec_queue_extra_ref(q);\n\t\t\txe_exec_queue_get(q);\t/* GT reset owns this */\n",
         "\t\t\t/* BigSurf E-XE-TDR-SAMPLE: a missing reply also confirms a hang for wedge mode 2. */\n"
         "\t\t\tif (confirm_stall && guc_submit_hint_wedged(guc)) {\n"
         "\t\t\t\twedged = true;\n\t\t\t\tgoto timedout;\n\t\t\t}\n"
         "\t\t\tset_exec_queue_extra_ref(q);\n\t\t\txe_exec_queue_get(q);\t/* GT reset owns this */\n",
         1, "honor the diagnostic wedge policy on a genuinely lost reply", "#779; Linux v7.3 guc_submit_hint_wedged"),
    Edit("E-XE-TDR-SAMPLE", XE + "xe_guc_submit.c",
         "\tif (!wedged && !skip_timeout_check && !check_timeout(q, job) &&\n\t    !exec_queue_reset(q) && exec_queue_registered(q)) {\n",
         "\t/* BigSurf E-XE-TDR-SAMPLE: the disable acknowledgement flushes the active LRC clock. */\n"
         "\tif (confirm_stall && !exec_queue_reset(q) &&\n"
         "\t    !check_timeout(q, job, NULL)) {\n",
         1, "resample after context save before invalidating", "#779; Linux v7.3 check_timeout"),
    Edit("E-XE-TDR-SAMPLE", XE + "xe_guc_submit.c",
         "\t\tgoto sched_enable;\n\t}\n\n\tif (q->vm && q->vm->xef) {\n",
         "\t\tgoto sched_enable;\n\t}\n"
         "\tif (confirm_stall && !exec_queue_killed(q)) /* BigSurf E-XE-TDR-SAMPLE: apply wedge policy after confirmation. */\n"
         "\t\twedged = guc_submit_hint_wedged(guc);\n\ntimedout:\n\tif (q->vm && q->vm->xef) {\n",
         1, "leave a progressing context runnable in diagnostic wedge mode", "#779; Linux v7.3 guc_exec_queue_timedout_job"),
    Edit("E-XE-TDR-SAMPLE", XE + "xe_guc_submit.c",
         "\tif (!ret || xe_guc_read_stopped(guc)) {\n\t\txe_gt_warn(guc_to_gt(guc), \"Schedule enable failed to respond\");",
         "\t/* BigSurf E-XE-TDR-SAMPLE: GT reset can also interrupt re-enable after a context save. */\n"
         "\tif (!ret && !xe_guc_read_stopped(guc)) {\n\t\txe_gt_warn(guc_to_gt(guc), \"Schedule enable failed to respond\");",
         1, "preserve the queue if reset owns the enable reply", "#779; Linux v7.3 rearms a healthy queue without GuC waits"),
    Edit("E-XE-TDR-SAMPLE", XE + "xe_guc_submit.c",
         "\tif (!exec_queue_banned(q) && !exec_queue_check_timeout(q))\n",
         "\tif (!exec_queue_banned(q)) /* BigSurf E-XE-TDR-SAMPLE: RESET needs a cleanup kick even during TDR. */\n",
         2, "kick cleanup on both context reset and engine memory CAT error", "#779; Linux v7.3 xe_guc_exec_queue_reset_trigger_cleanup"),
    Edit("E-XE-TDR-RESET", XE + "xe_guc_submit.c",
         "\t\treturn xe_sched_invalidate_job(job, 2);\n",
         "\t\treturn true; /* BigSurf E-XE-TDR-RESET: count unstarted jobs at the reset decision. */\n",
         1, "let the timeout handler count the attempt", "#779; Linux v7.3 check_timeout"),
    Edit("E-XE-TDR-RESET", XE + "xe_guc_submit.c",
         "\tpid_t pid = -1;\n",
         "\tpid_t pid = -1;\n\tbool wedge_device = false; /* BigSurf E-XE-TDR-RESET: wedge after cleanup. */\n",
         1, "defer the terminal kernel-job wedge", "#779; Linux v7.3 guc_exec_queue_timedout_job"),
    Edit("E-XE-TDR-RESET", XE + "xe_guc_submit.c",
         "\t/*\n"
         "\t * Kernel jobs should never fail, nor should VM jobs if they do\n"
         "\t * somethings has gone wrong and the GT needs a reset\n"
         "\t */\n"
         "\txe_gt_WARN(q->gt, q->flags & EXEC_QUEUE_FLAG_KERNEL,\n"
         "\t\t   \"Kernel-submitted job timed out\\n\");\n"
         "\txe_gt_WARN(q->gt, q->flags & EXEC_QUEUE_FLAG_VM && !exec_queue_killed(q),\n"
         "\t\t   \"VM job timed out on non-killed execqueue\\n\");\n"
         "\tif (!wedged && (q->flags & EXEC_QUEUE_FLAG_KERNEL ||\n"
         "\t\t\t(q->flags & EXEC_QUEUE_FLAG_VM && !exec_queue_killed(q)))) {\n",
         "\t/* BigSurf E-XE-TDR-RESET: an unstarted job can mean GuC stopped dispatching across queues. */\n"
         "\tif (!wedged && ((q->flags & EXEC_QUEUE_FLAG_KERNEL) ||\n"
         "\t\t\t(!skip_timeout_check && !xe_sched_job_started(job)))) {\n",
         1, "escalate a genuine unstarted job on any queue", "#779; Linux v7.3 timeout_needs_gt_reset"),
    Edit("E-XE-TDR-RESET", XE + "xe_guc_submit.c",
         "\t\t\tgoto rearm;\n"
         "\t\t}\n"
         "\t}\n"
         "\n"
         "\t/* Finish cleaning up",
         "\t\t\tgoto rearm;\n"
         "\t\t}\n"
         "\t\tif (q->flags & EXEC_QUEUE_FLAG_KERNEL) {\n"
         "\t\t\txe_gt_WARN(q->gt, true, \"Kernel-submitted job timed out\\n\");\n"
         "\t\t\twedge_device = true; /* BigSurf E-XE-TDR-RESET: the reset budget is exhausted. */\n"
         "\t\t}\n"
         "\t} else if (!wedged && (q->flags & EXEC_QUEUE_FLAG_VM) && !exec_queue_killed(q)) {\n"
         "\t\txe_gt_WARN(q->gt, true, \"VM job timed out on non-killed execqueue\\n\");\n"
         "\t}\n"
         "\n"
         "\t/* Finish cleaning up",
         1, "wedge on persistent kernel job timeout", "#779; Linux v7.3 guc_exec_queue_timedout_job"),
    Edit("E-XE-TDR-RESET", XE + "xe_guc_submit.c",
         "\txe_hw_fence_irq_start(q->fence_irq);\n"
         "\n"
         "\treturn DRM_GPU_SCHED_STAT_NOMINAL;",
         "\txe_hw_fence_irq_start(q->fence_irq);\n"
         "\tif (wedge_device) /* BigSurf E-XE-TDR-RESET: fences and cleanup must run first. */\n"
         "\t\txe_device_declare_wedged(xe);\n"
         "\n"
         "\treturn DRM_GPU_SCHED_STAT_NOMINAL;",
         1, "signal pending fences before declaring the wedge", "#779; Linux v7.3 guc_exec_queue_timedout_job"),
    # #677: Linux 7.3 xe_guc_submit_wedge (xe_guc_submit.c:1321-1350): below wedged.mode 2 the wedge kills every
    # queue and signals its fences (guc_submit_reset_prepare, xe_guc_submit_stop, ..., xe_guc_submit_pause_abort:
    # submission started and guc_exec_queue_kill per queue); the ref-and-flag loop is mode 2's only. In 6.14 a
    # mode-1 wedge (gt_reset failed) left queues registered with read_stopped set and no reset to clear it, so a
    # TDR took trigger_reset and re-armed with delay 0 for good. After the stop no queue is registered, so its TDR
    # takes the ban path once: jobs failed with -ETIME/-ECANCELED, no re-arm. xe_guc_declare_wedged already did
    # the reset_prepare (read_stopped) and the CT stop before calling this.
    Edit("E-XE-WEDGE-KILL", XE + "xe_guc_submit.c",
         "void xe_guc_submit_wedge(struct xe_guc *guc)\n{\n",
         "static void guc_exec_queue_kill(struct xe_exec_queue *q); /* BigSurf E-XE-WEDGE-KILL: defined below */\n"
         "void xe_guc_submit_wedge(struct xe_guc *guc)\n{\n",
         1, "a mode-1 wedge kills every queue (Linux 7.3)", "#677; Linux 7.3 xe_guc_submit.c xe_guc_submit_wedge"),
    Edit("E-XE-WEDGE-KILL", XE + "xe_guc_submit.c",
         "\txe_gt_assert(guc_to_gt(guc), guc_to_xe(guc)->wedged.mode);\n\n\terr = devm_add_action_or_reset(",
         "\txe_gt_assert(guc_to_gt(guc), guc_to_xe(guc)->wedged.mode);\n"
         "\tif (guc_to_xe(guc)->wedged.mode != 2) { /* BigSurf E-XE-WEDGE-KILL: Linux 7.3, kill the queues */\n"
         "\t\txe_guc_submit_stop(guc);\n\t\tmutex_lock(&guc->submission_state.lock);\n"
         "\t\txa_for_each(&guc->submission_state.exec_queue_lookup, index, q) {\n"
         "\t\t\tif (q->guc->id != index)\n\t\t\t\tcontinue;\n"
         "\t\t\txe_sched_submission_start(&q->guc->sched);\n\t\t\tguc_exec_queue_kill(q);\n\t\t}\n"
         "\t\tmutex_unlock(&guc->submission_state.lock);\n\t\treturn;\n\t}\n"
         "\terr = devm_add_action_or_reset(",
         1, "a mode-1 wedge kills every queue (Linux 7.3)", "#677; Linux 7.3 xe_guc_submit.c xe_guc_submit_wedge"),
    # #676 (audit): nmx_xnu_map_pages, the kernel vmap by physical address (vmap, vmap_pfn: override linux_page.c),
    # maps whatever RAM page has a number with a kIOMemoryTypePhysical64 descriptor and leaves a pv entry on it; XNU
    # frees an object's pages without pmap_disconnect (vm_object.c:1778-1793), so a page of another owner mapped here
    # panics that owner in pmap_recycle_page. Linux's vmap takes struct pages its caller holds (ttm_bo_kmap_ttm,
    # ttm_bo_vmap: the BO's ttm->pages). The check refuses a page nmx_own_kind does not name as the driver's (chunk 1,
    # run 2, pinned user page 3, KMS/scanout external 4) and records the first refusal.
    Edit("E-NMX-VMAP-CHECK", SHIM + "bsdcompat/src/nmx_page.c",
         "/* the page record for a kernel address, remembering that address",
         "/* BigSurf E-NMX-VMAP-CHECK: (#676) a kernel vmap by physical address maps only pages the driver holds.\n"
         " * [0] vmaps refused, [1] the first refused page, [2] its class (nmx_own_kind), [3] the vmap's caller. */\n"
         "uint64_t nmx_vmap_foreign[4];\n"
         "int nmx_own_vmap_check(const uint64_t *pages, size_t npages, void *caller)\n"
         "{\n"
         "    for (size_t i = 0; i < npages; i++) {\n"
         "        const int kind = nmx_own_kind(pages[i]);\n"
         "        if (kind > 0)\n"
         "            continue;\n"
         "        if (__atomic_fetch_add(&nmx_vmap_foreign[0], 1, __ATOMIC_RELAXED) == 0) {\n"
         "            nmx_vmap_foreign[1] = pages[i];\n"
         "            nmx_vmap_foreign[2] = (uint64_t)(int64_t)kind;\n"
         "            nmx_vmap_foreign[3] = (uint64_t)(uintptr_t)caller;\n"
         "        }\n"
         "        return -1;\n"
         "    }\n"
         "    return 0;\n"
         "}\n\n"
         "/* the page record for a kernel address, remembering that address",
         1, "kernel vmap by physical address only of held pages", "#676 audit 676-fix.diff"),
    Edit("E-NMX-VMAP-FOREIGN", SHIM + "xnu/nmx_vm.cpp",
         "extern void *kernel_pmap;\n",
         "extern void *kernel_pmap;\n"
         "int nmx_own_vmap_check(const uint64_t *pages, size_t npages, void *caller); /* BigSurf E-NMX-VMAP-FOREIGN: nmx_page.c */\n",
         1, "kernel vmap by physical address only of held pages", "#676 audit 676-fix.diff"),
    Edit("E-NMX-VMAP-FOREIGN", SHIM + "xnu/nmx_vm.cpp",
         "    IOAddressRange *ranges = (IOAddressRange *)IOMalloc(sizeof(IOAddressRange) * npages);\n",
         "    /* BigSurf E-NMX-VMAP-FOREIGN: (#676) only a page the driver holds (chunk, run, pinned user page, KMS) */\n"
         "    if (nmx_own_vmap_check(pages, npages, __builtin_return_address(0)) != 0)\n        return nullptr;\n"
         "    IOAddressRange *ranges = (IOAddressRange *)IOMalloc(sizeof(IOAddressRange) * npages);\n",
         1, "kernel vmap by physical address only of held pages", "#676 audit 676-fix.diff"),
    # #362: Linux's list_sort is a stable merge sort (lib/list_sort.c: "This sort is stable"); LinuxKPI's is
    # qsort_r, which NullMoth implements as a heapsort (nmx_misc.c), so modes drm_mode_compare ranks equal (an
    # EDID's 1920x1080@60 +h+v and +h-v, same clock) swapped places on every drm_mode_sort and each reprobe of the
    # same EDID gave a new snapshot (diff=0x4 at=7) and a new epoch. Ties keep their list order, as in Linux.
    Edit("E-LKPI-LIST-SORT", SHIM + "override/src/linux_compat.c",
         "\tthunk = priv;\n\tle1 = *(__DECONST(struct list_head **, d1));\n\tle2 = *(__DECONST(struct list_head **, d2));\n"
         "\treturn ((thunk->cmp)(thunk->priv, le1, le2));\n}\n",
         "\tthunk = priv;\n\tle1 = ((const struct list_sort_entry *)d1)->le;\n\tle2 = ((const struct list_sort_entry *)d2)->le;\n"
         "\t/* BigSurf E-LKPI-LIST-SORT: stable as Linux's list_sort; a tie keeps the list order */\n"
         "\t{\n\t\tint r = (thunk->cmp)(thunk->priv, le1, le2);\n\n\t\tif (r)\n\t\t\treturn (r);\n\t}\n"
         "\t{\n\t\tsize_t p1 = ((const struct list_sort_entry *)d1)->pos, p2 = ((const struct list_sort_entry *)d2)->pos;\n\n"
         "\t\treturn (p1 < p2 ? -1 : p1 > p2);\n\t}\n}\n",
         1, "stable list_sort", "#362 run-20261115T094934Z-strict ring; Linux lib/list_sort.c"),
    Edit("E-LKPI-LIST-SORT", SHIM + "override/src/linux_compat.c",
         "\tvoid *priv;\n};\n\nstatic inline int\nlinux_le_cmp(",
         "\tvoid *priv;\n};\n\n"
         "struct list_sort_entry {\t/* BigSurf E-LKPI-LIST-SORT: the entry and its position before the sort */\n"
         "\tstruct list_head *le;\n\tsize_t pos;\n};\n\nstatic inline int\nlinux_le_cmp(",
         1, "stable list_sort", "#362 run-20261115T094934Z-strict ring; Linux lib/list_sort.c"),
    Edit("E-LKPI-LIST-SORT", SHIM + "override/src/linux_compat.c",
         "\tstruct list_head **ar, *le;\n\tsize_t count, i;\n\n\tcount = 0;\n\tlist_for_each(le, head)\n\t\tcount++;\n"
         "\tar = malloc(sizeof(struct list_head *) * count, M_KMALLOC, M_WAITOK);\n\ti = 0;\n\tlist_for_each(le, head)\n"
         "\t\tar[i++] = le;\n\tthunk.cmp = cmp;\n\tthunk.priv = priv;\n"
         "\tqsort_r(ar, count, sizeof(struct list_head *), linux_le_cmp, &thunk);\n\tINIT_LIST_HEAD(head);\n"
         "\tfor (i = 0; i < count; i++)\n\t\tlist_add_tail(ar[i], head);\n",
         "\tstruct list_sort_entry *ar;\t/* BigSurf E-LKPI-LIST-SORT: entries with their positions */\n"
         "\tstruct list_head *le;\n\tsize_t count, i;\n\n\tcount = 0;\n\tlist_for_each(le, head)\n\t\tcount++;\n"
         "\tar = malloc(sizeof(*ar) * count, M_KMALLOC, M_WAITOK);\n\ti = 0;\n\tlist_for_each(le, head) {\n"
         "\t\tar[i].le = le;\n\t\tar[i].pos = i;\n\t\ti++;\n\t}\n\tthunk.cmp = cmp;\n\tthunk.priv = priv;\n"
         "\tqsort_r(ar, count, sizeof(*ar), linux_le_cmp, &thunk);\n\tINIT_LIST_HEAD(head);\n"
         "\tfor (i = 0; i < count; i++)\n\t\tlist_add_tail(ar[i].le, head);\n",
         1, "stable list_sort", "#362 run-20261115T094934Z-strict ring; Linux lib/list_sort.c"),
    # #683 H2.2: a failed xe_bo_evict_all leaves the display suspended in 6.14 (only a failed xe_gt_suspend resumes it).
    # Linux from v6.15 resumes the display on both (refs/linux xe_pm.c err_display); the S4 suspend that fails here is
    # undone by bsxe_sx_suspend and the device must be live again.
    Edit("E-PM-1", XE + "xe_pm.c",
         "\terr = xe_bo_evict_all(xe);\n\tif (err)\n\t\tgoto err;\n",
         "\terr = xe_bo_evict_all(xe);\n\tif (err) {\n"
         "\t\tif (READ_ONCE(pm_suspend_target_state) != PM_SUSPEND_TO_IDLE)\n"
         "\t\t\txe_display_pm_resume(xe);\t/* BigSurf E-PM-1: S0ix restores BOs and GTs before the display */\n"
         "\t\tgoto err;\n\t}\n",
         1, "the display back after a failed eviction", "#683 H2.2; refs/linux xe_pm.c xe_pm_suspend err_display"),
    Edit("E-PM-S0IX-ABORT", XE + "xe_pm.c",
         "\t\terr = xe_gt_suspend(gt);\n\t\tif (err) {\n\t\t\txe_display_pm_resume(xe);\n\t\t\tgoto err;\n",
         "\t\terr = xe_gt_suspend(gt);\n\t\tif (err) {\n"
         "\t\t\tif (READ_ONCE(pm_suspend_target_state) != PM_SUSPEND_TO_IDLE)\n"
         "\t\t\t\txe_display_pm_resume(xe);\t/* BigSurf E-PM-S0IX-ABORT: bsxe_sx_pm_idle_abort restores the GTs */\n"
         "\t\t\tgoto err;\n",
         1, "restore partially suspended GTs before the display on S0ix abort", "glue/stages/bsxe_stage_pm.c"),
    # #748: newer Linux turns GT C6 off on each GT before the tile workarounds (refs/linux v7.3 xe_pm.c xe_pm_resume),
    # with an xe_gt_idle_disable_c6 that takes XE_FW_GT itself and writes nothing without it (xe_gt_idle.c, -ETIMEDOUT,
    # which xe_pm_resume ignores). 6.14's xe_gt_idle_disable_c6 asserts the caller holds XE_FW_GT, as its xe_guc_pc.c
    # callers and gt_idle_fini do, so the forcewake is taken here around the call and the 6.14 function is kept.
    Edit("E-PM-2", XE + "xe_pm.c",
         "#include \"xe_ggtt.h\"\n#include \"xe_gt.h\"\n#include \"xe_guc.h\"\n",
         "#include \"xe_ggtt.h\"\n#include \"xe_gt.h\"\n"
         "#include \"xe_force_wake.h\"\t/* BigSurf E-PM-2: GT C6 off at resume (Linux v7.3) */\n"
         "#include \"xe_gt_idle.h\"\n#include \"xe_guc.h\"\n",
         1, "GT C6 off on each GT before the workarounds at resume", "#748; refs/linux xe_pm.c xe_pm_resume"),
    Edit("E-PM-2", XE + "xe_pm.c",
         "\ttrace_xe_pm_resume(xe, __builtin_return_address(0));\n\n"
         "\tfor_each_tile(tile, xe, id)\n\t\txe_wa_apply_tile_workarounds(tile);\n",
         "\ttrace_xe_pm_resume(xe, __builtin_return_address(0));\n\n"
         "\t/* BigSurf E-PM-2: GT C6 off on each GT before the workarounds, under XE_FW_GT (Linux v7.3) */\n"
         "\tfor_each_gt(gt, xe, id) {\n"
         "\t\tunsigned int fw_ref = xe_force_wake_get(gt_to_fw(gt), XE_FW_GT);\n\n"
         "\t\tif (fw_ref)\n\t\t\txe_gt_idle_disable_c6(gt);\n"
         "\t\txe_force_wake_put(gt_to_fw(gt), fw_ref);\n\t}\n\n"
         "\tfor_each_tile(tile, xe, id)\n\t\txe_wa_apply_tile_workarounds(tile);\n",
         1, "GT C6 off on each GT before the workarounds at resume", "#748; refs/linux xe_pm.c xe_pm_resume"),
    # #702: every page flip duplicates the CRTC state (intel_crtc_duplicate_state, intel_atomic.c:243), a kmemdup of
    # sizeof(struct intel_crtc_state) = 5560 bytes. LinuxKPI's kmalloc above a page is contigmalloc (linux_slab.c:
    # 234-238), here a two-page physically contiguous run per call: an IOBufferMemoryDescriptor with
    # kIOMemoryPhysicallyContiguous, i.e. kmem_alloc_contig -> vm_page_find_contiguous, which scans the page array
    # holding the page-queue and free-page locks and yields only for runs of one page (vm_resident.c:8042), and a
    # kmem_free with its TLB shootdown when the old state goes. That was the flip's fill step: ~40 us each and the
    # 1-12 ms tail (run R7: fill 663 slow of 21123 flips, every other step 0). Linux takes the block from the
    # kmalloc-8k slab (slab.h:551-560 KMALLOC_MAX_CACHE_SIZE = 2 pages). Freed unrestricted two-page runs are kept,
    # whole and registered, for the next one, as E-NMX-PAGECACHE keeps one-page mallocs.
    Edit("E-NMX-RUNCACHE", SHIM + "bsdcompat/src/nmx_page.c",
         "    u_int live;                            /* pages handed out and not yet freed */\n",
         "    u_int live;                            /* pages handed out and not yet freed */\n"
         "    u_int run_cache;                       /* BigSurf E-NMX-RUNCACHE: 1 a run kept when freed, 2 kept now */\n",
         1, "a run records whether it is kept when freed", "#702 R7 fill step; Linux slab.h KMALLOC_MAX_CACHE_SIZE"),
    Edit("E-NMX-RUNCACHE", SHIM + "bsdcompat/src/nmx_page.c",
         "vm_page_t vm_page_alloc_noobj_contig(int req, u_long npages, vm_paddr_t low, vm_paddr_t high, u_long alignment,\n",
         "/* BigSurf E-NMX-RUNCACHE: freed two-page runs with no address limit are kept for the next such run, as Linux's\n"
         " * kmalloc-8k slab keeps its blocks (kmalloc of 4097..8192 bytes is such a run here: LinuxKPI's contigmalloc),\n"
         " * instead of a vm_page_find_contiguous scan under xnu's page locks and a kmem_free per pair. A kept run stays\n"
         " * registered, its pages pool-free (E-NMX-OWN); at most NMX_RUN_CACHE_MAX runs (128 KiB). */\n"
         "#define NMX_RUN_CACHE_PAGES 2\n"
         "#define NMX_RUN_CACHE_MAX 16\n"
         "static struct backing *run_cache;\n"
         "static u_int run_cache_n;\n"
         "unsigned long long nmx_run_cache_stats[3];   /* hits, misses, puts refused (cache full) */\n"
         "\n"
         "static struct backing *run_cache_take(void)\n"
         "{\n"
         "    lck_spin_lock(pg_lock);\n"
         "    struct backing *bk = run_cache;\n"
         "    if (bk) {\n"
         "        run_cache = bk->next;\n"
         "        run_cache_n--;\n"
         "        bk->next = NULL;\n"
         "        bk->run_cache = 1;\n"
         "    }\n"
         "    lck_spin_unlock(pg_lock);\n"
         "    __atomic_fetch_add(&nmx_run_cache_stats[bk ? 0 : 1], 1, __ATOMIC_RELAXED);\n"
         "    for (size_t i = 0; bk && i < bk->npages; i++)\n"
         "        (void)nmx_own_unpool(&bk->pages[i]);   /* out of the pool's free state; a run page is never poisoned */\n"
         "    return bk;\n"
         "}\n"
         "\n"
         "/* the run's last page came back: 1 when it is kept, 0 when the caller releases it */\n"
         "static int run_cache_put(struct backing *bk)\n"
         "{\n"
         "    int kept = 0;\n"
         "    if (bk->run_cache != 1)\n"
         "        return 0;\n"
         "    lck_spin_lock(pg_lock);\n"
         "    if (run_cache_n < NMX_RUN_CACHE_MAX) {\n"
         "        bk->run_cache = 2;\n"
         "        bk->next = run_cache;\n"
         "        run_cache = bk;\n"
         "        run_cache_n++;\n"
         "        kept = 1;\n"
         "    }\n"
         "    lck_spin_unlock(pg_lock);\n"
         "    if (!kept)\n"
         "        __atomic_fetch_add(&nmx_run_cache_stats[2], 1, __ATOMIC_RELAXED);\n"
         "    return kept;\n"
         "}\n"
         "\n"
         "/* the kept runs go back to xnu (unload) */\n"
         "static void run_cache_drain(void)\n"
         "{\n"
         "    for (;;) {\n"
         "        lck_spin_lock(pg_lock);\n"
         "        struct backing *bk = run_cache;\n"
         "        if (bk) {\n"
         "            run_cache = bk->next;\n"
         "            run_cache_n--;\n"
         "        }\n"
         "        lck_spin_unlock(pg_lock);\n"
         "        if (bk == NULL)\n"
         "            return;\n"
         "        backing_release(bk);\n"
         "    }\n"
         "}\n"
         "\n"
         "vm_page_t vm_page_alloc_noobj_contig(int req, u_long npages, vm_paddr_t low, vm_paddr_t high, u_long alignment,\n",
         1, "freed two-page runs are kept as Linux's kmalloc-8k slab keeps its blocks",
         "#702 R7 fill step; Linux slab.h KMALLOC_MAX_CACHE_SIZE"),
    Edit("E-NMX-RUNCACHE", SHIM + "bsdcompat/src/nmx_page.c",
         "    struct backing *bk = backing_alloc(BK_RUN, npages, 1, high, alignment > PAGE_SIZE ? alignment : PAGE_SIZE);\n"
         "    if (bk == NULL)\n"
         "        return NULL;\n",
         "    /* BigSurf E-NMX-RUNCACHE: an unrestricted two-page run comes from the kept runs when there is one */\n"
         "    u_int keep = npages == NMX_RUN_CACHE_PAGES && high >= BUS_SPACE_MAXADDR && alignment <= PAGE_SIZE &&\n"
         "                 boundary == 0;\n"
         "    struct backing *bk = keep ? run_cache_take() : NULL;\n"
         "    if (bk == NULL) {\n"
         "        bk = backing_alloc(BK_RUN, npages, 1, high, alignment > PAGE_SIZE ? alignment : PAGE_SIZE);\n"
         "        if (bk == NULL)\n"
         "            return NULL;\n"
         "        bk->run_cache = keep;\n"
         "    }\n",
         1, "a two-page run with no address limit takes a kept run first", "#702 R7 fill step"),
    Edit("E-NMX-RUNCACHE", SHIM + "bsdcompat/src/nmx_page.c",
         "    int last = bk->live == 0;\n"
         "    lck_spin_unlock(pg_lock);\n"
         "    if (last)\n"
         "        backing_release(bk);\n",
         "    int last = bk->live == 0;\n"
         "    lck_spin_unlock(pg_lock);\n"
         "    if (last && !run_cache_put(bk))   /* BigSurf E-NMX-RUNCACHE: a two-page run is kept while there is room */\n"
         "        backing_release(bk);\n",
         1, "a freed two-page run is kept while the cache has room", "#702 R7 fill step"),
    Edit("E-NMX-RUNCACHE", SHIM + "bsdcompat/src/nmx_page.c",
         "    /* fully free chunks go back; a chunk with pages still held is leaked deliberately rather than freed under them */\n",
         "    run_cache_drain();   /* BigSurf E-NMX-RUNCACHE: the kept runs go back first */\n"
         "    /* fully free chunks go back; a chunk with pages still held is leaked deliberately rather than freed under them */\n",
         1, "the kept runs are freed at unload", "#702 R7 fill step"),
    # ---- #741: what holds up the nonblocking commit worker (glue/xe/bsxe_stall.c, rows in glue/include/bsxe_stall.h,
    # read in the display report's "stalls"). Runs F and B1: 1.6 % of the XDR's in-time flips latch one vblank late;
    # the worker blocks on an xnu lck_mtx for ~3.1 ms. E-KMS-TAIL times intel_atomic_commit_tail's and
    # intel_atomic_cleanup_work's phases of non-modeset commits; E-NMX-LOCKTIME the longest hold and contended wait
    # of the shim's lck_mtx mutexes (Linux spinlock_t) and exclusive sx (Linux struct mutex), with call sites, once
    # armed by the display report's write 2 (unarmed a lock reads no clock); E-NMX-VMTIME the xnu memory calls of
    # nmx_vm.cpp. Each timed event is two mach_absolute_time reads.
    Edit("E-KMS-TAIL", DRM + "i915/display/intel_display.c",
         "static void intel_atomic_cleanup_work(struct work_struct *work)\n{\n",
         "/* BigSurf E-KMS-TAIL: #741 phase marks of a non-modeset commit's tail and cleanup (glue/xe/bsxe_stall.c) */\n"
         "extern int bsxe_gpu_stats;\n"
         "u64 bsxe_stall_now(void);\n"
         "void bsxe_stall_tail(const u64 *t, int cursor);\n"
         "void bsxe_stall_cleanup(const u64 *t);\n\n"
         "static void intel_atomic_cleanup_work(struct work_struct *work)\n{\n",
         1, "declarations of the commit-tail stall hooks", "#741 runs F, B1"),
    Edit("E-KMS-TAIL", DRM + "i915/display/intel_display.c",
         "\tint i;\n\n\tfor_each_old_intel_crtc_in_state(state, crtc, old_crtc_state, i)\n"
         "\t\tintel_atomic_dsb_cleanup(old_crtc_state);\n\n"
         "\tdrm_atomic_helper_cleanup_planes(&i915->drm, &state->base);\n"
         "\tdrm_atomic_helper_commit_cleanup_done(&state->base);\n"
         "\tdrm_atomic_state_put(&state->base);\n}\n",
         "\tint i;\n"
         "\t/* BigSurf E-KMS-TAIL: entry, DSBs freed, planes cleaned up, state put */\n"
         "\tconst bool bsxe_modeset = state->modeset;\n"
         "\tu64 bsxe_t[4];\n\n"
         "\tbsxe_t[0] = bsxe_gpu_stats ? bsxe_stall_now() : 0;\n"
         "\tfor_each_old_intel_crtc_in_state(state, crtc, old_crtc_state, i)\n"
         "\t\tintel_atomic_dsb_cleanup(old_crtc_state);\n\n"
         "\tbsxe_t[1] = bsxe_gpu_stats ? bsxe_stall_now() : 0;\n"
         "\tdrm_atomic_helper_cleanup_planes(&i915->drm, &state->base);\n"
         "\tbsxe_t[2] = bsxe_gpu_stats ? bsxe_stall_now() : 0;\n"
         "\tdrm_atomic_helper_commit_cleanup_done(&state->base);\n"
         "\tdrm_atomic_state_put(&state->base);\n"
         "\tbsxe_t[3] = bsxe_gpu_stats ? bsxe_stall_now() : 0;\n"
         "\tif (bsxe_gpu_stats && !bsxe_modeset)\n\t\tbsxe_stall_cleanup(bsxe_t);\n}\n",
         1, "cleanup phase marks", "#741 runs F, B1"),
    Edit("E-KMS-TAIL", DRM + "i915/display/intel_display.c",
         "\tintel_wakeref_t wakeref = NULL;\n\tint i;\n\n"
         "\tfor_each_new_intel_crtc_in_state(state, crtc, new_crtc_state, i)\n"
         "\t\tintel_atomic_dsb_prepare(state, crtc);\n\n"
         "\tintel_atomic_commit_fence_wait(state);\n",
         "\tintel_wakeref_t wakeref = NULL;\n\tint i;\n"
         "\t/* BigSurf E-KMS-TAIL: t[0] entry; t[1..7] the ends of fence, dsb, deps, dc-off, arm, flip-done, end */\n"
         "\tu64 bsxe_t[8];\n\n"
         "\tbsxe_t[0] = bsxe_gpu_stats ? bsxe_stall_now() : 0;\n"
         "\tfor_each_new_intel_crtc_in_state(state, crtc, new_crtc_state, i)\n"
         "\t\tintel_atomic_dsb_prepare(state, crtc);\n\n"
         "\tintel_atomic_commit_fence_wait(state);\n"
         "\tbsxe_t[1] = bsxe_gpu_stats ? bsxe_stall_now() : 0;\n",
         1, "tail mark: entry, fences waited", "#741 runs F, B1"),
    Edit("E-KMS-TAIL", DRM + "i915/display/intel_display.c",
         "\t\tintel_atomic_dsb_finish(state, crtc);\n\n"
         "\tdrm_atomic_helper_wait_for_dependencies(&state->base);\n"
         "\tdrm_dp_mst_atomic_wait_for_dependencies(&state->base);\n"
         "\tintel_atomic_global_state_wait_for_dependencies(state);\n",
         "\t\tintel_atomic_dsb_finish(state, crtc);\n"
         "\tbsxe_t[2] = bsxe_gpu_stats ? bsxe_stall_now() : 0;	/* BigSurf E-KMS-TAIL: the commit DSBs prepared (allocated) */\n\n"
         "\tdrm_atomic_helper_wait_for_dependencies(&state->base);\n"
         "\tdrm_dp_mst_atomic_wait_for_dependencies(&state->base);\n"
         "\tintel_atomic_global_state_wait_for_dependencies(state);\n"
         "\tbsxe_t[3] = bsxe_gpu_stats ? bsxe_stall_now() : 0;	/* BigSurf E-KMS-TAIL: dependencies waited */\n",
         1, "tail marks: DSBs prepared, dependencies waited", "#741 runs F, B1"),
    Edit("E-KMS-TAIL", DRM + "i915/display/intel_display.c",
         "\twakeref = intel_display_power_get(dev_priv, POWER_DOMAIN_DC_OFF);\n",
         "\twakeref = intel_display_power_get(dev_priv, POWER_DOMAIN_DC_OFF);\n"
         "\tbsxe_t[4] = bsxe_gpu_stats ? bsxe_stall_now() : 0;	/* BigSurf E-KMS-TAIL: DC_OFF taken */\n",
         1, "tail mark: DC_OFF taken", "#741 runs F, B1"),
    Edit("E-KMS-TAIL", DRM + "i915/display/intel_display.c",
         "\tdev_priv->display.funcs.display->commit_modeset_enables(state);\n",
         "\tdev_priv->display.funcs.display->commit_modeset_enables(state);\n"
         "\tbsxe_t[5] = bsxe_gpu_stats ? bsxe_stall_now() : 0;	/* BigSurf E-KMS-TAIL: planes armed (DSB committed) */\n",
         1, "tail mark: armed", "#741 runs F, B1"),
    Edit("E-KMS-TAIL", DRM + "i915/display/intel_display.c",
         "\tdrm_atomic_helper_wait_for_flip_done(dev, &state->base);\n",
         "\tdrm_atomic_helper_wait_for_flip_done(dev, &state->base);\n"
         "\tbsxe_t[6] = bsxe_gpu_stats ? bsxe_stall_now() : 0;	/* BigSurf E-KMS-TAIL: flip done */\n",
         1, "tail mark: flip done", "#741 runs F, B1"),
    Edit("E-KMS-TAIL", DRM + "i915/display/intel_display.c",
         "\tINIT_WORK(&state->cleanup_work, intel_atomic_cleanup_work);\n"
         "\tqueue_work(dev_priv->display.wq.cleanup, &state->cleanup_work);\n}\n",
         "\t/* BigSurf E-KMS-TAIL: the end, accounted before the cleanup work may free the state */\n"
         "\tbsxe_t[7] = bsxe_gpu_stats ? bsxe_stall_now() : 0;\n"
         "\tif (bsxe_gpu_stats && !state->modeset)\n"
         "\t\tbsxe_stall_tail(bsxe_t, state->base.legacy_cursor_update);\n"
         "\tINIT_WORK(&state->cleanup_work, intel_atomic_cleanup_work);\n"
         "\tqueue_work(dev_priv->display.wq.cleanup, &state->cleanup_work);\n}\n",
         1, "tail mark: end, accounted", "#741 runs F, B1"),
    Edit("E-NMX-LOCKTIME-MTX", SHIM + "bsdcompat/include/sys/_mutex.h",
         "    int mtx_saved_intr;             /* interrupt state before a spin mutex was taken */\n};\n",
         "    int mtx_saved_intr;             /* interrupt state before a spin mutex was taken */\n"
         "    /* BigSurf E-NMX-LOCKTIME-MTX: #741 the holder's acquire time (mach_absolute_time) and site, MTX_DEF only */\n"
         "    uint64_t mtx_t0;\n"
         "    uintptr_t mtx_site;\n};\n",
         1, "a mutex keeps its holder's acquire time and site", "#741 runs F, B1"),
    Edit("E-NMX-LOCKTIME-SX", SHIM + "bsdcompat/include/sys/sx.h",
         "    volatile int sx_waiters;        /* threads blocked acquiring it (sx_has_waiters) */\n};\n",
         "    volatile int sx_waiters;        /* threads blocked acquiring it (sx_has_waiters) */\n"
         "    /* BigSurf E-NMX-LOCKTIME-SX: #741 the exclusive holder's acquire time (mach_absolute_time) and site */\n"
         "    uint64_t sx_t0;\n"
         "    uintptr_t sx_site;\n};\n",
         1, "an sx keeps its exclusive holder's acquire time and site", "#741 runs F, B1"),
    Edit("E-NMX-LOCKTIME", SHIM + "bsdcompat/src/nmx_lock.c",
         "#define CUR_XNU ((uintptr_t)current_thread())\n",
         "#define CUR_XNU ((uintptr_t)current_thread())\n\n"
         "/* BigSurf E-NMX-LOCKTIME: #741 holds and contended waits of at least NMX_STALL_FLOOR go to glue/xe/bsxe_stall.c\n"
         " * (rows of glue/include/bsxe_stall.h: 17 mtx-hold, 18 mtx-wait, 19 sx-hold, 20 sx-wait); mach_absolute_time\n"
         " * units, nanoseconds on x86_64 (BSXE_STALL_FLOOR_NS) */\n"
         "uint64_t bsxe_stall_now(void);\n"
         "void bsxe_stall_note(unsigned int row, uint64_t t0, uint64_t t1, uint64_t size, uintptr_t site, uintptr_t other,\n"
         "                     const char *name);\n"
         "extern int bsxe_stall_locks;   /* set by the display report's write 2 (bsxe_stall_arm) */\n"
         "#define NMX_STALL_ARMED __atomic_load_n(&bsxe_stall_locks, __ATOMIC_RELAXED)\n"
         "#define NMX_STALL_FLOOR 100000ULL\n"
         "#define NMX_SITE ((uintptr_t)__builtin_return_address(0))\n",
         1, "declarations of the lock stall hooks", "#741 runs F, B1"),
    Edit("E-NMX-LOCKTIME", SHIM + "bsdcompat/src/nmx_lock.c",
         "    } else {\n        lck_mtx_lock(m->mtx_lk);\n    }\n    m->mtx_owner = CUR_XNU;\n}\n",
         "    } else if (lck_mtx_try_lock(MTX_LCK(m))) {   /* BigSurf E-NMX-LOCKTIME: armed, a contended acquire is timed */\n"
         "        m->mtx_t0 = NMX_STALL_ARMED ? bsxe_stall_now() : 0;\n"
         "        m->mtx_site = NMX_SITE;\n"
         "    } else {\n"
         "        const uintptr_t holder = m->mtx_site;\n"
         "        const int armed = NMX_STALL_ARMED;\n"
         "        const uint64_t w0 = armed ? bsxe_stall_now() : 0;\n"
         "        lck_mtx_lock(MTX_LCK(m));\n"
         "        const uint64_t w1 = armed ? bsxe_stall_now() : 0;\n"
         "        m->mtx_t0 = w1;\n"
         "        m->mtx_site = NMX_SITE;\n"
         "        if (armed && w1 - w0 >= NMX_STALL_FLOOR)\n"
         "            bsxe_stall_note(18, w0, w1, 0, NMX_SITE, holder, m->lock_object.lo_name);\n"
         "    }\n    m->mtx_owner = CUR_XNU;\n}\n",
         1, "a mutex acquire keeps its time and site; a contended one is timed", "#741 runs F, B1"),
    Edit("E-NMX-LOCKTIME", SHIM + "bsdcompat/src/nmx_lock.c",
         "    } else if (!lck_mtx_try_lock(m->mtx_lk)) {\n        return 0;\n    }\n    m->mtx_owner = CUR_XNU;\n    return 1;\n",
         "    } else if (!lck_mtx_try_lock(MTX_LCK(m))) {\n        return 0;\n"
         "    } else {   /* BigSurf E-NMX-LOCKTIME: the hold starts */\n"
         "        m->mtx_t0 = NMX_STALL_ARMED ? bsxe_stall_now() : 0;\n"
         "        m->mtx_site = NMX_SITE;\n"
         "    }\n    m->mtx_owner = CUR_XNU;\n    return 1;\n",
         1, "a mutex try-acquire keeps its time and site", "#741 runs F, B1"),
    Edit("E-NMX-LOCKTIME", SHIM + "bsdcompat/src/nmx_lock.c",
         "    } else {\n        lck_mtx_unlock(m->mtx_lk);\n    }\n}\n",
         "    } else {   /* BigSurf E-NMX-LOCKTIME: a hold of at least the floor is noted after the release */\n"
         "        const uint64_t h0 = m->mtx_t0, h1 = h0 ? bsxe_stall_now() : 0;\n"
         "        const uintptr_t site = m->mtx_site;\n"
         "        lck_mtx_unlock(MTX_LCK(m));\n"
         "        if (h0 && h1 - h0 >= NMX_STALL_FLOOR)\n"
         "            bsxe_stall_note(17, h0, h1, 0, site, 0, m->lock_object.lo_name);\n"
         "    }\n}\n",
         1, "a mutex release notes a long hold", "#741 runs F, B1"),
    Edit("E-NMX-LOCKTIME", SHIM + "bsdcompat/src/nmx_lock.c",
         "    __atomic_fetch_add(&sx->sx_waiters, 1, __ATOMIC_RELAXED);\n"
         "    lck_rw_lock_exclusive(sx->sx_lk);\n"
         "    __atomic_fetch_sub(&sx->sx_waiters, 1, __ATOMIC_RELAXED);\n"
         "    sx->sx_lock = me;\n}\n",
         "    /* BigSurf E-NMX-LOCKTIME: an uncontended acquire takes the lock at once; a contended one is timed */\n"
         "    if (lck_rw_try_lock(SX_LCK(sx), LCK_RW_TYPE_EXCLUSIVE)) {\n"
         "        sx->sx_t0 = NMX_STALL_ARMED ? bsxe_stall_now() : 0;\n"
         "    } else {\n"
         "        const uintptr_t holder = sx->sx_site;\n"
         "        const int armed = NMX_STALL_ARMED;\n"
         "        const uint64_t w0 = armed ? bsxe_stall_now() : 0;\n"
         "        __atomic_fetch_add(&sx->sx_waiters, 1, __ATOMIC_RELAXED);\n"
         "        lck_rw_lock_exclusive(SX_LCK(sx));\n"
         "        __atomic_fetch_sub(&sx->sx_waiters, 1, __ATOMIC_RELAXED);\n"
         "        sx->sx_t0 = armed ? bsxe_stall_now() : 0;\n"
         "        if (armed && sx->sx_t0 - w0 >= NMX_STALL_FLOOR)\n"
         "            bsxe_stall_note(20, w0, sx->sx_t0, 0, NMX_SITE, holder, sx->lock_object.lo_name);\n"
         "    }\n"
         "    sx->sx_site = NMX_SITE;\n"
         "    sx->sx_lock = me;\n}\n",
         1, "an exclusive sx acquire keeps its time and site; a contended one is timed", "#741 runs F, B1"),
    Edit("E-NMX-LOCKTIME", SHIM + "bsdcompat/src/nmx_lock.c",
         "    sx->sx_lock = 0;\n    lck_rw_unlock_exclusive(sx->sx_lk);\n}\n",
         "    /* BigSurf E-NMX-LOCKTIME: an exclusive hold of at least the floor is noted after the release */\n"
         "    const uint64_t h0 = sx->sx_t0, h1 = h0 ? bsxe_stall_now() : 0;\n"
         "    const uintptr_t site = sx->sx_site;\n"
         "    sx->sx_lock = 0;\n    lck_rw_unlock_exclusive(SX_LCK(sx));\n"
         "    if (h0 && h1 - h0 >= NMX_STALL_FLOOR)\n"
         "        bsxe_stall_note(19, h0, h1, 0, site, 0, sx->lock_object.lo_name);\n}\n",
         1, "an exclusive sx release notes a long hold", "#741 runs F, B1"),
    Edit("E-NMX-LOCKTIME", SHIM + "bsdcompat/src/nmx_lock.c",
         "    if (!lck_rw_try_lock(sx->sx_lk, LCK_RW_TYPE_EXCLUSIVE))\n        return 0;\n    sx->sx_lock = me;\n    return 1;\n",
         "    if (!lck_rw_try_lock(SX_LCK(sx), LCK_RW_TYPE_EXCLUSIVE))\n        return 0;\n"
         "    sx->sx_t0 = NMX_STALL_ARMED ? bsxe_stall_now() : 0;   /* BigSurf E-NMX-LOCKTIME: the exclusive hold starts */\n"
         "    sx->sx_site = NMX_SITE;\n"
         "    sx->sx_lock = me;\n    return 1;\n",
         1, "an exclusive sx try-acquire keeps its time and site", "#741 runs F, B1"),
    Edit("E-NMX-LOCKTIME", SHIM + "bsdcompat/src/nmx_lock.c",
         "    sx->sx_lock = 0;\n    lck_rw_lock_exclusive_to_shared(sx->sx_lk);\n",
         "    sx->sx_lock = 0;\n    sx->sx_t0 = 0;   /* BigSurf E-NMX-LOCKTIME: the exclusive hold ends untimed */\n"
         "    lck_rw_lock_exclusive_to_shared(SX_LCK(sx));\n",
         1, "a downgrade ends the exclusive hold", "#741 runs F, B1"),
    # E-NMX-LOCKVAL: NullMoth's sleep mutex, sx and rwlock hold their xnu lock by value, so Linux code that frees
    # a spinlock_t or struct mutex without a destroy leaks nothing (data.kalloc.16 grew ~4 entries per GPU job).
    # After E-NMX-LOCKTIME: the lock calls that E-NMX-LOCKTIME rewrites already name the lock through MTX_LCK and
    # SX_LCK, defined here; these rows convert the remaining calls, so every row's new text stays in the tree.
    Edit("E-NMX-LOCKVAL-LOCKH", SHIM + "bsdcompat/include/sys/lock.h",
         "/* lo_flags, as FreeBSD defines them (only the ones LinuxKPI tests) */\n",
         "/* BigSurf E-NMX-LOCKVAL-LOCKH: one xnu lck_mtx_t or lck_rw_t held by value inside a sleep mutex, sx or rwlock\n"
         " * (sys/_mutex.h, sys/sx.h, sys/rwlock.h), so that initialising one of those allocates nothing: LinuxKPI makes\n"
         " * spinlock_t a struct mtx and struct mutex a struct sx, and Linux code frees the objects around them without a\n"
         " * destroy call. Both xnu types are 16 bytes on x86_64 in xnu-12377 (refs/xnu: lck_mtx_t in\n"
         " * osfmk/i386/locks.h:48-65; lck_rw_old_t in osfmk/kern/lock_rw.h:156-162, which is the lck_rw_t of the exported\n"
         " * lck_rw_* KPI because XNU_LCK_RW_DEFAULT_TO_NEW is 0 there). The kext SDK and MacKernelSDK declare both types\n"
         " * incomplete, so the size cannot be asserted at compile time. On a kernel where either type grows, lck_mtx_init and\n"
         " * lck_rw_init write past this storage into the owner word that follows it in every lock.\n"
         " */\n"
         "struct nmx_lck_storage {\n"
         "    uint64_t nls_word[2];\n"
         "};\n"
         "\n"
         "/* lo_flags, as FreeBSD defines them (only the ones LinuxKPI tests) */\n",
         1, "storage for an xnu lock held by value", "#1063 data.kalloc.16 growth per GPU job"),
    Edit("E-NMX-LOCKVAL-MTX", SHIM + "bsdcompat/include/sys/_mutex.h",
         "    void *mtx_lk;                   /* lck_mtx_t * (MTX_DEF) or lck_spin_t * (MTX_SPIN) */\n",
         "    /* BigSurf E-NMX-LOCKVAL-MTX: lock_object.lo_class says which member is live (NMX_LC_MTX mtx_lck, NMX_LC_SPIN\n"
         "     * mtx_spin); upstream holds a pointer to an allocated lck_mtx, which Linux code leaks by never destroying it */\n"
         "    union {\n"
         "        struct nmx_lck_storage mtx_lck; /* the lck_mtx_t itself (MTX_DEF), initialised in place by mtx_init */\n"
         "        void *mtx_spin;                 /* lck_spin_t * (MTX_SPIN), allocated by mtx_init, freed only by mtx_destroy */\n"
         "    };\n",
         1, "a sleep mutex holds its lck_mtx by value", "#1063 data.kalloc.16 growth per GPU job"),
    Edit("E-NMX-LOCKVAL-MUTEXH", SHIM + "bsdcompat/include/sys/mutex.h",
         " * FreeBSD's spin mutexes guarantee and what code called from interrupt filters relies on. xnu locks are opaque to\n"
         " * kexts, so the mutex holds a pointer to one allocated in mtx_init(). The owner is recorded so mtx_owned() and\n"
         " * recursion (MTX_RECURSE) work as on FreeBSD.\n"
         " */\n",
         " * FreeBSD's spin mutexes guarantee and what code called from interrupt filters relies on. A sleep mutex holds its\n"
         " * lck_mtx by value and needs no mtx_destroy(), as Linux code freeing a spinlock_t expects; a spin mutex holds a\n"
         " * pointer to a lck_spin allocated in mtx_init() that only mtx_destroy() frees (struct mtx, sys/_mutex.h). The owner\n"
         " * is recorded so mtx_owned() and recursion (MTX_RECURSE) work as on FreeBSD.\n"
         " */\n"
         "/* BigSurf E-NMX-LOCKVAL-MUTEXH: the paragraph above describes the by-value sleep mutex of E-NMX-LOCKVAL-MTX */\n",
         1, "the header describes the by-value sleep mutex", "#1063 data.kalloc.16 growth per GPU job"),
    Edit("E-NMX-LOCKVAL-SX", SHIM + "bsdcompat/include/sys/sx.h",
         "    void *sx_lk;                    /* lck_rw_t * */\n",
         "    struct nmx_lck_storage sx_lck;  /* BigSurf E-NMX-LOCKVAL-SX: the lck_rw_t itself, initialised in place by sx_init_flags */\n",
         1, "an sx holds its lck_rw by value", "#1063 data.kalloc.16 growth per GPU job"),
    Edit("E-NMX-LOCKVAL-RW", SHIM + "bsdcompat/include/sys/rwlock.h",
         "    void *rw_lk;                    /* lck_rw_t * */\n",
         "    struct nmx_lck_storage rw_lck;  /* BigSurf E-NMX-LOCKVAL-RW: the lck_rw_t itself, initialised in place by rw_init_flags */\n",
         1, "an rwlock holds its lck_rw by value", "#1063 data.kalloc.16 growth per GPU job"),
    Edit("E-NMX-LOCKVAL", SHIM + "bsdcompat/src/nmx_lock.c",
         " * silently corrupting memory.\n"
         " */\n",
         " * silently corrupting memory.\n"
         " */\n"
         "\n"
         "/* BigSurf E-NMX-LOCKVAL: sleep mutexes, sx and rwlock hold their xnu lock by value (struct nmx_lck_storage,\n"
         " * sys/lock.h), and their init leaves nothing behind that only a destroy releases. LinuxKPI's spin_lock_init is\n"
         " * mtx_init(MTX_DEF) and its mutex_init is sx_init_flags, and Linux code frees the objects that embed them (dma_fence\n"
         " * chains, syncobjs, scheduler fences, xarrays, wait queues, completions) without a destroy call, because a Linux\n"
         " * spinlock_t or struct mutex owns nothing. Upstream allocated a lck_mtx or lck_rw per init, so every such free\n"
         " * leaked one and pinned one lock-group reference. FreeBSD's mtx_init and sx_init allocate nothing either; there\n"
         " * mtx_destroy matters only to WITNESS. So mtx_destroy, sx_destroy and rw_destroy only mark the lock uninitialised\n"
         " * and make no xnu call (nmx_lck_grp_release_init_ref has the lock-group reference this needs). A spin mutex keeps an\n"
         " * allocated lck_spin (80 bytes, too large to embed in every spinlock_t) and must be destroyed; nothing in the shim,\n"
         " * the glue or LinuxKPI initialises one.\n"
         " */\n",
         1, "file header: locks held by value", "#1063 data.kalloc.16 growth per GPU job"),
    Edit("E-NMX-LOCKVAL", SHIM + "bsdcompat/src/nmx_lock.c",
         "    lo->lo_flags = LO_INITIALIZED | flags;\n"
         "}\n",
         "    lo->lo_flags = LO_INITIALIZED | flags;\n"
         "}\n"
         "\n"
         "/* BigSurf E-NMX-LOCKVAL: the xnu lock inside a FreeBSD lock (sys/_mutex.h, sys/sx.h, sys/rwlock.h) */\n"
         "#define MTX_LCK(m)  ((lck_mtx_t *)(void *)&(m)->mtx_lck)\n"
         "#define MTX_SPN(m)  ((lck_spin_t *)(m)->mtx_spin)\n"
         "#define SX_LCK(sx)  ((lck_rw_t *)(void *)&(sx)->sx_lck)\n"
         "#define RW_LCK(rw)  ((lck_rw_t *)(void *)&(rw)->rw_lck)\n"
         "\n"
         "/*\n"
         " * Called once right after each in-place lck_mtx_init or lck_rw_init. Those take one reference on the lock group\n"
         " * (xnu-12377: lck_mtx_init in osfmk/i386/locks_i386.c:1045-1064 and lck_rw_init in osfmk/kern/lock_rw_old.c:206-221\n"
         " * call lck_grp_reference, osfmk/kern/lock_group.c:273-281, which bumps the per-kind count and, for a group from\n"
         " * lck_grp_alloc_init such as nmx_lck_grp, retains lck_grp_refcnt). lck_grp_free (lock_group.c:267-270) is\n"
         " * lck_grp_deallocate(grp, NULL): it drops exactly that one reference and leaves the per-kind count alone. The group\n"
         " * keeps the base reference lck_grp_alloc_init gave it (lock_group.c:196) until nmx_kernel_fini frees it.\n"
         " * Without this drop, every lock Linux code frees without a destroy pins one reference, and os_ref panics with\n"
         " * \"os_refcnt: overflow\" at 0x0FFFFFFF of them (libkern/os/refcnt.c:16,66-77). Because the reference is gone, the\n"
         " * destroy functions must not call lck_mtx_destroy or lck_rw_destroy, which would drop it a second time. The per-kind\n"
         " * count (lck_grp_mtxcnt, lck_grp_rwcnt) only grows; it feeds lock-group statistics and nothing else.\n"
         " */\n"
         "static void nmx_lck_grp_release_init_ref(void)\n"
         "{\n"
         "    lck_grp_free(nmx_lck_grp);\n"
         "}\n",
         1, "accessors for the held lock; the init's group reference is dropped", "#1063 data.kalloc.16 growth per GPU job"),
    Edit("E-NMX-LOCKVAL", SHIM + "bsdcompat/src/nmx_lock.c",
         "    bzero(m, sizeof(*m));\n"
         "    if (opts & MTX_SPIN) {\n"
         "        m->mtx_lk = lck_spin_alloc_init(nmx_lck_grp, LCK_ATTR_NULL);\n"
         "        lock_object_init(&m->lock_object, name, NMX_LC_SPIN, (opts & MTX_RECURSE) ? LO_RECURSABLE : 0);\n"
         "    } else {\n"
         "        m->mtx_lk = lck_mtx_alloc_init(nmx_lck_grp, LCK_ATTR_NULL);\n"
         "        lock_object_init(&m->lock_object, name, NMX_LC_MTX, LO_SLEEPABLE | ((opts & MTX_RECURSE) ? LO_RECURSABLE : 0));\n"
         "    }\n"
         "    if (m->mtx_lk == NULL)\n"
         "        panic(\"NullMoth xkpi: mtx_init(%s): no lock memory\", name ? name : \"?\");\n"
         "}\n"
         "\n"
         "void mtx_destroy(struct mtx *m)\n"
         "{\n"
         "    if (m->mtx_lk == NULL)\n"
         "        return;\n"
         "    if (m->lock_object.lo_class == NMX_LC_SPIN)\n"
         "        lck_spin_free(m->mtx_lk, nmx_lck_grp);\n"
         "    else\n"
         "        lck_mtx_free(m->mtx_lk, nmx_lck_grp);\n"
         "    m->mtx_lk = NULL;\n"
         "    m->lock_object.lo_flags &= ~LO_INITIALIZED;\n"
         "}\n"
         "\n"
         "static void mtx_check(const struct mtx *m)\n"
         "{\n"
         "    if (__builtin_expect(m->mtx_lk == NULL, 0))\n",
         "    /* BigSurf E-NMX-LOCKVAL: bzero also forgets the lck_mtx of a freed and reused mutex, which owns nothing */\n"
         "    bzero(m, sizeof(*m));\n"
         "    if (opts & MTX_SPIN) {\n"
         "        m->mtx_spin = lck_spin_alloc_init(nmx_lck_grp, LCK_ATTR_NULL);\n"
         "        if (m->mtx_spin == NULL)\n"
         "            panic(\"NullMoth xkpi: mtx_init(%s): no lock memory\", name ? name : \"?\");\n"
         "        lock_object_init(&m->lock_object, name, NMX_LC_SPIN, (opts & MTX_RECURSE) ? LO_RECURSABLE : 0);\n"
         "    } else {\n"
         "        lck_mtx_init(MTX_LCK(m), nmx_lck_grp, LCK_ATTR_NULL);\n"
         "        nmx_lck_grp_release_init_ref();\n"
         "        lock_object_init(&m->lock_object, name, NMX_LC_MTX, LO_SLEEPABLE | ((opts & MTX_RECURSE) ? LO_RECURSABLE : 0));\n"
         "    }\n"
         "}\n"
         "\n"
         "/* BigSurf E-NMX-LOCKVAL: a sleep mutex makes no xnu call here; its group reference was dropped at init */\n"
         "void mtx_destroy(struct mtx *m)\n"
         "{\n"
         "    if (!(m->lock_object.lo_flags & LO_INITIALIZED))\n"
         "        return;\n"
         "    if (m->lock_object.lo_class == NMX_LC_SPIN) {\n"
         "        lck_spin_free(MTX_SPN(m), nmx_lck_grp);\n"
         "        m->mtx_spin = NULL;\n"
         "    }\n"
         "    m->lock_object.lo_flags &= ~LO_INITIALIZED;\n"
         "}\n"
         "\n"
         "static void mtx_check(const struct mtx *m)\n"
         "{\n"
         "    if (__builtin_expect(!(m->lock_object.lo_flags & LO_INITIALIZED), 0))\n",
         1, "mutex init in place; destroy frees only a spin mutex", "#1063 data.kalloc.16 growth per GPU job"),
    Edit("E-NMX-LOCKVAL", SHIM + "bsdcompat/src/nmx_lock.c",
         "    sx->sx_lk = lck_rw_alloc_init(nmx_lck_grp, LCK_ATTR_NULL);\n"
         "    if (sx->sx_lk == NULL)\n"
         "        panic(\"NullMoth xkpi: sx_init(%s): no lock memory\", description ? description : \"?\");\n",
         "    lck_rw_init(SX_LCK(sx), nmx_lck_grp, LCK_ATTR_NULL);   /* BigSurf E-NMX-LOCKVAL: in place, nothing allocated */\n"
         "    nmx_lck_grp_release_init_ref();\n",
         1, "sx init in place", "#1063 data.kalloc.16 growth per GPU job"),
    Edit("E-NMX-LOCKVAL", SHIM + "bsdcompat/src/nmx_lock.c",
         "void sx_destroy(struct sx *sx)\n"
         "{\n"
         "    if (sx->sx_lk)\n"
         "        lck_rw_free(sx->sx_lk, nmx_lck_grp);\n"
         "    sx->sx_lk = NULL;\n"
         "    sx->lock_object.lo_flags &= ~LO_INITIALIZED;\n"
         "}\n"
         "\n"
         "static void sx_check(const struct sx *sx)\n"
         "{\n"
         "    if (__builtin_expect(sx->sx_lk == NULL, 0))\n",
         "/* BigSurf E-NMX-LOCKVAL: no xnu call; the group reference was dropped at init */\n"
         "void sx_destroy(struct sx *sx)\n"
         "{\n"
         "    sx->lock_object.lo_flags &= ~LO_INITIALIZED;\n"
         "}\n"
         "\n"
         "static void sx_check(const struct sx *sx)\n"
         "{\n"
         "    if (__builtin_expect(!(sx->lock_object.lo_flags & LO_INITIALIZED), 0))\n",
         1, "sx destroy only marks it uninitialised", "#1063 data.kalloc.16 growth per GPU job"),
    Edit("E-NMX-LOCKVAL", SHIM + "bsdcompat/src/nmx_lock.c",
         "    rw->rw_lk = lck_rw_alloc_init(nmx_lck_grp, LCK_ATTR_NULL);\n"
         "    if (rw->rw_lk == NULL)\n"
         "        panic(\"NullMoth xkpi: rw_init(%s): no lock memory\", name ? name : \"?\");\n",
         "    lck_rw_init(RW_LCK(rw), nmx_lck_grp, LCK_ATTR_NULL);   /* BigSurf E-NMX-LOCKVAL: in place, nothing allocated */\n"
         "    nmx_lck_grp_release_init_ref();\n",
         1, "rwlock init in place", "#1063 data.kalloc.16 growth per GPU job"),
    Edit("E-NMX-LOCKVAL", SHIM + "bsdcompat/src/nmx_lock.c",
         "void rw_destroy(struct rwlock *rw)\n"
         "{\n"
         "    if (rw->rw_lk)\n"
         "        lck_rw_free(rw->rw_lk, nmx_lck_grp);\n"
         "    rw->rw_lk = NULL;\n"
         "    rw->lock_object.lo_flags &= ~LO_INITIALIZED;\n"
         "}\n"
         "\n"
         "static void rw_check(const struct rwlock *rw)\n"
         "{\n"
         "    if (__builtin_expect(rw->rw_lk == NULL, 0))\n",
         "/* BigSurf E-NMX-LOCKVAL: no xnu call; the group reference was dropped at init */\n"
         "void rw_destroy(struct rwlock *rw)\n"
         "{\n"
         "    rw->lock_object.lo_flags &= ~LO_INITIALIZED;\n"
         "}\n"
         "\n"
         "static void rw_check(const struct rwlock *rw)\n"
         "{\n"
         "    if (__builtin_expect(!(rw->lock_object.lo_flags & LO_INITIALIZED), 0))\n",
         1, "rwlock destroy only marks it uninitialised", "#1063 data.kalloc.16 growth per GPU job"),
    Edit("E-NMX-LOCKVAL", SHIM + "bsdcompat/src/nmx_lock.c",
         "lck_spin_lock(m->mtx_lk)",
         "lck_spin_lock(MTX_SPN(m) /* BigSurf E-NMX-LOCKVAL: the allocated lck_spin */)",
         1, "a spin mutex's lck_spin", "#1063 data.kalloc.16 growth per GPU job"),
    Edit("E-NMX-LOCKVAL", SHIM + "bsdcompat/src/nmx_lock.c",
         "lck_spin_try_lock(m->mtx_lk)",
         "lck_spin_try_lock(MTX_SPN(m) /* BigSurf E-NMX-LOCKVAL: the allocated lck_spin */)",
         1, "a spin mutex's lck_spin", "#1063 data.kalloc.16 growth per GPU job"),
    Edit("E-NMX-LOCKVAL", SHIM + "bsdcompat/src/nmx_lock.c",
         "lck_spin_unlock(m->mtx_lk)",
         "lck_spin_unlock(MTX_SPN(m) /* BigSurf E-NMX-LOCKVAL: the allocated lck_spin */)",
         1, "a spin mutex's lck_spin", "#1063 data.kalloc.16 growth per GPU job"),
    Edit("E-NMX-LOCKVAL", SHIM + "bsdcompat/src/nmx_lock.c",
         "    lck_rw_lock_shared(sx->sx_lk);\n",
         "    lck_rw_lock_shared(SX_LCK(sx) /* BigSurf E-NMX-LOCKVAL: the lck_rw held in the sx */);\n",
         1, "the lck_rw held in the sx", "#1063 data.kalloc.16 growth per GPU job"),
    Edit("E-NMX-LOCKVAL", SHIM + "bsdcompat/src/nmx_lock.c",
         "    lck_rw_unlock_shared(sx->sx_lk);\n",
         "    lck_rw_unlock_shared(SX_LCK(sx) /* BigSurf E-NMX-LOCKVAL: the lck_rw held in the sx */);\n",
         1, "the lck_rw held in the sx", "#1063 data.kalloc.16 growth per GPU job"),
    Edit("E-NMX-LOCKVAL", SHIM + "bsdcompat/src/nmx_lock.c",
         "    if (!lck_rw_try_lock(sx->sx_lk, LCK_RW_TYPE_SHARED))\n",
         "    if (!lck_rw_try_lock(SX_LCK(sx) /* BigSurf E-NMX-LOCKVAL: the lck_rw held in the sx */, LCK_RW_TYPE_SHARED))\n",
         1, "the lck_rw held in the sx", "#1063 data.kalloc.16 growth per GPU job"),
    Edit("E-NMX-LOCKVAL", SHIM + "bsdcompat/src/nmx_lock.c",
         "(rw->rw_lk);",
         "(RW_LCK(rw) /* BigSurf E-NMX-LOCKVAL: the lck_rw held in the rwlock */);",
         5, "the lck_rw held in the rwlock", "#1063 data.kalloc.16 growth per GPU job"),
    Edit("E-NMX-LOCKVAL", SHIM + "bsdcompat/src/nmx_lock.c",
         "(rw->rw_lk, LCK_RW_TYPE_",
         "(RW_LCK(rw) /* BigSurf E-NMX-LOCKVAL: the lck_rw held in the rwlock */, LCK_RW_TYPE_",
         2, "the lck_rw held in the rwlock", "#1063 data.kalloc.16 growth per GPU job"),
    Edit("E-NMX-VMTIME", SHIM + "xnu/nmx_vm.cpp",
         "}\n\nstatic IOOptionBits cache_option(int cache)\n",
         "}\n\n"
         "/* BigSurf E-NMX-VMTIME: #741 every xnu memory call is timed for glue/xe/bsxe_stall.c (rows 21 vm-alloc-contig,\n"
         " * 22 vm-alloc, 23 vm-free, 24 vm-map, 25 vm-unmap of glue/include/bsxe_stall.h); site: the caller */\n"
         "extern \"C\" int bsxe_gpu_stats;\n"
         "extern \"C\" uint64_t bsxe_stall_now(void);\n"
         "extern \"C\" void bsxe_stall_note(unsigned int row, uint64_t t0, uint64_t t1, uint64_t size, uintptr_t site,\n"
         "                                 uintptr_t other, const char *name);\n"
         "namespace {\n"
         "struct NmxVmTime {\n"
         "    unsigned row;\n"
         "    uint64_t size;\n"
         "    uintptr_t site;\n"
         "    uint64_t t0;\n"
         "    NmxVmTime(unsigned r, uint64_t s, uintptr_t c) : row(r), size(s), site(c), t0(bsxe_gpu_stats ? bsxe_stall_now() : 0) {}\n"
         "    ~NmxVmTime() { if (t0) bsxe_stall_note(row, t0, bsxe_stall_now(), size, site, 0, nullptr); }\n"
         "};\n"
         "}\n"
         "#define NMX_VM_TIME(row, size) NmxVmTime nmx_vm_time_((row), (size), (uintptr_t)__builtin_return_address(0))\n\n"
         "static IOOptionBits cache_option(int cache)\n",
         1, "the timer of the xnu memory calls", "#741 runs F, B1"),
    Edit("E-NMX-VMTIME", SHIM + "xnu/nmx_vm.cpp",
         "extern \"C\" void *nmx_xnu_mem_alloc(size_t size, int contiguous, uint64_t max_phys, size_t align, void **handle)\n"
         "{\n    IOBufferMemoryDescriptor *md;\n",
         "extern \"C\" void *nmx_xnu_mem_alloc(size_t size, int contiguous, uint64_t max_phys, size_t align, void **handle)\n"
         "{\n    NMX_VM_TIME(contiguous ? 21 : 22, size);   /* BigSurf E-NMX-VMTIME: timed */\n"
         "    IOBufferMemoryDescriptor *md;\n",
         1, "the allocation is timed", "#741 runs F, B1"),
    Edit("E-NMX-VMTIME", SHIM + "xnu/nmx_vm.cpp",
         "extern \"C\" void nmx_xnu_mem_free(void *handle)\n{\n"
         "    IOBufferMemoryDescriptor *md = (IOBufferMemoryDescriptor *)handle;\n    if (md == nullptr)\n",
         "extern \"C\" void nmx_xnu_mem_free(void *handle)\n{\n"
         "    IOBufferMemoryDescriptor *md = (IOBufferMemoryDescriptor *)handle;\n"
         "    NMX_VM_TIME(23, md ? md->getLength() : 0);   /* BigSurf E-NMX-VMTIME: timed */\n"
         "    if (md == nullptr)\n",
         1, "the free is timed", "#741 runs F, B1"),
    Edit("E-NMX-VMTIME", SHIM + "xnu/nmx_vm.cpp",
         "    size_t len = (size_t)(((pa + size + PAGE_MASK) & ~(uint64_t)PAGE_MASK) - base);\n"
         "    IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress((IOPhysicalAddress)base, len, kIODirectionInOut);\n",
         "    size_t len = (size_t)(((pa + size + PAGE_MASK) & ~(uint64_t)PAGE_MASK) - base);\n"
         "    NMX_VM_TIME(24, len);   /* BigSurf E-NMX-VMTIME: timed */\n"
         "    IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress((IOPhysicalAddress)base, len, kIODirectionInOut);\n",
         1, "the physical mapping is timed", "#741 runs F, B1"),
    Edit("E-NMX-VMTIME", SHIM + "xnu/nmx_vm.cpp",
         "    IOAddressRange *ranges = (IOAddressRange *)IOMalloc(sizeof(IOAddressRange) * npages);\n"
         "    if (ranges == nullptr)\n",
         "    IOAddressRange *ranges = (IOAddressRange *)IOMalloc(sizeof(IOAddressRange) * npages);\n"
         "    NMX_VM_TIME(24, (uint64_t)npages * PAGE_SIZE);   /* BigSurf E-NMX-VMTIME: timed */\n"
         "    if (ranges == nullptr)\n",
         1, "the page mapping is timed", "#741 runs F, B1"),
    Edit("E-NMX-VMTIME", SHIM + "xnu/nmx_vm.cpp",
         "extern \"C\" void nmx_xnu_unmap(void *handle)\n{\n    IOMemoryMap *map = (IOMemoryMap *)handle;\n    if (map)\n",
         "extern \"C\" void nmx_xnu_unmap(void *handle)\n{\n    IOMemoryMap *map = (IOMemoryMap *)handle;\n"
         "    NMX_VM_TIME(25, map ? map->getLength() : 0);   /* BigSurf E-NMX-VMTIME: timed */\n"
         "    if (map)\n",
         1, "the unmapping is timed", "#741 runs F, B1"),
    # ---- #741: the DSB command buffers are kept per pipe (glue/display/bsxe_dsb_pool.c). Linux allocates and frees a
    # buffer object per DSB on every commit; here that is nmx_xnu_mem_alloc, an IOMemoryDescriptor kernel mapping and
    # their release, xnu memory calls that wait on xnu VM locks held for milliseconds by other threads (runs F, B1:
    # the commit worker blocks ~3 ms on an xnu lck_mtx, once per joined CRTC). The cleanup returns a buffer to its
    # pipe's pool after the tail waited for its DSB; intel_crtc_destroy frees the pool.
    Edit("E-DISP-DSBPOOL", DRM + "i915/display/intel_dsb.c",
         "#define CACHELINE_BYTES 64\n",
         "#define CACHELINE_BYTES 64\n\n"
         "/* BigSurf E-DISP-DSBPOOL: #741 the DSB buffers of each pipe are kept (glue/display/bsxe_dsb_pool.c) */\n"
         "bool bsxe_dsb_buf_get(struct intel_crtc *crtc, int pipe, struct intel_dsb_buffer *buf, size_t size);\n"
         "void bsxe_dsb_buf_put(int pipe, struct intel_dsb_buffer *buf);\n",
         1, "declarations of the DSB buffer pool", "#741 runs F, B1"),
    Edit("E-DISP-DSBPOOL", DRM + "i915/display/intel_dsb.c",
         "\tif (!intel_dsb_buffer_create(crtc, &dsb->dsb_buf, size))\n",
         "\t/* BigSurf E-DISP-DSBPOOL: a kept buffer of this pipe, else a new one */\n"
         "\tif (!bsxe_dsb_buf_get(crtc, crtc->pipe, &dsb->dsb_buf, size))\n",
         1, "prepare takes a kept buffer", "#741 runs F, B1"),
    Edit("E-DISP-DSBPOOL", DRM + "i915/display/intel_dsb.c",
         "void intel_dsb_cleanup(struct intel_dsb *dsb)\n{\n\tintel_dsb_buffer_cleanup(&dsb->dsb_buf);\n",
         "void intel_dsb_cleanup(struct intel_dsb *dsb)\n{\n"
         "\t/* BigSurf E-DISP-DSBPOOL: the waited or never committed buffer is kept for the pipe's next commit */\n"
         "\tbsxe_dsb_buf_put(dsb->crtc->pipe, &dsb->dsb_buf);\n",
         1, "cleanup keeps the buffer", "#741 runs F, B1"),
    Edit("E-DISP-DSBPOOL-FREE", DRM + "i915/display/intel_crtc.c",
         "\tcpu_latency_qos_remove_request(&crtc->vblank_pm_qos);\n\n\tdrm_crtc_cleanup(&crtc->base);\n",
         "\tcpu_latency_qos_remove_request(&crtc->vblank_pm_qos);\n"
         "\tbsxe_dsb_pool_release(crtc->pipe);	/* BigSurf E-DISP-DSBPOOL-FREE: #741 the pipe's kept DSB buffers */\n\n"
         "\tdrm_crtc_cleanup(&crtc->base);\n",
         1, "the kept DSB buffers are freed with the CRTC", "#741 runs F, B1"),
    Edit("E-DISP-DSBPOOL-FREE", DRM + "i915/display/intel_crtc.c",
         "static void intel_crtc_destroy(struct drm_crtc *_crtc)\n{\n",
         "void bsxe_dsb_pool_release(int pipe);	/* BigSurf E-DISP-DSBPOOL-FREE: glue/display/bsxe_dsb_pool.c */\n\n"
         "static void intel_crtc_destroy(struct drm_crtc *_crtc)\n{\n",
         1, "declaration of the pool release", "#741 runs F, B1"),
    # R5a (#826): the sort() macro of shim linux/sort.h calls qsort, which nmx_misc.c defines but no header declares.
    # Apple clang 21 accepts the call as an implicit `int qsort()` (an unprototyped call: one more `xor eax, eax` in
    # drm_blend.o); LLVM 20, LLVM 23 and, by the C99 rule, Apple clang 17 refuse it (-Wimplicit-function-declaration
    # is an error since clang 16). The prototype goes on qsort_r's line so no later line of the header moves.
    Edit("E-NMX-QSORT", SHIM + "bsdcompat/include/sys/libkern.h",
         "void qsort_r(void *base, size_t nmemb, size_t size, int (*compar)(const void *, const void *, void *), void *thunk);\n",
         "/* BigSurf E-NMX-QSORT: R5a prototype of the nmx_misc.c qsort */ "
         "void qsort(void *a, size_t n, size_t es, int (*cmp)(const void *, const void *)); "
         "void qsort_r(void *base, size_t nmemb, size_t size, int (*compar)(const void *, const void *, void *), void *thunk);\n",
         1, "declare qsort for linux/sort.h", "R5a; shim/nullmoth/bsdcompat/src/nmx_misc.c qsort"),
    # #948 (Hibernation H2.2a): a Wait ioctl in flight at the S4 uAPI drain is interrupted as Linux's freezer does it
    # (fake_signal_wake_up: TIF_SIGPENDING and a wakeup of the TASK_INTERRUPTIBLE sleep), so the wait returns
    # -ERESTARTSYS and the device suspends through xe_pm_suspend instead of the powerRelease fallback. The bit goes
    # into the thread record's td_siglist, which LinuxKPI's linux_signal_pending ORs with the process's; the glue
    # (glue/xnu/uapi/bsxe_devfs.cpp) answers ERESTART and clears the bit after the entry left the gate. The counters
    # let the clear skip the registry lock while no abort is pending: an abort counts itself busy before its
    # in-flight check, and the clear loads both counters after the gate leave (both sequentially consistent), so a
    # clear that skips comes after any abort that could still name its entry. d2 only, like the transport.
    Edit("E-S4-WAITABORT", SHIM + "bsdcompat/src/nmx_kernel.c",
         "/* ---- signals: LinuxKPI reads pending signals right after PROC_LOCK, which refreshes them from xnu ------------------ */\n",
         "#if BSXE_UAPI\n"
         "/* BigSurf E-S4-WAITABORT: #948 the S4 drain's fake signal for a Wait in flight (glue/include/bsxe_hooks.h) */\n"
         "#define NMX_ABORT_SIG sigmask(SIGINT)\n"
         "static int nmx_abort_busy;   /* abort_wait calls between their count and the end of their registry check */\n"
         "static int nmx_abort_set;    /* records whose td_siglist holds NMX_ABORT_SIG */\n"
         "void nmx_task_get(struct task_struct *ts);\n"
         "void nmx_task_wake_put(struct task_struct *ts);\n"
         "void nmx_thread_abort_wait(void *xnu_thread, unsigned long long tid, int (*still)(void *ctx), void *ctx);\n"
         "void nmx_thread_abort_clear(void);\n"
         "void nmx_thread_abort_wait(void *xnu_thread, unsigned long long tid, int (*still)(void *ctx), void *ctx)\n"
         "{\n"
         "    struct task_struct *ts = NULL;\n"
         "    __atomic_fetch_add(&nmx_abort_busy, 1, __ATOMIC_SEQ_CST);\n"
         "    lck_spin_lock(nmx_thread_lock);\n"
         "    struct nmx_thread_rec *r = nmx_thread_find((thread_t)xnu_thread, tid);\n"
         "    if (r != NULL && r->td.td_lkpi_task != NULL && still(ctx)) {\n"
         "        if ((__atomic_fetch_or(&r->td.td_siglist, NMX_ABORT_SIG, __ATOMIC_SEQ_CST) & NMX_ABORT_SIG) == 0)\n"
         "            __atomic_fetch_add(&nmx_abort_set, 1, __ATOMIC_SEQ_CST);\n"
         "        ts = r->td.td_lkpi_task;\n"
         "        nmx_task_get(ts);\n"
         "    }\n"
         "    lck_spin_unlock(nmx_thread_lock);\n"
         "    __atomic_fetch_sub(&nmx_abort_busy, 1, __ATOMIC_SEQ_CST);\n"
         "    if (ts != NULL)\n"
         "        nmx_task_wake_put(ts);\n"
         "}\n"
         "void nmx_thread_abort_clear(void)\n"
         "{\n"
         "    __atomic_thread_fence(__ATOMIC_SEQ_CST);   /* the caller's gate leave comes before these loads */\n"
         "    if (__atomic_load_n(&nmx_abort_busy, __ATOMIC_SEQ_CST) == 0 && __atomic_load_n(&nmx_abort_set, __ATOMIC_SEQ_CST) == 0)\n"
         "        return;\n"
         "    thread_t xt = current_thread();\n"
         "    lck_spin_lock(nmx_thread_lock);\n"
         "    struct nmx_thread_rec *r = nmx_thread_find(xt, thread_tid(xt));\n"
         "    if (r != NULL && (__atomic_fetch_and(&r->td.td_siglist, ~NMX_ABORT_SIG, __ATOMIC_SEQ_CST) & NMX_ABORT_SIG) != 0)\n"
         "        __atomic_fetch_sub(&nmx_abort_set, 1, __ATOMIC_SEQ_CST);\n"
         "    lck_spin_unlock(nmx_thread_lock);\n"
         "}\n"
         "#endif\n"
         "/* ---- signals: LinuxKPI reads pending signals right after PROC_LOCK, which refreshes them from xnu ------------------ */\n",
         1, "S4 drain fake signal for a Wait in flight (d2)", "#948; Linux kernel/freezer.c fake_signal_wake_up"),
    Edit("E-S4-WAITABORT-WAKE", SHIM + "override/src/linux_current.c",
         "void\nnmx_task_get(struct task_struct *ts)\n{\n\tget_task_struct(ts);\n}\n",
         "void\nnmx_task_get(struct task_struct *ts)\n{\n\tget_task_struct(ts);\n}\n"
         "#if BSXE_UAPI\n"
         "/* BigSurf E-S4-WAITABORT-WAKE: #948 wake the interruptible sleep of a task nmx_thread_abort_wait referenced */\n"
         "#include <linux/wait.h>\n"
         "void nmx_task_wake_put(struct task_struct *ts);\n"
         "void\nnmx_task_wake_put(struct task_struct *ts)\n{\n"
         "\twake_up_state(ts, TASK_INTERRUPTIBLE);\n\tput_task_struct(ts);\n}\n"
         "#endif\n",
         1, "S4 drain wakeup of the aborted Wait (d2)", "#948; Linux kernel/signal.c signal_wake_up"),
    # #880 E-NMX-OWN-NT: the pool pattern (E-NMX-OWN, nmx_own_freed) was 512 cached stores and a clflush of each of
    # the page's 64 lines, on the thread that frees: TTM does not pool write-back pages (ttm_pool_select_type), so
    # every page of a freed WB BO takes it, and ANV on this port allocates only WB BOs. One 10 MB image free read
    # 23.56 and 22.02 ms of thread CPU in run 1121n, 9 us a page. Non-temporal stores write the pattern to memory
    # and evict the lines from the cache hierarchy (Intel SDM vol. 1, 10.4.6.2), which is what the flush was for.
    Edit("E-NMX-OWN-NT", SHIM + "bsdcompat/src/nmx_page.c",
         "void pmap_invalidate_cache_range(vm_offset_t sva, vm_offset_t eva)\n{\n"
         "    for (vm_offset_t va = sva & ~(vm_offset_t)63; va < eva; va += 64)\n",
         "/* BigSurf E-NMX-OWN-NT: n qwords of v written with non-temporal stores: in memory and in no CPU cache */\n"
         "void nmx_page_fill_nt(uint64_t *p, uint64_t v, size_t n)\n{\n"
         "    for (size_t i = 0; i < n; i++)\n"
         "        __asm__ __volatile__(\"movnti %1, %0\" : \"=m\"(p[i]) : \"r\"(v));\n"
         "    __asm__ __volatile__(\"sfence\" : : : \"memory\");\n"
         "}\n\n"
         "void pmap_invalidate_cache_range(vm_offset_t sva, vm_offset_t eva)\n{\n"
         "    for (vm_offset_t va = sva & ~(vm_offset_t)63; va < eva; va += 64)\n",
         1, "the free-list pattern is written with non-temporal stores, no clflush per line", "#880; Intel SDM vol. 1, 10.4.6.2"),
    # #880 E-BO-WAIT-*: the BO calls a frame can reach, timed by cause (glue/xe/bsxe_wait.c, debug.bigsurfxe_waits).
    # A draw that chains a batch BO past ANV's pool creates, maps and binds one inside vkCmdDraw, and one such draw
    # was off the CPU 23.40 ms (run 1121n), 16.94 and 12.41 ms (1121o) with nothing in the readout to say on what.
    # Each span is one mach_absolute_time before and after: the waits (mmap_sem, the VM's reservation object in
    # the create and in each fault, a kernel fence in the fault, vm->lock, a suballocation) and the whole calls
    # (create, map, the mapping into the task, bind while vm->lock is held, a BO's pages going back, a pool chunk
    # from xnu). xe_migrate_clear calls from xe_bo_move are counted by the BO's CPU caching: after E-BO-WB-NO-CCS
    # a WB BO issues none.
    Edit("E-BO-WAIT-MMAP", SHIM + "override/src/nmx_linux_cdev.c",
         "static int nmx_munmap(struct nmx_open *o, struct nmx_drm_munmap *req);\n",
         "static int nmx_munmap(struct nmx_open *o, struct nmx_drm_munmap *req);\n"
         "/* BigSurf E-BO-WAIT-MMAP: nmx_mmap's rows of debug.bigsurfxe_waits (glue/xe/bsxe_wait.c) */\n"
         "unsigned long long bsxe_wt_now(void);\n"
         "void bsxe_wt_map(unsigned long long t0);\n"
         "void bsxe_wt_map_sem(unsigned long long t0);\n"
         "void bsxe_wt_map_user(unsigned long long t0);\n",
         1, "nmx_mmap's time by cause", "#880 draw blocked in a batch BO map"),
    Edit("E-BO-WAIT-MMAP", SHIM + "override/src/nmx_linux_cdev.c",
         "    down_write(&mm->mmap_sem);\n    int err = -filp->f_op->mmap(filp, vma);\n",
         "    const unsigned long long bsxe_wt0 = bsxe_wt_now();   /* BigSurf E-BO-WAIT-MMAP: map, map-mmap-sem */\n"
         "    down_write(&mm->mmap_sem);\n"
         "    bsxe_wt_map_sem(bsxe_wt0);\n"
         "    int err = -filp->f_op->mmap(filp, vma);\n",
         1, "nmx_mmap's time by cause", "#880 draw blocked in a batch BO map"),
    Edit("E-BO-WAIT-MMAP", SHIM + "override/src/nmx_linux_cdev.c",
         "        err = nmx_xnu_map_user(u->pages, u->npages, u->cache, writable, fixed, &u->uaddr, &u->xmap);\n",
         "        const unsigned long long bsxe_wt1 = bsxe_wt_now();   /* BigSurf E-BO-WAIT-MMAP: map-user */\n"
         "        err = nmx_xnu_map_user(u->pages, u->npages, u->cache, writable, fixed, &u->uaddr, &u->xmap);\n"
         "        bsxe_wt_map_user(bsxe_wt1);\n",
         1, "nmx_mmap's time by cause", "#880 draw blocked in a batch BO map"),
    Edit("E-BO-WAIT-MMAP", SHIM + "override/src/nmx_linux_cdev.c",
         "    req->addr = u->uaddr;\n    return 0;\n}\n\nstatic int nmx_munmap(struct nmx_open *o, struct nmx_drm_munmap *req)\n{\n",
         "    req->addr = u->uaddr;\n"
         "    bsxe_wt_map(bsxe_wt0);   /* BigSurf E-BO-WAIT-MMAP: a map that succeeded */\n"
         "    return 0;\n}\n\nstatic int nmx_munmap(struct nmx_open *o, struct nmx_drm_munmap *req)\n{\n",
         1, "nmx_mmap's time by cause", "#880 draw blocked in a batch BO map"),
    Edit("E-BO-WAIT-POOL", SHIM + "bsdcompat/src/nmx_page.c",
         "        struct backing *bk = backing_alloc(BK_CHUNK, CHUNK_PAGES, 0, 0, PAGE_SIZE);\n",
         "        const unsigned long long bsxe_wt0 = bsxe_wt_now();   /* BigSurf E-BO-WAIT-POOL: pool-grow */\n"
         "        struct backing *bk = backing_alloc(BK_CHUNK, CHUNK_PAGES, 0, 0, PAGE_SIZE);\n"
         "        bsxe_wt_pool_grow(bsxe_wt0);\n",
         1, "a pool chunk from xnu is timed", "#880 draw blocked in a batch BO map"),
    Edit("E-BO-FAULT-PT", 'vendor/linux-6.14/drivers/gpu/drm/xe/xe_pt.c',
         'struct invalidation_fence {\n'
         '\tstruct xe_gt_tlb_invalidation_fence base;\n',
         'struct invalidation_fence {\n'
         '\tstruct xe_gt_tlb_invalidation_fence base;\n'
         '\tstruct bsxe_pt_trace bsxe_trace; /* BigSurf E-BO-FAULT-PT: owned by this PT wrapper through the final fence put. */\n',
         1, 'keep PT-only storage on its owning heap wrapper', "#880 before the TLB request"),
    Edit("E-BO-FAULT-PT", 'vendor/linux-6.14/drivers/gpu/drm/xe/xe_pt.c',
         'static void invalidation_fence_cb(struct dma_fence *fence,\n',
         '/* BigSurf E-BO-FAULT-PT: the PT update drops its input fence after invoking the callback. Preserve its native\n'
         ' * clocks on the invalidation while the reference and, on callback entry, its lock are held. */\n'
         'static void bsxe_pt_parent_ready(struct invalidation_fence *ifence,\n'
         '\t\t\t\t struct dma_fence *parent, enum bsxe_pt_path path)\n'
         '{\n'
         '\tstruct bsxe_pt_trace *p = &ifence->bsxe_trace;\n'
         '\tstruct drm_sched_fence *sched;\n'
         '\tif (!bsxe_gpu_stats)\n\t\treturn;\n'
         '\tsched = to_drm_sched_fence(parent);\n'
         '\n'
         '\tp->path = path;\n'
         '\tp->context = parent->context;\n'
         '\tp->seqno = parent->seqno;\n'
         '\tif (test_bit(DMA_FENCE_FLAG_TIMESTAMP_BIT, &parent->flags))\n'
         '\t\tp->finished_ns = ktime_to_ns(READ_ONCE(parent->timestamp));\n'
         '\tif (sched && parent == &sched->finished) {\n'
         '\t\tp->sched_finished = 1;\n'
         '\t\tif (test_bit(DMA_FENCE_FLAG_TIMESTAMP_BIT, &sched->scheduled.flags))\n'
         '\t\t\tp->scheduled_ns = ktime_to_ns(READ_ONCE(sched->scheduled.timestamp));\n'
         '\t}\n'
         '}\n'
         '\n'
         'static void invalidation_fence_cb(struct dma_fence *fence,\n',
         1, 'copy parent identity before its final put', "#880 before the TLB request"),
    Edit("E-BO-FAULT-PT", 'vendor/linux-6.14/drivers/gpu/drm/xe/xe_pt.c',
         '\tif (!ifence->fence->error) {\n'
         '\t\tqueue_work(system_wq, &ifence->work);\n',
         '\tbsxe_pt_parent_ready(ifence, fence, BSXE_PT_DEFERRED); /* BigSurf E-BO-FAULT-PT: a failed parent never queues the worker. */\n'
         '\tif (!ifence->fence->error) {\n'
         '\t\tif (bsxe_gpu_stats)\n\t\t\tifence->bsxe_trace.enqueue_ns = ktime_get_ns();\n'
         '\t\tqueue_work(system_wq, &ifence->work);\n',
         1, 'date the actual handoff, leaving a failed dependency unqueued', "#880 before the TLB request"),
    Edit("E-BO-FAULT-PT", 'vendor/linux-6.14/drivers/gpu/drm/xe/xe_pt.c',
         '\ttrace_xe_gt_tlb_invalidation_fence_work_func(xe, &ifence->base);\n',
         '\tif (bsxe_gpu_stats)\n\t\tifence->bsxe_trace.work_ns = ktime_get_ns(); /* BigSurf E-BO-FAULT-PT: also reached inline for an already-complete update. */\n'
         '\ttrace_xe_gt_tlb_invalidation_fence_work_func(xe, &ifence->base);\n',
         1, 'record the worker or inline operation before it enters the range invalidation', "#880 before the TLB request"),
    Edit("E-BO-FAULT-PT", 'vendor/linux-6.14/drivers/gpu/drm/xe/xe_pt.c',
         '\txe_gt_tlb_invalidation_fence_init(gt, &ifence->base, false);\n',
         '\txe_gt_tlb_invalidation_fence_init(gt, &ifence->base, false);\n'
         '\tif (bsxe_gpu_stats)\n\t\tifence->base.bsxe_pt = &ifence->bsxe_trace; /* BigSurf E-BO-FAULT-PT: stack-based direct invalidations leave this pointer NULL. */\n',
         1, 'only a PT wrapper can expose a parent through the held TLB reference', "#880 before the TLB request"),
    Edit("E-BO-FAULT-PT", 'vendor/linux-6.14/drivers/gpu/drm/xe/xe_pt.c',
         '\tif (ret == -ENOENT) {\n'
         '\t\tdma_fence_put(ifence->fence);\t/* Usually dropped in CB */\n',
         '\tif (ret == -ENOENT) {\n'
         '\t\tbsxe_pt_parent_ready(ifence, fence, BSXE_PT_INLINE); /* BigSurf E-BO-FAULT-PT: the synchronous path has no enqueue time. */\n'
         '\t\tdma_fence_put(ifence->fence);\t/* Usually dropped in CB */\n',
         1, 'preserve the inline parent before its native put without dating a queue', "#880 before the TLB request"),
    Edit("E-BO-FAULT-OBJECT-H", 'vendor/linux-6.14/drivers/gpu/drm/xe/xe_gt_tlb_invalidation_types.h',
         '\tktime_t invalidation_time;\n',
         '\tktime_t invalidation_time;\n'
         '\t/* BigSurf E-BO-FAULT-OBJECT-H: fini clears gt before signalling CPU waiters. */\n'
         '\tu8 bsxe_origin_gt;\n'
         '\tktime_t bsxe_request_time;\n'
         '\tstruct bsxe_pt_trace *bsxe_pt;\n',
         1, 'keep the GT identity for an observer holding the completed fence', "#880 ordinary TTM fault fence object"),
    Edit("E-BO-FAULT-OBJECT", 'vendor/linux-6.14/drivers/gpu/drm/xe/xe_gt_tlb_invalidation.c',
         '/**\n'
         ' * xe_gt_tlb_invalidation_fence_init - Initialize TLB invalidation fence\n',
         '/* BigSurf E-BO-FAULT-OBJECT: the iterator retains the fence, while TLB completion has already released its GT. */\n'
         'int bsxe_fault_tlb_object(struct dma_fence *base, bool completed, unsigned int *seqno, unsigned long long *request_ns, unsigned long long *pending_ns, struct bsxe_pt_trace *pt)\n'
         '{\n'
         '\tconst struct xe_gt_tlb_invalidation_fence *fence;\n'
         '\n'
         '\t*seqno = 0;\n'
         '\t*request_ns = 0;\n'
         '\t*pending_ns = 0;\n'
         '\t*pt = (struct bsxe_pt_trace){};\n'
         '\tif (base->ops != &invalidation_fence_ops)\n'
         '\t\treturn -1;\n'
         '\tfence = container_of(base, struct xe_gt_tlb_invalidation_fence, base);\n'
         '\t/* An interrupted waiter may run before the CT worker has written the send data. */\n'
         '\tif (!completed)\n'
         '\t\treturn fence->bsxe_origin_gt;\n'
         '\t*seqno = READ_ONCE(fence->seqno);\n'
         '\t*request_ns = ktime_to_ns(READ_ONCE(fence->bsxe_request_time));\n'
         '\t*pending_ns = ktime_to_ns(READ_ONCE(fence->invalidation_time));\n'
         '\tif (fence->bsxe_pt)\n'
         '\t\t*pt = *fence->bsxe_pt;\n'
         '\treturn fence->bsxe_origin_gt;\n'
         '}\n'
         '\n'
         '/**\n'
         ' * xe_gt_tlb_invalidation_fence_init - Initialize TLB invalidation fence\n',
         1, 'read the native pending-list timestamp and the immutable GT of this actual fence', "#880 ordinary TTM fault fence object"),
    Edit("E-BO-FAULT-OBJECT", 'vendor/linux-6.14/drivers/gpu/drm/xe/xe_gt_tlb_invalidation.c',
         '\tspin_lock_irq(&gt->tlb_invalidation.lock);\n'
         '\tdma_fence_init(&fence->base, &invalidation_fence_ops,\n',
         '\t/* BigSurf E-BO-FAULT-OBJECT: a fast acknowledgement or failed send never entered the pending list. */\n'
         '\tfence->invalidation_time = 0;\n'
         '\tfence->bsxe_request_time = 0;\n'
         '\tfence->bsxe_pt = NULL;\n'
         '\tfence->seqno = 0;\n'
         '\tfence->bsxe_origin_gt = gt->info.id;\n'
         '\tspin_lock_irq(&gt->tlb_invalidation.lock);\n'
         '\tdma_fence_init(&fence->base, &invalidation_fence_ops,\n',
         1, 'initialize each fence, including reused heap and stack objects', "#880 ordinary TTM fault fence object"),
    Edit("E-BO-FAULT-OBJECT", "vendor/linux-6.14/drivers/gpu/drm/xe/xe_gt_tlb_invalidation.c",
         '\tmutex_lock(&guc->ct.lock);\n'
         '\tseqno = gt->tlb_invalidation.seqno;\n',
         '\t/* BigSurf E-BO-FAULT-OBJECT: separate preceding page-table work from CT lock and transport backpressure. */\n'
         '\tif (bsxe_gpu_stats)\n\t\tWRITE_ONCE(fence->bsxe_request_time, ktime_get());\n'
         '\tmutex_lock(&guc->ct.lock);\n'
         '\tseqno = gt->tlb_invalidation.seqno;\n',
         1, "timestamp this fence before the transmit lock and CT space waits", "#880 ordinary TTM fault fence object"),
    Edit("E-BO-WAIT-ORIGIN-H", 'vendor/drm-kmod/linuxkpi/bsd/include/linux/dma-resv.h',
         'struct dma_resv {\n',
         '/* BigSurf E-BO-WAIT-ORIGIN-H: last kernel-fence publication on this reservation */\n'
         'struct dma_resv {\n'
         '\t/* Protected by the reservation lock. Identity must match the fence actually waited. */\n'
         '\tu64 bsxe_kernel_context, bsxe_kernel_seqno;\n'
         '\tlong bsxe_kernel_site;\n',
         1, 'last kernel-fence publication on this reservation', "#880 ordinary TTM fault fence origin"),
    Edit("E-BO-WAIT-ORIGIN-H", 'vendor/drm-kmod/linuxkpi/bsd/include/linux/dma-resv.h',
         'long dma_resv_wait_timeout(struct dma_resv *obj, enum dma_resv_usage usage,\n',
         '/* BigSurf E-BO-WAIT-ORIGIN-H: optional provenance for a lock-held TTM fault */\n'
         '/* A PT invalidation owns these values past completion of its input fence. All times\n'
         ' * are monotonic nanoseconds. An absent timestamp stays zero. */\n'
         'extern int bsxe_gpu_stats;\n'
         'enum bsxe_pt_path { BSXE_PT_NONE, BSXE_PT_DEFERRED, BSXE_PT_INLINE };\n'
         '\n'
         'struct bsxe_pt_trace {\n'
         '\tunsigned int path, sched_finished;\n'
         '\tunsigned long long context, seqno;\n'
         '\tunsigned long long scheduled_ns, finished_ns, enqueue_ns, work_ns;\n'
         '};\n'
         '\n'
         'struct bsxe_fault_fence {\n'
         '\tstruct bsxe_pt_trace pt;\n'
         '\tunsigned long long calls, longest_ticks, context, seqno;\n'
         '\tlong site;\n'
         '\tlong ops_offset;\n'
         '\tint tlb_gt, status;\n\tunsigned int tlb_seqno;\n'
         '\tunsigned long long wait_start, request_ns, pending_ns, signal_ns;\n'
         '};\n'
         'int bsxe_fault_tlb_object(struct dma_fence *base, bool completed, unsigned int *seqno, unsigned long long *request_ns, unsigned long long *pending_ns, struct bsxe_pt_trace *pt);\n'
         'long bsxe_dma_resv_wait(struct dma_resv *obj, enum dma_resv_usage usage,\n'
         '\t\t\tbool intr, unsigned long timeout, struct bsxe_fault_fence *fault);\n'
         'long dma_resv_wait_timeout(struct dma_resv *obj, enum dma_resv_usage usage,\n',
         1, 'optional provenance for a lock-held TTM fault', "#880 ordinary TTM fault fence origin"),
    Edit("E-BO-WAIT-ORIGIN-RESV", 'vendor/drm-kmod/drivers/dma-buf/dma-resv.c',
         '\tww_mutex_init(&obj->lock, &reservation_ww_class);\n',
         '/* BigSurf E-BO-WAIT-ORIGIN-RESV: clear stale publication on reservation reuse */\n'
         '\tobj->bsxe_kernel_context = obj->bsxe_kernel_seqno = 0;\n'
         '\tobj->bsxe_kernel_site = 0;\n'
         '\tww_mutex_init(&obj->lock, &reservation_ww_class);\n',
         1, 'clear stale publication on reservation reuse', "#880 ordinary TTM fault fence origin"),
    Edit("E-BO-WAIT-ORIGIN-RESV", 'vendor/drm-kmod/drivers/dma-buf/dma-resv.c',
         '\tdma_resv_assert_held(obj);\n'
         '\n'
         '\t/* Drivers should not add containers here, instead add each fence\n',
         '/* BigSurf E-BO-WAIT-ORIGIN-RESV: retain the exact kernel-reservation publication site */\n'
         '\tdma_resv_assert_held(obj);\n'
         '\tif (bsxe_gpu_stats && usage == DMA_RESV_USAGE_KERNEL) {\n'
         '\t\tobj->bsxe_kernel_context = fence->context;\n'
         '\t\tobj->bsxe_kernel_seqno = fence->seqno;\n'
         '\t\t/* The release image resolves this relative call site without exposing kernel addresses. */\n'
         '\t\tobj->bsxe_kernel_site = (long)__builtin_return_address(0) - (long)&dma_resv_add_fence;\n'
         '\t}\n'
         '\n'
         '\t/* Drivers should not add containers here, instead add each fence\n',
         1, 'retain the exact kernel-reservation publication site', "#880 ordinary TTM fault fence origin"),
    Edit("E-BO-WAIT-ORIGIN-RESV", 'vendor/drm-kmod/drivers/dma-buf/dma-resv.c',
         'long dma_resv_wait_timeout(struct dma_resv *obj, enum dma_resv_usage usage,\n'
         '\t\t\t   bool intr, unsigned long timeout)\n',
         '/* BigSurf E-BO-WAIT-ORIGIN-RESV: use the original iterator, return path and timeout for optional timing */\n'
         'unsigned long long bsxe_wt_now(void);\n'
         'long bsxe_dma_resv_wait(struct dma_resv *obj, enum dma_resv_usage usage,\n'
         '\t\t\tbool intr, unsigned long timeout, struct bsxe_fault_fence *fault)\n',
         1, 'use the original iterator, return path and timeout for optional timing', "#880 ordinary TTM fault fence origin"),
    Edit("E-BO-WAIT-ORIGIN-RESV", 'vendor/drm-kmod/drivers/dma-buf/dma-resv.c',
         '\t\tret = dma_fence_wait_timeout(fence, intr, ret);\n',
         '/* BigSurf E-BO-WAIT-ORIGIN-RESV: identify the longest actual fence in this fault, preserving unmatched origins */\n'
         '\t\tunsigned long long start = fault ? bsxe_wt_now() : 0;\n'
         '\t\tret = dma_fence_wait_timeout(fence, intr, ret);\n'
         '\t\tif (fault) {\n'
         '\t\t\tunsigned long long elapsed = bsxe_wt_now() - start;\n'
         '\t\t\tfault->calls++;\n'
         '\t\t\tif (elapsed >= fault->longest_ticks) {\n'
         '\t\t\t\tfault->longest_ticks = elapsed;\n'
         '\t\t\t\t/* The actual fence survives copy, replacement and later publications in this VM. Both ops tables are in the same kext data section. */\n'
         '\t\t\t\tfault->ops_offset = (long)fence->ops - (long)&dma_fence_array_ops;\n'
         '\t\t\t\tfault->wait_start = start;\n'
         '\t\t\t\tfault->tlb_gt = bsxe_fault_tlb_object(fence, ret > 0, &fault->tlb_seqno, &fault->request_ns, &fault->pending_ns, &fault->pt);\n'
         '\t\t\t\tfault->status = ret > 0 ? READ_ONCE(fence->error) : (ret < 0 ? ret : -ETIMEDOUT);\n'
         '\t\t\t\tfault->signal_ns = ret > 0 && test_bit(DMA_FENCE_FLAG_TIMESTAMP_BIT, &fence->flags) ?\n'
         '\t\t\t\t\tktime_to_ns(READ_ONCE(fence->timestamp)) : 0;\n'
         '\t\t\t\tfault->context = fence->context;\n'
         '\t\t\t\tfault->seqno = fence->seqno;\n'
         '\t\t\t\tfault->site = fence->context == obj->bsxe_kernel_context &&\n'
         '\t\t\t\t\tfence->seqno == obj->bsxe_kernel_seqno ? obj->bsxe_kernel_site : 0;\n'
         '\t\t\t}\n'
         '\t\t}\n',
         1, 'identify the longest actual fence in this fault, preserving unmatched origins', "#880 ordinary TTM fault fence origin"),
    Edit("E-BO-WAIT-ORIGIN-RESV", 'vendor/drm-kmod/drivers/dma-buf/dma-resv.c',
         'EXPORT_SYMBOL_GPL(dma_resv_wait_timeout);\n',
         '/* BigSurf E-BO-WAIT-ORIGIN-RESV: other reservation callers retain their original ABI and generic wait */\n'
         'long dma_resv_wait_timeout(struct dma_resv *obj, enum dma_resv_usage usage, \n'
         '\t\t\t   bool intr, unsigned long timeout)\n'
         '{\n'
         '\treturn bsxe_dma_resv_wait(obj, usage, intr, timeout, NULL);\n'
         '}\n'
         'EXPORT_SYMBOL_GPL(dma_resv_wait_timeout);\n',
         1, 'other reservation callers retain their original ABI and generic wait', "#880 ordinary TTM fault fence origin"),
    Edit("E-BO-WAIT-ORIGIN-RESV", "vendor/drm-kmod/drivers/dma-buf/dma-resv.c",
         '\t\tdma_resv_list_set(list, i, dma_fence_get(replacement), usage);\n',
         '/* BigSurf E-BO-WAIT-ORIGIN-RESV: this route replaces an earlier publication. */\n\t\tobj->bsxe_kernel_site = 0;\n\t\tdma_resv_list_set(list, i, dma_fence_get(replacement), usage);\n',
         1, "avoid stale provenance after replacement", "#880 fault fence origin"),
    Edit("E-BO-WAIT-ORIGIN-RESV", "vendor/drm-kmod/drivers/dma-buf/dma-resv.c",
         '\tlist = rcu_replace_pointer(dst->fences, list, dma_resv_held(dst));\n',
         '/* BigSurf E-BO-WAIT-ORIGIN-RESV: this route replaces an earlier publication. */\n\tdst->bsxe_kernel_site = 0;\n\tlist = rcu_replace_pointer(dst->fences, list, dma_resv_held(dst));\n',
         1, "avoid stale provenance after replacement", "#880 fault fence origin"),
    Edit("E-BO-WAIT-ORIGIN-XE", 'vendor/linux-6.14/drivers/gpu/drm/xe/xe_bo.c',
         'bool xe_bo_is_xe_bo(struct ttm_buffer_object *bo)\n',
         '/* BigSurf E-BO-WAIT-ORIGIN-XE: publish the mapped Xe BO cache mode while TTM holds its reservation */\n'
         'int bsxe_wt_cpu_caching(struct ttm_buffer_object *bo)\n'
         '{\n'
         '\treturn xe_bo_is_xe_bo(bo) ? ttm_to_xe_bo(bo)->cpu_caching : -1;\n'
         '}\n'
         '\n'
         'bool xe_bo_is_xe_bo(struct ttm_buffer_object *bo)\n',
         1, 'publish the mapped Xe BO cache mode while TTM holds its reservation', "#880 ordinary TTM fault fence origin"),
    Edit("E-BO-WAIT-FAULT", DRM + "ttm/ttm_bo_vm.c",
         "static vm_fault_t ttm_bo_vm_fault_idle(struct ttm_buffer_object *bo,\n",
         "/* BigSurf E-BO-WAIT-FAULT: the map-kernel-fence row of debug.bigsurfxe_waits (glue/xe/bsxe_wait.c) */\n"
         "unsigned long long bsxe_wt_now(void);\n"
         "int bsxe_wt_cpu_caching(struct ttm_buffer_object *bo);\n"
         "void bsxe_wt_map_kfence(unsigned long long t0, const struct bsxe_fault_fence *f, unsigned long long bytes,\n"
         "                        int caching, int shared, int mem_type);\n\n"
         "static vm_fault_t ttm_bo_vm_fault_idle(struct ttm_buffer_object *bo,\n",
         1, "a fault's wait on a kernel fence is timed", "#880 draw blocked in a batch BO map"),
    Edit("E-BO-WAIT-FAULT", DRM + "ttm/ttm_bo_vm.c",
         "\terr = dma_resv_wait_timeout(bo->base.resv, DMA_RESV_USAGE_KERNEL, true,\n"
         "\t\t\t\t    MAX_SCHEDULE_TIMEOUT);\n\tif (unlikely(err < 0)) {\n",
         "\tif (bsxe_gpu_stats) { /* BigSurf E-BO-WAIT-FAULT: the reservation stays locked while the fault reads its provenance. */\n"
         "\t\tstruct bsxe_fault_fence origin = {};\n"
         "\t\tconst unsigned long long bsxe_wt0 = bsxe_wt_now();\n"
         "\t\terr = bsxe_dma_resv_wait(bo->base.resv, DMA_RESV_USAGE_KERNEL, true, MAX_SCHEDULE_TIMEOUT, &origin);\n"
         "\t\tbsxe_wt_map_kfence(bsxe_wt0, &origin, bo->base.size, bsxe_wt_cpu_caching(bo),\n"
         "\t\t\tbo->base.resv != &bo->base._resv, bo->resource ? (int)bo->resource->mem_type : -1);\n"
         "\t} else {\n"
         "\t\terr = dma_resv_wait_timeout(bo->base.resv, DMA_RESV_USAGE_KERNEL, true, MAX_SCHEDULE_TIMEOUT);\n"
         "\t}\n\tif (unlikely(err < 0)) {\n",
         1, "a fault's wait on a kernel fence is timed", "#880 draw blocked in a batch BO map"),
    Edit("E-BO-WAIT-BO", XE + "xe_bo.c",
         "\txe_tt_unmap_sg(tt);\n\n\treturn ttm_pool_free(&ttm_dev->pool, tt);\n}\n",
         "\t{ /* BigSurf E-BO-WAIT-BO: free-pages and the pages it gave back */\n"
         "\t\tconst unsigned long long bsxe_wt0 = bsxe_wt_now();\n\n"
         "\t\txe_tt_unmap_sg(tt);\n"
         "\t\tttm_pool_free(&ttm_dev->pool, tt);\n"
         "\t\tbsxe_wt_freed(tt->num_pages);\n"
         "\t\tbsxe_wt_add(BSXE_WT_FREE_PAGES, bsxe_wt0);\n"
         "\t}\n}\n",
         1, "a BO's pages going back are timed", "#880; a 10 MB image free read 23 ms of thread CPU"),
    Edit("E-BO-WAIT-BO", XE + "xe_bo.c",
         "\t\t\tfence = xe_migrate_clear(migrate, bo, new_mem, flags);\n",
         "\t\t\tbsxe_wt_clear(bo->cpu_caching == DRM_XE_GEM_CPU_CACHING_WB); /* BigSurf E-BO-WAIT-BO: clears by caching */\n"
         "\t\t\tfence = xe_migrate_clear(migrate, bo, new_mem, flags);\n",
         1, "migrate clears are counted by the BO's caching", "#880; E-BO-WB-NO-CCS's reading"),
    Edit("E-BO-WAIT-BO", XE + "xe_bo.c",
         "\tret = ttm_bo_vm_reserve(tbo, vmf);\n\tif (ret)\n",
         "\t{ /* BigSurf E-BO-WAIT-BO: map-resv, the fault's lock of the reservation object */\n"
         "\t\tconst unsigned long long bsxe_wt0 = bsxe_wt_now();\n\n"
         "\t\tret = ttm_bo_vm_reserve(tbo, vmf);\n"
         "\t\tbsxe_wt_add(BSXE_WT_MAP_RESV, bsxe_wt0);\n"
         "\t}\n\tif (ret)\n",
         1, "a fault's reservation lock is timed", "#880 draw blocked in a batch BO map"),
    Edit("E-BO-WAIT-BO", XE + "xe_bo.c",
         "\tif (args->vm_id) {\n\t\tvm = xe_vm_lookup(xef, args->vm_id);\n\t\tif (XE_IOCTL_DBG(xe, !vm))\n"
         "\t\t\treturn -ENOENT;\n\t\terr = xe_vm_lock(vm, true);\n\t\tif (err)\n\t\t\tgoto out_vm;\n\t}\n",
         "\tconst unsigned long long bsxe_wt0 = bsxe_wt_now(); /* BigSurf E-BO-WAIT-BO: create, create-vm-resv */\n\n"
         "\tif (args->vm_id) {\n\t\tvm = xe_vm_lookup(xef, args->vm_id);\n\t\tif (XE_IOCTL_DBG(xe, !vm))\n"
         "\t\t\treturn -ENOENT;\n\t\terr = xe_vm_lock(vm, true);\n\t\tbsxe_wt_add(BSXE_WT_CREATE_RESV, bsxe_wt0);\n"
         "\t\tif (err)\n\t\t\tgoto out_vm;\n\t}\n",
         1, "a BO create and its VM lock are timed", "#880 draw blocked in a batch BO create"),
    Edit("E-BO-WAIT-BO", XE + "xe_bo.c",
         "out_vm:\n\tif (vm)\n\t\txe_vm_put(vm);\n\n\treturn err;\n}\n\nint xe_gem_mmap_offset_ioctl(",
         "out_vm:\n\tif (vm)\n\t\txe_vm_put(vm);\n\n"
         "\tbsxe_wt_add(BSXE_WT_CREATE, bsxe_wt0); /* BigSurf E-BO-WAIT-BO: the whole call */\n"
         "\treturn err;\n}\n\nint xe_gem_mmap_offset_ioctl(",
         1, "a BO create and its VM lock are timed", "#880 draw blocked in a batch BO create"),
    Edit("E-BO-WAIT-BIND", XE + "xe_vm.c",
         "\terr = down_write_killable(&vm->lock);\n\tif (err)\n\t\tgoto put_vm;\n",
         "\tunsigned long long bsxe_wt0 = bsxe_wt_now(); /* BigSurf E-BO-WAIT-BIND: bind-vm-lock, then bind while it is held */\n\n"
         "\terr = down_write_killable(&vm->lock);\n"
         "\tbsxe_wt_add(BSXE_WT_BIND_VMLOCK, bsxe_wt0);\n"
         "\t/* The PID-scoped import capture uses the same start, independently of BO profiling. */\n"
         "\tbsxe_wt0 = bsxe_gpu_stats ? bsxe_wt_now() : bsxe_stall_userptr_tick();\n"
         "\tif (err)\n\t\tgoto put_vm;\n",
         1, "a bind's wait for vm->lock and its time under it are timed", "#880 draw blocked in a batch BO bind"),
    Edit("E-BO-WAIT-BIND", XE + "xe_vm.c",
         "release_vm_lock:\n\tup_write(&vm->lock);\nput_vm:\n",
         "release_vm_lock:\n\tup_write(&vm->lock);\n"
         "\tbsxe_wt_add(BSXE_WT_BIND, bsxe_wt0); /* BigSurf E-BO-WAIT-BIND: the whole call */\nput_vm:\n",
         1, "a bind's wait for vm->lock and its time under it are timed", "#880 draw blocked in a batch BO bind"),
    Edit("E-BO-WAIT-SA", XE + "xe_sa.c",
         "\treturn drm_suballoc_new(&sa_manager->base, size, GFP_KERNEL, true, 0);\n}\n",
         "\t{ /* BigSurf E-BO-WAIT-SA: kernel-sa, which sleeps when the ring has no free span */\n"
         "\t\tconst unsigned long long bsxe_wt0 = bsxe_wt_now();\n"
         "\t\tstruct drm_suballoc *bsxe_sa = drm_suballoc_new(&sa_manager->base, size, GFP_KERNEL, true, 0);\n\n"
         "\t\tbsxe_wt_add(BSXE_WT_SA, bsxe_wt0);\n"
         "\t\treturn bsxe_sa;\n"
         "\t}\n}\n",
         1, "a kernel batch's suballocation is timed", "#880 draw blocked in a batch BO bind"),
    Edit("E-BO-WAIT-PTSA", XE + "xe_migrate.c",
         "\t\t\tsa_bo = drm_suballoc_new(&m->vm_update_sa, num_units,\n\t\t\t\t\t\t GFP_KERNEL, true, 0);\n",
         "\t\t\t{ /* BigSurf E-BO-WAIT-PTSA: kernel-sa, a bind job's page-table slots */\n"
         "\t\t\t\tconst unsigned long long bsxe_wt0 = bsxe_wt_now();\n\n"
         "\t\t\t\tsa_bo = drm_suballoc_new(&m->vm_update_sa, num_units,\n\t\t\t\t\t\t\t GFP_KERNEL, true, 0);\n"
         "\t\t\t\tbsxe_wt_add(BSXE_WT_SA, bsxe_wt0);\n"
         "\t\t\t}\n",
         1, "a bind job's page-table slot suballocation is timed", "#880 draw blocked in a batch BO bind"),
    # The XNU descriptor returns contiguous byte lengths. Walk each run once on the prepared descriptor.
    Edit("E-NMX-USERPTR-RUNS", SHIM + "xnu/nmx_mm.cpp",
         "#include \"nmx_xnu.h\"\n",
         "#include \"nmx_xnu.h\"\n"
         "#include \"../../../glue/include/bsxe_stall.h\" /* BigSurf E-NMX-USERPTR-RUNS: userptr stalls */\n",
         1, "declare the userptr stage counters", "#1031"),
    Edit("E-NMX-USERPTR-RUNS", SHIM + "xnu/nmx_mm.cpp",
         "    for (size_t i = 0; err == 0 && i < npages; i++) {\n"
         "        IOByteCount len = 0;\n"
         "        addr64_t pa = md->getPhysicalSegment(i * PAGE_SIZE, &len, kIOMemoryMapperNone);\n"
         "        if (pa == 0) {\n"
         "            md->complete();\n"
         "            err = EFAULT;\n"
         "        }\n"
         "        phys[i] = pa;\n"
         "    }\n",
         "    if (err == 0) { /* BigSurf E-NMX-USERPTR-RUNS: walk physical runs */\n"
         "        const uint64_t walk_start = bsxe_stall_import_start();\n"
         "        size_t runs = 0;\n"
         "        for (size_t i = 0; i < npages;) {\n"
         "            IOByteCount len = 0;\n"
         "            const addr64_t pa = md->getPhysicalSegment(i * PAGE_SIZE, &len, kIOMemoryMapperNone);\n"
         "            ++runs;\n"
         "            const size_t pages = len / PAGE_SIZE;\n"
         "            if (pa == 0 || (pa & PAGE_MASK) != 0 || pages == 0) {\n"
         "                md->complete();\n"
         "                err = EFAULT;\n"
         "                break;\n"
         "            }\n"
         "            // XNU reports a physically contiguous byte range from this offset. Keep only full pages in our range.\n"
         "            const size_t count = pages < npages - i ? pages : npages - i;\n"
         "            for (size_t j = 0; j < count; ++j)\n"
         "                phys[i++] = pa + j * PAGE_SIZE;\n"
         "        }\n"
         "        if (walk_start)\n            bsxe_stall_note(BSXE_STALL_USERPTR_WALK, walk_start, bsxe_stall_now(), runs, 0, 0, nullptr);\n"
         "    }\n",
         1, "walk physical descriptor segments and time the walk", "#1031"),
    Edit("E-NMX-USERPTR-STATS", SHIM + "bsdcompat/src/nmx_page.c",
         "#include <vm/pmap.h>\n",
         "#include <vm/pmap.h>\n"
         "#include \"../../../../glue/include/bsxe_stall.h\" /* BigSurf E-NMX-USERPTR-STATS: userptr stalls */\n",
         1, "declare the userptr stage counters", "#1031"),

    # #1031: userptr records have live PFN owners, with storage allocated before publication.
    Edit("E-NMX-FICTITIOUS", SHIM + "bsdcompat/src/nmx_page.c",
         "#define REG_BUCKETS 65536                  /* page registry hash: page frame number -> struct vm_page */\n",
         "/* BigSurf E-NMX-FICTITIOUS: limit chain length around 700k live records; 2 MiB of bucket heads. */\n"
         "#define REG_BUCKET_BITS 18\n"
         "#define REG_BUCKETS (1u << REG_BUCKET_BITS)\n",
         1, "size the live PFN registry for the observed working set", "#1031"),
    Edit("E-NMX-FICTITIOUS", SHIM + "bsdcompat/src/nmx_page.c",
         "/* registers every page of a new backing; the registry entries are allocated before taking the spin lock */\n",
         "/* BigSurf E-NMX-FICTITIOUS: bounded batches keep the registry spin hold short.\n"
         " * Each allocation carries its registry entries and is freed when its last\n"
         " * record leaves the registry. A single old PFN can keep at most one batch. */\n"
         "#define FICTITIOUS_BATCH 16\n"
         "#define NMX_OWN_HELD 0x4u                  /* released by its owner, kept until unmapped and acknowledged */\n"
         "#define NMX_OWN_LOOKUP 0x20u               /* borrowed pfn_to_page/virt_to_page pointer, valid until unload */\n"
         "\n"
         "static struct backing *fictitious_alloc(size_t npages)\n"
         "{\n"
         "    struct backing *bk = malloc(sizeof(*bk) + npages * (sizeof(bk->pages[0]) + sizeof(struct reg_entry)),\n"
         "                                M_NMXPAGE, M_WAITOK);\n"
         "    if (bk != NULL) {\n"
         "        bk->kind = BK_FICTITIOUS;\n"
         "        bk->npages = npages;\n"
         "        bk->live = 0;\n"
         "        /* This private batch has no PFN yet. Initialize its records before a stripe lock disables interrupts. */\n"
         "        for (size_t i = 0; i < npages; i++)\n"
         "            page_record_init(&bk->pages[i], bk, 0, NULL);\n"
         "    }\n"
         "    return bk;\n"
         "}\n"
         "\n"
         "static vm_page_t fictitious_insert_locked(struct backing *bk, size_t i, vm_paddr_t pfn)\n"
         "{\n"
         "    vm_page_t m = &bk->pages[i];\n"
         "    m->phys_addr = pfn << PAGE_SHIFT;\n"
         "    m->flags = PG_FICTITIOUS;\n"
         "    reg_insert_locked(m);\n"
         "    /* atomic: a batch's records can lie in different stripes, each retired under its own lock */\n"
         "    __atomic_add_fetch(&bk->live, 1, __ATOMIC_RELAXED);\n"
         "    return m;\n"
         "}\n"
         "\n"
         "static void fictitious_retire_locked(vm_page_t m, struct backing **retired)\n"
         "{\n"
         "    struct backing *bk = m->nmx_alloc;\n"
         "    if (bk == NULL || bk->kind != BK_FICTITIOUS || __atomic_load_n(&m->ref_count, __ATOMIC_RELAXED) != 0 ||\n"
         "        m->nmx_ext_refs != 0 || m->nmx_gpu_refs != 0 ||\n"
         "        (m->nmx_own_flags & (NMX_OWN_HELD | NMX_OWN_LOOKUP)) != 0)\n"
         "        return;\n"
         "    reg_remove_locked(m);\n"
         "    if (__atomic_sub_fetch(&bk->live, 1, __ATOMIC_ACQ_REL) == 0) {\n"
         "        bk->next = *retired;\n"
         "        *retired = bk;\n"
         "    }\n"
         "}\n"
         "\n"
         "static void fictitious_free_list(struct backing *bk)\n"
         "{\n"
         "    while (bk != NULL) {\n"
         "        struct backing *next = bk->next;\n"
         "        free(bk, M_NMXPAGE);\n"
         "        bk = next;\n"
         "    }\n"
         "}\n"
         "\n"
         "/* registers every page of a new backing; the registry entries are allocated before taking the spin lock */\n",
         1, "bounded fictitious record storage", "#1031"),
    Cut("E-NMX-FICTITIOUS", SHIM + "bsdcompat/src/nmx_page.c",
         "/*\n"
         " * drops one wiring; true when it was the last",
         "void vm_page_unwire(vm_page_t m, uint8_t queue)\n",
         "/* BigSurf E-NMX-FICTITIOUS: a user range has one XNU wiring and one\n"
         " * allocation for all of its pin entries. The PFN registry shares a record\n"
         " * across overlapping wirings. A page put can consume any of its pin entries:\n"
         " * every remaining entry belongs to a descriptor that still wires that PFN.\n"
         " * Keep the last entry until any extra get_page references are also gone.\n"
         " */\n"
         "struct user_pin;\n"
         "struct pin_ref {\n"
         "    struct user_pin *pin;\n"
         "    struct pin_ref *next;\n"
         "    vm_page_t m;                          /* set only when held for GPU invalidation */\n"
         "};\n"
         "struct user_pin {\n"
         "    void *handle;\n"
         "    volatile u_int remaining;\n"
         "    struct pin_ref refs[];\n"
         "};\n"
         "\n"
         "static struct pin_ref *own_held;          /* under pg_lock; a page joins it under its stripe lock too */\n"
         "static int own_should_hold(vm_page_t m, uint64_t kind, void *caller);\n"
         "static bool own_hold_locked(struct pin_ref *h);\n"
         "void bsxe_own_held_kick(void);\n"
         "\n"
         "static void pin_put_count(struct user_pin *pin, u_int count)\n"
         "{\n"
         "    if (__atomic_sub_fetch(&pin->remaining, count, __ATOMIC_SEQ_CST) == 0) {\n"
         "        nmx_xnu_user_unwire(pin->handle);\n"
         "        free(pin, M_NMXPAGE);\n"
         "    }\n"
         "}\n"
         "\n"
         "static void pin_put(struct user_pin *pin)\n"
         "{\n"
         "    pin_put_count(pin, 1);\n"
         "}\n"
         "\n"
         "int nmx_user_pages_pin(void *mm, uintptr_t start, int npages, int write, vm_page_t *pages)\n"
         "{\n"
         "    if (npages <= 0)\n"
         "        return 0;\n"
         "    uint64_t *phys = malloc(sizeof(*phys) * (size_t)npages, M_NMXPAGE, M_WAITOK);\n"
         "    struct user_pin *pin = malloc(sizeof(*pin) + sizeof(pin->refs[0]) * (size_t)npages, M_NMXPAGE, M_WAITOK);\n"
         "    int err = ENOMEM;\n"
         "    if (phys == NULL || pin == NULL)\n"
         "        goto fail;\n"
         "    err = nmx_xnu_user_wire(mm, start, (size_t)npages, write, phys, &pin->handle);\n"
         "    if (err != 0)\n"
         "        goto fail;\n"
         "\n"
         "    const uint64_t registry_start = bsxe_stall_import_start();\n"
         "    uint64_t reserve_ticks = 0;\n"
         "    size_t new_records = 0;\n"
         "    /* pages[0, i) are published; in the batch [i, end), bit j of todo is page i + j, not yet published */\n"
         "    int i = 0, end = 0;\n"
         "    u_int todo = 0;\n"
         "    struct backing *bk = NULL;\n"
         "    size_t used = 0;\n"
         "    /* Unpublished slots keep this descriptor alive even if another import drops a published pin. */\n"
         "    pin->remaining = (u_int)npages;\n"
         "    while (i < npages) {\n"
         "        const int left = npages - i;\n"
         "        end = i + (left < FICTITIOUS_BATCH ? left : FICTITIOUS_BATCH);\n"
         "        todo = (1u << (end - i)) - 1;\n"
         "        bk = NULL;\n"
         "        used = 0;\n"
         "        /* one stripe hold per stripe the batch's pages are in, the first unpublished page's stripe first */\n"
         "        while (todo != 0) {\n"
         "            const unsigned s = reg_lock(phys[i + __builtin_ctz(todo)] >> PAGE_SHIFT);\n"
         "            int miss = -1;\n"
         "            for (u_int rest = todo; rest != 0; rest &= rest - 1) {\n"
         "                const int j = i + __builtin_ctz(rest);\n"
         "                vm_paddr_t pfn = phys[j] >> PAGE_SHIFT;\n"
         "                if (reg_stripe(pfn) != s)\n"
         "                    continue;\n"
         "                vm_page_t m = reg_find_locked(pfn);\n"
         "                if (m == NULL && (bk == NULL || (pfn < reg_bound && reg_leaf(pfn) == NULL))) {\n"
         "                    miss = j;\n"
         "                    break;\n"
         "                }\n"
         "                if (m == NULL) {\n"
         "                    m = fictitious_insert_locked(bk, used++, pfn);\n"
         "                    /* the stripe lock still excludes every registry reader from the newly published PFN. */\n"
         "                    m->ref_count = 1;\n"
         "                } else {\n"
         "                    vm_page_wire(m);\n"
         "                }\n"
         "                struct pin_ref *r = &pin->refs[j];\n"
         "                r->pin = pin;\n"
         "                r->next = m->nmx_pins;\n"
         "                __atomic_store_n(&m->nmx_pins, r, __ATOMIC_RELEASE);\n"
         "                pages[j] = m;\n"
         "                todo &= ~(1u << (j - i));\n"
         "            }\n"
         "            reg_unlock(s);\n"
         "            if (miss < 0)\n"
         "                continue;\n"
         "            /* The published pages already own real pin references. Retry the missed PFN after allocation; the\n"
         "             * batch's records serve every later miss in it (at most the pages still unpublished). */\n"
         "            const uint64_t reserve_start = registry_start ? bsxe_stall_now() : 0;\n"
         "            if (bk == NULL)\n"
         "                bk = fictitious_alloc((size_t)__builtin_popcount(todo));\n"
         "            int leaf_err = bk != NULL ? reg_leaf_ensure(phys[miss] >> PAGE_SHIFT) : ENOMEM;\n"
         "            if (reserve_start)\n"
         "                reserve_ticks += bsxe_stall_now() - reserve_start;\n"
         "            if (leaf_err != 0)\n"
         "                goto unwind;\n"
         "        }\n"
         "        i = end;\n"
         "        new_records += used;\n"
         "        if (bk != NULL && used == 0)\n"
         "            free(bk, M_NMXPAGE);\n"
         "    }\n"
         "    if (registry_start)\n"
         "        bsxe_stall_userptr_registry(registry_start, reserve_ticks, bsxe_stall_now(), npages, new_records);\n"
         "    __atomic_fetch_add(&pages_pinned, (uint64_t)npages, __ATOMIC_RELAXED);\n"
         "    free(phys, M_NMXPAGE);\n"
         "    return npages;\n"
         "\n"
         "unwind: {\n"
         "    if (registry_start)\n"
         "        bsxe_stall_userptr_registry(registry_start, reserve_ticks, bsxe_stall_now(), npages, BSXE_STALL_REGISTRY_FAILED);\n"
         "    /* a batch's records go with their last unwiring; a batch that published none is freed here */\n"
         "    if (bk != NULL && used == 0)\n"
         "        free(bk, M_NMXPAGE);\n"
         "    const u_int unpublished = (u_int)(npages - end) + (u_int)__builtin_popcount(todo);\n"
         "    for (int k = end - 1; k >= 0; k--)\n"
         "        if (k < i || (todo & (1u << (k - i))) == 0)\n"
         "            vm_page_unwire(pages[k], 0);\n"
         "    pin_put_count(pin, unpublished);\n"
         "    free(phys, M_NMXPAGE);\n"
         "    return -ENOMEM;\n"
         "}\n"
         "fail:\n"
         "    free(pin, M_NMXPAGE);\n"
         "    free(phys, M_NMXPAGE);\n"
         "    return -err;\n"
         "}\n"
         "\n"
         "/*\n"
         " * One wiring of m goes; the stripe lock of m's pfn is held. Returns whether a pool or run page must now be freed\n"
         " * (vm_page_free, after unlocking). *put: the pin whose entry this consumed, dropped after unlocking; *kick: a hold\n"
         " * that is ready now; *retired: fictitious batches to free after unlocking; caller: recorded if the page is held.\n"
         " */\n"
         "static bool page_unwire_locked(vm_page_t m, bool fictitious, struct backing **retired, struct user_pin **put,\n"
         "                               bool *kick, void *caller)\n"
         "{\n"
         "    u_int base = fictitious && (m->nmx_own_flags & NMX_OWN_LOOKUP) != 0 ? 1 : 0;\n"
         "    if (fictitious && __atomic_load_n(&m->ref_count, __ATOMIC_RELAXED) == base)\n"
         "        return false;                      /* borrowed PHYS_TO_VM_PAGE record */\n"
         "    bool last = __atomic_sub_fetch(&m->ref_count, 1, __ATOMIC_SEQ_CST) == base;\n"
         "    struct pin_ref *r = m->nmx_pins;\n"
         "    /* Owned pool/run storage is wired independently of this descriptor. */\n"
         "    if (r != NULL && (!fictitious || r->next != NULL || last)) {\n"
         "        __atomic_store_n(&m->nmx_pins, r->next, __ATOMIC_RELEASE);\n"
         "        if (fictitious && r->next == NULL && (m->nmx_own_flags & NMX_OWN_HELD) == 0 &&\n"
         "            own_should_hold(m, 3, caller)) {\n"
         "            r->m = m;\n"
         "            *kick |= own_hold_locked(r);\n"
         "        } else {\n"
         "            *put = r->pin;\n"
         "        }\n"
         "    }\n"
         "    if (fictitious && last)\n"
         "        fictitious_retire_locked(m, retired);\n"
         "    return last && !fictitious && m->object == NULL;\n"
         "}\n"
         "\n"
         "static bool page_is_fictitious(vm_page_t m)\n"
         "{\n"
         "    const struct backing *bk = m->nmx_alloc;\n"
         "    return bk != NULL && bk->kind == BK_FICTITIOUS;\n"
         "}\n"
         "\n"
         "bool vm_page_unwire_noq(vm_page_t m)\n"
         "{\n"
         "    bool fictitious = page_is_fictitious(m);\n"
         "    if (!fictitious && __atomic_load_n(&m->nmx_pins, __ATOMIC_ACQUIRE) == NULL)\n"
         "        return __atomic_sub_fetch(&m->ref_count, 1, __ATOMIC_SEQ_CST) == 0 && m->object == NULL;\n"
         "\n"
         "    struct backing *retired = NULL;\n"
         "    struct user_pin *put = NULL;\n"
         "    bool kick = false;\n"
         "    unsigned s = reg_lock(page_pfn(m));\n"
         "    bool release = page_unwire_locked(m, fictitious, &retired, &put, &kick, __builtin_return_address(0));\n"
         "    reg_unlock(s);\n"
         "    if (kick)\n"
         "        bsxe_own_held_kick();\n"
         "    if (put != NULL)\n"
         "        pin_put(put);\n"
         "    fictitious_free_list(retired);\n"
         "    return release;\n"
         "}\n"
         "\n"
         "/*\n"
         " * put_page of each of the npages pages a userptr range pinned (nmx_user_pages_pin), FICTITIOUS_BATCH pages at a\n"
         " * time with one stripe hold per stripe a batch's pages are in. Thread context. A page no pin and no fictitious record\n"
         " * holds takes vm_page_unwire's lock-free path as put_page would.\n"
         " */\n"
         "void nmx_user_pages_unpin(vm_page_t *pages, int npages)\n"
         "{\n"
         "    for (int i = 0; i < npages; i += FICTITIOUS_BATCH) {\n"
         "        const int n = npages - i < FICTITIOUS_BATCH ? npages - i : FICTITIOUS_BATCH;\n"
         "        vm_page_t *w = pages + i;\n"
         "        struct user_pin *put[FICTITIOUS_BATCH] = { NULL };\n"
         "        bool fict[FICTITIOUS_BATCH], release[FICTITIOUS_BATCH] = { false };\n"
         "        u_int todo = 0;\n"
         "        for (int j = 0; j < n; j++) {\n"
         "            fict[j] = page_is_fictitious(w[j]);\n"
         "            if (fict[j] || __atomic_load_n(&w[j]->nmx_pins, __ATOMIC_ACQUIRE) != NULL)\n"
         "                todo |= 1u << j;\n"
         "            else\n"
         "                vm_page_unwire(w[j], 0);\n"
         "        }\n"
         "        struct backing *retired = NULL;\n"
         "        bool kick = false;\n"
         "        while (todo != 0) {\n"
         "            const unsigned s = reg_lock(page_pfn(w[__builtin_ctz(todo)]));\n"
         "            for (u_int rest = todo; rest != 0; rest &= rest - 1) {\n"
         "                const int j = __builtin_ctz(rest);\n"
         "                if (reg_stripe(page_pfn(w[j])) != s)\n"
         "                    continue;\n"
         "                release[j] = page_unwire_locked(w[j], fict[j], &retired, &put[j], &kick, __builtin_return_address(0));\n"
         "                todo &= ~(1u << j);\n"
         "            }\n"
         "            reg_unlock(s);\n"
         "        }\n"
         "        if (kick)\n"
         "            bsxe_own_held_kick();\n"
         "        for (int j = 0; j < n; j++)\n"
         "            if (put[j] != NULL)\n"
         "                pin_put(put[j]);\n"
         "        fictitious_free_list(retired);\n"
         "        for (int j = 0; j < n; j++)\n"
         "            if (release[j])\n"
         "                vm_page_free(w[j]);\n"
         "    }\n"
         "    __atomic_fetch_add(&pages_unpinned, (uint64_t)npages, __ATOMIC_RELAXED);\n"
         "}\n"
         "\n",
         "range pin allocation and atomic last-page retirement", "#1031"),
    Edit("E-NMX-FICTITIOUS", SHIM + "bsdcompat/src/nmx_page.c",
         "/* ---- physical <-> page <-> kernel address ------------------------------------------------------------------------- */\n",
         "/* ---- physical <-> page <-> kernel address ------------------------------------------------------------------------- */\n"
         "/* BigSurf E-NMX-FICTITIOUS: a borrowed lookup has no matching put. Mark\n"
         " * that contract under the registry lock before returning any record. An\n"
         " * external pin has a matching release and does not take a borrowed hold. */\n"
         "static vm_page_t phys_page_acquire(vm_paddr_t pa, void *kva, bool ext)\n"
         "{\n"
         "    vm_paddr_t pfn = pa >> PAGE_SHIFT;\n"
         "    struct backing *spare = NULL;\n"
         "    unsigned s = reg_lock(pfn);\n"
         "    vm_page_t m = reg_find_locked(pfn);\n"
         "    if (m == NULL) {\n"
         "        reg_unlock(s);\n"
         "        spare = fictitious_alloc(1);\n"
         "        if (spare != NULL && reg_leaf_ensure(pfn) != 0) {\n"
         "            free(spare, M_NMXPAGE);\n"
         "            spare = NULL;\n"
         "        }\n"
         "        s = reg_lock(pfn);\n"
         "        m = reg_find_locked(pfn);\n"
         "        if (m == NULL && spare != NULL) {\n"
         "            m = fictitious_insert_locked(spare, 0, pfn);\n"
         "            spare = NULL;\n"
         "        }\n"
         "    }\n"
         "    if (m != NULL) {\n"
         "        if (ext) {\n"
         "            m->nmx_ext_refs++;\n"
         "        } else if (((struct backing *)m->nmx_alloc)->kind == BK_FICTITIOUS) {\n"
         "            if ((m->nmx_own_flags & NMX_OWN_LOOKUP) == 0) {\n"
         "                m->nmx_own_flags |= NMX_OWN_LOOKUP;\n"
         "                __atomic_fetch_add(&m->ref_count, 1, __ATOMIC_SEQ_CST);\n"
         "            }\n"
         "            if (kva != NULL && m->nmx_kva == NULL) {\n"
         "                __atomic_fetch_add(&nmx_stale_class[3], 1, __ATOMIC_RELAXED);\n"
         "                m->nmx_kva = kva;\n"
         "            }\n"
         "        }\n"
         "    }\n"
         "    reg_unlock(s);\n"
         "    free(spare, M_NMXPAGE);\n"
         "    return m;\n"
         "}\n"
         "\n"
         "\n",
         1, "take a lifetime hold before returning a PFN record", "#1031"),
    Edit("E-NMX-FICTITIOUS", SHIM + "bsdcompat/src/nmx_page.c",
         "    vm_paddr_t pfn = pa >> PAGE_SHIFT;\n"
         "    lck_spin_lock(pg_lock);\n"
         "    struct vm_page *m = reg_find_locked(pfn);\n"
         "    lck_spin_unlock(pg_lock);\n"
         "    if (m)\n"
         "        return m;\n"
         "\n"
         "    /* not one of ours: a fictitious record (GPU BAR page, or memory reached through virt_to_page) */\n"
         "    struct backing *bk = malloc(sizeof(*bk) + sizeof(struct vm_page), M_NMXPAGE, M_WAITOK | M_ZERO);\n"
         "    struct reg_entry *e = malloc(sizeof(*e), M_NMXPAGE, M_WAITOK);\n"
         "    if (bk == NULL || e == NULL) {\n"
         "        free(bk, M_NMXPAGE);\n"
         "        free(e, M_NMXPAGE);\n"
         "        return NULL;\n"
         "    }\n"
         "    bk->kind = BK_FICTITIOUS;\n"
         "    bk->npages = 1;\n"
         "    page_record_init(&bk->pages[0], bk, pfn << PAGE_SHIFT, NULL);\n"
         "    bk->pages[0].flags = PG_FICTITIOUS;\n"
         "    bk->pages[0].ref_count = 1;\n"
         "    lck_spin_lock(pg_lock);\n"
         "    m = reg_find_locked(pfn);\n"
         "    if (m == NULL) {\n"
         "        reg_insert_locked(&bk->pages[0], e);\n"
         "        m = &bk->pages[0];\n"
         "        bk = NULL;\n"
         "        e = NULL;\n"
         "    }\n"
         "    lck_spin_unlock(pg_lock);\n"
         "    free(bk, M_NMXPAGE);\n"
         "    free(e, M_NMXPAGE);\n"
         "    return m;\n"
         "}\n",
         "    /* BigSurf E-NMX-FICTITIOUS: preserve the borrowed PFN lookup. */\n"
         "    return phys_page_acquire(pa, NULL, false);\n"
         "}\n",
         1, "route borrowed physical lookups through hold acquisition", "#1031"),
    Edit("E-NMX-FICTITIOUS", SHIM + "bsdcompat/src/nmx_page.c",
         "    free(reg_table, M_NMXPAGE);\n"
         "    reg_table = NULL;\n",
         "    /* BigSurf E-NMX-FICTITIOUS: release borrowed records at unload after callers quiesce. */\n"
         "    struct backing *retired = NULL;\n"
         "    for (vm_paddr_t pfn = 0; reg_l1 != NULL && pfn < reg_bound; pfn++) {\n"
         "        const uintptr_t *leaf = reg_leaf(pfn);\n"
         "        if (leaf == NULL) {\n"
         "            pfn |= REG_LEAF_PAGES - 1;\n"
         "            continue;\n"
         "        }\n"
         "        if (leaf[pfn & (REG_LEAF_PAGES - 1)] != 0)\n"
         "            fini_retire((vm_page_t)(leaf[pfn & (REG_LEAF_PAGES - 1)] & ~REG_SHADOWED), &retired);\n"
         "    }\n"
         "    for (size_t i = 0; reg_table != NULL && i < REG_BUCKETS; i++)\n"
         "        for (struct reg_entry *e = reg_table[i]; e != NULL; e = e->next)\n"
         "            fini_retire(e->m, &retired);\n"
         "    fictitious_free_list(retired);\n"
         "    free(reg_table, M_NMXPAGE);\n"
         "    reg_table = NULL;\n"
         "    for (size_t i = 0; i < reg_nslabs; i++)\n"
         "        free(reg_slabs[i], M_NMXPAGE);\n"
         "    free(reg_slabs, M_NMXPAGE);\n"
         "    free(reg_l1, M_NMXPAGE);\n"
         "    reg_slabs = NULL;\n"
         "    reg_l1 = NULL;\n"
         "    reg_nslabs = reg_slab_left = 0;\n"
         "    for (unsigned s = 0; s < REG_STRIPES; s++) {\n"
         "        if (pg_stripe[s].lock != NULL)\n"
         "            lck_spin_free(pg_stripe[s].lock, nmx_lck_grp);\n"
         "        pg_stripe[s].lock = NULL;\n"
         "    }\n",
         1, "return borrowed metadata at unload", "#1031"),

    # The page registry as a table indexed by page number with striped locks (Linux needs none: pfn_to_page is
    # vmemmap arithmetic); E-NMX-FICTITIOUS rows that carried the hash registry's bucket fold and exact unlink
    # are folded into these rows.
    Edit("E-NMX-REGTABLE", SHIM + "bsdcompat/src/nmx_page.c",
         "    struct backing *next;                  /* chunk list */\n",
         "    struct backing *next;                  /* chunk list */\n"
         "    /* BigSurf E-NMX-REGTABLE: BK_CHUNK / BK_RUN: hash entries, one per page, only when a page lies at or above\n"
         "     * reg_bound (backing_register); else NULL */\n"
         "    struct reg_entry *ents;\n",
         1, "hash entries of a backing only for pages above the table", "Linux pfn_to_page, include/asm-generic/memory_model.h"),
    Edit("E-NMX-REGTABLE", SHIM + "bsdcompat/src/nmx_page.c",
         "static struct reg_entry **reg_table;\n",
         "/* BigSurf E-NMX-REGTABLE: the page registry: physical page number -> struct vm_page, what Linux's pfn_to_page does with vmemmap arithmetic\n"
         " * and no lock (include/asm-generic/memory_model.h). xnu gives a kext no page array, so this table stands in for it.\n"
         " * - pfn < reg_bound: reg_l1[pfn >> REG_LEAF_BITS] points to a leaf of REG_LEAF_PAGES slots, one record pointer per\n"
         " *   page (4 KiB of leaf per 2 MiB of physical space). Leaves come from reg_leaf_ensure, before the lock of the\n"
         " *   insert that needs one, and are freed only at unload (nmx_page_fini).\n"
         " * - pfn >= reg_bound (device memory such as BAR pages, RAM above the bound): the hash reg_table, as for every page\n"
         " *   before the table existed. A table record that a newer record for its pfn shadows waits in the hash too.\n"
         " * Unlike Linux, a lookup is not lock-free: a record of a fictitious page or a run is retired while others look it up,\n"
         " * and pool chunks are not guaranteed to stay. Locking:\n"
         " * - pg_stripe[reg_stripe(pfn)]: a leaf's slots, the hash chains of its pfns (reg_bucket keeps the stripe in the low\n"
         " *   bits of the bucket index), and what decides a record's life: the wirings of a fictitious record, nmx_pins,\n"
         " *   nmx_ext_refs, nmx_gpu_refs and NMX_OWN_HELD / NMX_OWN_LOOKUP. Taken with interrupts off (reg_lock), as pg_lock.\n"
         " * - pg_lock: the chunk list, the pool's free blocks (E-NMX-BUDDY), the run cache, own_held, pages_live, a\n"
         " *   chunk's or run's live count and the leaf slabs.\n"
         " * Order: pg_lock may be taken while a stripe lock is held, never the reverse; two stripe locks are never held\n"
         " * together, so a page range is walked one stripe at a time.\n"
         " */\n"
         "#define REG_LEAF_BITS 9\n"
         "#define REG_LEAF_PAGES (1u << REG_LEAF_BITS)\n"
         "#define REG_STRIPES 256\n"
         "#define REG_SLAB_LEAVES 64                 /* leaves per allocation: 256 KiB, one nmx_malloc large block */\n"
         "#define REG_SHADOWED ((uintptr_t)1)        /* slot flag: the hash holds an older record for this pfn */\n"
         "static vm_paddr_t reg_bound;               /* first pfn the table does not cover; set by reg_init */\n"
         "static uintptr_t **reg_l1;                 /* leaves; an entry goes from NULL to a zeroed leaf once */\n"
         "static uintptr_t **reg_slabs;              /* leaf allocations, freed at unload */\n"
         "static size_t reg_nslabs, reg_slab_left;   /* under pg_lock */\n"
         "static uintptr_t *reg_slab_next;           /* under pg_lock: the next unused leaf of the newest slab */\n"
         "/* reg-lookups, reg-steps (hash entries visited) and pages-bound (pages nmx_own_swap counts as newly named) are\n"
         " * counted per stripe under its lock; nmx_reg_counts adds them up */\n"
         "static struct pg_stripe {\n"
         "    lck_spin_t *lock;\n"
         "    boolean_t was;                         /* interrupt state the holder restores */\n"
         "    uint64_t lookups, steps, bound;\n"
         "} __attribute__((aligned(64))) pg_stripe[REG_STRIPES];\n"
         "static uint64_t pages_pinned, pages_unpinned;\n"
         "static struct reg_entry **reg_table;\n",
         1, "page registry table, stripe locks and counters", "Linux pfn_to_page, include/asm-generic/memory_model.h"),
    Cut("E-NMX-REGTABLE", SHIM + "bsdcompat/src/nmx_page.c",
        "static unsigned reg_bucket(vm_paddr_t pfn)\n",
        "static void page_record_init(",
        "static vm_paddr_t page_pfn(const struct vm_page *m)\n"
        "{\n"
        "    return m->phys_addr >> PAGE_SHIFT;\n"
        "}\n"
        "\n"
        "static unsigned reg_stripe(vm_paddr_t pfn)\n"
        "{\n"
        "    return (unsigned)(pfn >> REG_LEAF_BITS) & (REG_STRIPES - 1);\n"
        "}\n"
        "\n"
        "/* BigSurf E-NMX-REGTABLE: takes the stripe lock of pfn's leaf with interrupts off; returns the stripe for\n"
        " * reg_unlock */\n"
        "static unsigned reg_lock(vm_paddr_t pfn)\n"
        "{\n"
        "    unsigned s = reg_stripe(pfn);\n"
        "    boolean_t was = ml_set_interrupts_enabled(FALSE);\n"
        "    (lck_spin_lock)(pg_stripe[s].lock);\n"
        "    pg_stripe[s].was = was;\n"
        "    return s;\n"
        "}\n"
        "\n"
        "static void reg_unlock(unsigned s)\n"
        "{\n"
        "    boolean_t was = pg_stripe[s].was;\n"
        "    (lck_spin_unlock)(pg_stripe[s].lock);\n"
        "    (void)ml_set_interrupts_enabled(was);\n"
        "}\n"
        "\n"
        "/* The low 8 bits of the index are the stripe, so every pfn on a chain shares one stripe lock. The high bits take the\n"
        " * pfn's low 10 bits, which spread a leaf's 512 pages over 512 chains, folded with bits 17 and up, which tell apart\n"
        " * the leaves of one stripe. */\n"
        "static unsigned reg_bucket(vm_paddr_t pfn)\n"
        "{\n"
        "    unsigned h = (unsigned)((pfn ^ (pfn >> 17)) & (REG_BUCKETS / REG_STRIPES - 1));\n"
        "    return h * REG_STRIPES + reg_stripe(pfn);\n"
        "}\n"
        "\n"
        "static uintptr_t *reg_leaf(vm_paddr_t pfn)\n"
        "{\n"
        "    return __atomic_load_n(&reg_l1[pfn >> REG_LEAF_BITS], __ATOMIC_ACQUIRE);\n"
        "}\n"
        "\n"
        "/* An insert at pfn needs its leaf; this makes it exist. It may sleep, so no spin lock may be held. 0 or ENOMEM.\n"
        " * Leaves are cut from slabs of REG_SLAB_LEAVES: one leaf per allocation would put up to one record per 2 MiB of RAM\n"
        " * into nmx_malloc's large-block hash, which every free of a page-sized block walks. */\n"
        "static int reg_leaf_ensure(vm_paddr_t pfn)\n"
        "{\n"
        "    if (pfn >= reg_bound || reg_leaf(pfn) != NULL)\n"
        "        return 0;\n"
        "    for (;;) {\n"
        "        int done = 0;\n"
        "        lck_spin_lock(pg_lock);\n"
        "        if (reg_leaf(pfn) != NULL) {\n"
        "            done = 1;\n"
        "        } else if (reg_slab_left != 0) {\n"
        "            __atomic_store_n(&reg_l1[pfn >> REG_LEAF_BITS], reg_slab_next, __ATOMIC_RELEASE);\n"
        "            reg_slab_next += REG_LEAF_PAGES;\n"
        "            reg_slab_left--;\n"
        "            done = 1;\n"
        "        }\n"
        "        lck_spin_unlock(pg_lock);\n"
        "        if (done)\n"
        "            return 0;\n"
        "        uintptr_t *slab = malloc(sizeof(uintptr_t) * REG_LEAF_PAGES * REG_SLAB_LEAVES, M_NMXPAGE, M_WAITOK | M_ZERO);\n"
        "        if (slab == NULL)\n"
        "            return ENOMEM;\n"
        "        lck_spin_lock(pg_lock);\n"
        "        if (reg_slab_left == 0) {           /* reg_slabs has room for every leaf reg_l1 can name (reg_init) */\n"
        "            reg_slabs[reg_nslabs++] = slab;\n"
        "            reg_slab_next = slab;\n"
        "            reg_slab_left = REG_SLAB_LEAVES;\n"
        "            slab = NULL;\n"
        "        }\n"
        "        lck_spin_unlock(pg_lock);\n"
        "        free(slab, M_NMXPAGE);              /* another thread added a slab first */\n"
        "    }\n"
        "}\n"
        "\n"
        "/* where m waits in the hash: a fictitious batch carries an entry per record after its records; a chunk or run has\n"
        " * bk->ents only when one of its pages is at or above reg_bound */\n"
        "static struct reg_entry *reg_record_entry(struct vm_page *m)\n"
        "{\n"
        "    struct backing *bk = m->nmx_alloc;\n"
        "    size_t i = (size_t)(m - bk->pages);\n"
        "    if (bk->kind == BK_FICTITIOUS)\n"
        "        return &((struct reg_entry *)&bk->pages[bk->npages])[i];\n"
        "    return bk->ents != NULL ? &bk->ents[i] : NULL;\n"
        "}\n"
        "\n"
        "static void reg_hash_insert_locked(struct vm_page *m, struct reg_entry *e, vm_paddr_t pfn)\n"
        "{\n"
        "    unsigned b = reg_bucket(pfn);\n"
        "    e->pfn = pfn;\n"
        "    e->m = m;\n"
        "    e->next = reg_table[b];\n"
        "    reg_table[b] = e;\n"
        "}\n"
        "\n"
        "/* unlinks the newest hash entry of pfn (m NULL) or the entry of record m itself */\n"
        "static struct reg_entry *reg_hash_take_locked(vm_paddr_t pfn, vm_page_t m)\n"
        "{\n"
        "    struct pg_stripe *st = &pg_stripe[reg_stripe(pfn)];\n"
        "    for (struct reg_entry **pp = &reg_table[reg_bucket(pfn)]; *pp; pp = &(*pp)->next) {\n"
        "        st->steps++;\n"
        "        if (m != NULL ? (*pp)->m == m : (*pp)->pfn == pfn) {\n"
        "            struct reg_entry *e = *pp;\n"
        "            *pp = e->next;\n"
        "            return e;\n"
        "        }\n"
        "    }\n"
        "    return NULL;\n"
        "}\n"
        "\n"
        "/* m becomes the record its pfn finds; the stripe lock of that pfn is held and, below reg_bound, its leaf exists. A\n"
        " * newer record shadows an older one as a hash chain's head did: the older one is found again when the newer one\n"
        " * goes. Only a fictitious record can be shadowed (the page it names went back to xnu while a borrowed lookup or a\n"
        " * GPU entry kept the record); a chunk or run page stays its backing's memory until backing_release unregisters it, so\n"
        " * xnu cannot hand it to a second backing, and a fictitious record is inserted only where the lookup found none. */\n"
        "static void reg_insert_locked(struct vm_page *m)\n"
        "{\n"
        "    vm_paddr_t pfn = m->phys_addr >> PAGE_SHIFT;\n"
        "    if (pfn >= reg_bound) {\n"
        "        reg_hash_insert_locked(m, reg_record_entry(m), pfn);\n"
        "        return;\n"
        "    }\n"
        "    uintptr_t *slot = &reg_leaf(pfn)[pfn & (REG_LEAF_PAGES - 1)];\n"
        "    uintptr_t flag = 0;\n"
        "    if (*slot != 0) {\n"
        "        struct vm_page *old = (struct vm_page *)(*slot & ~REG_SHADOWED);\n"
        "        struct reg_entry *e = reg_record_entry(old);\n"
        "        if (e != NULL) {\n"
        "            reg_hash_insert_locked(old, e, pfn);\n"
        "            flag = REG_SHADOWED;\n"
        "        }\n"
        "    }\n"
        "    *slot = (uintptr_t)m | flag;\n"
        "}\n"
        "\n"
        "/* unlinks record m itself, even when a newer record for its pfn shadows it; the stripe lock of its pfn is held */\n"
        "static void reg_remove_locked(vm_page_t m)\n"
        "{\n"
        "    vm_paddr_t pfn = m->phys_addr >> PAGE_SHIFT;\n"
        "    uintptr_t *leaf = pfn < reg_bound ? reg_leaf(pfn) : NULL;\n"
        "    uintptr_t *slot = leaf != NULL ? &leaf[pfn & (REG_LEAF_PAGES - 1)] : NULL;\n"
        "    if (slot == NULL || (*slot & ~REG_SHADOWED) != (uintptr_t)m) {\n"
        "        reg_hash_take_locked(pfn, m);\n"
        "        return;\n"
        "    }\n"
        "    struct reg_entry *e = (*slot & REG_SHADOWED) != 0 ? reg_hash_take_locked(pfn, NULL) : NULL;\n"
        "    if (e == NULL) {\n"
        "        *slot = 0;\n"
        "        return;\n"
        "    }\n"
        "    /* the newest shadowed record comes back; the flag stays in case an older one still waits, and the walk that\n"
        "     * finds none when this record goes clears it */\n"
        "    *slot = (uintptr_t)e->m | REG_SHADOWED;\n"
        "}\n"
        "\n"
        "static struct vm_page *reg_find_locked(vm_paddr_t pfn)\n"
        "{\n"
        "    struct pg_stripe *st = &pg_stripe[reg_stripe(pfn)];\n"
        "    st->lookups++;\n"
        "    if (pfn < reg_bound) {\n"
        "        uintptr_t *leaf = reg_leaf(pfn);\n"
        "        return leaf != NULL ? (struct vm_page *)(leaf[pfn & (REG_LEAF_PAGES - 1)] & ~REG_SHADOWED) : NULL;\n"
        "    }\n"
        "    for (struct reg_entry *e = reg_table[reg_bucket(pfn)]; e; e = e->next) {\n"
        "        st->steps++;\n"
        "        if (e->pfn == pfn)\n"
        "            return e->m;\n"
        "    }\n"
        "    return NULL;\n"
        "}\n"
        "\n"
        "/* bound: the first page number the table does not cover */\n"
        "static int reg_init(vm_paddr_t bound)\n"
        "{\n"
        "    size_t leaves = (size_t)((bound + REG_LEAF_PAGES - 1) >> REG_LEAF_BITS);\n"
        "    reg_bound = (vm_paddr_t)leaves << REG_LEAF_BITS;\n"
        "    pg_lock = lck_spin_alloc_init(nmx_lck_grp, LCK_ATTR_NULL);\n"
        "    for (unsigned s = 0; s < REG_STRIPES; s++) {\n"
        "        pg_stripe[s].lock = lck_spin_alloc_init(nmx_lck_grp, LCK_ATTR_NULL);\n"
        "        if (pg_stripe[s].lock == NULL)\n"
        "            return ENOMEM;\n"
        "    }\n"
        "    reg_table = malloc(sizeof(*reg_table) * REG_BUCKETS, M_NMXPAGE, M_WAITOK | M_ZERO);\n"
        "    reg_l1 = malloc(sizeof(*reg_l1) * (leaves ? leaves : 1), M_NMXPAGE, M_WAITOK | M_ZERO);\n"
        "    reg_slabs = malloc(sizeof(*reg_slabs) * (leaves / REG_SLAB_LEAVES + 1), M_NMXPAGE, M_WAITOK | M_ZERO);\n"
        "    return (pg_lock && reg_table && reg_l1 && reg_slabs) ? 0 : ENOMEM;\n"
        "}\n"
        "\n"
        "/* The table covers hw.memsize (sysctl, kpi.bsd; xnu's max_mem_actual, the boot loader's PhysicalMemorySize) plus\n"
        " * 4 GiB. RAM lies below 4 GiB up to the PCI hole and resumes at 4 GiB, so its top is at most memsize + 4 GiB unless\n"
        " * the firmware leaves more than the hole unused below it; RAM above the bound would only fall back to the hash. A hole\n"
        " * inside the bound costs its reg_l1 pointers (8 bytes per 2 MiB), and a leaf only where a record is made. */\n"
        "uint64_t nmx_physmem_pages(void);\n"
        "int nmx_page_init(void)\n"
        "{\n"
        "    vm_paddr_t bound = nmx_physmem_pages() + (4ULL << (30 - PAGE_SHIFT));\n"
        "    int err = reg_init(bound);\n"
        "    return err != 0 ? err : pool_start(bound);   /* E-NMX-BUDDY: the pool's slots and refill worker */\n"
        "}\n"
        "\n",
        "page lookup by table slot under the stripe lock, hash above the bound", "Linux pfn_to_page, include/asm-generic/memory_model.h"),
    Cut("E-NMX-REGTABLE", SHIM + "bsdcompat/src/nmx_page.c",
        "static int backing_register(struct backing *bk)\n",
        "static struct backing *backing_alloc(",
        "static int backing_register(struct backing *bk)\n"
        "{\n"
        "    /* BigSurf E-NMX-REGTABLE: leaves and hash entries first, then one stripe hold per run of pages in one stripe\n"
        "     * (one hold for a 2 MiB-aligned run) */\n"
        "    size_t above = 0;\n"
        "    for (size_t i = 0; i < bk->npages; i++) {\n"
        "        if (page_pfn(&bk->pages[i]) >= reg_bound)\n"
        "            above++;\n"
        "        else if (reg_leaf_ensure(page_pfn(&bk->pages[i])) != 0)\n"
        "            return ENOMEM;\n"
        "    }\n"
        "    if (above != 0) {\n"
        "        bk->ents = malloc(sizeof(*bk->ents) * bk->npages, M_NMXPAGE, M_WAITOK);\n"
        "        if (bk->ents == NULL)\n"
        "            return ENOMEM;\n"
        "    }\n"
        "    for (size_t i = 0; i < bk->npages;) {\n"
        "        unsigned s = reg_lock(page_pfn(&bk->pages[i]));\n"
        "        do\n"
        "            reg_insert_locked(&bk->pages[i]);\n"
        "        while (++i < bk->npages && reg_stripe(page_pfn(&bk->pages[i])) == s);\n"
        "        reg_unlock(s);\n"
        "    }\n"
        "    return 0;\n"
        "}\n"
        "\n",
        "register a backing one stripe hold at a time", "Linux pfn_to_page, include/asm-generic/memory_model.h"),
    Edit("E-NMX-REGTABLE", SHIM + "bsdcompat/src/nmx_page.c",
         "    lck_spin_lock(pg_lock);\n"
         "    struct reg_entry *ents = backing_unregister_locked(bk);\n"
         "    lck_spin_unlock(pg_lock);\n"
         "    free(ents, M_NMXPAGE);\n",
         "    /* BigSurf E-NMX-REGTABLE: one stripe hold per run of pages in one stripe */\n"
         "    for (size_t i = 0; i < bk->npages;) {\n"
         "        unsigned s = reg_lock(page_pfn(&bk->pages[i]));\n"
         "        do\n"
         "            reg_remove_locked(&bk->pages[i]);\n"
         "        while (++i < bk->npages && reg_stripe(page_pfn(&bk->pages[i])) == s);\n"
         "        reg_unlock(s);\n"
         "    }\n"
         "    free(bk->ents, M_NMXPAGE);\n",
         1, "unregister a backing one stripe hold at a time", "Linux pfn_to_page, include/asm-generic/memory_model.h"),
    Cut("E-NMX-REGTABLE", SHIM + "bsdcompat/src/nmx_page.c",
        "bool nmx_phys_in_dmap(vm_paddr_t pa)\n",
        "vm_paddr_t nmx_kva_to_phys(const void *va)\n",
        "/* BigSurf E-NMX-REGTABLE: both look the page up under the stripe lock of its leaf */\n"
        "bool nmx_phys_in_dmap(vm_paddr_t pa)\n"
        "{\n"
        "    unsigned s = reg_lock(pa >> PAGE_SHIFT);\n"
        "    struct vm_page *m = reg_find_locked(pa >> PAGE_SHIFT);\n"
        "    bool in = m && m->nmx_kva;\n"
        "    reg_unlock(s);\n"
        "    return in;\n"
        "}\n"
        "\n"
        "void *nmx_phys_to_kva(vm_paddr_t pa)\n"
        "{\n"
        "    unsigned s = reg_lock(pa >> PAGE_SHIFT);\n"
        "    struct vm_page *m = reg_find_locked(pa >> PAGE_SHIFT);\n"
        "    void *kva = (m && m->nmx_kva) ? (char *)m->nmx_kva + (pa & PAGE_MASK) : NULL;\n"
        "    reg_unlock(s);\n"
        "    return kva;\n"
        "}\n"
        "\n",
        "address lookups under the stripe lock", "Linux pfn_to_page, include/asm-generic/memory_model.h"),
    Edit("E-NMX-REGTABLE", SHIM + "bsdcompat/src/nmx_page.c",
         "void nmx_page_fini(void)\n"
         "{\n",
         "/* BigSurf E-NMX-REGTABLE: nmx_page_fini: a fictitious record nothing holds any more counts out of its batch, which\n"
         " * goes when none is left */\n"
         "static void fini_retire(vm_page_t m, struct backing **retired)\n"
         "{\n"
         "    struct backing *record = m->nmx_alloc;\n"
         "    u_int base = (m->nmx_own_flags & NMX_OWN_LOOKUP) != 0 ? 1 : 0;\n"
         "    if (record->kind == BK_FICTITIOUS && m->ref_count == base && m->nmx_ext_refs == 0 &&\n"
         "        m->nmx_gpu_refs == 0 && (m->nmx_own_flags & NMX_OWN_HELD) == 0 && --record->live == 0) {\n"
         "        record->next = *retired;\n"
         "        *retired = record;\n"
         "    }\n"
         "}\n"
         "\n"
         "void nmx_page_fini(void)\n"
         "{\n",
         1, "retire borrowed records from table and hash at unload", "Linux pfn_to_page, include/asm-generic/memory_model.h"),
    Edit("E-NMX-DMA-HANDLES", SHIM + "bsdcompat/src/nmx_busdma.c",
         '    int cap;\n'
         '    void **handles;                 /* one nmx_xnu_dma_map handle per segment (NULL for identity mappings) */',
         '    int nhandles;                   /* BigSurf E-NMX-DMA-HANDLES: only translated segments own an unmap handle. */\n'
         '    int cap;\n'
         '    void **handles;',
         1, "track live releases separately from the loaded state", "#1031"),
    Edit("E-NMX-DMA-HANDLES", SHIM + "bsdcompat/src/nmx_busdma.c",
         '    if (map->nloaded < map->cap)',
         '    if (map->nhandles < map->cap) /* BigSurf E-NMX-DMA-HANDLES: grow with owned mappings. */',
         1, "reserve space for owned handles", "#1031"),
    Edit("E-NMX-DMA-HANDLES", SHIM + "bsdcompat/src/nmx_busdma.c",
         '    memcpy(nh, map->handles, sizeof(void *) * (size_t)map->nloaded);',
         '    memcpy(nh, map->handles, sizeof(void *) * (size_t)map->nhandles); /* BigSurf E-NMX-DMA-HANDLES: copy the owned prefix. */',
         1, "copy the populated handle vector", "#1031"),
    Edit("E-NMX-DMA-HANDLES", SHIM + "bsdcompat/src/nmx_busdma.c",
         '    int err = map_reserve(map, flags);\n'
         '    if (err)\n'
         '        return err;\n'
         '    uint64_t addr = 0;',
         '    int err; /* BigSurf E-NMX-DMA-HANDLES: the platform decides whether this segment needs a release. */\n'
         '    uint64_t addr = 0;',
         1, "retain the platform mapper and tag validation for every segment", "#1031"),
    Edit("E-NMX-DMA-HANDLES", SHIM + "bsdcompat/src/nmx_busdma.c",
         '    map->handles[map->nloaded++] = h;',
         '    /* BigSurf E-NMX-DMA-HANDLES: transferred handles are retired by unload; a failed transfer is retired here. */\n'
         '    if (h != NULL) {\n'
         '        err = map_reserve(map, flags);\n'
         '        if (err) {\n'
         '            nmx_xnu_dma_unmap(h);\n'
         '            return err;\n'
         '        }\n'
         '        map->handles[map->nhandles++] = h;\n'
         '    }\n'
         '    map->nloaded++;',
         1, "retain each non-null mapping exactly once", "#1031"),
    Edit("E-NMX-DMA-HANDLES", SHIM + "bsdcompat/src/nmx_busdma.c",
         '    for (int i = 0; i < map->nloaded; i++)\n'
         '        if (map->handles[i])\n'
         '            nmx_xnu_dma_unmap(map->handles[i]);\n'
         '    map->nloaded = 0;',
         '    /* BigSurf E-NMX-DMA-HANDLES: identity segments count as loaded but own no unmap handles. */\n'
         '    for (int i = 0; i < map->nhandles; i++)\n'
         '        nmx_xnu_dma_unmap(map->handles[i]);\n'
         '    map->nhandles = 0;\n'
         '    map->nloaded = 0;',
         1, "retire only owned mappings while preserving busy identity maps", "#1031"),
    Edit("E-NMX-USERPTR-MAP-ERROR", SHIM + "override/xe/nmx_xe_hmm.c",
         'DMA_ATTR_SKIP_CPU_SYNC | DMA_ATTR_NO_KERNEL_MAPPING);\n'
         '\tif (ret)\n'
         '\t\tgoto free_st;',
         'DMA_ATTR_SKIP_CPU_SYNC | DMA_ATTR_NO_KERNEL_MAPPING);\n'
         '\t/* BigSurf E-NMX-USERPTR-MAP-ERROR: FreeBSD dma_map_sgtable can return zero with no mapped entries on failure. */\n'
         '\tif (!ret && !userptr->sgt.nents)\n'
         '\t\tret = -EIO;\n'
         '\tif (ret)\n'
         '\t\tgoto free_st;',
         1, "reject an empty DMA mapping before publishing a nonempty userptr VMA", "#1031"),
    Edit("E-USERPTR-TAIL", SHIM + "override/xe/nmx_xe_hmm.c",
         '#include "xe_hmm.h"',
         '#include "../../../../glue/include/bsxe_stall.h" /* BigSurf E-USERPTR-TAIL: PID-scoped phase capture. */\n'
         '#include "xe_hmm.h"',
         1, "share raw-clock capture declarations", "#1031"),
    Edit("E-USERPTR-TAIL", SHIM + "override/xe/nmx_xe_hmm.c",
         '\tret = sg_alloc_table(&userptr->sgt, npages, GFP_KERNEL);',
         '\t/* BigSurf E-USERPTR-TAIL: keep allocation, page insertion and DMA ownership visible on the same import. */\n'
         '\tconst uint64_t sg_start = bsxe_stall_userptr_tick();\n'
         '\tret = sg_alloc_table(&userptr->sgt, npages, GFP_KERNEL);',
         1, "start after successful GUP", "#1031"),
    Edit("E-USERPTR-TAIL", SHIM + "override/xe/nmx_xe_hmm.c",
         '\tret = dma_map_sgtable(vm->xe->drm.dev,',
         '\tconst uint64_t dma_start = sg_start ? bsxe_stall_now() : 0; /* BigSurf E-USERPTR-TAIL: end of SG construction. */\n'
         '\tret = dma_map_sgtable(vm->xe->drm.dev,',
         1, "stamp the mapper call only during a capture", "#1031"),
    Edit("E-USERPTR-TAIL", SHIM + "override/xe/nmx_xe_hmm.c",
         '\tret = down_read_interruptible(&vm->userptr.notifier_lock);',
         '\tconst uint64_t dma_end = sg_start ? bsxe_stall_now() : 0; /* BigSurf E-USERPTR-TAIL: precedes publication locks. */\n'
         '\tret = down_read_interruptible(&vm->userptr.notifier_lock);',
         1, "separate DMA mapping from VMA publication", "#1031"),
    Edit("E-USERPTR-TAIL", SHIM + "override/xe/nmx_xe_hmm.c",
         '\tup_read(&vm->userptr.notifier_lock);\n'
         '\tkvfree(pages);\n'
         '\treturn 0;',
         '\tup_read(&vm->userptr.notifier_lock);\n'
         '\tkvfree(pages);\n'
         '\tif (sg_start) /* BigSurf E-USERPTR-TAIL: only successful published maps join a host-buffer import. */\n'
         '\t\tbsxe_stall_userptr_sg(sg_start, dma_start, dma_end, npages);\n'
         '\treturn 0;',
         1, "emit bounded phase timing on the successful map", "#1031"),
    # The userptr release puts its pages in batches, so the page registry is locked once per stripe, not per page.
    Edit("E-NMX-UNPIN-BATCH", SHIM + "override/xe/nmx_xe_hmm.c",
         "static void userptr_unpin(struct sg_table *st)\n"
         "{\n"
         "\tstruct scatterlist *sg;\n"
         "\tunsigned int i;\n"
         "\n"
         "\tfor_each_sg(st->sgl, sg, st->orig_nents, i)\n"
         "\t\tif (sg_page(sg) != NULL)\n"
         "\t\t\tput_page(sg_page(sg));\n"
         "}\n",
         "static void userptr_unpin(struct sg_table *st)\n"
         "{\n"
         "\t/* BigSurf E-NMX-UNPIN-BATCH: 16 pages to a nmx_user_pages_unpin call (bsdcompat/src/nmx_page.c), which locks\n"
         "\t * the page registry once per stripe among them instead of once per page, as nmx_user_pages_pin does */\n"
         "\tvoid nmx_user_pages_unpin(struct page **pages, int npages);\n"
         "\tstruct scatterlist *sg;\n"
         "\tstruct page *batch[16];\n"
         "\tunsigned int i;\n"
         "\tint n = 0;\n"
         "\n"
         "\tfor_each_sg(st->sgl, sg, st->orig_nents, i) {\n"
         "\t\tif (sg_page(sg) == NULL)\n"
         "\t\t\tcontinue;\n"
         "\t\tbatch[n++] = sg_page(sg);\n"
         "\t\tif (n == ARRAY_SIZE(batch)) {\n"
         "\t\t\tnmx_user_pages_unpin(batch, n);\n"
         "\t\t\tn = 0;\n"
         "\t\t}\n"
         "\t}\n"
         "\tif (n != 0)\n"
         "\t\tnmx_user_pages_unpin(batch, n);\n"
         "}\n",
         1, "release userptr pins in registry batches", "Linux release_pages, mm/swap.c"),
    Edit("E-USERPTR-BIND-TAIL", XE + "xe_vm.c",
         'put_vm:\n\txe_vm_put(vm);\nput_exec_queue:',
         'put_vm:\n'
         '\t/* BigSurf E-USERPTR-BIND-TAIL: one range gives the capture a page count that can be joined to GUP. */\n'
         '\tif (!err && bsxe_wt0 && args->num_binds == 1 && args->bind.op == DRM_XE_VM_BIND_OP_MAP_USERPTR)\n'
         '\t\tbsxe_stall_userptr_bind(bsxe_wt0, args->bind.range >> PAGE_SHIFT, bsxe_probe);\n'
         '\txe_vm_put(vm);\nput_exec_queue:',
         1, "export the successful single userptr bind completion", "#1031"),
    Edit("E-USERPTR-PT-TYPES", XE + "xe_vm_types.h",
         'struct xe_vma_ops {',
         'struct xe_vma_ops {\n'
         '\t/* BigSurf E-USERPTR-PT-TYPES: set only on the synchronous stack-owned userptr request. */\n'
         '\tstruct bsxe_bind_probe *bsxe_probe;',
         1, "carry the optional probe through synchronous PT preparation", "#1031"),
    Edit("E-USERPTR-PT-VM", XE + "xe_vm.c",
         'struct drm_xe_vm_bind_op *bind_ops;\n'
         '\tstruct xe_vma_ops vops;',
         'struct drm_xe_vm_bind_op *bind_ops;\n'
         '\tstruct xe_vma_ops vops;\n'
         '\t/* BigSurf E-USERPTR-PT-VM: early exits can reach put_vm without initializing vops. */\n'
         '\tstruct bsxe_bind_probe bsxe_storage, *bsxe_probe = NULL;',
         1, "keep the capture storage owned by this ioctl", "#1031"),
    Edit("E-USERPTR-PT-VM", XE + "xe_vm.c",
         '\terr = xe_vma_ops_alloc(&vops, args->num_binds > 1);',
         '\t/* BigSurf E-USERPTR-PT-VM: each boundary describes one tile and one successful parse. */\n'
         '\tif (xe->info.tile_count == 1 && args->num_binds == 1 &&\n'
         '\t    args->bind.op == DRM_XE_VM_BIND_OP_MAP_USERPTR)\n'
         '\t\tvops.bsxe_probe = bsxe_probe = bsxe_bind_probe_begin(&bsxe_storage);\n'
         '\terr = xe_vma_ops_alloc(&vops, args->num_binds > 1);',
         1, "arm after the successful parse has published its SG table", "#1031"),
    Edit("E-USERPTR-PT-VM", XE + "xe_vm.c",
         '\terr = vm_bind_ioctl_ops_execute(vm, &vops);',
         '\t/* BigSurf E-USERPTR-PT-VM: separate operation-array allocation from reservation locking. */\n'
         '\tif (bsxe_probe)\n'
         '\t\tbsxe_probe->execute = bsxe_stall_now();\n'
         '\terr = vm_bind_ioctl_ops_execute(vm, &vops);',
         1, "separate operation-array allocation from reservation locking", "#1031"),
    Edit("E-USERPTR-PT-VM", XE + "xe_vm.c",
         '\t\terr = xe_pt_update_ops_prepare(tile, vops);',
         '\t\t/* BigSurf E-USERPTR-PT-VM: allocation and PTE construction finish before publication. */\n'
         '\t\tif (vops->bsxe_probe)\n'
         '\t\t\tvops->bsxe_probe->prepare = bsxe_stall_now();\n'
         '\t\terr = xe_pt_update_ops_prepare(tile, vops);\n'
         '\t\tif (vops->bsxe_probe)\n'
         '\t\t\tvops->bsxe_probe->prepared = bsxe_stall_now();',
         1, "time PT preparation outside the entry loops", "#1031"),
    Edit("E-USERPTR-PT-PUBLISH", XE + "xe_pt.c",
         '\tfence = xe_migrate_update_pgtables(tile->migrate, &update);',
         '\t/* BigSurf E-USERPTR-PT-PUBLISH: a returned GPU fence marks submission, not GPU completion. */\n'
         '\tif (vops->bsxe_probe)\n'
         '\t\tvops->bsxe_probe->update = bsxe_stall_now();\n'
         '\tfence = xe_migrate_update_pgtables(tile->migrate, &update);\n'
         '\tif (vops->bsxe_probe)\n'
         '\t\tvops->bsxe_probe->updated = bsxe_stall_now();',
         1, "bound the synchronous CPU or GPU update", "#1031"),
    Edit("E-USERPTR-PT-PUBLISH", XE + "xe_pt.c",
         '\t\t\t\t  pt_update_ops->last, fence))\n'
         '\t\tdma_fence_wait(fence, false);',
         '\t\t\t\t  pt_update_ops->last, fence)) {\n'
         '\t\t/* BigSurf E-USERPTR-PT-PUBLISH: insertion failure is the synchronous range-fence fallback. */\n'
         '\t\tif (vops->bsxe_probe)\n'
         '\t\t\tvops->bsxe_probe->wait = bsxe_stall_now();\n'
         '\t\tdma_fence_wait(fence, false);\n'
         '\t\tif (vops->bsxe_probe)\n'
         '\t\t\tvops->bsxe_probe->waited = bsxe_stall_now();\n'
         '\t}',
         1, "retain the range-fence fallback and measure only an actual wait invocation", "#1031"),
    Edit("E-USERPTR-PT-MIGRATE", XE + "xe_migrate.c",
         '\t\tpt_update->job = NULL;\n'
         '\t\terr = ops->pre_commit(pt_update);',
         '\t\tpt_update->job = NULL;\n'
         '\t\terr = ops->pre_commit(pt_update);\n'
         '\t\t/* BigSurf E-USERPTR-PT-MIGRATE: separate notifier and dependency checks from CPU PTE publication. */\n'
         '\t\tif (pt_update->vops->bsxe_probe)\n'
         '\t\t\tpt_update->vops->bsxe_probe->checked = bsxe_stall_now();',
         1, "separate notifier and dependency checks from CPU PTE publication", "#1031"),
    Edit("E-USERPTR-PT-MIGRATE", XE + "xe_migrate.c",
         '\treturn __xe_migrate_update_pgtables(m, pt_update, pt_update_ops);',
         '\t/* BigSurf E-USERPTR-PT-MIGRATE: only a CPU refusal for ETIME selects GPU submission. */\n'
         '\tif (pt_update->vops->bsxe_probe)\n'
         '\t\tpt_update->vops->bsxe_probe->gpu = bsxe_stall_now();\n'
         '\treturn __xe_migrate_update_pgtables(m, pt_update, pt_update_ops);',
         1, "only a CPU refusal for ETIME selects GPU submission", "#1031"),
    # The chunk pool as Linux's buddy allocator: power-of-two blocks with merge on free, contiguous 2 MiB chunks
    # from a refill worker, TTM's opportunistic orders served from the blocks (E-NMX-OWN's filing row moved into
    # pool_file_locked).
    Edit("E-NMX-BUDDY", SHIM + "bsdcompat/src/nmx_page.c",
         " *   - single pages come from 2 MB chunks of wired kernel memory (nmx_xnu_mem_alloc), carved page by page and\n"
         " *     recycled through a free list; a chunk is returned to the system when all its pages are free again;\n"
         " *   - multi-page, 32-bit-DMA, or explicitly contiguous requests get one physically contiguous run of their own.\n"
         " * Every page is registered by physical page number, so PHYS_TO_VM_PAGE and PHYS_TO_DMAP work for all of them.\n"
         " * Pages start wired once (ref_count 1); the last unwire frees them, which is LinuxKPI's put_page/__free_page rule.\n"
         " * A physical address the port never allocated (kmalloc memory reached through virt_to_page, GPU BAR pages) gets a\n"
         " * \"fictitious\" record on demand; those carry no backing allocation and are never freed to a pool.\n"
         " */\n",
         " *   - single pages, and the opportunistic higher orders TTM asks for, come from a pool of 2 MB chunks of wired kernel\n"
         " *     memory (nmx_xnu_mem_alloc), handed out as power-of-two blocks of consecutive pages and merged again when\n"
         " *     freed; a refill worker takes physically contiguous chunks ahead of need and gives wholly free chunks back to\n"
         " *     xnu when more than a watermark of them are idle;\n"
         " *   - other multi-page, 32-bit-DMA, or explicitly contiguous requests get one physically contiguous run of their own.\n"
         " * Every page is registered by physical page number, so PHYS_TO_VM_PAGE and PHYS_TO_DMAP work for all of them.\n"
         " * Pages start wired once (ref_count 1); the last unwire frees them, which is LinuxKPI's put_page/__free_page rule.\n"
         " * A physical address the port never allocated (kmalloc memory reached through virt_to_page, GPU BAR pages) gets a\n"
         " * \"fictitious\" record on demand; those carry no backing allocation and are never freed to a pool.\n"
         " */\n"
         "/* BigSurf E-NMX-BUDDY: the pool's blocks and its refill worker are the pool functions before vm_page_wire */\n",
         1, "the file's allocation summary names the pool's blocks", "Linux mm/page_alloc.c buddy allocator, drivers/gpu/drm/ttm/ttm_pool.c ttm_pool_alloc"),
    Edit("E-NMX-BUDDY", SHIM + "bsdcompat/src/nmx_page.c",
         "#include \"nmx_xnu.h\"\n",
         "#include \"nmx_xnu.h\"\n"
         "#include <kern/clock.h>   /* BigSurf E-NMX-BUDDY: clock_interval_to_deadline, the refill worker's backoff */\n",
         1, "the refill worker's backoff deadline", "Linux mm/page_alloc.c buddy allocator, drivers/gpu/drm/ttm/ttm_pool.c ttm_pool_alloc"),
    Edit("E-NMX-BUDDY", SHIM + "bsdcompat/src/nmx_page.c",
         "enum backing_kind { BK_CHUNK = 1, BK_RUN = 2, BK_FICTITIOUS = 3 };\n",
         "enum backing_kind { BK_CHUNK = 1, BK_RUN = 2, BK_FICTITIOUS = 3 };\n"
         "\n"
         "/* BigSurf E-NMX-BUDDY: the chunk pool hands out power-of-two blocks of physically consecutive pages, as Linux's buddy\n"
         " * allocator does (mm/page_alloc.c), so TTM's opportunistic high orders (ttm_pool_alloc) get 64 KiB and 2 MiB runs\n"
         " * that xe can map with 64 KiB and 2 MiB entries. The constants:\n"
         " * - POOL_RESERVE: 2 MiB chunks the refill worker takes at start, while xnu's memory is unfragmented. 1 GiB is below\n"
         " *   the 1.3-2.9 GiB the pool held 12-13 minutes into a desktop session (Surface Laptop 7, 32 GiB, macOS 25G241), so it\n"
         " *   wires nothing the pool would not soon hold anyway; the 6-9 GiB a day-long session reaches is left to the worker.\n"
         " * - POOL_LOW: free 2 MiB blocks under which an allocation wakes the worker. 32 (64 MiB) is more than one 5120x2880\n"
         " *   framebuffer (28 blocks), so such a BO still finds whole blocks while the worker refills.\n"
         " * - POOL_HIGH: the worker refills to 64 free blocks, so it runs in batches, and the watermark keeps at most 128 MiB of\n"
         " *   whole blocks unused.\n"
         " * - POOL_BACKOFF_MIN_MS / MAX: after xnu refuses a contiguous chunk the worker waits 1 s, doubling to 64 s while\n"
         " *   refusals go on: a refused search walks physical memory under xnu's page-queue lock for ~350 ms (linux_alloc_pages).\n"
         " * - POOL_RELEASE: free 2 MiB blocks above which the worker gives wholly free whole chunks back to xnu, down to this\n"
         " *   count (pool_release). Twice POOL_HIGH: a refill stops at POOL_HIGH, below it, and a release stops here, above\n"
         " *   POOL_LOW, so neither can start the other; the 64 blocks between them take the frees of two 5120x2880\n"
         " *   framebuffers without a release. Whole chunks go only while more than POOL_RESERVE of them remain.\n"
         " * - POOL_FALLBACK_PAGES: free pages of every order under which the worker files a plain chunk while xnu refuses\n"
         " *   contiguous ones (pool_fallback), at most one a tick. A plain chunk only keeps order-0 requests off xnu: when the\n"
         " *   pool has no free page, single_alloc takes a plain chunk itself on the allocating thread. 1024 pages (two chunks)\n"
         " *   leaves one chunk's worth for the second until the next tick after the one filed now is taken.\n"
         " * - POOL_PLAIN_RELEASE: free pages of every order at or above which wholly free plain chunks go back to xnu. A\n"
         " *   release takes 512 free pages and a fallback adds 512, so with POOL_FALLBACK_PAGES + 2 * CHUNK_PAGES neither\n"
         " *   leaves the count where the other is due: after a fallback it is below 1536, after a release at least 1536.\n"
         " * - POOL_TICK_MS: the worker's tick (pool_tick), which it runs whatever it waits for.\n"
         " * - POOL_LOWMEM_PAGES: xnu free pages (vm.page_free_count) under which the tick runs the vm_lowmem handlers\n"
         " *   (pool_tick). 32768 pages is 128 MiB, 0.4% of a 32 GiB Surface Laptop 7, which shows millions of free pages\n"
         " *   in normal use and locked up at about 1000 (macOS 25G241). xnu's pageout daemon aims at no more than 4000 free\n"
         " *   pages (VM_PAGE_FREE_TARGET_LIMIT, osfmk/vm/vm_pageout.c), so a count below it means xnu is already\n"
         " *   reclaiming; the threshold sits eight times higher because a once-a-second poll has to act before the count\n"
         " *   gets there, not after.\n"
         " * - POOL_LOWMEM_TICKS: ticks (seconds) at least between two vm_lowmem calls. TTM's shrinker frees about one pooled\n"
         " *   block per 512 pooled pages per call (LinuxKPI shrinker_shrink), so while memory stays short the calls repeat,\n"
         " *   as kswapd's do on Linux; 5 s bounds the tick's time in them when the count sits low for reasons the GPU does not\n"
         " *   cause, such as a full file cache.\n"
         " * - POOL_RELEASE_TICKS: ticks between two checks for chunks to release outside low memory.\n"
         " */\n"
         "#define POOL_ORDERS 10                     /* blocks of 2^0 .. 2^9 pages: 4 KiB .. 2 MiB, a whole chunk */\n"
         "/* the free_bits bit of block j of order k: order 0 has bits 0..511, order 1 512..767, ..., order 9 bit 1022 */\n"
         "#define POOL_BIT(k, j) (2u * CHUNK_PAGES - (2u * CHUNK_PAGES >> (k)) + (j))\n"
         "#define POOL_RESERVE 512\n"
         "#define POOL_LOW 32\n"
         "#define POOL_HIGH 64\n"
         "#define POOL_BACKOFF_MIN_MS 1000u\n"
         "#define POOL_BACKOFF_MAX_MS 64000u\n"
         "#define POOL_RELEASE 128\n"
         "#define POOL_LOWMEM_PAGES 32768u\n"
         "#define POOL_LOWMEM_TICKS 5u\n"
         "#define POOL_RELEASE_TICKS 10u\n"
         "#define POOL_FALLBACK_PAGES 1024u\n"
         "#define POOL_PLAIN_RELEASE (POOL_FALLBACK_PAGES + 2 * CHUNK_PAGES)\n"
         "#define POOL_TICK_MS 1000u\n"
         "_Static_assert(POOL_FALLBACK_PAGES + CHUNK_PAGES < POOL_PLAIN_RELEASE, \"a fallback and a release would start each other\");\n"
         "_Static_assert(POOL_LOW < POOL_HIGH && POOL_HIGH < POOL_RELEASE, \"refill and release would start each other\");\n",
         1, "block orders and the pool's watermarks", "Linux mm/page_alloc.c buddy allocator, drivers/gpu/drm/ttm/ttm_pool.c ttm_pool_alloc"),
    Edit("E-NMX-BUDDY", SHIM + "bsdcompat/src/nmx_page.c",
         "    struct vm_page pages[];                /* BK_CHUNK / BK_RUN: one record per page */\n",
         "    /* BigSurf E-NMX-BUDDY: BK_CHUNK, under pg_lock. Bit POOL_BIT(k, j) set: pages [j << k, (j + 1) << k) are one free\n"
         "     * block. Every free page of the chunk lies in exactly one set block; a page handed out or held lies in none. */\n"
         "    uint64_t free_bits[2 * CHUNK_PAGES / 64];\n"
         "    uint16_t free_n[POOL_ORDERS];          /* set bits per order */\n"
         "    u_int slot;                            /* index in pool_slot and the pool_has bitmaps */\n"
         "    u_int whole;                           /* one 2 MiB-aligned physical run: pages[i] is page 0's page + i */\n"
         "    struct backing *chunk_prev;            /* BK_CHUNK: the chunk before it on the chunk list (next), pg_lock */\n"
         "    struct vm_page pages[];                /* BK_CHUNK / BK_RUN: one record per page */\n",
         1, "a chunk's free blocks by order", "Linux mm/page_alloc.c buddy allocator, drivers/gpu/drm/ttm/ttm_pool.c ttm_pool_alloc"),
    Edit("E-NMX-BUDDY", SHIM + "bsdcompat/src/nmx_page.c",
         "static struct vm_page *free_pages;         /* free single pages, linked through plinks.s.ss */\n"
         "static u_int free_count;\n",
         "/* BigSurf E-NMX-BUDDY: the pool's free blocks (the pool functions before vm_page_wire), under pg_lock. Every chunk has\n"
         " * a slot: a chunk that is one aligned 2 MiB run the slot of its address (page number / CHUNK_PAGES, below\n"
         " * pool_ram_slots), any other chunk a spill slot after those: one a released chunk left, else the next unused one.\n"
         " * pool_has holds per order one bit per slot whose chunk has a free block of that order (pool_words words), and\n"
         " * after them one bit per non-zero word (pool_top_words), so the lowest such slot, the lowest address, is found in\n"
         " * two steps. */\n"
         "static struct backing **pool_slot;         /* chunk in each slot; NULL when none */\n"
         "static uint64_t *pool_has;                 /* POOL_ORDERS x (pool_words + pool_top_words) */\n"
         "static u_int pool_ram_slots, pool_slots, pool_words, pool_top_words, pool_spill;\n"
         "static u_int *pool_spill_free, pool_spill_nfree;   /* spill slots released chunks left, reused first */\n"
         "static u_int pool_whole_chunks;            /* chunks in the pool that are one aligned 2 MiB run */\n"
         "static uint64_t pool_free_blocks[POOL_ORDERS];\n"
         "static u_int pool_reserve_left;            /* chunks of POOL_RESERVE the worker has still to take */\n"
         "static int pool_kicked = 1;                /* the worker was woken, or is running, since it last went to sleep */\n"
         "static int pool_exiting;                   /* unload: the worker stops */\n"
         "static int pool_release_asked;             /* pool_tick asks the worker for a release pass: 1, 2 low memory */\n"
         "/* chunks the pool took: contiguous ones (the worker), plain ones the worker took when xnu refused a contiguous one\n"
         " * and free pages ran short, plain ones an allocating thread took when the pool was empty; chunks in the pool now;\n"
         " * chunks given back to xnu, wholly free chunks kept because a page was still in use when released (pool_release);\n"
         " * vm_lowmem calls (pool_tick) */\n"
         "enum { POOL_REFILLS, POOL_FALLBACKS, POOL_GROWS, POOL_CHUNKS, POOL_RELEASES, POOL_RELEASE_BUSY, POOL_LOWMEM,\n"
         "       POOL_STATS };\n"
         "static uint64_t pool_stats[POOL_STATS];\n"
         "static struct vm_page *pool_take_locked(unsigned order);\n"
         "static void pool_put_locked(struct vm_page *m);\n"
         "static int pool_layout(struct backing *bk);\n"
         "static int pool_add(struct backing *bk, int stat);\n"
         "static int pool_start(vm_paddr_t bound);\n"
         "static void pool_stop(void);\n"
         "static void pool_fini(void);\n",
         1, "the pool's free blocks by order and slot", "Linux mm/page_alloc.c buddy allocator, drivers/gpu/drm/ttm/ttm_pool.c ttm_pool_alloc"),
    Edit("E-NMX-BUDDY", SHIM + "bsdcompat/src/nmx_page.c",
         "        struct vm_page *m = free_pages;\n"
         "        if (m) {\n"
         "            free_pages = (struct vm_page *)(uintptr_t)m->plinks.s.ss.sle_next;\n"
         "            free_count--;\n"
         "            ((struct backing *)m->nmx_alloc)->live++;\n"
         "            pages_live++;\n",
         "        /* BigSurf E-NMX-BUDDY: the lowest page of the smallest free block, counted as handed out */\n"
         "        struct vm_page *m = pool_take_locked(0);\n"
         "        if (m) {\n",
         1, "single pages from the smallest free block", "Linux mm/page_alloc.c buddy allocator, drivers/gpu/drm/ttm/ttm_pool.c ttm_pool_alloc"),
    Edit("E-NMX-BUDDY", SHIM + "bsdcompat/src/nmx_page.c",
         "        lck_spin_lock(pg_lock);\n"
         "        bk->next = chunks;\n"
         "        chunks = bk;\n"
         "        for (size_t i = 0; i < bk->npages; i++) {\n"
         "            bk->pages[i].plinks.s.ss.sle_next = free_pages;\n"
         "            free_pages = &bk->pages[i];\n"
         "            free_count++;\n"
         "        }\n"
         "        lck_spin_unlock(pg_lock);\n",
         "        /* BigSurf E-NMX-BUDDY: the pool was empty: a plain chunk, never a contiguous one on an allocating thread\n"
         "         * (linux_alloc_pages), is filed as the aligned runs it holds */\n"
         "        if (pool_add(bk, POOL_GROWS) != 0)\n"
         "            return NULL;\n",
         1, "a plain chunk on an empty pool is filed as blocks", "Linux mm/page_alloc.c buddy allocator, drivers/gpu/drm/ttm/ttm_pool.c ttm_pool_alloc"),
    Edit("E-NMX-BUDDY", SHIM + "bsdcompat/src/nmx_page.c",
         "    if (backing_register(bk) != 0) {\n",
         "    /* BigSurf E-NMX-BUDDY: a chunk's records in block order, before the registry points at them */\n"
         "    if (kind == BK_CHUNK && pool_layout(bk) != 0) {\n"
         "        nmx_xnu_mem_free(bk->handle);\n"
         "        free(bk, M_NMXPAGE);\n"
         "        return NULL;\n"
         "    }\n"
         "    if (backing_register(bk) != 0) {\n",
         1, "a chunk's records sorted into aligned runs", "Linux mm/page_alloc.c buddy allocator, drivers/gpu/drm/ttm/ttm_pool.c ttm_pool_alloc"),
    Edit("E-NMX-BUDDY", SHIM + "bsdcompat/src/nmx_page.c",
         "        m->plinks.s.ss.sle_next = free_pages;\n"
         "        free_pages = m;\n"
         "        free_count++;\n",
         "        pool_put_locked(m);   /* BigSurf E-NMX-BUDDY: merged with its free buddies */\n",
         1, "a freed page merges with its buddies", "Linux mm/page_alloc.c buddy allocator, drivers/gpu/drm/ttm/ttm_pool.c ttm_pool_alloc"),
    Edit("E-NMX-BUDDY", SHIM + "bsdcompat/src/nmx_page.c",
         "void vm_page_wire(vm_page_t m)\n",
         "/* BigSurf E-NMX-BUDDY: the pool's free blocks.\n"
         " * Linux's buddy allocator (mm/page_alloc.c: __rmqueue_smallest, expand, __free_one_page) over the pool's chunks:\n"
         " * - allocation (pool_take_locked) takes the smallest order that has a free block of at least the size asked for, in\n"
         " *   the lowest slot and at the lowest index, keeps the lower half and files the upper halves it does not hand out;\n"
         " * - a freed page (pool_put_locked) merges with its buddy while the buddy is one free block of the same order in the\n"
         " *   same chunk, and the two halves are physically adjacent with the merged block aligned to its size;\n"
         " * - a new chunk's records are laid out (pool_layout) so that every aligned run of its pages starts at a record index\n"
         " *   aligned to its size: a block is pages[i .. i + 2^k), which __free_pages and TTM's per-order pools walk as page + i.\n"
         " * Differences from Linux: the pool is a private reserve of chunks this kext took from xnu (a kext cannot reach xnu's\n"
         " * free lists or its compaction); contiguous chunks are taken only by the refill worker, never by an allocating thread;\n"
         " * and pages come back one at a time (LinuxKPI's __free_pages frees each page of a block, and a page a GPU entry still\n"
         " * names is held back alone by nmx_own_leave), which merges to the same blocks as Linux's whole-block free.\n"
         " * Chunks other than the reserve come only when the pool runs short, and go back to xnu whole, one wholly free chunk\n"
         " * at a time, above a watermark (pool_release), where Linux's buddy allocator frees into the system's own lists.\n"
         " */\n"
         "static uint64_t *pool_has_words(unsigned k)\n"
         "{\n"
         "    return pool_has + (size_t)k * (pool_words + pool_top_words);\n"
         "}\n"
         "\n"
         "static void pool_has_set(unsigned k, u_int s)\n"
         "{\n"
         "    uint64_t *w = pool_has_words(k);\n"
         "    w[s / 64] |= 1ULL << (s % 64);\n"
         "    w[pool_words + s / 4096] |= 1ULL << (s / 64 % 64);\n"
         "}\n"
         "\n"
         "static void pool_has_clear(unsigned k, u_int s)\n"
         "{\n"
         "    uint64_t *w = pool_has_words(k);\n"
         "    w[s / 64] &= ~(1ULL << (s % 64));\n"
         "    if (w[s / 64] == 0)\n"
         "        w[pool_words + s / 4096] &= ~(1ULL << (s / 64 % 64));\n"
         "}\n"
         "\n"
         "/* the lowest slot whose chunk has a free block of order k; -1 when none has */\n"
         "static int pool_has_first(unsigned k)\n"
         "{\n"
         "    const uint64_t *w = pool_has_words(k);\n"
         "    for (u_int t = 0; t < pool_top_words; t++) {\n"
         "        if (w[pool_words + t] == 0)\n"
         "            continue;\n"
         "        u_int i = t * 64 + (u_int)__builtin_ctzll(w[pool_words + t]);\n"
         "        return (int)(i * 64 + (u_int)__builtin_ctzll(w[i]));\n"
         "    }\n"
         "    return -1;\n"
         "}\n"
         "\n"
         "static int pool_block_free(const struct backing *c, unsigned k, u_int j)\n"
         "{\n"
         "    u_int b = POOL_BIT(k, j);\n"
         "    return (int)(c->free_bits[b / 64] >> (b % 64)) & 1;\n"
         "}\n"
         "\n"
         "static void pool_block_add(struct backing *c, unsigned k, u_int j)\n"
         "{\n"
         "    u_int b = POOL_BIT(k, j);\n"
         "    c->free_bits[b / 64] |= 1ULL << (b % 64);\n"
         "    if (c->free_n[k]++ == 0)\n"
         "        pool_has_set(k, c->slot);\n"
         "    pool_free_blocks[k]++;\n"
         "}\n"
         "\n"
         "static void pool_block_del(struct backing *c, unsigned k, u_int j)\n"
         "{\n"
         "    u_int b = POOL_BIT(k, j);\n"
         "    c->free_bits[b / 64] &= ~(1ULL << (b % 64));\n"
         "    if (--c->free_n[k] == 0)\n"
         "        pool_has_clear(k, c->slot);\n"
         "    pool_free_blocks[k]--;\n"
         "}\n"
         "\n"
         "/* the lowest free block of order k in c, which has one (c->free_n[k] > 0) */\n"
         "static u_int pool_block_first(const struct backing *c, unsigned k)\n"
         "{\n"
         "    u_int lo = POOL_BIT(k, 0), end = lo + (CHUNK_PAGES >> k);\n"
         "    for (u_int b = lo; b < end; b = (b | 63) + 1) {\n"
         "        uint64_t w = c->free_bits[b / 64] >> (b % 64);\n"
         "        if (end - b < 64)\n"
         "            w &= (1ULL << (end - b)) - 1;\n"
         "        if (w != 0)\n"
         "            return b + (u_int)__builtin_ctzll(w) - lo;\n"
         "    }\n"
         "    return 0;\n"
         "}\n"
         "\n"
         "/* wakes the refill worker (pool_thread_main); safe with pg_lock held and interrupts off, as thread_wakeup is from\n"
         " * interrupt context */\n"
         "static void pool_kick(void)\n"
         "{\n"
         "    thread_wakeup_prim((event_t)&pool_kicked, FALSE, THREAD_AWAKENED);\n"
         "}\n"
         "\n"
         "/*\n"
         " * A free block of 2^order pages, counted as handed out (its chunk's live count and pages_live), its first record\n"
         " * returned; NULL when the pool has no free block of that order or larger. Under pg_lock; never sleeps and never calls\n"
         " * xnu. Wakes the refill worker once when fewer than POOL_LOW free 2 MiB blocks are left.\n"
         " */\n"
         "static struct vm_page *pool_take_locked(unsigned order)\n"
         "{\n"
         "    struct vm_page *m = NULL;\n"
         "    for (unsigned k = order; k < POOL_ORDERS; k++) {\n"
         "        int s = pool_has_first(k);\n"
         "        if (s < 0)\n"
         "            continue;\n"
         "        struct backing *c = pool_slot[s];\n"
         "        u_int i = pool_block_first(c, k) << k;\n"
         "        pool_block_del(c, k, i >> k);\n"
         "        while (k > order) {   /* expand(): the lower half goes on, the upper half is filed */\n"
         "            k--;\n"
         "            pool_block_add(c, k, (i >> k) + 1);\n"
         "        }\n"
         "        c->live += 1u << order;\n"
         "        pages_live += 1u << order;\n"
         "        m = &c->pages[i];\n"
         "        break;\n"
         "    }\n"
         "    if (!pool_kicked && pool_free_blocks[POOL_ORDERS - 1] < POOL_LOW) {\n"
         "        pool_kicked = 1;\n"
         "        pool_kick();\n"
         "    }\n"
         "    return m;\n"
         "}\n"
         "\n"
         "/*\n"
         " * Page m of a chunk is free again (page_free_now dropped its live counts), under pg_lock. It merges upwards while its\n"
         " * buddy is one free block of the same order; in a chunk that is not one physical run (whole == 0) the merged block\n"
         " * must also be one run aligned to its size, which a buddy of the record array need not be.\n"
         " */\n"
         "static void pool_put_locked(struct vm_page *m)\n"
         "{\n"
         "    struct backing *c = m->nmx_alloc;\n"
         "    u_int i = (u_int)(m - c->pages);\n"
         "    unsigned k = 0;\n"
         "    for (; k < POOL_ORDERS - 1; k++) {\n"
         "        u_int b = i ^ (1u << k);\n"
         "        if (!pool_block_free(c, k, b >> k))\n"
         "            break;\n"
         "        u_int lo = i & b;\n"
         "        if (!c->whole) {\n"
         "            vm_paddr_t p = page_pfn(&c->pages[lo]);\n"
         "            if ((p & ((2u << k) - 1)) != 0 || page_pfn(&c->pages[lo | (1u << k)]) != p + (1u << k))\n"
         "                break;\n"
         "        }\n"
         "        pool_block_del(c, k, b >> k);\n"
         "        i = lo;\n"
         "    }\n"
         "    pool_block_add(c, k, i >> k);\n"
         "}\n"
         "\n"
         "struct pool_pa {\n"
         "    vm_paddr_t pa;\n"
         "    void *kva;\n"
         "};\n"
         "\n"
         "static int pool_pa_cmp(const void *a, const void *b)\n"
         "{\n"
         "    vm_paddr_t x = ((const struct pool_pa *)a)->pa, y = ((const struct pool_pa *)b)->pa;\n"
         "    return x < y ? -1 : x > y;\n"
         "}\n"
         "\n"
         "/* the order of the aligned run at t[i] of pages sorted by address: the largest k with t[i]'s page aligned to 2^k and\n"
         " * t[i .. i + 2^k) consecutive pages */\n"
         "static unsigned pool_run_order(const struct pool_pa *t, u_int i)\n"
         "{\n"
         "    vm_paddr_t p = t[i].pa >> PAGE_SHIFT;\n"
         "    unsigned k = 0;\n"
         "    while (k < POOL_ORDERS - 1 && (p & ((2u << k) - 1)) == 0 && i + (2u << k) <= CHUNK_PAGES) {\n"
         "        for (u_int n = i + (1u << k); n < i + (2u << k); n++)\n"
         "            if (t[n].pa >> PAGE_SHIFT != p + (n - i))\n"
         "                return k;\n"
         "        k++;\n"
         "    }\n"
         "    return k;\n"
         "}\n"
         "\n"
         "/*\n"
         " * A new chunk's records, before backing_register: its pages sorted by physical address and cut into aligned runs\n"
         " * (pool_run_order), the runs placed largest first. Each run then starts at a record index aligned to its size,\n"
         " * because every run placed before it is a larger power of two, and pool_put_locked can form it as a block. A chunk xnu\n"
         " * gave as one aligned 2 MiB run comes out as pages[i] = page 0 + i, whole. A run's records name their own kernel\n"
         " * addresses, which are not consecutive in a plain chunk: a block is walked page by page (page_address of each). 0 or\n"
         " * ENOMEM.\n"
         " */\n"
         "static int pool_layout(struct backing *bk)\n"
         "{\n"
         "    struct pool_pa *t = malloc(sizeof(*t) * CHUNK_PAGES, M_NMXPAGE, M_WAITOK);\n"
         "    if (t == NULL)\n"
         "        return ENOMEM;\n"
         "    for (u_int i = 0; i < CHUNK_PAGES; i++) {\n"
         "        t[i].pa = bk->pages[i].phys_addr;\n"
         "        t[i].kva = bk->pages[i].nmx_kva;\n"
         "    }\n"
         "    qsort(t, CHUNK_PAGES, sizeof(*t), pool_pa_cmp);\n"
         "    u_int at = 0;\n"
         "    for (int k = POOL_ORDERS - 1; k >= 0; k--) {\n"
         "        for (u_int i = 0; i < CHUNK_PAGES;) {\n"
         "            unsigned r = pool_run_order(t, i);\n"
         "            for (u_int n = 0; r == (unsigned)k && n < (1u << r); n++)\n"
         "                page_record_init(&bk->pages[at++], bk, t[i + n].pa, t[i + n].kva);\n"
         "            i += 1u << r;\n"
         "        }\n"
         "    }\n"
         "    bk->whole = (t[0].pa >> PAGE_SHIFT) % CHUNK_PAGES == 0 &&\n"
         "                t[CHUNK_PAGES - 1].pa == t[0].pa + (vm_paddr_t)(CHUNK_PAGES - 1) * PAGE_SIZE;\n"
         "    free(t, M_NMXPAGE);\n"
         "    return 0;\n"
         "}\n"
         "\n"
         "/* a new chunk's pages become free blocks, and the chunk joins the chunk list; under pg_lock. ENOSPC when no slot is\n"
         " * left, which needs more chunks outside the registry's table than it has 2 MiB slots (pool_init) */\n"
         "static int pool_file_locked(struct backing *bk)\n"
         "{\n"
         "    u_int s = (u_int)(page_pfn(&bk->pages[0]) / CHUNK_PAGES);\n"
         "    if (!bk->whole || s >= pool_ram_slots || pool_slot[s] != NULL) {\n"
         "        if (pool_spill_nfree != 0)\n"
         "            s = pool_spill_free[--pool_spill_nfree];\n"
         "        else if (pool_spill >= pool_slots - pool_ram_slots)\n"
         "            return ENOSPC;\n"
         "        else\n"
         "            s = pool_ram_slots + pool_spill++;\n"
         "    }\n"
         "    bk->slot = s;\n"
         "    pool_slot[s] = bk;\n"
         "    bk->chunk_prev = NULL;\n"
         "    if (chunks != NULL)\n"
         "        chunks->chunk_prev = bk;\n"
         "    bk->next = chunks;\n"
         "    chunks = bk;\n"
         "    pool_stats[POOL_CHUNKS]++;\n"
         "    pool_whole_chunks += bk->whole;\n"
         "    for (u_int i = 0; i < CHUNK_PAGES; i++)\n"
         "        nmx_own_pooled(&bk->pages[i]);   /* E-NMX-OWN: free, owned by nobody */\n"
         "    if (bk->whole)\n"
         "        pool_block_add(bk, POOL_ORDERS - 1, 0);\n"
         "    else\n"
         "        for (u_int i = 0; i < CHUNK_PAGES; i++)\n"
         "            pool_put_locked(&bk->pages[i]);\n"
         "    return 0;\n"
         "}\n"
         "\n"
         "/* a new chunk from backing_alloc into the pool, counted in pool_stats[stat]; a chunk with no slot goes back to xnu.\n"
         " * 0 or ENOSPC. */\n"
         "static int pool_add(struct backing *bk, int stat)\n"
         "{\n"
         "    lck_spin_lock(pg_lock);\n"
         "    int err = pool_file_locked(bk);\n"
         "    if (err == 0) {\n"
         "        pool_stats[stat]++;\n"
         "        if (stat == POOL_REFILLS && pool_reserve_left != 0)\n"
         "            pool_reserve_left--;\n"
         "    }\n"
         "    lck_spin_unlock(pg_lock);\n"
         "    if (err != 0)\n"
         "        backing_release(bk);\n"
         "    return err;\n"
         "}\n"
         "\n"
         "/* one chunk from xnu for the refill worker: contiguous and 2 MiB aligned for POOL_REFILLS, plain for POOL_FALLBACKS.\n"
         " * nmx_xnu_mem_alloc asks IOBufferMemoryDescriptor for kIOMemoryPhysicallyContiguous with a physical mask whose low 21\n"
         " * bits are clear, which xnu turns into a 2 MiB alignment (IOBufferMemoryDescriptor::initWithPhysicalMask) and a\n"
         " * kmem_alloc_contig whose page-number mask keeps the first page 512-aligned. 0, ENOMEM or ENOSPC. */\n"
         "static int pool_grow(int stat)\n"
         "{\n"
         "    int contiguous = stat == POOL_REFILLS;\n"
         "    struct backing *bk = backing_alloc(BK_CHUNK, CHUNK_PAGES, contiguous, 0,\n"
         "                                       contiguous ? CHUNK_PAGES * PAGE_SIZE : PAGE_SIZE);\n"
         "    if (bk == NULL)\n"
         "        return ENOMEM;\n"
         "    return pool_add(bk, stat);\n"
         "}\n"
         "\n"
         "/* the pool's free pages, of every order, under pg_lock */\n"
         "static uint64_t pool_free_total_locked(void)\n"
         "{\n"
         "    uint64_t n = 0;\n"
         "    for (unsigned k = 0; k < POOL_ORDERS; k++)\n"
         "        n += pool_free_blocks[k] << k;\n"
         "    return n;\n"
         "}\n"
         "\n"
         "/* on the worker while xnu refuses contiguous chunks: one plain chunk, filed as the aligned runs it holds, when the\n"
         " * reserve is taken and the pool's free pages are under POOL_FALLBACK_PAGES; nothing otherwise, so no chunk is wired\n"
         " * ahead of demand */\n"
         "static void pool_fallback(void)\n"
         "{\n"
         "    lck_spin_lock(pg_lock);\n"
         "    const int due = !pool_exiting && pool_reserve_left == 0 && pool_free_total_locked() < POOL_FALLBACK_PAGES;\n"
         "    lck_spin_unlock(pg_lock);\n"
         "    if (due)\n"
         "        (void)pool_grow(POOL_FALLBACKS);\n"
         "}\n"
         "\n"
         "/*\n"
         " * One pass of the refill worker (pool_thread_main): contiguous chunks while the start reserve is not all taken or\n"
         " * fewer than POOL_HIGH free 2 MiB blocks are left. When xnu refuses one, the reserve ends, a plain chunk is filed if\n"
         " * pool_fallback finds one due, and 1 is returned so that the worker waits before searching again; else 0.\n"
         " */\n"
         "static int pool_refill(void)\n"
         "{\n"
         "    for (;;) {\n"
         "        lck_spin_lock(pg_lock);\n"
         "        int more = !pool_exiting && (pool_reserve_left != 0 || pool_free_blocks[POOL_ORDERS - 1] < POOL_HIGH);\n"
         "        lck_spin_unlock(pg_lock);\n"
         "        if (!more)\n"
         "            return 0;\n"
         "        if (pool_grow(POOL_REFILLS) == 0)\n"
         "            continue;\n"
         "        lck_spin_lock(pg_lock);\n"
         "        pool_reserve_left = 0;\n"
         "        lck_spin_unlock(pg_lock);\n"
         "        pool_fallback();\n"
         "        return 1;\n"
         "    }\n"
         "}\n"
         "\n"
         "/*\n"
         " * LinuxKPI's alloc_pages for an opportunistic order above 0 (linux_alloc_pages: __GFP_NORETRY without GFP_DMA32; TTM\n"
         " * asks from order 10 down): one free block of the pool, 2^order pages at consecutive physical addresses aligned to\n"
         " * the block's size, each page wired once as vm_page_alloc_noobj's are. NULL at once when the pool has no block that\n"
         " * large, order 10 and above always (the largest block is a 2 MiB chunk). Never sleeps and never calls xnu, so it is\n"
         " * safe wherever alloc_pages with __GFP_NORETRY is. The pages are freed one by one (__free_pages).\n"
         " */\n"
         "vm_page_t nmx_page_alloc_block(unsigned int order, int req);\n"
         "vm_page_t nmx_page_alloc_block(unsigned int order, int req)\n"
         "{\n"
         "    if (order >= POOL_ORDERS)\n"
         "        return NULL;\n"
         "    /* a refusal needs no lock when no block of this order or larger is free; a block freed meanwhile is missed and the\n"
         "     * caller takes a smaller order, as it would after a refusal */\n"
         "    int any = 0;\n"
         "    for (unsigned k = order; k < POOL_ORDERS && !any; k++)\n"
         "        any = __atomic_load_n(&pool_free_blocks[k], __ATOMIC_RELAXED) != 0;\n"
         "    if (!any)\n"
         "        return NULL;\n"
         "    lck_spin_lock(pg_lock);\n"
         "    struct vm_page *m = pool_take_locked(order);\n"
         "    lck_spin_unlock(pg_lock);\n"
         "    if (m == NULL)\n"
         "        return NULL;\n"
         "    u_int n = 1u << order;\n"
         "    uint64_t bad[CHUNK_PAGES / 64] = { 0 };\n"
         "    int poisoned = 0;\n"
         "    for (u_int i = 0; i < n; i++) {\n"
         "        if (nmx_own_unpool(&m[i])) {   /* E-NMX-OWN: a page written while free stays out of use */\n"
         "            bad[i / 64] |= 1ULL << (i % 64);\n"
         "            poisoned = 1;\n"
         "        }\n"
         "    }\n"
         "    if (poisoned) {   /* the other pages go back; the caller takes a smaller order */\n"
         "        for (u_int i = 0; i < n; i++) {\n"
         "            if ((bad[i / 64] >> (i % 64) & 1) == 0) {\n"
         "                nmx_own_freed(&m[i], 1);\n"
         "                page_free_now(&m[i]);\n"
         "            }\n"
         "        }\n"
         "        return NULL;\n"
         "    }\n"
         "    for (u_int i = 0; i < n; i++)\n"
         "        page_prepare(&m[i], req);\n"
         "    return m;\n"
         "}\n"
         "\n"
         "static void pool_fini(void)\n"
         "{\n"
         "    free(pool_slot, M_NMXPAGE);\n"
         "    free(pool_has, M_NMXPAGE);\n"
         "    free(pool_spill_free, M_NMXPAGE);\n"
         "    pool_slot = NULL;\n"
         "    pool_has = NULL;\n"
         "    pool_spill_free = NULL;\n"
         "}\n"
         "\n"
         "/* slots for every 2 MiB of the registry's table (bound pages, reg_init) and as many spill slots: the pool's chunks\n"
         " * hold distinct RAM, at most hw.memsize, which is below the bound */\n"
         "static int pool_init(vm_paddr_t bound)\n"
         "{\n"
         "    pool_ram_slots = (u_int)((bound + CHUNK_PAGES - 1) / CHUNK_PAGES);\n"
         "    pool_slots = 2 * pool_ram_slots;\n"
         "    pool_words = (pool_slots + 63) / 64;\n"
         "    pool_top_words = (pool_words + 63) / 64;\n"
         "    pool_slot = malloc(sizeof(*pool_slot) * pool_slots, M_NMXPAGE, M_WAITOK | M_ZERO);\n"
         "    pool_has = malloc(sizeof(*pool_has) * POOL_ORDERS * (pool_words + pool_top_words), M_NMXPAGE, M_WAITOK | M_ZERO);\n"
         "    pool_spill_free = malloc(sizeof(*pool_spill_free) * (pool_slots - pool_ram_slots), M_NMXPAGE, M_WAITOK);\n"
         "    if (pool_slot == NULL || pool_has == NULL || pool_spill_free == NULL) {\n"
         "        pool_fini();\n"
         "        return ENOMEM;\n"
         "    }\n"
         "    return 0;\n"
         "}\n"
         "\n"
         "/* debug.bigsurfxe_stale_refs: free blocks of order 0..9, then pool_stats; read without pg_lock, so a line may mix\n"
         " * values from before and after one allocation */\n"
         "void nmx_pool_counts(uint64_t out[POOL_ORDERS + POOL_STATS]);\n"
         "void nmx_pool_counts(uint64_t out[POOL_ORDERS + POOL_STATS])\n"
         "{\n"
         "    for (unsigned k = 0; k < POOL_ORDERS; k++)\n"
         "        out[k] = __atomic_load_n(&pool_free_blocks[k], __ATOMIC_RELAXED);\n"
         "    for (unsigned i = 0; i < POOL_STATS; i++)\n"
         "        out[POOL_ORDERS + i] = __atomic_load_n(&pool_stats[i], __ATOMIC_RELAXED);\n"
         "}\n"
         "\n"
         "/*\n"
         " * Giving chunks back to xnu: pool_release, a pass of the refill worker that pool_tick asks for. A chunk is wholly\n"
         " * free when none of its pages is handed out, held for a GPU entry (nmx_own_leave) or leaked: each of those keeps its\n"
         " * page in the chunk's live count, so live == 0; a whole chunk is then its one free 2 MiB block. One release:\n"
         " *   1. pool_unfile_locked, under pg_lock: the chunk's free blocks leave the pool, so no allocation can take its pages;\n"
         " *   2. pool_unregister: its records leave the registry, each page checked in the stripe hold that removes it;\n"
         " *   3. pool_forget_locked, under pg_lock: its slot and its place on the chunk list go; then its records and memory.\n"
         " * A page that step 2 finds in use puts the chunk back as it was: records reinserted, blocks refiled. Step 2's check is\n"
         " * what makes freeing a record safe: every reference to a page record is taken under its stripe lock (a wiring and pin\n"
         " * in nmx_user_pages_pin, an ext ref in phys_page_acquire, a GPU entry in nmx_own_swap, a hold in own_hold_locked), so\n"
         " * a record that left the registry under that lock is found by no later lookup. Kernel mappings are not tracked per\n"
         " * page (vmap and pmap_mapdev keep theirs by address; PHYS_TO_DMAP is the chunk's own mapping): one that outlives its\n"
         " * page's free outlives it as on Linux, where the page goes back to the system's allocator.\n"
         " */\n"
         "static int own_page_idle_locked(struct vm_page *m);\n"
         "\n"
         "/* the highest slot below `below` whose chunk has a free block of order k; -1 when none has */\n"
         "static int pool_has_below(unsigned k, u_int below)\n"
         "{\n"
         "    const uint64_t *w = pool_has_words(k);\n"
         "    while (below != 0) {\n"
         "        u_int i = (below - 1) / 64;\n"
         "        uint64_t bits = w[i] & (~0ULL >> (63 - (below - 1) % 64));\n"
         "        if (bits != 0)\n"
         "            return (int)(i * 64 + 63 - (u_int)__builtin_clzll(bits));\n"
         "        below = i * 64;\n"
         "    }\n"
         "    return -1;\n"
         "}\n"
         "\n"
         "/* release step 1, under pg_lock: c's free blocks leave the pool, kept in saved for pool_refile_locked. 0, or EBUSY\n"
         " * (nothing changed) when c has a page handed out or its blocks do not cover all its pages, which live == 0 rules out */\n"
         "static int pool_unfile_locked(struct backing *c, uint64_t saved[2 * CHUNK_PAGES / 64])\n"
         "{\n"
         "    u_int pages = 0;\n"
         "    for (unsigned k = 0; k < POOL_ORDERS; k++)\n"
         "        pages += (u_int)c->free_n[k] << k;\n"
         "    if (c->live != 0 || pages != CHUNK_PAGES)\n"
         "        return EBUSY;\n"
         "    memcpy(saved, c->free_bits, sizeof(c->free_bits));\n"
         "    for (unsigned k = 0; k < POOL_ORDERS; k++)\n"
         "        while (c->free_n[k] != 0)\n"
         "            pool_block_del(c, k, pool_block_first(c, k));\n"
         "    return 0;\n"
         "}\n"
         "\n"
         "/* undoes pool_unfile_locked, under pg_lock: c's free blocks as saved */\n"
         "static void pool_refile_locked(struct backing *c, const uint64_t saved[2 * CHUNK_PAGES / 64])\n"
         "{\n"
         "    for (unsigned k = 0; k < POOL_ORDERS; k++)\n"
         "        for (u_int j = 0; j < CHUNK_PAGES >> k; j++)\n"
         "            if ((saved[POOL_BIT(k, j) / 64] >> (POOL_BIT(k, j) % 64)) & 1)\n"
         "                pool_block_add(c, k, j);\n"
         "}\n"
         "\n"
         "/* c's records of pages [0, upto) back into the registry, in the stripe runs pool_unregister removed them in */\n"
         "static void pool_reregister(struct backing *c, u_int upto)\n"
         "{\n"
         "    for (u_int i = 0; i < upto;) {\n"
         "        unsigned s = reg_lock(page_pfn(&c->pages[i]));\n"
         "        do\n"
         "            reg_insert_locked(&c->pages[i]);\n"
         "        while (++i < upto && reg_stripe(page_pfn(&c->pages[i])) == s);\n"
         "        reg_unlock(s);\n"
         "    }\n"
         "}\n"
         "\n"
         "/*\n"
         " * Release step 2: c's records leave the registry, one stripe hold per run of pages in one stripe (one hold for a whole\n"
         " * chunk). Each page is checked (own_page_idle_locked) in the hold that removes it, and c->live, which only pg_lock\n"
         " * changes, again with pg_lock nested inside the stripe lock as the lock order allows. 0, or EBUSY when a page is in\n"
         " * use: the records already removed are then inserted again. A lookup that missed one of them in between may have made\n"
         " * a fictitious record for its page; the chunk's record then shadows that one, as any newer record does.\n"
         " */\n"
         "static int pool_unregister(struct backing *c)\n"
         "{\n"
         "    for (u_int i = 0; i < CHUNK_PAGES;) {\n"
         "        u_int end = i;\n"
         "        int idle = 1;\n"
         "        unsigned s = reg_lock(page_pfn(&c->pages[i]));\n"
         "        do\n"
         "            idle &= own_page_idle_locked(&c->pages[end]);\n"
         "        while (++end < CHUNK_PAGES && reg_stripe(page_pfn(&c->pages[end])) == s);\n"
         "        lck_spin_lock(pg_lock);\n"
         "        idle &= c->live == 0;\n"
         "        lck_spin_unlock(pg_lock);\n"
         "        for (u_int j = i; idle && j < end; j++)\n"
         "            reg_remove_locked(&c->pages[j]);\n"
         "        reg_unlock(s);\n"
         "        if (!idle) {\n"
         "            pool_reregister(c, i);\n"
         "            return EBUSY;\n"
         "        }\n"
         "        i = end;\n"
         "    }\n"
         "    return 0;\n"
         "}\n"
         "\n"
         "/* release step 3, under pg_lock: c leaves its slot, which a spill slot hands to the next plain chunk, and the chunk\n"
         " * list; the caller frees c */\n"
         "static void pool_forget_locked(struct backing *c)\n"
         "{\n"
         "    pool_slot[c->slot] = NULL;\n"
         "    if (c->slot >= pool_ram_slots)\n"
         "        pool_spill_free[pool_spill_nfree++] = c->slot;\n"
         "    if (c->chunk_prev != NULL)\n"
         "        c->chunk_prev->next = c->next;\n"
         "    else\n"
         "        chunks = c->next;\n"
         "    if (c->next != NULL)\n"
         "        c->next->chunk_prev = c->chunk_prev;\n"
         "    pool_stats[POOL_CHUNKS]--;\n"
         "    pool_whole_chunks -= c->whole;\n"
         "    pool_stats[POOL_RELEASES]++;\n"
         "}\n"
         "\n"
         "/*\n"
         " * One release pass, on the refill worker; lowmem after a vm_lowmem call. Wholly free plain chunks go back to xnu\n"
         " * while the pool keeps at least POOL_PLAIN_RELEASE free pages of every order, the highest spill slot first: they hold\n"
         " * no 2 MiB block, so they are released by free pages, against the fallback mark that files them. Then whole chunks,\n"
         " * the highest address first, since allocation takes the lowest, while more free 2 MiB blocks than the floor\n"
         " * (POOL_RELEASE; POOL_HIGH in low memory) are left and more than POOL_RESERVE whole chunks remain. Both floors lie\n"
         " * above POOL_LOW, so a pass never wakes a refill, and while the pool is that full no allocating thread grows it.\n"
         " * Two cursors move down the slots, so each chunk is looked at once per pass. pg_lock is held for one pick and step 1,\n"
         " * a plain scan for at most POOL_SCAN slots of it; steps 2 and 3 never run on a thread that frees pages.\n"
         " */\n"
         "#define POOL_SCAN 64\n"
         "static void pool_release(int lowmem)\n"
         "{\n"
         "    const uint64_t floor = lowmem ? POOL_HIGH : POOL_RELEASE;\n"
         "    lck_spin_lock(pg_lock);\n"
         "    u_int plain = pool_ram_slots + pool_spill, whole = plain;   /* the next slot looked at lies below each */\n"
         "    for (;;) {\n"
         "        struct backing *c = NULL;\n"
         "        const int more = pool_free_total_locked() >= POOL_PLAIN_RELEASE;\n"
         "        for (u_int n = 0; more && c == NULL && plain > pool_ram_slots && n < POOL_SCAN; n++) {\n"
         "            struct backing *b = pool_slot[--plain];\n"
         "            if (b != NULL && !b->whole && b->live == 0)\n"
         "                c = b;\n"
         "        }\n"
         "        if (more && c == NULL && plain > pool_ram_slots) {   /* the scan goes on in the next hold */\n"
         "            lck_spin_unlock(pg_lock);\n"
         "            lck_spin_lock(pg_lock);\n"
         "            continue;\n"
         "        }\n"
         "        if (c == NULL && pool_free_blocks[POOL_ORDERS - 1] > floor && pool_whole_chunks > POOL_RESERVE) {\n"
         "            int s = pool_has_below(POOL_ORDERS - 1, whole);\n"
         "            if (s >= 0) {\n"
         "                whole = (u_int)s;\n"
         "                c = pool_slot[s];\n"
         "            }\n"
         "        }\n"
         "        if (c == NULL)\n"
         "            break;\n"
         "        uint64_t saved[2 * CHUNK_PAGES / 64];\n"
         "        int err = pool_unfile_locked(c, saved);\n"
         "        lck_spin_unlock(pg_lock);\n"
         "        if (err == 0 && (err = pool_unregister(c)) != 0) {\n"
         "            lck_spin_lock(pg_lock);\n"
         "            pool_refile_locked(c, saved);\n"
         "            lck_spin_unlock(pg_lock);\n"
         "        }\n"
         "        lck_spin_lock(pg_lock);\n"
         "        if (err != 0) {\n"
         "            pool_stats[POOL_RELEASE_BUSY]++;\n"
         "            continue;\n"
         "        }\n"
         "        pool_forget_locked(c);\n"
         "        lck_spin_unlock(pg_lock);\n"
         "        free(c->ents, M_NMXPAGE);\n"
         "        nmx_xnu_mem_free(c->handle);\n"
         "        free(c, M_NMXPAGE);\n"
         "        lck_spin_lock(pg_lock);\n"
         "    }\n"
         "    lck_spin_unlock(pg_lock);\n"
         "}\n"
         "\n"
         "/* whether tick `now` runs the vm_lowmem handlers: xnu's free pages were read (0 is a failed read) and are under\n"
         " * POOL_LOWMEM_PAGES, and the last call (at tick `last`, 0 for none) is at least POOL_LOWMEM_TICKS ticks back */\n"
         "static int pool_lowmem_due(uint64_t free_pages, uint64_t now, uint64_t last)\n"
         "{\n"
         "    return free_pages != 0 && free_pages < POOL_LOWMEM_PAGES && (last == 0 || now - last >= POOL_LOWMEM_TICKS);\n"
         "}\n"
         "\n"
         "static uint64_t pool_ticks, pool_lowmem_tick;   /* pool_tick's own; only the worker runs it */\n"
         "static int pool_lowmem_open;               /* the vm_lowmem handlers may be called (nmx_page_lowmem_gate), pg_lock */\n"
         "static int pool_lowmem_running;            /* pool_tick is in nmx_eventhandler_invoke, pg_lock */\n"
         "uint64_t nmx_free_pages(void);\n"
         "void nmx_eventhandler_invoke(const char *name, int how);\n"
         "\n"
         "/*\n"
         " * Opens (nmx_port_start, after the SYSINITs) and closes (nmx_port_stop, before the SYSUNINITs) the vm_lowmem calls\n"
         " * of pool_tick. The handlers are LinuxKPI's (linux_shrinker.c), which a SYSINIT registers and a SYSUNINIT\n"
         " * deregisters and destroys the lock of, and nmx_eventhandler_invoke calls a handler after dropping its list lock, so\n"
         " * closing waits for a call in progress. May sleep.\n"
         " */\n"
         "void nmx_page_lowmem_gate(int open);\n"
         "void nmx_page_lowmem_gate(int open)\n"
         "{\n"
         "    lck_spin_lock(pg_lock);\n"
         "    pool_lowmem_open = open;\n"
         "    while (!open && pool_lowmem_running) {\n"
         "        assert_wait((event_t)&pool_lowmem_running, THREAD_UNINT);\n"
         "        lck_spin_unlock(pg_lock);\n"
         "        thread_block(THREAD_CONTINUE_NULL);\n"
         "        lck_spin_lock(pg_lock);\n"
         "    }\n"
         "    lck_spin_unlock(pg_lock);\n"
         "}\n"
         "\n"
         "/* whether a release pass can give a chunk back, under pg_lock: whole chunks above the floor and the reserve, or plain\n"
         " * chunks with at least POOL_PLAIN_RELEASE free pages (pool_release's two rules) */\n"
         "static int pool_release_due_locked(int lowmem)\n"
         "{\n"
         "    return (pool_free_blocks[POOL_ORDERS - 1] > (lowmem ? POOL_HIGH : POOL_RELEASE) &&\n"
         "            pool_whole_chunks > POOL_RESERVE) ||\n"
         "           (pool_stats[POOL_CHUNKS] > pool_whole_chunks && pool_free_total_locked() >= POOL_PLAIN_RELEASE);\n"
         "}\n"
         "\n"
         "/*\n"
         " * The pool's once-a-second duty, on the refill worker (pool_thread_main), so it runs whenever the shim is up. When\n"
         " * xnu's free pages (sysctl vm.page_free_count, nmx_free_pages) are under POOL_LOWMEM_PAGES it runs the vm_lowmem\n"
         " * handlers, at most once per POOL_LOWMEM_TICKS and only while nmx_page_lowmem_gate has them open: LinuxKPI's\n"
         " * shrinkers (linux_shrinker.c linuxkpi_vm_lowmem), of which this build registers TTM's pool (ttm_pool_mgr_init); xe\n"
         " * 6.14 has no shrinker of its own. Then, and every POOL_RELEASE_TICKS, it asks for a release pass when one can give\n"
         " * a chunk back; the worker runs it next. Running the handlers here is safe because no thread waits for the worker\n"
         " * while holding a lock they take: allocations grow the pool themselves when it is empty (single_alloc).\n"
         " * Difference from Linux: there reclaim calls the shrinkers when free memory falls under a zone watermark; xnu calls no\n"
         " * kext from its reclaim, so the free count is polled here.\n"
         " */\n"
         "static void pool_tick(void)\n"
         "{\n"
         "    const uint64_t now = ++pool_ticks;\n"
         "    const int due = pool_lowmem_due(nmx_free_pages(), now, pool_lowmem_tick);\n"
         "    lck_spin_lock(pg_lock);\n"
         "    const int lowmem = due && pool_lowmem_open;\n"
         "    if (lowmem) {\n"
         "        pool_lowmem_running = 1;\n"
         "        pool_stats[POOL_LOWMEM]++;\n"
         "    }\n"
         "    lck_spin_unlock(pg_lock);\n"
         "    if (lowmem) {\n"
         "        pool_lowmem_tick = now;\n"
         "        nmx_eventhandler_invoke(\"vm_lowmem\", 0);   /* EVENTHANDLER_INVOKE(vm_lowmem, 0), sys/eventhandler.h */\n"
         "        lck_spin_lock(pg_lock);\n"
         "        pool_lowmem_running = 0;\n"
         "        thread_wakeup_prim((event_t)&pool_lowmem_running, FALSE, THREAD_AWAKENED);\n"
         "        lck_spin_unlock(pg_lock);\n"
         "    }\n"
         "    if (lowmem || now % POOL_RELEASE_TICKS == 0) {\n"
         "        lck_spin_lock(pg_lock);\n"
         "        if (pool_release_due_locked(lowmem) && pool_release_asked < 1 + lowmem)\n"
         "            pool_release_asked = 1 + lowmem;\n"
         "        lck_spin_unlock(pg_lock);\n"
         "    }\n"
         "}\n"
         "\n"
         "/*\n"
         " * The refill worker, a kernel thread from nmx_page_init (pool_start) to unload (pool_stop). Every POOL_TICK_MS it runs\n"
         " * pool_tick, whatever else it waits for; a release pass pool_tick asks for runs next, before any refill. It refills\n"
         " * while the reserve is untaken or fewer than POOL_LOW free 2 MiB blocks are left, and otherwise sleeps on\n"
         " * pool_kicked, which pool_take_locked signals once below that. After a refused contiguous chunk it waits out the\n"
         " * backoff on pool_exiting, so allocations do not wake it into another search; each tick in the backoff files a\n"
         " * plain chunk if pool_fallback finds one due. The worker keeps no backoff once the pool is no longer short.\n"
         " */\n"
         "static thread_t pool_thread;\n"
         "\n"
         "static void pool_thread_main(void *arg, wait_result_t wr)\n"
         "{\n"
         "    uint32_t backoff_ms = POOL_BACKOFF_MIN_MS;\n"
         "    uint64_t next_tick, refill_at = 0;   /* mach_absolute_time deadlines; refill_at 0: no backoff running */\n"
         "    clock_interval_to_deadline(POOL_TICK_MS, 1000 * 1000, &next_tick);   /* milliseconds, in nanoseconds */\n"
         "    lck_spin_lock(pg_lock);\n"
         "    while (!pool_exiting) {\n"
         "        if (mach_absolute_time() >= next_tick) {\n"
         "            const int backoff = refill_at != 0;\n"
         "            lck_spin_unlock(pg_lock);\n"
         "            pool_tick();\n"
         "            if (backoff)\n"
         "                pool_fallback();\n"
         "            clock_interval_to_deadline(POOL_TICK_MS, 1000 * 1000, &next_tick);\n"
         "            lck_spin_lock(pg_lock);\n"
         "            continue;\n"
         "        }\n"
         "        if (pool_release_asked != 0) {\n"
         "            const int lowmem = pool_release_asked > 1;\n"
         "            pool_release_asked = 0;\n"
         "            lck_spin_unlock(pg_lock);\n"
         "            pool_release(lowmem);\n"
         "            lck_spin_lock(pg_lock);\n"
         "            continue;\n"
         "        }\n"
         "        const int shortage = pool_reserve_left != 0 || pool_free_blocks[POOL_ORDERS - 1] < POOL_LOW;\n"
         "        if (!shortage)\n"
         "            refill_at = 0;\n"
         "        if (shortage && (refill_at == 0 || mach_absolute_time() >= refill_at)) {\n"
         "            lck_spin_unlock(pg_lock);\n"
         "            const int refused = pool_refill();\n"
         "            uint64_t at = 0;\n"
         "            if (refused)\n"
         "                clock_interval_to_deadline(backoff_ms, 1000 * 1000, &at);\n"
         "            lck_spin_lock(pg_lock);\n"
         "            refill_at = at;\n"
         "            if (!refused)\n"
         "                backoff_ms = POOL_BACKOFF_MIN_MS;\n"
         "            else if (backoff_ms < POOL_BACKOFF_MAX_MS)\n"
         "                backoff_ms *= 2;\n"
         "            continue;\n"
         "        }\n"
         "        if (shortage) {\n"
         "            assert_wait_deadline((event_t)&pool_exiting, THREAD_UNINT, refill_at < next_tick ? refill_at : next_tick);\n"
         "        } else {\n"
         "            pool_kicked = 0;\n"
         "            assert_wait_deadline((event_t)&pool_kicked, THREAD_UNINT, next_tick);\n"
         "        }\n"
         "        lck_spin_unlock(pg_lock);\n"
         "        thread_block(THREAD_CONTINUE_NULL);\n"
         "        lck_spin_lock(pg_lock);\n"
         "    }\n"
         "    pool_thread = NULL;\n"
         "    thread_wakeup_prim((event_t)&pool_thread, FALSE, THREAD_AWAKENED);\n"
         "    lck_spin_unlock(pg_lock);\n"
         "    thread_terminate(current_thread());\n"
         "}\n"
         "\n"
         "/* nmx_page_init, after reg_init: the pool's slots, then the worker, which starts with the reserve */\n"
         "static int pool_start(vm_paddr_t bound)\n"
         "{\n"
         "    int err = pool_init(bound);\n"
         "    if (err != 0)\n"
         "        return err;\n"
         "    pool_reserve_left = POOL_RESERVE;\n"
         "    thread_t th;\n"
         "    if (kernel_thread_start(pool_thread_main, NULL, &th) != KERN_SUCCESS) {\n"
         "        pool_fini();\n"
         "        return ENOMEM;\n"
         "    }\n"
         "    thread_set_thread_name(th, \"nmx page pool\");\n"
         "    pool_thread = th;\n"
         "    thread_deallocate(th);\n"
         "    return 0;\n"
         "}\n"
         "\n"
         "/* nmx_page_fini, before the chunks go: the worker finishes its chunk and exits */\n"
         "static void pool_stop(void)\n"
         "{\n"
         "    lck_spin_lock(pg_lock);\n"
         "    pool_exiting = 1;\n"
         "    thread_wakeup_prim((event_t)&pool_kicked, FALSE, THREAD_AWAKENED);\n"
         "    thread_wakeup_prim((event_t)&pool_exiting, FALSE, THREAD_AWAKENED);\n"
         "    while (pool_thread != NULL) {\n"
         "        assert_wait((event_t)&pool_thread, THREAD_UNINT);\n"
         "        lck_spin_unlock(pg_lock);\n"
         "        thread_block(THREAD_CONTINUE_NULL);\n"
         "        lck_spin_lock(pg_lock);\n"
         "    }\n"
         "    lck_spin_unlock(pg_lock);\n"
         "}\n"
         "\n"
         "void vm_page_wire(vm_page_t m)\n",
         1, "the pool's blocks, block allocation and the refill worker", "Linux mm/page_alloc.c buddy allocator, drivers/gpu/drm/ttm/ttm_pool.c ttm_pool_alloc"),
    Edit("E-NMX-BUDDY", SHIM + "bsdcompat/src/nmx_page.c",
         "    if (pages_live)\n",
         "    pool_stop();   /* BigSurf E-NMX-BUDDY: the refill worker exits before the chunks go */\n"
         "    if (pages_live)\n",
         1, "the refill worker stops at unload", "Linux mm/page_alloc.c buddy allocator, drivers/gpu/drm/ttm/ttm_pool.c ttm_pool_alloc"),
    Edit("E-NMX-BUDDY", SHIM + "bsdcompat/src/nmx_page.c",
         "    lck_spin_free(pg_lock, nmx_lck_grp);\n",
         "    pool_fini();   /* BigSurf E-NMX-BUDDY: the pool's slot table and bitmaps */\n"
         "    lck_spin_free(pg_lock, nmx_lck_grp);\n",
         1, "the pool's tables are freed at unload", "Linux mm/page_alloc.c buddy allocator, drivers/gpu/drm/ttm/ttm_pool.c ttm_pool_alloc"),
    # #1066: the page pool's worker calls the vm_lowmem handlers (nmx_page.c pool_tick) only between the SYSINITs that
    # register them and the SYSUNINITs that destroy them.
    Edit("E-NMX-BUDDY-PORT", SHIM + "bsdcompat/src/nmx_port.c",
         "void nmx_page_fini(void);\n",
         "void nmx_page_fini(void);\n"
         "void nmx_page_lowmem_gate(int open);   /* BigSurf E-NMX-BUDDY-PORT: the pool's vm_lowmem calls */\n",
         1, "the pool calls vm_lowmem only while LinuxKPI's handlers exist", "#1066"),
    Edit("E-NMX-BUDDY-PORT", SHIM + "bsdcompat/src/nmx_port.c",
         "    STEP(nmx_sysinit_run());\n#undef STEP\n",
         "    STEP(nmx_sysinit_run());\n#undef STEP\n"
         "    nmx_page_lowmem_gate(1);   /* BigSurf E-NMX-BUDDY-PORT: the shrinkers' SYSINIT has run */\n",
         1, "the pool calls vm_lowmem only while LinuxKPI's handlers exist", "#1066"),
    Edit("E-NMX-BUDDY-PORT", SHIM + "bsdcompat/src/nmx_port.c",
         "    if (stage >= 8)\n        nmx_sysuninit_run();\n",
         "    if (stage >= 3)   /* BigSurf E-NMX-BUDDY-PORT: no vm_lowmem call runs into the shrinkers' SYSUNINIT */\n"
         "        nmx_page_lowmem_gate(0);\n"
         "    if (stage >= 8)\n        nmx_sysuninit_run();\n",
         1, "the pool calls vm_lowmem only while LinuxKPI's handlers exist", "#1066"),
    Edit("E-NMX-BUDDY-LKPI", SHIM + "override/src/linux_page.c",
         "/*\n"
         " * macOS port: pages come from the port's allocator (bsdcompat/src/nmx_page.c). Single pages without an address\n"
         " * limit come from its chunk pool; larger orders and 32-bit-DMA requests get a physically contiguous run. There is\n"
         " * no NUMA domain choice and no reclaim loop: xnu's own allocator decides placement and pressure.\n"
         " */\n"
         "struct page *\n"
         "linux_alloc_pages(gfp_t flags, unsigned int order)\n"
         "{\n"
         "\tunsigned long npages = 1UL << order;\n"
         "\tint req = VM_ALLOC_WIRED;\n"
         "\n"
         "\t/*\n"
         "\t * __GFP_NORETRY marks an opportunistic higher order: TTM asks for 4 MB, then 2 MB, ... before taking single\n"
         "\t * pages. xnu has no cheap contiguous attempt. Every contiguous allocation walks physical memory under the\n"
         "\t * page-queue lock, and once memory is fragmented a 2-4 MB walk fails after ~350 ms (vm/guest/tools/gemlat: an\n"
         "\t * 8 MB BO took 740 ms, and WindowServer's frames waited on it). Refuse those orders, so the caller falls back\n"
         "\t * to single pages from the chunk pool.\n"
         "\t */\n"
         "\tif (order > 0 && (flags & __GFP_NORETRY) != 0)\n"
         "\t\treturn (NULL);\n"
         "\tif ((flags & M_ZERO) != 0)\n"
         "\t\treq |= VM_ALLOC_ZERO;\n",
         "/*\n"
         " * macOS port: pages come from the port's allocator (bsdcompat/src/nmx_page.c). Single pages without an address\n"
         " * limit, and opportunistic higher orders, come from its chunk pool; other larger orders and 32-bit-DMA requests get\n"
         " * a physically contiguous run. There is no NUMA domain choice and no reclaim loop: xnu's own allocator decides\n"
         " * placement and pressure.\n"
         " */\n"
         "vm_page_t nmx_page_alloc_block(unsigned int order, int req); /* BigSurf E-NMX-BUDDY-LKPI: bsdcompat/src/nmx_page.c */\n"
         "struct page *\n"
         "linux_alloc_pages(gfp_t flags, unsigned int order)\n"
         "{\n"
         "\tunsigned long npages = 1UL << order;\n"
         "\tint req = VM_ALLOC_WIRED;\n"
         "\n"
         "\tif ((flags & M_ZERO) != 0)\n"
         "\t\treq |= VM_ALLOC_ZERO;\n"
         "\t/* BigSurf E-NMX-BUDDY-LKPI: __GFP_NORETRY marks an opportunistic higher order: TTM asks for 4 MB, then 2 MB, ...\n"
         "\t * before taking single pages. Such an order comes only from a free block of the chunk pool, and is refused at\n"
         "\t * once when there is none, never from xnu: every contiguous allocation walks physical memory under the\n"
         "\t * page-queue lock, and once memory is fragmented a 2-4 MB walk fails after ~350 ms (vm/guest/tools/gemlat: an\n"
         "\t * 8 MB BO took 740 ms, and WindowServer's frames waited on it). The pool's refill worker makes those walks, off\n"
         "\t * the caller's thread. With GFP_DMA32 it is refused as before: pool chunks have no address limit.\n"
         "\t */\n"
         "\tif (order > 0 && (flags & __GFP_NORETRY) != 0)\n"
         "\t\treturn ((flags & GFP_DMA32) != 0 ? NULL : nmx_page_alloc_block(order, req));\n",
         1, "opportunistic higher orders from the pool's blocks", "Linux mm/page_alloc.c buddy allocator, drivers/gpu/drm/ttm/ttm_pool.c ttm_pool_alloc"),
]
