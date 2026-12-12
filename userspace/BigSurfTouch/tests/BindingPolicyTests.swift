// SPDX-License-Identifier: BSD-3-Clause
// Touch A5: the 0x586 word and the agent's generation-checked action table.

import Darwin
import Foundation

var checks = 0
func expect(_ ok: Bool, _ what: String, line: Int = #line) {
    checks += 1
    if !ok { print("FAIL line \(line): \(what)"); exit(1) }
}

/// As TouchBindings.hpp bindingWord.
func word(row: UInt64, generation: UInt64, kind: UInt64 = 1, place: UInt64 = 2, fingers: UInt64 = 1,
          permille: UInt64 = 0, travel: UInt64 = 0, phase: UInt64 = 0) -> UInt64 {
    row | generation << 8 | kind << 24 | place << 28 | fingers << 32 | permille << 36 | travel << 46 | phase << 54
}
func table(_ generation: Int, _ actions: [(Int, String)]) -> [String: Any] {
    ["Generation": generation, "Actions": actions.map { ["Id": $0.0, "Type": $0.1] as [String: Any] }]
}

@main struct BindingPolicyTests {
    static func main() {
        // The kernel's iokit_vendor_specific_msg(0x586).
        expect(touchBindingMessage == 0xe3ff_8586, "message value")
        let f = BindingFire(message: touchBindingMessage, argument: word(row: 3, generation: 0xbeef, place: 2, permille: 999, travel: 255))
        expect(f?.row == 3 && f?.generation == 0xbeef && f?.kind == 1 && f?.place == 2 && f?.fingers == 1, "row, generation, kind, where")
        expect(f?.startPermille == 999 && f?.travelMm == 255 && f?.phase == 0, "start and travel")
        expect(BindingFire(message: touchShellMessage, argument: 3) == nil, "the 0x585 shell message is not a binding")
        expect(BindingFire(message: touchBindingMessage, argument: word(row: 0, generation: 1)) == nil, "row 0")

        // Table parsing.
        let t = parseBindingActions(table(7, [(1, "launcher"), (3, "control-center"), (4, "teleport")]))
        expect(t?.generation == 7 && t?.actions[1] == .shell(.launcher) && t?.actions[3] == .shell(.controlCenter), "parsed")
        expect(t?.actions[4] == .other("teleport"), "an unknown action is kept by name")
        expect(parseBindingActions(table(7, [(1, "launcher"), (1, "dock")])) == nil, "repeated id")
        expect(parseBindingActions(table(7, [(0, "launcher")])) == nil && parseBindingActions(table(7, [(256, "launcher")])) == nil,
               "id out of range")
        expect(parseBindingActions(table(7, [(255, "launcher")]))?.actions[255] == .shell(.launcher), "the last row id, 255")
        expect(parseBindingActions(table(70000, [])) == nil, "generation out of range")
        expect(parseBindingActions(["Generation": 1]) == nil, "no actions")
        expect(parseBindingActions(nil) == nil, "absent")

        // Generation check: reload once on a new generation, drop a stale message.
        var cache = BindingCache(); var stored: Any? = table(5, [(1, "mission-control")]); var reloads = 0
        let read = { () -> Any? in reloads += 1; return stored }
        let fire5 = BindingFire(message: touchBindingMessage, argument: word(row: 1, generation: 5))!
        expect(cache.resolve(fire5, reload: read) == .perform(.shell(.missionControl)) && reloads == 1, "first message loads the table")
        expect(cache.resolve(fire5, reload: read) == .perform(.shell(.missionControl)) && reloads == 1, "same generation: no reload")
        let fire2 = BindingFire(message: touchBindingMessage, argument: word(row: 2, generation: 5))!
        expect(cache.resolve(fire2, reload: read) == .unbound, "row with no action")
        let fire6 = BindingFire(message: touchBindingMessage, argument: word(row: 1, generation: 6))!
        expect(cache.resolve(fire6, reload: read) == .stale && reloads == 2 && cache.stale == 1, "stale message dropped and counted")
        expect(cache.generation == 5, "the old table is kept")
        stored = table(6, [(1, "app-switch")])
        expect(cache.resolve(fire6, reload: read) == .perform(.shell(.appSwitch)) && cache.generation == 6, "new table loaded")
        stored = "garbage"
        let fire7 = BindingFire(message: touchBindingMessage, argument: word(row: 1, generation: 7))!
        expect(cache.resolve(fire7, reload: read) == .stale && cache.generation == 6 && cache.stale == 2, "malformed table keeps the old")
        let later = BindingFire(message: touchBindingMessage, argument: word(row: 1, generation: 6, phase: 1))!
        expect(cache.resolve(later, reload: read) == .notFired, "reserved phase")
        actionValidation()
        usageToKeyCode()
        hotkeyPlist()
        auxKeyEncoding()
        scriptOwnership()
        performRowAndStats()
        acedTable()
        a9Actions()
        fieldMark()
        acePanel()
        copilotKey()
        a9Hotkeys()
        a9AppWalk()
        a9LockedSession()
        a10LayoutFromPreferences()
        a10ReportOnChange()
        a10Reply()
        print("PASS binding policy: \(checks) checks")
    }

