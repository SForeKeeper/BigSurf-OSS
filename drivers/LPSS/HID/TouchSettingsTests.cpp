// SPDX-License-Identifier: BSD-3-Clause
// #56/#640 TouchMode and TouchEdgeSwipes, #76 TouchTrackpadGestures (zoom and
// rotation removed from the pair, multi-finger off), #79 TouchShellGestures
// "windows" (3/4-finger direction routes, left edge, bottom-edge zones) and #81
// TouchProfile "accessibility", run through the production recogniser.
#include "TouchGestures.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
using namespace BigSurfTouch;
static const uint64_t ms = 1000000ull;

static Frame make(unsigned n, const int32_t (*xy)[2], uint32_t firstId = 1) {
    Frame f{};
    for (unsigned i = 0; i < n; ++i) {
        Contact &c = f.contacts[f.count++];
        c.id = firstId + i; c.x = xy[i][0]; c.y = xy[i][1]; c.tip = true; c.hasConfidence = true;
    }
    return f;
}
static Frame one(int32_t x, int32_t y) { const int32_t xy[][2] = {{x, y}}; return make(1, xy); }
static Frame two(int32_t ax, int32_t ay, int32_t bx, int32_t by) { const int32_t xy[][2] = {{ax, ay}, {bx, by}}; return make(2, xy); }
static Frame row(unsigned n, int32_t x, int32_t y) {
    int32_t xy[5][2];
    for (unsigned i = 0; i < n; ++i) { xy[i][0] = x + int32_t(i) * 2000; xy[i][1] = y; }
    return make(n, xy);
}
static bool pressed(const GestureOutput &o) {
    for (unsigned i = 0; i < o.pointerCount; ++i) if (o.pointer[i].buttons) return true;
    return false;
}
static Gestures with(const char *key, const char *value) {
    Gestures g; assert(applySetting(g.wanted, g.requested, key, value)); return g;
}
// Land n fingers in a row, let the chord commit on its timer; returns that output.
static GestureOutput land(Gestures &g, uint64_t &t, unsigned n, int32_t x, int32_t y) {
    g.accept(row(n, x, y), t);
    t += 200 * ms;
    return g.timeout(t);
}
static int64_t spacingUm(const Gestures &g, const Frame &f) {
    const int64_t dx = int64_t(f.contacts[1].x - f.contacts[0].x) * g.config.widthUm / 32768;
    const int64_t dy = int64_t(f.contacts[1].y - f.contacts[0].y) * g.config.heightUm / 32768;
    int64_t r = 0; while ((r + 1) * (r + 1) <= dx * dx + dy * dy) ++r;
    return r;
}

static void settingsParse() {
    TouchSettings s; OneFinger o = OneFinger::Pointer;
    assert(applySetting(s, o, "TouchMode", "direct-pointer") && s.mode == TouchMode::PointerOnly);
    assert(applySetting(s, o, "TouchMode", "off") && s.mode == TouchMode::Off);
    assert(applySetting(s, o, "TouchMode", "trackpad") && s.mode == TouchMode::Trackpad);
    assert(!std::strcmp(modeName(s.mode), "trackpad"));
    assert(!applySetting(s, o, "TouchMode", "relative") && s.mode == TouchMode::Trackpad);
    assert(applySetting(s, o, "TouchEdgeSwipes", "none") && !s.edgeSwipes);
    assert(applySetting(s, o, "TouchOneFingerDrag", "scroll") && o == OneFinger::Scroll);
    assert(applySetting(s, o, "TouchTrackpadGestures", "rotate,multi") && s.trackpad == (TrackpadRotate | TrackpadMulti));
    char text[24]; formatTrackpad(s.trackpad, text); assert(!std::strcmp(text, "rotate,multi"));
    assert(!applySetting(s, o, "TouchTrackpadGestures", "zoom,") && !applySetting(s, o, "TouchTrackpadGestures", "pinch"));
    assert(!applySetting(s, o, "TouchTrackpadGestures", "") && s.trackpad == (TrackpadRotate | TrackpadMulti));
    assert(applySetting(s, o, "TouchTrackpadGestures", "none") && s.trackpad == 0);
    formatTrackpad(s.trackpad, text); assert(!std::strcmp(text, "none"));
    assert(applySetting(s, o, "TouchTrackpadGestures", "all")); formatTrackpad(s.trackpad, text); assert(!std::strcmp(text, "all"));
    assert(applySetting(s, o, "TouchShellGestures", "windows") && s.shell == Shell::Windows);
    assert(applySetting(s, o, "TouchProfile", "accessibility") && s.profile == Profile::Accessibility);
    assert(applySetting(s, o, "TouchProfile", "raw") && s.profile == Profile::Raw);
    assert(!applySetting(s, o, "TouchPosture", "tablet"));
}

