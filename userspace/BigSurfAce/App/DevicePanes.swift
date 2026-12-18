// SPDX-License-Identifier: BSD-3-Clause
// #935 the Pen, Display and Surface panes. The Display pane holds the panel's refresh
// rate and the on-screen frame meter (#939). The pen's two buttons sit beside a picture
// of the pen, and its pressure curve, a graph to drag (#957), above a strip to draw in,
// which shows the weight apps get (#954), and the live pressure and tilt readout (#956). The Surface pane holds the buttons on the tablet's edge, the posture rules
// and the mouse wheel's direction.
import AppKit
import IOKit
import SwiftUI

// MARK: Pen

/// The pen lying flat: eraser end, side button, tip.
private struct PenPicture: View {
    var body: some View {
        HStack(spacing: 0) {
            RoundedRectangle(cornerRadius: 3).fill(Color.accentColor.opacity(0.6)).frame(width: 14, height: 12)
                .help("Eraser end")
            ZStack(alignment: .trailing) {
                Rectangle().fill(Color.secondary.opacity(0.25)).frame(height: 12)
                RoundedRectangle(cornerRadius: 2).fill(Color.accentColor.opacity(0.6)).frame(width: 34, height: 5).padding(.trailing, 30)
                    .help("Side button")
            }
            Path { p in p.move(to: CGPoint(x: 0, y: 0)); p.addLine(to: CGPoint(x: 18, y: 6)); p.addLine(to: CGPoint(x: 0, y: 12)); p.closeSubpath() }
                .fill(Color.secondary.opacity(0.5)).frame(width: 18, height: 12).help("Tip")
        }
        .frame(maxWidth: 320)
        .accessibilityHidden(true)
    }
}

/// A strip to draw in: each stroke is as heavy as the pressure macOS reports, after the pen helper's
/// curve (#954). A stroke without tablet data (the kernel pen pointer, while the helper does not hold
/// the pen) is a thin grey line, as in the touch receiver, so it is never mistaken for full pressure.
/// Every event's reading goes to `onReading` for the readout (#956).
private struct PressureStrip: NSViewRepresentable {
    final class Strip: NSView {
        struct Sample { var point: CGPoint; var pressure: CGFloat }
        private var strokes: [(tablet: Bool, samples: [Sample])] = []
        private var tool: PenReading.Tool = .unknown
        var onReading: ((PenReading) -> Void)?
        override var acceptsFirstResponder: Bool { true }
        // The first pen touch on an inactive Ace window draws instead of only activating it.
        override func acceptsFirstMouse(for event: NSEvent?) -> Bool { true }
        override func updateTrackingAreas() {
            super.updateTrackingAreas()
            trackingAreas.forEach(removeTrackingArea)
            addTrackingArea(NSTrackingArea(rect: .zero, options: [.mouseMoved, .activeAlways, .inVisibleRect], owner: self))
        }
        override func mouseDown(with event: NSEvent) {
            let r = reading(event, contact: true)
            strokes.append((r.tablet, [Sample(point: location(event), pressure: CGFloat(r.pressure))])); needsDisplay = true
        }
        override func mouseDragged(with event: NSEvent) {
            let r = reading(event, contact: true)
            guard !strokes.isEmpty else { return }
            strokes[strokes.count - 1].samples.append(Sample(point: location(event), pressure: CGFloat(r.pressure))); needsDisplay = true
        }
        override func mouseUp(with event: NSEvent) { _ = reading(event, contact: false) }
        override func mouseMoved(with event: NSEvent) { _ = reading(event, contact: false) }
        override func tabletProximity(with event: NSEvent) {
            if event.isEnteringProximity { tool = event.pointingDeviceType == .eraser ? .eraser : .tip }
        }
        private func location(_ event: NSEvent) -> CGPoint { convert(event.locationInWindow, from: nil) }
        /// The Quartz fields the helper posts (PenSession.cpp send): pressure, tilt and, in
        /// kCGTabletEventVendor1, the force before the curve.
        private func reading(_ event: NSEvent, contact: Bool) -> PenReading {
            let tablet = event.subtype == .tabletPoint
            var r = PenReading(pressure: contact ? 1 : 0, raw: nil, tiltX: 0, tiltY: 0, tablet: tablet, tool: tool, contact: contact)
            if tablet, let cg = event.cgEvent {
                r.pressure = min(1, max(0, cg.getDoubleValueField(.tabletEventPointPressure)))
                r.raw = Int(cg.getIntegerValueField(.tabletEventVendor1))
                r.tiltX = cg.getDoubleValueField(.tabletEventTiltX); r.tiltY = cg.getDoubleValueField(.tabletEventTiltY)
            }
            onReading?(r)
            return r
        }
        func clear() { strokes = []; needsDisplay = true }
        override func draw(_ dirtyRect: NSRect) {
            NSColor.secondaryLabelColor.withAlphaComponent(0.1).setFill()
            NSBezierPath(roundedRect: bounds, xRadius: 8, yRadius: 8).fill()
            for stroke in strokes {
                (stroke.tablet ? NSColor.labelColor : NSColor.systemGray).setStroke()
                for (a, b) in zip(stroke.samples, stroke.samples.dropFirst()) {
                    let path = NSBezierPath()
                    path.lineCapStyle = .round
                    path.lineWidth = stroke.tablet ? 1 + 11 * (a.pressure + b.pressure) / 2 : 1.5
                    path.move(to: a.point); path.line(to: b.point)
                    path.stroke()
                }
            }
        }
    }
    let generation: Int
    let onReading: (PenReading) -> Void
    func makeNSView(context: Context) -> Strip { let v = Strip(); v.onReading = onReading; return v }
    func updateNSView(_ view: Strip, context: Context) {
        view.onReading = onReading
        if context.coordinator.generation != generation { context.coordinator.generation = generation; view.clear() }
    }
    final class Coordinator { var generation = 0 }
    func makeCoordinator() -> Coordinator { Coordinator() }
}

