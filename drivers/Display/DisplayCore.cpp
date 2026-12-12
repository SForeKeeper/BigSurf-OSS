// SPDX-License-Identifier: MIT
#include "DisplayCore.hpp"
namespace BigSurfDisplay {
const char *statusName(Status s) {
    switch (s) {
#define STATUS_CASE(n) case Status::n: return #n
    STATUS_CASE(Ok); STATUS_CASE(Invalid); STATUS_CASE(Overflow); STATUS_CASE(Unsupported);
    STATUS_CASE(NotReady); STATUS_CASE(Busy); STATUS_CASE(Timeout); STATUS_CASE(IO);
    STATUS_CASE(Nack); STATUS_CASE(Deferred); STATUS_CASE(Protocol);
    STATUS_CASE(TrainingFailed); STATUS_CASE(Ownership); STATUS_CASE(Unqualified);
#undef STATUS_CASE
    }
    return "Unknown";
}
namespace {
const char *busyName=nullptr;
}
Status busyCheck(const char *name) {busyName=name;return Status::Busy;}
const char *lastBusyCheck() {return busyName;}
void clearBusyCheck() {busyName=nullptr;}
bool add(uint64_t a, uint64_t b, uint64_t &out) {
    if (b > UINT64_MAX - a) return false;
    out = a + b; return true;
}
bool multiply(uint64_t a, uint64_t b, uint64_t &out) {
    if (a && b > UINT64_MAX / a) return false;
    out = a * b; return true;
}
bool contains(Range a, Range b) {
    uint64_t ae, be;
    return a.length && b.length && add(a.base, a.length, ae) &&
        add(b.base, b.length, be) && b.base >= a.base && be <= ae;
}
bool overlaps(Range a, Range b) {
    uint64_t ae, be;
    // Malformed ranges are unsafe rather than silently non-overlapping.
    if (!add(a.base, a.length, ae) || !add(b.base, b.length, be)) return true;
    return a.length && b.length && a.base < be && b.base < ae;
}
Status normalizeConsoleVideo(const ConsoleVideo &v, Scanout &out) {
    // Exact Apple's 25G241 boot fallback establishes XRGB8888 for depth32.
    if (v.width > UINT32_MAX || v.height > UINT32_MAX || v.depth != 32 ||
        v.rotation || v.display != 1 || (v.base & 2U)) return Status::Unsupported;
    uint64_t base, used;
    if (!add(v.base & ~uint64_t(1), v.offset, base) || !multiply(v.rowBytes, v.height, used))
        return Status::Overflow;
    if (v.length && (v.offset > v.length || used > v.length-v.offset)) return Status::Invalid;
    if (!base || !v.width || !v.height || !v.rowBytes || !used) return Status::Invalid;
    out = {base, used, v.rowBytes, uint32_t(v.width), uint32_t(v.height), 32, PixelFormat::XRGB8888};
    return Status::Ok;
}
Status matchConsoleVideo(const ConsoleVideo &video, const Scanout &captured,
                         const ConsoleMapping *mapping) {
    Scanout current{};
    Status status = normalizeConsoleVideo(video, current);
    if (status != Status::Ok) return status;
    if (current.length != captured.length || current.rowBytes != captured.rowBytes ||
        current.width != captured.width || current.height != captured.height ||
        current.depth != captured.depth || current.format != captured.format)
        return Status::Invalid;
    if (current.base == captured.base) return Status::Ok;
    if (!mapping || !mapping->backingDescriptor ||
        mapping->backingDescriptor != mapping->qualifiedBackingDescriptor || !mapping->virtualBase ||
        !mapping->frameBuffer || !mapping->physicalBase || (video.base & 3U)) return Status::Ownership;
    uint64_t mappedFrameBuffer, mappedPhysical, required;
    if (!add(mapping->virtualBase, mapping->frameBufferOffset, mappedFrameBuffer) ||
        !add(mapping->physicalBase, mapping->frameBufferOffset, mappedPhysical) ||
        !add(mapping->frameBufferOffset, captured.length, required)) return Status::Overflow;
    if (mappedFrameBuffer != mapping->frameBuffer || current.base != mapping->frameBuffer ||
        mappedPhysical != captured.base || required > mapping->length ||
        required > mapping->contiguousLength ||
        !contains({mapping->virtualBase, mapping->length}, {mapping->frameBuffer, captured.length}) ||
        !contains({mapping->physicalBase, mapping->contiguousLength}, {captured.base, captured.length}))
        return Status::Ownership;
    return Status::Ok;
}
Status validateScanoutGeometry(const Scanout &s) {
    if (!s.base || !s.width || !s.height || s.width > 16384 || s.height > 16384 ||
        s.depth != 32 || s.format != PixelFormat::XRGB8888 || (s.base & 3) || (s.rowBytes & 3))
        return Status::Invalid;
    uint64_t minimumRow, used;
    if (!multiply(s.width, 4, minimumRow) || !multiply(s.rowBytes, s.height, used)) return Status::Overflow;
    if (s.rowBytes < minimumRow || s.rowBytes > UINT32_MAX || used > s.length) return Status::Invalid;
    return Status::Ok;
}
Status matchRamConsoleVideo(const ConsoleVideo &video,const Scanout &geometry,const RamConsoleMapping &map) {
    auto result=validateScanoutGeometry(geometry);
    if(result!=Status::Ok) return result;
    Scanout current{};
    result=normalizeConsoleVideo(video,current);
    if(result!=Status::Ok) return result;
    if(current.length!=geometry.length || current.rowBytes!=geometry.rowBytes ||
       current.width!=geometry.width || current.height!=geometry.height ||
       current.depth!=geometry.depth || current.format!=geometry.format) return Status::Invalid;
    if((video.base&3) || video.offset || !map.backingDescriptor ||
       map.backingDescriptor!=map.allocationDescriptor || map.frameBufferOffset ||
       map.virtualBase!=map.frameBuffer || current.base!=map.frameBuffer ||
       map.length!=map.allocationBytes || map.allocationBytes<geometry.length ||
       !contains({map.virtualBase,map.length},{map.frameBuffer,geometry.length})) return Status::Ownership;
    return Status::Ok;
}
Status validateScanout(const Scanout &s, Range aperture, Range mmio) {
    Status status = validateScanoutGeometry(s);
    if (status != Status::Ok) return status;
    Range visible{s.base, s.rowBytes * s.height};
    if (!contains(aperture, visible) || overlaps(mmio, visible)) return Status::Invalid;
    return Status::Ok;
}
Status validateMode(const Mode &m) {
    if (!m.width || !m.height || !m.pixelClockHz || m.width > 16384 || m.height > 16384 ||
        m.hTotal > 32768 || m.vTotal > 32768 || m.hSyncStart < m.width ||
        m.hSyncEnd <= m.hSyncStart || m.hSyncEnd > m.hTotal ||
        m.vSyncStart < m.height || m.vSyncEnd <= m.vSyncStart || m.vSyncEnd > m.vTotal)
        return Status::Invalid;
    return Status::Ok;
}
Status refreshMilliHz(const Mode &m, uint32_t &value) {
    Status status = validateMode(m);
    if (status != Status::Ok) return status;
    uint64_t denominator, numerator;
    if (!multiply(m.hTotal, m.vTotal, denominator) || !multiply(m.pixelClockHz, 1000, numerator))
        return Status::Overflow;
    uint64_t result = numerator / denominator;
    if (result > UINT32_MAX) return Status::Overflow;
    value = static_cast<uint32_t>(result); return Status::Ok;
}
Status validateEdid(const uint8_t *e, size_t length) {
    static const uint8_t magic[8] = {0,255,255,255,255,255,255,0};
    if (!e || length < 128 || length % 128 || length > 32768) return Status::Invalid;
    for (unsigned i = 0; i < 8; ++i) if (e[i] != magic[i]) return Status::Protocol;
    if (e[18] != 1 || e[19] > 4 || length != (size_t(e[126]) + 1) * 128) return Status::Unsupported;
    for (size_t block = 0; block < length; block += 128) {
        uint8_t sum = 0;
        for (size_t i = block; i < block + 128; ++i) sum = uint8_t(sum + e[i]);
        if (sum) return Status::Protocol;
    }
    return Status::Ok;
}
Status parseEdidDetailedTiming(const uint8_t *e, size_t length, unsigned index, Mode &out) {
    Status status = validateEdid(e, length);
    if (status != Status::Ok) return status;
    if (index >= 4) return Status::Invalid;
    const uint8_t *d = e + 54 + 18 * index;
    if (!(d[0] | d[1]) || (d[17] & 0x80) || (d[17] & 0x18) != 0x18)
        return Status::Unsupported; // non-timing, interlace, or non-digital separate sync
    Mode m{};
    m.pixelClockHz = uint64_t(d[0] | (uint16_t(d[1]) << 8)) * 10000;
    m.width = d[2] | ((d[4] & 0xf0U) << 4);
    m.hTotal = m.width + (d[3] | ((d[4] & 0x0fU) << 8));
    m.height = d[5] | ((d[7] & 0xf0U) << 4);
    m.vTotal = m.height + (d[6] | ((d[7] & 0x0fU) << 8));
    m.hSyncStart = m.width + (d[8] | ((d[11] & 0xc0U) << 2));
    m.hSyncEnd = m.hSyncStart + (d[9] | ((d[11] & 0x30U) << 4));
    m.vSyncStart = m.height + ((d[10] >> 4) | ((d[11] & 0x0cU) << 2));
    m.vSyncEnd = m.vSyncStart + ((d[10] & 0x0fU) | ((d[11] & 3U) << 4));
    m.hPositive = d[17] & 2; m.vPositive = d[17] & 4;
    status = validateMode(m);
    if (status == Status::Ok) out = m;
    return status;
}
} // namespace BigSurfDisplay
