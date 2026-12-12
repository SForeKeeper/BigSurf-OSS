// SPDX-License-Identifier: BSD-3-Clause
// Ace S5b: scroll direction per device kind (ScrollDirection.swift): settings,
// classification, inversion of every delta field, momentum kept with its gesture, and
// the field writes on real CGEvents.

import CoreGraphics
import Darwin
import Foundation

var checks = 0
func expect(_ ok: Bool, _ what: String, line: Int = #line) {
    checks += 1
    if !ok { print("FAIL line \(line): \(what)"); exit(1) }
}

let touchscreen: UInt64 = 0x1000_0a2b, typeCover: UInt64 = 0x1000_0c11
func wheel(_ d: Int64) -> ScrollEvent {
    ScrollEvent(continuous: false, delta1: d, delta2: 0, fixed1: Double(d), fixed2: 0, point1: d * 10, point2: 0)
}
func pad(_ phase: Int64, _ momentum: Int64 = 0, dy: Int64 = 3, sender: UInt64 = typeCover) -> ScrollEvent {
    ScrollEvent(continuous: true, scrollPhase: phase, momentumPhase: momentum, delta1: dy, delta2: -1,
                fixed1: Double(dy) + 0.25, fixed2: -1.5, point1: dy * 4, point2: -6, sender: sender)
}
func inverted(_ a: ScrollEvent, _ b: ScrollEvent) -> Bool {
    var c = a; c.invert(); return c == b
}

