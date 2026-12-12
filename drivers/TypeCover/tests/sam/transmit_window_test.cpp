// Transmit window and request admission (Linux ssh_packet_layer.c
// SSH_PTL_MAX_PENDING, ssh_request_layer.c SSH_RTL_MAX_PENDING). The harness
// wires SamTransmit.hpp the way SurfaceSerialHubDriver does: a frame's timer
// transmits it, an ACK or the ACK give-up removes it and pumps the window, a
// NAK resends, and ACK/NAK frames the hub sends go straight to the UART.
#include "../../BigSurface/BigSurface/BigSurface/SurfaceSerialHub/SamTransmit.hpp"
#include <cassert>
#include <cstdio>
#include <vector>
using namespace BigSurfSAM;

static const uint64_t ms = 1000000ULL;
static const uint64_t AckPeriod = 1000 * ms, AckBudget = 3000 * ms, Response = 3000 * ms;
static const uint64_t None = ~0ULL;

struct Frame : TxFrame { uint64_t due {None}; };
struct Wire { uint64_t at; char kind; uint8_t seq; }; // 'D' data, 'A' ACK, 'N' NAK
struct Request {
    uint16_t id {0};
    bool ackOnly {false}, started {false}, done {false}, acked {false};
    ReplyState reply;
    RequestClock clock;
    int status {0};                 // 0 success, 1 timeout
    uint64_t endedAt {None};
};

struct Hub {
    uint64_t now {0};
    TxQueue<Frame> queue;
    RequestSlots slots;
    std::vector<Frame *> frames;
    std::vector<Wire> wire;
    std::vector<Request *> waiting;  // waiting for a slot
    std::vector<Request *> active;
    uint8_t nextSeq {0};
    unsigned maxInFlight {0};

    ~Hub() { for (Frame *f : frames) delete f; }
    void pump() {
        queue.pump([&](Frame *f) { f->due = now + 1000; });
        if (queue.inFlight() > maxInFlight) maxInFlight = queue.inFlight();
    }
    void start(Request *r, bool sequenced = true) {
        r->started = true;
        r->reply.begin(1);
        r->clock.begin(now);
        Frame *f = new Frame;
        frames.push_back(f);
        f->sequenced = sequenced;
        do f->seq = nextSeq++; while (queue.seqInUse(f->seq));
        f->request_id = r->id;
        queue.push(f);
        active.push_back(r);
        pump();
    }
    void submit(Request *r) {
        if (slots.take()) start(r);
        else waiting.push_back(r);
    }
    void finish(Request *r, int status) {
        if (!r->reply.complete(1)) return;
        r->done = true; r->status = status; r->endedAt = now;
        cancel(r->id);
        slots.release();
        if (!waiting.empty() && slots.take()) {
            Request *next = waiting.front();
            waiting.erase(waiting.begin());
            start(next);
        }
    }
    void cancel(uint16_t id) {
        bool removed = false;
        while (Frame *f = queue.byRequest(id)) { queue.remove(f); f->due = None; removed = true; }
        if (removed) pump();
    }
    Request *find(uint16_t id) { for (Request *r : active) if (r->id == id && !r->done) return r; return nullptr; }
    void ackReceived(uint16_t id, bool ok) {
        Request *r = find(id);
        if (!r) return;
        if (ok && !r->ackOnly) { r->acked = true; r->clock.ack(now); }
        else finish(r, ok ? 0 : 1);
    }
    void fire(Frame *f) {
        f->due = None;
        switch (TxQueue<Frame>::fire(f)) {
        case TimerAction::TransmitOnce: wire.push_back({now, 'D', f->seq}); queue.remove(f); pump(); break;
        case TimerAction::Transmit: wire.push_back({now, 'D', f->seq}); f->due = now + AckPeriod; break;
        case TimerAction::GiveUp: { uint16_t id = f->request_id; queue.remove(f); ackReceived(id, false); pump(); break; }
        }
    }
    // EC -> host.
    void ecAck(uint8_t seq) {
        Frame *f = queue.acknowledged(seq);
        if (!f) return;
        uint16_t id = f->request_id;
        queue.remove(f); f->due = None;
        ackReceived(id, true);
        pump();
    }
    void ecNak() {
        queue.nak([&](Frame *f) { f->due = now + 1000; });
    }
    void ecData(uint8_t seq) { wire.push_back({now, 'A', seq}); }  // sendACK: direct
    void ecGarbage() { wire.push_back({now, 'N', 0}); }            // sendNAK: direct
    void ecResponse(uint16_t id) { if (Request *r = find(id)) finish(r, 0); }
    // Run timers and request deadlines up to t.
    void runUntil(uint64_t t) {
        for (;;) {
            uint64_t next = None; Frame *nf = nullptr; Request *nr = nullptr;
            for (Frame *f = queue.first(); f; f = TxQueue<Frame>::next(f))
                if (f->due != None && f->due < next) { next = f->due; nf = f; }
            for (Request *r : active) {
                if (r->done) continue;
                uint64_t d = r->clock.deadline(Response, unackedBackstopMs(AckBudget, AckPeriod));
                if (d < next) { next = d; nf = nullptr; nr = r; }
            }
            if (next == None || next > t) break;
            now = next;
            if (nf) fire(nf); else finish(nr, 1);
        }
        now = t;
    }
    unsigned dataOnWire(uint8_t seq) const {
        unsigned n = 0;
        for (const Wire &w : wire) if (w.kind == 'D' && w.seq == seq) ++n;
        return n;
    }
};

