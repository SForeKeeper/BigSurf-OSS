// SPDX-License-Identifier: BSD-3-Clause
// BigSurf Ace (Accessory Control Environment): an AppKit system-status-bar controller
// (`AceStatusBarController`) toggling the borderless Liquid Glass Quick Panel and Full-Screen
// Hardware Cockpit (`QuickPanelView.swift`, `QuickPanelWindow.swift`, also bound to the `ace-panel`
// gesture/hotkey action) plus a settings window with one pane per device (#935 `PaneLayout.swift`):
// the cover, the touchscreen, the pen, the display, the battery and the Surface,
// then the diagnostics, with a search over every setting. All values come from and
// go to aced (`AppModel`).
// With --display-test the process shows only that display test (#694) and quits.
// With --bluetooth-power get|on|off the process reads or sets Bluetooth controller power in a
// short-lived child and exits immediately so the resident agent holds no bluetoothd XPC client (#1041).
import AppKit
import Observation
import SwiftUI
import IOKit
import WidgetKit

/// A display test opened from the launch arguments closes its window before it
/// writes the after-close reading; the app must not quit then.
final class AceAppDelegate: NSObject, NSApplicationDelegate {
    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool { false }

    func applicationDidFinishLaunching(_ notification: Notification) {
        MainActor.assumeIsolated {
            AceStatusBarController.shared.applicationDidFinishLaunching()
        }
    }
}

/// Owns BigSurf Ace's `NSStatusItem` in the macOS system menu bar (#1054).
/// Not `SwiftUI.MenuBarExtra(.window)`, because `_NSPopoverWindow` forces a rectangular frosted
/// backdrop slab behind the entire root view, preventing transparent inter-tile gaps in Liquid Glass mode.
@MainActor
final class AceStatusBarController: NSObject {
    static let shared = AceStatusBarController()

    private var statusItem: NSStatusItem?
    private weak var model: AppModel?
    private var openSettingsAtLaunch = false
    private var launched = false
    private var widgetHeartbeatTask: Task<Void, Never>?
    private var lastHeartbeatAsleep: Bool?

    /// Backing `NSStatusBarWindow` for the status-bar button so `QuickPanelController`'s outside-click
    /// monitor lets status-bar clicks pass straight through to `statusItemClicked(_:)` without re-opening.
    var statusItemWindow: NSWindow? { statusItem?.button?.window }
    var statusItemScreenFrame: CGRect? { statusItem?.button?.window?.frame }

    func start(_ model: AppModel, openSettingsAtLaunch: Bool = false) {
        self.model = model
        self.openSettingsAtLaunch = openSettingsAtLaunch
        if launched {
            installIfNeeded()
        }
    }

    func applicationDidFinishLaunching() {
        launched = true
        installIfNeeded()
    }

    private func installIfNeeded() {
        guard model != nil else { return }
        if statusItem == nil {
            let item = NSStatusBar.system.statusItem(withLength: NSStatusItem.variableLength)
            if let button = item.button {
                button.target = self
                button.action = #selector(statusItemClicked(_:))
                button.sendAction(on: [.leftMouseUp])
            }
            statusItem = item
        }
        observeAndSync()
        if openSettingsAtLaunch {
            openSettingsAtLaunch = false
            QuickPanelController.shared.openSettings()
        }
    }

    @objc private func statusItemClicked(_ sender: NSStatusBarButton) {
        QuickPanelController.shared.toggleFromStatusItem(anchorWindow: sender.window)
    }

    private func observeAndSync() {
        guard let model else { return }
        let (hasPendingMark, pillText, asleep) = withObservationTracking {
            (model.field.shown != nil, model.menuBarPillText, model.screenAsleep)
        } onChange: { [weak self] in
            Task { @MainActor [weak self] in
                self?.observeAndSync()
            }
        }
        applyButtonState(hasPendingMark: hasPendingMark, pillText: pillText)
        syncWidgetHeartbeat(screenAsleep: asleep)
    }

    private func applyButtonState(hasPendingMark: Bool, pillText: String?) {
        guard let button = statusItem?.button else { return }
        let symbolName = hasPendingMark ? "exclamationmark.bubble" : "dial.medium"
        let image = NSImage(systemSymbolName: symbolName, accessibilityDescription: nil)
        image?.isTemplate = true
        button.image = image
        button.setAccessibilityLabel(hasPendingMark ? "BigSurf Ace: one pending mark" : "BigSurf Ace")

        if let pillText, !pillText.isEmpty {
            button.font = NSFont.monospacedSystemFont(ofSize: 11.5, weight: .medium)
            button.imagePosition = .imageLeading
            button.title = " " + pillText
        } else {
            button.title = ""
            button.imagePosition = .imageOnly
        }
    }

