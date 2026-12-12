// SPDX-License-Identifier: BSD-3-Clause
// Touch A5: a custom binding table's agent row fired in the touch driver
// (BigSurfTouchAdapter, drivers/LPSS/HID/TouchBindings.hpp). The kernel sends the
// row id and the table generation; what the row does is the agent's table,
// TouchBindingActions {Generation, Actions} in org.bigsurf.touch-keyboard, which
// aced writes with the same generation as the kernel rows.

import CoreGraphics
import Foundation

/// iokit_vendor_specific_msg(0x586), sent by TouchAdapter.cpp applyGesture with the word as its argument.
public let touchBindingMessage: UInt32 = 0xe000_0000 | (0xffe << 14) | 0x586

/// The 0x586 word: bits 0-7 row id, 8-23 generation, 24-27 kind, 28-31 where,
/// 32-35 fingers, 36-45 start along the edge in 1/1000, 46-53 travel in mm, 54-55 phase.
public struct BindingFire: Equatable {
    public let row: UInt8, generation: UInt16, kind: UInt8, place: UInt8, fingers: UInt8
    public let startPermille: UInt16, travelMm: UInt8, phase: UInt8
    public init?(message: UInt32, argument: UInt64) {
        guard message == touchBindingMessage, argument & 0xff != 0 else { return nil }
        row = UInt8(argument & 0xff); generation = UInt16(argument >> 8 & 0xffff)
        kind = UInt8(argument >> 24 & 15); place = UInt8(argument >> 28 & 15); fingers = UInt8(argument >> 32 & 15)
        startPermille = UInt16(argument >> 36 & 0x3ff); travelMm = UInt8(argument >> 46 & 0xff); phase = UInt8(argument >> 54 & 3)
    }
}

/// Touch A7 a row's action, from an entry of TouchBindingActions.Actions:
/// {Id, Type} plus, by type, Usage and Modifiers (shortcut), BundleId (open-app) or
/// Path (script). `dock` and `none` are the kernel's own outputs (pointer-to-edge,
/// swallow) and give the agent nothing to do. An unknown type is kept by name and
/// reported; a known type with bad fields, or a shortcut that locks the session or
/// logs out, makes the table malformed. No action locks, logs out or sleeps.
/// Touch A9 adds dock-toggle, the screenshots, quick-note, app-expose and
/// spotlight (symbolic hotkeys), app-previous/app-next (the activation history),
/// close-window, minimize-window, fullscreen-toggle (AX on the focused window) and
/// stage-manager-toggle; none of them has fields.
/// Field F2b adds field-mark: aced's `field.mark` with via `gesture`, no fields.
/// Ace S12 adds ace-panel: the BigSurf Ace app shows or hides its floating panel of quick
/// controls (acePanelPayload), no fields.
public enum BindingAction: Equatable {
    case shell(ShellAction)
    case notificationCenter
    case hotkey(SymbolicHotkey)
    case shortcut(usage: UInt8, modifiers: ShortcutModifiers)
    case openApp(String)
    case script(String)
    case keyboardToggle
    case aux(AuxKey)
    case appWalk(AppWalk.Direction)
    case window(WindowAction)
    case stageManagerToggle
    case fieldMark
    case acePanel
    /// the Copilot key only: the pointer to the Dock's edge, the strip's edge or a screen
    /// corner, which a gesture's kernel row does itself (`dock`, `stage-manager`, `hot-corner`).
    case pointer(PointerTarget)
    case kernel(String)
    case other(String)
    public init?(_ entry: [String: Any]) {
        guard let type = entry["Type"] as? String, !type.isEmpty else { return nil }
        switch type {
        case "app-switch": self = .shell(.appSwitch)
        case "launcher": self = .shell(.launcher)
        case "control-center": self = .shell(.controlCenter)
        case "mission-control": self = .shell(.missionControl)
        case "notification-center": self = .notificationCenter
        case "show-desktop": self = .hotkey(.showDesktop)
        case "space-left": self = .hotkey(.spaceLeft)
        case "space-right": self = .hotkey(.spaceRight)
        case "shortcut":
            guard let usage = entry["Usage"] as? Int, (0...0xff).contains(usage), let key = keyCode(usage: UInt8(usage)) else { return nil }
            var modifiers = ShortcutModifiers()
            if let names = entry["Modifiers"] {
                guard let list = names as? [String] else { return nil }
                for name in list {
                    guard let m = ShortcutModifiers(name: name) else { return nil }
                    modifiers.insert(m)
                }
            }
            guard !forbiddenShortcut(key: key, flags: modifiers.eventFlags) else { return nil }
            self = .shortcut(usage: UInt8(usage), modifiers: modifiers)
        case "open-app":
            guard let id = entry["BundleId"] as? String, !id.isEmpty else { return nil }
            self = .openApp(id)
        case "script":
            guard let path = entry["Path"] as? String, path.hasPrefix("/"), !path.contains("\0") else { return nil }
            self = .script(path)
        case "keyboard-toggle": self = .keyboardToggle
        case "volume-up": self = .aux(.volumeUp)
        case "volume-down": self = .aux(.volumeDown)
        case "brightness-up": self = .aux(.brightnessUp)
        case "brightness-down": self = .aux(.brightnessDown)
        case "mute": self = .aux(.mute)
        case "dock-toggle": self = .hotkey(.dockToggle)
        case "screenshot": self = .hotkey(.screenshot)
        case "screenshot-area": self = .hotkey(.screenshotArea)
        case "screenshot-options": self = .hotkey(.screenshotOptions)
        case "quick-note": self = .hotkey(.quickNote)
        case "app-expose": self = .hotkey(.appExpose)
        case "spotlight": self = .hotkey(.spotlight)
        case "app-previous": self = .appWalk(.previous)
        case "app-next": self = .appWalk(.next)
        case "close-window": self = .window(.close)
        case "minimize-window": self = .window(.minimize)
        case "fullscreen-toggle": self = .window(.fullscreen)
        case "stage-manager-toggle": self = .stageManagerToggle
        case "field-mark": self = .fieldMark
        case "ace-panel": self = .acePanel
        case "dock", "none": self = .kernel(type)
        default: self = .other(type)
        }
    }
}

