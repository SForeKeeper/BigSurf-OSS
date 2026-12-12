// SPDX-License-Identifier: MIT
#pragma once
#include "DisplayCoreOwner.hpp"
#include "InheritedFeatures.hpp"
#include "InheritedTiming.hpp"

namespace BigSurfDisplay {
enum class InheritedC10State : uint8_t {Empty,Held,Faulted,Recovering};
// Narrow inherited A/B DP-SST message lease.
// Requires the exclusively opened core's serialization gate around every call.
// Only adopts firmware that has never enabled any checked DMC event handler;
// enabled/neutralized handlers need a different, firmware-qualified owner.
// It never pauses firmware, disables PSR, changes a PLL or trains a link.
class InheritedC10Owner final : public C10MessageLease {
public:
    InheritedC10Owner(DisplayCoreOwner &core,uint8_t pipe,C10MessageProfile profile)
        :core_(core),pipe_(pipe),profile_(profile) {}
    InheritedC10Owner(const InheritedC10Owner &)=delete;
    InheritedC10Owner &operator=(const InheritedC10Owner &)=delete;
    Status open();
    // Software state only; readClock/recover/close check the live
    // prerequisites at entry and exit around their message transactions.
    Status c10MessageReady(C10Port) const override;
    // Integration guard (live): snapshots must come from this exact core/pipe owner.
    Status readyFor(const DisplayCoreOwner &core,uint8_t pipe) const {
        if(&core!=&core_ || pipe!=pipe_)return Status::Ownership;
        auto status=c10MessageReady(profile_.port);
        return status==Status::Ok?prerequisites():status;
    }
    Status readClock(C10ActiveClock &);
    // Capture clock + pipe timing in this ownership interval. Bracket timing
    // with matching physical PLL captures; publish both outputs atomically.
    Status readLink(C10ActiveClock &,InheritedTiming &);
    // Explicit recovery resets both message wires under the same guards. No
    // recovery is authorized after losing power, routing or firmware ownership.
    Status recover();
    // Read-only retirement: retain the port/core on pending/reset/response
    // state or lost ownership. No automatic destructor cleanup is performed.
    Status close();
    InheritedC10State state() const {return state_;}
private:
    DisplayCoreOwner &core_;uint8_t pipe_;C10MessageProfile profile_;
    DisplayCoreUse use_{};C10PortState port_{};
    InheritedC10State state_=InheritedC10State::Empty;
    Status prerequisites() const;
    Status busIdle() const;
};
}
