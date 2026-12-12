// SPDX-License-Identifier: BSD-3-Clause
// the action picker's content: the gesture vocabulary (GestureBindings.actionTypes)
// in categories with a search, the shortcut recorder that replaces the modifier
// checkboxes and the key menu, and the gestures grouped by where they start with one
// line per gesture. No SwiftUI here, so it is host-tested.
import Foundation

public struct ActionCategory: Equatable, Identifiable {
    public var id: String, title: String, types: [String]
}

public struct ActionEntry: Equatable, Identifiable {
    public var type: String, title: String
    /// Why the action cannot be chosen now; nil when it can.
    public var unsupported: String?
    public var id: String { type }
}

public enum ActionCatalogue {
    public static let categories: [ActionCategory] = [
        ActionCategory(id: "windows", title: "Windows and Spaces",
                       types: ["mission-control", "app-expose", "show-desktop", "space-left", "space-right", "close-window",
                               "minimize-window", "fullscreen-toggle"]),
        ActionCategory(id: "apps", title: "Apps",
                       types: ["launcher", "app-switch", "app-previous", "app-next", "spotlight", "open-app"]),
        ActionCategory(id: "dock", title: "Dock and Stage Manager",
                       types: ["dock", "dock-toggle", "stage-manager", "stage-manager-toggle", "hot-corner"]),
        ActionCategory(id: "system", title: "System",
                       types: ["control-center", "notification-center", "screenshot", "screenshot-area", "screenshot-options",
                               "quick-note", "keyboard-toggle"]),
        ActionCategory(id: "media", title: "Brightness and Sound",
                       types: ["brightness-up", "brightness-down", "volume-up", "volume-down", "mute"]),
        ActionCategory(id: "custom", title: "Your Own", types: ["shortcut", "script"]),
        ActionCategory(id: "bigsurf", title: "BigSurf", types: ["field-mark", GestureBindings.acePanel]),
    ]

    /// The types that open a second step: a recorder, an app chooser, a file chooser, a corner.
    public static let needsDetail: Set<String> = ["shortcut", "open-app", "script", "hot-corner"]

    public static func title(_ type: String) -> String {
        switch type {
        case "shortcut": return "Keyboard shortcut…"
        case "open-app": return "Open an app…"
        case "script": return "Run a script…"
        default: return GestureBindings.actionTypes.first { $0.id == type }?.title ?? type
        }
    }

    /// An action the touch agent must list in its vocabulary to perform (aced refuses it otherwise).
    public static func unsupported(_ type: String, vocabulary: [String]?) -> String? {
        guard GestureBindings.vocabularyTypes.contains(type), !(vocabulary ?? []).contains(type) else { return nil }
        return "The touch agent in this session does not perform it."
    }

    /// The categories with the actions whose title or category contains every word of `query`.
    /// `only` keeps the listed types: a caller that performs actions itself (a controller
    /// button, Switch2Settings.aceActionTypes) offers just those.
    public static func groups(matching query: String = "", vocabulary: [String]?,
                              only: Set<String>? = nil) -> [(category: ActionCategory, entries: [ActionEntry])] {
        let words = query.lowercased().split(separator: " ").map(String.init)
        return categories.compactMap { c in
            // A caller with `only` performs the action itself, so the touch agent's vocabulary does not apply.
            let entries = c.types.filter { only?.contains($0) ?? true }
                .map { ActionEntry(type: $0, title: title($0), unsupported: only == nil ? unsupported($0, vocabulary: vocabulary) : nil) }
                .filter { e in
                    let text = (e.title + " " + c.title).lowercased()
                    return words.allSatisfy { text.contains($0) }
                }
            return entries.isEmpty ? nil : (c, entries)
        }
    }

    static let modifierSymbols = ["control": "⌃", "option": "⌥", "shift": "⇧", "command": "⌘"]

    /// A shortcut as macOS writes it: ⌃⌥⇧⌘ then the key.
    public static func shortcutText(_ a: GestureAction) -> String {
        GestureBindings.modifierNames.filter { (a.modifiers ?? []).contains($0) }.compactMap { modifierSymbols[$0] }.joined()
            + KeyNames.name(0x07, UInt32(a.usage ?? 0))
    }

    /// The action in a few words, for a row: "⌘Space", "Open Safari", "Mission Control".
    public static func summary(_ a: GestureAction) -> String { summary(a, appName: { _ in nil }) }

    public static func summary(_ a: GestureAction, appName: (String) -> String?) -> String {
        switch a.type {
        case "shortcut": return shortcutText(a)
        case "open-app":
            let bundle = a.bundle ?? ""
            return "Open " + (appName(bundle) ?? bundle)
        case "script": return "Run " + ((a.path ?? "") as NSString).lastPathComponent
        case "none": return "Nothing"
        default: return GestureDraft.actionTitle(a)
        }
    }
}

/// Records a shortcut from one key press in Ace's window. Escape alone cancels.
public struct ShortcutRecorder: Equatable {
    public enum State: Equatable { case idle, recording, recorded(GestureAction), refused(String) }
    public private(set) var state: State = .idle
    public init() {}
    static let escape: UInt16 = 0x35