/// Shortcut modifiers and their CGEventFlags bits (CGEventTypes.h maskShift,
/// maskControl, maskAlternate, maskCommand).
public struct ShortcutModifiers: OptionSet, Equatable {
    public let rawValue: UInt8
    public init(rawValue: UInt8) { self.rawValue = rawValue }
    public static let shift = ShortcutModifiers(rawValue: 1), control = ShortcutModifiers(rawValue: 2)
    public static let option = ShortcutModifiers(rawValue: 4), command = ShortcutModifiers(rawValue: 8)
    public init?(name: String) {
        switch name {
        case "shift": self = .shift
        case "control": self = .control
        case "option": self = .option
        case "command": self = .command
        default: return nil
        }
    }
    public var eventFlags: UInt64 {
        (contains(.shift) ? 0x20000 : 0) | (contains(.control) ? 0x40000 : 0) |
            (contains(.option) ? 0x80000 : 0) | (contains(.command) ? 0x100000 : 0)
    }
}

/// HID keyboard page (0x07) usage to the macOS virtual key code (Carbon
/// HIToolbox Events.h kVK_*), for the keys a shortcut may name: letters, digits,
/// the named keys, F1-F20 and navigation. Modifiers, Power (0x66) and keys with
/// no virtual key code have none.
public func keyCode(usage: UInt8) -> UInt16? {
    switch usage {
    case 0x04...0x1d:
        let letters: [UInt16] = [0x00, 0x0b, 0x08, 0x02, 0x0e, 0x03, 0x05, 0x04, 0x22, 0x26, 0x28, 0x25, 0x2e,
                                 0x2d, 0x1f, 0x23, 0x0c, 0x0f, 0x01, 0x11, 0x20, 0x09, 0x0d, 0x07, 0x10, 0x06]
        return letters[Int(usage) - 0x04]
    case 0x1e...0x27:
        let digits: [UInt16] = [0x12, 0x13, 0x14, 0x15, 0x17, 0x16, 0x1a, 0x1c, 0x19, 0x1d]
        return digits[Int(usage) - 0x1e]
    case 0x3a...0x45:
        let f: [UInt16] = [0x7a, 0x78, 0x63, 0x76, 0x60, 0x61, 0x62, 0x64, 0x65, 0x6d, 0x67, 0x6f]
        return f[Int(usage) - 0x3a]
    case 0x68...0x6f:
        let f: [UInt16] = [0x69, 0x6b, 0x71, 0x6a, 0x40, 0x4f, 0x50, 0x5a]
        return f[Int(usage) - 0x68]
    default:
        let named: [UInt8: UInt16] = [
            0x28: 0x24, 0x29: 0x35, 0x2a: 0x33, 0x2b: 0x30, 0x2c: 0x31, 0x2d: 0x1b, 0x2e: 0x18, 0x2f: 0x21,
            0x30: 0x1e, 0x31: 0x2a, 0x33: 0x29, 0x34: 0x27, 0x35: 0x32, 0x36: 0x2b, 0x37: 0x2f, 0x38: 0x2c,
            0x49: 0x72, 0x4a: 0x73, 0x4b: 0x74, 0x4c: 0x75, 0x4d: 0x77, 0x4e: 0x79,
            0x4f: 0x7c, 0x50: 0x7b, 0x51: 0x7d, 0x52: 0x7e, 0x65: 0x6e,
        ]
        return named[usage]
    }
}

