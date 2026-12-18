// SPDX-License-Identifier: BSD-3-Clause
// Touch A7 (#823): the touch agent performs a binding row's action (BindingPolicy.swift
// BindingAction). Everything runs in bigsurf-touch-keyboard, which holds the
// Accessibility grant; posting key and aux events needs it (CGPreflightPostEventAccess).
//  - app-switch, launcher, control-center, mission-control: ShellAgent.perform;
//  - notification-center: AX press of the clock menu extra (com.apple.menuextra.clock);
//  - show-desktop, space-left, space-right: the key of symbolic hotkey 36 / 79 / 81 as
//    com.apple.symbolichotkeys configures it (F11, Control-Left, Control-Right without);
//  - shortcut: key down and up with the modifiers at the HID event tap;
//  - open-app: NSWorkspace by bundle identifier;
//  - script: the file run as this (the console) user with no arguments, when a regular
//    file owned by the user or root that group and others cannot write;
//  - keyboard-toggle: the Accessibility Keyboard shown or hidden, as the user's;
//  - volume/brightness step, mute: system-defined aux control button events;
//  - A9 (#845) dock-toggle, screenshot, screenshot-area, screenshot-options, quick-note,
//    app-expose, spotlight: the key of symbolic hotkey 52 / 28 / 30 / 184 / 190 / 33 / 64;
//  - app-previous, app-next: a 2 s walk through the activation history (AppWalk);
//  - close-window, minimize-window, fullscreen-toggle: the focused window's close
//    button, AXMinimized, AXFullScreen (else its full-screen button), through AX;
//  - stage-manager-toggle: the user's key for hotkey 222 when one is set, else
//    com.apple.WindowManager GloballyEnabled flipped;
//  - field-mark (#882): aced's field.mark with via gesture (fieldMarkRequest), or via
//    hotkey for the Copilot key, which forwards to the field recorder; the reply names the run;
//  - ace-panel (Ace S12): the acePanelNotification distributed notification to the BigSurf Ace
//    app, with where the gesture started (acePanelPayload);
//  - #883 dock, stage-manager, hot-corner (the Copilot key only; a gesture's kernel row does
//    them): one mouse-moved event to the Dock's edge, the strip's edge or the corner on the
//    main display (pointerPoint), and back on a second press (PointerReturn).
// No action locks the session, logs out or sleeps, and none runs while the session
// is locked (ShellAgent.run, bindingAllowed).
import AppKit
import ApplicationServices
import XPC

extension ShellAgent {
    /// Performs `action`; `done` runs on the main queue with success and a result.
    /// `fire` is the binding that asked, for an action that uses where the gesture started.
    func perform(_ action: BindingAction, via: String = "gesture", fire: BindingFire? = nil, done: @escaping (Bool, String) -> Void) {
        switch action {
        case .shell(let a): perform(a, done: done)
        case .notificationCenter:
            let r = pressMenuExtra("com.apple.menuextra.clock")
            done(r.ok, "notification center \(r.detail)")
        case .hotkey(let h): let r = postHotkey(h); done(r.ok, "\(h) hotkey \(h.rawValue) \(r.detail)")
        case .shortcut(let usage, let modifiers):
            guard let key = keyCode(usage: usage) else { done(false, "shortcut usage \(usage) has no key"); return }
            let r = postKey(key, flags: modifiers.eventFlags)
            done(r.ok, "shortcut usage 0x\(String(usage, radix: 16)) \(r.detail)")
        case .openApp(let id):
            guard let url = NSWorkspace.shared.urlForApplication(withBundleIdentifier: id) else { done(false, "open-app \(id) not installed"); return }
            NSWorkspace.shared.openApplication(at: url, configuration: .init()) { _, error in
                DispatchQueue.main.async { done(error == nil, "open-app \(id) \(error.map { "\($0)" } ?? "opened")") }
            }
        case .script(let path): let r = runScript(path); done(r.ok, "script \(path) \(r.detail)")
        case .keyboardToggle: done(true, "keyboard \(toggleKeyboard())")
        case .aux(let key): let r = postAux(key); done(r.ok, "\(key) \(r.detail)")
        case .appWalk(let direction):
            let front = NSWorkspace.shared.frontmostApplication?.processIdentifier
            guard let pid = walk.step(direction, order: history.order, frontmost: front, now: clock_gettime_nsec_np(CLOCK_UPTIME_RAW),
                                      alive: { NSRunningApplication(processIdentifier: $0) != nil }),
                  let app = NSRunningApplication(processIdentifier: pid) else { done(false, "app-\(direction.rawValue): no app"); return }
            let ok = app.activate(options: [])
            done(ok, "app-\(direction.rawValue) to \(app.bundleIdentifier ?? String(pid)) step \(walk.index)")
        case .window(let w): let r = windowAction(w); done(r.ok, "\(w.rawValue) \(r.detail)")
        case .stageManagerToggle: let r = toggleStageManager(); done(r.ok, "stage-manager-toggle \(r.detail)")
        case .fieldMark: sendFieldMark(via: via) { ok, detail in done(ok, "field-mark \(detail)") }
        case .acePanel:
            guard !NSRunningApplication.runningApplications(withBundleIdentifier: acePanelBundleID).isEmpty else {
                done(false, "ace-panel: BigSurf Ace is not running"); return
            }
            let payload = acePanelPayload(via: via, fire: fire)
            DistributedNotificationCenter.default().postNotificationName(Notification.Name(acePanelNotification), object: payload,
                                                                         userInfo: nil, deliverImmediately: true)
            done(true, "ace-panel posted \(payload)")
        case .pointer(let t): let r = movePointer(t); done(r.ok, "pointer \(t) \(r.detail)")
        case .kernel(let type): done(true, "\(type) is the kernel's output")
        case .other(let type): done(false, "\(type) is not an action of this agent")
        }
    }

