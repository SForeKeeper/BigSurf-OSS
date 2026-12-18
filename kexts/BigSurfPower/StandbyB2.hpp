#pragma once
#include "Standby.hpp"

// The runtime standby's transition pipeline with the display off: BigSurfXe turns every lit head off, the package
// and PMC boundary is sampled, the PMC is told to disregard the devices' latency tolerances, interval power tuning
// (Link::standby peer signal, 0xe2 C-state auto-demotion and 0x1b0 EPB powersave holds, 0x620 uncore ceiling clamp,
// HWP StandbyRow with the 1 Hz tick paused, and -bsp-telemetry paused) is applied, runtime C10 is admitted for the
// interval, and the exit reverses those steps before relighting.
// BigSurfPower runs every method under standbyGate (its work loop), from the control sysctl, from the interval
// timer and from the display-sleep event source. B2Seams are the production operations (BigSurfPower.cpp's
// ProductionB2Seams); host tests replace them and execute this ordering, rollback and retry code unchanged
// (tests/StandbyB2Tests.cpp).
//
// An interval has one of two entries. The control sysctl's (Trigger::Explicit) has BigSurfXe turn the heads off
// while macOS believes the display lit, so WindowServer keeps presenting into the dark. macOS display sleep's
// (Trigger::Display) starts after the framebuffers turned their own heads off, which IOFramebuffer does only once
// WindowServer acknowledged the sleep and stopped presenting; BigSurfXe then changes no head and only lets the GT
// idle, and the interval ends when a framebuffer asks for its head back (displayStep). Everything after the
// entry's BigSurfXe call is the same pipeline.
//
// The entry step blocks for BigSurfXe's commits and nothing else: Xe, its user-space interface and the
// framebuffer keep running, so the interval itself is spent in the caller's timer, not inside any call.
//
// What BigSurfXe changed for the standby is never abandoned: a head it holds off and could not relight, and a GT
// it could not put back as the session runs it. owed() stays true while either remains, and retryDisplayOn() is
// driven by the caller's timer until BigSurfXe accepts the DISPLAY_ON.
//
// Under the everyday policy (Standby.hpp Everyday) the display-sleep entry and the wake exit repeat for every
// display sleep, with no deadline. The mode ends for the boot when one of its intervals publishes a failed
// report, and when a display sleep finds the last interval's DISPLAY_ON still owed after the timer's retries
// (enter). The display itself does not depend on any of it: after a display-sleep entry no head is held, and the
// framebuffer relights its head with its own power op whether or not this pipeline succeeds (BigSurfXe
// bsxe_kms_sleep_wake).
namespace bsp { namespace standby {

// BigSurfXe registers itself in start() at stage 0, before stage 1's nmx_port_start initialises NullMoth's
// SYSINIT locks and before AuxKC's BigSurfIntelFramebuffer triggers stages 1..5 and opens the userspace window.
// BigSurfXeAccel is registered by uapiAccelApply only once that window opens after xe_pci_probe and the KMS
// bridge started, and is never published on a boot without AuxKC. Standby calls go to StandbyPlatformService
// only after StandbyReadyService is published (#1041).
constexpr const char *StandbyPlatformService = "BigSurfXe";
constexpr const char *StandbyReadyService = "BigSurfXeAccel";

// Boot-order and status state of the everyday mode around Controller::everyday() (BigSurfPower.cpp under
// standbyGate; configureBoot runs once at load before the gate exists).
struct EverydayBoot {
    bool boot {};
    bool bootPending {};
    const char *note {"off"};

