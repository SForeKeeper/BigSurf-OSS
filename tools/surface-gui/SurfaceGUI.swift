// GUI-session helper for the Surface: screenshots, synthetic input, window and
// accessibility queries. `serve` runs as a LaunchAgent in the Aqua session, so
// the Accessibility and Screen Recording grants belong to this bundle; any other
// invocation is a client that sends its arguments to the server and prints the
// JSON reply. Coordinates are global points with a top-left origin.
import AppKit
import ApplicationServices
import Darwin
import Dispatch
import ScreenCaptureKit
import CoreMedia
import CoreVideo
import IOSurface

let socketPath = "/tmp/bigsurf-gui-\(getuid()).sock"

func address() -> sockaddr_un {
    var a = sockaddr_un()
    a.sun_family = sa_family_t(AF_UNIX)
    withUnsafeMutableBytes(of: &a.sun_path) { p in
        for (i, b) in socketPath.utf8.enumerated() { p[i] = b }
    }
    return a
}
func withAddress<T>(_ body: (UnsafePointer<sockaddr>, socklen_t) -> T) -> T {
    var a = address()
    return withUnsafePointer(to: &a) {
        $0.withMemoryRebound(to: sockaddr.self, capacity: 1) { body($0, socklen_t(MemoryLayout<sockaddr_un>.size)) }
    }
}
func writeAll(_ fd: Int32, _ data: Data) {
    data.withUnsafeBytes { p in
        var off = 0
        while off < p.count {
            let n = write(fd, p.baseAddress! + off, p.count - off)
            if n <= 0 { return }
            off += n
        }
    }
}
func readLine(_ fd: Int32, toEOF: Bool) -> Data {
    var data = Data(); var buf = [UInt8](repeating: 0, count: 65536)
    while true {
        let n = read(fd, &buf, buf.count)
        if n <= 0 { break }
        data.append(contentsOf: buf[0..<n])
        if !toEOF && buf[n - 1] == 0x0a { break }
    }
    return data
}

// MARK: commands

struct Failure: Error { let message: String }
func number(_ args: [String], _ i: Int, _ name: String) throws -> Double {
    guard i < args.count, let v = Double(args[i]) else { throw Failure(message: "missing or bad \(name)") }
    return v
}
func mouse(_ type: CGEventType, _ p: CGPoint, _ button: CGMouseButton = .left, clicks: Int64 = 1) {
    let e = CGEvent(mouseEventSource: nil, mouseType: type, mouseCursorPosition: p, mouseButton: button)
    e?.setIntegerValueField(.mouseEventClickState, value: clicks)
    // A nil source fills the flags from the session's modifier state. Explicit no-modifier flags keep a modifier
    // left down by earlier posted keys from turning a title-bar press into a Control-click (R3: no drag).
    e?.flags = []
    e?.post(tap: .cghidEventTap)
}

// Posts one timed drag on the GUI server thread. Mach ticks bracket each handoff to
// Quartz. The event's own timestamp is nanoseconds on both Intel and Apple Silicon.
func pacedDrag(from start: CGPoint, to end: CGPoint, steps: Int, intervalMs: Int,
               post: (CGEvent) -> Void) throws -> [String: Any] {
    var timebase = mach_timebase_info_data_t()
    mach_timebase_info(&timebase)
    guard steps > 0, intervalMs > 0, steps <= 120_000 / intervalMs else {
        throw Failure(message: "drag-paced needs a positive interval and duration within the 120 s GUI request")
    }
    let period = UInt64(intervalMs) * 1_000_000 * UInt64(timebase.denom) / UInt64(timebase.numer)
    guard let source = CGEventSource(stateID: .combinedSessionState) else {
        throw Failure(message: "could not create a mouse event source")
    }
    func make(_ type: CGEventType, _ point: CGPoint) throws -> CGEvent {
        guard let event = CGEvent(mouseEventSource: source, mouseType: type, mouseCursorPosition: point, mouseButton: .left) else {
            throw Failure(message: "could not create a mouse event")
        }
        event.flags = []
        event.timestamp = clock_gettime_nsec_np(CLOCK_UPTIME_RAW)
        event.setIntegerValueField(.mouseEventClickState, value: 1)
        return event
    }
    let dragged = try make(.leftMouseDragged, start)
    let up = try make(.leftMouseUp, end)
    post(try make(.mouseMoved, start))
    usleep(30_000)
    post(try make(.leftMouseDown, start))
    defer {
        up.timestamp = clock_gettime_nsec_np(CLOCK_UPTIME_RAW)
        post(up)
    }
    usleep(30_000)
    let epoch = mach_absolute_time()
    var ticks: [UInt64] = [], returned: [UInt64] = [], eventTimes: [UInt64] = []
    // These boundaries distinguish timers that return late from event copies
    // or posts that run across the next scheduled deadline.
    var copyStart: [UInt64] = [], waitStart: [UInt64] = [], wake: [UInt64] = []
    var postedSteps: [Int] = []
    var step = 1
    while step <= steps {
        let copying = mach_absolute_time()
        guard let event = dragged.copy() else { throw Failure(message: "could not copy the drag event") }
        let deadline = epoch + UInt64(step) * period
        let waiting = mach_absolute_time()
        var woken = waiting
        while woken < deadline {
            mach_wait_until(deadline)
            woken = mach_absolute_time()
        }
        // A stalled sender skips superseded positions instead of posting a burst.
        let elapsed = woken - epoch
        step = max(step, Int(min(UInt64(steps), elapsed / period)))
        let t = CGFloat(step) / CGFloat(steps)
        let point = CGPoint(x: start.x + (end.x - start.x) * t, y: start.y + (end.y - start.y) * t)
        event.location = point
        let before = mach_absolute_time()
        let denom = UInt64(timebase.denom), numer = UInt64(timebase.numer)
        event.timestamp = before / denom * numer + before % denom * numer / denom
        post(event)
        returned.append(mach_absolute_time())
        copyStart.append(copying)
        waitStart.append(waiting)
        wake.append(woken)
        ticks.append(before)
        eventTimes.append(event.timestamp)
        postedSteps.append(step)
        step += 1
    }
    return ["sent": true, "input_ticks": ticks, "post_return_ticks": returned, "event_timestamps_ns": eventTimes,
            "input_steps": postedSteps, "requested_steps": steps, "period_ticks": period, "epoch": epoch,
            "copy_start_ticks": copyStart, "wait_start_ticks": waitStart, "wake_ticks": wake,
            "sender_qos": qos_class_self().rawValue,
            "numer": timebase.numer, "denom": timebase.denom]
}

// The modifier keys `key` presses and releases around a flagged key, with their virtual key codes. Not fn:
// arrow keys carry the fn flag without the fn key, and fn pressed alone can start the Globe key's action.
let modifierKeys: [(flag: CGEventFlags, code: CGKeyCode)] =
    [(.maskControl, 59), (.maskAlternate, 58), (.maskShift, 56), (.maskCommand, 55)]
