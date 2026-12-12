// SPDX-License-Identifier: BSD-3-Clause
// Ace S3b: the gestures editor's model. A draft of touch.gesture-bindings
// that the Touch pane edits: zones per edge (split, move, delete, add, a second
// travel stage) and three- to five-finger swipes, pinches and taps, each with an
// action. Every edit is checked against GestureBindings.problem, the kernel's
// limits, and refused with the reason, leaving the draft as it was. No SwiftUI
// here, so it is host-tested.
//
// Ace S3e: corner gestures, the screen picture (edge strips split by zone,
// the four corners, the Dock and the Stage Manager strip where the layout puts
// them) with each region's action resolved under the layout, the presets as
// seeds, the last swipe's start point and the row a Test button performs.
//
// Ace S3f: a zone or corner takes a hold stage (reach its travel, then rest),
// the Dock and strip reveals from any trigger, and a pointer to a hot corner.
//
// Ace S13: an edge takes any number of zones, dragged on the picture. An end
// dragged into its neighbour pushes the neighbour's end along until the neighbour is
// at its shortest (10 mm), then stops; a zone slid by its middle stops at its
// neighbours; adding takes the longest free stretch, else halves the selected zone.
// Zones overlap only on an edge with "Allow overlap" (the draft's `overlap`): there
// nothing pushes or stops, and the shorter zone takes a swipe where two overlap, of
// two as long the one listed first (GestureBindings.takingRow, the driver's rule).
import Foundation

public struct GestureZone: Equatable {
    public var from: Int, to: Int, depth: Int
    /// The zone's bindings in the draft (indices into `bindings`), least travel first (GestureDraft.stageOrder).
    public var stages: [Int]
}

/// Which end of a zone a drag holds: `start` is its `from`, towards the left or the top.
public enum ZoneEnd { case start, end }

/// What an edit of the zones on the picture left: the zone to select, or why nothing changed.
public struct ZoneChange: Equatable {
    public var region: GestureRegion?
    public var problem: String?
}

public struct GestureDraft: Equatable {
    public private(set) var bindings: [GestureBinding]
    /// the edges whose zones may overlap, in GestureBindings.edges order.
    public private(set) var overlap: [String]

    public init(_ bindings: [GestureBinding], overlap: [String] = []) { self.bindings = bindings; self.overlap = overlap }

    /// The stored list, or the active preset's gestures when the preset is in force.
    public static func seeded(_ stored: [GestureBinding], overlap: [String] = [], windows: Bool) -> GestureDraft {
        stored.isEmpty ? GestureDraft(GestureBindings.preset(windows: windows)) : GestureDraft(stored, overlap: overlap)
    }

    /// An action of `type` with the fields it needs: Command-Space for a shortcut,
    /// Finder for open-app, and a path to change for a script.
    public static func defaultAction(_ type: String) -> GestureAction {
        switch type {
        case "shortcut": return GestureAction("shortcut", usage: 0x2C, modifiers: ["command"])
        case "open-app": return GestureAction("open-app", bundle: "com.apple.finder")
        case "script": return GestureAction("script", path: "/usr/local/bin/gesture.sh")
        case GestureBindings.systemEdge: return GestureAction(type, dock: "toggle")
        case "hot-corner": return GestureAction(type, corner: "bottom-right")
        default: return GestureAction(type)
        }
    }

    /// Applies `change` to a copy; keeps it when the result is within the limits.
    private mutating func edit(_ change: (inout [GestureBinding]) -> String?) -> String? {
        var next = bindings
        if let p = change(&next) ?? GestureBindings.problem(next, overlap: overlap) { return p }
        bindings = next
        return nil
    }

    // MARK: edge zones

    /// The edge's zones from the start of the edge on.
    public func zones(_ edge: String) -> [GestureZone] {
        GestureBindings.zones(bindings, edge: edge).map { z in
            GestureZone(from: z.from, to: z.to, depth: GestureBindings.depth(bindings[z.indices[0]].trigger),
                        stages: z.indices.sorted(by: stageOrder))
        }.sorted { ($0.from, $0.to) < ($1.from, $1.to) }
    }

