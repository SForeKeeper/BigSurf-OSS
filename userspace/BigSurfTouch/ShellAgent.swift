// SPDX-License-Identifier: BSD-3-Clause
// #79 shell actions the touch driver cannot express as trackpad contacts, and #81
// the accessibility touch profile while VoiceOver runs. The driver
// (BigSurfTouchAdapter; the windows shell, and the top edge in every shell) sends an interest message
// per action; this agent performs it:
//  - AppSwitch (three fingers left/right, S03): activate the app used before the
//    frontmost one (NSRunningApplication, no permission);
//  - Launcher (long swipe up from the bottom edge, S07): open the system app
//    launcher, /System/Applications/Apps.app on macOS 26, Launchpad.app before;
//  - ControlCenter (swipe up from the bottom-right corner, S09, or #82 down from
//    the top edge's right fifth in every shell): press Control
//    Center's menu bar item through Accessibility (the agent already holds it).
//  - MissionControl (#82 swipe down from the rest of the top edge, every shell): open
//    /System/Applications/Mission Control.app.
// #821 a custom binding table's agent row (message 0x586, BindingPolicy.swift): the
// row's action from TouchBindingActions in org.bigsurf.touch-keyboard, reloaded when
// the message's generation differs; #823 performed by BindingActions.swift, counted in
// the state plist (TouchBindingPerformed/Failed/Stale/LastResult/PostAccess).
// `bigsurf-touch-keyboard --perform-row N` asks this agent to perform row N of the
// stored table (the distributed notification org.bigsurf.touch-keyboard.perform-row).
// #846 Touch A10: the Dock and Stage Manager layout (SystemLayout.swift) is reported to
// aced on agent start, adapter arrival, session activation, a preference change and
// app activation, only when it changed; the state plist holds SystemLayout,
// SystemLayoutReported, SystemLayoutFailed, SystemLayoutTrigger and SystemLayoutLastResult.
// #883 the Copilot key: with keyboard.copilot-key "action" the Type Cover driver sends message
// 0x587 (BindingPolicy.swift copilotKeyMessage) per press from SurfaceHIDDriver or
// FlexKeyboardHIDEventDriver; this agent holds an interest notification on every instance of
// both classes (armed on match, released on termination; no polling) and performs
// CopilotKeyAction from org.bigsurf.touch-keyboard, read at the press, through the same
// perform path and session gate as a binding row. Counted in CopilotKeyPerformed/Failed/
// Locked/LastResult in the state plist.
// The paired Slim Pen's BLE HID top button is watched by PenButtonAgent.swift.
// It performs the three PenTopButton*Action preferences through this same action
// path and session gate; the digitizer's pen reports never enter this watcher.
// VoiceOver: with TouchAccessibilityProfile "auto" (default) the adapter's
// TouchProfile is "accessibility" while VoiceOver is on, so VoiceOver's Trackpad
// Commander receives every contact, and "standard" otherwise.
import AppKit
import ApplicationServices
import IOKit

final class ShellAgent {
    var history = AppHistory()
    var walk = AppWalk()
    var layout = LayoutReporter()
    var currentLayout: SystemLayoutReport?
    var layoutTrigger = "none", layoutResult = "none"
    var layoutObserver: LayoutPreferenceObserver?
    var interest: io_object_t = IO_OBJECT_NULL
    var port: IONotificationPortRef?
    var voiceOver: NSKeyValueObservation?
    var bindings = BindingCache()
    var stats = BindingStats()
    var copilotStats = BindingStats()
    var penButtonStats = BindingStats()
    var penButtonLastGesture = "none"
    let penButton = PenButtonAgent(logger: log)
    var pointerReturn = PointerReturn()
    let appClassClient = FieldAppClassClient()
    /// #883 one interest notification per keyboard driver instance, by registry entry ID.
    var keyboardInterests: [UInt64: io_object_t] = [:]
    /// Set by main.swift: the keyboard toggle (Agent) and the state plist writer.
    var toggleKeyboard: () -> String = { "unavailable" }
    var stateChanged: () -> Void = {}
    static let performRowNotification = Notification.Name("org.bigsurf.touch-keyboard.perform-row")
    static let launchers = ["/System/Applications/Apps.app", "/System/Applications/Launchpad.app"]
    static let missionControl = "/System/Applications/Mission Control.app"

