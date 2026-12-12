// Flex detach/reattach lifecycle: Linux surface_aggregator_hub.c semantics
// (hot-removal hint, child removal, re-creation after the connect delay).
#include "../../BigSurface/BigSurface/BigSurface/SurfaceSerialHub/CoverLifecycle.hpp"
#include "../../BigSurface/BigSurface/BigSurface/SurfaceSerialHub/EventTrace.hpp"
#include <cassert>
#include <cstdio>
#include <vector>

using namespace BigSurfSAM;

// Mirrors SurfaceSerialHubDriver's event handlers, updateCover() order and
// pass scheduling: snapshot epoch, query, consume hint, plan, remove, settle,
// re-query, epoch/hint check, publish or reopen; a KIP event schedules a pass
// (250 ms after a connect), and a pass schedules another only through
// PassFollowUp (lifecycleFollowUpMs). Firmware state is scripted.
struct Hub {
    CoverEpoch epoch;
    bool hint {false};
    bool published {false}, inputOpen {false};
    uint64_t publishedEpoch {~0ULL};
    unsigned children {0};          // live HID nubs; must never exceed one
    unsigned terminations {0}, publications {0}, reopens {0}, reprobes {0}, inputCloses {0}, unneeded {0};
    unsigned descriptorFetches {0}, eventEnables {0}, modeWrites {0}, eventDisables {0};
    bool firmwareConnected {true};
    std::vector<bool> settleAnswers; // scripted state seen after the 250 ms settle
    std::vector<int> duringSettle;   // events arriving during the settle: 0 detach, 1 attach
    uint64_t now {0}, publishedAt {0};
    // SurfaceHIDDriver on the nub: scripted start outcomes, then success.
    std::vector<bool> driverStarts;
    bool driverStarted {false};
    unsigned hidDevices {0}, watchdogFires {0};
    StartWatchdog watchdog;
    PassFollowUp followUp;
    uint64_t settledEpoch {~0ULL};
    static const uint64_t None = ~0ULL;
    uint64_t due {None};             // next scheduled pass
    unsigned passes {0}, queries {0}, queryFailures {0};

    void schedule(uint64_t ms) {     // scheduleLifecycle: never postpone a sooner pass
        uint64_t at = now + ms * 1000000ULL;
        if (due == None || at < due) due = at;
    }
    void kipEvent(bool connected) {
        epoch.invalidate();
        if (!connected) hint = true;
        else if (connectEventMeansMissedDisconnect(published, now, publishedAt)) hint = true;
        if (!connected) closeInput();
        schedule(connected ? 250 : 0);
    }
    // Run the passes that come due until now + ns (thread call deadlines).
    void advance(uint64_t ns) {
        uint64_t end = now + ns;
        while (due != None && due <= end) { now = due; update(); }
        now = end;
    }
    void closeInput() { if (published && inputOpen) { inputOpen = false; ++inputCloses; } }
    void powerCycle() { closeInput(); epoch.invalidate(); }
    void remove(bool hotRemoved) {
        closeInput();
        published = false;
        driverStarted = false;
        hidDevices = 0;
        assert(children == 1);
        --children;
        ++terminations;
        if (!hotRemoved) eventDisables += 2; // keyboard + touchpad tuples
    }
    void publish() {
        assert(!published && children == 0); // no duplicate children
        ++children;
        published = inputOpen = true;
        ++publications;
        // Fresh probe: descriptors, event enable, touchpad PTP mode write.
        descriptorFetches += 2; eventEnables += 2; ++modeWrites;
        publishedAt = now;
        bool starts = true;
        if (!driverStarts.empty()) { starts = driverStarts.front(); driverStarts.erase(driverStarts.begin()); }
        driverStarted = starts;
        hidDevices = starts ? 4 : 0; // keyboard, touchpad, pen stash, pairing
    }
    // lifecycleCall: one pass, then its follow-up.
    void update() {
        due = None;
        ++passes;
        pass();
        uint64_t watchdogMs = StartWatchdog::None;
        uint64_t ns = watchdog.remainingNs(published, driverStarted, now, publishedAt);
        if (ns != StartWatchdog::None) watchdogMs = (ns + 999999ULL) / 1000000ULL;
        unsigned delay = followUp.delayMs(hint || settledEpoch != epoch.snapshot(), epoch.snapshot(), watchdogMs);
        if (delay) schedule(delay);
    }
    void pass() {
        uint64_t generation = epoch.snapshot();
        bool connected = firmwareConnected;
        ++queries;
        bool queried = !queryFailures;
        if (queryFailures) --queryFailures;
        bool hot = queried && hint;
        if (queried) hint = false;
        if (queried && connected && published && !hot) {
            if (driverStarted) watchdog.reset();
            else if (watchdog.due(true, false, now, publishedAt)) { watchdog.fired(); ++watchdogFires; hot = true; }
        }
        CoverPlan plan = planCover(queried, connected, hot, published, inputOpen, publishedEpoch == generation);
        if (plan.removeChildren) remove(true);
        if (plan.unchanged) { ++unneeded; publishedEpoch = settledEpoch = generation; return; }
        if (!plan.publish && !plan.reopen) { if (queried) settledEpoch = generation; return; }
        now += 250000000ULL;
        for (int event : duringSettle) kipEvent(event != 0);
        duringSettle.clear();
        if (!settleAnswers.empty()) { firmwareConnected = settleAnswers.front(); settleAnswers.erase(settleAnswers.begin()); }
        ++queries;
        if (!firmwareConnected) return;
        if (!epoch.accepts(generation, true, true) || hint) return;
        if (plan.reopen) { ++reopens; inputOpen = true; ++modeWrites; eventEnables += 2; publishedEpoch = settledEpoch = generation; return; }
        publish();
        if (plan.removeChildren) ++reprobes;
        publishedEpoch = settledEpoch = generation;
    }
};

