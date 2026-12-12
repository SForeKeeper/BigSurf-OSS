// SPDX-License-Identifier: BSD-3-Clause
// Ace S12: the quick controls, shown in the menu-bar panel and in the floating
// panel the `ace-panel` action opens. A BigSurf control reads and writes the same aced
// setting as its pane (AppModel), so a change made anywhere shows in both. A macOS control
// (brightness, volume, Night Shift and the rest, SystemControls.swift) reads and
// writes the system's own setting, and has no pane here. This file says which controls
// there are for the settings and actions aced lists and for what macOS offers, in which
// module and order, and what a tap writes; where the floating panel goes for the gesture
// that asked for it; and whether it is shown. No SwiftUI or AppKit here, so it is host-tested.
import Foundation
import Observation

/// One control of the panel.
public struct QuickControl: Equatable, Identifiable {
    public struct Segment: Equatable, Identifiable {
        public var id: String, title: String
        /// Why this choice cannot be taken now; nil when it can.
        public var unavailable: String?
    }
    public enum Form: Equatable {
        /// A round switch with its label.
        case toggle(on: Bool)
        /// Choices side by side in one capsule; `selected` is empty while none is in force.
        case segments([Segment], selected: String)
        /// A filled capsule slider over the hardware's steps; `value` is nil while nothing is stored.
        case level(SliderScale, value: Int?)
        /// A button that does one thing.
        case action
    }
    /// The control's own name: its setting's id, except where two controls share a setting.
    public var id: String
    /// The aced setting it reads and writes; nil for an action and for a macOS control.
    public var setting: String?
    public var title: String
    public var symbol: String
    public var form: Form
    /// False while the capability under it is absent or aced is away.
    public var enabled: Bool
    /// Its state in a word or two: "On", "120 Hz", "80%", "Unavailable".
    public var value: String
    /// The line under it, when there is something to say: why it is unavailable, a refusal, a value that waits.
    public var note: String?
    public var problem: Bool
    public var detail: String
    /// A level written while the finger moves, as Control Center's brightness and volume are; false writes it once,
    /// when the finger lifts (a value a driver takes time to apply).
    public var live = false
    /// A level the step buttons only choose and a second tap makes (the display size, whose change switches the
    /// display's mode): no drag and no single touch changes it.
    public var confirmed = false

    /// A switch, or two choices: two of them share a row.
    public var half: Bool {
        switch form {
        case .toggle: return true
        case .segments(let s, _): return s.count <= 2
        case .level, .action: return false
        }
    }

    /// Semantic Liquid Glass tint role for a control tile (``), keeping problem alarms (`primary.problem`)
    /// ahead of active/selected state across both `1×1` (`.small`) and `2×1` (`.wide`) tile sizes.
    public enum GlassTone: Equatable, Sendable {
        case neutral
        case selected
        case active
        case problem
    }

    public func glassTone(size: TileSize) -> GlassTone {
        if problem { return .problem }
        switch form {
        case .toggle(let on):
            return on ? .active : .neutral
        case .segments(_, let selected):
            return (size == .small && !selected.isEmpty) ? .selected : .neutral
        case .level, .action:
            return .neutral
        }
    }
}

/// A group of controls for one device, drawn as one module.
public struct QuickModule: Equatable, Identifiable {
    public var id: String, title: String, symbol: String
    /// The settings pane that holds the same settings; the Surface pane for a module of macOS controls only,
    /// which have no pane.
    public var pane: AcePane
    public var controls: [QuickControl]

    /// The controls in rows: two half-width ones side by side, anything else alone.
    public var rows: [[QuickControl]] {
        var rows: [[QuickControl]] = []
        for c in controls {
            if c.half, let last = rows.last, last.count == 1, last[0].half { rows[rows.count - 1].append(c) } else { rows.append([c]) }
        }
        return rows
    }

    /// The lines under the module: each control's note once.
    public var notes: [(text: String, problem: Bool)] {
        var seen = Set<String>(), list: [(String, Bool)] = []
        for c in controls { if let n = c.note, seen.insert(n).inserted { list.append((n, c.problem)) } }
        return list
    }
}

/// Where the Touch switch keeps the mode it returns to (the app's own preferences).
public struct QuickMemory {
    public var read: () -> String?
    public var write: (String) -> Void
    public init(read: @escaping () -> String?, write: @escaping (String) -> Void) { self.read = read; self.write = write }

