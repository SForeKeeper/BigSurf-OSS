// SPDX-License-Identifier: BSD-3-Clause
// Ace S5b: scroll direction per device kind. macOS has one "Natural scrolling"
// switch (com.apple.swipescrolldirection) for every device; this tap flips the sign of
// the scroll events of the kinds selected, relative to that switch, which it leaves
// alone. Settings: the agent domain's ScrollInvertMouse, ScrollInvertTouchpad and
// ScrollInvertTouchscreen (booleans, absent = off); with all three off no tap exists.
//
// Kinds, per event:
//  - touchscreen: the event's IOHIDEvent was sent by a service under BigSurfTouchAdapter
//    (the touchscreen's VoodooInput bridge and its multitouch event driver, or its own
//    HID event service). The sender id is read through CGEventCopyIOHIDEvent and
//    IOHIDEventGetSenderID (private, looked up at start); without them, or with no
//    adapter in the registry, touchscreen scroll is indistinguishable from the touchpad's
//    (both are VoodooInput trackpads to macOS) and counts as touchpad;
//  - touchpad: any other continuous event (pixel deltas, scroll and momentum phases);
//  - mouse: a non-continuous (line) event.
// A phased gesture keeps the kind and the decision it began with until its momentum
// ends, so momentum never runs against the gesture, even when its events carry no
// sender or a setting changes meanwhile.
import CoreGraphics
import Darwin
import Foundation
import IOKit

enum ScrollKind: Int, CaseIterable {
    case mouse, touchpad, touchscreen
    var key: String { self == .mouse ? "Mouse" : self == .touchpad ? "Touchpad" : "Touchscreen" }
}

struct ScrollSettings: Equatable {
    var mouse = false, touchpad = false, touchscreen = false
    static let domain = "org.bigsurf.touch-keyboard"
    static let keys = ["ScrollInvertMouse", "ScrollInvertTouchpad", "ScrollInvertTouchscreen"]
    /// Ace (aced, AgentPreferences) posts this after a write; the agent also polls.
    static let notification = "org.bigsurf.touch-keyboard.settings"
    var any: Bool { mouse || touchpad || touchscreen }
    func inverts(_ kind: ScrollKind) -> Bool { kind == .mouse ? mouse : kind == .touchpad ? touchpad : touchscreen }
    init(mouse: Bool = false, touchpad: Bool = false, touchscreen: Bool = false) {
        self.mouse = mouse; self.touchpad = touchpad; self.touchscreen = touchscreen
    }
    /// From preference lookups; absent or not a boolean is off.
    init(_ value: (String) -> Any?) {
        func on(_ key: String) -> Bool { (value(key) as? Bool) ?? false }
        self.init(mouse: on(Self.keys[0]), touchpad: on(Self.keys[1]), touchscreen: on(Self.keys[2]))
    }
}

/// The scroll event fields the tap reads and writes (CGEventField names).
struct ScrollEvent: Equatable {
    var continuous = false
    var scrollPhase: Int64 = 0      // scrollWheelEventScrollPhase: 1 began, 2 changed, 4 ended, 8 cancelled, 128 may begin
    var momentumPhase: Int64 = 0    // scrollWheelEventMomentumPhase: 1 begin, 2 continue, 3 end
    var delta1: Int64 = 0, delta2: Int64 = 0    // scrollWheelEventDeltaAxis1/2 (lines; 1 vertical, 2 horizontal)
    var fixed1 = 0.0, fixed2 = 0.0              // scrollWheelEventFixedPtDeltaAxis1/2 (16.16)
    var point1: Int64 = 0, point2: Int64 = 0    // scrollWheelEventPointDeltaAxis1/2 (pixels)
    var sender: UInt64 = 0                      // the IOHIDEvent's sender id, 0 unknown

    mutating func invert() {
        delta1 = -delta1; delta2 = -delta2; fixed1 = -fixed1; fixed2 = -fixed2; point1 = -point1; point2 = -point2
    }
}

struct ScrollCounters: Equatable {
    var seen = [UInt64](repeating: 0, count: 3), inverted = [UInt64](repeating: 0, count: 3)
    var reenables: UInt64 = 0       // the tap re-enabled after the system disabled it
    var senderMissing: UInt64 = 0   // continuous events whose sender could not be read
    var writeMismatches: UInt64 = 0 // inverted events whose fields did not read back as written
    var lastSender: UInt64 = 0
}