static void plannerTable() {
    // queryOK, connected, hot, published, inputOpen, epochCurrent
    CoverPlan p = planCover(false, false, true, true, true, true);
    assert(!p.removeChildren && !p.publish && !p.reopen && !p.unchanged);  // failed query: keep state
    p = planCover(false, true, false, true, false, false);
    assert(!p.removeChildren && !p.publish && !p.reopen && !p.unchanged);
    p = planCover(true, false, false, true, true, true);
    assert(p.removeChildren && !p.publish);                                  // detach
    p = planCover(true, false, true, false, false, false);
    assert(!p.removeChildren && !p.publish);                                 // already removed
    p = planCover(true, true, true, true, true, true);
    assert(p.removeChildren && p.publish && !p.reopen);                      // quick reattach
    p = planCover(true, true, false, false, false, false);
    assert(!p.removeChildren && p.publish);                                  // boot / reattach
    p = planCover(true, true, false, true, true, true);
    assert(!p.removeChildren && !p.publish && !p.reopen);                    // steady state
    p = planCover(true, true, false, true, false, false);
    assert(p.reopen && !p.removeChildren && !p.publish);                     // power resume
    p = planCover(true, true, false, true, true, false);
    assert(p.unchanged && !p.reopen && !p.publish && !p.removeChildren);    // #632 connect event, input open
}

// #632 (kit 33, Flex attached from boot): connect events right after the
// publication (inside the missed-disconnect grace) reconfigured the touchpad
// three times. The children and their input stay open: nothing is redone.
static void bootConnectEventsKeepConfiguration() {
    Hub hub;
    hub.update(); // boot publication: one mode write
    for (int i = 0; i < 3; ++i) {
        hub.now += 300000000ULL;
        hub.kipEvent(true);
        hub.update();
    }
    assert(hub.publications == 1 && hub.reopens == 0 && hub.modeWrites == 1 && hub.unneeded == 3);
    assert(hub.children == 1 && hub.inputOpen && hub.terminations == 0);
    unsigned queries = hub.queries;
    hub.advance(120000000000ULL); // settled: no pass runs
    assert(hub.unneeded == 3 && hub.queries == queries);
    // A power cycle still closes input; its reopen writes the mode again.
    hub.powerCycle();
    hub.update();
    assert(hub.reopens == 1 && hub.modeWrites == 2);
    // A connect event long after publication is a missed disconnect: re-probe.
    hub.now += 60000000000ULL;
    hub.kipEvent(true);
    hub.update();
    assert(hub.reprobes == 1 && hub.modeWrites == 3);
}

