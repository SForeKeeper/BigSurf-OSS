// SPDX-License-Identifier: MIT
#pragma once
#include "InheritedFeatures.hpp"
#include "LunarNative.hpp"

namespace BigSurfDisplay {
struct InheritedVrr {
    // Linux intel_vrr_get_config (display >= 13): register + 1, no SCL offset.
    uint32_t vmin=0,vmax=0,flipline=0;
    uint16_t guardband=0;
    bool enabled=false;
};
struct InheritedTiming {
    Mode mode{};   // transcoder timing: the pipe's output (scaler destination)
    uint32_t dataM=0,dataN=0,linkM=0,linkN=0;
    uint16_t setContextLatency=0;
    uint8_t transferUnit=0,frameStartDelay=0;
    // PIPESRC, the scaler input (intel_get_pipe_src_size); 0 = unscaled, as mode.
    uint16_t sourceWidth=0,sourceHeight=0;
    bool scaled=false;   // inherited pipe scaler 1 (pfit), upscaling only
    InheritedVrr vrr{};  // inherited VRR timing generator
    uint32_t planeWidth() const {return sourceWidth?sourceWidth:mode.width;}
    uint32_t planeHeight() const {return sourceHeight?sourceHeight:mode.height;}
    // Longest frame the timing generator can produce: vmax lines under VRR.
    uint32_t longestFrameLines() const {return vrr.enabled && vrr.vmax>mode.vTotal?vrr.vmax:mode.vTotal;}
};
// Bounded wait for a PLANE_SURF latch plus two retired frames. 3 x the longest
// frame (VRR vmax when the VRR timing generator runs), at least floorUs and
// at most maxRetirementUs. An invalid timing yields the floor.
uint32_t retirementBudgetUs(const InheritedTiming &,uint32_t floorUs);
// Read the active progressive RGB8 DP SST timing on pipe A/B. An inherited
// pipe scaler (upscale only) reports PIPESRC as the source; an inherited VRR
// timing generator adds TRANS_VRR_VMIN/VMAX/FLIPLINE to the same captures.
// clock must be the actual readActiveC10Clock result from this same exclusive
// ownership interval, with its message/power lease retained. Route/lane count
// must agree. Feature checks bracket two identical timing captures; no writes.
//
// Pixel clock is the nominal PLL clock * LINK_M/LINK_N, rounded UP to a whole
// kHz as in the reference readout (not a measured refresh rate). LNL blanking
// starts at height + setContextLatency; raw VBLANK_START is unused by hardware.
// The output retains that latency and the transport ratios for later prefill
// and bandwidth validation. This does not itself qualify prefill, DDB, QGV,
// CDCLK, voltage, other planes or link training. Outputs are transactional.
Status readInheritedTiming(Registers &,const InheritedPower &,uint8_t pipe,
                           const C10ActiveClock &clock,InheritedTiming &out);
}
