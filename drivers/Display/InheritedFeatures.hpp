// SPDX-License-Identifier: MIT
#pragma once
#include "InheritedPower.hpp"

namespace BigSurfDisplay {
struct InheritedLinkRoute {
    uint8_t port=0,lanes=0; // physical DDI A/B (0/1), 1/2/4 lanes
    // Firmware state inherited, preserved and never owned or written (#36).
    // Observed on the Surface GOP: 0x8, 0xa4000036 and 0x80000200.
    uint32_t ddiControl2=0;  // TRANS_DDI_FUNC_CTL2: only bit 3 CMTG_SECONDARY_MODE
    uint32_t vrrControl=0;   // TRANS_VRR_CTL: VRR_ENABLE(31) with FLIP_LINE_EN(29), guardband 15:0
    uint32_t pipeScaler=0;   // PS_CTRL scaler 1: enabled and bound to the pipe (pfit)
    bool cmtgSecondary() const {return (ddiControl2&8)!=0;}
    bool vrr() const {return (vrrControl&0x80000000U)!=0;}
    uint16_t vrrGuardband() const {return uint16_t(vrrControl);}
    bool scaled() const {return (pipeScaler&0x80000000U)!=0;}
};
inline bool sameInheritedState(const InheritedLinkRoute &a,const InheritedLinkRoute &b) {
    return a.port==b.port && a.lanes==b.lanes && a.ddiControl2==b.ddiControl2 &&
        a.vrrControl==b.vrrControl && a.pipeScaler==b.pipeScaler;
}
// Read-only rejection guard for the initial uncompressed DP SST path on pipe
// A/B, display IP 20.0. Requires the matching pipe's power and an exclusive
// display owner. Refuses PSR/PSR2/panel replay, FBC, plane-bound or second
// scalers, DSC/joiners, VRR DC balance/CMRR, port sync and enabled/busy DSB
// engines. It never disables an inherited feature or acknowledges an
// interrupt to make it pass.
//
// Inherited, preserved, not owned (#36 coordinator decision, 2026-11-05):
// CMTG secondary mode (DDI_FUNC_CTL2 bit 3), the VRR timing generator
// (VRR_CTL bits 31/29 and the guardband) and pipe scaler 1 bound to the pipe.
// Linux reads all three out (intel_cmtg.c, intel_vrr_get_config,
// skl_scaler_get_config). The RAM path only writes the double-buffered
// PLANE_SURF, so none of them is written; out records their words, and every
// consumer must use them (scaled pipe source, VRR vmax and guardband).
//
// This is one prerequisite, NOT a PlaneLease: no DMC software queue exclusion,
// pending flip retirement, other-plane bandwidth, PLL/link, DDB/WM qualification
// or physical panel routing proof is supplied. Caller must prevent subsequent
// state changes. Output is replaced only after two identical valid captures.
Status checkInheritedFeatures(Registers &,const InheritedPower &,uint8_t pipe,
                              InheritedLinkRoute &out);
}
