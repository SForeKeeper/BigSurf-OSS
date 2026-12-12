// SPDX-License-Identifier: BSD-3-Clause
// Field F2b: the mark-a-problem shortcut. The setting `field.mark-hotkey`
// holds a chord as text, modifiers then the key joined by '-' ("control-option-
// command-m"), or "off". The app registers it with Carbon RegisterEventHotKey,
// which needs no Accessibility or Input Monitoring grant; the numbers here are
// Carbon's (HIToolbox Events.h cmdKey/shiftKey/optionKey/controlKey and kVK_*),
// written out so the daemon and the tests do not link Carbon.
import Foundation

public struct FieldHotKey: Equatable {
    public static let settingID = "field.mark-hotkey"
    public static let off = "off"
    public static let defaultChord = "control-option-command-m"
    public static let choices: [Choice] = [
        Choice(defaultChord, "Control-Option-Command-M"),
        Choice("control-option-command-period", "Control-Option-Command-."),
        Choice("control-shift-command-m", "Control-Shift-Command-M"),
        Choice("control-option-command-f12", "Control-Option-Command-F12"),
        Choice(off, "Off"),
    ]
    /// The preference the daemon writes for the app (AgentPreferences, any user), read when aced is unreachable.
    public static let preferenceDomain = "org.bigsurf.ace-app"
    public static let preferenceKey = "FieldMarkHotkey"
    public static let notification = "org.bigsurf.ace-app.settings"

    /// Carbon modifier masks.
    public static let command: UInt32 = 0x100, shift: UInt32 = 0x200, option: UInt32 = 0x800, control: UInt32 = 0x1000
    static let modifierNames: [(String, UInt32)] = [("control", control), ("option", option), ("shift", shift),
                                                    ("command", command)]
    /// Key names to kVK_* codes: letters, digits, period, comma, slash, F1-F12.
    static let keys: [String: UInt32] = {
        var k: [String: UInt32] = [:]
        let letters: [(Character, UInt32)] = [("a", 0x00), ("s", 0x01), ("d", 0x02), ("f", 0x03), ("h", 0x04), ("g", 0x05),
            ("z", 0x06), ("x", 0x07), ("c", 0x08), ("v", 0x09), ("b", 0x0B), ("q", 0x0C), ("w", 0x0D), ("e", 0x0E),
            ("r", 0x0F), ("y", 0x10), ("t", 0x11), ("o", 0x1F), ("u", 0x20), ("i", 0x22), ("p", 0x23), ("l", 0x25),
            ("j", 0x26), ("k", 0x28), ("n", 0x2D), ("m", 0x2E)]
        for (c, v) in letters { k[String(c)] = v }
        let digits: [UInt32] = [0x1D, 0x12, 0x13, 0x14, 0x15, 0x17, 0x16, 0x1A, 0x1C, 0x19]
        for (i, v) in digits.enumerated() { k[String(i)] = v }
        k["period"] = 0x2F; k["comma"] = 0x2B; k["slash"] = 0x2C
        let f: [UInt32] = [0x7A, 0x78, 0x63, 0x76, 0x60, 0x61, 0x62, 0x64, 0x65, 0x6D, 0x67, 0x6F]
        for (i, v) in f.enumerated() { k["f\(i + 1)"] = v }
        return k
    }()
    /// Chords macOS or BigSurf already use: Lock Screen (the power key's lock-screen is Ctrl+Cmd+Q) and full screen.
    static let reserved: Set<String> = ["control-command-q", "control-command-f"]

    public let modifiers: UInt32
    public let keyCode: UInt32
    public let text: String

    /// The chord `text` names, or the reason it is not one. "off" parses to nil with no problem.
    public static func parse(_ text: String) -> (key: FieldHotKey?, problem: String?) {
        let t = text.lowercased()
        if t == off { return (nil, nil) }
        var parts = t.split(separator: "-", omittingEmptySubsequences: false).map(String.init)
        guard parts.count >= 2, let keyName = parts.popLast(), !keyName.isEmpty else { return (nil, "not a chord: " + text) }
        guard let code = keys[keyName] else { return (nil, "not a key a shortcut may use: " + keyName) }
        var mask: UInt32 = 0
        for p in parts {
            guard let m = modifierNames.first(where: { $0.0 == p })?.1 else { return (nil, "not a modifier: " + p) }
            if mask & m != 0 { return (nil, "a modifier is named twice: " + p) }
            mask |= m
        }
        // Canonical order: a chord has one spelling, so `reserved` and the choices compare as text.
        let canonical = (modifierNames.filter { mask & $0.1 != 0 }.map { $0.0 } + [keyName]).joined(separator: "-")
        if canonical != t { return (nil, "modifiers out of order (control, option, shift, command): " + text) }
        let strong = [control, option, command].filter { mask & $0 != 0 }.count
        if strong < 2 || mask & (control | command) == 0 {
            return (nil, "a shortcut needs two of Control, Option and Command, one of them Control or Command: " + text)
        }
        if reserved.contains(canonical) { return (nil, "macOS already uses " + text) }
        return (FieldHotKey(modifiers: mask, keyCode: code, text: canonical), nil)
    }

    /// The chord the app registers: the setting's value, else the preference the daemon wrote, else the default.
    /// An unparsable value registers nothing.
    public static func effective(setting: String?, preference: String?) -> FieldHotKey? {
        parse(setting ?? preference ?? defaultChord).key
    }
}
