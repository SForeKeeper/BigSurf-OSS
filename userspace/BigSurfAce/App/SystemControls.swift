// SPDX-License-Identifier: BSD-3-Clause
// The quick panel's macOS controls: display brightness and size, Night Shift, True
// Tone, output volume and mute, Bluetooth, Stage Manager, the keyboard backlight, Low Power
// Mode, dimming on battery, and the lock time. Each is the system's own setting. The app holds only the last
// reading (AppModel.system), which a SystemControlling backend takes from macOS at launch,
// when a panel opens, while it is shown and after each write (SystemControlsLive.swift), so the
// panel, Control Center and System Settings show the same value whichever of them changed it.
// This file says what is read, what a tap asks macOS for, which mode a display size means,
// and the control drawn for each reading (QuickPanel.swift places them in its modules). A
// reading macOS does not offer on this Mac is nil and has no control. No AppKit and no
// system framework here, so it is host-tested.
import Foundation

/// A size of the built-in display in points, as System Settings > Displays lists it.
public struct DisplaySize: Equatable {
    public var width: Int, height: Int
    public init(_ width: Int, _ height: Int) { self.width = width; self.height = height }
    public var title: String { "\(width) × \(height)" }
}

/// One mode of the built-in display as CoreGraphics lists it.
public struct PanelMode: Equatable {
    public var width: Int, height: Int, pixelWidth: Int, pixelHeight: Int
    public var hz: Double
    public var usable: Bool
    /// The mode runs the panel's variable-refresh timing (ProMotion): the Display kext's twin of a
    /// fixed mode, or a scaled mode CoreDisplay derived from that twin. Set by isTwin(ioModeID:variable:).
    public var twin: Bool
    public init(width: Int, height: Int, pixelWidth: Int, pixelHeight: Int, hz: Double, usable: Bool = true, twin: Bool = false) {
        self.width = width; self.height = height; self.pixelWidth = pixelWidth; self.pixelHeight = pixelHeight
        self.hz = hz; self.usable = usable; self.twin = twin
    }
    /// Whether IOKit mode ID `id` is a twin: in the kext's ID range 0x20000000-0x3fffffff with
    /// 0x10000000 set (drivers/Display/KmsHead.hpp idBase and idTwin; the touch agent's
    /// PanelModeInfo.isTwin reads the same bits).
    public static func isTwin(ioModeID id: Int32) -> Bool {
        let u = UInt32(bitPattern: id)
        return u & 0xe0000000 == 0x20000000 && u & 0x10000000 != 0
    }
    /// Whether the mode with IOKit ID `id` is variable refresh. `variable` is WindowServer's flag by
    /// IOKit mode ID (BuiltInDisplay.variableModes in SystemControlsLive.swift). It is what tells a
    /// scaled size's twin-derived mode from its fixed 120 Hz mode: CoreDisplay numbers the scaled modes
    /// itself (0x80003000 and up), so they carry none of the kext's ID bits. Those bits answer first for
    /// the kext's own listed modes, so a missing or contrary flag never hides the twin.
    public static func isTwin(ioModeID id: Int32, variable: [Int32: Bool]?) -> Bool {
        isTwin(ioModeID: id) || variable?[id] == true
    }
    public var size: DisplaySize { DisplaySize(width, height) }
    var hiDPI: Bool { pixelWidth > width }
    var rate: Int { hz > 0 ? Int(hz.rounded()) : 0 }
}

/// The sizes offered for the built-in display, and the mode configured for one.
public enum DisplaySizePlan {
    /// The modes a size is taken from: the HiDPI ones, as System Settings lists for a Retina panel;
    /// every usable mode on a display that has none.
    static func pool(_ modes: [PanelMode]) -> [PanelMode] {
        let usable = modes.filter { $0.usable }, sharp = usable.filter { $0.hiDPI }
        return sharp.isEmpty ? usable : sharp
    }

    /// The sizes, each once, from the largest text (fewest points) to the most space.
    public static func sizes(_ modes: [PanelMode]) -> [DisplaySize] {
        var seen: [DisplaySize] = []
        for m in pool(modes) where !seen.contains(m.size) { seen.append(m.size) }
        return seen.sorted { ($0.width, $0.height) < ($1.width, $1.height) }
    }