    /// The key of symbolic hotkey `h` as com.apple.symbolichotkeys configures it, else its default.
    func postHotkey(_ h: SymbolicHotkey) -> (ok: Bool, detail: String) {
        CFPreferencesAppSynchronize("com.apple.symbolichotkeys" as CFString)
        let table = CFPreferencesCopyAppValue("AppleSymbolicHotKeys" as CFString, "com.apple.symbolichotkeys" as CFString)
        switch lookupHotkey(table, h) {
        case .disabled: return (false, "is switched off or has no key")
        case .key(let key, let flags):
            guard !forbiddenShortcut(key: key, flags: flags) else { return (false, "is a lock or log-out key") }
            return postKey(key, flags: flags)
        }
    }

    /// A9 the focused window of the frontmost app, through Accessibility.
    func windowAction(_ w: WindowAction) -> (ok: Bool, detail: String) {
        guard let front = NSWorkspace.shared.frontmostApplication else { return (false, "no frontmost app") }
        let name = front.bundleIdentifier ?? String(front.processIdentifier)
        let app = AXUIElementCreateApplication(front.processIdentifier)
        var value: CFTypeRef?
        guard AXUIElementCopyAttributeValue(app, kAXFocusedWindowAttribute as CFString, &value) == .success, let v = value,
              CFGetTypeID(v) == AXUIElementGetTypeID() else { return (false, "no focused window in \(name)") }
        let window = v as! AXUIElement
        func press(_ attribute: String) -> AXError {
            var button: CFTypeRef?
            guard AXUIElementCopyAttributeValue(window, attribute as CFString, &button) == .success, let b = button,
                  CFGetTypeID(b) == AXUIElementGetTypeID() else { return .attributeUnsupported }
            return AXUIElementPerformAction(b as! AXUIElement, kAXPressAction as CFString)
        }
        switch w {
        case .close:
            let r = press(kAXCloseButtonAttribute)
            return (r == .success, "\(name) close button \(r.rawValue)")
        case .minimize:
            let r = AXUIElementSetAttributeValue(window, kAXMinimizedAttribute as CFString, kCFBooleanTrue)
            return (r == .success, "\(name) minimized \(r.rawValue)")
        case .fullscreen:
            var current: CFTypeRef?
            if AXUIElementCopyAttributeValue(window, "AXFullScreen" as CFString, &current) == .success, let on = current as? Bool {
                let r = AXUIElementSetAttributeValue(window, "AXFullScreen" as CFString, (on ? kCFBooleanFalse : kCFBooleanTrue) as CFTypeRef)
                if r == .success { return (true, "\(name) full screen \(!on)") }
            }
            let r = press("AXFullScreenButton")
            return (r == .success, "\(name) full-screen button \(r.rawValue)")
        }
    }