    void configureBoot(bool enabled) {
        boot = enabled;
        bootPending = enabled;
        note = enabled ? "off: bsp-standby=1 waits for the power backend" : "off";
    }
    bool waitForReadyService() {
        if (!bootPending) return false;
        note = "off: waiting for BigSurfXeAccel";
        return true;
    }
    // True when StandbyReadyService's gIOMatchedNotification should arm the everyday policy. A command that armed a
    // policy, switched everyday off, or closed the lifecycle first leaves it alone.
    bool consumeBootMatch(const Controller &controller) {
        if (!bootPending) return false;
        bootPending = false;
        return controller.state() == State::Active && !controller.policy().armed && !controller.everyday().failed;
    }
    void armRefused() { note = "off: the arm was refused, see runtime_deep_status"; }
    void off() {
        bootPending = false;
        note = "off";
    }
    void willSleep() {
        bootPending = false;
        note = "off: a system sleep closed the idle lifecycle";
    }
    const char *status(const Controller &controller) const {
        const Everyday &everyday = controller.everyday();
        return everyday.failed ? "failed: an interval failed, off until the next boot" :
               controller.policy().everyday ? "on" :
               everyday.enabled ? "on: an explicit arm is in force until inactive" : note;
    }
};

// True when an IOService pointer from StandbyReadyService's gIOMatchedNotification or a registry lookup is non-null
// and has not been terminated (`!isInactive()`). Checked under standbyGate so a termination racing between IOKit's
// unlockForArbitration() and the gate does not count as ready.
template <typename Service>
inline bool matchedReadyService(const Service *service) {
    return service != nullptr && !service->isInactive();
}

// True when StandbyReadyService is live, either from the boot gIOMatchedNotification's `readyMatched` check or from
// `lookupReady` (`IOService::getMatchingServices`). Not gIOFirstPublishNotification: in XNU IOService::doServiceMatch
// (xnu-12377.121.6), gIOFirstPublishNotification runs under kIOServiceFirstPublishState before kIOServiceMatchedState
// is set, whereas IOService::getMatchingServices requires kIOServiceMatchedState (#1041). Supplying `readyMatched`
// from gIOMatchedNotification avoids a second registry scan on boot match and arms even if a separate lookup has not
// observed the service yet; post-boot commands (`readyMatched == false`) and an inactive notification object fall back
// to `lookupReady`.
template <typename LookupFn>
inline bool readyServicePresent(bool readyMatched, LookupFn &&lookupReady) {
    return readyMatched || lookupReady();
}

// Pre-admission readiness of standbyArm: requires both StandbyPlatformService and StandbyReadyService before
// probing the backend or registering the display watcher, so stage-0 BigSurfXe is neither armed against nor
// called (#1041).
template <typename ProbeFn, typename WatchFn>
inline bool standbyPrerequisites(bool platformService, bool readyService, uint32_t triggers,
                                 ProbeFn &&probeBackend, WatchFn &&watchDisplay) {
    if (!platformService || !readyService || !probeBackend()) return false;
    return !(triggers & triggerBit(Trigger::Display)) || watchDisplay();
}

// The time GT `gt` spent in RC6 between two BigSurfXe snapshots, in microseconds; false when either snapshot has
// no reading for that GT. The residency registers are 32-bit counters in units of 1.28 us, and Linux's
// get_residency_ms (xe_gt_idle.c) takes the difference modulo 2^32 the same way. One wrap is 5497 s of residency:
// an interval with more RC6 time than that reads short by a multiple of it.
inline bool rc6ResidencyUs(const bsxe_standby_snapshot &from, const bsxe_standby_snapshot &to, unsigned gt,
                           uint64_t &microseconds) {
    if (gt >= BSXE_STANDBY_MAX_GTS) return false;
    const uint32_t bit = 1U << gt;
    if (!(from.valid & to.valid & BSXE_STANDBY_RC6_RESIDENCY) || !(from.rc6_valid_mask & to.rc6_valid_mask & bit))
        return false;
    const uint64_t ticks = (to.rc6_residency[gt] - from.rc6_residency[gt]) & 0xffffffffULL;
    microseconds = ticks * 32 / 25;
    return true;
}

// xe_exec_ioctl calls between two snapshots, each one GT work; false when either snapshot lacks the count or the
// count was zeroed in between (a write to debug.bigsurfxe_exec_phases).
inline bool execCalls(const bsxe_standby_snapshot &from, const bsxe_standby_snapshot &to, uint64_t &calls) {
    if (!(from.valid & to.valid & BSXE_STANDBY_GT_STATE) || to.exec_calls < from.exec_calls) return false;
    calls = to.exec_calls - from.exec_calls;
    return true;
}

// DisplayWake: macOS display wake ends the interval (exit reason and wake cause `display`).
enum class FinishKind : uint8_t { Exit, Cancel, Timeout, Failure, Disarm, DisplayWake };

// What the newest display-sleep edge BigSurfXe reported asks of the controller. `asleep` is the state after that
// edge, so two edges that arrived before the caller ran collapse into the newer one: a sleep the display has
// already left starts nothing.
enum class DisplayStep : uint8_t { None, Enter, Exit };
inline DisplayStep displayStep(const Controller &controller, bool asleep) {
    const State state = controller.state();
    const bool running = state == State::Entering || state == State::Standby;
    // A wake ends the interval whatever started it: with a head lit by its framebuffer the interval's dark
    // readings are over, and WindowServer's frames need the GT as the session runs it.
    if (!asleep) return running ? DisplayStep::Exit : DisplayStep::None;
    const Policy &policy = controller.policy();
    return !running && policy.armed && (policy.passiveTriggers & triggerBit(Trigger::Display)) ?
           DisplayStep::Enter : DisplayStep::None;
}

class B2Seams {
public:
    virtual uint64_t nowNS() = 0;
    // One BigSurfXeStandbyV1 platform call. False when the call did not reach BigSurfXe (no service, bad argument);
    // the request then carries nothing.
    virtual bool xe(uint32_t action, bsxe_standby_request &request) = 0;
    // The package, core and PMC boundary sample. False when a reading the report's deltas need could not be taken.
    virtual bool capture(Snapshot &snapshot) = 0;
    // After BigSurfXe has darkened or confirmed the heads. Both callbacks may sleep in AML; the inverse unwinds a
    // partially executed entry before the interval releases its devices and CPU tuning.
    virtual int32_t enterDisplayPlatform(uint32_t &attempted) = 0;
    virtual int32_t leaveDisplayPlatform(uint32_t &pending) = 0;
    virtual Failure startRuntime() = 0;
    virtual bool stopRuntime(bool disarm) = 0;
    // The PMC's LTR_IGN for the interval, as Linux holds it across suspend-to-idle: pmc_core_suspend sets every
    // ignore bit but ME's after the devices suspended, and pmc_core_resume writes the saved value back
    // (drivers/platform/x86/intel/pmc/core.c). holdLtr saves the running value and sets the bits; releaseLtr
    // writes the saved value back and does nothing when no hold is in force. Neither can fail: each is one
    // register read or write. Here the devices keep running through the interval, so while the hold is in force
    // the package may take an exit latency a device asked not to see; nothing but latency depends on it.
    virtual void holdLtr() = 0;
    virtual void releaseLtr() = 0;
    // Interval CPU, uncore and telemetry holds (#1041): Link::standby peer signal, 0xe2 C-state auto-demotion clear
    // and 0x1b0 EPB powersave hold across all CPUs, 0x620 uncore ceiling clamp, HWP StandbyRow commit
    // (Lowest..Guaranteed, EPP 192) with the 1 Hz engine tick paused, and -bsp-telemetry suppression. holdTuning runs
    // after the entry sample and before runtime C10 opens; releaseTuning runs after runtime C10 drains and the exit
    // sample is taken, before relight() so the requested HWP mode, uncore ceiling, EPB and firmware 0xe2 bits are
    // restored ahead of the first wake frames, and writes the interval's summary into `snapshot`. Calling
    // releaseTuning when no hold is active changes no hardware and records inactive summaries.
    virtual void holdTuning() = 0;
    virtual void releaseTuning(Snapshot &snapshot) = 0;
protected:
    ~B2Seams() = default;
};

class B2Cycle {
public:
    // Relights that failed in the display commit itself (a link-training or panel-power timeout) are retried this
    // many times by retryDisplayOn. Each retry is a full mode set on the panel, and BigSurfXe's dark timer recovers
    // a panel that stays dark, so the retries stop here. A refused call changes no hardware and is not counted.
    static constexpr unsigned CommitRetries = 5;

