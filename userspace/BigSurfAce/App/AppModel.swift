// SPDX-License-Identifier: BSD-3-Clause
// The app's view model: the settings aced lists, grouped into panes, with
// what each row may do and the line shown under it. Every change goes to aced;
// the row shows the new value while the request is in flight and returns to
// the previous one if aced refuses it. No SwiftUI here, so it is host-tested.
import Foundation
import Observation
import notify

public protocol AceDaemon: AnyObject {
    func start(onEvent: @escaping (Event) -> Void, onClose: @escaping (WireError) -> Void)
    func send(_ request: Request, completion: @escaping (Result<Reply, WireError>) -> Void)
}

extension AceClient: AceDaemon {}

@Observable
public final class AppModel {
    public enum Connection: Equatable { case connecting, connected, failed(String) }
    public static let reconnectDelay = 2.0

    public private(set) var connection: Connection = .connecting
    public private(set) var settings: [SettingState] = []
    public private(set) var fileStatus = ""
    public private(set) var inFlight: Set<String> = []
    public private(set) var errors: [String: String] = [:]
    /// The last status report aced sent; kept while the connection is down.
    public private(set) var status: StatusReport?
    public private(set) var statusError: String?
    /// One-shot actions as aced last listed them.
    public private(set) var actions: [ActionDescriptor] = []
    public private(set) var performing: Set<String> = []
    /// The line under an action: its last result.
    public private(set) var actionResults: [String: String] = [:]
    /// The Dock and Stage Manager layout the gestures follow, as aced last reported it.
    public private(set) var layout = SystemLayout.fallback
    /// macOS's Low Power Mode (aced holds the saver mode while it is on); read at
    /// connect and on NSProcessInfoPowerStateDidChange.
    public private(set) var systemLowPower = false
    /// macOS's own controls as last read (, SystemControls.swift). Not a setting of Ace's: a control the
    /// user moves shows its new value here at once, and the next reading replaces it with what macOS holds.
    public private(set) var system = SystemState()
    /// Why aced's last write of a macOS battery setting failed, by control id; cleared by the next write.
    public private(set) var systemErrors: [String: String] = [:]
    /// Hecate iPad-display state read from the user-session host_control Unix socket.
    public private(set) var hecate = HecateState()
    public private(set) var hecateError: String?
    /// Fixed-capacity 120-sample telemetry history across hardware domains, gated on screen sleep.
    public let telemetry = TelemetryHistoryModel()
    /// Customizable Quick Panel / Cockpit tile layout, presets, expansion mode, and menu-bar pills.
    public let tileLayout: TileLayoutModel
    /// Optional App Group file URL updated atomically while lit and on control toggles for Desktop Widgets.
    @ObservationIgnored public var widgetSnapshotURL: URL?
    /// Optional App Group command file URL written by `BigSurfAceWidgets.appex` before posting `org.bigsurf.ace.widget-intent`.
    /// Defaults to `widget-intent.json` beside `widgetSnapshotURL` when unset.
    @ObservationIgnored public var widgetIntentURL: URL?
    /// Invoked whenever `writeWidgetSnapshotIfNeeded` persists a new snapshot while the display is lit
    /// (`AceApp` wires this to `WidgetCenter.shared.reloadAllTimelines()`).
    @ObservationIgnored public var onWidgetSnapshotWritten: (() -> Void)?
    /// Minimum seconds between periodic telemetry-driven `WidgetSnapshot` disk writes (`15.0` s in `live()`).
    /// Control toggles bypass this throttle and write immediately when changed.
    @ObservationIgnored public var widgetSnapshotMinInterval: Double = 0
    @ObservationIgnored public private(set) var widgetSnapshotWriteCount = 0
    /// True when the latest `onWidgetSnapshotWritten` callback came from an explicit user or widget action.
    @ObservationIgnored public private(set) var lastWidgetSnapshotForced = false
    @ObservationIgnored private var lastWidgetSnapshotWriteAt: Double?
    @ObservationIgnored private var lastWrittenWidgetSnapshot: WidgetSnapshot?
    @ObservationIgnored private var needsWidgetSnapshotReconcile = false
    @ObservationIgnored private var widgetIntentObserver: NSObjectProtocol?
    @ObservationIgnored private var widgetIntentNotifyToken: Int32 = NOTIFY_TOKEN_INVALID
    @ObservationIgnored private var lastConsumedWidgetIntentID: String?
    @ObservationIgnored private var pendingWidgetIntentCommand: WidgetIntentCommand?

    public static let menuBarPillsViewer = "menubar-pills"
    public static let defaultWidgetSnapshotInterval = 15.0

    @ObservationIgnored private let makeDaemon: () -> AceDaemon
    @ObservationIgnored private let deliver: (@escaping () -> Void) -> Void
    @ObservationIgnored private let after: (Double, @escaping () -> Void) -> Void
    @ObservationIgnored private let now: () -> Double
    @ObservationIgnored private var daemon: AceDaemon?
    @ObservationIgnored private var generation = 0
    /// Events for a setting whose set is in flight, applied if the set fails.
    @ObservationIgnored private var deferred: [String: SettingState] = [:]
    /// Views showing status values, keyed by viewer name to requested cadence (nil = default 5 s).
    @ObservationIgnored private var statusViewers: [String: Double?] = [:]
    @ObservationIgnored private var statusWatching = false
    @ObservationIgnored private var statusWatchedInterval: Double? = nil
    @ObservationIgnored private let readLowPower: () -> Bool
    @ObservationIgnored private var lowPowerObserver: NSObjectProtocol?
    /// nil in a model with no macOS controls (the display test's launch).
    @ObservationIgnored private let systemControls: SystemControlling?
    /// nil in tests or launches without local Hecate host controls.
    @ObservationIgnored private let hecateControls: HecateControlling?
    /// Counts the user's changes to macOS controls. A reading asked for before the latest change is dropped
    /// when it arrives, so a slider being dragged is never drawn back to an older value.
    @ObservationIgnored private var systemWrites = 0

    /// Ace S12 the touchscreen mode the panel's Touch switch returns to (QuickPanel.swift).
    @ObservationIgnored public var touchModeMemory = QuickMemory.defaults

    /// The owner's mark and its pending note.
    @ObservationIgnored public private(set) var field: FieldMarkModel!