    public static let key = "QuickTouchMode"
    public static let defaults = QuickMemory(read: { UserDefaults.standard.string(forKey: key) },
                                             write: { UserDefaults.standard.set($0, forKey: key) })
}

public enum QuickPanel {
    struct Entry {
        var id: String, setting: String, title: String, symbol: String
        /// Shorter words for the choices than the pane's, by choice id.
        var short: [String: String] = [:]
        /// The order of the choices, where the panel's differs from the catalog's.
        var order: [String] = []
    }
    /// A module: macOS's controls first (SystemControl), then the BigSurf settings.
    struct Group {
        var id: String, title: String, symbol: String, pane: AcePane
        var system: [SystemControl] = []
        var entries: [Entry] = []
    }

    public static let touchPower = "touch.power", touchModeID = "touch.mode", touchOff = "off"
    public static let chargeLimitID = "performance.charge-limit", profileID = "performance.platform-profile"
    public static let markID = ActionCatalog.fieldMark
    /// The mode on a power adapter: one control over whichever of the scheduler and the power engine
    /// takes the mode now (PowerModeTarget, as the Battery pane's picker).
    public static let adapterModeID = "power.adapter-mode"
    static let adapterSettings = ["performance.scheduler-mode", "performance.engine-mode"]

    /// The panel's modules in order: what a tablet reaches for most first (the display, sound, the switches
    /// Control Center has), then the Surface's own devices, then power. A setting aced does not list, and a
    /// control macOS does not offer on this Mac, has no control; a module left with none is not drawn.
    static let groups: [Group] = [
        Group(id: "display", title: "Display", symbol: "display", pane: .display,
              system: [.brightness, .displaySize, .nightShift, .trueTone], entries: [
            Entry(id: FrameMeterSetting.settingID, setting: FrameMeterSetting.settingID, title: "Frame meter", symbol: "speedometer"),
            Entry(id: PanelRefreshSetting.settingID, setting: PanelRefreshSetting.settingID, title: "Refresh rate", symbol: "display",
                  order: ["60", "120", PanelRefreshSetting.promotion]),
        ]),
        Group(id: "sound", title: "Sound", symbol: "speaker.wave.2", pane: .system, system: [.volume, .mute]),
        Group(id: "controls", title: "Controls", symbol: "switch.2", pane: .system,
              system: [.bluetooth, .stageManager, .keyboardBacklight]),
        Group(id: "touch", title: "Touchscreen", symbol: "hand.point.up.left", pane: .touchscreen, entries: [
            Entry(id: touchPower, setting: touchModeID, title: "Touch", symbol: "hand.tap"),
            Entry(id: "touch.onscreen-keyboard", setting: "touch.onscreen-keyboard", title: "On-screen keyboard", symbol: "keyboard"),
            Entry(id: touchModeID, setting: touchModeID, title: "A finger on the screen", symbol: "hand.point.up.left",
                  short: ["direct-pointer+trackpad-gestures": "Direct + gestures", "direct-pointer": "Direct", "trackpad": "Trackpad"]),
            Entry(id: "touch.one-finger-drag", setting: "touch.one-finger-drag", title: "One-finger drag", symbol: "hand.draw",
                  short: ["pointer": "Pointer", "scroll": "Scroll"]),
        ]),
        Group(id: "pen", title: "Pen", symbol: "pencil.tip", pane: .pen, entries: [
            Entry(id: AppModel.curveChoiceID, setting: AppModel.curveChoiceID, title: "Pressure", symbol: "pencil.tip"),
        ]),
        Group(id: "power", title: "Battery and Power", symbol: "battery.75percent", pane: .battery,
              system: [.lowPower, .dimOnBattery, .lockTime], entries: [
            Entry(id: chargeLimitID, setting: chargeLimitID, title: "Charge limit", symbol: "battery.75percent"),
            Entry(id: adapterModeID, setting: adapterSettings[0], title: "On power adapter", symbol: "powerplug",
                  short: ["auto": "Automatic", "default": "As started"]),
            Entry(id: BatteryPolicy.batteryModeID, setting: BatteryPolicy.batteryModeID, title: "On battery", symbol: "bolt.slash",
                  short: [BatteryPolicy.same: "As plugged in", BatteryPolicy.saver: "Low Power"]),
            Entry(id: profileID, setting: profileID, title: "Fan and power limits", symbol: "fan",
                  short: ["battery-saver": "Saver", "better-performance": "Better", "best-performance": "Best"]),
        ]),
    ]
    static let named = Set(groups.flatMap { $0.entries }.map { $0.setting } + adapterSettings)

