// SPDX-License-Identifier: MIT
#pragma once
#include "DisplayIo.hpp"
#include "InheritedPower.hpp"
#include "LunarNative.hpp"

namespace BigSurfDisplay {
struct DisplayCoreUse {uint64_t id=0,generation=0;};
enum class DisplayCoreOwnerState : uint8_t {Empty,Held,Faulted};
// Concrete display-core power/transport owner over the exclusively opened GPU
// controller. Adopts ALL present powered pipes before global resource access.
// One controller display client is permitted; that client serializes all calls,
// including its PMDemand/reset/firmware configuration clients. Autonomous DMC,
// C10/PSR ownership and RAM resource qualification remain separate requirements.
// This implements DisplayCoreLease, not PlaneLease.
class DisplayCoreOwner final : public DisplayCoreLease {
public:
    explicit DisplayCoreOwner(BigSurfGpu::Controller &controller):io_(controller),power_(io_,io_) {}
    DisplayCoreOwner(const DisplayCoreOwner &)=delete;
    DisplayCoreOwner &operator=(const DisplayCoreOwner &)=delete;
    // Sleepable lifecycle outside every workloop gate. A partial failure retains
    // its transport and any uncertain well requests until close() succeeds.
    Status open();
    // #36 probe level 1: the same open with InheritedPower::observe, so no
    // power-well driver request is posted. An off well is NotReady.
    Status observe();
    Status close();
    Status displayReady() const override;
    // A use token pins this owner across a dependent plane, queue or firmware lease.
    // Port and policy checks validate only the token (0 MMIO); callers pair them
    // with one displayReady() per operation.
    // Retain before beginning hardware use; release ONLY after that use has
    // actually retired/restored, including on failure. Tokens are bookkeeping,
    // not a substitute for hardware retirement. No allocations or controller
    // lock calls, so they may be used under the display's serialization gate.
    Status retainUse(DisplayCoreUse &);
    // Reserve both physical lanes of an A/B port against other core clients.
    // This is software exclusivity only; the port client must qualify hardware.
    Status retainPort(C10Port,DisplayCoreUse &);
    Status portReady(C10Port,DisplayCoreUse) const;
    // One client owns global PMDemand negotiation/recovery at a time.
    Status retainPolicy(DisplayCoreUse &out) {return retain(3,out);}
    Status policyReady(DisplayCoreUse token) const {return useReady(3,token);}
    Status releaseUse(DisplayCoreUse);
    unsigned retainedUses() const;
    DisplayCoreOwnerState state() const {return state_;}
    uint8_t pipes() const {return pipes_.powered;}
    const InheritedPower &power() const {return power_;}
    Registers &registers() {return io_;}
    Delay &delay() {return io_;}
    const DisplayIo &io() const {return io_;}
    void freezeTrace() {io_.freezeTrace();}
private:
    mutable DisplayIo io_;
    InheritedPower power_;
    PoweredPipes pipes_{};
    DisplayCoreOwnerState state_=DisplayCoreOwnerState::Empty;
    uint64_t generation_=0,nextGeneration_=1,nextUse_=1,uses_[16]{};
    uint8_t ports_[16]{}; // 0 generic, 1/2 port A/B, 3 policy, 4/5 PPS0/1
    Status retain(uint8_t port,DisplayCoreUse &);
    Status useReady(uint8_t kind,DisplayCoreUse) const;
    Status openWith(bool observeOnly);
};
}