    /// `deliver` moves daemon and system callbacks to the UI thread; `after` schedules a reconnect there; `now` is
    /// uptime; `system` is macOS behind the panel's system controls. Nothing is read from it until refreshSystem().
    public init(makeDaemon: @escaping () -> AceDaemon, deliver: @escaping (@escaping () -> Void) -> Void,
                after: @escaping (Double, @escaping () -> Void) -> Void,
                now: @escaping () -> Double = { ProcessInfo.processInfo.systemUptime },
                lowPowerMode: @escaping () -> Bool = { ProcessInfo.processInfo.isLowPowerModeEnabled },
                system: SystemControlling? = nil,
                hecate: HecateControlling? = nil,
                tileStore: TileLayoutStore? = nil) {
        self.makeDaemon = makeDaemon; self.deliver = deliver; self.after = after; self.now = now
        self.readLowPower = lowPowerMode
        self.systemControls = system
        self.hecateControls = hecate
        let resolvedStore = tileStore ?? TileLayoutStore(
            defaults: UserDefaults(suiteName: "org.bigsurf.ace.ephemeral.\(UUID().uuidString)")!
        )
        self.tileLayout = TileLayoutModel(store: resolvedStore)
        field = FieldMarkModel(perform: { [weak self] id, arguments, done in
            guard let self else { done(.failure(WireError(.transport, "no app model"))); return }
            self.perform(id, arguments: arguments, done: done)
        }, now: now, after: after)
        field.onQuietWindowChanged = { [weak self] _ in self?.syncStatusWatch() }
        system?.onChange = { [weak self] in self?.deliver { self?.refreshSystem() } }
        hecate?.onChange = { [weak self] in self?.deliver { self?.refreshHecate() } }
        telemetry.onScreenSleepChanged = { [weak self] _ in self?.syncStatusWatch() }
        tileLayout.onChange = { [weak self] in self?.syncMenuBarPillWatch() }
        if tileLayout.pills.anyEnabled {
            statusViewers[Self.menuBarPillsViewer] = StatusWatch.pillInterval
        }
    }

    deinit {
        if widgetIntentNotifyToken != NOTIFY_TOKEN_INVALID {
            notify_cancel(widgetIntentNotifyToken)
        }
        if let widgetIntentObserver {
            DistributedNotificationCenter.default().removeObserver(widgetIntentObserver)
        }
        if let lowPowerObserver {
            NotificationCenter.default.removeObserver(lowPowerObserver)
        }
    }

    public static func live(_ makeDaemon: @escaping () -> AceDaemon = { AceClient() },
                            system: SystemControlling? = nil,
                            hecate: HecateControlling? = nil) -> AppModel {
        let m = AppModel(makeDaemon: makeDaemon, deliver: { DispatchQueue.main.async(execute: $0) },
                         after: { s, b in DispatchQueue.main.asyncAfter(deadline: .now() + s, execute: b) },
                         system: system, hecate: hecate,
                         tileStore: TileLayoutStore(defaults: .standard))
        m.widgetSnapshotMinInterval = defaultWidgetSnapshotInterval
        return m
    }

    // MARK: Hecate iPad Display

    /// Reads Hecate's status from the user-session Unix control socket without mutating host state.
    public func refreshHecate() {
        guard let hecateControls, !telemetry.screenAsleep, !field.inQuietWindow else { return }
        hecateControls.read { [weak self] reading in
            self?.deliver {
                guard let self, !self.telemetry.screenAsleep, !self.field.inQuietWindow else { return }
                if reading != self.hecate {
                    self.hecate = reading
                    self.writeWidgetSnapshotIfNeeded(force: true)
                } else if self.needsWidgetSnapshotReconcile {
                    self.writeWidgetSnapshotIfNeeded(force: true)
                }
            }
        }
    }

    /// Applies one Hecate host action off the main thread, surfaces any refusal on `hecateError`,
    /// and re-reads live host state afterwards.
    public func hecateApply(_ change: HecateChange, done: ((Result<Void, HecateError>) -> Void)? = nil) {
        guard let hecateControls else {
            done?(.failure(HecateError("Hecate controls are unavailable.")))
            return
        }
        hecateError = nil
        hecateControls.apply(change) { [weak self] result in
            self?.deliver {
                guard let self else { return }
                if case .failure(let error) = result { self.hecateError = error.message }
                done?(result)
                self.refreshHecate()
            }
        }
    }

    // MARK: macOS controls

    /// Reads macOS's controls again: the app started, a panel opened or is still shown, macOS reported a change,
    /// or a write finished.
    /// On the UI thread; the reading arrives later through `deliver`. It writes nothing to macOS.
    public func refreshSystem() {
        guard let systemControls, !telemetry.screenAsleep, !field.inQuietWindow else { return }
        let asked = systemWrites
        systemControls.read { [weak self] reading in self?.deliver { self?.takeSystem(reading, asked) } }
    }

    private func takeSystem(_ reading: SystemState, _ asked: Int) {
        guard !field.inQuietWindow, asked == systemWrites, reading != system else { return }
        system = reading
    }

    /// A change the user made on a control the app writes itself: `show` puts the new value in `system` now, the
    /// backend makes the change, and its reading afterwards is what stays.
    func systemApply(_ change: SystemChange, _ show: (inout SystemState) -> Void) {
        guard let systemControls else { return }
        systemWrites += 1
        let asked = systemWrites
        show(&system)
        systemControls.apply(change) { [weak self] reading in self?.deliver { self?.takeSystem(reading, asked) } }
    }

    /// A change the user made to one of macOS's battery settings, which only root may write: aced performs it
    /// (ActionCatalog.powerSetting) and the reading afterwards says what macOS holds, whether or not aced could.
    /// A reading that arrives while aced is still writing (the panel's own two-second one) shows the old value
    /// until that one.
    func systemPower(_ control: SystemControl, _ setting: SystemPower.Setting, _ values: [SystemPower.Source: Bool],
                     _ show: (inout SystemState) -> Void) {
        guard !values.isEmpty else { return }
        systemAced(control, ActionCatalog.powerSetting, SystemPower.arguments(setting, values), show)
    }

    /// A system control's change that aced makes with action `id`: `show` puts it in `system` now, a refusal is the
    /// control's note, and the reading afterwards is what stays.
    func systemAced(_ control: SystemControl, _ id: String, _ arguments: [String: String], _ show: (inout SystemState) -> Void) {
        systemWrites += 1
        show(&system)
        systemErrors[control.rawValue] = nil
        perform(id, arguments: arguments) { [weak self] result in
            guard let self else { return }
            if case .failure(let error) = result { self.systemErrors[control.rawValue] = error.message }
            self.refreshSystem()
        }
    }