    /// The index in `modes` of the mode to configure for `size`: the one that keeps what the panel
    /// runs now, its rate and whether it is the variable-refresh twin, so a new size does not also
    /// change the refresh rate the owner chose (display.panel-refresh). A size that lacks that mode
    /// gets its fixed mode at the same rate, else its fastest. nil when no mode has the size.
    public static func mode(for size: DisplaySize, current: PanelMode, modes: [PanelMode]) -> Int? {
        let pool = pool(modes)
        let fit = modes.indices.filter { modes[$0].size == size && pool.contains(modes[$0]) }
        func first(_ match: (PanelMode) -> Bool) -> Int? { fit.first { match(modes[$0]) } }
        return first { $0.rate == current.rate && $0.twin == current.twin }
            ?? first { $0.rate == current.rate && !$0.twin }
            ?? fit.max { (modes[$0].rate, modes[$0].twin ? 0 : 1) < (modes[$1].rate, modes[$1].twin ? 0 : 1) }
    }
}

/// What macOS reads now for each control. nil (or empty) where this Mac has no such control.
public struct SystemState: Equatable {
    /// The built-in display's brightness, 0 to 1 of the range its driver publishes.
    public var brightness: Double?
    /// The built-in display's sizes (DisplaySizePlan.sizes), and the one it runs; nil while it runs a mode that is none of them.
    public var displaySizes: [DisplaySize] = []
    public var displaySize: DisplaySize?
    public var nightShift: Bool?
    public var trueTone: Bool?
    public var darkMode: Bool?
    /// The default output device's volume, 0 to 1, and whether it is muted.
    public var volume: Double?
    public var muted: Bool?
    /// nil without a Bluetooth controller, and while macOS gives the app no Bluetooth access.
    public var bluetooth: Bool?
    public var stageManager: Bool?
    /// The backlit keyboard's level, 0 to 1.
    public var keyboardBacklight: Double?
    /// Low Power Mode per power source, as System Settings > Battery keeps it.
    public var lowPower: [SystemPower.Source: Bool] = [:]
    public var dimOnBattery: Bool?
    /// Display sleep, the screen saver and the password delay, which together are the lock time.
    public var lockTime: LockTime.Reading?
    public init() {}
}

/// One change the user asked for on a control the app itself can write.
public enum SystemChange: Equatable {
    case brightness(Double), displaySize(DisplaySize), nightShift(Bool), trueTone(Bool), darkMode(Bool)
    case volume(Double), mute(Bool)
    case bluetooth(Bool)
    case stageManager(Bool), keyboardBacklight(Double)
}

/// macOS behind the controls. The app has one for the login session (LiveSystemControls); the
/// tests and the development build have doubles.
public protocol SystemControlling: AnyObject {
    /// Reads every control. `done` runs once, on any thread.
    func read(_ done: @escaping (SystemState) -> Void)
    /// Makes one change and reads again. Changes take effect in the order of the calls, and a `read`
    /// asked for after a change reports it. `done` runs at most once, on any thread: not at all when
    /// a later change is already waiting, whose reading replaces this one.
    func apply(_ change: SystemChange, _ done: @escaping (SystemState) -> Void)
    /// Set by the model; called on any thread when macOS reports a change the backend watches
    /// (the volume keys, another output device, a display reconfiguration).
    var onChange: (() -> Void)? { get set }
}

/// The macOS controls of the panel, by control id.
public enum SystemControl: String, CaseIterable {
    case brightness = "system.brightness", displaySize = "system.display-size"
    case nightShift = "system.night-shift", trueTone = "system.true-tone", darkMode = "system.dark-mode"
    case volume = "system.volume", mute = "system.mute"
    case bluetooth = "system.bluetooth", stageManager = "system.stage-manager"
    case keyboardBacklight = "system.keyboard-backlight"
    case lowPower = "system.low-power", dimOnBattery = "system.dim-on-battery"
    case lockTime = "system.lock-time"

    /// A level in percent: brightness, volume, the keyboard backlight.
    static let percent = SliderScale(lo: 0, hi: 100, step: 1, unit: "%")
    /// What a step button moves a percent level by: a sixteenth, as the brightness and volume keys do.
    static let keyStep = 6

    /// Low Power Mode's choices, as System Settings > Battery words them.
    static let never = "never", onBattery = "battery", onAdapter = "adapter", always = "always"
    static let lowPowerChoices = [(never, "Never"), (onBattery, "On Battery"), (onAdapter, "On Adapter"), (always, "Always")]

    static func inPercent(_ part: Double) -> Int { Int((min(1, max(0, part)) * 100).rounded()) }
}

