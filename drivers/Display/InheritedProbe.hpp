// SPDX-License-Identifier: MIT
#pragma once
#include "DisplayCoreOwner.hpp"
#include "InheritedFeatures.hpp"
#include "InheritedPlane.hpp"

namespace BigSurfDisplay {
struct InheritedProbe {
    C10MessageProfile profiles[2]{}; // indexed by active PIPE, not physical port
    uint8_t activePipes=0,pipe=0;
    uint32_t surface=0; // matched plane's PLANE_SURF: its GGTT address
    // Inherited, preserved state of each active pipe (CMTG/VRR/pipe scaler
    // words) and the matched plane's snapshot, for publication only.
    InheritedLinkRoute routes[2]{};
    PlaneSnapshot plane{};
    // #46 diagnostics, also filled when the match fails (the values the probe
    // already read; no extra MMIO): each active pipe's plane snapshot and its
    // first failed validateInheritedPlaneSnapshot check (nullptr: matched or
    // not read), and the name of the check that ended the probe (nullptr: Ok).
    PlaneSnapshot candidates[2]{};
    const char *mismatch[2]{};
    bool read[2]{};
    const char *refusal=nullptr;
};
// Discover the running A/B routes, reference clock and physical lane placement
// under the already-held core. Match exactly one primary plane to the checked
// GOP geometry; its GGTT address is taken from PLANE_SURF, as Linux
// xe_initial_plane.c does. The caller must then prove that address maps the
// GOP's stolen memory (Controller::verifyInheritedMapping) before using it.
// Inactive profiles remain unqualified. No historical address or assumed port A.
// Read-only and transactional. This supplies transport facts, not a message,
// resource, native-programming or plane lease. InheritedPolicy/Scanout must
// independently acquire/revalidate those leases before any surface write.
Status probeInheritedScanout(DisplayCoreOwner &,const Scanout &,InheritedProbe &);
}
