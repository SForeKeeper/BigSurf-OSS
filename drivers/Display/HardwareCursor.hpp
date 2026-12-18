// SPDX-License-Identifier: MIT
#pragma once
#include "KmsHead.hpp"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/graphics/IOFramebuffer.h>

namespace BigSurfDisplay {
struct CursorPosition { int32_t x, y; bool visible; };
// #762: called only on the framebuffer's workloop gate. IOFramebuffer already subtracts the
// hotspot AND convertCursorImage's padding adjustment before setCursorState: x/y are final
// top-left coordinates, not a hotspot position. Returned hotspot fields are diagnostic only.
class HardwareCursor {
public:
    uint32_t images = 0, uploads = 0, states = 0, refused = 0, hideFailures = 0;
    // width x height: the image on the plane, inside its size x size square. scaleTo / scaleFrom: the ratio it was
    // resampled by from IOFramebuffer's image over a scaled head buffer (KmsHead::cursorScale), 0 / 0 when it was not.
    uint32_t width = 0, height = 0, size = 0, hotspotX = 0, hotspotY = 0, scaleTo = 0, scaleFrom = 0;
    int32_t x = 0, y = 0;
    bool valid = false, visible = false;
    IOReturn last = kIOReturnSuccess, hideLast = kIOReturnSuccess;