static void secondFrameWaitsForFirstACK() {
    Hub hub;
    Request a, b; a.id = 10; b.id = 11;
    hub.submit(&a); hub.submit(&b);
    hub.runUntil(500 * ms);
    assert(hub.dataOnWire(0) == 1 && hub.dataOnWire(1) == 0);
    // EC traffic meanwhile: its data frames are ACKed and a NAK goes out at
    // once; neither waits for the window.
    hub.ecData(42); hub.ecGarbage();
    assert(hub.wire.size() == 3 && hub.wire[1].kind == 'A' && hub.wire[1].seq == 42 && hub.wire[2].kind == 'N');
    assert(hub.dataOnWire(1) == 0);
    hub.ecAck(0);
    hub.runUntil(501 * ms);
    assert(hub.dataOnWire(1) == 1);
    // A stale ACK for a frame that is not on the wire is ignored.
    Request c; c.id = 12; hub.submit(&c);
    hub.ecAck(2);
    hub.runUntil(502 * ms);
    assert(hub.dataOnWire(2) == 0 && hub.queue.inFlight() == 1);
    hub.ecAck(1); hub.runUntil(503 * ms);
    assert(hub.dataOnWire(2) == 1);
    assert(hub.maxInFlight == 1 && hub.queue.inFlightHigh() == 1);
}

static void nakResendsOnlyTheFrameOnTheWire() {
    Hub hub;
    Request a, b; a.id = 1; b.id = 2;
    hub.submit(&a); hub.submit(&b);
    hub.runUntil(10 * ms);
    hub.ecNak();
    hub.runUntil(20 * ms);
    assert(hub.dataOnWire(0) == 2 && hub.dataOnWire(1) == 0);
    hub.ecNak(); hub.runUntil(30 * ms);
    assert(hub.dataOnWire(0) == 3);
    // Last try used: a NAK resends nothing; the frame gives up on its timer.
    hub.ecNak(); hub.runUntil(40 * ms);
    assert(hub.dataOnWire(0) == 3 && !a.done);
    hub.runUntil(1100 * ms);
    assert(a.done && a.status == 1 && a.endedAt == 20 * ms + 1000 + AckPeriod);
    assert(hub.dataOnWire(1) == 1);
}

static void lostACKsEndTheResponseWaitAtGiveUp() {
    Hub hub;
    Request r; r.id = 7;
    hub.submit(&r);
    hub.runUntil(10000 * ms);
    assert(hub.dataOnWire(0) == 3);
    assert(r.done && r.status == 1);
    // Three transmissions 1 s apart, then the give-up 1 s after the last:
    // about 3 s, not the 6 s ACK-plus-response budget.
    assert(r.endedAt == 1000 + 3 * AckPeriod);
    assert(hub.slots.active() == 0 && hub.queue.empty());
}

static void responseTimeoutCountsFromTheACK() {
    Hub hub;
    Request a, b; a.id = 1; b.id = 2;
    hub.submit(&a); hub.submit(&b);
    // a's frame loses two ACKs; b waits behind it.
    hub.runUntil(2500 * ms);
    hub.ecAck(0);
    hub.runUntil(2501 * ms);
    assert(hub.dataOnWire(1) == 1);
    hub.ecAck(1);
    // b's response window starts at its ACK, 2.5 s after it was submitted.
    hub.runUntil(5400 * ms);
    assert(!b.done);
    hub.runUntil(5600 * ms);
    assert(a.done && b.done && a.status == 1 && b.status == 1 && b.endedAt == 2501 * ms + Response);
}

