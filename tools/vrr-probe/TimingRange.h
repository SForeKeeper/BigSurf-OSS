/*
 * The IOFBTimingRange decoder vrr-probe uses: a framebuffer's kIOFBTimingRangeKey data (IODisplayTimingRangeV2,
 * IOGraphicsTypes.h) read by byte offset, so it works on any byte string ioreg or IOKit hands over. CoreDisplay's
 * _IODisplayInstallTimings copies at least 0xf0 bytes and takes VRR from bit 0x10 (kIORangeSupportsVRR) of
 * supportedSyncFlags at +0x34.
 * Pure C (also compiles as C++); the callers check the offsets against the SDK struct (vrr-probe.m,
 * drivers/Display/tests/KmsHeadTests.hpp).
 */
#ifndef BIGSURF_VRR_PROBE_TIMING_RANGE_H
#define BIGSURF_VRR_PROBE_TIMING_RANGE_H

#include <stddef.h>
#include <stdint.h>

enum {
    kBsRangeVersion = 0x08,
    kBsRangeMinPixelClock = 0x20,
    kBsRangeMaxPixelClock = 0x28,
    kBsRangeSupportedSyncFlags = 0x34,
    kBsRangeMinFrameRate = 0x40,
    kBsRangeMaxFrameRate = 0x44,
    kBsRangeMinLineRate = 0x48,
    kBsRangeMaxLineRate = 0x4c,
    kBsRangeMaxHorizontalTotal = 0x50,
    kBsRangeMaxVerticalTotal = 0x54,
    kBsRangeMinVerticalActive = 0x90,
    kBsRangeMaxVerticalActive = 0x94,
    kBsRangeMinVerticalBlanking = 0x98,
    kBsRangeMaxVerticalBlanking = 0x9c,
    kBsRangeSupportedDynamicRangeModes = 0xea,
    kBsRangeDecodedLength = 0xec,       // through supportedDynamicRangeModes
    kBsRangeSyncVRR = 0x10              // kIORangeSupportsVRR
};

typedef struct BsTimingRange {
    uint32_t version;
    uint64_t minPixelClock, maxPixelClock;          // Hz
    uint32_t supportedSyncFlags;
    uint32_t minFrameRate, maxFrameRate;            // Hz
    uint32_t minLineRate, maxLineRate;              // Hz
    uint32_t maxHorizontalTotal, maxVerticalTotal;  // clocks
    uint32_t minVerticalActive, maxVerticalActive;  // lines
    uint32_t minVerticalBlanking, maxVerticalBlanking;
    uint16_t supportedDynamicRangeModes;
    int vrr;                                        // supportedSyncFlags & kIORangeSupportsVRR
} BsTimingRange;

static inline uint32_t bsRangeU32(const uint8_t *p, size_t o)
{
    return (uint32_t)p[o] | (uint32_t)p[o + 1] << 8 | (uint32_t)p[o + 2] << 16 | (uint32_t)p[o + 3] << 24;
}

// Decodes bytes[0, length) into *out. Returns 1, or 0 (and *out untouched) when length < kBsRangeDecodedLength.
static inline int bsDecodeTimingRange(const void *bytes, size_t length, BsTimingRange *out)
{
    const uint8_t *p = (const uint8_t *)bytes;
    BsTimingRange r;
    if (!p || !out || length < kBsRangeDecodedLength) return 0;
    r.version = bsRangeU32(p, kBsRangeVersion);
    r.minPixelClock = bsRangeU32(p, kBsRangeMinPixelClock) | (uint64_t)bsRangeU32(p, kBsRangeMinPixelClock + 4) << 32;
    r.maxPixelClock = bsRangeU32(p, kBsRangeMaxPixelClock) | (uint64_t)bsRangeU32(p, kBsRangeMaxPixelClock + 4) << 32;
    r.supportedSyncFlags = bsRangeU32(p, kBsRangeSupportedSyncFlags);
    r.minFrameRate = bsRangeU32(p, kBsRangeMinFrameRate);
    r.maxFrameRate = bsRangeU32(p, kBsRangeMaxFrameRate);
    r.minLineRate = bsRangeU32(p, kBsRangeMinLineRate);
    r.maxLineRate = bsRangeU32(p, kBsRangeMaxLineRate);
    r.maxHorizontalTotal = bsRangeU32(p, kBsRangeMaxHorizontalTotal);
    r.maxVerticalTotal = bsRangeU32(p, kBsRangeMaxVerticalTotal);
    r.minVerticalActive = bsRangeU32(p, kBsRangeMinVerticalActive);
    r.maxVerticalActive = bsRangeU32(p, kBsRangeMaxVerticalActive);
    r.minVerticalBlanking = bsRangeU32(p, kBsRangeMinVerticalBlanking);
    r.maxVerticalBlanking = bsRangeU32(p, kBsRangeMaxVerticalBlanking);
    r.supportedDynamicRangeModes = (uint16_t)(p[kBsRangeSupportedDynamicRangeModes] |
                                              p[kBsRangeSupportedDynamicRangeModes + 1] << 8);
    r.vrr = (r.supportedSyncFlags & kBsRangeSyncVRR) != 0;
    *out = r;
    return 1;
}

#endif