/// Control-Command-Q locks the screen and Shift-Command-Q (with or without Option)
/// logs out; neither may be posted. Sleep has no virtual key code (Power and
/// Eject are not keyboard keys here), so it cannot be named.
public func forbiddenShortcut(key: UInt16, flags: UInt64) -> Bool {
    let command = flags & 0x100000 != 0, control = flags & 0x40000 != 0, shift = flags & 0x20000 != 0
    return key == 0x0c && command && (control || shift)
}

/// The symbolic hotkeys the agent posts, by their id in com.apple.symbolichotkeys
/// (AppleSymbolicHotKeys), as KeyboardSettings.appex DefaultShortcutsTable.xml names
/// them: 36 "Desktop" (F11), 79 "Move to previous space" (Control-Left), 81 "Move
/// to next space" (Control-Right); A9: 52 "Turn Dock hiding on/off" (Option-Command-D),
/// 28 "Save picture of screen as a file" (Shift-Command-3), 30 "Save picture of
/// selected area as a file" (Shift-Command-4), 184 "Screenshot and recording options"
/// (Shift-Command-5), 190 "QuickNote" (Fn-Q), 33 "Application windows"
/// (Control-Down), 64 "Show Spotlight search" (Command-Space), and 222 "StageManager",
/// which has no default key (65535).
public enum SymbolicHotkey: Int, Equatable {
    case showDesktop = 36, spaceLeft = 79, spaceRight = 81
    case dockToggle = 52, screenshot = 28, screenshotArea = 30, screenshotOptions = 184
    case quickNote = 190, appExpose = 33, spotlight = 64, stageManager = 222
    /// The default key and CGEventFlags when the user's plist has no value for it:
    /// F11 with the function flag, the arrows with control and the function flag,
    /// as the system writes them in parameters (ASCII, key code, flags); the others
    /// as the table's key and modifier. Nil: no default key.
    public var fallback: (key: UInt16, flags: UInt64)? {
        switch self {
        case .showDesktop: return (0x67, 0x800000)
        case .spaceLeft: return (0x7b, 0x840000)
        case .spaceRight: return (0x7c, 0x840000)
        case .dockToggle: return (0x02, 0x180000)
        case .screenshot: return (0x14, 0x120000)
        case .screenshotArea: return (0x15, 0x120000)
        case .screenshotOptions: return (0x17, 0x120000)
        case .quickNote: return (0x0c, 0x800000)
        case .appExpose: return (0x7d, 0x840000)
        case .spotlight: return (0x31, 0x100000)
        case .stageManager: return nil
        }
    }
}
public enum HotkeyLookup: Equatable { case key(UInt16, flags: UInt64), disabled }
/// The key to post for `hotkey` from AppleSymbolicHotKeys: an entry that is
/// switched off, or has no key (65535), is disabled; one with no value, or no
/// entry at all, is the default.
public func lookupHotkey(_ table: Any?, _ hotkey: SymbolicHotkey) -> HotkeyLookup {
    let fallback = hotkey.fallback.map { HotkeyLookup.key($0.key, flags: $0.flags) } ?? .disabled
    guard let all = table as? [String: Any], let entry = all[String(hotkey.rawValue)] as? [String: Any] else { return fallback }
    if let on = entry["enabled"] as? Bool, !on { return .disabled }
    if let on = entry["enabled"] as? Int, on == 0 { return .disabled }
    guard let value = entry["value"] as? [String: Any], let p = value["parameters"] as? [Int], p.count == 3 else { return fallback }
    guard (0..<0x80).contains(p[1]), p[2] >= 0 else { return .disabled }
    return .key(UInt16(p[1]), flags: UInt64(p[2]))
}

