// SPDX-License-Identifier: MIT
#pragma once
#include "LinearPrefill.hpp"
#include "LunarClocks.hpp"
#include "PolicyChecks.hpp"

namespace BigSurfDisplay {
struct InheritedWatermarks {
    // MBUS-relative DDB interval, exclusive end. NOT a global physical range.
    uint16_t ddbStart=0,ddbEnd=0;
    LinearWatermark levels[6]{},sagv{},transition{},sagvTransition{};
    LinearPrefill required{};
    uint8_t enabledLevels=0;
    bool ipcEnabled=false,sagvQualified=false;
};
// Validate the programmed local resources for exactly one full-mode linear
// XRGB8888 primary plane; four sprite planes and the cursor must be disabled.
// timing/clocks/latencies must be the actual observations from the same retained
// exclusive display-owner interval. No allocation, watermark or other writes.
// Feature/power checks bracket two identical captures; outputs are transactional.
//
// Checks enabled watermark requirements, DDB margins, actual WM0 prefill demand,
// and enabled transition/SAGV watermarks. Disabled higher levels remain disabled.
// A false sagvQualified requires the global owner to prevent SAGV separately.
// Success is NOT a PlaneLease: the owner must additionally prove global pipe/
// MBUS topology, physical DBUF slices/power and non-overlap, QGV/PMDemand policy,
// clock retention, pending-update retirement and exclusive firmware ownership.
//
// use=PreservedFlip (#36 RAM flip, PLANE_SURF only): every Observe row of
// flipPolicyTable (WM/DDB encoding, levels, order/monotonicity, SAGV,
// transition, DDB margin, WM0 enable, prefill) becomes an Inherited record
// (the firmware's values, preserved); sagvQualified then follows the
// firmware's enabled SAGV WM. Plane geometry, an empty DDB and capture
// checks still refuse.
// checks: see PolicyChecks.hpp. With a collector, valid-input refusals are
// recorded and evaluation continues; Ok then means "evaluated" (out written)
// and the caller consults the collector.
Status readInheritedWatermarks(Registers &,const InheritedPower &,uint8_t pipe,
                               const InheritedTiming &,const LunarClocks &,
                               const LunarLatencies &,InheritedWatermarks &out,
                               InheritedWatermarkUse use=InheritedWatermarkUse::Formula,
                               PolicyChecks *checks=nullptr);
}