    /// every action type, and the fields a type needs.
    static func actionValidation() {
        func action(_ entry: [String: Any]) -> BindingAction? { BindingAction(entry.merging(["Id": 1]) { a, _ in a }) }
        let simple: [(String, BindingAction)] = [
            ("app-switch", .shell(.appSwitch)), ("launcher", .shell(.launcher)), ("control-center", .shell(.controlCenter)),
            ("mission-control", .shell(.missionControl)), ("notification-center", .notificationCenter),
            ("show-desktop", .hotkey(.showDesktop)), ("space-left", .hotkey(.spaceLeft)), ("space-right", .hotkey(.spaceRight)),
            ("keyboard-toggle", .keyboardToggle), ("volume-up", .aux(.volumeUp)), ("volume-down", .aux(.volumeDown)),
            ("brightness-up", .aux(.brightnessUp)), ("brightness-down", .aux(.brightnessDown)), ("mute", .aux(.mute)),
            ("dock", .kernel("dock")), ("none", .kernel("none")),
        ]
        for (type, want) in simple { expect(action(["Type": type]) == want, type) }
        expect(action(["Type": ""]) == nil && action([:]) == nil, "no type")
        // Shortcut: a keyboard-page usage with a key code, named modifiers.
        expect(action(["Type": "shortcut", "Usage": 0x2c, "Modifiers": ["command"]]) == .shortcut(usage: 0x2c, modifiers: .command), "Command-Space")
        expect(action(["Type": "shortcut", "Usage": 0x04]) == .shortcut(usage: 0x04, modifiers: []), "no modifiers")
        expect(action(["Type": "shortcut", "Usage": 0x14, "Modifiers": ["command"]]) != nil, "Command-Q quits an app")
        expect(action(["Type": "shortcut", "Usage": 0x14, "Modifiers": ["control", "command"]]) == nil, "Control-Command-Q locks")
        expect(action(["Type": "shortcut", "Usage": 0x14, "Modifiers": ["shift", "command"]]) == nil, "Shift-Command-Q logs out")
        expect(action(["Type": "shortcut", "Usage": 0x14, "Modifiers": ["option", "shift", "command"]]) == nil, "at once too")
        expect(action(["Type": "shortcut", "Usage": 0x66]) == nil, "Power has no key")
        expect(action(["Type": "shortcut", "Usage": 0xe3]) == nil, "a modifier alone")
        expect(action(["Type": "shortcut", "Usage": 0x100]) == nil && action(["Type": "shortcut"]) == nil, "usage range")
        expect(action(["Type": "shortcut", "Usage": 0x04, "Modifiers": ["hyper"]]) == nil, "unknown modifier")
        expect(action(["Type": "shortcut", "Usage": 0x04, "Modifiers": "command"]) == nil, "modifiers are a list")
        expect(action(["Type": "open-app", "BundleId": "com.apple.TextEdit"]) == .openApp("com.apple.TextEdit"), "open-app")
        expect(action(["Type": "open-app"]) == nil && action(["Type": "open-app", "BundleId": ""]) == nil, "open-app needs an id")
        expect(action(["Type": "script", "Path": "/tmp/test-user/bin/x.sh"]) == .script("/tmp/test-user/bin/x.sh"), "script")
        expect(action(["Type": "script", "Path": "bin/x.sh"]) == nil && action(["Type": "script"]) == nil, "an absolute path")
        // A bad entry makes the whole table malformed.
        let bad: [String: Any] = ["Generation": 2, "Actions": [["Id": 1, "Type": "launcher"], ["Id": 2, "Type": "open-app"]]]
        expect(parseBindingActions(bad) == nil, "one bad entry")
        let good: [String: Any] = ["Generation": 2, "Actions": [["Id": 1, "Type": "shortcut", "Usage": 0x2c, "Modifiers": ["command"]]]]
        expect(parseBindingActions(good)?.actions[1] == .shortcut(usage: 0x2c, modifiers: .command), "a table with a shortcut")
        expect(ShortcutModifiers([.shift, .control, .option, .command]).eventFlags == 0x1e0000, "CGEventFlags bits")
    }