// The flags of each flagsChanged event around a key with flags F: each modifier down in turn, then up in
// reverse, the last one with no flags at all (which also clears fn). Fn and numeric-pad bits ride on the key
// events only.
func modifierSequence(_ f: CGEventFlags) -> (down: [(CGKeyCode, CGEventFlags)], up: [(CGKeyCode, CGEventFlags)]) {
    let held = modifierKeys.filter { f.contains($0.flag) }
    var state: CGEventFlags = [], down: [(CGKeyCode, CGEventFlags)] = [], up: [(CGKeyCode, CGEventFlags)] = []
    for m in held { state.insert(m.flag); down.append((m.code, state)) }
    for m in held.reversed() { state.remove(m.flag); up.append((m.code, state)) }
    return (down, up)
}
func postFlagsChanged(_ code: CGKeyCode, _ flags: CGEventFlags) {
    let e = CGEvent(keyboardEventSource: nil, virtualKey: code, keyDown: false)
    e?.type = .flagsChanged; e?.flags = flags; e?.post(tap: .cghidEventTap); usleep(10_000)
}
// The session's modifier flags as WindowServer combines them (what a nil-source event inherits).
func sessionModifiers() -> UInt64 {
    CGEventSource.flagsState(.combinedSessionState).rawValue &
        (CGEventFlags.maskControl.rawValue | CGEventFlags.maskAlternate.rawValue | CGEventFlags.maskShift.rawValue |
         CGEventFlags.maskCommand.rawValue | CGEventFlags.maskSecondaryFn.rawValue)
}
func flags(_ spec: String) throws -> CGEventFlags {
    var f: CGEventFlags = []
    for name in spec.split(separator: "+") {
        switch name {
        case "cmd": f.insert(.maskCommand)
        case "ctrl": f.insert(.maskControl)
        case "alt": f.insert(.maskAlternate)
        case "shift": f.insert(.maskShift)
        case "fn": f.insert(.maskSecondaryFn)
        default: throw Failure(message: "unknown modifier \(name)")
        }
    }
    return f
}
// MARK: input target
// Keys and text go to whatever application is frontmost: an operator's Cmd-Q meant for QuickTime Player
// quit Photos, which the owner had just brought forward. `key` and
// `type` name the application that must be frontmost (--app NAME|BUNDLE_ID|PID) or state that whatever is
// frontmost is intended (--any); move, click, drag, drag-paced and scroll take --app optionally. The check runs
// immediately before posting and never activates the target: taking focus from the owner is the fault.
enum InputTarget: Equatable { case any; case app(String) }
struct AppInfo { let pid: pid_t; let bundleID: String?; let name: String? }
let keyboardCommands: Set<String> = ["key", "type"]
let pointerCommands: Set<String> = ["move", "click", "drag", "drag-paced", "scroll"]
struct Refusal: Error { let message: String; var extra: [String: Any] = [:] }
// Takes --app SPEC and --any out of ARGS wherever they stand. The host puts them first, so a helper
// that predates them answers "unknown command --app" instead of posting.
func splitTarget(_ args: [String]) throws -> (target: InputTarget?, rest: [String]) {
    var target: InputTarget?, rest: [String] = [], i = 0
    while i < args.count {
        switch args[i] {
        case "--app", "--any":
            guard target == nil else { throw Failure(message: "give one --app or --any") }
            if args[i] == "--any" { target = .any; i += 1; continue }
            guard i + 1 < args.count, !args[i + 1].isEmpty else { throw Failure(message: "--app needs NAME, BUNDLE_ID or PID") }
            target = .app(args[i + 1]); i += 2
        default: rest.append(args[i]); i += 1
        }
    }
    return (target, rest)
}
func isPid(_ spec: String) -> Bool { !spec.isEmpty && spec.allSatisfy { $0.isASCII && $0.isNumber } }
// SPEC is a pid (digits), else a bundle id or localized name, compared without case.
func appMatches(_ spec: String, _ app: AppInfo) -> Bool {
    if isPid(spec) { return pid_t(spec) == app.pid }
    let s = spec.lowercased()
    return app.bundleID?.lowercased() == s || app.name?.lowercased() == s
}
func describe(_ app: AppInfo?) -> String {
    guard let app else { return "no application" }
    return "\(app.name ?? "?") (\(app.bundleID ?? "no bundle id"), pid \(app.pid))"
}
// The "may I post" decision: nil to post, else why not.
func inputRefusal(command: String, target: InputTarget?, frontmost: AppInfo?) -> String? {
    switch target {
    case nil:
        guard keyboardCommands.contains(command) else { return nil }
        return "\(command) needs --app NAME|BUNDLE_ID|PID (the application that must be frontmost) or --any " +
            "(whatever is frontmost is intended: the login window, system-wide shortcuts such as Mission Control)"
    case .any?: return nil
    case .app(let spec)?:
        if let app = frontmost, appMatches(spec, app) { return nil }
        return "frontmost is \(describe(frontmost)), not \(spec)"
    }
}
func appDict(_ app: AppInfo) -> [String: Any] {
    ["pid": app.pid, "bundle_id": app.bundleID ?? "", "name": app.name ?? ""]
}
// `serve` never runs its main run loop, and NSWorkspace's application lists change only when it runs.
func pumpRunLoop() {
    for _ in 0..<50 where CFRunLoopRunInMode(.defaultMode, 0, true) == .handledSource {}
}
func axElement(_ e: AXUIElement, _ attribute: String) -> AXUIElement? {
    var v: CFTypeRef?
    guard AXUIElementCopyAttributeValue(e, attribute as CFString, &v) == .success, let v,
          CFGetTypeID(v) == AXUIElementGetTypeID() else { return nil }
    return (v as! AXUIElement)
}
// The application that gets keys now: the system-wide AX focused application (a live query of
// WindowServer's focus, which also sees a panel such as Spotlight), else NSWorkspace's frontmost.
func frontmostApp() -> AppInfo? {
    var pid: pid_t = 0
    if let focused = axElement(AXUIElementCreateSystemWide(), kAXFocusedApplicationAttribute),
       AXUIElementGetPid(focused, &pid) == .success, pid > 0 {
    } else {
        pumpRunLoop()
        pid = NSWorkspace.shared.frontmostApplication?.processIdentifier ?? 0
        if pid <= 0 { return nil }
    }
    let app = NSRunningApplication(processIdentifier: pid)
    return AppInfo(pid: pid, bundleID: app?.bundleIdentifier, name: app?.localizedName)
}
func checkTarget(_ command: String, _ target: InputTarget?) throws {
    var front: AppInfo?
    if case .app? = target { front = frontmostApp() }
    if let refusal = inputRefusal(command: command, target: target, frontmost: front) {
        throw Refusal(message: refusal, extra: front.map { ["frontmost": appDict($0)] } ?? [:])
    }
}
func key(_ code: CGKeyCode, _ f: CGEventFlags = [], to target: InputTarget?) throws {
    try checkTarget("key", target)
    // A real keyboard sends flagsChanged for each modifier; key events that only carry the flags leave the session
    // state with those modifiers down (R3: after the Ctrl-arrow space switches every later drag failed).
    let mods = modifierSequence(f)
    for (c, fl) in mods.down { postFlagsChanged(c, fl) }
    for down in [true, false] {
        let e = CGEvent(keyboardEventSource: nil, virtualKey: code, keyDown: down)
        e?.flags = f; e?.post(tap: .cghidEventTap); usleep(20_000)
    }
    for (c, fl) in mods.up { postFlagsChanged(c, fl) }
}
// The workload's own window (#100 workload). It opens a copy of the D4a text under a name
// no other window has and works on that window only: other windows of OWNER, restored or
// unsaved, on any space, are never chosen, moved, closed or saved. The copy lives in /tmp,
// which macOS clears at boot, so a window the application restores after a reboot finds no
// file and does not come back.
let workloadTemplate = "/Users/Shared/bigsurf-d4a/d4a.txt"
let workloadDirectory = "/tmp/bigsurf-workload"
// run-007's d4a.txt window (656x422) at the workload's origin.
let workloadFrame = CGRect(x: 160, y: 200, width: 656, height: 422)
struct RunWindow { let pid: pid_t; let id: CGWindowID; let element: AXUIElement; let title: String; let path: String }
// The one layer-0 window of PID titled TITLE in a CGWindowList; nil for none or several.
func runWindowID(_ list: [[String: Any]], pid: pid_t, title: String) -> CGWindowID? {
    let ids = list.filter {
        ($0[kCGWindowOwnerPID as String] as? Int) == Int(pid) && ($0[kCGWindowLayer as String] as? Int) == 0 &&
        ($0[kCGWindowName as String] as? String) == title
    }.compactMap { ($0[kCGWindowNumber as String] as? Int).map { CGWindowID($0) } }
    return ids.count == 1 ? ids[0] : nil
}
// Window ID's frame while it is on screen (on the current space), else nil.
func windowFrame(id: CGWindowID) -> CGRect? {
    windowFrame(CGWindowListCopyWindowInfo([.optionOnScreenOnly, .excludeDesktopElements], kCGNullWindowID) as? [[String: Any]] ?? [],
                id: id)
}
// #118: what WindowServer composites on the current space, from an on-screen list: visible layer-0 windows per
// owner and the visible windows of other layers (menu bar, Dock, panels). The space-switch phase's GPU work follows
// it (run R8 boot 3: 50 % more draws in the switch away than R4 boot 2 at equal GPU time per pass), so a phase is
// compared only between runs whose scenes are equal.
func sceneInventory(_ list: [[String: Any]]) -> [String: Any] {
    var owners: [String: Int] = [:], others = 0
    for w in list where (w[kCGWindowAlpha as String] as? Double ?? 1) > 0 {
        if (w[kCGWindowLayer as String] as? Int ?? 0) == 0 {
            owners[w[kCGWindowOwnerName as String] as? String ?? "?", default: 0] += 1
        } else { others += 1 }
    }
    return ["windows": owners.values.reduce(0, +), "owners": owners, "other_layers": others]
}
func windowFrame(_ list: [[String: Any]], id: CGWindowID) -> CGRect? {
    for w in list where (w[kCGWindowNumber as String] as? Int) == Int(id) {
        guard let b = w[kCGWindowBounds as String] as? NSDictionary, let r = CGRect(dictionaryRepresentation: b) else { return nil }
        return r
    }
    return nil
}
func windowExists(id: CGWindowID) -> Bool {
    let list = CGWindowListCopyWindowInfo([.optionIncludingWindow], id) as? [[String: Any]] ?? []
    return list.contains { ($0[kCGWindowNumber as String] as? Int) == Int(id) }
}
// The front-most window under P in a front-to-back CGWindowList (the on-screen list's order), among the
// layers a click lands on: normal (0) up to below the Dock's level (20). Not the cursor, the menu bar or a
// transparent overlay. Run R3: the Dock (layer 20) and Notification Center (layer 21, while an alert is up) each
// keep a full-screen window with alpha 1 that clicks pass through, so every point read as covered.
func windowAt(_ list: [[String: Any]], _ p: CGPoint) -> [String: Any]? {
    list.first { w in
        guard let layer = w[kCGWindowLayer as String] as? Int, (0..<20).contains(layer),
              ((w[kCGWindowAlpha as String] as? NSNumber)?.doubleValue ?? 1) > 0,
              let b = w[kCGWindowBounds as String] as? NSDictionary, let r = CGRect(dictionaryRepresentation: b) else { return false }
        return r.contains(p)
    }
}
// Where a title-bar drag of window ID (at FRAME) starts: the title row 12 points below its top, at the middle,
// else the nearest point of that row (4-point steps, clear of the window buttons) where ID is the front-most
// window. nil when another window covers the whole row. R2: TextEdit's launch Open panel (278,151 884x448)
// or an earlier workload's window covered the middle, and the drag moved that window instead.
func dragStart(_ list: [[String: Any]], id: CGWindowID, frame: CGRect) -> CGPoint? {
    let y = frame.minY + 12, low = frame.minX + 90, high = frame.maxX - 20
    var offsets: [CGFloat] = [0]
    for k in 1...Int(max(frame.width / 8, 1)) { offsets += [CGFloat(-4 * k), CGFloat(4 * k)] }
    for o in offsets {
        let p = CGPoint(x: frame.midX + o, y: y)
        if p.x < low || p.x > high { continue }
        if (windowAt(list, p)?[kCGWindowNumber as String] as? Int) == Int(id) { return p }
    }
    return nil
}
func axString(_ e: AXUIElement, _ attribute: String) -> String? {
    var v: CFTypeRef?
    return AXUIElementCopyAttributeValue(e, attribute as CFString, &v) == .success ? v as? String : nil
}
// Opens a fresh copy of the template with OWNER and waits (10 s) for its window.
// The session's lock shield (CGSSessionScreenIsLocked). While it is up an application's new window
// stays behind it and the AX window list never shows the run's document, so a workload under the
// lock is refused instead of waiting for a window. An autologin after a shutdown under the lock
// raises the shield 10-90 s after login (loginwindow kLWLockFromCookieFile), so check it here.
func sessionLocked() -> Bool {
    let session = CGSessionCopyCurrentDictionary() as? [String: Any]
    return (session?["CGSSessionScreenIsLocked"] as? Bool) ?? false
}
func openRunWindow(owner: String) throws -> RunWindow {
    if sessionLocked() { throw Failure(message: "the session is locked: no workload under the lock shield") }
    guard let text = FileManager.default.contents(atPath: workloadTemplate) else { throw Failure(message: "no \(workloadTemplate)") }
    try FileManager.default.createDirectory(atPath: workloadDirectory, withIntermediateDirectories: true)
    let name = "d4a-workload-\(String(mach_absolute_time(), radix: 16)).txt"
    let path = workloadDirectory + "/" + name
    guard FileManager.default.createFile(atPath: path, contents: text) else { throw Failure(message: "cannot write \(path)") }
    // `open -a` hands the file over at launch, so a launch makes no Untitled document.
    do { _ = try runTool("/usr/bin/open", ["-a", owner, path]) } catch { try? FileManager.default.removeItem(atPath: path); throw error }
    // A first launch of OWNER on a fresh boot can take well over 10 s; wait up to 30 s.
    for _ in 0..<300 {
        usleep(100_000)
        if sessionLocked() { throw Failure(message: "the session locked while \(owner) opened \(path) (file left in place)") }
        for app in NSWorkspace.shared.runningApplications where app.localizedName == owner {
            var windows: CFTypeRef?
            guard AXUIElementCopyAttributeValue(AXUIElementCreateApplication(app.processIdentifier), kAXWindowsAttribute as CFString,
                                                &windows) == .success, let list = windows as? [AXUIElement] else { continue }
            for w in list where axString(w, kAXDocumentAttribute).flatMap({ URL(string: $0)?.lastPathComponent }) == name {
                guard let title = axString(w, kAXTitleAttribute) else { continue }
                let cg = CGWindowListCopyWindowInfo([.excludeDesktopElements], kCGNullWindowID) as? [[String: Any]] ?? []
                if let id = runWindowID(cg, pid: app.processIdentifier, title: title) {
                    return RunWindow(pid: app.processIdentifier, id: id, element: w, title: title, path: path)
                }
            }
        }
    }
    throw Failure(message: "\(owner) showed no window for \(path) in 30 s (file left in place)")
}
// Closes the run's window with its close button, then removes its file. The workload never types into the
// document, so no save sheet follows. (AppKit windows have no AXEdited attribute: the earlier guard on it
// never passed, every workload left its window open, and the next workload's drag hit that window; R2.)
// Never answers a dialog: a window still open after 3 s stays with its file, and the reply says whether a sheet is up.
func closeRunWindow(_ w: RunWindow) -> [String: Any] {
    var info: [String: Any] = ["id": w.id, "title": w.title, "path": w.path]
    var button: CFTypeRef?
    guard AXUIElementCopyAttributeValue(w.element, kAXCloseButtonAttribute as CFString, &button) == .success, let b = button,
          CFGetTypeID(b) == AXUIElementGetTypeID(), AXUIElementPerformAction(b as! AXUIElement, kAXPressAction as CFString) == .success
    else { info["closed"] = false; info["reason"] = "no close button"; return info }
    var gone = false
    for _ in 0..<30 where !gone { usleep(100_000); gone = !windowExists(id: w.id) }
    info["closed"] = gone
    if gone { try? FileManager.default.removeItem(atPath: w.path); return info }
    var children: CFTypeRef?
    let sheet = AXUIElementCopyAttributeValue(w.element, kAXChildrenAttribute as CFString, &children) == .success &&
        ((children as? [AXUIElement]) ?? []).contains { axString($0, kAXRoleAttribute) == kAXSheetRole }
    info["reason"] = sheet ? "a sheet is up after its close button (left as it is)" : "still open after 3 s"
    return info
}
// Brings the run's window to the front of its application and the application to the front. Activation first:
// activating the owner can order its other windows (a launch Open panel) forward, so the raise comes after it.
func raiseRunWindow(_ run: RunWindow) {
    NSRunningApplication(processIdentifier: run.pid)?.activate()
    usleep(300_000)
    AXUIElementSetAttributeValue(run.element, kAXMainAttribute as CFString, kCFBooleanTrue)
    AXUIElementPerformAction(run.element, kAXRaiseAction as CFString)
}
func onScreenWindows() -> [[String: Any]] {
    CGWindowListCopyWindowInfo([.optionOnScreenOnly, .excludeDesktopElements], kCGNullWindowID) as? [[String: Any]] ?? []
}
func describeWindow(_ w: [String: Any]?) -> String {
    guard let w else { return "nothing" }
    return "\(w[kCGWindowOwnerName as String] as? String ?? "?") \"\(w[kCGWindowName as String] as? String ?? "")\" (id \(w[kCGWindowNumber as String] as? Int ?? 0))"
}
// The D4a fixed workload: 3 title-bar drags of the run's own OWNER window (300 points,
// 60 steps of 10 ms), a pointer-only sweep (60 moves of 5 points every 10 ms, no button,
// below the window, OWNER hidden so its caret does not blink; D4b, #763), 5 Mission Control open/close cycles, then 5 switches to the
// next space and back. Events are posted from this process, so the dragged
// application's own event loop stays free. In iteration 3 the Mission Control close and the
// space switch back are each preceded, 0.3 s ahead, by a touch of the plugin's pass-timer
// request file (it arms on a newer mtime and polls every 250 ms; #100 D4 rest R7).
let passTimeRequest = "/tmp/nvmtl-passtime-request"
func touchPassTimeRequest() -> [String: Any] {
    let fd = open(passTimeRequest, O_WRONLY | O_CREAT, 0o666)
    guard fd >= 0 else { return ["ok": false, "errno": errno] }
    defer { close(fd) }
    _ = fchmod(fd, 0o666)   // fails harmlessly on a file another user created
    return futimens(fd, nil) == 0 ? ["ok": true] : ["ok": false, "errno": errno]
}
func workload(owner: String) throws -> [String: Any] {
    let run = try openRunWindow(owner: owner)
    var reply: [String: Any]
    do {
        let evidence = try prepareWorkloadWindow(run)
        reply = try workloadPhases(owner: owner, run)
        reply["pre_input"] = evidence
    } catch { _ = closeRunWindow(run); throw error }
    reply["window"] = closeRunWindow(run)
    return reply
}

