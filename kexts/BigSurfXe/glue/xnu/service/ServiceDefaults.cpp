// SPDX-License-Identifier: MIT
// Weak D0 defaults for seams X13 implements (bsxe_service.hpp). The strong definitions in glue/stages replace
// them at link time; until then the service links and D0 (BSXE_MAX_STAGE 1) never reaches them except as
// noted. bsxe_irq_disable_all has no default: X7 defines it (bsxe_pci.cpp, PLAN-ADDENDA A26).
#include "ServiceInternal.hpp"
#include "bsxe_hooks.h"
#include "bsxe_service.hpp"

namespace bsxe {

__attribute__((weak)) int32_t stageRun(const WorkItem &item) {
    // D0: the only reachable item besides Stage1 is AbortRelease after a stage-1 failure, and nothing is live
    // then. Anything else means a stage was allowed without its body.
    if (item.work == Work::AbortRelease) return 0;
    bsxe_log_v1("step", kRcGateProtocol, "what=no-stage-body");
    return kRcGateProtocol;
}

__attribute__((weak)) int32_t stageGateCheck(const WorkItem &, int) { return 0; }

__attribute__((weak)) void stageQuiesce(bool) {}

// D0 has no xe: the machine never admits a suspend (no stage 4), so these are not reached.
__attribute__((weak)) int32_t stagePmSuspend(PmTarget) { return -kEINVAL; }
__attribute__((weak)) int32_t stagePmResume(PmTarget) { return -kEINVAL; }

#if BSXE_UAPI
// K1: no gate exists yet, so nothing can enter: quiet, never overdue, no counters. K2's glue/xnu/uapi replaces these.
__attribute__((weak)) bool uapiGateSet(UapiGateMode) { return false; }
__attribute__((weak)) void uapiBindBootOutcome(const BigSurfBoot::Outcome *) {}
__attribute__((weak)) bool uapiGateQuiet() { return true; }
__attribute__((weak)) uint64_t uapiGateSuspend(unsigned) { return 0; }
__attribute__((weak)) void uapiGateResume() {}
__attribute__((weak)) void uapiJobCounts(uint64_t &submitted, uint64_t &done) { submitted = done = 0; }
__attribute__((weak)) bool uapiOldest(uint64_t, UapiOverdue &out) {
    out = UapiOverdue{};
    return false;
}
__attribute__((weak)) void uapiStatsFill(UapiStats &) {}
__attribute__((weak)) void uapiNoteSlowCloses() {}
__attribute__((weak)) int uapiSlowCloseText(char *buf, size_t size) {
    if (size) buf[0] = 0;
    return 0;
}
#endif

}  // namespace bsxe
