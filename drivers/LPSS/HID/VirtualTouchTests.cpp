// SPDX-License-Identifier: BSD-3-Clause
// Host ASan/UBSan verification of BigSurfVirtualTouchCore::Core against ContactWire v1
// frames, Gestures, TouchOutput::Ledger, PointerHandoff, and a concurrent Elan 04f3:4374
// BigSurfTouchAdapter pipeline (#813).
#include "VirtualTouchCore.hpp"
#include "SyntheticDigitizer.hpp"
#include "PenWire.hpp"
#include "TouchPlacement.hpp"
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {

constexpr uint64_t ms = 1000000ull;

// Mirrors BigSurfNativeTouch + BigSurfTouchBridge under BigSurfVirtualTouch::gate,
// running the real TouchOutput::Ledger and PointerHandoff state machines and counting
// frames delivered to an attached VoodooInput consumer.
struct VirtualSink {
    BigSurfTouchOutput::Ledger ledger{};
    BigSurfTouchPlacement::PointerHandoff handoff{};
    uint32_t boundDisplayID = 0;
    uint32_t kernelButtons = 0;
    uint64_t pointerDispatches = 0;
    uint64_t bridgeFrames = 0;
    unsigned lastBridgeContacts = 0;
    bool timerArmed = false;
    uint64_t armedWaitNs = 0;
    uint64_t nowNs = 0;

    bool hasTouchEndpoint() const { return true; }
    bool outputNeutral() const { return handoff.state(ledger).outputNeutral; }
    void setBoundDisplay(uint32_t id) { boundDisplayID = id; }

    void emitPointer(const BigSurfTouchOutput::Event &event) {
        BigSurfTouchOutput::Batch batch{};
        const bool ok = ledger.accept(event, batch);
        assert(ok);
        dispatchBatch(batch);
    }

    void emitTrackpad(const BigSurfTouch::Frame &frame, bool tap) {
        if (tap && lastBridgeContacts) {
            bridgeFrames += 2; // press + release on held contacts before lift, as BigSurfTouchBridge::emit
        }
        ++bridgeFrames;
        lastBridgeContacts = frame.count;
    }

    void emitShell(BigSurfTouch::ShellAction) {}
    void emitBinding(uint64_t) {}

    void cancelOutput() {
        dispatchBatch(ledger.cancel());
    }

    void cancelTimer() {
        timerArmed = false;
        armedWaitNs = 0;
    }

    void armTimerNs(uint64_t waitNs) {
        timerArmed = true;
        armedWaitNs = waitNs;
    }

private:
    void dispatchBatch(const BigSurfTouchOutput::Batch &batch) {
        struct Sink {
            VirtualSink *self;
            void helperPointer(const BigSurfTouchOutput::Event &, uint32_t) { assert(false); }
            void kernelPointer(const BigSurfTouchOutput::Event &e) {
                self->kernelButtons = e.buttons;
                ++self->pointerDispatches;
            }
            void kernelOther(const BigSurfTouchOutput::Event &) {}
            void kernelRelease(uint32_t) { self->kernelButtons = 0; }
        } s{this};
        for (unsigned i = 0; i < batch.count; ++i) handoff.submit(batch.events[i], false, nowNs, s);
        handoff.poll(false, nowNs, s);
    }
};

struct PropertyView {
    bool clientOpen = false;
    uint64_t displayID = 0;
    uint64_t contactsDown = 0, contactsUp = 0, held = 0, rejected = 0, releases = 0;
    uint64_t taps = 0, drags = 0, holds = 0, gestures = 0, cancels = 0;
    uint64_t bridgeFrames = 0, outputNeutral = 0;
    uint64_t widthUm = 0, heightUm = 0;
    char touchMode[48]{};
    char touchRotation[16]{};

    void text(const char *key, const char *value) {
        if (!std::strcmp(key, "TouchMode")) std::snprintf(touchMode, sizeof(touchMode), "%s", value);
        else if (!std::strcmp(key, "TouchRotation")) std::snprintf(touchRotation, sizeof(touchRotation), "%s", value);
    }
    void number(const char *key, unsigned long long value, unsigned) {
        if (!std::strcmp(key, "VirtualTouchDisplayID")) displayID = value;
        else if (!std::strcmp(key, "VirtualTouchContactsDown")) contactsDown = value;
        else if (!std::strcmp(key, "VirtualTouchContactsUp")) contactsUp = value;
        else if (!std::strcmp(key, "VirtualTouchHeld")) held = value;
        else if (!std::strcmp(key, "VirtualTouchRejected")) rejected = value;
        else if (!std::strcmp(key, "VirtualTouchReleases")) releases = value;
        else if (!std::strcmp(key, "TouchTaps")) taps = value;
        else if (!std::strcmp(key, "TouchDrags")) drags = value;
        else if (!std::strcmp(key, "TouchHolds")) holds = value;
        else if (!std::strcmp(key, "TouchGestures")) gestures = value;
        else if (!std::strcmp(key, "TouchCancels")) cancels = value;
        else if (!std::strcmp(key, "TouchBridgeFrames")) bridgeFrames = value;
        else if (!std::strcmp(key, "OutputNeutral")) outputNeutral = value;
        else if (!std::strcmp(key, "TouchPanelWidthUm")) widthUm = value;
        else if (!std::strcmp(key, "TouchPanelHeightUm")) heightUm = value;
    }
    void flag(const char *key, bool value) {
        if (!std::strcmp(key, "VirtualTouchClientOpen")) clientOpen = value;
    }
};

struct Rig {
    BigSurfVirtualTouchCore::Core core{};
    VirtualSink sink{};
    uint64_t uptimeNs = 500000ull * ms; // realistic nonzero kernel uptime

    PropertyView snapshot() const {
        PropertyView view{};
        core.publish(view, sink.bridgeFrames, sink.outputNeutral());
        return view;
    }

    BigSurfVirtualTouchCore::CallStatus sendFrame(uintptr_t client, uint64_t displayID,
                                                  uint64_t w, uint64_t h,
                                                  const BigSurfContact::Frame &f) {
        uint8_t wire[BigSurfContact::maxFrameBytes]{};
        const size_t n = BigSurfContact::encodeFrame(wire, sizeof(wire), f);
        assert(n > 0);
        uptimeNs += 10 * ms;
        sink.nowNs = uptimeNs;
        return core.submitFrame(client, displayID, w, h, wire, n, uptimeNs, sink);
    }

    BigSurfVirtualTouchCore::CallStatus sendRaw(uintptr_t client, uint64_t displayID,
                                                uint64_t w, uint64_t h,
                                                const uint8_t *bytes, size_t len) {
        uptimeNs += 5 * ms;
        sink.nowNs = uptimeNs;
        return core.submitFrame(client, displayID, w, h, bytes, len, uptimeNs, sink);
    }

    void advanceTimer(uint64_t deltaNs) {
        uptimeNs += deltaNs;
        sink.nowNs = uptimeNs;
        core.handleTimeout(uptimeNs, sink);
    }
};

BigSurfContact::Frame wireOne(uint64_t seq, uint64_t tsNs, uint32_t id, int32_t x, int32_t y,
                              uint64_t gen = 1) {
    BigSurfContact::Frame f{};
    f.header.capabilities = BigSurfContact::CompleteFrames | BigSurfContact::Confidence | BigSurfContact::ContactSuppression;
    f.header.sequence = seq;
    f.header.timestampNs = tsNs;
    f.header.transportGeneration = gen;
    f.count = 1;
    f.contacts[0].id = id;
    f.contacts[0].x = x;
    f.contacts[0].y = y;
    f.contacts[0].flags = BigSurfContact::Tip | BigSurfContact::Confident |
        BigSurfContact::ConfidenceValid | BigSurfContact::SuppressionValid;
    return f;
}

BigSurfContact::Frame wireTwo(uint64_t seq, uint64_t tsNs,
                              uint32_t idA, int32_t ax, int32_t ay,
                              uint32_t idB, int32_t bx, int32_t by,
                              uint64_t gen = 1) {
    BigSurfContact::Frame f{};
    f.header.capabilities = BigSurfContact::CompleteFrames | BigSurfContact::Confidence | BigSurfContact::ContactSuppression;
    f.header.sequence = seq;
    f.header.timestampNs = tsNs;
    f.header.transportGeneration = gen;
    f.count = 2;
    f.contacts[0].id = idA; f.contacts[0].x = ax; f.contacts[0].y = ay;
    f.contacts[0].flags = BigSurfContact::Tip | BigSurfContact::Confident |
        BigSurfContact::ConfidenceValid | BigSurfContact::SuppressionValid;
    f.contacts[1].id = idB; f.contacts[1].x = bx; f.contacts[1].y = by;
    f.contacts[1].flags = BigSurfContact::Tip | BigSurfContact::Confident |
        BigSurfContact::ConfidenceValid | BigSurfContact::SuppressionValid;
    return f;
}

BigSurfContact::Frame wireAllUp(uint64_t seq, uint64_t tsNs, uint64_t gen = 1) {
    BigSurfContact::Frame f{};
    f.header.capabilities = BigSurfContact::CompleteFrames | BigSurfContact::Confidence | BigSurfContact::ContactSuppression;
    f.header.sequence = seq;
    f.header.timestampNs = tsNs;
    f.header.transportGeneration = gen;
    f.flags = BigSurfContact::TrueAllUp;
    return f;
}

// Production path: Core::admit, openClient, submitFrame, closeClient.
// Faults injected: wrong user-client type, unprivileged caller, concurrent second client
// open, and frame submission from an unopened/foreign connection token.
void testExclusivityAndAdmission() {
    using BigSurfVirtualTouchCore::CallStatus;
    using BigSurfVirtualTouchCore::Core;

    assert(Core::admit(1, true) == CallStatus::Unsupported);
    assert(Core::admit(0, false) == CallStatus::NotPrivileged);
    assert(Core::admit(0, true) == CallStatus::Ok);

    Rig r{};
    assert(!r.snapshot().clientOpen && r.snapshot().displayID == 0);
    assert(r.core.openClient(0) == CallStatus::BadArgument);
    assert(r.sendFrame(0x11, 42, 2360, 1640, wireAllUp(1, 10 * ms)) == CallStatus::NotOpen);

    assert(r.core.openClient(0x11) == CallStatus::Ok);
    assert(r.snapshot().clientOpen && r.snapshot().displayID == 0);

    // Second client open while 0x11 is active is refused without disturbing 0x11.
    assert(r.core.openClient(0x22) == CallStatus::ExclusiveAccess);
    assert(r.sendFrame(0x22, 99, 2360, 1640, wireOne(1, 10 * ms, 1, 16000, 16000)) == CallStatus::NotOpen);
    assert(!r.core.closeClient(0x22, r.uptimeNs, r.sink));
    assert(r.snapshot().clientOpen && r.snapshot().held == 0 && r.snapshot().rejected == 0);

    // Active client submits cleanly, then closes; second client can now open.
    assert(r.sendFrame(0x11, 42, 2360, 1640, wireOne(1, 10 * ms, 1, 16000, 16000)) == CallStatus::Ok);
    assert(r.snapshot().displayID == 42 && r.snapshot().held == 1);
    assert(r.sendFrame(0x11, 42, 2360, 1640, wireAllUp(2, 30 * ms)) == CallStatus::Ok);
    assert(r.core.closeClient(0x11, r.uptimeNs, r.sink));
    assert(!r.core.closeClient(0x11, r.uptimeNs, r.sink)); // idempotent
    assert(!r.snapshot().clientOpen && r.snapshot().displayID == 0 && r.snapshot().releases == 0);

    assert(r.core.openClient(0x22) == CallStatus::Ok);
    assert(r.snapshot().clientOpen);
    assert(r.core.closeClient(0x22, r.uptimeNs, r.sink));
}

// Production path: Core::submitFrame through Gestures, Ledger, and bridge counter for
// the #813 acceptance sequence (one tap, one drag, two two-finger gestures).
void testValidTapDragAndTwoFingerGestures() {
    using BigSurfVirtualTouchCore::CallStatus;
    Rig r{};
    const uintptr_t client = 0xabc;
    assert(r.core.openClient(client) == CallStatus::Ok);

    uint64_t seq = 0, ts = 0;
    auto next = [&]() { ++seq; ts += 15 * ms; };

    // 1. Tap at centre.
    next(); assert(r.sendFrame(client, 77, 2360, 1640, wireOne(seq, ts, 1, 16000, 16000)) == CallStatus::Ok);
    assert(r.snapshot().held == 1 && r.snapshot().contactsDown == 1 && r.snapshot().contactsUp == 0);
    next(); assert(r.sendFrame(client, 77, 2360, 1640, wireAllUp(seq, ts)) == CallStatus::Ok);
    assert(r.snapshot().taps == 1 && r.snapshot().held == 0 && r.snapshot().outputNeutral == 1);

    // 2. One-finger drag with explicit Tip=0 lift record instead of empty frame.
    next(); assert(r.sendFrame(client, 77, 2360, 1640, wireOne(seq, ts, 2, 10000, 16000)) == CallStatus::Ok);
    next(); assert(r.sendFrame(client, 77, 2360, 1640, wireOne(seq, ts, 2, 12500, 16000)) == CallStatus::Ok);
    assert(r.snapshot().drags == 1 && r.snapshot().held == 1 && r.snapshot().outputNeutral == 0 && r.sink.kernelButtons == 1);
    next(); assert(r.sendFrame(client, 77, 2360, 1640, wireOne(seq, ts, 2, 15000, 16000)) == CallStatus::Ok);
    next();
    BigSurfContact::Frame tipUp = wireOne(seq, ts, 2, 15000, 16000);
    tipUp.contacts[0].flags &= ~uint16_t(BigSurfContact::Tip);
    tipUp.flags = BigSurfContact::TrueAllUp;
    assert(r.sendFrame(client, 77, 2360, 1640, tipUp) == CallStatus::Ok);
    assert(r.snapshot().held == 0 && r.snapshot().outputNeutral == 1 && r.sink.kernelButtons == 0);

    // 3. Two-finger pan.
    next(); assert(r.sendFrame(client, 77, 2360, 1640, wireTwo(seq, ts, 3, 14000, 18000, 4, 18000, 18000)) == CallStatus::Ok);
    assert(r.snapshot().held == 2);
    next(); assert(r.sendFrame(client, 77, 2360, 1640, wireTwo(seq, ts, 3, 14000, 16000, 4, 18000, 16000)) == CallStatus::Ok);
    next(); assert(r.sendFrame(client, 77, 2360, 1640, wireTwo(seq, ts, 3, 14000, 14000, 4, 18000, 14000)) == CallStatus::Ok);
    next(); assert(r.sendFrame(client, 77, 2360, 1640, wireAllUp(seq, ts)) == CallStatus::Ok);
    const uint64_t bridgeAfterPan = r.snapshot().bridgeFrames;
    assert(r.snapshot().gestures == 1 && bridgeAfterPan == 3);

    // 4. Two-finger pinch/spread.
    next(); assert(r.sendFrame(client, 77, 2360, 1640, wireTwo(seq, ts, 5, 14500, 16000, 6, 17500, 16000)) == CallStatus::Ok);
    next(); assert(r.sendFrame(client, 77, 2360, 1640, wireTwo(seq, ts, 5, 12500, 16000, 6, 19500, 16000)) == CallStatus::Ok);
    next(); assert(r.sendFrame(client, 77, 2360, 1640, wireTwo(seq, ts, 5, 11000, 16000, 6, 21000, 16000)) == CallStatus::Ok);
    next(); assert(r.sendFrame(client, 77, 2360, 1640, wireAllUp(seq, ts)) == CallStatus::Ok);

    const PropertyView s = r.snapshot();
    assert(s.clientOpen && s.displayID == 77);
    assert(s.contactsDown == 6 && s.contactsUp == 6);
    assert(s.taps == 1 && s.drags == 1 && s.gestures == 2);
    assert(s.bridgeFrames > bridgeAfterPan && s.bridgeFrames == 6);
    assert(s.rejected == 0 && s.releases == 0 && s.held == 0 && s.outputNeutral == 1);

    assert(r.core.closeClient(client, r.uptimeNs, r.sink));
    assert(r.snapshot().releases == 0 && !r.snapshot().clientOpen && r.snapshot().displayID == 0);
}

// Production path: Core::submitFrame wire & anti-replay validation.
// Faults injected: corrupted magic/reserved bytes, truncated/oversized packets, zero or
// overflowing display/extent scalars, sequence replay, stale transport generation, and
// regressed monotonic timestamp, including mid-drag fault release.
void testMalformedAndReplayFramesRejected() {
    using BigSurfVirtualTouchCore::CallStatus;
    Rig r{};
    const uintptr_t client = 0x77;
    assert(r.core.openClient(client) == CallStatus::Ok);

    uint8_t validBytes[BigSurfContact::maxFrameBytes]{};
    const size_t validLen = BigSurfContact::encodeFrame(
        validBytes, sizeof(validBytes), wireOne(1, 20 * ms, 1, 10000, 16000));
    assert(validLen == BigSurfContact::frameBaseBytes + BigSurfContact::contactBytes);

    // Geometry rejections before any contact is held: rejected rises, releases stays 0.
    assert(r.sendRaw(client, 0, 2360, 1640, validBytes, validLen) == CallStatus::BadArgument);
    assert(r.sendRaw(client, 0x100000000ULL, 2360, 1640, validBytes, validLen) == CallStatus::BadArgument);
    assert(r.sendRaw(client, 5, 63, 1640, validBytes, validLen) == CallStatus::BadArgument);
    assert(r.sendRaw(client, 5, 2360, 1000001, validBytes, validLen) == CallStatus::BadArgument);
    assert(r.sendRaw(client, 5, 60000, 1640, validBytes, validLen) == CallStatus::BadArgument); // mixed units
    assert(r.sendRaw(client, 5, 2360, 1640, nullptr, 0) == CallStatus::BadArgument);
    assert(r.sendRaw(client, 5, 2360, 1640, validBytes, validLen - 1) == CallStatus::BadArgument);
    assert(r.sendRaw(client, 5, 2360, 1640, validBytes, validLen + 1) == CallStatus::BadArgument);

    uint8_t bad[sizeof(validBytes)]{};
    std::memcpy(bad, validBytes, validLen);
    bad[0] ^= 0xff; // bad magic
    assert(r.sendRaw(client, 5, 2360, 1640, bad, validLen) == CallStatus::BadArgument);
    std::memcpy(bad, validBytes, validLen);
    bad[46] = 1; // nonzero reserved frame header byte
    assert(r.sendRaw(client, 5, 2360, 1640, bad, validLen) == CallStatus::BadArgument);
    std::memcpy(bad, validBytes, validLen);
    BigSurfContact::put32(bad + BigSurfContact::frameBaseBytes + 4, 40000); // x > 32767
    assert(r.sendRaw(client, 5, 2360, 1640, bad, validLen) == CallStatus::BadArgument);

    assert(r.snapshot().rejected == 11 && r.snapshot().releases == 0 && r.snapshot().held == 0);

    // Start a real drag (button 1 down), then inject a replayed sequence number:
    // rejected increments AND the held drag button is released immediately.
    assert(r.sendFrame(client, 5, 2360, 1640, wireOne(1, 100 * ms, 1, 10000, 16000, 2)) == CallStatus::Ok);
    assert(r.sendFrame(client, 5, 2360, 1640, wireOne(2, 120 * ms, 1, 13000, 16000, 2)) == CallStatus::Ok);
    assert(r.snapshot().held == 1 && r.snapshot().outputNeutral == 0);

    assert(r.sendFrame(client, 5, 2360, 1640, wireOne(2, 130 * ms, 1, 14000, 16000, 2)) == CallStatus::BadArgument);
    assert(r.snapshot().rejected == 12 && r.snapshot().releases == 1 &&
           r.snapshot().held == 0 && r.snapshot().outputNeutral == 1);

    // Stale transport generation and regressed timestamp are also rejected.
    assert(r.sendFrame(client, 5, 2360, 1640, wireOne(1, 140 * ms, 1, 10000, 16000, 1)) == CallStatus::BadArgument);
    assert(r.sendFrame(client, 5, 2360, 1640, wireOne(3, 110 * ms, 1, 10000, 16000, 2)) == CallStatus::BadArgument);
    assert(r.snapshot().rejected == 14 && r.snapshot().releases == 1);
}

// Production path: Core::submitFrame handling FrameCancelled, ContactCancelled,
// HistoryResult::Gap, and HistoryResult::NewTransport.
// Faults injected: Hecate session-end cancelled frame mid-drag, per-contact cancellation
// with a surviving finger, dropped wire packet (sequence gap), and transport reset.
void testCancelledFramesAndSequenceGapsReleaseHeldContacts() {
    using BigSurfVirtualTouchCore::CallStatus;
    Rig r{};
    const uintptr_t client = 0x55;
    assert(r.core.openClient(client) == CallStatus::Ok);

    // 1. FrameCancelled with count=0 while dragging (Hecate session end with contacts held).
    assert(r.sendFrame(client, 9, 247600, 178500, wireOne(1, 10 * ms, 1, 10000, 16000)) == CallStatus::Ok);
    assert(r.sendFrame(client, 9, 247600, 178500, wireOne(2, 25 * ms, 1, 12500, 16000)) == CallStatus::Ok);
    assert(r.snapshot().held == 1 && r.snapshot().outputNeutral == 0);

    BigSurfContact::Frame cancelled{};
    cancelled.header.capabilities = BigSurfContact::CompleteFrames;
    cancelled.header.sequence = 3;
    cancelled.header.timestampNs = 40 * ms;
    cancelled.header.transportGeneration = 1;
    cancelled.flags = BigSurfContact::FrameCancelled;
    cancelled.reason = BigSurfContact::Reason::SessionLoss;
    assert(r.sendFrame(client, 9, 247600, 178500, cancelled) == CallStatus::Ok);
    assert(r.snapshot().releases == 1 && r.snapshot().held == 0 &&
           r.snapshot().outputNeutral == 1 && r.snapshot().rejected == 0);

    // Next touch sequence succeeds immediately without needing an extra TrueAllUp.
    assert(r.sendFrame(client, 9, 247600, 178500, wireOne(4, 60 * ms, 2, 16000, 16000)) == CallStatus::Ok);
    assert(r.sendFrame(client, 9, 247600, 178500, wireAllUp(5, 80 * ms)) == CallStatus::Ok);
    assert(r.snapshot().taps == 1);

    // 2. ContactCancelled on primary while a second finger stays down: releases held
    // state and blocks the surviving finger until TrueAllUp so no spurious click fires.
    assert(r.sendFrame(client, 9, 247600, 178500, wireOne(6, 100 * ms, 3, 10000, 16000)) == CallStatus::Ok);
    assert(r.sendFrame(client, 9, 247600, 178500, wireOne(7, 115 * ms, 3, 12500, 16000)) == CallStatus::Ok);
    BigSurfContact::Frame partialCancel = wireTwo(8, 130 * ms, 3, 12500, 16000, 4, 20000, 20000);
    partialCancel.contacts[0].flags |= BigSurfContact::ContactCancelled;
    partialCancel.contacts[0].reason = BigSurfContact::Reason::Suppression;
    assert(r.sendFrame(client, 9, 247600, 178500, partialCancel) == CallStatus::Ok);
    assert(r.snapshot().releases == 2 && r.snapshot().held == 0 && r.snapshot().outputNeutral == 1);
    // Surviving finger 4 moves then lifts: must not count as tap or drag.
    assert(r.sendFrame(client, 9, 247600, 178500, wireOne(9, 145 * ms, 4, 22000, 20000)) == CallStatus::Ok);
    assert(r.snapshot().held == 0 && r.snapshot().drags == 2);
    assert(r.sendFrame(client, 9, 247600, 178500, wireAllUp(10, 160 * ms)) == CallStatus::Ok);
    assert(r.snapshot().taps == 1);

    // 3. Sequence gap (seq 11 -> 12 -> 14, skipping 13) mid-drag.
    assert(r.sendFrame(client, 9, 247600, 178500, wireOne(11, 200 * ms, 5, 10000, 16000)) == CallStatus::Ok);
    assert(r.sendFrame(client, 9, 247600, 178500, wireOne(12, 215 * ms, 5, 12500, 16000)) == CallStatus::Ok);
    assert(r.snapshot().held == 1 && r.snapshot().outputNeutral == 0);
    assert(r.sendFrame(client, 9, 247600, 178500, wireOne(14, 240 * ms, 5, 15000, 16000)) == CallStatus::Ok);
    assert(r.snapshot().releases == 3 && r.snapshot().held == 0 &&
           r.snapshot().outputNeutral == 1 && r.snapshot().rejected == 0);
    assert(r.sendFrame(client, 9, 247600, 178500, wireAllUp(15, 255 * ms)) == CallStatus::Ok);

    // 4. Transport generation reset (gen 1 -> gen 2) while a stationary finger is held:
    // must cancel without producing a tap click on TrueAllUp.
    assert(r.sendFrame(client, 9, 247600, 178500, wireOne(16, 280 * ms, 6, 16000, 16000, 1)) == CallStatus::Ok);
    assert(r.snapshot().held == 1);
    assert(r.sendFrame(client, 9, 247600, 178500, wireAllUp(1, 300 * ms, 2)) == CallStatus::Ok);
    assert(r.snapshot().releases == 4 && r.snapshot().held == 0 &&
           r.snapshot().outputNeutral == 1 && r.snapshot().taps == 1);
}

// Production path: Core::closeClient (invoked identically by clientClose and clientDied).
// Faults injected: client killed with stationary PendingOne contact, with active drag
// button down, and mid-two-finger trackpad gesture.
void testClientCloseAndDeathReleaseHeldContacts() {
    using BigSurfVirtualTouchCore::CallStatus;
    Rig r{};

    // Case 1: Stationary contact held (PendingOne, timer armed) -> client dies.
    assert(r.core.openClient(0x101) == CallStatus::Ok);
    assert(r.sendFrame(0x101, 12, 2360, 1640, wireOne(1, 10 * ms, 1, 16000, 16000)) == CallStatus::Ok);
    assert(r.snapshot().held == 1 && r.sink.timerArmed);
    assert(r.core.closeClient(0x101, r.uptimeNs, r.sink));
    assert(!r.sink.timerArmed && r.snapshot().releases == 1 &&
           r.snapshot().held == 0 && r.snapshot().outputNeutral == 1 &&
           !r.snapshot().clientOpen && r.snapshot().displayID == 0 && r.snapshot().taps == 0);

    // Case 2: Active drag (button 1 down, OutputNeutral == 0) -> client killed.
    assert(r.core.openClient(0x102) == CallStatus::Ok);
    assert(r.sendFrame(0x102, 12, 2360, 1640, wireOne(1, 10 * ms, 1, 10000, 16000)) == CallStatus::Ok);
    assert(r.sendFrame(0x102, 12, 2360, 1640, wireOne(2, 25 * ms, 1, 13000, 16000)) == CallStatus::Ok);
    assert(r.snapshot().held == 1 && r.snapshot().outputNeutral == 0 && r.sink.kernelButtons == 1);
    assert(r.core.closeClient(0x102, r.uptimeNs, r.sink));
    assert(r.snapshot().releases == 2 && r.snapshot().held == 0 &&
           r.snapshot().outputNeutral == 1 && r.sink.kernelButtons == 0);

    // Case 3: Active two-finger trackpad pan -> client closes abruptly; bridge receives
    // an empty release frame and a fresh client's first tap works immediately.
    assert(r.core.openClient(0x103) == CallStatus::Ok);
    assert(r.sendFrame(0x103, 12, 2360, 1640, wireTwo(1, 10 * ms, 1, 14000, 18000, 2, 18000, 18000)) == CallStatus::Ok);
    assert(r.sendFrame(0x103, 12, 2360, 1640, wireTwo(2, 25 * ms, 1, 14000, 15000, 2, 18000, 15000)) == CallStatus::Ok);
    assert(r.sink.lastBridgeContacts == 2 && r.snapshot().held == 2);
    assert(r.core.closeClient(0x103, r.uptimeNs, r.sink));
    assert(r.sink.lastBridgeContacts == 0 && r.snapshot().releases == 3 && r.snapshot().held == 0);

    assert(r.core.openClient(0x104) == CallStatus::Ok);
    assert(r.sendFrame(0x104, 12, 2360, 1640, wireOne(1, 10 * ms, 7, 16000, 16000)) == CallStatus::Ok);
    assert(r.sendFrame(0x104, 12, 2360, 1640, wireAllUp(2, 30 * ms)) == CallStatus::Ok);
    assert(r.snapshot().taps == 1 && r.snapshot().releases == 3);
}

// Production path: Core::handleTimeout relative deadline translation and applySetting.
void testSettingsAndRelativeTimerTranslation() {
    using BigSurfVirtualTouchCore::CallStatus;
    Rig r{};
    assert(r.core.openClient(0x201) == CallStatus::Ok);

    // Producer timestamps start near 0 while kernel uptime is 500 s: timer must arm for
    // holdNs (550 ms), not fire immediately against raw uptime.
    assert(r.sendFrame(0x201, 3, 247600, 178500, wireOne(1, 5 * ms, 1, 16000, 16000)) == CallStatus::Ok);
    assert(r.sink.timerArmed && r.sink.armedWaitNs == r.core.gestures.config.holdNs);
    r.advanceTimer(r.core.gestures.config.holdNs - 10 * ms);
    assert(r.snapshot().holds == 0 && r.sink.timerArmed);
    r.advanceTimer(10 * ms);
    assert(r.snapshot().holds == 1 && !r.sink.timerArmed && r.snapshot().outputNeutral == 1);
    assert(r.sendFrame(0x201, 3, 247600, 178500, wireAllUp(2, 600 * ms)) == CallStatus::Ok);
    assert(r.snapshot().taps == 0);

    // TouchMode=direct-pointer and TouchRotation=0 invariant (#815): non-zero rotations are
    // rejected so remote logical coordinates stay unrotated, and two-finger pan leaves
    // TouchBridgeFrames unchanged.
    assert(!r.core.applySetting("TouchRotation", "90"));
    assert(!r.core.applySetting("TouchRotation", "180"));
    assert(!r.core.applySetting("TouchRotation", "270"));
    assert(r.core.applySetting("TouchRotation", "0"));
    assert(r.core.applySetting("TouchMode", "direct-pointer"));
    assert(!std::strcmp(r.snapshot().touchMode, "direct-pointer") && !std::strcmp(r.snapshot().touchRotation, "0"));
    const uint64_t bridgeBefore = r.snapshot().bridgeFrames;
    assert(r.sendFrame(0x201, 3, 247600, 178500, wireTwo(3, 700 * ms, 2, 14000, 18000, 3, 18000, 18000)) == CallStatus::Ok);
    assert(r.sendFrame(0x201, 3, 247600, 178500, wireTwo(4, 720 * ms, 2, 14000, 15000, 3, 18000, 15000)) == CallStatus::Ok);
    assert(r.sendFrame(0x201, 3, 247600, 178500, wireAllUp(5, 740 * ms)) == CallStatus::Ok);
    assert(r.snapshot().bridgeFrames == bridgeBefore && r.snapshot().gestures == 0 && !std::strcmp(r.snapshot().touchRotation, "0"));
}

// Production path: concurrent Elan 04f3:4374 BigSurfTouchAdapter pipeline (Descriptor,
// Frames, Gestures, Ledger) and BigSurfVirtualTouchCore::Core.
// Proves virtual touch frames, rejections, gaps, and client crashes never perturb the
// built-in panel's TouchReports, TouchCancels, button ledger, or sticky-finger timer.
void testPanelAdapterStateCompletelyIsolated() {
    using BigSurfVirtualTouchCore::CallStatus;

    BigSurfTouch::Descriptor panelDesc{};
    assert(panelDesc.parse(syntheticDigitizer, sizeof(syntheticDigitizer)));
    int64_t panelW = 0, panelH = 0;
    assert(BigSurfTouch::touchExtentUm(panelDesc, panelW, panelH));
    BigSurfTouch::Frames panelFrames{};
    BigSurfTouch::Gestures panelGestures{};
    panelGestures.config = BigSurfTouch::GestureConfig::forPanel(panelW, panelH);
    BigSurfTouchOutput::Ledger panelLedger{};
    uint32_t panelReports = 0;

    auto feedPanel = [&](uint32_t id, bool tip, int32_t x4020, int32_t y2700, uint8_t count, uint64_t tNs) {
        // Elan 04f3:4374 report 0x01 layout: slot 0 at bit 8 (tip bit 0, 5-bit ID at bit 2,
        // confidence at bit 7, 16-bit X at byte 4, 16-bit Y at byte 8), Contact Count at byte 60.
        uint8_t report[61]{};
        report[0] = 0x01;
        report[1] = uint8_t((tip ? 0x01 : 0x00) | ((id & 0x1f) << 2) | 0x80);
        report[4] = uint8_t(x4020 & 0xff); report[5] = uint8_t((x4020 >> 8) & 0xff);
        report[8] = uint8_t(y2700 & 0xff); report[9] = uint8_t((y2700 >> 8) & 0xff);
        report[60] = count;
        BigSurfTouch::Packet pkt{};
        assert(panelDesc.decode(report, sizeof(report), pkt));
        BigSurfTouch::Frame f{};
        assert(panelFrames.accept(pkt, f) == BigSurfTouch::Result::Ready);
        ++panelReports;
        const BigSurfTouch::GestureOutput out = panelGestures.accept(f, tNs);
        for (unsigned i = 0; i < out.pointerCount; ++i) {
            BigSurfTouchOutput::Batch b{};
            assert(panelLedger.accept(out.pointer[i], b));
        }
    };

    // Panel starts a one-finger drag and holds primary button 1 down.
    feedPanel(1, true, 1500, 1200, 1, 10 * ms);
    feedPanel(1, true, 2200, 1200, 1, 25 * ms);
    assert(panelReports == 2 && panelGestures.counters.drags == 1 &&
           panelGestures.counters.cancels == 0 && panelLedger.buttons() == 1 && panelFrames.active);

    // Meanwhile on BigSurfVirtualTouch: tap, drag, two-finger gesture, sequence gap, and
    // abrupt client death with a virtual contact held.
    Rig virtualRig{};
    assert(virtualRig.core.openClient(0x900) == CallStatus::Ok);
    assert(virtualRig.sendFrame(0x900, 44, 2360, 1640, wireOne(1, 10 * ms, 1, 16000, 16000)) == CallStatus::Ok);
    assert(virtualRig.sendFrame(0x900, 44, 2360, 1640, wireAllUp(2, 30 * ms)) == CallStatus::Ok);
    assert(virtualRig.sendFrame(0x900, 44, 2360, 1640, wireOne(3, 50 * ms, 1, 10000, 16000)) == CallStatus::Ok);
    assert(virtualRig.sendFrame(0x900, 44, 2360, 1640, wireOne(4, 65 * ms, 1, 13000, 16000)) == CallStatus::Ok);
    assert(virtualRig.core.closeClient(0x900, virtualRig.uptimeNs, virtualRig.sink));

    const PropertyView vs = virtualRig.snapshot();
    assert(vs.taps == 1 && vs.drags == 1 && vs.cancels == 1 && vs.releases == 1 && vs.outputNeutral == 1);

    // Panel state is completely unchanged: button 1 still held, TouchReports==2, TouchCancels==0.
    assert(panelReports == 2 && panelGestures.counters.taps == 0 &&
           panelGestures.counters.drags == 1 && panelGestures.counters.cancels == 0 &&
           panelLedger.buttons() == 1 && panelFrames.active);

    // Panel finishes its drag cleanly.
    feedPanel(1, false, 2200, 1200, 0, 80 * ms);
    assert(panelReports == 3 && panelGestures.counters.cancels == 0 &&
           panelLedger.neutral() && !panelFrames.active);
}

// Production path: BigSurfVirtualTouch helper-only pointer pipeline (#814) over PenWire
// report 2 (bytes 12..15 bound display ID) into boundDisplayIndex + PointerPoster, plus
// drop-without-helper / timeout drop with zero kernel fallback and untouched panel
// TouchPointerHelperEvents.
void testBoundDisplayPointerChannelAndDropWithoutHelper() {
    using BigSurfVirtualTouchCore::CallStatus;
    using namespace BigSurfTouchPlacement;

    const Display displays[] = {
        {1, true, {0, 0, 1440, 960}},
        {77, false, {-2360, 120, 2360, 1640}},
    };

    // Panel's own PointerHandoff + helper counter must remain untouched by virtual touch.
    PointerHandoff panelHandoff{};
    uint32_t panelHelperEvents = 0;

    struct BoundHelperSink {
        BigSurfTouchOutput::Ledger ledger{};
        PointerHandoff handoff{};
        PointerPoster poster{};
        const Display *displays = nullptr;
        size_t displayCount = 0;
        uint32_t boundDisplayID = 0;
        bool helperConnected = false;
        bool ackEnabled = true;
        uint64_t nowNs = 0;
        uint32_t helperEvents = 0;
        uint32_t kernelPointers = 0, kernelReleases = 0;
        uint32_t helperPresses = 0, helperPosts = 0, helperDropped = 0, ackFailures = 0;
        uint32_t lastHelperDisplay = 0;
        Rect lastBounds{};
        Point lastPoint{};

        BoundHelperSink(const Display *list, size_t count) : displays(list), displayCount(count) {
            handoff.requireHelper = true;
        }
        bool hasTouchEndpoint() const { return true; }
        bool outputNeutral() const { return handoff.state(ledger).outputNeutral; }
        void setBoundDisplay(uint32_t id) { boundDisplayID = id; }
        void emitPointer(const BigSurfTouchOutput::Event &event) {
            BigSurfTouchOutput::Batch batch{};
            assert(ledger.accept(event, batch));
            dispatch(batch);
        }
        void emitTrackpad(const BigSurfTouch::Frame &, bool) {}
        void emitShell(BigSurfTouch::ShellAction) {}
        void emitBinding(uint64_t) {}
        void cancelOutput() { dispatch(ledger.cancel()); }
        void cancelTimer() {}
        void armTimerNs(uint64_t) {}

        void dispatch(const BigSurfTouchOutput::Batch &batch) {
            struct HandoffDispatch {
                BoundHelperSink *self;
                uint32_t ackedSeq = 0;
                void helperPointer(const BigSurfTouchOutput::Event &e, uint32_t sequence) {
                    ++self->helperEvents;
                    uint8_t wire[BigSurfPen::reportSize]{};
                    BigSurfPen::TouchPointer out{};
                    out.x = e.x; out.y = e.y; out.buttons = e.buttons; out.displayID = self->boundDisplayID;
                    BigSurfPen::encodePointer(wire, out, sequence);

                    BigSurfPen::TouchPointer got{}; uint32_t seq = 0;
                    assert(BigSurfPen::decodePointer(wire, sizeof(wire), got, seq) && seq == sequence);
                    assert(got.displayID == self->boundDisplayID);
                    const int idx = boundDisplayIndex(self->displays, self->displayCount, got.displayID);
                    if (idx < 0) {
                        ++self->helperDropped;
                        if (self->ackEnabled) ackedSeq = seq;
                        return;
                    }
                    const Display &d = self->displays[idx];
                    const Point p = toGlobal(d.bounds, got.x, got.y, 32767);
                    assert(inside(d.bounds, p));
                    self->lastHelperDisplay = d.id;
                    self->lastBounds = d.bounds;
                    self->lastPoint = p;
                    Step steps[5];
                    const unsigned n = self->poster.accept(got.buttons, p, self->nowNs, 500 * ms, steps);
                    for (unsigned i = 0; i < n; ++i) {
                        ++self->helperPosts;
                        if (steps[i].kind == Mouse::LeftDown || steps[i].kind == Mouse::RightDown)
                            ++self->helperPresses;
                    }
                    if (self->ackEnabled) ackedSeq = seq;
                }
                void kernelPointer(const BigSurfTouchOutput::Event &) { ++self->kernelPointers; }
                void kernelOther(const BigSurfTouchOutput::Event &) {}
                void kernelRelease(uint32_t) { ++self->kernelReleases; }
            } d{this};
            for (unsigned i = 0; i < batch.count; ++i)
                handoff.submit(batch.events[i], helperConnected, nowNs, d);
            if (d.ackedSeq) handoff.ack(d.ackedSeq, nowNs, d);
            handoff.poll(helperConnected, nowNs, d);
        }
    } sink(displays, 2);

    BigSurfVirtualTouchCore::Core core{};
    assert(core.openClient(0x714) == CallStatus::Ok);

    auto submit = [&](uint64_t displayID, const BigSurfContact::Frame &f, uint64_t uptimeNs) {
        uint8_t wire[BigSurfContact::maxFrameBytes]{};
        const size_t n = BigSurfContact::encodeFrame(wire, sizeof(wire), f);
        assert(n > 0);
        sink.nowNs = uptimeNs;
        return core.submitFrame(0x714, displayID, 2360, 1640, wire, n, uptimeNs, sink);
    };

    // 1. Without helper connected: tap is dropped and counted; zero kernel pointer/fallback.
    assert(submit(77, wireOne(1, 10 * ms, 1, 16000, 16000), 100 * ms) == CallStatus::Ok);
    assert(submit(77, wireAllUp(2, 30 * ms), 120 * ms) == CallStatus::Ok);
    assert(sink.helperEvents == 0 && sink.helperPosts == 0 && sink.kernelPointers == 0 && sink.kernelReleases == 0);
    assert(!sink.handoff.helper && sink.handoff.fallbacks == 0 && sink.handoff.dropped == 3 && sink.outputNeutral());

    // 2. Helper connects on the virtual bridge channel; tap bound to display 77 lands inside
    //    display 77's bounds and leaves panelHelperEvents == 0.
    sink.helperConnected = true;
    sink.handoff.routeChanged(true);
    assert(sink.handoff.helper);
    assert(submit(77, wireOne(3, 60 * ms, 2, 32767, 32767), 150 * ms) == CallStatus::Ok);
    assert(submit(77, wireAllUp(4, 80 * ms), 170 * ms) == CallStatus::Ok);
    assert(sink.handoff.helper && sink.handoff.fallbacks == 0 && sink.handoff.dropped == 3);
    assert(sink.helperEvents == 3 && sink.helperPosts == 3 && sink.helperPresses == 1 && sink.ackFailures == 0);
    assert(sink.lastHelperDisplay == 77 && inside(displays[1].bounds, sink.lastPoint) && !inside(displays[0].bounds, sink.lastPoint));
    assert(sink.lastPoint.x == -1 && sink.lastPoint.y == 120 + 1639);
    assert(panelHelperEvents == 0 && panelHandoff.sent == 0);

    // 3. Probe bound to built-in display 1 (acceptance case): VirtualTouchLastDisplay == 1,
    //    point inside display 1's bounds, VirtualTouchPointerPresses +1, panel still untouched.
    assert(submit(1, wireOne(5, 110 * ms, 3, 16384, 16384), 200 * ms) == CallStatus::Ok);
    assert(submit(1, wireAllUp(6, 130 * ms), 220 * ms) == CallStatus::Ok);
    assert(sink.lastHelperDisplay == 1 && inside(displays[0].bounds, sink.lastPoint));
    assert(sink.helperPresses == 2 && sink.handoff.helper && sink.handoff.fallbacks == 0);
    assert(panelHelperEvents == 0);
}

} // namespace

int main() {
    testExclusivityAndAdmission();
    testValidTapDragAndTwoFingerGestures();
    testMalformedAndReplayFramesRejected();
    testCancelledFramesAndSequenceGapsReleaseHeldContacts();
    testClientCloseAndDeathReleaseHeldContacts();
    testSettingsAndRelativeTimerTranslation();
    testPanelAdapterStateCompletelyIsolated();
    testBoundDisplayPointerChannelAndDropWithoutHelper();
    std::printf("PASS virtual touch: single-client admission, ContactWire v1 tap/drag/gestures, bound-display helper pointer channel and drop-without-helper, rejections, gap/cancel/close/death release, and panel isolation\n");
    return 0;
}
