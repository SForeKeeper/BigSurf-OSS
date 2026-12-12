// The GPU copy of a decoded picture into a VideoToolbox pool buffer's IOSurface (#441 Video V5, the copy path made
// cheaper): the copy regions for one vkCmdCopyImageToBuffer from the decoder's 2-plane picture (NV12 or P010) into a
// VkBuffer over the whole IOSurface, or the reason this pool buffer cannot take it (the caller then downloads through
// av_hwframe_transfer_data, the V3 path).
//
// Why a copy at all: ANV decodes only into images that are DPB and output at once
// (VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_COINCIDE_BIT_KHR, anv_video.c), VK_IMAGE_TILING_OPTIMAL, Tile4 on Xe2
// (isl_gfx20.c: the media engine's surfaces are Tile4 only; HCP_SURFACE_STATE has no tiling field) at a 4 KiB base;
// CoreVideo's 420v/x420 IOSurfaces are linear with plane 0 at +64 bytes and plane 1 right after plane 0's rows.
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct {
    size_t misalign;        // the surface's CPU base modulo the import alignment (0 when it can be imported)
    size_t alloc;           // IOSurfaceGetAllocSize
    int planes;             // IOSurfaceGetPlaneCount
    size_t off[2];          // each plane's start from the surface base
    size_t row[2];          // bytes per row
    size_t width[2], height[2];   // samples (plane 1: chroma pairs) and rows
} bsv_surf_layout;

typedef struct {
    uint64_t offset;        // bufferOffset
    uint32_t row_texels;    // bufferRowLength
    uint32_t x, y, w, h;    // imageOffset, imageExtent in the plane's texels
} bsv_plane_copy;

typedef struct {
    uint64_t map_len;       // bytes imported from the surface base: alloc rounded up to the import alignment
    bsv_plane_copy p[2];
} bsv_surf_plan;

// The w x h window at (x0, y0) (luma samples) of an img_w x img_h picture, ten: P010 (2 bytes a sample) else NV12,
// into the surface described by l; align is minImportedHostPointerAlignment. NULL and *out filled when the copy fits
// the Vulkan rules for vkCmdCopyImageToBuffer and host-pointer import; otherwise the reason.
const char *bsv_surf_plan_make(const bsv_surf_layout *l, size_t align, int ten, int x0, int y0, int w, int h,
                               int img_w, int img_h, bsv_surf_plan *out);

#ifdef __APPLE__
#include <CoreVideo/CoreVideo.h>
// The layout of a locked, IOSurface-backed 2-plane pool buffer as CoreVideo and IOSurface report it; -1 when the
// buffer has no IOSurface or no CPU mapping.
int bsv_surf_layout_of(CVPixelBufferRef pb, size_t align, bsv_surf_layout *l);
#endif
