// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "TouchFrames.hpp"
#include "TouchOutput.hpp"
#include "TouchBindings.hpp"

namespace BigSurfTouch {

// #474: the display wrangler's power state (IOPMrootDomain displayWranglerNotification:
// 4 on, 3 dim, 2 and below asleep). Written by the wrangler's PM callbacks, read on the
// work loop before each frame; the properties are published when the state changes.
struct DisplayPower {
    static constexpr unsigned long sleepState = 2;
    uint8_t asleep = 0; uint32_t state = 0xffffffffu;
    // Returns true when the state differs from the one held.
    bool set(uint32_t newState) {
        bool changed = __atomic_load_n(&state, __ATOMIC_RELAXED) != newState;
        __atomic_store_n(&state, newState, __ATOMIC_RELAXED);
        __atomic_store_n(&asleep, uint8_t(newState <= sleepState), __ATOMIC_RELEASE);
        return changed;
    }
    bool isAsleep() const { return __atomic_load_n(&asleep, __ATOMIC_ACQUIRE) != 0; }
    template <class Sink> void publish(Sink &sink) const {
        sink.flag("TouchDisplayAsleep", isAsleep());
        sink.number("TouchWranglerState", __atomic_load_n(&state, __ATOMIC_RELAXED));
    }
};

// Arbitrates each touch sequence BEFORE any irreversible output, then gives it to
// exactly one emitter until genuine all-up:
//  - one finger: absolute pointer tap, drag, press-and-hold secondary click;
//  - one finger from the right or left edge inward: Notification Center (as the
//    trackpad's two-finger right-edge swipe; the left one mirrored); from the
//    bottom edge upward: the cursor goes to the bottom edge so an auto-hidden
//    Dock appears; from the top edge downward: Mission Control, or Control
//    Center from its right fifth (user agent);
//  - hold one finger and tap another: secondary click at the held finger;
//  - two or more fingers: forwarded to the trackpad bridge, so the macOS
//    multitouch recognizers deliver scroll/momentum, magnify, rotate and the
//    three/four-finger system swipes; a short motionless two-finger tap is a
//    secondary click at the contacts' centre. A two-finger pan rails to the
//    axis it starts along until it drifts off it by a breakout distance (#608).
//  - A6 a 3-5 finger count with a swipe or pinch row is held until the centre
//    moves 10 mm or the mean radius changes 8 mm, then fires its row or is
//    replayed from where it landed; a count with a tap row waits up to 350 ms
//    for the lift. A count with no row goes to macOS at commit as before.
// One-finger drag (OneFinger, driver key TouchOneFingerDrag):
//  - Pointer (default): a moved finger is a primary-button drag (desktop).
//  - Scroll (tablet): a moved finger scrolls. The bridge receives two contacts
//    following the finger, so macOS's own two-finger scroll supplies the scroll
//    phases and the momentum from the release velocity. Press-and-hold, then
//    move, is the primary-button drag (move, select); hold and lift is the
//    secondary click. During the momentum after a flick, a fresh one-finger
//    touch only stops it (the bridge sees contacts land), never clicks.
// While the display is asleep the first touch only wakes it (pointer move, no
// button) and the rest of that sequence is ignored.
// Times are monotonic nanoseconds. Coordinates are the 0..32767 logical range.
struct GestureConfig {
    // Panel 274.6 x 183.1 mm (13" 3:2). Slop ~3 mm, double-tap radius ~8 mm.
    int32_t slopX = 358, slopY = 537;
    int32_t doubleTapX = 955, doubleTapY = 1432;
    uint64_t holdNs = 550000000ull;        // press-and-hold -> secondary click
    uint64_t chordCommitNs = 180000000ull; // motionless 2+ fingers -> gesture
    uint64_t chordTapNs = 350000000ull;    // two-finger tap upper bound
    uint64_t doubleTapNs = 500000000ull;
    uint64_t relativeTapNs = 350000000ull; // TouchMode trackpad: a still lift this soon is a tap
    // Edge bands ~5 mm from each edge (edgeX left/right, edgeY top/bottom).
    int32_t edgeX = 600, edgeY = 895;
    // Panel size for release velocity in micrometres per second.
    int64_t widthUm = 274600, heightUm = 183100;
    int64_t flickUmPerS = 100000;          // 100 mm/s at lift starts momentum
    uint64_t inertiaNs = 1500000000ull;    // a touch this soon after a flick stops it
    // #79 Windows shell: 3+ fingers travel ~10 mm before the direction is read
    // (the edge zones and the launcher's 40 mm are binding rows, TouchBindings.hpp).
    int32_t shellX = 1194, shellY = 1790;
    // A6 a custom table's held count is a pinch once the contacts' mean distance from
    // their centre changes this much before the centre moves shellX/Y.
    int64_t pinchUm = 8000;
    // #608 rails (T07): once the pair's centre leaves the slop, a pan at least twice
    // as long on one axis as on the other locks to that axis; drifting 10 mm off the
    // rail breaks out to a free pan for the rest of the sequence.
    int64_t railBreakoutUm = 10000;
    // Thresholds in millimetres, converted with the digitizer's own physical size.
    static GestureConfig forPanel(int64_t wUm, int64_t hUm) {
        GestureConfig c;
        if (wUm < 50000 || hUm < 50000 || wUm > 1000000 || hUm > 1000000) return c;
        c.slopX = units(3000, wUm); c.slopY = units(3000, hUm);
        c.doubleTapX = units(8000, wUm); c.doubleTapY = units(8000, hUm);
        c.edgeX = units(5000, wUm); c.edgeY = units(5000, hUm);
        c.shellX = units(10000, wUm); c.shellY = units(10000, hUm);
        c.widthUm = wUm; c.heightUm = hUm;
        return c;
    }
    static int32_t units(int64_t um, int64_t spanUm) { return int32_t(32768 * um / spanUm); }
    // The same thresholds with the screen's axes swapped (display turned 90 or 270).
    GestureConfig swapped() const {
        GestureConfig c = *this;
        c.slopX = slopY; c.slopY = slopX; c.doubleTapX = doubleTapY; c.doubleTapY = doubleTapX;
        c.edgeX = edgeY; c.edgeY = edgeX; c.shellX = shellY; c.shellY = shellX;
        c.widthUm = heightUm; c.heightUm = widthUm;
        return c;
    }
};

// The touch X/Y physical extent from the descriptor (HID 1.11 6.2.2.7: unit 0x11
// is SI linear centimetres, 0x13 English linear inches, scaled by 10^exponent).
inline bool touchExtentUm(const Descriptor &d, int64_t &wUm, int64_t &hUm) {
    wUm = hUm = 0;
    for (unsigned i = 0; i < d.fieldCount; ++i) {
        const Field &f = d.fields[i];
        if (f.kind != Kind::Touch || (f.role != Role::X && f.role != Role::Y)) continue;
        int64_t &out = f.role == Role::X ? wUm : hUm;
        if (out) continue;
        int64_t v = int64_t(f.physicalMax) - f.physicalMin, scale;
        if (v <= 0) return false;
        if (f.unit == 0x11) scale = 10000; else if (f.unit == 0x13) scale = 25400; else return false;
        v *= scale;
        for (int e = f.exponent; e > 0; --e) v *= 10;
        for (int e = f.exponent; e < 0; ++e) v /= 10;
        out = v;
    }
    return wUm > 0 && hUm > 0;
}

// Release velocity of one tracked point, from the last 60 ms of samples. Every
// report adds a sample, unchanged positions included, so a finger that stopped
// before lifting has none; nothing reported for 50 ms before the lift is a rest.
struct Velocity {
    static constexpr unsigned size = 16;
    struct Sample { uint64_t t; int32_t x, y; } s[size]{};
    unsigned head = 0, n = 0;
    void reset() { head = n = 0; }
    void add(uint64_t t, int32_t x, int32_t y) {
        s[(head + n) % size] = Sample{t, x, y};
        if (n == size) head = (head + 1) % size; else ++n;
    }
    // Panel units per second; false when there is no usable motion.
    bool release(uint64_t now, int64_t &vx, int64_t &vy) const {
        vx = vy = 0;
        if (n < 2) return false;
        const Sample &last = s[(head + n - 1) % size];
        if (now < last.t || now - last.t > 50000000ull) return false;
        const Sample *first = &last;
        for (unsigned i = n; i-- > 0;) {
            const Sample &c = s[(head + i) % size];
            if (last.t - c.t > 60000000ull) break;
            first = &c;
        }
        const uint64_t dt = last.t - first->t;
        if (dt < 16000000ull) return false;
        vx = (int64_t(last.x) - first->x) * 1000000000ll / int64_t(dt);
        vy = (int64_t(last.y) - first->y) * 1000000000ll / int64_t(dt);
        return true;
    }
};

enum class OneFinger : uint8_t { Pointer, Scroll };

// #56/#640 TouchMode: what the touchscreen drives.
//  Gestures    "direct-pointer+trackpad-gestures": pointer plus the trackpad bridge;
//  PointerOnly "direct-pointer": taps, drags and secondary clicks only, nothing
//              reaches the bridge (no scroll, magnify, rotate, swipes, edges);
//  Off         "off": touch is ignored (the pen is not affected).
//  Trackpad    "trackpad": all contacts through VoodooInput; macOS owns pointer
//              acceleration and tap-to-click, with no direct-pointer output.
enum class TouchMode : uint8_t { Gestures, PointerOnly, Off, Trackpad };
// #79 TouchShellGestures: "trackpad" hands 3+ finger sequences to macOS as they
// are, so System Settings > Trackpad decides; "windows" reads the direction first
// and gives the Windows 11 touch shell's meaning (shellRoute).
enum class Shell : uint8_t { Trackpad, Windows };
// #81 TouchProfile: "accessibility" forwards every contact, one finger included,
// to the bridge, so VoiceOver's Trackpad Commander reads the touchscreen; no tap,
// click, edge or shell gesture of the standard profile is produced meanwhile.
// "raw" (#78 T22/T23) does the same for an opt-in app that reads every contact as
// an NSTouch (allowedTouchTypes indirect); the touch agent selects it while such
// an app is frontmost.
enum class Profile : uint8_t { Standard, Accessibility, Raw };
// #76 TouchTrackpadGestures: which two-finger components and finger counts the
// bridge sees. A component that is off is removed from the contacts (the pair
// keeps its first spacing or its first angle), so macOS never recognises it.
enum : uint8_t { TrackpadZoom = 1, TrackpadRotate = 2, TrackpadMulti = 4,
                 TrackpadAll = TrackpadZoom | TrackpadRotate | TrackpadMulti };

// Actions the kernel cannot express as trackpad contacts; the user agent
// (bigsurf-touch-keyboard) performs them on the adapter's interest message.
enum class ShellAction : uint8_t { None, AppSwitch, Launcher, ControlCenter, MissionControl };

struct TouchSettings {
    TouchMode mode = TouchMode::Gestures;
    bool edgeSwipes = true;                // TouchEdgeSwipes "trackpad" | "none"
    uint8_t trackpad = TrackpadAll;
    Shell shell = Shell::Trackpad;
    Profile profile = Profile::Standard;
    // #82 TouchRotation: the built-in display's rotation, degrees clockwise as
    // CGDisplayRotation reports it (the touch agent sets it). Contacts and the pen
    // are turned into the rotated screen's frame before anything else.
    uint16_t rotation = 0;
};

// Panel point (x, y) in 0..32767 to the rotated screen's 0..32767. The image is
// turned clockwise by `degrees`: at 90 the screen's top-left is the panel's
// top-right, so screen (u, v) = (y, 1 - x).
inline void rotatePoint(uint16_t degrees, int32_t max, int32_t &x, int32_t &y) {
    const int32_t px = x, py = y;
    if (degrees == 90) { x = py; y = max - px; }
    else if (degrees == 180) { x = max - px; y = max - py; }
    else if (degrees == 270) { x = max - py; y = px; }
}
inline Frame rotateFrame(const Frame &in, uint16_t degrees) {
    Frame f = in;
    for (unsigned i = 0; i < f.count; ++i) rotatePoint(degrees, 32767, f.contacts[i].x, f.contacts[i].y);
    return f;
}
// The pen's 0..65535 position and its tilt (degrees 16.16, X right, Y down) turn the same way.
inline Pen rotatePen(const Pen &in, uint16_t degrees) {
    Pen p = in;
    rotatePoint(degrees, 65535, p.x, p.y);
    const int32_t tx = p.tiltX, ty = p.tiltY; const bool hx = p.hasTiltX, hy = p.hasTiltY;
    if (degrees == 90) { p.tiltX = ty; p.tiltY = -tx; p.hasTiltX = hy; p.hasTiltY = hx; }
    else if (degrees == 180) { p.tiltX = -tx; p.tiltY = -ty; }
    else if (degrees == 270) { p.tiltX = -ty; p.tiltY = tx; p.hasTiltX = hy; p.hasTiltY = hx; }
    return p;
}

inline bool equal(const char *a, const char *b) {
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}
// TouchTrackpadGestures value: "all", "none", or a comma list of zoom, rotate, multi.
inline bool parseTrackpad(const char *v, uint8_t &mask) {
    if (equal(v, "all")) { mask = TrackpadAll; return true; }
    if (equal(v, "none")) { mask = 0; return true; }
    uint8_t m = 0;
    while (*v) {
        char word[8]; unsigned n = 0;
        while (*v && *v != ',') { if (n == sizeof(word) - 1) return false; word[n++] = *v++; }
        word[n] = 0;
        if (*v == ',') { ++v; if (!*v) return false; }
        if (equal(word, "zoom")) m |= TrackpadZoom;
        else if (equal(word, "rotate")) m |= TrackpadRotate;
        else if (equal(word, "multi")) m |= TrackpadMulti;
        else return false;
    }
    if (!m) return false;
    mask = m; return true;
}
// Writes the canonical TouchTrackpadGestures string (at least 18 bytes).
inline void formatTrackpad(uint8_t mask, char *out) {
    if (mask == TrackpadAll) { const char s[] = "all"; for (unsigned i = 0; i < sizeof(s); ++i) out[i] = s[i]; return; }
    if (!mask) { const char s[] = "none"; for (unsigned i = 0; i < sizeof(s); ++i) out[i] = s[i]; return; }
    const char *names[] = {"zoom", "rotate", "multi"};
    unsigned n = 0;
    for (unsigned b = 0; b < 3; ++b) if (mask & (1u << b)) {
        if (n) out[n++] = ',';
        for (const char *p = names[b]; *p; ++p) out[n++] = *p;
    }
    out[n] = 0;
}
// One driver setting (key, value) from setProperties. Returns false for an
// unknown key or value; nothing changes then.
inline bool applySetting(TouchSettings &s, OneFinger &oneFinger, const char *key, const char *v) {
    if (equal(key, "TouchOneFingerDrag")) {
        if (equal(v, "pointer")) oneFinger = OneFinger::Pointer;
        else if (equal(v, "scroll")) oneFinger = OneFinger::Scroll;
        else return false;
    } else if (equal(key, "TouchMode")) {
        if (equal(v, "direct-pointer+trackpad-gestures")) s.mode = TouchMode::Gestures;
        else if (equal(v, "direct-pointer")) s.mode = TouchMode::PointerOnly;
        else if (equal(v, "off")) s.mode = TouchMode::Off;
        else if (equal(v, "trackpad")) s.mode = TouchMode::Trackpad;
        else return false;
    } else if (equal(key, "TouchEdgeSwipes")) {
        if (equal(v, "trackpad")) s.edgeSwipes = true;
        else if (equal(v, "none")) s.edgeSwipes = false;
        else return false;
    } else if (equal(key, "TouchTrackpadGestures")) {
        return parseTrackpad(v, s.trackpad);
    } else if (equal(key, "TouchShellGestures")) {
        if (equal(v, "trackpad")) s.shell = Shell::Trackpad;
        else if (equal(v, "windows")) s.shell = Shell::Windows;
        else return false;
    } else if (equal(key, "TouchRotation")) {
        if (equal(v, "0")) s.rotation = 0;
        else if (equal(v, "90")) s.rotation = 90;
        else if (equal(v, "180")) s.rotation = 180;
        else if (equal(v, "270")) s.rotation = 270;
        else return false;
    } else if (equal(key, "TouchProfile")) {
        if (equal(v, "standard")) s.profile = Profile::Standard;
        else if (equal(v, "accessibility")) s.profile = Profile::Accessibility;
        else if (equal(v, "raw")) s.profile = Profile::Raw;
        else return false;
    } else return false;
    return true;
}
inline const char *modeName(TouchMode m) {
    return m == TouchMode::Trackpad ? "trackpad" : m == TouchMode::Off ? "off" : m == TouchMode::PointerOnly ? "direct-pointer" : "direct-pointer+trackpad-gestures";
}

struct GestureOutput {
    BigSurfTouchOutput::Event pointer[4]{};
    unsigned pointerCount = 0;
    bool trackpad = false;  // forward trackpadFrame to the bridge
    Frame trackpadFrame{};
    // TouchMode trackpad: trackpadFrame is the lift of a still one-finger tap. The
    // touchscreen has no button, so the bridge presses its physical button on the
    // last contacts unless macOS's own tap-to-click (Clicking) already clicks.
    bool trackpadTap = false;
    ShellAction shell = ShellAction::None;
    uint64_t binding = 0;   // A5 the 0x586 word of a fired agent row (bindingWord); 0 = none
    uint64_t deadline = 0;  // absolute ns for timeout(); 0 = none
    bool reveal = false;    // A12 the pointer events are a target reveal's (or its return)
    void add(int32_t x, int32_t y, uint32_t buttons) {
        if (pointerCount == 4) return;
        auto &e = pointer[pointerCount++];
        e = BigSurfTouchOutput::Event{};
        e.x = x; e.y = y; e.buttons = buttons;
    }
};

enum class GestureState : uint8_t { Idle, PendingOne, Pointer, PendingChord, Trackpad, EdgeSwipe, Blocked,
                                    Scroll, Held, Interrupt, Raw, ShellPending, ShellForward, ShellSpread,
                                    BottomEdge, Relative };
// BottomEdge: an edge zone reserved the sequence and waits for its next travel
// stage (the windows bottom edge's launcher at 40 mm), on any edge; A11 also for its
// hold stage's rest and for the lift that fires a short stage held back for the hold.

struct GestureCounters {
    uint32_t taps = 0, drags = 0, holds = 0, chordTaps = 0, pressTaps = 0, gestures = 0, edgeSwipes = 0, cancels = 0;
    uint32_t scrolls = 0, flicks = 0, interrupts = 0, wakeTouches = 0;
    uint32_t relativeTaps = 0;     // TouchMode trackpad taps handed to the bridge (it clicks or macOS does)
    // #82 edge swipes by the edge they started from, as the user sees the screen:
    // beginEdge runs on frames rotateFrame has already turned by TouchRotation, so
    // top/bottom/left/right are the rotated screen's edges, not the panel's. Their
    // sum is edgeSwipes.
    uint32_t edgeTop = 0, edgeBottom = 0, edgeLeft = 0, edgeRight = 0;
    uint32_t edgeTopRight = 0;  // the top swipes from its right fifth (Control Center), within edgeTop
    uint32_t cornerSwipes = 0;  // A8 diagonal swipes that a corner row took (not within edgeSwipes)
    // #807 the last edge swipe: where its first contact landed, in the same rotated
    // 0..32767 frame the zone was decided in (the panel's own at TouchRotation 0),
    // and the zone it was counted in.
    int32_t lastEdgeStartX = -1, lastEdgeStartY = -1;
    const char *lastEdgeZone = "none";
    uint32_t bindingFires = 0;     // A4 binding rows fired (each travel stage counts)
    uint32_t lastBindingRow = 0;   // the last row fired, 0 before the first
    uint32_t reveals = 0, revealReturns = 0; // A12 pointer-target fires: to the target, and back to the finger
    int32_t lastRevealX = -1, lastRevealY = -1; // A12 where the last of them put the pointer (rotated frame)
    uint32_t bindingsRejected = 0; // A5 TouchBindings writes refused (malformed or outside the limits)
    uint32_t lastGestureFingers = 0;  // A6 fingers of the last multi-finger gesture (commit, swipe/pinch decision or tap row)
    uint32_t bindingPassThroughs = 0; // A6 held sequences whose direction had no row, replayed to macOS
    uint32_t bindingHoldLastUs = 0;   // A6 the last hold, from commit to the direction being read
    uint32_t shellGestures = 0;    // #79 3+ finger sequences given a Windows shell meaning
    uint32_t shellActions = 0;     // #79 actions handed to the user agent
    uint64_t directPointerEvents = 0; // pointer output dispatched by the adapter (all routes)
    uint32_t rawSequences = 0;     // #81 sequences forwarded whole (accessibility profile)
    uint32_t ignored = 0;          // sequences dropped by TouchMode off
    uint32_t filtered = 0;         // #76 two-finger frames with zoom or rotation removed
    uint64_t lastTapNs = 0;        // time of the last one-finger tap (the on-screen keyboard agent reads it)
    uint32_t releaseUmPerS = 0;    // speed of the last scroll release
    uint32_t railLocks = 0;        // #608 two-finger pans locked to an axis
    uint32_t railBreakouts = 0;    // #608 locked pans that broke out
    uint32_t dragExtraContacts = 0; // #612 contacts that landed during a one-finger pointer drag (ignored
                                    // here; the selection agent cancels a handle drag on them)
};

enum class Rail : uint8_t { Undecided, Horizontal, Vertical, Free };

struct Gestures {
    GestureConfig config{};
    GestureState state = GestureState::Idle;
    GestureCounters counters{};
    uint32_t primaryId = 0;
    int32_t startX = 0, startY = 0, lastX = 0, lastY = 0;
    uint64_t startNs = 0, chordNs = 0;
    bool pressAnchor = false; // chord began with the first finger already down
    // Chord bookkeeping: first position of every contact seen in this sequence.
    Contact origin[maxContacts]{};
    unsigned originCount = 0, peakCount = 0;
    bool chordMoved = false;
    Frame latest{};
    bool haveTap = false;
    int32_t tapX = 0, tapY = 0;
    uint64_t tapNs = 0;
    // The mode a new sequence takes; the running one keeps its own.
    OneFinger requested = OneFinger::Pointer, oneFinger = OneFinger::Pointer;
    // Set by the adapter from the display wrangler before each frame.
    bool displayAsleep = false;
    Velocity velocity{};
    bool flickable = false;   // the trackpad sequence stayed at two contacts
    uint64_t inertiaUntil = 0;
    // Settings a new sequence takes (setProperties) and the running one's copy.
    TouchSettings wanted{}, active{};
    // #76: the two-finger pair and its vector when the gesture committed.
    uint32_t pairA = 0, pairB = 0;
    int32_t pairDx = 0, pairDy = 0;
    // #608: the pair's centre the rail is decided from, the locked axis coordinate,
    // and the offset applied to the pair (held after a breakout, so nothing jumps).
    Rail rail = Rail::Undecided;
    int32_t railX = 0, railY = 0, railAt = 0, railOffX = 0, railOffY = 0;
    // #79: centre the shell direction is measured from, and the contacts forwarded.
    int32_t shellX = 0, shellY = 0;
    unsigned shellFingers = 0;
    int64_t shellRadius = 0;  // A6 mean distance of the held contacts from shellX/Y, micrometres
    uint64_t heldSinceNs = 0; // A6 when the held sequence committed
    uint32_t forwardIds[maxContacts]{};
    unsigned forwardCount = 0;
    bool edgeMirror = false;  // left-edge swipe replayed as the right-edge one
    unsigned pointerContacts = 1; // #612 contacts down in the last Pointer frame
    // A4 the binding rows the running sequence is classified with, and the next travel
    // stage still to fire of the edge zone (or A8 corner) the sequence reserved.
    BindingView bindings{};
    // A5 the custom table written (TouchBindings) and the copy sequences use.
    BindingTable custom{}, latched{};
    const BindingRow *edgeNext = nullptr;
    // A11 the zone's hold stage still to fire, the short stage the lift fires, and
    // where and since when the finger rests past the hold stage's travel.
    const BindingRow *edgeHold = nullptr, *edgeLift = nullptr;
    bool resting = false;
    int32_t restX = 0, restY = 0;
    uint64_t restNs = 0;
    // A12 the target the last reveal put the pointer on (0 none), whether another
    // pointer output came after it (the latch clears at the next sequence), and a
    // return that keeps the pointer on the finger until the lift.
    uint8_t revealed = 0;
    bool pointerSinceReveal = false, following = false;

