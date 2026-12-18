// Surface and context classes of the headless accelerator (D3.3): no blits, no swaps, no drawables.
#include "Accel.hpp"
#include "SurfaceShape.hpp"

bool BigSurfSurface::copyFromBuffer(int, int, int, int, unsigned int, unsigned int, IOAccelEvent *, IOAccelResource2 *,
                                    IOAccelSysMemory *, unsigned int, unsigned long long, unsigned int)
{
    return false;
}

bool BigSurfSurface::copyToBuffer(int, int, int, int, unsigned int, unsigned int, IOAccelEvent *, IOAccelResource2 *,
                                  IOAccelSysMemory *, unsigned int, unsigned long long, unsigned int)
{
    return false;   // ICL returns false on its refusal path too
}

void BigSurfSurface::submitSwapCopy(IOAccelEvent *, IOAccelResource2 *, IOAccelResource2 *) {}
// SurfaceShape.hpp has the family contract. The surface fields are ICL's: the mode word at +0x11b0
// (IGAccelSurface::shapeSurface 0x7a238) and the buffer array at +0x11c0 (setBuffer 0x7a6a2), which
// update_shape has just filled for these bits; like ICL, no buffer is checked again.
void BigSurfSurface::shapeSurface(unsigned int bits, unsigned short width, unsigned short height)
{
    auto *fields = reinterpret_cast<uint8_t *>(this);
    uint32_t mode = *reinterpret_cast<const uint32_t *>(fields + 0x11b0);
    auto **buffers = reinterpret_cast<IOAccelResource2 **>(fields + 0x11c0);
    bits &= bsaccel::kColourBufferBits | bsaccel::kDepthBufferBits;
    for (unsigned index = 0; index < bsaccel::kSurfaceBufferCount; index++) {
        if (bits & (1u << index)) {
            bsaccel::SurfaceBufferLayout layout = bsaccel::surfaceBufferLayout(mode, index, width, height);
            buffers[index]->initSurfaceBuffer(this, width, height, layout.length, layout.pitch, layout.bytes);
        }
    }
}
uint32_t BigSurfSurface::getDirtyBufferBitsFromPrivateModeBits(unsigned long long) { return 0; }
// Pure slot 2632, called by submit_swap (0x1586f) and submit_scanout_swap (0x154ab); the family ignores
// the result and continues with submission, didSubmitSwap and complete_buffers. The display machine is
// at +0x13a8 (submit_swap 0x155a8) and its pipes at +0x88 (getFramebufferResource 0xdfda); every pipe
// is ours (createDisplayPipe).
void BigSurfSurface::submitSwapBlit(IOAccelEvent *, IOAccelResource2 *source, IOAccelResource2 *destination, void *,
                                    unsigned int, unsigned int framebuffer, unsigned int, void *)
{
    const uint8_t *machine = *reinterpret_cast<const uint8_t *const *>(reinterpret_cast<uint8_t *>(this) + 0x13a8);
    reinterpret_cast<BigSurfDisplayPipe *const *>(machine + 0x88)[framebuffer]->copySwap(source, destination);
}
// +2680: no 25G241 binary names this slot and the family never calls it (no caller in the image).
void BigSurfSurface::_pure335() {}

void BigSurfGLContext::addDrawableToChannel(IOAccelDrawable2 *) {}
void BigSurfGLContext::removeDrawableFromChannel(IOAccelDrawable2 *) {}
bool BigSurfGLContext::setCompatibleSurfaceMode(unsigned long long *, unsigned long long, int) { return false; }

void BigSurfGLContext::get_temp_allocation_info(IOAccelDrawable2 *, unsigned int *first, unsigned int *second)
{
    if (first) {
        *first = 0;
    }
    if (second) {
        *second = 0;
    }
}

void BigSurf2DContext::blitCopy(IOAccelEvent *, IOAccelResource2 *, IOAccelResource2 *, IOAccel2DBlitRectStruc *,
                                unsigned int) {}
void BigSurf2DContext::blitFill(IOAccelEvent *, unsigned int, IOAccelResource2 *, IOAccel2DBlitRectStruc *,
                                unsigned int) {}
