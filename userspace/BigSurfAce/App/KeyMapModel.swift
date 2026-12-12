// SPDX-License-Identifier: BSD-3-Clause
// remapping starts from the physical key: the cover's keys as a picture, what
// each sends now (the cover driver's KeyMapping.lookup, KeyRemap.hpp: the owner's
// KeyRemap entry, else the Option/Command exchange and the function-row exchange;
// the Copilot key's entry, else KeyCopilotTarget), the keys that differ from the
// cover's own, and the settings a change writes. "Press a key" finds the key from
// what macOS received by running the mapping backwards. No SwiftUI here, so it is
// host-tested.
import Foundation

/// One HID usage: the identity a remapping names on either side.
public struct KeyRef: Hashable {
    public var page: UInt32, usage: UInt32
    public init(_ page: UInt32, _ usage: UInt32) { self.page = page; self.usage = usage }
    public var name: String { KeyNames.name(page, usage) }
}

/// A key cap of the cover's picture. A top-row key sends its printed action or its
/// F-key, whichever the cover's own Fn lock selects, so it has two usages.
public struct CoverKey: Hashable, Identifiable {
    public var id: String
    public var legend: String
    /// The usages the key sends, the printed action first.
    public var refs: [KeyRef]
    /// Width in key units.
    public var width: Double
}

public enum CoverKeyboard {
    static func k(_ legend: String, _ usage: UInt32, _ width: Double = 1, page: UInt32 = 0x07) -> CoverKey {
        CoverKey(id: String(format: "%x:%x", page, usage), legend: legend, refs: [KeyRef(page, usage)], width: width)
    }
    static func row(_ legends: String, _ usages: [UInt32]) -> [CoverKey] {
        zip(legends.split(separator: " ").map(String.init), usages).map { k($0, $1) }
    }

    /// The covers' US layout (Windows legends: Ctrl, Fn, Windows, Alt left of the space bar; the
    /// Copilot key right of the right Alt, KeyRemap.hpp). The top row is Esc, F1-F12 and Del;
    /// F1-F8 carry the printed actions the driver's kFunctionRow lists.
    public static let rows: [[CoverKey]] = {
        let top = [k("Esc", 0x29)] + (0..<12).map { i -> CoverKey in
            let fkey = KeyRef(0x07, 0x3A + UInt32(i))
            let action = KeyMap.functionRow.first { $0.fkey == fkey.usage }.map { KeyRef(0x0C, $0.action) }
            return CoverKey(id: "f\(i + 1)", legend: "F\(i + 1)", refs: (action.map { [$0] } ?? []) + [fkey], width: 1)
        } + [k("Del", 0x4C)]
        let digits = [k("`", 0x35)] + row("1 2 3 4 5 6 7 8 9 0 - =", Array(0x1E...0x27) + [0x2D, 0x2E]) + [k("⌫", 0x2A, 2)]
        let q = [k("Tab", 0x2B, 1.5)] + row("Q W E R T Y U I O P [ ]", [0x14, 0x1A, 0x08, 0x15, 0x17, 0x1C, 0x18, 0x0C, 0x12, 0x13, 0x2F, 0x30])
            + [k("\\", 0x31, 1.5)]
        let a = [k("Caps", 0x39, 1.75)] + row("A S D F G H J K L ; '", [0x04, 0x16, 0x07, 0x09, 0x0A, 0x0B, 0x0D, 0x0E, 0x0F, 0x33, 0x34])
            + [k("Enter", 0x28, 2.25)]
        let z = [k("Shift", 0xE1, 2.25)] + row("Z X C V B N M , . /", [0x1D, 0x1B, 0x06, 0x19, 0x05, 0x11, 0x10, 0x36, 0x37, 0x38])
            + [k("Shift", 0xE5, 2.75)]
        let bottom = [k("Ctrl", 0xE0, 1.25), k("Fn", 0x97, 1, page: 0x01), k("⊞", 0xE3, 1.25), k("Alt", 0xE2, 1.25), k("", 0x2C, 4.25),
                      k("Alt", 0xE6, 1.25), k("Copilot", 0x1CB, 1.25, page: 0x0C), k("←", 0x50), k("↑", 0x52, 0.75), k("↓", 0x51, 0.75),
                      k("→", 0x4F)]
        return [top, digits, q, a, z, bottom]
    }()