    /// Lit-only 15 s Desktop Widget snapshot heartbeat when no continuous watch is active;
    /// cancels immediately on `screensDidSleepNotification` so dark standby runs zero timers (#1041).
    private func syncWidgetHeartbeat(screenAsleep: Bool) {
        guard let model else { return }
        if screenAsleep || model.widgetSnapshotURL == nil {
            widgetHeartbeatTask?.cancel()
            widgetHeartbeatTask = nil
            lastHeartbeatAsleep = screenAsleep
            return
        }
        guard widgetHeartbeatTask == nil || lastHeartbeatAsleep == true else { return }
        lastHeartbeatAsleep = false
        widgetHeartbeatTask?.cancel()
        widgetHeartbeatTask = Task { @MainActor [weak self, weak model] in
            guard let model, !model.screenAsleep, model.widgetSnapshotURL != nil else { return }
            model.refreshStatusOnceForWidget()
            while !Task.isCancelled {
                try? await Task.sleep(for: .seconds(AppModel.defaultWidgetSnapshotInterval))
                guard !Task.isCancelled, !model.screenAsleep else { return }
                model.refreshStatusOnceForWidget()
            }
            if !Task.isCancelled {
                self?.widgetHeartbeatTask = nil
            }
        }
    }
}

@main
struct AceApp: App {
    @NSApplicationDelegateAdaptor(AceAppDelegate.self) private var delegate
    @State private var model: AppModel
    private let openSettingsAtLaunch: Bool
    private let firstPane: AcePane
    private let displayTestOnly: Bool

    init() {
        let rawArgs = CommandLine.arguments
        if rawArgs.count >= 2, rawArgs[1] == "--bluetooth-power" {
            let mode = rawArgs.count >= 3 ? rawArgs[2] : ""
            let out = BluetoothPowerHelper.run(mode: mode)
            FileHandle.standardOutput.write(Data((out + "\n").utf8))
            exit(0)
        }

        let launchTest: DisplayTestOptions?
        do { launchTest = try DisplayTestOptions.parse(Array(rawArgs.dropFirst())) } catch {
            FileHandle.standardError.write(Data("BigSurf Ace: \((error as? DisplayTestOptions.Invalid)?.message ?? "\(error)")\n".utf8))
            exit(2)
        }
        displayTestOnly = launchTest != nil
        if let launchTest {
            _model = State(initialValue: AppModel.live())
            openSettingsAtLaunch = false
            firstPane = .cover
            Task { @MainActor in DisplayTestController.shared.runFromLaunch(launchTest) }
            return
        }
        let dev = DevHooks.fromArguments()
        let model = dev?.model ?? AppModel.live(system: LiveSystemControls(), hecate: LiveHecateControls())
        model.widgetSnapshotURL = WidgetSnapshot.defaultFileURL()
        model.widgetIntentURL = WidgetIntentCommand.defaultFileURL()
        // Throttle periodic telemetry timeline reloads to at most once per 60 s so `chronod` stays quiet,
        // while still reloading immediately after an explicit user or widget action.
        var lastTimelineReloadUptime: Double?
        model.onWidgetSnapshotWritten = { [weak model] in
            let now = ProcessInfo.processInfo.systemUptime
            let forced = model?.lastWidgetSnapshotForced ?? false
            if !forced, let last = lastTimelineReloadUptime, now - last < 60.0 {
                return
            }
            lastTimelineReloadUptime = now
            WidgetCenter.shared.reloadAllTimelines()
        }
        model.startWidgetIntentObserver()
        _ = model.consumeWidgetIntentFile()
        openSettingsAtLaunch = dev?.openSettings ?? false
        firstPane = dev?.pane ?? .cover
        // Pause all status watches and telemetry ring recording across display sleep so aced and the UI
        // run zero timers during dark standby (#1041). Visible panels poll macOS and Hecate controls via
        // `QuickPanelView`'s `.task(id: active)` only while onscreen and lit.
        let workspaceCenter = NSWorkspace.shared.notificationCenter
        workspaceCenter.addObserver(forName: NSWorkspace.screensDidSleepNotification, object: nil, queue: .main) { _ in
            model.setScreenAsleep(true)
        }
        workspaceCenter.addObserver(forName: NSWorkspace.screensDidWakeNotification, object: nil, queue: .main) { _ in
            model.setScreenAsleep(false)
        }
        model.connect()
        dev?.run(model)
        FieldHotKeyRegistrar.shared.start(model)
        ControllerButtons.shared.start(model)
        QuickPanelController.shared.start(model)
        AceStatusBarController.shared.start(model, openSettingsAtLaunch: openSettingsAtLaunch)
        _model = State(initialValue: model)
    }