/// The classification and inversion, on fields only (the tap feeds it CGEvent fields).
struct ScrollPolicy {
    var settings = ScrollSettings()
    var touchscreenSenders: Set<UInt64> = []
    private(set) var counters = ScrollCounters()
    /// The running phased gesture: its kind and whether it is inverted.
    private var gesture: (kind: ScrollKind, invert: Bool)?

    func kind(of e: ScrollEvent) -> ScrollKind {
        if e.sender != 0 && touchscreenSenders.contains(e.sender) { return .touchscreen }
        return e.continuous ? .touchpad : .mouse
    }

    /// Classifies `e`, inverts it when its kind is selected, counts it; returns its kind
    /// and whether it was inverted.
    @discardableResult
    mutating func process(_ e: inout ScrollEvent) -> (kind: ScrollKind, inverted: Bool) {
        if e.continuous {
            if e.sender == 0 { counters.senderMissing += 1 } else { counters.lastSender = e.sender }
        }
        let decision: (kind: ScrollKind, invert: Bool)
        if e.scrollPhase != 0 || e.momentumPhase != 0 {
            // A gesture starts at may-begin or began; one already running when the tap
            // came up starts here.
            if e.scrollPhase == 128 || e.scrollPhase == 1 || gesture == nil {
                let k = kind(of: e); gesture = (k, settings.inverts(k))
            }
            decision = gesture!
            if e.momentumPhase == 3 { gesture = nil }
        } else {
            let k = kind(of: e); decision = (k, settings.inverts(k))
        }
        counters.seen[decision.kind.rawValue] += 1
        if decision.invert { e.invert(); counters.inverted[decision.kind.rawValue] += 1 }
        return (decision.kind, decision.invert)
    }
    mutating func reenabled() { counters.reenables += 1 }
    mutating func writeMismatch() { counters.writeMismatches += 1 }
}

extension ScrollEvent {
    init(_ event: CGEvent, sender: UInt64) {
        continuous = event.getIntegerValueField(.scrollWheelEventIsContinuous) != 0
        scrollPhase = event.getIntegerValueField(.scrollWheelEventScrollPhase)
        momentumPhase = event.getIntegerValueField(.scrollWheelEventMomentumPhase)
        delta1 = event.getIntegerValueField(.scrollWheelEventDeltaAxis1)
        delta2 = event.getIntegerValueField(.scrollWheelEventDeltaAxis2)
        fixed1 = event.getDoubleValueField(.scrollWheelEventFixedPtDeltaAxis1)
        fixed2 = event.getDoubleValueField(.scrollWheelEventFixedPtDeltaAxis2)
        point1 = event.getIntegerValueField(.scrollWheelEventPointDeltaAxis1)
        point2 = event.getIntegerValueField(.scrollWheelEventPointDeltaAxis2)
        self.sender = sender
    }
    /// Writes the deltas: the line deltas first, because setting one recomputes the
    /// others, then the pixel and the fixed-point deltas. Returns whether all six read
    /// back as written.
    func write(to event: CGEvent) -> Bool {
        event.setIntegerValueField(.scrollWheelEventDeltaAxis1, value: delta1)
        event.setIntegerValueField(.scrollWheelEventDeltaAxis2, value: delta2)
        event.setIntegerValueField(.scrollWheelEventPointDeltaAxis1, value: point1)
        event.setIntegerValueField(.scrollWheelEventPointDeltaAxis2, value: point2)
        event.setDoubleValueField(.scrollWheelEventFixedPtDeltaAxis1, value: fixed1)
        event.setDoubleValueField(.scrollWheelEventFixedPtDeltaAxis2, value: fixed2)
        let back = ScrollEvent(event, sender: sender)
        return back.delta1 == delta1 && back.delta2 == delta2 && back.point1 == point1 && back.point2 == point2 &&
               back.fixed1 == fixed1 && back.fixed2 == fixed2
    }
}
/// The policy on one tap event; the tap callback's body.
func scrollTapEvent(_ event: CGEvent, _ policy: inout ScrollPolicy, sender: UInt64) {
    var e = ScrollEvent(event, sender: sender)
    if policy.process(&e).inverted && !e.write(to: event) { policy.writeMismatch() }
}
