// Synchronous kernel-only CPU scanout copy contract shared with the framebuffer.
#pragma once
#include <stdint.h>
#include <stddef.h>

namespace bsaccel {
constexpr uint32_t kCopyVersion = 1;
constexpr uint32_t kBGRA = 0x42475241u;
// #128 X5b-2: kIO30BitDirectPixels (DRM XRGB2101010) and half float (DRM XBGR16161616F).
constexpr uint32_t kL10R = 0x6c313072u, kRGhA = 0x52476841u;
// 0 for a format no head scans out.
constexpr uint32_t bytesPerPixel(uint32_t format)
{
    return format == kBGRA || format == kL10R ? 4 : format == kRGhA ? 8 : 0;
}
constexpr const char *kCopySelector = "BigSurfCopyScanout";
// #128 X5b/X6b: the plane-scaler format word of AGDC 0x711 (type 0x10). IOPresentment maps AGDC bits 0/16 to
// IOPresentment bits 32/48 ('BGRA'), 1/17 to 33/49 ('l10r') and 2/18 to 36/52 (AGDCPixelFormatTypeToIOPresentment,
// 25G241 IOPresentment 0x7ff815987ff2); CoreDisplay accepts a format when its mask meets the plane's word
// (IOPCapabilities::SupportsPixelFormat 0x7ff805358cd2, IOPPixelFormatMaskForIOSurfacePixelFormat 0x7ff80535859b:
// 'l10r' 0x0002000200000000). A head that does not take 'l10r' surfaces lists neither bit 1 nor bit 17, and
// CoreDisplay's GPU display pipe converts an 'l10r' composition to 'BGRA' before the flip
// (DisplayPipe::RunGPUDisplayPipe 0x7ff80540cab9-0x7ff80540cb4c).
constexpr uint32_t kAgdcFormatsL10r = 0x00070007u, kAgdcFormatsNoL10r = 0x00050005u;
// A boolean the framebuffer sets at start when its head takes 'l10r' surfaces; the AGDC answers kAgdcFormatsL10r
// for such a head and kAgdcFormatsNoL10r for every other.
constexpr const char *kScanoutL10rKey = "BigSurfScanoutL10r";
struct CopyRequest {
    uint32_t version, format;
    const void *source;
    uint64_t sourceBytes, width, height, pitch;
};
struct CopyDestination {
    void *base;
    uint64_t bytes;
    uint32_t width, height;
    uint64_t pitch;
    uint32_t format = kBGRA;   // #128 X5b-2: the head buffer's
};
// Caller validates version, format and source, serializes destination mode and teardown,
// and guarantees a mapped destination and distinct backing allocations.
// Returns false without writing on invalid geometry, pitch or backing extent, or when the two formats'
// pixels differ in size (rows are width x bytesPerPixel).
bool copyScanout(const CopyRequest &source, const CopyDestination &destination);
}
