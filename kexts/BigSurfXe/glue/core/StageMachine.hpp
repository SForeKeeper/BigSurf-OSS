// SPDX-License-Identifier: MIT
// Stage state machine, request queue, gate bookkeeping and NVRAM-guard policy for the BigSurfXe service
// (glue-plan.md §2.1-2.5 with PLAN.md D15, D20, D21).
//
// The kernel service (X6) owns one StageMachine and calls it with its service lock held, except for
// arbiter(), which the watchdog thread_call and the worker use lock-free to decide a fire/complete race
// before they take the lock. Each input returns its side effects as a list of Actions for the caller to
// perform in order; the machine performs no I/O itself.
//
// Request queue: writing N (1-6) to debug.bigsurfxe_stage queues stages highest+1 .. N. The worker takes them
// one by one through next(); the queue stops at the first failure. 99 aborts: from a gate it makes the parked
// bsxe_gate() return -ECANCELED (Work::AbortAtGate), otherwise it runs the handback alone
// (Work::AbortRelease). Stages 2 and 3 end at fork gates G2/G3 with xe parked; stage 3 resumes G2 and stage 4
// resumes G3; stage 4 ends when xe_pci_probe returns (D15).
//
// NVRAM guard (D20): at most 2 writes per session: set at the first begin of a stage >= 2, cleared when the
// handback (stage 6 or abort) completes. A quarantine leaves it set. A guard found at arm() moves the service
// to `guarded` until clearGuard().
//
// D2 window, sub-stage U (StageConfig::uapi, profile d2 only):
// debug.bigsurfxe_uapi=1 is admitted from armed-idle with highest 5, stage 5 passed, R not failed, the guard set by
// this session and nothing quiescing; Work::UapiOpen (U's own record, watchdog 30 s) ends in State::Open on a pass.
// While Open no stage request but a release is accepted; debug.bigsurfxe_uapi=0 revokes the uAPI gate and runs
// Work::UapiClose (watchdog 30 s), which ends armed-idle. One window per boot. After the window was attempted,
// 6, 99 and R are refused (EBUSY, reason=uapi-live) while the service reports the gate not quiet (setUapiQuiet).
// The 1 Hz monitor runs from Open until 6, 99 or R is admitted (quiet) or a release or quarantine freezes the gate,
// so entries still in flight after the revoke stay watched; uapiOverrun() quarantines the window like a stage
// watchdog wherever it runs (quarantined:8:<progress>, rc -1027). The core tells the service when to open, revoke
// or freeze the gate and when to run the monitor (Uapi* actions).
#ifndef BSXE_STAGEMACHINE_HPP
#define BSXE_STAGEMACHINE_HPP

#include "CfgStats.hpp"
#include "Core.hpp"
#include "LogLine.hpp"
#include "Watchdog.hpp"

