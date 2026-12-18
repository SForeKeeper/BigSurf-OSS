// SPDX-License-Identifier: MIT
// Pure decisions for BigSurfXe's internal-panel takeover. The XNU display bridge feeds register, registry and DRM
// state into these checks, and DisplayTakeoverTests.cpp runs the same decisions on host doubles. The display-profile
// build is the only consumer.
#pragma once
#include <stdint.h>

#include "TakeoverChecks.hpp"

namespace bsxe::display {

// Where the takeover stands. Admitted: the pre-checks passed and probe_display is set; Noirq..Init: xe's display
// init steps began (xe_display.c, fork edit E-DISP-STEP); Owned: intel_display_driver_probe returned 0, xe drives
// the panel; Dead: display init failed or Linux tore the display down.
enum class Step : uint8_t { Idle, Declined, Admitted, Noirq, Noaccel, Init, Owned, Dead };
const char *stepName(Step s);
// From Noirq on Linux's display code has written display registers (power wells, DMC, CDCLK readout, outputs);
// its teardown (intel_display_driver_remove*, intel_display_driver_unregister) switches the panel off and nothing
// relights it, so stage 6, an abort and the U close are refused until the reboot (G7).
inline bool owns(Step s) { return s == Step::Noirq || s == Step::Noaccel || s == Step::Init || s == Step::Owned; }
// #108: the KMS bridge's locks (DEFINE_MUTEX, glue/xe/bsxe_kms_bridge.c) are SYSINITs of the shim port, which
// stage 1 starts long after the service started; a locked call before that panics in sx_check. The stage-2
// decision (any step but Idle) comes after stage 1, so from then on the report and the sysctls may call the bridge.
inline bool bridgeReady(Step s) { return s != Step::Idle; }
// #108 R2 (PLAN-xe-internal 2.1 row 7): with xe display owning the panel, slot 0's claim commit runs in the boot
// task once U opened (user access), before it decides Ready, once per boot. It cannot wait for the framebuffer's
// bind: BigSurfAccel binds slot 0 only when IOFramebuffer probes the accelerator, at WindowServer's first open, and
// the hold keeps WindowServer from opening (run 20261112T094323: bind 10 ms after the timeout). The bind then finds
// the head claimed. A failed claim still lets Ready through: the bind tries the claim again.
inline bool claimsBeforeReady(Step s, bool userAccess, bool tried) { return s == Step::Owned && userAccess && !tried; }
// #108: the operator's check and claim, decided once where the sysctl enters the bridge. ENXIO: the bridge's locks
// do not exist yet. EACCES: xe probes display (any step but Declined) and sub-stage U has not run
// xe_display_register, so Linux admits only the stage-3 worker (intel_display_driver_check_access): connector detect
// would keep the old status and intel_atomic_check answer -ENODEV. 0: let the bridge answer.
int bridgeEntry(Step s, bool userAccess);

// The first reason the takeover is declined, in the order of section 2.4 (None: admitted).
enum class Decline : uint8_t { None, Guard, NoRamBlock, ReadFault, T1, T2, T2Pipe, T3, T4, T5, Claim };
const char *declineName(Decline d);

struct AdmitInputs {
    bool guard;                         // NVRAM bigsurf-xe-display-guard present (written by the dark timer)
    bool ramBlock;                      // DisplayEarly's block published, state redirected
    bool registersRead;                 // every pre-check register read without a fault
    bool t1;                            // the plane surface lies in the main or the alias binding of the block
    takeover::PlaneVerdict t2;          // skl_get_initial_plane_config accepts plane 1 on that binding
    bool t2Pipe;                        // pipe source = plane size, scalers off
    bool t3;                            // DBUF not misconfigured for pipe A alone
    takeover::CdclkVerdict t4;          // CDCLK kept by readout and sanitize
    takeover::VbtVerdict t5;            // OpRegion VBT with an eDP child on port A
};
Decline admit(const AdmitInputs &in);
// An admitted boot claims the display from DisplayEarly ("BigSurfDisplayClaim", drivers/Display
// TakeoverFallback.hpp) before probe_display is set. A refused claim declines and leaves the inherited RAM scanout
// untouched rather than letting two drivers program the display engine.
Decline afterClaim(Decline admitted, bool claimed);
// The first transition into Dead after Linux began display writes asks DisplayEarly for one synchronous reclaim.
bool reclaims(Step before, Step after);
// BigSurfDisplayReclaim returns the numeric ReclaimVerdict from drivers/Display/TakeoverFallback.hpp. Rewritten is
// the only result that restores a picture in the current boot; a disabled pipe, changed timing, call failure or
// malformed verdict needs the same one-boot guard and bounded restart as the dark timer.
enum class ReclaimOutcome : uint8_t { NotNeeded, Rewritten, PipeOff, TimingChanged, Failed };
ReclaimOutcome reclaimOutcome(Step before, Step after, bool callSucceeded, uint32_t verdict);
const char *reclaimOutcomeName(ReclaimOutcome outcome);

// G7: the request's errno (0: let it through).
constexpr int kStageRelease = 6, kStageAbortRequest = 99;
int refuseStage(int stage, Step s);
int refuseUapi(int v, Step s);

// Sampled every kSampleMs while xe owns the display. Lit means the transcoder is enabled, link status is good and
// the frame counter moved since the previous sample. Darkness counts only while the CRTC should be lit. The timer
// and synchronous Dead recovery share fired_: either path can request one guard write and one restart per boot.
struct LitSample {
    bool shouldBeLit;    // pipe A's CRTC has a mode and no DPMS off was requested (#45 G7: a failed wake counts)
    bool transcoder;     // TRANSCONF_A enable
    bool linkGood;       // eDP-1 link-status GOOD
    uint32_t frame;      // PIPE_FRMCOUNT_A
};
enum class DarkAction : uint8_t { None, GuardAndRestart };
class DarkTimer {
public:
    static constexpr uint64_t kDarkMs = 90000, kSampleMs = 10000;
    DarkAction tick(const LitSample &s, bool hold, uint64_t nowMs);
    DarkAction recover(ReclaimOutcome outcome);
    bool dark() const { return dark_; }
    bool fired() const { return fired_; }
    uint64_t darkMs(uint64_t nowMs) const { return dark_ && nowMs > since_ ? nowMs - since_ : 0; }

private:
    bool haveFrame_ = false, dark_ = false, fired_ = false;
    uint32_t frame_ = 0;
    uint64_t since_ = 0;
};

}  // namespace bsxe::display