    /// Stages by travel, a hold stage after a travel stage that goes as far.
    private func stageOrder(_ a: Int, _ b: Int) -> Bool {
        let (x, y) = (bindings[a], bindings[b])
        return (GestureBindings.travel(x.trigger), x.hold) < (GestureBindings.travel(y.trigger), y.hold)
    }

    private func zone(_ edge: String, _ i: Int) -> GestureZone? {
        let z = zones(edge)
        return z.indices.contains(i) ? z[i] : nil
    }

    private static func retarget(_ b: GestureBinding, from: Int? = nil, to: Int? = nil, depth: Int? = nil) -> GestureBinding {
        guard case .edge(let e, let f, let t, let d, let v) = b.trigger else { return b }
        return GestureBinding(.edge(e, from: from ?? f, to: to ?? t, depth: depth ?? d, travel: v), b.action, hold: b.hold)
    }

    /// Splits a zone in the middle; both halves keep its stages and actions.
    public mutating func split(_ edge: String, zone i: Int) -> String? {
        guard let z = zone(edge, i) else { return "no such zone" }
        let middle = (z.from + z.to) / 2
        return edit { list in
            for s in z.stages {
                list.append(Self.retarget(list[s], from: middle))
                list[s] = Self.retarget(list[s], to: middle)
            }
            return nil
        }
    }

    /// Moves a zone's ends (1/1000 of the edge).
    public mutating func move(_ edge: String, zone i: Int, from: Int, to: Int) -> String? {
        guard let z = zone(edge, i) else { return "no such zone" }
        // One stretch is one zone: with overlap allowed, a zone moved onto another's stretch would join it.
        if zones(edge).contains(where: { ($0.from, $0.to) == (from, to) && $0 != z }) { return "another zone has that stretch" }
        return edit { list in for s in z.stages { list[s] = Self.retarget(list[s], from: from, to: to) }; return nil }
    }

    /// Sets a zone's band depth (mm), the same for its stages.
    public mutating func setDepth(_ edge: String, zone i: Int, _ depth: Int) -> String? {
        guard let z = zone(edge, i) else { return "no such zone" }
        return edit { list in for s in z.stages { list[s] = Self.retarget(list[s], depth: depth) }; return nil }
    }

    /// Removes a zone; a swipe there is then a plain drag.
    public mutating func delete(_ edge: String, zone i: Int) -> String? {
        guard let z = zone(edge, i) else { return "no such zone" }
        return edit { list in
            for s in z.stages.sorted(by: >) { list.remove(at: s) }
            return nil
        }
    }

    /// Adds a zone to the edge: over the longest stretch no zone covers when that is
    /// long enough for one (it gets `action`); else by halving the `selected` zone, or the
    /// edge's longest when none is selected or it is too short to halve: both halves keep its
    /// stages, so no swipe changes until one is edited. The new zone is the one returned.
    public mutating func addZone(_ edge: String, selected: GestureRegion? = nil, action: GestureAction = GestureAction("none")) -> ZoneChange {
        let all = zones(edge), shortest = GestureBindings.minZonePermille
        var start = 0, best = (from: 0, to: 0)
        for z in all + [GestureZone(from: 1000, to: 1000, depth: 0, stages: [])] {
            if z.from - start > best.to - best.from { best = (start, z.from) }
            start = max(start, z.to)
        }
        if best.to - best.from >= shortest {
            let p = edit { list in
                list.append(GestureBinding(.edge(edge, from: best.from, to: best.to, depth: GestureBindings.defaultDepthMm, travel: 0),
                                           action))
                return nil
            }
            return ZoneChange(region: p == nil ? .zone(edge: edge, from: best.from, to: best.to) : nil, problem: p)
        }
        let halvable = all.filter { $0.to - $0.from >= 2 * shortest }
        let chosen = halvable.first { selected == .zone(edge: edge, from: $0.from, to: $0.to) }
            ?? halvable.max { $0.to - $0.from < $1.to - $1.from }
        guard let z = chosen else {
            return ZoneChange(region: nil, problem: "The \(edge) edge is full: no free stretch of 10 mm, and no zone long enough to halve.")
        }
        let middle = min(max(Self.snapped((z.from + z.to) / 2), z.from + shortest), z.to - shortest)
        let p = edit { list in
            for s in z.stages {
                list.append(Self.retarget(list[s], from: middle))
                list[s] = Self.retarget(list[s], to: middle)
            }
            return nil
        }
        return ZoneChange(region: p == nil ? .zone(edge: edge, from: middle, to: z.to) : nil, problem: p)
    }