/// #957 the pressure curve as a graph: force across, pressure apps receive up. The two
/// handles are the Bezier's inner control points; dragging one makes the curve Custom.
/// The dot is the pen's last contact: its force before the curve and the pressure posted.
private struct PressureCurveEditor: View {
    let curve: PressureCurve
    let enabled: Bool
    let live: PenReading?
    let commit: (PressureCurve) -> Void
    @State private var draft: PressureCurve?
    @State private var handle = 0
    private let inset = 8.0

    var body: some View {
        let shown = draft ?? curve
        SwiftUI.Canvas { context, size in
            // The unit square inset so the handles at its corners are drawn whole.
            let w = size.width - 2 * inset, h = size.height - 2 * inset
            func at(_ x: Double, _ y: Double) -> CGPoint { CGPoint(x: inset + x * w, y: inset + (1 - y) * h) }
            context.fill(Path(roundedRect: CGRect(origin: .zero, size: size), cornerRadius: 6), with: .color(.secondary.opacity(0.08)))
            var grid = Path()
            for i in 1..<4 {
                let f = Double(i) / 4
                grid.move(to: at(f, 0)); grid.addLine(to: at(f, 1)); grid.move(to: at(0, f)); grid.addLine(to: at(1, f))
            }
            context.stroke(grid, with: .color(.secondary.opacity(0.2)), lineWidth: 0.5)
            var diagonal = Path(); diagonal.move(to: at(0, 0)); diagonal.addLine(to: at(1, 1))
            context.stroke(diagonal, with: .color(.secondary.opacity(0.35)), style: StrokeStyle(lineWidth: 1, dash: [3, 3]))
            let p = shown.unitPoints
            var arms = Path()
            arms.move(to: at(0, 0)); arms.addLine(to: at(p[0], p[1])); arms.move(to: at(1, 1)); arms.addLine(to: at(p[2], p[3]))
            context.stroke(arms, with: .color(.accentColor.opacity(0.5)), lineWidth: 1)
            var line = Path(); line.move(to: at(0, 0))
            for i in 1...96 { let q = shown.point(Double(i) / 96); line.addLine(to: at(q.x, q.y)) }
            context.stroke(line, with: .color(.primary), lineWidth: 2)
            for (x, y) in [(p[0], p[1]), (p[2], p[3])] {
                let c = at(x, y)
                context.fill(Path(ellipseIn: CGRect(x: c.x - 6, y: c.y - 6, width: 12, height: 12)), with: .color(.accentColor))
            }
            if let live, live.tablet, live.contact, let raw = live.raw {
                let c = at(Double(raw) / 65535, live.pressure)
                context.fill(Path(ellipseIn: CGRect(x: c.x - 4, y: c.y - 4, width: 8, height: 8)), with: .color(.orange))
            }
        }
        .frame(width: 220, height: 220)
        .overlay(alignment: .bottomTrailing) { Text("force").font(.caption2).foregroundStyle(.secondary).padding(10) }
        .overlay(alignment: .topLeading) { Text("pressure").font(.caption2).foregroundStyle(.secondary).padding(10) }
        .gesture(DragGesture(minimumDistance: 0).onChanged { g in
            guard enabled else { return }
            let x = (g.location.x - inset) / (220 - 2 * inset), y = 1 - (g.location.y - inset) / (220 - 2 * inset)
            if handle < 0 { return }    // this drag started away from both handles
            if handle == 0 {
                // The handle nearest the press, as long as it is within reach.
                let p = curve.unitPoints
                let d1 = hypot(x - p[0], y - p[1]), d2 = hypot(x - p[2], y - p[3])
                handle = min(d1, d2) > 0.15 ? -1 : (d1 <= d2 ? 1 : 2)
                if handle < 0 { return }
                draft = curve
            }
            if let d = draft { draft = d.moving(handle, to: x, y) }
        }.onEnded { _ in
            if let d = draft, d != curve { commit(d) }
            draft = nil; handle = 0
        })
        .opacity(enabled ? 1 : 0.5)
        .accessibilityLabel("Pressure curve")
        .accessibilityValue(shown.presetID ?? shown.description)
    }
}