    public static let keys: [CoverKey] = rows.flatMap { $0 }
    public static let refs: [KeyRef] = keys.flatMap { $0.refs }
    public static func key(sending ref: KeyRef) -> CoverKey? { keys.first { $0.refs.contains(ref) } }
}

/// One setting write a change needs; a change may need several, in order.
public struct SettingWrite: Equatable {
    public var id: String, value: SettingValue
    public init(_ id: String, _ value: SettingValue) { self.id = id; self.value = value }
}

public struct KeyChange: Equatable, Identifiable {
    public var source: KeyRef
    public var from: String, to: String
    public var id: String { "\(source.page):\(source.usage)" }
}

public struct KeyMap: Equatable {
    public static let remapID = "keyboard.key-remap"
    public static let copilot = KeyRef(0x0C, 0x1CB)
    public static let fn = KeyRef(KeyNames.fn.page, KeyNames.fn.usage)
    public static let maxPairs = 32
    /// KeyRemap.hpp kFunctionRow: F1-F8 and the printed action of each.
    static let functionRow: [(fkey: UInt32, action: UInt32)] = [
        (0x3A, 0x70), (0x3B, 0x6F), (0x3C, 0xE2), (0x3D, 0xEA), (0x3E, 0xE9), (0x3F, 0xB6), (0x40, 0xCD), (0x41, 0xB5)]
    /// KeyRemap.hpp kCopilotTargets: the targets that are a key.
    static let copilotKeys: [String: KeyRef] = {
        var t = ["right-command": KeyRef(0x07, 0xE7), "right-option": KeyRef(0x07, 0xE6), "right-control": KeyRef(0x07, 0xE4),
                 "context-menu": KeyRef(0x07, 0x65)]
        for i in 0..<7 { t["f\(13 + i)"] = KeyRef(0x07, 0x68 + UInt32(i)) }
        return t
    }()

    public var pairs: [UsagePair] = []
    public var swap = false
    public var standardFunctionKeys = false
    public var copilotTarget = "as-sent"
    public var copilotAction = GestureAction("none")

    public init(pairs: [UsagePair] = [], swap: Bool = false, standardFunctionKeys: Bool = false, copilotTarget: String = "as-sent",
                copilotAction: GestureAction = GestureAction("none")) {
        self.pairs = pairs; self.swap = swap; self.standardFunctionKeys = standardFunctionKeys
        self.copilotTarget = copilotTarget; self.copilotAction = copilotAction
    }

    func pair(_ source: KeyRef) -> KeyRef? {
        pairs.first { $0.fromPage == source.page && $0.fromUsage == source.usage }.map { KeyRef($0.toPage, $0.toUsage) }
    }

    /// KeyRemap.hpp builtInRewrite.
    func builtIn(_ k: KeyRef) -> KeyRef {
        if swap && k.page == 0x07, let to = [0xE2: 0xE3, 0xE3: 0xE2, 0xE6: 0xE7, 0xE7: 0xE6][k.usage] { return KeyRef(0x07, UInt32(to)) }
        if standardFunctionKeys {
            for r in KeyMap.functionRow {
                if k == KeyRef(0x07, r.fkey) { return KeyRef(0x0C, r.action) }
                if k == KeyRef(0x0C, r.action) { return KeyRef(0x07, r.fkey) }
            }
        }
        return k
    }

