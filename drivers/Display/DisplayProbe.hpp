// SPDX-License-Identifier: MIT
#pragma once
#include "InheritedProbe.hpp"
#include "InheritedPolicy.hpp"

namespace BigSurfDisplay {
// #36 K5 probe-only display findings, for BigSurfDisplayProbe. IONDRV stays
// the framebuffer; nothing here writes a plane, PMDemand or any surface.
struct DisplayProbeFindings {
    Status power=Status::NotReady;   // DisplayCoreOwner::observe: wells read, never requested
    Status plane=Status::NotReady;   // probeInheritedScanout: GOP plane match
    InheritedProbe probe{};
    Status policy=Status::NotReady;  // InheritedPolicy::preview
    PmDemandParams inherited{},wouldRequest{};
    // PIPE_FRMCOUNT (0x70040 + pipe*0x1000, Linux g4x_get_vblank_counter for
    // every display >= 5, VRR and CMTG included) sampled across frameWindowUs
    // on the matched pipe: the counter the flip's retirement wait uses.
    Status frames=Status::NotReady;
    uint32_t frameStart=0,frameEnd=0;
    // Every check the preview evaluated (#36): all refusals with values, and
    // the inherited watermark values the flip-only path preserves.
    PolicyChecks checks{};
    InheritedTiming timing{};        // matched pipe, from the policy preview (also after a collected refusal)
    uint32_t retirementBudgetUs=0;   // what activation would wait (floor 100 ms)
    bool retained=false;             // a cleanup failed; the objects are kept
};
constexpr uint32_t frameWindowUs=50000,retirementFloorUs=100000;
// Observes the core (power-well status bits read, no driver request posted;
// an off well refuses with power=NotReady), matches the plane, samples the
// matched pipe's frame counter over frameWindowUs (reads only), previews the
// policy ("would request"), then closes policy and core. A frame counter that
// does not advance refuses (out.frames, returned after the preview). Sleepable; outside
// every workloop gate. The only display writes are protocol writes with no
// state change: the C10 message-bus command, W1C response and bus-timer
// (0xa000, as Linux) writes behind the reads the resource capture makes. Returns the first failure; cleanup failures retain.
// The policy judges watermarks as the RAM flip does (PreservedFlip).
Status runDisplayProbe(DisplayCoreOwner &,const Scanout &,bool vtdActive,DisplayProbeFindings &);
}