func normalWindowIDs(_ list: [[String: Any]], pid: pid_t) -> [Int] {
    list.filter {
        ($0[kCGWindowOwnerPID as String] as? Int) == Int(pid) && ($0[kCGWindowLayer as String] as? Int) == 0 &&
        ($0[kCGWindowAlpha as String] as? Double ?? 1) > 0
    }.compactMap { $0[kCGWindowNumber as String] as? Int }
}

func workloadWindowProblem(_ visible: [Int], disposable: Int, owner: pid_t, frontmost: pid_t?) -> String? {
    if frontmost != owner { return "the workload application is not frontmost" }
    if !visible.contains(disposable) { return "the disposable workload window is not on screen" }
    if visible.contains(where: { $0 != disposable }) { return "another window of the workload application is on screen" }
    return nil
}

func prepareWorkloadWindow(_ run: RunWindow) throws -> [String: Any] {
    var origin = workloadFrame.origin, size = workloadFrame.size
    if let v = AXValueCreate(.cgPoint, &origin) { AXUIElementSetAttributeValue(run.element, kAXPositionAttribute as CFString, v) }
    if let v = AXValueCreate(.cgSize, &size) { AXUIElementSetAttributeValue(run.element, kAXSizeAttribute as CFString, v) }
    raiseRunWindow(run)
    usleep(1_200_000)
    let focused = axElement(AXUIElementCreateApplication(run.pid), kAXFocusedWindowAttribute)
    let focusedDocument = focused.flatMap { axString($0, kAXDocumentAttribute) }
    let parked = parkedWindows.map { saved -> [String: Any] in
        let read = minimizedRead(saved.element)
        return ["pid": saved.pid, "title": saved.title, "window_id": saved.id as Any? ?? NSNull(),
                "ax_status": read.status.rawValue, "minimized": read.value as Any? ?? NSNull()]
    }
    // AX minimize readback can lag or be unavailable across activation. The focused process and the exact
    // disposable CG window on this Space establish the target. Record the AX reads as corroborating evidence.
    let frontmost = frontmostApp()
    let visible = normalWindowIDs(onScreenWindows(), pid: run.pid)
    let evidence: [String: Any] = ["run_pid": run.pid, "run_window_id": run.id, "run_document": run.path,
                                  "focused_document": focusedDocument as Any? ?? NSNull(),
                                  "frontmost_pid": frontmost?.pid as Any? ?? NSNull(),
                                  "owner_visible_window_ids": visible, "parked": parked]
    if !parked.isEmpty, let why = workloadWindowProblem(visible, disposable: Int(run.id), owner: run.pid, frontmost: frontmost?.pid) {
        throw Refusal(message: why, extra: ["pre_input": evidence])
    }
    return evidence
}

func workloadWindowPreflight(owner: String) throws -> [String: Any] {
    let run = try openRunWindow(owner: owner)
    do {
        let evidence = try prepareWorkloadWindow(run)
        let closed = closeRunWindow(run)
        return ["ok": closed["closed"] as? Bool == true, "pre_input": evidence, "window": closed]
    } catch { _ = closeRunWindow(run); throw error }
}

// #866: the Stage Manager phase switches the stage between the run's window (OWNER) and a second application's
// window, both opened by the workload, with `open -a` (Launch Services activation, as Mission Control opens):
// no key reaches any application. It reads the owner's Stage Manager setting and never writes it; with Stage
// Manager off, or the second application already running (the owner's instance), it records why and skips.
let stageManagerDomain = "com.apple.WindowManager" as CFString
let stageManagerSecond = (name: "Calculator", bundleID: "com.apple.calculator")
let stageManagerIterations = 5
// The setting as the session's WindowManager reads it: nil when the key is unset (Stage Manager's default, off).
func stageManagerSetting() -> Bool? {
    CFPreferencesAppSynchronize(stageManagerDomain)
    guard let v = CFPreferencesCopyAppValue("GloballyEnabled" as CFString, stageManagerDomain) else { return nil }
    return (v as? NSNumber)?.boolValue
}
// nil to run the phase, else why it is skipped.
func stageManagerSkip(enabled: Bool?, secondRunning: Bool) -> String? {
    switch enabled {
    case nil: return "Stage Manager is off (com.apple.WindowManager GloballyEnabled unset)"
    case false?: return "Stage Manager is off (com.apple.WindowManager GloballyEnabled 0)"
    case true?: break
    }
    if secondRunning { return "\(stageManagerSecond.name) is already running (not the workload's instance)" }
    return nil
}
func runningApp(bundleID: String) -> NSRunningApplication? {
    pumpRunLoop()
    return NSWorkspace.shared.runningApplications.first { $0.bundleIdentifier == bundleID && !$0.isTerminated }
}
// Waits up to SECONDS for PID to hold the keyboard focus (the stage it is on is the centre stage).
func waitFrontmost(_ pid: pid_t, seconds: Double) -> Bool {
    for _ in 0..<max(1, Int(seconds * 10)) {
        if frontmostApp()?.pid == pid { return true }
        usleep(100_000)
    }
    return frontmostApp()?.pid == pid
}

func workloadPhases(owner: String, _ run: RunWindow) throws -> [String: Any] {
    func frame() -> CGRect? { windowFrame(id: run.id) }
    var tb = mach_timebase_info_data_t(); mach_timebase_info(&tb)
    var markers: [[String: Any]] = [["event": "configuration", "clock": "mach_absolute_time", "numer": tb.numer, "denom": tb.denom,
                                     "owner": owner, "drag_iterations": 3, "drag_steps": 200, "step_seconds": 0.004,
                                     "pointer_sweep_moves": 150, "mission_control_iterations": 5, "space_switch_iterations": 5,
                                     "stage_manager_iterations": stageManagerIterations, "stage_manager_second": stageManagerSecond.name]]
    func mark(_ event: String, _ iteration: Int = 0) {
        markers.append(["event": event, "iteration": iteration, "mach_absolute_time": mach_absolute_time()])
    }
    // `tick`, not `mach_absolute_time`: the analyses cut phases on markers that carry the latter.
    func passTime(_ before: String, _ iteration: Int) {
        var m = touchPassTimeRequest(); m["event"] = "passtime_request"; m["before"] = before
        m["iteration"] = iteration; m["tick"] = mach_absolute_time(); markers.append(m)
    }
    // Input is posted every 4 ms on an absolute grid, so every 8.33 ms frame has a new position. A relative
    // usleep(10 ms) per step came out at 13.9 ms, about 72 positions a second, which capped the drag below 120 Hz.
    let stepTicks = UInt64(4_000_000) * UInt64(tb.denom) / UInt64(tb.numer)
    // A modifier still down in the session state (posted earlier with flags and never released) is released here
    // and recorded; the drags post with no flags either way.
    let heldAtStart = sessionModifiers()
    if heldAtStart != 0 { postFlagsChanged(59, []) }
    markers.append(["event": "modifiers", "held_at_start": heldAtStart, "held_after_release": sessionModifiers()])
    // `tick`, not `mach_absolute_time`, as passTime: the home space's scene and the frontmost application, read
    // before the first phase.
    markers.append(sceneInventory(onScreenWindows()).merging(["event": "scene", "space": "home", "tick": mach_absolute_time(),
                                                              "frontmost": frontmostApp()?.name ?? ""]) { a, _ in a })
    mark("workload_start")
    for i in 1...3 {
        guard let before = frame() else { return ["ok": false, "error": "window lost before drag \(i)", "markers": markers] }
        let dx: CGFloat = i.isMultiple(of: 2) ? -300 : 300
        // The drag must start on the run's window: another window over its title bar takes the press.
        var found = dragStart(onScreenWindows(), id: run.id, frame: before)
        for _ in 0..<3 where found == nil { raiseRunWindow(run); usleep(500_000); found = dragStart(onScreenWindows(), id: run.id, frame: before) }
        guard let start = found else {
            let cover = windowAt(onScreenWindows(), CGPoint(x: before.midX, y: before.minY + 12))
            return ["ok": false, "error": "drag \(i): the title bar of the run's window is covered by \(describeWindow(cover))", "markers": markers]
        }
        var input: [UInt64] = []
        mouse(.mouseMoved, start); usleep(30_000)
        mark("drag_start", i); mouse(.leftMouseDown, start); usleep(30_000)
        let dragStart = mach_absolute_time()
        for step in 1...200 {
            mach_wait_until(dragStart + UInt64(step) * stepTicks)
            input.append(mach_absolute_time())
            mouse(.leftMouseDragged, CGPoint(x: start.x + dx * CGFloat(step) / 200, y: start.y))
        }
        mouse(.leftMouseUp, CGPoint(x: start.x + dx, y: start.y))
        mark("drag_end", i)
        usleep(1_000_000)
        guard let after = frame() else { return ["ok": false, "error": "window left the screen in drag \(i)", "markers": markers] }
        let observed = after.minX - before.minX
        markers.append(["event": "drag_observed", "iteration": i, "requested_dx": dx, "observed_dx": observed, "input_ticks": input,
                        "start": [start.x, start.y], "modifiers": sessionModifiers()])
        if abs(observed - dx) > 15 {
            return ["ok": false, "error": "drag \(i) moved the window \(observed) of \(dx) points (start \(start.x),\(start.y) on top; " +
                    "session modifiers 0x\(String(sessionModifiers(), radix: 16)))", "markers": markers]
        }
    }
    // Pointer only: every frame here is one WindowServer draws for the pointer (PLAN-d4b 3.3).
    // #763: OWNER is hidden for the sweep. Its key window's text caret blinks on a 1 s cycle that WindowServer
    // animates at the panel rate for about 770 ms of every second (R21 and night-1121: every sweep composite
    // fell on that cycle; in its 230 ms gap 40 cursor-only commits made no composite). Hidden, the scene is the
    // desktop and the sweep counts what the pointer alone costs. `open -a` brings OWNER back, as in Stage Manager.
    if let f = frame() {
        let origin = CGPoint(x: f.minX, y: f.maxY + 40)
        let app = NSRunningApplication(processIdentifier: run.pid)
        let hidden = app?.hide() ?? false
        mouse(.mouseMoved, origin); usleep(1_000_000)
        markers.append(["event": "pointer_sweep_scene", "owner_hide": hidden, "owner_hidden": app?.isHidden ?? false,
                        "frontmost": frontmostApp()?.name ?? "", "tick": mach_absolute_time()])
        mark("pointer_sweep_start")
        let sweepStart = mach_absolute_time()
        for step in 1...150 {
            mach_wait_until(sweepStart + UInt64(step) * stepTicks)
            mouse(.mouseMoved, CGPoint(x: origin.x + CGFloat(step) * 2, y: origin.y))
        }
        usleep(200_000)
        mark("pointer_sweep_end")
        _ = try runTool("/usr/bin/open", ["-a", owner]); usleep(1_000_000)
        markers.append(["event": "pointer_sweep_restored", "owner_hidden": app?.isHidden ?? false,
                        "frontmost": frontmostApp()?.name ?? "", "window": frame() != nil, "tick": mach_absolute_time()])
    }
    for i in 1...5 {
        mark("mission_control_open", i); _ = try runTool("/usr/bin/open", ["-a", "Mission Control"])
        if i == 3 { usleep(1_700_000); passTime("mission_control_close", i); usleep(300_000) } else { usleep(2_000_000) }
        // --any: Escape goes to Mission Control (the Dock), which holds the keyboard while it is open.
        mark("mission_control_close", i); try key(53, to: .any); usleep(2_000_000)
    }
    // Arrow keys carry the fn and numeric-pad flags on real keyboards; the space-switch hotkey matches on them.
    let arrow: CGEventFlags = [.maskControl, .maskSecondaryFn, .maskNumericPad]
    for i in 1...5 {
        // --any: Ctrl-arrow is the system-wide space-switch hotkey, taken before any application sees it.
        mark("space_switch_away", i); try key(124, arrow, to: .any)
        if i == 3 { usleep(1_200_000); passTime("space_switch_back", i); usleep(300_000) } else { usleep(1_500_000) }
        // The away check's own on-screen list also gives the destination space's scene (first iteration).
        let awayList = onScreenWindows()
        let away = windowFrame(awayList, id: run.id) == nil
        if i == 1 {
            markers.append(sceneInventory(awayList).merging(["event": "scene", "space": "away", "tick": mach_absolute_time()]) { a, _ in a })
        }
        mark("space_switch_back", i); try key(123, arrow, to: .any); usleep(1_500_000)
        let back = frame() != nil
        markers.append(["event": "space_observed", "iteration": i, "away": away, "back": back])
        if !away || !back {
            return ["ok": false, "error": "space switch \(i): window left the screen \(away), returned \(back)", "markers": markers]
        }
    }
    // #866: Stage Manager. The away marker comes right before the second application is activated, the back marker
    // right before OWNER is; the phase window runs from away to 1.2 s after back. A failure ends the phase with its
    // reason and leaves the phases before it as measured.
    func stageNote(_ event: String, _ reason: String) {
        markers.append(["event": event, "reason": reason, "tick": mach_absolute_time()])
    }
    let enabled = stageManagerSetting()
    markers.append(["event": "stage_manager_setting", "globally_enabled": enabled.map { $0 as Any } ?? NSNull(),
                    "tick": mach_absolute_time()])
    if let why = stageManagerSkip(enabled: enabled, secondRunning: runningApp(bundleID: stageManagerSecond.bundleID) != nil) {
        stageNote("stage_manager_skipped", why)
    } else {
        _ = try runTool("/usr/bin/open", ["-a", stageManagerSecond.name])
        var second: NSRunningApplication?
        for _ in 0..<100 where second == nil { usleep(100_000); second = runningApp(bundleID: stageManagerSecond.bundleID) }
        if let second, waitFrontmost(second.processIdentifier, seconds: 10) {
            usleep(1_500_000)
            _ = try runTool("/usr/bin/open", ["-a", owner])
            if !waitFrontmost(run.pid, seconds: 5) {
                stageNote("stage_manager_failed", "\(owner) did not come back to the centre stage before the first switch")
            } else {
                usleep(1_500_000)
                for i in 1...stageManagerIterations {
                    mark("stage_manager_away", i); _ = try runTool("/usr/bin/open", ["-a", stageManagerSecond.name])
                    usleep(1_500_000)
                    let away = frontmostApp()?.pid == second.processIdentifier
                    mark("stage_manager_back", i); _ = try runTool("/usr/bin/open", ["-a", owner])
                    usleep(1_500_000)
                    let back = frontmostApp()?.pid == run.pid && frame() != nil
                    markers.append(["event": "stage_observed", "iteration": i, "away": away, "back": back])
                    if !away || !back {
                        stageNote("stage_manager_failed", "switch \(i): \(stageManagerSecond.name) frontmost \(away), " +
                                  "\(owner) with the run's window back \(back)")
                        break
                    }
                }
            }
        } else {
            stageNote("stage_manager_failed", "\(stageManagerSecond.name) did not open on the centre stage within 10 s")
        }
        // Quit the workload's own instance by its process (an Apple event to that app, no key), then wait for it.
        if let second {
            second.terminate()
            for _ in 0..<50 where !second.isTerminated { usleep(100_000); pumpRunLoop() }
            markers.append(["event": "stage_manager_second_quit", "terminated": second.isTerminated, "tick": mach_absolute_time()])
        }
    }
    mark("workload_end")
    return ["markers": markers]
}
func axNodes(_ element: AXUIElement, depth: Int, level: Int, into out: inout [[String: Any]]) {
    if out.count >= 600 { return }
    var node: [String: Any] = ["level": level]
    for (key, attribute) in [("role", kAXRoleAttribute), ("title", kAXTitleAttribute),
                             ("desc", kAXDescriptionAttribute), ("value", kAXValueAttribute)] {
        var v: CFTypeRef?
        if AXUIElementCopyAttributeValue(element, attribute as CFString, &v) == .success,
           let s = v as? String, !s.isEmpty { node[key] = String(s.prefix(120)) }
    }
    var pv: CFTypeRef?, sv: CFTypeRef?
    var point = CGPoint.zero, size = CGSize.zero
    if AXUIElementCopyAttributeValue(element, kAXPositionAttribute as CFString, &pv) == .success,
       AXUIElementCopyAttributeValue(element, kAXSizeAttribute as CFString, &sv) == .success,
       let pv, let sv, CFGetTypeID(pv) == AXValueGetTypeID(), CFGetTypeID(sv) == AXValueGetTypeID(),
       AXValueGetValue(pv as! AXValue, .cgPoint, &point), AXValueGetValue(sv as! AXValue, .cgSize, &size) {
        node["frame"] = [point.x, point.y, size.width, size.height]
    }
    out.append(node)
    guard level < depth else { return }
    var children: CFTypeRef?
    if AXUIElementCopyAttributeValue(element, kAXChildrenAttribute as CFString, &children) == .success,
       let list = children as? [AXUIElement] {
        for child in list { axNodes(child, depth: depth, level: level + 1, into: &out) }
    }
}
func runTool(_ path: String, _ args: [String]) throws -> [String: Any] {
    let p = Process(); let err = Pipe()
    p.executableURL = URL(fileURLWithPath: path); p.arguments = args
    p.standardOutput = FileHandle.nullDevice; p.standardError = err
    try p.run()
    let text = String(data: err.fileHandleForReading.readDataToEndOfFile(), encoding: .utf8) ?? ""
    p.waitUntilExit()
    if p.terminationStatus != 0 { throw Failure(message: "\(path) exited \(p.terminationStatus): \(text.prefix(300))") }
    return [:]
}

