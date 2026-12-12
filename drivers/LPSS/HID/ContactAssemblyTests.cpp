// SPDX-License-Identifier: BSD-3-Clause
// Synthetic Elan-layout 04f3:4374 reports through the production assembly (TouchFrames)
// and arbitration (TouchGestures), with the faults the panel and the I2C link
// produce: a lift report lost, duplicate IDs, a hybrid frame cut by a reset,
// and Scan Time wrapping inside a frame.
#include "TouchFrames.hpp"
#include "TouchGestures.hpp"
#include "SyntheticDigitizer.hpp"
#include <cassert>
#include <cstdio>
using namespace BigSurfTouch;
static const uint64_t ms = 1000000ull;

struct Slot { uint32_t id; bool tip; int32_t x, y; bool confident; };
template<size_t N> static void bits(uint8_t (&bytes)[N], unsigned bit, unsigned size, uint32_t value) {
    assert(bit + size <= N * 8 && size <= 32);
    for (unsigned i = 0; i < size; ++i) {
        uint8_t mask = uint8_t(1u << ((bit + i) % 8));
        bytes[(bit + i) / 8] = uint8_t((bytes[(bit + i) / 8] & ~mask) | (((value >> i) & 1) ? mask : 0));
    }
}
// Report 0x01: five 88-bit finger slots, Scan Time (32 bits at 448), Contact Count (8 bits at 480).
static Packet decode(const Descriptor &d, const Slot *slots, unsigned n, unsigned count, uint32_t scan) {
    assert(n <= 5);
    uint8_t bytes[61]{}; bytes[0] = 1;
    for (unsigned i = 0; i < n; ++i) {
        const unsigned base = 8 + i * 88;
        bits(bytes, base, 1, slots[i].tip); bits(bytes, base + 2, 5, slots[i].id);
        bits(bytes, base + 7, 1, slots[i].confident);
        bits(bytes, base + 24, 16, uint32_t(slots[i].x)); bits(bytes, base + 56, 16, uint32_t(slots[i].y));
    }
    bits(bytes, 448, 32, scan); bits(bytes, 480, 8, count);
    Packet p; assert(d.decode(bytes, sizeof(bytes), p)); return p;
}
static Slot finger(uint32_t id, int32_t x = 1000, int32_t y = 1000) { return Slot{id, true, x, y, true}; }
static Slot lifted(uint32_t id) { return Slot{id, false, 1000, 1000, true}; }

struct Rig {
    Descriptor d; Frames frames; Gestures gestures; uint32_t scan = 1;
    Rig() { assert(d.parse(syntheticDigitizer, sizeof(syntheticDigitizer))); }
    Result feed(const Slot *s, unsigned n, unsigned count, Frame &out, uint32_t at) {
        return frames.accept(decode(d, s, n, count, at), out);
    }
};
static bool clicked(const GestureOutput &o) {
    for (unsigned i = 0; i < o.pointerCount; ++i) if (o.pointer[i].buttons) return true;
    return false;
}
// Panel units: 4020 x 2680 logical (normalized to 0..32767 by the decoder).

static void lostLiftReleasesHeldButtonWithoutClick() {
    Rig r; Frame f;
    Slot s = finger(1, 1000, 1000);
    assert(r.feed(&s, 1, 1, f, 10) == Result::Ready && r.frames.active);
    r.gestures.accept(f, 0);
    s.x = 1400; // well beyond the 3 mm slop: primary down, drag
    assert(r.feed(&s, 1, 1, f, 20) == Result::Ready);
    auto o = r.gestures.accept(f, 10 * ms);
    assert(o.pointerCount && o.pointer[o.pointerCount - 1].buttons == 1);
    assert(r.gestures.state == GestureState::Pointer);
    // The lift report is lost; no report follows within staleContactMS.
    assert(r.frames.releaseStale() && !r.frames.releaseStale() && !r.frames.last.count);
    o = r.gestures.expire();
    assert(o.pointerCount == 1 && o.pointer[0].buttons == 0); // button released, not clicked
    assert(r.gestures.state == GestureState::Idle);
    // The next touch is not swallowed: a tap clicks.
    s = finger(2, 3000, 2000);
    assert(r.feed(&s, 1, 1, f, 30) == Result::Ready); r.gestures.accept(f, 500 * ms);
    s.tip = false;
    assert(r.feed(&s, 1, 1, f, 31) == Result::Ready && !f.count && !r.frames.active);
    o = r.gestures.accept(f, 520 * ms);
    assert(clicked(o) && r.gestures.counters.taps == 1);
    assert(!r.frames.releaseStale()); // a reported lift leaves nothing to release
}

static void lostLiftBeforeCommitIsNotATap() {
    Rig r; Frame f; Slot s = finger(1);
    assert(r.feed(&s, 1, 1, f, 1) == Result::Ready); r.gestures.accept(f, 0);
    assert(r.frames.releaseStale());
    auto o = r.gestures.expire();
    assert(!o.pointerCount && !o.trackpad && !o.deadline && r.gestures.counters.taps == 0);
}

