// SPDX-License-Identifier: BSD-3-Clause
// #935 the Touchscreen pane: how touch drives the pointer; the gestures, edited on a
// picture of the screen and listed by where they start (each edge, the corners, three
// to five fingers), one line per gesture with its action in the action picker; typing;
// and the per-app touch profile. A gesture edit goes to aced at once: every edit the
// draft accepts is a table the kernel takes (#825 GestureDraft), so there is no Apply.
// The last gesture the driver and the agent saw is named under the picture (#851).
// #972 the picture is the zone editor (ZoneEditorView.swift): zones are dragged and
// resized on it, and a selected zone or corner shows only its own swipes below.
import IOKit
import SwiftUI

typealias DraftChange = ((inout GestureDraft) -> String?) -> Void

/// `bigsurf-touch-keyboard --perform-row N` runs, one per row at a time, with the last line each printed.
@Observable
private final class TestRuns {
    static let agent = "/Library/Application Support/BigSurf/bin/bigsurf-touch-keyboard"
    private(set) var results: [Int: String] = [:]
    private(set) var running: Set<Int> = []

    func run(_ row: Int) {
        guard !running.contains(row) else { return }
        running.insert(row)
        DispatchQueue.global(qos: .userInitiated).async {
            let p = Process(), pipe = Pipe()
            p.executableURL = URL(fileURLWithPath: Self.agent)
            p.arguments = ["--perform-row", String(row)]
            p.standardOutput = pipe; p.standardError = pipe
            var text: String
            do {
                try p.run()
                let data = pipe.fileHandleForReading.readDataToEndOfFile()
                p.waitUntilExit()
                text = String(decoding: data, as: UTF8.self).trimmingCharacters(in: .whitespacesAndNewlines)
            } catch { text = "cannot run bigsurf-touch-keyboard: " + error.localizedDescription }
            DispatchQueue.main.async { self.results[row] = text; self.running.remove(row) }
        }
    }
}

/// What the touch driver and the touch agent last saw, read as the panes read their drivers.
private enum LastGesture {
    static func swipe() -> LastSwipe? {
        let service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("BigSurfTouchAdapter"))
        guard service != 0 else { return nil }
        defer { IOObjectRelease(service) }
        var properties: [String: Any] = [:]
        for key in LastSwipe.keys {
            properties[key] = IORegistryEntryCreateCFProperty(service, key as CFString, kCFAllocatorDefault, 0)?.takeRetainedValue()
        }
        return LastSwipe(properties)
    }

    /// The agent's state file (BigSurfTouch main.swift stateFilePath): the row it last performed, its result, and how long ago.
    static func performed() -> (row: Int, result: String, ago: Double)? {
        let path = NSTemporaryDirectory() + "bigsurf-touch-keyboard.state.plist"
        guard let state = NSDictionary(contentsOfFile: path), let row = (state["TouchBindingLastRow"] as? NSNumber)?.intValue, row > 0,
              let at = (state["TouchBindingUpdatedNs"] as? NSNumber)?.uint64Value else { return nil }
        let now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW)
        return (row, state["TouchBindingLastResult"] as? String ?? "", now > at ? Double(now - at) / 1e9 : 0)
    }
}

/// A number changed by a slider and sent when the slider is released.
private struct ReleaseSlider: View {
    let title: String
    let value: Int
    let range: ClosedRange<Int>
    let step: Int
    let text: (Int) -> String
    let commit: (Int) -> Void
    @State private var position = 0.0

    var body: some View {
        VStack(alignment: .leading, spacing: 2) {
            LabeledContent(title) { Text(text(snapped)).monospacedDigit().foregroundStyle(.secondary) }
            Slider(value: $position, in: Double(range.lowerBound)...Double(range.upperBound)) { if !$0 && snapped != value { commit(snapped) } }
        }
        .onAppear { position = Double(value) }
        .onChange(of: value) { position = Double(value) }
    }
    private var snapped: Int { min(range.upperBound, max(range.lowerBound, Int((position / Double(step)).rounded()) * step)) }
}