    /// What macOS receives when the cover sends `k`; nil when nothing is a key press
    /// (the Copilot key as sent, as nothing, as an Ace action or as Fn; the cover's own Fn).
    public func sends(_ k: KeyRef) -> KeyRef? {
        if let to = pair(k) { return to }
        if k == KeyMap.copilot { return KeyMap.copilotKeys[copilotTarget] }
        if k == KeyMap.fn { return nil }
        return builtIn(k)
    }

    /// The cover keys that make macOS receive `seen` now.
    public func sources(sending seen: KeyRef) -> [KeyRef] { CoverKeyboard.refs.filter { sends($0) == seen } }

    /// What the Copilot key does, in words.
    public func copilotSummary(_ actionTitle: (GestureAction) -> String = ActionCatalogue.summary) -> String {
        if let to = pair(KeyMap.copilot) { return to.name }
        switch copilotTarget {
        case "as-sent": return "As the cover sends it (macOS ignores it)"
        case "none": return "Nothing"
        case CopilotKey.actionTarget: return actionTitle(copilotAction)
        case "fn": return "Fn (Globe)"
        default: return KeyMap.copilotKeys[copilotTarget]?.name ?? copilotTarget
        }
    }

    /// What `k` does now when that is not its own key; nil when it is as the cover sends it.
    public func change(_ k: KeyRef) -> KeyChange? {
        if let to = pair(k) { return KeyChange(source: k, from: k.name, to: to.name) }
        if k == KeyMap.copilot && copilotTarget != "as-sent" { return KeyChange(source: k, from: k.name, to: copilotSummary()) }
        return nil
    }

    /// Every key the owner changed: the remappings in table order, then the Copilot key's choice.
    public var changes: [KeyChange] {
        let fromPairs = pairs.compactMap { change(KeyRef($0.fromPage, $0.fromUsage)) }
        let copilot = pair(KeyMap.copilot) == nil ? change(KeyMap.copilot) : nil
        return fromPairs + (copilot.map { [$0] } ?? [])
    }

    /// Keys of the cover whose own usage nothing sends any more because the owner remapped them away.
    public var lost: [KeyRef] {
        pairs.map { KeyRef($0.fromPage, $0.fromUsage) }.filter { k in
            k != KeyMap.copilot && k != KeyMap.fn && sources(sending: builtIn(k)).isEmpty
        }
    }

    /// The remapping that would complete a swap for a lost key: the key it now sends, sending it.
    public func swapPartner(of lostKey: KeyRef) -> KeyRef? {
        guard let to = pair(lostKey), pair(to) == nil, CoverKeyboard.refs.contains(to) else { return nil }
        return to
    }

    // MARK: changes, as the settings they write

    func table(_ list: [UsagePair]) -> Result<[SettingWrite], WireError> {
        if list.count > KeyMap.maxPairs {
            return .failure(WireError(.invalidValue, "\(KeyMap.maxPairs) keys are remapped already; remove one first."))
        }
        if let p = list.lazy.compactMap({ $0.problem }).first { return .failure(WireError(.invalidValue, p)) }
        return .success(list == pairs ? [] : [SettingWrite(KeyMap.remapID, .usageMap(list))])
    }

    /// `source` sends `target`; its own key removes the remapping.
    public func assign(_ source: KeyRef, to target: KeyRef) -> Result<[SettingWrite], WireError> {
        var list = pairs.filter { !($0.fromPage == source.page && $0.fromUsage == source.usage) }
        if target != source {
            list.append(UsagePair(fromPage: source.page, fromUsage: source.usage, toPage: target.page, toUsage: target.usage))
        }
        return table(list)
    }

    /// `source` is as the cover sends it again; the Copilot key also drops its choice.
    public func reset(_ source: KeyRef) -> [SettingWrite] {
        var writes = (try? assign(source, to: source).get()) ?? []
        if source == KeyMap.copilot && copilotTarget != "as-sent" { writes.append(SettingWrite(CopilotKey.settingID, .choice("as-sent"))) }
        return writes
    }