    // MARK: zones dragged on the picture

    /// Positions snap to 5/1000 of the edge.
    public static let zoneGrid = 5
    public static func snapped(_ position: Int) -> Int {
        min(1000, max(0, (max(0, position) + zoneGrid / 2) / zoneGrid * zoneGrid))
    }

    /// Whether the zones of `edge` may overlap.
    public func allowsOverlap(_ edge: String) -> Bool { overlap.contains(edge) }

    /// Allows the zones of `edge` to overlap, or forbids it again; that is refused while two of them overlap.
    public mutating func setOverlap(_ edge: String, _ allowed: Bool) -> String? {
        guard let bit = GestureBindings.edges.firstIndex(of: edge) else { return "not an edge: " + edge }
        if !allowed && !GestureBindings.overlapping(bindings, edge: edge).isEmpty {
            return "Two zones on the \(edge) edge overlap. Drag them apart first."
        }
        let mask = GestureBindings.overlapMask(overlap)
        overlap = GestureBindings.overlapEdges(allowed ? mask | 1 << bit : mask & ~(1 << bit))
        return nil
    }

    /// Moves the stretches of whole zones; nil when the limits refuse the result (the draft is kept).
    private mutating func place(_ edge: String, _ moves: [(zone: GestureZone, from: Int, to: Int)]) -> Bool {
        edit { list in
            for m in moves { for s in m.zone.stages { list[s] = Self.retarget(list[s], from: m.from, to: m.to) } }
            return nil
        } == nil
    }

    /// Drags one end of the zone `from`..`to` of `edge` to `position` (1/1000 of the edge).
    /// The zone keeps the shortest length. Without overlap on the edge, an end that reaches
    /// the neighbouring zone pushes that zone's end along until the neighbour is at the
    /// shortest length and stops there; no zone further on moves. With overlap allowed
    /// nothing is pushed and the end stops only at the screen's end. Returns the zone after
    /// the drag, or nil when there is no such zone or it would take another zone's stretch.
    public mutating func dragEnd(_ edge: String, from: Int, to: Int, end: ZoneEnd, to position: Int) -> GestureRegion? {
        let all = zones(edge), shortest = GestureBindings.minZonePermille
        guard let i = all.firstIndex(where: { $0.from == from && $0.to == to }) else { return nil }
        let z = all[i], free = allowsOverlap(edge)
        var p = Self.snapped(position)
        var moves: [(zone: GestureZone, from: Int, to: Int)] = []
        switch end {
        case .end:
            p = max(p, z.from + shortest)
            if !free, i + 1 < all.count {
                let next = all[i + 1]
                p = min(p, next.to - shortest)
                if p > next.from { moves.append((next, p, next.to)) }
            }
            moves.append((z, z.from, p))
        case .start:
            p = min(p, z.to - shortest)
            if !free, i > 0 {
                let previous = all[i - 1]
                p = max(p, previous.from + shortest)
                if p < previous.to { moves.append((previous, previous.from, p)) }
            }
            moves.append((z, p, z.to))
        }
        return moved(edge, z, moves)
    }