struct GesturesSection: View {
    let model: AppModel
    /// The table as last edited here while it is on its way to aced; nil shows what aced reports.
    @State private var draft: GestureDraft?
    @State private var problem: String?
    @State private var selection: GestureRegion?
    /// #972 the edge the editor's bar acts on, and the table while a drag on the picture is under way.
    @State private var edge = "top"
    @State private var live: GestureDraft?
    @State private var adjusting: Int?
    @State private var tests = TestRuns()

    private let id = GestureBindings.settingID

    var body: some View {
        if let state = model.state(id) {
            let shown = live ?? draft ?? model.gestureDraft()
            let picked = selected(shown)
            let editable = model.isEnabled(state) || model.inFlight.contains(id)
            let builtIn = state.stored && model.gestureBindings(state).isEmpty
            Section {
                if let s = model.state("touch.edge-swipe-actions") {
                    Toggle("Edge and corner swipes", isOn: Binding(get: { model.choiceID(s) != "none" },
                                                                   set: { model.set(s.descriptor.id, .choice($0 ? "trackpad" : "none")) }))
                        .disabled(!model.isEnabled(s))
                }
                LabeledContent("Layout") {
                    Menu(builtIn ? "Built-in preset" : shown.presetTitle ?? "Your own") {
                        ForEach(GestureBindings.presets, id: \.id) { p in
                            Button(p.title) { if let d = GestureDraft.preset(named: p.id) { selection = nil; send(d) } }
                        }
                    }
                    .fixedSize().disabled(!editable)
                }
                if builtIn, let s = model.state("touch.shell-gestures") {
                    SettingControl(model: model, state: s, title: "Built-in preset")
                    Text("Changing a gesture below replaces the built-in preset with your own table.").font(.caption).foregroundStyle(.secondary)
                }
                TimelineView(.periodic(from: .now, by: 0.25)) { _ in
                    let last = LastGesture.swipe()
                    VStack(alignment: .leading, spacing: 6) {
                        ZoneEditor(draft: shown, layout: model.layout, portrait: portrait, last: last, editable: editable,
                                   selection: $selection, edge: $edge, preview: { live = $0 }, commit: { send($0) },
                                   change: { edit(shown, $0) })
                        Text(lastLine(shown, last)).font(.caption).foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true)
                    }
                }
                ForEach(shown.groups(model.layout).compactMap { visible($0, shown, picked) }) { group in
                    GroupRows(group: group, draft: shown, layout: model.layout, editable: editable, adjusting: $adjusting,
                              testRow: { model.testRow(shown, at: $0) }, tests: tests, change: { edit(shown, $0) })
                }
                if picked != nil { Button("Show All Gestures") { selection = nil } }
            } header: {
                Text("Gestures")
            } footer: {
                VStack(alignment: .leading, spacing: 4) {
                    if let problem { Text(problem).foregroundStyle(.red) }
                    NoteLine(model: model, state: state)
                    Text("Tap a zone or a corner of the picture to see only its swipes. A change applies at once.")
                }
                .font(.caption)
            }
            .onChange(of: model.inFlight.contains(id)) { _, busy in
                // The reply is in: show what aced holds, which is the draft unless it refused.
                if !busy { draft = nil }
            }
            #if ACE_DEV
            .onAppear { if let z = DevHooks.zone { selection = z; edge = z.edge ?? edge } }
            #endif
        }
    }

    /// The selection while what it names is in the table shown: a zone that was moved by a row's sliders is none.
    private func selected(_ shown: GestureDraft) -> GestureRegion? {
        guard case .zone(let e, let from, let to)? = selection else { return selection }
        return shown.zones(e).contains { $0.from == from && $0.to == to } ? selection : nil
    }

    private var portrait: Bool {
        let rotation = model.state("touch.rotation")?.value?.description
        return rotation == "90" || rotation == "270"
    }

    /// The group as listed under the picture: every group with nothing selected, else only the
    /// selected zone's or corner's swipes.
    private func visible(_ group: GestureGroup, _ shown: GestureDraft, _ selection: GestureRegion?) -> GestureGroup? {
        guard let selection else { return group }
        switch selection {
        case .zone(let e, let from, let to):
            guard group.edge == e else { return nil }
            var g = group
            let stages = shown.stages(selection)
            g.rows = group.rows.filter { stages.contains($0.index) }
            g.title = "\(e.capitalized) edge, \(GestureDraft.percent(from)) – \(GestureDraft.percent(to))"
            return g
        case .corner(let k):
            guard group.id == "corners" else { return nil }
            var g = group
            let stages = shown.cornerStages(k)
            g.rows = group.rows.filter { stages.contains($0.index) }
            g.title = k.replacingOccurrences(of: "-", with: " ").capitalized + " corner"
            return g
        }
    }

    private func lastLine(_ shown: GestureDraft, _ last: LastSwipe?) -> String {
        var parts: [String] = []
        if let last, last.row > 0, let line = shown.gestureLine(row: last.row, model.layout) { parts.append("Last swipe from an edge: " + line + ".") }
        if let p = LastGesture.performed(), let line = shown.gestureLine(row: p.row, model.layout) {
            parts.append("Last action run: \(line) (\(p.result), \(Int(p.ago)) s ago).")
        }
        return parts.isEmpty ? "Make a gesture on the screen: it is named here, and a red dot marks where an edge swipe started." : parts.joined(separator: " ")
    }

    /// Applies an edit to the table shown; an edit the limits refuse leaves it and says why.
    private func edit(_ shown: GestureDraft, _ change: (inout GestureDraft) -> String?) {
        var d = shown
        problem = change(&d)
        if problem == nil { send(d) }
    }

    /// Shows the table at once and sends it; one the model refuses (#852 a hot corner macOS has
    /// set to the screen saver, display sleep or lock) is not shown, and the row says why.
    private func send(_ d: GestureDraft) {
        problem = nil
        draft = d
        model.applyGestures(d)
        if !model.inFlight.contains(id) { draft = nil }
    }
}

