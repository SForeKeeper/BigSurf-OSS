#include "ScanoutCopy.hpp"
#include <string.h>

namespace bsaccel {
static bool fits(uint64_t height, uint64_t pitch, uint64_t row, uint64_t bytes)
{
    return row <= bytes && height - 1 <= (bytes - row) / pitch;
}

bool copyScanout(const CopyRequest &s, const CopyDestination &d)
{
    if (!s.width || !s.height || s.width != d.width || s.height != d.height)
        return false;
    const uint32_t bytes = bytesPerPixel(s.format);
    if (!bytes || bytes != bytesPerPixel(d.format))
        return false;
    // Destination geometry comes from the framebuffer's 32-bit modes; source pitch is 64-bit.
    const uint64_t row = s.width * bytes;
    if (s.pitch < row || d.pitch < row || !fits(s.height, s.pitch, row, s.sourceBytes) ||
        !fits(d.height, d.pitch, row, d.bytes))
        return false;
    const auto *in = static_cast<const uint8_t *>(s.source);
    auto *out = static_cast<uint8_t *>(d.base);
    if (s.pitch == row && d.pitch == row) {
        memcpy(out, in, static_cast<size_t>(row * s.height));
    } else {
        for (uint64_t y = 0; y < s.height; ++y)
            memcpy(out + y * d.pitch, in + y * s.pitch, static_cast<size_t>(row));
    }
#if defined(__x86_64__)
    __asm__ volatile("sfence" ::: "memory");
#endif
    return true;
}

}