static void modeOffIgnoresTouch() {
    Gestures g = with("TouchMode", "off"); uint64_t t = 1000 * ms;
    auto o = g.accept(one(10000, 10000), t);
    assert(!o.pointerCount && !o.trackpad);
    o = g.accept(Frame{}, t + 50 * ms);
    assert(!o.pointerCount && g.counters.taps == 0 && g.counters.ignored == 1);
}

static void pointerOnlyKeepsTapsDropsBridge() {
    Gestures g = with("TouchMode", "direct-pointer"); g.requested = OneFinger::Scroll; uint64_t t = 1000 * ms;
    g.accept(one(10000, 10000), t); auto o = g.accept(Frame{}, t + 50 * ms);
    assert(pressed(o) && g.counters.taps == 1);
    // Scroll mode needs the bridge: the moved finger drags instead.
    t += 2000 * ms; g.accept(one(10000, 10000), t);
    o = g.accept(one(12000, 10000), t + 8 * ms);
    assert(pressed(o) && !o.trackpad && g.counters.drags == 1);
    g.accept(Frame{}, t + 16 * ms);
    // Two fingers commit to nothing.
    t += 2000 * ms; o = land(g, t, 2, 10000, 10000);
    assert(!o.trackpad && g.state == GestureState::Blocked);
    o = g.accept(row(2, 12000, 10000), t + 8 * ms); assert(!o.trackpad);
    // The right-edge swipe needs the bridge too.
    g.accept(Frame{}, t + 16 * ms); t += 2000 * ms;
    g.accept(one(32700, 10000), t); o = g.accept(one(30000, 10000), t + 8 * ms);
    assert(!o.trackpad && g.state == GestureState::Pointer);
}

static void edgeSwipesNone() {
    Gestures g = with("TouchEdgeSwipes", "none"); uint64_t t = 1000 * ms;
    g.accept(one(32700, 10000), t); auto o = g.accept(one(30000, 10000), t + 8 * ms);
    assert(!o.trackpad && pressed(o) && g.counters.edgeSwipes == 0);
    g.accept(Frame{}, t + 16 * ms); t += 2000 * ms;
    g.accept(one(10000, 32700), t); o = g.accept(one(10000, 30000), t + 8 * ms);
    assert(pressed(o) && g.counters.edgeSwipes == 0);
}

static void zoomOffKeepsSpacing() {
    Gestures g = with("TouchTrackpadGestures", "rotate,multi"); uint64_t t = 1000 * ms;
    g.accept(two(14000, 16000, 18000, 16000), t); t += 200 * ms;
    auto o = g.timeout(t); assert(o.trackpad && o.trackpadFrame.count == 2);
    const int64_t first = spacingUm(g, o.trackpadFrame);
    // Spread to twice the spacing and turn a little: spacing stays, angle follows.
    o = g.accept(two(12000, 15000, 20000, 17000), t + 8 * ms);
    assert(o.trackpad && o.trackpadFrame.count == 2 && g.counters.filtered >= 1);
    const int64_t now = spacingUm(g, o.trackpadFrame);
    assert(now >= first - 60 && now <= first + 60);
    assert(o.trackpadFrame.contacts[1].y > o.trackpadFrame.contacts[0].y);
    // The pair's centre is the fingers' centre.
    { const int32_t sum = o.trackpadFrame.contacts[0].x + o.trackpadFrame.contacts[1].x; assert(sum >= 31999 && sum <= 32001); }
    o = g.accept(Frame{}, t + 16 * ms); assert(o.trackpad && o.trackpadFrame.count == 0);
}