static void detachThenReattach() {
    Hub hub;
    hub.update(); // boot
    assert(hub.children == 1 && hub.publications == 1 && hub.modeWrites == 1);
    hub.now += 60000000000ULL;
    // Detach: event, then worker with the cover gone -> children terminated.
    hub.firmwareConnected = false;
    hub.kipEvent(false);
    hub.update();
    assert(hub.children == 0 && hub.terminations == 1 && !hub.published);
    assert(hub.eventDisables == 0); // hot-removed: no firmware disables
    unsigned queries = hub.queries;
    hub.advance(600000000000ULL);   // detached and settled: no KIP query at all
    assert(hub.queries == queries && hub.terminations == 1 && hub.publications == 1);
    // Reattach 5 s later: connect event, worker after settle -> re-probe.
    hub.now += 5000000000ULL;
    hub.firmwareConnected = true;
    hub.kipEvent(true);
    hub.update();
    assert(hub.children == 1 && hub.publications == 2 && hub.inputOpen);
    assert(hub.descriptorFetches == 4 && hub.eventEnables == 4 && hub.modeWrites == 2); // touchpad reconfigured
    queries = hub.queries;
    hub.advance(120000000000ULL); // steady state: no pass, no duplicate
    assert(hub.queries == queries && hub.children == 1 && hub.publications == 2 && hub.terminations == 1);
}

static void quickReattach() {
    Hub hub;
    hub.update();
    hub.now += 60000000000ULL;
    // Detach event, but the cover is back before the worker queries.
    hub.kipEvent(false);
    hub.kipEvent(true);
    hub.firmwareConnected = true;
    hub.update();
    assert(hub.terminations == 1 && hub.publications == 2 && hub.reprobes == 1 && hub.children == 1);
    hub.advance(60000000000ULL);
    assert(hub.publications == 2 && hub.children == 1);
    // Detach again; reattach arrives during the 250 ms settle: this pass must
    // not publish on a stale epoch, the connect event's own pass does.
    hub.now += 60000000000ULL;
    hub.kipEvent(false);
    hub.duringSettle = {0, 1};
    hub.update();
    assert(hub.children == 0 && hub.terminations == 2 && hub.publications == 2);
    hub.advance(1000000000ULL);   // the attach event's own pass
    assert(hub.children == 1 && hub.publications == 3);
}

static void missedDisconnect() {
    Hub hub;
    hub.update();
    // A connect event right after our own publication is the boot event.
    hub.now += 1000000000ULL;
    hub.kipEvent(true);
    hub.update();
    assert(hub.terminations == 0 && hub.reopens == 0 && hub.unneeded == 1 && hub.children == 1); // #632
    // Much later, a connect event with the children still up: the disconnect
    // edge was missed. Re-probe instead of reusing stale children.
    hub.now += 60000000000ULL;
    hub.kipEvent(true);
    hub.update();
    assert(hub.terminations == 1 && hub.publications == 2 && hub.children == 1);
}

static void publishWaitsForSettledCover() {
    Hub hub;
    hub.update();
    hub.now += 60000000000ULL;
    hub.kipEvent(false);
    hub.firmwareConnected = true;          // query says connected...
    hub.settleAnswers = {false};           // ...but it is gone after the settle
    hub.update();
    assert(hub.children == 0 && hub.terminations == 1 && hub.publications == 1);
    hub.firmwareConnected = true;
    hub.kipEvent(true);
    hub.update();
    assert(hub.children == 1 && hub.publications == 2);
}

static void powerResumeKeepsChildren() {
    Hub hub;
    hub.update();
    hub.now += 60000000000ULL;
    hub.powerCycle();
    hub.update();
    assert(hub.terminations == 0 && hub.reopens == 1 && hub.inputOpen && hub.children == 1);
}