    /// `done` (main queue) reports success and the result, for a binding row.
    func perform(_ action: ShellAction, done: @escaping (Bool, String) -> Void = { _, _ in }) {
        switch action {
        case .appSwitch:
            let front = NSWorkspace.shared.frontmostApplication?.processIdentifier
            guard let pid = history.previous(frontmost: front),
                  let app = NSRunningApplication(processIdentifier: pid) else { log("shell: no previous app"); done(false, "no previous app"); return }
            let activated = app.activate(options: [])
            log("shell: app switch to \(app.bundleIdentifier ?? String(pid)) \(activated)")
            done(activated, "app switch to \(app.bundleIdentifier ?? String(pid))")
        case .launcher:
            guard let path = ShellAgent.launchers.first(where: { FileManager.default.fileExists(atPath: $0) }) else {
                log("shell: no launcher app in \(ShellAgent.launchers)"); done(false, "no launcher app"); return
            }
            NSWorkspace.shared.openApplication(at: URL(fileURLWithPath: path), configuration: .init()) { _, error in
                log("shell: launcher \(path) \(error.map { "\($0)" } ?? "opened")")
                DispatchQueue.main.async { done(error == nil, "launcher \(error.map { "\($0)" } ?? "opened")") }
            }
        case .controlCenter:
            let r = pressMenuExtra("com.apple.menuextra.controlcenter")
            log("shell: control center \(r.detail)")
            done(r.ok, "control center \(r.detail)")
        case .missionControl:
            NSWorkspace.shared.openApplication(at: URL(fileURLWithPath: ShellAgent.missionControl),
                                               configuration: .init()) { _, error in
                log("shell: mission control \(error.map { "\($0)" } ?? "opened")")
                DispatchQueue.main.async { done(error == nil, "mission control \(error.map { "\($0)" } ?? "opened")") }
            }
        }
    }

    func reloadActions() -> Any? {
        let domain = "org.bigsurf.touch-keyboard" as CFString
        CFPreferencesAppSynchronize(domain)
        return CFPreferencesCopyAppValue("TouchBindingActions" as CFString, domain)
    }

    func performBinding(_ fire: BindingFire) {
        let before = bindings.generation
        let r = bindings.resolve(fire, reload: reloadActions)
        if bindings.generation != before {
            log("binding: table generation \(bindings.generation.map { String($0) } ?? "none"), \(bindings.actions.count) actions")
        }
        let what = "binding: row \(fire.row) generation \(fire.generation) kind \(fire.kind) where \(fire.place) fingers \(fire.fingers) start \(fire.startPermille)/1000 travel \(fire.travelMm) mm"
        switch r {
        case .perform(let action): run(action, row: fire.row, what: what, fire: fire)
        case .stale:
            log("\(what): stale, table \(bindings.generation.map { String($0) } ?? "none"), dropped \(bindings.stale)")
            stateChanged()
        case .unbound: record(fire.row, false, "no action in the table", what)
        case .notFired: log("\(what): phase \(fire.phase) ignored")
        }
    }

    /// --perform-row: row `row` of the stored table, as if the kernel had fired it.
    func performRow(_ row: UInt8) {
        let what = "binding: row \(row) requested"
        switch bindings.lookup(row, reload: reloadActions) {
        case .perform(let action): run(action, row: row, what: what)
        default: record(row, false, "no action in the table (generation \(bindings.generation.map { String($0) } ?? "none"))", what)
        }
    }

    /// A9 nothing runs while the session is locked or not on the console; counted
    /// in TouchBindingLocked.
    func run(_ action: BindingAction, row: UInt8, what: String, fire: BindingFire? = nil) {
        guard bindingAllowed(row, session: currentSession(), stats: &stats) else {
            log("\(what): not performed, \(stats.lastResult)"); stateChanged(); return
        }
        perform(action, fire: fire) { [weak self] ok, result in self?.record(row, ok, result, what) }
    }

