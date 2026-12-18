// Zero-copy flip contract between BigSurfAccel, the framebuffer
// (drivers/Display/BigSurfFramebuffer.cpp) and BigSurfXe's nub (#100).
#pragma once
#include <stdint.h>

namespace bsaccel {
// Framebuffer selectors, through callPlatformFunction(name, false, a, 0, 0, 0).
// #676: version 2 adds the pin lease (pins/pinsCtx). #841 VRR9: version 3 appends `present`; a framebuffer takes 2 and
// 3, and a version-3 request a version-2 framebuffer refuses (kIOReturnBadArgument) is sent again as version 2.
constexpr uint32_t kFlipVersion = 3, kFlipVersionNoPresent = 2;
// #841 VRR9: WindowServer's request for the frame and what the head made of it.
// The head passes it to BigSurfXe's bridge (bsxe_kms.h version 8, BsxeKmsFlipVrr: the same fields), which acts on it
// only while the head shows its VRR twin. Out fields are written before the call returns.
struct FlipPresent {
    uint64_t requested;            // in: the transaction's timestamp, mach_absolute_time; 0 none
    uint32_t minLines, maxLines;   // in: lines over the mode's minimum frame of the shortest and the longest frame
    uint32_t limits;               // in: 1 minLines and maxLines came with the transaction
    uint32_t vrr;                  // out: 1 armed on the VRR twin: its latch is reported with reportVRRStampInfo
    uint32_t outcome;              // out: BSXE_KMS_PRESENT_* (0 not on the twin)
    uint32_t sequence;             // #963 in: flip request sequence; 0 from older callers
    uint64_t minFrame, maxFrame;   // out (vrr 1): the frame's shortest and longest duration, mach_absolute_time units
    uint64_t target;               // out: the latch the head aimed at; 0 none
};
static_assert(sizeof(FlipPresent) == 56, "FlipPresent layout");
// a = FlipRequest *. Success: armed; Unsupported: the caller copies. Every
// accepted request's done is called exactly once: at its latch, or when it is
// superseded (a new request or the framebuffer's own RAM flip, called inside
// that call before the new one is armed) or dropped (close, stop). A refused
// request's done is never called. done therefore completes only its own request.
constexpr const char *kFlipSelector = "BigSurfFlipScanout";
// Optional second argument to kFlipSelector for the synchronous call only. A
// head that provides it writes the ticks immediately before and inside its gate.
struct FlipGateTicks { uint64_t enter, acquired; };
// a = BigSurfXe's nub (the vblank source) or null (back to the timer).
constexpr const char *kBindGpuSelector = "BigSurfDisplayBindGpu";
struct FlipRequest {
    uint32_t version, format, width, height;  // format: the surface's FourCC (kBGRA, kL10R; ScanoutCopy.hpp)
    uint64_t pitch;
    void *pin;            // null: show the RAM block (after a copy, before a mode switch or teardown)
    uint64_t gpuAddress;  // GGTT address of the pinned surface (ignored when pin is null)
    // Once (see above): on the vblank caller's thread (xe's interrupt thread or
    // the framebuffer's timer loop) or inside a later flip call; no blocking.
    // vblankTick: the latch's tick, or the time it was superseded or dropped.
    void (*done)(void *ctx, uint64_t vblankTick);
    void *ctx;
    // #676: the pins of the surfaces this flip takes off the plane, released once it has latched or, when it is
    // superseded or dropped before its target is live, reported back with latched false so the caller keeps those
    // pages wired (a leak is the safe failure; freeing pages the plane still scans is not). A superseded lease is
    // carried to the flip that superseded it, so it still reports exactly once. Null: nothing to release.
    void (*pins)(void *ctx, bool latched);
    void *pinsCtx;
    FlipPresent present;  // version 3
};
}

// Mirror of BigSurfXe's nub interface (kexts/BigSurfXe/glue/include/bsxe_scanout.h).
constexpr uint32_t kBsxeScanoutVersion = 1;
constexpr const char *kBsxeScanoutPinSelector = "bsxeScanoutPin";
constexpr const char *kBsxeScanoutUnpinSelector = "bsxeScanoutUnpin";
struct BsxeScanoutPin {       // "bsxeScanoutPin" a = BsxeScanoutPin *; "bsxeScanoutUnpin" a = pin
    uint32_t version, format;  // in: kBGRA
    void *memory;              // in: IOMemoryDescriptor *, prepared by the caller for the pin's lifetime
    uint32_t width, height;    // in
    uint64_t pitch;            // in
    void *pin;                 // out: pass to bsxeScanoutUnpin exactly once
    uint64_t gpuAddress;       // out: GGTT address
};
// #100 D4 drag stage 1b: "bsxeGtFreq" a = BsxeGtFreq * (primary GT, MHz; limits 1 also reads min, max, RPe and
// RP0 as cached by BigSurfXe: no GuC request). Never blocks: called under the pipe gate.
constexpr uint32_t kBsxeGtFreqVersion = 1;
constexpr const char *kBsxeGtFreqSelector = "bsxeGtFreq";
struct BsxeGtFreq { uint32_t version, limits; uint32_t act, min, max, rpe, rp0; int32_t err; };
// #989: "bsxeKmsTransaction" a = BsxeKmsTransaction * (kexts/BigSurfXe/glue/include/bsxe_kms.h): a transaction that
// will flip `slot`'s plane has begun; the bridge leaves a pointer push that falls due meanwhile to that flip. slot is
// the pipe's index, which is its framebuffer's IOFBDependentIndex (Accelerator.cpp) and the head's bridge slot.
// Success, and NotReady (the head is not bound yet): the next transaction calls again. Any other answer (a nub
// before #989 does not know the name, another version is refused BadArgument): the pipe stops calling.
constexpr uint32_t kBsxeTransactionVersion = 1;
constexpr const char *kBsxeTransactionSelector = "bsxeKmsTransaction";
struct BsxeKmsTransaction { uint32_t version, slot; };