// Narrow #461/#781 capture policy. No caller-selected executable, environment, device,
// nested encoder, display index, frame count, low-power setting or timeout.
struct CaptureEncodePlan {
    let executable: String
    let arguments: [String]
    let environment: [String: String]
    let output: String
    let reference: String?
    let timeout: Double
    var stdout: String { output + ".stdout.log" }
    var stderr: String { output + ".stderr.log" }
}
func captureEncodePlan(_ args: [String]) throws -> CaptureEncodePlan {
    let hevcRoot = "/Users/Shared/enc461-iosurface"
    let ffmpegRoot = "/Users/Shared/bigsurf-r18-781"
    let base = ["PATH": "/usr/bin:/bin:/usr/sbin:/sbin", "LIBVA_DRIVER_NAME": "iHD",
                "LIBVA_DRIVERS_PATH": "/opt/bigsurf-va/lib/dri"]
    if args == ["capture-encode", "hevc"] {
        var env = base
        env["BIGSURF_VA_REFERENCE_BGRA"] = hevcRoot + "/reference.bgra"
        return CaptureEncodePlan(executable: hevcRoot + "/hevcencode",
            arguments: ["--display", "drm", "-w", "1920", "-h", "1088", "-n", "300",
                        "-o", hevcRoot + "/captured.hevc", "--rcmode", "CQP", "--initialqp", "26",
                        "--intra_period", "30", "--idr_period", "30", "--ip_period", "1",
                        "--p2b", "0", "--lowpower", "0", "--syncmode"],
            environment: env, output: hevcRoot + "/captured.hevc",
            reference: hevcRoot + "/reference.bgra", timeout: 130)
    }
    guard args.count == 4, args[0] == "capture-encode", args[1] == "ffmpeg",
          ["40", "80"].contains(args[2]) else {
        throw Failure(message: "capture-encode hevc | capture-encode ffmpeg 40|80 OUTPUT (fixed staging roots only)")
    }
    let output = args[3], prefix = ffmpegRoot + "/"
    guard output.hasPrefix(prefix) else { throw Failure(message: "capture output must be under \(ffmpegRoot)") }
    let parts = String(output.dropFirst(prefix.count)).components(separatedBy: "/")
    let legal = CharacterSet(charactersIn: "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.")
    guard parts.last == "output\(args[2]).h264", parts.allSatisfy({
        !$0.isEmpty && $0 != "." && $0 != ".." && !$0.hasPrefix("-") &&
        $0.unicodeScalars.allSatisfy { legal.contains($0) }
    }) else { throw Failure(message: "capture output needs safe path components and output\(args[2]).h264") }
    var env = base
    env["DYLD_LIBRARY_PATH"] = "/opt/bigsurf-va/lib"
    env["DYLD_INSERT_LIBRARIES"] = ffmpegRoot + "/libva-sync-time.dylib"
    env["BIGSURF_VA_SYNC_PER_CALL"] = "1"
    return CaptureEncodePlan(executable: ffmpegRoot + "/capture-ffmpeg",
        arguments: ["/dev/dri/renderD128", output, args[2], "--surface-stream-v1"], environment: env,
        output: output, reference: nil, timeout: 30)
}
// lstat sees dangling symlinks too. Existing evidence is never removed or truncated.
func captureRequireFresh(_ path: String) throws {
    var st = stat()
    if lstat(path, &st) == 0 { throw Failure(message: "capture evidence already exists: \(path)") }
    guard errno == ENOENT else { throw Failure(message: "cannot inspect capture evidence: \(path)") }
}
func captureRequireDirectory(_ path: String) throws {
    var directory: ObjCBool = false
    guard FileManager.default.fileExists(atPath: path, isDirectory: &directory), directory.boolValue,
          URL(fileURLWithPath: path).resolvingSymlinksInPath().path == path else {
        throw Failure(message: "capture directory must exist without symlink components: \(path)")
    }
}
func validateCaptureFiles(_ plan: CaptureEncodePlan) throws {
    try captureRequireDirectory(URL(fileURLWithPath: plan.output).deletingLastPathComponent().path)
    let root = URL(fileURLWithPath: plan.executable).deletingLastPathComponent().path
    try captureRequireDirectory(root)
    var required = [plan.executable]
    if plan.reference == nil { required.append(root + "/libva-sync-time.dylib") }
    for path in required {
        let attrs = try FileManager.default.attributesOfItem(atPath: path)
        guard attrs[.type] as? FileAttributeType == .typeRegular,
              URL(fileURLWithPath: path).resolvingSymlinksInPath().path == path else {
            throw Failure(message: "capture helper must be a regular file at its fixed path: \(path)")
        }
    }
    for path in [plan.output, plan.stdout, plan.stderr] + (plan.reference.map { [$0] } ?? []) {
        try captureRequireFresh(path)
    }
}
func captureLog(_ path: String) throws -> FileHandle {
    let fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0o600)
    guard fd >= 0 else { throw Failure(message: "cannot create fresh capture log: \(path) (errno \(errno))") }
    return FileHandle(fileDescriptor: fd, closeOnDealloc: true)
}
// libproc is a Darwin system API, not a subprocess/shell. #461 has one nested
// hevcencode. Stop the launcher before enumerating/killing its descendants so
// timeout cleanup cannot race it spawning another encoder.
@_silgen_name("proc_listchildpids")
func captureListChildren(_ pid: Int32, _ buffer: UnsafeMutableRawPointer?, _ size: Int32) -> Int32
func captureKillChildren(_ pid: Int32) {
    var children = [Int32](repeating: 0, count: 64)
    // Unlike proc_listpids, proc_listchildpids returns a PID count, not bytes.
    let count = children.withUnsafeMutableBytes { captureListChildren(pid, $0.baseAddress, Int32($0.count)) }
    guard count > 0 else { return }
    for child in children.prefix(min(Int(count), children.count)) where child > 0 {
        _ = kill(child, SIGSTOP)
        captureKillChildren(child)
        _ = kill(child, SIGKILL)
    }
}
func waitCaptureEncode(_ p: Process, finished: DispatchSemaphore, timeout: Double) -> (timedOut: Bool, reaped: Bool) {
    let timedOut = finished.wait(timeout: .now() + timeout) == .timedOut
    guard timedOut else { return (false, true) }
    if p.isRunning {
        _ = kill(p.processIdentifier, SIGSTOP)
        captureKillChildren(p.processIdentifier)
        _ = kill(p.processIdentifier, SIGKILL)
    }
    // Never waitUntilExit here: an unresponsive child must not block the GUI
    // request server indefinitely, even after SIGKILL.
    return (true, finished.wait(timeout: .now() + 2) == .success)
}
// #461's existing encoder interface consumes one completed 1920x1088 BGRA
// IOSurface. Only the GUI calls SCK; the child never requests capture access.
func captureSnapshotLayout(complete: Bool, bgra: Bool, width: Int, height: Int,
                           pitch: Int, allocation: Int) throws {
    guard complete, bgra, width == 1920, height == 1088, pitch >= width * 4,
          allocation >= 0, height <= allocation / pitch else {
        throw Failure(message: "snapshot must be complete 1920x1088 BGRA with valid IOSurface layout")
    }
}
func captureSnapshotEnvironment(_ base: [String: String], surfaceID: UInt32) throws -> [String: String] {
    guard surfaceID != 0 else { throw Failure(message: "snapshot IOSurface has no shareable ID") }
    var env = base
    env.removeValue(forKey: "BIGSURF_VA_USERPTR")
    env["BIGSURF_VA_IOSURFACE_ID"] = String(surfaceID)
    // Explicit spawn file actions map this completion pipe to child stdin;
    // no arbitrary nonstandard descriptor inheritance is required.
    env["BIGSURF_VA_IOSURFACE_READY_FD"] = "0"
    env["BIGSURF_VA_SURFACE_MACH"] = "1"
    return env
}
func captureWriteAll(_ fd: Int32, _ bytes: UnsafeRawPointer, _ count: Int) throws {
    var offset = 0
    while offset < count {
        let n = Darwin.write(fd, bytes.advanced(by: offset), count - offset)
        if n < 0 && errno == EINTR { continue }
        guard n > 0 else { throw Failure(message: "capture evidence/completion write failed (errno \(errno))") }
        offset += n
    }
}
func captureReadyPipe() throws -> FileHandle {
    var fds: [Int32] = [0, 0]
    guard pipe(&fds) == 0 else { throw Failure(message: "snapshot completion pipe failed") }
    let reader = FileHandle(fileDescriptor: fds[0], closeOnDealloc: true)
    defer { close(fds[1]) }
    do {
        var ready: UInt8 = 1
        try withUnsafePointer(to: &ready) { try captureWriteAll(fds[1], $0, 1) }
    } catch { reader.closeFile(); throw error }
    return reader
}
// All state transitions occur on the serving/main thread. Expiry prevents a
// delayed enumeration callback from starting another capture after refusal.
@available(macOS 14.0, *)
func captureHEVCSnapshot() throws -> CMSampleBuffer {
    final class Pending {
        var result: Result<CMSampleBuffer, Error>?
        var expired = false
    }
    let pending = Pending()
    SCShareableContent.getExcludingDesktopWindows(false, onScreenWindowsOnly: true) { content, error in
        DispatchQueue.main.async {
            guard !pending.expired else { return }
            guard let display = content?.displays.first, error == nil else {
                pending.result = .failure(error ?? Failure(message: "display index 0 not found")); return
            }
            let filter = SCContentFilter(display: display, excludingWindows: [])
            let config = SCStreamConfiguration()
            config.width = 1920; config.height = 1088
            config.pixelFormat = kCVPixelFormatType_32BGRA
            config.colorSpaceName = CGColorSpace.sRGB
            config.showsCursor = false
            SCScreenshotManager.captureSampleBuffer(contentFilter: filter, configuration: config) { sample, error in
                DispatchQueue.main.async {
                    guard !pending.expired else { return }
                    if let error = error { pending.result = .failure(error) }
                    else if let sample = sample { pending.result = .success(sample) }
                    else { pending.result = .failure(Failure(message: "no screenshot sample")) }
                }
            }
        }
    }
    let deadline = ProcessInfo.processInfo.systemUptime + 20
    while pending.result == nil && ProcessInfo.processInfo.systemUptime < deadline {
        // The request server runs on main. Pump callbacks without recursively
        // accepting another socket request or blocking SCK's main-queue work.
        _ = RunLoop.current.run(mode: .default, before: Date(timeIntervalSinceNow: 0.01))
    }
    pending.expired = true
    guard let result = pending.result else { throw Failure(message: "snapshot capture exceeded 20 seconds") }
    return try result.get()
}
func captureSnapshotPixels(_ sample: CMSampleBuffer) throws -> (CVPixelBuffer, IOSurfaceRef) {
    guard let pixels = CMSampleBufferGetImageBuffer(sample),
          let surface = CVPixelBufferGetIOSurface(pixels)?.takeUnretainedValue() else {
        throw Failure(message: "snapshot did not deliver an IOSurface")
    }
    try captureSnapshotLayout(complete: CMSampleBufferDataIsReady(sample),
        bgra: CVPixelBufferGetPixelFormatType(pixels) == kCVPixelFormatType_32BGRA &&
              IOSurfaceGetPixelFormat(surface) == kCVPixelFormatType_32BGRA,
        width: IOSurfaceGetWidth(surface), height: IOSurfaceGetHeight(surface),
        pitch: IOSurfaceGetBytesPerRow(surface), allocation: IOSurfaceGetAllocSize(surface))
    return (pixels, surface)
}
func captureSnapshotReference(_ sample: CMSampleBuffer, path: String, stderr: FileHandle,
                              deadline: Double = .infinity) throws {
    guard ProcessInfo.processInfo.systemUptime < deadline else { throw Failure(message: "post-encode reference deadline exceeded") }
    let (pixels, surface) = try captureSnapshotPixels(sample)
    guard CVPixelBufferLockBaseAddress(pixels, .readOnly) == kCVReturnSuccess else {
        throw Failure(message: "post-encode reference lock failed")
    }
    var locked = true
    defer { if locked { CVPixelBufferUnlockBaseAddress(pixels, .readOnly) } }
    guard let base = CVPixelBufferGetBaseAddress(pixels) else { throw Failure(message: "post-encode reference has no base") }
    let width = CVPixelBufferGetWidth(pixels), height = CVPixelBufferGetHeight(pixels)
    let pitch = CVPixelBufferGetBytesPerRow(pixels)
    try captureSnapshotLayout(complete: true, bgra: true, width: width, height: height,
                              pitch: pitch, allocation: IOSurfaceGetAllocSize(surface))
    let reference = try captureLog(path)
    defer { try? reference.close() }
    for y in 0..<height {
        guard ProcessInfo.processInfo.systemUptime < deadline else { throw Failure(message: "post-encode reference deadline exceeded") }
        try captureWriteAll(reference.fileDescriptor, base.advanced(by: y * pitch), width * 4)
    }
    try reference.close()
    let unlock = CVPixelBufferUnlockBaseAddress(pixels, .readOnly)
    locked = false
    guard unlock == kCVReturnSuccess else { throw Failure(message: "post-encode reference unlock failed") }
    try stderr.write(contentsOf: Data("#461 validation reference_cpu_readback_bytes=\(width * height * 4) after_encoder_exit=1 encode_input_cpu_pixel_copies=0\n".utf8))
}
func withCaptureStrings<T>(_ strings: [String], _ body: (UnsafeMutablePointer<UnsafeMutablePointer<CChar>?>) throws -> T) throws -> T {
    var pointers = strings.map { strdup($0) }
    defer { for pointer in pointers { free(pointer) } }
    guard pointers.allSatisfy({ $0 != nil }) else { throw Failure(message: "capture argument allocation failed") }
    pointers.append(nil)
    return try pointers.withUnsafeMutableBufferPointer { try body($0.baseAddress!) }
}
// Direct spawn is needed to inherit the private registered Mach check-in right.
// The shared C helper serializes task registration across BOTH capture modes.
final class CaptureChild {
    var channel = bva_capture_channel()
    var pid: pid_t = 0
    let finished = DispatchSemaphore(value: 0), lock = NSLock()
    var code: Int32?, signaled = false
    var onExit: (() -> Void)?
    init(_ plan: CaptureEncodePlan, input: FileHandle, output: FileHandle, error: FileHandle,
         onExit: @escaping () -> Void) throws {
        self.onExit = onExit
        guard bva_capture_parent_channel(&channel) == 0 else { throw Failure(message: "private capture channel allocation failed") }
        do {
            pid = try withCaptureStrings([plan.executable] + plan.arguments) { argv in
                try withCaptureStrings(plan.environment.keys.sorted().map { "\($0)=\(plan.environment[$0]!)" }) { env in
                    plan.executable.withCString {
                        bva_capture_spawn(&channel, $0, argv, env, input.fileDescriptor, output.fileDescriptor, error.fileDescriptor)
                    }
                }
            }
            guard pid > 0 else { throw Failure(message: "capture spawn failed: \(String(cString: strerror(errno)))") }
        } catch { bva_capture_channel_close(&channel); throw error }
        let lease = Unmanaged.passRetained(self), childPID = pid
        DispatchQueue.global(qos: .utility).async {
            let child = lease.takeUnretainedValue()
            var code: Int32 = 0, signaled: Int32 = 0
            if bva_capture_wait(childPID, &code, &signaled) == 0 {
                child.lock.lock(); child.code = code; child.signaled = signaled != 0
                let callback = child.onExit; child.onExit = nil; child.lock.unlock()
                callback?(); child.finished.signal(); lease.release()
            } else {
                // Exit was not observed: keep the lease/onExit owner alive.
                // Never release a GPU source based on a failed wait operation.
                child.finished.signal()
            }
        }
    }
    deinit { bva_capture_channel_close(&channel) }
    func exitStatus() -> (code: Int32?, signaled: Bool) {
        lock.lock(); defer { lock.unlock() }; return (code, signaled)
    }
    func connect(_ deadline: Double) -> Int32 { bva_capture_parent_connect(&channel, deadline) }
    func send(_ surface: IOSurfaceRef, sequence: UInt32, deadline: Double) -> Int32 {
        bva_capture_send_surface(&channel, surface, sequence, deadline)
    }
    func wait(_ timeout: Double) -> (timedOut: Bool, reaped: Bool) {
        if exitStatus().code != nil { return (false, true) }
        let timedOut = finished.wait(timeout: .now() + timeout) == .timedOut
        if timedOut {
            _ = kill(pid, SIGSTOP); captureKillChildren(pid); _ = kill(pid, SIGKILL)
            _ = finished.wait(timeout: .now() + 2)
        }
        return (timedOut, exitStatus().code != nil)
    }
}
func releaseLiveCaptureSample(_ pointer: UnsafeMutableRawPointer?) {
    if let pointer = pointer { Unmanaged<CMSampleBuffer>.fromOpaque(pointer).release() }
}
// The SCK delegate and stream lifecycle run on main; only bounded transport I/O
// runs on the worker. The lock serializes ownership ACK/exit/cancellation with
// producer callbacks. Exactly one sample may be outstanding.
final class LiveCaptureEncode: NSObject, SCStreamOutput, SCStreamDelegate {
    let lock = NSLock()
    var ownership = bva_capture_state()
    var failure: String?
    var timedOut = false
    let input: FileHandle, acknowledgments: FileHandle
    let deadline: Double
    let worker = DispatchQueue(label: "org.bigsurf.capture.transport")
    var child: CaptureChild?
    var stream: SCStream?
    var stopped = false
    var delivered = 0, dropped = 0, idle = 0
    init(input: FileHandle, acknowledgments: FileHandle, deadline: Double) {
        self.input = input; self.acknowledgments = acknowledgments; self.deadline = deadline
        super.init(); bva_capture_init(&ownership)
    }
    func status() -> (count: UInt32, error: String?, timedOut: Bool) {
        lock.lock(); defer { lock.unlock() }
        return (ownership.acknowledged, failure, timedOut)
    }
    func fail(_ message: String, timeout: Bool = false) {
        lock.lock(); defer { lock.unlock() }
        if failure == nil { failure = message }
        timedOut = timedOut || timeout
        bva_capture_cancel(&ownership) // Hold an outstanding sample until ACK/exit.
    }
    func consumerExited() {
        lock.lock(); defer { lock.unlock() }
        bva_capture_consumer_exit(&ownership)
    }
    func active() -> Bool {
        lock.lock(); defer { lock.unlock() }
        return ownership.cancelled == 0 && ownership.exited == 0 && ownership.acknowledged < 300
    }
    func awaitReady() {
        worker.async {
            guard let child = self.child, child.connect(self.deadline) == 0 else {
                self.fail("private receiver check-in failed: \(String(cString: strerror(errno)))"); return
            }
            var ready = bva_capture_record()
            if bva_capture_read(self.acknowledgments.fileDescriptor, &ready, self.deadline) != 0 {
                let code = errno
                self.fail("receiver READY failed: \(String(cString: strerror(code)))", timeout: code == ETIMEDOUT)
            } else if bva_capture_is_ready(ready) == 0 { self.fail("invalid receiver READY") }
            else { DispatchQueue.main.async { if self.active() { self.startCapture() } } }
        }
    }
    func startCapture() {
        SCShareableContent.getExcludingDesktopWindows(false, onScreenWindowsOnly: true) { content, error in
            DispatchQueue.main.async {
                guard self.active() else { return }
                guard let display = content?.displays.first, error == nil else {
                    self.fail("ScreenCaptureKit enumeration: \(error.map { String(describing: $0) } ?? "display 0 missing")"); return
                }
                let filter = SCContentFilter(display: display, excludingWindows: [])
                let config = SCStreamConfiguration()
                config.width = 1920; config.height = 1080
                config.pixelFormat = kCVPixelFormatType_32BGRA
                config.colorSpaceName = CGColorSpace.sRGB
                config.minimumFrameInterval = CMTime(value: 1, timescale: 60)
                config.queueDepth = 3; config.showsCursor = false
                let stream = SCStream(filter: filter, configuration: config, delegate: self)
                self.stream = stream
                do { try stream.addStreamOutput(self, type: .screen, sampleHandlerQueue: .main) }
                catch { self.fail("ScreenCaptureKit output: \(error)"); return }
                stream.startCapture { error in
                    if let error = error { self.fail("ScreenCaptureKit start: \(error)") }
                }
            }
        }
    }
    func stopCapture() {
        lock.lock(); bva_capture_cancel(&ownership); lock.unlock()
        guard let stream = stream else { stopped = true; return }
        stream.stopCapture { error in
            DispatchQueue.main.async {
                if let error = error { self.fail("ScreenCaptureKit stop: \(error)") }
                self.stopped = true
            }
        }
    }
    func stream(_ stream: SCStream, didStopWithError error: Error) {
        fail("ScreenCaptureKit stream: \(error)")
    }
    func stream(_ stream: SCStream, didOutputSampleBuffer sample: CMSampleBuffer, of type: SCStreamOutputType) {
        guard type == .screen, active() else { return }
        delivered += 1
        let attachments = CMSampleBufferGetSampleAttachmentsArray(sample, createIfNecessary: false) as? [[SCStreamFrameInfo: Any]]
        let status = (attachments?.first?[.status] as? NSNumber)?.intValue
        guard status == SCFrameStatus.complete.rawValue, CMSampleBufferDataIsReady(sample) else {
            if status == SCFrameStatus.idle.rawValue { idle += 1 } else { dropped += 1 }
            return
        }
        lock.lock()
        if ownership.pending != 0 { lock.unlock(); dropped += 1; return }
        guard ownership.cancelled == 0, ownership.exited == 0 else { lock.unlock(); return }
        guard let pixels = CMSampleBufferGetImageBuffer(sample),
              let surface = CVPixelBufferGetIOSurface(pixels)?.takeUnretainedValue(),
              CVPixelBufferGetPixelFormatType(pixels) == kCVPixelFormatType_32BGRA,
              CVPixelBufferGetWidth(pixels) == 1920, CVPixelBufferGetHeight(pixels) == 1080 else {
            lock.unlock(); fail("live capture did not deliver 1920x1080 BGRA IOSurface"); return
        }
        let pts = CMSampleBufferGetPresentationTimeStamp(sample)
        guard pts.isNumeric else { lock.unlock(); fail("live capture timestamp is not numeric"); return }
        let record = bva_capture_make(UInt16(BVA_CAPTURE_FRAME), ownership.acknowledged + 1,
                                      IOSurfaceGetID(surface), pts.value, pts.timescale)
        let token = Unmanaged.passRetained(sample).toOpaque()
        if bva_capture_offer(&ownership, record, token, releaseLiveCaptureSample) != 0 {
            Unmanaged<CMSampleBuffer>.fromOpaque(token).release()
            lock.unlock(); fail("invalid/out-of-order live surface or timestamp"); return
        }
        lock.unlock()
        worker.async {
            var frame = record, ack = bva_capture_record()
            if self.child?.send(surface, sequence: record.sequence, deadline: self.deadline) != 0 ||
               bva_capture_write(self.input.fileDescriptor, &frame, self.deadline) != 0 ||
               bva_capture_read(self.acknowledgments.fileDescriptor, &ack, self.deadline) != 0 {
                let code = errno
                self.fail("frame/ACK transport: \(String(cString: strerror(code)))", timeout: code == ETIMEDOUT)
                return
            }
            self.lock.lock()
            let result = bva_capture_acknowledge(&self.ownership, ack)
            self.lock.unlock()
            if result != 0 { self.fail("invalid/out-of-order receiver ACK") }
        }
    }
}
func runLiveCaptureEncode(_ plan: CaptureEncodePlan, stdout: FileHandle, stderr: FileHandle,
                          started: Double) throws -> [String: Any] {
    let frames = Pipe(), acknowledgments = Pipe()
    guard bva_capture_nonblocking(frames.fileHandleForWriting.fileDescriptor) == 0,
          bva_capture_nonblocking(acknowledgments.fileHandleForReading.fileDescriptor) == 0 else {
        throw Failure(message: "cannot configure bounded capture pipes")
    }
    let live = LiveCaptureEncode(input: frames.fileHandleForWriting,
        acknowledgments: acknowledgments.fileHandleForReading, deadline: bva_capture_now() + 20)
    // Explicit stdio mapping only. ACK stdout never reaches an evidence log;
    // receiver redirects diagnostic stdout to stderr before loading the encoder.
    let child: CaptureChild
    do {
        child = try CaptureChild(plan, input: frames.fileHandleForReading,
            output: acknowledgments.fileHandleForWriting, error: stderr, onExit: { live.consumerExited() })
        live.child = child
    } catch {
        live.consumerExited()
        throw Refusal(message: "capture receiver launch failed: \(error)", extra: ["output": plan.output,
            "stdout": plan.stdout, "stderr": plan.stderr, "timed_out": false])
    }
    try? frames.fileHandleForReading.close()
    try? acknowledgments.fileHandleForWriting.close()
    live.awaitReady()
    while live.status().count < 300 && live.status().error == nil && bva_capture_now() < live.deadline {
        _ = RunLoop.current.run(mode: .default, before: Date(timeIntervalSinceNow: 0.01))
    }
    if live.status().count < 300 && live.status().error == nil { live.fail("live capture exceeded 20s", timeout: true) }
    // Stop the receiver promptly on cancellation. Normal completion still waits
    // for its flush/exit within the original parent budget.
    let wait = live.status().error == nil ? max(0, plan.timeout - (ProcessInfo.processInfo.systemUptime - started)) : 0
    let (parentTimeout, reaped) = child.wait(wait)
    if parentTimeout && live.status().error == nil { live.fail("receiver parent deadline exceeded", timeout: true) }
    live.stopCapture()
    let stopDeadline = min(started + plan.timeout + 2, ProcessInfo.processInfo.systemUptime + 2)
    while !live.stopped && ProcessInfo.processInfo.systemUptime < stopDeadline {
        _ = RunLoop.current.run(mode: .default, before: Date(timeIntervalSinceNow: 0.01))
    }
    if !live.stopped { live.fail("ScreenCaptureKit stop did not complete within 2 seconds") }
    let status = live.status()
    let summary = "#781 capture delivered=\(live.delivered) accepted=\(status.count) dropped=\(live.dropped) idle=\(live.idle) outstanding_limit=1 cpu_pixel_copies=0 capture_in_process=1\n"
    try stdout.write(contentsOf: Data(summary.utf8))
    let exit = child.exitStatus()
    var result: [String: Any] = ["ok": reaped && exit.code == 0 && !exit.signaled && status.error == nil && status.count == 300,
        "output": plan.output, "stdout": plan.stdout, "stderr": plan.stderr,
        "timed_out": status.timedOut, "timeout_seconds": plan.timeout, "reaped": reaped,
        "accepted": status.count, "delivered": live.delivered, "dropped": live.dropped, "idle": live.idle,
        "outstanding_limit": 1, "capture_in_process": true]
    if let code = exit.code {
        result["exit_code"] = code
        result["termination_reason"] = exit.signaled ? "signal" : "exit"
    } else { result["exit_code"] = NSNull() }
    if let error = status.error { result["error"] = error }
    else if !reaped { result["error"] = "capture receiver exit not observed" }
    else if exit.code != 0 { result["error"] = "capture receiver exited \(exit.code!)" }
    return result
}
func runCaptureEncode(_ plan: CaptureEncodePlan) throws -> [String: Any] {
    // Never request, reset, bypass or switch launchers on denial. All SCK calls
    // for both capture actions run inside this already-granted GUI process.
    guard CGPreflightScreenCaptureAccess() else { throw Failure(message: "Screen Recording not granted") }
    try validateCaptureFiles(plan)
    let started = ProcessInfo.processInfo.systemUptime
    let stdout = try captureLog(plan.stdout)
    defer { stdout.closeFile() }
    let stderr = try captureLog(plan.stderr)
    defer { stderr.closeFile() }
    if plan.reference == nil { return try runLiveCaptureEncode(plan, stdout: stdout, stderr: stderr, started: started) }
    var snapshot: CMSampleBuffer?
    var snapshotSurface: IOSurfaceRef?
    var input = FileHandle.nullDevice
    var environment = plan.environment
    if plan.reference != nil {
        do {
            guard #available(macOS 14.0, *) else { throw Failure(message: "in-process snapshot requires macOS 14 or later") }
            let sample = try captureHEVCSnapshot()
            let (_, surface) = try captureSnapshotPixels(sample)
            environment = try captureSnapshotEnvironment(plan.environment, surfaceID: IOSurfaceGetID(surface))
            input = try captureReadyPipe()
            snapshot = sample; snapshotSurface = surface
            try stderr.write(contentsOf: Data("#461 capture snapshots=1 fourcc=BGRA width=1920 height=1088 pitch=\(IOSurfaceGetBytesPerRow(surface)) allocation=\(IOSurfaceGetAllocSize(surface)) plane0-offset=0 cpu_pixel_copies=0 capture_in_process=1\n".utf8))
        } catch {
            input.closeFile()
            try? stderr.write(contentsOf: Data("#461 capture: \(error)\n".utf8))
            throw Refusal(message: "in-process snapshot failed: \(error)", extra: ["output": plan.output,
                "stdout": plan.stdout, "stderr": plan.stderr, "timed_out": ProcessInfo.processInfo.systemUptime - started >= 20])
        }
    }
    defer { if snapshot != nil { input.closeFile() } }
    guard let sample = snapshot, let surface = snapshotSurface else { throw Failure(message: "snapshot missing") }
    let childPlan = CaptureEncodePlan(executable: plan.executable, arguments: plan.arguments, environment: environment,
        output: plan.output, reference: plan.reference, timeout: plan.timeout)
    // A retained ownership token survives cleanup without observed exit. The
    // same authenticated private Mach handshake is used by both capture modes.
    let lease = Unmanaged.passRetained(sample)
    let child: CaptureChild
    do { child = try CaptureChild(childPlan, input: input, output: stdout, error: stderr, onExit: { lease.release() }) }
    catch {
        lease.release()
        throw Refusal(message: "capture launch failed: \(error)", extra: ["stdout": plan.stdout, "stderr": plan.stderr,
            "output": plan.output, "timed_out": false])
    }
    var transportError: String?
    let handshakeDeadline = bva_capture_now() + max(0, min(20, 120 - (ProcessInfo.processInfo.systemUptime - started)))
    if child.connect(handshakeDeadline) != 0 || child.send(surface, sequence: 1, deadline: handshakeDeadline) != 0 {
        transportError = "snapshot private Mach transport failed: \(String(cString: strerror(errno)))"
    }
    // Preserve the old helper's 120s total snapshot/encode watchdog as well as
    // the 130s parent bound. Transport refusal triggers immediate bounded kill.
    let timeout = transportError == nil ? max(0, min(120, plan.timeout) - (ProcessInfo.processInfo.systemUptime - started)) : 0
    let (deadlineExpired, reaped) = child.wait(timeout)
    let timedOut = transportError == nil && deadlineExpired
    let exit = child.exitStatus()
    var result: [String: Any] = ["ok": reaped && !timedOut && transportError == nil && exit.code == 0 && !exit.signaled,
        "output": plan.output, "stdout": plan.stdout, "stderr": plan.stderr,
        "timed_out": timedOut, "timeout_seconds": plan.timeout, "reaped": reaped]
    if let code = exit.code {
        result["exit_code"] = code
        result["termination_reason"] = exit.signaled ? "signal" : "exit"
    } else { result["exit_code"] = NSNull() }
    if let reference = plan.reference { result["reference"] = reference }
    if let error = transportError { result["error"] = error }
    else if timedOut { result["error"] = reaped ? "capture deadline exceeded; child tree killed" : "capture deadline exceeded; SIGKILL sent, exit not observed within 2 seconds" }
    else if !reaped { result["error"] = "capture encoder exit not observed" }
    else if exit.code != 0 { result["error"] = "capture exited \(exit.code!)" }
    else if let sample = snapshot, let reference = plan.reference {
        do { try captureSnapshotReference(sample, path: reference, stderr: stderr, deadline: started + plan.timeout) }
        catch {
            result["ok"] = false
            result["timed_out"] = ProcessInfo.processInfo.systemUptime >= started + plan.timeout
            result["error"] = "post-encode reference failed: \(error)"
        }
    }
    return result
}

