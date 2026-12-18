// SPDX-License-Identifier: MIT
#include "StageMachine.hpp"

#include "UapiStats.hpp"

namespace bsxe {

// ---- StageRecord ----------------------------------------------------------------------------------------

void StageRecord::reset() { byteZero(this, sizeof *this); }

namespace {
// Keys publishStage() writes itself; stage bodies cannot shadow them.
constexpr const char *kReservedStageKeys[] = {"result", "elapsed-ms", "progress", "wdog-s", "seq-begin", "seq-end",
                                              "cfg-reads", "cfg-max-us", "late-rc", "late-ms", "late-gate", "log-tail"};
}  // namespace

int StageRecord::slot(const char *key, RecordValue *&out) {
    if (!logKeyValid(key)) return -kEINVAL;
    for (const char *k : kReservedStageKeys)
        if (strEq(k, key)) return -kEINVAL;
    for (unsigned i = 0; i < valueCount; ++i)
        if (strEq(values[i].key, key)) return -kEINVAL;
    if (valueCount >= kRecordValues) return -kERANGE;
    out = &values[valueCount];
    byteZero(out, sizeof *out);
    copyStr(out->key, sizeof out->key, key);
    return 0;
}

int StageRecord::addNumber(const char *key, int64_t value) {
    RecordValue *v = nullptr;
    int rc = slot(key, v);
    if (rc) return rc;
    v->number = value;
    ++valueCount;
    return 0;
}

int StageRecord::addString(const char *key, const char *value) {
    size_t n = strLen(value, kRecordPool);
    if (!value || poolUsed + n + 1 > kRecordPool) return logKeyValid(key) ? -kERANGE : -kEINVAL;
    RecordValue *v = nullptr;
    int rc = slot(key, v);
    if (rc) return rc;
    v->isString = true;
    v->offset = static_cast<uint16_t>(poolUsed);
    byteCopy(pool + poolUsed, value, n);
    pool[poolUsed + n] = 0;
    poolUsed += n + 1;
    ++valueCount;
    return 0;
}

// ---- GPU power level (#109 D1, D5) -------------------------------------------------------------------------

namespace {
int clampLevel(int v) { return v < 0 ? 0 : (v > kPowerLevelMax ? kPowerLevelMax : v); }
}  // namespace

PowerConfig resolvePowerLevel(const PowerInputs &in) {
    PowerConfig c;
    c.guardFound = in.guardPresent;
    if (in.guardPresent) {
        c.level = 0;
        c.reason = PowerReason::Guard;
    } else if (in.envPresent) {
        c.level = clampLevel(in.env);
        c.reason = PowerReason::Env;
    } else if (in.bootArgPresent) {
        c.level = clampLevel(in.bootArg);
        c.reason = PowerReason::BootArg;
    } else {
        c.level = clampLevel(in.compiledDefault);
        c.reason = PowerReason::Default;
    }
    return c;
}

const char *powerReasonName(PowerReason reason) {
    switch (reason) {
    case PowerReason::Default: return "default";
    case PowerReason::BootArg: return "boot-arg";
    case PowerReason::Env: return "env";
    case PowerReason::Guard: return "guard";
    }
    return "default";
}

int guardPowerLevel(const char *guard) {
    if (!guard) return 0;
    const char *p = nullptr;
    for (const char *s = guard; s[0]; ++s)
        if (s[0] == ':' && s[1] == 'p') p = s + 2;  // the last ":p" field
    if (!p || *p < '0' || *p > '9') return 0;
    int v = 0;
    for (; *p >= '0' && *p <= '9'; ++p) v = v > 100 ? v : v * 10 + (*p - '0');
    return *p ? 0 : clampLevel(v);
}

// ---- StageMachine ---------------------------------------------------------------------------------------

StageMachine::StageMachine(LogSequencer &seq, CfgStats *cfg)
    : seq_(seq), cfg_(cfg), config_(), state_(State::ArmedIdle), highest_(0), target_(0), rc6Pending_(false),
      abortPending_(false), uapiOpenPending_(false), uapiClosePending_(false), uapiCloseActive_(false),
      uapiAttempted_(false), uapiClosed_(false), uapiQuiet_(true), uapiMonitorArmed_(false), windowEpoch_(0), active_(0), activeAbort_(false), activeEpoch_(0), progress_(0), parkedGate_(0),
      deviceTouched_(false), handedBack_(false), quiescing_(false), parkedForever_(false), failedStage_(0), failedRc_(0), quarantineStage_(0), quarantineProgress_(0),
      watchdogOverride_(0), guardSet_(false), guardWrites_(0) {
    byteZero(results_, sizeof results_);
    previousGuard_[0] = 0;
    guardValue_[0] = 0;
    for (auto &r : records_) r.reset();
}

void StageMachine::log(Actions &out, Event ev, int stage, int32_t rc, uint64_t nowMs, uint32_t value,
                       LogDetail detail) {
    Action a{};
    a.kind = ActionKind::Log;
    a.ev = ev;
    a.stage = static_cast<int8_t>(stage);
    a.rc = rc;
    a.value = value;
    a.seq = seq_.next();
    a.tMs = nowMs;
    a.detail = detail;
    out.push(a);
}

void StageMachine::push(Actions &out, ActionKind kind, int stage, uint64_t nowMs, uint64_t epoch, uint32_t value) {
    Action a{};
    a.kind = kind;
    a.ev = Event::Count;
    a.stage = static_cast<int8_t>(stage);
    a.value = value;
    a.tMs = nowMs;
    a.epoch = epoch;
    out.push(a);
}

void StageMachine::publish(Actions &out, uint64_t nowMs) {
    Action a{};
    a.kind = ActionKind::Publish;
    a.tMs = nowMs;
    out.push(a);
}

void StageMachine::arm(const StageConfig &config, const char *previousGuard, uint64_t nowMs, Actions &out) {
    config_ = config;
    if (config_.maxStage < 0) config_.maxStage = 0;
    if (config_.maxStage > 6) config_.maxStage = 6;
    if (previousGuard && previousGuard[0]) {
        copyStr(previousGuard_, sizeof previousGuard_, previousGuard);
        // D5: a session that crashed at level > 0 demotes the next ones to level 0 until the power guard is cleared.
        if (guardPowerLevel(previousGuard) > 0 && !powerGuardWritten_ && !power_.guardFound) {
            powerGuardWritten_ = true;
            push(out, ActionKind::WritePowerGuard, 0, nowMs);
        }
        state_ = State::Guarded;
        log(out, Event::Guard, 0, 0, nowMs);
    } else {
        state_ = State::ArmedIdle;
        log(out, Event::Arm, 0, 0, nowMs, static_cast<uint32_t>(config_.maxStage));
    }
    if (powerGuardWritten_) {
        power_.level = 0;
        power_.reason = PowerReason::Guard;
    }
    publish(out, nowMs);
}

int StageMachine::refuse(int err, int requested, uint64_t nowMs, Actions &out, LogDetail detail) {
    int stage = requested >= 1 && requested <= kStageU ? requested : 0;
    log(out, Event::Refused, stage, -err, nowMs, static_cast<uint32_t>(requested), detail);
    return err;
}

int StageMachine::refuseUapiLive(int requested, uint64_t nowMs, Actions &out) {
    if (state_ == State::Open) return refuse(kEBUSY, requested, nowMs, out, LogDetail::UapiOpen);
    if (uapiAttempted_ && !uapiQuiet_) return refuse(kEBUSY, requested, nowMs, out, LogDetail::UapiLive);
    return 0;
}

int StageMachine::requestStage(int n, uint64_t nowMs, Actions &out) {
    if (quiescing_ || state_ == State::Suspended) return refuse(kEBUSY, n, nowMs, out);  // X13R3-s56 F3; #683
    // agy review 4, F-02: a released session that still holds the device (sleep/power release before the
    // handback; the stage-6 abort is what hands it back) takes 99 and nothing else.
    if (state_ == State::Released && !(n == kStageAbort && deviceHeld())) return refuse(kEPERM, n, nowMs, out);
    if (state_ == State::Quarantined || state_ == State::Guarded)
        return refuse(kEPERM, n, nowMs, out);
    if (state_ == State::Running) return refuse(kEBUSY, n, nowMs, out);
    // D2: the handback (6, or 99 from any state) never runs while the window is open or the gate still has users.
    if (n == 6 || n == kStageAbort)
        if (int err = refuseUapiLive(n, nowMs, out)) return err;
    if (n == kStageAbort) {
        bool ok = state_ == State::Gated || state_ == State::Failed || state_ == State::Released ||
                  (state_ == State::ArmedIdle && deviceTouched_);
        if (!ok) return refuse(kEINVAL, n, nowMs, out);
        cancelUapiMonitor(out, nowMs);  // admitted only with the gate quiet: nothing left to watch
        abortPending_ = true;
        state_ = State::Running;
        push(out, ActionKind::WakeWorker, 0, nowMs);
        return 0;
    }
    if (n < 1 || n > 6 || state_ == State::Failed || n <= highest_ || n > config_.maxStage)
        return refuse(kEINVAL, n, nowMs, out);
    if (n == 6) cancelUapiMonitor(out, nowMs);
    target_ = n;
    state_ = State::Running;
    push(out, ActionKind::WakeWorker, 0, nowMs);
    return 0;
}

int StageMachine::requestRc6(uint64_t nowMs, Actions &out) {
    if (quiescing_ || state_ == State::Suspended) return refuse(kEBUSY, kStageR, nowMs, out);  // X13R3-s56 F3; #683
    if (state_ == State::Quarantined || state_ == State::Guarded || state_ == State::Released)
        return refuse(kEPERM, kStageR, nowMs, out);
    if (state_ == State::Running) return refuse(kEBUSY, kStageR, nowMs, out);
    if (int err = refuseUapiLive(kStageR, nowMs, out)) return err;
    if (state_ != State::ArmedIdle || highest_ != 5) return refuse(kEINVAL, kStageR, nowMs, out);
    cancelUapiMonitor(out, nowMs);
    rc6Pending_ = true;
    state_ = State::Running;
    push(out, ActionKind::WakeWorker, 0, nowMs);
    return 0;
}

int StageMachine::requestUapi(bool on, uint64_t nowMs, Actions &out) {
    const LogDetail d = on ? LogDetail::UapiOn : LogDetail::UapiOff;
    if (!config_.uapi) return refuse(kEINVAL, kStageU, nowMs, out, d);
    if (quiescing_ || state_ == State::Suspended) return refuse(kEBUSY, kStageU, nowMs, out, d);
    if (state_ == State::Quarantined || state_ == State::Guarded || state_ == State::Released)
        return refuse(kEPERM, kStageU, nowMs, out, d);
    if (state_ == State::Running) return refuse(kEBUSY, kStageU, nowMs, out, d);
    if (!on) {
        if (state_ != State::Open) return refuse(kEINVAL, kStageU, nowMs, out, d);
        // New entries see ENXIO from here on. The monitor keeps running: entries still in flight and the closes of
        // live opens drain under it (an overrun quarantines as while open) until 6, 99 or R is admitted with the
        // gate quiet, or a release or quarantine freezes the window.
        uapiClosePending_ = true;
        state_ = State::Running;
        push(out, ActionKind::UapiGateRevoke, kStageU, nowMs);
        push(out, ActionKind::WakeWorker, 0, nowMs);
        return 0;
    }
    if (state_ == State::Open) return refuse(kEBUSY, kStageU, nowMs, out, d);
    // Section 1 admission: one window per boot, after stage 5 passed (R passed or not run), from armed-idle.
    if (uapiAttempted_ || state_ != State::ArmedIdle || highest_ != 5 || results_[5] != kRcPass ||
        results_[kStageR] < 0)
        return refuse(kEINVAL, kStageU, nowMs, out, d);
    if (!guardSet_) return refuse(kEPERM, kStageU, nowMs, out, d);  // a freeze must leave the next boot guarded
    uapiOpenPending_ = true;
    state_ = State::Running;
    push(out, ActionKind::WakeWorker, 0, nowMs);
    return 0;
}

int StageMachine::setWatchdogOverride(int32_t seconds) {
    if (!watchdogOverrideValid(seconds)) return kEINVAL;
    watchdogOverride_ = seconds;
    return 0;
}

int StageMachine::clearGuard(uint64_t nowMs, Actions &out) {
    if (state_ != State::Guarded) return refuse(kEINVAL, 0, nowMs, out);
    previousGuard_[0] = 0;
    state_ = State::ArmedIdle;
    push(out, ActionKind::ClearGuard, 0, nowMs);
    log(out, Event::Arm, 0, 0, nowMs, static_cast<uint32_t>(config_.maxStage));
    publish(out, nowMs);
    return 0;
}

int StageMachine::clearPowerGuard(uint64_t nowMs, Actions &out) {
    if (!powerGuardPresent()) return refuse(kEINVAL, 0, nowMs, out);
    powerGuardCleared_ = true;
    push(out, ActionKind::ClearPowerGuard, 0, nowMs);
    return 0;
}

WorkItem StageMachine::begin(int stage, bool abort, uint64_t nowMs, Actions &out, bool uapiClose) {
    WorkItem w;
    StageRecord &r = records_[stage];
    // U's record covers the whole window: the close item keeps what the open item recorded.
    if (!uapiClose) {
        r.reset();
        r.ran = true;
        r.beginMs = nowMs;
    }
    uapiCloseActive_ = uapiClose;
    if (stage == kStageU && !uapiClose) uapiAttempted_ = true;
    active_ = stage;
    activeAbort_ = abort;
    progress_ = stage * 1000;
    r.progress = progress_;
    r.watchdogSeconds = watchdogEffectiveSeconds(stage, watchdogOverride_);
    watchdogOverride_ = 0;
    if (cfg_) cfg_->setStage(stage);
    if (stage >= 2) deviceTouched_ = true;
    if (stage >= 2 && config_.guardEnabled && !guardSet_ && guardWrites_ == 0) {
        Text t(guardValue_, sizeof guardValue_);
        t.putUnsigned(static_cast<uint64_t>(stage));
        t.put(':');
        t.putUnsigned(static_cast<uint64_t>(progress_));
        if (power_.level > 0) {
            t.put(":p");
            t.putUnsigned(static_cast<uint64_t>(power_.level));
        }
        guardSet_ = true;
        ++guardWrites_;
        push(out, ActionKind::WriteGuard, stage, nowMs);
    }
    activeEpoch_ = arbiter_.arm();
    push(out, ActionKind::ArmWatchdog, stage, nowMs, activeEpoch_, r.watchdogSeconds);
    if (abort) {
        log(out, Event::Abort, stage, 0, nowMs, static_cast<uint32_t>(parkedGate_));
    } else {
        log(out, Event::Begin, stage, 0, nowMs, r.watchdogSeconds, uapiClose ? LogDetail::WindowClose : LogDetail::None);
    }
    if (!uapiClose) r.seqBegin = out.items[out.count - 1].seq;
    publish(out, nowMs);

    w.stage = stage;
    w.epoch = activeEpoch_;
    w.watchdogSeconds = r.watchdogSeconds;
    if (abort) {
        w.work = parkedGate_ ? Work::AbortAtGate : Work::AbortRelease;
        parkedGate_ = 0;
        return w;
    }
    switch (stage) {
    case 1: w.work = Work::Stage1; break;
    case 2: w.work = Work::ProbeStart; break;
    case 3: w.work = Work::ResumeGate2; parkedGate_ = 0; break;
    case 4: w.work = Work::ResumeGate3; parkedGate_ = 0; break;
    case 5: w.work = Work::Stage5; break;
    case 6: w.work = Work::Handback; break;
    case kStageU: w.work = uapiClose ? Work::UapiClose : Work::UapiOpen; break;
    default: w.work = Work::Rc6; break;
    }
    return w;
}

WorkItem StageMachine::next(uint64_t nowMs, Actions &out) {
    if (state_ != State::Running || active_ != 0) return WorkItem{};
    if (abortPending_) {
        abortPending_ = false;
        target_ = 0;
        return begin(6, true, nowMs, out);
    }
    if (rc6Pending_) {
        rc6Pending_ = false;
        return begin(kStageR, false, nowMs, out);
    }
    if (uapiOpenPending_ || uapiClosePending_) {
        const bool close = uapiClosePending_;
        uapiOpenPending_ = uapiClosePending_ = false;
        return begin(kStageU, false, nowMs, out, close);
    }
    int s = highest_ + 1;
    if (target_ == 0 || s > target_ || s > 6) {
        // Nothing queued (cannot happen through the public inputs); settle back to idle.
        target_ = 0;
        state_ = parkedGate_ ? State::Gated : State::ArmedIdle;
        return WorkItem{};
    }
    return begin(s, false, nowMs, out);
}

void StageMachine::step(unsigned step) {
    if (!active_) return;
    progress_ = active_ * 1000 + static_cast<int>(step % 1000);
    records_[active_].progress = progress_;
}

void StageMachine::end(uint64_t epoch, int32_t rc, EndKind kind, uint64_t nowMs, Actions &out) {
    if (!active_ || epoch != activeEpoch_ || state_ != State::Running) return;
    const int s = active_;
    StageRecord &r = records_[s];
    r.endMs = nowMs;
    if (cfg_) {
        r.cfgReads = cfg_->stageReads();
        r.cfgMaxNs = cfg_->stageMaxNs();
    }
    push(out, ActionKind::CancelWatchdog, s, nowMs, epoch);

    if (s == kStageU) {
        endUapi(rc, kind, nowMs, out);
        return;
    }
    if (s == 6) {  // handback, normal or abort: always ends the session (WOPCM stays locked, MSI is spent)
        int32_t result = rc == 0 && kind == EndKind::Returned ? kRcPass : (rc < 0 ? rc : kRcGateProtocol);
        r.result = result;
        results_[6] = result;
        if (result == kRcPass && !activeAbort_) highest_ = 6;
        active_ = 0;
        activeAbort_ = false;
        parkedGate_ = 0;
        if (result != kRcPass) {
            // agy review 3 finding A: a handback that failed (-1016 jobs pending or MSI still live, a scanout change,
            // an I/O error) left hardware in an unknown state; the session is quarantined, the guard stays set and
            // canStop() stays false until reboot. Only a clean handback releases.
            state_ = State::Quarantined;
            log(out, Event::Handback, 6, result, nowMs);
            r.seqEnd = out.items[out.count - 1].seq;
            publish(out, nowMs);
            return;
        }
        state_ = State::Released;
        handedBack_ = true;
        if (guardSet_) {
            guardSet_ = false;
            ++guardWrites_;
            push(out, ActionKind::ClearGuard, 6, nowMs);
        }
        log(out, Event::Handback, 6, result, nowMs);
        r.seqEnd = out.items[out.count - 1].seq;
        publish(out, nowMs);
        return;
    }

    const bool gateStage = s == 2 || s == 3;
    int32_t result;
    int parked = 0;
    if (gateStage) {
        if (kind == EndKind::AtGate) {
            parked = s;
            result = rc == 0 ? kRcPass : (rc < 0 ? rc : kRcGateProtocol);
        } else {
            result = rc < 0 ? rc : kRcGateProtocol;
        }
    } else {
        result = kind != EndKind::Returned ? kRcGateProtocol : rc == 0 ? kRcPass : (rc < 0 ? rc : kRcGateProtocol);
    }
    if (result == kRcGateProtocol) parked = 0;  // a protocol failure never leaves xe parked
    r.result = result;
    results_[s] = result;
    parkedGate_ = parked;
    active_ = 0;
    Event ev = parked && result == kRcPass ? Event::Gate : Event::End;
    if (result == kRcPass) {
        if (s != kStageR && s > highest_) highest_ = s;
        bool more = s != kStageR && target_ > s;
        if (!more) {
            target_ = 0;
            state_ = parkedGate_ ? State::Gated : State::ArmedIdle;
        }
    } else {
        target_ = 0;
        failedStage_ = s;
        failedRc_ = result;
        state_ = State::Failed;
    }
    log(out, ev, s, result, nowMs);
    r.seqEnd = out.items[out.count - 1].seq;
    publish(out, nowMs);
}

// The end of Work::UapiOpen or Work::UapiClose (stage 8; the caller pushed CancelWatchdog). U never changes
// highest_; results_[8] is 1 while the window is open and after a clean close.
void StageMachine::endUapi(int32_t rc, EndKind kind, uint64_t nowMs, Actions &out) {
    StageRecord &r = records_[kStageU];
    const uint64_t epoch = activeEpoch_;
    const bool close = uapiCloseActive_;
    const int32_t result =
        kind != EndKind::Returned ? kRcGateProtocol : rc == 0 ? kRcPass : (rc < 0 ? rc : kRcGateProtocol);
    r.result = result;
    results_[kStageU] = result;
    active_ = 0;
    uapiCloseActive_ = false;
    target_ = 0;
    if (close) uapiClosed_ = true;
    if (result != kRcPass) {
        // A failed open or close: the session takes 99 (handback) and nothing else, as after any failed stage.
        failedStage_ = kStageU;
        failedRc_ = result;
        state_ = State::Failed;
        log(out, close ? Event::UapiClose : Event::End, kStageU, result, nowMs);
    } else if (close) {
        state_ = State::ArmedIdle;
        log(out, Event::UapiClose, kStageU, result, nowMs);
    } else {
        state_ = State::Open;
        windowEpoch_ = epoch;
        push(out, ActionKind::UapiGateOpen, kStageU, nowMs);
        uapiMonitorArmed_ = true;
        push(out, ActionKind::UapiMonitorArm, kStageU, nowMs, windowEpoch_, kUapiMonitorMs);
        log(out, Event::UapiOpen, kStageU, result, nowMs);
    }
    r.seqEnd = out.items[out.count - 1].seq;
    publish(out, nowMs);
}

void StageMachine::cancelUapiMonitor(Actions &out, uint64_t nowMs) {
    if (!uapiMonitorArmed_) return;
    uapiMonitorArmed_ = false;
    push(out, ActionKind::UapiMonitorCancel, kStageU, nowMs, windowEpoch_);
}

void StageMachine::freezeWindow(Actions &out, uint64_t nowMs) {
    if (!uapiAttempted_) return;
    cancelUapiMonitor(out, nowMs);
    push(out, ActionKind::UapiGateFreeze, kStageU, nowMs);
}

// Open, closing (the UapiClose item queued or on the worker) or closed with entries still draining: wherever the
// monitor runs. The UapiClose item's own watchdog stays armed but is stale once this quarantines.
bool StageMachine::uapiOverrun(uint64_t epoch, uint64_t nowMs, Actions &out) {
    // #683/#948: suspendBegin cancelled the monitor (nothing it could name is inside xe while suspended, and a
    // quarantine would leave the device suspended for good); the first tick after the resume re-armed it decides.
    if (!uapiMonitorArmed_ || epoch == 0 || epoch != windowEpoch_) return false;
    StageRecord &r = records_[kStageU];
    r.result = kRcUapiOverrun;
    r.endMs = nowMs;
    if (cfg_) {
        r.cfgReads = cfg_->stageReads();
        r.cfgMaxNs = cfg_->stageMaxNs();
    }
    results_[kStageU] = kRcUapiOverrun;
    quarantineStage_ = kStageU;
    quarantineProgress_ = r.progress;
    state_ = State::Quarantined;
    freezeWindow(out, nowMs);
    push(out, ActionKind::DisableIrq, kStageU, nowMs);
    log(out, Event::Wdog, kStageU, kRcUapiOverrun, nowMs);
    r.seqEnd = out.items[out.count - 1].seq;
    publish(out, nowMs);
    if (config_.watchdogPanic) push(out, ActionKind::Panic, kStageU, nowMs);
    return true;
}

GateOutcome StageMachine::gate(Claim claim, uint64_t epoch, int gateNumber, int32_t checkRc, uint64_t nowMs,
                               Actions &out) {
    const bool current = active_ && epoch == activeEpoch_;
    if (claim == Claim::LostToFire && current) {
        StageRecord &r = records_[active_];
        parkedForever_ = true;
        if (!r.late) {
            r.late = true;
            r.lateRc = checkRc;
            r.lateGate = gateNumber;
            r.lateMs = nowMs >= r.beginMs ? nowMs - r.beginMs : 0;
            log(out, Event::Late, active_, checkRc, nowMs, static_cast<uint32_t>(gateNumber));
            publish(out, nowMs);
        }
        return GateOutcome::ParkForever;
    }
    if (claim != Claim::Won || !current || state_ != State::Running) {
        parkedForever_ = true;
        return GateOutcome::ParkForever;
    }
    const int s = active_;
    const bool expected = (s == 2 || s == 3) && gateNumber == s;
    if (!expected || checkRc > 0) {
        end(epoch, kRcGateProtocol, EndKind::Returned, nowMs, out);
        return GateOutcome::Unwind;
    }
    end(epoch, checkRc, EndKind::AtGate, nowMs, out);
    return GateOutcome::Park;
}

void StageMachine::late(uint64_t epoch, int32_t rc, uint64_t nowMs, Actions &out) {
    if (!active_ || epoch != activeEpoch_) return;
    StageRecord &r = records_[active_];
    if (r.late) return;
    r.late = true;
    r.lateRc = rc;
    r.lateMs = nowMs >= r.beginMs ? nowMs - r.beginMs : 0;
    log(out, Event::Late, active_, rc, nowMs);
    publish(out, nowMs);
}

bool StageMachine::watchdogFired(uint64_t epoch, uint64_t nowMs, Actions &out) {
    if (!active_ || epoch != activeEpoch_ || state_ != State::Running) return false;
    const int s = active_;
    StageRecord &r = records_[s];
    r.result = kRcWatchdog;
    r.endMs = nowMs;
    if (cfg_) {
        r.cfgReads = cfg_->stageReads();
        r.cfgMaxNs = cfg_->stageMaxNs();
    }
    results_[s] = kRcWatchdog;
    quarantineStage_ = s;
    quarantineProgress_ = progress_;
    target_ = 0;
    rc6Pending_ = false;
    abortPending_ = false;
    uapiOpenPending_ = uapiClosePending_ = false;
    state_ = State::Quarantined;  // active_ stays set: the worker is stuck inside the stage
    freezeWindow(out, nowMs);
    push(out, ActionKind::DisableIrq, s, nowMs);
    log(out, Event::Wdog, s, kRcWatchdog, nowMs);
    r.seqEnd = out.items[out.count - 1].seq;
    publish(out, nowMs);
    if (config_.watchdogPanic)
        push(out, ActionKind::Panic, s, nowMs);
    return true;
}

bool StageMachine::release(ReleaseReason reason, uint64_t nowMs, Actions &out) {
    if (state_ == State::Released || state_ == State::Quarantined) return false;
    if (state_ == State::Suspended) return false;  // #683: the suspended device is resumed, not shut down
    // F7: a stage on the worker is not released under it. Releasing would mute its watchdog (watchdogFired
    // and end() act only while Running) and let stop() through while the worker is inside xe.
    if (active_ != 0) return false;
    push(out, ActionKind::CancelWatchdog, 0, nowMs, arbiter_.epoch());
    // D2: an open window is released too (no stage executes); its gate is frozen before anything is quiesced.
    freezeWindow(out, nowMs);
    target_ = 0;
    rc6Pending_ = false;
    abortPending_ = false;
    uapiOpenPending_ = uapiClosePending_ = false;
    parkedGate_ = 0;
    state_ = State::Released;
    log(out, Event::Handback, 0, 0, nowMs, static_cast<uint32_t>(reason));
    publish(out, nowMs);
    return true;
}

const StageRecord &StageMachine::record(int stage) const {
    return records_[stage > 0 && stage < kStageCount ? stage : 0];
}

StageRecord *StageMachine::activeRecord() { return active_ ? &records_[active_] : nullptr; }

bool StageMachine::canStop() const {
    if (active_ != 0 || parkedForever_ || state_ == State::Quarantined || state_ == State::Running ||
        state_ == State::Suspended)
        return false;
    return !deviceHeld();  // F-02: a released session that still holds the device refuses stop()
}

bool StageMachine::shutdownQuiesceNeeded() const {
    if (state_ == State::Released || state_ == State::Quarantined || state_ == State::Suspended || parkedForever_)
        return false;
    return highest_ >= 3 || active_ >= 3 || failedStage_ >= 3 || records_[3].ran;
}

bool StageMachine::formatState(char *buf, size_t cap) const {
    Text t(buf, cap);
    switch (state_) {
    case State::ArmedIdle: t.put("armed-idle"); break;
    case State::Running: {
        int s = active_;
        if (!s) s = abortPending_ ? 6 : rc6Pending_ ? kStageR : (uapiOpenPending_ || uapiClosePending_) ? kStageU
                                                                                                    : highest_ + 1;
        t.put("running:");
        t.putUnsigned(static_cast<uint64_t>(s));
        break;
    }
    case State::Gated: t.put("gated:"); t.putUnsigned(static_cast<uint64_t>(parkedGate_)); break;
    case State::Failed:
        t.put("failed:"); t.putUnsigned(static_cast<uint64_t>(failedStage_));
        t.put(':'); t.putSigned(failedRc_);
        break;
    case State::Quarantined:
        t.put("quarantined:"); t.putUnsigned(static_cast<uint64_t>(quarantineStage_));
        t.put(':'); t.putSigned(quarantineProgress_);
        break;
    case State::Guarded: t.put("guarded:"); t.put(previousGuard_); break;
    case State::Released: t.put(deviceHeld() ? "released-held" : "released"); break;
    case State::Open: t.put("open"); break;
    case State::Suspended:
        t.put(pm_ == PmPhase::Suspending ? "suspending" : pm_ == PmPhase::Resuming ? "resuming" : "suspended");
        break;
    }
    return !t.overflow();
}

bool StageMachine::formatSummary(char *buf, size_t cap) const {
    Text t(buf, cap);
    for (int s = 1; s < resultCount(); ++s) {
        if (s > 1) t.put(' ');
        if (s == kStageR) t.put("r=");
        else if (s == kStageU) t.put("u=");
        else { t.put('s'); t.putUnsigned(static_cast<uint64_t>(s)); t.put('='); }
        t.putSigned(results_[s]);
    }
    return !t.overflow();
}

// ---- Log formatting -------------------------------------------------------------------------------------

const char *formatAction(const Action &a, const StageMachine &m, LogLine &line) {
    if (a.kind != ActionKind::Log) return nullptr;
    if (!line.begin(a.seq, a.tMs, a.stage, a.ev, a.rc)) return nullptr;
    const StageRecord &r = m.record(a.stage);
    switch (a.ev) {
    case Event::Arm: line.addUint("max-stage", a.value); break;
    case Event::Guard: line.addStr("guard", m.previousGuard() ? m.previousGuard() : "none"); break;
    case Event::Begin:
        line.addUint("wdog-s", a.value);
        if (a.detail == LogDetail::WindowClose) line.addStr("window", "close");
        break;
    case Event::Abort: line.addUint("gate", a.value); line.addUint("wdog-s", r.watchdogSeconds); break;
    case Event::Gate:
    case Event::End:
    case Event::Wdog:
    case Event::UapiOpen:
    case Event::UapiClose:
    case Event::Handback:
        if (a.ev == Event::Handback && a.stage == 0) {
            line.addStr("reason", a.value == static_cast<uint32_t>(ReleaseReason::PowerOff) ? "power-off"
                                  : a.value == static_cast<uint32_t>(ReleaseReason::Restart) ? "restart"
                                                                                             : "sleep");
            break;
        }
        line.addUint("elapsed-ms", r.endMs >= r.beginMs ? r.endMs - r.beginMs : 0);
        line.addInt("progress", r.progress);
        line.addUint("cfg-reads", r.cfgReads);
        line.addUint("cfg-max-us", r.cfgMaxNs / 1000);
        break;
    case Event::Late:
        line.addUint("late-ms", r.lateMs);
        if (a.value) { line.addUint("gate", a.value); line.addStr("park", "forever"); }
        break;
    case Event::Refused:
        line.addInt("req", static_cast<int32_t>(a.value));
        if (a.detail == LogDetail::UapiOn || a.detail == LogDetail::UapiOff)
            line.addUint("on", a.detail == LogDetail::UapiOn ? 1 : 0);
        else if (a.detail == LogDetail::UapiOpen) line.addStr("reason", "uapi-open");
        else if (a.detail == LogDetail::UapiLive) line.addStr("reason", "uapi-live");
        break;
    default: break;
    }
    return line.finish();
}

// ---- #683 H2.2 S4 suspend and resume ---------------------------------------------------------------------------

int StageMachine::suspendCheck() const {
    if (quiescing_ || active_ != 0 || state_ == State::Running || state_ == State::Suspended) return kEBUSY;
    if (state_ == State::Released || state_ == State::Quarantined || state_ == State::Guarded) return kEPERM;
    const bool live = state_ == State::Open || (state_ == State::ArmedIdle && highest_ >= 4 && highest_ < 6);
    if (!live || parkedForever_) return kEINVAL;
    return 0;
}

int StageMachine::suspendBegin(Actions &out, uint64_t nowMs) {
    const int rc = suspendCheck();
    if (rc != 0) return rc;
    pmBefore_ = state_;
    pmMonitor_ = uapiMonitorArmed_;
    cancelUapiMonitor(out, nowMs);
    state_ = State::Suspended;
    pm_ = PmPhase::Suspending;
    return 0;
}

// Back to the state suspendBegin found, with the monitor it cancelled running again (same window epoch).
void StageMachine::pmRestore(Actions &out, uint64_t nowMs) {
    pm_ = PmPhase::None;
    state_ = pmBefore_;
    if (!pmMonitor_) return;
    pmMonitor_ = false;
    uapiMonitorArmed_ = true;
    push(out, ActionKind::UapiMonitorArm, kStageU, nowMs, windowEpoch_, kUapiMonitorMs);
}

void StageMachine::suspendEnd(int32_t rc, Actions &out, uint64_t nowMs) {
    if (state_ != State::Suspended || pm_ != PmPhase::Suspending) return;
    pmLastRc_ = rc;
    if (rc == 0) {
        pm_ = PmPhase::Suspended;
        ++pmSuspends_;
        return;
    }
    ++pmSuspendFails_;
    pmRestore(out, nowMs);
}

int StageMachine::resumeBegin() {
    if (state_ != State::Suspended || pm_ != PmPhase::Suspended) return kEINVAL;
    pm_ = PmPhase::Resuming;
    return 0;
}

void StageMachine::resumeEnd(int32_t rc, Actions &out, uint64_t nowMs) {
    if (state_ != State::Suspended || pm_ != PmPhase::Resuming) return;
    pmLastRc_ = rc;
    if (rc == 0) ++pmResumes_;
    else ++pmWedges_;
    pmRestore(out, nowMs);
}

}  // namespace bsxe