namespace bsxe {

class LogSequencer {
public:
    LogSequencer() : next_(0) {}
    uint64_t next() { return __atomic_add_fetch(&next_, 1, __ATOMIC_RELAXED); }
    uint64_t last() const { return __atomic_load_n(&next_, __ATOMIC_RELAXED); }

private:
    uint64_t next_;
};

// Suspended (#683 H2.2, appended): the device is suspended or being suspended or resumed for S4 (pmPhase()).
enum class State : uint8_t { ArmedIdle, Running, Gated, Failed, Quarantined, Guarded, Released, Open, Suspended };

enum class ActionKind : uint8_t {
    WakeWorker,      // a request was queued; wake the worker, which then calls next()
    WriteGuard,      // NVRAM: bigsurfxe-guard = guardValue(), then sync
    ClearGuard,      // NVRAM: delete bigsurfxe-guard, then sync
    ArmWatchdog,     // thread_call deadline `value` seconds from now for `epoch`
    CancelWatchdog,  // cancel the thread_call (the arbiter already decided)
    Log,             // emit one v1 line: formatAction()
    Publish,         // rewrite the registry (publishAll)
    DisableIrq,      // watchdog: disable the glue's MSI event source
    Panic,           // xe.wdog_panic=1: panic with the log tail
    // D2 window (StageConfig::uapi only). Gate modes: open (entries admitted), revoked (new entries ENXIO, live
    // opens may only close), frozen (quarantine or release: close frees BigSurf records only, no hardware access).
    UapiGateOpen,
    UapiGateRevoke,
    UapiGateFreeze,
    UapiMonitorArm,     // start the 1 Hz monitor for window epoch `epoch`
    UapiMonitorCancel,  // stop it (6/99/R admitted after the window, quarantine, release)
    WritePowerGuard, ClearPowerGuard };  // #109 D5: NVRAM bigsurf-gpu-power-guard = previousGuard() / delete, then sync

// Extra context of a Log action (Action::detail): what a refusal or a begin line says beyond the fixed pairs.
enum class LogDetail : uint8_t {
    None,
    UapiOn,      // refused debug.bigsurfxe_uapi=1 (on=1)
    UapiOff,     // refused debug.bigsurfxe_uapi=0 (on=0)
    UapiOpen,    // refused because the window is open (reason=uapi-open)
    UapiLive,    // refused because the gate is not quiet (reason=uapi-live)
    WindowClose, // begin of Work::UapiClose (window=close)
};

struct Action {
    ActionKind kind;
    Event ev;        // Log only
    int8_t stage;
    int32_t rc;
    uint32_t value;  // ArmWatchdog seconds; Log: event-specific (requested stage for refused)
    uint64_t seq;    // Log only
    uint64_t tMs;
    uint64_t epoch;  // ArmWatchdog, UapiMonitorArm
    LogDetail detail;  // Log only
};

constexpr unsigned kMaxActions = 8;

struct Actions {
    Action items[kMaxActions];
    unsigned count = 0;
    void clear() { count = 0; }
    bool push(const Action &a) {
        if (count >= kMaxActions) return false;
        items[count++] = a;
        return true;
    }
};

enum class Work : uint8_t {
    None,
    Stage1,        // shim self-test
    ProbeStart,    // stage 2: 2a handover + xe_pci_probe until G2
    ResumeGate2,   // stage 3: bsxe_gate(G2) returns 0
    ResumeGate3,   // stage 4: bsxe_gate(G3) returns 0
    Stage5,        // store-dword
    Handback,      // stage 6
    AbortAtGate,   // abort: the parked bsxe_gate returns -BSXE_ECANCELED, xe unwinds, then handback
    AbortRelease,  // abort without a parked gate: handback of whatever is live
    Rc6,           // sub-stage R
    UapiOpen,      // sub-stage U: drm_dev_register, nodes; ends in State::Open (D2 only)
    UapiClose,     // sub-stage U: the gate is revoked; drm_dev_unregister; ends armed-idle (D2 only)
};

struct WorkItem {
    Work work = Work::None;
    int stage = 0;
    uint64_t epoch = 0;
    uint32_t watchdogSeconds = 0;
};

enum class EndKind : uint8_t { Returned, AtGate };

// Why the session was released without a handback (Log value; `reason=` in the handback line).
enum class ReleaseReason : uint8_t { Sleep = 1, PowerOff = 2, Restart = 3 };

// What the worker does inside bsxe_gate() after StageMachine::gate().
enum class GateOutcome : uint8_t {
    Park,        // xe stays parked at this gate: wait for the next work item (resume on pass; on a failed
                 // check only 99 can follow, which arrives as Work::AbortAtGate and unwinds xe)
    Unwind,      // protocol failure (wrong gate, gate outside stage 2/3, positive check rc): bsxe_gate returns
                 // -BSXE_ECANCELED now and xe unwinds; nothing is parked, so a later 99 is Work::AbortRelease
    ParkForever, // the watchdog already won (or the epoch is stale): never resume and never unwind, because a
                 // quarantined session runs no teardown (glue-plan §2.3); the worker sleeps until reboot
};

constexpr unsigned kRecordValues = 64;  // stage 2 records 42 (agy review 4, F-14)
constexpr size_t kRecordPool = 1024;
constexpr size_t kGuardMax = 32;

struct RecordValue {
    char key[kLogKeyMax + 1];
    bool isString;
    int64_t number;
    uint16_t offset;  // into StageRecord::pool when isString
};

// One stage's published dictionary. Extra keys come from the stage body (S2 identity, S3 GuC status, ...).
struct StageRecord {
    bool ran;
    bool late;
    int32_t result;
    int32_t progress;
    int32_t lateRc;
    int32_t lateGate;  // gate number when the late completion arrived at a fork gate (worker parked for good)
    uint32_t watchdogSeconds;
    uint64_t beginMs, endMs, lateMs;
    uint64_t seqBegin, seqEnd;
    uint64_t cfgReads, cfgMaxNs;
    unsigned valueCount;
    size_t poolUsed;
    RecordValue values[kRecordValues];
    char pool[kRecordPool];

