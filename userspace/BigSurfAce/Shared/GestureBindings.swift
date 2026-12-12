// SPDX-License-Identifier: BSD-3-Clause
// touch.gesture-bindings (Ace S3a S3b S3c): a list of trigger and
// action pairs that replaces the touch driver's preset binding table. aced compiles
// it against the session's Dock and Stage Manager layout (SystemLayout, Wire.swift)
// into the kernel's rows (BigSurfTouchAdapter TouchBindings, drivers/LPSS/HID
// TouchBindings.hpp and TouchBindingsRegistry.hpp) and the touch agent's actions
// (TouchBindingActions in org.bigsurf.touch-keyboard, userspace/BigSurfTouch
// BindingPolicy.swift), both under one generation. The kernel's validateBindings
// is the authority on a valid table; `problem` mirrors its limits under every
// layout so the editor and aced refuse early, and a kernel refusal still reaches
// the owner as one.
//
// Ace S3f: a stage may be a hold stage (Touch A11 row key Hold), and `dock`,
// `stage-manager` and `hot-corner` put the pointer on the Dock's edge, the strip's
// edge or a screen corner from any trigger (Touch A12 outputs 11-18).
//
// Ace S13: an edge holds any number of zones (each at least 10 mm, 55/1000 of
// the edge; the table 255 rows). Zones on one edge do not overlap unless the edge is
// listed in the value's `overlap` (TouchBindingsOverlap); where they do, the shorter
// zone takes the swipe, and of two as long the one listed first (`takingRow`, the
// kernel's firstStage and stageBefore).
import Foundation

/// Where a gesture starts or how it moves. Edge positions are in 1/1000 of the
/// rotated screen edge (left to right for top and bottom, top to bottom for left
/// and right); depth, corner size and travel are in millimetres.
public enum GestureTrigger: Hashable, Codable {
    case edge(String, from: Int, to: Int, depth: Int, travel: Int)
    /// A one-finger diagonal swipe from a `size` mm box in a corner of the rotated screen.
    case corner(String, size: Int, travel: Int)
    case swipe(String, fingers: Int)
    case pinch(String, fingers: Int)
    case tap(fingers: Int)

    private enum Keys: String, CodingKey { case edge, corner, swipe, pinch, tap, from, to, depth, size, travel, fingers }

    public init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: Keys.self)
        if let edge = try c.decodeIfPresent(String.self, forKey: .edge) {
            if c.contains(.fingers) {
                throw DecodingError.dataCorruptedError(forKey: .fingers, in: c, debugDescription: "an edge swipe is one finger")
            }
            self = .edge(edge, from: try c.decodeIfPresent(Int.self, forKey: .from) ?? 0,
                         to: try c.decodeIfPresent(Int.self, forKey: .to) ?? 1000,
                         depth: try c.decodeIfPresent(Int.self, forKey: .depth) ?? GestureBindings.defaultDepthMm,
                         travel: try c.decodeIfPresent(Int.self, forKey: .travel) ?? 0)
        } else if let corner = try c.decodeIfPresent(String.self, forKey: .corner) {
            if c.contains(.fingers) || c.contains(.from) || c.contains(.to) || c.contains(.depth) {
                throw DecodingError.dataCorruptedError(forKey: .corner, in: c, debugDescription: "a corner swipe is one finger with a size")
            }
            self = .corner(corner, size: try c.decodeIfPresent(Int.self, forKey: .size) ?? GestureBindings.defaultCornerMm,
                           travel: try c.decodeIfPresent(Int.self, forKey: .travel) ?? 0)
        } else if let direction = try c.decodeIfPresent(String.self, forKey: .swipe) {
            self = .swipe(direction, fingers: try c.decode(Int.self, forKey: .fingers))
        } else if let direction = try c.decodeIfPresent(String.self, forKey: .pinch) {
            self = .pinch(direction, fingers: try c.decode(Int.self, forKey: .fingers))
        } else if let tap = try c.decodeIfPresent(String.self, forKey: .tap) {
            // "once": the only tap the classifier tells apart; the key leaves room for more.
            guard tap == "once" else {
                throw DecodingError.dataCorruptedError(forKey: .tap, in: c, debugDescription: "not a tap: " + tap)
            }
            self = .tap(fingers: try c.decode(Int.self, forKey: .fingers))
        } else {
            throw DecodingError.dataCorrupted(.init(codingPath: c.codingPath, debugDescription: "no edge, corner, swipe, pinch or tap"))
        }
    }

    public func encode(to encoder: Encoder) throws {
        var c = encoder.container(keyedBy: Keys.self)
        switch self {
        case .edge(let e, let from, let to, let depth, let travel):
            try c.encode(e, forKey: .edge); try c.encode(from, forKey: .from); try c.encode(to, forKey: .to)
            try c.encode(depth, forKey: .depth); try c.encode(travel, forKey: .travel)
        case .corner(let k, let size, let travel):
            try c.encode(k, forKey: .corner); try c.encode(size, forKey: .size); try c.encode(travel, forKey: .travel)
        case .swipe(let d, let n): try c.encode(d, forKey: .swipe); try c.encode(n, forKey: .fingers)
        case .pinch(let d, let n): try c.encode(d, forKey: .pinch); try c.encode(n, forKey: .fingers)
        case .tap(let n): try c.encode("once", forKey: .tap); try c.encode(n, forKey: .fingers)
        }
    }

    public var isEdge: Bool { if case .edge = self { return true }; return false }
    public var isCorner: Bool { if case .corner = self { return true }; return false }
    /// A three- to five-finger swipe, pinch or tap.
    public var isMultiFinger: Bool { !isEdge && !isCorner }
}