    /// The most choices a capsule holds.
    static let maxSegments = 4
}

extension AppModel {
    private func control(_ e: QuickPanel.Entry, _ s: SettingState) -> QuickControl? {
        let d = s.descriptor
        let enabled = d.available && connection == .connected
        func word(_ value: String) -> String { d.available ? value : "Unavailable" }
        let form: QuickControl.Form, value: String
        switch (e.id, d.kind.form) {
        case (QuickPanel.touchPower, .choice):
            // On is any mode but Off; nothing stored is the driver's default, which is on.
            let on = choiceID(s) != QuickPanel.touchOff
            form = .toggle(on: on); value = word(on ? "On" : "Off")
        case (_, .toggle):
            form = .toggle(on: bool(s)); value = word(bool(s) ? "On" : "Off")
        case (_, .choice):
            var choices = (d.kind.choices ?? []).filter { e.id != QuickPanel.touchModeID || $0.id != QuickPanel.touchOff }
            if !e.order.isEmpty {
                choices.sort { (e.order.firstIndex(of: $0.id) ?? e.order.count) < (e.order.firstIndex(of: $1.id) ?? e.order.count) }
            }
            guard !choices.isEmpty, choices.count <= QuickPanel.maxSegments else { return nil }
            let segments = choices.map { c -> QuickControl.Segment in
                var why: String? = nil
                // a rate (or ProMotion) the panel publishes no mode for at its current size, per the touch agent's report.
                if d.id == PanelRefreshSetting.settingID { why = PanelRefreshSetting.unpublished(c.id, vocabulary: layout.vocabulary) }
                return QuickControl.Segment(id: c.id, title: e.short[c.id] ?? c.title, unavailable: why)
            }
            let selected = segments.contains { $0.id == choiceID(s) } ? choiceID(s) : ""
            form = .segments(segments, selected: selected)
            value = word(segments.first { $0.id == selected }?.title ?? (choiceID(s) == QuickPanel.touchOff ? "Off" : "Not set"))
        case (_, .integer):
            let scale = d.id == QuickPanel.chargeLimitID ? SliderScale.chargeLimit(d.kind) : SliderScale(d.kind)
            guard scale.hi > scale.lo else { return nil }
            var stored: Int? = nil
            if case .integer(let v)? = s.value { stored = min(scale.hi, max(scale.lo, v)) }
            form = .level(scale, value: stored)
            value = word(stored.map { scale.label($0) } ?? (d.id == QuickPanel.chargeLimitID ? "Adaptive charging" : "Not set"))
        default: return nil
        }
        return QuickControl(id: e.id, setting: d.id, title: e.title, symbol: e.symbol, form: form, enabled: enabled, value: value,
                            note: note(s), problem: isProblem(s), detail: d.detail)
    }

    /// "Mark a problem", while aced lists the action.
    private var markControl: QuickControl? {
        guard let a = actions.first(where: { $0.id == ActionCatalog.fieldMark }) else { return nil }
        return QuickControl(id: a.id, setting: nil, title: a.title, symbol: "exclamationmark.bubble", form: .action,
                            enabled: a.available && connection == .connected, value: a.available ? "" : "Unavailable",
                            note: field.line ?? a.unavailableReason, problem: false, detail: a.detail)
    }