    void reset();
    // 0, -kEINVAL (bad, duplicate or reserved key: result, elapsed-ms, progress, wdog-s, seq-begin, seq-end,
    // cfg-reads, cfg-max-us, late-rc, late-ms, late-gate, log-tail), -kERANGE (no room).
    int addNumber(const char *key, int64_t value);
    int addString(const char *key, const char *value);
    const char *stringAt(const RecordValue &v) const { return pool + v.offset; }

private:
    int slot(const char *key, RecordValue *&out);
};

struct StageConfig {
    int maxStage = 6;           // X6 sets 1 in D0 (stages above are refused with EINVAL, ev=refused)
    bool guardEnabled = true;   // xe.guard
    bool watchdogPanic = false; // xe.wdog_panic
    bool uapi = false;          // BSXE_UAPI (profile d2): sub-stage U exists and results are int32[9]
};

class StageMachine {
public:
    StageMachine(LogSequencer &seq, CfgStats *cfg);

    // Called once from start() with the boot's previous guard value (null if none).
    void arm(const StageConfig &config, const char *previousGuard, uint64_t nowMs, Actions &out);

    // debug.bigsurfxe_stage write. Returns 0 or an XNU errno (EBUSY, EPERM, EINVAL).
    int requestStage(int n, uint64_t nowMs, Actions &out);
    // debug.bigsurfxe_rc6 write of 1.
    int requestRc6(uint64_t nowMs, Actions &out);
    // debug.bigsurfxe_uapi write: on = true opens the window (Work::UapiOpen), false closes it (revoke, then
    // Work::UapiClose). 0 or EINVAL (no U in this build, not admitted, second window, not open), EBUSY (running,
    // quiescing, already open), EPERM (quarantined, guarded, released, guard not set by this session).
    int requestUapi(bool on, uint64_t nowMs, Actions &out);
    // The service's UapiGate::quiet() (no opens, no user mappings, no entry in flight), passed in before every
    // input that can start 6, 99 or R. True until the service says otherwise.
    void setUapiQuiet(bool quiet) { uapiQuiet_ = quiet; }
    bool uapiQuiet() const { return uapiQuiet_; }
    // Monitor, with the epoch it was armed for, when UapiGate::oldest found an overrun entry. Quarantines the window
    // while the monitor runs (open, closing, or closed with entries draining): DisableIrq, Log wdog stage=8
    // rc=-1027, Publish; the gate is frozen. False and no output once the monitor was cancelled or the epoch is stale.
    bool uapiOverrun(uint64_t epoch, uint64_t nowMs, Actions &out);
    // debug.bigsurfxe_wdog write: override for the next stage only.
    int setWatchdogOverride(int32_t seconds);
    // debug.bigsurfxe_clear_guard write of 1.
    int clearGuard(uint64_t nowMs, Actions &out);