    /// #883 one Copilot press: the stored action, gated like a binding row.
    func performCopilot(_ press: CopilotPress) {
        let what = "copilot: press \(press.number)"
        guard copilotAllowed(press, session: currentSession(), stats: &copilotStats) else {
            log("\(what): \(copilotStats.lastResult)"); stateChanged(); return
        }
        let domain = "org.bigsurf.touch-keyboard" as CFString
        CFPreferencesAppSynchronize(domain)
        guard let action = copilotAction(CFPreferencesCopyAppValue(copilotActionKey as CFString, domain)) else {
            recordCopilot(false, "no action chosen (keyboard.copilot-action)", what); return
        }
        if case .kernel = action { recordCopilot(true, "nothing (the action is none)", what); return }
        perform(action, via: "hotkey") { [weak self] ok, result in self?.recordCopilot(ok, result, what) }
    }

    func recordCopilot(_ ok: Bool, _ result: String, _ what: String) {
        copilotStats.record(row: 0, ok: ok, result: result)
        log("\(what): \(ok ? "performed" : "failed"), \(result)")
        stateChanged()
    }

    /// One recognized top-button gesture. PenButtonAgent carries the session
    /// eligibility captured at the cluster's first accepted down transition.
    func performPenButton(_ gesture: PenButtonGesture, eligibleAtFirstDown: Bool) {
        penButtonLastGesture = gesture.rawValue
        let what = "pen top button: \(gesture.rawValue)"
        let domain = "org.bigsurf.touch-keyboard" as CFString
        CFPreferencesAppSynchronize(domain)
        switch resolvePenButtonAction(gesture, eligibleAtFirstDown: eligibleAtFirstDown,
                                      load: { CFPreferencesCopyAppValue($0 as CFString, domain) }) {
        case .locked(let result):
            penButtonStats.recordLocked(row: 0, result: result)
            log("\(what): \(result)"); stateChanged()
        case .noOp(let result): recordPenButton(true, result, what)
        case .failed(let result): recordPenButton(false, result, what)
        case .perform(let action):
            perform(action, via: "pen top button") { [weak self] ok, result in self?.recordPenButton(ok, result, what) }
        }
    }

    func recordPenButton(_ ok: Bool, _ result: String, _ what: String) {
        penButtonStats.record(row: 0, ok: ok, result: result)
        log("\(what): \(ok ? "performed" : "failed"), \(result)")
        stateChanged()
    }

    /// #883 interest on a keyboard driver instance; released when it terminates.
    func armKeyboard(_ service: io_object_t) {
        guard let port = port else { return }
        var id: UInt64 = 0
        IORegistryEntryGetRegistryEntryID(service, &id)
        guard keyboardInterests[id] == nil else { return }
        let callback: IOServiceInterestCallback = { refcon, service, type, argument in
            let agent = Unmanaged<ShellAgent>.fromOpaque(refcon!).takeUnretainedValue()
            if type == 0xe000_0010 {   // kIOMessageServiceIsTerminated, iokit_common_msg(0x010)
                var id: UInt64 = 0
                IORegistryEntryGetRegistryEntryID(service, &id)
                DispatchQueue.main.async {
                    if let n = agent.keyboardInterests.removeValue(forKey: id) { IOObjectRelease(n) }
                }
                return
            }
            guard let press = CopilotPress(message: type, argument: UInt64(UInt(bitPattern: argument))) else { return }
            DispatchQueue.main.async { agent.performCopilot(press) }
        }
        var notification: io_object_t = IO_OBJECT_NULL
        let me = Unmanaged.passUnretained(self).toOpaque()
        let r = IOServiceAddInterestNotification(port, service, kIOGeneralInterest, callback, me, &notification)
        if r == KERN_SUCCESS { keyboardInterests[id] = notification }
        log("copilot: interest on keyboard driver 0x\(String(id, radix: 16)) \(r)")
    }