    // MARK: connection

    public func refreshLowPowerMode() {
        let on = readLowPower()
        if on != systemLowPower {
            systemLowPower = on
            writeWidgetSnapshotIfNeeded(force: true)
        }
    }

    public func connect() {
        refreshLowPowerMode()
        if lowPowerObserver == nil {
            lowPowerObserver = NotificationCenter.default.addObserver(
                forName: Notification.Name.NSProcessInfoPowerStateDidChange, object: nil, queue: nil) { [weak self] _ in
                // The per-source setting behind it is one of the panel's system controls.
                self?.deliver { self?.refreshLowPowerMode(); self?.refreshSystem() }
            }
        }
        generation += 1
        let current = generation
        connection = .connecting
        let d = makeDaemon()
        daemon = d
        d.start(onEvent: { [weak self] event in
            self?.deliver {
                guard let self, self.generation == current else { return }
                if let report = event.status { self.acceptStatusReport(report) }
                if let layout = event.layout { self.layout = layout }
                self.merge(event.changed)
            }
        }, onClose: { [weak self] error in
            self?.deliver { guard let self, self.generation == current else { return }; self.lost(error) }
        })
        d.send(Request(op: .subscribe)) { [weak self] result in
            self?.deliver {
                guard let self, self.generation == current else { return }
                switch result {
                case .success(let reply):
                    guard let snapshot = reply.snapshot else { return self.lost(WireError(.transport, "no snapshot")) }
                    self.settings = snapshot.settings
                    self.fileStatus = snapshot.file
                    self.actions = snapshot.actions ?? []
                    self.layout = snapshot.layout ?? .fallback
                    self.connection = .connected
                    self.syncStatusWatch()
                    if let pending = self.pendingWidgetIntentCommand {
                        self.pendingWidgetIntentCommand = nil
                        _ = self.applyWidgetIntentCommand(pending)
                    }
                case .failure(let error): self.lost(error)
                }
            }
        }
    }

    private func lost(_ error: WireError) {
        generation += 1          // drops replies and events of the dead connection
        daemon = nil
        inFlight = []
        performing = []
        deferred = [:]
        statusWatching = false
        statusWatchedInterval = nil
        connection = .failed(error.code == .transport ? "aced is not reachable" : error.message)
        // Authorisation failures wait for a new login, which restarts the app.
        if error.code == .transport { after(Self.reconnectDelay) { [weak self] in self?.connect() } }
    }

    private func merge(_ changed: [SettingState]) {
        guard !changed.isEmpty else { return }
        for s in changed {
            if let i = settings.firstIndex(where: { $0.descriptor.id == s.descriptor.id }) {
                // The reply to our own set brings the final state.
                if inFlight.contains(s.descriptor.id) { deferred[s.descriptor.id] = s } else { settings[i] = s }
            } else {
                settings.append(s)
            }
        }
        writeWidgetSnapshotIfNeeded(force: true)
    }

    // MARK: what the views show

    /// Every area with settings, and Status, which lists aced's status report.
    public var panes: [Area] {
        Area.allCases.filter { a in
            a == .status || settings.contains { $0.descriptor.area == a } || actions.contains { $0.area == a }
        }
    }
    public func settings(in area: Area) -> [SettingState] { settings.filter { $0.descriptor.area == area } }
    /// The settings aced flags as quick; the panel's controls are `quickModules` (QuickPanel.swift).
    public var quickSettings: [SettingState] { settings.filter { $0.descriptor.quick } }
    public func state(_ id: String) -> SettingState? { settings.first { $0.descriptor.id == id } }

    public func isEnabled(_ s: SettingState) -> Bool {
        s.descriptor.available && s.descriptor.kind.form != .readout && connection == .connected
            && !inFlight.contains(s.descriptor.id)
    }

    /// The line under a row: why it is unavailable, or what aced achieved.
    public func statusLine(_ s: SettingState) -> String {
        if let error = errors[s.descriptor.id] { return error }
        if let reason = s.descriptor.unavailableReason { return reason }
        if inFlight.contains(s.descriptor.id) { return "Applying…" }
        let detail = s.apply.detail.map { ": " + $0 } ?? ""
        switch s.apply.state {
        case .unavailable: return "Not available"
        case .notStored: return "Driver default"
        case .noDriver: return "Saved; applied when the driver starts" + detail
        case .applied: return "Applied"
        case .pending: return "Saved; the driver is not ready yet" + detail
        case .refused: return "The driver refused it" + detail
        case .bootArgument: return "Set by a boot argument" + detail
        case .engineDefault: return "Default" + detail
        case .held: return "Held by the power mode" + detail
        }
    }

    public func choiceID(_ s: SettingState) -> String {
        if case .choice(let id)? = s.value { return id }
        return ""
    }
    public func bool(_ s: SettingState) -> Bool {
        if case .bool(let b)? = s.value { return b }
        return false
    }
    public func integer(_ s: SettingState) -> Int {
        if case .integer(let n)? = s.value { return n }
        return s.descriptor.kind.minimum ?? 0
    }

    // MARK: changes

    /// Sends a change to aced. `completion` runs after the reply is applied.
    public func set(_ id: String, _ value: SettingValue, completion: ((WireError?) -> Void)? = nil) {
        guard let i = settings.firstIndex(where: { $0.descriptor.id == id }), isEnabled(settings[i]), let daemon else {
            completion?(WireError(.badRequest, "not editable now")); return
        }
        guard settings[i].value != value else { completion?(nil); return }
        if let reason = settings[i].descriptor.kind.validate(value) {
            completion?(WireError(.invalidValue, reason)); return
        }
        let previous = settings[i]
        settings[i].value = value
        inFlight.insert(id)
        errors[id] = nil
        writeWidgetSnapshotIfNeeded(force: true)
        let current = generation
        daemon.send(Request(op: .set, id: id, value: value)) { [weak self] result in
            self?.deliver {
                guard let self, self.generation == current else { completion?(WireError(.transport, "connection lost")); return }
                self.inFlight.remove(id)
                let latest = self.deferred.removeValue(forKey: id)
                guard let j = self.settings.firstIndex(where: { $0.descriptor.id == id }) else { completion?(nil); return }
                switch result {
                case .success(let reply):
                    if let state = reply.state { self.settings[j] = state }
                    self.writeWidgetSnapshotIfNeeded(force: true)
                    completion?(nil)
                case .failure(let error):
                    self.settings[j] = latest ?? previous
                    self.errors[id] = error.message
                    self.writeWidgetSnapshotIfNeeded(force: true)
                    completion?(error)
                }
            }
        }
    }