    // Worker: the next unit of work, or Work::None.
    WorkItem next(uint64_t nowMs, Actions &out);
    // Breadcrumb for the active stage: progress = stage * 1000 + step.
    void step(unsigned step);
    // Worker, after arbiter().complete(epoch) returned Claim::Won.
    void end(uint64_t epoch, int32_t rc, EndKind kind, uint64_t nowMs, Actions &out);
    // Worker inside bsxe_gate(gateNumber), with the claim from arbiter().complete(epoch) and the result of the
    // glue's pass checks for this gate (scanout unchanged, balloons = plan, PAT readback, GuC running, ...;
    // 0 = all passed, negative = the failing check's rc). This is the gate-end path; do not call end() for a
    // gate. Claim::Won ends the stage (pass, failed check, or protocol failure); Claim::LostToFire records a
    // late completion at the gate; any other claim parks for good.
    GateOutcome gate(Claim claim, uint64_t epoch, int gateNumber, int32_t checkRc, uint64_t nowMs, Actions &out);
    // Worker, after arbiter().complete(epoch) returned Claim::LostToFire (stage returned, not at a gate).
    void late(uint64_t epoch, int32_t rc, uint64_t nowMs, Actions &out);
    // Watchdog, after arbiter().fire(epoch) returned Claim::Won. Returns false if the epoch is not active.
    bool watchdogFired(uint64_t epoch, uint64_t nowMs, Actions &out);
    // Will-sleep, will-power-off or will-restart with xe live and idle (or parked at a gate): the caller ran
    // the shutdown quiesce; the session is released for this boot without a handback. Pushes CancelWatchdog
    // (any pending call is stale: no stage is active), Log handback stage=0 reason=<reason> and Publish.
    // Returns false and changes nothing while a stage is executing on the worker (running() != 0, F7): the
    // stage keeps its armed watchdog, which still quarantines it on an overrun, end()/gate() still record it,
    // and canStop() stays false. Also false (no output) when already released or quarantined.
    // The NVRAM guard is left as it is: a release with the guard set brings the next boot up `guarded`.
    bool release(ReleaseReason reason, uint64_t nowMs, Actions &out);
    bool releasedBySleep(uint64_t nowMs, Actions &out) { return release(ReleaseReason::Sleep, nowMs, out); }
    // X13R3-s56 F3: the power-message thread runs stageQuiesce (xe_device_shutdown) after a release, outside the
    // lock. While it does, every request is refused with EBUSY, so a 99 (accepted by released-held) cannot start
    // the handback's xe_pci_remove beside it. Set together with a successful release, cleared after the quiesce.
    void setQuiescing(bool on) { quiescing_ = on; }
    bool quiescing() const { return quiescing_; }

    WatchdogArbiter &arbiter() { return arbiter_; }

    State state() const { return state_; }
    int highest() const { return highest_; }
    int running() const { return active_; }  // debug.bigsurfxe_running (7 = R, 8 = U)
    // #677: the stage a quarantine names (quarantined:<stage>:<progress>), 0 when not quarantined. A uAPI overrun
    // quarantines U with no stage running, so the watchdog path's log-tail goes to this stage's dictionary.
    int quarantinedStage() const { return state_ == State::Quarantined ? quarantineStage_ : 0; }
    int progress() const { return progress_; }
    int parkedGate() const { return parkedGate_; }
    // A worker reached a gate after losing to the watchdog and will never return from it.
    bool parkedForever() const { return parkedForever_; }
    int32_t result(int stage) const { return stage > 0 && stage < kStageCount ? results_[stage] : 0; }
    const StageRecord &record(int stage) const;
    // Stage bodies add their keys to the active stage's record; null when no stage is active.
    StageRecord *activeRecord();
    const char *previousGuard() const { return previousGuard_[0] ? previousGuard_ : nullptr; }
    const char *guardValue() const { return guardValue_; }
    unsigned guardWrites() const { return guardWrites_; }
    bool guardSet() const { return guardSet_; }

    // A device-touching stage has begun and the handback has not completed.
    // True while a stage >= 2 touched the device and no handback (normal or abort) has run: GFX0 is open, BAR0
    // mapped, xe possibly attached. A release (sleep/power) does not clear it (agy review 4, F-02).
    bool deviceHeld() const { return deviceTouched_ && !handedBack_; }
    // D2 window: Work::UapiOpen began this boot (the window was attempted); it closed through Work::UapiClose.
    bool uapiAttempted() const { return uapiAttempted_; }
    bool uapiClosed() const { return uapiClosed_; }
    // The epoch the open window's monitor runs for (the UapiOpen work item's); 0 before the window opened.
    uint64_t windowEpoch() const { return windowEpoch_; }
    // Entries of results / the summary this build publishes: kStageCount with U, kStageCountD1 without.
    int resultCount() const { return config_.uapi ? kStageCount : kStageCountD1; }
    bool uapiEnabled() const { return config_.uapi; }
    // stop() is allowed: no stage is executing, no worker is parked for good, the session is not quarantined,
    // and either nothing touched the device or the session was handed back or released.
    bool canStop() const;
    // systemWillShutdown/sleep: stage 3 (GuC) has begun and the session is neither released nor quarantined.
    bool shutdownQuiesceNeeded() const;