/// What a gesture does. `usage` (a HID keyboard usage) and `modifiers` belong to shortcut, `bundle` to
/// open-app, `path` to script, `corner` to hot-corner; `dock` and `otherwise` (stored as `else`) to
/// system-edge; every other type has no field.
public struct GestureAction: Hashable, Codable {
    public var type: String
    public var usage: Int?
    public var modifiers: [String]?
    public var bundle: String?
    public var path: String?
    /// system-edge: on the Dock's edge, `toggle` (Option-Command-D) or `reveal` (the pointer to the edge).
    public var dock: String?
    /// hot-corner: the screen corner the pointer goes to (SystemLayout.cornerNames).
    public var corner: String?
    private var elseBox: [GestureAction]
    /// system-edge: what the row does on an edge with neither the Dock nor the strip; nil leaves the zone a plain drag.
    public var otherwise: GestureAction? {
        get { elseBox.first }
        set { elseBox = newValue.map { [$0] } ?? [] }
    }
    public init(_ type: String, usage: Int? = nil, modifiers: [String]? = nil, bundle: String? = nil, path: String? = nil,
                dock: String? = nil, corner: String? = nil, otherwise: GestureAction? = nil) {
        self.type = type; self.usage = usage; self.modifiers = modifiers; self.bundle = bundle; self.path = path
        self.dock = dock; self.corner = corner; elseBox = otherwise.map { [$0] } ?? []
    }

    private enum Keys: String, CodingKey { case type, usage, modifiers, bundle, path, dock, corner, otherwise = "else" }
    public init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: Keys.self)
        type = try c.decode(String.self, forKey: .type)
        usage = try c.decodeIfPresent(Int.self, forKey: .usage)
        modifiers = try c.decodeIfPresent([String].self, forKey: .modifiers)
        bundle = try c.decodeIfPresent(String.self, forKey: .bundle)
        path = try c.decodeIfPresent(String.self, forKey: .path)
        dock = try c.decodeIfPresent(String.self, forKey: .dock)
        corner = try c.decodeIfPresent(String.self, forKey: .corner)
        elseBox = try c.decodeIfPresent(GestureAction.self, forKey: .otherwise).map { [$0] } ?? []
    }
    public func encode(to encoder: Encoder) throws {
        var c = encoder.container(keyedBy: Keys.self)
        try c.encode(type, forKey: .type)
        try c.encodeIfPresent(usage, forKey: .usage); try c.encodeIfPresent(modifiers, forKey: .modifiers)
        try c.encodeIfPresent(bundle, forKey: .bundle); try c.encodeIfPresent(path, forKey: .path)
        try c.encodeIfPresent(dock, forKey: .dock); try c.encodeIfPresent(corner, forKey: .corner)
        try c.encodeIfPresent(otherwise, forKey: .otherwise)
    }
}

public struct GestureBinding: Hashable, Codable {
    public var trigger: GestureTrigger
    public var action: GestureAction
    /// a hold stage of an edge zone or corner: after reaching the trigger's travel,
    /// rest for this many ms (0: a travel stage). Stored in the trigger as `"hold":300`.
    public var hold: Int
    public init(_ trigger: GestureTrigger, _ action: GestureAction, hold: Int = 0) {
        self.trigger = trigger; self.action = action; self.hold = hold
    }

    private enum Keys: String, CodingKey { case trigger, action }
    private enum TriggerKeys: String, CodingKey { case hold }
    public init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: Keys.self)
        trigger = try c.decode(GestureTrigger.self, forKey: .trigger)
        action = try c.decode(GestureAction.self, forKey: .action)
        hold = try c.nestedContainer(keyedBy: TriggerKeys.self, forKey: .trigger).decodeIfPresent(Int.self, forKey: .hold) ?? 0
        if hold != 0 && trigger.isMultiFinger {
            throw DecodingError.dataCorruptedError(forKey: .trigger, in: c, debugDescription: "only an edge or corner swipe holds")
        }
    }
    /// A travel stage encodes as before S3f: no `hold` key.
    public func encode(to encoder: Encoder) throws {
        var c = encoder.container(keyedBy: Keys.self)
        if hold == 0 { try c.encode(trigger, forKey: .trigger) } else {
            // One trigger dictionary: the trigger's keys and `hold`.
            let t = c.superEncoder(forKey: .trigger)
            try trigger.encode(to: t)
            var h = t.container(keyedBy: TriggerKeys.self)
            try h.encode(hold, forKey: .hold)
        }
        try c.encode(action, forKey: .action)
    }
}