    /// A9 Stage Manager on or off: the user's key for hotkey 222 when one is set (it
    /// has none by default), else com.apple.WindowManager GloballyEnabled flipped.
    func toggleStageManager() -> (ok: Bool, detail: String) {
        CFPreferencesAppSynchronize("com.apple.symbolichotkeys" as CFString)
        let table = CFPreferencesCopyAppValue("AppleSymbolicHotKeys" as CFString, "com.apple.symbolichotkeys" as CFString)
        if case .key(let key, let flags) = lookupHotkey(table, .stageManager), !forbiddenShortcut(key: key, flags: flags) {
            let r = postKey(key, flags: flags)
            return (r.ok, "hotkey 222 \(r.detail)")
        }
        let domain = "com.apple.WindowManager" as CFString
        CFPreferencesAppSynchronize(domain)
        let on = CFPreferencesGetAppBooleanValue("GloballyEnabled" as CFString, domain, nil)
        CFPreferencesSetAppValue("GloballyEnabled" as CFString, (on ? kCFBooleanFalse : kCFBooleanTrue) as CFPropertyList, domain)
        let ok = CFPreferencesAppSynchronize(domain)
        return (ok, "GloballyEnabled \(on ? 1 : 0) -> \(on ? 0 : 1) written \(ok)")
    }

    /// #883 the pointer to `target` (or back), as one mouse-moved event at the HID event tap.
    func movePointer(_ target: PointerTarget) -> (ok: Bool, detail: String) {
        guard CGPreflightPostEventAccess() else { return (false, "not posted: no event-post access (Accessibility)") }
        let prefs = readLayoutPreferences()
        let now = SystemLayoutReport(dock: prefs.dock, windowManager: prefs.windowManager, vocabulary: [])
        if case .corner(let c) = target, refusedHotCorner(now.hotCorners[c]) {
            return (false, "the \(c) hot corner starts the screen saver, sleeps the display or locks, which the key does not trigger")
        }
        guard let point = pointerPoint(target, bounds: CGDisplayBounds(CGMainDisplayID()), dock: now.dock, strip: now.stripEdge) else {
            return (false, "no such edge now (Stage Manager off)")
        }
        let current = CGEvent(source: nil)?.location ?? point
        let to = pointerReturn.destination(for: point, current: current)
        guard let move = CGEvent(mouseEventSource: CGEventSource(stateID: .hidSystemState), mouseType: .mouseMoved,
                                 mouseCursorPosition: to, mouseButton: .left) else { return (false, "no mouse event") }
        move.post(tap: .cghidEventTap)
        return (true, "moved to \(Int(to.x)),\(Int(to.y))\(to == point ? "" : " (back)")")
    }

    /// A key down and up at the HID event tap, with `flags` (CGEventFlags) on both.
    func postKey(_ key: UInt16, flags: UInt64) -> (ok: Bool, detail: String) {
        guard CGPreflightPostEventAccess() else { return (false, "not posted: no event-post access (Accessibility)") }
        let source = CGEventSource(stateID: .hidSystemState)
        guard let down = CGEvent(keyboardEventSource: source, virtualKey: key, keyDown: true),
              let up = CGEvent(keyboardEventSource: source, virtualKey: key, keyDown: false) else { return (false, "no key event") }
        down.flags = CGEventFlags(rawValue: flags); up.flags = CGEventFlags(rawValue: flags)
        down.post(tap: .cghidEventTap); up.post(tap: .cghidEventTap)
        return (true, "posted key \(key) flags 0x\(String(flags, radix: 16))")
    }

    func postAux(_ key: AuxKey) -> (ok: Bool, detail: String) {
        guard CGPreflightPostEventAccess() else { return (false, "not posted: no event-post access (Accessibility)") }
        for down in [true, false] {
            let e = auxKeyEvent(key, down: down)
            guard let event = NSEvent.otherEvent(with: .systemDefined, location: .zero,
                                                 modifierFlags: NSEvent.ModifierFlags(rawValue: e.flags), timestamp: 0,
                                                 windowNumber: 0, context: nil, subtype: 8, data1: e.data1, data2: -1),
                  let cg = event.cgEvent else { return (false, "no aux event") }
            cg.post(tap: .cghidEventTap)
        }
        return (true, "posted aux key \(key.rawValue)")
    }

