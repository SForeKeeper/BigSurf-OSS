// SPDX-License-Identifier: MIT
#pragma once
#include "InheritedPower.hpp"

namespace BigSurfDisplay {
struct DdbAllocation {
    uint16_t relativeStart=0,relativeEnd=0,physicalStart=0,physicalEnd=0;
    bool enabled=false;
};
struct GlobalDdb {
    // Slots 0..4 are planes 1..5, slot 5 is the legacy cursor.
    DdbAllocation allocations[4][6]{};
    uint8_t presentPipes=0,poweredPipes=0,activePipes=0,poweredSlices=0,usedSlices=0;
    uint32_t mbusControl=0;
    bool joined=false;
};
// Observe all present pipes and translate their MBUS-relative DDB intervals to
// physical 512-byte block intervals. All powered present pipes must already be
// adopted by power; cold/fused-out pipes are never probed. Requires exclusive
// ownership of global display power, DBUF, reset and firmware update activity.
//
// Two identical captures are required. Reject transitional power/pipe states,
// invalid LNL MBUS routing, unpowered used slices, invalid/empty enabled-plane
// allocations and physical overlaps. On active pipes, reserve every nonempty
// interval, even for a disabled plane (including linked/dormant allocations).
// Disabled pipes' stale allocations do not consume live DBUF. No writes.
//
// This supplies global allocation evidence, not a complete PlaneLease: pending
// update/DMC exclusion, local WM/bandwidth/PMDemand and clock retention remain
// the owner's responsibility. Output is unchanged on failure.
Status readGlobalDdb(Registers &,const InheritedPower &,GlobalDdb &out);
}
