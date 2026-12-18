// SPDX-License-Identifier: MIT
// The runtime standby's GT step (glue/stages/StandbyGt.hpp) as BigSurfXe::callPlatformFunction runs it: enter after
// the heads are off, exit before the relight. The fake keeps the two facts the hardware keeps, whether the session's
// forcewake reference is held and whether RC6 is enabled, with the contract of bsxe_sx_hold and bsxe_sx_standby_c6
// (bsxe_stage_xe.h): a second hold answers -EBUSY, a failed hold leaves nothing held.
//
// Faults are the ones the hardware can produce: a forcewake domain that does not acknowledge, which fails the hold
// (-EIO) or the GT-domain reference of the RC6 write (-EIO); and xe detached during the interval (-ENODEV).
#include "../core/Check.hpp"

#include "StandbyGt.hpp"

#include <string>

using namespace bsxe;

namespace {

constexpr int kIoError = -5;

struct FakeGt final : StandbyGtSeams {
    int level = 0;
    bool present = true;
    bool held = true;       // stage 4 took the session reference
    bool rc6 = false;       // RC_CONTROL enables RC6
    int failHoldOn = 0;     // the next n hold(true) calls time out
    int failC6On = 0, failC6Off = 0;
    std::string calls;

    int powerLevel() override { return level; }
    bool holding() override { return held; }
    int hold(bool on) override {
        calls += on ? "hold " : "release ";
        if (!present) return kStandbyGtNoDevice;
        if (!on) { held = false; return 0; }
        if (held) return -kEBUSY;
        if (failHoldOn > 0) { --failHoldOn; return kIoError; }
        held = true;
        return 0;
    }
    int c6(bool enable) override {
        calls += enable ? "c6-on " : "c6-off ";
        if (!present) return kStandbyGtNoDevice;
        int &fail = enable ? failC6On : failC6Off;
        if (fail > 0) { --fail; return kIoError; }
        rc6 = enable;
        return 0;
    }
    // The GT can enter RC6 only with RC6 enabled and no reference held.
    bool canIdle() const { return rc6 && !held; }
    // The state levels 0 and 1 run the session in.
    bool sessionState() const { return held && !rc6; }
};

void roundTrip() {
    FakeGt x;
    StandbyGtState s {};
    CHECK_EQ(standbyGtEnter(s, x), 0);
    CHECK_EQ(x.calls, std::string("release c6-on "));  // the reference goes before RC6 is enabled
    CHECK(x.canIdle() && s.released && s.rehold);
    x.calls.clear();
    CHECK_EQ(standbyGtExit(s, x), 0);
    CHECK_EQ(x.calls, std::string("c6-off hold "));
    CHECK(x.sessionState() && !s.released && !s.rehold);
    // A second DISPLAY_ON (the caller retries a failed relight) finds nothing owed and touches nothing.
    x.calls.clear();
    CHECK_EQ(standbyGtExit(s, x), 0);
    CHECK(x.calls.empty() && x.sessionState());
}

void gucOwnsRc6() {
    for (int level = 2; level <= 3; ++level) {
        FakeGt x;
        x.level = level;
        x.held = false;  // stage 4 takes no reference from level 2
        StandbyGtState s {};
        CHECK_EQ(standbyGtEnter(s, x), 0);
        CHECK_EQ(standbyGtExit(s, x), 0);
        CHECK(x.calls.empty() && !s.released);
    }
}

void noReferenceAtEnter() {
    // Stage 4's hold failed at boot: the standby enables and disables RC6 and invents no reference.
    FakeGt x;
    x.held = false;
    StandbyGtState s {};
    CHECK_EQ(standbyGtEnter(s, x), 0);
    CHECK(x.canIdle() && s.released && !s.rehold);
    CHECK_EQ(standbyGtExit(s, x), 0);
    CHECK(!x.held && !x.rc6 && !s.released);
}

void enterFaults() {
    {   // The RC6 write's forcewake times out: RC6 off again and the reference back.
        FakeGt x;
        x.failC6On = 1;
        StandbyGtState s {};
        CHECK_EQ(standbyGtEnter(s, x), kIoError);
        CHECK(x.sessionState() && !s.released);
        CHECK_EQ(standbyGtExit(s, x), 0);
        CHECK(x.sessionState());
    }
    {   // The same, and the reference cannot be retaken either: the exit owes it and takes it.
        FakeGt x;
        x.failC6On = 1;
        x.failHoldOn = 1;
        StandbyGtState s {};
        CHECK_EQ(standbyGtEnter(s, x), kIoError);
        CHECK(!x.held && !x.rc6 && s.released && s.rehold);
        CHECK_EQ(standbyGtExit(s, x), 0);
        CHECK(x.sessionState() && !s.released);
    }
    {   // xe is not attached: nothing changes and nothing is owed.
        FakeGt x;
        x.present = false;
        StandbyGtState s {};
        CHECK_EQ(standbyGtEnter(s, x), kStandbyGtNoDevice);
        CHECK(!s.released && !s.rehold);
    }
}

void exitFaults() {
    {   // The hold times out at the exit: RC6 is off, the debt stays, and the next interval pays it.
        FakeGt x;
        StandbyGtState s {};
        CHECK_EQ(standbyGtEnter(s, x), 0);
        x.failHoldOn = 1;
        CHECK_EQ(standbyGtExit(s, x), kIoError);
        CHECK(!x.held && !x.rc6 && s.released && s.rehold);
        CHECK_EQ(standbyGtEnter(s, x), 0);
        CHECK(x.canIdle() && s.rehold);
        CHECK_EQ(standbyGtExit(s, x), 0);
        CHECK(x.sessionState() && !s.released);
    }
    {   // The RC6 disable's forcewake times out and the hold then succeeds: the error is reported, and the
        // reference keeps the GT awake although RC_CONTROL still enables RC6.
        FakeGt x;
        StandbyGtState s {};
        CHECK_EQ(standbyGtEnter(s, x), 0);
        x.failC6Off = 1;
        CHECK_EQ(standbyGtExit(s, x), kIoError);
        CHECK(x.held && !x.canIdle() && !s.released);
    }
    {   // A stage ran during the interval and took the reference back (stage R ends with RC6 off and the hold).
        FakeGt x;
        StandbyGtState s {};
        CHECK_EQ(standbyGtEnter(s, x), 0);
        x.rc6 = false;
        x.held = true;
        CHECK_EQ(standbyGtExit(s, x), 0);
        CHECK(x.sessionState() && !s.released);
    }
    {   // xe was handed back during the interval: nothing is left to restore and the debt is dropped.
        FakeGt x;
        StandbyGtState s {};
        CHECK_EQ(standbyGtEnter(s, x), 0);
        x.present = false;
        x.calls.clear();
        CHECK_EQ(standbyGtExit(s, x), kStandbyGtNoDevice);
        CHECK_EQ(x.calls, std::string("c6-off "));
        CHECK(!s.released && !s.rehold);
    }
}

void systemSuspendInside() {
    // A system suspend and resume inside the interval leaves RC6 off and no reference (bsxe_sx_suspend saves "not
    // held", and xe's GuC PC start disables RC6 at these levels); the exit still returns the session's state.
    FakeGt x;
    StandbyGtState s {};
    CHECK_EQ(standbyGtEnter(s, x), 0);
    x.rc6 = false;
    CHECK_EQ(standbyGtExit(s, x), 0);
    CHECK(x.sessionState());
}

// Each step makes at most two hardware sequences per direction and one rollback pair: no retries, no polling.
void budgets() {
    FakeGt x;
    StandbyGtState s {};
    x.failC6On = 1;
    CHECK_EQ(standbyGtEnter(s, x), kIoError);
    CHECK_EQ(x.calls, std::string("release c6-on c6-off hold "));
}

}  // namespace

int main() {
    roundTrip();
    gucOwnsRc6();
    noReferenceAtEnter();
    enterFaults();
    exitFaults();
    systemSuspendInside();
    budgets();
    return finishSuite("stages-standby-gt");
}