    // BigSurfXe holds a head off for the standby, or still owes its relight.
    bool displayHeld() const { return displayHeld_; }
    // BigSurfXe has the GT in the standby's state, or still owes its return to the session's.
    bool gtReleased() const { return gtReleased_; }
    // A DISPLAY_ON is owed.
    bool owed() const { return displayHeld_ || gtReleased_; }
    // The caller's timer should call retryDisplayOn again.
    bool retryDue() const { return owed() && commitFailures_ < CommitRetries; }
    // PEPD exit, peer resume, or unbound-PCI release is still owed from a failed leaveDisplayPlatform.
    bool platformOwed() const { return pepdCalled_; }
    bool platformRetryDue() const { return pepdCalled_ && platformFailures_ < CommitRetries; }
    unsigned relightAttempts() const { return relightAttempts_; }

    // Steps: begin the interval, display off (Trigger::Display: confirm the display asleep), boundary sample,
    // LTR and interval power/telemetry holds, runtime C10, commit. Any failure after BigSurfXe changed something
    // undoes it before the one terminal report, and every path out of an interval releases the LTR and tuning holds.
    // A display that woke before the Trigger::Display entry reached BigSurfXe ends the interval as cancelled.
    Result enter(Controller &controller, Trigger trigger, B2Seams &seams) {
        // What an earlier interval still owes comes first; with it outstanding the display and the GT are not
        // this interval's to sample or to change.
        if (owed() && !retryDisplayOn(seams)) {
            // The everyday mode would ask again at every display sleep. The debt has outlasted the timer's
            // retries since the last wake, so the mode ends here; retryDisplayOn stays available to the caller.
            if (controller.policy().everyday) {
                controller.failEveryday(Failure::XeDisplayOn);
                seams.stopRuntime(true);
            }
            return Result::Illegal;
        }
        // Until the display is off the interval's entry is its start time alone; replaceEntry brings the sample.
        sample_ = initial<Snapshot>();
        sample_.timeNS = seams.nowNS();
        Result result = controller.begin(trigger, sample_);
        if (result != Result::Accepted) return result;
        const uint64_t interval = controller.interval();

        const bool slept = trigger == Trigger::Display;
        const bool called = call(seams, slept ? BSXE_STANDBY_DISPLAY_SLEPT : BSXE_STANDBY_DISPLAY_OFF);
        // After a refused entry BigSurfXe relights what it had turned off; `transitioned` then reports a head that
        // stayed dark, which the abort below and retryDisplayOn still owe a relight.
        displayHeld_ = called && request_.transitioned;
        gtReleased_ = called && request_.gt_released;
        commitFailures_ = 0;
        Failure failure = Failure::None;
        if (!called || request_.transition_rc) failure = Failure::XeDisplayOff;
        else if (request_.before_rc || request_.after_rc) failure = Failure::XeSnapshot;
        // No head asleep: a framebuffer lit one between the asleep edge and this call. Nothing failed, so the
        // abort publishes the interval as cancelled.
        if (failure != Failure::None || (slept && !request_.heads_asleep))
            return abort(controller, interval, seams, failure, true);

        // Like dpm_suspend followed by acpi_s2idle_prepare_late_lps0, park unbound PCI endpoints and notify
        // StandbyPeerServices before PEPD._DSM and before capturing the entry boundary snapshot (#1052).
        if (pepdCalled_) {
            leaveDisplayPlatform(seams);
            if (pepdCalled_) return abort(controller, interval, seams, Failure::PepdExit, true);
        }
        pepdAttempted_ = 0;
        platformFailures_ = 0;
        pepdCalled_ = true;
        pepdEntryRc_ = seams.enterDisplayPlatform(pepdAttempted_);
        if (pepdEntryRc_) return abort(controller, interval, seams, Failure::PepdEntry, true);

        sample_ = initial<Snapshot>();
        const bool captured = seams.capture(sample_);
        attach();
        if (!captured) return abort(controller, interval, seams, Failure::Snapshot, false);
        result = controller.replaceEntry(interval, sample_);
        if (result != Result::Accepted) return abort(controller, interval, seams, Failure::Snapshot, false);

        // After the entry sample, which so reads the running LTR_IGN, and before the first CPU may ask for C10:
        // Linux sets the LTR bits in the late suspend step, ahead of the suspend-to-idle loop, and holdTuning
        // publishes Link::standby, clears 0xe2 auto-demotion, commits HWP StandbyRow and quiets -bsp-telemetry.
        seams.holdLtr();
        seams.holdTuning();
        failure = seams.startRuntime();
        if (failure != Failure::None) return abort(controller, interval, seams, failure, false);
        result = controller.commit(interval);
        if (result != Result::Accepted) return abort(controller, interval, seams, Failure::RuntimeDeep, false);
        return result;
    }