public enum GestureBindings {
    public static let settingID = "touch.gesture-bindings"
    /// The kernel's maxBindingRows: one row per binding (255 since , the row id's eight bits).
    public static let maxBindings = 255
    public static let edges = ["top", "bottom", "left", "right"]
    /// The kernel's corner Where 1-4 (Touch A8).
    public static let corners = SystemLayout.cornerNames
    public static let swipeDirections = ["up", "down", "left", "right"]
    public static let pinchDirections = ["in", "out"]
    public static let fingerCounts = 3...5
    public static let depthRange = 2...20
    public static let travelRange = 5...100
    /// A corner box's side (Touch A8 Depth 80-250 in 0.1 mm).
    public static let cornerSizeRange = 8...25
    /// The classifier's configured edge band (TouchGestures.hpp edgeBandUm), the depth of the presets' zones.
    public static let defaultDepthMm = 5
    public static let defaultCornerMm = 15
    /// TouchGestures.hpp GestureConfig's panel height, the shorter side, which
    /// validateBindings measures the 10 mm zone minimum on.
    public static let shortEdgeUm = 183_100
    /// GestureConfig's panel width, the longer side.
    public static let longEdgeUm = 274_600
    public static let minZoneUm = 10_000
    /// The shortest zone in 1/1000 of an edge: 10 mm of the shorter side at every place along it
    /// (54/1000 is 9.9 mm). 18 such zones fit an edge.
    public static let minZonePermille = 55
    /// Per zone or corner: two travel stages and one hold stage (Touch A11 maxHoldStagesPerZone).
    public static let maxStagesPerZone = 2, maxHoldStagesPerZone = 1
    /// A hold stage's rest, ms (A11 Hold 20-100 in 10 ms units).
    public static let holdRange = 200...1000, holdStepMs = 10
    /// The hot corner actions (com.apple.dock wvous-*-corner) a gesture does not trigger:
    /// start screen saver, put display to sleep, lock screen.
    public static let refusedHotCorners: Set<Int> = [5, 10, 13]

    /// The vocabulary (design "Actions"), in menu order, with the picker titles.
    /// `system-edge` (Follow macOS) has its own picker entry and is not listed.
    public static let actionTypes: [Choice] = [
        Choice("launcher", "Apps"), Choice("app-switch", "Switch to the last app"),
        Choice("mission-control", "Mission Control"), Choice("app-expose", "App Exposé"),
        Choice("control-center", "Control Center"), Choice("notification-center", "Notification Center"),
        Choice("dock", "Show the Dock"), Choice("dock-toggle", "Hide or show the Dock"),
        Choice("stage-manager", "Show the Stage Manager strip"), Choice("stage-manager-toggle", "Stage Manager on or off"),
        Choice("show-desktop", "Show Desktop"), Choice("space-left", "Space to the left"),
        Choice("space-right", "Space to the right"), Choice("app-previous", "Previous app"), Choice("app-next", "Next app"),
        Choice("close-window", "Close the window"), Choice("minimize-window", "Minimize the window"),
        Choice("fullscreen-toggle", "Full screen on or off"), Choice("spotlight", "Spotlight"),
        Choice("screenshot", "Screenshot"), Choice("screenshot-area", "Screenshot of an area"),
        Choice("screenshot-options", "Screenshot options"), Choice("quick-note", "Quick Note"),
        Choice("hot-corner", "Pointer to a hot corner"),
        Choice("shortcut", "Keyboard shortcut"),
        Choice("open-app", "Open an app"), Choice("script", "Run a script"),
        Choice("keyboard-toggle", "Show or hide the on-screen keyboard"),
        Choice("brightness-up", "Brightness up"), Choice("brightness-down", "Brightness down"),
        Choice("volume-up", "Volume up"), Choice("volume-down", "Volume down"), Choice("mute", "Mute"),
        Choice("field-mark", "Mark a problem"),
        Choice(acePanel, "Show or hide BigSurf controls"),
        Choice("none", "Nothing"),
    ]
    /// Resolved at compile from the layout (`dock` = toggle or reveal, `else`).
    public static let systemEdge = "system-edge"
    public static let dockModes = ["toggle", "reveal"]
    /// The agent action types Touch A9 adds. An agent that reports no vocabulary
    /// (before A10) keeps an unknown type by name and does nothing with it.
    public static let agentTypesA9: Set<String> = [
        "dock-toggle", "stage-manager-toggle", "screenshot", "screenshot-area", "screenshot-options", "quick-note",
        "app-expose", "app-previous", "app-next", "close-window", "minimize-window", "fullscreen-toggle", "spotlight",
    ]
    /// Ace S12: the touch agent asks the BigSurf Ace app to show or hide its floating panel of
    /// quick controls where the gesture started (App/QuickPanel.swift PanelRequest).
    public static let acePanel = "ace-panel"
    /// Agent types aced writes only for an agent whose vocabulary lists them: A9's field-mark and ace-panel.
    public static let vocabularyTypes: Set<String> = agentTypesA9.union(["field-mark", acePanel])
    /// Kernel pointer outputs (Touch A12 targets): the Dock's edge, the strip's edge, a corner.
    static let pointerTypes: Set<String> = ["dock", "stage-manager", "hot-corner"]
    public static let modifierNames = ["control", "option", "shift", "command"]
    /// The keyboard usages the touch agent maps to a key code (BigSurfTouch BindingPolicy.swift
    /// keyCode, Touch A7): letters, digits, Return to slash without Non-US #, F1-F12, Insert
    /// to Up Arrow, Menu and F13-F20. The agent refuses its whole table over one other usage.
    public static let shortcutUsages: Set<Int> = Set(0x04...0x38).subtracting([0x32]).union(0x3a...0x45)
        .union(0x49...0x52).union([0x65]).union(0x68...0x6f)
    static let usageQ = 0x14

    // MARK: kernel rows (TouchBindings.hpp)