/// One group: its title with what can be added, and one line per gesture.
private struct GroupRows: View {
    let group: GestureGroup
    let draft: GestureDraft
    let layout: SystemLayout
    let editable: Bool
    @Binding var adjusting: Int?
    let testRow: (Int) -> Int?
    let tests: TestRuns
    let change: DraftChange

    var body: some View {
        VStack(alignment: .leading, spacing: 6) {
            HStack {
                Text(group.title).font(.headline)
                Spacer()
                add.menuStyle(.borderlessButton).fixedSize().disabled(!editable)
            }
            if group.rows.isEmpty { Text(group.empty).foregroundStyle(.secondary) }
            ForEach(group.rows) { row in
                HStack {
                    Text(row.trigger)
                    Spacer()
                    ActionButton(action: draft.bindings[row.index].action, edge: group.edge, layout: layout) { a in
                        change { $0.setAction(at: row.index, a) }
                    }
                    more(row)
                }
                .disabled(!editable)
                if let r = testRow(row.index), let result = tests.results[r] { Text(result).font(.caption).foregroundStyle(.secondary) }
            }
        }
    }

    @ViewBuilder private var add: some View {
        Menu { addItems } label: { Image(systemName: "plus") }
    }

    @ViewBuilder private var addItems: some View {
        if let edge = group.edge {
            Button("Add a Zone") { change { $0.addZone(edge).problem } }
        } else if group.id == "corners" {
            ForEach(GestureBindings.corners.filter { draft.cornerStages($0).isEmpty }, id: \.self) { k in
                Button(k.replacingOccurrences(of: "-", with: " ").capitalized) { change { $0.addCorner(k, action: GestureAction("launcher")) } }
            }
        } else if let fingers = Int(group.id.dropFirst("fingers-".count)) {
            ForEach(GestureBindings.swipeDirections, id: \.self) { d in
                Button("Swipe \(d)") { change { $0.addMultiFinger(.swipe(d, fingers: fingers), GestureAction("mission-control")) } }
            }
            ForEach(GestureBindings.pinchDirections, id: \.self) { d in
                Button("Pinch \(d)") { change { $0.addMultiFinger(.pinch(d, fingers: fingers), GestureAction("mission-control")) } }
            }
            Button("Tap") { change { $0.addMultiFinger(.tap(fingers: fingers), GestureAction("mission-control")) } }
        }
    }

    /// The zone of an edge row: its index on the edge and its stages.
    private func zone(_ index: Int) -> (edge: String, i: Int, zone: GestureZone)? {
        guard let edge = group.edge, let i = draft.zones(edge).firstIndex(where: { $0.stages.contains(index) }) else { return nil }
        return (edge, i, draft.zones(edge)[i])
    }