    /// The panel's modules for what macOS reads and aced lists now: the named controls module by module,
    /// "Mark a problem", and last the quick settings no module names. A setting with no control anywhere
    /// (PaneLayout.dropped) has none here.
    public var quickModules: [QuickModule] {
        func shown(_ id: String) -> SettingState? { PaneLayout.dropped[id] == nil ? state(id) : nil }
        // The adapter's mode is the setting that takes it now; with neither taking one, the first aced lists, switched off.
        let adapter = powerModeTarget?.settingID ?? QuickPanel.adapterSettings.first { state($0) != nil }
        var modules = QuickPanel.groups.compactMap { g -> QuickModule? in
            let controls = g.system.compactMap { systemControl($0) } + g.entries.compactMap { e -> QuickControl? in
                guard let setting = e.id == QuickPanel.adapterModeID ? adapter : e.setting else { return nil }
                return shown(setting).flatMap { control(e, $0) }
            }
            return controls.isEmpty ? nil : QuickModule(id: g.id, title: g.title, symbol: g.symbol, pane: g.pane, controls: controls)
        }
        if let ipad = hecateQuickModule {
            if let displayIdx = modules.firstIndex(where: { $0.id == "display" }) {
                modules.insert(ipad, at: displayIdx + 1)
            } else {
                modules.append(ipad)
            }
        }
        if let mark = markControl {
            modules.append(QuickModule(id: "problems", title: "Problem Reports", symbol: mark.symbol, pane: .problems, controls: [mark]))
        }
        let more = quickSettings.filter { !QuickPanel.named.contains($0.descriptor.id) }.compactMap { s -> QuickControl? in
            guard let s = shown(s.descriptor.id) else { return nil }
            return control(QuickPanel.Entry(id: s.descriptor.id, setting: s.descriptor.id, title: s.descriptor.title, symbol: "switch.2"), s)
        }
        if !more.isEmpty { modules.append(QuickModule(id: "more", title: "More", symbol: "switch.2", pane: .system, controls: more)) }
        return modules
    }

    public func quickControl(_ id: String) -> QuickControl? {
        for m in quickModules { if let c = m.controls.first(where: { $0.id == id }) { return c } }
        return nil
    }

    /// Resolves any control tile placed in the customizable tile grid, including system controls
    /// (`system.dark-mode`) and non-dropped `aced` settings (`keyboard.swap-option-command`,
    /// `keyboard.flex-haptic-strength`, `keyboard.function-keys`) outside the default `quickModules`.
    public func tileQuickControl(_ id: String) -> QuickControl? {
        if let existing = quickControl(id) { return existing }
        if let sys = SystemControl(rawValue: id) { return systemControl(sys) }
        guard PaneLayout.dropped[id] == nil, let s = state(id) else { return nil }
        let symbol = PaneLayout.pane(of: s.descriptor.id, area: s.descriptor.area).symbol
        return control(QuickPanel.Entry(id: s.descriptor.id, setting: s.descriptor.id,
                                        title: s.descriptor.title, symbol: symbol), s)
    }

    /// A switch tapped. The Touch switch writes Off, or the mode it last switched off (else the first mode).
    public func quickSetOn(_ id: String, _ on: Bool) {
        if id == HecateQuickControl.primary.rawValue { return hecateQuickToggle(on) }
        if let system = SystemControl(rawValue: id) { return systemSetOn(system, on) }
        guard let c = tileQuickControl(id), c.enabled, let setting = c.setting, case .toggle = c.form else { return }
        guard id == QuickPanel.touchPower else { return setLatest(setting, .bool(on)) }
        guard let s = state(setting) else { return }
        let modes = (s.descriptor.kind.choices ?? []).map { $0.id }.filter { $0 != QuickPanel.touchOff }
        if on {
            let last = touchModeMemory.read().flatMap { modes.contains($0) ? $0 : nil }
            if let mode = last ?? modes.first { setLatest(setting, .choice(mode)) }
        } else {
            if modes.contains(choiceID(s)) { touchModeMemory.write(choiceID(s)) }
            setLatest(setting, .choice(QuickPanel.touchOff))
        }
    }

    /// A choice tapped. A touchscreen mode also switches touch on; the pen's Custom keeps its points (PenModel).
    public func quickSelect(_ id: String, _ choice: String) {
        if id == HecateQuickControl.encoder.rawValue { return hecateQuickSelect(choice) }
        if let system = SystemControl(rawValue: id) { return systemSelect(system, choice) }
        guard let c = tileQuickControl(id), c.enabled, let setting = c.setting, case .segments(let segments, _) = c.form,
              let segment = segments.first(where: { $0.id == choice }), segment.unavailable == nil else { return }
        if setting == AppModel.curveChoiceID { return selectPressureCurve(choice) }
        setLatest(setting, .choice(choice))
    }

    /// A level released at `value` (or, for a live one, dragged to it), which is brought to the nearest step.
    public func quickSetLevel(_ id: String, _ value: Int) {
        if id == HecateQuickControl.desktopSize.rawValue { return hecateQuickSetSize(value) }
        if let system = SystemControl(rawValue: id) { return systemSetLevel(system, value) }
        guard let c = tileQuickControl(id), c.enabled, let setting = c.setting, case .level(let scale, let now) = c.form else { return }
        let v = scale.quantise(Double(value))
        if now != v { setLatest(setting, .integer(v)) }
    }