    /// Slides the zone `from`..`to` along `edge` so that it starts at `position`, keeping its
    /// length. Without overlap on the edge it stops at its neighbours; with overlap allowed
    /// only at the screen's ends. Returns the zone after the slide, or nil as `dragEnd`.
    public mutating func slide(_ edge: String, from: Int, to: Int, toStart position: Int) -> GestureRegion? {
        let all = zones(edge)
        guard let i = all.firstIndex(where: { $0.from == from && $0.to == to }) else { return nil }
        let z = all[i], length = to - from
        var low = 0, high = 1000 - length
        if !allowsOverlap(edge) {
            if i > 0 { low = all[i - 1].to }
            if i + 1 < all.count { high = all[i + 1].from - length }
        }
        // Off the grid only where a neighbour or the screen's end stops it.
        let p = min(max(Self.snapped(position), low), max(low, high))
        return moved(edge, z, [(z, p, p + length)])
    }

    private mutating func moved(_ edge: String, _ z: GestureZone, _ moves: [(zone: GestureZone, from: Int, to: Int)]) -> GestureRegion? {
        guard let own = moves.last else { return nil }
        // One stretch is one zone: a zone never takes another's.
        if zones(edge).contains(where: { ($0.from, $0.to) == (own.from, own.to) && $0 != z }) { return nil }
        return place(edge, moves) ? .zone(edge: edge, from: own.from, to: own.to) : nil
    }

    /// Removes the selected zone or unbinds the selected corner.
    public mutating func remove(_ region: GestureRegion) -> String? {
        switch region {
        case .zone(let e, let from, let to):
            guard let i = zones(e).firstIndex(where: { $0.from == from && $0.to == to }) else { return "no such zone" }
            return delete(e, zone: i)
        case .corner(let k): return removeCorner(k)
        }
    }

    /// The edge's zones, first the one that takes a swipe where two overlap: the shorter (in
    /// the driver's units), and of two as long the one whose swipe is listed first. The
    /// picture draws them back to front, so the zone on top is the one that wins.
    public func precedence(_ edge: String) -> [GestureZone] {
        func length(_ z: GestureZone) -> Int { GestureBindings.units(z.to) - GestureBindings.units(z.from) }
        func listed(_ z: GestureZone) -> Int { z.stages.filter { bindings[$0].hold == 0 }.min() ?? Int.max }
        return zones(edge).sorted { (length($0), listed($0)) < (length($1), listed($1)) }
    }

    /// The longest stretch of the zone that no zone above it in the precedence covers: where the
    /// zone shows on the picture and takes swipes. nil when it is covered whole and takes none.
    public func open(_ edge: String, _ z: GestureZone) -> (from: Int, to: Int)? {
        let order = precedence(edge)
        let above = order.prefix { $0 != z }.filter { $0.from < z.to && z.from < $0.to }.sorted { $0.from < $1.from }
        var start = z.from, best = (from: z.from, to: z.from)
        for a in above + [GestureZone(from: z.to, to: z.to, depth: 0, stages: [])] {
            if a.from - start > best.to - best.from { best = (start, a.from) }
            start = max(start, a.to)
        }
        return best.to > best.from ? best : nil
    }

    /// The zones of `edge` that zones above them cover whole: they take no swipe.
    public func covered(_ edge: String) -> [GestureZone] { zones(edge).filter { open(edge, $0) == nil } }

    /// The zone under `position` (1/1000 of the edge) on the picture: where zones overlap, the one on top.
    public func zone(_ edge: String, at position: Int) -> GestureRegion? {
        precedence(edge).first { $0.from <= position && position < $0.to }.map { .zone(edge: edge, from: $0.from, to: $0.to) }
    }

    /// The zone that takes a one-finger swipe inward from `edge` starting at (x, y) of the
    /// rotated 0..32767 frame, as the driver decides it for the draft compiled under `layout`.
    public func zoneTaking(_ edge: String, x: Int, y: Int, _ layout: SystemLayout, portrait: Bool = false) -> GestureRegion? {
        let rows = GestureBindings.compile(bindings, layout).rows
        guard let id = GestureBindings.takingRow(rows, edge: edge, x: x, y: y, portrait: portrait), bindings.indices.contains(id - 1),
              case .edge(let e, let from, let to, _, _) = bindings[id - 1].trigger else { return nil }
        return .zone(edge: e, from: from, to: to)
    }

