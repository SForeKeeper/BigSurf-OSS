// SPDX-License-Identifier: BSD-3-Clause
// decisions of the touch agent that need no AppKit: which shell action a
// BigSurfTouchAdapter interest message carries, which app "last app" (S03) means,
// which TouchProfile the adapter should run while VoiceOver is on or off, and
// local foreground app classification and non-blocking reporting to bigsurf-field.
import Darwin
import Foundation

/// iokit_vendor_specific_msg(0x585): sys_iokit | sub_iokit_vendor_specific | 0x585,
/// sent by TouchAdapter.cpp applyGesture with the action as its argument.
public let touchShellMessage: UInt32 = 0xe000_0000 | (0xffe << 14) | 0x585

/// TouchGestures.hpp ShellAction.
public enum ShellAction: UInt, Equatable {
    case appSwitch = 1, launcher = 2, controlCenter = 3, missionControl = 4
    public init?(message: UInt32, argument: UInt) {
        guard message == touchShellMessage, let a = ShellAction(rawValue: argument) else { return nil }
        self = a
    }
}

/// Activation order of regular apps, most recent first: Windows' three-finger
/// side swipe goes to the app used before the current one, as a quick Alt+Tab.
public struct AppHistory {
    public private(set) var order: [Int32] = []
    public init() {}
    public mutating func activated(_ pid: Int32) {
        order.removeAll { $0 == pid }
        order.insert(pid, at: 0)
        if order.count > 32 { order.removeLast() }
    }
    public mutating func terminated(_ pid: Int32) { order.removeAll { $0 == pid } }
    /// The app to switch to; after the switch it is the current one, so a second
    /// swipe returns, as Alt+Tab does.
    public func previous(frontmost: Int32?) -> Int32? {
        order.first { $0 != frontmost }
    }
}

/// Apps that always get the raw profile in front, whatever RawTouchApps holds:
/// the AppKit receiver (bigsurf-touch-receiver, whose embedded Info.plist
/// gives NSRunningApplication this bundle identifier) checks raw direct touches.
public let builtInRawTouchApps = ["org.bigsurf.touch-receiver"]

/// Preferences in org.bigsurf.touch-keyboard: TouchAccessibilityProfile "auto"
/// (default) follows VoiceOver, "off" leaves TouchProfile alone; RawTouchApps
/// (array of bundle IDs) selects "raw" while one of them is frontmost,
/// as do the built-in builtInRawTouchApps. VoiceOver wins over a raw app.
/// Returns the TouchProfile value to write, or nil when nothing should change.
public func wantedProfile(voiceOver: Bool, preference: String?, current: String?,
                          frontmost: String? = nil, rawApps: [String] = []) -> String? {
    guard (preference ?? "auto") == "auto" else { return nil }
    let raw = frontmost.map { builtInRawTouchApps.contains($0) || rawApps.contains($0) } ?? false
    let want = voiceOver ? "accessibility" : raw ? "raw" : "standard"
    return want == current ? nil : want
}

/// TouchRotation for the built-in display's CGDisplayRotation (degrees clockwise).
public func rotationSetting(_ degrees: Double) -> String? {
    let r = Int(degrees.rounded()) % 360
    return [0, 90, 180, 270].contains(r) ? String(r) : nil
}

// MARK: - Foreground app class telemetry

/// Exact foreground application classes accepted on `/var/run/bigsurf-field.sock`.
/// Bundle identifiers stay local to the touch agent and are never sent or logged.
public enum AppClass: String, CaseIterable, Equatable {
    case browser, dev, media, office, terminal, game, system, other
}