    static let kindEdge = 1, kindSwipe = 2, kindPinch = 3, kindTap = 4, kindCorner = 5
    static let outAgent = 1, outSwallow = 2, outNotificationSwipe = 3, outPointerToEdge = 4
    /// Touch A12 OutPointerTop..OutPointerRight (edges order) and OutPointerTopLeft..BottomRight (corners order).
    static let outPointerEdge = 11, outPointerCorner = 15
    /// TouchBindingsRegistry.hpp bindingKeys, the ten every row has; a hold stage adds `holdKey`.
    public static let rowKeys = ["Id", "Kind", "Where", "FingersLo", "FingersHi", "Output", "From", "To", "Depth", "Travel"]
    /// Touch A11: hold in 10 ms units, only in a hold stage's row.
    public static let holdKey = "Hold"
    public static let rowsKey = "TouchBindings"
    public static let generationKey = "TouchBindingsGeneration"
    /// the edges whose zones may overlap, bit Where-1; written only when an edge is set.
    public static let overlapKey = "TouchBindingsOverlap"
    /// The agent's table (BindingPolicy.swift parseBindingActions).
    public static let actionsKey = "TouchBindingActions"

    /// 1/1000 of an edge to the kernel's 0..32768, rounded; exact both ways for every permille.
    public static func units(_ permille: Int) -> Int { (permille * 32768 + 500) / 1000 }
    public static func permille(_ units: Int) -> Int { (units * 1000 + 16384) / 32768 }

    static func whereCode(_ t: GestureTrigger) -> Int {
        switch t {
        case .edge(let e, _, _, _, _): return (edges.firstIndex(of: e) ?? -1) + 1
        case .corner(let k, _, _): return (corners.firstIndex(of: k) ?? -1) + 1
        case .swipe(let d, _): return (swipeDirections.firstIndex(of: d) ?? -1) + 1
        case .pinch(let d, _): return (pinchDirections.firstIndex(of: d) ?? -1) + 1
        case .tap: return 0
        }
    }

    /// The kernel emitter a resolved binding runs under `layout`: the pointer to the
    /// Dock's edge, the strip's edge or a corner (A12 targets, from any trigger; a second
    /// reveal sends it back), nothing, the Notification Center swipe that follows the
    /// finger (a side edge at the slop, not a hold stage), or the agent.
    static func output(_ b: GestureBinding, _ layout: SystemLayout = .fallback) -> Int {
        switch (b.action.type, b.trigger) {
        case ("dock", _): return outPointerEdge + (edges.firstIndex(of: layout.dock) ?? 1)
        case ("stage-manager", _): return outPointerEdge + (edges.firstIndex(of: layout.stripEdge ?? "left") ?? 2)
        case ("hot-corner", _): return outPointerCorner + (corners.firstIndex(of: b.action.corner ?? "") ?? 0)
        case ("none", _): return outSwallow
        case ("notification-center", .edge(let e, _, _, _, 0)) where (e == "left" || e == "right") && b.hold == 0:
            return outNotificationSwipe
        default: return outAgent
        }
    }

    // MARK: layout

    /// The binding the row is under `layout`: a system-edge action becomes the
    /// Dock toggle or reveal on the Dock's edge, the strip reveal on the strip's
    /// edge, else its `else` action; nil when it has none (the row is left out
    /// and the zone is a plain drag). The strip reveal while Stage Manager is off,
    /// and a hot corner macOS has set to the screen saver, display sleep or lock,
    /// are left out too. Every other binding is itself.
    public static func resolve(_ b: GestureBinding, _ layout: SystemLayout) -> GestureBinding? {
        let r: GestureBinding
        if b.action.type == systemEdge {
            guard case .edge(let e, _, _, _, _) = b.trigger else { return nil }
            if e == layout.dock {
                r = GestureBinding(b.trigger, GestureAction(b.action.dock == "reveal" ? "dock" : "dock-toggle"), hold: b.hold)
            } else if e == layout.stripEdge {
                r = GestureBinding(b.trigger, GestureAction("stage-manager"), hold: b.hold)
            } else {
                guard let other = b.action.otherwise else { return nil }
                r = GestureBinding(b.trigger, other, hold: b.hold)
            }
        } else { r = b }
        if r.action.type == "stage-manager" && layout.stripEdge == nil { return nil }
        if r.action.type == "hot-corner", let c = r.action.corner, refusedHotCorners.contains(layout.hotCorners?[c] ?? 0) {
            return nil
        }
        return r
    }

    /// The hot-corner gestures `layout` leaves out (their corner is set to the screen
    /// saver, display sleep or lock), in words, or nil; aced refuses a new list with one.
    public static func layoutProblem(_ list: [GestureBinding], _ layout: SystemLayout) -> String? {
        for b in list where b.action.type == "hot-corner" {
            if let c = b.action.corner, let v = layout.hotCorners?[c], refusedHotCorners.contains(v) {
                return "the \(c) hot corner is set to " + (v == 13 ? "lock the screen" : v == 10 ? "put the display to sleep"
                                                          : "start the screen saver") + ", which a gesture does not trigger"
            }
        }
        return nil
    }

    /// The bindings in force under `layout` with their row ids (list index + 1 under every layout).
    public static func resolved(_ list: [GestureBinding], _ layout: SystemLayout) -> [(id: Int, binding: GestureBinding)] {
        list.enumerated().compactMap { i, b in resolve(b, layout).map { (i + 1, $0) } }
    }

    // MARK: limits

    // MARK: overlap