    // Steps: close runtime C10, boundary sample, LTR and tuning release, display on, one terminal report. The sample
    // comes before the release so that it reads LTR_IGN and residencies while the holds are still in force; the
    // release comes before the relight so that device tolerances, 0xe2 and the requested HWP mode are restored for
    // the first frames. A relight that is refused or
    // fails makes the report a failure and leaves owed() set for retryDisplayOn. The DISPLAY_ON is issued for a
    // held head and for a released GT alike; after a display-sleep entry it is the GT alone, and the head is
    // relit by its framebuffer.
    Result finish(Controller &controller, FinishKind kind, uint64_t interval, B2Seams &seams, bool disarm,
                  Failure requested = Failure::None) {
        const bool everyday = controller.policy().everyday;
        const bool drained = seams.stopRuntime(disarm);
        sample_ = initial<Snapshot>();
        const bool captured = seams.capture(sample_);
        leaveDisplayPlatform(seams);
        seams.releaseLtr();
        seams.releaseTuning(sample_);
        Failure failure = requested;
        if (!drained) failure = Failure::Drain;
        else if (!captured && failure == Failure::None) failure = Failure::Snapshot;
        if (sample_.pepdExitRc && failure == Failure::None) failure = Failure::PepdExit;
        if (owed()) relight(seams, true, failure);

        if (failure != Failure::None) kind = FinishKind::Failure;
        Result result = Result::Illegal;
        switch (kind) {
            case FinishKind::Exit:
                result = controller.exit(interval, Trigger::Explicit, WakeCause::Explicit, sample_); break;
            case FinishKind::DisplayWake:
                result = controller.exit(interval, Trigger::Display, WakeCause::Display, sample_); break;
            case FinishKind::Cancel:
                result = controller.cancel(interval, sample_); break;
            case FinishKind::Timeout:
                result = controller.timeout(interval, sample_); break;
            case FinishKind::Failure:
                result = controller.fail(interval, failure, sample_); break;
            case FinishKind::Disarm:
                result = controller.disarm(sample_); break;
        }
        if (disarm && kind != FinishKind::Disarm) controller.disarm(sample_);
        settleEveryday(controller, seams, everyday, disarm);
        return result;
    }