static void lostLiftEmptiesTrackpadBridge() {
    Rig r; Frame f;
    Slot s[2] = {finger(1, 1000, 1000), finger(2, 1600, 1000)};
    assert(r.feed(s, 2, 2, f, 1) == Result::Ready); r.gestures.accept(f, 0);
    s[0].y = s[1].y = 1600; // both move: chord commits to the bridge
    assert(r.feed(s, 2, 2, f, 2) == Result::Ready); r.gestures.accept(f, 10 * ms);
    assert(r.gestures.state == GestureState::Trackpad);
    assert(r.frames.releaseStale());
    auto o = r.gestures.expire();
    assert(o.trackpad && !o.trackpadFrame.count && !clicked(o));
}

static void palmLeftDownIsReleasedToo() {
    Rig r; Frame f; Slot palm{1, true, 1000, 1000, false};
    assert(r.feed(&palm, 1, 1, f, 1) == Result::Ready && !f.count && f.hasSuppressedContact && r.frames.active);
    r.gestures.accept(f, 0);
    assert(r.gestures.state == GestureState::Blocked);
    assert(r.frames.releaseStale());
    r.gestures.expire();
    assert(r.gestures.state == GestureState::Idle);
}

static void duplicateIdKeepsFirstRecord() {
    Rig r; Frame f;
    Slot s[3] = {finger(1, 500, 500), finger(2, 900, 500), finger(2, 2000, 2000)};
    assert(r.feed(s, 3, 3, f, 1) == Result::Ready);
    assert(f.count == 2 && f.contacts[1].id == 2 && f.contacts[1].x < 10000); // x 900 of 4020, not the repeat's 2000
    assert(r.frames.duplicates == 1);
    auto o = r.gestures.accept(f, 0);
    assert(r.gestures.state == GestureState::PendingChord && !r.gestures.counters.cancels && !clicked(o));
    // Across hybrid packets: 7 records, ID 5 repeated in the continuation.
    Slot a[5] = {finger(1), finger(2), finger(3), finger(4), finger(5)};
    Slot b[2] = {finger(5, 3000, 3000), finger(6)};
    assert(r.feed(a, 5, 7, f, 2) == Result::Pending);
    // Every report carries five slots; the count takes two of them, one a repeat.
    assert(r.feed(b, 2, 0, f, 3) == Result::Ready && f.count == 6 && r.frames.duplicates == 2);
    for (unsigned i = 0; i < f.count; ++i) for (unsigned j = i + 1; j < f.count; ++j) assert(f.contacts[i].id != f.contacts[j].id);
}

static void frameCutByResetIsNotAnAllUp() {
    Rig r; Frame f;
    Slot a[5] = {finger(1), finger(2), finger(3), finger(4), finger(5)};
    Slot b[2] = {finger(6), finger(7)};
    assert(r.feed(a, 5, 7, f, 1) == Result::Pending);
    // Transport reset between the two packets (adapter: releaseInput -> frames.reset, gestures.cancel).
    r.frames.reset(); r.gestures.cancel();
    assert(r.gestures.state == GestureState::Blocked);
    f.count = 99;
    assert(r.feed(b, 2, 0, f, 2) == Result::Invalid && f.count == 99); // tail with tips: not neutral
    // Fingers stay down: the sequence stays blocked, no click, no bridge output.
    assert(r.feed(a, 5, 7, f, 3) == Result::Pending && r.feed(b, 2, 0, f, 3) == Result::Ready && f.count == 7);
    auto o = r.gestures.accept(f, 0);
    assert(!o.pointerCount && !o.trackpad && r.gestures.state == GestureState::Blocked);
    // Genuine lift of all seven: the device reports them with tip clear.
    Slot la[5] = {lifted(1), lifted(2), lifted(3), lifted(4), lifted(5)};
    Slot lb[2] = {lifted(6), lifted(7)};
    assert(r.feed(la, 5, 7, f, 4) == Result::Pending && r.feed(lb, 2, 0, f, 4) == Result::Ready && !f.count);
    r.gestures.accept(f, 10 * ms);
    assert(r.gestures.state == GestureState::Idle && !r.frames.active);
    // A count-zero packet with no touching record is the release-all sentinel.
    Packet sentinel = decode(r.d, nullptr, 0, 0, 5);
    assert(r.frames.accept(sentinel, f) == Result::Ready && !f.count);
}

