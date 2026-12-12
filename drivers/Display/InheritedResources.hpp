// SPDX-License-Identifier: MIT
#pragma once
#include "InheritedC10Owner.hpp"
#include "InheritedWatermarks.hpp"
#include "GlobalDdb.hpp"
#include "LunarBandwidth.hpp"

namespace BigSurfDisplay {
struct LunarRamDemand {
    LinearBandwidthDemand bandwidth{};
    uint32_t minimumCdclkKHz=0;
    // Minimum fresh policy request; qclkIndex=0, scalers=7 per the reference.
    // Caller preserves larger inherited resource requests and negotiates an ACK.
    PmDemandParams minimum{};
};
struct InheritedResources {
    GlobalDdb ddb{};
    LunarClocks clocks{};
    LunarLatencies latencies{};
    LunarMemoryInfo memory{};
    C10ActiveClock links[2]{};
    InheritedTiming timings[2]{};
    InheritedWatermarks watermarks[2]{};
    LunarRamDemand required{};
    // How the watermarks were judged; verify re-reads them the same way.
    InheritedWatermarkUse use=InheritedWatermarkUse::Formula;
};
// Combine observations for full-mode linear XRGB8888 on active A/B pipes.
// Computes pixel/pipe/DBUF CDCLK minima, LNL table/voltage requirements, actual
// PHY/PLL/DBUF counts and LPDDR demand. No policy writes or bandwidth ACK claim.
// Data must come from the same retained exclusive ownership interval.
// checks: see PolicyChecks.hpp (valid-input refusals recorded, evaluation goes on).
Status qualifyLunarRamResources(const InheritedResources &,bool vtdActive,LunarRamDemand &,
                                PolicyChecks *checks=nullptr);
// Concrete integration over borrowed retained core/C10 owners. Every active
// pipe must have a matching Held owner from this exact core. Cold/absent pipes
// need no owner; active C/D requires a later supported path. All globals are
// recaptured around link/timing/WM observations and must remain identical.
// C10 readout has message-bus side effects: retain every owner on failure until
// its explicit recovery/close succeeds. Outputs are transactional. This is not
// a PlaneLease: policy acknowledgment and pending plane retirement remain.
// use selects how the inherited watermarks are judged (PolicyChecks.hpp). With
// a collector, Ok means every check was evaluated and out is written; the
// collector holds any refusals, which the caller must treat as a failure.
Status captureInheritedResources(DisplayCoreOwner &,InheritedC10Owner *const links[2],
                                  bool vtdActive,InheritedResources &out,
                                  InheritedWatermarkUse use=InheritedWatermarkUse::Formula,
                                  PolicyChecks *checks=nullptr);
// Read-only guard for an already captured resource set. No new C10 message
// transactions: the same retained port owners exclude PLL/configuration changes.
// Recheck timing, programmed watermarks and globals; surface addresses may
// change during the separately owned plane transaction.
Status verifyInheritedResources(DisplayCoreOwner &,InheritedC10Owner *const links[2],
                                 const InheritedResources &);
}