/// #954 whether bigsurf-pen-session holds the pen bridge: BigSurfNativePen's PenHelperOpen
/// (drivers/LPSS/HID/NativePen.cpp), read from the I/O Registry; nil without the bridge.
private func penHelperOpen() -> Bool? {
    let service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("BigSurfNativePen"))
    guard service != 0 else { return nil }
    defer { IOObjectRelease(service) }
    return IORegistryEntryCreateCFProperty(service, "PenHelperOpen" as CFString, kCFAllocatorDefault, 0)?
        .takeRetainedValue() as? Bool ?? false
}

struct PenSections: View {
    let model: AppModel
    @State private var cleared = 0
    @State private var reading: PenReading?
    @State private var lastContact: PenReading?
    @State private var helperOpen: Bool?

    var body: some View {
        Section("Pen") {
            let s = model.state(AppModel.curveChoiceID)
            let helper = PenHelperState(installed: s?.descriptor.available == true, helperOpen: helperOpen)
            LabeledContent("Pen helper", value: helper.line)
            if let why = s?.descriptor.unavailableReason { Text(why).font(.caption).foregroundStyle(.secondary) }
            else if let detail = helper.detail { Text(detail).font(.caption).foregroundStyle(.orange) }
        }
        .task {
            // The helper can open or close the bridge at any time (#391 handoff): read it while the pane shows.
            while !Task.isCancelled { helperOpen = penHelperOpen(); try? await Task.sleep(for: .seconds(2)) }
        }
        Section("Buttons") {
            PenPicture().frame(maxWidth: .infinity)
            if let s = model.state("pen.eraser") { SettingControl(model: model, state: s, title: "Eraser end") }
            if let s = model.state("pen.barrel-button") { SettingControl(model: model, state: s, title: "Side button") }
            if let s = model.state(PenTopButton.clickSettingID) { SettingControl(model: model, state: s, title: "Top button click") }
            if let s = model.state(PenTopButton.doubleClickSettingID) { SettingControl(model: model, state: s, title: "Top button double-click") }
            if let s = model.state(PenTopButton.holdSettingID) { SettingControl(model: model, state: s, title: "Top button hold") }
            Text(PenTopButton.loginWindowNote).font(.caption).foregroundStyle(.secondary)
        }
        Section {
            if let s = model.state(AppModel.curveChoiceID) {
                let choices = s.descriptor.kind.choices ?? []
                Picker("Pressure", selection: Binding(get: { model.choiceID(s) }, set: { model.selectPressureCurve($0) })) {
                    ForEach(choices, id: \.id) { Text($0.title).tag($0.id) }
                }
                .pickerStyle(.segmented)
                .disabled(!model.isEnabled(s))
                HStack(alignment: .top, spacing: 16) {
                    PressureCurveEditor(curve: model.pressureCurve, enabled: model.isEnabled(s), live: lastContact) {
                        model.setPressureCurve($0)
                    }
                    VStack(alignment: .leading, spacing: 6) {
                        Text("Drag a handle to shape the curve; a light touch is on the left, full force on the right. "
                             + "Above the dashed line a light touch gives more pressure, below it needs more force.")
                            .font(.caption).foregroundStyle(.secondary)
                        Text("Curve " + (model.pressureCurve.presetID.flatMap { id in choices.first { $0.id == id }?.title }
                                         ?? model.pressureCurve.description))
                            .font(.caption.monospacedDigit())
                        if let n = model.state(AppModel.curvePointsID) { NoteLine(model: model, state: n) }
                        NoteLine(model: model, state: s)
                    }
                }
            }
            VStack(alignment: .leading, spacing: 4) {
                PressureStrip(generation: cleared) { r in
                    reading = r
                    if r.contact { lastContact = r }
                }
                .frame(height: 90)
                HStack {
                    Text(stripLine).font(.caption).foregroundStyle(reading.map { $0.tablet } == false ? .orange : .secondary)
                    Spacer()
                    Button("Clear") { cleared += 1; lastContact = nil }.controlSize(.small)
                }
            }
            LabeledContent("Pressure") { Text(reading?.pressureLine ?? "—").font(.callout.monospacedDigit()) }
            LabeledContent("Tilt") { Text(reading?.tiltLine ?? "—").font(.callout.monospacedDigit()) }
            LabeledContent("Tool") {
                Text(reading.map { ($0.tablet ? $0.tool.rawValue : "Plain pointer") + ($0.contact ? ", touching" : ", hovering") } ?? "—")
            }
            if let s = model.state("pen.tilt") { SettingControl(model: model, state: s, title: "Report tilt to apps") }
            if let s = model.state("pen.hover-cursor") { SettingControl(model: model, state: s, title: "Move the pointer while the pen hovers") }
        } header: {
            Text("Tip")
        } footer: {
            Text("Soft gives a heavier stroke for a light touch; Firm needs more force.").font(.caption)
        }
        OtherSettings(model: model, pane: .pen)
    }

