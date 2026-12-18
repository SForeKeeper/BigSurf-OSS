// SPDX-License-Identifier: MIT
// System suspend and resume sequences for the live device, based on the S4 path from #683 H2.2.
// hardware-independent like StageCore (no IOKit, no allocation). The service (BigSurfXe.cpp) runs them on its power
// thread between StageMachine::suspendBegin/suspendEnd and resumeBegin/resumeEnd, and acknowledges the power plane
// after each. The kernel seams are in StageXnu.cpp; the host fake is tests/stages/PmTests.cpp.
//
// Suspend, in Linux's order (Linux freezes user space before any device callback; the uAPI gate takes its place):
//   1. gateSuspend: the gate refuses new entries (they wait outside the driver) and waits for those in flight;
//   2. xeSuspend: bsxe_sx_suspend (waitboost off, forcewake hold released, the bridge parked, xe_pm_suspend);
//   3. pciSuspend, after a suspend that succeeded: Bus Master off, as Linux's xe_pci_suspend does with
//      pci_disable_device (xe_pci.c:1329-1330); config-space save and the power state are IOPCIFamily's.
// A failed xe suspend reopens the gate only after its recovery made every GT usable. If recovery failed, the gate
// stays closed until the service's existing release path freezes it and gives up ownership.
//
// Resume (Linux xe_pci_resume: pci_restore_state, pci_enable_device, pci_set_master, xe_pm_resume):
//   1. pciResume: the config cache is dropped and Memory and Bus Master are set (IOPCIFamily restored the space);
//   2. xeResume: bsxe_sx_resume (the bridge's GGTT entries rewritten, xe_pm_resume, the GuC checked, the bridge back);
//      a failure leaves xe wedged (its ioctls answer -ECANCELED), never a device the gate still holds;
//   3. gateResume: the gate opens and the waiting entries enter, also after a failed resume.
#ifndef BSXE_PMCORE_HPP
#define BSXE_PMCORE_HPP

#include <stdint.h>

namespace bsxe {

// Up to this long for the entries in flight to leave the driver before the suspend gives up (EBUSY). xe's own
// non-wait ioctls finish in well under it (the monitor quarantines a non-wait entry at 10 s).
constexpr unsigned kPmDrainMs = 5000;

enum class PmTarget { Release, S4, S0ix };

// XNU publishes kIOPMSleepTypeDeepIdle (7) as IOPMSystemSleepType before powering drivers down.
constexpr PmTarget pmTarget(bool s4, bool s0ix, uint32_t sleepType) {
    if (s0ix && sleepType == 7) return PmTarget::S0ix;
    return s4 ? PmTarget::S4 : PmTarget::Release;
}

class PmSeams {
public:
    virtual uint64_t gateSuspend(unsigned timeoutMs) = 0;  // entries still in flight after the wait (0: drained)
    virtual void gateResume() = 0;
    virtual void pciSuspend() = 0;  // Bus Master off (#749)
    virtual void pciResume() = 0;
    // recovered is true only when a failed bsxe_sx_suspend restored every GT and the gate may reopen.
    virtual int xeSuspend(bool &recovered) = 0;
    virtual int xeResume() = 0;   // bsxe_sx_resume: 0 or a negative errno, the device wedged on failure

protected:
    ~PmSeams() = default;
};

// 0, or a negative errno (-kEBUSY: the gate did not drain). A failed recovery leaves the gate closed for release.
int32_t pmSuspend(PmSeams &s);
// 0, or xeResume's error; the gate is open on return either way.
int32_t pmResume(PmSeams &s);

}  // namespace bsxe

#endif