    private func corner(_ index: Int) -> (name: String, stages: [Int])? {
        guard case .corner(let k, _, _) = draft.bindings[index].trigger else { return nil }
        return (k, draft.cornerStages(k))
    }

    private func more(_ row: GestureRow) -> some View {
        let i = row.index
        return Menu {
            if zone(i) != nil || corner(i) != nil { Button("Adjust…") { adjusting = i } }
            if let z = zone(i) {
                let room = draft.room(z.zone.stages)
                if room.travel { Button("Add a Longer Swipe") { change { $0.addStage(z.edge, zone: z.i, travel: 40, action: GestureAction("launcher")) } } }
                if room.hold {
                    Button("Add a Swipe and Hold") {
                        change { $0.addStage(z.edge, zone: z.i, travel: draft.holdTravel(z.zone.stages), hold: 300, action: GestureAction("mission-control")) }
                    }
                }
                Button("Split the Zone") { change { $0.split(z.edge, zone: z.i) } }
                Divider()
                if z.zone.stages.count > 1 { Button("Remove This Swipe") { change { $0.remove(at: i) } } }
                Button("Delete the Zone") { change { $0.delete(z.edge, zone: z.i) } }
            } else if let c = corner(i) {
                let room = draft.room(c.stages)
                if room.travel { Button("Add a Longer Swipe") { change { $0.addCornerStage(c.name, travel: 30, action: GestureAction("spotlight")) } } }
                if room.hold {
                    Button("Add a Swipe and Hold") {
                        change { $0.addCornerStage(c.name, travel: draft.holdTravel(c.stages), hold: 300, action: GestureAction("spotlight")) }
                    }
                }
                Divider()
                if c.stages.count > 1 { Button("Remove This Swipe") { change { $0.remove(at: i) } } }
                Button("Remove the Corner") { change { $0.removeCorner(c.name) } }
            } else {
                Button("Remove") { change { $0.remove(at: i) } }
            }
            if let r = testRow(i) {
                Divider()
                Button("Try It Now") { tests.run(r) }.disabled(tests.running.contains(r))
            }
        } label: { Image(systemName: "ellipsis.circle") }
        .menuStyle(.borderlessButton).fixedSize()
        .popover(isPresented: Binding(get: { adjusting == i }, set: { if !$0 { adjusting = nil } }), arrowEdge: .trailing) { adjust(i) }
    }

    /// Where the zone lies, how deep it is, and how far this swipe goes.
    private func adjust(_ i: Int) -> some View {
        let b = draft.bindings[i]
        let travel = GestureBindings.travel(b.trigger)
        return VStack(alignment: .leading, spacing: 10) {
            Text(GestureDraft.stageTitle(b)).font(.headline)
            if let z = zone(i) {
                ReleaseSlider(title: "Starts at", value: z.zone.from, range: 0...990, step: 10, text: GestureDraft.percent) { v in
                    change { $0.move(z.edge, zone: z.i, from: v, to: z.zone.to) }
                }
                ReleaseSlider(title: "Ends at", value: z.zone.to, range: 10...1000, step: 10, text: GestureDraft.percent) { v in
                    change { $0.move(z.edge, zone: z.i, from: z.zone.from, to: v) }
                }
                ReleaseSlider(title: "Reaches in from the edge", value: z.zone.depth, range: GestureBindings.depthRange, step: 1, text: { "\($0) mm" }) { v in
                    change { $0.setDepth(z.edge, zone: z.i, v) }
                }
            } else if let c = corner(i) {
                ReleaseSlider(title: "Corner size", value: GestureBindings.size(b.trigger), range: GestureBindings.cornerSizeRange, step: 1,
                              text: { "\($0) mm" }) { v in change { $0.setCornerSize(c.name, v) } }
            }
            ReleaseSlider(title: "Swipe length", value: travel, range: 0...GestureBindings.travelRange.upperBound, step: 5,
                          text: { $0 == 0 ? "At the start" : "\($0) mm" }) { v in change { $0.setTravel(at: i, v) } }
            if b.hold > 0 {
                ReleaseSlider(title: "Then hold for", value: b.hold, range: GestureBindings.holdRange, step: 50, text: { "\($0) ms" }) { v in
                    change { $0.setHold(at: i, v) }
                }
            }
        }
        .padding(14)
        .frame(width: 300)
    }
}

