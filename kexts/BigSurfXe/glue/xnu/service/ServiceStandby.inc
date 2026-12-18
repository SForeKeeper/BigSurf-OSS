// Production standby platform-function body shared with actual-source host fixture.
// One snapshot with the two GT facts the stage layer owns. bsxe_standby_snapshot clears `out` only once it has
// found xe, so a sample without xe is marked empty here.
static int32_t standbySnapshot(struct bsxe_standby_snapshot *out) {
    out->valid = 0;
    const int32_t rc = bsxe_standby_snapshot(out);
    if (out->valid & BSXE_STANDBY_RC6_POLICY) {
        bsxe::stageStandbyGtState(out->gt_hold, out->gt_standby);
        out->valid |= BSXE_STANDBY_GT_STATE;
    }
    return rc;
}

// BigSurfPower's standby controller calls this from its own work loop, one call at a time, with the request of
// BigSurfPowerStandbyABI.h (copied from kexts/BigSurfPower/BigSurfXeStandbyABI.h); it can arrive at any time after
// start() and blocks for the display commits it makes. Any other function name goes to IOService.
//
// Serialization: standbyBegin, under the command gate, admits one call and refuses it with -EBUSY (nothing changed)
// while another call is in flight, the service unloads or a system suspend or resume is pending, running or in
// effect, and with -ENODEV before stage 1's nmx_port_start (when NullMoth's SYSINIT locks do not exist yet), after
// nmx_port_stop, or while no device is held (#1041); standbyEnd clears the admission under the same gate. stop()
// reads both flags under that gate, and pmRun waits for an admitted call before its own sequence. Linux gets the
// same exclusion from its PM core, which never runs a device's runtime and system callbacks at once and registers
// the DRM device only at the end of xe_pci_probe. Nothing here closes the user-space interface or suspends Xe.
//
// The GT step (bsxe::stageStandbyGt) follows Linux's runtime PM order: xe_pm_runtime_suspend suspends the display
// and then the GTs, xe_pm_runtime_resume resumes the GTs and then the display. It uses the session's forcewake
// reference, which the stage bodies also take and release on the worker, so it runs only when the gate found no
// stage running and xe attached; otherwise gt_rc is -EBUSY and the display part proceeds without it.
//
// macOS display sleep (BSXE_STANDBY_DISPLAY_SLEPT, after the bridge told the watcher of the asleep edge) differs
// from DISPLAY_OFF in one thing: it turns no head off. The framebuffers did that with their own power ops, and a
// head lit again by the time the call arrives means the display woke first, so the call then takes no GT step
// (heads_asleep 0) and the caller ends its interval. The wake needs no call of its own shape: the caller's
// DISPLAY_ON finds no head held and puts the GT back, while the framebuffer's power op relights on IOFramebuffer's
// power thread. That thread never enters this function or waits on the command gate. BSXE_STANDBY_WATCH stores the
// watcher atomically in the bridge without taking a shim lock or entering standbyBegin, so a call at stage 0 before
// nmx_port_start cannot fault.
IOReturn BigSurfXe::callPlatformFunction(const OSSymbol *name, bool, void *p1, void *p2, void *p3, void *p4) {
    const char *function = name ? static_cast<const OSString *>(name)->getCStringNoCopy() : nullptr;
    if (!function || strcmp(function, BSXE_STANDBY_FUNCTION) != 0)
        return IOService::callPlatformFunction(name, false, p1, p2, p3, p4);
    auto *request = static_cast<bsxe_standby_request *>(p1);
    if (!request || p2 || p3 || p4 || request->version != BSXE_STANDBY_ABI_VERSION ||
        request->size != sizeof(*request)) return kIOReturnBadArgument;
    request->transitioned = 0;
    request->rc = request->transition_rc = request->before_rc = request->after_rc = request->recovery_rc = 0;
    request->heads_changed = request->heads_held = 0;
    request->gt_rc = 0;
    request->heads_asleep = request->gt_released = 0;
    if (request->action == BSXE_STANDBY_WATCH) {
        request->rc = bsxe_standby_display_watch(request->watch);
        return kIOReturnSuccess;
    }
    if (request->action != BSXE_STANDBY_CAPTURE && request->action != BSXE_STANDBY_DISPLAY_OFF &&
        request->action != BSXE_STANDBY_DISPLAY_ON && request->action != BSXE_STANDBY_DISPLAY_SLEPT) {
        request->rc = -kEINVAL;
        return kIOReturnSuccess;
    }
    // The GT facts the stage layer owns, as they stand at the return; plain flags written only by an admitted
    // call, so a refused call may read them too.
    const auto gtReleased = [] {
        uint32_t hold = 0, released = 0;
        bsxe::stageStandbyGtState(hold, released);
        return released;
    };
    int32_t refused = 0;
    bool gtStep = false;
    locked([&] {
        refused = standbyBegin();
        gtStep = refused == 0 && glue_->machine.running() == 0 && glue_->machine.deviceHeld();
    });
    if (refused != 0) {
        // The standby still owes its relight after a refused DISPLAY_ON; the caller reads that from heads_held.
        bool held = false;
        locked([&] { held = standbyHeld_; });
        request->heads_held = held ? 1 : 0;
        request->gt_released = gtReleased();
        request->rc = (request->action == BSXE_STANDBY_CAPTURE ? request->before_rc : request->transition_rc) = refused;
        return kIOReturnSuccess;
    }
    uint32_t held = 0;
    bool transition = true;
    switch (request->action) {
        case BSXE_STANDBY_CAPTURE:
            request->rc = request->before_rc = standbySnapshot(&request->before);
            transition = false;
            break;
        case BSXE_STANDBY_DISPLAY_OFF:
            request->before_rc = standbySnapshot(&request->before);
            request->transition_rc = bsxe_standby_display_off(&request->heads_changed, &held, &request->recovery_rc);
            request->transitioned = held != 0;
            // A refused or failed off relit its heads or left them held; only a clean one looks for heads that
            // macOS display sleep already keeps dark.
            if (request->transition_rc == 0) request->heads_asleep = bsxe_standby_display_asleep();
            // Only with every head dark and one of them held or asleep. The caller then owes the DISPLAY_ON
            // that puts the GT back, which gt_released tells it.
            if (held != 0 || request->heads_asleep != 0)
                request->gt_rc = gtStep ? bsxe::stageStandbyGt(true) : -kEBUSY;
            // The per-process exec count starts here, so the interval's exit snapshot names who submitted in it.
            bsxe_ep_clients_begin();
            request->after_rc = standbySnapshot(&request->after);
            break;
        case BSXE_STANDBY_DISPLAY_SLEPT:
            request->before_rc = standbySnapshot(&request->before);
            locked([&] { held = standbyHeld_ ? 1 : 0; });  // no head changes: the answer of the last call stands
            request->transitioned = held != 0;
            request->heads_asleep = bsxe_standby_display_asleep();
            if (request->heads_asleep != 0) request->gt_rc = gtStep ? bsxe::stageStandbyGt(true) : -kEBUSY;
            bsxe_ep_clients_begin();  // as for DISPLAY_OFF
            request->after_rc = standbySnapshot(&request->after);
            break;
        default:
            request->before_rc = standbySnapshot(&request->before);
            // The interval's per-process exec count is in `before`; the session's frames are not counted.
            bsxe_ep_clients_end();
            // Before the relight and whatever its result: the first frames after it are GT work, and a relight
            // that fails must not leave the session without its forcewake reference.
            request->gt_rc = gtStep ? bsxe::stageStandbyGt(false) : -kEBUSY;
            request->transition_rc = bsxe_standby_display_on(&request->heads_changed, &held);
            request->transitioned = held == 0;
            request->after_rc = standbySnapshot(&request->after);
            break;
    }
    request->gt_released = gtReleased();
    if (transition) {
        request->heads_held = held;
        request->rc = request->transition_rc ? request->transition_rc :
                      request->before_rc ? request->before_rc : request->after_rc;
        // A refusal by the bridge (-EBUSY: the system suspend took the display first) changed no head.
        const bool reached = request->transition_rc != -kEBUSY;
        locked([&] { standbyEnd(reached, held != 0); });
        logV1(&glue_->seq, 0, Event::Step, request->transition_rc,
              request->action == BSXE_STANDBY_DISPLAY_OFF ? "what=standby-display-off" :
              request->action == BSXE_STANDBY_DISPLAY_SLEPT ? "what=standby-display-slept" : "what=standby-display-on",
              nullptr);
    } else {
        locked([&] { standbyEnd(false, false); });
    }
    return kIOReturnSuccess;
}