/// Brightness, volume and mute as the system's aux control buttons
/// (ev_keymap.h NX_KEYTYPE_*), posted as NX_SYSDEFINED events of subtype
/// NX_SUBTYPE_AUX_CONTROL_BUTTONS (8): data1 is the key type in bits 16-23 and
/// the key state (NX_KEYDOWN 10, NX_KEYUP 11) in bits 8-15; the modifier flags
/// carry the state too, as IOHIDSystem posts them.
public enum AuxKey: Int, Equatable { case volumeUp = 0, volumeDown = 1, brightnessUp = 2, brightnessDown = 3, mute = 7 }
public func auxKeyEvent(_ key: AuxKey, down: Bool) -> (flags: UInt, data1: Int) {
    let state = down ? 10 : 11
    return (UInt(state << 8), key.rawValue << 16 | state << 8)
}

/// A9 app-previous / app-next: a walk through the activation history (AppHistory,
/// most recent first) frozen when it starts, so the apps it activates do not reorder
/// it. Previous goes to older apps, next back to newer ones; a fire more than 2 s
/// after the last, or when the frontmost app is no longer the walk's, starts a new
/// walk from the frontmost app. Apps that are gone are skipped.
public struct AppWalk {
    public enum Direction: String, Equatable { case previous, next }
    public static let windowNs: UInt64 = 2_000_000_000
    public private(set) var apps: [Int32] = []
    public private(set) var index = 0
    var lastNs: UInt64 = 0
    public init() {}
    public mutating func step(_ direction: Direction, order: [Int32], frontmost: Int32?, now: UInt64,
                              alive: (Int32) -> Bool) -> Int32? {
        let current = apps.indices.contains(index) ? apps[index] : nil
        if apps.isEmpty || now &- lastNs > AppWalk.windowNs || current != frontmost {
            apps = (frontmost.map { [$0] } ?? []) + order.filter { $0 != frontmost }
            index = 0
            if frontmost == nil { index = -1 }
        }
        var i = index
        while true {
            i += direction == .previous ? 1 : -1
            guard apps.indices.contains(i) else { return nil }
            if alive(apps[i]) { index = i; lastNs = now; return apps[i] }
        }
    }
}

/// A9 window actions on the focused window of the frontmost app (Accessibility).
public enum WindowAction: String, Equatable { case close = "close-window", minimize = "minimize-window", fullscreen = "fullscreen-toggle" }