    // debug.bigsurfxe_state / debug.bigsurfxe_summary text. Return false if the buffer was too small.
    bool formatState(char *buf, size_t cap) const;
    bool formatSummary(char *buf, size_t cap) const;

private:
    void log(Actions &out, Event ev, int stage, int32_t rc, uint64_t nowMs, uint32_t value = 0,
             LogDetail detail = LogDetail::None);
    void publish(Actions &out, uint64_t nowMs);
    void push(Actions &out, ActionKind kind, int stage, uint64_t nowMs, uint64_t epoch = 0, uint32_t value = 0);
    int refuse(int err, int requested, uint64_t nowMs, Actions &out, LogDetail detail = LogDetail::None);
    // 6, 99 and R after the window was attempted: EBUSY while it is open or while the gate is not quiet.
    int refuseUapiLive(int requested, uint64_t nowMs, Actions &out);
    WorkItem begin(int stage, bool abort, uint64_t nowMs, Actions &out, bool uapiClose = false);
    void endUapi(int32_t rc, EndKind kind, uint64_t nowMs, Actions &out);
    // Monitor off (once) and gate frozen when a window was attempted (quarantine, release).
    void freezeWindow(Actions &out, uint64_t nowMs);
    // UapiMonitorCancel if the monitor runs (exactly one cancel per arm).
    void cancelUapiMonitor(Actions &out, uint64_t nowMs);

    LogSequencer &seq_;
    CfgStats *cfg_;
    WatchdogArbiter arbiter_;
    StageConfig config_;
    State state_;
    int highest_;
    int target_;        // last stage of the queued request (0 none)
    bool rc6Pending_;
    bool abortPending_;
    bool uapiOpenPending_;
    bool uapiClosePending_;
    bool uapiCloseActive_;  // the active stage-8 item is Work::UapiClose
    bool uapiAttempted_;
    bool uapiClosed_;
    bool uapiQuiet_;
    bool uapiMonitorArmed_;  // UapiMonitorArm pushed and not yet cancelled
    uint64_t windowEpoch_;
    int active_;        // stage being executed (0 none; 6 also for abort)
    bool activeAbort_;
    uint64_t activeEpoch_;
    int progress_;
    int parkedGate_;    // 2 or 3 while xe is parked at that gate
    bool deviceTouched_;
    bool handedBack_;   // a clean stage-6 handback ran (normal or abort)
    bool quiescing_;    // stageQuiesce runs on the power-message thread (F3)
    bool parkedForever_;
    int failedStage_;
    int32_t failedRc_;
    int quarantineStage_;
    int quarantineProgress_;
    int32_t watchdogOverride_;
    bool guardSet_;
    unsigned guardWrites_;
    int32_t results_[kStageCount];
    char previousGuard_[kGuardMax];
    char guardValue_[kGuardMax];
    StageRecord records_[kStageCount];

    // ---- #109 GPU power (PLAN-gpu-power.md D1, D5). Everything new in this header is appended (here and after the
    // class), so the layout and the line of each older declaration stay as they were.
public:
    // Level 0-3 (0 fixed RP0 request, RC6 off; 1 GuC SLPC; 2 + GuC RC6, no forcewake hold; 3 + power gating).
    enum class PowerReason : uint8_t { Default, BootArg, Env, Guard };
    struct PowerConfig {
        int level = 0;
        PowerReason reason = PowerReason::Default;
        bool guardFound = false;  // bigsurf-gpu-power-guard found at start
    };
    // Before every arm(): the level is fixed with the rest of the configuration. arm() on a guard whose value
    // carries p > 0 (and no power guard found) pushes one WritePowerGuard; from then on the session's level is 0
    // (reason guard).
    void setPower(const PowerConfig &power) { power_ = power; }
    int powerLevel() const { return power_.level; }
    PowerReason powerReason() const { return power_.reason; }
    bool powerGuardPresent() const { return !powerGuardCleared_ && (power_.guardFound || powerGuardWritten_); }
    // debug.bigsurfxe_gpu_power_clear_guard write of 1: ClearPowerGuard when the key was found at start or written
    // this session (EINVAL otherwise). The session keeps its level; the next boot resolves without the guard.
    int clearPowerGuard(uint64_t nowMs, Actions &out);

private:
    PowerConfig power_;
    bool powerGuardWritten_ = false;  // WritePowerGuard pushed this session (at most once)
    bool powerGuardCleared_ = false;  // ClearPowerGuard pushed this session