static void rotateOffKeepsAngle() {
    Gestures g = with("TouchTrackpadGestures", "zoom,multi"); uint64_t t = 1000 * ms;
    g.accept(two(14000, 16000, 18000, 16000), t); t += 200 * ms; g.timeout(t);
    // Turn the pair 90 degrees while spreading: it stays horizontal, the spacing grows.
    auto o = g.accept(two(16000, 12000, 16000, 20000), t + 8 * ms);
    const Frame &f = o.trackpadFrame;
    assert(f.count == 2 && f.contacts[0].y == f.contacts[1].y && f.contacts[1].x > f.contacts[0].x);
    const int64_t s = spacingUm(g, f), want = int64_t(8000) * g.config.heightUm / 32768;
    assert(s >= want - 60 && s <= want + 60);
}

static void multiOffBlocksThreeFingers() {
    Gestures g = with("TouchTrackpadGestures", "zoom,rotate"); uint64_t t = 1000 * ms;
    auto o = land(g, t, 3, 10000, 10000);
    assert(!o.trackpad && g.state == GestureState::Blocked);
    g.accept(Frame{}, t + 8 * ms);
    // A third finger joining a two-finger gesture is not shown to macOS.
    t += 2000 * ms; o = land(g, t, 2, 10000, 10000); assert(o.trackpad && o.trackpadFrame.count == 2);
    o = g.accept(row(3, 10000, 11000), t + 8 * ms); assert(o.trackpad && o.trackpadFrame.count == 2);
}

static void accessibilityForwardsEverything() {
    Gestures g = with("TouchProfile", "accessibility"); uint64_t t = 1000 * ms;
    auto o = g.accept(one(10000, 10000), t);
    assert(o.trackpad && o.trackpadFrame.count == 1 && !o.pointerCount);
    o = g.accept(one(10100, 10000), t + 8 * ms); assert(o.trackpad && o.trackpadFrame.contacts[0].x == 10100);
    o = g.accept(Frame{}, t + 16 * ms);
    assert(o.trackpad && !o.trackpadFrame.count && !o.pointerCount && g.counters.taps == 0);
    // Edges and multi-finger frames are raw too; a pen entry empties the bridge.
    t += 2000 * ms; o = g.accept(one(32700, 10000), t); assert(o.trackpadFrame.count == 1);
    o = g.accept(row(3, 10000, 10000), t + 8 * ms); assert(o.trackpadFrame.count == 3);
    o = g.cancel(); assert(o.trackpad && !o.trackpadFrame.count && g.state == GestureState::Blocked);
    assert(g.counters.rawSequences == 2 && g.counters.edgeSwipes == 0);
    // #78 the opt-in app profile forwards the same way; direct-pointer mode keeps the standard profile.
    Gestures r = with("TouchProfile", "raw"); o = r.accept(one(5000, 5000), t);
    assert(o.trackpad && o.trackpadFrame.count == 1 && r.state == GestureState::Raw);
    assert(applySetting(r.wanted, r.requested, "TouchMode", "direct-pointer"));
    r.accept(Frame{}, t + 8 * ms); o = r.accept(one(5000, 5000), t + 2000 * ms);
    assert(!o.trackpad && r.state == GestureState::PendingOne);
}

