// Linear layout of the legacy surface buffers that BigSurfSurface::shapeSurface sizes (#99).
//
// 25G241 IOAccelLegacySurface::update_shape (0x17cf4) attaches a zero-length resource to every buffer
// it reshapes (0x17f15-0x17f54) and then calls shapeSurface(bits, width, height) (0x17fe2). The
// subclass sizes them: ICL's IGAccelSurface::shapeSurface (0x7a20a) reshapes the colour buffers
// {0,1,2,6,7,12} (bits 0x10c7) and the depth/stencil buffers {8,9,10} (bits 0x700) through
// IGAccelSurface::setBuffer -> IGAccelResource::reshape -> IOAccelResource2::initSurfaceBuffer(surface,
// width, height, length, pitch, bytes per pixel) (0x232f5), which records the length at +0xc8 and
// allocates the backing. A buffer left at length 0 fails every surface_lock_options with "Surface has
// null shape" (0x15145). Headless, the buffers are linear system memory: ICL's tiling does not apply.
#pragma once
#include <stdint.h>

namespace bsaccel {
constexpr uint32_t kColourBufferBits = 0x10c7;   // IGAccelSurface::shapeSurface 0x7a40f, list 0x7a448
constexpr uint32_t kDepthBufferBits = 0x700;     // 0x7a27c, list 0x7a3be
constexpr unsigned kSurfaceBufferCount = 13;     // update_shape's buffer loops (0x17f81, 0x1801e)
constexpr uint32_t kPitchAlign = 64, kLengthAlign = 4096;   // setBuffer rounds the length to 0x1000 (0x7a7d7)

// Bytes per pixel: ICL's colour table for mode & 0xf (0x7a424, values at 0x110718) and its depth
// choice from mode & 0x17000000 (0x7a290).
inline uint32_t surfaceBufferBytes(uint32_t mode, unsigned index)
{
    if (kDepthBufferBits & (1u << index)) {
        uint32_t depth = mode & 0x17000000;
        return depth == 0x1000000 ? 2 : depth == 0x7000000 ? 8 : 4;
    }
    static const uint8_t colour[] = {2, 4, 4, 2, 4, 4, 2, 4, 4, 8, 16};
    uint32_t format = (mode & 0xf) - 3;
    return format < sizeof(colour) ? colour[format] : 4;
}

struct SurfaceBufferLayout {
    uint32_t pitch, length, bytes;
};

inline SurfaceBufferLayout surfaceBufferLayout(uint32_t mode, unsigned index, uint16_t width, uint16_t height)
{
    uint32_t bytes = surfaceBufferBytes(mode, index);
    uint32_t pitch = (width * bytes + kPitchAlign - 1) & ~(kPitchAlign - 1);
    uint32_t length = (pitch * height + kLengthAlign - 1) & ~(kLengthAlign - 1);
    return {pitch, length, bytes};
}
}