    var body: some Scene {
        Window("BigSurf Ace", id: "settings") {
            SettingsWindow(model: model, first: firstPane)
        }
        .defaultSize(width: 860, height: 640)
        .defaultLaunchBehavior(openSettingsAtLaunch ? .presented : .suppressed)
    }
}

struct ConnectionBanner: View {
    let model: AppModel
    var body: some View {
        switch model.connection {
        case .connected: EmptyView()
        case .connecting: Label("Connecting to aced…", systemImage: "hourglass").foregroundStyle(.secondary)
        case .failed(let why): Label(why, systemImage: "exclamationmark.triangle").foregroundStyle(.orange)
        }
    }
}

/// Posture rules (#640): one row per rule with a remove button, and posture,
/// setting and value pickers that add one.
struct PostureRuleEditor: View {
    let model: AppModel
    let state: SettingState
    @State private var posture = "tablet"
    @State private var setting = ""
    @State private var value = ""

    /// The value picker's tags: a choice's ids, or "on"/"off" for a switch.
    private func values(_ d: SettingDescriptor) -> [Choice] {
        d.kind.form == .toggle ? [Choice("on", "On"), Choice("off", "Off")] : d.kind.choices ?? []
    }

    var body: some View {
        let id = state.descriptor.id
        let rules = model.postureRules(state)
        let target = model.state(setting)?.descriptor
        VStack(alignment: .leading, spacing: 6) {
            if rules.isEmpty { Text("No rules").foregroundStyle(.secondary) }
            ForEach(Array(rules.enumerated()), id: \.offset) { i, rule in
                HStack {
                    Text(model.postureRuleLine(rule))
                    Spacer()
                    Button { model.removePostureRule(id, at: i) } label: { Image(systemName: "minus.circle") }
                        .buttonStyle(.borderless).help("Remove")
                }
            }
            HStack {
                Picker("When", selection: $posture) {
                    ForEach(PostureRule.postures, id: \.self) { Text($0.capitalized).tag($0) }
                }
                Picker("Set", selection: $setting) {
                    Text("Choose a setting").tag("")
                    ForEach(model.postureTargets, id: \.descriptor.id) { Text($0.descriptor.title).tag($0.descriptor.id) }
                }
                .onChange(of: setting) { value = "" }
                Picker("To", selection: $value) {
                    Text("Choose a value").tag("")
                    if let target { ForEach(values(target), id: \.id) { Text($0.title).tag($0.id) } }
                }
                Button("Add") {
                    guard let target else { return }
                    let v: SettingValue = target.kind.form == .toggle ? .bool(value == "on") : .choice(value)
                    model.addPostureRule(id, PostureRule(posture: posture, setting: setting, value: v)) {
                        if $0 == nil { setting = ""; value = "" }
                    }
                }
                .disabled(target == nil || value.isEmpty)
            }
        }
    }
}

struct ActionRow: View {
    let model: AppModel
    let action: ActionDescriptor
    var button = "Start"

    var body: some View {
        VStack(alignment: .leading, spacing: 3) {
            LabeledContent(action.title) {
                Button(button) { model.perform(action.id) }.disabled(!model.isEnabled(action))
            }
            if let line = model.actionLine(action) {
                Text(line).font(.caption).foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true)
            }
        }
        .help(action.detail)
        .onAppear { model.refreshActions() }
    }
}

struct SettingsWindow: View {
    let model: AppModel
    let first: AcePane
    @State private var selection: AcePane?
    @State private var query = ""
    @State private var test = DisplayTestController.shared
    @State private var nav = QuickPanelController.shared.navigation