static void firstPublicationYieldsChildren() {
    Hub hub;
    hub.update(); // cold boot with the cover attached
    assert(hub.children == 1 && hub.driverStarted && hub.hidDevices == 4);
    hub.advance(120000000000ULL);
    assert(hub.publications == 1 && hub.terminations == 0 && hub.watchdogFires == 0 && hub.hidDevices == 4);
    assert(hub.passes == 1 && hub.queries == 2); // the boot pass and its settle re-query only

    // The driver fails to start on the fresh nub (the kit104 symptom): the
    // watchdog re-creates the nub after 5 s, and the retry yields children.
    Hub failing;
    failing.driverStarts = {false};
    failing.update();
    assert(failing.children == 1 && !failing.driverStarted && failing.hidDevices == 0);
    // The watchdog's own follow-up is the only pass: none before it is due.
    failing.advance(4000000000ULL);
    assert(failing.watchdogFires == 0 && failing.publications == 1 && failing.passes == 1);
    failing.advance(1000000000ULL);
    assert(failing.watchdogFires == 1 && failing.terminations == 1 && failing.publications == 2);
    assert(failing.children == 1 && failing.driverStarted && failing.hidDevices == 4);
    unsigned passes = failing.passes;
    failing.advance(120000000000ULL);
    assert(failing.publications == 2 && failing.watchdogFires == 1 && failing.passes == passes);

    // A driver that never starts: bounded backoff, then the watchdog stops.
    Hub dead;
    dead.driverStarts = std::vector<bool>(100, false);
    dead.update();
    dead.advance(600000000000ULL);
    assert(dead.watchdogFires == StartWatchdog::kMaximumAttempts);
    assert(dead.publications == 1 + StartWatchdog::kMaximumAttempts && dead.children == 1);
    // Out of attempts: nothing schedules another pass.
    assert(dead.due == Hub::None && dead.passes == 1 + StartWatchdog::kMaximumAttempts);
    // A detach/reattach re-probe gives the next nub a fresh chance.
    dead.driverStarts.clear();
    dead.firmwareConnected = false; dead.kipEvent(false); dead.advance(1000000ULL);
    dead.advance(5000000000ULL); dead.firmwareConnected = true; dead.kipEvent(true); dead.advance(1000000000ULL);
    assert(dead.driverStarted && dead.hidDevices == 4);
    dead.advance(10000000000ULL);
    assert(dead.watchdogFires == StartWatchdog::kMaximumAttempts); // reset happened, nothing fired
}

// A timed-out KIP query changes nothing (Linux ssam_hub_update_workfn returns
// on a get_state error): input stays open, children stay published, no mode
// write. Work an event left unresolved is retried by the pass's follow-up.
static void failedQueryKeepsState() {
    Hub hub;
    hub.update();
    hub.advance(60000000000ULL);
    assert(hub.children == 1 && hub.inputOpen && hub.modeWrites == 1);
    // A requested pass (touchpad re-probe hint withheld) whose query times out.
    hub.queryFailures = 1;
    hub.update();
    assert(hub.children == 1 && hub.published && hub.inputOpen && hub.inputCloses == 0);
    assert(hub.modeWrites == 1 && hub.terminations == 0 && hub.reopens == 0);
    unsigned queries = hub.queries;
    hub.advance(60000000000ULL);  // nothing was pending: no retry
    assert(hub.queries == queries);
    // A detach whose pass times out: the children wait, the follow-up 1 s
    // later removes them, and then nothing polls.
    hub.firmwareConnected = false;
    hub.queryFailures = 2;
    hub.kipEvent(false);
    hub.advance(1000000ULL);
    assert(hub.children == 1 && hub.terminations == 0 && hub.due != Hub::None);
    hub.advance(1000000000ULL);   // second timeout, retried after 2 s
    assert(hub.children == 1);
    hub.advance(2000000000ULL);
    assert(hub.children == 0 && hub.terminations == 1 && hub.due == Hub::None);
    queries = hub.queries;
    hub.advance(600000000000ULL);
    assert(hub.queries == queries);
}