    /// TouchBindingsOverlap for the edges whose zones may overlap (bit Where-1); names that are no edge count for nothing.
    public static func overlapMask(_ overlap: [String]) -> Int {
        overlap.reduce(0) { mask, e in edges.firstIndex(of: e).map { mask | 1 << $0 } ?? mask }
    }
    /// The edges of a mask, in `edges` order: the one form a value's `overlap` has.
    public static func overlapEdges(_ mask: Int) -> [String] {
        edges.enumerated().filter { mask >> $0.offset & 1 == 1 }.map { $0.element }
    }
    static func overlapProblem(_ overlap: [String]) -> String? {
        if let e = overlap.first(where: { !edges.contains($0) }) { return "not an edge that allows overlap: " + e }
        if overlap != overlapEdges(overlapMask(overlap)) { return "the edges that allow overlap are listed once each, in the order top, bottom, left, right" }
        return nil
    }

    /// The id of the row that takes a one-finger swipe inward from `edge` starting at (x, y)
    /// of the rotated 0..32767 frame, among compiled `rows`, or nil when no zone holds the
    /// start. As the kernel decides it (TouchGestures.hpp inZone and firstStage,
    /// TouchBindings.hpp stageBefore): the start lies within the row's stretch and band; of
    /// two zones that hold it the shorter takes it, of two as long the one listed first; in
    /// the zone, the stage with the least travel. The kernel also passes over a stage the
    /// touch mode cannot emit, which this does not know. `portrait`: the screen is rotated
    /// by 90 or 270 degrees, so the left and right edges run along the longer side.
    public static func takingRow(_ rows: [[String: Int]], edge: String, x: Int, y: Int, portrait: Bool = false) -> Int? {
        guard let place = edges.firstIndex(of: edge).map({ $0 + 1 }) else { return nil }
        let vertical = edge == "left" || edge == "right"
        let along = vertical ? y : x, across = vertical ? x : y
        var best: [String: Int]?
        for r in rows where r["Kind"] == kindEdge && r["Where"] == place && (r[holdKey] ?? 0) == 0 {
            guard let from = r["From"], let to = r["To"], let depth = r["Depth"], let travel = r["Travel"],
                  from <= along, along < to else { continue }
            // GestureConfig::units of the depth (0.1 mm) on the side the band runs across.
            let band = depth * 100 * 32768 / (vertical != portrait ? longEdgeUm : shortEdgeUm)
            guard edge == "top" || edge == "left" ? across <= band : across >= 32767 - band else { continue }
            guard let b = best, let bFrom = b["From"], let bTo = b["To"], let bTravel = b["Travel"] else { best = r; continue }
            if from == bFrom && to == bTo ? travel < bTravel : to - from < bTo - bFrom { best = r }
        }
        return best?["Id"]
    }

    /// The zones of `edge` that lie over another, as (from, to) pairs in list order.
    public static func overlapping(_ list: [GestureBinding], edge: String) -> [(from: Int, to: Int)] {
        let zones = self.zones(list, edge: edge)
        return zones.filter { z in
            zones.contains { o in (o.from, o.to) != (z.from, z.to) && units(z.from) < units(o.to) && units(o.from) < units(z.to) }
        }.map { ($0.from, $0.to) }
    }

    /// nil when the kernel and the agent can take `list` under every layout, else the reason.
    /// `overlap` lists the edges whose zones may overlap; on the others they may not.
    public static func problem(_ list: [GestureBinding], overlap: [String] = []) -> String? {
        if list.count > maxBindings { return "too many gestures: \(list.count), at most \(maxBindings)" }
        if let p = overlapProblem(overlap) { return p }
        for b in list {
            if let p = actionProblem(b.action) { return p }
            if let p = triggerProblem(b.trigger) { return p }
            if b.action.type == systemEdge && !b.trigger.isEdge { return "Follow macOS needs an edge swipe" }
            if b.hold != 0 {
                if b.trigger.isMultiFinger { return "only an edge or corner swipe has a hold stage" }
                if !holdRange.contains(b.hold) || b.hold % holdStepMs != 0 {
                    return "hold \(b.hold) ms is not within 200..1000 ms in 10 ms steps"
                }
            }
        }
        if let p = tableProblem(list, overlap: overlap) { return p }
        for layout in SystemLayout.all {
            if let p = tableProblem(resolved(list, layout).map { $0.binding }, overlap: overlap) { return p + " with " + layout.title }
        }
        return nil
    }

    /// The limits across rows (zones, stages, corners, multi-finger duplicates) of concrete bindings.
    static func tableProblem(_ list: [GestureBinding], overlap: [String] = []) -> String? {
        let multi = list.filter { $0.trigger.isMultiFinger }.map { $0.trigger }
        if Set(multi).count != multi.count { return "a multi-finger gesture is bound twice" }
        for corner in corners {
            let stages = list.filter { if case .corner(let k, _, _) = $0.trigger { return k == corner }; return false }
            if Set(stages.map { size($0.trigger) }).count > 1 { return "the stages of the \(corner) corner have different sizes" }
            if let p = stagesProblem(stages) { return p + " in the \(corner) corner" }
        }
        for edge in edges {
            let zones = self.zones(list, edge: edge)
            for (i, z) in zones.enumerated() {
                for o in zones[..<i] where !overlap.contains(edge) && units(z.from) < units(o.to) && units(o.from) < units(z.to) {
                    return "zones overlap on the \(edge) edge"
                }
                let stages = z.indices.map { list[$0] }
                if Set(stages.map { depth($0.trigger) }).count != 1 { return "the stages of a zone have different depths" }
                if let p = stagesProblem(stages) { return p + " in one zone" }
                if stages.count > 1 && stages.contains(where: { output($0) == outNotificationSwipe }) {
                    return "Notification Center from a side edge follows the finger and must be alone in its zone"
                }
            }
        }
        return nil
    }

