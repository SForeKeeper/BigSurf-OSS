// SPDX-License-Identifier: BSD-3-Clause
// what each control shows for the capability under it: a slider's hardware
// steps and the words at its landmarks, the three trackpad gestures behind one
// stored choice, a device's scroll direction, the one power mode picker over the
// scheduler and the engine, and when a row needs a line under it. No SwiftUI
// here, so it is host-tested.
import Foundation

/// A slider over a setting's integer range: it stops only at values the hardware
/// takes, and names the ones worth naming.
public struct SliderScale: Equatable {
    public struct Landmark: Equatable {
        public var value: Int, label: String
        public init(_ value: Int, _ label: String) { self.value = value; self.label = label }
    }
    public var lo: Int, hi: Int, step: Int
    public var unit: String
    public var landmarks: [Landmark]

    public init(lo: Int, hi: Int, step: Int, unit: String = "", landmarks: [Landmark] = []) {
        self.lo = lo; self.hi = max(lo, hi); self.step = max(1, step); self.unit = unit
        self.landmarks = landmarks.filter { $0.value >= lo && $0.value <= max(lo, hi) }
    }

    /// The catalog kind as aced narrowed it to the attached hardware's range.
    public init(_ kind: SettingKind, landmarks: [Landmark] = []) {
        self.init(lo: kind.minimum ?? 0, hi: kind.maximum ?? 0, step: kind.step ?? 1, unit: kind.unit ?? "", landmarks: landmarks)
    }

    public var steps: Int { (hi - lo) / step + 1 }
    /// Tick marks: one per step while they stay apart, else none (the landmarks carry the scale).
    public var ticks: Int { steps <= 21 ? steps : 0 }

    /// The hardware value nearest a slider position.
    public func quantise(_ x: Double) -> Int {
        let n = ((x - Double(lo)) / Double(step)).rounded()
        return min(hi, max(lo, lo + Int(n) * step))
    }

    /// The value in words: its landmark's label, else the number with its unit.
    public func label(_ value: Int) -> String {
        if let l = landmarks.first(where: { $0.value == value }) { return l.label }
        return unit.isEmpty ? String(value) : (unit == "%" ? "\(value)%" : "\(value) \(unit)")
    }

    // MARK: a finger on the slider

    /// Where the thumb's centre lies for `value`, in points along a track `width` long whose thumb is `thumb` wide.
    private func centre(_ value: Int, width: Double, thumb: Double) -> Double {
        Double(value - lo) / Double(max(1, hi - lo)) * max(1, width - thumb) + thumb / 2
    }

    /// Whether a touch that lands `x` points along the track is on the thumb showing `value` (within `reach`
    /// of its centre). Only such a touch may move the level: one anywhere else on the track changes nothing,
    /// so a stray tap never sets the volume or the brightness to where it fell.
    public func grabs(at x: Double, value: Int, width: Double, thumb: Double, reach: Double) -> Bool {
        abs(x - centre(value, width: width, thumb: thumb)) <= reach
    }

    /// The value once the thumb, grabbed while it showed `from`, has moved `moved` points along the track.
    public func dragged(from: Int, moved: Double, width: Double, thumb: Double) -> Int {
        quantise(Double(from) + moved / max(1, width - thumb) * Double(hi - lo))
    }

    // MARK: the scales of the settings tuned by feel

    /// TouchpadButtonPressThreshold: the Flex's three press forces, 110 g to 190 g.
    public static func clickPressure(_ kind: SettingKind) -> SliderScale {
        let lo = kind.minimum ?? 1, hi = max(lo, kind.maximum ?? 3)
        let names = ["Light", "Medium", "Firm"]
        let marks = (lo...hi).map { v -> Landmark in
            let grams = hi == lo ? 110 : 110 + (190 - 110) * (v - lo) / (hi - lo)
            let name = hi - lo == 2 ? names[v - lo] : (v == lo ? names[0] : v == hi ? names[2] : "\(v)")
            return Landmark(v, "\(name) (about \(grams) g)")
        }
        return SliderScale(lo: lo, hi: hi, step: 1, landmarks: marks)
    }

    /// TouchpadHapticIntensity: 0 is no click at all; the rest is the strength in percent.
    public static func haptic(_ kind: SettingKind) -> SliderScale {
        let lo = kind.minimum ?? 0, hi = max(lo, kind.maximum ?? 100)
        return SliderScale(lo: lo, hi: hi, step: 1, unit: "%", landmarks: lo == 0 ? [Landmark(0, "Off")] : [])
    }

    /// The word for a strength within its range: Off, Light, Medium or Strong.
    public func strength(_ value: Int) -> String {
        if value <= lo && lo == 0 { return "Off" }
        let part = Double(value - lo) / Double(max(1, hi - lo))
        return part < 0.34 ? "Light" : part < 0.67 ? "Medium" : "Strong"
    }

    /// QuietTimeAfterTyping: 0 switches it off.
    public static func quietTime(_ kind: SettingKind) -> SliderScale {
        SliderScale(kind, landmarks: [Landmark(0, "Off")])
    }

