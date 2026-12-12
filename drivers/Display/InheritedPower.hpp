// SPDX-License-Identifier: MIT
#pragma once
#include "DisplayCore.hpp"

namespace BigSurfDisplay {
enum class InheritedPowerState : uint8_t { Empty, Held, Faulted };

struct PoweredPipes {
    uint8_t present=0,powered=0;
};
// Read only always-on identity/fuse/power registers. Identify present powered
// pipes before acquiring them, never by probing an unpowered pipe register.
// Requires exclusive serialization against firmware/power/reset changes across
// discovery and acquire. This observation is not itself a power lease.
Status readPoweredPipes(Registers &,PoweredPipes &out);

// Adopt already-powered Xe2-LPD wells for pipes A-D. This is not a cold
// power-on sequence: requiring the original state/fuses before each request
// avoids power cycling a live pipe or silently skipping its IRQ initialization.
// The caller must exclusively serialize display power/reset/modeset operations
// for this object's lifetime, including failures. No internal lock is implied.
//
// Only the DRIVER request bits in 0x45404 are written. DC transitions must be
// disabled already; enabling/disabling DMC or exiting an inherited DC state is
// outside this adoption path. Holding these wells alone does not qualify RAM
// bandwidth, PSR/FBC exclusion, or a PlaneLease.
class InheritedPower final {
public:
    InheritedPower(Registers &r,Delay &d):registers_(r),delay_(d) {}
    InheritedPower(const InheritedPower &)=delete;
    InheritedPower &operator=(const InheritedPower &)=delete;
    // Bits 0..3 = A..D. A uses PG1 -> PGA; B/C/D use PG1 -> PG2 -> PGx.
    Status acquire(uint8_t pipeMask);
    // #36 probe level 1: hold the same wells by observation only. Writes
    // nothing: every required well's status bit must already be on and some
    // requester (BIOS, KVM, debug or driver) must already hold it. A well that
    // is off is NotReady and is never requested; ready() re-observes.
    Status observe(uint8_t pipeMask);
    bool observing() const { return observing_; }
    Status ready() const;
    // Restore only our added requests, children before parents. Each well must
    // still have a BIOS/KVM/debug request before our request may be withdrawn.
    // If that cannot be proven, retain the requests and return Busy. This is
    // deliberately not a full pipeline shutdown operation.
    // Can recover an ambiguous acquire/restore failure; never retries acquire.
    Status restore();
    InheritedPowerState state() const { return state_; }
    uint32_t retainedRequests() const { return added_; }
    uint8_t pipes() const { return pipes_; }
private:
    Registers &registers_; Delay &delay_;
    InheritedPowerState state_=InheritedPowerState::Empty;
    uint8_t pipes_=0;
    uint32_t required_=0,inherited_=0,added_=0,fuses_=0;
    bool observing_=false;
    Status plan(uint8_t pipeMask);
    Status dcOff() const;
    Status inspect(uint32_t &driver,uint32_t &external) const;
    Status wait(uint32_t mask,uint32_t expected) const;
    Status fail(Status error);
};
}
