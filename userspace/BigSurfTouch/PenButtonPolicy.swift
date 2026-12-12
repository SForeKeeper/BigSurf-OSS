// SPDX-License-Identifier: BSD-3-Clause
// The Bluetooth side of Surface Slim Pen 2 carries its top button; pressure,
// tilt, eraser, barrel and hover remain on the digitizer path. This file owns
// the report-independent contracts used by the live IOHID wrapper: exact
// product identity, descriptor filtering, observed press/release proof,
// debounce, gesture timing and detach cancellation.
import Foundation

public enum PenButtonGesture: String, CaseIterable { case click, doubleClick = "double-click", hold }

public struct PenButtonTiming: Equatable {
    public var debounceMs: UInt64, doubleClickMs: UInt64, holdMs: UInt64
    public init(debounceMs: UInt64 = 20, doubleClickMs: UInt64, holdMs: UInt64 = 500) {
        self.debounceMs = debounceMs; self.doubleClickMs = doubleClickMs; self.holdMs = holdMs
    }
}

public struct PenButtonStats: Equatable {
    public var presses = 0, clicks = 0, doubleClicks = 0, holds = 0
    public var duplicates = 0, malformed = 0, attaches = 0, detaches = 0, reconnects = 0
    public init() {}
}

public enum PenButtonElementType: Equatable { case inputButton, other }

/// One descriptor element. The top-button candidate must be an Input(Button)
/// on HID Usage Page 0x09 (Button), non-array, with logical values 0 and 1.
/// A 0...1 Axis, Misc or ScanCodes element is not a button candidate.
public struct PenButtonElement: Equatable {
    public let cookie: UInt32, usagePage: UInt32, usage: UInt32
    public let type: PenButtonElementType, array: Bool
    public let logicalMinimum: Int, logicalMaximum: Int
    public init(cookie: UInt32, usagePage: UInt32, usage: UInt32,
                type: PenButtonElementType = .inputButton, array: Bool = false,
                logicalMinimum: Int = 0, logicalMaximum: Int = 1) {
        self.cookie = cookie; self.usagePage = usagePage; self.usage = usage
        self.type = type; self.array = array
        self.logicalMinimum = logicalMinimum; self.logicalMaximum = logicalMaximum
    }
    public var momentaryButton: Bool {
        type == .inputButton && usagePage == 0x09 && !array && logicalMinimum == 0 && logicalMaximum == 1
    }
}

/// Microsoft Support documents this exact Bluetooth pairing name. Prefixes and
/// the digitizer's "Surface Pen Stash" identity are intentionally rejected.
public func penProductMatches(_ product: String) -> Bool { product == "Surface Slim Pen 2" }

public func penTopButtonCandidates(_ elements: [PenButtonElement]) -> [PenButtonElement] {
    elements.filter(\.momentaryButton)
}

public func selectPenTopButtonElement(_ elements: [PenButtonElement]) -> PenButtonElement? {
    let candidates = penTopButtonCandidates(elements)
    return candidates.count == 1 ? candidates[0] : nil
}

/// A unique descriptor candidate remains passive until the live device emits a
/// complete 1 then 0 transition. That first transition proves the mapping but
/// is consumed as evidence and never becomes an action.
public struct PenButtonEvidence: Equatable {
    public private(set) var sawPress = false
    public private(set) var proven = false
    public init() {}
    public mutating func observe(_ value: Int) -> Bool {
        guard value == 0 || value == 1, !proven else { return proven }
        if value == 1 { sawPress = true }
        else if sawPress { proven = true }
        return proven
    }
}

public struct PenButtonRecognition: Equatable {
    public var gestures: [PenButtonGesture] = []
    public var acceptedDown = false
    public var clusterEnded = false
    public init() {}
}

/// A monotonic-time gesture recognizer. Single click fires one millisecond
/// after the inclusive double-click window: a second down exactly at the
/// configured boundary still forms a double-click. Hold cancels the whole
/// click cluster. Duplicate, non-Boolean and out-of-order values do nothing.
public struct PenButtonRecognizer {
    public private(set) var stats = PenButtonStats()
    public private(set) var attached = false
    public private(set) var deadlineMs: UInt64?
    let timing: PenButtonTiming
    var down = false, held = false, second = false, pendingClick = false
    var downAt: UInt64 = 0, releasedAt: UInt64 = 0, lastAt: UInt64?

    public init(timing: PenButtonTiming) { self.timing = timing }

    public mutating func attach() {
        if attached { return }
        if stats.attaches > 0 { stats.reconnects += 1 }
        stats.attaches += 1; attached = true
        clearCluster()
    }

    public mutating func detach() {
        if attached { stats.detaches += 1 }
        attached = false; clearCluster(); lastAt = nil
    }

    public mutating func input(value: Int, atMs now: UInt64) -> [PenButtonGesture] {
        update(value: value, atMs: now).gestures
    }

    public mutating func update(value: Int, atMs now: UInt64) -> PenButtonRecognition {
        var result = PenButtonRecognition()
        guard value == 0 || value == 1 else { stats.malformed += 1; return result }
        guard attached else { stats.malformed += 1; return result }
        let nextDown = value != 0
        if let lastAt, now < lastAt { stats.malformed += 1; return result }
        if nextDown == down { stats.duplicates += 1; return result }
        if let lastAt, now - lastAt < timing.debounceMs { stats.duplicates += 1; return result }

        // A second down at the inclusive boundary must claim the pending click
        // before the timer is allowed to emit it.
        let claimsDouble = nextDown && !down && pendingClick && now <= releasedAt + timing.doubleClickMs
        if !claimsDouble {
            result.gestures.append(contentsOf: advance(toMs: now))
            result.clusterEnded = !result.gestures.isEmpty
        }

        lastAt = now; down = nextDown
        if nextDown {
            stats.presses += 1; result.acceptedDown = true
            downAt = now; held = false; second = claimsDouble
            deadlineMs = now + timing.holdMs
        } else if held {
            clearCluster(keepLast: true); result.clusterEnded = true
        } else if second {
            pendingClick = false; second = false; deadlineMs = nil
            stats.doubleClicks += 1; result.gestures.append(.doubleClick); result.clusterEnded = true
        } else {
            pendingClick = true; releasedAt = now
            deadlineMs = now + timing.doubleClickMs + 1
        }
        return result
    }

    public mutating func advance(toMs now: UInt64) -> [PenButtonGesture] {
        guard attached else { return [] }
        if down && !held && now >= downAt + timing.holdMs {
            held = true; pendingClick = false; second = false; deadlineMs = nil
            stats.holds += 1
            return [.hold]
        }
        if !down && pendingClick && now > releasedAt + timing.doubleClickMs {
            pendingClick = false; deadlineMs = nil
            stats.clicks += 1
            return [.click]
        }
        return []
    }

    mutating func clearCluster(keepLast: Bool = false) {
        down = false; held = false; second = false; pendingClick = false
        downAt = 0; releasedAt = 0; deadlineMs = nil
        if !keepLast { lastAt = nil }
    }
}

public let penTopButtonActionKeys: [PenButtonGesture: String] = [
    .click: "PenTopButtonClickAction",
    .doubleClick: "PenTopButtonDoubleClickAction",
    .hold: "PenTopButtonHoldAction",
]