    public mutating func start() { state = .recording }
    public mutating func cancel() { state = .idle }

    /// A key press with the modifiers held, by name, in any order.
    public mutating func key(keyCode: UInt16, modifiers: [String]) {
        guard state == .recording || { if case .refused = state { return true }; return false }() else { return }
        if keyCode == Self.escape && modifiers.isEmpty { state = .idle; return }
        guard let k = KeyCodes.usage(keyCode: keyCode), GestureBindings.shortcutUsages.contains(Int(k.usage)) else {
            state = .refused("That key cannot be part of a shortcut. Press another, or Escape to cancel."); return
        }
        let ordered = GestureBindings.modifierNames.filter(modifiers.contains)
        let a = GestureAction("shortcut", usage: Int(k.usage), modifiers: ordered)
        if let p = GestureBindings.standaloneProblem(a) { state = .refused(p + ". Press another, or Escape to cancel."); return }
        state = .recorded(a)
    }
}

// MARK: gestures by where they start

public struct GestureRow: Equatable, Identifiable {
    /// The binding's index in the draft.
    public var index: Int
    public var trigger: String, action: String
    public var id: Int { index }
}

public struct GestureGroup: Equatable, Identifiable {
    public var id: String, title: String
    /// What the group's gestures are while it has none.
    public var empty: String
    public var rows: [GestureRow]
    /// The edge of an edge group, for the picture and the Follow macOS action.
    public var edge: String?
}

extension GestureDraft {
    static let fingerWords = [3: "Three fingers", 4: "Four fingers", 5: "Five fingers"]

    /// A stage of an edge zone or corner in a few words: how far, and whether it rests.
    static func reach(_ b: GestureBinding) -> String {
        let travel = GestureBindings.travel(b.trigger)
        return (travel == 0 ? "swipe in" : "swipe in \(travel) mm") + (b.hold > 0 ? " and hold" : "")
    }

    static func span(_ edge: String, from: Int, to: Int) -> String {
        if from == 0 && to == 1000 { return "Whole edge" }
        let along = edge == "top" || edge == "bottom" ? "from the left" : "from the top"
        return "\(percent(from)) to \(percent(to)) \(along)"
    }

    static func shortTrigger(_ b: GestureBinding) -> String {
        switch b.trigger {
        case .edge(let e, let from, let to, _, _): return span(e, from: from, to: to) + ", " + reach(b)
        case .corner(let k, _, _): return k.replacingOccurrences(of: "-", with: " ").capitalized + ", " + reach(b)
        case .swipe(let d, _): return "Swipe " + d
        case .pinch(let d, _): return "Pinch " + d
        case .tap: return "Tap"
        }
    }

    /// The gestures by where they start: each edge, the corners, then three, four and five fingers.
    public func groups(_ layout: SystemLayout) -> [GestureGroup] {
        func row(_ i: Int, edge: String? = nil) -> GestureRow {
            let b = bindings[i]
            let action = edge.map { GestureDraft.actionTitle(b.action, edge: $0, layout) } ?? ActionCatalogue.summary(b.action)
            return GestureRow(index: i, trigger: GestureDraft.shortTrigger(b), action: action)
        }
        var list = GestureBindings.edges.map { e in
            GestureGroup(id: "edge-" + e, title: e.capitalized + " edge", empty: "A plain drag",
                         rows: zones(e).flatMap { $0.stages }.map { row($0, edge: e) }, edge: e)
        }
        list.append(GestureGroup(id: "corners", title: "Corners", empty: "A plain drag",
                                 rows: GestureBindings.corners.flatMap { cornerStages($0) }.map { row($0) }))
        for n in GestureBindings.fingerCounts {
            let rows = multiFinger.filter { i in
                switch bindings[i].trigger {
                case .swipe(_, let f), .pinch(_, let f), .tap(let f): return f == n
                default: return false
                }
            }.map { row($0) }
            list.append(GestureGroup(id: "fingers-\(n)", title: GestureDraft.fingerWords[n] ?? "\(n) fingers",
                                     empty: "Go to macOS as trackpad gestures", rows: rows))
        }
        return list
    }

    /// The line for the gesture a row id names (list position + 1, as the kernel and the agent report it).
    public func gestureLine(row: Int, _ layout: SystemLayout) -> String? {
        guard bindings.indices.contains(row - 1) else { return nil }
        let b = bindings[row - 1]
        let action: String
        if case .edge(let e, _, _, _, _) = b.trigger { action = GestureDraft.actionTitle(b.action, edge: e, layout) }
        else { action = ActionCatalogue.summary(b.action) }
        return GestureDraft.stageTitle(b) + " → " + action
    }

    /// Whether the draft is the Follows system layout preset, which is in force while nothing is stored.
    public var isSystemPreset: Bool { bindings == GestureBindings.preset(named: "system") }

    /// The name of the preset the draft equals, or nil for the owner's own table.
    public var presetTitle: String? {
        GestureBindings.presets.first { GestureBindings.preset(named: $0.id) == bindings }?.title
    }
}