    // One more DISPLAY_ON for one that was refused (BigSurfXe busy with a system sleep, an unload or one of its
    // stages, or not reachable), whose commit failed, or whose GT step failed. True when nothing is owed any more.
    // It touches no report: the interval that turned the display off has already published its terminal one.
    bool retryDisplayOn(B2Seams &seams) {
        if (!owed()) return true;
        Failure ignored = Failure::None;
        relight(seams, false, ignored);
        return !owed();
    }

    // Retries an outstanding PEPD exit, peer D0 restore, or unbound-PCI release from the interval timer or pre-sleep
    // drain after leaveDisplayPlatform failed at interval exit (#1052).
    bool retryPlatformRestore(B2Seams &seams) {
        if (!pepdCalled_) return true;
        uint32_t pending = 0;
        const int32_t rc = seams.leaveDisplayPlatform(pending);
        pepdCalled_ = rc != 0;
        if (pepdCalled_) ++platformFailures_;
        else platformFailures_ = 0;
        return !pepdCalled_;
    }

private:
    // One BigSurfXe call through request_, which then holds the answer until the next call.
    bool call(B2Seams &seams, uint32_t action) {
        request_ = initial<bsxe_standby_request>();
        request_.version = BSXE_STANDBY_ABI_VERSION;
        request_.size = sizeof(request_);
        request_.action = action;
        return seams.xe(action, request_);
    }

    // Records the BigSurfXe call in request_ as the one made at sample_'s boundary.
    void attach() {
        sample_.xeBefore = request_.before;
        sample_.xeAfter = request_.after;
        sample_.xeRc = request_.rc;
        sample_.xeTransitioned = request_.transitioned;
        sample_.xeRecoveryRc = request_.recovery_rc;
        sample_.xeGtRc = request_.gt_rc;
        sample_.xeHeadsChanged = request_.heads_changed;
        sample_.xeHeadsHeld = request_.heads_held;
        sample_.xeHeadsAsleep = request_.heads_asleep;
        sample_.xeGtReleased = request_.gt_released;
    }