static void settingsApplyAtNextSequence() {
    Gestures g; uint64_t t = 1000 * ms;
    g.accept(one(10000, 10000), t);
    assert(applySetting(g.wanted, g.requested, "TouchMode", "off"));
    auto o = g.accept(Frame{}, t + 50 * ms); assert(pressed(o));     // the running tap completes
    o = g.accept(one(10000, 10000), t + 2000 * ms); assert(!o.pointerCount && g.counters.ignored == 1);
}

static Gestures windows() { return with("TouchShellGestures", "windows"); }

static void threeFingersSideSwitchesApp() {
    Gestures g = windows(); uint64_t t = 1000 * ms;
    auto o = land(g, t, 3, 10000, 16000);
    assert(!o.trackpad && g.state == GestureState::ShellPending);
    // Under 10 mm nothing is decided and macOS sees nothing.
    o = g.accept(row(3, 10600, 16000), t + 8 * ms); assert(!o.trackpad && o.shell == ShellAction::None);
    o = g.accept(row(3, 12000, 16100), t + 16 * ms);
    assert(o.shell == ShellAction::AppSwitch && !o.trackpad && g.state == GestureState::Blocked);
    o = g.accept(row(3, 15000, 16100), t + 24 * ms); assert(!o.trackpad && o.shell == ShellAction::None);
    assert(g.counters.shellGestures == 1 && g.counters.shellActions == 1);
}

static void threeFingersUpIsMissionControl() {
    Gestures g = windows(); uint64_t t = 1000 * ms;
    land(g, t, 3, 10000, 20000);
    auto o = g.accept(row(3, 10000, 17000), t + 8 * ms);
    // macOS first sees the contacts where they landed, then live.
    assert(o.trackpad && o.trackpadFrame.count == 3 && o.trackpadFrame.contacts[0].y == 20000);
    o = g.accept(row(3, 10000, 15000), t + 16 * ms);
    assert(o.trackpad && o.trackpadFrame.count == 3 && o.trackpadFrame.contacts[2].y == 15000);
    o = g.accept(Frame{}, t + 24 * ms); assert(o.trackpad && !o.trackpadFrame.count && g.state == GestureState::Idle);
}

static void threeFingersDownSpreadsForDesktop() {
    Gestures g = windows(); uint64_t t = 1000 * ms;
    land(g, t, 3, 10000, 10000);
    auto o = g.accept(row(3, 10000, 13000), t + 8 * ms);
    assert(o.trackpad && o.trackpadFrame.count == 4 && g.state == GestureState::ShellSpread);
    const int32_t w0 = o.trackpadFrame.contacts[1].x - o.trackpadFrame.contacts[0].x;
    o = g.accept(row(3, 10000, 16000), t + 16 * ms);
    const int32_t w1 = o.trackpadFrame.contacts[1].x - o.trackpadFrame.contacts[0].x;
    assert(o.trackpadFrame.count == 4 && w1 > w0);
    o = g.cancel(); assert(o.trackpad && !o.trackpadFrame.count);
}

static void fourFingersSideAreThreeForSpaces() {
    Gestures g = windows(); uint64_t t = 1000 * ms;
    land(g, t, 4, 6000, 16000);
    auto o = g.accept(row(4, 9000, 16000), t + 8 * ms);
    assert(o.trackpad && o.trackpadFrame.count == 3 && o.trackpadFrame.contacts[0].x == 6000);
    o = g.accept(row(4, 11000, 16000), t + 16 * ms);
    assert(o.trackpadFrame.count == 3 && o.trackpadFrame.contacts[0].x == 11000 && o.shell == ShellAction::None);
}

static void trackpadShellKeepsMacOS() {
    Gestures g; uint64_t t = 1000 * ms;
    auto o = land(g, t, 3, 10000, 16000);
    assert(o.trackpad && o.trackpadFrame.count == 3);
    o = g.accept(row(3, 13000, 16000), t + 8 * ms); assert(o.trackpadFrame.count == 3 && o.shell == ShellAction::None);
}