    /// HID keyboard usages to kVK codes (Events.h).
    static func usageToKeyCode() {
        let pairs: [(UInt8, UInt16)] = [(0x04, 0x00), (0x05, 0x0b), (0x14, 0x0c), (0x1d, 0x06), (0x1e, 0x12), (0x22, 0x17),
                                        (0x23, 0x16), (0x27, 0x1d), (0x28, 0x24), (0x29, 0x35), (0x2a, 0x33), (0x2b, 0x30),
                                        (0x2c, 0x31), (0x35, 0x32), (0x38, 0x2c), (0x3a, 0x7a), (0x44, 0x67), (0x45, 0x6f),
                                        (0x68, 0x69), (0x6f, 0x5a), (0x4a, 0x73), (0x4c, 0x75), (0x4f, 0x7c), (0x50, 0x7b),
                                        (0x51, 0x7d), (0x52, 0x7e), (0x65, 0x6e)]
        for (u, k) in pairs { expect(keyCode(usage: u) == k, "usage 0x\(String(u, radix: 16))") }
        for u: UInt8 in [0x00, 0x03, 0x32, 0x39, 0x46, 0x66, 0x70, 0xe0, 0xe7, 0xff] { expect(keyCode(usage: u) == nil, "no key for 0x\(String(u, radix: 16))") }
        var seen = Set<UInt16>()
        for u in UInt8(0x04)...UInt8(0x27) { if let k = keyCode(usage: u) { seen.insert(k) } }
        expect(seen.count == 36, "letters and digits are distinct keys")
        expect(forbiddenShortcut(key: 0x0c, flags: 0x140000) && !forbiddenShortcut(key: 0x0c, flags: 0x100000), "lock key")
    }

    /// AppleSymbolicHotKeys as com.apple.symbolichotkeys stores it.
    static func hotkeyPlist() {
        expect(lookupHotkey(nil, .showDesktop) == .key(0x67, flags: 0x800000), "no table: F11")
        expect(lookupHotkey(["15": ["enabled": false]], .spaceLeft) == .key(0x7b, flags: 0x840000), "no entry: Control-Left")
        // As on a Mac where only the switch was ever written (this host: 79-82 {enabled = 1}).
        expect(lookupHotkey(["81": ["enabled": true]], .spaceRight) == .key(0x7c, flags: 0x840000), "no value: Control-Right")
        expect(lookupHotkey(["36": ["enabled": false]], .showDesktop) == .disabled, "switched off")
        expect(lookupHotkey(["36": ["enabled": 0]], .showDesktop) == .disabled, "switched off as a number")
        let custom: [String: Any] = ["79": ["enabled": true, "value": ["parameters": [65535, 0x12, 0x40000], "type": "standard"]]]
        expect(lookupHotkey(custom, .spaceLeft) == .key(0x12, flags: 0x40000), "the user's key")
        let none: [String: Any] = ["36": ["enabled": true, "value": ["parameters": [65535, 65535, 0], "type": "standard"]]]
        expect(lookupHotkey(none, .showDesktop) == .disabled, "no key assigned")
        let short: [String: Any] = ["36": ["enabled": true, "value": ["parameters": [103]]]]
        expect(lookupHotkey(short, .showDesktop) == .key(0x67, flags: 0x800000), "malformed value: the default")
        expect(SymbolicHotkey.showDesktop.rawValue == 36 && SymbolicHotkey.spaceLeft.rawValue == 79 && SymbolicHotkey.spaceRight.rawValue == 81, "ids")
    }

    /// Touch A9: the new types parse with no fields and fill the vocabulary.
    static func a9Actions() {
        let names: [(String, BindingAction)] = [
            ("dock-toggle", .hotkey(.dockToggle)), ("screenshot", .hotkey(.screenshot)), ("screenshot-area", .hotkey(.screenshotArea)),
            ("screenshot-options", .hotkey(.screenshotOptions)), ("quick-note", .hotkey(.quickNote)), ("app-expose", .hotkey(.appExpose)),
            ("spotlight", .hotkey(.spotlight)), ("app-previous", .appWalk(.previous)), ("app-next", .appWalk(.next)),
            ("close-window", .window(.close)), ("minimize-window", .window(.minimize)), ("fullscreen-toggle", .window(.fullscreen)),
            ("stage-manager-toggle", .stageManagerToggle),
        ]
        let t = parseBindingActions(table(2, names.enumerated().map { ($0.offset + 1, $0.element.0) }))
        expect(t?.actions.count == names.count, "all A9 types in one table")
        for (i, n) in names.enumerated() { expect(t?.actions[UInt8(i + 1)] == n.1, n.0) }
        // Extra fields are ignored, as for the other field-less types.
        expect(BindingAction(["Type": "dock-toggle", "Usage": 4]) == .hotkey(.dockToggle), "extra fields")
        expect(Set(agentVocabulary).count == agentVocabulary.count, "vocabulary has no repeats")
        for name in agentVocabulary {
            guard let a = BindingAction(["Type": name, "Usage": 4, "BundleId": "com.apple.TextEdit", "Path": "/bin/echo"]) else { expect(false, name); continue }
            if case .other = a { expect(false, "\(name) is in the vocabulary but not performed") }
            if case .kernel = a { expect(false, "\(name) is a kernel output") }
        }
        expect(names.allSatisfy { agentVocabulary.contains($0.0) }, "A9 types in the vocabulary")
    }