// The one running application SPEC names (bundle id, localized name or pid); refuses none or several.
func runningApp(_ spec: String) throws -> NSRunningApplication {
    pumpRunLoop()
    let apps: [NSRunningApplication]
    if isPid(spec) {
        apps = pid_t(spec).flatMap { NSRunningApplication(processIdentifier: $0) }.map { [$0] } ?? []
    } else {
        apps = NSWorkspace.shared.runningApplications.filter {
            appMatches(spec, AppInfo(pid: $0.processIdentifier, bundleID: $0.bundleIdentifier, name: $0.localizedName))
        }
    }
    let live = apps.filter { !$0.isTerminated && kill($0.processIdentifier, 0) == 0 }
    guard !live.isEmpty else { throw Refusal(message: "\(spec) is not running", extra: ["running": false]) }
    guard live.count == 1 else {
        throw Refusal(message: "\(spec) names \(live.count) running applications; give a pid",
                      extra: ["pids": live.map { $0.processIdentifier }])
    }
    guard live[0].processIdentifier != getpid() else { throw Refusal(message: "\(spec) is this helper") }
    return live[0]
}
func info(_ app: NSRunningApplication) -> AppInfo {
    AppInfo(pid: app.processIdentifier, bundleID: app.bundleIdentifier, name: app.localizedName)
}
func axWindows(_ app: AXUIElement) -> [AXUIElement] {
    var v: CFTypeRef?
    guard AXUIElementCopyAttributeValue(app, kAXWindowsAttribute as CFString, &v) == .success else { return [] }
    return v as? [AXUIElement] ?? []
}

