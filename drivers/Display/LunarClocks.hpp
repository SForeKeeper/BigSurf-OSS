// SPDX-License-Identifier: MIT
#pragma once
#include "InheritedPower.hpp"

namespace BigSurfDisplay {
struct LunarClocks {
    uint32_t referenceKHz=0,vcoKHz=0,cdclkKHz=0;
    uint8_t mdclkCdclkRatio=0,dbufSliceMask=0;
    bool joinedMbus=false;
    // Preserve the observed divider/squash shape for table qualification;
    // equal average frequencies need not have equal service gaps.
    uint8_t pllRatio=0,cdclkDivider=0,squashLength=0;
    uint16_t squashWaveform=0;
};
// Qualify the exact Xe2LPD clock waveform and minimum voltage request.
// This does not establish an acknowledged PMDemand or adequate mode bandwidth.
Status qualifyLunarClockVoltage(const LunarClocks &,uint32_t &out);
// Select the lowest table frequency >= minimumKHz with the observed MBUS/DBUF
// topology. Produces a proposal only: voltage ACK and clock programming remain
// the exclusive owner's responsibility. Does not trust a supplied waveform.
Status chooseLunarClock(uint32_t minimumKHz,bool joinedMbus,uint8_t dbufSliceMask,
                        LunarClocks &out);
bool sameLunarClocks(const LunarClocks &,const LunarClocks &);
// Observe an active display 20.0 clock configuration under the caller's
// exclusive display owner and already-held power wells. Two complete identical
// captures are required; PLL crawl/bypass, temporary MDCLK source, DBUF power
// transitions and inconsistent translation/tracker service ratios are refused.
// No register writes, clock changes or inferred voltage are performed.
//
// Success proves only this readout and service-ratio consistency. It does not
// prove the selected frequency is sufficient for a mode, memory bandwidth,
// voltage, PMDemand, DDB allocation, or permission to relocate/program a plane.
// The caller must keep clocks/DBUF/power/reset serialized after this snapshot.
// Outputs remain unchanged on any error.
Status readLunarClocks(Registers &,const InheritedPower &,LunarClocks &out);
}
