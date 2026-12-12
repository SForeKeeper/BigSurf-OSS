// SPDX-License-Identifier: MIT
#pragma once
#include <stdint.h>
#include <stddef.h>

namespace BigSurfDisplay {
// No allocation, OS dependencies, register access, or implicit retries in this layer.
enum class Status : uint8_t {
    Ok, Invalid, Overflow, Unsupported, NotReady, Busy, Timeout, IO, Nack,
    Deferred, Protocol, TrainingFailed, Ownership, Unqualified
};
const char *statusName(Status status);
// #44: the readiness chain names the check behind each transient Busy (two
// reads differ, or a firmware/hardware busy bit). busyCheck records the stable
// name and returns Status::Busy; software only, no MMIO. One serialized
// display client, as the chain itself; read it right after the Busy call.
Status busyCheck(const char *name);
const char *lastBusyCheck(); // nullptr: no named check since clearBusyCheck
void clearBusyCheck();
struct Range { uint64_t base, length; };
bool contains(Range outer, Range inner);
bool overlaps(Range a, Range b);
bool add(uint64_t a, uint64_t b, uint64_t &out);
bool multiply(uint64_t a, uint64_t b, uint64_t &out);
enum class PixelFormat : uint8_t { Unknown, XRGB8888 };
struct Scanout {
    uint64_t base, length, rowBytes;
    uint32_t width, height, depth;
    PixelFormat format;
};
// Portable input snapshot, populated by the public getConsoleInfo accessor.
// This is not a declaration of Apple's PE_Video ABI.
struct ConsoleVideo {
    uint64_t base, rowBytes, width, height, depth, display, offset, length;
    uint8_t rotation;
};
Status normalizeConsoleVideo(const ConsoleVideo &, Scanout &);
// The actual superclass mapping and the backing identity qualified at capture.
// Mapping a subrange can report its parent descriptor. The IOKit adapter passes
// both maps' actual backing identities, not the subrange object's identity.
// The preflight map establishes only backing identity, never the published VA.
struct ConsoleMapping {
    uint64_t virtualBase, length, physicalBase, contiguousLength;
    uint64_t frameBuffer, frameBufferOffset;
    uintptr_t backingDescriptor, qualifiedBackingDescriptor;
};
// Accept unchanged physical firmware metadata or its exact superclass-published
// virtual alias. Geometry is always checked; foreign or unproven aliases fail.
Status matchConsoleVideo(const ConsoleVideo &, const Scanout &, const ConsoleMapping * = nullptr);
// Scattered RAM has logical descriptor identity and a contiguous virtual map;
// no whole-buffer CPU physical extent is required. Both IOFB ranges must expose
// the same allocation, so the superclass VRAM offset is exactly zero.
struct RamConsoleMapping {
    uint64_t virtualBase, length, frameBuffer, frameBufferOffset, allocationBytes;
    uintptr_t backingDescriptor, allocationDescriptor;
};
Status matchRamConsoleVideo(const ConsoleVideo &,const Scanout &,const RamConsoleMapping &);

// aperture must be the CPU-visible graphics memory BAR, not the MMIO BAR.
Status validateScanoutGeometry(const Scanout &);
Status validateScanout(const Scanout &, Range aperture, Range mmio);
struct Mode {
    uint32_t width, height, hTotal, vTotal;
    uint32_t hSyncStart, hSyncEnd, vSyncStart, vSyncEnd;
    uint64_t pixelClockHz;
    bool hPositive, vPositive;
};
Status validateMode(const Mode &);
// Upper bound of every plane latch/retirement wait (#36: 3 x the longest
// frame, VRR vmax included, capped here).
constexpr uint32_t maxRetirementUs=500000;
Status refreshMilliHz(const Mode &, uint32_t &);
// Parse only checked progressive EDID 1.x base-block detailed timings. No guessed CVT.
Status parseEdidDetailedTiming(const uint8_t *edid, size_t length, unsigned index, Mode &);
Status validateEdid(const uint8_t *edid, size_t length);

class Delay {
public:
    virtual void sleepUs(uint32_t microseconds) = 0;
    virtual uint64_t nowUs() = 0; // monotonic elapsed time, including MMIO/guard cost
protected:
    ~Delay() = default;
};
// The tail of one intel_de_wait_for_register() iteration, called after a read
// whose condition failed (so a final successful read is always accepted).
// A backwards clock is a platform fault, not an ownership change. The sleep
// budget is a second bound if the clock stops advancing. Ok means poll again.
inline Status pollDelay(Delay &delay, uint64_t start, uint64_t &previous, uint32_t &slept,
                        uint32_t timeoutUs, uint32_t stepUs) {
    const auto now = delay.nowUs();
    if (now < previous) return Status::IO;
    previous = now;
    if (now - start > timeoutUs || slept >= timeoutUs) return Status::Timeout;
    const uint32_t wait = timeoutUs - slept < stepUs ? timeoutUs - slept : stepUs;
    delay.sleepUs(wait); slept += wait;
    return Status::Ok;
}
class Registers {
public:
    virtual Status read32(uint32_t offset, uint32_t &value) = 0;
    virtual Status write32(uint32_t offset, uint32_t value) = 0;
protected:
    ~Registers() = default;
};

} // namespace BigSurfDisplay
