// SPDX-License-Identifier: BSD-3-Clause
// #935 the controls the panes share: a slider that stops at the hardware's steps,
// a row that picks its control from the setting's kind, the line under a control
// (shown only when there is something to say), a device's state rows, and the
// app list. Values come from and go to aced through AppModel.
import AppKit
import SwiftUI

/// The line under a control: a refusal, a value that waits for its driver, or why it is unavailable.
struct NoteLine: View {
    let model: AppModel
    let state: SettingState
    var body: some View {
        if let note = model.note(state) {
            Text(note).font(.caption).foregroundStyle(model.isProblem(state) ? Color.red : Color.secondary)
                .fixedSize(horizontal: false, vertical: true)
        }
    }
}

/// A slider over an integer setting. It moves freely and stops at hardware values; the
/// value goes to aced when the slider is released or moved by a key, never mid-drag
/// (a Flex touchpad write restarts the pad's configuration).
struct StepSlider: View {
    let model: AppModel
    let id: String
    let title: String
    let scale: (SettingKind) -> SliderScale
    var low = "", high = ""
    /// The value in words beside the title.
    var text: (SliderScale, Int) -> String = { $0.label($1) }
    /// What the readout says while nothing is stored and the hardware cannot be read.
    var unset: String? = nil
    /// Set for a control tuned by feel: what to attach while its hardware is away.
    var absent: String? = nil
    var moved: (Int) -> Void = { _ in }

    @State private var position = 0.0
    @State private var editing = false
    /// The position this view last set itself, so only the owner's moves are sent.
    @State private var synced = 0.0

    var body: some View {
        if let s = model.state(id) {
            let sc = scale(s.descriptor.kind)
            let why = absent.flatMap { model.feelDisabledReason(id, absent: $0) }
            let value = sc.quantise(position)
            VStack(alignment: .leading, spacing: 4) {
                LabeledContent(title) {
                    Text(s.value == nil && !editing ? (unset ?? text(sc, value)) : text(sc, value))
                        .monospacedDigit().foregroundStyle(.secondary)
                }
                Group {
                    if sc.ticks > 0 && sc.hi > sc.lo {
                        Slider(value: $position, in: Double(sc.lo)...Double(sc.hi), step: Double(sc.step)) { Text(title) }
                            minimumValueLabel: { Text(low).font(.caption) } maximumValueLabel: { Text(high).font(.caption) }
                            onEditingChanged: { changed($0, sc) }
                    } else {
                        Slider(value: $position, in: Double(sc.lo)...Double(max(sc.hi, sc.lo + 1))) { Text(title) }
                            minimumValueLabel: { Text(low).font(.caption) } maximumValueLabel: { Text(high).font(.caption) }
                            onEditingChanged: { changed($0, sc) }
                    }
                }
                .labelsHidden()
                .disabled(why != nil || !model.isEnabled(s) && !model.inFlight.contains(id))
                if let why, s.descriptor.available {
                    Text(why).font(.caption).foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true)
                } else {
                    NoteLine(model: model, state: s)
                }
            }
            .help(s.descriptor.detail)
            .onAppear { sync(s, sc) }
            .onChange(of: s.value) { if !editing { sync(s, sc) } }
            .onChange(of: position) {
                moved(sc.quantise(position))
                // Moved by a key rather than a drag: there is no release to wait for.
                if !editing && position != synced { commit(sc) }
            }
        }
    }

    /// The thumb's place for the value aced reports; with none, the middle, which is no choice yet.
    private func current(_ s: SettingState, _ sc: SliderScale) -> Int {
        if case .integer(let v)? = s.value { return min(sc.hi, max(sc.lo, v)) }
        return sc.quantise(Double(sc.lo + sc.hi) / 2)
    }

    private func sync(_ s: SettingState, _ sc: SliderScale) {
        synced = Double(current(s, sc))
        position = synced
    }

    private func changed(_ active: Bool, _ sc: SliderScale) {
        editing = active
        if !active { commit(sc) }
    }

    private func commit(_ sc: SliderScale) {
        let v = sc.quantise(position)
        synced = Double(v)
        if position != synced { position = synced }
        guard let s = model.state(id), s.value != .integer(v) else { return }
        model.setLatest(id, .integer(v))
    }
}

/// A setting's control chosen by its kind: a switch, two or three choices side by side,
/// a menu for more, a slider for a number. Panes use it for settings with no control of their own.
struct SettingControl: View {
    let model: AppModel
    let state: SettingState
    var title: String? = nil

    var body: some View {
        let d = state.descriptor
        let name = title ?? d.title
        VStack(alignment: .leading, spacing: 3) {
            switch d.kind.form {
            case .toggle:
                Toggle(name, isOn: Binding(get: { model.bool(state) }, set: { model.set(d.id, .bool($0)) }))
                    .disabled(!model.isEnabled(state))
            case .choice:
                let choices = d.kind.choices ?? []
                let compact = choices.count <= 3 && choices.allSatisfy { $0.title.count <= 18 }
                let picker = Picker(name, selection: Binding(get: { model.choiceID(state) }, set: { model.set(d.id, .choice($0)) })) {
                    if state.value == nil && !compact { Text("Not set").tag("") }
                    ForEach(choices, id: \.id) { Text($0.title).tag($0.id) }
                }
                .disabled(!model.isEnabled(state))
                if compact { picker.pickerStyle(.segmented) } else { picker }
            case .integer:
                StepSlider(model: model, id: d.id, title: name, scale: { SliderScale($0) })
            case .action:
                LabeledContent(name) {
                    ActionButton(action: model.action(state), edge: nil, layout: model.layout) { model.set(d.id, .action($0)) }
                        .disabled(!model.isEnabled(state))
                }
            case .textList: AppList(model: model, state: state)
            case .postureRules: PostureRuleEditor(model: model, state: state)
            case .usageMap, .gestureBindings, .curve, .readout:
                LabeledContent(name, value: state.value?.description ?? "—")
            }
            if d.kind.form != .integer { NoteLine(model: model, state: state) }
        }
        .help(d.detail)
    }
}