    /// the newest value for a control that changes while its last change is still on its
    /// way (a slider dragged, a gesture table edited live): the value in flight is followed by
    /// the latest one only, and the ones between are never sent.
    @ObservationIgnored private var queued: [String: SettingValue] = [:]

    public func setLatest(_ id: String, _ value: SettingValue) {
        guard inFlight.contains(id) else {
            queued[id] = nil
            set(id, value) { [weak self] _ in
                guard let self, let next = self.queued.removeValue(forKey: id) else { return }
                self.setLatest(id, next)
            }
            return
        }
        queued[id] = value
    }

    // MARK: key remapping

    public func remapPairs(_ s: SettingState) -> [UsagePair] {
        if case .usageMap(let pairs)? = s.value { return pairs }
        return []
    }

    /// Whether the active cover has sent Fn since it started; read from the
    /// status report, so the editor watches status while it is visible.
    public var fnKeyReported: Bool { status?.item(StatusIDs.fnKey)?.text == "reported" }

    /// The line under the Fn source choice when Fn is not offered.
    public var fnRemapLine: String? {
        if fnKeyReported { return nil }
        guard let item = status?.item(StatusIDs.fnKey) else { return nil }
        return item.unavailable.map { "Fn cannot be remapped: " + $0 } ?? "Press Fn once to remap it."
    }

    // MARK: bundle ID lists (RawTouchApps)

    public func listItems(_ s: SettingState) -> [String] {
        if case .textList(let items)? = s.value { return items }
        return []
    }

    /// Appends `item` (surrounding blanks trimmed) to the list setting `id`;
    /// aced validates it.
    public func addListItem(_ id: String, _ item: String, completion: ((WireError?) -> Void)? = nil) {
        guard let s = state(id) else { completion?(WireError(.badRequest, "no such setting")); return }
        let trimmed = item.trimmingCharacters(in: .whitespaces)
        guard !trimmed.isEmpty else { completion?(WireError(.invalidValue, "empty entry")); return }
        set(id, .textList(listItems(s) + [trimmed]), completion: completion)
    }

    public func removeListItem(_ id: String, at index: Int, completion: ((WireError?) -> Void)? = nil) {
        guard let s = state(id), listItems(s).indices.contains(index) else {
            completion?(WireError(.badRequest, "no such entry")); return
        }
        var items = listItems(s)
        items.remove(at: index)
        set(id, .textList(items), completion: completion)
    }

    // MARK: posture rules

    public func postureRules(_ s: SettingState) -> [PostureRule] {
        if case .postureRules(let rules)? = s.value { return rules }
        return []
    }

    /// The available settings a rule can set (switches and choices).
    public var postureTargets: [SettingState] {
        settings.filter { $0.descriptor.available && PostureRule.targets($0.descriptor) }
    }

    /// Adds a rule, replacing the posture's earlier rule for the same setting.
    public func addPostureRule(_ id: String, _ rule: PostureRule, completion: ((WireError?) -> Void)? = nil) {
        guard let s = state(id) else { completion?(WireError(.unknownSetting, id)); return }
        var rules = postureRules(s)
        if let i = rules.firstIndex(where: { $0.posture == rule.posture && $0.setting == rule.setting }) {
            rules[i] = rule
        } else {
            rules.append(rule)
        }
        set(id, .postureRules(rules), completion: completion)
    }

    public func removePostureRule(_ id: String, at index: Int, completion: ((WireError?) -> Void)? = nil) {
        guard let s = state(id), postureRules(s).indices.contains(index) else {
            completion?(WireError(.badRequest, "no such rule")); return
        }
        var rules = postureRules(s)
        rules.remove(at: index)
        set(id, .postureRules(rules), completion: completion)
    }

    /// "Tablet: Touchscreen mode → Direct pointer".
    public func postureRuleLine(_ rule: PostureRule) -> String {
        let d = state(rule.setting)?.descriptor ?? Catalog.descriptor(rule.setting)
        var value = rule.value.description
        if case .choice(let c) = rule.value, let title = d?.kind.choices?.first(where: { $0.id == c })?.title { value = title }
        return rule.posture.capitalized + ": " + (d?.title ?? rule.setting) + " → " + value
    }

    // MARK: gestures

    /// an action setting's value, "Nothing" while none is stored.
    public func action(_ s: SettingState) -> GestureAction {
        if case .action(let a)? = s.value { return a }
        return GestureAction("none")
    }

    public func gestureBindings(_ s: SettingState) -> [GestureBinding] {
        if case .gestureBindings(let list, _)? = s.value { return list }
        return []
    }

    /// the edges whose zones may overlap in the stored gestures.
    public func gestureOverlap(_ s: SettingState) -> [String] {
        if case .gestureBindings(_, let overlap)? = s.value { return overlap }
        return []
    }

    /// Whether the Window gestures preset in force is the windows one.
    public var windowsPreset: Bool { state("touch.shell-gestures").map(choiceID) == "windows" }

    /// The draft the editor opens with: the stored gestures, or the active preset's.
    public func gestureDraft() -> GestureDraft {
        let s = state(GestureBindings.settingID)
        return GestureDraft.seeded(s.map(gestureBindings) ?? [], overlap: s.map(gestureOverlap) ?? [], windows: windowsPreset)
    }

    /// Sends the table to aced, the newest one only while an earlier one is on its way (every
    /// edit applies at once); a refusal shows on the row and keeps the stored gestures.
    /// a hot-corner gesture on a corner macOS has set to the screen saver, display sleep or lock
    /// is refused here; aced leaves such a row out if the corner changes later.
    public func applyGestures(_ draft: GestureDraft) {
        if let p = GestureBindings.layoutProblem(draft.bindings, layout) {
            errors[GestureBindings.settingID] = p
            return
        }
        setLatest(GestureBindings.settingID, .gestureBindings(draft.bindings, overlap: draft.overlap))
    }

