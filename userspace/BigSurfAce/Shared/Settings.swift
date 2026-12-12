// SPDX-License-Identifier: BSD-3-Clause
// BigSurf Ace settings model shared by aced, the app and the tests: setting
// values, the kinds a setting can have, and the catalog of every setting Ace
// knows. The daemon decides availability (a setting is available only when a
// handler applies it to a driver); the catalog's reason says why the others
// are not.
import Foundation

/// One stored or proposed value. Encoded as {"type": ..., "value": ...} in
/// both the settings file and the wire messages.
public enum SettingValue: Codable, Equatable, Hashable, CustomStringConvertible {
    case bool(Bool)
    case integer(Int)
    case choice(String)
    case usageMap([UsagePair])
    case textList([String])
    case postureRules([PostureRule])
    /// `overlap`: the edges whose zones may overlap, in GestureBindings.edges order; stored
    /// beside `value` as `overlap`, and left out while it is empty, so a table without overlap
    /// is stored and sent as before.
    case gestureBindings([GestureBinding], overlap: [String] = [])
    /// one action of the gesture vocabulary (GestureBindings.actionTypes).
    case action(GestureAction)
    /// the pen's pressure curve control points (PenCurve.swift).
    case curve(PressureCurve)

    private enum Keys: String, CodingKey { case type, value, overlap }

    public init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: Keys.self)
        switch try c.decode(String.self, forKey: .type) {
        case "bool": self = .bool(try c.decode(Bool.self, forKey: .value))
        case "integer": self = .integer(try c.decode(Int.self, forKey: .value))
        case "choice": self = .choice(try c.decode(String.self, forKey: .value))
        case "usage-map": self = .usageMap(try c.decode([UsagePair].self, forKey: .value))
        case "text-list": self = .textList(try c.decode([String].self, forKey: .value))
        case "posture-rules": self = .postureRules(try c.decode([PostureRule].self, forKey: .value))
        case "gesture-bindings":
            self = .gestureBindings(try c.decode([GestureBinding].self, forKey: .value),
                                    overlap: try c.decodeIfPresent([String].self, forKey: .overlap) ?? [])
        case "action": self = .action(try c.decode(GestureAction.self, forKey: .value))
        case "curve": self = .curve(try c.decode(PressureCurve.self, forKey: .value))
        case let other:
            throw DecodingError.dataCorruptedError(forKey: .type, in: c, debugDescription: "unknown value type " + other)
        }
    }

    public func encode(to encoder: Encoder) throws {
        var c = encoder.container(keyedBy: Keys.self)
        switch self {
        case .bool(let v): try c.encode("bool", forKey: .type); try c.encode(v, forKey: .value)
        case .integer(let v): try c.encode("integer", forKey: .type); try c.encode(v, forKey: .value)
        case .choice(let v): try c.encode("choice", forKey: .type); try c.encode(v, forKey: .value)
        case .usageMap(let v): try c.encode("usage-map", forKey: .type); try c.encode(v, forKey: .value)
        case .textList(let v): try c.encode("text-list", forKey: .type); try c.encode(v, forKey: .value)
        case .postureRules(let v): try c.encode("posture-rules", forKey: .type); try c.encode(v, forKey: .value)
        case .gestureBindings(let v, let overlap):
            try c.encode("gesture-bindings", forKey: .type); try c.encode(v, forKey: .value)
            if !overlap.isEmpty { try c.encode(overlap, forKey: .overlap) }
        case .action(let v): try c.encode("action", forKey: .type); try c.encode(v, forKey: .value)
        case .curve(let v): try c.encode("curve", forKey: .type); try c.encode(v, forKey: .value)
        }
    }

    public var description: String {
        switch self {
        case .bool(let v): return v ? "on" : "off"
        case .integer(let v): return String(v)
        case .choice(let v): return v
        case .usageMap(let v): return "\(v.count) remapping(s)"
        case .textList(let v): return v.isEmpty ? "none" : v.joined(separator: ",")
        case .postureRules(let v): return PostureRule.text(v)
        case .gestureBindings(let v, let overlap):
            return (v.isEmpty ? "preset" : "\(v.count) gesture(s)")
                + (overlap.isEmpty ? "" : ", zones may overlap on " + overlap.joined(separator: ", "))
        case .action(let a):
            let fields = [a.usage.map { String(format: "usage 0x%x", $0) }, a.modifiers.map { $0.joined(separator: "+") },
                          a.bundle, a.path, a.corner].compactMap { $0 }
            return ([a.type] + fields).joined(separator: " ")
        case .curve(let c): return c.description
        }
    }
}