static void windowsEdges() {
    Gestures g = windows(); uint64_t t = 1000 * ms;
    // S06 left edge inward: the right-edge swipe mirrored.
    g.accept(one(100, 10000), t); auto o = g.accept(one(2500, 10000), t + 8 * ms);
    assert(o.trackpad && o.trackpadFrame.count == 2 && o.trackpadFrame.contacts[0].x == 32767 - 2500 && !pressed(o));
    o = g.accept(one(4000, 10000), t + 16 * ms); assert(o.trackpadFrame.contacts[0].x == 32767 - 4000);
    o = g.accept(Frame{}, t + 24 * ms); assert(o.trackpad && !o.trackpadFrame.count);
    // S09 bottom-right corner: Control Center, no Dock move.
    t += 2000 * ms; g.accept(one(30000, 32700), t); o = g.accept(one(30000, 30000), t + 8 * ms);
    assert(o.shell == ShellAction::ControlCenter && !o.pointerCount);
    g.accept(Frame{}, t + 16 * ms);
    // S08 a short bottom swipe only reveals the Dock; S07 a long one opens the launcher.
    t += 2000 * ms; g.accept(one(10000, 32700), t); o = g.accept(one(10000, 30500), t + 8 * ms);
    assert(o.pointerCount == 1 && o.pointer[0].y == 32767 && o.shell == ShellAction::None);
    o = g.accept(one(10000, 28000), t + 16 * ms); assert(o.shell == ShellAction::None);
    o = g.accept(one(10000, 25000), t + 24 * ms); assert(o.shell == ShellAction::Launcher);
    o = g.accept(one(10000, 20000), t + 32 * ms); assert(o.shell == ShellAction::None);
    assert(g.counters.shellActions == 2);
}

// #82 a display turned 90 degrees clockwise: the panel's top-right is the screen's
// top-left, thresholds follow the turned axes, and the pen and its tilt turn too.
static void rotationMapsContactsAndPen() {
    Gestures g = with("TouchRotation", "90"); uint64_t t = 1000 * ms;
    const GestureConfig base = g.config;
    g.accept(one(32767, 0), t); auto o = g.accept(Frame{}, t + 50 * ms);
    assert(o.pointerCount == 3 && o.pointer[1].x == 0 && o.pointer[1].y == 0);
    assert(g.config.slopX == base.slopY && g.config.widthUm == base.heightUm && g.configRotation == 90);
    // The screen's right edge is the panel's bottom edge: an inward swipe there is S05.
    t += 2000 * ms; g.accept(one(10000, 32700), t); o = g.accept(one(10000, 30000), t + 8 * ms);
    assert(o.trackpad && g.state == GestureState::EdgeSwipe);
    g.accept(Frame{}, t + 16 * ms);
    // Back to 0 at the next sequence: the thresholds return.
    assert(applySetting(g.wanted, g.requested, "TouchRotation", "0"));
    t += 2000 * ms; g.accept(one(1000, 1000), t); assert(g.config.slopX == base.slopX && g.configRotation == 0);
    Pen p{}; p.range = true; p.x = 65535; p.y = 0; p.hasTiltX = true; p.tiltX = 30 * 65536;
    Pen r = rotatePen(p, 90);
    assert(r.x == 0 && r.y == 0 && r.hasTiltY && !r.hasTiltX && r.tiltY == -30 * 65536);
    r = rotatePen(p, 270); assert(r.x == 65535 && r.y == 65535 && r.tiltY == 30 * 65536);
    r = rotatePen(p, 180); assert(r.x == 0 && r.y == 65535 && r.tiltX == -30 * 65536);
    TouchSettings s; OneFinger f = OneFinger::Pointer; assert(!applySetting(s, f, "TouchRotation", "45"));
}

