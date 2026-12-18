// SPDX-License-Identifier: BSD-3-Clause
// #972 Ace S13 the zone editor of the Touchscreen pane: the screen drawn with a track
// along each edge, the edge's zones as coloured segments on it, the corners inside.
// One gesture on the whole drawing does its own hit-testing, so a finger works as a
// mouse does: a tap selects a zone, a corner or an edge; a drag on a zone slides it,
// a drag on one of the selected zone's two knobs moves that end (ZoneTouch.swift). What
// a drag may do is GestureDraft's (dragEnd, slide): ends push the neighbour or, with "Allow overlap"
// on the edge, pass over it. Zones are drawn back to front in the driver's precedence,
// so where two overlap the one on top is the one that takes the swipe. The zone the
// last swipe started in lights up (the driver's TouchLastEdgeStartX/Y readout, #807).
import SwiftUI

/// A capsule button of the editor's bar; `on` fills it with the accent colour.
private struct Chip: ButtonStyle {
    var on = false
    @Environment(\.isEnabled) private var enabled
    func makeBody(configuration: Configuration) -> some View {
        configuration.label
            .font(.callout.weight(on ? .semibold : .regular))
            .padding(.horizontal, 14).frame(minHeight: 36)
            .foregroundStyle(on ? Color.white : Color.primary)
            .background(Capsule().fill(on ? Color.accentColor : Color.secondary.opacity(configuration.isPressed ? 0.3 : 0.14)))
            .contentShape(Capsule())
            .opacity(enabled ? 1 : 0.4)
    }
}

struct ZoneEditor: View {
    let draft: GestureDraft
    let layout: SystemLayout
    let portrait: Bool
    let last: LastSwipe?
    let editable: Bool
    @Binding var selection: GestureRegion?
    @Binding var edge: String
    /// The draft to show while a drag is under way (nil when it is over), and the one to send when it ended.
    let preview: (GestureDraft?) -> Void
    let commit: (GestureDraft) -> Void
    /// An edit from the bar: applied to the draft shown and sent, or refused with its reason.
    let change: ((inout GestureDraft) -> String?) -> Void

    @State private var drag: ZoneTouch.Drag?
    @State private var lit: (region: GestureRegion, until: Date)?

    static let palette: [Color] = [.blue, .green, .orange, .purple, .pink, .teal, .indigo, .brown, .mint, .cyan, .yellow, .red]