/// A HID usage rewrite: from (page, usage) to (page, usage).
public struct UsagePair: Codable, Equatable, Hashable {
    public var fromPage: UInt32, fromUsage: UInt32, toPage: UInt32, toUsage: UInt32
    public init(fromPage: UInt32, fromUsage: UInt32, toPage: UInt32, toUsage: UInt32) {
        self.fromPage = fromPage; self.fromUsage = fromUsage; self.toPage = toPage; self.toUsage = toUsage
    }

    // The cover driver's rules (drivers/TypeCover/.../KeyRemap.hpp RemapTable):
    // keyboard keys 0x04-0xDD and modifiers 0xE0-0xE7, consumer usages
    // 0x001-0xFFF, and Fn (Generic Desktop 0x97) as a source only, since macOS
    // takes Fn only as an Apple vendor usage the covers do not declare.
    static func key(_ page: UInt32, _ usage: UInt32) -> Bool {
        (page == 0x07 && ((0x04...0xDD).contains(usage) || (0xE0...0xE7).contains(usage)))
            || (page == 0x0C && (0x001...0xFFF).contains(usage))
    }
    static func fn(_ page: UInt32, _ usage: UInt32) -> Bool { page == 0x01 && usage == 0x97 }
    /// nil when the cover driver accepts this pair, else the reason.
    public var problem: String? {
        if fromPage == toPage && fromUsage == toUsage { return "a key is remapped onto itself" }
        if !UsagePair.key(fromPage, fromUsage) && !UsagePair.fn(fromPage, fromUsage) {
            return String(format: "not a remappable key: page 0x%x usage 0x%x", fromPage, fromUsage)
        }
        if !UsagePair.key(toPage, toUsage) { return String(format: "not a key the cover can send: page 0x%x usage 0x%x", toPage, toUsage) }
        return nil
    }
}

/// A posture rule: when the posture changes to `posture`, aced sets
/// `setting` to `value` as a set from the app would. Postures are SAMTelemetry's
/// Telemetry.TabletMode (TelemetryCore.hpp tabletMode, Linux
/// surface_aggregator_tabletsw.c): tablet is the cover detached, folded back,
/// folded as a canvas or as a book; laptop is the cover open or closed over the screen.
public struct PostureRule: Codable, Equatable, Hashable {
    public static let postures = ["tablet", "laptop"]
    public var posture: String, setting: String, value: SettingValue
    public init(posture: String, setting: String, value: SettingValue) {
        self.posture = posture; self.setting = setting; self.value = value
    }

    /// The `aced set` text: `posture:setting=value` joined by ';' ("none" when empty).
    /// ';' because choice values contain ',' (touch.trackpad-gestures).
    public static func text(_ rules: [PostureRule]) -> String {
        rules.isEmpty ? "none" : rules.map { $0.posture + ":" + $0.setting + "=" + $0.value.description }.joined(separator: ";")
    }

    /// The settings a rule may set: switches and choices other than the rules themselves.
    public static func targets(_ d: SettingDescriptor) -> Bool {
        d.id != Catalog.postureRulesID && (d.kind.form == .toggle || d.kind.form == .choice)
    }

    /// nil when the catalog accepts this rule, else the reason.
    public var problem: String? {
        if !PostureRule.postures.contains(posture) { return "not a posture: " + posture }
        guard let d = Catalog.descriptor(setting), PostureRule.targets(d) else { return "a rule cannot set " + setting }
        return d.kind.validate(value).map { setting + ": " + $0 }
    }
}

/// the Copilot key's Ace action (keyboard.copilot-action), shared by aced and the app.
public enum CopilotKey {
    public static let settingID = "keyboard.copilot-key"
    public static let actionSettingID = "keyboard.copilot-action"
    /// The keyboard.copilot-key value that runs the action.
    public static let actionTarget = "action"
    /// Shown under the action picker.
    public static let loginWindowNote = "At the login window and while the screen is locked, the key does nothing."
}

/// The paired Slim Pen's BLE top-button actions. These preferences belong to
/// bigsurf-touch-keyboard; the digitizer agent continues to own every inking
/// setting and receives none of these values.
public enum PenTopButton {
    public static let clickSettingID = "pen.top-button-click"
    public static let doubleClickSettingID = "pen.top-button-double-click"
    public static let holdSettingID = "pen.top-button-hold"
    public static let clickKey = "PenTopButtonClickAction"
    public static let doubleClickKey = "PenTopButtonDoubleClickAction"
    public static let holdKey = "PenTopButtonHoldAction"
    public static let loginWindowNote = "At the login window and while the screen is locked, the top button does nothing."
}

public struct Choice: Codable, Equatable, Hashable {
    public var id: String, title: String
    public init(_ id: String, _ title: String) { self.id = id; self.title = title }
}