// The registry readout keeps every setting a string after the counters publish
// (TouchEdgeSwipes once read back as the edge-swipe counter).
struct Registry {
    std::map<std::string, std::string> texts; std::map<std::string, unsigned long long> numbers;
    void text(const char *k, const char *v) { numbers.erase(k); texts[k] = v; }
    void number(const char *k, unsigned long long v, unsigned) { texts.erase(k); numbers[k] = v; }
};
static void settingsReadBackAfterCounters() {
    const char *const applied[][2] = {
        {"TouchMode", "direct-pointer"}, {"TouchOneFingerDrag", "scroll"}, {"TouchEdgeSwipes", "none"},
        {"TouchTrackpadGestures", "zoom,multi"}, {"TouchShellGestures", "windows"},
        {"TouchProfile", "accessibility"}, {"TouchRotation", "270"}};
    Gestures g; Registry r;
    for (auto &kv : applied) assert(applySetting(g.wanted, g.requested, kv[0], kv[1]));
    g.counters.edgeSwipes = 3; g.counters.shellGestures = 2; g.counters.gestures = 5;
    g.counters.edgeTop = 0; g.counters.edgeBottom = 1; g.counters.edgeLeft = 0; g.counters.edgeRight = 2;
    publishGestures(g, r); publishGestures(g, r);
    assert(r.numbers["TouchEdgeSwipeTop"] == 0 && r.numbers["TouchEdgeSwipeBottom"] == 1);
    assert(r.numbers["TouchEdgeSwipeLeft"] == 0 && r.numbers["TouchEdgeSwipeRight"] == 2);
    assert(r.numbers.count("TouchEdgeSwipeTopRight"));
    for (auto &kv : applied) assert(r.texts.count(kv[0]) && r.texts[kv[0]] == kv[1] && !r.numbers.count(kv[0]));
    assert(r.numbers["TouchEdgeSwipeCount"] == 3 && r.numbers["TouchShellGestureCount"] == 2);
}

static void relativeModeKeepsSettingsAndSequenceOwnership() {
    Gestures g = with("TouchMode", "trackpad");
    assert(applySetting(g.wanted, g.requested, "TouchOneFingerDrag", "scroll"));
    assert(applySetting(g.wanted, g.requested, "TouchEdgeSwipes", "none"));
    auto o = g.accept(one(32600, 10000), 0);
    assert(o.trackpad && o.trackpadFrame.count == 1 && !o.pointerCount);
    o = g.accept(one(30000, 10000), 10 * ms);
    assert(o.trackpad && o.trackpadFrame.count == 1 && !o.pointerCount);
    // Changing mode mid-contact keeps the existing owner until all-up.
    assert(applySetting(g.wanted, g.requested, "TouchMode", "direct-pointer"));
    o = g.accept(row(5, 10000, 10000), 20 * ms);
    assert(o.trackpad && o.trackpadFrame.count == 5 && !o.pointerCount);
    o = g.accept(Frame{}, 30 * ms); assert(o.trackpad && !o.trackpadFrame.count && !o.pointerCount);
    g.accept(one(10000, 10000), 40 * ms);
    o = g.accept(Frame{}, 50 * ms); assert(pressed(o) && !o.trackpad);
    assert(g.wanted.mode == TouchMode::PointerOnly && g.requested == OneFinger::Scroll && !g.wanted.edgeSwipes);
    assert(applySetting(g.wanted, g.requested, "TouchMode", "trackpad"));
    for (unsigned n = 2; n <= 5; ++n) {
        o = g.accept(row(n, 10000, 10000), (100 + n * 20) * ms);
        assert(o.trackpad && o.trackpadFrame.count == n && !o.pointerCount);
        o = g.accept(Frame{}, (110 + n * 20) * ms); assert(o.trackpad && !o.pointerCount);
    }
}

