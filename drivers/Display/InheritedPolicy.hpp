// SPDX-License-Identifier: MIT
#pragma once
#include "InheritedResources.hpp"

namespace BigSurfDisplay {
struct InheritedPolicyUse {uint64_t id=0,generation=0;};
enum class InheritedPolicyState : uint8_t {Empty,Held,Faulted};
// Concrete retained resource/PMDemand owner for the initial inherited A/B path.
// The core is already open; every call is serialized by its single display
// client. This owns the active port leases, resource snapshot and ONE persistent
// PmDemand object. Never reconstruct that object after a partial write.
// Does not implement PlaneLease: pending plane/console retirement is separate.
class InheritedPolicy final {
public:
    // use: PreservedFlip only for the RAM flip (PLANE_SURF only, inherited
    // mode); every geometry-changing path keeps Formula (PolicyChecks.hpp).
    InheritedPolicy(DisplayCoreOwner &core,C10MessageProfile pipeA,C10MessageProfile pipeB,bool vtdActive,
                    InheritedWatermarkUse use=InheritedWatermarkUse::Formula)
        :core_(core),a_(core,0,pipeA),b_(core,1,pipeB),links_{&a_,&b_},
         demand_(core.registers(),core.delay(),true),vtdActive_(vtdActive),use_(use) {}
    InheritedPolicy(const InheritedPolicy &)=delete;
    InheritedPolicy &operator=(const InheritedPolicy &)=delete;
    // Acquires the exclusive policy slot and active ports, captures all RAM
    // resources, saves the idle inherited request, then obtains a fresh ACK for
    // max(inherited,required). Never lowers a resource request during adoption.
    // PreservedFlip posts nothing: it holds and verifies the inherited request.
    Status open();
    // Probe only (#36 K5): open() without negotiate(). Captures the same
    // resources and the inherited request and computes requested() ("would
    // request"), but never posts PMDemand. The policy is not Held; call close(),
    // which then restores nothing because no request was attempted.
    // Evaluates every check it can (#36): refusals with valid inputs are
    // collected and evaluation continues; the first refusal is returned and
    // checks() lists all of them, plus the inherited watermark values.
    Status preview();
    // Retry only the retained known target. Also usable after a failed ready()
    // while consumers remain; it never changes the saved baseline or snapshot.
    Status negotiate();
    // Read-only current ownership/resource/request verification. A failure
    // faults this policy and keeps every consumer and lower-level lease alive;
    // a Busy (transient, #44) fails the call without faulting.
    Status ready();
    Status readyFor(const DisplayCoreOwner &core) {return &core==&core_?ready():Status::Ownership;}
    // Core/exclusion/resource check made once at the entry of each PMDemand
    // operation (negotiate, ready, close), including while restoring.
    Status displayReady() const;
    Status retainUse(InheritedPolicyUse &);
    Status retainPlaneUse(uint8_t pipe,InheritedPolicyUse &);
    Status planeReady(const DisplayCoreOwner &,uint8_t pipe,InheritedPolicyUse);
    // Caller certifies that the dependent RAM/plane operation has retired.
    // Release is bookkeeping only, including in Faulted state.
    Status releaseUse(InheritedPolicyUse);
    unsigned retainedUses() const;
    // No policy writes. Repair faulted C10 wires under their original guards,
    // including after failed preparation, so explicit close may be retried.
    Status recoverMessages();
    // Busy with consumers. Otherwise restore/ACK the saved policy before
    // releasing ports and the core token. QCLK index is firmware-selected;
    // restoration requests zero instead of replaying an old selected index.
    // Any attempted restore permanently prevents negotiation/reuse until close.
    Status close();
    InheritedPolicyState state() const {return state_;}
    bool restoring() const {return restoring_;}
    const InheritedResources &resources() const {return resources_;}
    // requested(): the target a programming path posts (on the flip-only
    // path only the "would request"); held(): what ready() verifies, the
    // posted target or, on the flip-only path, the inherited request.
    const PmDemandParams &requested() const {return target_;}
    const PmDemandParams &held() const {return held_;}
    const PmDemandParams &inherited() const {return original_;}
    // The last preview's evaluated checks; kept across close().
    const PolicyChecks &checks() const {return checks_;}
    InheritedWatermarkUse watermarkUse() const {return use_;}
private:
    DisplayCoreOwner &core_;
    InheritedC10Owner a_,b_;InheritedC10Owner *links_[2];
    PmDemand demand_;bool vtdActive_;InheritedWatermarkUse use_;
    PolicyChecks checks_{};
    DisplayCoreUse coreUse_{};
    InheritedResources resources_{};
    PmDemandParams original_{},target_{},held_{};
    InheritedPolicyState state_=InheritedPolicyState::Empty;
    bool resourcesKnown_=false,originalKnown_=false,requestAttempted_=false,restoring_=false,restored_=false;
    uint64_t generation_=0,nextGeneration_=1,nextUse_=1,uses_[8]{};
    uint8_t usePipes_[8]{}; // 0 generic, 1 pipe A, 2 pipe B; each pipe is exclusive
    Status retain(uint8_t role,InheritedPolicyUse &);
    Status verifyRequest(const PmDemandParams &);
};
}
