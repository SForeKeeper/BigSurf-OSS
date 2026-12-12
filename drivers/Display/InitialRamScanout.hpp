// SPDX-License-Identifier: MIT
#pragma once
#include "InheritedProbe.hpp"
#include "InheritedScanout.hpp"
#include "RamHandoff.hpp"

namespace BigSurfDisplay {
// Read-only FIFO-underrun evidence around the one surface switch. Linux
// reports Xe2 (gen8+ DE) pipe underruns through GEN8_DE_PIPE_IIR(pipe) bit 31,
// GEN8_PIPE_FIFO_UNDERRUN (intel_display_regs.h, intel_display_irq.c), with
// ISR 0x44400, IMR 0x44404 and IIR 0x44408, +0x10 per pipe. IIR is never
// cleared here (a write). IIR latches only events IMR leaves unmasked, so a
// masked bit 31 limits the evidence to the live ISR samples.
struct UnderrunEvidence {
    static constexpr uint32_t isr=0x44400,imr=0x44404,iir=0x44408,underrun=1U<<31;
    // flags: 0 = no underrun observed
    static constexpr uint32_t afterIsr=1,newlyLatched=2,latchedBefore=4,unread=8;
    uint32_t before[3]{},after[3]{}; // ISR, IMR, IIR
    uint32_t flags=unread;
    bool masked() const {return (before[1]|after[1])&underrun;}
};
enum class InitialRamState : uint8_t {Empty,Prepared,Active,Returned,Faulted,Closed};
// One initial console handoff. Construct after the real core/probe are held,
// outside framebuffer gates. The framebuffer owns the borrowed core/handoff
// for this entire object's lifetime. No destructor cleanup or implicit retry.
class InitialRamScanout final {
public:
    InitialRamScanout(DisplayCoreOwner &core,RamHandoff &handoff,const InheritedProbe &probe,
                      const Scanout &geometry,uint64_t oldGpu,bool vtdActive=true)
        :core_(core),handoff_(handoff),policy_(core,probe.profiles[0],probe.profiles[1],vtdActive,
                 InheritedWatermarkUse::PreservedFlip),
         owner_(core,policy_,probe.pipe),plane_(core.registers(),core.delay(),owner_,probe.pipe),
         geometry_(geometry),oldGpu_(oldGpu),pipe_(probe.pipe) {}
    InitialRamScanout(const InitialRamScanout &)=delete;
    InitialRamScanout &operator=(const InitialRamScanout &)=delete;
    // Sleepable, outside every workloop gate; memory service already prepared
    // with a qualified DMA mode. vtdActive (the 5% VT-d bandwidth tax) comes
    // from that decision: true for a device mapper, even one that may prove
    // to be an identity mapping; false for qualified identity (GSTS.TES=0),
    // as Linux intel_vtd_active() reports with translation disabled.
    Status prepare(IOMemoryMap *source);
    // Owning IOFramebuffer gate, after initial console pause, before any
    // aperture has been exported. One attempt; no allocation/lifecycle calls.
    // timeoutUs is the floor of the retirement wait: once the policy holds the
    // inherited timing, every wait uses retirementBudgetUs (3 x the longest
    // frame, VRR vmax included, capped at maxRetirementUs).
    Status activate(uint32_t timeoutUs,PlaneRetirement &);
    uint32_t budgetUs() const {return budgetUs_;}
    Status ready();
    // Explicit guarded return for a caller which owns CPU-writer pause and
    // subsequent aperture/console republication. The initial frontend does not
    // call this from stop: stop supplies no such republication boundary.
    Status returnToInherited(uint32_t timeoutUs,PlaneRetirement &);
    // #44: after a failed activate whose PLANE_SURF write may have landed, put
    // the inherited surface back (RamHandoff::revert) under the same leases.
    // Ok: Returned, the RAM unused by hardware and never exported, so
    // closeDisplay and RamHandoff::close may release everything.
    Status revertFlip(uint32_t timeoutUs,PlaneRetirement &);
    // The flip's lease Busy count and latest check name, and whether it
    // retired on a verified latch with the closing re-check Busy (#44).
    uint32_t flipBusyCount() const {return plane_.busyCount();}
    const char *flipBusyCheck() const {return plane_.busyName();}
    bool flipLatchedLeaseBusy() const {return plane_.latchedLeaseBusy();}
    // D4b: one PLANE_SURF write / one PLANE_SURFLIVE read, Active only;
    Status flip(uint32_t address);
    Status live(uint32_t &address);
    // #103 inputs of the mode list: the plane as it scans now and the
    // policy's retained observations (timing, latencies, watermarks).
    const PlaneSnapshot &planeSnapshot() const {return plane_.snapshot();}
    const InheritedResources &resources() const {return policy_.resources();}
    // Frame time of the inherited timing (VRR vmax), 0 before activate.
    uint32_t frameUs() const;
    // Serialized display teardown. Never writes a surface or assumes console
    // detachment: active/ambiguous RAM blocks cleanup. For an unsuccessful
    // pre-switch activation, retire the plane lease before restoring policy.
    // Successful close permits deleting this object; RamHandoff::close and
    // DisplayCoreOwner::close still belong outside all framebuffer gates.
    Status closeDisplay(uint32_t timeoutUs);
    InitialRamState state() const {return state_;}
    // Filled by activate() once the plane lease is held: before the switch and
    // after its retirement (or failure). Read-only; never changes the outcome.
    const UnderrunEvidence &underrun() const {return underrun_;}
    uint8_t pipe() const {return pipe_;}
    // The policy's evaluated checks (refusals, inherited watermark values).
    const PolicyChecks &policyChecks() const {return policy_.checks();}
private:
    DisplayCoreOwner &core_;RamHandoff &handoff_;
    InheritedPolicy policy_;InheritedScanout owner_;InheritedPlane plane_;
    Scanout geometry_;uint64_t oldGpu_;uint8_t pipe_;
    InitialRamState state_=InitialRamState::Empty;
    UnderrunEvidence underrun_{};
    uint32_t budgetUs_=0; // 0 until the policy has captured the timing
    uint32_t wait(uint32_t timeout) const {return budgetUs_>timeout?budgetUs_:timeout;}
    bool readPipeInterrupts(uint32_t (&out)[3]);
    uint32_t underrunFlags(bool before,bool after,const UnderrunEvidence &) const;
};
}