static void scanTimeWrapInsideFrame() {
    Rig r; Frame f; RawFrame raw;
    uint32_t scanMax = 0;
    for (unsigned i = 0; i < r.d.fieldCount; ++i) if (r.d.fields[i].role == Role::Scan) scanMax = uint32_t(r.d.fields[i].maximum);
    assert(scanMax > 0);
    Slot a[5] = {finger(1), finger(2), finger(3), finger(4), finger(5)};
    Slot b[5] = {finger(6), finger(7), finger(8), finger(9), finger(10)};
    assert(r.frames.accept(decode(r.d, a, 5, 10, scanMax), f, &raw) == Result::Pending);
    assert(r.frames.accept(decode(r.d, b, 5, 0, 0), f, &raw) == Result::Ready);
    assert(f.count == 10 && raw.count == 10 && r.frames.scan == 0);
    // And across frames: the next frame after the wrap starts normally.
    assert(r.frames.accept(decode(r.d, a, 5, 5, 1), f, &raw) == Result::Ready && f.count == 5);
}

static void penTakeoverClearsStaleState() {
    Rig r; Frame f; Slot s = finger(1);
    assert(r.feed(&s, 1, 1, f, 1) == Result::Ready && r.frames.active);
    assert(r.frames.pen(true));
    assert(!r.frames.releaseStale()); // the pen path already cancelled the sequence
}

static void incompleteFrameIsNotStale() {
    Rig r; Frame f;
    Slot a[5] = {finger(1), finger(2), finger(3), finger(4), finger(5)};
    assert(r.feed(a, 5, 5, f, 1) == Result::Ready && r.frames.active);
    assert(r.feed(a, 5, 6, f, 2) == Result::Pending);
    // The assembly timer owns this case (adapter releases input); no stale release.
    assert(!r.frames.releaseStale());
}

static void relativeModeUsesFilteredFramesAndExistingReleases() {
    Rig r; r.gestures.wanted.mode = TouchMode::Trackpad;
    Frame f; Slot s = finger(1, 1000, 1000);
    assert(r.feed(&s, 1, 1, f, 1) == Result::Ready);
    auto o = r.gestures.accept(f, 0);
    assert(o.trackpad && o.trackpadFrame.count == 1 && !o.pointerCount);
    // Confidence disappears while the primary is down: no click or pointer output.
    s.confident = false;
    assert(r.feed(&s, 1, 1, f, 2) == Result::Ready && !f.count && f.hasSuppressedContact);
    o = r.gestures.accept(f, 10 * ms);
    assert(o.trackpad && !o.trackpadFrame.count && !o.pointerCount);
    assert(r.frames.releaseStale()); r.gestures.expire();
    s = finger(2, 1000, 1000);
    assert(r.feed(&s, 1, 1, f, 3) == Result::Ready); r.gestures.accept(f, 20 * ms);
    // Lost lift / stale transport uses the same cancellation as the hybrid path.
    assert(r.frames.releaseStale()); o = r.gestures.expire();
    assert(o.trackpad && !o.trackpadFrame.count && !o.pointerCount && r.gestures.state == GestureState::Idle);
    assert(r.feed(&s, 1, 1, f, 4) == Result::Ready); r.gestures.accept(f, 30 * ms);
    if (r.frames.pen(true)) o = r.gestures.cancel();
    assert(o.trackpad && !o.trackpadFrame.count && !o.pointerCount);
    assert(!r.frames.releaseStale());
    assert(r.feed(&s, 1, 1, f, 5) != Result::Ready); // pen owns input
}

// #398 step 6d: a finger tap while the pen hovers produces no frame and is
// counted once per suppressed report that carried a touching record.
static void penRangeTapIsIgnoredAndCounted() {
    Rig r; Frame f; Slot down = finger(1), up = lifted(1);
    assert(!r.frames.pen(false) && r.frames.pen(true));
    assert(r.feed(&down, 1, 1, f, 1) == Result::Ignored && r.frames.penRangeIgnored == 1);
    assert(r.feed(&down, 1, 1, f, 2) == Result::Ignored && r.frames.penRangeIgnored == 2);
    // The lift report carries no tip: dropped, not counted.
    assert(r.feed(&up, 1, 1, f, 3) == Result::Ignored && r.frames.penRangeIgnored == 2);
    assert(!r.frames.active && !r.frames.releaseStale());
    // Pen out of range: touch is assembled again and the counter holds.
    assert(!r.frames.pen(false));
    assert(r.feed(&down, 1, 1, f, 4) == Result::Ready && f.count == 1 && r.frames.penRangeIgnored == 2);
}

int main() {
    penRangeTapIsIgnoredAndCounted();
    relativeModeUsesFilteredFramesAndExistingReleases();
    lostLiftReleasesHeldButtonWithoutClick();
    lostLiftBeforeCommitIsNotATap();
    lostLiftEmptiesTrackpadBridge();
    palmLeftDownIsReleasedToo();
    duplicateIdKeepsFirstRecord();
    frameCutByResetIsNotAnAllUp();
    scanTimeWrapInsideFrame();
    penTakeoverClearsStaleState();
    incompleteFrameIsNotStale();
    puts("PASS contact assembly: synthetic Elan-layout reports, lost lift released without click, duplicate IDs, reset-cut frames, scan wrap, pen takeover");
}
