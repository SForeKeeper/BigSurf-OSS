// SPDX-License-Identifier: MIT
// #47 xe internal I3: the service's seams for xe display.
// Build profile disp puts glue/xnu/display on the include path (include set kms_cxx); its hook header runs the
// display pre-checks after the stage-2 probe, refuses stage 6, abort and U close once xe owns the display, and
// registers the display sysctls. Every other profile gets these empty forms, so its objects stay unchanged; the
// call sites sit on existing lines (StageXnu.cpp probeStage2a, BootStageRequest.inc, BigSurfXe.cpp
// requestUapiInternal, ServiceSysctl.cpp register/unregister).
#ifndef BSXE_DISPLAY_SEAM_H
#define BSXE_DISPLAY_SEAM_H
#if __has_include(<bsxe_display_hook.h>)
#include <bsxe_display_hook.h>
#else
#define BSXE_DISPLAY_STAGE2(rc) (rc)
#define BSXE_DISPLAY_REFUSE_STAGE(n)
#define BSXE_DISPLAY_REFUSE_UAPI(v)
#define BSXE_DISPLAY_START(service)
#define BSXE_DISPLAY_STOP()
#ifndef BSXE_DISPLAY_OWNS
#define BSXE_DISPLAY_OWNS() false
#endif
#ifndef BSXE_DISPLAY_CLAIM_BEFORE_READY
#define BSXE_DISPLAY_CLAIM_BEFORE_READY()
#endif
#endif
#endif
