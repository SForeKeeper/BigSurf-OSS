// Which of three things the launcher does, from the current user's process list.
// Pure logic: main.swift reads `ps -xww -o pid=,args=` and acts on the answer.

let chromeApp = "/Applications/Google Chrome.app"
let gpuSandboxSwitch = "--disable-gpu-sandbox"
// ProMotion VRR pacing: CADisplayLink lets FrameIntervalDecider request 24/30/60 Hz intervals from QuartzCore while
// keeping compositor-thread scrolling at 120 Hz; main-thread and offscreen-canvas throttling match Safari's 60 Hz page default.
let promotionFeaturesSwitch = "--enable-features=CADisplayLinkInGpu,ThrottleMainFrameTo60Hz,ThrottleOffscreenCanvasTo60Hz"
let chromeLaunchArguments = [gpuSandboxSwitch, promotionFeaturesSwitch]
// The browser process runs Chrome's main executable; helpers (GPU, renderer, utility) run
// binaries under Contents/Frameworks/.../Helpers and never match.
private let browserExecutable = "Google Chrome.app/Contents/MacOS/Google Chrome"

enum LaunchAction: Equatable {
    case start                  // no browser process: open Chrome with the switch
    case activate(pid: Int32)   // every browser process has the switch: bring it forward
    case quitFirst(pid: Int32)  // a browser process runs without it: tell the owner, change nothing
}

struct BrowserProcess: Equatable {
    let pid: Int32
    let gpuSandboxOff: Bool
}

/// One `pid args` line, as the browser process when its argv[0] is Chrome's main executable.
func browserProcess(_ line: Substring) -> BrowserProcess? {
    let trimmed = line.drop(while: { $0 == " " })
    guard let space = trimmed.firstIndex(of: " "), let pid = Int32(trimmed[..<space]) else { return nil }
    let args = trimmed[trimmed.index(after: space)...]
    // argv[0] is an absolute path that may contain spaces; it ends at the executable name.
    guard args.hasPrefix("/"), let match = args.range(of: browserExecutable) else { return nil }
    let head = args[..<match.lowerBound]
    // The name must end argv[0]'s directory path, not appear in a later argument.
    if !head.hasSuffix("/") || head.contains(" -") { return nil }
    let rest = args[match.upperBound...]
    if let first = rest.first, first != " " { return nil }  // e.g. "Google Chrome Helper"
    let flagged = rest.split(separator: " ").contains { $0 == gpuSandboxSwitch }
    return BrowserProcess(pid: pid, gpuSandboxOff: flagged)
}

func decide(psOutput: String) -> LaunchAction {
    let browsers = psOutput.split(separator: "\n").compactMap(browserProcess)
    if let plain = browsers.first(where: { !$0.gpuSandboxOff }) { return .quitFirst(pid: plain.pid) }
    if let flagged = browsers.first { return .activate(pid: flagged.pid) }
    return .start
}