static void relativeMultiUsesExistingShapeAndShellRoutes() {
    Gestures g = with("TouchMode", "trackpad");
    g.wanted.trackpad = 0; // no zoom, rotation or extra fingers
    auto o = g.accept(two(10000, 10000, 12000, 10000), 0);
    assert(o.trackpad && o.trackpadFrame.count == 2 && !o.pointerCount);
    o = g.accept(two(9000, 9000, 15000, 13000), 10 * ms);
    assert(o.trackpad && !o.pointerCount);
    assert(o.trackpadFrame.contacts[1].x - o.trackpadFrame.contacts[0].x == 2000);
    assert(o.trackpadFrame.contacts[1].y == o.trackpadFrame.contacts[0].y);
    assert(g.counters.filtered >= 2);
    // An added third finger still exposes only the committed pair (existing shape).
    o = g.accept(row(3, 10000, 10000), 20 * ms);
    assert(o.trackpad && o.trackpadFrame.count == 2 && !o.pointerCount);
    g.accept(Frame{}, 30 * ms);
    // A sequence starting with three fingers is disabled by the multi mask.
    o = g.accept(row(3, 10000, 10000), 40 * ms);
    assert(o.trackpad && !o.trackpadFrame.count && !o.pointerCount && g.state == GestureState::Blocked);
    g.accept(Frame{}, 50 * ms);
    g.wanted.trackpad = TrackpadAll;
    g.accept(two(10000, 10000, 12000, 10000), 60 * ms);
    g.accept(two(11000, 10000, 13000, 10000), 70 * ms);
    o = g.accept(two(12000, 10200, 14000, 10200), 80 * ms);
    assert(o.trackpad && !o.pointerCount && g.rail == Rail::Horizontal && o.trackpadFrame.contacts[0].y == 10000);
    g.accept(Frame{}, 90 * ms); g.wanted.shell = Shell::Windows;
    o = g.accept(row(3, 10000, 10000), 100 * ms);
    assert(o.trackpad && !o.trackpadFrame.count && !o.pointerCount && g.state == GestureState::ShellPending);
    o = g.accept(row(3, 14000, 10000), 110 * ms);
    assert(o.shell == ShellAction::AppSwitch && !o.pointerCount);
    g.accept(Frame{}, 120 * ms);
    g.accept(row(4, 10000, 10000), 130 * ms);
    o = g.accept(row(4, 14000, 10000), 140 * ms);
    assert(o.trackpad && o.trackpadFrame.count == 3 && !o.pointerCount && g.state == GestureState::ShellForward);
    g.accept(Frame{}, 150 * ms);
    g.accept(row(3, 10000, 10000), 160 * ms);
    o = g.accept(row(3, 10000, 14000), 170 * ms);
    assert(o.trackpad && o.trackpadFrame.count == 4 && !o.pointerCount && g.state == GestureState::ShellSpread);
    g.accept(Frame{}, 180 * ms);
    // Accessibility/raw profiles continue to bypass standard gesture shaping.
    for (auto profile : {Profile::Accessibility, Profile::Raw}) {
        g.wanted.profile = profile; g.wanted.trackpad = 0;
        o = g.accept(row(3, 10000, 10000), 200 * ms);
        assert(o.trackpad && o.trackpadFrame.count == 3 && !o.pointerCount && g.state == GestureState::Raw);
        g.accept(Frame{}, 210 * ms);
    }
}

int main() {
    relativeMultiUsesExistingShapeAndShellRoutes();
    relativeModeKeepsSettingsAndSequenceOwnership();
    settingsReadBackAfterCounters();
    settingsParse();
    rotationMapsContactsAndPen();
    modeOffIgnoresTouch();
    pointerOnlyKeepsTapsDropsBridge();
    edgeSwipesNone();
    zoomOffKeepsSpacing();
    rotateOffKeepsAngle();
    multiOffBlocksThreeFingers();
    accessibilityForwardsEverything();
    settingsApplyAtNextSequence();
    threeFingersSideSwitchesApp();
    threeFingersUpIsMissionControl();
    threeFingersDownSpreadsForDesktop();
    fourFingersSideAreThreeForSpaces();
    trackpadShellKeepsMacOS();
    windowsEdges();
    std::puts("PASS touch settings: mode, edges, zoom/rotate/multi filters, accessibility profile, Windows shell routes");
}
