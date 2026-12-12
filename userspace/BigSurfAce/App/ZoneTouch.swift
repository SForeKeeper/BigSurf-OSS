// SPDX-License-Identifier: BSD-3-Clause
// Ace S13 what a touch on the zone editor's drawing does, without SwiftUI: where
// the drawing puts the tracks and the screen (ZoneGeometry), what lies under a point
// (ZoneTouch.hit), and a touch from press to lift (moved, lifted): a tap selects a zone,
// a corner or an edge; a drag on a zone slides it; a drag on one of the selected zone's
// two knobs moves that end. The view (ZoneEditorView.swift) draws with this geometry
// and passes its one gesture's points on, so a finger and a mouse do the same.
import Foundation
import CoreGraphics

/// Where the drawing puts things, for a drawing of `size`: a margin with the tracks, the screen inside.
struct ZoneGeometry {
    /// Width over height of the whole drawing: with a margin of 6 % of the width the screen inside is 3:2.
    static let aspect: CGFloat = 1 / ((1 - 2 * 0.06) / 1.5 + 2 * 0.06)
    static let gap: CGFloat = 6
    let size: CGSize

    var margin: CGFloat { size.width * 0.06 }
    var track: CGFloat { margin - Self.gap }
    var screen: CGRect { CGRect(x: margin, y: margin, width: size.width - 2 * margin, height: size.height - 2 * margin) }
    static func horizontal(_ edge: String) -> Bool { edge == "top" || edge == "bottom" }

    /// The rectangle of the stretch `from`..`to` on the edge's track, `inset` thinner on both sides.
    func segment(_ edge: String, from: Int, to: Int, inset: CGFloat = 0) -> CGRect {
        let s = screen, a = CGFloat(from) / 1000, b = CGFloat(to) / 1000, t = track - 2 * inset
        switch edge {
        case "top": return CGRect(x: s.minX + a * s.width, y: inset, width: (b - a) * s.width, height: t)
        case "bottom": return CGRect(x: s.minX + a * s.width, y: s.maxY + Self.gap + inset, width: (b - a) * s.width, height: t)
        case "left": return CGRect(x: inset, y: s.minY + a * s.height, width: t, height: (b - a) * s.height)
        default: return CGRect(x: s.maxX + Self.gap + inset, y: s.minY + a * s.height, width: t, height: (b - a) * s.height)
        }
    }

    /// A point's place along the edge in 1/1000, not clamped.
    func position(_ edge: String, _ p: CGPoint) -> Int {
        let s = screen
        return Int((Self.horizontal(edge) ? (p.x - s.minX) / s.width : (p.y - s.minY) / s.height) * 1000)
    }

    /// The edge whose track a touch at `p` means: the track itself and a finger's width around it.
    func trackEdge(_ p: CGPoint) -> String? {
        let s = screen, reach = track + Self.gap + 14
        let alongX = p.x >= s.minX - 12 && p.x <= s.maxX + 12, alongY = p.y >= s.minY - 12 && p.y <= s.maxY + 12
        if alongX && p.y <= reach { return "top" }
        if alongX && p.y >= size.height - reach { return "bottom" }
        if alongY && p.x <= reach { return "left" }
        if alongY && p.x >= size.width - reach { return "right" }
        return nil
    }

    /// A unit rectangle of the screen picture (GestureDraft.picture) in the drawing.
    func inScreen(_ r: UnitRect) -> CGRect {
        let s = screen
        return CGRect(x: s.minX + r.x * s.width, y: s.minY + r.y * s.height, width: r.w * s.width, height: r.h * s.height)
    }
}

/// What of a zone a touch holds: one of its two ends (the selected zone's knobs) or the zone itself.
enum ZoneGrip { case start, end, body }

/// What lies under a point of the drawing.
enum ZoneHit: Equatable { case grip(GestureRegion, ZoneGrip), corner(String), track(String), screen }

struct ZoneTouch {
    /// What the editor has selected and the edge its bar works on; a touch changes both.
    var selection: GestureRegion?
    var edge: String