public struct SettingKind: Codable, Equatable {
    public enum Form: String, Codable {
        case toggle, choice, integer, usageMap = "usage-map", textList = "text-list", postureRules = "posture-rules",
             gestureBindings = "gesture-bindings", action, curve, readout
    }
    public var form: Form
    public var choices: [Choice]? = nil
    public var minimum: Int? = nil, maximum: Int? = nil, step: Int? = nil
    public var unit: String? = nil
    public var maxPairs: Int? = nil
    /// textList: the most items, each an application bundle identifier; postureRules: the most rules.
    public var maxItems: Int? = nil

    public static let toggle = SettingKind(form: .toggle)
    public static let readout = SettingKind(form: .readout)
    public static func choice(_ c: [Choice]) -> SettingKind { SettingKind(form: .choice, choices: c) }
    public static func integer(_ lo: Int, _ hi: Int, step: Int, unit: String) -> SettingKind {
        SettingKind(form: .integer, minimum: lo, maximum: hi, step: step, unit: unit)
    }
    public static func usageMap(maxPairs: Int) -> SettingKind { SettingKind(form: .usageMap, maxPairs: maxPairs) }
    public static func bundleIDs(maxItems: Int) -> SettingKind { SettingKind(form: .textList, maxItems: maxItems) }
    public static func postureRules(maxItems: Int) -> SettingKind { SettingKind(form: .postureRules, maxItems: maxItems) }
    public static func gestureBindings(maxItems: Int) -> SettingKind { SettingKind(form: .gestureBindings, maxItems: maxItems) }
    /// one action from the gesture editor's list, GestureBindings.actionTypes.
    public static func action() -> SettingKind { SettingKind(form: .action) }
    /// two control points of a pressure curve inside the unit square.
    public static let curve = SettingKind(form: .curve)

    /// A bundle identifier as CFBundleIdentifier allows it: alphanumerics, '-' and '.', at most 255 bytes.
    static func bundleIDProblem(_ id: String) -> String? {
        let allowed = Set("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-.")
        guard !id.isEmpty, id.utf8.count <= 255, id.allSatisfy({ allowed.contains($0) }) else {
            return "not an application bundle identifier: " + id
        }
        return nil
    }

    /// nil when `value` is a valid value of this kind, else the reason.
    public func validate(_ value: SettingValue) -> String? {
        switch (form, value) {
        case (.toggle, .bool): return nil
        case (.choice, .choice(let id)):
            return (choices ?? []).contains { $0.id == id } ? nil : "not one of the offered choices: " + id
        case (.integer, .integer(let v)):
            guard let lo = minimum, let hi = maximum, v >= lo, v <= hi else { return "out of range: \(v)" }
            if let s = step, s > 0, (v - lo) % s != 0 { return "not a multiple of \(s) from \(lo): \(v)" }
            return nil
        case (.usageMap, .usageMap(let pairs)):
            if pairs.count > (maxPairs ?? 0) { return "too many remappings: \(pairs.count)" }
            if Set(pairs.map { [$0.fromPage, $0.fromUsage] }).count != pairs.count { return "a key is remapped twice" }
            return pairs.lazy.compactMap { $0.problem }.first
        case (.textList, .textList(let items)):
            if items.count > (maxItems ?? 0) { return "too many entries: \(items.count)" }
            if Set(items).count != items.count { return "an entry is listed twice" }
            return items.lazy.compactMap { SettingKind.bundleIDProblem($0) }.first
        case (.postureRules, .postureRules(let rules)):
            if rules.count > (maxItems ?? 0) { return "too many rules: \(rules.count)" }
            if Set(rules.map { [$0.posture, $0.setting] }).count != rules.count { return "a posture sets one setting twice" }
            return rules.lazy.compactMap { $0.problem }.first
        case (.gestureBindings, .gestureBindings(let list, let overlap)):
            if list.count > (maxItems ?? 0) { return "too many gestures: \(list.count)" }
            return GestureBindings.problem(list, overlap: overlap)
        case (.action, .action(let a)): return GestureBindings.standaloneProblem(a)
        case (.curve, .curve(let c)): return c.problem
        case (.readout, _): return "read-only"
        default: return "wrong value type for a \(form.rawValue) setting"
        }
    }
}

/// Sidebar panes, in display order.
public enum Area: String, Codable, CaseIterable {
    case touch, pen, keyboard, controller, buttons, performance, battery, field, status
    public var title: String {
        switch self {
        case .touch: return "Touch"
        case .pen: return "Pen"
        case .keyboard: return "Keyboard and Cover"
        case .controller: return "Controller"
        case .buttons: return "Buttons"
        case .performance: return "Performance"
        case .battery: return "Battery"
        case .field: return "Field"
        case .status: return "Status"
        }
    }
}

public struct SettingDescriptor: Codable, Equatable {
    public var id: String
    public var area: Area
    public var title: String
    public var detail: String
    public var kind: SettingKind
    public var issue: Int
    /// Shown in the menu-bar panel as well as the settings window.
    public var quick: Bool
    /// nil when a handler applies the setting; set by the daemon.
    public var unavailableReason: String?
    public var available: Bool { unavailableReason == nil }
}

