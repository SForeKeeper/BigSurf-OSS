// SPDX-License-Identifier: MIT
#pragma once
// DisplayEarly retains the inherited RAM-plane snapshot while BigSurfXe owns display. BigSurfXe claims it after
// its read-only prechecks and asks for one synchronous reclaim when display initialization fails or Linux tears
// display down. A running pipe with claim-time timing can have plane 1 rewritten to the RAM binding; a disabled or
// retimed pipe stays dark, and BigSurfXe writes its one-boot guard and requests a bounded restart. The platform
// entry points are BigSurfDisplayClaim and BigSurfDisplayReclaim in EarlyService.cpp.
#include "DisplayCore.hpp"

namespace BigSurfDisplay {
enum class TakeoverState : uint8_t { Native, Claimed, Reclaimed, Dark };
enum class ReclaimVerdict : uint8_t { None, Rewritten, PipeOff, TimingChanged };
const char *takeoverStateName(TakeoverState);
const char *reclaimVerdictName(ReclaimVerdict);
// Plane 1 as the redirect left it, read at the claim before xe writes a
// display register. Linux's plane update order: the noarm words (stride, pos,
// size, offset, color ctl, watermarks with HW SAGV, DDB), then PLANE_CTL, then
// PLANE_SURF last, which arms the update.
constexpr unsigned takeoverTimingWords=7,takeoverPlaneWords=16;
struct ReclaimAnchor {
    uint8_t pipe=0;
    uint32_t timing[takeoverTimingWords]{};   // TRANS_HTOTAL..VSYNC, PIPESRC
    uint32_t plane[takeoverPlaneWords]{};     // takeoverPlaneOffsets order; PLANE_CTL last
    uint32_t surface=0;                       // the RAM binding's GGTT address
};
// Callers serialize every call on DisplayEarly's modeLock_, the lock its
// flips and mode switches already take.
class TakeoverGate {
public:
    explicit TakeoverGate(Registers &registers):registers_(registers) {}
    // Native → Claimed. One read of each timing and plane word of pipe 0..3;
    // surface is the GGTT address the plane shows after a reclaim (the main
    // binding, or the #104 alias when that is current). A failed read leaves
    // the state Native and refuses the claim.
    Status claim(uint8_t pipe,uint32_t surface);
    // Claimed → Reclaimed or Dark. Reads TRANS_CONF, then the timing words;
    // writes plane 1 only when the pipe is enabled with the claim's timing.
    Status reclaim(ReclaimVerdict &);
    // Native and Reclaimed mean the inherited fallback is available; Claimed and Dark must wait for reboot.
    bool nativeAllowed() const {return state_==TakeoverState::Native || state_==TakeoverState::Reclaimed;}
    TakeoverState state() const {return state_;}
    const ReclaimAnchor &anchor() const {return anchor_;}
private:
    Registers &registers_;
    TakeoverState state_=TakeoverState::Native;
    ReclaimAnchor anchor_{};
};
}