    /// The Copilot key takes one of KeyCopilotTarget's choices. A remapping of the key would win
    /// over it, so it goes first; an action is stored before the key is switched to it.
    public func setCopilot(_ target: String, action: GestureAction? = nil) -> [SettingWrite] {
        var writes = (try? assign(KeyMap.copilot, to: KeyMap.copilot).get()) ?? []
        if target == CopilotKey.actionTarget, let action, action != copilotAction {
            writes.append(SettingWrite(CopilotKey.actionSettingID, .action(action)))
        }
        if target != copilotTarget { writes.append(SettingWrite(CopilotKey.settingID, .choice(target))) }
        return writes
    }
}

/// "Press a key": Ace's window receives the key as macOS sees it, after the cover
/// driver's rewrites; the mapping run backwards names the cover key or keys that send it.
public struct KeyCapture: Equatable {
    public enum State: Equatable {
        case idle, listening
        /// One key: it is selected. Several: the owner picks, since two keys send the same thing now.
        case found([KeyRef])
        case unknown(String)
    }
    public private(set) var state: State = .idle
    public init() {}

    public mutating func start() { state = .listening }
    public mutating func cancel() { state = .idle }

    public mutating func keyDown(keyCode: UInt16, map: KeyMap) {
        guard state == .listening else { return }
        guard let k = KeyCodes.usage(keyCode: keyCode) else {
            state = .unknown("macOS sent key code \(keyCode), which is no key of the cover. Click the key on the picture instead."); return
        }
        seen(k, map: map)
    }

    public mutating func mediaKey(_ type: Int, map: KeyMap) {
        guard state == .listening, let k = KeyCodes.usage(mediaKey: type) else { return }
        seen(k, map: map)
    }

    mutating func seen(_ k: KeyRef, map: KeyMap) {
        let sources = map.sources(sending: k)
        state = sources.isEmpty
            ? .unknown("No key of the cover sends \(k.name) now. Click the key on the picture instead.") : .found(sources)
    }
}

/// macOS virtual key codes and media key types for the HID usages Ace names
/// (the touch agent's keyCode table, BindingPolicy.swift, plus Caps Lock and the modifiers).
public enum KeyCodes {
    static let table: [UInt32: UInt16] = {
        var t: [UInt32: UInt16] = [:]
        let letters: [UInt16] = [0x00, 0x0b, 0x08, 0x02, 0x0e, 0x03, 0x05, 0x04, 0x22, 0x26, 0x28, 0x25, 0x2e,
                                 0x2d, 0x1f, 0x23, 0x0c, 0x0f, 0x01, 0x11, 0x20, 0x09, 0x0d, 0x07, 0x10, 0x06]
        for (i, c) in letters.enumerated() { t[0x04 + UInt32(i)] = c }
        for (i, c) in ([0x12, 0x13, 0x14, 0x15, 0x17, 0x16, 0x1a, 0x1c, 0x19, 0x1d] as [UInt16]).enumerated() { t[0x1e + UInt32(i)] = c }
        for (i, c) in ([0x7a, 0x78, 0x63, 0x76, 0x60, 0x61, 0x62, 0x64, 0x65, 0x6d, 0x67, 0x6f] as [UInt16]).enumerated() { t[0x3a + UInt32(i)] = c }
        for (i, c) in ([0x69, 0x6b, 0x71, 0x6a, 0x40, 0x4f, 0x50, 0x5a] as [UInt16]).enumerated() { t[0x68 + UInt32(i)] = c }
        let named: [UInt32: UInt16] = [
            0x28: 0x24, 0x29: 0x35, 0x2a: 0x33, 0x2b: 0x30, 0x2c: 0x31, 0x2d: 0x1b, 0x2e: 0x18, 0x2f: 0x21,
            0x30: 0x1e, 0x31: 0x2a, 0x33: 0x29, 0x34: 0x27, 0x35: 0x32, 0x36: 0x2b, 0x37: 0x2f, 0x38: 0x2c,
            0x49: 0x72, 0x4a: 0x73, 0x4b: 0x74, 0x4c: 0x75, 0x4d: 0x77, 0x4e: 0x79,
            0x4f: 0x7c, 0x50: 0x7b, 0x51: 0x7d, 0x52: 0x7e, 0x65: 0x6e,
            0x39: 0x39, 0xe0: 0x3b, 0xe1: 0x38, 0xe2: 0x3a, 0xe3: 0x37, 0xe4: 0x3e, 0xe5: 0x3c, 0xe6: 0x3d, 0xe7: 0x36,
        ]
        return t.merging(named) { a, _ in a }
    }()
    static let reverse: [UInt16: UInt32] = Dictionary(uniqueKeysWithValues: table.map { ($0.value, $0.key) })
    /// NX_KEYTYPE_* (IOKit ev_keymap.h) to consumer usages: sound up, down, brightness up, down,
    /// mute, play, next, previous, fast (the next-track key) and rewind.
    static let media: [Int: UInt32] = [0: 0xE9, 1: 0xEA, 2: 0x6F, 3: 0x70, 7: 0xE2, 16: 0xCD, 17: 0xB5, 18: 0xB6, 19: 0xB5, 20: 0xB6]