    /// Touch A11 stagesFit and holdFits: two travel stages with distinct travel and one
    /// hold stage, which needs a travel stage beside it and less travel than the furthest.
    static func stagesProblem(_ stages: [GestureBinding]) -> String? {
        let moves = stages.filter { $0.hold == 0 }, holds = stages.filter { $0.hold != 0 }
        if moves.count > maxStagesPerZone { return "more than \(maxStagesPerZone) travel stages" }
        if holds.count > maxHoldStagesPerZone { return "more than one hold stage" }
        if Set(moves.map { travel($0.trigger) }).count != moves.count { return "two stages with the same travel" }
        if let h = holds.first {
            if moves.isEmpty { return "a hold stage without a swipe stage" }
            let furthest = moves.map { travel($0.trigger) }.max() ?? 0
            if furthest != 0 && travel(h.trigger) >= furthest { return "a hold stage that travels as far as the longest swipe" }
        }
        return nil
    }

    static func depth(_ t: GestureTrigger) -> Int { if case .edge(_, _, _, let d, _) = t { return d }; return 0 }
    static func size(_ t: GestureTrigger) -> Int { if case .corner(_, let s, _) = t { return s }; return 0 }
    static func travel(_ t: GestureTrigger) -> Int {
        switch t {
        case .edge(_, _, _, _, let v), .corner(_, _, let v): return v
        default: return 0
        }
    }

    static func triggerProblem(_ t: GestureTrigger) -> String? {
        switch t {
        case .edge(let e, let from, let to, let depth, let travel):
            guard edges.contains(e) else { return "not an edge: " + e }
            guard 0 <= from, from < to, to <= 1000 else { return "the \(e) edge zone \(from)..\(to) is not within 0..1000" }
            if (units(to) - units(from)) * shortEdgeUm < minZoneUm * 32768 { return "a zone on the \(e) edge is shorter than 10 mm" }
            if !depthRange.contains(depth) { return "edge depth \(depth) mm is not within 2..20 mm" }
            if travel != 0 && !travelRange.contains(travel) { return "travel \(travel) mm is neither 0 nor within 5..100 mm" }
        case .corner(let k, let size, let travel):
            guard corners.contains(k) else { return "not a corner: " + k }
            if !cornerSizeRange.contains(size) { return "corner size \(size) mm is not within 8..25 mm" }
            if travel != 0 && !travelRange.contains(travel) { return "travel \(travel) mm is neither 0 nor within 5..100 mm" }
        case .swipe(let d, let n):
            guard swipeDirections.contains(d) else { return "not a swipe direction: " + d }
            if !fingerCounts.contains(n) { return "a swipe uses 3 to 5 fingers, not \(n)" }
        case .pinch(let d, let n):
            guard pinchDirections.contains(d) else { return "not a pinch direction: " + d }
            if !fingerCounts.contains(n) { return "a pinch uses 3 to 5 fingers, not \(n)" }
        case .tap(let n):
            if !fingerCounts.contains(n) { return "a tap uses 3 to 5 fingers, not \(n)" }
        }
        return nil
    }

    static func actionProblem(_ a: GestureAction) -> String? {
        if a.type == systemEdge {
            guard a.usage == nil, a.modifiers == nil, a.bundle == nil, a.path == nil, let mode = a.dock, dockModes.contains(mode) else {
                return "Follow macOS has dock toggle or reveal and an optional else only"
            }
            guard let other = a.otherwise else { return nil }
            if other.type == systemEdge { return "Follow macOS cannot follow macOS again" }
            return actionProblem(other)
        }
        guard actionTypes.contains(where: { $0.id == a.type }) else { return "not an action: " + a.type }
        if a.dock != nil || a.otherwise != nil { return a.type + " takes no dock or else" }
        if a.type == "hot-corner" {
            guard a.usage == nil, a.modifiers == nil, a.bundle == nil, a.path == nil, let c = a.corner, corners.contains(c) else {
                return "hot-corner has a corner only: top-left, top-right, bottom-left or bottom-right"
            }
            return nil
        }
        if a.corner != nil { return a.type + " takes no corner" }
        let fields = (a.usage != nil, a.modifiers != nil, a.bundle != nil, a.path != nil)
        switch a.type {
        case "shortcut":
            guard fields == (true, fields.1, false, false), let usage = a.usage else { return "a shortcut has a usage and modifiers only" }
            guard shortcutUsages.contains(usage) else { return String(format: "not a key a shortcut can send: usage 0x%x", usage) }
            let mods = a.modifiers ?? []
            guard Set(mods).count == mods.count, mods.allSatisfy(modifierNames.contains) else {
                return "modifiers are control, option, shift and command, each once"
            }
            // Lock Screen (Control-Command-Q) and Log Out (Shift-Command-Q, with Option at once).
            if usage == usageQ && mods.contains("command") && (mods.contains("control") || mods.contains("shift")) {
                return "a gesture cannot lock the screen or log out"
            }
        case "open-app":
            guard fields == (false, false, true, false), let id = a.bundle else { return "open-app has a bundle identifier only" }
            if let p = SettingKind.bundleIDProblem(id) { return p }
        case "script":
            guard fields == (false, false, false, true), let path = a.path else { return "script has a path only" }
            guard path.hasPrefix("/"), path.utf8.count <= 1024, !path.contains("\0") else { return "not an absolute path: " + path }
        default:
            if fields != (false, false, false, false) { return a.type + " takes no key, app or path" }
        }
        return nil
    }