    /// The list the driver holds now: the stored or fallback gestures once aced has applied them.
    public var appliedGestures: [GestureBinding]? {
        guard let s = state(GestureBindings.settingID), s.apply.state == .applied, !inFlight.contains(s.descriptor.id)
        else { return nil }
        return gestureBindings(s)
    }

    /// The row `bigsurf-touch-keyboard --perform-row` runs for the draft's binding at
    /// `index`, or nil: only an agent row, and only while the draft is the applied table.
    public func testRow(_ draft: GestureDraft, at index: Int) -> Int? {
        draft.agentRow(at: index, applied: appliedGestures, layout)
    }

    // MARK: scrolling

    /// macOS's Natural scrolling switch (global com.apple.swipescrolldirection,
    /// absent = on), read for display only; Ace never writes it.
    public static func systemNaturalScrolling() -> Bool {
        CFPreferencesAppSynchronize(kCFPreferencesAnyApplication)
        return (CFPreferencesCopyAppValue("com.apple.swipescrolldirection" as CFString,
                                          kCFPreferencesAnyApplication) as? Bool) ?? true
    }

    // MARK: actions

    public func actions(in area: Area) -> [ActionDescriptor] { actions.filter { $0.area == area } }

    public func isEnabled(_ a: ActionDescriptor) -> Bool {
        a.available && connection == .connected && !performing.contains(a.id)
    }

    /// The line under an action: its last result, or why it is unavailable.
    public func actionLine(_ a: ActionDescriptor) -> String? {
        if performing.contains(a.id) { return "Working…" }
        return actionResults[a.id] ?? a.unavailableReason
    }

    /// Asks aced again which actions it can perform now (a pane appeared).
    public func refreshActions() {
        guard let daemon, connection == .connected else { return }
        let current = generation
        daemon.send(Request(op: .snapshot)) { [weak self] result in
            self?.deliver {
                guard let self, self.generation == current, case .success(let reply) = result,
                      let list = reply.snapshot?.actions else { return }
                self.actions = list
            }
        }
    }

    public func perform(_ id: String, completion: ((WireError?) -> Void)? = nil) {
        guard let a = actions.first(where: { $0.id == id }), isEnabled(a), let daemon else {
            completion?(WireError(.badRequest, "not available now")); return
        }
        performing.insert(id)
        actionResults[id] = nil
        let current = generation
        daemon.send(Request(op: .perform, id: id)) { [weak self] result in
            self?.deliver {
                guard let self, self.generation == current else { completion?(WireError(.transport, "connection lost")); return }
                self.performing.remove(id)
                switch result {
                case .success: self.actionResults[id] = "Done"; completion?(nil)
                case .failure(let error): self.actionResults[id] = error.message; completion?(error)
                }
                self.refreshActions()
            }
        }
    }

    /// An action with arguments and a result, unlisted ones included; `done` runs on the UI thread.
    /// Unlike `perform(_:)` it leaves the action rows as they are, so a mark redraws nothing.
    public func perform(_ id: String, arguments: [String: String],
                        done: @escaping (Result<[String: String], WireError>) -> Void) {
        guard let daemon, connection == .connected else {
            done(.failure(WireError(.transport, "aced is not connected"))); return
        }
        let current = generation
        daemon.send(Request(op: .perform, id: id, arguments: arguments)) { [weak self] result in
            self?.deliver {
                guard let self, self.generation == current else { done(.failure(WireError(.transport, "connection lost"))); return }
                switch result {
                case .success(let reply): done(.success(reply.result ?? [:]))
                case .failure(let e): done(.failure(e))
                }
            }
        }
    }

    /// The chord the app registers now: the stored setting, else `preference`, else the default.
    public func markHotKey(preference: String?) -> FieldHotKey? {
        var setting: String? = nil
        if let s = state(FieldHotKey.settingID), case .choice(let c)? = s.value { setting = c }
        return FieldHotKey.effective(setting: setting, preference: preference)
    }

    // MARK: status

    /// True while macOS displays are asleep; pauses all `aced` status watches and history recording.
    public var screenAsleep: Bool {
        get { telemetry.screenAsleep }
        set { telemetry.screenAsleep = newValue }
    }

    public func setScreenAsleep(_ asleep: Bool) {
        telemetry.screenAsleep = asleep
    }

    /// Registers or removes a status viewer with an optional cadence in seconds (nil = 5 s default).
    /// `aced` is watched at `min(intervals)` only while at least one viewer is visible, `!screenAsleep`,
    /// and `!field.inQuietWindow`.
    public func showStatus(_ viewer: String, _ visible: Bool, interval: Double? = nil) {
        if visible {
            statusViewers[viewer] = interval
        } else {
            statusViewers.removeValue(forKey: viewer)
        }
        syncStatusWatch()
    }

    private var desiredWatchInterval: Double? {
        guard !statusViewers.isEmpty else { return nil }
        if statusViewers.values.allSatisfy({ $0 == nil }) { return nil }
        return statusViewers.values.map { StatusWatch.clamp($0) }.min()
    }

    private func syncStatusWatch() {
        guard connection == .connected else { return }
        let shouldWatch = !statusViewers.isEmpty && !telemetry.screenAsleep && !field.inQuietWindow
        if !shouldWatch {
            guard statusWatching else { return }
            statusWatching = false
            statusWatchedInterval = nil
            sendStatus(Request(op: .unwatchStatus))
            return
        }
        let target = desiredWatchInterval
        guard !statusWatching || statusWatchedInterval != target else { return }
        statusWatching = true
        statusWatchedInterval = target
        sendStatus(Request(op: .watchStatus, interval: target))
    }

    private func sendStatus(_ request: Request) {
        guard let daemon else { return }
        let current = generation
        daemon.send(request) { [weak self] result in
            self?.deliver {
                guard let self, self.generation == current else { return }
                switch result {
                case .success(let reply):
                    if let report = reply.status { self.acceptStatusReport(report) }
                case .failure(let error):
                    self.statusError = error.message
                }
            }
        }
    }

    /// Synchronizes the `2.0 s` menu-bar telemetry pill watcher with `tileLayout.pills`.
    /// Registers `"menubar-pills"` only when at least one pill is enabled; `syncStatusWatch()`
    /// drops the `aced` watch immediately whenever `screenAsleep == true`.
    public func syncMenuBarPillWatch() {
        if tileLayout.pills.anyEnabled {
            showStatus(Self.menuBarPillsViewer, true, interval: StatusWatch.pillInterval)
        } else {
            showStatus(Self.menuBarPillsViewer, false)
        }
    }

