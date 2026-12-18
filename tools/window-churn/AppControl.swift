// LaunchServices returns the instance it picked. The workload checks this PID against all
// pre-existing instances before operating on any window. Activation addresses a PID directly.
import AppKit
import ApplicationServices
import Foundation

let a = Array(CommandLine.arguments.dropFirst())
func reply(_ result: [String: Any], _ code: Int32 = 0) -> Never {
    if let data = try? JSONSerialization.data(withJSONObject: result) {
        FileHandle.standardOutput.write(data)
    }
    exit(code)
}
func identity(_ app: NSRunningApplication) -> [String: Any] {
    ["pid": Int(app.processIdentifier), "bundle": app.bundleIdentifier ?? "",
     "birth": app.launchDate?.timeIntervalSince1970 ?? 0, "name": app.localizedName ?? ""]
}
guard a.count >= 2 else { reply(["error": "launch BUNDLE [FILES...] or activate PID"], 2) }
let workspace = NSWorkspace.shared
if a[0] == "activate" {
    guard let pid = Int32(a[1]), let app = NSRunningApplication(processIdentifier: pid) else {
        reply(["error": "application exited"], 1)
    }
    if app.isHidden { app.unhide() }
    if AXIsProcessTrusted() {
        let element = AXUIElementCreateApplication(pid)
        _ = AXUIElementSetAttributeValue(element, kAXFrontmostAttribute as CFString, kCFBooleanTrue)
    }
    _ = app.activate(options: [.activateAllWindows, .activateIgnoringOtherApps])
    func isFront() -> Bool { workspace.frontmostApplication?.processIdentifier == pid }
    let firstDeadline = Date(timeIntervalSinceNow: 0.35)
    while !isFront() && Date() < firstDeadline { RunLoop.current.run(until: Date(timeIntervalSinceNow: 0.04)) }
    if !isFront(), let id = app.bundleIdentifier, let url = app.bundleURL {
        // LaunchServices can bring a Stage Manager group forward when activation from a background job was ignored.
        // A bundle URL is safe for this request only when it maps to a single already-owned running instance.
        let matches = NSRunningApplication.runningApplications(withBundleIdentifier: id).filter { !$0.isTerminated }
        if matches.map(\.processIdentifier) == [pid] {
            let config = NSWorkspace.OpenConfiguration()
            config.activates = true
            config.createsNewApplicationInstance = false
            config.addsToRecentItems = false
            config.promptsUserIfNeeded = false
            workspace.openApplication(at: url, configuration: config) { _, _ in }
            let limit = Date(timeIntervalSinceNow: 1.25)
            while !isFront() && Date() < limit { RunLoop.current.run(until: Date(timeIntervalSinceNow: 0.04)) }
        }
    }
    // The persistent GUI server normally sleeps in accept(). Its apps command pumps the main
    // run loop, which delivers the NSWorkspace notification used by its subsequent AX front read.
    if isFront() {
        let helper = FileManager.default.homeDirectoryForCurrentUser
            .appendingPathComponent("Applications/BigSurfGUI.app/Contents/MacOS/BigSurfGUI")
        if FileManager.default.isExecutableFile(atPath: helper.path) {
            let refresh = Process()
            refresh.executableURL = helper
            refresh.arguments = ["apps"]
            refresh.standardOutput = FileHandle.nullDevice
            refresh.standardError = FileHandle.nullDevice
            if (try? refresh.run()) != nil { refresh.waitUntilExit() }
        }
    }
    var row = identity(app)
    row["confirmed_front_pid"] = Int(workspace.frontmostApplication?.processIdentifier ?? 0)
    row["accessibility"] = AXIsProcessTrusted()
    reply(row, isFront() ? 0 : 1)
}
guard a[0] == "launch", let url = workspace.urlForApplication(withBundleIdentifier: a[1]) else {
    reply(["error": "bundle unavailable"], 1)
}
let configuration = NSWorkspace.OpenConfiguration()
configuration.createsNewApplicationInstance = true
configuration.activates = true
configuration.addsToRecentItems = false
configuration.promptsUserIfNeeded = false
let finished: (NSRunningApplication?, Error?) -> Void = { app, error in
    guard let app = app else { reply(["error": error?.localizedDescription ?? "no launched process"], 1) }
    reply(identity(app))
}
if a.count > 2 {
    workspace.open(a.dropFirst(2).map { URL(fileURLWithPath: $0) }, withApplicationAt: url,
                   configuration: configuration, completionHandler: finished)
} else {
    workspace.openApplication(at: url, configuration: configuration, completionHandler: finished)
}
let limit = Date(timeIntervalSinceNow: 10)
while Date() < limit { RunLoop.current.run(until: Date(timeIntervalSinceNow: 0.05)) }
reply(["error": "LaunchServices did not return an application instance"], 1)
