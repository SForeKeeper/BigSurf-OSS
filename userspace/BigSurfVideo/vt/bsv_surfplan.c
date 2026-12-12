// The copy regions of one decoded picture into a VideoToolbox pool buffer's IOSurface (#441 V5): bsv_surfplan.h.
#include "bsv_surfplan.h"

#ifdef __APPLE__
#include <IOSurface/IOSurfaceRef.h>
#endif

static int ranges_overlap(uint64_t a0, uint64_t a1, uint64_t b0, uint64_t b1) { return a0 < b1 && b0 < a1; }

const char *bsv_surf_plan_make(const bsv_surf_layout *l, size_t align, int ten, int x0, int y0, int w, int h,
                               int img_w, int img_h, bsv_surf_plan *out)
{
    if (!align || (align & (align - 1))) return "no host-pointer import alignment";
    if (l->misalign) return "the surface base is not at the import alignment";
    if (l->planes != 2) return "the surface does not have two planes";
    if (w <= 0 || h <= 0 || x0 < 0 || y0 < 0 || x0 + w > img_w || y0 + h > img_h) return "the window is outside the picture";
    // 4:2:0: plane 1 starts at (x0 / 2, y0 / 2); a window offset is in luma samples and even for 4:2:0 streams.
    if ((x0 | y0) & 1) return "an odd window offset";
    if (l->alloc > UINT32_MAX) return "the surface is larger than 4 GiB";
    uint64_t lo[2], hi[2];
    for (int i = 0; i < 2; i++) {
        const uint64_t texel = (uint64_t)(ten ? 2 : 1) * (i ? 2 : 1);   // R8 / R8G8 or R16 / R16G16 plane formats
        const uint32_t pw = (uint32_t)(i ? (w + 1) / 2 : w), ph = (uint32_t)(i ? (h + 1) / 2 : h);
        if (l->width[i] < pw || l->height[i] < ph) return "the pool buffer is smaller than the window";
        // VkBufferImageCopy: bufferOffset a multiple of the plane format's texel size; bufferRowLength in texels, at
        // least imageExtent.width, so the surface's row has to be a whole number of texels.
        if (l->off[i] % texel) return "a plane offset is not a multiple of the texel size";
        if (l->row[i] % texel || l->row[i] / texel < pw) return "a plane row is not a whole number of texels";
        lo[i] = l->off[i];
        hi[i] = l->off[i] + (uint64_t)(ph - 1) * l->row[i] + pw * texel;
        if (hi[i] > l->alloc) return "a plane's rows run past the surface allocation";
        out->p[i] = (bsv_plane_copy){ .offset = l->off[i], .row_texels = (uint32_t)(l->row[i] / texel),
                                      .x = (uint32_t)(i ? x0 / 2 : x0), .y = (uint32_t)(i ? y0 / 2 : y0), .w = pw, .h = ph };
    }
    if (ranges_overlap(lo[0], hi[0], lo[1], hi[1])) return "the planes overlap";
    out->map_len = ((uint64_t)l->alloc + align - 1) & ~((uint64_t)align - 1);
    return NULL;
}

#ifdef __APPLE__
int bsv_surf_layout_of(CVPixelBufferRef pb, size_t align, bsv_surf_layout *l)
{
    IOSurfaceRef s = CVPixelBufferGetIOSurface(pb);
    const uint8_t *base = s ? IOSurfaceGetBaseAddress(s) : NULL;
    if (!base || !align) return -1;
    *l = (bsv_surf_layout){ .misalign = (uintptr_t)base % align, .alloc = IOSurfaceGetAllocSize(s),
                            .planes = (int)IOSurfaceGetPlaneCount(s) };
    for (int i = 0; i < 2 && i < l->planes; i++) {
        const uint8_t *p = CVPixelBufferGetBaseAddressOfPlane(pb, (size_t)i);
        if (!p || p < base) return -1;
        l->off[i] = (size_t)(p - base);
        l->row[i] = CVPixelBufferGetBytesPerRowOfPlane(pb, (size_t)i);
        l->width[i] = CVPixelBufferGetWidthOfPlane(pb, (size_t)i);
        l->height[i] = CVPixelBufferGetHeightOfPlane(pb, (size_t)i);
    }
    return 0;
}
#endif