    /// Compact live pill string (`"6.2W · 43°C"`) for `AceStatusBarController`, or `nil` when disabled or asleep.
    public var menuBarPillText: String? {
        guard !telemetry.screenAsleep else { return nil }
        return tileLayout.pills.format(report: status)
    }

    /// Requests one lit-only status reading for Desktop Widget snapshots when no continuous watch is active.
    public func refreshStatusOnceForWidget() {
        guard widgetSnapshotURL != nil,
              connection == .connected,
              !statusWatching,
              !telemetry.screenAsleep,
              !field.inQuietWindow else { return }
        sendStatus(Request(op: .status))
    }

    private func acceptStatusReport(_ report: StatusReport) {
        guard !field.inQuietWindow else { return }
        status = report
        statusError = nil
        guard !telemetry.screenAsleep else { return }
        telemetry.record(report)
        writeWidgetSnapshotIfNeeded(force: false, reportTimestamp: report.collected)
    }

    /// Atomically writes `WidgetSnapshot` to `widgetSnapshotURL` when `!screenAsleep`, changed,
    /// and either `force == true` (control toggle) or `widgetSnapshotMinInterval` has elapsed,
    /// then notifies `onWidgetSnapshotWritten` so `AceApp` reloads `WidgetCenter` timelines while lit.
    @discardableResult
    public func writeWidgetSnapshotIfNeeded(force: Bool, reportTimestamp: Double? = nil) -> Bool {
        guard let url = widgetSnapshotURL, !telemetry.screenAsleep, !field.inQuietWindow else {
            return false
        }
        let stamp = reportTimestamp.flatMap { $0 > 0 ? $0 : nil } ?? status?.collected ?? now()
        if !force, !needsWidgetSnapshotReconcile, widgetSnapshotMinInterval > 0, let last = lastWidgetSnapshotWriteAt,
           abs(stamp - last) < widgetSnapshotMinInterval {
            return false
        }
        let candidate = widgetSnapshot(capturedAt: stamp)
        if !needsWidgetSnapshotReconcile, let prev = lastWrittenWidgetSnapshot {
            var normalizedPrev = prev
            normalizedPrev.capturedAt = candidate.capturedAt
            if normalizedPrev == candidate {
                return false
            }
        }
        guard candidate.write(to: url) else { return false }
        needsWidgetSnapshotReconcile = false
        lastWidgetSnapshotWriteAt = stamp
        lastWrittenWidgetSnapshot = candidate
        widgetSnapshotWriteCount += 1
        lastWidgetSnapshotForced = force
        onWidgetSnapshotWritten?()
        return true
    }

    // MARK: Desktop Widget AppIntents bridge

    /// Subscribes to both the `notifyd` Darwin notification (`WidgetIntentCommand.notificationName`,
    /// posted by sandboxed `BigSurfAceWidgets.appex` after writing `widget-intent.json`) and
    /// `DistributedNotificationCenter` (`WidgetIntentNotification.name`) so interactive Desktop Widget
    /// taps and CLI/script triggers execute immediately on the UI queue against `aced`.
    public func startWidgetIntentObserver() {
        if widgetIntentNotifyToken == NOTIFY_TOKEN_INVALID {
            var token: Int32 = NOTIFY_TOKEN_INVALID
            let status = notify_register_dispatch(
                WidgetIntentCommand.notificationName,
                &token,
                DispatchQueue.main
            ) { [weak self] _ in
                self?.deliver {
                    _ = self?.consumeWidgetIntentFile()
                }
            }
            if status == UInt32(NOTIFY_STATUS_OK) {
                widgetIntentNotifyToken = token
            }
        }
        if widgetIntentObserver == nil {
            widgetIntentObserver = DistributedNotificationCenter.default().addObserver(
                forName: Notification.Name(WidgetIntentNotification.name),
                object: nil,
                queue: nil
            ) { [weak self] note in
                let object = note.object
                let userInfo = note.userInfo
                self?.deliver {
                    _ = self?.handleWidgetIntent(object: object, userInfo: userInfo)
                }
            }
        }
    }

    /// Reads, deletes, deduplicates, and executes `widget-intent.json` written into the shared App Group
    /// container by `BigSurfAceWidgets.appex`. Must run on the UI queue (`deliver`).
    @discardableResult
    public func consumeWidgetIntentFile(from url: URL? = nil) -> Bool {
        let resolvedURL = url
            ?? widgetIntentURL
            ?? widgetSnapshotURL?.deletingLastPathComponent().appendingPathComponent(
                WidgetIntentCommand.fileName,
                isDirectory: false
            )
        guard let resolvedURL, let command = WidgetIntentCommand.read(from: resolvedURL) else {
            return false
        }
        try? FileManager.default.removeItem(at: resolvedURL)
        if !command.id.isEmpty {
            guard command.id != lastConsumedWidgetIntentID else { return false }
            lastConsumedWidgetIntentID = command.id
        }
        // `BigSurfAceWidgets.appex` mutates `widget-snapshot.json` optimistically before posting
        // the Darwin notification; force the next snapshot write to reconcile disk with live state.
        needsWidgetSnapshotReconcile = true
        if connection != .connected, command.command != .toggleHecate {
            if abs(Date().timeIntervalSince1970 - command.issuedAt) <= 30.0 {
                pendingWidgetIntentCommand = command
                return true
            }
            return false
        }
        return applyWidgetIntentCommand(command)
    }

