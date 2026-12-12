// SPDX-License-Identifier: MIT
#pragma once
#include "InheritedTiming.hpp"
#include "LinearWatermarks.hpp"

namespace BigSurfDisplay {
struct LinearPrefill {
    LinearWatermarks watermarks{};
    uint32_t requiredLines[6]{},sagvRequiredLines=0;
    uint16_t availableLines=0;
};
// One unrotated linear XRGB8888 plane, no DSC. An inherited pipe scaler
// (timing.scaled) adds skl_scaler_1st_prefill_lines (4 lines, adjustment 1.0)
// and uses the source width for watermarks; an inherited VRR timing generator
// makes the guardband the vblank (intel_crtc_vblank_length), as Linux.
// Compute its watermarks and apply LNL vblank-prefill constraints. cdclkKHz is
// the observed clock, held fixed by the caller for this operation/use, not a
// proposed clock or minimum that firmware might later lower. LNL is 2 PPC.
// observedWm0Lines raises prefill demand to an inherited programmed WM0 if it
// exceeds the computed minimum; zero selects only the computed requirement.
//
// Includes frame-start delay, 20us translation walks, WM0 lines adjusted by
// pixel/CDCLK ratio, and each higher level's memory latency (WM0 adds zero).
// Context latency reduces available vblank. WM0 must fit; higher levels and
// SAGV are disabled when insufficient. Output is unchanged on failure.
// Does not establish global DDB availability, QGV throughput, voltage/PMDemand,
// all-plane/core-clock adequacy or ownership. Never programs any register.
Status computeLinearPrefill(const InheritedTiming &,uint32_t cdclkKHz,
                            const LunarLatencies &,uint16_t ddbBlocks,LinearPrefill &out,
                            uint8_t observedWm0Lines=0);
}
