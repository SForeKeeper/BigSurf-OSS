// SPDX-License-Identifier: MIT
// Host suite for UapiGate (modes x kinds, the 256-slot table, oldest() selection, a close past the bound recorded and
// never an overrun, suspended/frozen close, refused-command log), the close timing of UapiClose.hpp, OpenTable (pid
// reuse with another task, same task reopened,
// exiting task, ENFILE, refcount vs close, a seeded property test against a model), UapiFilter (every rule row with
// the real command words of the userspace header copies, every word x {exact, size+8, direction flipped}, unknown
// commands, the wait list against nmx_is_wait_ioctl, deadline extraction), the page guard and ETIME/ERESTART;
// Suspended mode keeps entries outside the driver until Open, drains entries already in flight, and lets close wait
// without failing. A Wait interrupted by suspend returns ERESTART, and its restarted call waits for Open.
//
// Expected values are written independently in each case rather than derived from the code under test.
#include "../core/Check.hpp"
#include "../../glue/core/OpenTable.hpp"
#include "../../glue/core/UapiClose.hpp"
#include "../../glue/core/UapiFilter.hpp"
#include "../../glue/core/UapiGate.hpp"
#include "../../glue/include/bsxe_boot_args.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <vector>

using namespace bsxe;

namespace {

UapiGate gate;  // ~20 KB: static, as in the kernel
OpenTable table;

bsxe_uapi_commands hostCommands() {
    bsxe_uapi_commands c;
    std::memset(&c, 0, sizeof c);
    bsxe_uapi_commands_fill(&c);
    return c;
}

// ---- UapiGate --------------------------------------------------------------------------------------------------------

const UapiGateMode kModes[] = {UapiGateMode::Closed, UapiGateMode::Open, UapiGateMode::Revoked, UapiGateMode::Frozen};
const UapiKind kKinds[] = {UapiKind::Open, UapiKind::Ioctl, UapiKind::Wait, UapiKind::Mmap, UapiKind::Close};

void gateMatrix() {
    for (UapiGateMode m : kModes) {
        for (UapiKind k : kKinds) {
            gate.init();
            gate.setMode(m);
            UapiTicket t;
            const int rc = gate.enter(k, 1, 11, 300, 1000, k == UapiKind::Wait ? 5000 : kUapiNoDeadline, t);
            const bool admitted = k == UapiKind::Close || m == UapiGateMode::Open;  // section 5.2.1
            CHECK_EQ(rc, admitted ? 0 : kENXIO);
            CHECK_EQ(gate.value(UapiCounter::Inflight), admitted ? 1u : 0u);
            CHECK_EQ(gate.quiet(), !admitted);
            if (!admitted) continue;
            CHECK_EQ(t.recordOnly, k == UapiKind::Close && m == UapiGateMode::Frozen);
            CHECK(t.slot >= 0);
            CHECK_EQ(gate.minorOfThread(1), 300);
            CHECK_EQ(gate.minorOfThread(2), -1);
            gate.leave(t);
            CHECK_EQ(gate.value(UapiCounter::Inflight), 0u);
            CHECK(gate.quiet());
            CHECK_EQ(gate.minorOfThread(1), -1);
        }
    }
}

// Automatic startup binding gates every non-close entry, including existing callers.
void gateBootOutcome() {
    BigSurfBoot::Outcome o{BigSurfBoot::version, sizeof(BigSurfBoot::Outcome), 100, uint32_t(BigSurfBoot::State::Pending)};
    gate.init(); gate.setMode(UapiGateMode::Open); gate.bindBootOutcome(&o);
    for (auto state : {BigSurfBoot::State::Pending, BigSurfBoot::State::Ready, BigSurfBoot::State::Fallback, BigSurfBoot::State::Stopped}) {
        __atomic_store_n(&o.state, uint32_t(state), __ATOMIC_SEQ_CST);
        for (UapiKind kind : kKinds) {
            UapiTicket t; const int rc=gate.enter(kind,1,2,3,4,kUapiNoDeadline,t);
            const bool allowed=kind==UapiKind::Close || state==BigSurfBoot::State::Ready;
            CHECK_EQ(rc,allowed?0:kENXIO); if(allowed) gate.leave(t);
        }
        CHECK(gate.quiet());
    }
    gate.bindBootOutcome(nullptr); UapiTicket t; CHECK_EQ(gate.enter(UapiKind::Open,1,2,3,4,kUapiNoDeadline,t),0); gate.leave(t);
}

// agy D2 review F-02: a close admitted while the window was open or revoked becomes record-only when the gate is
// frozen during its wait for the open's in-flight entries; a revoke alone does not.
void gateFrozenDuringClose() {
    for (UapiGateMode entered : {UapiGateMode::Open, UapiGateMode::Revoked, UapiGateMode::Closed}) {
        for (UapiGateMode later : kModes) {
            gate.init();
            gate.setMode(entered);
            UapiTicket t;
            CHECK_EQ(gate.enter(UapiKind::Close, 1, 11, 300, 1000, kUapiNoDeadline, t), 0);
            CHECK(!t.recordOnly);
            CHECK(!gate.recordOnly(t));
            gate.setMode(later);  // the overrun quarantine or a release freezes it; a revoke does not
            CHECK_EQ(gate.recordOnly(t), later == UapiGateMode::Frozen);
            gate.leave(t);
        }
    }
    gate.init();
    gate.setMode(UapiGateMode::Frozen);
    UapiTicket f;
    CHECK_EQ(gate.enter(UapiKind::Close, 1, 11, 300, 1000, kUapiNoDeadline, f), 0);
    CHECK(gate.recordOnly(f));
    gate.leave(f);
}

// In Suspended mode every non-close kind meets kGateWaitOpen and is not counted in flight; a close is
// admitted and calls the driver (not record-only).
void gateSuspendedMatrix() {
    for (UapiKind k : kKinds) {
        gate.init();
        gate.setMode(UapiGateMode::Suspended);
        UapiTicket t;
        const int rc = gate.enter(k, 1, 11, 300, 1000, k == UapiKind::Wait ? 5000 : kUapiNoDeadline, t);
        CHECK_EQ(rc, k == UapiKind::Close ? 0 : kGateWaitOpen);
        CHECK_EQ(gate.value(UapiCounter::Inflight), k == UapiKind::Close ? 1u : 0u);
        if (k != UapiKind::Close) continue;
        CHECK(!gate.recordOnly(t));
        gate.leave(t);
    }
    // a full slot table while Suspended: still a wait, not EAGAIN
    gate.init();
    gate.setMode(UapiGateMode::Open);
    std::vector<UapiTicket> held(UapiGate::kSlots);
    for (auto &h : held) CHECK_EQ(gate.enter(UapiKind::Ioctl, 1, 2, 3, 4, kUapiNoDeadline, h), 0);
    gate.setMode(UapiGateMode::Suspended);
    UapiTicket t;
    CHECK_EQ(gate.enter(UapiKind::Ioctl, 1, 2, 3, 4, kUapiNoDeadline, t), kGateWaitOpen);
    for (auto &h : held) gate.leave(h);
}

struct Waker {
    std::mutex lock;
    std::condition_variable cv;
    unsigned waits = 0;
    bool interrupt = false;
};
uint64_t hostNowMs() { return 7; }
int waitOpenDouble(void *ctx) {
    Waker &w = *static_cast<Waker *>(ctx);
    std::unique_lock<std::mutex> l(w.lock);
    ++w.waits;
    w.cv.wait(l, [&] { return w.interrupt || gate.mode() != UapiGateMode::Suspended; });
    return w.interrupt ? kEINTR : 0;
}
void waitCloseDouble(void *ctx) {
    Waker &w = *static_cast<Waker *>(ctx);
    std::unique_lock<std::mutex> l(w.lock);
    ++w.waits;
    w.cv.wait(l, [&] { return gate.mode() != UapiGateMode::Suspended; });
}

// An entry during Suspended runs after Open and not before; a revoke meanwhile ends it ENXIO; an interrupt EINTR.
void gateSuspendedEntryWaits() {
    for (UapiGateMode after : {UapiGateMode::Open, UapiGateMode::Revoked}) {
        gate.init();
        gate.setMode(UapiGateMode::Suspended);
        Waker w;
        std::atomic<int> rc{-100};
        std::atomic<bool> openedBefore{false};
        std::thread entry([&] {
            UapiTicket t;
            const int r = gate.enterWaiting(UapiKind::Ioctl, 1, 2, 3, hostNowMs, kUapiNoDeadline, t, waitOpenDouble, &w);
            openedBefore = gate.mode() == UapiGateMode::Open;
            rc = r;
            if (r == 0) gate.leave(t);
        });
        for (int i = 0; i < 1000; ++i) {
            {
                std::lock_guard<std::mutex> l(w.lock);
                if (w.waits) break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        CHECK_EQ(rc.load(), -100);                              // not before
        CHECK_EQ(gate.value(UapiCounter::Inflight), 0u);        // waiting is not in flight
        UapiTicket c;                                           // close always passes
        CHECK_EQ(gate.enter(UapiKind::Close, 1, 2, 3, 4, kUapiNoDeadline, c), 0);
        gate.leave(c);
        {
            std::lock_guard<std::mutex> l(w.lock);
            gate.setMode(after);
        }
        w.cv.notify_all();
        entry.join();
        CHECK_EQ(rc.load(), after == UapiGateMode::Open ? 0 : kENXIO);
        CHECK_EQ(openedBefore.load(), after == UapiGateMode::Open);
        CHECK(gate.quiet());
    }
    gate.init();
    gate.setMode(UapiGateMode::Suspended);
    Waker w;
    w.interrupt = true;
    UapiTicket t;
    CHECK_EQ(gate.enterWaiting(UapiKind::Wait, 1, 2, 3, hostNowMs, 50, t, waitOpenDouble, &w), kEINTR);
    CHECK(gate.quiet());
}

struct CloseRace {
    unsigned waits = 0;
};
void closeRaceDouble(void *ctx) {
    CloseRace &r = *static_cast<CloseRace *>(ctx);
    gate.setMode(++r.waits == 1 ? UapiGateMode::Suspended : UapiGateMode::Open);
}

// The transport's close waits outside xe after the suspend drain. Resume and revoke both release it; Frozen makes
// it record-only. If suspend starts after the wait but before admission, the first ticket is left and the close waits
// again, so no close remains in flight while the GuC is down.
void gateSuspendedCloseWaits() {
    for (UapiGateMode after : {UapiGateMode::Open, UapiGateMode::Revoked, UapiGateMode::Frozen}) {
        gate.init();
        gate.setMode(UapiGateMode::Suspended);
        Waker w;
        UapiTicket close;
        std::atomic<bool> admitted{false};
        std::thread caller([&] {
            gate.enterCloseWaiting(1, 2, 3, hostNowMs, close, waitCloseDouble, &w);
            admitted = true;
        });
        for (int i = 0; i < 1000; ++i) {
            {
                std::lock_guard<std::mutex> l(w.lock);
                if (w.waits) break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        CHECK(!admitted.load());
        CHECK_EQ(gate.value(UapiCounter::Inflight), 0u);
        {
            std::lock_guard<std::mutex> l(w.lock);
            gate.setMode(after);
        }
        w.cv.notify_all();
        caller.join();
        CHECK(admitted.load());
        CHECK_EQ(gate.value(UapiCounter::Inflight), 1u);
        CHECK_EQ(gate.recordOnly(close), after == UapiGateMode::Frozen);
        gate.leave(close);
        CHECK(gate.quiet());
    }

    gate.init();
    gate.setMode(UapiGateMode::Open);
    UapiTicket close;
    CloseRace race;
    gate.enterCloseWaiting(1, 2, 3, hostNowMs, close, closeRaceDouble, &race);
    CHECK_EQ(race.waits, 2u);
    CHECK(gate.mode() == UapiGateMode::Open);
    CHECK_EQ(gate.value(UapiCounter::Inflight), 1u);
    gate.leave(close);
    CHECK(gate.quiet());
}

// An entry in flight delays the transition: suspend() polls until it leaves; one that never leaves is reported.
struct Poller {
    unsigned polls = 0;
    unsigned leaveAt = 0;
    UapiTicket *ticket = nullptr;
};
void pollDouble(void *ctx) {
    Poller &p = *static_cast<Poller *>(ctx);
    if (++p.polls == p.leaveAt) gate.leave(*p.ticket);
}
void gateSuspendDrains() {
    gate.init();
    gate.setMode(UapiGateMode::Open);
    UapiTicket inflight, close;
    CHECK_EQ(gate.enter(UapiKind::Wait, 1, 2, 3, 4, 1000, inflight), 0);
    Poller p{0, 10, &inflight};
    CHECK_EQ(gate.suspend(100, pollDouble, &p), 0u);
    CHECK_EQ(p.polls, 10u);
    CHECK(gate.mode() == UapiGateMode::Suspended);
    CHECK_EQ(gate.suspend(100, pollDouble, &p), 0u);  // nothing in flight: no poll
    CHECK_EQ(p.polls, 10u);
    CHECK_EQ(gate.enter(UapiKind::Close, 1, 2, 3, 4, kUapiNoDeadline, close), 0);  // a close counts while it runs
    Poller q{0, 0, nullptr};
    CHECK_EQ(gate.suspend(25, pollDouble, &q), 1u);
    CHECK_EQ(q.polls, 25u);
    gate.leave(close);
    gate.setMode(UapiGateMode::Open);
    UapiTicket t;
    CHECK_EQ(gate.enter(UapiKind::Ioctl, 1, 2, 3, 4, kUapiNoDeadline, t), 0);
    gate.leave(t);
}

// A Wait in flight at suspend is handed to the transport's abort on each poll until it leaves; the driver
// double's wait ends EINTR on the abort (the LinuxKPI wait's -ERESTARTSYS through linux_get_error), bsxeIoctl's
// mapping makes it ERESTART, and the restarted call waits for Open outside the driver. The first abort is missed
// (the waiter is between its signal check and its sleep), the next poll's wakes it. A non-wait entry is never
// aborted and is waited for as before.
struct DriverWait {
    std::mutex lock;
    std::condition_variable cv;
    bool signalled = false;
    unsigned aborts = 0;
    unsigned missed = 1;          // aborts that find the waiter not yet asleep
    std::vector<UapiWaitRef> refs;
};
void abortDouble(void *ctx, const UapiWaitRef &w) {
    DriverWait &d = *static_cast<DriverWait *>(ctx);
    std::lock_guard<std::mutex> l(d.lock);
    ++d.aborts;
    d.refs.push_back(w);
    if (!gate.waitInFlight(w)) return;
    if (d.missed) {
        --d.missed;
        return;
    }
    d.signalled = true;
    d.cv.notify_all();
}
struct SuspendCtx {
    DriverWait *wait;
    Waker *waker;
    unsigned polls = 0;
};
void abortPoll(void *ctx) {
    ++static_cast<SuspendCtx *>(ctx)->polls;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
}
void abortCall(void *ctx, const UapiWaitRef &w) { abortDouble(static_cast<SuspendCtx *>(ctx)->wait, w); }

void gateSuspendAbortsWaits() {
    gate.init();
    gate.setMode(UapiGateMode::Open);
    DriverWait d;
    Waker w;
    std::atomic<int> first{-100}, restarted{-100};
    std::atomic<bool> inDriver{false};
    std::thread caller([&] {
        // bsxeIoctl for one XE_WAIT_USER_FENCE, run twice as XNU restarts it on ERESTART
        for (int call = 0; call < 2; ++call) {
            UapiTicket t;
            const int rc = gate.enterWaiting(UapiKind::Wait, 11, 12, 3, hostNowMs, 60000, t, waitOpenDouble, &w);
            if (rc != 0) {
                (call ? restarted : first) = rc;
                return;
            }
            int err = 0;
            if (call == 0) {
                std::unique_lock<std::mutex> l(d.lock);
                inDriver = true;
                d.cv.wait(l, [&] { return d.signalled; });
                err = kEINTR;
            }
            const UapiResult r = uapiMapResult(true, err, gate.aborted(t));
            gate.leave(t);
            (call ? restarted : first) = r.err;
            if (r.err != kERESTART) return;
        }
    });
    while (!inDriver) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    UapiTicket other;  // a non-wait entry of another thread: not aborted, it leaves on its own
    CHECK_EQ(gate.enter(UapiKind::Ioctl, 21, 22, 3, 4, kUapiNoDeadline, other), 0);
    gate.leave(other);
    SuspendCtx c{&d, &w};
    CHECK_EQ(gate.suspend(5000, abortPoll, &c, abortCall), 0u);  // drained: the wait left
    CHECK_EQ(first.load(), kERESTART);
    CHECK(d.aborts >= 2u);                   // the missed one, then the one that woke it
    CHECK(d.aborts <= c.polls);              // budget: one abort per Wait in flight per poll
    for (const UapiWaitRef &r : d.refs) CHECK(r.threadKey == 11 && r.tid == 12);
    for (int i = 0; i < 1000; ++i) {
        {
            std::lock_guard<std::mutex> l(w.lock);
            if (w.waits) break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    {
        std::lock_guard<std::mutex> l(w.lock);
        CHECK_EQ(w.waits, 1u);               // the restarted call waits for Open, outside the driver
        CHECK_EQ(restarted.load(), -100);
        CHECK_EQ(gate.value(UapiCounter::Inflight), 0u);
        CHECK(!gate.waitInFlight(d.refs.back()));
        gate.setMode(UapiGateMode::Open);   // resume
    }
    w.cv.notify_all();
    caller.join();
    CHECK_EQ(restarted.load(), 0);           // the restarted wait ran after the resume and was not aborted
    CHECK(gate.quiet());

    // a non-wait entry in flight is never handed to the abort; the drain reports it as before
    gate.init();
    gate.setMode(UapiGateMode::Open);
    UapiTicket ioctl;
    CHECK_EQ(gate.enter(UapiKind::Ioctl, 31, 32, 3, 4, kUapiNoDeadline, ioctl), 0);
    DriverWait e;
    SuspendCtx c2{&e, &w};
    CHECK_EQ(gate.suspend(5, abortPoll, &c2, abortCall), 1u);
    CHECK_EQ(e.aborts, 0u);
    CHECK(!gate.aborted(ioctl));
    gate.leave(ioctl);

    // the mark belongs to the aborted entry only: the slot's next entry is not aborted
    gate.init();
    gate.setMode(UapiGateMode::Open);
    UapiTicket a;
    CHECK_EQ(gate.enter(UapiKind::Wait, 41, 42, 3, 4, 1000, a), 0);
    DriverWait f;
    f.missed = 100;
    SuspendCtx c3{&f, &w};
    CHECK_EQ(gate.suspend(3, abortPoll, &c3, abortCall), 1u);
    CHECK_EQ(f.aborts, 3u);
    CHECK(gate.aborted(a));
    const int32_t slot = a.slot;
    gate.leave(a);
    CHECK(!gate.waitInFlight(f.refs.back()));
    gate.setMode(UapiGateMode::Open);
    bool reused = false;
    for (unsigned i = 0; i < UapiGate::kSlots && !reused; ++i) {
        UapiTicket b;
        CHECK_EQ(gate.enter(UapiKind::Wait, 41, 42, 3, 4, 1000, b), 0);
        if (b.slot == slot) {
            reused = true;
            CHECK(!gate.aborted(b));
            CHECK(!gate.waitInFlight(f.refs.back()));  // a new generation of the slot
        }
        gate.leave(b);
    }
    CHECK(reused);
}

void gateOverflow() {
    gate.init();
    gate.setMode(UapiGateMode::Open);
    std::vector<UapiTicket> held(UapiGate::kSlots);
    std::set<int32_t> slots;
    for (unsigned i = 0; i < UapiGate::kSlots; ++i) {
        CHECK_EQ(gate.enter(UapiKind::Ioctl, 100 + i, i, 256 + int(i), 10, kUapiNoDeadline, held[i]), 0);
        slots.insert(held[i].slot);
    }
    CHECK_EQ(slots.size(), size_t(UapiGate::kSlots));
    UapiTicket extra;
    for (UapiKind k : {UapiKind::Open, UapiKind::Ioctl, UapiKind::Wait, UapiKind::Mmap})
        CHECK_EQ(gate.enter(k, 9, 9, 999, 10, kUapiNoDeadline, extra), kEAGAIN);
    // a close is never refused: admitted untracked, still in flight for quiet()
    UapiTicket close;
    CHECK_EQ(gate.enter(UapiKind::Close, 9, 9, 999, 10, kUapiNoDeadline, close), 0);
    CHECK_EQ(close.slot, -1);
    CHECK_EQ(gate.value(UapiCounter::Inflight), uint64_t(UapiGate::kSlots) + 1);
    // the untracked close is invisible to minorOfThread and oldest
    CHECK_EQ(gate.minorOfThread(9), -1);
    gate.leave(close);
    for (unsigned i = 0; i < UapiGate::kSlots; ++i) CHECK_EQ(gate.minorOfThread(100 + i), 256 + int(i));
    gate.leave(held[7]);
    CHECK_EQ(gate.enter(UapiKind::Ioctl, 9, 9, 999, 10, kUapiNoDeadline, extra), 0);
    CHECK_EQ(extra.slot, held[7].slot);
    gate.leave(extra);
    for (unsigned i = 0; i < UapiGate::kSlots; ++i)
        if (i != 7) gate.leave(held[i]);
    CHECK(gate.quiet());
}

void gateOldest() {
    gate.init();
    gate.setMode(UapiGateMode::Open);
    UapiOverdue od;
    CHECK(!gate.oldest(100000, od));
    CHECK(!od.any);
    UapiTicket a, b, c, d, e;
    CHECK_EQ(gate.enter(UapiKind::Ioctl, 1, 101, 256, 1000, kUapiNoDeadline, a), 0);   // overdue after 11000
    CHECK_EQ(gate.enter(UapiKind::Wait, 2, 102, 257, 1000, 3000, b), 0);               // overdue after 8000
    CHECK_EQ(gate.enter(UapiKind::Wait, 3, 103, 258, 1000, kUapiNoDeadline, c), 0);    // never
    CHECK_EQ(gate.enter(UapiKind::Close, 4, 104, 259, 2000, kUapiNoDeadline, d), 0);   // a close: never
    CHECK_EQ(gate.enter(UapiKind::Mmap, 5, 105, 260, 500, 99, e), 0);                  // deadline ignored: after 10500
    // exactly at the limits nothing is overdue
    CHECK(!gate.oldest(8000, od));
    // 8001: only the wait (deadline 3000 + grace 5000)
    CHECK(gate.oldest(8001, od));
    CHECK(od.kind == UapiKind::Wait && od.tid == 102 && od.deadlineMs == 3000 && od.startMs == 1000);
    // 10501: mmap excess 1, wait excess 2501: the wait is worse
    CHECK(gate.oldest(10501, od));
    CHECK_EQ(od.tid, 102u);
    // after the wait leaves, the mmap (started 500) is the worst
    gate.leave(b);
    CHECK(gate.oldest(10501, od));
    CHECK(od.kind == UapiKind::Mmap && od.tid == 105 && od.deadlineMs == kUapiNoDeadline);
    // 20000: ioctl excess 9000, mmap 9500 (the close, 18 s in flight, is not a candidate): mmap
    CHECK(gate.oldest(20000, od));
    CHECK_EQ(od.tid, 105u);
    gate.leave(e);
    CHECK(gate.oldest(20000, od));
    CHECK_EQ(od.tid, 101u);
    gate.leave(a);
    // only the close and the no-deadline wait are left: neither ever overruns; a clock that went backwards is no
    // overrun
    CHECK(!gate.oldest(20000, od));
    CHECK(!gate.oldest(UINT64_MAX / 2, od));
    gate.leave(d);
    gate.leave(c);
    UapiTicket f;
    CHECK_EQ(gate.enter(UapiKind::Ioctl, 6, 106, 256, 50000, kUapiNoDeadline, f), 0);
    CHECK(!gate.oldest(100, od));
    gate.leave(f);
    // a frozen gate still reports what is in flight (the quarantine already happened)
    CHECK_EQ(gate.enter(UapiKind::Ioctl, 7, 107, 256, 0, kUapiNoDeadline, f), 0);
    gate.setMode(UapiGateMode::Frozen);
    CHECK(gate.oldest(10001, od));
    gate.leave(f);
}

// One period of the window monitor as BigSurfXe::uapiMonitorTick runs it against the production gate: slow closes
// are counted, then the worst overrun decides. True means the monitor would quarantine the window.
bool monitorQuarantines(uint64_t nowMs, unsigned &slowCloses, UapiOverdue &od) {
    UapiSlowClose longest;
    slowCloses += gate.noteSlowCloses(nowMs, longest);
    return gate.oldest(nowMs, od);
}

// An application that takes longer than the bound to close its DRM file (the driver waits for its jobs still on the
// engines) while another client keeps submitting: the window stays open, and the close is recorded once.
void gateSlowCloseNotOverrun() {
    gate.init();
    gate.setMode(UapiGateMode::Open);
    unsigned slow = 0;
    UapiOverdue od;
    UapiSlowClose sc;
    UapiTicket close, io;
    CHECK_EQ(gate.enter(UapiKind::Close, 1, 5512, 300, 1000, kUapiNoDeadline, close), 0);
    // inside the bound: nothing to record
    CHECK(!monitorQuarantines(11000, slow, od));
    CHECK_EQ(slow, 0u);
    CHECK(!gate.longestSlowClose(11000, sc));
    // past it: recorded, not an overrun; another client's call is still admitted
    CHECK(!monitorQuarantines(11001, slow, od));
    CHECK_EQ(slow, 1u);
    CHECK(gate.mode() == UapiGateMode::Open);
    CHECK_EQ(gate.enter(UapiKind::Ioctl, 2, 77, 301, 11001, kUapiNoDeadline, io), 0);
    gate.leave(io);
    // every later period sees the same entry and does not count it again, however old it gets
    for (uint64_t now = 12001; now <= 600001; now += 1000) CHECK(!monitorQuarantines(now, slow, od));
    CHECK_EQ(slow, 1u);
    CHECK(gate.longestSlowClose(600001, sc));
    CHECK(sc.startMs == 1000 && sc.tid == 5512 && sc.minor == 300);
    // a second slow close is counted for itself; the readout names the one in flight longest
    UapiTicket close2;
    CHECK_EQ(gate.enter(UapiKind::Close, 3, 5600, 302, 600000, kUapiNoDeadline, close2), 0);
    CHECK(!monitorQuarantines(610001, slow, od));
    CHECK_EQ(slow, 2u);
    CHECK(gate.longestSlowClose(610001, sc));
    CHECK_EQ(sc.tid, 5512u);
    gate.leave(close);
    CHECK(gate.longestSlowClose(610001, sc));
    CHECK(sc.tid == 5600 && sc.minor == 302);
    // the readout's scan counts nothing: the monitor's next period finds no new one
    CHECK(!monitorQuarantines(611001, slow, od));
    CHECK_EQ(slow, 2u);
    gate.leave(close2);
    CHECK(!gate.longestSlowClose(700000, sc));
    // a slot that held a counted close and is taken again holds a new entry: more closes than the table has slots,
    // one at a time, are each counted
    for (int round = 0; round < 600; ++round) {
        UapiTicket again;
        const uint64_t start = 800000 + static_cast<uint64_t>(round) * 100000;
        CHECK_EQ(gate.enter(UapiKind::Close, 4, 5700, 303, start, kUapiNoDeadline, again), 0);
        CHECK(!monitorQuarantines(start + 10001, slow, od));
        CHECK_EQ(slow, 3u + static_cast<unsigned>(round));
        gate.leave(again);
    }
    CHECK(gate.quiet());
}

// The rule the close is exempt from still holds for every other kind, with a slow close in flight beside it: an
// ioctl, a map or an open stuck in the driver past the bound, or a wait past its deadline, is an overrun.
void gateOtherKindsStillOverrun() {
    const UapiKind kinds[] = {UapiKind::Ioctl, UapiKind::Mmap, UapiKind::Open, UapiKind::Wait};
    for (UapiKind k : kinds) {
        gate.init();
        gate.setMode(UapiGateMode::Open);
        unsigned slow = 0;
        UapiOverdue od;
        UapiTicket close, stuck;
        CHECK_EQ(gate.enter(UapiKind::Close, 1, 5512, 300, 0, kUapiNoDeadline, close), 0);
        // the wait's deadline is 5 s after its entry, so with the 5 s grace it overruns at the same instant
        CHECK_EQ(gate.enter(k, 2, 900, 301, 20000, 25000, stuck), 0);
        CHECK(!monitorQuarantines(30000, slow, od));
        CHECK_EQ(slow, 1u);  // the close, 30 s old
        CHECK(monitorQuarantines(30001, slow, od));
        CHECK(od.kind == k && od.tid == 900 && od.startMs == 20000);
        CHECK_EQ(slow, 1u);
        gate.leave(stuck);
        CHECK(!monitorQuarantines(30001, slow, od));
        gate.leave(close);
    }
}

// The close's phase time is filed by closing thread: the driver's phases report from code that does not know which
// open is closing, and the same code runs on threads that are not closing anything.
void closePhases() {
    static ClosePhases phases;  // zeroed storage is an empty table, as in the kernel
    uint64_t out[kClosePhases];
    const unsigned wait = static_cast<unsigned>(ClosePhase::InflightWait);
    const unsigned quiesce = static_cast<unsigned>(ClosePhase::UserptrQuiesce);
    const unsigned vm = static_cast<unsigned>(ClosePhase::VmClose);
    const unsigned gem = static_cast<unsigned>(ClosePhase::GemRelease);
    CHECK(!phases.timing(0x1000));
    CHECK(!phases.timing(0));
    const int a = phases.begin(0x1000);
    const int b = phases.begin(0x2000);
    CHECK(a >= 0 && b >= 0 && a != b);
    CHECK(phases.timing(0x1000) && phases.timing(0x2000) && !phases.timing(0x3000) && !phases.timing(0));
    // two closes at once keep their own sums; a userptr wait of several VMAs adds up
    phases.add(0x1000, wait, 5);
    phases.add(0x1000, quiesce, 700);
    phases.add(0x1000, quiesce, 300);
    phases.add(0x1000, vm, 1200);
    phases.add(0x2000, gem, 40);
    // a worker or an ioctl reaching the same code, and a phase number out of range, change nothing
    phases.add(0x3000, vm, 999);
    phases.add(0, vm, 999);
    phases.add(0x1000, kClosePhases, 999);
    phases.end(a, out);
    CHECK(out[wait] == 5 && out[quiesce] == 1000 && out[vm] == 1200 && out[gem] == 0);
    CHECK(!phases.timing(0x1000));
    phases.end(b, out);
    CHECK(out[wait] == 0 && out[quiesce] == 0 && out[vm] == 0 && out[gem] == 40);
    // a freed slot starts from zero for the next close
    const int c = phases.begin(0x2000);
    CHECK(c >= 0);
    phases.end(c, out);
    CHECK(out[gem] == 0);
    // more closes at once than slots: the extra one runs untimed and reads zero
    int held[ClosePhases::kSlots];
    for (unsigned i = 0; i < ClosePhases::kSlots; ++i) {
        held[i] = phases.begin(0x5000 + i);
        CHECK(held[i] >= 0);
    }
    CHECK_EQ(phases.begin(0x6000), -1);
    CHECK(!phases.timing(0x6000));
    phases.add(0x6000, vm, 7);
    out[vm] = 123;
    phases.end(-1, out);
    CHECK_EQ(out[vm], 0u);
    for (unsigned i = 0; i < ClosePhases::kSlots; ++i) phases.end(held[i], out);
    CHECK(phases.begin(0x6000) >= 0);
}

// The close log keeps the longest finished close with its split; the monitor's count of slow closes is separate, so
// a close that never returns still shows.
void closeLog() {
    CloseLog log{};
    CHECK(log.finished == 0 && log.slow == 0 && log.longest.totalNs == 0);
    CloseSample quick{};
    quick.totalNs = 2000000;
    quick.pid = 400;
    quick.tid = 4000;
    log.finish(quick);
    CHECK(log.finished == 1 && log.longest.pid == 400);
    CloseSample slow{};
    slow.totalNs = 10480000000ull;
    slow.phaseNs[static_cast<unsigned>(ClosePhase::VmClose)] = 10321000000ull;
    slow.phaseNs[static_cast<unsigned>(ClosePhase::UserptrQuiesce)] = 10200000000ull;
    slow.pid = 1027;
    slow.tid = 5512;
    log.finish(slow);
    log.finish(quick);  // a shorter close afterwards does not replace it
    CHECK_EQ(log.finished, 3u);
    CHECK(log.longest.totalNs == 10480000000ull && log.longest.pid == 1027 && log.longest.tid == 5512);
    CHECK_EQ(log.longest.phaseNs[static_cast<unsigned>(ClosePhase::VmClose)], 10321000000ull);
    CHECK_EQ(log.longest.phaseNs[static_cast<unsigned>(ClosePhase::UserptrQuiesce)], 10200000000ull);
    CHECK_EQ(log.slow, 0u);
}

void gateCounters() {
    gate.init();
    for (unsigned i = 0; i < kUapiCounterCount; ++i) {
        const UapiCounter c = static_cast<UapiCounter>(i);
        gate.count(c, 5);
        const bool owned = UapiGate::gateOwned(c) && c != UapiCounter::Inflight;
        CHECK_EQ(gate.value(c), owned ? 5u : 0u);
        gate.count(c, -2);
        CHECK_EQ(gate.value(c), owned ? 3u : 0u);
    }
    // gate-owned set (section 5.5): the transport's counters, not xe's
    const UapiCounter owned[] = {UapiCounter::OpensLive, UapiCounter::OpensTotal, UapiCounter::OpensRefused,
                                 UapiCounter::Inflight, UapiCounter::Ioctls, UapiCounter::IoctlRefused,
                                 UapiCounter::IoctlEtime, UapiCounter::IoctlRestart, UapiCounter::UmapsLive,
                                 UapiCounter::UmapBytesLive, UapiCounter::UmapsTotal, UapiCounter::UmapRefusedBar2,
                                 UapiCounter::UmapRefusedForeign, UapiCounter::IrqLeaks,
                                 UapiCounter::UmapRunsLive};
    unsigned n = 0;
    for (unsigned i = 0; i < kUapiCounterCount; ++i) n += UapiGate::gateOwned(static_cast<UapiCounter>(i));
    CHECK_EQ(n, unsigned(sizeof owned / sizeof owned[0]));
    for (UapiCounter c : owned) CHECK(UapiGate::gateOwned(c));
    UapiStats st;
    st.reset();
    st.set(UapiCounter::BoLive, 77);
    gate.fill(st);
    CHECK_EQ(st.get(UapiCounter::BoLive), 77u);  // left alone
    CHECK_EQ(st.get(UapiCounter::OpensLive), 3u);
    CHECK_EQ(st.get(UapiCounter::Inflight), 0u);
    // quiet: opens and maps count, refusals do not
    gate.init();
    CHECK(gate.quiet());
    gate.count(UapiCounter::OpensRefused);
    CHECK(gate.quiet());
    gate.count(UapiCounter::OpensLive);
    CHECK(!gate.quiet());
    gate.count(UapiCounter::OpensLive, -1);
    gate.count(UapiCounter::UmapsLive);
    CHECK(!gate.quiet());
    gate.count(UapiCounter::UmapsLive, -1);
    CHECK(gate.quiet());
    // refused-command log: first 8 distinct words, each once
    for (uint32_t w = 1; w <= 8; ++w) {
        CHECK_EQ(gate.noteRefused(0xc0106400u + w), w);
        CHECK_EQ(gate.noteRefused(0xc0106400u + w), 0u);
    }
    CHECK_EQ(gate.noteRefused(0xc0106409u), 0u);
    CHECK_EQ(gate.noteRefused(0), 0u);
}

void gateThreads() {
    gate.init();
    gate.setMode(UapiGateMode::Open);
    std::vector<std::thread> ts;
    for (int k = 0; k < 8; ++k)
        ts.emplace_back([k] {
            for (int i = 0; i < 2000; ++i) {
                UapiTicket t;
                if (gate.enter(UapiKind::Ioctl, 1000 + k, k, 256 + k, i, kUapiNoDeadline, t) == 0) gate.leave(t);
                UapiOverdue od;
                gate.oldest(1u << 20, od);
            }
        });
    for (auto &t : ts) t.join();
    CHECK_EQ(gate.value(UapiCounter::Inflight), 0u);
    CHECK(gate.quiet());
}

// ---- OpenTable -----------------------------------------------------------------------------------------------------

// A fake task: what the kernel's task_reference/task_deallocate would count.
struct FakeTask {
    int pid;
    int refs;
    bool exiting;
};

void tableBasics() {
    table.init();
    FakeTask a{812, 0, false}, b{812, 0, false};
    CHECK_EQ(table.insert(255, &a, 812, "x"), kEINVAL);
    CHECK_EQ(table.insert(65536, &a, 812, "x"), kEINVAL);
    CHECK_EQ(table.insert(256, nullptr, 812, "x"), kEINVAL);
    a.refs++;
    CHECK_EQ(table.insert(256, &a, 812, "bsxe-xe"), 0);
    CHECK_EQ(table.insert(256, &a, 812, "bsxe-xe"), kEEXIST);
    // pid reuse: another task with the same pid opens; records stay apart, identity is the task
    b.refs++;
    CHECK_EQ(table.insert(257, &b, 812, "other"), 0);
    CHECK(table.ownedBy(256, &a));
    CHECK(!table.ownedBy(256, &b));
    CHECK(table.ownedBy(257, &b));
    CHECK(!table.ownedBy(257, &a));
    CHECK_EQ(table.find(256)->pid, table.find(257)->pid);
    CHECK_EQ(table.countTask(&a), 1u);
    // same task reopened: a second record of its own
    a.refs++;
    CHECK_EQ(table.insert(258, &a, 812, "bsxe-xe"), 0);
    CHECK_EQ(table.countTask(&a), 2u);
    CHECK(table.find(258)->serial > table.find(256)->serial);
    CHECK_EQ(std::string(table.find(257)->name), std::string("other"));
    // the exiting task's record closes normally and hands its reference back
    a.exiting = true;
    uint32_t refs = 9;
    CHECK_EQ(table.beginClose(256, refs), 0);
    CHECK_EQ(refs, 0u);
    const void *held = nullptr;
    CHECK(table.remove(256, held));
    CHECK(held == &a);
    static_cast<FakeTask *>(const_cast<void *>(held))->refs--;
    CHECK_EQ(a.refs, 1);
    CHECK(!table.ownedBy(256, &a));
    CHECK(!table.remove(256, held));
    CHECK(held == nullptr);
    // refcount vs close
    CHECK_EQ(table.acquire(257), 0);
    CHECK_EQ(table.acquire(257), 0);
    CHECK_EQ(table.refs(257), 2u);
    CHECK_EQ(table.beginClose(257, refs), 0);
    CHECK_EQ(refs, 2u);
    CHECK_EQ(table.acquire(257), kEBADF);  // closing: no new entry
    CHECK_EQ(table.release(257), 1u);
    CHECK_EQ(table.release(257), 0u);
    CHECK_EQ(table.release(257), 0u);  // never below 0
    CHECK(table.remove(257, held));
    CHECK(held == &b);
    CHECK_EQ(table.acquire(257), kEBADF);
    CHECK_EQ(table.beginClose(257, refs), kEBADF);
    // maps through a record
    CHECK(table.noteMap(258, 1, 65536));
    CHECK(table.noteMap(258, 1, 4096));
    CHECK_EQ(table.find(258)->maps, 2u);
    CHECK_EQ(table.find(258)->mapBytes, 69632u);
    CHECK(table.noteMap(258, -1, -65536));
    CHECK_EQ(table.find(258)->mapBytes, 4096u);
    CHECK(!table.noteMap(300, 1, 1));
    CHECK(table.remove(258, held));
    CHECK_EQ(table.live(), 0u);
}

void tableFull() {
    table.init();
    static FakeTask t{1, 0, false};
    // a probe chain: minors with the same home slot (minor % 1024); removing the middle keeps the last findable
    for (int k = 0; k < 5; ++k) CHECK_EQ(table.insert(256 + 1024 * k, &t, 1, ""), 0);
    const void *h0;
    CHECK(table.remove(256 + 1024 * 2, h0));
    CHECK(table.find(256 + 1024 * 4) != nullptr);
    CHECK(table.find(256 + 1024 * 2) == nullptr);
    CHECK_EQ(table.insert(256 + 1024 * 2, &t, 1, ""), 0);
    CHECK(table.remove(256 + 1024 * 4, h0));
    CHECK(table.remove(256 + 1024 * 3, h0));
    CHECK(table.find(256 + 1024 * 2) != nullptr);
    table.init();
    // fill the table (distinct minors)
    for (int i = 0; i < int(OpenTable::kSlots); ++i) CHECK_EQ(table.insert(256 + i * 61, &t, 1, ""), 0);
    CHECK_EQ(table.live(), OpenTable::kSlots);
    CHECK_EQ(table.insert(65535, &t, 1, ""), kENFILE);
    // remove one, the slot is reusable, and every other record is still found
    const OpenRecord *first = nullptr;
    for (int m = 256; m < 65536 && !first; ++m) first = table.find(m);
    CHECK(first != nullptr);
    const int32_t gone = first->minor;
    const void *held;
    CHECK(table.remove(gone, held));
    CHECK_EQ(table.insert(65535, &t, 1, ""), 0);
    CHECK_EQ(table.insert(65534, &t, 1, ""), kENFILE);
    unsigned found = 0;
    for (int m = 256; m < 65536; ++m) found += table.find(m) != nullptr;
    CHECK_EQ(found, OpenTable::kSlots);
}

// Section 8.2 generated: 10^4 seeded sequences of open/close/reopen with pid and task reuse, against a model map.
void tableProperty() {
    std::mt19937 rng(0xB5E2);
    FakeTask tasks[6];
    for (int s = 0; s < 10000; ++s) {
        table.init();
        for (int i = 0; i < 6; ++i) tasks[i] = FakeTask{800 + i % 3, 0, false};  // pids 800..802, reused by 2 tasks
        std::map<int32_t, FakeTask *> model;
        std::map<int32_t, uint32_t> refs;
        const int ops = 40;
        for (int k = 0; k < ops; ++k) {
            const int32_t minor = 256 + int32_t(rng() % 12);
            FakeTask *task = &tasks[rng() % 6];
            switch (rng() % 5) {
            case 0:
            case 1: {  // open
                const int rc = table.insert(minor, task, task->pid, "p");
                if (model.count(minor)) {
                    CHECK_EQ(rc, kEEXIST);
                } else {
                    CHECK_EQ(rc, 0);
                    task->refs++;
                    model[minor] = task;
                    refs[minor] = 0;
                }
                break;
            }
            case 2: {  // an entry in flight
                const int rc = table.acquire(minor);
                CHECK_EQ(rc, model.count(minor) ? 0 : kEBADF);
                if (!rc) refs[minor]++;
                break;
            }
            case 3:  // it ends
                if (model.count(minor) && refs[minor]) {
                    CHECK_EQ(table.release(minor), --refs[minor]);
                }
                break;
            default: {  // close: drain, remove, drop the task reference
                uint32_t r = 0;
                const int rc = table.beginClose(minor, r);
                CHECK_EQ(rc, model.count(minor) ? 0 : kEBADF);
                if (rc) break;
                CHECK_EQ(r, refs[minor]);
                while (refs[minor]) {
                    CHECK_EQ(table.acquire(minor), kEBADF);
                    table.release(minor);
                    refs[minor]--;
                }
                const void *held = nullptr;
                CHECK(table.remove(minor, held));
                CHECK(held == model[minor]);
                model[minor]->refs--;
                model.erase(minor);
                break;
            }
            }
            // ownership is by task: a task sharing the pid never owns another task's record
            for (auto &kv : model) {
                if (!table.ownedBy(kv.first, kv.second)) CHECK(false);
                for (FakeTask &other : tasks)
                    if (&other != kv.second && other.pid == kv.second->pid && table.ownedBy(kv.first, &other))
                        CHECK(false);
            }
        }
        CHECK_EQ(table.live(), unsigned(model.size()));
        int held = 0;
        for (FakeTask &t : tasks) held += t.refs;
        CHECK_EQ(held, int(model.size()));
    }
}

// ---- UapiFilter --------------------------------------------------------------------------------------------------

struct Expect {
    const char *name;
    uint32_t cmd;
    int err;     // non-root caller
    UapiKind kind;
    UapiRule rule;
};

std::vector<Expect> expected(const bsxe_uapi_commands &c) {
    // section 5.2.3, by rule
    return {
        {"VERSION", c.version, 0, UapiKind::Ioctl, UapiRule::Basic},
        {"GET_CAP", c.getCap, 0, UapiKind::Ioctl, UapiRule::Basic},
        {"SET_CLIENT_CAP", c.setClientCap, 0, UapiKind::Ioctl, UapiRule::Basic},
        {"GEM_CLOSE", c.gemClose, 0, UapiKind::Ioctl, UapiRule::Basic},
        {"GET_PCIINFO", c.getPciinfo, 0, UapiKind::Ioctl, UapiRule::Basic},
        {"SYNCOBJ_CREATE", c.syncobjCreate, 0, UapiKind::Ioctl, UapiRule::Syncobj},
        {"SYNCOBJ_DESTROY", c.syncobjDestroy, 0, UapiKind::Ioctl, UapiRule::Syncobj},
        {"SYNCOBJ_RESET", c.syncobjReset, 0, UapiKind::Ioctl, UapiRule::Syncobj},
        {"SYNCOBJ_SIGNAL", c.syncobjSignal, 0, UapiKind::Ioctl, UapiRule::Syncobj},
        {"SYNCOBJ_QUERY", c.syncobjQuery, 0, UapiKind::Ioctl, UapiRule::Syncobj},
        {"SYNCOBJ_TRANSFER", c.syncobjTransfer, 0, UapiKind::Ioctl, UapiRule::Syncobj},
        {"SYNCOBJ_TIMELINE_SIGNAL", c.syncobjTimelineSignal, 0, UapiKind::Ioctl, UapiRule::Syncobj},
        {"SYNCOBJ_WAIT", c.syncobjWait, 0, UapiKind::Wait, UapiRule::Wait},
        {"SYNCOBJ_TIMELINE_WAIT", c.syncobjTimelineWait, 0, UapiKind::Wait, UapiRule::Wait},
        {"XE_WAIT_USER_FENCE", c.xeWaitUserFence, 0, UapiKind::Wait, UapiRule::Wait},
        {"PRIME_HANDLE_TO_FD", c.primeHandleToFd, kEOPNOTSUPP, UapiKind::Ioctl, UapiRule::FdTransfer},
        {"PRIME_FD_TO_HANDLE", c.primeFdToHandle, kEOPNOTSUPP, UapiKind::Ioctl, UapiRule::FdTransfer},
        {"SYNCOBJ_HANDLE_TO_FD", c.syncobjHandleToFd, kEOPNOTSUPP, UapiKind::Ioctl, UapiRule::FdTransfer},
        {"SYNCOBJ_FD_TO_HANDLE", c.syncobjFdToHandle, kEOPNOTSUPP, UapiKind::Ioctl, UapiRule::FdTransfer},
        {"SYNCOBJ_EVENTFD", c.syncobjEventfd, kEOPNOTSUPP, UapiKind::Ioctl, UapiRule::FdTransfer},
        {"XE_DEVICE_QUERY", c.xeDeviceQuery, 0, UapiKind::Ioctl, UapiRule::Xe},
        {"XE_GEM_CREATE", c.xeGemCreate, 0, UapiKind::Ioctl, UapiRule::Xe},
        {"XE_GEM_MMAP_OFFSET", c.xeGemMmapOffset, 0, UapiKind::Ioctl, UapiRule::Xe},
        {"XE_VM_CREATE", c.xeVmCreate, 0, UapiKind::Ioctl, UapiRule::Xe},
        {"XE_VM_DESTROY", c.xeVmDestroy, 0, UapiKind::Ioctl, UapiRule::Xe},
        {"XE_VM_BIND", c.xeVmBind, 0, UapiKind::Ioctl, UapiRule::Xe},
        {"XE_EXEC_QUEUE_CREATE", c.xeExecQueueCreate, 0, UapiKind::Ioctl, UapiRule::Xe},
        {"XE_EXEC_QUEUE_DESTROY", c.xeExecQueueDestroy, 0, UapiKind::Ioctl, UapiRule::Xe},
        {"XE_EXEC_QUEUE_GET_PROPERTY", c.xeExecQueueGetProperty, 0, UapiKind::Ioctl, UapiRule::Xe},
        {"XE_EXEC", c.xeExec, 0, UapiKind::Ioctl, UapiRule::Xe},
        {"XE_OBSERVATION", c.xeObservation, kEACCES, UapiKind::Ioctl, UapiRule::Observation},
        {"NMX_MMAP", c.nmxMmap, 0, UapiKind::Mmap, UapiRule::Mmap},
        {"NMX_MUNMAP", c.nmxMunmap, 0, UapiKind::Mmap, UapiRule::Mmap},
        // A-T1-1: the 4168-byte SYSFS argument hits rule 1 before rule 9
        {"NMX_SYSFS_GET", c.nmxSysfsGet, kENOTTY, UapiKind::Ioctl, UapiRule::Size},
        {"NMX_SYSFS_PUT", c.nmxSysfsPut, kENOTTY, UapiKind::Ioctl, UapiRule::Size},
        {"NMX_DEBUG_DUMP", c.nmxDebugDump, kEPERM, UapiKind::Ioctl, UapiRule::DebugDump},
        {"BSXE_SURFACE_WRITE_FENCE", c.bsxeSurfaceWriteFence, 0, UapiKind::Ioctl, UapiRule::Syncobj},
        {"BSXE_TDR_CRUMB", c.bsxeTdrCrumb, 0, UapiKind::Ioctl, UapiRule::Basic},
        {"BSXE_BOOT_ARGS", c.bsxeBootArgs, 0, UapiKind::Ioctl, UapiRule::Basic},
    };
}

// The node's boot-args answer (bsxe_boot_args_answer, what bsxe_boot_args_query returns before counting): a caller's
// size bounds every byte written, a buffer one byte short of the string and its NUL is refused untouched, and a size
// past the struct is refused before any copy.
void bootArgsAnswer() {
    const char kArgs[] = "-v bigsurf-metal-opt=0xffff bigsurf-gpu-power=2";
    const uint32_t need = uint32_t(sizeof kArgs);  // with the NUL
    bsxe_boot_args a;
    std::memset(&a, 0x5a, sizeof a);
    a.size = need;
    CHECK_EQ(bsxe_boot_args_answer(kArgs, &a), 0);
    CHECK_EQ(a.length, need - 1);
    CHECK(std::strcmp(a.args, kArgs) == 0);
    for (uint32_t i = need; i < BSXE_BOOT_ARGS_MAX; ++i) CHECK_EQ(uint8_t(a.args[i]), 0x5au);

    std::memset(&a, 0x5a, sizeof a);
    a.size = need - 1;  // no room for the NUL
    CHECK_EQ(bsxe_boot_args_answer(kArgs, &a), 28);
    CHECK_EQ(a.length, 0x5a5a5a5au);
    for (uint32_t i = 0; i < BSXE_BOOT_ARGS_MAX; ++i) CHECK_EQ(uint8_t(a.args[i]), 0x5au);

    for (uint32_t bad : {0u, BSXE_BOOT_ARGS_MAX + 1, 0xffffffffu}) {
        std::memset(&a, 0x5a, sizeof a);
        a.size = bad;
        CHECK_EQ(bsxe_boot_args_answer(kArgs, &a), 22);
        CHECK_EQ(uint8_t(a.args[0]), 0x5au);
    }

    // An empty boot line is a string of length 0, not a refusal.
    std::memset(&a, 0x5a, sizeof a);
    a.size = 1;
    CHECK_EQ(bsxe_boot_args_answer("", &a), 0);
    CHECK_EQ(a.length, 0u);
    CHECK_EQ(a.args[0], '\0');
    CHECK_EQ(uint8_t(a.args[1]), 0x5au);

    // A source with no NUL in its BSXE_BOOT_ARGS_MAX bytes is read only that far and cut to fit with its NUL.
    static char full[BSXE_BOOT_ARGS_MAX + 16];
    std::memset(full, 'x', sizeof full);
    std::memset(&a, 0x5a, sizeof a);
    a.size = BSXE_BOOT_ARGS_MAX;
    CHECK_EQ(bsxe_boot_args_answer(full, &a), 0);
    CHECK_EQ(a.length, BSXE_BOOT_ARGS_MAX - 1);
    CHECK_EQ(a.args[BSXE_BOOT_ARGS_MAX - 1], '\0');
}

void filterRows() {
    const bsxe_uapi_commands c = hostCommands();
    UapiFilter f;
    CHECK(f.init(c));
    const auto rows = expected(c);
    CHECK_EQ(rows.size(), size_t(39));
    std::set<uint32_t> words;
    for (const Expect &e : rows) {
        CHECK(e.cmd != 0);
        words.insert(e.cmd);
        const UapiDecision d = f.classify(e.cmd, false);
        if (d.err != e.err || d.kind != e.kind || d.rule != e.rule) std::fprintf(stderr, "row %s\n", e.name);
        CHECK_EQ(d.err, e.err);
        CHECK(d.kind == e.kind);
        CHECK(d.rule == e.rule);
        CHECK_EQ(d.logRefusal, e.rule == UapiRule::Size);
        CHECK_EQ(f.isWait(e.cmd), e.kind == UapiKind::Wait);
        // root changes only DEBUG_DUMP
        const UapiDecision r = f.classify(e.cmd, true);
        CHECK_EQ(r.err, e.rule == UapiRule::DebugDump ? 0 : e.err);
        // generated size variants (drm_ioctl.c's in_size/out_size rule): a row drm_ioctl dispatches decides a
        // shorter, equal or longer user struct as itself, up to 4096 bytes; the port's own rows (GET_PCIINFO, the
        // 'N' group) and anything past 4096 stay rule 1
        const bool drmSized = uapiIocGroup(e.cmd) == 'd' && e.cmd != c.getPciinfo;
        const uint32_t len = uapiIocLen(e.cmd);
        for (uint32_t ulen : {0u, len / 2, len - 8, len, len + 8, 4096u, 4104u}) {
            if (ulen > len + 8 && ulen != 4096u && ulen != 4104u) continue;
            const uint32_t w = (e.cmd & ~(0x1fffu << 16)) | ((ulen & 0x1fff) << 16);
            const UapiDecision s = f.classify(w, true);
            const bool admitted = ulen <= kUapiArgMax && (ulen == len || drmSized);
            if (admitted) {
                CHECK_EQ(s.err, r.err);
                CHECK(s.kind == e.kind);
                CHECK(s.rule == e.rule);
                CHECK_EQ(f.isWait(w), e.kind == UapiKind::Wait);
            } else {
                CHECK_EQ(s.err, kENOTTY);
                CHECK(s.rule == UapiRule::Size);
                CHECK(s.logRefusal);
                CHECK(!f.isWait(w));
            }
        }
        // direction flipped is never admitted (rule 1)
        for (uint32_t dir : {0x20000000u, 0x40000000u, 0x80000000u, 0xc0000000u}) {
            const uint32_t flipped = (e.cmd & ~0xe0000000u) | dir;
            if (flipped == e.cmd) continue;
            const UapiDecision x = f.classify(flipped, true);
            CHECK_EQ(x.err, kENOTTY);
            CHECK(x.rule == UapiRule::Size);
        }
    }
    CHECK_EQ(words.size(), rows.size());
    // the 'N' words are NullMoth's numbering (OD5): group 'N', numbers 0x40..0x44
    CHECK_EQ(uapiIocGroup(c.nmxMmap), uint32_t('N'));
    CHECK_EQ(uapiIocNumber(c.nmxMmap), 0x40u);
    CHECK_EQ(uapiIocNumber(c.nmxMunmap), 0x41u);
    CHECK_EQ(uapiIocNumber(c.nmxSysfsGet), 0x42u);
    CHECK_EQ(uapiIocNumber(c.nmxSysfsPut), 0x43u);
    CHECK_EQ(uapiIocNumber(c.nmxDebugDump), 0x44u);
    CHECK_EQ(uapiIocLen(c.nmxSysfsGet), 4168u);
    // D4a (#100): 0x45/0x46 reserved for fence transfer, 0x47 probed as unknown by xetool
    CHECK_EQ(uapiIocGroup(c.bsxeSurfaceWriteFence), uint32_t('N'));
    CHECK_EQ(uapiIocNumber(c.bsxeSurfaceWriteFence), 0x48u);
    CHECK_EQ(uapiIocLen(c.bsxeSurfaceWriteFence), 16u);
    CHECK_EQ(c.bsxeSurfaceWriteFence & 0xe0000000u, 0x80000000u);
    // #731: the job-timeout breadcrumb, the next number
    CHECK_EQ(uapiIocGroup(c.bsxeTdrCrumb), uint32_t('N'));
    CHECK_EQ(uapiIocNumber(c.bsxeTdrCrumb), 0x49u);
    CHECK_EQ(uapiIocLen(c.bsxeTdrCrumb), 16u);
    CHECK_EQ(c.bsxeTdrCrumb & 0xe0000000u, 0x80000000u);
    // the boot-args copy: 0x4a is the kernel-only CLIENT_BUSY, so 0x4b; size in, string out (IOC_INOUT)
    CHECK_EQ(uapiIocGroup(c.bsxeBootArgs), uint32_t('N'));
    CHECK_EQ(uapiIocNumber(c.bsxeBootArgs), 0x4bu);
    CHECK_EQ(uapiIocLen(c.bsxeBootArgs), 8u + BSXE_BOOT_ARGS_MAX);
    CHECK_EQ(c.bsxeBootArgs & 0xe0000000u, 0xc0000000u);
    // BSD encoding: IOC_INOUT for DRM_IOWR, IOC_IN for DRM_IOW (Linux _IOW), IOC_VOID for _IO
    CHECK_EQ(c.version & 0xe0000000u, 0xc0000000u);
    CHECK_EQ(c.gemClose & 0xe0000000u, 0x80000000u);
    CHECK_EQ(c.getPciinfo & 0xe0000000u, 0x40000000u);
    CHECK_EQ(c.nmxDebugDump & 0xe0000000u, 0x20000000u);
    CHECK_EQ(uapiIocGroup(c.version), uint32_t('d'));

    // every group/number of the two groups not in the table, in all four directions and three sizes: ENOTTY
    unsigned unknown = 0;
    for (uint32_t group : {uint32_t('d'), uint32_t('N')}) {
        for (uint32_t nr = 0; nr < 256; ++nr) {
            bool known = false;
            for (const Expect &e : rows) known |= uapiIocGroup(e.cmd) == group && uapiIocNumber(e.cmd) == nr;
            if (known) continue;
            for (uint32_t dir : {0x20000000u, 0x40000000u, 0x80000000u, 0xc0000000u})
                for (uint32_t len : {0u, 16u, 4096u}) {
                    const uint32_t w = dir | (len << 16) | (group << 8) | nr;
                    const UapiDecision d = f.classify(w, true);
                    CHECK_EQ(d.err, kENOTTY);
                    CHECK(d.rule == UapiRule::Unknown);
                    CHECK(d.logRefusal);
                    ++unknown;
                }
        }
    }
    CHECK(unknown > 4000);
    // oversized (4104 > 4096) on a known number, T1's `refusals` word
    const uint32_t oversized = (c.xeDeviceQuery & ~(0x1fffu << 16)) | (4104u << 16);
    CHECK_EQ(f.classify(oversized, true).err, kENOTTY);
    CHECK(f.classify(oversized, true).rule == UapiRule::Size);
    // another group altogether
    CHECK_EQ(f.classify(0x40087400u /* _IOR('t', 0, 8) */, true).err, kENOTTY);
}

void filterInit() {
    bsxe_uapi_commands c = hostCommands();
    UapiFilter f;
    CHECK(f.init(c));
    bsxe_uapi_commands bad = c;
    bad.xeExec = 0;
    CHECK(!f.init(bad));
    CHECK(!f.ready());
    CHECK_EQ(f.classify(c.version, true).err, kENOTTY);  // unusable table refuses everything
    CHECK(f.classify(c.version, true).logRefusal);
    bad = c;
    bad.xeExec = c.xeVmBind;  // duplicate word
    CHECK(!f.init(bad));
    bad = c;
    bad.xeExec = (c.xeVmBind & ~0xe0000000u) | 0x40000000u;  // same number, other direction
    CHECK(!f.init(bad));
    bad = c;
    bad.ufenceAbstimeFlag = 0;
    CHECK(!f.init(bad));
    CHECK(f.init(c));
}

// struct images written by offset (the layout is the header's; T-UAPI-ABI checks kernel == userland)
template <size_t N> struct Arg {
    uint8_t b[N];
    Arg() { std::memset(b, 0, N); }
    template <class T> void put(uint32_t off, T v) { std::memcpy(b + off, &v, sizeof v); }
};

void filterDeadlines() {
    const bsxe_uapi_commands c = hostCommands();
    UapiFilter f;
    CHECK(f.init(c));
    const uint64_t now = 7000000000ull;  // 7 s on the boot clock
    // SYNCOBJ_WAIT: absolute
    Arg<40> sw;
    sw.put<int64_t>(c.syncobjWaitTimeoutOff, 9000000000ll);
    CHECK_EQ(f.waitDeadlineMs(c.syncobjWait, sw.b, 40, now), 9000u);
    sw.put<int64_t>(c.syncobjWaitTimeoutOff, INT64_MAX);
    CHECK_EQ(f.waitDeadlineMs(c.syncobjWait, sw.b, 40, now), kUapiNoDeadline);
    // #677: a poll (deadline not after entry: negative, 0, already passed) gets entry + 5 s, so it overruns 10 s
    // after entry as a non-wait entry does
    const uint64_t poll = 7000u + 5000u;
    sw.put<int64_t>(c.syncobjWaitTimeoutOff, -5);
    CHECK_EQ(f.waitDeadlineMs(c.syncobjWait, sw.b, 40, now), poll);
    sw.put<int64_t>(c.syncobjWaitTimeoutOff, 0);
    CHECK_EQ(f.waitDeadlineMs(c.syncobjWait, sw.b, 40, now), poll);
    sw.put<int64_t>(c.syncobjWaitTimeoutOff, 7000000000ll);  // exactly now
    CHECK_EQ(f.waitDeadlineMs(c.syncobjWait, sw.b, 40, now), poll);
    // a shorter argument reads as the driver sees it, zero-extended (drm_ioctl): a cut timeout keeps its low bytes,
    // a missing one is 0, already expired
    sw.put<int64_t>(c.syncobjWaitTimeoutOff, 0x100000000ll + 3000000000ll);
    CHECK_EQ(f.waitDeadlineMs(c.syncobjWait, sw.b, c.syncobjWaitTimeoutOff + 4, now), poll);   // 3 s: passed
    CHECK_EQ(f.waitDeadlineMs(c.syncobjWait, sw.b, c.syncobjWaitTimeoutOff, now), poll);
    // the Linux 6.4 SYNCOBJ_WAIT (32 bytes, no deadline_nsec) decides as the 6.14 row (40 bytes)
    const uint32_t wait32 = (c.syncobjWait & ~(0x1fffu << 16)) | (32u << 16);
    CHECK_EQ(uapiIocLen(c.syncobjWait), 40u);
    CHECK_EQ(f.waitDeadlineMs(wait32, sw.b, 32, now), 7294u);
    CHECK_EQ(f.waitDeadlineMs(c.syncobjWait, nullptr, 40, now), kUapiNoDeadline);
    // SYNCOBJ_TIMELINE_WAIT: absolute
    Arg<48> tw;
    tw.put<int64_t>(c.syncobjTimelineWaitTimeoutOff, 12345678912ll);
    CHECK_EQ(f.waitDeadlineMs(c.syncobjTimelineWait, tw.b, 48, now), 12345u);
    tw.put<int64_t>(c.syncobjTimelineWaitTimeoutOff, 0);
    CHECK_EQ(f.waitDeadlineMs(c.syncobjTimelineWait, tw.b, 48, now), poll);
    // XE_WAIT_USER_FENCE: relative unless ABSTIME; negative or INT64_MAX: none
    Arg<72> uf;
    uf.put<int64_t>(c.ufenceTimeoutOff, 100000000ll);  // 100 ms
    CHECK_EQ(f.waitDeadlineMs(c.xeWaitUserFence, uf.b, 72, now), 7100u);
    uf.put<uint16_t>(c.ufenceFlagsOff, uint16_t(c.ufenceAbstimeFlag));
    CHECK_EQ(f.waitDeadlineMs(c.xeWaitUserFence, uf.b, 72, now), poll);   // ABSTIME 100 ms: passed
    uf.put<int64_t>(c.ufenceTimeoutOff, 0);
    CHECK_EQ(f.waitDeadlineMs(c.xeWaitUserFence, uf.b, 72, now), poll);
    uf.put<int64_t>(c.ufenceTimeoutOff, 8000000000ll);
    CHECK_EQ(f.waitDeadlineMs(c.xeWaitUserFence, uf.b, 72, now), 8000u);
    uf.put<uint16_t>(c.ufenceFlagsOff, 0);
    uf.put<int64_t>(c.ufenceTimeoutOff, 0);   // relative 0: a poll
    CHECK_EQ(f.waitDeadlineMs(c.xeWaitUserFence, uf.b, 72, now), poll);
    uf.put<uint16_t>(c.ufenceFlagsOff, uint16_t(c.ufenceAbstimeFlag));
    uf.put<int64_t>(c.ufenceTimeoutOff, 100000000ll);
    uf.put<int64_t>(c.ufenceTimeoutOff, -1);
    CHECK_EQ(f.waitDeadlineMs(c.xeWaitUserFence, uf.b, 72, now), kUapiNoDeadline);
    uf.put<uint16_t>(c.ufenceFlagsOff, 0);
    CHECK_EQ(f.waitDeadlineMs(c.xeWaitUserFence, uf.b, 72, now), kUapiNoDeadline);
    uf.put<int64_t>(c.ufenceTimeoutOff, INT64_MAX);
    CHECK_EQ(f.waitDeadlineMs(c.xeWaitUserFence, uf.b, 72, now), kUapiNoDeadline);
    uf.put<int64_t>(c.ufenceTimeoutOff, INT64_MAX - 1);  // relative overflow: none
    CHECK_EQ(f.waitDeadlineMs(c.xeWaitUserFence, uf.b, 72, UINT64_MAX - 10), kUapiNoDeadline);
    // non-wait commands have none
    CHECK_EQ(f.waitDeadlineMs(c.xeExec, uf.b, 72, now), kUapiNoDeadline);
    // GEM_MMAP_OFFSET flags must be 0 (rule 6)
    Arg<40> mo;
    CHECK_EQ(f.checkArgs(c.xeGemMmapOffset, mo.b, 40), 0);
    mo.put<uint32_t>(c.gemMmapOffsetFlagsOff, 1);
    CHECK_EQ(f.checkArgs(c.xeGemMmapOffset, mo.b, 40), kEINVAL);
    CHECK_EQ(f.checkArgs(c.xeGemMmapOffset, mo.b, c.gemMmapOffsetFlagsOff), 0);  // flags past the end: zero
    CHECK_EQ(f.checkArgs(c.xeGemMmapOffset, nullptr, 40), kEINVAL);
    // a size variant of GEM_MMAP_OFFSET is checked as the row
    const uint32_t mo48 = (c.xeGemMmapOffset & ~(0x1fffu << 16)) | (48u << 16);
    CHECK_EQ(f.checkArgs(mo48, mo.b, 40), kEINVAL);
    CHECK_EQ(f.checkArgs(mo48, mo.b, c.gemMmapOffsetFlagsOff), 0);
    CHECK_EQ(f.checkArgs(c.xeExec, mo.b, 40), 0);
}

// The wait list equals nmx_is_wait_ioctl's (override/src/nmx_linux_cdev.c), minus i915's GEM_WAIT, which D2's
// filter refuses as unknown (rule 11).
// #677 runZ3: the monitor's verdict on what the filter gives the gate (production UapiFilter, UapiGate, uapiEntryOverdue)
void filterPollNotOverrun() {
    const bsxe_uapi_commands c = hostCommands();
    UapiFilter f;
    CHECK(f.init(c));
    UapiGate gate;
    gate.init();
    gate.setMode(UapiGateMode::Open);
    UapiOverdue od{};
    const uint64_t t0 = 510000;  // 510 s of uptime, as runZ3's poll
    Arg<40> sw;
    sw.put<int64_t>(c.syncobjWaitTimeoutOff, 0);   // Mesa's poll: timeout 0
    UapiTicket poll;
    CHECK_EQ(gate.enter(UapiKind::Wait, 1, 14878, 0, t0, f.waitDeadlineMs(c.syncobjWait, sw.b, 40, t0 * 1000000ull), poll), 0);
    CHECK(!gate.oldest(t0, od));          // a monitor tick during the poll
    CHECK(!gate.oldest(t0 + 1000, od));
    CHECK(!gate.oldest(t0 + 10000, od));
    CHECK(gate.oldest(t0 + 10001, od) && od.kind == UapiKind::Wait);  // a poll stuck past 10 s still is one
    gate.leave(poll);
    // a real deadline 2 s ahead: in flight 5 s past it is an overrun, before that not
    sw.put<int64_t>(c.syncobjWaitTimeoutOff, int64_t(t0 + 2000) * 1000000ll);
    UapiTicket w;
    CHECK_EQ(gate.enter(UapiKind::Wait, 2, 2, 0, t0, f.waitDeadlineMs(c.syncobjWait, sw.b, 40, t0 * 1000000ull), w), 0);
    CHECK(!gate.oldest(t0 + 7000, od));
    CHECK(gate.oldest(t0 + 7001, od) && od.deadlineMs == t0 + 2000);
    gate.leave(w);
    // a non-wait entry stuck 10 s
    UapiTicket io;
    CHECK_EQ(gate.enter(UapiKind::Ioctl, 3, 3, 0, t0, kUapiNoDeadline, io), 0);
    CHECK(!gate.oldest(t0 + 10000, od));
    CHECK(gate.oldest(t0 + 10001, od) && od.kind == UapiKind::Ioctl);
    gate.leave(io);
}

void filterWaitListMatchesShim() {
    const char *dir = std::getenv("BSXE_TESTS_DIR");
    const std::string path = std::string(dir ? dir : "kexts/BigSurfXe/tests") + "/../shim/nullmoth/override/src/nmx_linux_cdev.c";
    std::ifstream in(path);
    CHECK(in.good());
    std::stringstream ss;
    ss << in.rdbuf();
    const std::string text = ss.str();
    const size_t at = text.find("static bool nmx_is_wait_ioctl(unsigned long cmd)");
    CHECK(at != std::string::npos);
    const std::string body = text.substr(at, text.find("\n}\n", at) - at);
    CHECK(body.find("!= 'd'") != std::string::npos);
    std::set<uint32_t> shim;
    std::set<std::string> labels;
    for (size_t p = body.find("case "); p != std::string::npos; p = body.find("case ", p + 1)) {
        const size_t colon = body.find(':', p);
        const std::string expr = body.substr(p + 5, colon - p - 5);
        uint32_t v = 0;
        std::stringstream parts(expr);
        std::string tok;
        while (parts >> tok)
            if (tok != "+") v += uint32_t(std::stoul(tok, nullptr, 16));
        shim.insert(v);
        const size_t c0 = body.find("/* ", colon), c1 = body.find(" */", colon);
        labels.insert(body.substr(c0 + 3, c1 - c0 - 3));
    }
    CHECK_EQ(shim.size(), size_t(4));
    CHECK(labels.count("DRM_IOCTL_I915_GEM_WAIT") == 1);
    const bsxe_uapi_commands c = hostCommands();
    UapiFilter f;
    CHECK(f.init(c));
    std::set<uint32_t> ours;
    for (const Expect &e : expected(c))
        if (f.isWait(e.cmd)) {
            CHECK_EQ(uapiIocGroup(e.cmd), uint32_t('d'));
            ours.insert(uapiIocNumber(e.cmd));
        }
    CHECK_EQ(ours.size(), size_t(3));
    for (uint32_t n : ours) CHECK(shim.count(n) == 1);
    const uint32_t i915GemWait = 0x40 + 0x2c;
    CHECK(shim.count(i915GemWait) == 1 && ours.count(i915GemWait) == 0);
    CHECK_EQ(f.classify(0xc0106400u | i915GemWait, true).err, kENOTTY);
}

// ---- result mapping and page guard -------------------------------------------------------------------------------

void resultMapping() {
    UapiResult r = uapiMapResult(true, kETIMEDOUT);
    CHECK(r.err == kETIME && r.etime && !r.restart);
    r = uapiMapResult(true, kETIME);  // the shim translated already
    CHECK(r.err == kETIME && r.etime);
    r = uapiMapResult(false, kETIMEDOUT);  // a GuC/hardware timeout outside a wait stays a failure
    CHECK(r.err == kETIMEDOUT && !r.etime);
    r = uapiMapResult(true, kERESTART);
    CHECK(r.err == kERESTART && r.restart && !r.etime);
    r = uapiMapResult(false, kERESTART);
    CHECK(r.err == kERESTART && r.restart);
    for (int e : {0, kENOTTY, kEFAULT, kEINVAL, 4 /* EINTR */}) {
        r = uapiMapResult(true, e);
        CHECK(r.err == e && !r.etime && !r.restart);
    }
    // An aborted wait that ended interrupted restarts; any other result of it stands.
    for (int e : {kEINTR, kERESTART}) {
        r = uapiMapResult(true, e, true);
        CHECK(r.err == kERESTART && r.restart);
        r = uapiMapResult(false, e, true);  // only a wait is aborted
        CHECK(r.err == e);
    }
    for (int e : {0, kETIME, kEFAULT}) {
        r = uapiMapResult(true, e, true);
        CHECK(r.err == e && !r.restart);
    }
    r = uapiMapResult(true, kETIMEDOUT, true);
    CHECK(r.err == kETIME && r.etime && !r.restart);
}

// A fake platform: BAR2 [bar2Base, bar2Base + bar2Len) with len 0 = bounds unknown (refuse everything, as
// bsxe_map_phys_check does), and a set of pool pages.
struct FakePlatform {
    uint64_t bar2Base, bar2Len;
    std::set<uint64_t> pool;
    unsigned bar2Calls = 0, ownedCalls = 0;
};

int fakeBar2(void *ctx, uint64_t pa) {
    auto *p = static_cast<FakePlatform *>(ctx);
    p->bar2Calls++;
    if (p->bar2Len == 0) return kEPERM;
    return (pa + 4096 <= p->bar2Base || pa >= p->bar2Base + p->bar2Len) ? 0 : kEPERM;
}

bool fakeOwned(void *ctx, uint64_t pa) {
    auto *p = static_cast<FakePlatform *>(ctx);
    p->ownedCalls++;
    return p->pool.count(pa) != 0;
}

void pageGuard() {
    FakePlatform p{0x4000000000ull, 0x10000000ull, {0x1000, 0x2000, 0x3000, 0x7f000}};
    UapiPageOps ops{fakeBar2, fakeOwned, &p};
    size_t bad = 99;
    const uint64_t good[] = {0x1000, 0x2000, 0x3000};
    CHECK(uapiPageGuard(good, 3, ops, &bad) == UapiPageVerdict::Ok);
    CHECK_EQ(bad, size_t(3));
    // a BAR2 page anywhere in the list
    const uint64_t withBar2[] = {0x1000, 0x4000001000ull, 0x2000};
    CHECK(uapiPageGuard(withBar2, 3, ops, &bad) == UapiPageVerdict::RefusedBar2);
    CHECK_EQ(bad, size_t(1));
    // the last page of BAR2 and the first page after it
    const uint64_t lastBar2[] = {0x400ffff000ull};
    CHECK(uapiPageGuard(lastBar2, 1, ops, &bad) == UapiPageVerdict::RefusedBar2);
    p.pool.insert(0x4010000000ull);
    const uint64_t afterBar2[] = {0x4010000000ull};
    CHECK(uapiPageGuard(afterBar2, 1, ops, &bad) == UapiPageVerdict::Ok);
    // a foreign page (not the pool's: an MMIO or kmalloc page with a fictitious record)
    const uint64_t foreign[] = {0x1000, 0x5000};
    CHECK(uapiPageGuard(foreign, 2, ops, &bad) == UapiPageVerdict::RefusedForeign);
    CHECK_EQ(bad, size_t(1));
    // BAR2 is checked first: a page that is both is a BAR2 refusal
    const uint64_t both[] = {0x4000002000ull};
    CHECK(uapiPageGuard(both, 1, ops, &bad) == UapiPageVerdict::RefusedBar2);
    // unknown BAR2 bounds: everything refused before ownership is asked
    p.bar2Len = 0;
    p.ownedCalls = 0;
    CHECK(uapiPageGuard(good, 3, ops, &bad) == UapiPageVerdict::RefusedBar2);
    CHECK_EQ(bad, size_t(0));
    CHECK_EQ(p.ownedCalls, 0u);
    // invalid calls
    CHECK(uapiPageGuard(nullptr, 3, ops, &bad) == UapiPageVerdict::Invalid);
    CHECK(uapiPageGuard(good, 0, ops, &bad) == UapiPageVerdict::Invalid);
    UapiPageOps none{nullptr, fakeOwned, &p};
    CHECK(uapiPageGuard(good, 3, none, &bad) == UapiPageVerdict::Invalid);
    // a large list: every page asked once, BAR2 then ownership
    p.bar2Len = 0x10000000ull;
    std::vector<uint64_t> many;
    for (uint64_t i = 0; i < 512; ++i) {
        many.push_back(0x100000 + i * 4096);
        p.pool.insert(many.back());
    }
    p.bar2Calls = p.ownedCalls = 0;
    CHECK(uapiPageGuard(many.data(), many.size(), ops, &bad) == UapiPageVerdict::Ok);
    CHECK_EQ(p.bar2Calls, 512u);
    CHECK_EQ(p.ownedCalls, 512u);
}

}  // namespace

int main() {
    gateMatrix();
    gateBootOutcome();
    gateFrozenDuringClose();
    gateSuspendedMatrix();
    gateSuspendedEntryWaits();
    gateSuspendedCloseWaits();
    gateSuspendDrains();
    gateSuspendAbortsWaits();
    gateOverflow();
    gateOldest();
    gateSlowCloseNotOverrun();
    gateOtherKindsStillOverrun();
    closePhases();
    closeLog();
    gateCounters();
    gateThreads();
    tableBasics();
    tableFull();
    tableProperty();
    filterRows();
    bootArgsAnswer();
    filterInit();
    filterDeadlines();
    filterPollNotOverrun();
    filterWaitListMatchesShim();
    resultMapping();
    pageGuard();
    return finishSuite("uapi-transport");
}