// Follow-up backoff: 1, 2, 4, 8, 16, 16 s while unresolved; a new epoch or a
// resolved pass starts again; the watchdog's check wins when it is sooner.
static void followUpBackoff() {
    PassFollowUp f;
    const unsigned expected[] = {1000, 2000, 4000, 8000, 16000, 16000};
    for (unsigned d : expected) assert(f.delayMs(true, 1, StartWatchdog::None) == d);
    assert(f.delayMs(true, 2, StartWatchdog::None) == 1000);
    assert(f.delayMs(false, 2, StartWatchdog::None) == 0);
    assert(f.delayMs(true, 2, StartWatchdog::None) == 1000);
    assert(f.delayMs(true, 2, 300) == 300 && f.delayMs(false, 2, 0) == 1);
    StartWatchdog w;
    const uint64_t s = 1000000000ULL;
    assert(w.remainingNs(true, false, 2 * s, 0) == 3 * s && w.remainingNs(true, false, 9 * s, 0) == 0);
    assert(w.remainingNs(false, false, 0, 0) == StartWatchdog::None && w.remainingNs(true, true, 0, 0) == StartWatchdog::None);
    for (unsigned i = 0; i < StartWatchdog::kMaximumAttempts; ++i) w.fired();
    assert(w.remainingNs(true, false, 0, 0) == StartWatchdog::None);
}

static void startWatchdog() {
    StartWatchdog w;
    const uint64_t s = 1000000000ULL;
    assert(!w.due(false, false, 100 * s, 0));
    assert(!w.due(true, true, 100 * s, 0));
    assert(!w.due(true, false, 104 * s, 100 * s));
    assert(w.due(true, false, 105 * s, 100 * s));
    w.fired();
    assert(!w.due(true, false, 109 * s, 100 * s) && w.due(true, false, 110 * s, 100 * s));
    w.fired(); w.fired();
    assert(StartWatchdog::timeoutNs(3) == 40 * s && StartWatchdog::timeoutNs(9) == 40 * s);
    w.fired(); w.fired(); w.fired();
    assert(!w.due(true, false, 1000 * s, 0));
    w.reset();
    assert(w.due(true, false, 1000 * s, 0));
}

static void reprobeLimiter() {
    ReprobeLimiter limiter;
    const uint64_t s = 1000000000ULL;
    assert(!limiter.admit(100 * s, false, 0));          // nothing published
    assert(!limiter.admit(105 * s, true, 100 * s));     // children too young
    assert(limiter.admit(111 * s, true, 100 * s));
    assert(!limiter.admit(130 * s, true, 100 * s));     // within 30 s of the last
    assert(limiter.admit(142 * s, true, 100 * s));
    assert(!connectEventMeansMissedDisconnect(false, 100 * s, 0));
    assert(!connectEventMeansMissedDisconnect(true, 101 * s, 100 * s));
    assert(connectEventMeansMissedDisconnect(true, 103 * s, 100 * s));
}