private let terminalBundleIDs: Set<String> = [
    "com.apple.terminal", "com.googlecode.iterm2", "com.mitchellh.ghostty",
    "net.kovidgoyal.kitty", "com.github.wez.wezterm", "org.alacritty", "io.alacritty",
    "dev.warp.warp-stable", "dev.warp.warp", "co.zeit.hyper",
    "com.panic.prompt", "com.panic.prompt3", "org.tabby",
]
private let browserBundleIDs: Set<String> = [
    "com.apple.safari", "com.apple.safaritechnologypreview",
    "com.google.chrome", "com.google.chrome.canary", "com.google.chrome.beta", "com.google.chrome.dev",
    "org.chromium.chromium",
    "org.mozilla.firefox", "org.mozilla.firefoxdeveloperedition", "org.mozilla.nightly",
    "com.brave.browser", "com.brave.browser.beta", "com.brave.browser.nightly",
    "com.microsoft.edgemac", "com.microsoft.edgemac.beta", "com.microsoft.edgemac.dev", "com.microsoft.edgemac.canary",
    "company.thebrowser.browser", "app.zen-browser.zen", "org.mozilla.zen",
    "com.operasoftware.opera", "com.vivaldi.vivaldi", "com.kagi.kagimacos",
    "org.webkit.minibrowser", "com.duckduckgo.macos.browser", "org.torproject.torbrowser",
]
private let devBundleIDs: Set<String> = [
    "com.apple.dt.xcode", "com.apple.dt.instruments", "com.apple.dt.commandlinetools.installondemand",
    "com.microsoft.vscode", "com.microsoft.vscodeinsiders", "com.vscodium",
    "dev.zed.zed", "dev.zed.zed-preview",
    "com.sublimetext.4", "com.sublimetext.3",
    "com.google.android.studio",
    "com.todesktop.230313mzl4w4u92", "com.exafunction.windsurf",
    "com.panic.nova", "com.bbedit.bbedit", "com.barebones.bbedit",
    "com.docker.docker", "com.postmanlabs.mac",
]
private let mediaBundleIDs: Set<String> = [
    "com.apple.music", "com.apple.tv", "com.apple.quicktimeplayerx",
    "com.apple.photos", "com.apple.podcasts", "com.apple.photobooth",
    "com.apple.finalcut", "com.apple.imovieapp", "com.apple.logic10",
    "com.apple.garageband10", "com.apple.motionapp", "com.apple.compressor",
    "org.videolan.vlc", "com.colliderli.iina", "com.spotify.client",
    "com.obsproject.obs-studio", "tv.plex.player", "tv.plex.desktop",
]
private let officeBundleIDs: Set<String> = [
    "com.apple.iwork.pages", "com.apple.pages",
    "com.apple.iwork.numbers", "com.apple.numbers",
    "com.apple.iwork.keynote", "com.apple.keynote",
    "com.apple.mail", "com.apple.ical", "com.apple.notes", "com.apple.reminders",
    "com.apple.textedit", "com.apple.preview", "com.apple.addressbook",
    "com.microsoft.word", "com.microsoft.excel", "com.microsoft.powerpoint",
    "com.microsoft.outlook", "com.microsoft.onenote.mac",
    "com.microsoft.teams", "com.microsoft.teams2",
    "md.obsidian", "notion.id", "us.zoom.xos",
    "com.tinyspeck.slackmacgap", "com.hnc.discord",
]
private let gameBundleIDs: Set<String> = [
    "com.apple.chess", "com.apple.games", "com.apple.gamecenter",
    "com.valvesoftware.steam", "com.epicgames.epicgameslauncher",
    "com.blizzard.bna", "com.mojang.minecraftlauncher",
]
private let systemBundleIDs: Set<String> = [
    "com.apple.finder", "com.apple.loginwindow", "com.apple.systempreferences",
    "com.apple.dock", "com.apple.spotlight", "com.apple.controlcenter",
    "com.apple.notificationcenterui", "com.apple.systemuiserver", "com.apple.windowmanager",
    "com.apple.screensaver.engine", "com.apple.securityagent", "com.apple.corelocationagent",
    "com.apple.coreservices.uiagent", "com.apple.usernotificationcenter", "com.apple.screencaptureui",
    "com.apple.activitymonitor", "com.apple.console", "com.apple.diskutility",
    "com.apple.systemprofiler", "com.apple.installer", "com.apple.softwareupdate",
    "com.apple.apps.launcher", "com.apple.exposelauncher", "com.apple.appstore",
    "com.apple.setupassistant", "com.apple.migrateassistant",
    "com.apple.keychainaccess", "com.apple.passwords",
]

/// Classifies an activated app from its bundle ID, `LSApplicationCategoryType`, and optional bundle path.
/// Explicit bundle IDs run before `LSApplicationCategoryType` because macOS assigns `productivity` to
/// Safari and Finder, `utilities` to Terminal, and `developer-tools` to Ghostty (observed on macOS 26/27).
public func classifyApp(bundleIdentifier: String?, categoryType: String?, bundleURL: URL? = nil) -> AppClass {
    let bid = bundleIdentifier?.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
    if let bid, !bid.isEmpty {
        if terminalBundleIDs.contains(bid) { return .terminal }
        if browserBundleIDs.contains(bid) { return .browser }
        if devBundleIDs.contains(bid) || bid.hasPrefix("com.jetbrains.") { return .dev }
        if mediaBundleIDs.contains(bid) { return .media }
        if officeBundleIDs.contains(bid) { return .office }
        if gameBundleIDs.contains(bid) { return .game }
        if systemBundleIDs.contains(bid) || bid.hasPrefix("org.bigsurf.") { return .system }
    }
    if let rawCat = categoryType?.trimmingCharacters(in: .whitespacesAndNewlines).lowercased(), !rawCat.isEmpty {
        if rawCat == "public.app-category.developer-tools" { return .dev }
        if rawCat == "public.app-category.games"
            || (rawCat.hasPrefix("public.app-category.") && rawCat.hasSuffix("-games")) {
            return .game
        }
        switch rawCat {
        case "public.app-category.music", "public.app-category.video", "public.app-category.photography",
             "public.app-category.entertainment", "public.app-category.graphics-design":
            return .media
        case "public.app-category.business", "public.app-category.productivity", "public.app-category.finance":
            return .office
        case "public.app-category.utilities":
            return .system
        default:
            break
        }
    }
    if let path = bundleURL?.path {
        if path.hasPrefix("/System/Library/CoreServices/") { return .system }
        if bid?.hasPrefix("com.apple.") == true && path.hasPrefix("/System/Applications/Utilities/") { return .system }
    }
    return .other
}