    private var stripLine: String {
        guard let r = reading else { return "Draw here with the pen: a stroke is as heavy as the pressure apps receive." }
        return r.tablet ? "Tablet events from bigsurf-pen-session: the stroke is as heavy as the pressure apps receive."
            : "Plain pointer events: no pressure or tilt reach apps (grey line)."
    }
}

// MARK: Display

struct DisplaySections: View {
    let model: AppModel
    let openTest: () -> Void

    var body: some View {
        Section("Built-in panel") {
            DeviceState(model: model, viewer: "display", ids: ["display.panel", "display.head"])
            if let s = model.state(PanelRefreshSetting.settingID) { SettingControl(model: model, state: s, title: "Refresh rate") }
        }
        if let s = model.state(FrameMeterSetting.settingID) {
            Section {
                SettingControl(model: model, state: s, title: "Show the frame meter")
            } header: {
                Text("Frame meter")
            } footer: {
                Text("A small readout in the top-right corner, over every app: the panel's frames per second and frame times, "
                     + "and the front app's Metal frames. Clicks pass through it.").font(.caption)
            }
        }
        OtherSettings(model: model, pane: .display)
        Section {
            LabeledContent("Brightness ramps, backlight and colour patterns") { Button("Open the Display Test") { openTest() } }
        } footer: {
            Text("Brightness, resolution, Night Shift and True Tone are in System Settings > Displays.").font(.caption)
        }
    }
}

// MARK: Surface

/// The tablet seen from the front, with the power button and the volume rocker on its top edge.
private struct SurfaceButtonsPicture: View {
    var body: some View {
        VStack(spacing: 1) {
            HStack(spacing: 6) {
                Capsule().fill(Color.accentColor.opacity(0.7)).frame(width: 22, height: 4).help("Power button")
                Capsule().fill(Color.accentColor.opacity(0.7)).frame(width: 40, height: 4).help("Volume up and down")
                Spacer()
            }
            .padding(.leading, 26)
            RoundedRectangle(cornerRadius: 8).stroke(Color.secondary.opacity(0.6), lineWidth: 2)
                .background(RoundedRectangle(cornerRadius: 8).fill(Color.secondary.opacity(0.08)))
                .frame(height: 70)
                .overlay(alignment: .topLeading) {
                    Text("Power     Volume").font(.caption2).foregroundStyle(.secondary).padding(.leading, 22).padding(.top, 4)
                }
        }
        .frame(width: 220)
        .accessibilityHidden(true)
    }
}

struct SurfaceSections: View {
    let model: AppModel

    var body: some View {
        Section("Buttons") {
            SurfaceButtonsPicture().frame(maxWidth: .infinity)
            if let s = model.state("buttons.power-key") { SettingControl(model: model, state: s, title: "Power button") }
            if let s = model.state("buttons.volume-chord") { SettingControl(model: model, state: s, title: "Volume up and down together") }
        }
        Section {
            DeviceState(model: model, viewer: "surface", ids: ["cover.posture"])
            if let s = model.state(Catalog.postureRulesID) {
                PostureRuleEditor(model: model, state: s)
                NoteLine(model: model, state: s)
            }
        } header: {
            Text("When the posture changes")
        } footer: {
            Text("Tablet is the cover detached or folded back; laptop is the cover open. A rule sets its setting once, when that posture begins.")
                .font(.caption)
        }
        Section("Mouse") {
            ScrollDirectionPicker(model: model, id: "scroll.invert-mouse", title: "Wheel scrolling")
        }
        OtherSettings(model: model, pane: .system)
    }
}

/// The Problem Reports pane (#882): the shortcut, and the mark with its note.
struct ProblemSections: View {
    let model: AppModel
    var body: some View {
        Section {
            FieldMarkRows(model: model, via: "ace")
            if let s = model.state(FieldHotKey.settingID) { SettingControl(model: model, state: s, title: "Shortcut") }
        } footer: {
            Text("A mark freezes what the Surface's instruments read at that moment, so the problem can be filed with its data.").font(.caption)
        }
        OtherSettings(model: model, pane: .problems)
    }
}
