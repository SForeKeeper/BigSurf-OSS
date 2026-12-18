// #841 VRR9: WindowServer's per-frame present request on the display pipe and the VRR stamps of its latches.
// Pure logic, compiled into Presentation.cpp and its host test.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "ScanoutFlip.hpp"

namespace bsaccel {
// IOAccelDisplayPipeTransaction2::set_transaction_args (25G241 IOAcceleratorFamily2 0x4c0ee-0x4c123): dirty bit 8 sets
// the timestamp getTimeStamp returns (tx+0x40); dirty bit 16 sets the per-frame line limits at tx+0x128 and tx+0x130
// (64-bit stores; Apple's Validate_Populate_OS_Req_Min_Max adds their low 32 bits to its minimum frame in lines).
// The limits have no getter: they are raw offsets of this build, read only while vrrAbiMatches holds.
constexpr uint64_t kDirtyTimeStamp = 0x100, kDirtyVrrLimits = 0x10000;
constexpr size_t kTxVrrMinLines = 0x128, kTxVrrMaxLines = 0x130;
constexpr const char *kVrrBootArg = "bigsurf-vrr";   // #838: the twin is offered only with bigsurf-vrr=1

// The kernel whose IOAcceleratorFamily2 the offsets were read from (macOS 26.7.1 25G241, Darwin 25.6.0), found in the
// kernel's version string as kexts/BigSurfBluetoothNative/NativeBuild.hpp does. Another build turns the feature off.
inline bool vrrAbiMatches(const char *version, size_t bound, int major, int minor, int revision) {
    static constexpr char target[] = "root:xnu-12377.161.15.700.19~2/RELEASE_X86_64";
    constexpr size_t length = sizeof(target) - 1;
    if (!version || major != 25 || minor != 6 || revision != 0) return false;
    for (size_t offset = 0; offset < bound && version[offset]; ++offset) {
        size_t matched = 0;
        while (matched < length && offset + matched < bound && version[offset + matched] == target[matched]) ++matched;
        if (matched == length) return true;
    }
    return false;
}

// The request a transaction carries: the timestamp under dirty bit 8 (0 when absent), the limits under bit 16.
inline FlipPresent vrrRequest(uint64_t dirty, uint64_t timeStamp, const uint8_t *transaction) {
    FlipPresent p{};
    if (dirty & kDirtyTimeStamp) p.requested = timeStamp;
    if (dirty & kDirtyVrrLimits) {
        p.minLines = static_cast<uint32_t>(*reinterpret_cast<const uint64_t *>(transaction + kTxVrrMinLines));
        p.maxLines = static_cast<uint32_t>(*reinterpret_cast<const uint64_t *>(transaction + kTxVrrMaxLines));
        p.limits = 1;
    }
    return p;
}

// IOAccelDisplayPipeVRRTimeStampInfo as IOAccelDisplayPipe::reportVRRStampInfo copies it (IAF 0x4e877-0x4e89a: five
// 64-bit words). Apple's words: frame start, earliest next latch, latest next latch, 0, 0 (ICL 0x3c936-0x3c970).
// minFrame and maxFrame are the mode's shortest and longest frame, the same in every stamp of a mode: Apple's come
// from getMinFrameTime(1) and getMaxFrameTime(1), the timing's limits, not from the limits a transaction asked for.
// WindowServer keeps word 1 - word 0 and word 2 - word 0 as its display's shortest and longest frame and treats the
// display as variable-rate only while they differ (SkyLight 25G241: the block of display_present_handler
// 0x7ff8095f026c-0x7ff8095f0284, CDDisplay::evaluate_vrr 0x7ff8094f9cf8). The family delivers a stamp from its work
// loop (report_vrr_timestamp_gated), after the completion notification of the flip that latched; CoreDisplay hands
// that completion to the same handler with both durations zero (HandleTransactionCompletionEvent
// 0x7ff805380c87-0x7ff805380cf6), so the stamp is what leaves the display variable-rate for the next frame.
struct VrrStamp { uint64_t word[5]; };
inline VrrStamp vrrStamp(uint64_t latch, uint64_t minFrame, uint64_t maxFrame) {
    return VrrStamp{{latch, latch + minFrame, latch + maxFrame, 0, 0}};
}

// The pipe's readout, "BigSurfAccelVRR" on its framebuffer.
struct VrrReadout {
    // Ticks are mach_absolute_time units (nanoseconds on x86_64): a latch within 500 us of the aimed one is on time.
    static constexpr uint64_t kOnTimeTicks = 500000;
    uint32_t abi, on, requests, limits, flips, stamps, onTime, early, late, refusedV3;
    uint32_t outcome[8];
    uint64_t earlyMax, lateMax;   // ticks
    uint32_t events;   // changes since the bind; published at 1, 2, 4, ... 64 and every 64th after
    uint32_t missingFence;  // #963: a pinned present arrived before a write fence was registered
    // A latched flip that was armed on the twin, against the latch it aimed at (target 0: none).
    void latch(uint64_t tick, uint64_t target) {
        ++stamps;
        if (!target) return;
        if (tick + kOnTimeTicks < target) { ++early; if (target - tick > earlyMax) earlyMax = target - tick; }
        else if (tick > target + kOnTimeTicks) { ++late; if (tick - target > lateMax) lateMax = tick - target; }
        else ++onTime;
    }
    void armed(const FlipPresent &p) { if (p.vrr) ++flips; if (p.outcome < 8) ++outcome[p.outcome]; }
};
}