static void fourthRequestWaitsWhileThreePending() {
    Hub hub;
    Request r[4];
    for (unsigned i = 0; i < 4; ++i) { r[i].id = uint16_t(20 + i); hub.submit(&r[i]); }
    assert(hub.slots.active() == 3 && hub.waiting.size() == 1 && !r[3].started);
    // All three are ACKed and wait for responses: the fourth still waits.
    for (uint8_t s = 0; s < 3; ++s) { hub.runUntil(hub.now + ms); hub.ecAck(s); }
    hub.runUntil(hub.now + ms);
    assert(!r[3].started && hub.queue.empty());
    hub.ecResponse(21);
    assert(r[3].started && hub.slots.active() == 3 && hub.slots.high() == 3);
    hub.runUntil(hub.now + ms);
    assert(hub.dataOnWire(3) == 1);
    hub.ecAck(3); hub.ecResponse(20); hub.ecResponse(22); hub.ecResponse(23);
    assert(hub.slots.active() == 0 && hub.waiting.empty());
}

static void unsequencedFramesWaitForTheWindowButDoNotHoldIt() {
    Hub hub;
    Request a, b, c; a.id = 1; b.id = 2; c.id = 3;
    hub.submit(&a);
    assert(hub.slots.take());
    hub.start(&b, false);  // unsequenced, behind a
    hub.submit(&c);
    hub.runUntil(5 * ms);
    assert(hub.dataOnWire(0) == 1 && hub.dataOnWire(1) == 0 && hub.dataOnWire(2) == 0);
    hub.ecAck(0);
    hub.runUntil(6 * ms);
    // b goes once and leaves; c follows it in the same pass.
    assert(hub.dataOnWire(1) == 1 && hub.dataOnWire(2) == 1 && hub.queue.inFlight() == 1);
    hub.runUntil(5000 * ms);
    assert(hub.dataOnWire(1) == 1);
}

static void cancelFreesTheWindow() {
    Hub hub;
    Request a, b; a.id = 1; b.id = 2;
    hub.submit(&a); hub.submit(&b);
    hub.runUntil(5 * ms);
    hub.finish(&a, 1);  // waiter aborted (flush, interrupt): cancelPending
    hub.runUntil(6 * ms);
    assert(hub.dataOnWire(1) == 1 && hub.queue.inFlight() == 1);
}

// #863: a link that ACKs nothing ends every request at the 3 s give-up; the
// readout keeps the longest run of failures and when it began and ended, and
// one success ends a run without erasing the high mark.
static void requestStatsKeepTheLongestFailureRun() {
    const uint64_t s = 1000000000ULL;
    RequestStats stats;
    stats.note(1 * s, 1 * s + 2000000, RequestStats::Succeeded);
    assert(stats.max_ns == 2000000 && stats.late == 0 && stats.streak == 0);
    uint64_t t = 10 * s;
    for (int i = 0; i < 20; ++i, t += 3 * s) stats.note(t, t + 3 * s, RequestStats::Failed);
    assert(stats.failures == 20 && stats.streak == 20 && stats.streak_high == 20 && stats.late == 20);
    assert(stats.streak_high_start_ns == 10 * s && stats.streak_high_end_ns == t && stats.last_failure_ns == t);
    assert(stats.max_ns == 3 * s);
    stats.note(t, t + 1000, RequestStats::Other);  // a refused request neither ends nor extends the run
    assert(stats.streak == 20 && stats.failures == 20);
    stats.note(t, t + 1000, RequestStats::Succeeded);
    stats.note(t + s, t + 4 * s, RequestStats::Failed);
    assert(stats.streak == 1 && stats.streak_high == 20 && stats.streak_high_start_ns == 10 * s && stats.streak_high_end_ns == t);
}

int main() {
    requestStatsKeepTheLongestFailureRun();
    secondFrameWaitsForFirstACK();
    nakResendsOnlyTheFrameOnTheWire();
    lostACKsEndTheResponseWaitAtGiveUp();
    responseTimeoutCountsFromTheACK();
    fourthRequestWaitsWhileThreePending();
    unsequencedFramesWaitForTheWindowButDoNotHoldIt();
    cancelFreesTheWindow();
    RequestClock clock;
    clock.begin(5);
    assert(clock.deadline(3, 100) == 105);
    clock.ack(10); clock.ack(50);
    assert(clock.deadline(3, 100) == 13);
    assert(unackedBackstopMs(3000, 1000) == 12000);
    puts("SAM transmit window tests passed");
}