    var body: some View {
        VStack(alignment: .leading, spacing: 10) {
            GeometryReader { g in canvas(ZoneGeometry(size: g.size)) }
                .aspectRatio(ZoneGeometry.aspect, contentMode: .fit)
                .frame(maxWidth: 620)
            bar
            Text(rule).font(.caption).foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true)
        }
        .onChange(of: last?.count) { _, new in
            // A swipe counted while the picture is open: light the zone or corner it started in for two seconds.
            guard new != nil, let last, let r = draft.region(of: last, layout, portrait: portrait) else { return }
            lit = (r, Date().addingTimeInterval(2))
        }
    }

    // MARK: drawing

    private func canvas(_ g: ZoneGeometry) -> some View {
        ZStack(alignment: .topLeading) {
            screen(g)
            ForEach(GestureBindings.edges, id: \.self) { e in track(g, e) }
            knobs(g)
        }
        .frame(width: g.size.width, height: g.size.height, alignment: .topLeading)
        .contentShape(Rectangle())
        .gesture(DragGesture(minimumDistance: 0, coordinateSpace: .local)
            .onChanged { changed($0, g) }
            .onEnded { ended($0, g) })
    }

    private func place<V: View>(_ r: CGRect, @ViewBuilder _ content: () -> V) -> some View {
        content().frame(width: max(r.width, 1), height: max(r.height, 1)).offset(x: r.minX, y: r.minY)
    }

    private var litRegion: GestureRegion? {
        guard let lit, lit.until > Date() else { return nil }
        return lit.region
    }

    private func screen(_ g: ZoneGeometry) -> some View {
        let picture = draft.picture(layout), s = g.screen
        return ZStack(alignment: .topLeading) {
            place(s) {
                RoundedRectangle(cornerRadius: 10).fill(Color.secondary.opacity(0.08))
                    .overlay(RoundedRectangle(cornerRadius: 10).stroke(Color.secondary.opacity(0.55), lineWidth: 1.5))
            }
            place(g.inScreen(picture.dock)) { hint("Dock", 0.3) }
            if let strip = picture.strip { place(g.inScreen(strip)) { hint("Strip", 0.18) } }
            if case .zone(let e, let from, let to)? = selection, let z = draft.zones(e).first(where: { $0.from == from && $0.to == to }) {
                place(band(g, e, z)) { Rectangle().fill(colour(e, z).opacity(0.22)) }
            }
            ForEach(picture.corners, id: \.region) { c in
                place(g.inScreen(c.rect)) { corner(c) }
            }
            place(s.insetBy(dx: s.width * 0.2, dy: s.height * 0.22)) { summary }
            if let last {
                place(CGRect(x: s.minX + last.x * s.width - 5, y: s.minY + last.y * s.height - 5, width: 10, height: 10)) {
                    Circle().fill(Color.red).overlay(Circle().stroke(Color.white, lineWidth: 1))
                }
            }
        }
    }

    private func hint(_ text: String, _ opacity: Double) -> some View {
        RoundedRectangle(cornerRadius: 5).fill(Color.secondary.opacity(opacity))
            .overlay(alignment: .topLeading) { Text(text).font(.caption2).foregroundStyle(.secondary).padding(3) }
    }

    private func corner(_ c: ScreenRegion) -> some View {
        let selected = selection == c.region, bound = !c.titles.isEmpty
        return RoundedRectangle(cornerRadius: 7)
            .fill(bound ? Color.accentColor.opacity(selected ? 0.85 : 0.4) : Color.secondary.opacity(selected ? 0.35 : 0.14))
            .overlay(RoundedRectangle(cornerRadius: 7).stroke(selected ? Color.primary : Color.clear, lineWidth: 2))
            .overlay(RoundedRectangle(cornerRadius: 7).stroke(litRegion == c.region ? Color.yellow : Color.clear, lineWidth: 4))
            .overlay {
                Text(bound ? c.titles[0] : "+").font(.caption2).multilineTextAlignment(.center).lineLimit(2).minimumScaleFactor(0.7)
                    .foregroundStyle(bound ? Color.white : Color.secondary).padding(3)
            }
    }

    /// The selected zone's band inside the screen, as deep as its reach in millimetres.
    private func band(_ g: ZoneGeometry, _ e: String, _ z: GestureZone) -> CGRect {
        let s = g.screen, across = Double(ZoneGeometry.horizontal(e) ? GestureBindings.shortEdgeUm : GestureBindings.longEdgeUm) / 1000
        let depth = CGFloat(Double(z.depth) / across) * (ZoneGeometry.horizontal(e) ? s.height : s.width)
        let a = CGFloat(z.from) / 1000, b = CGFloat(z.to) / 1000
        switch e {
        case "top": return CGRect(x: s.minX + a * s.width, y: s.minY, width: (b - a) * s.width, height: depth)
        case "bottom": return CGRect(x: s.minX + a * s.width, y: s.maxY - depth, width: (b - a) * s.width, height: depth)
        case "left": return CGRect(x: s.minX, y: s.minY + a * s.height, width: depth, height: (b - a) * s.height)
        default: return CGRect(x: s.maxX - depth, y: s.minY + a * s.height, width: depth, height: (b - a) * s.height)
        }
    }

    /// What is selected, in the middle of the screen.
    @ViewBuilder private var summary: some View {
        VStack(spacing: 4) {
            switch selection {
            case .zone(let e, let from, let to)?:
                Text("\(e.capitalized) edge  \(GestureDraft.percent(from)) – \(GestureDraft.percent(to))").font(.headline)
                let depth = draft.zones(e).first { $0.from == from && $0.to == to }?.depth ?? 0
                Text("\(GestureDraft.millimetres(e, from: from, to: to)) mm long, reaches \(depth) mm in").font(.callout).monospacedDigit()
                Text(draft.stages(.zone(edge: e, from: from, to: to)).map { GestureDraft.actionTitle(draft.bindings[$0].action, edge: e, layout) }
                        .joined(separator: "; then ")).font(.caption).foregroundStyle(.secondary).multilineTextAlignment(.center)
            case .corner(let k)?:
                Text(k.replacingOccurrences(of: "-", with: " ").capitalized + " corner").font(.headline)
                let titles = draft.cornerStages(k).map { GestureDraft.actionTitle(draft.bindings[$0].action) }
                Text(titles.isEmpty ? "Not bound: a plain drag" : titles.joined(separator: "; then ")).font(.caption).foregroundStyle(.secondary)
            case nil:
                Text("Tap a zone to select it").font(.headline).foregroundStyle(.secondary)
                Text("Drag its middle to move it, its ends to resize it.").font(.caption).foregroundStyle(.secondary)
            }
        }
        .frame(maxWidth: .infinity, maxHeight: .infinity)
    }

    /// A zone's colour: by its place in the list among the edge's zones, so it keeps it while it is dragged.
    private func colour(_ e: String, _ z: GestureZone) -> Color {
        let firsts = draft.zones(e).map { $0.stages.min() ?? 0 }.sorted()
        return Self.palette[(firsts.firstIndex(of: z.stages.min() ?? 0) ?? 0) % Self.palette.count]
    }

    private func track(_ g: ZoneGeometry, _ e: String) -> some View {
        let order = draft.precedence(e)
        return ZStack(alignment: .topLeading) {
            place(g.segment(e, from: 0, to: 1000)) {
                RoundedRectangle(cornerRadius: 6).fill(Color.secondary.opacity(0.1))
                    .overlay(RoundedRectangle(cornerRadius: 6).stroke(edge == e ? Color.accentColor.opacity(0.7) : Color.secondary.opacity(0.25),
                                                                      lineWidth: edge == e ? 1.5 : 1))
            }
            // Back to front: the zone that takes a swipe where two overlap is drawn last.
            ForEach(Array(order.enumerated().reversed()), id: \.element.stages) { i, z in
                // A zone lying over others is drawn thinner, so those under it show at its sides.
                let under = order[(i + 1)...].filter { $0.from < z.to && z.from < $0.to }.count
                place(g.segment(e, from: z.from, to: z.to, inset: CGFloat(min(under, 2)) * 3)) { segment(e, z) }
            }
        }
    }

    private func segment(_ e: String, _ z: GestureZone) -> some View {
        let region = GestureRegion.zone(edge: e, from: z.from, to: z.to)
        let selected = selection == region, flat = ZoneGeometry.horizontal(e)
        // The label sits in the part of the zone no zone above covers.
        let open = draft.open(e, z), length = Double(z.to - z.from)
        let a = open.map { Double($0.from - z.from) / length } ?? 0, b = open.map { Double($0.to - z.from) / length } ?? 0
        // Opaque, so a zone under another does not show through it.
        return RoundedRectangle(cornerRadius: 5).fill(Color(nsColor: .windowBackgroundColor))
            .overlay(RoundedRectangle(cornerRadius: 5).fill(colour(e, z).opacity(selected ? 1 : 0.78)))
            .overlay(RoundedRectangle(cornerRadius: 5).stroke(selected ? Color.primary : Color.black.opacity(0.3), lineWidth: selected ? 2 : 0.5))
            .overlay(RoundedRectangle(cornerRadius: 5).stroke(litRegion == region ? Color.yellow : Color.clear, lineWidth: 4))
            .overlay {
                GeometryReader { box in
                    let long = (flat ? box.size.width : box.size.height) * (b - a)
                    if long > 58 {
                        Text(draft.zoneLabel(z, edge: e, layout)).font(.caption2.weight(.medium)).foregroundStyle(.white).lineLimit(1)
                            .frame(width: long - 22, height: flat ? box.size.height : box.size.width)
                            .rotationEffect(.degrees(flat ? 0 : -90))
                            .position(x: flat ? box.size.width * (a + b) / 2 : box.size.width / 2,
                                      y: flat ? box.size.height / 2 : box.size.height * (a + b) / 2)
                    }
                }
            }
            .shadow(color: .black.opacity(selected ? 0.3 : 0), radius: 3, y: 1)
    }

    /// The selected zone's two knobs, on its ends.
    @ViewBuilder private func knobs(_ g: ZoneGeometry) -> some View {
        if editable, case .zone(let e, let from, let to)? = selection, draft.zones(e).contains(where: { $0.from == from && $0.to == to }) {
            let r = g.segment(e, from: from, to: to), flat = ZoneGeometry.horizontal(e)
            ForEach([ZoneGrip.start, ZoneGrip.end], id: \.self) { grip in
                let x = flat ? (grip == .start ? r.minX : r.maxX) : r.midX, y = flat ? r.midY : (grip == .start ? r.minY : r.maxY)
                place(CGRect(x: x - 11, y: y - 11, width: 22, height: 22)) {
                    Circle().fill(Color.white).overlay(Circle().stroke(Color.primary.opacity(0.75), lineWidth: 2))
                        .overlay(Capsule().fill(Color.primary.opacity(0.55)).frame(width: flat ? 2 : 9, height: flat ? 9 : 2))
                        .shadow(color: .black.opacity(0.35), radius: 2, y: 1)
                }
            }
        }
    }

    // MARK: the bar under the drawing

    private var bar: some View {
        // What Remove takes away: the selected zone of this edge, or the selected corner's gesture.
        let selected: GestureRegion? = {
            switch selection {
            case .zone(let e, _, _)?: return e == edge ? selection : nil
            case .corner(let k)?: return draft.cornerStages(k).isEmpty ? nil : selection
            case nil: return nil
            }
        }()
        return HStack(spacing: 8) {
            ForEach(GestureBindings.edges, id: \.self) { e in
                Button(e.capitalized) { edge = e; if selection?.edge != e { selection = nil } }.buttonStyle(Chip(on: edge == e))
            }
            Spacer(minLength: 12)
            Button { add() } label: { Label("Zone", systemImage: "plus") }
                .buttonStyle(Chip()).disabled(!editable).help("Add a zone to the \(edge) edge")
            Button { if let selected { remove(selected) } } label: { Label("Remove", systemImage: "minus") }
                .buttonStyle(Chip()).disabled(!editable || selected == nil)
            Button { change { $0.setOverlap(edge, !draft.allowsOverlap(edge)) } } label: {
                Label("Allow overlap", systemImage: draft.allowsOverlap(edge) ? "checkmark.square.fill" : "square")
            }
            .buttonStyle(Chip(on: draft.allowsOverlap(edge))).disabled(!editable)
            .help("Let the zones of the \(edge) edge lie over each other")
        }
    }

    private var rule: String {
        let n = draft.zones(edge).count
        let count = "\(edge.capitalized) edge: " + (n == 0 ? "no zone, a plain drag" : n == 1 ? "1 zone" : "\(n) zones") + ". "
        if draft.allowsOverlap(edge) {
            let hidden = draft.covered(edge).count
            return count + "Its zones may overlap. Where two do, the shorter one takes the swipe and is drawn on top; "
                + "of two as long, the one made first."
                + (hidden == 0 ? "" : hidden == 1 ? " One zone is covered whole and takes no swipe." : " \(hidden) zones are covered whole and take no swipe.")
        }
        return count + "Its zones do not overlap: an end dragged into the next zone pushes that zone's end, "
            + "until that zone is down to \(GestureBindings.minZoneUm / 1000) mm, the shortest a zone can be."
    }

    private func add() {
        var region: GestureRegion?
        change { d in
            let c = d.addZone(edge, selected: selection)
            region = c.region
            return c.problem
        }
        if let region { selection = region }
    }

    private func remove(_ region: GestureRegion) {
        var gone = false
        change { d in let p = d.remove(region); gone = p == nil; return p }
        if gone { selection = nil }
    }

    // MARK: touch

    /// What a touch does is ZoneTouch's; the view hands it the gesture's points and takes over what it changed.
    private func changed(_ value: DragGesture.Value, _ g: ZoneGeometry) {
        var touch = ZoneTouch(selection: selection, edge: edge, drag: drag)
        let shown = touch.moved(from: value.startLocation, to: value.location, g, draft, layout, editable: editable)
        took(touch)
        if let shown { preview(shown) }
    }

    private func ended(_ value: DragGesture.Value, _ g: ZoneGeometry) {
        var touch = ZoneTouch(selection: selection, edge: edge, drag: drag)
        let result = touch.lifted(from: value.startLocation, g, draft, layout, editable: editable)
        took(touch)
        if let result { commit(result) }
        preview(nil)
    }

    private func took(_ touch: ZoneTouch) {
        drag = touch.drag
        if selection != touch.selection { selection = touch.selection }
        if edge != touch.edge { edge = touch.edge }
    }
}