    func currentSession() -> SessionState { sessionState(CGSessionCopyCurrentDictionary() as? [String: Any]) }

    func record(_ row: UInt8, _ ok: Bool, _ result: String, _ what: String) {
        stats.record(row: row, ok: ok, result: result)
        log("\(what): \(ok ? "performed" : "failed"), \(result)")
        stateChanged()
    }

    /// The binding keys of the state plist.
    var bindingState: [String: Any] {
        var state: [String: Any] =
            ["TouchBindingPerformed": stats.performed, "TouchBindingFailed": stats.failed, "TouchBindingStale": bindings.stale,
             "TouchBindingLocked": stats.locked,
             "TouchBindingLastRow": stats.lastRow, "TouchBindingLastResult": stats.lastResult, "TouchBindingLastOk": stats.lastOk,
             "TouchBindingGeneration": bindings.generation.map { Int($0) } ?? -1,
             "TouchBindingPostAccess": CGPreflightPostEventAccess(),
             "CopilotKeyPerformed": copilotStats.performed, "CopilotKeyFailed": copilotStats.failed,
             "CopilotKeyLocked": copilotStats.locked, "CopilotKeyLastResult": copilotStats.lastResult,
             "CopilotKeyDrivers": keyboardInterests.count,
             "PenTopButtonPerformed": penButtonStats.performed, "PenTopButtonFailed": penButtonStats.failed,
             "PenTopButtonLocked": penButtonStats.locked, "PenTopButtonLastGesture": penButtonLastGesture,
             "PenTopButtonLastResult": penButtonStats.lastResult,
             "TouchBindingUpdatedNs": clock_gettime_nsec_np(CLOCK_UPTIME_RAW),
             "SystemLayout": currentLayout?.state ?? [:], "SystemLayoutReported": layout.acknowledged,
             "SystemLayoutFailed": layout.failed, "SystemLayoutTrigger": layoutTrigger, "SystemLayoutLastResult": layoutResult]
        penButton.state.forEach { state[$0.key] = $0.value }
        return state
    }

    /// #906 the panel entries of the report (PanelRefreshAgent.vocabulary(), set in main.swift).
    var panelVocabulary: () -> [String] = { PanelRefresh.vocabulary(PanelRefreshAgent.published()) }

    /// A10 reads the layout and reports it to aced when it changed; `trigger` names the observer.
    func reportLayout(_ trigger: String) {
        let prefs = readLayoutPreferences()
        // #906 the panel's rates at its current size join the vocabulary (PanelRefresh.swift).
        let now = SystemLayoutReport(dock: prefs.dock, windowManager: prefs.windowManager,
                                     vocabulary: reportedVocabulary + panelVocabulary())
        let changed = now != currentLayout
        currentLayout = now
        if let report = layout.observe(now) {
            layoutTrigger = trigger
            log("layout: \(trigger): dock \(now.dock) autohide \(now.dockAutohide) stage manager \(now.stageManager) strip \(now.stripEdge ?? "none")")
            send(report)
        }
        if changed { stateChanged() }
    }

    func send(_ report: SystemLayoutReport) {
        sendLayoutReport(report) { [weak self] ok, detail in
            guard let self = self else { return }
            self.layoutResult = detail
            log("layout: report \(ok ? "taken" : "failed"): \(detail)")
            if let again = self.layout.finished(report, ok: ok) {
                DispatchQueue.main.asyncAfter(deadline: .now() + 2) { [weak self] in self?.send(again) }
            }
            self.stateChanged()
        }
    }

