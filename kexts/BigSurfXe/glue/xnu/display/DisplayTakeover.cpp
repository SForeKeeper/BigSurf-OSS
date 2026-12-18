// SPDX-License-Identifier: MIT
// #47 xe internal I3: the takeover decisions (DisplayTakeover.hpp).
#include "DisplayTakeover.hpp"

#include <sys/errno.h>

namespace bsxe::display {

using takeover::CdclkVerdict;
using takeover::PlaneVerdict;
using takeover::VbtVerdict;

const char *stepName(Step s) {
    switch (s) {
    case Step::Idle: return "idle";
    case Step::Declined: return "declined";
    case Step::Admitted: return "admitted";
    case Step::Noirq: return "noirq";
    case Step::Noaccel: return "noaccel";
    case Step::Init: return "init";
    case Step::Owned: return "owned";
    case Step::Dead: return "dead";
    }
    return "?";
}

const char *declineName(Decline d) {
    switch (d) {
    case Decline::None: return "none";
    case Decline::Guard: return "guard";
    case Decline::NoRamBlock: return "no-ram-block";
    case Decline::ReadFault: return "read-fault";
    case Decline::T1: return "t1";
    case Decline::T2: return "t2";
    case Decline::T2Pipe: return "t2-pipe";
    case Decline::T3: return "t3";
    case Decline::T4: return "t4";
    case Decline::T5: return "t5";
    case Decline::Claim: return "claim";
    }
    return "?";
}

Decline admit(const AdmitInputs &in) {
    if (in.guard) return Decline::Guard;
    if (!in.ramBlock) return Decline::NoRamBlock;
    if (!in.registersRead) return Decline::ReadFault;
    if (!in.t1) return Decline::T1;
    if (in.t2 != PlaneVerdict::Adopt) return Decline::T2;
    if (!in.t2Pipe) return Decline::T2Pipe;
    if (!in.t3) return Decline::T3;
    if (in.t4 != CdclkVerdict::Kept) return Decline::T4;
    if (in.t5 != VbtVerdict::EdpPortA) return Decline::T5;
    return Decline::None;
}

Decline afterClaim(Decline admitted, bool claimed) {
    return admitted == Decline::None && !claimed ? Decline::Claim : admitted;
}

bool reclaims(Step before, Step after) { return after == Step::Dead && owns(before); }

ReclaimOutcome reclaimOutcome(Step before, Step after, bool callSucceeded, uint32_t verdict) {
    if (!reclaims(before, after)) return ReclaimOutcome::NotNeeded;
    if (!callSucceeded) return ReclaimOutcome::Failed;
    switch (verdict) {
    case 1: return ReclaimOutcome::Rewritten;
    case 2: return ReclaimOutcome::PipeOff;
    case 3: return ReclaimOutcome::TimingChanged;
    default: return ReclaimOutcome::Failed;
    }
}

const char *reclaimOutcomeName(ReclaimOutcome outcome) {
    switch (outcome) {
    case ReclaimOutcome::NotNeeded: return "not-needed";
    case ReclaimOutcome::Rewritten: return "rewritten";
    case ReclaimOutcome::PipeOff: return "pipe-off";
    case ReclaimOutcome::TimingChanged: return "timing-changed";
    case ReclaimOutcome::Failed: return "failed";
    }
    return "?";
}

int refuseStage(int stage, Step s) {
    return owns(s) && (stage == kStageRelease || stage == kStageAbortRequest) ? EBUSY : 0;
}

int refuseUapi(int v, Step s) { return owns(s) && v == 0 ? EBUSY : 0; }

int bridgeEntry(Step s, bool userAccess) {
    if (!bridgeReady(s)) return ENXIO;
    return s != Step::Declined && !userAccess ? EACCES : 0;
}

DarkAction DarkTimer::recover(ReclaimOutcome outcome) {
    if (outcome == ReclaimOutcome::NotNeeded || outcome == ReclaimOutcome::Rewritten || fired_)
        return DarkAction::None;
    fired_ = true;
    return DarkAction::GuardAndRestart;
}

DarkAction DarkTimer::tick(const LitSample &s, bool hold, uint64_t nowMs) {
    const bool moved = haveFrame_ && s.frame != frame_;
    frame_ = s.frame;
    const bool first = !haveFrame_;
    haveFrame_ = true;
    const bool lit = s.transcoder && s.linkGood && moved;
    if (!s.shouldBeLit || lit || first) {  // DPMS off, lit, or no previous frame count to compare against
        dark_ = false;
        return DarkAction::None;
    }
    if (!dark_ || hold) {  // a hold restarts the count: 90 s after the operator lets go
        dark_ = true;
        since_ = nowMs;
        return DarkAction::None;
    }
    if (fired_ || nowMs - since_ < kDarkMs) return DarkAction::None;
    fired_ = true;
    return DarkAction::GuardAndRestart;
}

}  // namespace bsxe::display