// The GUI server owns the references across cleanup and workload requests. Only the windows it
// moves from unminimized to minimized need restoring. AX references distinguish identically titled drafts.
struct ParkedWindow { let element: AXUIElement; let pid: pid_t; let title: String; let id: CGWindowID? }
var parkedWindows: [ParkedWindow] = []

func minimizedRead(_ window: AXUIElement) -> (status: AXError, value: Bool?) {
    var value: CFTypeRef?
    let status = AXUIElementCopyAttributeValue(window, kAXMinimizedAttribute as CFString, &value)
    return (status, status == .success ? value as? Bool : nil)
}

func restoreParkedWindows() -> Int {
    parkedWindows = parkedWindows.filter { window in
        let rc = AXUIElementSetAttributeValue(window.element, kAXMinimizedAttribute as CFString, kCFBooleanFalse)
        return rc != .success && rc != .invalidUIElement
    }
    return parkedWindows.count
}

func parkedWindowsAreMinimized() -> Bool {
    parkedWindows.allSatisfy { minimizedRead($0.element).value == true }
}

// Setting AXMinimized queues the window-state change. The first read can still see the old value.
func waitForMinimized(_ isMinimized: () -> Bool, clock: () -> UInt64 = { DispatchTime.now().uptimeNanoseconds },
                      pause: () -> Void = { usleep(50_000) }) -> Bool {
    let deadline = clock() + 2_000_000_000
    while !isMinimized() {
        if clock() >= deadline { return false }
        pause()
    }
    return true
}

