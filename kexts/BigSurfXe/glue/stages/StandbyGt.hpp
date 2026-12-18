// SPDX-License-Identifier: MIT
// The GT half of the runtime standby: after the standby turned the heads off, or macOS display sleep did, the GT
// may enter RC6, and at the end it is put back as the session runs it. Hardware-independent like StageCore (no
// IOKit, no allocation). The service (BigSurfXe::callPlatformFunction) calls standbyGtEnter after a DISPLAY_OFF
// that holds a head or finds one asleep and after a DISPLAY_SLEPT that finds one asleep, and standbyGtExit before
// every DISPLAY_ON's relight, which is Linux's order in xe_pm_runtime_suspend (display, then GT) and
// xe_pm_runtime_resume (GT, then display). After macOS display sleep the relight is the framebuffer's own power
// op and runs beside the DISPLAY_ON rather than after it; bsxe_kms_sleep_wake (bsxe_kms_bridge.c) says why that
// commit does not depend on this step. The kernel seams are in StageXnu.cpp; the host fake is
// tests/stages/StandbyGtTests.cpp.
//
// What stands between the GT and RC6 depends on the GPU power level of the boot:
//   level 0 and 1: stage 4 took a forcewake reference on every domain of every GT for the session, and xe's GuC PC
//     start left RC6 disabled (RC_CONTROL 0). Enter releases the reference, lowers GTs without active SLPC to the
//     efficient frequency RPe (RPNSWREQ, as pc_set_cur_freq and mtl_get_rpe_freq in xe_guc_pc.c do, with rpn_freq
//     fallback if RPe is zero), enables host RC6, and programs RC_IDLE_HYSTERSIS to 0x30D (1.00 ms in 1,280 ns units)
//     before latching RC_CONTROL (#1041); exit disables RC6, restores rp0_freq on GTs without SLPC (matching E-PC-5),
//     and takes the session reference back.
//   level 2 and 3: the GuC owns RC6 and no reference is held, so neither call changes anything.
// RPe (800 MHz primary GT0, 400 MHz media GT1 on Lunar Lake) shares the Vmin GT rail floor with rpn_freq (100 MHz)
// while finishing dark background DRM_IOCTL_XE_EXEC bursts ~8x faster so CPU fence waiters do not spin in C0, and the
// 1.00 ms standby hysteresis (replacing xe_gt_idle_enable_c6's 5 s bring-up value while leaving Stage R's selftest on
// bsxe_sx_c6 untouched) returns GT0 to RC6 1.0 ms after each burst instead of holding RP0 for 5 s. The media GT of
// Lunar Lake does not enter its C6 without the GSC firmware, which BigSurfXe does not load; BigSurfXeStandbyABI.h
// gives the source. It still drops its unslice request to RPe across the interval and receives the same RC6 enable as
// Linux writes to every GT, and the snapshot's rc_control and gt_c_state show what each GT made of it.
#ifndef BSXE_STANDBYGT_HPP
#define BSXE_STANDBYGT_HPP

#include <stdint.h>

#include "Core.hpp"

namespace bsxe {

// The calls return 0 or a negative errno (bsxe_stage_xe.h).
class StandbyGtSeams {
public:
    virtual int powerLevel() = 0;      // bsxe_gpu_power_level
    virtual bool holding() = 0;        // bsxe_sx_holding: the session reference is held
    virtual int hold(bool on) = 0;     // bsxe_sx_hold
    virtual int c6(bool enable) = 0;   // bsxe_sx_standby_c6: RC6, 1.0 ms hysteresis and RPe/rp0 on every GT under XE_FW_GT

protected:
    ~StandbyGtSeams() = default;
};

// Zero-initialized at load. `released` is set from the enter that released the session reference until an exit
// restored the session's state; `rehold` says that exit owes the reference (it was held at the enter). Both are
// written only by the two functions below, which the service runs one at a time.
struct StandbyGtState {
    bool released;
    bool rehold;
};

constexpr int kStandbyGtNoDevice = -19;  // -ENODEV from the seams: xe is not attached

// Lets the GT idle for the standby. 0: RC6 is enabled and no session reference is held (or the GuC owns RC6).
// On a failure the session's state is back in place when the reference could be retaken; when it could not,
// `released` stays set so the next exit retries it.
inline int32_t standbyGtEnter(StandbyGtState &s, StandbyGtSeams &x) {
    if (x.powerLevel() >= 2) return 0;
    // An exit whose reference failed leaves `rehold` owed; a new interval keeps that debt.
    const bool rehold = s.rehold || x.holding();
    // 1. The session reference goes first: xe_gt_idle_enable_c6 has no effect on a GT whose domains are held
    //    awake, and releasing after the enable would leave the reference the only thing between the GT and RC6.
    int err = x.hold(false);
    if (err) return err;  // no device: nothing was changed
    // 2. RC6 on every GT. A GT whose GT-domain forcewake did not acknowledge is left without it (-EIO), where
    //    Linux's xe_guc_rc_enable returns -ETIMEDOUT and fails that GT's start; here the session's state returns.
    err = x.c6(true);
    if (err) {
        x.c6(false);
        const int back = rehold ? x.hold(true) : 0;
        s.released = back != 0 && back != -kEBUSY;
        s.rehold = s.released;
        return err;
    }
    s.released = true;
    s.rehold = rehold;
    return 0;
}

// Puts the GT back as the session runs it. 0: nothing was owed, or RC6 is disabled and the reference is held
// again. A failure to retake the reference (-EIO: a forcewake domain did not acknowledge) keeps `released` set, so
// a later exit or the next enter and exit pair retries it; until then the GT has RC6 disabled and no reference.
inline int32_t standbyGtExit(StandbyGtState &s, StandbyGtSeams &x) {
    if (!s.released) return 0;
    // 1. RC6 off, while nothing depends on the GT being awake yet.
    const int c6Err = x.c6(false);
    if (c6Err == kStandbyGtNoDevice) {  // xe was handed back during the interval; its next attach starts clean
        s = {};
        return c6Err;
    }
    // 2. The session reference. -EBUSY: a stage that ran during the interval already took it back.
    int holdErr = s.rehold ? x.hold(true) : 0;
    if (holdErr == -kEBUSY) holdErr = 0;
    if (holdErr) return holdErr;
    // A GT whose RC6 disable failed keeps RC6 enabled in RC_CONTROL; the reference taken in step 2 keeps it awake
    // all the same, so only the error is reported.
    s = {};
    return c6Err;
}

}  // namespace bsxe

#endif