/// A9 the session gate: no binding is performed while the screen is locked or the
/// session is not on the console (fast user switching). From CGSessionCopyCurrentDictionary:
/// CGSSessionScreenIsLocked (present and true while locked) and kCGSSessionOnConsoleKey.
public enum SessionState: String, Equatable { case active, locked, notOnConsole = "not on console" }
public func sessionState(_ session: [String: Any]?) -> SessionState {
    guard let s = session else { return .notOnConsole }
    func flag(_ key: String) -> Bool? { (s[key] as? Bool) ?? (s[key] as? Int).map { $0 != 0 } }
    if flag("CGSSessionScreenIsLocked") == true { return .locked }
    if flag("kCGSSessionOnConsoleKey") == false { return .notOnConsole }
    return .active
}
/// True when row `row` may be performed; otherwise the refusal is recorded
/// (TouchBindingLocked) and nothing runs.
public func bindingAllowed(_ row: UInt8, session: SessionState, stats: inout BindingStats) -> Bool {
    guard session != .active else { return true }
    stats.recordLocked(row: row, result: "not performed: session \(session.rawValue)")
    return false
}

/// The action types this agent performs (A10 reports them to aced as `vocabulary`).
public let agentVocabulary = [
    "app-switch", "launcher", "control-center", "mission-control", "notification-center", "show-desktop",
    "space-left", "space-right", "shortcut", "open-app", "script", "keyboard-toggle", "volume-up", "volume-down",
    "brightness-up", "brightness-down", "mute", "dock-toggle", "screenshot", "screenshot-area", "screenshot-options",
    "quick-note", "app-expose", "app-previous", "app-next", "close-window", "minimize-window", "fullscreen-toggle",
    "spotlight", "stage-manager-toggle", "field-mark", "ace-panel",
]

/// Ace S12 the ace-panel action: a distributed notification the BigSurf Ace app (org.bigsurf.ace)
/// observes; it shows its panel of quick controls, or hides it when it is shown. The object says
/// where the gesture started, so the panel opens there: the 0x586 word's kind, where and start
/// along the edge as they came (BigSurfAce App/QuickPanel.swift PanelRequest reads them), or only
/// the trigger for the Copilot key, which has no place.
public let acePanelNotification = "org.bigsurf.ace.panel"
public let acePanelBundleID = "org.bigsurf.ace"
public func acePanelPayload(via: String, fire: BindingFire?) -> String {
    guard let f = fire else { return "via=\(via)" }
    return "via=\(via) kind=\(f.kind) where=\(f.place) start=\(f.startPermille)"
}

/// the field-mark action's request to aced (Wire.swift Request, op `perform`); `via` is
/// `gesture` for a binding row and `hotkey` for the Copilot key.
public func markRequest(via: String) -> [String: Any] {
    ["version": 1, "op": "perform", "id": "field.mark", "arguments": ["via": via]]
}
public let fieldMarkRequest = markRequest(via: "gesture")

/// aced's reply to field.mark: {"result":{"run":R,"snap_ms":N}} when the recorder took the mark, else
/// {"error":{"code":C,"message":M}}. The service must be run by root (the installed daemon).
public func fieldMarkReplyResult(_ json: Data?, serverUid: uid_t) -> (ok: Bool, detail: String) {
    guard serverUid == 0 else { return (false, "the service is run by uid \(serverUid), not root") }
    guard let data = json, let reply = try? JSONSerialization.jsonObject(with: data) as? [String: Any] else {
        return (false, "malformed reply")
    }
    if let error = reply["error"] as? [String: Any] {
        return (false, "refused: \(error["code"] as? String ?? "?") \(error["message"] as? String ?? "")")
    }
    guard let result = reply["result"] as? [String: Any], let run = result["run"] as? String else {
        return (false, "no run in the reply")
    }
    if let snap = result["snap_ms"] as? String { return (true, "run \(run) snap_ms \(snap)") }
    return (true, "run \(run) coalesced")
}

/// A script action runs only a regular file (not a link) owned by the user or by
/// root that neither group nor others may write.
public func scriptAllowed(regular: Bool, owner: UInt32, mode: UInt32, user: UInt32) -> Bool {
    regular && (owner == user || owner == 0) && mode & 0o022 == 0
}

/// The last row id: the kernel's maxBindingRows (TouchBindings.hpp), 255 since .
public let lastBindingRow = 255