    static constexpr uint32_t maximum = 256;   // pixels a side: the cursor plane's largest image
    ~HardwareCursor() { if (source_) source_->release(); }
    void reset() { valid = visible = false; x = y = 0; }
    IOReturn setImage(IOFramebuffer &fb, KmsHead &head, void *opaque) {
        ++images;
        if (!head.hardwareCursor()) return fail(head, kIOReturnUnsupported);
        // IOFramebuffer's converter packs its returned power-of-two width/height, which may
        // be smaller than the descriptor's maximum. Neither scratch nor scanout lives on stack.
        auto *scratch = IOBufferMemoryDescriptor::withOptions(kIODirectionInOut, maximum * maximum * 4, 4096);
        if (!scratch) return fail(head, kIOReturnNoMemory);
        IOHardwareCursorDescriptor description{};
        description.majorVersion = kHardwareCursorDescriptorMajorVersion;
        description.minorVersion = kHardwareCursorDescriptorMinorVersion;
        description.width = description.height = maximum;
        description.bitDepth = 32;
        // No invert encoding: Intel's ARGB plane cannot invert the destination. The converter
        // rejects that image; fail() hides our old plane before IOFramebuffer falls back.
        IOHardwareCursorInfo info{};
        info.majorVersion = kHardwareCursorInfoMajorVersion;
        info.minorVersion = kHardwareCursorInfoMinorVersion;
        info.hardwareCursorData = static_cast<UInt8 *>(scratch->getBytesNoCopy());
        const bool converted = fb.convertCursorImage(opaque, &description, &info);
        if (!converted || !info.cursorWidth || !info.cursorHeight ||
            info.cursorWidth > maximum || info.cursorHeight > maximum) {
            scratch->release();
            return fail(head, kIOReturnUnsupported);
        }
        // Premultiplied and tightly packed at IOFramebuffer's size, kept so that a mode set which changes the
        // cursor scale can build the plane's image again (modeChanged) without IOFramebuffer sending it.
        auto *packed = IOBufferMemoryDescriptor::withOptions(kIODirectionInOut, info.cursorWidth * info.cursorHeight * 4, 4096);
        if (!packed) { scratch->release(); return fail(head, kIOReturnNoMemory); }
        auto *out = static_cast<uint32_t *>(packed->getBytesNoCopy());
        const auto *in = static_cast<const uint32_t *>(scratch->getBytesNoCopy());
        for (uint32_t i = 0; i < info.cursorWidth * info.cursorHeight; ++i) {
            const uint32_t pixel = in[i], a = pixel >> 24;
            // convertCursorImage unpremultiplies RGB; Intel's cursor accepts PREMULTI only.
            // Native UInt32 0xAARRGGBB is B,G,R,A in this x86_64 driver's memory.
            const uint32_t r = (((pixel >> 16) & 255) * a + 127) / 255;
            const uint32_t g = (((pixel >> 8) & 255) * a + 127) / 255;
            const uint32_t b = ((pixel & 255) * a + 127) / 255;
            out[i] = (a << 24) | (r << 16) | (g << 8) | b;
        }
        scratch->release();
        if (source_) source_->release();
        source_ = packed; sourceWidth_ = info.cursorWidth; sourceHeight_ = info.cursorHeight;
        const IOReturn result = upload(head, visible);
        if (result != kIOReturnSuccess) return fail(head, result);
        valid = true;
        hotspotX = info.cursorHotSpotX; hotspotY = info.cursorHotSpotY;
        return last = kIOReturnSuccess;
    }
    // On the framebuffer's workloop gate, after a mode set succeeded. When the set changed the cursor scale (into,
    // out of, or between scaled modes), the plane's image is built again for the new scale and left hidden: x/y
    // are in the previous buffer's pixels, and IOFramebuffer's next setCursorState gives the position in the new
    // one. IOFramebuffer sends the image again only on a wake (resetCursor), not after a mode set. A failed
    // upload leaves the cursor invalid and hidden until the next image.
    void modeChanged(KmsHead &head) {
        KmsHead::CursorScale scale{};
        const bool scaled = head.cursorScale(scale);
        if (!valid || !source_ || (scaled ? scale.width == scaleTo && scale.sourceWidth == scaleFrom : !scaleFrom)) return;
        visible = false;
        const IOReturn result = upload(head, false);
        if (result != kIOReturnSuccess) fail(head, result); else last = result;
    }
    IOReturn setState(KmsHead &head, int32_t left, int32_t top, bool show) {
        ++states;
        if (show && !valid) return fail(head, kIOReturnUnsupported);
        // No image conversion, descriptor allocation, crop or hotspot subtraction on motion.
        const BsxeKmsCursor request{nullptr, 0, left, top, show ? 1u : 0u};
        const IOReturn result = head.cursor(request);
        // IOGraphics does not fall back on a state error. Hide this failed motion but retain
        // the immutable image so the next motion can retry without conversion/reallocation.
        if (result != kIOReturnSuccess) return fail(head, result, false);
        x = left; y = top; visible = show;
        return last = kIOReturnSuccess;
    }
    void text(char *out, size_t capacity) const {
        snprintf(out, capacity, "images=%u uploads=%u states=%u refused=%u hide-fail=%u valid=%u visible=%u "
                 "size=%u image=%ux%u hotspot=%u,%u xy=%d,%d rc=0x%x hide-rc=0x%x scale=%u/%u",
                 images, uploads, states, refused, hideFailures, valid, visible, size, width, height,
                 hotspotX, hotspotY, x, y, unsigned(last), unsigned(hideLast), scaleTo, scaleFrom);
    }
private:
    IOBufferMemoryDescriptor *source_ = nullptr;   // premultiplied sourceWidth_ x sourceHeight_ pixels, or null
    uint32_t sourceWidth_ = 0, sourceHeight_ = 0;
    // source_ onto the padded square the cursor plane takes, resampled for the head's cursor scale, then handed
    // to the bridge with the current position. Runs once per image or scale change, never on motion.
    IOReturn upload(KmsHead &head, bool show) {
        KmsHead::CursorScale scale{};
        const bool scaled = head.cursorScale(scale);
        // One ratio for both axes: a scaled mode keeps the panel's aspect ratio to the line. Rounded up so that
        // no edge row or column is lost.
        const uint32_t to = scaled ? scale.width : 1, from = scaled ? scale.sourceWidth : 1;
        const uint32_t w = uint32_t((uint64_t(sourceWidth_) * to + from - 1) / from);
        const uint32_t h = uint32_t((uint64_t(sourceHeight_) * to + from - 1) / from);
        // Intel's cursor plane takes 64, 128 or 256 pixels square (Linux intel_cursor.c i9xx_cursor_size_ok). An
        // image that an upscaling mode grows past 256 is refused, and IOFramebuffer then has no cursor to show.
        if (w > maximum || h > maximum) return kIOReturnUnsupported;
        uint32_t square = 64;
        while (square < w || square < h) square *= 2;
        auto *image = IOBufferMemoryDescriptor::withOptions(kIODirectionInOut, square * square * 4, 4096);
        if (!image) return kIOReturnNoMemory;
        auto *out = static_cast<uint32_t *>(image->getBytesNoCopy());
        const auto *in = static_cast<const uint32_t *>(source_->getBytesNoCopy());
        bzero(out, square * square * 4);
        if (!scaled) {
            for (uint32_t row = 0; row < h; ++row) bcopy(in + row * w, out + row * square, w * 4);
        } else {
            // Bilinear on the premultiplied pixels, sampling at pixel centres; outside the image is transparent,
            // so the edges fade as the primary plane's scaler fades the pixels under them. 16.16 fixed point
            // (no floating point in the kernel): source position = (d + 0.5) * from / to - 0.5.
            auto at = [&](int64_t sx, int64_t sy) -> uint32_t {
                return sx < 0 || sy < 0 || sx >= sourceWidth_ || sy >= sourceHeight_ ? 0 : in[sy * sourceWidth_ + sx];
            };
            auto position = [&](uint32_t d) { return (int64_t(2 * d + 1) * from * 32768) / to - 32768; };
            for (uint32_t row = 0; row < h; ++row) {
                const int64_t py = position(row), y0 = py >> 16; const uint32_t fy = uint32_t(py & 0xffff);
                for (uint32_t col = 0; col < w; ++col) {
                    const int64_t px = position(col), x0 = px >> 16; const uint32_t fx = uint32_t(px & 0xffff);
                    const uint32_t p[4] = {at(x0, y0), at(x0 + 1, y0), at(x0, y0 + 1), at(x0 + 1, y0 + 1)};
                    uint32_t pixel = 0;
                    for (unsigned shift = 0; shift < 32; shift += 8) {
                        const uint64_t top = uint64_t((p[0] >> shift) & 255) * (65536 - fx) + uint64_t((p[1] >> shift) & 255) * fx;
                        const uint64_t bottom = uint64_t((p[2] >> shift) & 255) * (65536 - fx) + uint64_t((p[3] >> shift) & 255) * fx;
                        pixel |= uint32_t((top * (65536 - fy) + bottom * fy + (1ULL << 31)) >> 32) << shift;
                    }
                    out[row * square + col] = pixel;
                }
            }
        }
        const BsxeKmsCursor request{image, square, x, y, show ? 1u : 0u};
        const IOReturn result = head.cursor(request);
        image->release();   // bridge import retains/prepares it until the last DRM state retires
        if (result != kIOReturnSuccess) return result;
        width = w; height = h; size = square; scaleTo = scaled ? to : 0; scaleFrom = scaled ? from : 0;
        ++uploads;
        return kIOReturnSuccess;
    }
    IOReturn fail(KmsHead &head, IOReturn reason, bool invalidate = true) {
        ++refused;
        if (head.hardwareCursor()) {
            const BsxeKmsCursor hidden{nullptr, 0, x, y, 0};
            hideLast = head.cursor(hidden);
            if (hideLast != kIOReturnSuccess) ++hideFailures;
        }
        if (invalidate) valid = false;
        visible = false;
        return last = reason;
    }
};
}