    /// The zones of one edge in list order: a zone is the bindings with one stretch.
    public static func zones(_ list: [GestureBinding], edge: String) -> [(from: Int, to: Int, indices: [Int])] {
        var zones: [(from: Int, to: Int, indices: [Int])] = []
        for (i, b) in list.enumerated() {
            guard case .edge(let e, let from, let to, _, _) = b.trigger, e == edge else { continue }
            if let z = zones.firstIndex(where: { $0.from == from && $0.to == to }) { zones[z].indices.append(i) }
            else { zones.append((from, to, [i])) }
        }
        return zones
    }

    // MARK: compile and read back

    /// The kernel rows (id = list index + 1) and the agent's actions for the rows
    /// the agent performs, under `layout`. (The edges that allow overlap go beside
    /// the rows as `overlapMask`; no row changes with them.) A system-edge row with no action under
    /// `layout` has no row; the ids of the others do not move.
    public static func compile(_ list: [GestureBinding], _ layout: SystemLayout = .fallback)
        -> (rows: [[String: Int]], actions: [[String: Any]]) {
        var rows: [[String: Int]] = [], actions: [[String: Any]] = []
        for (id, b) in resolved(list, layout) {
            let out = output(b, layout)
            var row = ["Id": id, "Kind": 0, "Where": whereCode(b.trigger), "FingersLo": 1, "FingersHi": 1, "Output": out,
                       "From": 0, "To": 0, "Depth": 0, "Travel": 0]
            switch b.trigger {
            case .edge(_, let from, let to, let depth, let travel):
                row["Kind"] = kindEdge; row["From"] = units(from); row["To"] = units(to)
                row["Depth"] = depth * 10; row["Travel"] = travel * 10
            case .corner(_, let size, let travel):
                row["Kind"] = kindCorner; row["Depth"] = size * 10; row["Travel"] = travel * 10
            case .swipe(_, let n): row["Kind"] = kindSwipe; row["FingersLo"] = n; row["FingersHi"] = n
            case .pinch(_, let n): row["Kind"] = kindPinch; row["FingersLo"] = n; row["FingersHi"] = n
            case .tap(let n): row["Kind"] = kindTap; row["FingersLo"] = n; row["FingersHi"] = n
            }
            if b.hold != 0 { row[holdKey] = b.hold / holdStepMs }
            rows.append(row)
            guard out == outAgent else { continue }
            var entry = agentEntry(b.action)
            entry["Id"] = id
            actions.append(entry)
        }
        return (rows, actions)
    }

    static func int(_ any: Any?) -> Int? { (any as? NSNumber)?.intValue ?? any as? Int }

    /// One action as the touch agent reads it (BindingPolicy.swift BindingAction, and
    /// copilotAction): {Type} plus Usage and Modifiers, BundleId, Path or Corner.
    public static func agentEntry(_ a: GestureAction) -> [String: Any] {
        var entry: [String: Any] = ["Type": a.type]
        if let u = a.usage { entry["Usage"] = u }
        if let m = a.modifiers { entry["Modifiers"] = m }
        if let s = a.bundle { entry["BundleId"] = s }
        if let p = a.path { entry["Path"] = p }
        if let c = a.corner { entry["Corner"] = c }
        return entry
    }
    /// The action an agent entry holds, or nil without a type.
    public static func action(fromEntry entry: [String: Any]) -> GestureAction? {
        guard let type = entry["Type"] as? String else { return nil }
        return GestureAction(type, usage: int(entry["Usage"]), modifiers: entry["Modifiers"] as? [String],
                             bundle: entry["BundleId"] as? String, path: entry["Path"] as? String, corner: entry["Corner"] as? String)
    }

    /// an action that is not a gesture's (the Copilot key's): any type of `actionTypes`
    /// with its fields, as for a gesture; Follow macOS needs an edge and is refused.
    public static func standaloneProblem(_ a: GestureAction) -> String? {
        if a.type == systemEdge { return "Follow macOS needs an edge swipe" }
        return actionProblem(a)
    }

    /// The generation of the agent's table, or nil when it has none.
    public static func generation(ofActions value: Any?) -> Int? {
        int((value as? [String: Any])?["Generation"])
    }