func handle(_ request: [String]) throws -> [String: Any] {
    let (target, args) = try splitTarget(request)
    guard let command = args.first else { throw Failure(message: "no command") }
    if target != nil && !keyboardCommands.contains(command) && !pointerCommands.contains(command) {
        throw Failure(message: "--app and --any apply to key, type, move, click, drag, drag-paced and scroll")
    }
    // Refuse an untargeted key or type before anything else, whatever the grants.
    if target == nil, let refusal = inputRefusal(command: command, target: nil, frontmost: nil) {
        throw Refusal(message: refusal)
    }
    switch command {
    case "quit":
        // NSRunningApplication.terminate (the application's own Quit, which may ask to save), never forceTerminate.
        // WAIT_S (default 5, at most 120) bounds the wait for the process to exit. An application still running then
        // is left running: the reply names a sheet or dialog it shows (read through Accessibility) and its windows.
        guard args.count == 2 || args.count == 3, let wait = args.count == 3 ? Double(args[2]) : 5, wait > 0, wait <= 120
        else { throw Failure(message: "quit APP [WAIT_S] (bundle id, name or pid; WAIT_S 0-120, default 5)") }
        let app = try runningApp(args[1]), pid = app.processIdentifier
        var reply = appDict(info(app)); reply["running"] = true
        let requested = app.terminate()
        reply["requested"] = requested
        let start = mach_absolute_time()
        var exited = false
        for _ in 0..<Int(wait * 10) where !exited { usleep(100_000); exited = kill(pid, 0) != 0 && errno == ESRCH }
        var tb = mach_timebase_info_data_t(); mach_timebase_info(&tb)
        reply["exited"] = exited
        reply["waited_ms"] = (mach_absolute_time() - start) * UInt64(tb.numer) / UInt64(tb.denom) / 1_000_000
        if !exited {
            reply["ok"] = false
            var dialog: String? = nil, titles: [String] = []
            if AXIsProcessTrusted() {
                for w in axWindows(AXUIElementCreateApplication(pid)) {
                    let title = axString(w, kAXTitleAttribute) ?? ""
                    titles.append(title)
                    var children: CFTypeRef?
                    let sheet = AXUIElementCopyAttributeValue(w, kAXChildrenAttribute as CFString, &children) == .success &&
                        ((children as? [AXUIElement]) ?? []).contains { axString($0, kAXRoleAttribute) == kAXSheetRole }
                    let sub = axString(w, kAXSubroleAttribute) ?? ""
                    if dialog == nil && (sheet || sub == kAXDialogSubrole || sub == kAXSystemDialogSubrole) {
                        dialog = sheet ? "a sheet on \"\(title)\"" : "dialog \"\(title)\""
                    }
                }
            }
            reply["dialog"] = dialog ?? ""
            reply["window_titles"] = titles
            let shown = dialog.map { " and shows \($0)" } ?? ""
            reply["error"] = requested ? "\(describe(info(app))) still running after \(wait) s\(shown); left running"
                                       : "\(describe(info(app))) did not accept the terminate request; left running"
        }
        return reply
    case "apps":
        // The session's running applications with their activation policy (regular: Dock and menu bar; accessory:
        // menu-bar extras and agents that may own windows; prohibited: background only). This helper is marked self.
        pumpRunLoop()
        return ["apps": NSWorkspace.shared.runningApplications.filter { !$0.isTerminated }.map { a -> [String: Any] in
            var d = appDict(info(a))
            d["policy"] = a.activationPolicy == .regular ? "regular" : a.activationPolicy == .accessory ? "accessory" : "prohibited"
            d["hidden"] = a.isHidden
            d["self"] = a.processIdentifier == getpid()
            return d
        }]
    case "status":
        var tb = mach_timebase_info_data_t(); mach_timebase_info(&tb)
        let display = CGMainDisplayID(), b = CGDisplayBounds(display)
        // CGDisplayPixelsWide/High give the mode's point size under HiDPI; the mode's pixel size is the backing store.
        let mode = CGDisplayCopyDisplayMode(display)
        let pixels = mode.map { [$0.pixelWidth, $0.pixelHeight] } ?? [CGDisplayPixelsWide(display), CGDisplayPixelsHigh(display)]
        return ["pid": getpid(), "accessibility": AXIsProcessTrusted(), "screen_recording": CGPreflightScreenCaptureAccess(),
                "points": [b.width, b.height], "pixels": pixels,
                "numer": tb.numer, "denom": tb.denom, "locked": sessionLocked(),
                "frontmost": frontmostApp()?.name ?? "", "input_target": true, "paced_drag": true]
    case "capture-encode":
        return try runCaptureEncode(captureEncodePlan(args))
    case "screenshot":
        guard args.count >= 2 else { throw Failure(message: "screenshot PATH") }
        guard CGPreflightScreenCaptureAccess() else { throw Failure(message: "Screen Recording not granted") }
        return try runTool("/usr/sbin/screencapture", ["-x", "-t", "png", args[1]])
    case "windows":
        // `windows` is the current space's on-screen list, the one the workload's scene marker reads; `windows all`
        // adds every other window WindowServer holds (other spaces, minimized, hidden or ordered out) with onscreen false.
        guard args.count == 1 || (args.count == 2 && args[1] == "all") else { throw Failure(message: "windows [all]") }
        let options: CGWindowListOption = args.count == 2 ? [.excludeDesktopElements] : [.optionOnScreenOnly, .excludeDesktopElements]
        let list = CGWindowListCopyWindowInfo(options, kCGNullWindowID) as? [[String: Any]] ?? []
        return ["windows": list.map(windowEntry)]
    case "open":
        return try runTool("/usr/bin/open", Array(args.dropFirst()))
    default: break
    }
    // Everything below posts events or reads other processes' UI.
    guard AXIsProcessTrusted() else { throw Failure(message: "Accessibility not granted") }
    switch command {
    case "park-windows":
        guard args.count == 2 else { throw Failure(message: "park-windows APP") }
        guard !sessionLocked() else { throw Failure(message: "session locked") }
        let app = try runningApp(args[1])
        let element = AXUIElementCreateApplication(app.processIdentifier)
        _ = AXUIElementSetMessagingTimeout(element, 1)
        var value: CFTypeRef?
        guard AXUIElementCopyAttributeValue(element, kAXWindowsAttribute as CFString, &value) == .success,
              let windows = value as? [AXUIElement] else { throw Failure(message: "cannot read windows for \(args[1])") }
        let previous = parkedWindows.count
        let cg = CGWindowListCopyWindowInfo([.excludeDesktopElements], kCGNullWindowID) as? [[String: Any]] ?? []
        for window in windows where axString(window, kAXSubroleAttribute) == kAXStandardWindowSubrole {
            guard let isMinimized = minimizedRead(window).value else { throw Failure(message: "cannot read window state for \(args[1])") }
            if isMinimized { continue }
            guard AXUIElementSetAttributeValue(window, kAXMinimizedAttribute as CFString, kCFBooleanTrue) == .success else {
                throw Failure(message: "cannot minimize a window for \(args[1])")
            }
            let title = axString(window, kAXTitleAttribute) ?? ""
            let id = runWindowID(cg, pid: app.processIdentifier, title: title)
            parkedWindows.append(ParkedWindow(element: window, pid: app.processIdentifier, title: title, id: id))
        }
        guard waitForMinimized(parkedWindowsAreMinimized) else {
            throw Failure(message: "a window did not minimize within 2 seconds for \(args[1])")
        }
        return ["parked": parkedWindows.count - previous]
    case "restore-windows":
        guard args.count == 1 else { throw Failure(message: "restore-windows") }
        let count = parkedWindows.count
        let remaining = restoreParkedWindows()
        return ["ok": remaining == 0, "restored": count - remaining, "remaining": remaining]
    case "close-window":
        // Presses the AXCloseButton of the application's main (else focused, else first) window; no keys.
        guard args.count == 2 else { throw Failure(message: "close-window APP (bundle id, name or pid)") }
        let app = try runningApp(args[1])
        let element = AXUIElementCreateApplication(app.processIdentifier)
        var reply = appDict(info(app)); reply["running"] = true
        guard let window = axElement(element, kAXMainWindowAttribute) ?? axElement(element, kAXFocusedWindowAttribute)
                ?? axWindows(element).first else { throw Refusal(message: "\(describe(info(app))) has no window", extra: reply) }
        let title = axString(window, kAXTitleAttribute) ?? ""
        reply["window"] = title
        var edited: CFTypeRef?
        if AXUIElementCopyAttributeValue(window, kAXEditedAttribute as CFString, &edited) == .success, edited as? Bool == true {
            throw Refusal(message: "window \"\(title)\" of \(describe(info(app))) has unsaved changes; not closed", extra: reply)
        }
        guard let button = axElement(window, kAXCloseButtonAttribute),
              AXUIElementPerformAction(button, kAXPressAction as CFString) == .success else {
            throw Refusal(message: "window \"\(title)\" of \(describe(info(app))) has no close button that takes a press", extra: reply)
        }
        var gone = false
        for _ in 0..<30 where !gone { usleep(100_000); gone = !axWindows(element).contains { CFEqual($0, window) } }
        reply["closed"] = title; reply["gone"] = gone
        if !gone { reply["ok"] = false; reply["error"] = "window \"\(title)\" still open 3 s after its close button (a sheet may be up)" }
        return reply
    case "move":
        let p = CGPoint(x: try number(args, 1, "x"), y: try number(args, 2, "y"))
        try checkTarget(command, target)
        mouse(.mouseMoved, p)
        return ["sent": true]
    case "click":
        let p = CGPoint(x: try number(args, 1, "x"), y: try number(args, 2, "y"))
        let right = args.contains("right"), count: Int64 = args.contains("double") ? 2 : 1
        try checkTarget(command, target)
        mouse(.mouseMoved, p); usleep(30_000)
        for n in 1...count {
            mouse(right ? .rightMouseDown : .leftMouseDown, p, right ? .right : .left, clicks: n); usleep(30_000)
            mouse(right ? .rightMouseUp : .leftMouseUp, p, right ? .right : .left, clicks: n); usleep(60_000)
        }
        return ["sent": true]
    case "drag-paced":
        guard args.count == 7, let steps = Int(args[5]), let interval = Int(args[6]) else {
            throw Failure(message: "drag-paced X1 Y1 X2 Y2 STEPS INTERVAL_MS")
        }
        let start = CGPoint(x: try number(args, 1, "x1"), y: try number(args, 2, "y1"))
        let end = CGPoint(x: try number(args, 3, "x2"), y: try number(args, 4, "y2"))
        try checkTarget(command, target)
        return try pacedDrag(from: start, to: end, steps: steps, intervalMs: interval) { $0.post(tap: .cghidEventTap) }
    case "drag":
        let a = CGPoint(x: try number(args, 1, "x1"), y: try number(args, 2, "y1"))
        let b = CGPoint(x: try number(args, 3, "x2"), y: try number(args, 4, "y2"))
        let steps = max(1, Int(args.count > 5 ? try number(args, 5, "steps") : 30))
        let stepMs = args.count > 6 ? try number(args, 6, "step ms") : 10
        var input: [UInt64] = []
        try checkTarget(command, target)
        mouse(.mouseMoved, a); usleep(30_000); mouse(.leftMouseDown, a); usleep(30_000)
        for i in 1...steps {
            let t = CGFloat(i) / CGFloat(steps)
            input.append(mach_absolute_time())
            mouse(.leftMouseDragged, CGPoint(x: a.x + (b.x - a.x) * t, y: a.y + (b.y - a.y) * t))
            usleep(useconds_t(stepMs * 1000))
        }
        mouse(.leftMouseUp, b)
        return ["input_ticks": input, "sent": true]
    case "scroll":
        let dy = Int32(try number(args, 1, "dy")), dx = Int32(args.count > 2 ? try number(args, 2, "dx") : 0)
        try checkTarget(command, target)
        CGEvent(scrollWheelEvent2Source: nil, units: .pixel, wheelCount: 2, wheel1: dy, wheel2: dx, wheel3: 0)?.post(tap: .cghidEventTap)
        return ["sent": true]
    case "key":
        try key(CGKeyCode(try number(args, 1, "key code")), try flags(args.count > 2 ? args[2] : ""), to: target)
        return ["sent": true]
    case "workload":
        guard args.count >= 2 else { throw Failure(message: "workload OWNER") }
        return try workload(owner: args[1])
    case "workload-window-preflight":
        guard args.count == 2 else { throw Failure(message: "workload-window-preflight OWNER") }
        return try workloadWindowPreflight(owner: args[1])
    case "type":
        guard args.count >= 2 else { throw Failure(message: "type TEXT") }
        // Checked before every character: a focus change mid-text stops the rest.
        let units = Array(args[1].utf16)
        for (n, unit) in units.enumerated() {
            do { try checkTarget(command, target) } catch var r as Refusal where n > 0 {
                r.extra["sent"] = "partial"; r.extra["characters_sent"] = n
                throw Refusal(message: r.message + " after \(n) of \(units.count) characters", extra: r.extra)
            }
            for down in [true, false] {
                let e = CGEvent(keyboardEventSource: nil, virtualKey: 0, keyDown: down)
                var u = unit
                e?.keyboardSetUnicodeString(stringLength: 1, unicodeString: &u)
                e?.post(tap: .cghidEventTap); usleep(8_000)
            }
        }
        return ["sent": true, "characters": units.count]
    case "ax":
        // ax [PID|front] [DEPTH]
        var pid = NSWorkspace.shared.frontmostApplication?.processIdentifier ?? 0
        if args.count > 1, args[1] != "front" { pid = pid_t(try number(args, 1, "pid")) }
        let depth = Int(args.count > 2 ? try number(args, 2, "depth") : 6)
        var nodes: [[String: Any]] = []
        axNodes(AXUIElementCreateApplication(pid), depth: depth, level: 0, into: &nodes)
        return ["pid": pid, "nodes": nodes, "truncated": nodes.count >= 600]
    default:
        throw Failure(message: "unknown command \(command)")
    }
}