    func runScript(_ path: String) -> (ok: Bool, detail: String) {
        var st = stat()
        guard lstat(path, &st) == 0 else { return (false, "not run: stat errno \(errno)") }
        guard scriptAllowed(regular: st.st_mode & S_IFMT == S_IFREG, owner: st.st_uid, mode: UInt32(st.st_mode), user: getuid()) else {
            return (false, "not run: owner \(st.st_uid) mode \(String(st.st_mode & 0o7777, radix: 8)) (a regular file of this user or root, not group- or world-writable)")
        }
        let p = Process()
        p.executableURL = URL(fileURLWithPath: path); p.arguments = []
        p.standardInput = FileHandle.nullDevice
        p.terminationHandler = { q in log("binding: script \(path) exit \(q.terminationStatus)") }
        do { try p.run() } catch { return (false, "not run: \(error)") }
        return (true, "started pid \(p.processIdentifier)")
    }

    /// AX press of a menu extra in Control Center's extras menu bar, by AXIdentifier.
    func pressMenuExtra(_ identifier: String) -> (ok: Bool, detail: String) {
        guard let cc = NSRunningApplication.runningApplications(withBundleIdentifier: "com.apple.controlcenter").first else {
            return (false, "process not running")
        }
        let app = AXUIElementCreateApplication(cc.processIdentifier)
        var bar: CFTypeRef?
        guard AXUIElementCopyAttributeValue(app, "AXExtrasMenuBar" as CFString, &bar) == .success, let b = bar,
              CFGetTypeID(b) == AXUIElementGetTypeID() else { return (false, "no extras menu bar (Accessibility grant?)") }
        var children: CFTypeRef?
        guard AXUIElementCopyAttributeValue(b as! AXUIElement, kAXChildrenAttribute as CFString, &children) == .success,
              let items = children as? [AXUIElement] else { return (false, "no menu bar items") }
        for item in items {
            var id: CFTypeRef?
            if AXUIElementCopyAttributeValue(item, "AXIdentifier" as CFString, &id) == .success, (id as? String) == identifier {
                let r = AXUIElementPerformAction(item, kAXPressAction as CFString)
                return (r == .success, "press \(r.rawValue)")
            }
        }
        return (false, "item \(identifier) not found among \(items.count)")
    }
}

/// #882 one field.mark request over aced's privileged Mach service, as sendLayoutReport sends
/// the layout. `done` runs on the main queue.
func sendFieldMark(via: String = "gesture", done: @escaping (Bool, String) -> Void) {
    guard let data = try? JSONSerialization.data(withJSONObject: markRequest(via: via), options: [.sortedKeys]) else {
        done(false, "not encodable"); return
    }
    let queue = DispatchQueue(label: "org.bigsurf.touch-keyboard.field-mark")
    let connection = xpc_connection_create_mach_service("org.bigsurf.aced", queue, UInt64(XPC_CONNECTION_MACH_SERVICE_PRIVILEGED))
    xpc_connection_set_event_handler(connection) { _ in }
    xpc_connection_resume(connection)
    let message = xpc_dictionary_create(nil, nil, 0)
    data.withUnsafeBytes { xpc_dictionary_set_data(message, "json", $0.baseAddress!, data.count) }
    xpc_connection_send_message_with_reply(connection, message, queue) { reply in
        let result: (ok: Bool, detail: String)
        if xpc_get_type(reply) != XPC_TYPE_DICTIONARY {
            result = (false, "no reply from aced")
        } else {
            var length = 0
            let bytes = xpc_dictionary_get_data(reply, "json", &length)
            let json = bytes.flatMap { length > 0 && length <= 64 * 1024 ? Data(bytes: $0, count: length) : nil }
            result = fieldMarkReplyResult(json, serverUid: xpc_connection_get_euid(connection))
        }
        xpc_connection_cancel(connection)
        DispatchQueue.main.async { done(result.ok, result.detail) }
    }
}