/// Reads `LSApplicationCategoryType` from `Bundle(url:)?.infoDictionary` and classifies the app locally.
public func classifyApp(bundleURL: URL?, bundleIdentifier: String?) -> AppClass {
    let bundle = bundleURL.flatMap { Bundle(url: $0) }
    let bid = bundleIdentifier ?? bundle?.bundleIdentifier
    let category = bundle?.infoDictionary?["LSApplicationCategoryType"] as? String
    return classifyApp(bundleIdentifier: bid, categoryType: category, bundleURL: bundleURL)
}

public let defaultFieldSocketPath = "/var/run/bigsurf-field.sock"

/// Non-blocking fire-and-forget write of one request line to `bigsurf-field`'s Unix socket.
/// Never waits for the daemon's reply and caps `EINPROGRESS` / `EAGAIN` waits at 50 ms so a stopped or
/// restarting daemon never stalls the caller.
public func sendFieldSocketLine(_ line: String, path: String = defaultFieldSocketPath) -> Bool {
    guard !path.isEmpty else { return false }
    let fd = socket(AF_UNIX, SOCK_STREAM, 0)
    guard fd >= 0 else { return false }
    defer { close(fd) }

    var nosigpipe: Int32 = 1
    _ = setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &nosigpipe, socklen_t(MemoryLayout<Int32>.size))
    let flags = fcntl(fd, F_GETFL, 0)
    if flags >= 0 { _ = fcntl(fd, F_SETFL, flags | O_NONBLOCK) }

    var addr = sockaddr_un()
    addr.sun_len = UInt8(MemoryLayout<sockaddr_un>.size)
    addr.sun_family = sa_family_t(AF_UNIX)
    let pathBytes = Array(path.utf8CString)
    guard pathBytes.count <= MemoryLayout.size(ofValue: addr.sun_path) else { return false }
    withUnsafeMutableBytes(of: &addr.sun_path) { raw in
        for i in 0..<pathBytes.count {
            raw[i] = UInt8(bitPattern: pathBytes[i])
        }
    }

    let rc = withUnsafePointer(to: &addr) { ptr in
        ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sa in
            Darwin.connect(fd, sa, socklen_t(MemoryLayout<sockaddr_un>.size))
        }
    }
    if rc != 0 {
        if errno != EINPROGRESS { return false }
        var pfd = pollfd(fd: fd, events: Int16(POLLOUT), revents: 0)
        if poll(&pfd, 1, 50) <= 0 || (pfd.revents & Int16(POLLOUT)) == 0 { return false }
        var sockErr: Int32 = 0
        var len = socklen_t(MemoryLayout<Int32>.size)
        if getsockopt(fd, SOL_SOCKET, SO_ERROR, &sockErr, &len) != 0 || sockErr != 0 { return false }
    }

    let payload = Array((line.hasSuffix("\n") ? line : line + "\n").utf8)
    var offset = 0
    while offset < payload.count {
        let n = payload.withUnsafeBytes { buf -> Int in
            Darwin.write(fd, buf.baseAddress!.advanced(by: offset), payload.count - offset)
        }
        if n > 0 { offset += n; continue }
        if errno == EINTR { continue }
        if errno == EAGAIN || errno == EWOULDBLOCK {
            var pfd = pollfd(fd: fd, events: Int16(POLLOUT), revents: 0)
            if poll(&pfd, 1, 50) <= 0 { return false }
            continue
        }
        return false
    }
    return true
}

/// Deduplicates foreground app class transmissions; only changes from the last delivered class hit the socket.
/// Retries on the next observation if an earlier send failed so a daemon restart recovers without polling.
public struct AppClassReporter {
    public private(set) var lastSent: AppClass?
    private let send: (String) -> Bool

    public init(send: @escaping (String) -> Bool) {
        self.send = send
    }

    @discardableResult
    public mutating func observe(_ appClass: AppClass) -> Bool {
        guard appClass != lastSent else { return false }
        if send("app \(appClass.rawValue)") {
            lastSent = appClass
        }
        return true
    }
}

/// Serializes `AppClassReporter` updates onto a background utility queue so AppKit activation handlers never block.
public final class FieldAppClassClient {
    private let queue = DispatchQueue(label: "org.bigsurf.touch-keyboard.app-class", qos: .utility)
    private var reporter: AppClassReporter

    public init(socketPath: String = ProcessInfo.processInfo.environment["BIGSURF_FIELD_SOCKET"] ?? defaultFieldSocketPath) {
        self.reporter = AppClassReporter { line in
            sendFieldSocketLine(line, path: socketPath)
        }
    }

    public init(send: @escaping (String) -> Bool) {
        self.reporter = AppClassReporter(send: send)
    }

    public func report(_ appClass: AppClass) {
        queue.async { [weak self] in
            _ = self?.reporter.observe(appClass)
        }
    }
}
