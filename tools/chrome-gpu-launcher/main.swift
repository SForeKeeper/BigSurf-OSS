// Chrome (BigSurf GPU).app: starts Google Chrome with --disable-gpu-sandbox (#691), so its
// GPU process can load /Library/GPUBundles/BigSurfMTLDriver.bundle. Never quits or signals Chrome.
import AppKit

func run(_ path: String, _ arguments: [String]) -> (status: Int32, output: String) {
    let process = Process()
    process.executableURL = URL(fileURLWithPath: path)
    process.arguments = arguments
    let pipe = Pipe()
    process.standardOutput = pipe
    process.standardError = FileHandle.nullDevice
    do { try process.run() } catch { return (-1, "") }
    let data = pipe.fileHandleForReading.readDataToEndOfFile()
    process.waitUntilExit()
    return (process.terminationStatus, String(decoding: data, as: UTF8.self))
}

func tell(_ message: String) {
    let app = NSApplication.shared
    app.setActivationPolicy(.accessory)
    app.activate(ignoringOtherApps: true)
    let alert = NSAlert()
    alert.messageText = "Chrome (BigSurf GPU)"
    alert.informativeText = message
    alert.addButton(withTitle: "OK")
    alert.runModal()
}

guard FileManager.default.fileExists(atPath: chromeApp) else {
    tell("Google Chrome is not installed at " + chromeApp + ".")
    exit(1)
}
let ps = run("/bin/ps", ["-xww", "-o", "pid=,args="])
guard ps.status == 0 else {
    tell("Could not read the process list (ps exited with status \(ps.status)).")
    exit(1)
}
switch decide(psOutput: ps.output) {
case .start:
    let opened = run("/usr/bin/open", ["-a", chromeApp, "--args"] + chromeLaunchArguments)
    if opened.status != 0 {
        tell("open could not start Google Chrome (status \(opened.status)).")
        exit(1)
    }
case .activate(let pid):
    if NSRunningApplication(processIdentifier: pid)?.activate() != true {
        _ = run("/usr/bin/open", ["-a", chromeApp])
    }
case .quitFirst:
    tell("Google Chrome is running without " + gpuSandboxSwitch + ". Quit Chrome (Command-Q), then open this launcher again.")
    exit(2)
}
exit(0)