    /// The list the adapter's rows and the agent's table describe, or nil when the
    /// two do not form one table (another generation, a row the agent lacks, a row
    /// Ace does not write). A pointer row to an edge (output 4 or 11-14) reads back as
    /// `dock`, one to a corner as `hot-corner`.
    public static func decompile(rows: Any?, generation: Int, actions: Any?) -> [GestureBinding]? {
        guard let rows = rows as? [[String: Any]] else { return nil }
        var byID: [Int: GestureAction] = [:]
        if let table = actions as? [String: Any], int(table["Generation"]) == generation {
            for entry in table["Actions"] as? [[String: Any]] ?? [] {
                guard let id = int(entry["Id"]), let action = action(fromEntry: entry) else { return nil }
                byID[id] = action
            }
        }
        var list: [GestureBinding] = []
        for row in rows {
            let v = rowKeys.compactMap { int(row[$0]) }
            guard v.count == rowKeys.count, v[3] == v[4] else { return nil }
            let hold = (int(row[holdKey]) ?? 0) * holdStepMs
            let (id, kind, place, fingers, out) = (v[0], v[1], v[2], v[3], v[5])
            func name(_ names: [String]) -> String? { names.indices.contains(place - 1) ? names[place - 1] : nil }
            let trigger: GestureTrigger
            switch kind {
            case kindEdge:
                guard let e = name(edges), v[8] % 10 == 0, v[9] % 10 == 0 else { return nil }
                trigger = .edge(e, from: permille(v[6]), to: permille(v[7]), depth: v[8] / 10, travel: v[9] / 10)
            case kindCorner:
                guard let k = name(corners), v[8] % 10 == 0, v[9] % 10 == 0 else { return nil }
                trigger = .corner(k, size: v[8] / 10, travel: v[9] / 10)
            case kindSwipe: guard let d = name(swipeDirections) else { return nil }; trigger = .swipe(d, fingers: fingers)
            case kindPinch: guard let d = name(pinchDirections) else { return nil }; trigger = .pinch(d, fingers: fingers)
            case kindTap: trigger = .tap(fingers: fingers)
            default: return nil
            }
            let action: GestureAction
            switch out {
            case outPointerToEdge, outPointerEdge..<outPointerCorner: action = GestureAction("dock")
            case outPointerCorner..<(outPointerCorner + corners.count):
                action = GestureAction("hot-corner", corner: corners[out - outPointerCorner])
            case outSwallow: action = GestureAction("none")
            case outNotificationSwipe: action = GestureAction("notification-center")
            case outAgent: guard let a = byID[id] else { return nil }; action = a
            default: return nil
            }
            list.append(GestureBinding(trigger, action, hold: hold))
        }
        return list
    }

    /// What the live rows and agent table read back as when they hold `list` compiled under `layout`.
    public static func expected(_ list: [GestureBinding], _ layout: SystemLayout) -> [GestureBinding]? {
        let c = compile(list, layout)
        return decompile(rows: c.rows, generation: 0, actions: ["Generation": 0, "Actions": c.actions])
    }

    // MARK: presets

    /// The presets `aced set touch.gesture-bindings NAME` expands, in menu order.
    public static let presets: [Choice] = [
        Choice("system", "Follows system layout"), Choice("trackpad", "Trackpad"),
        Choice("windows", "Windows"), Choice("ipad", "iPad"),
    ]

    /// The preset's list, or nil for a name that is none.
    public static func preset(named name: String) -> [GestureBinding]? {
        func edge(_ e: String, _ action: GestureAction, from: Int = 0, to: Int = 1000, travel: Int = 0) -> GestureBinding {
            GestureBinding(.edge(e, from: from, to: to, depth: defaultDepthMm, travel: travel), action)
        }
        func corner(_ k: String, _ type: String) -> GestureBinding {
            GestureBinding(.corner(k, size: defaultCornerMm, travel: 0), GestureAction(type))
        }
        func follow(_ mode: String, _ otherwise: String?) -> GestureAction {
            GestureAction(systemEdge, dock: mode, otherwise: otherwise.map { GestureAction($0) })
        }
        switch name {
        case "trackpad": return preset(windows: false)
        case "windows": return preset(windows: true)
        case "system":
            return [edge("left", follow("toggle", "notification-center")), edge("right", follow("toggle", "notification-center")),
                    edge("bottom", follow("toggle", "mission-control")),
                    edge("top", GestureAction("notification-center"), to: 700), edge("top", GestureAction("control-center"), from: 700),
                    corner("top-left", "launcher"), corner("top-right", "show-desktop"),
                    corner("bottom-left", "screenshot"), corner("bottom-right", "quick-note")]
        case "ipad":
            // The bottom edge: the Dock wherever it is at the slop (A12), Mission Control
            // after 15 mm and a 300 ms rest (A11), the launcher (Home) at 60 mm.
            return [edge("top", GestureAction("notification-center"), to: 700), edge("top", GestureAction("control-center"), from: 700),
                    edge("bottom", GestureAction("dock")),
                    GestureBinding(.edge("bottom", from: 0, to: 1000, depth: defaultDepthMm, travel: 15),
                                   GestureAction("mission-control"), hold: 300),
                    edge("bottom", GestureAction("launcher"), travel: 60),
                    edge("left", follow("reveal", nil)), edge("right", follow("reveal", "notification-center")),
                    corner("bottom-left", "screenshot"), corner("bottom-right", "quick-note")]
        default: return nil
        }
    }

    /// The preset's built-in table (TouchBindings.hpp trackpadBindings and
    /// windowsBindings) as a custom list, which the editor starts from. Row for
    /// row, except the windows preset's down swipe (2 to 10 fingers, the
    /// finger-following Show Desktop spread): three fingers down to Show Desktop.
    public static func preset(windows: Bool) -> [GestureBinding] {
        func edge(_ e: String, _ from: Int, _ to: Int, _ type: String, travel: Int = 0) -> GestureBinding {
            GestureBinding(.edge(e, from: from, to: to, depth: defaultDepthMm, travel: travel), GestureAction(type))
        }
        var list = [edge("right", 0, 1000, "notification-center"), edge("left", 0, 1000, "notification-center"),
                    edge("top", 0, 800, "mission-control"), edge("top", 800, 1000, "control-center")]
        if !windows { return list + [edge("bottom", 0, 1000, "dock")] }
        list += [edge("bottom", 0, 800, "dock"), edge("bottom", 0, 800, "launcher", travel: 40),
                 edge("bottom", 800, 1000, "control-center")]
        return list + [GestureBinding(.swipe("left", fingers: 3), GestureAction("app-switch")),
                       GestureBinding(.swipe("right", fingers: 3), GestureAction("app-switch")),
                       GestureBinding(.swipe("down", fingers: 3), GestureAction("show-desktop"))]
    }
}