    // ---- #683 H2.2: S4 suspend and resume of the live device. Appended like
    // the power section. The service runs the sequence (glue/stages/PmCore.hpp) on its power thread; the machine only
    // admits it and keeps every other input out meanwhile. The service logs and publishes; the only Actions are the
    // uAPI monitor's: suspendBegin cancels a running monitor and the return to the state it found (a failed suspend,
    // resumeEnd) arms it again, so a suspend never leaves the window without its monitor (#948).
public:
    enum class PmPhase : uint8_t { None, Suspending, Suspended, Resuming };
    // Admits the suspend of a live device: xe probed and not handed back (armed-idle with highest 4 or 5) or the open
    // window, nothing running or quiescing. 0 moves to State::Suspended (phase Suspending): from here until
    // resumeEnd() every stage, R and U request is refused EBUSY, release() and uapiOverrun() return false, and
    // canStop()/shutdownQuiesceNeeded() are false. Otherwise the session is left as it is: EBUSY (a stage runs, a
    // quiesce runs, already suspended), EPERM (released, quarantined, guarded) or EINVAL (no live device: idle below
    // stage 4, gated, failed); the caller then takes the will-sleep release path of today.
    int suspendBegin(Actions &out, uint64_t nowMs);
    // What suspendBegin would return now, without changing anything (the will-sleep message's look ahead).
    int suspendCheck() const;
    // The suspend sequence's result. 0: phase Suspended. Otherwise the sequence undid itself (PmCore: the device is
    // live again) and the machine returns to the state suspendBegin found, so the next suspend runs it again.
    void suspendEnd(int32_t rc, Actions &out, uint64_t nowMs);
    // Phase Suspended -> Resuming (0), else EINVAL.
    int resumeBegin();
    // Back to the state suspendBegin found, whatever rc is: a failed resume declared the device wedged (ioctls answer
    // -ECANCELED) and the gate is open again, so the window stays as it was. A later suspend is admitted again.
    void resumeEnd(int32_t rc, Actions &out, uint64_t nowMs);
    PmPhase pmPhase() const { return state_ == State::Suspended ? pm_ : PmPhase::None; }
    uint32_t pmSuspends() const { return pmSuspends_; }      // suspends that ended 0
    uint32_t pmSuspendFails() const { return pmSuspendFails_; }
    uint32_t pmResumes() const { return pmResumes_; }        // resumes that ended 0
    uint32_t pmWedges() const { return pmWedges_; }          // resumes that ended wedged
    int32_t pmLastRc() const { return pmLastRc_; }

private:
    PmPhase pm_ = PmPhase::None;
    State pmBefore_ = State::ArmedIdle;  // the state suspendBegin found (ArmedIdle or Open)
    bool pmMonitor_ = false;             // suspendBegin cancelled a running uAPI monitor
    void pmRestore(Actions &out, uint64_t nowMs);
    uint32_t pmSuspends_ = 0, pmSuspendFails_ = 0, pmResumes_ = 0, pmWedges_ = 0;
    int32_t pmLastRc_ = 0;
};

// Formats a Log action as a v1 line into `line` (fixed fields plus the standard pairs for its event) using
// `machine`'s records. Returns the finished line, or null if the action is not a Log action.
const char *formatAction(const Action &action, const StageMachine &machine, LogLine &line);

// #109 D1: the level and where it came from. Precedence: power guard (level 0), env xe.power, boot-arg
// bigsurf-gpu-power, the compiled default. Values above 3 count as 3, negative values as 0.
using PowerReason = StageMachine::PowerReason;
using PowerConfig = StageMachine::PowerConfig;
constexpr int kPowerLevelMax = 3;
struct PowerInputs {
    bool bootArgPresent = false;
    int bootArg = 0;
    bool envPresent = false;
    int env = 0;
    bool guardPresent = false;  // bigsurf-gpu-power-guard found at start
    int compiledDefault = 0;    // BSXE_GPU_POWER_DEFAULT
};
PowerConfig resolvePowerLevel(const PowerInputs &in);
const char *powerReasonName(PowerReason reason);
// The level a guard value carries (`<stage>:<progress>:p<level>`); 0 for the two-field value or none.
int guardPowerLevel(const char *guard);

}  // namespace bsxe

#endif