extension AppModel {
    /// The control for `c` from the last reading, or nil where macOS offers none on this Mac.
    func systemControl(_ c: SystemControl) -> QuickControl? {
        let s = system
        func make(_ title: String, _ symbol: String, _ form: QuickControl.Form, _ value: String, _ detail: String,
                  enabled: Bool = true, note: String? = nil, problem: Bool = false, live: Bool = false,
                  confirmed: Bool = false) -> QuickControl {
            QuickControl(id: c.rawValue, setting: nil, title: title, symbol: symbol, form: form, enabled: enabled, value: value,
                         note: note, problem: problem, detail: detail, live: live, confirmed: confirmed)
        }
        func toggle(_ on: Bool?, _ title: String, _ symbol: String, _ detail: String) -> QuickControl? {
            on.map { make(title, symbol, .toggle(on: $0), $0 ? "On" : "Off", detail) }
        }
        func level(_ part: Double?, _ title: String, _ symbol: String, _ detail: String) -> QuickControl? {
            part.map { SystemControl.inPercent($0) }.map {
                make(title, symbol, .level(SystemControl.percent, value: $0), "\($0)%", detail, live: true)
            }
        }
        switch c {
        case .brightness:
            return level(s.brightness, "Brightness", "sun.max.fill", "The built-in display's brightness, as Control Center sets it.")
        case .displaySize:
            // One size is no choice.
            guard s.displaySizes.count > 1 else { return nil }
            let marks = s.displaySizes.enumerated().map { SliderScale.Landmark($0.offset, $0.element.title) }
            let scale = SliderScale(lo: 0, hi: s.displaySizes.count - 1, step: 1, landmarks: marks)
            let now = s.displaySize.flatMap { s.displaySizes.firstIndex(of: $0) }
            return make("Display size", "textformat.size", .level(scale, value: now), now.map { scale.label($0) } ?? "Another size",
                        "Larger text with minus, more space with plus, then a tap on the size to use it: the sizes System Settings "
                        + "lists for the built-in display.", confirmed: true)
        case .nightShift:
            return toggle(s.nightShift, "Night Shift", "sunset.fill", "Warmer display colours, as Night Shift in System Settings.")
        case .trueTone:
            return toggle(s.trueTone, "True Tone", "circle.lefthalf.filled", "Display colours that follow the ambient light.")
        case .darkMode:
            return toggle(s.darkMode, "Dark Mode", "moon.circle.fill", "macOS Dark or Light system appearance, as in Control Center.")
        case .volume:
            return level(s.volume, "Volume", "speaker.wave.2.fill", "The sound output's volume, as the volume keys set it.")
        case .mute:
            return toggle(s.muted, "Mute", "speaker.slash.fill", "Silences the sound output without changing its volume.")
        case .bluetooth:
            return toggle(s.bluetooth, "Bluetooth", "wave.3.right", "Bluetooth on or off, as in Control Center.")
        case .stageManager:
            return toggle(s.stageManager, "Stage Manager", "squares.leading.rectangle", "Stage Manager on or off, as in Control Center.")
        case .keyboardBacklight:
            return level(s.keyboardBacklight, "Keyboard backlight", "light.max", "The keyboard's backlight level.")
        case .lowPower:
            guard let battery = s.lowPower[.battery], let adapter = s.lowPower[.adapter] else { return nil }
            let chosen = battery ? (adapter ? SystemControl.always : SystemControl.onBattery) : (adapter ? SystemControl.onAdapter : SystemControl.never)
            let segments = SystemControl.lowPowerChoices.map { QuickControl.Segment(id: $0.0, title: $0.1, unavailable: nil) }
            let why = systemErrors[c.rawValue]
            return make("Low Power Mode", "battery.25percent", .segments(segments, selected: chosen),
                        segments.first { $0.id == chosen }?.title ?? "", "When macOS runs in Low Power Mode, as System Settings > Battery.",
                        enabled: connection == .connected, note: why.map { "Low Power Mode: " + $0 }, problem: why != nil)
        case .dimOnBattery:
            guard let on = s.dimOnBattery else { return nil }
            let why = systemErrors[c.rawValue]
            return make("Dim on battery", "sun.min", .toggle(on: on), on ? "On" : "Off",
                        "Slightly dim the display on battery, as System Settings > Battery > Options.",
                        enabled: connection == .connected, note: why.map { "Dim on battery: " + $0 }, problem: why != nil)
        case .lockTime:
            guard let lock = s.lockTime, !lock.displaySleep.isEmpty else { return nil }
            let segments = LockTime.presets.map { QuickControl.Segment(id: String($0), title: LockTime.title($0), unavailable: nil) }
            let why = systemErrors[c.rawValue]
            // Not the preset's title alone: a reading that is none of the presets (System Settings' own times,
            // no password, or an unknown source timer) still says when the Mac locks or that the timer is unknown.
            let activeSource: SystemPower.Source? = onBattery.map { $0 ? .battery : .adapter }
            return make("Lock Screen", "lock.display", .segments(segments, selected: lock.chosen.map(String.init) ?? ""),
                        lock.summary(activeSource),
                        "How long the Mac waits with no input before the display turns off and the password is asked for, "
                        + "on battery and on the adapter, as System Settings > Lock Screen. The standby that follows display "
                        + "sleep starts with it.",
                        enabled: connection == .connected, note: why.map { "Lock Screen: " + $0 }, problem: why != nil)
        }
    }