    /// The region the last edge or corner swipe started in (the driver's readout), to light up on the picture.
    public func region(of last: LastSwipe, _ layout: SystemLayout, portrait: Bool = false) -> GestureRegion? {
        if last.zone.hasPrefix("corner-") {
            let k = String(last.zone.dropFirst("corner-".count))
            return cornerStages(k).isEmpty ? nil : .corner(k)
        }
        guard let edge = GestureBindings.edges.first(where: { last.zone == $0 || last.zone.hasPrefix($0 + "-") }) else { return nil }
        return zoneTaking(edge, x: last.unitsX, y: last.unitsY, layout, portrait: portrait)
    }

    /// A zone's label on the picture: what its first stage does under `layout`, and how many more stages it has.
    public func zoneLabel(_ z: GestureZone, edge: String, _ layout: SystemLayout) -> String {
        guard let first = z.stages.first else { return "" }
        let title = GestureBindings.resolve(bindings[first], layout).map { Self.actionTitle($0.action) } ?? "Plain drag"
        return z.stages.count > 1 ? "\(title) +\(z.stages.count - 1)" : title
    }

    /// A zone's length on the screen in millimetres (landscape: top and bottom along the longer side).
    public static func millimetres(_ edge: String, from: Int, to: Int) -> Int {
        let side = edge == "top" || edge == "bottom" ? GestureBindings.longEdgeUm : GestureBindings.shortEdgeUm
        return ((to - from) * side + 500_000) / 1_000_000
    }

    /// Adds a longer-swipe stage to a zone (travel in mm), or a hold stage (`hold` ms after `travel`).
    public mutating func addStage(_ edge: String, zone i: Int, travel: Int, hold: Int = 0, action: GestureAction) -> String? {
        guard let z = zone(edge, i) else { return "no such zone" }
        return edit { list in
            list.append(GestureBinding(.edge(edge, from: z.from, to: z.to, depth: z.depth, travel: travel), action, hold: hold))
            return nil
        }
    }

    /// Sets a hold stage's rest (ms).
    public mutating func setHold(at index: Int, _ hold: Int) -> String? {
        guard bindings.indices.contains(index), bindings[index].hold != 0 else { return "not a hold stage" }
        return edit { list in list[index].hold = hold; return nil }
    }

    /// Whether the stages (indices) have room for another travel stage, and for a hold stage.
    public func room(_ stages: [Int]) -> (travel: Bool, hold: Bool) {
        let holds = stages.filter { bindings[$0].hold != 0 }.count
        return (stages.count - holds < GestureBindings.maxStagesPerZone, holds < GestureBindings.maxHoldStagesPerZone)
    }

    /// The travel a new hold stage gets: under the furthest travel stage's (15 mm when that allows).
    public func holdTravel(_ stages: [Int]) -> Int {
        let furthest = stages.filter { bindings[$0].hold == 0 }.map { GestureBindings.travel(bindings[$0].trigger) }.max() ?? 0
        return furthest == 0 || furthest > 15 ? 15 : 0
    }

    /// Sets a stage's travel (mm).
    public mutating func setTravel(at index: Int, _ travel: Int) -> String? {
        guard bindings.indices.contains(index) else { return "not an edge or corner stage" }
        switch bindings[index].trigger {
        case .edge(let e, let f, let t, let d, _):
            return edit { list in list[index].trigger = .edge(e, from: f, to: t, depth: d, travel: travel); return nil }
        case .corner(let k, let size, _):
            return edit { list in list[index].trigger = .corner(k, size: size, travel: travel); return nil }
        default: return "not an edge or corner stage"
        }
    }

    // MARK: corners

    /// The corner's bindings (indices into `bindings`), least travel first; empty when the corner is a plain drag.
    public func cornerStages(_ corner: String) -> [Int] {
        bindings.indices.filter { if case .corner(let k, _, _) = bindings[$0].trigger { return k == corner }; return false }
            .sorted(by: stageOrder)
    }

