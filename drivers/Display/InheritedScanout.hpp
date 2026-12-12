// SPDX-License-Identifier: MIT
#pragma once
#include "InheritedPolicy.hpp"
#include "InheritedPlane.hpp"

namespace BigSurfDisplay {
enum class InheritedScanoutState : uint8_t {Empty,Held,Faulted};
// Concrete PlaneLease over the retained core/port/resource/PMDemand owner.
// Caller serializes all calls and plane writes. GPU-visible backing ownership,
// CPU writer quiescence, console publication and RAM lifetime remain with
// RamHandoff/the framebuffer. This class never writes a surface register.
class InheritedScanout final : public PlaneLease {
public:
    InheritedScanout(DisplayCoreOwner &core,InheritedPolicy &policy,uint8_t pipe)
        :core_(core),policy_(policy),pipe_(pipe) {}
    InheritedScanout(const InheritedScanout &)=delete;
    InheritedScanout &operator=(const InheritedScanout &)=delete;
    // expectedGpuAddress is independently derived from the checked GOP map.
    // Hold a policy consumer before observing any pending state. Require the
    // expected surface live with unchanged configuration across two full frame
    // advances before publishing the lease. An initial failure retains the use
    // for explicit close; it has never authorized a plane write.
    Status open(const Scanout &,uint64_t expectedGpuAddress,uint32_t timeoutUs);
    Status ready(uint8_t pipe) const override;
    // A programmed RAM surface returns Busy without releasing the policy.
    // An inherited address still awaiting its live latch is waited out.
    // After the caller returns to the inherited address, prove another two-frame
    // retirement before releasing this use. Failure leaves a Held lease usable
    // for the caller's guarded return/recovery, subject to ready(). An initially
    // failed adoption can close without a frame wait: it authorized no writes.
    Status close(uint32_t timeoutUs);
    InheritedScanoutState state() const {return state_;}
    const PlaneSnapshot &inherited() const {return original_;}
private:
    DisplayCoreOwner &core_;InheritedPolicy &policy_;uint8_t pipe_;
    InheritedPolicyUse use_{};
    Scanout geometry_{};uint64_t oldGpu_=0;PlaneSnapshot original_{};
    InheritedScanoutState state_=InheritedScanoutState::Empty;
    Status settle(uint32_t timeoutUs,bool returning,PlaneSnapshot &);
};
}