    /// A system switch tapped.
    func systemSetOn(_ c: SystemControl, _ on: Bool) {
        guard let control = systemControl(c), control.enabled, case .toggle(let now) = control.form else { return }
        guard on != now else { return }
        switch c {
        case .nightShift: systemApply(.nightShift(on)) { $0.nightShift = on }
        case .trueTone: systemApply(.trueTone(on)) { $0.trueTone = on }
        case .darkMode: systemApply(.darkMode(on)) { $0.darkMode = on }
        case .mute: systemApply(.mute(on)) { $0.muted = on }
        case .bluetooth: systemApply(.bluetooth(on)) { $0.bluetooth = on }
        case .stageManager: systemApply(.stageManager(on)) { $0.stageManager = on }
        case .dimOnBattery: systemPower(c, .dimOnBattery, [.battery: on]) { $0.dimOnBattery = on }
        default: break
        }
    }

    /// A Low Power Mode choice tapped: only the sources whose value changes are written. A lock-time preset tapped:
    /// aced writes all of it, even when the reading already matches, since the tap may be what restores a part
    /// System Settings changed.
    func systemSelect(_ c: SystemControl, _ choice: String) {
        if c == .lockTime { return systemLockTime(choice) }
        guard c == .lowPower, let control = systemControl(c), control.enabled, case .segments(let segments, let now) = control.form,
              choice != now, segments.contains(where: { $0.id == choice }) else { return }
        let want: [SystemPower.Source: Bool] = [.battery: choice == SystemControl.onBattery || choice == SystemControl.always,
                                                .adapter: choice == SystemControl.onAdapter || choice == SystemControl.always]
        systemPower(c, .lowPower, want.filter { system.lowPower[$0.key] != $0.value }) { $0.lowPower = want }
    }

    private func systemLockTime(_ choice: String) {
        guard let control = systemControl(.lockTime), control.enabled, let minutes = Int(choice), LockTime.presets.contains(minutes) else { return }
        systemAced(.lockTime, ActionCatalog.lockTime, LockTime.arguments(minutes)) { s in
            guard var lock = s.lockTime else { return }
            for source in SystemPower.Source.allCases { lock.displaySleep[source] = minutes }
            lock.screenSaverIdle = 0
            if minutes > 0 { lock.gracePeriod = LockTime.immediately }
            s.lockTime = lock
        }
    }

    /// A system level moved to `value` by a drag of its thumb, a step button or a key, or the display size the user
    /// chose and then confirmed. This is the one place a level (the output volume among them) is written: nothing
    /// calls it for a launch, a reading or a refresh.
    func systemSetLevel(_ c: SystemControl, _ value: Int) {
        guard let control = systemControl(c), control.enabled, case .level(let scale, let now) = control.form else { return }
        let v = scale.quantise(Double(value))
        guard v != now else { return }
        let part = Double(v) / 100
        switch c {
        case .brightness: systemApply(.brightness(part)) { $0.brightness = part }
        case .volume: systemApply(.volume(part)) { $0.volume = part }
        case .keyboardBacklight: systemApply(.keyboardBacklight(part)) { $0.keyboardBacklight = part }
        case .displaySize:
            let size = system.displaySizes[v]
            systemApply(.displaySize(size)) { $0.displaySize = size }
        default: break
        }
    }

    /// One press of a level's step button. A level with no reading does not move: there is no value to step from.
    /// The display size does not move either: its step buttons only choose, in the panel, and the confirming tap
    /// arrives through systemSetLevel.
    func systemStep(_ c: SystemControl, by steps: Int) {
        guard let control = systemControl(c), !control.confirmed, case .level(_, let now?) = control.form else { return }
        systemSetLevel(c, now + steps * SystemControl.keyStep)
    }
}
