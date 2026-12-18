// Root launchd job in the console user's bootstrap namespace. A session event
// tap waits for the GPU hint and returns the original event to WindowServer.
// AX and workspace callbacks are asynchronous and have no dispatch barrier.
import AppKit
import ApplicationServices
import Darwin
import os

let sessionUser = CommandLine.arguments.dropFirst().first ?? ""
var policy = ActionPolicy()
var eventTap: CFMachPort?
var tappingCorners = false
var dockObserver: AXObserver?
var dockPID: pid_t = 0

func send(_ action: AnimationAction, source: String, input: Bool) {
    var one: Int32 = 1
    let begin = DispatchTime.now().uptimeNanoseconds
    let result = sysctlbyname("debug.bigsurfxe_animation_hint", nil, nil, &one, MemoryLayout.size(ofValue: one))
    let error = result == 0 ? 0 : errno
    let end = DispatchTime.now().uptimeNanoseconds
    if input && result == 0 { policy.sent(action, now: begin) }
    os_log("animation hint %{public}@ %{public}@ begin=%llu end=%llu errno=%d",
           source, String(describing: action), begin, end, error)
}

func refreshPreferences() {
    func value(_ domain: String, _ key: String) -> Any? {
        CFPreferencesCopyValue(key as CFString, domain as CFString, sessionUser as CFString, kCFPreferencesAnyHost)
    }
    policy.configureKeys(value("com.apple.symbolichotkeys", "AppleSymbolicHotKeys") as? [String: Any] ?? [:])
    var corners = [(rect: CGRect, modifiers: UInt64)]()
    for screen in NSScreen.screens {
        guard let number = screen.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber else { continue }
        let bounds = CGDisplayBounds(number.uint32Value)
        for name in ["tl", "tr", "bl", "br"] {
            guard value("com.apple.dock", "wvous-" + name + "-corner") as? Int == 2 else { continue }
            let x = name.last == "l" ? bounds.minX : bounds.maxX - 1
            let y = name.first == "t" ? bounds.minY : bounds.maxY - 1
            let modifiers = (value("com.apple.dock", "wvous-" + name + "-modifier") as? NSNumber)?.uint64Value ?? 0
            corners.append((CGRect(x: x, y: y, width: 1, height: 1), modifiers))
        }
    }
    policy.corners = corners
}

func tapCallback(_ proxy: CGEventTapProxy, _ type: CGEventType, _ event: CGEvent,
                 _ context: UnsafeMutableRawPointer?) -> Unmanaged<CGEvent>? {
    let action: AnimationAction?
    let source: String
    switch type {
    case .keyDown:
        guard let code = UInt16(exactly: event.getIntegerValueField(.keyboardEventKeycode)) else {
            return Unmanaged.passUnretained(event)
        }
        action = policy.keyDown(code, flags: event.flags.rawValue,
                                repeating: event.getIntegerValueField(.keyboardEventAutorepeat) != 0)
        source = "key"
    case .mouseMoved:
        action = policy.corners.isEmpty ? nil : policy.move(event.location, flags: event.flags.rawValue,
            buttonDown: NSEvent.pressedMouseButtons != 0)
        source = "corner"
    case CGEventType(rawValue: 30):
        action = policy.dockSwipe(hid: event.getIntegerValueField(CGEventField(rawValue: 110)!),
                                  motion: event.getIntegerValueField(CGEventField(rawValue: 123)!),
                                  phase: event.getIntegerValueField(CGEventField(rawValue: 132)!),
                                  direction: event.getIntegerValueField(CGEventField(rawValue: 134)!))
        source = "dock-swipe"
    case .tapDisabledByTimeout:
        if let eventTap { CGEvent.tapEnable(tap: eventTap, enable: true) }
        return Unmanaged.passUnretained(event)
    default:
        return Unmanaged.passUnretained(event)
    }
    if let action { send(action, source: source, input: true) }
    return Unmanaged.passUnretained(event)
}

// Dock can restart without a logout. Its AX observer belongs to one PID.
func attachDock() {
    let pid = NSRunningApplication.runningApplications(withBundleIdentifier: "com.apple.dock").first?.processIdentifier ?? 0
    guard pid != dockPID else { return }
    if let dockObserver { CFRunLoopRemoveSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(dockObserver), .commonModes) }
    dockObserver = nil
    dockPID = 0
    policy.dockRestarted()
    guard pid != 0, AXIsProcessTrusted() else { return }
    var observer: AXObserver?
    let result = AXObserverCreate(pid, { _, _, name, _ in
        let now = DispatchTime.now().uptimeNanoseconds
        if let action = policy.dockVisibility(name as String == "AXExposeShowAllWindows", now: now) {
            send(action, source: name as String, input: false)
        }
    }, &observer)
    guard result == .success, let observer else { return }
    let dock = AXUIElementCreateApplication(pid)
    for name in ["AXExposeShowAllWindows", "AXExposeExit"] {
        guard AXObserverAddNotification(observer, dock, name as CFString, nil) == .success else { return }
    }
    dockObserver = observer
    dockPID = pid
    CFRunLoopAddSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(observer), .commonModes)
}

guard geteuid() == 0, !sessionUser.isEmpty else { exit(1) }
refreshPreferences()
attachDock()
// Pointer motion is a high-rate stream. Subscribe only while the console user
// has a Mission Control corner. Preflight never asks for a new privacy grant.
func configureTap() {
    let needsCorners = !policy.corners.isEmpty
    if eventTap != nil && tappingCorners == needsCorners { return }
    if let eventTap { CFMachPortInvalidate(eventTap) }
    eventTap = nil
    guard CGPreflightPostEventAccess() else { return }
    var mask = (UInt64(1) << CGEventType.keyDown.rawValue) | (1 << 30)
    if needsCorners { mask |= UInt64(1) << CGEventType.mouseMoved.rawValue }
    eventTap = CGEvent.tapCreate(tap: .cgSessionEventTap, place: .headInsertEventTap, options: .defaultTap,
                                 eventsOfInterest: mask, callback: tapCallback, userInfo: nil)
    if let eventTap {
        tappingCorners = needsCorners
        CFRunLoopAddSource(CFRunLoopGetMain(), CFMachPortCreateRunLoopSource(nil, eventTap, 0), .commonModes)
    }
}
configureTap()
os_log("animation observer input=%d dock=%d", eventTap != nil ? 1 : 0, dockObserver != nil ? 1 : 0)
let launch = NSWorkspace.shared.notificationCenter.addObserver(forName: NSWorkspace.willLaunchApplicationNotification,
        object: nil, queue: .main) { note in
    if let app = note.userInfo?[NSWorkspace.applicationUserInfoKey] as? NSRunningApplication,
       app.bundleIdentifier == "com.apple.exposelauncher" {
        send(policy.toggle, source: "will-launch", input: true)
    }
}
// launchd reattaches in the new console session after fast user switching or logout.
Timer.scheduledTimer(withTimeInterval: 5, repeats: true) { _ in
    var info = stat()
    if stat("/dev/console", &info) != 0 || getpwuid(info.st_uid).map({ String(cString: $0.pointee.pw_name) }) != sessionUser {
        exit(1)
    }
    refreshPreferences()
    configureTap()
    attachDock()
}
RunLoop.main.run()