    /// One step down or up from the level in force; for an aced setting nothing stored counts as the top (the
    /// firmware's default).
    public func quickStep(_ id: String, by steps: Int) {
        // The iPad's desktop size is confirmed like the display size: its step buttons only choose in the panel.
        if id == HecateQuickControl.desktopSize.rawValue { return }
        if let system = SystemControl(rawValue: id) { return systemStep(system, by: steps) }
        guard let c = tileQuickControl(id), case .level(let scale, let now) = c.form else { return }
        quickSetLevel(id, (now ?? scale.hi) + steps * scale.step)
    }
}

// MARK: the floating panel

/// Where the trigger that asked for the panel sits on screen.
public enum PanelOrigin: Equatable {
    /// A screen edge, and how far along it (0 left or top, 1000 right or bottom).
    case edge(String, permille: Int)
    case corner(String)
    case centre
    /// Anchored beneath the menu-bar `NSStatusItem` whose window ends at global screen coordinate `maxX`.
    case statusItem(maxX: Double)
}

/// The display the floating panel opens on.
public enum PanelDisplay: Equatable {
    /// The built-in panel: the touchscreen a gesture was made on.
    case builtIn
    /// The display the pointer is on: a key has no place of its own.
    case pointer
}

/// One `ace-panel` action as the touch agent posts it (BigSurfTouch BindingPolicy.swift acePanelPayload):
/// a distributed notification whose object is "via=gesture kind=K where=W start=P", K, W and P
/// being the binding's kind, where and start along the edge (the 0x586 word), or "via=hotkey".
public struct PanelRequest: Equatable {
    public static let notification = "org.bigsurf.ace.panel"
    public var via: String
    public var origin: PanelOrigin

    public init(via: String = "app", origin: PanelOrigin = .centre) { self.via = via; self.origin = origin }

    /// A gesture comes from the touchscreen; anything else is shown where the pointer is.
    public var display: PanelDisplay { via == "gesture" ? .builtIn : .pointer }

    public init(payload: String?) {
        var fields: [String: String] = [:]
        for word in (payload ?? "").split(separator: " ") {
            let p = word.split(separator: "=", maxSplits: 1).map(String.init)
            if p.count == 2 { fields[p[0]] = p[1] }
        }
        via = fields["via"] ?? "unknown"
        origin = .centre
        guard let kind = fields["kind"].flatMap({ Int($0) }), let place = fields["where"].flatMap({ Int($0) }) else { return }
        if kind == GestureBindings.kindEdge, GestureBindings.edges.indices.contains(place - 1) {
            let start = min(1000, max(0, fields["start"].flatMap { Int($0) } ?? 500))
            origin = .edge(GestureBindings.edges[place - 1], permille: start)
        } else if kind == GestureBindings.kindCorner, GestureBindings.corners.indices.contains(place - 1) {
            origin = .corner(GestureBindings.corners[place - 1])
        }
    }
}

public enum PanelPlacement {
    public static let margin = 12.0
    /// Vertical gap in points between the bottom of the menu bar (`visible.maxY`) and a status-item anchored `.compact` panel.
    public static let statusItemGap = 6.0

    /// Which of the screens (their frames, the built-in one's index or nil) a request's panel opens on:
    /// the built-in panel for a gesture, the screen holding the pointer otherwise, else the first.
    public static func screen(_ display: PanelDisplay, frames: [CGRect], builtIn: Int?, pointer: CGPoint) -> Int? {
        guard !frames.isEmpty else { return nil }
        let under = frames.firstIndex { $0.contains(pointer) }
        switch display {
        case .builtIn: return builtIn.flatMap { frames.indices.contains($0) ? $0 : nil } ?? under ?? 0
        case .pointer: return under ?? builtIn.flatMap { frames.indices.contains($0) ? $0 : nil } ?? 0
        }
    }