    // DISPLAY_ON for the heads BigSurfXe holds and for the GT. With `record`, sample_ is the exit sample and
    // receives the call. The GT step's result is not the interval's failure (BigSurfXeStandbyABI.h gt_rc); a GT
    // left in the standby's state shows in gtReleased() and is retried like a head left dark.
    void relight(B2Seams &seams, bool record, Failure &failure) {
        const bool called = call(seams, BSXE_STANDBY_DISPLAY_ON);
        ++relightAttempts_;
        if (record) attach();
        if (!called || request_.transition_rc) failure = Failure::XeDisplayOn;
        else if ((request_.before_rc || request_.after_rc) && failure == Failure::None) failure = Failure::XeSnapshot;
        if (!called) return;
        if (request_.transitioned) displayHeld_ = false;
        gtReleased_ = request_.gt_released != 0;
        // A failure in the hardware counts toward CommitRetries: the display commit, or a forcewake domain that
        // did not acknowledge in the GT step. A refusal (-EBUSY) changed nothing and is only tried again.
        if (hardwareFailure(request_.transition_rc) || hardwareFailure(request_.gt_rc)) ++commitFailures_;
        else if (!owed()) commitFailures_ = 0;
    }

    // After the entry's BigSurfXe call changed something, failed, or found the display awake again: close runtime
    // C10, sample, release the LTR and tuning holds if the entry got that far, issue the DISPLAY_ON that is owed,
    // and publish the interval's one report. That report is the
    // failure, or a cancellation when `failure` is None and nothing failed on the way. `entryCall` says request_
    // still holds the entry's call, which then belongs in the report; it is attached before the relight reuses
    // request_.
    Result abort(Controller &controller, uint64_t interval, B2Seams &seams, Failure failure, bool entryCall) {
        const bool everyday = controller.policy().everyday;
        const bool drained = seams.stopRuntime(false);
        sample_ = initial<Snapshot>();
        const bool captured = seams.capture(sample_);
        leaveDisplayPlatform(seams);
        seams.releaseLtr();
        seams.releaseTuning(sample_);
        if (entryCall) attach();
        if (!drained) failure = Failure::Drain;
        else if (!captured && failure == Failure::None) failure = Failure::Snapshot;
        if (owed()) {
            Failure relit = Failure::None;
            relight(seams, true, relit);
            // The entry's own failure names the report; a failed relight shows in owed() and xe_exit_rc.
            if (failure == Failure::None) failure = relit;
        }
        const Result result = failure == Failure::None ? controller.cancel(interval, sample_) :
                                                         controller.fail(interval, failure, sample_);
        settleEveryday(controller, seams, everyday, false);
        return result;
    }

    // After an interval's terminal report; `everyday` says the interval ran under the everyday policy. If the
    // report is a failure the controller has ended the mode and disarmed its policy (Controller::failEveryday),
    // and the runtime-C10 admission is disarmed here with it, as `inactive` leaves it, so that a later `arm`
    // finds it free. `disarmed` says the interval's own stopRuntime did that already.
    void settleEveryday(Controller &controller, B2Seams &seams, bool everyday, bool disarmed) {
        if (everyday && controller.everyday().failed && !disarmed) seams.stopRuntime(true);
    }

    static constexpr int32_t RefusedBusy = -16;  // -EBUSY, BigSurfXeStandbyABI.h transition_rc and gt_rc
    static bool hardwareFailure(int32_t rc) { return rc != 0 && rc != RefusedBusy; }
    void leaveDisplayPlatform(B2Seams &seams) {
        if (!pepdCalled_) return;
        sample_.pepdAttempted = pepdAttempted_;
        sample_.pepdEntryRc = pepdEntryRc_;
        sample_.pepdExitRc = seams.leaveDisplayPlatform(sample_.pepdPending);
        pepdCalled_ = sample_.pepdExitRc != 0;
    }

    bool pepdCalled_ {};
    uint32_t pepdAttempted_ {};
    int32_t pepdEntryRc_ {};
    bool displayHeld_ {};
    bool gtReleased_ {};
    unsigned commitFailures_ {};    // DISPLAY_ON calls that failed in the hardware since the last one that owed nothing
    unsigned platformFailures_ {};  // timer retries of leaveDisplayPlatform that still owed recovery
    unsigned relightAttempts_ {};   // DISPLAY_ON calls made, for the status readout
    // The boundary sample and the BigSurfXe request of the method that is running; nothing is carried from one
    // call of enter, finish or retryDisplayOn to the next. They are members and not locals because together they
    // are about 3 KiB and these methods run on a 16 KiB kernel stack, below the control sysctl and above
    // BigSurfXe's display commit and the sample's IOKit lookups (build-power.py holds the frame budget). The
    // caller's gate, which serializes every method, is what makes one copy enough.
    Snapshot sample_ {};
    bsxe_standby_request request_ {};
};

} }