/// TouchBindingActions: Generation (0..65535) and Actions, an array of dictionaries
/// with Id (1..255, the kernel's maxBindingRows since ) and Type. Nil when malformed or an id repeats.
public func parseBindingActions(_ value: Any?) -> (generation: UInt16, actions: [UInt8: BindingAction])? {
    guard let d = value as? [String: Any], let g = d["Generation"] as? Int, (0...0xffff).contains(g),
          let list = d["Actions"] as? [[String: Any]] else { return nil }
    var actions: [UInt8: BindingAction] = [:]
    for entry in list {
        guard let id = entry["Id"] as? Int, (1...lastBindingRow).contains(id), actions[UInt8(id)] == nil,
              let action = BindingAction(entry) else { return nil }
        actions[UInt8(id)] = action
    }
    return (UInt16(g), actions)
}

/// The agent's copy of the action table. A message whose generation differs makes
/// it reload once; if it still differs the message is dropped and counted.
public struct BindingCache {
    public private(set) var generation: UInt16?
    public private(set) var actions: [UInt8: BindingAction] = [:]
    public private(set) var stale = 0
    public init() {}
    public enum Resolution: Equatable { case perform(BindingAction), stale, unbound, notFired }
    public mutating func resolve(_ fire: BindingFire, reload: () -> Any?) -> Resolution {
        guard fire.phase == 0 else { return .notFired }
        if fire.generation != generation, let table = parseBindingActions(reload()) {
            generation = table.generation; actions = table.actions
        }
        guard fire.generation == generation else { stale += 1; return .stale }
        return actions[fire.row].map { .perform($0) } ?? .unbound
    }
    /// --perform-row: the stored table's action of `row`, reloaded first.
    public mutating func lookup(_ row: UInt8, reload: () -> Any?) -> Resolution {
        if let table = parseBindingActions(reload()) { generation = table.generation; actions = table.actions }
        return actions[row].map { .perform($0) } ?? .unbound
    }
}

/// The state plist's binding keys (bigsurf-touch-keyboard.state.plist).
public struct BindingStats: Equatable {
    public private(set) var performed = 0, failed = 0, locked = 0, lastRow = 0
    public private(set) var lastResult = "none", lastOk = false
    public init() {}
    public mutating func record(row: UInt8, ok: Bool, result: String) {
        if ok { performed += 1 } else { failed += 1 }
        lastRow = Int(row); lastResult = result; lastOk = ok
    }
    /// A9 a row not performed because the session is locked (TouchBindingLocked).
    public mutating func recordLocked(row: UInt8, result: String) {
        locked += 1; lastRow = Int(row); lastResult = result; lastOk = false
    }
}

// MARK: the Copilot key

/// iokit_vendor_specific_msg(0x587), sent by the Type Cover driver (SurfaceHIDDriver for the
/// attached cover, FlexKeyboardHIDEventDriver for the Flex over Bluetooth; KeyRemap.hpp
/// kCopilotActionMessageCode) once per Copilot press while `KeyCopilotTarget` is "action".
public let copilotKeyMessage: UInt32 = 0xe000_0000 | (0xffe << 14) | 0x587
/// The driver classes whose instances send it.
public let copilotKeyDriverClasses = ["SurfaceHIDDriver", "FlexKeyboardHIDEventDriver"]
/// The action aced writes for `keyboard.copilot-action` into org.bigsurf.touch-keyboard: one
/// entry of the gesture table's form without its Id ({Type} plus Usage and Modifiers, BundleId,
/// Path or Corner), read again at every press.
public let copilotActionKey = "CopilotKeyAction"

/// One press: its number in the driver's KeyboardCopilotActionPresses (the message's argument).
public struct CopilotPress: Equatable {
    public let number: UInt32
    public init?(message: UInt32, argument: UInt64) {
        guard message == copilotKeyMessage, argument != 0, argument <= UInt64(UInt32.max) else { return nil }
        number = UInt32(argument)
    }
}