    /// A touch that began on a zone, from its first move to its lift.
    struct Drag: Equatable {
        /// The table when the touch began: every move is worked out from it, so a pushed neighbour comes back.
        var base: GestureDraft
        var region: GestureRegion
        var grip: ZoneGrip
        /// The touch's place along the edge minus the place of what it holds, so nothing jumps under the finger.
        var offset: Int
        /// The table as the drag has it now; nil until the touch has moved further than a tap does.
        var result: GestureDraft?
    }
    var drag: Drag?

    /// A touch that moves no further than this many points in all is a tap.
    static let slack: CGFloat = 4
    /// A knob is taken this far outside its zone's end, and at most this far inside it.
    static let reachOut: CGFloat = 28, reachIn: CGFloat = 14

    static func hit(_ p: CGPoint, _ g: ZoneGeometry, _ draft: GestureDraft, _ layout: SystemLayout,
                    selection: GestureRegion?, editable: Bool) -> ZoneHit {
        // The selected zone's knobs first: a finger's width around each end, towards the outside of the zone.
        if editable, case .zone(let e, let from, let to)? = selection, g.trackEdge(p) == e {
            let r = g.segment(e, from: from, to: to), flat = ZoneGeometry.horizontal(e)
            let at = flat ? p.x : p.y, a = flat ? r.minX : r.minY, b = flat ? r.maxX : r.maxY
            let inner = min(reachIn, (b - a) / 2)
            if at >= a - reachOut && at < a + inner { return .grip(.zone(edge: e, from: from, to: to), .start) }
            if at > b - inner && at <= b + reachOut { return .grip(.zone(edge: e, from: from, to: to), .end) }
        }
        for c in draft.picture(layout).corners where g.inScreen(c.rect).contains(p) {
            if case .corner(let k) = c.region { return .corner(k) }
        }
        if let e = g.trackEdge(p) {
            if let z = draft.zone(e, at: g.position(e, p)) { return .grip(z, .body) }
            return .track(e)
        }
        return .screen
    }

    /// The touch that began at `start` is now at `p`: the table to show, or nil when this move changes nothing
    /// (not on a zone, not editable, or no further than a tap).
    mutating func moved(from start: CGPoint, to p: CGPoint, _ g: ZoneGeometry, _ draft: GestureDraft, _ layout: SystemLayout,
                        editable: Bool) -> GestureDraft? {
        var d: Drag
        if let held = drag { d = held } else {
            guard editable, case .grip(let region, let grip) = Self.hit(start, g, draft, layout, selection: selection, editable: editable),
                  case .zone(let e, let from, let to) = region else { return nil }
            d = Drag(base: draft, region: region, grip: grip, offset: g.position(e, start) - (grip == .end ? to : from))
            drag = d
            edge = e
        }
        guard case .zone(let e, let from, let to) = d.region else { return nil }
        guard d.result != nil || abs(p.x - start.x) + abs(p.y - start.y) > Self.slack else { return nil }
        let position = g.position(e, p) - d.offset
        var next = d.base
        let region: GestureRegion?
        switch d.grip {
        case .start: region = next.dragEnd(e, from: from, to: to, end: .start, to: position)
        case .end: region = next.dragEnd(e, from: from, to: to, end: .end, to: position)
        case .body: region = next.slide(e, from: from, to: to, toStart: position)
        }
        guard let region else { return nil }
        d.result = next
        drag = d
        selection = region
        return next
    }

    /// The touch that began at `start` lifted: the table to send when a drag changed it. A touch that moved nothing
    /// was a tap: it selects the zone or corner under it (the selected zone again: nothing selected), or the edge of
    /// an empty stretch of track.
    mutating func lifted(from start: CGPoint, _ g: ZoneGeometry, _ draft: GestureDraft, _ layout: SystemLayout,
                         editable: Bool) -> GestureDraft? {
        defer { drag = nil }
        if let d = drag, let result = d.result { return result != d.base ? result : nil }
        switch Self.hit(start, g, draft, layout, selection: selection, editable: editable) {
        case .grip(let region, let grip):
            if let e = region.edge { edge = e }
            selection = grip == .body && selection == region ? nil : region
        case .corner(let k): selection = selection == .corner(k) ? nil : .corner(k)
        case .track(let e): edge = e; selection = nil
        case .screen: selection = nil
        }
        return nil
    }
}