    var body: some View {
        NavigationSplitView {
            List(selection: $selection) {
                if query.trimmingCharacters(in: .whitespaces).isEmpty {
                    Section("Devices") { ForEach(AcePane.devices, id: \.self) { Label($0.title, systemImage: $0.symbol).tag($0) } }
                    Section("Diagnostics") { ForEach(AcePane.diagnostics, id: \.self) { Label($0.title, systemImage: $0.symbol).tag($0) } }
                } else {
                    let hits = PaneLayout.search(query, settings: model.settings.map { $0.descriptor }, actions: model.actions)
                    if hits.isEmpty { Text("No setting matches “\(query)”").foregroundStyle(.secondary) }
                    ForEach(Array(hits.enumerated()), id: \.offset) { _, hit in
                        Button { selection = hit.pane; query = "" } label: {
                            VStack(alignment: .leading, spacing: 1) {
                                Text(hit.title)
                                Text(hit.id == nil ? "Pane" : hit.pane.title + (hit.section.isEmpty ? "" : " › " + hit.section))
                                    .font(.caption).foregroundStyle(.secondary)
                            }
                            .contentShape(Rectangle())
                        }
                        .buttonStyle(.plain)
                    }
                }
            }
            .searchable(text: $query, placement: .sidebar, prompt: "Search")
            .navigationSplitViewColumnWidth(min: 200, ideal: 220)
        } detail: {
            let pane = selection ?? first
            Form {
                if pane != .displayTest && model.connection != .connected { Section { ConnectionBanner(model: model) } }
                switch pane {
                case .cover: CoverSections(model: model)
                case .touchscreen: TouchscreenSections(model: model)
                case .pen: PenSections(model: model)
                case .controller: ControllerSections(model: model)
                case .display: DisplaySections(model: model) { selection = .displayTest }
                case .ipad: HecateSections(model: model)
                case .battery: BatterySections(model: model)
                case .system: SurfaceSections(model: model)
                case .problems: ProblemSections(model: model)
                case .status: StatusSections(model: model)
                case .displayTest: DisplayTestSections()
                case .speakerTest: SpeakerTestSection()
                }
                if pane != .displayTest && model.fileStatus != "ok" && !model.fileStatus.isEmpty {
                    Section { Text("Settings file: " + model.fileStatus).font(.caption).foregroundStyle(.orange) }
                }
            }
            .formStyle(.grouped)
            .navigationTitle(pane.title)
        }
        .onAppear {
            if let req = nav.requestedPane {
                selection = req
                nav.requestedPane = nil
            } else if selection == nil {
                selection = first
            }
        }
        .onChange(of: test.paneRequests) { selection = .displayTest }
        .onChange(of: nav.requestCount) {
            if let req = nav.requestedPane {
                selection = req
                nav.requestedPane = nil
            }
        }
    }
}

/// #882 the Problem Reports pane's "Mark a problem" row and, once the quiet period after a mark is over,
/// the pending mark's category and note (FieldMarkModel).
struct FieldMarkRows: View {
    let model: AppModel
    let via: String
    @State private var category = ""
    @State private var note = ""

    var body: some View {
        let field = model.field!
        let mark = model.actions.first { $0.id == ActionCatalog.fieldMark }
        VStack(alignment: .leading, spacing: 3) {
            LabeledContent("Mark a problem") {
                Button("Mark") { field.mark(via: via) }
                    .disabled(model.connection != .connected || mark?.available != true)
            }
            if let line = field.line ?? mark?.unavailableReason {
                Text(line).font(.caption).foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true)
            }
        }
        .help(mark?.detail ?? "")
        if let p = field.shown {
            VStack(alignment: .leading, spacing: 6) {
                Text("What happened at \(p.run)?").font(.callout)
                Picker("Kind", selection: $category) {
                    Text("Not chosen").tag("")
                    ForEach(FieldMark.categories, id: \.self) { Text($0.capitalized).tag($0) }
                }
                TextField("In a few words", text: $note)
                HStack {
                    if let left = field.remaining {
                        Text("\(Int(left / 60) + 1) min left").font(.caption).foregroundStyle(.secondary)
                    }
                    Spacer()
                    Button("Discard") { field.dismiss(); category = ""; note = "" }
                    Button("Save") { field.annotate(category: category, note: note) { e in if e == nil { category = ""; note = "" } } }
                        .disabled(category.isEmpty && note.trimmingCharacters(in: .whitespaces).isEmpty)
                }
            }
        }
    }
}