    /// ChargeLimit: 100 is the firmware's adaptive charging.
    public static func chargeLimit(_ kind: SettingKind) -> SliderScale {
        SliderScale(kind, landmarks: [Landmark(100, "100% (adaptive charging)")])
    }
}

/// touch.trackpad-gestures: three switches behind the one choice the touch driver
/// takes (TouchGestures.hpp formatTrackpad: zoom, rotate, multi in that order).
public struct TrackpadGestureSet: Equatable {
    public var zoom: Bool, rotate: Bool, multi: Bool
    public init(zoom: Bool, rotate: Bool, multi: Bool) { self.zoom = zoom; self.rotate = rotate; self.multi = multi }

    public init(choice: String) {
        let parts = Set(choice.split(separator: ",").map(String.init))
        let all = choice == "all"
        zoom = all || parts.contains("zoom"); rotate = all || parts.contains("rotate"); multi = all || parts.contains("multi")
    }

    public var choice: String {
        if zoom && rotate && multi { return "all" }
        let parts = [zoom ? "zoom" : nil, rotate ? "rotate" : nil, multi ? "multi" : nil].compactMap { $0 }
        return parts.isEmpty ? "none" : parts.joined(separator: ",")
    }
}

/// The power mode picker: the scheduler takes the mode while it runs,
/// else the power engine does. One control edits whichever takes it now.
public struct PowerModeTarget: Equatable {
    public var settingID: String
    public var choices: [Choice]
    public var selected: String
    /// Who runs the mode, for the line under the picker.
    public var runner: String

    static let titles = ["auto": "Automatic", "default": "As the Surface started", "performance": "Performance", "balanced": "Balanced"]

    public static func now(scheduler: SettingState?, engine: SettingState?) -> PowerModeTarget? {
        func target(_ s: SettingState, _ runner: String) -> PowerModeTarget {
            var selected = ""
            if case .choice(let c)? = s.value { selected = c }
            let choices = (s.descriptor.kind.choices ?? []).map { Choice($0.id, titles[$0.id] ?? $0.title) }
            return PowerModeTarget(settingID: s.descriptor.id, choices: choices, selected: selected, runner: runner)
        }
        if let s = scheduler, s.descriptor.available { return target(s, "the scheduler") }
        if let e = engine, e.descriptor.available { return target(e, "the power engine") }
        return nil
    }
}

extension AppModel {
    /// The line a control shows under itself, or nil while there is nothing to say:
    /// a value the driver took, or a driver default, needs no words.
    public func note(_ s: SettingState) -> String? {
        if errors[s.descriptor.id] != nil || s.descriptor.unavailableReason != nil { return statusLine(s) }
        if inFlight.contains(s.descriptor.id) { return nil }
        switch s.apply.state {
        case .applied, .notStored, .engineDefault: return nil
        case .unavailable, .noDriver, .pending, .refused, .bootArgument, .held: return statusLine(s)
        }
    }

    public func isProblem(_ s: SettingState) -> Bool { errors[s.descriptor.id] != nil || s.apply.state == .refused }

    /// Whether the hardware under a setting is here now: an instance of its driver serves it.
    public func hardwarePresent(_ id: String) -> Bool { (state(id)?.apply.instances ?? 0) > 0 }

    /// A control tuned by feel is usable only on hardware that is attached; `absent` says what to attach.
    public func feelDisabledReason(_ id: String, absent: String) -> String? {
        guard let s = state(id) else { return "aced does not list this setting." }
        if let reason = s.descriptor.unavailableReason { return reason }
        if connection != .connected { return "aced is not connected." }
        return hardwarePresent(id) ? nil : absent
    }

    /// A device's scroll direction in two words, given its inversion and macOS's Natural scrolling.
    public static func scrollWord(inverted: Bool, systemNatural: Bool) -> String {
        systemNatural != inverted ? "natural" : "traditional"
    }

    /// The one power mode picker's target now.
    public var powerModeTarget: PowerModeTarget? {
        PowerModeTarget.now(scheduler: state("performance.scheduler-mode"), engine: state("performance.engine-mode"))
    }

    /// The trackpad gestures macOS gets from the touchscreen, as three switches.
    public var trackpadGestures: TrackpadGestureSet? {
        guard let s = state("touch.trackpad-gestures"), case .choice(let c)? = s.value else { return nil }
        return TrackpadGestureSet(choice: c)
    }

    /// The sections of a pane with the settings aced lists now, and its unplaced settings last.
    public func sections(_ pane: AcePane) -> [PaneSection] {
        var list = (PaneLayout.sections[pane] ?? []).map { s -> PaneSection in
            var s = s
            s.settings = s.settings.filter { state($0) != nil }
            s.actions = s.actions.filter { id in actions.contains { $0.id == id } }
            return s
        }
        let more = PaneLayout.unplaced(settings.map { $0.descriptor }, in: pane)
        if !more.isEmpty { list.append(PaneSection(id: "more", title: pane == .display ? "More" : "Other", settings: more)) }
        return list
    }

    /// The part of the status report a pane shows as its device's state.
    public func deviceItems(_ ids: [String]) -> [StatusItem] { ids.compactMap { status?.item($0) } }
}