static void eventTrace() {
    EventDiagnostics diagnostics;
    EventHeader header;
    assert(diagnostics.recent.recorded() == 0 && diagnostics.tuples.size() == 0);
    for (unsigned i = 0; i < 40; ++i) {
        header.tc = 0x15; header.tid = 2; header.iid = i % 2 ? 3 : 1; header.cid = 0x00;
        header.rqid = 0x15; header.length = static_cast<uint16_t>(i); header.time_ns = i;
        diagnostics.record(header, 0x15);
    }
    header.tc = 0x0e; header.tid = 1; header.iid = 0; header.cid = 0x2c; header.length = 1; header.time_ns = 40;
    diagnostics.record(header, 0x15);
    EventHeader out[EventDiagnostics::kRecent];
    size_t count = diagnostics.recent.snapshot(out, EventDiagnostics::kRecent);
    assert(count == 16 && out[0].time_ns == 25 && out[15].time_ns == 40 && out[15].cid == 0x2c);
    EventHeader kip[EventDiagnostics::kRecentNonHID];
    assert(diagnostics.recentNonHID.snapshot(kip, 8) == 1 && kip[0].tc == 0x0e);
    assert(diagnostics.tuples.size() == 3);
    uint64_t keyboard = 0, touchpad = 0, connection = 0;
    for (size_t i = 0; i < diagnostics.tuples.size(); ++i) {
        const auto &t = diagnostics.tuples.at(i);
        if (t.tc == 0x15 && t.iid == 1) keyboard = t.count;
        if (t.tc == 0x15 && t.iid == 3) touchpad = t.count;
        if (t.tc == 0x0e && t.cid == 0x2c) connection = t.count;
    }
    assert(keyboard == 20 && touchpad == 20 && connection == 1);
    uint64_t version = diagnostics.version();
    ++diagnostics.unhandled;
    assert(diagnostics.version() != version);
    // Bounded tuple table: overflow counted, known tuples keep counting.
    EventCounters<2> small;
    EventHeader a, b, c; a.cid = 1; b.cid = 2; c.cid = 3;
    small.count(a); small.count(b); small.count(c); small.count(a);
    assert(small.size() == 2 && small.overflowed() == 1 && small.at(0).count == 2);
    // Partial ring snapshot keeps oldest-first order.
    EventRing<4> ring;
    for (unsigned i = 0; i < 3; ++i) { EventHeader h; h.time_ns = i; ring.record(h); }
    EventHeader few[4];
    assert(ring.snapshot(few, 4) == 3 && few[0].time_ns == 0 && few[2].time_ns == 2);
    assert(ring.snapshot(few, 2) == 2 && few[0].time_ns == 1);
    // Throttle: first value and values after a quiet interval publish at once.
    PublishThrottle throttle;
    assert(throttle.due(1000, 250));
    assert(!throttle.due(1100, 250));
    assert(throttle.due(1300, 250));
    assert(throttle.due(5000, 250));
}

// #281: updateCover's keep path (dd2383e) for a started subtree, with the
// DetachCycle readout. Ten cycles, each with extra passes while away (posture
// events), a reattach pass whose settled re-query still reads "disconnected",
// and a touchpad re-probe in between: HIDDetachesKept and HIDReattachReopens
// read +10 each while HIDTerminationsAvoided counts every kept removal.
static void keptDetachCycles() {
    DetachCycle cycle;
    bool inputOpen = true;
    unsigned avoided = 0, detaches = 0, reopens = 0, terminations = 0;
    auto pass = [&](bool connected, bool hot, bool settled) {
        CoverPlan plan = planCover(true, connected, hot, true, inputOpen, true);
        if (plan.removeChildren) {               // started driver: never terminated
            ++avoided;
            if (!connected && cycle.keptDisconnected()) ++detaches;
            inputOpen = false;
            plan.removeChildren = false; plan.publish = false; plan.reopen = connected;
        }
        if (plan.removeChildren) ++terminations;
        if (!plan.publish && !plan.reopen) return;
        if (!settled) return;                    // settled re-query: not connected yet
        if (plan.reopen) { inputOpen = true; if (cycle.reopened()) ++reopens; }
    };
    for (int i = 0; i < 10; ++i) {
        pass(false, true, false);                // KIP disconnect: hint set, query "disconnected"
        pass(false, false, false);               // posture events while away
        pass(false, false, false);
        pass(true, false, false);                // connect event; cover not answering after 250 ms
        pass(true, false, true);                 // next pass reopens the same children
        assert(inputOpen);
        pass(true, true, true);                  // touchpad mouse-fallback re-probe: kept, reopened
        assert(inputOpen);
    }
    assert(terminations == 0);
    assert(detaches == 10 && reopens == 10);
    assert(avoided == 10 * 4);
    // A power resume reopen without a detach is not a cycle.
    inputOpen = false;
    pass(true, false, true);
    assert(inputOpen && reopens == 10);
}

int main() {
    keptDetachCycles();
    plannerTable();
    bootConnectEventsKeepConfiguration();
    detachThenReattach();
    quickReattach();
    missedDisconnect();
    publishWaitsForSettledCover();
    powerResumeKeepsChildren();
    reprobeLimiter();
    firstPublicationYieldsChildren();
    failedQueryKeepsState();
    followUpBackoff();
    startWatchdog();
    eventTrace();
    std::puts("KIP re-probe: detach terminates, reattach re-creates, quick reattach, missed disconnect, no duplicates, first publication yields children, start watchdog, event trace passed");
}
