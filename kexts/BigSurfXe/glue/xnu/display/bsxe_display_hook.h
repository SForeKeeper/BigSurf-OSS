// SPDX-License-Identifier: MIT
// #47 xe internal I3: on the include path in build profile disp only (include set kms_cxx), reached through
// glue/xnu/service/bsxe_display_seam.h. glue/xnu/display/bsxe_display_xnu.cpp implements the functions.
#pragma once
#include <stdint.h>

class BigSurfXe;

namespace bsxe {

// After the stage-2 probe (rc 0: it passed): the display pre-checks; on a pass xe_modparam.probe_display is set
// before xe_pci_probe runs. Returns rc unchanged: a declined takeover never fails stage 2.
int32_t displayAfterProbe(int32_t rc);
// 0, or an errno that refuses the request: stage 6 and abort (99), and the U close, while xe owns the display.
int displayRefuseStage(int stage);
int displayRefuseUapi(int v);
// Service start/stop registers the display controls and reads the persistent guard. Start runs before stage 1 starts
// the shim port, so it calls nothing in the KMS bridge. Stop cancels the timer before releasing state.
void displayStart(BigSurfXe *service);
void displayStop();
// #108: xe display owns the head (display::owns): the probe's scanout check compares only the balloons then.
bool displayOwns();
// #108 R2: the boot task, in state Open before it decides Ready: slot 0's claim commit (display::claimsBeforeReady),
// logged `display-claim when=before-ready` and reported. Blocks for the modeset (about 1.3 s).
void displayClaimBeforeReady();

}  // namespace bsxe

#define BSXE_DISPLAY_STAGE2(rc) (bsxe::displayAfterProbe(rc))
#define BSXE_DISPLAY_REFUSE_STAGE(n) { const int displayRefused_ = bsxe::displayRefuseStage(n); if (displayRefused_) return displayRefused_; }
#define BSXE_DISPLAY_REFUSE_UAPI(v) { const int displayRefused_ = bsxe::displayRefuseUapi(v); if (displayRefused_) return displayRefused_; }
#define BSXE_DISPLAY_START(service) bsxe::displayStart(service);
#define BSXE_DISPLAY_STOP() bsxe::displayStop();
#define BSXE_DISPLAY_OWNS() (bsxe::displayOwns())
#define BSXE_DISPLAY_CLAIM_BEFORE_READY() (bsxe::displayClaimBeforeReady())