/// What the pointer actions point at; the edges follow the session's layout at the press.
public enum PointerTarget: Equatable { case dockEdge, stripEdge, corner(String) }

/// The Copilot key's action: the gesture vocabulary's types, as `BindingAction(_:)` reads them,
/// and the three pointer types the kernel performs for a gesture. Nil when nothing is stored or
/// the entry is malformed; `none` reads as `.kernel("none")` (the key does nothing).
public func copilotAction(_ value: Any?) -> BindingAction? {
    guard let entry = value as? [String: Any], let type = entry["Type"] as? String else { return nil }
    switch type {
    case "dock": return .pointer(.dockEdge)
    case "stage-manager": return .pointer(.stripEdge)
    case "hot-corner":
        guard let c = entry["Corner"] as? String, SystemLayoutReport.corners.contains(where: { $0.1 == c }) else { return nil }
        return .pointer(.corner(c))
    default: return BindingAction(entry)
    }
}

/// What this agent reports to aced as its vocabulary: the binding types, the pointer types it
/// performs for the Copilot key, and the two physical action sources it watches.
public let copilotKeyVocabulary = ["copilot-key", "dock", "stage-manager", "hot-corner"]
public let penTopButtonVocabulary = ["pen-top-button"]
public let reportedVocabulary = agentVocabulary + copilotKeyVocabulary + penTopButtonVocabulary

/// The point a pointer action puts the pointer on, in global display coordinates (origin top
/// left) of the main display's `bounds`: the middle of the edge's last row or column (where the
/// Dock and the strip reveal), or the corner pixel. Nil for the strip with Stage Manager off.
public func pointerPoint(_ target: PointerTarget, bounds b: CGRect, dock: String, strip: String?) -> CGPoint? {
    func edge(_ e: String) -> CGPoint? {
        switch e {
        case "left": return CGPoint(x: b.minX, y: b.midY.rounded(.down))
        case "right": return CGPoint(x: b.maxX - 1, y: b.midY.rounded(.down))
        case "bottom": return CGPoint(x: b.midX.rounded(.down), y: b.maxY - 1)
        case "top": return CGPoint(x: b.midX.rounded(.down), y: b.minY)
        default: return nil
        }
    }
    switch target {
    case .dockEdge: return edge(dock)
    case .stripEdge: return strip.flatMap(edge)
    case .corner(let c):
        switch c {
        case "top-left": return CGPoint(x: b.minX, y: b.minY)
        case "top-right": return CGPoint(x: b.maxX - 1, y: b.minY)
        case "bottom-left": return CGPoint(x: b.minX, y: b.maxY - 1)
        case "bottom-right": return CGPoint(x: b.maxX - 1, y: b.maxY - 1)
        default: return nil
        }
    }
}

/// The hot corner actions (com.apple.dock wvous-*-corner) the key does not trigger, as aced
/// refuses them for a gesture (GestureBindings.refusedHotCorners): screen saver, display sleep, lock.
public func refusedHotCorner(_ value: Int?) -> Bool { [5, 10, 13].contains(value ?? 0) }

/// A second press of a pointer action while the pointer is still where the first one put it
/// sends the pointer back, as the kernel's second reveal does for a gesture.
public struct PointerReturn: Equatable {
    public private(set) var placed: CGPoint?
    public private(set) var origin: CGPoint?
    public init() {}
    public mutating func destination(for target: CGPoint, current: CGPoint) -> CGPoint {
        if let p = placed, let o = origin, p == target, abs(current.x - p.x) <= 1, abs(current.y - p.y) <= 1 {
            placed = nil; origin = nil
            return o
        }
        placed = target; origin = current
        return target
    }
}

/// A9's session gate for the key: nothing runs while the screen is locked or the session is not
/// on the console, which includes the login window (no console user session). Counted in
/// CopilotKeyLocked.
public func copilotAllowed(_ press: CopilotPress, session: SessionState, stats: inout BindingStats) -> Bool {
    guard session != .active else { return true }
    stats.recordLocked(row: 0, result: "press \(press.number) not performed: session \(session.rawValue)")
    return false
}