/// The settings of a pane that no section of its own shows, with the control their kind calls for.
struct OtherSettings: View {
    let model: AppModel
    let pane: AcePane
    var body: some View {
        if let more = model.sections(pane).first(where: { $0.id == "more" }) {
            Section(more.title) {
                ForEach(more.settings.compactMap { model.state($0) }, id: \.descriptor.id) { SettingControl(model: model, state: $0) }
            }
        }
    }
}

/// A device's state: rows of aced's status report, read while the pane is open.
struct DeviceState: View {
    let model: AppModel
    let viewer: String
    let ids: [String]
    var body: some View {
        Group {
            if model.status == nil {
                Text(model.statusError ?? "Reading the device…").foregroundStyle(.secondary)
            }
            ForEach(model.deviceItems(ids), id: \.id) { StatusRow(model: model, item: $0) }
        }
        .onAppear { model.showStatus(viewer, true) }
        .onDisappear { model.showStatus(viewer, false) }
    }
}

enum Apps {
    static func name(_ bundle: String) -> String? {
        NSWorkspace.shared.urlForApplication(withBundleIdentifier: bundle)
            .map { FileManager.default.displayName(atPath: $0.path).replacingOccurrences(of: ".app", with: "") }
    }
    static func icon(_ bundle: String) -> NSImage? {
        NSWorkspace.shared.urlForApplication(withBundleIdentifier: bundle).map { NSWorkspace.shared.icon(forFile: $0.path) }
    }
    /// The owner picks an app; its bundle identifier, or nil.
    static func choose() -> String? {
        let panel = NSOpenPanel()
        panel.directoryURL = URL(fileURLWithPath: "/Applications")
        panel.allowedContentTypes = [.application]
        panel.allowsMultipleSelection = false
        panel.prompt = "Choose"
        guard panel.runModal() == .OK, let url = panel.url else { return nil }
        return Bundle(url: url)?.bundleIdentifier
    }
    static func chooseScript() -> String? {
        let panel = NSOpenPanel()
        panel.allowsMultipleSelection = false
        panel.canChooseDirectories = false
        panel.prompt = "Choose"
        return panel.runModal() == .OK ? panel.url?.path : nil
    }
}

/// A list of apps (#640 RawTouchApps): each with its icon and name, and a button that adds one from a file chooser.
struct AppList: View {
    let model: AppModel
    let state: SettingState

    var body: some View {
        let id = state.descriptor.id
        let items = model.listItems(state)
        VStack(alignment: .leading, spacing: 6) {
            HStack {
                Text(state.descriptor.title)
                Spacer()
                Button("Add an App…") { if let b = Apps.choose() { model.addListItem(id, b) } }
                    .disabled(!model.isEnabled(state))
            }
            if items.isEmpty { Text("No apps").foregroundStyle(.secondary) }
            ForEach(Array(items.enumerated()), id: \.offset) { i, item in
                HStack {
                    if let icon = Apps.icon(item) { Image(nsImage: icon).resizable().frame(width: 18, height: 18) }
                    Text(Apps.name(item) ?? item)
                    Spacer()
                    Button { model.removeListItem(id, at: i) } label: { Image(systemName: "minus.circle") }
                        .buttonStyle(.borderless).help("Remove").disabled(!model.isEnabled(state))
                }
            }
        }
    }
}

/// Receives key presses in Ace's own window while a recorder or "Press a key" listens;
/// the events are swallowed so the press does nothing else.
final class KeyMonitor {
    private var token: Any?
    /// A key with the modifiers held, a modifier key or Caps Lock by itself, or a media key (NX_KEYTYPE).
    enum Press { case key(UInt16, [String]), modifier(UInt16), media(Int) }

    func start(_ handler: @escaping (Press) -> Void) {
        stop()
        token = NSEvent.addLocalMonitorForEvents(matching: [.keyDown, .flagsChanged, .systemDefined]) { event in
            switch event.type {
            case .keyDown:
                handler(.key(event.keyCode, Self.names(event.modifierFlags))); return nil
            case .flagsChanged:
                // A modifier or Caps Lock going down names the key; its release is ignored.
                let down = !event.modifierFlags.intersection([.shift, .control, .option, .command, .capsLock]).isEmpty
                if down { handler(.modifier(event.keyCode)) }
                return nil
            case .systemDefined where event.subtype.rawValue == 8:
                let type = (event.data1 & 0xFFFF0000) >> 16, state = (event.data1 & 0xFF00) >> 8
                if state == 0x0A { handler(.media(type)) }
                return nil
            default: return event
            }
        }
    }

    func stop() {
        if let token { NSEvent.removeMonitor(token) }
        token = nil
    }

    static func names(_ flags: NSEvent.ModifierFlags) -> [String] {
        [flags.contains(.control) ? "control" : nil, flags.contains(.option) ? "option" : nil,
         flags.contains(.shift) ? "shift" : nil, flags.contains(.command) ? "command" : nil].compactMap { $0 }
    }

    deinit { stop() }
}