    /// The panel's frame for `origin` and `mode` inside `visible` (the screen without the menu bar and the Dock),
    /// in AppKit's coordinates (y up). `.fullScreen` fills `visible` whole (`1760×1173` pt on Surface);
    /// `.statusItem(maxX:)` aligns a `.compact` panel's top-right corner beneath the status item (`6 pt` below
    /// `visible.maxY`, clamped horizontally inside `visible` by `margin`) and centres `.expanded`; gesture edges,
    /// corners, and `.centre` clamp within `margin`.
    public static func frame(size: CGSize, visible: CGRect, origin: PanelOrigin,
                             mode: PanelExpansionMode = .compact) -> CGRect {
        if mode == .fullScreen {
            return CGRect(x: visible.minX.rounded(), y: visible.minY.rounded(),
                          width: max(1, visible.width.rounded()), height: max(1, visible.height.rounded()))
        }
        func clamp(_ v: Double, _ lo: Double, _ hi: Double) -> Double { min(max(v, lo), max(lo, hi)) }
        if case .statusItem(let statusMaxX) = origin, mode == .compact {
            let w = min(size.width, visible.width - 2 * margin)
            let h = min(size.height, visible.height - margin - statusItemGap)
            let left = visible.minX + margin
            let right = visible.maxX - margin - w
            let x = clamp(statusMaxX - w, left, right)
            let y = max(visible.minY + margin, visible.maxY - statusItemGap - h)
            return CGRect(x: x.rounded(), y: y.rounded(), width: w, height: h)
        }
        let w = min(size.width, visible.width - 2 * margin), h = min(size.height, visible.height - 2 * margin)
        let left = visible.minX + margin, right = visible.maxX - margin - w
        let bottom = visible.minY + margin, top = visible.maxY - margin - h
        var x = visible.midX - w / 2, y = visible.midY - h / 2
        switch origin {
        case .centre, .statusItem:
            x = clamp(x, left, right)
            y = clamp(y, bottom, top)
        case .edge(let edge, let permille):
            let part = Double(min(1000, max(0, permille))) / 1000
            switch edge {
            case "left", "right":
                x = edge == "left" ? left : right
                y = clamp(visible.maxY - part * visible.height - h / 2, bottom, top)
            case "top", "bottom":
                y = edge == "top" ? top : bottom
                x = clamp(visible.minX + part * visible.width - w / 2, left, right)
            default: break
            }
        case .corner(let corner):
            x = corner.hasSuffix("left") ? left : right
            y = corner.hasPrefix("top") ? top : bottom
        }
        return CGRect(x: x.rounded(), y: y.rounded(), width: w, height: h)
    }
}

/// Observable wrapper around `TileLayoutStore` driving reactive Quick Panel / Cockpit grid updates,
/// Customize mode, expansion mode transitions, Liquid Glass material switching, and menu-bar live telemetry pills.
@Observable
public final class TileLayoutModel {
    @ObservationIgnored public let store: TileLayoutStore

    public private(set) var tiles: [PlacedTile]
    public private(set) var expansionMode: PanelExpansionMode
    public private(set) var materialStyle: PanelMaterialStyle
    public private(set) var pills: MenuBarPillConfig
    public private(set) var activePreset: TilePreset?
    public var isCustomizing = false

    @ObservationIgnored public var onChange: (() -> Void)?

    public init(store: TileLayoutStore) {
        self.store = store
        self.tiles = store.tiles
        self.expansionMode = store.expansionMode
        self.materialStyle = store.materialStyle
        self.pills = store.pills
        self.activePreset = store.activePreset
        store.onChange = { [weak self] in
            guard let self else { return }
            self.syncFromStore()
            self.onChange?()
        }
    }

    private func syncFromStore() {
        tiles = store.tiles
        expansionMode = store.expansionMode
        materialStyle = store.materialStyle
        pills = store.pills
        activePreset = store.activePreset
    }

    public func contains(_ id: String) -> Bool { store.contains(id) }
    public func addTile(_ id: String, size: TileSize? = nil, at index: Int? = nil) { store.addTile(id, size: size, at: index) }
    public func removeTile(_ id: String) { store.removeTile(id) }
    public func setSize(_ id: String, _ size: TileSize) { store.setSize(id, size) }
    public func cycleSize(_ id: String) { store.cycleSize(id) }
    public func moveTile(_ id: String, by offset: Int) { store.moveTile(id, by: offset) }
    public func reorderTile(from sourceIndex: Int, to destinationIndex: Int) { store.reorderTile(from: sourceIndex, to: destinationIndex) }
    public func reorderTile(movingID: String, targetID: String) { store.reorderTile(movingID: movingID, targetID: targetID) }
    public func applyPreset(_ preset: TilePreset, updateExpansion: Bool = false) { store.applyPreset(preset, updateExpansion: updateExpansion) }
    public func setExpansionMode(_ mode: PanelExpansionMode) { store.setExpansionMode(mode) }
    public func cycleExpansionMode() { store.setExpansionMode(expansionMode.next) }
    public func setMaterialStyle(_ style: PanelMaterialStyle) { store.setMaterialStyle(style) }
    public func setPills(_ updated: MenuBarPillConfig) { store.setPills(updated) }
}