    /// Binds a diagonal swipe from the corner (a 15 mm box).
    public mutating func addCorner(_ corner: String, action: GestureAction = GestureAction("none")) -> String? {
        if !cornerStages(corner).isEmpty { return "the \(corner) corner already has a gesture" }
        return edit { list in
            list.append(GestureBinding(.corner(corner, size: GestureBindings.defaultCornerMm, travel: 0), action)); return nil
        }
    }

    /// Adds a longer-swipe stage to a bound corner (travel in mm), or a hold stage (`hold` ms after `travel`).
    public mutating func addCornerStage(_ corner: String, travel: Int, hold: Int = 0, action: GestureAction) -> String? {
        guard let first = cornerStages(corner).first else { return "the \(corner) corner has no gesture" }
        return edit { list in
            list.append(GestureBinding(.corner(corner, size: GestureBindings.size(list[first].trigger), travel: travel), action,
                                       hold: hold)); return nil
        }
    }

    /// Sets the box side (mm) of every stage of the corner.
    public mutating func setCornerSize(_ corner: String, _ size: Int) -> String? {
        let stages = cornerStages(corner)
        if stages.isEmpty { return "the \(corner) corner has no gesture" }
        return edit { list in
            for i in stages { list[i].trigger = .corner(corner, size: size, travel: GestureBindings.travel(list[i].trigger)) }
            return nil
        }
    }

    /// Unbinds the corner: a diagonal swipe there is a plain drag again.
    public mutating func removeCorner(_ corner: String) -> String? {
        let stages = cornerStages(corner)
        if stages.isEmpty { return "the \(corner) corner has no gesture" }
        return edit { list in for i in stages.sorted(by: >) { list.remove(at: i) }; return nil }
    }

    // MARK: presets and the Test button

    /// A preset's list as a draft to edit (GestureBindings.presets).
    public static func preset(named name: String) -> GestureDraft? { GestureBindings.preset(named: name).map { GestureDraft($0) } }

    /// The row id `--perform-row` performs for the binding at `index`: list position + 1
    /// when the binding is an agent row under `layout` and the draft is the `applied` table.
    public func agentRow(at index: Int, applied: [GestureBinding]?, _ layout: SystemLayout) -> Int? {
        guard bindings.indices.contains(index), applied == bindings else { return nil }
        let id = index + 1
        return GestureBindings.compile(bindings, layout).actions.contains { GestureBindings.int($0["Id"]) == id } ? id : nil
    }

    // MARK: multi-finger gestures and actions

    /// The swipes, pinches and taps (indices into `bindings`).
    public var multiFinger: [Int] { bindings.indices.filter { bindings[$0].trigger.isMultiFinger } }

    public mutating func addMultiFinger(_ trigger: GestureTrigger, _ action: GestureAction) -> String? {
        if !trigger.isMultiFinger { return "an edge or corner swipe is a zone" }
        return edit { list in list.append(GestureBinding(trigger, action)); return nil }
    }

    public mutating func setTrigger(at index: Int, _ trigger: GestureTrigger) -> String? {
        guard bindings.indices.contains(index), bindings[index].trigger.isMultiFinger, trigger.isMultiFinger else { return "not a multi-finger gesture" }
        return edit { list in list[index].trigger = trigger; return nil }
    }

    public mutating func setAction(at index: Int, _ action: GestureAction) -> String? {
        guard bindings.indices.contains(index) else { return "no such gesture" }
        return edit { list in list[index].action = action; return nil }
    }

    /// Removes one binding (a stage, or a multi-finger gesture).
    public mutating func remove(at index: Int) -> String? {
        guard bindings.indices.contains(index) else { return "no such gesture" }
        return edit { list in list.remove(at: index); return nil }
    }

    // MARK: lines the editor shows

    public static func percent(_ permille: Int) -> String {
        permille % 10 == 0 ? "\(permille / 10) %" : String(format: "%.1f %%", Double(permille) / 10)
    }

    public static let followTitle = "Follow macOS"