/// Every setting Ace knows. Availability here is the reason a setting has no
/// handler; aced clears it for settings it registers a handler for.
public enum Catalog {
    static func d(_ id: String, _ area: Area, _ title: String, _ detail: String, _ kind: SettingKind, issue: Int,
                  quick: Bool = false, reason: String) -> SettingDescriptor {
        SettingDescriptor(id: id, area: area, title: title, detail: detail, kind: kind, issue: issue, quick: quick,
                          unavailableReason: reason)
    }

    /// bigsurf-pen-session reads these from its preferences (PenSession.cpp loadSettings).
    static func penReason(_ key: String) -> String {
        "This aced has no handler for bigsurf-pen-session's " + key + " preference."
    }

    public static let all: [SettingDescriptor] = [
        d("touch.mode", .touch, "Touchscreen mode",
          "How the touchscreen drives the pointer. Trackpad uses relative movement and system pointer acceleration, "
            + "and a tap clicks even with Tap to click off; direct-touch keyboard and selection handles are inactive.",
          .choice([Choice("direct-pointer+trackpad-gestures", "Direct pointer with trackpad gestures"),
                   Choice("direct-pointer", "Direct pointer"), Choice("trackpad", "Trackpad"), Choice("off", "Off")]), issue: 640, quick: true,
          reason: "This aced has no handler for the touch driver's TouchMode."),
        d("touch.one-finger-drag", .touch, "One-finger drag",
          "What dragging one finger on the touchscreen does: move the pointer, or scroll with momentum as two "
            + "fingers on a trackpad do.",
          .choice([Choice("pointer", "Move the pointer"), Choice("scroll", "Scroll")]), issue: 640, quick: true,
          reason: "This aced has no handler for the touch driver's TouchOneFingerDrag."),
        d("touch.onscreen-keyboard", .touch, "On-screen keyboard",
          "Show the Accessibility Keyboard when a tap puts the focus in a text field and no keyboard is attached.",
          .toggle, issue: 640, quick: true,
          reason: "This aced has no handler for bigsurf-touch-keyboard's OnscreenKeyboard preference."),
        d("touch.edge-swipe-actions", .touch, "Edge swipe actions",
          "What swipes in from the screen edges do: the trackpad's own edge gestures (their actions are set in "
            + "System Settings > Trackpad), or nothing.",
          .choice([Choice("trackpad", "As the trackpad's gestures"), Choice("none", "Nothing")]), issue: 640,
          reason: "This aced has no handler for the touch driver's TouchEdgeSwipes."),
        d("touch.trackpad-gestures", .touch, "Trackpad gestures",
          "Which multi-finger touchscreen gestures go to macOS as trackpad gestures: pinch to zoom, two-finger "
            + "rotate, and three- and four-finger swipes. A gesture switched off is removed before macOS sees it.",
          .choice([Choice("all", "All"), Choice("zoom,rotate", "Zoom and rotate"),
                   Choice("zoom,multi", "Zoom and multi-finger swipes"),
                   Choice("rotate,multi", "Rotate and multi-finger swipes"), Choice("zoom", "Zoom only"),
                   Choice("rotate", "Rotate only"), Choice("multi", "Multi-finger swipes only"),
                   Choice("none", "None")]), issue: 640,
          reason: "This aced has no handler for the touch driver's TouchTrackpadGestures."),
        d("touch.shell-gestures", .touch, "Window gestures",
          "Three- and four-finger swipes as on a Mac trackpad, or as on Windows: three fingers up for Mission "
            + "Control, down for Show Desktop, four sideways between Spaces, in from the left edge for "
            + "Notification Center.",
          .choice([Choice("trackpad", "As on a Mac trackpad"), Choice("windows", "As on Windows")]), issue: 640,
          reason: "This aced has no handler for the touch driver's TouchShellGestures."),
        d("touch.profile", .touch, "Touch profile",
          "Standard: as set above. Accessibility: every contact goes to VoiceOver's Trackpad Commander. Raw: "
            + "contacts go to the front app unchanged. While Automatic touch profile is on, the touch agent "
            + "sets this itself when VoiceOver or the front app changes.",
          .choice([Choice("standard", "Standard"), Choice("accessibility", "Accessibility"), Choice("raw", "Raw")]),
          issue: 640, reason: "This aced has no handler for the touch driver's TouchProfile."),
        d("touch.automatic-profile", .touch, "Automatic touch profile",
          "The touch agent selects Accessibility while VoiceOver runs, Raw while a listed app is in front, and "
            + "Standard otherwise.",
          .choice([Choice("auto", "On"), Choice("off", "Off")]), issue: 640,
          reason: "This aced has no handler for bigsurf-touch-keyboard's TouchAccessibilityProfile preference."),
        d("touch.raw-apps", .touch, "Apps with raw touch",
          "Bundle identifiers of the apps that get raw touchscreen contacts while they are in front.",
          .bundleIDs(maxItems: 32), issue: 640,
          reason: "This aced has no handler for bigsurf-touch-keyboard's RawTouchApps preference."),
        d(GestureBindings.settingID, .touch, "Gestures",
          "What edge swipes, corner swipes and three- to five-finger swipes, pinches and taps do. Nothing stored: "
            + "Follows system layout, which puts the Dock toggle on the Dock's edge and the Stage Manager strip on its own. "
            + "Empty: the Window gestures preset. A list replaces the preset as a whole.",
          .gestureBindings(maxItems: GestureBindings.maxBindings), issue: 824,
          reason: "This aced has no handler for the touch driver's TouchBindings."),
        d("touch.rotation", .touch, "Touch rotation",
          "The rotation, in degrees, the touchscreen follows; the touch agent sets it from the built-in "
            + "display's rotation.", .readout, issue: 640,
          reason: "This aced does not read the touch driver's TouchRotation."),
        d(postureRulesID, .touch, "Posture rules",
          "Settings to switch when the Surface changes posture: tablet (the cover detached or folded back) or "
            + "laptop. Each rule applies once, when that posture begins; a change made by hand afterwards stays "
            + "until the next posture change.", .postureRules(maxItems: 16),
          issue: 640, reason: "This aced does not follow SAMTelemetry's TabletMode."),
        d("pen.pressure-curve", .pen, "Pressure curve",
          "How pen pressure maps to stroke weight: soft gives a heavier stroke for a light touch, firm needs more force. "
            + "Custom follows the curve's control points (pen.pressure-curve-points).",
          .choice([Choice("soft", "Soft"), Choice("linear", "Medium"), Choice("firm", "Firm"), Choice("custom", "Custom")]),
          issue: 641, reason: penReason("PenPressureCurve")),
        d("pen.pressure-curve-points", .pen, "Custom pressure curve",
          "The two control points x1,y1,x2,y2 (0 to 1) of the Bezier curve from no force to full force that the Custom "
            + "pressure curve follows.", .curve, issue: 957, reason: penReason("PenPressureCurvePoints")),
        d("pen.barrel-button", .pen, "Barrel button",
          "What the pen's side button does. Eraser: while it is held the pen tip erases.",
          .choice([Choice("right-click", "Right click"), Choice("middle-click", "Middle click"),
                   Choice("eraser", "Eraser"), Choice("none", "Nothing")]), issue: 641,
          reason: penReason("PenBarrelButton")),
        d("pen.eraser", .pen, "Eraser end",
          "What touching with the pen's eraser end does. Undo sends Command-Z once per touch.",
          .choice([Choice("erase", "Erase"), Choice("undo", "Undo"), Choice("none", "Nothing")]), issue: 641,
          reason: penReason("PenEraser")),
        d(PenTopButton.clickSettingID, .pen, "Top button click",
          "What one click of the paired pen's Bluetooth top button runs: any action a gesture can have.",
          .action(), issue: 919,
          reason: "The touch agent (org.bigsurf.touch-keyboard), which receives the Bluetooth button, is not installed."),
        d(PenTopButton.doubleClickSettingID, .pen, "Top button double-click",
          "What a double-click of the paired pen's Bluetooth top button runs: any action a gesture can have.",
          .action(), issue: 919,
          reason: "The touch agent (org.bigsurf.touch-keyboard), which receives the Bluetooth button, is not installed."),
        d(PenTopButton.holdSettingID, .pen, "Top button hold",
          "What holding the paired pen's Bluetooth top button runs: any action a gesture can have.",
          .action(), issue: 919,
          reason: "The touch agent (org.bigsurf.touch-keyboard), which receives the Bluetooth button, is not installed."),
        d("pen.tilt", .pen, "Tilt", "Report pen tilt to apps.", .toggle, issue: 641, reason: penReason("PenTilt")),
        d("pen.hover-cursor", .pen, "Hover cursor", "Move the pointer while the pen hovers.", .toggle, issue: 641,
          reason: penReason("PenHoverCursor")),
        d("keyboard.fn-lock", .keyboard, "Fn lock", "Top-row keys send F1-F12 without Fn.", .toggle, issue: 642,
          quick: true, reason: "The cover firmware keeps Fn lock: both covers report it (Generic Desktop 0x98) "
            + "only as an input bit of report 0x5B, with no output or feature report to set it. The keyboard's "
            + "KeyboardFnLock property shows its state. Function keys chooses what the top row sends."),
        d("keyboard.function-keys", .keyboard, "Function keys",
          "What the cover's top row sends. F1-F12: the function keys, the printed actions (brightness, volume, "
            + "media) with Fn. Printed actions: the cover's own behaviour, F1-F12 with Fn. The cover's Fn lock "
            + "swaps the two again. Also applies to the Flex over Bluetooth.",
          .choice([Choice("special", "Printed actions"), Choice("standard", "F1-F12")]), issue: 652,
          reason: "This aced has no handler for the cover driver's KeyFunctionRow."),
        d("keyboard.swap-option-command", .keyboard, "Swap Option and Command",
          "The cover has a Windows layout: Alt sits where Command is on a Mac keyboard and the Windows key where "
            + "Option is. On: Alt is Command and the Windows key is Option, on both sides. Your key remappings "
            + "still win for the keys they name. Also applies to the Flex over Bluetooth.", .toggle, issue: 652,
          reason: "This aced has no handler for the cover driver's KeyModifierSwap."),
        d("keyboard.copilot-key", .keyboard, "Copilot key",
          "What the Copilot key (right of the right Alt key) does. As sent: what the cover sends, which macOS "
            + "ignores. Right Option suits a Mac layout when Swap Option and Command is on (Alt is then Command, "
            + "and Option follows it as on a Mac keyboard); otherwise Right Command. F13-F19 are free keys for "
            + "your own shortcuts. Ace action: the key runs the Copilot key action below, anything a gesture can "
            + "do, at the desktop; at the login window and while the screen is locked it does nothing. Fn (Globe): "
            + "the key is Fn, for the Globe key's shortcuts and Fn with the arrow keys. Shift or Command held with "
            + "it still apply. A remapping of the Copilot key wins over this. Also applies to the Flex over Bluetooth.",
          .choice([Choice("as-sent", "As sent"), Choice("right-command", "Right Command"),
                   Choice("right-option", "Right Option"), Choice("right-control", "Right Control"),
                   Choice("context-menu", "Menu key"), Choice("f13", "F13"), Choice("f14", "F14"),
                   Choice("f15", "F15"), Choice("f16", "F16"), Choice("f17", "F17"), Choice("f18", "F18"),
                   Choice("f19", "F19"), Choice("action", "Ace action"), Choice("fn", "Fn (Globe)"),
                   Choice("none", "Nothing")]), issue: 879,
          reason: "This aced has no handler for the cover driver's KeyCopilotTarget."),
        d(CopilotKey.actionSettingID, .keyboard, "Copilot key action",
          "What the Copilot key runs when Copilot key is Ace action: any action a gesture can have (Apps, Mission "
            + "Control, a keyboard shortcut, an app, a script, the Dock, Stage Manager, a hot corner, ...). The touch "
            + "agent performs it in your session, so it works at the desktop; at the login window and while the "
            + "screen is locked the key does nothing.",
          .action(), issue: 883,
          reason: "The touch agent (org.bigsurf.touch-keyboard), which performs the action, is not installed."),
        d("keyboard.touchpad-quiet-after-typing", .keyboard, "Touchpad off while typing",
          "How long the cover's touchpad ignores a touch that starts after a key press.",
          .integer(0, 2000, step: 100, unit: "ms"), issue: 642,
          reason: "This aced has no handler for the touchpad's QuietTimeAfterTyping."),
        d("keyboard.touchpad-off-when-detached", .keyboard, "Flex touchpad off when detached",
          "Ignore the Flex keyboard's touchpad while it is detached.", .toggle, issue: 642,
          reason: "Nothing to switch in the cover driver: while a cover is detached its SAM input is closed and "
            + "the detached Flex reaches macOS over Bluetooth through Apple's HID drivers."),
        d("touchpad.force-click-threshold", .keyboard, "Force click pressure",
          "Pressure at which a deeper touchpad press triggers Force Click. The default is 20%.",
          .integer(1, 100, step: 1, unit: "%"), issue: 786,
          reason: "This aced has no handler for the touchpad's TouchpadForceClickThreshold."),
        d("scroll.invert-mouse", .keyboard, "Reverse mouse wheel",
          "Scroll a mouse wheel against macOS's Natural scrolling setting, which otherwise applies to every "
            + "pointing device. Ace shows the direction that results.", .toggle, issue: 853,
          reason: "This aced has no handler for bigsurf-touch-keyboard's ScrollInvertMouse preference."),
        d("scroll.invert-touchpad", .keyboard, "Reverse touchpad scrolling",
          "Scroll with two fingers on the Type Cover's or the Flex's touchpad against macOS's Natural scrolling "
            + "setting, momentum included.", .toggle, issue: 853,
          reason: "This aced has no handler for bigsurf-touch-keyboard's ScrollInvertTouchpad preference."),
        d("scroll.invert-touchscreen", .keyboard, "Reverse touchscreen scrolling",
          "Scroll on the touchscreen against macOS's Natural scrolling setting.", .toggle, issue: 853,
          reason: "This aced has no handler for bigsurf-touch-keyboard's ScrollInvertTouchscreen preference."),
        d("keyboard.flex-haptic-strength", .keyboard, "Flex click strength",
          "Haptic click strength of the Flex keyboard's touchpad.", .integer(0, 100, step: 1, unit: "%"),
          issue: 642, reason: "This aced has no handler for the Flex touchpad's TouchpadHapticIntensity."),
        d("keyboard.flex-click-pressure", .keyboard, "Flex click pressure",
          "How hard a press on the Flex keyboard's touchpad must be to click: 1 is the lightest (about 110 g), "
            + "3 the firmest (about 190 g).", .integer(1, 3, step: 1, unit: ""),
          issue: 642, reason: "This aced has no handler for the Flex touchpad's TouchpadButtonPressThreshold."),
        d("keyboard.flex-automatic-pairing", .keyboard, "Pair the Flex automatically",
          "When the Flex keyboard is attached and macOS holds no working Bluetooth bond for it, pair it so it "
            + "keeps working over Bluetooth when detached. Off: only Pair the Flex keyboard again pairs it.",
          .toggle, issue: 642,
          reason: "This aced has no handler for the Bluetooth bridge's FlexAutomaticPairing."),
        d("keyboard.key-remap", .keyboard, "Key remapping",
          "Remap the keys of the Type Cover and the Flex, attached or over Bluetooth, including Fn as a source "
            + "when the cover reports it.", .usageMap(maxPairs: 32), issue: 652,
          reason: "This aced has no handler for the cover driver's KeyRemap."),
        d(Switch2Settings.connectionModeID, .controller, "Connection policy",
          "When bigsurf-switch2 connects to a Switch 2 Pro Controller: Manual waits for Pair or Connect in Ace; "
            + "Auto-reconnect connects automatically when the remembered controller advertises. Unpaired controllers "
            + "are never grabbed outside an explicit pairing window.",
          .choice(Switch2Settings.connectionModes), issue: 0,
          reason: Switch2Settings.notRunning),
        d(Switch2Settings.layoutID, .controller, "Face button layout",
          "How the four face buttons report to macOS and games: Xbox matches positional A/B/X/Y labels; Nintendo "
            + "keeps the printed Nintendo button labels.",
          .choice(Switch2Settings.layouts), issue: 0,
          reason: Switch2Settings.notRunning),
        d(Switch2Settings.deadzoneID, .controller, "Analog stick deadzone",
          "Center deadzone radius (0% to 25%) applied to both analog sticks before reporting to macOS.",
          .integer(Switch2Settings.deadzoneRange.lowerBound, Switch2Settings.deadzoneRange.upperBound, step: 1, unit: "%"),
          issue: 0, reason: Switch2Settings.notRunning),
        d(Switch2Settings.glMappingID, .controller, "GL back paddle",
          "Keep the left grip paddle (GL) as its own raw gamepad button or remap it to another control.",
          .choice(Switch2Settings.paddleMappings), issue: 0,
          reason: Switch2Settings.notRunning),
        d(Switch2Settings.grMappingID, .controller, "GR back paddle",
          "Keep the right grip paddle (GR) as its own raw gamepad button or remap it to another control.",
          .choice(Switch2Settings.paddleMappings), issue: 0,
          reason: Switch2Settings.notRunning),
        d(Switch2Button.capture.routeID, .controller, "Capture button",
          "BigSurf Ace action runs the Capture action below on each press; Nothing ignores the button. The game "
            + "controller has no Capture or Share button, so macOS never starts its screen clip recording.",
          .choice(Switch2Button.capture.routes), issue: 1071, reason: Switch2Settings.notRunning),
        d(Switch2Button.home.routeID, .controller, "Home button",
          "Game controller sends the Xbox Guide button, which a game or xCloud reads and which macOS answers with "
            + "its Home action; BigSurf Ace action runs the Home action below instead; Nothing ignores the button.",
          .choice(Switch2Button.home.routes), issue: 1072, reason: Switch2Settings.notRunning),
        d(Switch2Button.c.routeID, .controller, "C button",
          "Game controller sends button 9; BigSurf Ace action runs the C action below; Nothing ignores the button.",
          .choice(Switch2Button.c.routes), issue: 1071, reason: Switch2Settings.notRunning),
        d(Switch2Button.capture.actionID, .controller, "Capture action",
          "What Ace does on a Capture press routed to it: a screenshot of the display with the frontmost window, "
            + "an app, the BigSurf controls, or a problem mark.", .action(), issue: 1071, reason: Switch2Settings.notRunning),
        d(Switch2Button.home.actionID, .controller, "Home action",
          "What Ace does on a Home press routed to it.", .action(), issue: 1072, reason: Switch2Settings.notRunning),
        d(Switch2Button.c.actionID, .controller, "C action",
          "What Ace does on a C press routed to it.", .action(), issue: 1071, reason: Switch2Settings.notRunning),
        d("buttons.volume-chord", .buttons, "Volume up + volume down",
          "What pressing both volume buttons together does. Take a screenshot sends Command-Shift-3; "
            + "a single button still changes the volume.",
          .choice([Choice("screenshot", "Take a screenshot"), Choice("none", "Nothing")]), issue: 642,
          reason: "The button driver (PlatformButtons) sends the two volume buttons only as separate volume "
            + "up and down bits and has no chord action to set: holding both changes the volume."),
        d("buttons.power-key", .buttons, "Power key", "What a press of the power key does. Power key sends the "
            + "macOS power key while hibernation is armed, which hibernates the Surface, and locks the screen "
            + "otherwise.",
          .choice([Choice("lock-screen", "Lock the screen"), Choice("native-power", "Power key"),
                   Choice("count-only", "Nothing")]),
          issue: 642, reason: "The button driver (PlatformButtons) fixes the power key's action when it "
            + "starts (PowerKeyAction; by default lock-screen, Ctrl+Cmd+Q) and has no setter to change it."),
        SettingDescriptor(id: "performance.platform-profile", area: .performance, title: "Performance profile",
                          detail: "The SAM profile: firmware fan curve and power limits.",
                          kind: .choice([Choice("battery-saver", "Battery saver"), Choice("balanced", "Balanced"),
                                         Choice("better-performance", "Better performance"),
                                         Choice("best-performance", "Best performance")]),
                          issue: 644, quick: true, unavailableReason: "SAMTelemetry is not handled by this aced."),
        d("performance.engine-mode", .performance, "Power engine mode",
          "The BigSurfPower policy engine's mode while the scheduler daemon is not running: Performance (the "
            + "boot's mode) or Balanced. While the daemon runs, it sets the engine's mode from the scheduler mode. "
            + "Default forgets the choice: the engine keeps its current mode until restart, then the boot settings decide.",
          .choice([Choice("default", "Default"), Choice("performance", "Performance"), Choice("balanced", "Balanced")]),
          issue: 644,
          reason: "This aced has no handler for kern.bigsurf_power.mode."),
        d("performance.scheduler-mode", .performance, "Scheduler mode",
          "bigsurf-schedd's mode. Automatic follows the power source, the battery level and Low Power Mode; "
            + "Performance or Balanced holds until changed. The daemon sets the power engine's mode from it.",
          .choice([Choice("auto", "Automatic"), Choice("performance", "Performance"), Choice("balanced", "Balanced")]),
          issue: 644, reason: "This aced has no handler for bigsurf-schedd's owner mode."),
        // the charge limit lives on the Battery pane; its id is kept so a stored limit stays.
        d("performance.charge-limit", .battery, "Charge limit",
          "Stop charging at this level. 100% is adaptive charging, the firmware default.",
          .integer(50, 100, step: 5, unit: "%"), issue: 644,
          reason: "This aced has no handler for SAMTelemetry's ChargeLimit (SAM battery command 0x0a). "
            + "Status shows when the firmware holds the battery at its own limit."),
        d(BatteryPolicy.batteryModeID, .battery, "Mode on battery",
          "The mode the power engine and the scheduler take while the Surface runs on battery. On a power adapter "
            + "the mode chosen for the power adapter applies. As on power adapter changes nothing.",
          .choice(BatteryPolicy.batteryModes), issue: 895,
          reason: "This aced has no handler for Mode on battery."),
        // Ace S8.2: a manual choice; nothing switches on a power-source change.
        d(PanelRefreshSetting.settingID, .battery, "Panel refresh rate",
          "The built-in panel's refresh rate at its current resolution. 60 Hz uses less power; 120 Hz is the "
            + "smoother default; ProMotion lets the panel vary its rate up to 120 Hz. The touch agent switches it in your login session and sets it again at each login.",
          .choice(PanelRefreshSetting.choices), issue: 906,
          reason: "This aced has no handler for the touch agent's PanelRefreshRate."),
        FrameMeterSetting.descriptor,   // Ace S10
        d(FieldHotKey.settingID, .field, "Mark-a-problem shortcut",
          "The key combination that marks a problem from anywhere: the field recorder freezes what the "
            + "instruments read at that moment. Off removes the shortcut; the menu-bar row still marks.",
          .choice(FieldHotKey.choices), issue: 882,
          reason: "This aced has no handler for the BigSurf Ace app's shortcut preference."),
        // The Status pane is not settings: it lists aced's StatusReport (Status.swift).
    ]

    public static let postureRulesID = "touch.posture-rules"

    public static func descriptor(_ id: String) -> SettingDescriptor? { all.first { $0.id == id } }
}