    uint16_t configRotation = 0;  // rotation the axes of config follow

    GestureOutput accept(const Frame &input, uint64_t now) { GestureOutput out = classify(input, now); latch(out); return out; }
    GestureOutput classify(const Frame &input, uint64_t now) {
        GestureOutput out;
        if (!valid(input)) { cancelInto(out); return out; }
        if (state == GestureState::Idle && input.count) {
            // A12 a pointer output since the last reveal, in an earlier sequence, ends its latch.
            if (pointerSinceReveal) { revealed = 0; pointerSinceReveal = false; }
            following = false;
            active = wanted;
            const bool turned = active.rotation == 90 || active.rotation == 270;
            if (turned != (configRotation == 90 || configRotation == 270)) config = config.swapped();
            configRotation = active.rotation;
            if (latched.serial != custom.serial) latched = custom;
            if (latched.count) { bindings.rows = latched.rows; bindings.count = latched.count; }
            else bindings = builtinBindings(active.shell == Shell::Windows);
        }
        // Release a relative sequence before its axes change or the display sleeps.
        // The other modes retain their sequence-latched settings.
        if (active.mode == TouchMode::Trackpad && state != GestureState::Idle &&
            state != GestureState::Blocked && (displayAsleep || wanted.rotation != active.rotation ||
            (input.count && !find(input, primaryId)))) {
            cancelInto(out); return out;
        }
        const Frame frame = rotateFrame(input, active.rotation);
        const bool empty = frame.count == 0;
        // A confidence-filtered empty frame is NOT a lift: never a tap or click.
        if (empty && frame.hasSuppressedContact) { cancelInto(out); return out; }
        switch (state) {
        case GestureState::Idle: {
            if (empty) return out;
            // Scrolling one finger needs the bridge, which only the gesture mode has.
            oneFinger = active.mode == TouchMode::Gestures ? requested : OneFinger::Pointer;
            const bool coasting = oneFinger == OneFinger::Scroll && inertiaUntil && now < inertiaUntil;
            inertiaUntil = 0;
            if (active.mode == TouchMode::Off) { ++counters.ignored; haveTap = false; state = GestureState::Blocked; return out; }
            if (displayAsleep) {
                // Wake only: a pointer move counts as user activity, a click would
                // land on whatever is under the finger.
                int32_t x, y; centre(frame, x, y);
                if (active.mode != TouchMode::Trackpad) out.add(x, y, 0);
                ++counters.wakeTouches; haveTap = false;
                state = GestureState::Blocked; return out;
            }
            if (active.mode == TouchMode::Trackpad) {
                primaryId = frame.contacts[0].id;
                startX = lastX = frame.contacts[0].x; startY = lastY = frame.contacts[0].y; startNs = now;
                originCount = 0; peakCount = 0; chordMoved = false; track(frame); haveTap = false;
                if (active.profile != Profile::Standard) {
                    ++counters.rawSequences; out.trackpad = true; out.trackpadFrame = frame;
                    state = GestureState::Raw; return out;
                }
                if (frame.count >= 2) { commit(frame, now, out); return out; }
                out.trackpad = true; out.trackpadFrame = frame;
                state = GestureState::Relative; return out;
            }
            if (active.profile != Profile::Standard && active.mode == TouchMode::Gestures) {
                // VoiceOver's Trackpad Commander, or the opt-in app, reads the contacts; nothing else.
                ++counters.rawSequences; haveTap = false;
                out.trackpad = true; out.trackpadFrame = frame;
                state = GestureState::Raw; return out;
            }
            if (frame.count == 1) {
                primaryId = frame.contacts[0].id;
                startX = lastX = frame.contacts[0].x; startY = lastY = frame.contacts[0].y;
                startNs = now;
                if (coasting) {
                    // Contacts landing on the trackpad end macOS's momentum; no click.
                    ++counters.interrupts; haveTap = false;
                    velocity.reset(); velocity.add(now, startX, startY);
                    out.trackpad = true; out.trackpadFrame = scrollFrame(startX, startY);
                    state = GestureState::Interrupt; return out;
                }
                state = GestureState::PendingOne;
                out.deadline = now + config.holdNs;
            } else beginChord(frame, now, out);
            return out;
        }
        case GestureState::PendingOne: {
            if (empty) { tap(now, out); state = GestureState::Idle; return out; }
            if (frame.count >= 2) {
                // A second finger before the first committed: this is a chord.
                beginChord(frame, now, out); return out;
            }
            const Contact *c = find(frame, primaryId);
            if (!c) { state = GestureState::Blocked; return out; }
            lastX = c->x; lastY = c->y;
            if (beyond(c->x - startX, c->y - startY, config.slopX, config.slopY)) {
                if (beginEdge(*c, now, out)) return out;
                if (oneFinger == OneFinger::Scroll) { beginScroll(*c, now, out); return out; }
                out.add(startX, startY, 1);
                out.add(lastX, lastY, 1);
                ++counters.drags; state = GestureState::Pointer; pointerContacts = 1;
            } else out.deadline = startNs + config.holdNs;
            return out;
        }
        case GestureState::Pointer: {
            const Contact *c = empty ? nullptr : find(frame, primaryId);
            if (!c) {
                out.add(lastX, lastY, 0);
                state = empty ? GestureState::Idle : GestureState::Blocked;
                return out;
            }
            // Extra fingers move nothing; each one that lands is counted (#612).
            if (frame.count > pointerContacts) ++counters.dragExtraContacts;
            pointerContacts = frame.count;
            if (c->x != lastX || c->y != lastY) { lastX = c->x; lastY = c->y; out.add(lastX, lastY, 1); }
            return out;
        }
        case GestureState::PendingChord: {
            if (empty) {
                if (!chordMoved && peakCount == 2 && now - chordNs <= config.chordTapNs) {
                    int32_t x, y; originCentre(x, y);
                    out.add(x, y, 0); out.add(x, y, 2); out.add(x, y, 0);
                    ++counters.chordTaps; haveTap = false;
                } else if (const BindingRow *row = !chordMoved && now - chordNs <= config.chordTapNs ? tapRow() : nullptr) {
                    // A6 a motionless 3-5 finger tap with a row.
                    counters.lastGestureFingers = peakCount; haveTap = false;
                    int32_t x, y; originCentre(x, y);
                    fire(*row, out, 0, x, y, peakCount);
                }
                state = GestureState::Idle; return out;
            }
            track(frame);
            if (pressAnchor && !chordMoved && frame.count == 1 && frame.contacts[0].id == primaryId &&
                now - chordNs <= config.chordTapNs) {
                // Held finger stays, the other tapped: press-and-tap.
                out.add(startX, startY, 0); out.add(startX, startY, 2); out.add(startX, startY, 0);
                ++counters.pressTaps; haveTap = false; state = GestureState::Blocked; return out;
            }
            if (chordMoved) {
                // A lift-then-slide of the remaining finger is neither tap nor gesture.
                if (frame.count < 2) { state = GestureState::Blocked; return out; }
                commit(frame, now, out); return out;
            }
            latest = frame;
            if (frame.count >= 2) out.deadline = chordNs + commitNs();
            return out;
        }
        case GestureState::EdgeSwipe: {
            const Contact *c = empty ? nullptr : find(frame, primaryId);
            out.trackpad = true;
            if (!c) { out.trackpadFrame = Frame{}; state = empty ? GestureState::Idle : GestureState::Blocked; return out; }
            out.trackpadFrame = edgeFrame(edgeMirror ? 32767 - c->x : c->x, c->y);
            return out;
        }
        case GestureState::BottomEdge: {
            const Contact *c = empty ? nullptr : find(frame, primaryId);
            if (!c) {
                // A11 a clean lift fires the short stage held back for the hold stage.
                if (empty && edgeLift) { Contact at{}; at.x = lastX; at.y = lastY; fire(*edgeLift, out, stageTravel(*edgeLift, at), lastX, lastY); }
                state = empty ? GestureState::Idle : GestureState::Blocked; return out;
            }
            // A12 after a return the pointer stays on the finger, no button, until the lift.
            if (following && (c->x != lastX || c->y != lastY)) out.add(c->x, c->y, 0);
            lastX = c->x; lastY = c->y;
            const int64_t travel = edgeNext ? stageTravel(*edgeNext, *c) : 0;
            if (edgeNext && travel >= int64_t(edgeNext->travel) * 100 * 32768) {
                const BindingRow *row = edgeNext;
                edgeNext = nextStage(*row);
                // The furthest stage reached wins: the short stage no longer fires at the
                // lift, and a hold stage below this travel can no longer be reached.
                edgeLift = nullptr;
                if (edgeHold && edgeHold->travel < row->travel) edgeHold = nullptr;
                fire(*row, out, travel, c->x, c->y);
            }
            // One binding word per output: a stage fired by this frame defers the rest check.
            if (edgeHold && !out.binding) rest(*c, now, out);
            if (!edgeNext && !edgeHold && !edgeLift && !following) state = GestureState::Blocked;
            return out;
        }
        case GestureState::Relative: {
            const Contact *c = empty ? nullptr : find(frame, primaryId);
            if (!empty && !c) { cancelInto(out); return out; }
            track(frame);
            if (frame.count >= 2) { commit(frame, now, out); return out; }
            // Edges share the direct-mode arbiter; ordinary contacts never wait
            // for tap/hold timers. System Trackpad settings own those.
            if (c && peakCount == 1 && active.profile == Profile::Standard &&
                beyond(c->x - startX, c->y - startY, config.slopX, config.slopY) && beginEdge(*c, now, out)) return out;
            out.trackpad = true; out.trackpadFrame = frame;
            if (empty) {
                // A lone finger that stayed within the slop and lifted quickly is a tap.
                if (peakCount == 1 && !chordMoved && now - startNs <= config.relativeTapNs) {
                    out.trackpadTap = true; ++counters.relativeTaps;
                }
                state = GestureState::Idle;
            }
            return out;
        }
        case GestureState::Raw:
            out.trackpad = true; out.trackpadFrame = empty ? Frame{} : frame;
            if (empty) state = GestureState::Idle;
            return out;
        case GestureState::ShellPending: {
            if (frame.count < 2) { state = empty ? GestureState::Idle : GestureState::Blocked; return out; }
            int32_t x, y; centre(frame, x, y);
            // A finger landing or lifting moves the centre: measure afresh from there.
            if (frame.count != shellFingers) { holdFrom(frame, x, y); return out; }
            const bool moved = beyond(x - shellX, y - shellY, config.shellX, config.shellY);
            // A6 a custom table also reads a pinch: the mean radius changed 8 mm, and
            // relatively more than the centre moved. The presets read only the centre.
            const int64_t radius = latched.count ? meanRadius(frame, x, y) : shellRadius;
            const int64_t dr = radius > shellRadius ? radius - shellRadius : shellRadius - radius;
            const bool pinched = dr >= config.pinchUm;
            if (!moved && !pinched) return out;
            counters.bindingHoldLastUs = uint32_t((now - heldSinceNs) / 1000);
            if (pinched && (!moved || dr * 10000 > length(x - shellX, y - shellY) * config.pinchUm)) pinch(frame, radius < shellRadius, dr, out);
            else route(frame, x - shellX, y - shellY, out);
            return out;
        }
        case GestureState::ShellForward: {
            Frame g{};
            for (unsigned i = 0; i < forwardCount; ++i) {
                const Contact *c = empty ? nullptr : find(frame, forwardIds[i]);
                if (!c) { g.count = 0; break; }
                g.contacts[g.count++] = *c;
            }
            out.trackpad = true; out.trackpadFrame = g;
            if (!g.count) state = empty ? GestureState::Idle : GestureState::Blocked;
            return out;
        }
        case GestureState::ShellSpread: {
            out.trackpad = true;
            if (frame.count < 2) { out.trackpadFrame = Frame{}; state = empty ? GestureState::Idle : GestureState::Blocked; return out; }
            int32_t x, y; centre(frame, x, y);
            out.trackpadFrame = spreadFrame(y - shellY);
            return out;
        }
        case GestureState::Trackpad:
            if (frame.count >= 2) {
                if (frame.count == 2) { int32_t x, y; centre(frame, x, y); velocity.add(now, x, y); }
                else flickable = false;
                out.trackpad = true; out.trackpadFrame = shape(frame);
                if (!out.trackpadFrame.count) state = GestureState::Blocked;
                return out;
            }
            if (active.mode == TouchMode::Trackpad && frame.count == 1) {
                // The surviving primary resumes relative motion, without a lift
                // or a new absolute anchor. Primary loss was cancelled above.
                out.trackpad = true; out.trackpadFrame = frame;
                state = GestureState::Relative; return out;
            }
            // Hybrid mode never lets the bridge see a lone finger, which would
            // move the cursor relatively.
            out.trackpad = true; out.trackpadFrame = Frame{};
            if (flickable && oneFinger == OneFinger::Scroll) armInertia(now);
            state = empty ? GestureState::Idle : GestureState::Blocked;
            return out;
        case GestureState::Scroll:
        case GestureState::Interrupt: {
            const Contact *c = empty ? nullptr : find(frame, primaryId);
            if (!c || (state == GestureState::Interrupt && frame.count >= 2)) {
                out.trackpad = true; out.trackpadFrame = Frame{};
                if (c) { state = GestureState::Blocked; return out; }
                if (state == GestureState::Scroll) armInertia(now);
                state = empty ? GestureState::Idle : GestureState::Blocked;
                return out;
            }
            lastX = c->x; lastY = c->y;
            if (state == GestureState::Interrupt) {
                // Resting finger: the momentum stopped. Moving on scrolls from here.
                if (!beyond(c->x - startX, c->y - startY, config.slopX, config.slopY)) return out;
                out.add(startX, startY, 0); ++counters.scrolls; state = GestureState::Scroll;
            }
            // Extra fingers during a one-finger scroll are ignored until all-up.
            velocity.add(now, c->x, c->y);
            out.trackpad = true; out.trackpadFrame = scrollFrame(c->x, c->y);
            return out;
        }
        case GestureState::Held: {
            // Scroll mode, held past holdNs: lift = secondary click, move = drag.
            if (empty) {
                out.add(startX, startY, 0); out.add(startX, startY, 2); out.add(startX, startY, 0);
                ++counters.holds; haveTap = false; state = GestureState::Idle; return out;
            }
            const Contact *c = find(frame, primaryId);
            if (!c || frame.count >= 2) { state = GestureState::Blocked; return out; }
            lastX = c->x; lastY = c->y;
            if (beyond(c->x - startX, c->y - startY, config.slopX, config.slopY)) {
                out.add(startX, startY, 1); out.add(lastX, lastY, 1);
                ++counters.drags; state = GestureState::Pointer; pointerContacts = 1;
            }
            return out;
        }
        case GestureState::Blocked:
            if (empty) state = GestureState::Idle;
            return out;
        }
        return out;
    }