    /// The action's title; a Follow macOS action on `edge` says what it does under `layout`.
    public static func actionTitle(_ a: GestureAction, edge: String, _ layout: SystemLayout) -> String {
        guard a.type == GestureBindings.systemEdge else { return actionTitle(a) }
        let now = GestureBindings.resolve(GestureBinding(.edge(edge, from: 0, to: 1000, depth: GestureBindings.defaultDepthMm, travel: 0), a),
                                          layout).map { actionTitle($0.action) } ?? "a plain drag"
        return followTitle + " (now: " + now + ")"
    }

    public static func actionTitle(_ a: GestureAction) -> String {
        if a.type == GestureBindings.systemEdge {
            return followTitle + ": " + (a.dock == "reveal" ? "show" : "hide or show") + " the Dock, else "
                + (a.otherwise.map(actionTitle) ?? "a plain drag")
        }
        let title = GestureBindings.actionTypes.first { $0.id == a.type }?.title ?? a.type
        switch a.type {
        case "shortcut":
            let mods = ["control": "⌃", "option": "⌥", "shift": "⇧", "command": "⌘"]
            let prefix = GestureBindings.modifierNames.filter { (a.modifiers ?? []).contains($0) }.compactMap { mods[$0] }.joined()
            return title + " " + prefix + KeyNames.name(0x07, UInt32(a.usage ?? 0))
        case "open-app": return title + " " + (a.bundle ?? "")
        case "script": return title + " " + (a.path ?? "")
        case "hot-corner": return title + " (" + (a.corner ?? "").replacingOccurrences(of: "-", with: " ") + ")"
        default: return title
        }
    }

    /// A stage in words: the trigger, and the rest of a hold stage.
    public static func stageTitle(_ b: GestureBinding) -> String {
        triggerTitle(b.trigger) + (b.hold > 0 ? ", then hold \(b.hold) ms" : "")
    }

    public static func triggerTitle(_ t: GestureTrigger) -> String {
        switch t {
        case .edge(let e, let f, let to, _, let v):
            return "\(e.capitalized) edge \(percent(f))–\(percent(to))" + (v > 0 ? ", \(v) mm swipe" : "")
        case .corner(let k, _, let v):
            return (k.prefix(1).uppercased() + k.dropFirst()).replacingOccurrences(of: "-", with: " ") + " corner" + (v > 0 ? ", \(v) mm swipe" : "")
        case .swipe(let d, let n): return "\(n)-finger swipe \(d)"
        case .pinch(let d, let n): return "\(n)-finger pinch \(d)"
        case .tap(let n): return "\(n)-finger tap"
        }
    }
}

// MARK: the screen picture

/// A selectable place on the screen picture: an edge zone (by its stretch) or a corner.
public enum GestureRegion: Hashable {
    case zone(edge: String, from: Int, to: Int)
    case corner(String)
    /// The edge the region lies on, or nil for a corner.
    public var edge: String? { if case .zone(let e, _, _) = self { return e }; return nil }
}

/// A rectangle in the picture's unit square (x to the right, y down); the view draws it at 3:2.
public struct UnitRect: Equatable {
    public var x: Double, y: Double, w: Double, h: Double
    public init(_ x: Double, _ y: Double, _ w: Double, _ h: Double) { self.x = x; self.y = y; self.w = w; self.h = h }
}

public struct ScreenRegion: Equatable {
    public var region: GestureRegion
    public var rect: UnitRect
    /// What the region does under the layout, one title per stage, least travel first; empty when unbound.
    public var titles: [String]
}

public struct ScreenPicture: Equatable {
    /// The drawing's width over its height (the Surface's 3:2 panel).
    public static let aspect = 1.5
    /// An edge strip's depth, and a corner square's side, as a fraction of the height.
    public static let band = 0.06, cornerSide = 0.14
    public var zones: [ScreenRegion]
    /// The four corners, bound or not, in GestureBindings.corners order.
    public var corners: [ScreenRegion]
    public var dock: UnitRect
    public var strip: UnitRect?
}