    /// Executes one decoded `WidgetIntentCommand` from `BigSurfAceWidgets.appex` against `AppModel` and `aced`.
    @discardableResult
    public func applyWidgetIntentCommand(_ command: WidgetIntentCommand) -> Bool {
        switch command.command {
        case .cyclePowerMode:
            if let target = command.targetValue?.trimmingCharacters(in: .whitespacesAndNewlines), !target.isEmpty {
                return applyWidgetIntent(.setAdapterMode(target))
            }
            return applyWidgetIntent(.cycleAdapterMode)

        case .toggleTouch:
            if let target = command.targetValue?.lowercased() {
                if target == "on" || target == "true" || target == "1" { return applyWidgetIntent(.setTouch(true)) }
                if target == "off" || target == "false" || target == "0" { return applyWidgetIntent(.setTouch(false)) }
            }
            return applyWidgetIntent(.toggleTouch)

        case .toggleFnLock:
            if let target = command.targetValue?.lowercased() {
                if target == "on" || target == "true" || target == "1" || target == "standard" {
                    return applyWidgetIntent(.setFnLock(true))
                }
                if target == "off" || target == "false" || target == "0" || target == "special" {
                    return applyWidgetIntent(.setFnLock(false))
                }
            }
            return applyWidgetIntent(.toggleFnLock)

        case .toggleChargeLimit:
            if let target = command.targetValue, let level = Int(target) {
                return applyWidgetIntent(.setChargeLimit(level))
            }
            return applyWidgetIntent(.toggleChargeLimit)

        case .toggleHecate:
            if let target = command.targetValue?.lowercased() {
                if target == "start" || target == "on" || target == "true" || target == "extend" || target == "connect" {
                    return applyWidgetIntent(.setHecate(true))
                }
                if target == "stop" || target == "off" || target == "false" || target == "disconnect" {
                    return applyWidgetIntent(.setHecate(false))
                }
            }
            return applyWidgetIntent(.toggleHecate)

        case .markProblem:
            // `FieldMark.vias` allows only `["hotkey", "menu", "gesture", "ace", "cli"]`; normalize
            // `"widget"` (used by `SurfaceWidgetStore` to tag widget marks) to `"ace"` for `aced`.
            let via = command.targetValue.flatMap { FieldMark.vias.contains($0) ? $0 : nil } ?? "ace"
            return applyWidgetIntent(.markProblem(via: via))
        }
    }

    /// Parses and executes a `WidgetIntentNotification` payload, returning true when recognized.
    @discardableResult
    public func handleWidgetIntent(object: Any? = nil, userInfo: [AnyHashable: Any]? = nil) -> Bool {
        guard let cmd = WidgetIntentNotification.parse(object: object, userInfo: userInfo) else {
            return false
        }
        return applyWidgetIntent(cmd)
    }

    @discardableResult
    public func applyWidgetIntent(_ command: WidgetIntentNotification.Command) -> Bool {
        switch command {
        case .cycleAdapterMode:
            guard let control = tileQuickControl(QuickPanel.adapterModeID),
                  case .segments(let segments, let selected) = control.form else { return false }
            let available = segments.filter { $0.unavailable == nil }.map(\.id)
            guard !available.isEmpty else { return false }
            let next: String
            if let idx = available.firstIndex(of: selected) {
                next = available[(idx + 1) % available.count]
            } else {
                next = available[0]
            }
            quickSelect(QuickPanel.adapterModeID, next)
            return true

        case .setAdapterMode(let mode):
            let normalized = mode.lowercased()
            let activeSource: SystemPower.Source = (onBattery == true) ? .battery : .adapter
            if normalized == BatteryPolicy.saver {
                if systemControl(.lowPower) != nil, connection == .connected {
                    if system.lowPower[activeSource] != true {
                        systemPower(.lowPower, .lowPower, [activeSource: true]) { $0.lowPower[activeSource] = true }
                    }
                    writeWidgetSnapshotIfNeeded(force: true)
                    return true
                }
                if let bm = state(BatteryPolicy.batteryModeID), isEnabled(bm) {
                    setLatest(BatteryPolicy.batteryModeID, .choice(BatteryPolicy.saver))
                    return true
                }
                if let prof = state(QuickPanel.profileID), isEnabled(prof) {
                    setLatest(QuickPanel.profileID, .choice("battery-saver"))
                    return true
                }
                quickSelect(QuickPanel.adapterModeID, "balanced")
                return true
            }
            if systemControl(.lowPower) != nil, connection == .connected, system.lowPower[activeSource] == true {
                systemPower(.lowPower, .lowPower, [activeSource: false]) { $0.lowPower[activeSource] = false }
            }
            if let bm = state(BatteryPolicy.batteryModeID), isEnabled(bm), choiceID(bm) == BatteryPolicy.saver {
                setLatest(BatteryPolicy.batteryModeID, .choice(BatteryPolicy.same))
            }
            quickSelect(QuickPanel.adapterModeID, normalized)
            return true

        case .toggleTouch:
            let currentlyOn: Bool
            if let c = tileQuickControl(QuickPanel.touchPower), case .toggle(let on) = c.form {
                currentlyOn = on
            } else {
                currentlyOn = widgetSnapshot().touchOn ?? true
            }
            quickSetOn(QuickPanel.touchPower, !currentlyOn)
            return true

        case .setTouch(let on):
            quickSetOn(QuickPanel.touchPower, on)
            return true

        case .setTouchMode(let mode):
            quickSelect(QuickPanel.touchModeID, mode)
            return true

        case .toggleFnLock:
            if let fn = state("keyboard.fn-lock"), isEnabled(fn) {
                setLatest("keyboard.fn-lock", .bool(!bool(fn)))
                return true
            }
            if let fnKeys = state("keyboard.function-keys"), isEnabled(fnKeys) {
                let next = choiceID(fnKeys) == "standard" ? "special" : "standard"
                setLatest("keyboard.function-keys", .choice(next))
                return true
            }
            return false

        case .setFnLock(let on):
            if let fn = state("keyboard.fn-lock"), isEnabled(fn) {
                setLatest("keyboard.fn-lock", .bool(on))
                return true
            }
            if let fnKeys = state("keyboard.function-keys"), isEnabled(fnKeys) {
                setLatest("keyboard.function-keys", .choice(on ? "standard" : "special"))
                return true
            }
            return false

        case .toggleChargeLimit:
            let current = state(QuickPanel.chargeLimitID).flatMap { s -> Int? in
                if case .integer(let n)? = s.value { return n }
                return nil
            } ?? 100
            let target = current < 100 ? 100 : 80
            quickSetLevel(QuickPanel.chargeLimitID, target)
            return true

        case .setChargeLimit(let level):
            quickSetLevel(QuickPanel.chargeLimitID, level)
            return true

        case .toggleHecate:
            let active = hecate.isStreaming || (hecate.running && hecate.readyClient == nil)
            hecateQuickToggle(!active)
            return true

        case .setHecate(let on):
            if !on {
                if hecate.isStreaming {
                    hecateApply(.disconnect(uuid: nil))
                } else if hecate.running {
                    hecateApply(.setRunning(false))
                }
            } else {
                hecateQuickToggle(true)
            }
            return true

        case .markProblem(let via):
            field.mark(via: via)
            return true

        case .quickToggle(let id, let explicitOn):
            if let c = tileQuickControl(id), case .toggle(let current) = c.form {
                quickSetOn(id, explicitOn ?? !current)
                return true
            }
            return false

        case .quickSelect(let id, let choice):
            quickSelect(id, choice)
            return true

        case .quickLevel(let id, let value):
            quickSetLevel(id, value)
            return true

        case .performAction(let id):
            perform(id)
            return true
        }
    }