    GestureOutput timeout(uint64_t now) { GestureOutput out = timed(now); latch(out); return out; }
    GestureOutput timed(uint64_t now) {
        GestureOutput out;
        if (state == GestureState::PendingOne) {
            if (now < startNs + config.holdNs) { out.deadline = startNs + config.holdNs; return out; }
            if (oneFinger == OneFinger::Scroll) { state = GestureState::Held; return out; }
            out.add(startX, startY, 0); out.add(startX, startY, 2); out.add(startX, startY, 0);
            ++counters.holds; haveTap = false; state = GestureState::Blocked;
        } else if (state == GestureState::PendingChord) {
            if (now < chordNs + commitNs()) { out.deadline = chordNs + commitNs(); return out; }
            if (latest.count >= 2) commit(latest, now, out);
            else state = GestureState::Blocked;
        } else if (state == GestureState::BottomEdge && edgeHold && resting) {
            Contact at{}; at.x = restX; at.y = restY;
            rest(at, now, out);
        }
        return out;
    }

    // Abandon the sequence (malformed input, transport loss, pen entry, palm).
    // Held pointer buttons are released by the output ledger's own cancellation.
    GestureOutput cancel() { GestureOutput out; cancelInto(out); latch(out); return out; }
    // The device stopped reporting contacts that were down (Frames::releaseStale).
    // A Win8 digitizer re-reports every contact at least at panel rate, so silence
    // means no contact: cancel without a tap or click, then accept the next touch
    // (as Linux mt_release_contacts). Staying Blocked would swallow that touch.
    GestureOutput expire() { GestureOutput out; cancelInto(out); state = GestureState::Idle; haveTap = false; latch(out); return out; }
    // A5 TouchBindings: a custom table (no rows: back to the preset's), taken by the
    // next sequence. A table outside the limits changes nothing (the adapter counts it).
    // #972 `overlap`: the edges whose zones may overlap (bit Where-1); elsewhere they may not.
    bool setBindings(const BindingRow *rows, unsigned count, uint16_t generation, uint8_t overlap = 0) {
        const int64_t shortEdge = config.widthUm < config.heightUm ? config.widthUm : config.heightUm;
        if (!validateBindings(rows, count, shortEdge, overlap)) return false;
        for (unsigned i = 0; i < count; ++i) custom.rows[i] = rows[i];
        custom.count = count; custom.generation = generation; custom.overlap = overlap; ++custom.serial;
        return true;
    }

private:
    // A12 any pointer output other than a reveal's ends the reveal latch.
    void latch(const GestureOutput &out) {
        if (out.pointerCount && !out.reveal) pointerSinceReveal = true;
    }
    // An edge swipe was counted: the counters and the #807 start readout.
    void edgeCounted(uint32_t &edge, const char *zone) {
        ++counters.edgeSwipes; ++edge;
        counters.lastEdgeStartX = startX; counters.lastEdgeStartY = startY; counters.lastEdgeZone = zone;
    }
    // A8 a corner row took the sequence: its first stage fires at the slop unless it
    // has travel; later stages wait in BottomEdge on the displacement's length.
    bool beginCorner(const Contact &contact, uint64_t now, GestureOutput &out, bool relative) {
        const BindingRow *first = cornerStage(contact.x - startX, contact.y - startY);
        if (!first) return false;
        static const char *const names[] = {"corner-top-left", "corner-top-right", "corner-bottom-left", "corner-bottom-right"};
        ++counters.cornerSwipes;
        counters.lastEdgeStartX = startX; counters.lastEdgeStartY = startY; counters.lastEdgeZone = names[first->where - 1];
        reserve(*first, contact, now, out, relative);
        return true;
    }
    // The zone or corner took the sequence: end the relative frames already sent, fire
    // a stage at the slop, wait in BottomEdge for the next one. A11: a short stage
    // that performs an action waits for the lift when the zone has a hold stage, so
    // that the furthest stage reached wins; a pointer or swallow stage fires at the
    // slop and a later stage may still fire.
    void reserve(const BindingRow &first, const Contact &contact, uint64_t now, GestureOutput &out, bool relative) {
        if (relative) { out.trackpad = true; out.trackpadFrame = Frame{}; }
        const bool atSlop = !first.travel;
        edgeNext = atSlop ? nextStage(first) : &first;
        edgeHold = holdStage(first); edgeLift = nullptr; resting = false;
        lastX = contact.x; lastY = contact.y;
        if (atSlop && edgeHold && performs(first)) edgeLift = &first;
        else if (atSlop) fire(first, out, stageTravel(first, contact), contact.x, contact.y);
        if (edgeHold) rest(contact, now, out);
        state = edgeNext || edgeHold || edgeLift || following ? GestureState::BottomEdge : GestureState::Blocked;
    }
    // A11 the hold stage: once past its travel the finger rests while it stays within
    // the slop of where it came to rest; a move beyond restarts the rest there. The
    // stage fires when the rest reaches its time, and the sequence ends.
    void rest(const Contact &c, uint64_t now, GestureOutput &out) {
        const int64_t travel = stageTravel(*edgeHold, c);
        if (travel < int64_t(edgeHold->travel) * 100 * 32768) { resting = false; return; }
        if (!resting || beyond(c.x - restX, c.y - restY, config.slopX, config.slopY)) {
            resting = true; restX = c.x; restY = c.y; restNs = now;
        }
        const uint64_t due = restNs + uint64_t(edgeHold->hold) * 10000000ull;
        if (now < due) { out.deadline = due; return; }
        const BindingRow &row = *edgeHold;
        edgeNext = edgeHold = edgeLift = nullptr; resting = false;
        fire(row, out, travel, c.x, c.y);
        state = following ? GestureState::BottomEdge : GestureState::Blocked;
    }
    // A stage that performs an action, rather than following the finger, moving the
    // pointer or swallowing.
    static bool performs(const BindingRow &row) {
        return row.output != OutSwallow && row.output != OutPointerToEdge && row.output != OutNotificationSwipe &&
               !pointerTarget(row.output);
    }
    // The corner row (least travel) whose box the touch started in, when it moved
    // diagonally inward: both components inward and neither more than twice the other
    // in millimetres, the 26.6-63.4 degree sector that no edge's `inward` claims.
    const BindingRow *cornerStage(int32_t dx, int32_t dy) const {
        const int64_t ax = dx < 0 ? -int64_t(dx) : dx, ay = dy < 0 ? -int64_t(dy) : dy;
        if (ax * config.slopY > 2 * ay * config.slopX || ay * config.slopX > 2 * ax * config.slopY) return nullptr;
        const BindingRow *best = nullptr;
        for (unsigned i = 0; i < bindings.count; ++i) {
            const BindingRow &r = bindings.rows[i];
            if (r.kind != BindCorner || r.hold) continue;
            const bool left = r.where == CornerTopLeft || r.where == CornerBottomLeft;
            const bool top = r.where == CornerTopLeft || r.where == CornerTopRight;
            if ((left ? dx <= 0 : dx >= 0) || (top ? dy <= 0 : dy >= 0)) continue;
            const int32_t boxX = GestureConfig::units(int64_t(r.depth) * 100, config.widthUm);
            const int32_t boxY = GestureConfig::units(int64_t(r.depth) * 100, config.heightUm);
            if (!(left ? startX <= boxX : startX >= 32767 - boxX) || !(top ? startY <= boxY : startY >= 32767 - boxY)) continue;
            if (!best || r.travel < best->travel) best = &r;
        }
        return best;
    }
    // Shared edge arbitration, from the binding rows: the edges in the order right,
    // left, top, bottom; an edge counts when the touch started in its band, moved
    // inward more than twice as far as across, and a row of the edge covers where it
    // started along the edge. Relative mode keeps bridge and shell edges, not the
    // direct-pointer-only Dock reveal.
    bool beginEdge(const Contact &contact, uint64_t now, GestureOutput &out) {
        if (!active.edgeSwipes) return false;
        const bool relative = active.mode == TouchMode::Trackpad;
        const bool bridged = active.mode == TouchMode::Gestures || relative;
        if (beginCorner(contact, now, out, relative)) return true;
        const uint8_t order[] = {WhereRight, WhereLeft, WhereTop, WhereBottom};
        for (uint8_t edge : order) {
            if (!inward(edge, contact.x - startX, contact.y - startY)) continue;
            const BindingRow *first = firstStage(edge, relative, bridged);
            if (!first) continue;
            const bool top = edge == WhereTop, bottom = edge == WhereBottom;
            const bool rightFifth = startX >= 32767 - 32767 / 5;
            uint32_t &count = top ? counters.edgeTop : bottom ? counters.edgeBottom : edge == WhereLeft ? counters.edgeLeft : counters.edgeRight;
            edgeCounted(count, top ? (rightFifth ? "top-right" : "top") : bottom ? (rightFifth ? "bottom-right" : "bottom") :
                               edge == WhereLeft ? "left" : "right");
            if (top && rightFifth) ++counters.edgeTopRight;
            if (first->output == OutNotificationSwipe) {
                // Inward from the right edge: the trackpad's Notification Center swipe
                // (S05); from the left (S06, Windows' widgets board, which macOS keeps
                // in Notification Center) the same swipe mirrored.
                fire(*first, out, 0, contact.x, contact.y);
                state = GestureState::EdgeSwipe; edgeMirror = edge == WhereLeft;
                out.trackpad = true; out.trackpadFrame = edgeFrame(edgeMirror ? 32767 - contact.x : contact.x, contact.y);
                return true;
            }
            // The relative frames already sent end here.
            reserve(*first, contact, now, out, relative);
            return true;
        }
        return false;
    }
    // Moved (dx, dy) inward from `edge`, more than twice as far as across.
    bool inward(uint8_t edge, int32_t dx, int32_t dy) const {
        const int64_t ax = dx < 0 ? -int64_t(dx) : dx, ay = dy < 0 ? -int64_t(dy) : dy;
        const bool across = ax * config.slopY > 2 * ay * config.slopX, down = ay * config.slopX > 2 * ax * config.slopY;
        switch (edge) {
        case WhereRight: return dx < 0 && across;
        case WhereLeft: return dx > 0 && across;
        case WhereTop: return dy > 0 && down;
        default: return dy < 0 && down;
        }
    }
    // The touch started inside `row`'s band of its edge and within its stretch.
    bool inZone(const BindingRow &row) const {
        const bool vertical = row.where == WhereLeft || row.where == WhereRight;
        const int32_t band = row.depth ? GestureConfig::units(int64_t(row.depth) * 100, vertical ? config.widthUm : config.heightUm)
                                       : vertical ? config.edgeX : config.edgeY;
        const int32_t along = vertical ? startY : startX;
        if (along < row.from || along >= row.to) return false;
        switch (row.where) {
        case WhereRight: return startX >= 32767 - band;
        case WhereLeft: return startX <= band;
        case WhereTop: return startY <= band;
        default: return startY >= 32767 - band;
        }
    }
    // A stage this mode can emit: the Notification Center swipe needs the bridge;
    // relative mode skips the Dock reveal and the A12 targets (its pointer is macOS's own).
    static bool usable(const BindingRow &row, bool relative, bool bridged) {
        if (row.output == OutNotificationSwipe) return bridged;
        if (row.output == OutPointerToEdge || pointerTarget(row.output)) return !relative;
        return true;
    }
    // The stage the touch starts with, among the rows of `edge` the touch started in
    // that this mode can emit: the stage with the least travel of the zone that takes the
    // touch. #972 where zones overlap that is the shortest zone, and of two as long the
    // one listed first (stageBefore).
    const BindingRow *firstStage(uint8_t edge, bool relative, bool bridged) const {
        const BindingRow *best = nullptr;
        for (unsigned i = 0; i < bindings.count; ++i) {
            const BindingRow &r = bindings.rows[i];
            if (r.kind != BindEdge || r.where != edge || r.hold || !inZone(r) || !usable(r, relative, bridged)) continue;
            if (!best || stageBefore(r, *best)) best = &r;
        }
        return best;
    }
    // The zone's next stage after `row`: the same edge (or corner) and stretch, further travel.
    const BindingRow *nextStage(const BindingRow &row) const {
        const bool relative = active.mode == TouchMode::Trackpad;
        const BindingRow *best = nullptr;
        for (unsigned i = 0; i < bindings.count; ++i) {
            const BindingRow &r = bindings.rows[i];
            if (r.kind != row.kind || r.where != row.where || r.from != row.from || r.to != row.to || r.hold ||
                r.travel <= row.travel || !usable(r, relative, true)) continue;
            if (!best || r.travel < best->travel) best = &r;
        }
        return best;
    }
    // A11 the hold stage of `first`'s zone (or corner) that this mode can emit, or null.
    const BindingRow *holdStage(const BindingRow &first) const {
        const bool relative = active.mode == TouchMode::Trackpad;
        for (unsigned i = 0; i < bindings.count; ++i) {
            const BindingRow &r = bindings.rows[i];
            if (r.hold && r.kind == first.kind && r.where == first.where && r.from == first.from && r.to == first.to &&
                usable(r, relative, true)) return &r;
        }
        return nullptr;
    }
    // A stage's travel so far: inward from the edge, or the displacement's length from
    // a corner, in micrometres times 32768.
    int64_t stageTravel(const BindingRow &row, const Contact &c) const {
        return row.kind == BindCorner ? length(c.x - startX, c.y - startY) * 32768 : inwardUm(row.where, c);
    }
    // Inward travel from the edge, in micrometres times 32768.
    int64_t inwardUm(uint8_t edge, const Contact &c) const {
        switch (edge) {
        case WhereTop: return int64_t(c.y - startY) * config.heightUm;
        case WhereBottom: return int64_t(startY - c.y) * config.heightUm;
        case WhereLeft: return int64_t(c.x - startX) * config.widthUm;
        default: return int64_t(startX - c.x) * config.widthUm;
        }
    }
    // A row's emitter that runs once (the finger-following ones are started by their
    // callers); `travel` is the travel so far in micrometres times 32768 (inwardUm; the
    // centre's travel or the radius change of a multi-finger row); (fx, fy) is the finger
    // (or the contacts' centre) now. Only an edge row has a start along the edge; the
    // others send 0 there.
    void fire(const BindingRow &row, GestureOutput &out, int64_t travel, int32_t fx, int32_t fy, unsigned fingers = 1) {
        ++counters.bindingFires; counters.lastBindingRow = row.id;
        switch (row.output) {
        case OutAgent: {
            const int32_t along = row.kind != BindEdge ? 0 : row.where == WhereLeft || row.where == WhereRight ? startY : startX;
            out.binding = bindingWord(row, latched.generation, fingers, unsigned(int64_t(along) * 1000 / 32768),
                                      unsigned(travel > 0 ? travel / 32768 / 1000 : 0));
            return;
        }
        case OutPointerToEdge: {
            // Upward from the bottom edge: reveal the Dock, no click (S08); on another
            // edge the pointer goes to that edge.
            const int32_t x = row.where == WhereLeft ? 0 : row.where == WhereRight ? 32767 : startX;
            const int32_t y = row.where == WhereTop ? 0 : row.where == WhereBottom ? 32767 : startY;
            out.add(x, y, 0);
            return;
        }
        case OutAppSwitch: shellAct(ShellAction::AppSwitch, out); return;
        case OutLauncher: shellAct(ShellAction::Launcher, out); return;
        case OutControlCenter: shellAct(ShellAction::ControlCenter, out); return;
        case OutMissionControl: shellAct(ShellAction::MissionControl, out); return;
        default:
            if (pointerTarget(row.output)) reveal(row, out, fx, fy);
            return;
        }
    }
    // A12 the pointer to the row's target, or, when the last reveal went to the same
    // target and no other pointer output came since, back to the finger at (x, y).
    // A target edge is reached at its middle, where the Dock and the strip are; an edge
    // row aiming at its own edge keeps where the touch started along it, as the Dock
    // reveal (OutPointerToEdge) does.
    void reveal(const BindingRow &row, GestureOutput &out, int32_t x, int32_t y) {
        out.reveal = true;
        if (revealed == row.output) {
            revealed = 0; following = true; ++counters.revealReturns;
        } else {
            const uint8_t o = row.output;
            const bool own = row.kind == BindEdge && row.where == o - OutPointerTop + WhereTop;
            const int32_t mid = 16384;
            switch (o) {
            case OutPointerTop: x = own ? startX : mid; y = 0; break;
            case OutPointerBottom: x = own ? startX : mid; y = 32767; break;
            case OutPointerLeft: x = 0; y = own ? startY : mid; break;
            case OutPointerRight: x = 32767; y = own ? startY : mid; break;
            default:
                x = o == OutPointerTopLeft || o == OutPointerBottomLeft ? 0 : 32767;
                y = o == OutPointerTopLeft || o == OutPointerTopRight ? 0 : 32767;
            }
            revealed = o; pointerSinceReveal = false; ++counters.reveals;
        }
        out.add(x, y, 0);
        counters.lastRevealX = x; counters.lastRevealY = y;
    }
    void cancelInto(GestureOutput &out) {
        if (state == GestureState::Pointer) out.add(lastX, lastY, 0);
        if (state == GestureState::Trackpad || state == GestureState::EdgeSwipe ||
            state == GestureState::Scroll || state == GestureState::Interrupt || state == GestureState::Raw ||
            state == GestureState::Relative ||
            state == GestureState::ShellForward || state == GestureState::ShellSpread) { out.trackpad = true; out.trackpadFrame = Frame{}; }
        if (state != GestureState::Idle && state != GestureState::Blocked) ++counters.cancels;
        state = GestureState::Blocked;
    }
    void tap(uint64_t now, GestureOutput &out) {
        int32_t x = startX, y = startY;
        // Land a quick second tap on the first one so the system counts a double click.
        if (haveTap && now - tapNs <= config.doubleTapNs &&
            !beyond(x - tapX, y - tapY, config.doubleTapX, config.doubleTapY)) { x = tapX; y = tapY; }
        out.add(x, y, 0); out.add(x, y, 1); out.add(x, y, 0);
        haveTap = true; tapX = x; tapY = y; tapNs = now; ++counters.taps; counters.lastTapNs = now;
    }
    void beginScroll(const Contact &c, uint64_t now, GestureOutput &out) {
        // Anchor the scroll at the touched view, with no button held.
        out.add(startX, startY, 0);
        out.trackpad = true; out.trackpadFrame = scrollFrame(c.x, c.y);
        velocity.reset(); velocity.add(now, c.x, c.y);
        ++counters.scrolls; haveTap = false; state = GestureState::Scroll;
    }
    void armInertia(uint64_t now) {
        int64_t vx, vy;
        if (!velocity.release(now, vx, vy)) { counters.releaseUmPerS = 0; return; }
        const int64_t ux = vx * config.widthUm / 32768, uy = vy * config.heightUm / 32768;
        const int64_t sq = ux * ux + uy * uy;
        const uint64_t r = isqrt(uint64_t(sq));
        counters.releaseUmPerS = r > 0xffffffffull ? 0xffffffffu : uint32_t(r);
        if (sq >= config.flickUmPerS * config.flickUmPerS) { inertiaUntil = now + config.inertiaNs; ++counters.flicks; }
    }
    // Two contacts 8 mm apart that follow one finger: macOS's two-finger scroll.
    Frame scrollFrame(int32_t x, int32_t y) const {
        const int32_t d = config.slopX * 4 / 3;
        int32_t x0 = x - d; if (x0 < 0) x0 = 0; if (x0 + 2 * d > 32767) x0 = 32767 - 2 * d;
        Frame f{}; f.count = 2;
        f.contacts[0].id = 0x7ffffff2; f.contacts[0].x = x0; f.contacts[0].y = y; f.contacts[0].tip = true;
        f.contacts[1].id = 0x7ffffff3; f.contacts[1].x = x0 + 2 * d; f.contacts[1].y = y; f.contacts[1].tip = true;
        return f;
    }
    void beginChord(const Frame &frame, uint64_t now, GestureOutput &out) {
        const bool fromOne = state == GestureState::PendingOne;
        state = GestureState::PendingChord;
        pressAnchor = fromOne; chordNs = now;
        originCount = 0; peakCount = 0; chordMoved = false;
        if (fromOne) {
            // The first finger keeps its own landing point and time.
            Contact first{}; first.id = primaryId; first.x = startX; first.y = startY; first.tip = true;
            origin[originCount++] = first; peakCount = 1;
        } else startNs = now;
        track(frame);
        latest = frame; out.deadline = chordNs + commitNs();
    }
    // A6 the tap row of the chord's finger count (3-5, multi-finger gestures on, the
    // bridge mode), or null. Two fingers stay the secondary click.
    const BindingRow *tapRow() const {
        if (peakCount < minRowFingers || active.mode != TouchMode::Gestures || !(active.trackpad & TrackpadMulti)) return nullptr;
        return multiRow(bindings, BindTap, 0, peakCount);
    }
    // A motionless chord commits after 180 ms; a count with a tap row waits up to the
    // tap's 350 ms bound for that count only.
    uint64_t commitNs() const { return tapRow() ? config.chordTapNs : config.chordCommitNs; }
    void track(const Frame &frame) {
        if (frame.count > peakCount) peakCount = frame.count;
        for (unsigned i = 0; i < frame.count; ++i) {
            const Contact &c = frame.contacts[i];
            const Contact *o = nullptr;
            for (unsigned j = 0; j < originCount; ++j) if (origin[j].id == c.id) o = &origin[j];
            if (!o) { if (originCount < maxContacts) origin[originCount++] = c; continue; }
            if (beyond(c.x - o->x, c.y - o->y, config.slopX, config.slopY)) chordMoved = true;
        }
    }
    void commit(const Frame &frame, uint64_t now, GestureOutput &out) {
        haveTap = false;
        const bool relative = active.mode == TouchMode::Trackpad;
        // Direct-pointer mode and disabled multi-finger gestures reach no bridge.
        if ((!relative && active.mode != TouchMode::Gestures) || (frame.count >= 3 && !(active.trackpad & TrackpadMulti))) {
            if (relative) { out.trackpad = true; out.trackpadFrame = Frame{}; }
            state = GestureState::Blocked; return;
        }
        // Hybrid gestures anchor at the touched point; relative mode never does.
        int32_t x = 0, y = 0; centre(frame, x, y);
        if (!relative) out.add(x, y, 0);
        velocity.reset(); flickable = frame.count == 2;
        ++counters.gestures; counters.lastGestureFingers = frame.count;
        if (frame.count >= 3 && holdsFor(bindings, frame.count, relative)) {
            // The shell meaning is chosen before macOS sees a contact (S12).
            if (relative) { out.trackpad = true; out.trackpadFrame = Frame{}; }
            holdFrom(frame, x, y); heldSinceNs = now; state = GestureState::ShellPending; return;
        }
        pairA = frame.contacts[0].id; pairB = frame.contacts[1].id;
        pairDx = frame.contacts[1].x - frame.contacts[0].x; pairDy = frame.contacts[1].y - frame.contacts[0].y;
        // The rail is decided from where the pair landed, so a pan that committed by
        // moving can lock on its first forwarded frame.
        Contact a = frame.contacts[0], b = frame.contacts[1];
        for (unsigned j = 0; j < originCount; ++j) {
            if (origin[j].id == a.id) a = origin[j];
            if (origin[j].id == b.id) b = origin[j];
        }
        railFrom((a.x + b.x) / 2, (a.y + b.y) / 2);
        out.trackpad = true; out.trackpadFrame = shape(frame);
        state = out.trackpadFrame.count ? GestureState::Trackpad : GestureState::Blocked;
    }
    void shellAct(ShellAction a, GestureOutput &out) { out.shell = a; ++counters.shellActions; haveTap = false; }
    // #79 the Windows 11 touch-shell meaning of a 3+ finger swipe (moved dx, dy from shellX/Y):
    //  three left/right: last app (S03, user agent);  four or more left/right: desktops (S04),
    //  macOS's three-finger horizontal swipe; up: window overview (S01), macOS's
    //  three-finger swipe up (Mission Control); down: desktop (S02), macOS's spread with
    //  thumb and three fingers (Show Desktop), drawn as four contacts moving apart.
    // A6 a custom table: a direction with a row fires it (agent, swallow) or starts its
    // emitter (forward3, spread); one with no row replays all the contacts to macOS.
    // The presets' rows are the Windows shell's; their unbound directions go as three.
    void route(const Frame &f, int32_t dx, int32_t dy, GestureOutput &out) {
        ++counters.shellGestures; counters.lastGestureFingers = f.count;
        const int64_t px = int64_t(dx < 0 ? -dx : dx) * config.widthUm, py = int64_t(dy < 0 ? -dy : dy) * config.heightUm;
        const uint8_t where = px > py ? (dx < 0 ? WhereLeft : WhereRight) : dy > 0 ? WhereBottom : WhereTop;
        const BindingRow *row = swipeRow(bindings, where, f.count, active.mode == TouchMode::Trackpad);
        if (!row) { ++counters.bindingPassThroughs; replay(f, latched.count ? f.count : 3, out); return; }
        const uint8_t output = row->output;
        int32_t x, y; centre(f, x, y);
        if (output != OutForward3) fire(*row, out, length(dx, dy) * 32768, x, y, f.count);
        if (output == OutSpread) {
            out.trackpad = true; out.trackpadFrame = spreadFrame(dy); state = GestureState::ShellSpread; return;
        }
        if (output != OutForward3) { state = GestureState::Blocked; return; }
        ++counters.bindingFires; counters.lastBindingRow = row->id;
        replay(f, 3, out);
    }
    // A6 a held custom-table count whose contacts closed (`in`) or opened by `dr` micrometres.
    void pinch(const Frame &f, bool in, int64_t dr, GestureOutput &out) {
        ++counters.shellGestures; counters.lastGestureFingers = f.count;
        const BindingRow *row = multiRow(bindings, BindPinch, in ? WhereIn : WhereOut, f.count, active.mode == TouchMode::Trackpad);
        if (!row) { ++counters.bindingPassThroughs; replay(f, f.count, out); return; }
        int32_t x, y; centre(f, x, y);
        fire(*row, out, dr * 32768, x, y, f.count);
        state = GestureState::Blocked;
    }
    // The first `n` contacts from where they landed, then live.
    void replay(const Frame &f, unsigned n, GestureOutput &out) {
        forwardCount = 0;
        Frame g{};
        for (unsigned i = 0; i < f.count && forwardCount < n; ++i) {
            const Contact &c = f.contacts[i];
            forwardIds[forwardCount++] = c.id;
            Contact s = c;
            for (unsigned j = 0; j < originCount; ++j) if (origin[j].id == c.id) { s.x = origin[j].x; s.y = origin[j].y; }
            g.contacts[g.count++] = s;
        }
        out.trackpad = true; out.trackpadFrame = g; state = GestureState::ShellForward;
    }
    // The held contacts' centre and mean radius are measured afresh from `f`.
    void holdFrom(const Frame &f, int32_t x, int32_t y) {
        shellX = x; shellY = y; shellFingers = f.count; shellRadius = meanRadius(f, x, y);
    }
    // Mean distance of the contacts from (x, y), micrometres.
    int64_t meanRadius(const Frame &f, int32_t x, int32_t y) const {
        if (!f.count) return 0;
        int64_t sum = 0;
        for (unsigned i = 0; i < f.count; ++i) sum += length(f.contacts[i].x - x, f.contacts[i].y - y);
        return sum / f.count;
    }
    // Thumb and three fingers 15 mm from the centre, moving apart as far as the hand
    // has moved down (dy panel units below shellY).
    Frame spreadFrame(int32_t dy) const {
        const int64_t travel = dy > 0 ? int64_t(dy) * config.heightUm / 32768 : 0;
        const int64_t r = 15000 + travel;
        const int32_t rx = GestureConfig::units(r, config.widthUm), ry = GestureConfig::units(r, config.heightUm);
        const int32_t px[4] = {shellX - rx, shellX + rx, shellX, shellX}, py[4] = {shellY, shellY, shellY - ry, shellY + ry};
        Frame f{}; f.count = 4;
        for (unsigned i = 0; i < 4; ++i) {
            f.contacts[i].id = 0x7ffffff4 + i; f.contacts[i].tip = true;
            f.contacts[i].x = clamp(px[i]); f.contacts[i].y = clamp(py[i]);
        }
        return f;
    }
    // #76 what the bridge sees of a committed gesture: three or more fingers as they
    // are (or only the committed pair when multi-finger gestures are off); a pair
    // without the components that are switched off.
    Frame shape(const Frame &f) {
        const bool multi = active.trackpad & TrackpadMulti;
        if (f.count >= 3 && multi) return f;
        const Contact *a = find(f, pairA), *b = find(f, pairB);
        if (!a || !b) {
            if (f.count != 2) return Frame{};
            // A new pair took over: it is the reference from here.
            a = &f.contacts[0]; b = &f.contacts[1];
            pairA = a->id; pairB = b->id; pairDx = b->x - a->x; pairDy = b->y - a->y;
            railFrom((a->x + b->x) / 2, (a->y + b->y) / 2);
        }
        Frame p{}; p.count = 2; p.contacts[0] = *a; p.contacts[1] = *b;
        const int64_t cx2 = int64_t(a->x) + b->x, cy2 = int64_t(a->y) + b->y;
        railStep(int32_t(cx2 / 2), int32_t(cy2 / 2));
        const bool zoom = active.trackpad & TrackpadZoom, rotate = active.trackpad & TrackpadRotate;
        if (!zoom || !rotate) {
            const int64_t dx = b->x - a->x, dy = b->y - a->y;
            int64_t nx = pairDx, ny = pairDy;
            const int64_t len = length(dx, dy), len0 = length(pairDx, pairDy);
            if (zoom && len0) { nx = pairDx * len / len0; ny = pairDy * len / len0; }      // first angle, live spacing
            else if (rotate && len) { nx = dx * len0 / len; ny = dy * len0 / len; }        // live angle, first spacing
            p.contacts[0].x = int32_t((cx2 - nx) / 2); p.contacts[0].y = int32_t((cy2 - ny) / 2);
            p.contacts[1].x = int32_t((cx2 + nx) / 2); p.contacts[1].y = int32_t((cy2 + ny) / 2);
            ++counters.filtered;
        }
        for (unsigned i = 0; i < 2; ++i) {
            p.contacts[i].x = clamp(p.contacts[i].x + railOffX); p.contacts[i].y = clamp(p.contacts[i].y + railOffY);
        }
        return p;
    }
    // #608 rails: a new pair's centre starts undecided, with no offset.
    void railFrom(int32_t x, int32_t y) { rail = Rail::Undecided; railX = x; railY = y; railOffX = railOffY = 0; }
    // Moves the pair's centre (x, y) onto the locked axis by setting railOff; the
    // spacing and angle between the two contacts are left to zoom and rotation.
    void railStep(int32_t x, int32_t y) {
        switch (rail) {
        case Rail::Undecided: {
            if (!beyond(x - railX, y - railY, config.slopX, config.slopY)) return;
            const int64_t ux = int64_t(x > railX ? x - railX : railX - x) * config.widthUm;
            const int64_t uy = int64_t(y > railY ? y - railY : railY - y) * config.heightUm;
            if (ux >= 2 * uy) { rail = Rail::Horizontal; railAt = y; ++counters.railLocks; }
            else if (uy >= 2 * ux) { rail = Rail::Vertical; railAt = x; ++counters.railLocks; }
            else rail = Rail::Free;
            return;
        }
        case Rail::Horizontal:
        case Rail::Vertical: {
            const bool h = rail == Rail::Horizontal;
            const int32_t off = (h ? y : x) - railAt;
            const int64_t um = int64_t(off < 0 ? -off : off) * (h ? config.heightUm : config.widthUm) / 32768;
            if (um > config.railBreakoutUm) { rail = Rail::Free; ++counters.railBreakouts; return; }  // keeps railOff
            (h ? railOffY : railOffX) = -off;
            return;
        }
        case Rail::Free: return;
        }
    }
    // Physical length in micrometres of a vector in panel units.
    int64_t length(int64_t dx, int64_t dy) const {
        const int64_t ux = dx * config.widthUm / 32768, uy = dy * config.heightUm / 32768;
        return int64_t(isqrt(uint64_t(ux * ux + uy * uy)));
    }
    static uint64_t isqrt(uint64_t sq) {
        if (!sq) return 0;
        uint64_t r = sq, y = (r + 1) / 2;
        while (y < r) { r = y; y = (r + sq / r) / 2; }
        return r;
    }
    static int32_t clamp(int32_t v) { return v < 0 ? 0 : v > 32767 ? 32767 : v; }
    // Two synthetic contacts 8 mm apart that follow the finger, so the system's
    // own right-edge trackpad recognizer sees its expected two-finger swipe.
    static Frame edgeFrame(int32_t x, int32_t y) {
        Frame f{}; f.count = 2;
        const int32_t y0 = y < 1432 ? 0 : y - 1432, y1 = y0 + 1432 > 32767 ? 32767 : y0 + 1432;
        f.contacts[0].id = 0x7ffffff0; f.contacts[0].x = x; f.contacts[0].y = y0; f.contacts[0].tip = true;
        f.contacts[1].id = 0x7ffffff1; f.contacts[1].x = x; f.contacts[1].y = y1; f.contacts[1].tip = true;
        return f;
    }
    void originCentre(int32_t &x, int32_t &y) const {
        int64_t sx = 0, sy = 0;
        for (unsigned i = 0; i < originCount; ++i) { sx += origin[i].x; sy += origin[i].y; }
        x = originCount ? int32_t(sx / originCount) : startX; y = originCount ? int32_t(sy / originCount) : startY;
    }
    static void centre(const Frame &f, int32_t &x, int32_t &y) {
        int64_t sx = 0, sy = 0;
        for (unsigned i = 0; i < f.count; ++i) { sx += f.contacts[i].x; sy += f.contacts[i].y; }
        x = int32_t(sx / f.count); y = int32_t(sy / f.count);
    }
    static const Contact *find(const Frame &f, uint32_t id) {
        for (unsigned i = 0; i < f.count; ++i) if (f.contacts[i].id == id) return &f.contacts[i];
        return nullptr;
    }
    static bool beyond(int32_t dx, int32_t dy, int32_t sx, int32_t sy) {
        // Elliptical threshold in panel units: (dx/sx)^2 + (dy/sy)^2 > 1.
        const int64_t a = int64_t(dx) * sy, b = int64_t(dy) * sx, r = int64_t(sx) * sy;
        return a * a + b * b > r * r;
    }
    static bool valid(const Frame &frame) {
        if (frame.count > maxContacts) return false;
        for (unsigned i = 0; i < frame.count; ++i) {
            const Contact &c = frame.contacts[i];
            if (c.x < 0 || c.x > 32767 || c.y < 0 || c.y > 32767) return false;
            for (unsigned j = 0; j < i; ++j) if (frame.contacts[j].id == c.id) return false;
        }
        return true;
    }
};

// The adapter's registry readout: each setting under the key it is written with
// (a string), then the counters. A counter never reuses a setting's key, or the
// setting would read back as a number after the first publish.
template <class Sink> void publishGestures(const Gestures &g, Sink &sink) {
    const auto &w = g.wanted; char trackpad[24]; formatTrackpad(w.trackpad, trackpad);
    sink.text("TouchMode", modeName(w.mode));
    sink.text("TouchOneFingerDrag", g.requested == OneFinger::Scroll ? "scroll" : "pointer");
    sink.text("TouchEdgeSwipes", w.edgeSwipes ? "trackpad" : "none");
    sink.text("TouchTrackpadGestures", trackpad);
    sink.text("TouchShellGestures", w.shell == Shell::Windows ? "windows" : "trackpad");
    // A4 the table a new sequence is classified with.
    sink.text("TouchBindingsSource", g.custom.count ? "custom" : w.shell == Shell::Windows ? "windows" : "trackpad");
    sink.number("TouchBindingsGeneration", g.custom.generation, 32);
    sink.number("TouchBindingsOverlap", g.custom.overlap, 32);
    sink.number("TouchBindingsRejected", g.counters.bindingsRejected, 32);
    sink.text("TouchRotation", w.rotation == 90 ? "90" : w.rotation == 180 ? "180" : w.rotation == 270 ? "270" : "0");
    sink.text("TouchProfile", w.profile == Profile::Accessibility ? "accessibility" : w.profile == Profile::Raw ? "raw" : "standard");
    const auto &c = g.counters;
    sink.number("TouchDirectPointerEvents", c.directPointerEvents, 64);
    sink.number("TouchTaps", c.taps, 32); sink.number("TouchDrags", c.drags, 32);
    sink.number("TouchHolds", c.holds, 32); sink.number("TouchChordTaps", c.chordTaps, 32);
    sink.number("TouchPressTaps", c.pressTaps, 32); sink.number("TouchEdgeSwipeCount", c.edgeSwipes, 32);
    sink.number("TouchRelativeTaps", c.relativeTaps, 32);
    sink.number("TouchEdgeSwipeTop", c.edgeTop, 32); sink.number("TouchEdgeSwipeBottom", c.edgeBottom, 32);
    sink.number("TouchEdgeSwipeLeft", c.edgeLeft, 32); sink.number("TouchEdgeSwipeRight", c.edgeRight, 32);
    sink.number("TouchEdgeSwipeTopRight", c.edgeTopRight, 32);
    sink.number("TouchCornerSwipeCount", c.cornerSwipes, 32);
    // #807: published from the first edge swipe on.
    if (c.lastEdgeStartX >= 0) {
        sink.number("TouchLastEdgeStartX", uint32_t(c.lastEdgeStartX), 32); sink.number("TouchLastEdgeStartY", uint32_t(c.lastEdgeStartY), 32);
        sink.text("TouchLastEdgeZone", c.lastEdgeZone);
    }
    sink.number("TouchBindingFires", c.bindingFires, 32); sink.number("TouchLastBindingRow", c.lastBindingRow, 32);
    // A12 pointer-target reveals and returns, and where the last one put the pointer.
    sink.number("TouchRevealCount", c.reveals, 32); sink.number("TouchRevealReturns", c.revealReturns, 32);
    if (c.lastRevealX >= 0) { sink.number("TouchLastRevealX", uint32_t(c.lastRevealX), 32); sink.number("TouchLastRevealY", uint32_t(c.lastRevealY), 32); }
    sink.number("TouchLastGestureFingers", c.lastGestureFingers, 32);
    sink.number("TouchBindingPassThroughs", c.bindingPassThroughs, 32);
    sink.number("TouchBindingHoldLastUs", c.bindingHoldLastUs, 32);
    sink.number("TouchGestures", c.gestures, 32); sink.number("TouchCancels", c.cancels, 32);
    sink.number("TouchScrolls", c.scrolls, 32); sink.number("TouchFlicks", c.flicks, 32);
    sink.number("TouchInterrupts", c.interrupts, 32);
    sink.number("TouchReleaseVelocity", c.releaseUmPerS, 32); sink.number("TouchWakeTouches", c.wakeTouches, 32);
    sink.number("TouchLastTapNs", c.lastTapNs, 64);
    sink.number("TouchShellGestureCount", c.shellGestures, 32); sink.number("TouchShellActions", c.shellActions, 32);
    sink.number("TouchRawSequences", c.rawSequences, 32); sink.number("TouchIgnored", c.ignored, 32);
    sink.number("TouchFilteredFrames", c.filtered, 32);
    sink.number("TouchRailLocks", c.railLocks, 32); sink.number("TouchRailBreakouts", c.railBreakouts, 32);
    sink.number("TouchDragExtraContacts", c.dragExtraContacts, 32);
}

} // namespace BigSurfTouch