// Offscreen system windows in `CGWindowListCopyWindowInfo` (`windows all`, `quit-user-apps`) can carry
// `CGRectNull` (`+inf, +inf, 0, 0`) or `CGRectInfinite` (`-inf, -inf, +inf, +inf`) in `kCGWindowBounds`.
// `JSONSerialization.data(withJSONObject:)` raises an uncaught Objective-C `NSInvalidArgumentException`
// on `NaN` or `±Inf`, so window entries and outbound replies replace non-finite floats with `0` and guard
// `JSONSerialization.isValidJSONObject` before encoding.
func finiteJSONDouble(_ value: Any?, missing: Double = 0, nonFinite: Double = 0) -> Double {
    guard let value else { return missing }
    if CFGetTypeID(value as CFTypeRef) == CFBooleanGetTypeID() { return nonFinite }
    if let d = value as? Double { return d.isFinite ? d : nonFinite }
    if let cg = value as? CGFloat { return cg.isFinite ? Double(cg) : nonFinite }
    if let f = value as? Float { return f.isFinite ? Double(f) : nonFinite }
    if let n = value as? NSNumber {
        let d = n.doubleValue
        return d.isFinite ? d : nonFinite
    }
    return nonFinite
}

func windowEntry(_ w: [String: Any]) -> [String: Any] {
    let b = w[kCGWindowBounds as String] as? [String: Any] ?? [:]
    let cgRect = (w[kCGWindowBounds as String] as? NSDictionary).flatMap(CGRect.init(dictionaryRepresentation:))
    let rawX = finiteJSONDouble(b["X"], missing: 0, nonFinite: .nan)
    let rawY = finiteJSONDouble(b["Y"], missing: 0, nonFinite: .nan)
    let rawW = finiteJSONDouble(b["Width"], missing: 0, nonFinite: .nan)
    let rawH = finiteJSONDouble(b["Height"], missing: 0, nonFinite: .nan)
    let isSentinelRect = (cgRect?.isNull == true) || (cgRect?.isInfinite == true)
    let validFinite = !isSentinelRect
        && rawX.isFinite && rawY.isFinite && rawW.isFinite && rawH.isFinite
        && abs(rawX) < 1e9 && abs(rawY) < 1e9 && abs(rawW) < 1e9 && abs(rawH) < 1e9
    let frame: [Double] = validFinite ? [rawX, rawY, rawW, rawH] : [0, 0, 0, 0]
    return [
        "id": (w[kCGWindowNumber as String] as? NSNumber)?.intValue ?? 0,
        "pid": (w[kCGWindowOwnerPID as String] as? NSNumber)?.intValue ?? 0,
        "owner": w[kCGWindowOwnerName as String] as? String ?? "",
        "name": w[kCGWindowName as String] as? String ?? "",
        "layer": (w[kCGWindowLayer as String] as? NSNumber)?.intValue ?? 0,
        "alpha": finiteJSONDouble(w[kCGWindowAlpha as String], missing: 1, nonFinite: 0),
        "onscreen": (w[kCGWindowIsOnscreen as String] as? Bool) ?? false,
        "frame": frame,
    ]
}

func sanitizeJSON(_ value: Any) -> Any {
    if let dict = value as? [String: Any] {
        return dict.mapValues(sanitizeJSON)
    }
    if let arr = value as? [Any] {
        return arr.map(sanitizeJSON)
    }
    if value is NSNull { return value }
    if let s = value as? String { return s }
    // Check `CFBoolean` before `Double`/`NSNumber` bridging so JSON booleans stay `true`/`false`.
    if CFGetTypeID(value as CFTypeRef) == CFBooleanGetTypeID(), let b = value as? Bool {
        return b
    }
    if let i = value as? Int { return i }
    if let i64 = value as? Int64 { return i64 }
    if let u64 = value as? UInt64 { return u64 }
    if let i32 = value as? Int32 { return Int(i32) }
    if let u32 = value as? UInt32 { return UInt(u32) }
    if let d = value as? Double { return d.isFinite ? d : 0.0 }
    if let cg = value as? CGFloat { return cg.isFinite ? Double(cg) : 0.0 }
    if let f = value as? Float { return f.isFinite ? Double(f) : 0.0 }
    if let n = value as? NSNumber {
        if CFNumberIsFloatType(n) {
            let d = n.doubleValue
            return d.isFinite ? d : 0.0
        }
        return n
    }
    return "\(value)"
}

func encodeReplyJSON(_ raw: [String: Any]) -> Data {
    let clean = sanitizeJSON(raw)
    guard JSONSerialization.isValidJSONObject(clean),
          var data = try? JSONSerialization.data(withJSONObject: clean, options: [.sortedKeys]) else {
        return Data("{\"ok\":false,\"error\":\"invalid JSON reply\"}\n".utf8)
    }
    data.append(0x0a)
    return data
}

func reply(_ args: [String]) -> Data {
    var result: [String: Any]
    let before = mach_absolute_time()
    do { result = try handle(args); if result["ok"] == nil { result["ok"] = true } }
    catch let f as Failure { result = ["ok": false, "error": f.message] }
    catch let r as Refusal { result = r.extra; result["ok"] = false; result["error"] = r.message; if result["sent"] == nil { result["sent"] = false } }
    catch { result = ["ok": false, "error": "\(error)"] }
    result["tick_before"] = before; result["tick_after"] = mach_absolute_time()
    return encodeReplyJSON(result)
}

// MARK: entry
// tools/tests/test_surface_gui.py compiles everything above this line next to its own main.swift.

signal(SIGPIPE, SIG_IGN)
let arguments = Array(CommandLine.arguments.dropFirst())
if arguments.first == "serve" {
    if !arguments.contains("--no-prompt") {
        _ = AXIsProcessTrustedWithOptions([kAXTrustedCheckOptionPrompt.takeUnretainedValue() as String: true] as CFDictionary)
        _ = CGRequestScreenCaptureAccess()
    }
    unlink(socketPath)
    let server = socket(AF_UNIX, SOCK_STREAM, 0)
    guard server >= 0, withAddress({ bind(server, $0, $1) }) == 0, chmod(socketPath, 0o600) == 0, listen(server, 4) == 0 else {
        perror("bigsurf-gui: socket"); exit(1)
    }
    while true {
        let client = accept(server, nil, nil)
        if client < 0 { continue }
        let request = readLine(client, toEOF: false)
        let args = (try? JSONSerialization.jsonObject(with: request)) as? [String] ?? []
        writeAll(client, reply(args))
        close(client)
    }
} else {
    guard !arguments.isEmpty else {
        fputs("usage: BigSurfGUI serve | status | screenshot PATH | windows | ax [PID|front] [DEPTH] | open ARGS... | move X Y | click X Y [right] [double] | drag X1 Y1 X2 Y2 [STEPS] [STEP_MS] | drag-paced X1 Y1 X2 Y2 STEPS INTERVAL_MS | scroll DY [DX] | key CODE [cmd+ctrl+alt+shift+fn] | type TEXT | quit APP | close-window APP | workload OWNER\n" +
              "  capture-encode hevc | capture-encode ffmpeg 40|80 /Users/Shared/bigsurf-r18-781/[SUBDIR/]output40.h264|output80.h264 (fresh files only)\n" +
              "  key and type need --app NAME|BUNDLE_ID|PID (must be frontmost) or --any; move, click, drag, scroll take --app\n", stderr)
        exit(2)
    }
    let fd = socket(AF_UNIX, SOCK_STREAM, 0)
    guard fd >= 0, withAddress({ connect(fd, $0, $1) }) == 0 else {
        fputs("bigsurf-gui: no server at \(socketPath) (is the LaunchAgent running in the GUI session?)\n", stderr); exit(1)
    }
    var request = try! JSONSerialization.data(withJSONObject: arguments); request.append(0x0a)
    writeAll(fd, request)
    let answer = readLine(fd, toEOF: true)
    FileHandle.standardOutput.write(answer)
    let ok = ((try? JSONSerialization.jsonObject(with: answer)) as? [String: Any])?["ok"] as? Bool ?? false
    exit(ok ? 0 : 1)
}
