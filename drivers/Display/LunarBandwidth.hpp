// SPDX-License-Identifier: MIT
#pragma once
#include "InheritedPower.hpp"

namespace BigSurfDisplay {
struct LunarQgvPoint {
    uint32_t dclkMHz=0,peakMBps=0,availableMBps=0;
    uint16_t trp=0,trcd=0,trdpre=0,tras=0;
};
struct LunarMemoryInfo {
    LunarQgvPoint points[8]{};
    uint8_t channels=0,count=0;
};
// LNL LPDDR5/5X only. Read actual channel count and QGV timing registers twice
// under retained display power and external global ownership. Reject unknown
// types/counts, zero timings, inaccessible MMIO and unstable captures. Derive
// available bandwidth with the LNL 38 GB/s cap, 60% peak limit and 10% derating.
// No PCODE/mailbox writes, policy change or assumptions from installed RAM size.
Status readLunarMemoryInfo(Registers &,const InheritedPower &,LunarMemoryInfo &out);

struct LinearBandwidthDemand {
    uint32_t requiredMBps=0,availableMBps=0;
    uint16_t pmDemandBandwidth=0;
    uint8_t point=0; // selected candidate, or capacity witness when SAGV is off
    bool sagvAllowed=false;
};
// One full-mode unscaled XRGB8888 primary per selected pipe; no other planes.
// Pixel clocks are the actual ceil(kHz) observations from the same owner interval.
// Sum pixel rate * 4 bytes, adding the reference's 5% VT-d allowance when active.
// sagvAllowed requires every active pipe's SAGV watermark/prefill qualification.
// Otherwise request 0xffff (LNL PMDemand SAGV-disable encoding), after checking
// that at least one QGV point has enough bandwidth. Success only constructs a
// demand: it does NOT assert PMDemand has acknowledged it or SAGV is disabled.
// Caller must retain power/ownership, negotiate it before a flip, and preserve
// other PMDemand resource fields. Output is unchanged on rejection.
Status qualifyLinearRamBandwidth(const LunarMemoryInfo &,uint8_t activePipes,
                                  const uint32_t pixelClockKHz[4],bool vtdActive,
                                  bool sagvAllowed,LinearBandwidthDemand &out);
}