/// One of the three trackpad gestures behind touch.trackpad-gestures' one choice.
private struct TrackpadGestureToggle: View {
    let model: AppModel
    let state: SettingState
    let title: String
    let path: WritableKeyPath<TrackpadGestureSet, Bool>

    var body: some View {
        let set = model.trackpadGestures ?? TrackpadGestureSet(choice: "all")
        Toggle(title, isOn: Binding(get: { set[keyPath: path] }, set: { on in
            var next = set; next[keyPath: path] = on
            model.set(state.descriptor.id, .choice(next.choice))
        }))
        .disabled(!model.isEnabled(state))
    }
}

struct TouchscreenSections: View {
    let model: AppModel

    var body: some View {
        Section("Touchscreen") {
            let present = model.hardwarePresent("touch.mode")
            LabeledContent("Touch driver", value: present ? "Running" : "Not running")
            if !present, let why = model.state("touch.mode")?.descriptor.unavailableReason {
                Text(why).font(.caption).foregroundStyle(.secondary)
            }
            if let r = model.state("touch.rotation"), let v = r.value {
                LabeledContent("Rotation", value: "\(v.description)°, following the display")
            }
        }
        Section("Touch") {
            if let s = model.state("touch.mode") {
                VStack(alignment: .leading, spacing: 3) {
                    Picker("A finger on the screen", selection: Binding(get: { model.choiceID(s) }, set: { model.set(s.descriptor.id, .choice($0)) })) {
                        ForEach(s.descriptor.kind.choices ?? [], id: \.id) { Text($0.title).tag($0.id) }
                    }
                    .pickerStyle(.radioGroup)
                    .disabled(!model.isEnabled(s))
                    NoteLine(model: model, state: s)
                }
                .help(s.descriptor.detail)
            }
            if let s = model.state("touch.one-finger-drag") { SettingControl(model: model, state: s, title: "Dragging one finger") }
            ScrollDirectionPicker(model: model, id: "scroll.invert-touchscreen", title: "Scrolling")
        }
        GesturesSection(model: model)
        if let s = model.state("touch.trackpad-gestures") {
            Section {
                TrackpadGestureToggle(model: model, state: s, title: "Pinch to zoom", path: \.zoom)
                TrackpadGestureToggle(model: model, state: s, title: "Rotate with two fingers", path: \.rotate)
                TrackpadGestureToggle(model: model, state: s, title: "Swipes with three and four fingers", path: \.multi)
                NoteLine(model: model, state: s)
            } header: {
                Text("Trackpad gestures on the screen")
            } footer: {
                Text("These reach macOS as trackpad gestures; what they do is in System Settings > Trackpad. "
                     + "A gesture given an action above is not passed on.").font(.caption)
            }
        }
        Section("Typing") {
            if let s = model.state("touch.onscreen-keyboard") {
                SettingControl(model: model, state: s, title: "Show the on-screen keyboard for a text field when no keyboard is attached")
            }
        }
        Section {
            if let auto = model.state("touch.automatic-profile") {
                Toggle("Choose the profile automatically", isOn: Binding(get: { model.choiceID(auto) != "off" },
                                                                         set: { model.set(auto.descriptor.id, .choice($0 ? "auto" : "off")) }))
                    .disabled(!model.isEnabled(auto))
                NoteLine(model: model, state: auto)
            }
            if let s = model.state("touch.profile") {
                let automatic = model.state("touch.automatic-profile").map { model.choiceID($0) != "off" && $0.descriptor.available } ?? false
                if automatic {
                    LabeledContent("Profile now", value: s.descriptor.kind.choices?.first { $0.id == model.choiceID(s) }?.title ?? "—")
                } else {
                    SettingControl(model: model, state: s, title: "Profile")
                }
            }
            if let s = model.state("touch.raw-apps") { AppList(model: model, state: s) }
        } header: {
            Text("Touch profile")
        } footer: {
            Text("Standard is everything above. Accessibility gives every contact to VoiceOver. Raw gives contacts unchanged to the front app; "
                 + "automatically, that is while one of the listed apps is in front.").font(.caption)
        }
        OtherSettings(model: model, pane: .touchscreen)
    }
}
