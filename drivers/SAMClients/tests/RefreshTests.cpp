// Event-driven partial refreshes (#157): which groups each event reads, the
// battery hold across partial refreshes, and the merged Telemetry sample.
#include "../PowerCore.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>
using namespace BigSurfSAM;
static void put32(uint8_t *p, uint32_t v) { for (unsigned i = 0; i < 4; ++i) p[i] = uint8_t(v >> (i * 8)); }
// The SAM as the hub sees it; counts every command and fails the ones named.
struct EC final : Transport {
    uint32_t sta = 0x1f, psr = 1, remaining = 4335, full = 5708;
    int16_t decikelvin = 3031; // 30.0 C
    uint32_t postureState = 5;
    bool failSTA = false, failBIX = false, failBST = false, failPSR = false, failPosture = false;
    unsigned sta_ = 0, bix_ = 0, bst_ = 0, psr_ = 0, sensors_ = 0, temperature_ = 0, fan_ = 0, posture_ = 0;
    unsigned total() const { return sta_ + bix_ + bst_ + psr_ + sensors_ + temperature_ + fan_ + posture_; }
    void clear() { sta_ = bix_ = bst_ = psr_ = sensors_ = temperature_ = fan_ = posture_ = 0; }
    bool read(const Command &c, uint8_t *p, uint16_t capacity, uint16_t &actual) override {
        std::vector<uint8_t> r;
        if (c.category == 2 && c.command == 1) { ++sta_; if (failSTA) return false; r.assign(4, 0); put32(r.data(), sta); }
        else if (c.category == 2 && c.command == 2) {
            ++bix_; if (failBIX) return false;
            r.assign(119, 0); put32(&r[1], 1); put32(&r[5], 6000); put32(&r[9], full); put32(&r[17], 7580); put32(&r[21], 300); put32(&r[29], 12);
        } else if (c.category == 2 && c.command == 3) {
            ++bst_; if (failBST) return false;
            r.assign(16, 0); put32(&r[0], 2); put32(&r[4], 900); put32(&r[8], remaining); put32(&r[12], 8131);
        } else if (c.category == 2 && c.command == 0x0d) { ++psr_; if (failPSR) return false; r.assign(4, 0); put32(r.data(), psr); }
        else if (c.category == 3 && c.command == 4) { ++sensors_; r = {1, 0}; }
        else if (c.category == 3 && c.command == 1) { ++temperature_; r = {uint8_t(decikelvin), uint8_t(decikelvin >> 8)}; }
        else if (c.category == 5) { ++fan_; r = {0x10, 0x0e}; }
        else if (c.category == 0x26 && c.command == 1) { ++posture_; r = {1,0,0,0, 0,0,0,0}; }
        else if (c.category == 0x26 && c.command == 2) { ++posture_; if (failPosture) return false; r.assign(4, 0); put32(r.data(), postureState); }
        else return false;
        assert(r.size() <= capacity);
        memcpy(p, r.data(), r.size()); actual = uint16_t(r.size()); return true;
    }
};
// The driver's refresh: collect, then apply (SAMTelemetry::refresh).
struct Client {
    EC ec; BatteryHold hold; Sample shown {}; uint64_t now = 1000000000ULL;
    // Each refresh runs 3 s after the previous one (battery events).
    Applied refresh(uint32_t reads) { Sample s = collect(ec, true, true, false, nullptr, reads); now += 3000000000ULL; return apply(hold, shown, s, reads, now); }
};
// SAMTelemetry's posture timer: fire, refresh, answered() after the read, rearm.
struct Settling {
    Client c; PostureSettle settle; unsigned armed = 0;
    void read(uint32_t reads) { Sample s = collect(c.ec, true, true, false, nullptr, reads); settle.answered(s.postureValid && s.tabletValid); }
    void start(unsigned updates) { settle.schedule(updates); ++armed; }
    bool tick() {
        if (!settle.fire()) return false;
        read(refreshReads(RefreshSource::PostureRecheck, 0));
        if (settle.rearm()) ++armed;
        return settle.rearm();
    }
    unsigned run() { unsigned ticks = 0; while (tick()) ++ticks; return ticks + 1; }
    unsigned queries() const { return c.ec.posture_ / 2; } // source list + state per read
};
static void postureSettling() {
    assert(PostureSettleDelayMs == 2000 && PostureResumeUpdates == 1 && PostureConnectionUpdates == 15);
    // Resume: one delayed query, whatever it returns.
    { Settling m; m.start(PostureResumeUpdates); assert(!m.tick() && m.queries() == 1 && !m.tick() && m.queries() == 1); }
    { Settling m; m.c.ec.failPosture = true; m.start(PostureResumeUpdates); assert(!m.tick() && m.queries() == 1); }
    // Connection change, cover already settled: the first answer ends the sequence.
    { Settling m; m.start(PostureConnectionUpdates); assert(!m.tick() && m.queries() == 1 && m.armed == 1); }
    // Unknown cover states (outside 1..6) and failed reads keep it going until a known state.
    for (uint32_t bad : {0u, 7u}) {
        Settling m; m.c.ec.postureState = bad; m.start(PostureConnectionUpdates);
        assert(m.tick() && m.tick() && m.tick() && m.queries() == 3);
        m.c.ec.postureState = 3; assert(!m.tick() && m.queries() == 4 && !m.tick() && m.queries() == 4);
    }
    { Settling m; m.c.ec.failPosture = true; m.start(PostureConnectionUpdates);
      assert(m.run() == PostureConnectionUpdates && m.queries() == PostureConnectionUpdates && !m.tick() && m.queries() == PostureConnectionUpdates); }
    // A known state from another read (posture event, periodic sweep) also ends it.
    { Settling m; m.c.ec.postureState = 0; m.start(PostureConnectionUpdates); assert(m.tick() && m.queries() == 1);
      m.c.ec.postureState = 6; m.read(reads(Notification::Posture)); assert(!m.settle.rearm() && !m.tick() && m.queries() == 2); }
    // The last scheduled update still runs when only it remains (the patch keeps count 1).
    { Settling m; m.c.ec.postureState = 0; m.start(2); assert(m.tick() && m.queries() == 1);
      m.c.ec.postureState = 2; m.read(ReadPosture); assert(m.settle.rearm() && !m.tick() && m.queries() == 3); }
    // Quiesce (suspend) cancels a running sequence; a new Ready restarts with one.
    { Settling m; m.c.ec.postureState = 0; m.start(PostureConnectionUpdates); assert(m.tick());
      m.settle.cancel(); assert(!m.tick() && m.queries() == 1); m.start(PostureResumeUpdates); assert(!m.tick() && m.queries() == 2); }
    puts("PASS: posture settling: resume once, KIP connection up to 15 until a known state, cancelled by quiesce");
}
int main() {
    postureSettling();
    // Event to groups: spwr_notify_bat BST -> update_bst (STA, BST); BIX ->
    // update_bix (STA, BIX, BST); spwr_notify_ac -> PSR; tablet switch -> posture.
    assert(reads(Notification::Status) == (ReadPresence | ReadStatus));
    assert(reads(Notification::Information) == (ReadPresence | ReadInformation | ReadStatus));
    assert(reads(Notification::AC) == ReadAC);
    assert(reads(Notification::Posture) == ReadPosture);
    assert(reads(Notification::Ignore) == 0);
    assert(refreshReads(RefreshSource::Periodic, 0) == ReadAll && refreshReads(RefreshSource::Periodic, ReadStatus) == ReadAll);
    assert(refreshReads(RefreshSource::AdapterRecheck, 0) == ReadBatteryStatus);
    assert(refreshReads(RefreshSource::AdapterRecheck, ReadAC) == (ReadBatteryStatus | ReadAC));
    assert(refreshReads(RefreshSource::PostureRecheck, 0) == ReadPosture);
    assert(refreshReads(RefreshSource::Event, 0) == 0 && refreshReads(RefreshSource::Event, ReadAC) == ReadAC);
    puts("PASS: each event reads what its Linux handler rereads");

    { // A BST pair 84 us apart: both requests before the 1 ms timer fires give one refresh.
        RefreshRequests q;
        q.request(reads(Notification::Status)); q.request(reads(Notification::Status));
        assert(q.waiting());
        assert(refreshReads(RefreshSource::Event, q.take()) == ReadBatteryStatus);
        assert(!q.waiting() && refreshReads(RefreshSource::Event, q.take()) == 0);
        // BST then PSR share one refresh; a later event gets its own.
        q.request(ReadBatteryStatus); q.request(ReadAC);
        assert(q.take() == (ReadBatteryStatus | ReadAC));
        q.request(ReadBatteryStatus); assert(q.take() == ReadBatteryStatus);
        // The periodic sweep absorbs a pending event; the event timer then reads nothing.
        q.request(ReadBatteryStatus);
        assert(refreshReads(RefreshSource::Periodic, q.take()) == ReadAll && refreshReads(RefreshSource::Event, q.take()) == 0);
        puts("PASS: events before the refresh share it; a sweep absorbs pending events");
    }

    Client c;
    // The 30 s poll reads everything.
    Applied a = c.refresh(ReadAll);
    assert(c.ec.sta_ == 1 && c.ec.bix_ == 1 && c.ec.bst_ == 1 && c.ec.psr_ == 1 && c.ec.sensors_ == 1 && c.ec.temperature_ == 1 && c.ec.fan_ == 1 && c.ec.posture_ == 2);
    assert(a.held == 0 && a.groups == ReadAll && !a.adapterChanged && power(a.published).valid);
    assert(c.shown.sensorsValid && c.shown.milliCelsius[0] == 30000 && c.shown.fanValid && c.shown.postureValid);
    puts("PASS: the periodic sweep reads STA, BIX, BST, PSR, sensors, fan and posture");

    // A BST event reads STA and BST only and keeps the rest.
    c.ec.clear(); c.ec.remaining = 4400; c.ec.decikelvin = 3131; c.ec.full = 5000;
    a = c.refresh(reads(Notification::Status));
    assert(c.ec.sta_ == 1 && c.ec.bst_ == 1 && c.ec.total() == 2);
    assert(a.held == 0 && a.groups == ReadBatteryStatus && c.hold.heldPolls == 0);
    assert(a.published.informationValid && a.published.info.fields[2] == 5708 && a.published.acValid && a.published.ac == 1);
    assert(a.published.bst.remaining == 4400);
    Power p = power(a.published); assert(p.valid && p.current == 4400 && p.maximum == 5708 && p.external && p.charging);
    // Telemetry shows the new BST and the sweep's BIX, PSR, temperature, fan and posture.
    assert(c.shown.statusValid && c.shown.bst.remaining == 4400 && c.shown.informationValid && c.shown.info.fields[2] == 5708);
    assert(c.shown.acValid && c.shown.sensorsValid && c.shown.milliCelsius[0] == 30000 && c.shown.fanValid && c.shown.fan == 0x0e10 && c.shown.postureValid);
    puts("PASS: a BST event reads STA and BST; BIX, PSR, sensors, fan and posture keep their values");

    // Unread fields never advance the hold counters, however many partial refreshes run.
    for (int i = 0; i < 10; ++i) { a = c.refresh(ReadBatteryStatus); assert(a.held == 0); }
    assert(c.hold.informationFailed == 0 && c.hold.acFailed == 0 && c.hold.heldPolls == 0);
    for (int i = 0; i < 5; ++i) { a = c.refresh(ReadAC); assert(a.held == 0 && power(a.published).valid); }
    assert(c.hold.presenceFailed == 0 && c.hold.statusFailed == 0 && c.hold.heldPolls == 0);
    puts("PASS: a field not read is kept silently and is not counted held");

    // A failed BST in a partial refresh is held and counted (#713, #863).
    c.ec.clear(); c.ec.failBST = true;
    a = c.refresh(ReadBatteryStatus);
    assert(c.ec.bst_ == 1 && a.held == HeldStatus && c.hold.statusFailed == 1 && c.hold.heldPolls == 1);
    assert(power(a.published).valid && a.published.bst.remaining == 4400);
    assert(!c.shown.statusValid && c.shown.informationValid && c.shown.sensorsValid); // Telemetry shows this read failed
    a = c.refresh(ReadBatteryStatus); assert(a.held == HeldStatus && c.hold.heldPolls == 2 && power(a.published).valid);
    // An adapter event between them neither counts nor clears the BST failures.
    a = c.refresh(ReadAC); assert(a.held == 0 && c.hold.statusFailed == 2 && c.hold.heldPolls == 2 && power(a.published).valid);
    // Event refreshes 3 s apart keep failing: the battery stays published until
    // its last good BST is older than HoldLimitNs (the old count limit dropped it at the third).
    const uint64_t lastGood = c.hold.statusAt;
    while (c.now + 3000000000ULL - lastGood <= HoldLimitNs) {
        a = c.refresh(ReadBatteryStatus); assert(a.held == HeldStatus && power(a.published).valid && a.staleSince == lastGood);
    }
    a = c.refresh(ReadBatteryStatus);
    assert(a.held == 0 && c.hold.statusFailed > 3 && !power(a.published).valid && a.staleSince == 0);
    // A field past the bound stays unavailable through refreshes that do not read it.
    a = c.refresh(ReadAC); assert(!a.published.statusValid && !power(a.published).valid);
    c.ec.failBST = false; a = c.refresh(ReadBatteryStatus);
    assert(a.held == 0 && c.hold.statusFailed == 0 && power(a.published).valid);
    puts("PASS: a failed BST in partial refreshes is held for HoldLimitNs, then unavailable");

    // A failed STA in a BST refresh holds STA and counts BST (not read) as in a full sweep; BIX is not touched.
    c.ec.failSTA = true; a = c.refresh(ReadBatteryStatus);
    assert(a.held == (HeldPresence | HeldStatus) && c.hold.informationFailed == 0 && power(a.published).valid);
    c.ec.failSTA = false; a = c.refresh(ReadBatteryStatus); assert(a.held == 0);

    // Adapter event: PSR only. A change arms the 5 s STA+BST recheck; no change does not.
    c.ec.clear(); a = c.refresh(reads(Notification::AC));
    assert(c.ec.psr_ == 1 && c.ec.total() == 1 && !a.adapterChanged && a.published.statusValid);
    c.ec.psr = 0; c.ec.clear(); a = c.refresh(reads(Notification::AC));
    assert(c.ec.total() == 1 && a.adapterChanged && !power(a.published).external && !c.shown.ac);
    c.ec.clear(); a = c.refresh(refreshReads(RefreshSource::AdapterRecheck, 0));
    assert(c.ec.sta_ == 1 && c.ec.bst_ == 1 && c.ec.total() == 2 && !a.adapterChanged);
    c.ec.failPSR = true; a = c.refresh(ReadAC); assert(!a.adapterChanged && a.held == HeldAC && power(a.published).valid);
    c.ec.failPSR = false;
    puts("PASS: an adapter event reads PSR; only a change schedules the battery status recheck");

    // BIX event: STA, BIX and BST.
    c.ec.clear(); a = c.refresh(reads(Notification::Information));
    assert(c.ec.sta_ == 1 && c.ec.bix_ == 1 && c.ec.bst_ == 1 && c.ec.total() == 3 && c.shown.info.fields[2] == 5000);
    // A failed BIX in that refresh is held and counted.
    c.ec.failBIX = true; a = c.refresh(reads(Notification::Information));
    assert(a.held == HeldInformation && c.hold.informationFailed == 1 && a.published.info.fields[2] == 5000);
    c.ec.failBIX = false;
    puts("PASS: a BIX event reads STA, BIX and BST");

    // A battery reported absent by a BST refresh settles BIX and BST as absent in Telemetry.
    c.ec.sta = 0x0f; c.ec.clear(); a = c.refresh(ReadBatteryStatus);
    assert(c.ec.total() == 1 && a.groups == ReadBattery - ReadAC && !c.shown.informationValid && !c.shown.statusValid);
    p = power(a.published); assert(p.valid && !p.installed);
    c.ec.sta = 0x1f;
    // The next sweep reads everything again.
    c.ec.clear(); a = c.refresh(ReadAll);
    assert(c.ec.bix_ == 1 && c.ec.bst_ == 1 && c.ec.sensors_ == 1 && c.ec.fan_ == 1 && power(a.published).valid);
    puts("PASS: absent battery from a BST refresh; the sweep reads everything again");
}