    /// Builds a shared `WidgetSnapshot` from the latest status report, 60-point sparkline slices,
    /// and current quick-control states.
    public func widgetSnapshot(capturedAt: Double? = nil) -> WidgetSnapshot {
        let batteryMode = state(BatteryPolicy.batteryModeID).flatMap { s -> String? in
            if case .choice(let c)? = s.value { return c }
            return nil
        }
        let activeSource: SystemPower.Source = (onBattery == true) ? .battery : .adapter
        let effectiveLowPower = systemLowPower || (system.lowPower[activeSource] == true)
        let adapter: String?
        if BatteryPolicy.decide(lowPower: effectiveLowPower, onBattery: onBattery, batteryMode: batteryMode)?.mode == BatteryPolicy.saver
            || batteryMode == BatteryPolicy.saver {
            adapter = BatteryPolicy.saver
        } else {
            adapter = powerModeTarget.flatMap { $0.selected.isEmpty ? nil : $0.selected }
        }
        let touchOn: Bool? = state(QuickPanel.touchModeID).flatMap { s in
            guard case .choice(let c)? = s.value else { return nil }
            return c != QuickPanel.touchOff
        }
        let fnLockState: Bool? = state("keyboard.fn-lock").flatMap { s in
            guard s.descriptor.available, case .bool(let b)? = s.value else { return nil }
            return b
        } ?? state("keyboard.function-keys").flatMap { s in
            guard s.descriptor.available, case .choice(let c)? = s.value else { return nil }
            switch c {
            case "standard": return true
            case "special": return false
            default: return nil
            }
        }
        let limit: Int? = state(QuickPanel.chargeLimitID).flatMap { s in
            guard case .integer(let n)? = s.value else { return nil }
            return n
        }
        return WidgetSnapshot.from(
            report: status,
            capturedAt: capturedAt,
            sparklines: telemetry.sparklines(),
            adapterMode: adapter,
            touchOn: touchOn,
            fnLock: fnLockState,
            chargeLimit: limit,
            hecateRunning: hecate.running,
            hecateStreaming: hecate.isStreaming
        )
    }

    public var statusGroups: [StatusGroup] {
        StatusGroup.allCases.filter { g in status?.items.contains { $0.group == g } ?? false }
    }
    public func statusItems(in group: StatusGroup) -> [StatusItem] { status?.items.filter { $0.group == group } ?? [] }
    public func statusItem(_ id: String) -> StatusItem? { status?.item(id) }
    /// The line under a status row: why it has no value, or how old a held reading is.
    public func statusLine(_ item: StatusItem) -> String? {
        if let why = item.unavailable { return why }
        if let age = item.age { return "Last reading \(Int(age)) s ago: SAM holds it while the battery read fails" }
        return item.number == nil && item.text == nil ? "aced sent no value" : nil
    }

    // MARK: Battery pane

    /// The pane's readings, by section, from the same status report.
    public static let batteryNow = ["battery.charge", "battery.state", "battery.time", "battery.power",
                                    "battery.package-power", "battery.system-power", "battery.charger-power"]
    public static let batteryHealth = ["battery.health", "battery.full", "battery.design", "battery.cycles"]
    public func items(_ ids: [String]) -> [StatusItem] { ids.compactMap { status?.item($0) } }

    /// On battery per the status report's charging state; nil without a reading.
    public var onBattery: Bool? {
        guard let item = status?.item("battery.state"), item.available, let text = item.text else { return nil }
        return text == "on battery"
    }

    /// What mode the power engine and the scheduler run in now and why, in the
    /// words of BatteryPolicy.decide (the function aced applies).
    public var batteryModeLine: String {
        let batteryMode = state(BatteryPolicy.batteryModeID).flatMap { s -> String? in
            if case .choice(let c)? = s.value { return c }; return nil }
        let source = onBattery.map { $0 ? "On battery" : "On power adapter" } ?? "Power source unknown"
        let scheduler = state("performance.scheduler-mode"), engine = state("performance.engine-mode")
        let target: String
        if scheduler?.descriptor.available == true { target = "bigsurf-schedd" }
        else if engine?.descriptor.available == true { target = "the power engine" }
        else {
            // Neither takes a mode now: say why, the scheduler's boot guard first (wording).
            let sched = status?.item("power.scheduler")?.text
            let off = sched.flatMap { $0.hasPrefix("off") ? "Scheduler " + $0.components(separatedBy: "; enable ")[0] : nil }
            return source + ". Neither bigsurf-schedd nor the power engine takes a mode now"
                + (off.map { ". " + $0 } ?? ".")
        }
        if let d = BatteryPolicy.decide(lowPower: systemLowPower, onBattery: onBattery, batteryMode: batteryMode) {
            return "\(source): \(target) runs \(BatteryPolicy.title(d.mode)) because \(d.reason)."
        }
        let chosen: SettingState? = target == "bigsurf-schedd" ? scheduler : engine
        let choice = chosen.map(choiceID) ?? ""
        let words = choice == "default" || choice.isEmpty ? "its boot mode" : BatteryPolicy.title(choice)
        return "\(source): \(target) runs \(words), as chosen for the power adapter."
    }

    /// The menu-bar panel's one line: cover, CPU temperature. The battery is macOS's own
    /// menu-bar item (the Battery page exists since system-type 2), so it is not repeated here.
    public var statusSummary: String {
        guard let status else { return "" }
        var parts: [String] = []
        func value(_ id: String) -> StatusItem? { status.item(id).flatMap { $0.available ? $0 : nil } }
        if value("cover.connection")?.text == "detached" { parts.append("no cover") }
        else if let cover = value("cover.identity"), cover.text != "none" {
            parts.append(cover.display.components(separatedBy: " (")[0])   // the name without the USB ID
        }
        if let cpu = value("temperature.cpu-package") { parts.append("CPU " + cpu.display) }
        return parts.joined(separator: " · ")
    }
}
