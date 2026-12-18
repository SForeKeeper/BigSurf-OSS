// SPDX-License-Identifier: MIT
// #683 H2.2: the S4 sequences (glue/stages/PmCore.cpp) with the StageMachine phases around them, as the service runs
// them (BigSurfXe::pmWork): the S4 suspend/resume call orders, the undo of a failed suspend,
// the open gate after a failed resume, the seam-call budget of each sequence, and (#948) the uAPI monitor stopped
// for the suspend and running again after it.
#include "../core/Harness.hpp"

#include "PmCore.hpp"

#include <string>
#include <vector>

using namespace bsxe;
using namespace bsxe_test;

namespace {

static_assert(pmTarget(false, false, 7) == PmTarget::Release);
static_assert(pmTarget(false, true, 0) == PmTarget::Release);
static_assert(pmTarget(false, true, 2) == PmTarget::Release);
static_assert(pmTarget(false, true, 5) == PmTarget::Release);
static_assert(pmTarget(false, true, 7) == PmTarget::S0ix);
static_assert(pmTarget(true, false, 7) == PmTarget::S4);
static_assert(pmTarget(true, true, 5) == PmTarget::S4);
static_assert(pmTarget(true, true, 7) == PmTarget::S0ix);

struct Fake final : PmSeams {
    std::vector<std::string> calls;
    uint64_t inflight = 0;      // gateSuspend's answer
    int suspendRc = 0, resumeRc = 0;
    bool suspendRecovered = true, gateOpen = true, xeSuspended = false, wedged = false;
    uint64_t gateSuspend(unsigned timeoutMs) override {
        calls.push_back("gate-suspend:" + std::to_string(timeoutMs));
        gateOpen = false;
        return inflight;
    }
    void gateResume() override { calls.push_back("gate-resume"); gateOpen = true; }
    void pciSuspend() override { calls.push_back("pci-suspend"); }
    void pciResume() override { calls.push_back("pci-resume"); }
    int xeSuspend(bool &recovered) override {
        calls.push_back("xe-suspend");
        recovered = suspendRecovered;
        xeSuspended = suspendRc == 0;
        return suspendRc;
    }
    int xeResume() override {
        calls.push_back("xe-resume");
        xeSuspended = false;
        wedged = resumeRc != 0;
        return resumeRc;
    }
};

std::string joined(const std::vector<std::string> &v) {
    std::string s;
    for (const std::string &c : v) s += (s.empty() ? "" : ",") + c;
    return s;
}

// The service's pmWork bodies: machine admission, the sequence, the machine's end.
int32_t suspendAs(Harness &h, Fake &f) {
    CHECK_EQ(h.suspendBegin(), 0);
    const int32_t rc = pmSuspend(f);
    h.suspendEnd(rc);
    return rc;
}
int32_t resumeAs(Harness &h, Fake &f) {
    CHECK_EQ(h.m->resumeBegin(), 0);
    const int32_t rc = pmResume(f);
    h.resumeEnd(rc);
    return rc;
}

void openWindow(Harness &h) {
    h.armD2(nullptr, true, false);
    for (int n = 1; n <= 5; ++n) { CHECK_EQ(h.request(n), 0); h.drainPass(); }
    CHECK_EQ(h.uapi(true), 0);
    WorkItem w = h.next();
    CHECK(w.work == Work::UapiOpen);
    CHECK(h.end(w, 0, EndKind::Returned) == Claim::Won);
    CHECK_EQ(h.state(), std::string("open"));
}

void orders() {
    Harness h;
    openWindow(h);
    Fake f;
    CHECK_EQ(suspendAs(h, f), 0);
    CHECK_EQ(joined(f.calls), std::string("gate-suspend:5000,xe-suspend,pci-suspend"));
    CHECK(!f.gateOpen && f.xeSuspended);
    CHECK_EQ(h.state(), std::string("suspended"));
    CHECK_EQ(h.request(6), kEBUSY);  // a stage request while suspended
    f.calls.clear();
    CHECK_EQ(resumeAs(h, f), 0);
    CHECK_EQ(joined(f.calls), std::string("pci-resume,xe-resume,gate-resume"));
    CHECK(f.gateOpen && !f.xeSuspended && !f.wedged);
    CHECK_EQ(h.state(), std::string("open"));
}

void suspendFailures() {
    {  // the gate does not drain: nothing reaches xe, the gate opens again, the next suspend runs it all
        Harness h;
        openWindow(h);
        Fake f;
        f.inflight = 1;
        CHECK_EQ(suspendAs(h, f), -kEBUSY);
        CHECK_EQ(joined(f.calls), std::string("gate-suspend:5000,gate-resume"));
        CHECK(f.gateOpen);
        CHECK_EQ(h.state(), std::string("open"));
        f.inflight = 0;
        f.calls.clear();
        CHECK_EQ(suspendAs(h, f), 0);
        CHECK_EQ(joined(f.calls), std::string("gate-suspend:5000,xe-suspend,pci-suspend"));
    }
    {  // xe_pm_suspend failed but restored every GT: the gate opens and the next suspend may retry
        Harness h;
        openWindow(h);
        Fake f;
        f.suspendRc = -12;
        CHECK_EQ(suspendAs(h, f), -12);
        CHECK_EQ(joined(f.calls), std::string("gate-suspend:5000,xe-suspend,gate-resume"));
        CHECK(f.gateOpen && !f.xeSuspended);
        CHECK_EQ(h.state(), std::string("open"));
        CHECK_EQ(h.m->pmSuspendFails(), 1u);
    }
    {  // GuC recovery failed: no ioctl admission before the service freezes the gate and releases ownership
        Harness h;
        openWindow(h);
        Fake f;
        f.suspendRc = -5;
        f.suspendRecovered = false;
        CHECK_EQ(suspendAs(h, f), -5);
        CHECK_EQ(joined(f.calls), std::string("gate-suspend:5000,xe-suspend"));
        CHECK(!f.gateOpen && !f.xeSuspended);
        CHECK_EQ(h.state(), std::string("open"));
        Actions a;
        CHECK(h.m->release(ReleaseReason::Sleep, h.now, a));
        h.perform(a);
        CHECK(h.gateMode == Harness::Gate::Frozen);
        CHECK_EQ(h.state(), std::string("released-held"));  // powerRelease next runs the shutdown quiesce
    }
}

void resumeFailures() {
    // xe_pcode_ready or the GuC load failed: wedged, the gate open, the window as before
    for (int rc : {-110, -5}) {
        Harness h;
        openWindow(h);
        Fake f;
        CHECK_EQ(suspendAs(h, f), 0);
        f.calls.clear();
        f.resumeRc = rc;
        CHECK_EQ(resumeAs(h, f), rc);
        CHECK_EQ(joined(f.calls), std::string("pci-resume,xe-resume,gate-resume"));
        CHECK(f.gateOpen && f.wedged);
        CHECK_EQ(h.state(), std::string("open"));
        CHECK_EQ(h.m->pmWedges(), 1u);
        f.calls.clear();
        f.resumeRc = 0;
        CHECK_EQ(suspendAs(h, f), 0);  // retryable: the next sleep suspends the wedged device again
        CHECK_EQ(resumeAs(h, f), 0);
    }
}

// #948: the suspend cancels the running monitor (an overrun tick during the drain no longer ends it for the boot);
// the failed suspend and the resume, wedged or not, arm it again for the same window; one cancel per arm. A device
// suspended from armed-idle has no monitor and gets none.
unsigned count(const Harness &h, ActionKind k) {
    unsigned n = 0;
    for (ActionKind x : h.kinds) n += x == k;
    return n;
}
void monitor() {
    Harness h;
    openWindow(h);
    const uint64_t epoch = h.monitorEpoch;
    CHECK(epoch != 0);
    Fake f;
    CHECK_EQ(h.suspendBegin(), 0);
    CHECK_EQ(h.monitorEpoch, 0u);
    CHECK(!h.uapiOverrun(epoch));            // a tick still in flight finds it cancelled
    CHECK_EQ(pmSuspend(f), 0);
    h.suspendEnd(0);
    CHECK_EQ(h.monitorEpoch, 0u);            // suspended: no monitor
    CHECK_EQ(h.m->resumeBegin(), 0);
    CHECK_EQ(pmResume(f), 0);
    h.resumeEnd(0);
    CHECK_EQ(h.monitorEpoch, epoch);         // running again for the same window
    for (int32_t rc : {-kEBUSY, -12}) {      // the drain or xe_pm_suspend failed: back to open with the monitor
        CHECK_EQ(h.suspendBegin(), 0);
        CHECK_EQ(h.monitorEpoch, 0u);
        h.suspendEnd(rc);
        CHECK_EQ(h.monitorEpoch, epoch);
        CHECK_EQ(h.state(), std::string("open"));
    }
    CHECK_EQ(h.suspendBegin(), 0);           // a wedged resume keeps the window and its monitor
    h.suspendEnd(0);
    CHECK_EQ(h.m->resumeBegin(), 0);
    h.resumeEnd(-5);
    CHECK_EQ(h.monitorEpoch, epoch);
    CHECK_EQ(count(h, ActionKind::UapiMonitorArm), 1u + 4u);
    CHECK_EQ(count(h, ActionKind::UapiMonitorCancel), 4u);
    h.now += 60000;
    h.m->setUapiQuiet(false);
    CHECK(h.uapiOverrun(epoch));             // the re-armed monitor still quarantines an overrun after the resume

    Harness g;                               // armed-idle after stage 5: no window, no monitor
    g.armD2(nullptr, true, false);
    for (int n = 1; n <= 5; ++n) { CHECK_EQ(g.request(n), 0); g.drainPass(); }
    const unsigned arms = count(g, ActionKind::UapiMonitorArm);
    CHECK_EQ(g.suspendBegin(), 0);
    g.suspendEnd(0);
    CHECK_EQ(g.m->resumeBegin(), 0);
    g.resumeEnd(0);
    CHECK_EQ(count(g, ActionKind::UapiMonitorArm), arms);
    CHECK_EQ(count(g, ActionKind::UapiMonitorCancel), 0u);
    CHECK_EQ(g.monitorEpoch, 0u);
}

// Budgets: one suspend is at most 3 seam calls (drain, xe, then Bus Master off or the undo), one resume exactly 3,
// whatever fails.
void budgets() {
    for (int inflight = 0; inflight <= 1; ++inflight)
        for (int rc : {0, -12}) {
            Fake f;
            f.inflight = static_cast<uint64_t>(inflight);
            f.suspendRc = rc;
            (void)pmSuspend(f);
            CHECK(f.calls.size() <= 3);
            Fake g;
            g.resumeRc = rc;
            (void)pmResume(g);
            CHECK_EQ(g.calls.size(), 3u);
        }
}

}  // namespace

int main() {
    orders();
    suspendFailures();
    resumeFailures();
    budgets();
    monitor();
    return finishSuite("stages-pm");
}