    public static func keyCode(usage: UInt32) -> UInt16? { table[usage] }
    public static func usage(keyCode: UInt16) -> KeyRef? { reverse[keyCode].map { KeyRef(0x07, $0) } }
    public static func usage(mediaKey: Int) -> KeyRef? { media[mediaKey].map { KeyRef(0x0C, $0) } }
}

/// The keys a remapping can send, grouped for the key picker, filtered by a search.
public enum KeyGroups {
    static func title(_ k: NamedKey) -> String {
        if k.page == 0x0C { return "Media and brightness" }
        switch k.usage {
        case 0x04...0x1D: return "Letters"
        case 0x1E...0x27: return "Digits"
        case 0x3A...0x45, 0x68...0x73: return "Function keys"
        case 0xE0...0xE7, 0x39: return "Modifiers"
        case 0x46...0x52, 0x65: return "Navigation"
        default: return "Editing and punctuation"
        }
    }
    static let order = ["Modifiers", "Editing and punctuation", "Navigation", "Function keys", "Media and brightness", "Letters", "Digits"]

    public static func groups(matching query: String = "") -> [(title: String, keys: [NamedKey])] {
        let q = query.trimmingCharacters(in: .whitespaces).lowercased()
        let keys = KeyNames.keys.filter { q.isEmpty || $0.name.lowercased().contains(q) }
        return order.compactMap { t in
            let list = keys.filter { title($0) == t }
            return list.isEmpty ? nil : (t, list)
        }
    }
}

extension AppModel {
    /// The cover's key mapping as aced reports it.
    public var keyMap: KeyMap {
        var map = KeyMap()
        if let s = state(KeyMap.remapID) { map.pairs = remapPairs(s) }
        if let s = state("keyboard.swap-option-command") { map.swap = bool(s) }
        if let s = state("keyboard.function-keys") { map.standardFunctionKeys = choiceID(s) == "standard" }
        if let s = state(CopilotKey.settingID), !choiceID(s).isEmpty { map.copilotTarget = choiceID(s) }
        if let s = state(CopilotKey.actionSettingID) { map.copilotAction = action(s) }
        return map
    }

    /// Sends the writes in order and stops at the first aced refuses.
    public func apply(_ writes: [SettingWrite], completion: ((WireError?) -> Void)? = nil) {
        guard let first = writes.first else { completion?(nil); return }
        set(first.id, first.value) { [weak self] error in
            if let error { completion?(error); return }
            self?.apply(Array(writes.dropFirst()), completion: completion)
        }
    }

    /// Whether Fn can be a remapping's source: only on a cover that has sent it.
    public func selectable(_ key: CoverKey) -> Bool { !key.refs.contains(KeyMap.fn) || fnKeyReported }
}