// Under the command gate. 0 admits the call and marks it in flight.
int32_t BigSurfXe::standbyBegin() {
    if (standbyInFlight_) return -kEBUSY;
    // pmInFlight_ is raised by setPowerState before pmRun starts, so a system sequence that begins after this
    // check finds standbyInFlight_ set and waits in pmRun; quiescing is set by stop() under this gate.
    if (pmStopping_ || glue_->machine.quiescing() || OSAddAtomic(0, &pmInFlight_) != 0 ||
        glue_->machine.pmPhase() != StageMachine::PmPhase::None) return -kEBUSY;
    // Before stage 1's nmx_port_start, or after stop()'s nmx_port_stop, NullMoth's SYSINIT locks (bsxe_kms_lock,
    // bsxe_kms_pm_lock) are uninitialised and taking one panics; before stage 2, or after handback, no device is
    // attached (#1041).
    // A shutdown leaves the device attached after xe_device_shutdown returns.
    if (!bsxe_port_ready() || !glue_->machine.deviceHeld() || glue_->machine.state() == State::Released)
        return -kENODEV;
    standbyInFlight_ = true;
    return 0;
}

// Under the command gate. `reached`: the call got to the heads, so `held` is the bridge's new answer.
void BigSurfXe::standbyEnd(bool reached, bool held) {
    if (reached) standbyHeld_ = held;
    standbyInFlight_ = false;
}