    /// Field F2b: field-mark parses with no fields, is in the vocabulary, and its reply names the run.
    /// the Copilot key: the 0x587 message, the stored action in the gesture form, the
    /// pointer actions, the session gate and the reported vocabulary.
    static func copilotKey() {
        expect(copilotKeyMessage == 0xe3ff_8587, "iokit_vendor_specific_msg(0x587)")
        expect(CopilotPress(message: copilotKeyMessage, argument: 7)?.number == 7, "the press number")
        expect(CopilotPress(message: copilotKeyMessage, argument: 0) == nil, "press 0")
        expect(CopilotPress(message: touchBindingMessage, argument: 7) == nil, "the binding message is not a press")
        expect(CopilotPress(message: copilotKeyMessage, argument: 1 << 33) == nil, "beyond the 32-bit counter")
        // Every type a gesture's agent row performs is the key's too, with the same fields.
        for name in agentVocabulary {
            let entry: [String: Any] = ["Type": name, "Usage": 4, "Modifiers": ["command"], "BundleId": "com.apple.TextEdit", "Path": "/bin/echo"]
            expect(copilotAction(entry) == BindingAction(entry) && copilotAction(entry) != nil, "\(name) for the key as for a gesture")
        }
        expect(copilotAction(["Type": "mission-control"]) == .shell(.missionControl), "Mission Control")
        expect(copilotAction(["Type": "shortcut", "Usage": 0x2c, "Modifiers": ["command"]]) == .shortcut(usage: 0x2c, modifiers: .command),
               "a shortcut with modifiers")
        expect(copilotAction(["Type": "open-app", "BundleId": "com.apple.Safari"]) == .openApp("com.apple.Safari"), "an app")
        expect(copilotAction(["Type": "shortcut", "Usage": 0x14, "Modifiers": ["control", "command"]]) == nil, "no lock screen")
        expect(copilotAction(["Type": "dock"]) == .pointer(.dockEdge) && copilotAction(["Type": "stage-manager"]) == .pointer(.stripEdge),
               "the Dock and strip reveals are the agent's for the key")
        expect(copilotAction(["Type": "hot-corner", "Corner": "top-left"]) == .pointer(.corner("top-left")), "a hot corner")
        expect(copilotAction(["Type": "hot-corner", "Corner": "middle"]) == nil && copilotAction(["Type": "hot-corner"]) == nil, "a bad corner")
        expect(copilotAction(["Type": "none"]) == .kernel("none"), "none does nothing")
        expect(copilotAction(nil) == nil && copilotAction(["Usage": 4]) == nil, "nothing stored")
        expect(Set(reportedVocabulary).count == reportedVocabulary.count
               && ["copilot-key", "pen-top-button", "dock", "stage-manager", "hot-corner"].allSatisfy(reportedVocabulary.contains),
               "the action-source vocabulary aced reads")
        // Where the pointer goes on a 1440x960 main display.
        let b = CGRect(x: 0, y: 0, width: 1440, height: 960)
        expect(pointerPoint(.dockEdge, bounds: b, dock: "bottom", strip: nil) == CGPoint(x: 720, y: 959), "the Dock at the bottom")
        expect(pointerPoint(.dockEdge, bounds: b, dock: "left", strip: "right") == CGPoint(x: 0, y: 480), "the Dock on the left")
        expect(pointerPoint(.stripEdge, bounds: b, dock: "left", strip: "right") == CGPoint(x: 1439, y: 480), "the strip on the right")
        expect(pointerPoint(.stripEdge, bounds: b, dock: "bottom", strip: nil) == nil, "no strip with Stage Manager off")
        expect(pointerPoint(.corner("bottom-right"), bounds: b, dock: "bottom", strip: nil) == CGPoint(x: 1439, y: 959), "a corner")
        // A second press while the pointer stays sends it back; after a move it goes again.
        var back = PointerReturn()
        let edge = CGPoint(x: 720, y: 959), start = CGPoint(x: 100, y: 100)
        expect(back.destination(for: edge, current: start) == edge, "first press: to the edge")
        expect(back.destination(for: edge, current: edge) == start, "second press: back")
        expect(back.destination(for: edge, current: start) == edge, "then to the edge again")
        expect(back.destination(for: edge, current: CGPoint(x: 400, y: 500)) == edge && back.origin == CGPoint(x: 400, y: 500),
               "moved away meanwhile: to the edge, from there")
        expect(refusedHotCorner(13) && refusedHotCorner(5) && refusedHotCorner(10) && !refusedHotCorner(2) && !refusedHotCorner(nil),
               "lock, screen saver and display sleep corners are not triggered")
        // Locked or at the login window (not on the console): counted, nothing runs.
        var stats = BindingStats()
        let press = CopilotPress(message: copilotKeyMessage, argument: 3)!
        expect(!copilotAllowed(press, session: .locked, stats: &stats) && stats.locked == 1, "locked")
        expect(!copilotAllowed(press, session: sessionState(nil), stats: &stats) && stats.locked == 2
               && stats.lastResult == "press 3 not performed: session not on console", "no console session (the login window)")
        expect(copilotAllowed(press, session: .active, stats: &stats) && stats.locked == 2, "the desktop")
        expect((markRequest(via: "hotkey")["arguments"] as? [String: String]) == ["via": "hotkey"], "a key's mark is via hotkey")
    }