@main struct ScrollPolicyTests {
    static func main() {
        // Settings: booleans; absent or anything else is off.
        let prefs: [String: Any] = ["ScrollInvertMouse": true, "ScrollInvertTouchpad": false, "ScrollInvertTouchscreen": "yes"]
        let s = ScrollSettings { prefs[$0] }
        expect(s == ScrollSettings(mouse: true) && s.any, "mouse only")
        expect(!ScrollSettings { _ in nil }.any, "nothing stored: no tap")

        // Classification.
        var p = ScrollPolicy(); p.touchscreenSenders = [touchscreen]
        expect(p.kind(of: wheel(1)) == .mouse, "line event: mouse")
        expect(p.kind(of: pad(1)) == .touchpad, "continuous: touchpad")
        expect(p.kind(of: pad(1, sender: touchscreen)) == .touchscreen, "the adapter's sender: touchscreen")
        var lineFromScreen = wheel(1); lineFromScreen.sender = touchscreen
        expect(p.kind(of: lineFromScreen) == .touchscreen, "the adapter's sender, any event form")
        expect(p.kind(of: pad(1, sender: 0)) == .touchpad, "no sender: touchpad")

        // Only the selected kind is inverted, every delta field; the others pass as they are.
        p.settings = ScrollSettings(mouse: true)
        var e = wheel(2); let w = e
        expect(p.process(&e) == (.mouse, true) && inverted(w, e), "mouse inverted")
        expect(e.delta1 == -2 && e.fixed1 == -2 && e.point1 == -20, "line, fixed-point and pixel deltas")
        e = pad(0); let q = e
        expect(p.process(&e) == (.touchpad, false) && e == q, "touchpad untouched")
        e = pad(0, sender: touchscreen); let t = e
        expect(p.process(&e) == (.touchscreen, false) && e == t, "touchscreen untouched")
        expect(p.counters.seen == [1, 1, 1] && p.counters.inverted == [1, 0, 0], "per kind counters")

        // A touchpad gesture and its momentum: inverted throughout, also after the
        // setting goes off mid-momentum and when momentum events carry no sender.
        p = ScrollPolicy(); p.settings = ScrollSettings(touchpad: true)
        let gesture: [ScrollEvent] = [pad(128, dy: 0), pad(1), pad(2), pad(2), pad(4, dy: 0),
                                      pad(0, 1, sender: 0), pad(0, 2, sender: 0)]
        for g in gesture {
            var x = g
            expect(p.process(&x) == (.touchpad, true) && inverted(g, x), "gesture inverted")
        }
        p.settings = ScrollSettings()
        for g in [pad(0, 2, sender: 0), pad(0, 3, dy: 0, sender: 0)] {
            var x = g
            expect(p.process(&x) == (.touchpad, true) && inverted(g, x), "momentum keeps its gesture's direction")
        }
        e = pad(1); let next = e
        expect(p.process(&e) == (.touchpad, false) && e == next, "the next gesture takes the new setting")
        expect(p.counters.inverted[1] == 9 && p.counters.seen[1] == 10 && p.counters.senderMissing == 4, "gesture counters")

        // A touchscreen gesture whose momentum has no sender stays a touchscreen one.
        p = ScrollPolicy(); p.touchscreenSenders = [touchscreen]; p.settings = ScrollSettings(touchscreen: true)
        for g in [pad(1, sender: touchscreen), pad(2, sender: touchscreen), pad(4, dy: 0, sender: touchscreen),
                  pad(0, 1, sender: 0), pad(0, 2, sender: 0), pad(0, 3, dy: 0, sender: 0)] {
            var x = g
            expect(p.process(&x) == (.touchscreen, true) && inverted(g, x), "touchscreen momentum")
        }
        // A wheel turn between gesture events does not end the gesture.
        p = ScrollPolicy(); p.settings = ScrollSettings(touchpad: true)
        var a = pad(1); p.process(&a)
        var m = wheel(1); expect(p.process(&m) == (.mouse, false) && m == wheel(1), "wheel beside a gesture")
        p.settings = ScrollSettings()
        var b = pad(2); expect(p.process(&b).inverted, "the gesture goes on as it began")
        // A gesture already running when the tap came up is decided at its first event.
        p = ScrollPolicy(); p.settings = ScrollSettings(touchpad: true)
        var mid = pad(0, 2, sender: 0); expect(p.process(&mid) == (.touchpad, true), "momentum first")
        var after = pad(0, 3, dy: 0, sender: 0); expect(p.process(&after).inverted, "and its end")
        var unphased = pad(0); p.settings = ScrollSettings()
        expect(!p.process(&unphased).inverted, "unphased continuous events decide per event")

        // Real CGEvents: the tap's reads and writes (the line delta set first recomputes
        // the others), for a continuous and a line event.
        guard let px = CGEvent(scrollWheelEvent2Source: nil, units: .pixel, wheelCount: 2, wheel1: 12, wheel2: -5, wheel3: 0),
              let ln = CGEvent(scrollWheelEvent2Source: nil, units: .line, wheelCount: 2, wheel1: 3, wheel2: 1, wheel3: 0) else {
            expect(false, "CGEvent"); return
        }
        px.setIntegerValueField(.scrollWheelEventScrollPhase, value: 2)
        let before = ScrollEvent(px, sender: typeCover)
        expect(before.continuous && before.point1 == 12 && before.point2 == -5 && before.scrollPhase == 2, "pixel event read")
        p = ScrollPolicy(); p.settings = ScrollSettings(mouse: true, touchpad: true)
        scrollTapEvent(px, &p, sender: typeCover)
        let afterPx = ScrollEvent(px, sender: typeCover)
        expect(inverted(before, afterPx), "pixel event: every delta field negated")
        let lineBefore = ScrollEvent(ln, sender: 0)
        expect(!lineBefore.continuous && lineBefore.delta1 == 3 && lineBefore.fixed1 != 0, "line event read")
        scrollTapEvent(ln, &p, sender: 0)
        expect(inverted(lineBefore, ScrollEvent(ln, sender: 0)), "line event: every delta field negated")
        expect(p.counters.writeMismatches == 0 && p.counters.inverted == [1, 1, 0], "writes read back")
        // An event of a kind not selected is left as it was.
        p.settings = ScrollSettings(touchscreen: true)
        let untouched = ScrollEvent(ln, sender: 0)
        scrollTapEvent(ln, &p, sender: 0)
        expect(ScrollEvent(ln, sender: 0) == untouched, "not selected: unchanged")
        print("PASS scroll policy: \(checks) checks")
    }
}