    func setProfile() {
        let domain = "org.bigsurf.touch-keyboard" as CFString
        CFPreferencesAppSynchronize(domain)
        let preference = CFPreferencesCopyAppValue("TouchAccessibilityProfile" as CFString, domain) as? String
        let rawApps = CFPreferencesCopyAppValue("RawTouchApps" as CFString, domain) as? [String] ?? []
        let service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("BigSurfTouchAdapter"))
        guard service != IO_OBJECT_NULL else { return }
        defer { IOObjectRelease(service) }
        let current = IORegistryEntryCreateCFProperty(service, "TouchProfile" as CFString, kCFAllocatorDefault, 0)?
            .takeRetainedValue() as? String
        guard let want = wantedProfile(voiceOver: NSWorkspace.shared.isVoiceOverEnabled, preference: preference,
                                       current: current,
                                       frontmost: NSWorkspace.shared.frontmostApplication?.bundleIdentifier,
                                       rawApps: rawApps) else { return }
        let status = IORegistryEntrySetCFProperties(service, ["TouchProfile": want] as CFDictionary)
        log("TouchProfile \(want) status \(status)")
    }

    /// #82 the built-in panel's rotation, sent whenever the display configuration changes.
    func setRotation() {
        var ids = [CGDirectDisplayID](repeating: 0, count: 16); var n: UInt32 = 0
        guard CGGetOnlineDisplayList(16, &ids, &n) == .success,
              let panel = ids.prefix(Int(n)).first(where: { CGDisplayIsBuiltin($0) != 0 }),
              let value = rotationSetting(CGDisplayRotation(panel)) else { return }
        let service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("BigSurfTouchAdapter"))
        guard service != IO_OBJECT_NULL else { return }
        defer { IOObjectRelease(service) }
        let current = IORegistryEntryCreateCFProperty(service, "TouchRotation" as CFString, kCFAllocatorDefault, 0)?
            .takeRetainedValue() as? String
        guard current != value else { return }
        log("TouchRotation \(value) status \(IORegistryEntrySetCFProperties(service, ["TouchRotation": value] as CFDictionary))")
    }

    /// Interest notification on the adapter; re-armed whenever an adapter appears.
    func arm(_ service: io_object_t) {
        guard let port = port else { return }
        if interest != IO_OBJECT_NULL { IOObjectRelease(interest); interest = IO_OBJECT_NULL }
        let me = Unmanaged.passUnretained(self).toOpaque()
        let callback: IOServiceInterestCallback = { refcon, _, type, argument in
            let agent = Unmanaged<ShellAgent>.fromOpaque(refcon!).takeUnretainedValue()
            let value = UInt(bitPattern: argument)
            if let fire = BindingFire(message: type, argument: UInt64(value)) {
                DispatchQueue.main.async { agent.performBinding(fire) }; return
            }
            guard let a = ShellAction(message: type, argument: value) else { return }
            DispatchQueue.main.async {
                // A9 the built-in tables' shell actions are not performed behind the lock screen either.
                let session = agent.currentSession()
                guard session == .active else { log("shell: \(a) not performed: session \(session.rawValue)"); return }
                agent.perform(a)
            }
        }
        let r = IOServiceAddInterestNotification(port, service, kIOGeneralInterest, callback, me, &interest)
        log("shell: interest \(r)")
        setProfile(); setRotation(); reportLayout("adapter arrival")
    }

    /// #909 Classifies `app` locally and reports only the class token to bigsurf-field without blocking `.main`.
    func reportFrontmostApp(_ app: NSRunningApplication?) {
        guard let app else { return }
        appClassClient.report(classifyApp(bundleURL: app.bundleURL, bundleIdentifier: app.bundleIdentifier))
    }

    func start() {
        let ws = NSWorkspace.shared
        if let front = ws.frontmostApplication {
            history.activated(front.processIdentifier)
            reportFrontmostApp(front)
        }
        ws.notificationCenter.addObserver(forName: NSWorkspace.didActivateApplicationNotification, object: nil,
                                          queue: .main) { [weak self] note in
            guard let app = note.userInfo?[NSWorkspace.applicationUserInfoKey] as? NSRunningApplication else { return }
            self?.reportFrontmostApp(app)
            guard app.activationPolicy == .regular else { return }
            self?.history.activated(app.processIdentifier)
            self?.setProfile()   // #78 RawTouchApps follow the frontmost app
            self?.reportLayout("app activation")   // leaving System Settings re-reads the layout
        }
        ws.notificationCenter.addObserver(forName: NSWorkspace.sessionDidBecomeActiveNotification, object: nil,
                                          queue: .main) { [weak self] _ in self?.reportLayout("session activation") }
        DistributedNotificationCenter.default().addObserver(forName: Notification.Name("com.apple.dock.prefchanged"), object: nil,
                                                            queue: .main) { [weak self] _ in self?.reportLayout("dock prefchanged") }
        layoutObserver = LayoutPreferenceObserver { [weak self] what in self?.reportLayout(what) }
        penButton.fired = { [weak self] gesture, eligible in self?.performPenButton(gesture, eligibleAtFirstDown: eligible) }
        penButton.sessionEligible = { [weak self] in self?.currentSession() == .active }
        penButton.changed = { [weak self] in self?.stateChanged() }
        penButton.start()
        reportLayout("agent start")
        ws.notificationCenter.addObserver(forName: NSWorkspace.didTerminateApplicationNotification, object: nil,
                                          queue: .main) { [weak self] note in
            guard let app = note.userInfo?[NSWorkspace.applicationUserInfoKey] as? NSRunningApplication else { return }
            self?.history.terminated(app.processIdentifier)
        }
        // --perform-row N (main.swift), posted in the same user's session.
        DistributedNotificationCenter.default().addObserver(forName: ShellAgent.performRowNotification, object: nil,
                                                            queue: .main) { [weak self] note in
            guard let text = note.object as? String, let n = Int(text), (1...lastBindingRow).contains(n) else { return }
            self?.performRow(UInt8(n))
        }
        voiceOver = ws.observe(\.isVoiceOverEnabled, options: [.new]) { [weak self] _, _ in
            DispatchQueue.main.async { self?.setProfile() }
        }
        let me0 = Unmanaged.passUnretained(self).toOpaque()
        CGDisplayRegisterReconfigurationCallback({ _, flags, refcon in
            guard !flags.contains(.beginConfigurationFlag), let refcon = refcon else { return }
            let agent = Unmanaged<ShellAgent>.fromOpaque(refcon).takeUnretainedValue()
            // #906 a resolution change may change the rates the panel publishes at its size.
            DispatchQueue.main.async { agent.setRotation(); agent.reportLayout("display reconfiguration") }
        }, me0)
        guard let p = IONotificationPortCreate(kIOMainPortDefault) else { return }
        port = p
        CFRunLoopAddSource(CFRunLoopGetMain(), IONotificationPortGetRunLoopSource(p).takeUnretainedValue(), .defaultMode)
        let matched: IOServiceMatchingCallback = { refcon, iterator in
            let agent = Unmanaged<ShellAgent>.fromOpaque(refcon!).takeUnretainedValue()
            while case let s = IOIteratorNext(iterator), s != IO_OBJECT_NULL { agent.arm(s); IOObjectRelease(s) }
        }
        var iterator: io_iterator_t = 0
        let me = Unmanaged.passUnretained(self).toOpaque()
        if IOServiceAddMatchingNotification(p, kIOMatchedNotification, IOServiceMatching("BigSurfTouchAdapter"), matched, me,
                                            &iterator) == KERN_SUCCESS {
            matched(me, iterator)
        }
        // #883 the cover and Flex keyboard drivers, as they come and go.
        let keyboard: IOServiceMatchingCallback = { refcon, iterator in
            let agent = Unmanaged<ShellAgent>.fromOpaque(refcon!).takeUnretainedValue()
            while case let s = IOIteratorNext(iterator), s != IO_OBJECT_NULL { agent.armKeyboard(s); IOObjectRelease(s) }
        }
        for name in copilotKeyDriverClasses {
            var it: io_iterator_t = 0
            if IOServiceAddMatchingNotification(p, kIOMatchedNotification, IOServiceMatching(name), keyboard, me, &it) == KERN_SUCCESS {
                keyboard(me, it)
            }
        }
    }
}