    /// Ace S12: ace-panel parses with no fields, is in the vocabulary, and its notification says where the gesture started.
    static func acePanel() {
        let t = parseBindingActions(table(4, [(1, "ace-panel")]))
        expect(t?.actions[1] == .acePanel && BindingAction(["Type": "ace-panel", "Usage": 4]) == .acePanel, "ace-panel in a table, extra fields ignored")
        expect(agentVocabulary.contains("ace-panel") && copilotAction(["Type": "ace-panel"]) == .acePanel, "in the vocabulary, and the key's too")
        // An edge row (kind 1) of the right edge (where 4) that started 250/1000 along it.
        let word: UInt64 = 7 | 4 << 8 | 1 << 24 | 4 << 28 | 1 << 32 | 250 << 36 | 30 << 46 | 1 << 54
        let fire = BindingFire(message: touchBindingMessage, argument: word)
        expect(fire != nil && acePanelPayload(via: "gesture", fire: fire) == "via=gesture kind=1 where=4 start=250", "a gesture's place goes with it")
        expect(acePanelPayload(via: "hotkey", fire: nil) == "via=hotkey", "the Copilot key has no place")
        expect(acePanelNotification == "org.bigsurf.ace.panel", "the name the app observes")
    }

    static func fieldMark() {
        let t = parseBindingActions(table(3, [(1, "field-mark"), (2, "dock-toggle")]))
        expect(t?.actions[1] == .fieldMark && t?.actions[2] == .hotkey(.dockToggle), "field-mark in a table")
        expect(BindingAction(["Type": "field-mark", "Usage": 4]) == .fieldMark, "field-mark ignores extra fields")
        expect(agentVocabulary.contains("field-mark"), "field-mark in the vocabulary")
        expect(fieldMarkRequest["op"] as? String == "perform" && fieldMarkRequest["id"] as? String == "field.mark"
               && (fieldMarkRequest["arguments"] as? [String: String]) == ["via": "gesture"], "the request names via gesture")
        let ok = Data(#"{"result":{"run":"field-20010101-123456-abcdef","snap_ms":"212"}}"#.utf8)
        expect(fieldMarkReplyResult(ok, serverUid: 0) == (true, "run field-20010101-123456-abcdef snap_ms 212"), "taken")
        expect(fieldMarkReplyResult(Data(#"{"result":{"run":"field-x","coalesced":"1"}}"#.utf8), serverUid: 0).ok, "coalesced")
        let refused = fieldMarkReplyResult(Data(#"{"error":{"code":"unavailable","message":"not installed"}}"#.utf8), serverUid: 0)
        expect(!refused.ok && refused.detail == "refused: unavailable not installed", "refused")
        expect(!fieldMarkReplyResult(ok, serverUid: 501).ok, "a service not run by root")
        expect(!fieldMarkReplyResult(Data("{}".utf8), serverUid: 0).ok, "a reply without a run")
    }

    /// The A9 hotkeys in each AppleSymbolicHotKeys form, with the defaults of
    /// KeyboardSettings.appex DefaultShortcutsTable.xml (key, modifier).
    static func a9Hotkeys() {
        let defaults: [(SymbolicHotkey, Int, UInt16, UInt64)] = [
            (.dockToggle, 52, 0x02, 0x180000), (.screenshot, 28, 0x14, 0x120000), (.screenshotArea, 30, 0x15, 0x120000),
            (.screenshotOptions, 184, 0x17, 0x120000), (.quickNote, 190, 0x0c, 0x800000), (.appExpose, 33, 0x7d, 0x840000),
            (.spotlight, 64, 0x31, 0x100000),
        ]
        for (h, id, key, flags) in defaults {
            let k = String(id)
            expect(h.rawValue == id, "\(h) id")
            expect(lookupHotkey(nil, h) == .key(key, flags: flags), "\(h): no table")
            expect(lookupHotkey(["15": ["enabled": true]], h) == .key(key, flags: flags), "\(h): no entry")
            expect(lookupHotkey([k: ["enabled": true]], h) == .key(key, flags: flags), "\(h): switch only")
            expect(lookupHotkey([k: ["enabled": false]], h) == .disabled, "\(h): off")
            expect(lookupHotkey([k: ["enabled": 0]], h) == .disabled, "\(h): off as a number")
            // This Mac's 28: Shift-Option-Q.
            let user: [String: Any] = [k: ["enabled": true, "value": ["parameters": [113, 12, 655360], "type": "standard"]]]
            expect(lookupHotkey(user, h) == .key(12, flags: 655360), "\(h): the user's key")
            let none: [String: Any] = [k: ["enabled": true, "value": ["parameters": [65535, 65535, 0], "type": "standard"]]]
            expect(lookupHotkey(none, h) == .disabled, "\(h): no key")
            expect(!forbiddenShortcut(key: key, flags: flags), "\(h): default is not a lock key")
        }
        // 222 has no default key: only the user's key posts.
        expect(lookupHotkey(nil, .stageManager) == .disabled && lookupHotkey(["222": ["enabled": true]], .stageManager) == .disabled, "222 default")
        let sm: [String: Any] = ["222": ["enabled": true, "value": ["parameters": [115, 1, 0x180000], "type": "standard"]]]
        expect(lookupHotkey(sm, .stageManager) == .key(1, flags: 0x180000), "222 the user's key")
        // A user's lock key on a hotkey is refused at post time.
        let lock: [String: Any] = ["52": ["enabled": true, "value": ["parameters": [113, 12, 0x140000], "type": "standard"]]]
        if case .key(let k, let f) = lookupHotkey(lock, .dockToggle) { expect(forbiddenShortcut(key: k, flags: f), "Control-Command-Q refused") }
        else { expect(false, "lock key lookup") }
    }

    /// app-previous / app-next walk the history frozen at the first fire.
    static func a9AppWalk() {
        var w = AppWalk(); let s: UInt64 = 1_000_000_000
        let order: [Int32] = [10, 20, 30, 40]   // 10 frontmost
        expect(w.step(.previous, order: order, frontmost: 10, now: 1 * s, alive: { _ in true }) == 20, "previous: the app before")
        // Activating 20 reorders the history; the walk does not follow it.
        expect(w.step(.previous, order: [20, 10, 30, 40], frontmost: 20, now: 2 * s, alive: { _ in true }) == 30, "within 2 s: further")
        expect(w.step(.next, order: [30, 20, 10, 40], frontmost: 30, now: 3 * s, alive: { _ in true }) == 20, "next: back")
        expect(w.step(.next, order: [20, 30, 10, 40], frontmost: 20, now: 4 * s, alive: { _ in true }) == 10, "next: to the start")
        expect(w.step(.next, order: [10, 20, 30, 40], frontmost: 10, now: 5 * s, alive: { _ in true }) == nil, "nothing newer")
        // After 2 s a new walk starts from the frontmost app.
        expect(w.step(.previous, order: [10, 20, 30, 40], frontmost: 10, now: 5 * s, alive: { _ in true }) == 20, "")
        expect(w.step(.previous, order: [20, 10, 30, 40], frontmost: 20, now: 7 * s + 1, alive: { _ in true }) == 10, "a fresh walk after 2 s")
        // A gone app is skipped; the end of the list stops.
        var g = AppWalk()
        expect(g.step(.previous, order: order, frontmost: 10, now: s, alive: { $0 != 20 }) == 30, "skips a gone app")
        expect(g.step(.previous, order: [30, 10, 20, 40], frontmost: 30, now: s + 1, alive: { _ in true }) == 40, "")
        expect(g.step(.previous, order: [40, 30, 10, 20], frontmost: 40, now: s + 2, alive: { _ in true }) == nil, "the oldest app ends it")
        // The user switched apps by hand mid-walk: a new walk from there.
        expect(g.step(.previous, order: [20, 40, 30, 10], frontmost: 20, now: s + 3, alive: { _ in true }) == 40, "frontmost changed")
        var n = AppWalk()
        expect(n.step(.previous, order: [], frontmost: 10, now: s, alive: { _ in true }) == nil, "no other app")
        expect(n.step(.previous, order: [20], frontmost: nil, now: s, alive: { _ in true }) == 20, "no frontmost app")
    }

    /// A locked session (a CGSessionCopyCurrentDictionary double) performs nothing.
    static func a9LockedSession() {
        let locked: [String: Any] = ["CGSSessionScreenIsLocked": true, "kCGSSessionOnConsoleKey": true, "kCGSessionLoginDoneKey": true]
        let open: [String: Any] = ["kCGSSessionOnConsoleKey": true, "kCGSessionLoginDoneKey": true]
        let away: [String: Any] = ["kCGSSessionOnConsoleKey": false]
        expect(sessionState(locked) == .locked && sessionState(open) == .active && sessionState(away) == .notOnConsole, "states")
        expect(sessionState(["CGSSessionScreenIsLocked": 1]) == .locked && sessionState(nil) == .notOnConsole, "number form, no session")
        var stats = BindingStats(); var ran = 0
        for (row, session) in [(UInt8(1), sessionState(locked)), (2, sessionState(away)), (3, sessionState(open))] {
            if bindingAllowed(row, session: session, stats: &stats) { ran += 1; stats.record(row: row, ok: true, result: "done") }
        }
        expect(ran == 1 && stats.locked == 2 && stats.performed == 1 && stats.failed == 0, "only the open session performs")
        var s2 = BindingStats()
        expect(!bindingAllowed(4, session: .locked, stats: &s2) && s2.lastRow == 4 && !s2.lastOk && s2.lastResult == "not performed: session locked", "result")
    }

    /// Touch A10: the layout from com.apple.dock and com.apple.WindowManager values.
    static func a10LayoutFromPreferences() {
        let v = ["spotlight", "dock-toggle"]
        let none = SystemLayoutReport(dock: nil, windowManager: nil, vocabulary: v)
        expect(none.dock == "bottom" && !none.dockAutohide && !none.stageManager && !none.stripAutoHide && none.hotCorners.isEmpty, "absent: macOS defaults")
        expect(none.stripEdge == nil && none.vocabulary == ["dock-toggle", "spotlight"], "no strip; vocabulary sorted")
        // This Mac: orientation left, no autohide, GloballyEnabled 0, AutoHide 0.
        let here = SystemLayoutReport(dock: ["orientation": "left"], windowManager: ["GloballyEnabled": 0, "AutoHide": 0], vocabulary: v)
        expect(here.dock == "left" && !here.dockAutohide && !here.stageManager && here.stripEdge == nil, "this Mac")
        // Dock left and shown, Stage Manager on: the strip on the right.
        let owner = SystemLayoutReport(dock: ["orientation": "left"], windowManager: ["GloballyEnabled": true], vocabulary: v)
        expect(owner.stageManager && owner.stripEdge == "right", "strip right of a left Dock")
        for (o, strip) in [("bottom", "left"), ("right", "left"), ("left", "right")] {
            let l = SystemLayoutReport(dock: ["orientation": o, "autohide": 1], windowManager: ["GloballyEnabled": 1, "AutoHide": true], vocabulary: v)
            expect(l.dock == o && l.dockAutohide && l.stripAutoHide && l.stripEdge == strip, "orientation \(o)")
        }
        expect(SystemLayoutReport(dock: ["orientation": "top"], windowManager: nil, vocabulary: v).dock == "bottom", "not a Dock edge: bottom")
        let corners = SystemLayoutReport(dock: ["wvous-br-corner": 14, "wvous-tl-corner": 0, "wvous-tr-corner": 120, "wvous-bl-modifier": 0],
                                         windowManager: nil, vocabulary: v)
        expect(corners.hotCorners == ["bottom-right": 14, "top-left": 0], "hot corners in range only")
        let w = here.wire
        expect(w["dock"] as? String == "left" && w["stageManager"] as? Bool == false && (w["vocabulary"] as? [String])?.count == 2, "wire")
        // The request decodes as aced's SystemLayout JSON (Wire.swift): the six keys, nothing else.
        let request: [String: Any] = ["version": 1, "op": "layout", "layout": owner.wire]
        if let data = try? JSONSerialization.data(withJSONObject: request, options: [.sortedKeys]),
           let back = try? JSONSerialization.jsonObject(with: data) as? [String: Any], let l = back["layout"] as? [String: Any] {
            expect(Set(l.keys) == ["dock", "dockAutohide", "stageManager", "stripAutoHide", "hotCorners", "vocabulary"], "layout keys")
            expect(l["stageManager"] as? Bool == true && back["op"] as? String == "layout" && back["version"] as? Int == 1, "op and version")
        } else { expect(false, "request encodes") }
    }

    /// One report per change; one retry after a failed send.
    static func a10ReportOnChange() {
        let v = ["dock-toggle"]
        let left = SystemLayoutReport(dock: ["orientation": "left"], windowManager: nil, vocabulary: v)
        let bottom = SystemLayoutReport(dock: nil, windowManager: nil, vocabulary: v)
        var r = LayoutReporter()
        expect(r.observe(left) == left, "first reading is sent")
        expect(r.observe(left) == nil, "the one in flight is not sent again")
        expect(r.finished(left, ok: true) == nil && r.acknowledged == 1 && r.reported == left, "taken")
        expect(r.observe(left) == nil, "unchanged: nothing")
        // A Dock toggle flips autohide: a change, reported.
        let hidden = SystemLayoutReport(dock: ["orientation": "left", "autohide": true], windowManager: nil, vocabulary: v)
        expect(r.observe(hidden) == hidden, "autohide change sent")
        expect(r.finished(hidden, ok: false) == hidden, "failed: one retry")
        expect(r.finished(hidden, ok: false) == nil && r.failed == 1 && r.inFlight == nil && r.reported == left, "failed twice: given up")
        expect(r.observe(hidden) == hidden, "the next reading tries again")
        expect(r.finished(hidden, ok: false) == hidden && r.finished(hidden, ok: true) == nil && r.reported == hidden && r.acknowledged == 2, "retry taken")
        // A newer reading while one is in flight: the older one's failure is not retried.
        expect(r.observe(bottom) == bottom, "")
        expect(r.observe(left) == left, "newer reading sent")
        expect(r.finished(bottom, ok: false) == nil && r.inFlight == left, "stale failure dropped")
        expect(r.finished(left, ok: true) == nil && r.reported == left && r.acknowledged == 3, "newer taken")
    }

    static func a10Reply() {
        expect(layoutReplyResult("{}".data(using: .utf8), serverUid: 0).ok, "{} is taken")
        let denied = layoutReplyResult(#"{"error":{"code":"denied","message":"not the console user"}}"#.data(using: .utf8), serverUid: 0)
        expect(!denied.ok && denied.detail == "refused: denied not the console user", "refusal")
        expect(!layoutReplyResult("{}".data(using: .utf8), serverUid: 501).ok, "not run by root")
        expect(!layoutReplyResult(nil, serverUid: 0).ok && !layoutReplyResult("[".data(using: .utf8), serverUid: 0).ok, "malformed")
    }

    /// NX_SYSDEFINED aux control buttons: key type << 16 | state << 8.
    static func auxKeyEncoding() {
        expect(auxKeyEvent(.volumeUp, down: true) == (flags: 0xa00, data1: 0x00a00), "volume up down")
        expect(auxKeyEvent(.volumeDown, down: false) == (flags: 0xb00, data1: 0x10b00), "volume down up")
        expect(auxKeyEvent(.brightnessUp, down: true).data1 == 0x20a00 && auxKeyEvent(.brightnessDown, down: true).data1 == 0x30a00, "brightness")
        expect(auxKeyEvent(.mute, down: false) == (flags: 0xb00, data1: 0x70b00), "mute up")
    }

    static func scriptOwnership() {
        expect(scriptAllowed(regular: true, owner: 501, mode: 0o100755, user: 501), "the user's")
        expect(scriptAllowed(regular: true, owner: 0, mode: 0o100700, user: 501), "root's")
        expect(!scriptAllowed(regular: true, owner: 502, mode: 0o100755, user: 501), "another user's")
        expect(!scriptAllowed(regular: true, owner: 501, mode: 0o100775, user: 501), "group-writable")
        expect(!scriptAllowed(regular: true, owner: 0, mode: 0o100757, user: 501), "world-writable")
        expect(!scriptAllowed(regular: false, owner: 501, mode: 0o120755, user: 501), "a link or directory")
    }

    static func performRowAndStats() {
        var cache = BindingCache(); var reloads = 0
        let stored: Any? = ["Generation": 4, "Actions": [["Id": 2, "Type": "mute"]]]
        let read = { () -> Any? in reloads += 1; return stored }
        expect(cache.lookup(2, reload: read) == .perform(.aux(.mute)) && cache.generation == 4, "the stored row")
        expect(cache.lookup(3, reload: read) == .unbound && reloads == 2, "reloaded each time; no such row")
        var stats = BindingStats()
        stats.record(row: 2, ok: true, result: "posted")
        stats.record(row: 3, ok: false, result: "no action")
        expect(stats.performed == 1 && stats.failed == 1 && stats.lastRow == 3 && !stats.lastOk && stats.lastResult == "no action", "stats")
    }

    /// The TouchBindingActions dictionary aced writes (Ace S3a GestureBindings.compile,
    /// userspace/BigSurfAce/tests/daemon/GestureBindingsTests.swift thirdsExample and the
    /// open-app sample), round-tripped through a property list as CFPreferences hands it over.
    static func acedTable() {
        let written: [String: Any] = ["Generation": 3, "Actions": [
            ["Id": 1, "Type": "launcher"], ["Id": 3, "Type": "control-center"],
            ["Id": 4, "Type": "shortcut", "Usage": 0x2C, "Modifiers": ["command"]],
            ["Id": 5, "Type": "open-app", "BundleId": "com.apple.TextEdit"],
            ["Id": 6, "Type": "shortcut", "Usage": 0x14, "Modifiers": ["command"]],
            ["Id": 7, "Type": "notification-center"], ["Id": 8, "Type": "script", "Path": "/tmp/test-user/bin/hello.sh"],
            ["Id": 9, "Type": "space-left"], ["Id": 10, "Type": "keyboard-toggle"], ["Id": 11, "Type": "volume-up"],
        ] as [[String: Any]]]
        guard let data = try? PropertyListSerialization.data(fromPropertyList: written, format: .binary, options: 0),
              let read = try? PropertyListSerialization.propertyList(from: data, format: nil) else { expect(false, "plist"); return }
        let t = parseBindingActions(read)
        expect(t?.generation == 3 && t?.actions.count == 10, "aced's table decodes whole")
        expect(t?.actions[1] == .shell(.launcher) && t?.actions[3] == .shell(.controlCenter), "shell types")
        expect(t?.actions[4] == .shortcut(usage: 0x2C, modifiers: .command), "Command-Space from Usage and Modifiers")
        expect(t?.actions[5] == .openApp("com.apple.TextEdit"), "open-app from BundleId")
        expect(t?.actions[6] == .shortcut(usage: 0x14, modifiers: .command), "Command-Q alone")
        expect(t?.actions[7] == .notificationCenter && t?.actions[8] == .script("/tmp/test-user/bin/hello.sh"), "notification center, script")
        expect(t?.actions[9] == .hotkey(.spaceLeft) && t?.actions[10] == .keyboardToggle && t?.actions[11] == .aux(.volumeUp), "the rest")
        // Every usage aced offers (GestureBindings.shortcutUsages) has a key here.
        var offered = Set(0x04...0x38).subtracting([0x32]).union(0x3a...0x45)
        offered.formUnion(0x49...0x52); offered.insert(0x65); offered.formUnion(0x68...0x6f)
        expect(offered.allSatisfy { keyCode(usage: UInt8($0)) != nil }, "aced's shortcut keys all post")
        expect((0...0xff).filter { keyCode(usage: UInt8($0)) != nil }.count == offered.count, "and no others")
    }
}