extension GestureDraft {
    /// The picture of the draft on a screen laid out as `layout`.
    public func picture(_ layout: SystemLayout) -> ScreenPicture {
        let a = ScreenPicture.aspect, t = ScreenPicture.band, side = ScreenPicture.cornerSide
        func band(_ edge: String, _ from: Double, _ to: Double, depth: Double) -> UnitRect {
            switch edge {
            case "top": return UnitRect(from, 0, to - from, depth)
            case "bottom": return UnitRect(from, 1 - depth, to - from, depth)
            case "left": return UnitRect(0, from, depth / a, to - from)
            default: return UnitRect(1 - depth / a, from, depth / a, to - from)
            }
        }
        var zones: [ScreenRegion] = []
        for edge in GestureBindings.edges {
            for z in self.zones(edge) {
                zones.append(ScreenRegion(region: .zone(edge: edge, from: z.from, to: z.to),
                                          rect: band(edge, Double(z.from) / 1000, Double(z.to) / 1000, depth: t),
                                          titles: z.stages.map { Self.actionTitle(bindings[$0].action, edge: edge, layout) }))
            }
        }
        let corners = GestureBindings.corners.map { k -> ScreenRegion in
            let right = k.hasSuffix("right"), bottom = k.hasPrefix("bottom")
            return ScreenRegion(region: .corner(k), rect: UnitRect(right ? 1 - side / a : 0, bottom ? 1 - side : 0, side / a, side),
                                titles: cornerStages(k).map { Self.actionTitle(bindings[$0].action) })
        }
        // The Dock and the strip sit just inside the edge band.
        let dock: UnitRect
        switch layout.dock {
        case "left": dock = UnitRect(t / a, 0.25, 0.08 / a, 0.5)
        case "right": dock = UnitRect(1 - (t + 0.08) / a, 0.25, 0.08 / a, 0.5)
        default: dock = UnitRect(0.25, 1 - t - 0.08, 0.5, 0.08)
        }
        let strip = layout.stripEdge.map { e in UnitRect(e == "left" ? t / a : 1 - (t + 0.12) / a, 0.2, 0.12 / a, 0.5) }
        return ScreenPicture(zones: zones, corners: corners, dock: dock, strip: strip)
    }

    /// The stages a selected region's form shows (indices into `bindings`).
    public func stages(_ region: GestureRegion) -> [Int] {
        switch region {
        case .zone(let e, let from, let to): return zones(e).first { $0.from == from && $0.to == to }?.stages ?? []
        case .corner(let k): return cornerStages(k)
        }
    }
}

/// Where the last edge or corner swipe started, as BigSurfTouchAdapter publishes it
/// (TouchGestures.hpp: TouchLastEdgeStartX/Y in the rotated 0..32767 frame, from
/// the first swipe on; TouchLastEdgeZone; TouchLastBindingRow, 0 before any row fired).
public struct LastSwipe: Equatable {
    /// The start point in the picture's unit square.
    public var x: Double, y: Double
    /// The start point as published, 0..32767 (what the zone that took it is found from).
    public var unitsX: Int, unitsY: Int
    public var zone: String
    public var row: Int
    /// How many edge and corner swipes the driver has counted (TouchEdgeSwipeCount and
    /// TouchCornerSwipeCount): it changes with every new one, also from the same place.
    public var count: Int
    public init?(_ properties: [String: Any]) {
        func number(_ key: String) -> Int? { (properties[key] as? NSNumber)?.intValue ?? properties[key] as? Int }
        guard let x = number("TouchLastEdgeStartX"), let y = number("TouchLastEdgeStartY"),
              (0...32767).contains(x), (0...32767).contains(y) else { return nil }
        self.x = Double(x) / 32767; self.y = Double(y) / 32767
        unitsX = x; unitsY = y
        zone = properties["TouchLastEdgeZone"] as? String ?? "none"
        row = number("TouchLastBindingRow") ?? 0
        count = (number("TouchEdgeSwipeCount") ?? 0) + (number("TouchCornerSwipeCount") ?? 0)
    }
    public static let keys = ["TouchLastEdgeStartX", "TouchLastEdgeStartY", "TouchLastEdgeZone", "TouchLastBindingRow",
                              "TouchEdgeSwipeCount", "TouchCornerSwipeCount"]
}