/// Measured `QuickPanelView` content geometry paired with its active `PanelExpansionMode` (``),
/// observed together by `.onGeometryChange` so switching between `.compact`, `.expanded`, and `.fullScreen`
/// delivers a placement update even when a narrow display or single-row layout yields identical `CGSize`s.
public struct QuickPanelGeometry: Equatable, Sendable {
    public var size: CGSize
    public var mode: PanelExpansionMode

    public init(size: CGSize, mode: PanelExpansionMode) {
        self.size = size
        self.mode = mode
    }
}

/// Whether the floating panel is shown, where it sits, and its last placed size and expansion mode.
/// One action shows it; the same action, a tap outside it or Escape hides it. The panel and the menu-bar
/// item's window show the same controls, so only one of them is open: showing the panel closes the window
/// (`closesMenu`), and the window opening hides the panel.
@Observable
public final class QuickPanelState {
    public struct PlacementUpdate: Equatable {
        public var frame: CGRect
        public var animated: Bool
        public var modeChanged: Bool

        public init(frame: CGRect, animated: Bool, modeChanged: Bool) {
            self.frame = frame
            self.animated = animated
            self.modeChanged = modeChanged
        }
    }

    public private(set) var shown = false
    public private(set) var origin = PanelOrigin.centre
    public private(set) var display = PanelDisplay.builtIn
    /// The menu-bar item's window is open.
    public private(set) var menuOpen = false
    public private(set) var placedSize: CGSize = .zero
    public private(set) var placedMode: PanelExpansionMode = .compact
    public init() {}

    /// One `ace-panel` action; returns whether the panel is shown afterwards.
    @discardableResult
    public func toggle(_ request: PanelRequest) -> Bool {
        if shown { shown = false } else { origin = request.origin; display = request.display; shown = true }
        return shown
    }

    /// True while the panel is shown and the menu-bar window is still open: the window has to close.
    public var closesMenu: Bool { shown && menuOpen }

    /// The menu-bar item's window opened or closed. Opening it hides the panel; returns whether it did.
    @discardableResult
    public func menu(open: Bool) -> Bool {
        menuOpen = open
        guard open, shown else { return false }
        shown = false
        return true
    }

    public func dismiss() { shown = false }

    /// Clears `shown` when `QuickPanelController.show` cannot create a window (for example when no display is
    /// available), while preserving `shown` if a floating window is already onscreen.
    public func abortShowIfUnopened(hasWindow: Bool) {
        if !hasWindow { shown = false }
    }

    /// Records the initial or screen-reconfigured `(size, mode)` and returns the target window frame inside `visible`.
    @discardableResult
    public func beginPlacement(size: CGSize, visible: CGRect, mode: PanelExpansionMode) -> CGRect {
        placedMode = mode
        placedSize = mode == .fullScreen ? visible.size : size
        return PanelPlacement.frame(size: placedSize, visible: visible, origin: origin, mode: mode)
    }

    /// Computes the next window frame when `QuickPanelView` reports a new `QuickPanelGeometry`.
    /// Mode transitions always return `animated == true` even when `geo.size` equals `placedSize` (for example
    /// expanding a status-item panel from the menu bar to screen centre on a narrow display), whereas pure
    /// content resizes within the same mode update synchronously (`animated == false`) with no stale pending flag.
    public func updateGeometry(_ geo: QuickPanelGeometry, visible: CGRect) -> PlacementUpdate? {
        let modeChanged = geo.mode != placedMode
        let nextSize = geo.mode == .fullScreen ? visible.size : geo.size
        let sizeChanged = abs(nextSize.width - placedSize.width) > 0.5 || abs(nextSize.height - placedSize.height) > 0.5
        guard modeChanged || sizeChanged else { return nil }
        placedMode = geo.mode
        placedSize = nextSize
        let frame = PanelPlacement.frame(size: nextSize, visible: visible, origin: origin, mode: geo.mode)
        return PlacementUpdate(frame: frame, animated: modeChanged, modeChanged: modeChanged)
    }
}
