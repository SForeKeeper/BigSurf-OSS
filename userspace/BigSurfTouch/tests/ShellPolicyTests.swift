// SPDX-License-Identifier: BSD-3-Clause
// shell message decoding and last-app order VoiceOver-driven profile;
// foreground app classification and deduplicated socket reporting.

import Darwin
import Foundation

var checks = 0
func expect(_ ok: Bool, _ what: String, line: Int = #line) {
    checks += 1
    if !ok { print("FAIL line \(line): \(what)"); exit(1) }
}

@main struct ShellPolicyTests {
    static func main() {
        // The kernel's iokit_vendor_specific_msg(0x585).
        expect(touchShellMessage == 0xe3ff_8585, "message value")
        expect(ShellAction(message: touchShellMessage, argument: 1) == .appSwitch, "app switch")
        expect(ShellAction(message: touchShellMessage, argument: 3) == .controlCenter, "control center")
        expect(ShellAction(message: touchShellMessage, argument: 4) == .missionControl, "mission control")
        expect(ShellAction(message: touchShellMessage, argument: 0) == nil, "no action")
        expect(ShellAction(message: touchShellMessage, argument: 9) == nil, "unknown action")
        expect(ShellAction(message: 0xe3ff_8584, argument: 1) == nil, "availability message is not a shell action")

        var h = AppHistory()
        expect(h.previous(frontmost: nil) == nil, "empty history")
        h.activated(10); h.activated(20); h.activated(30)
        expect(h.previous(frontmost: 30) == 20, "previous app")
        h.activated(20)
        expect(h.previous(frontmost: 20) == 30, "second swipe returns")
        h.terminated(30)
        expect(h.previous(frontmost: 20) == 10, "terminated app skipped")
        h.activated(10); h.activated(10)
        expect(h.order == [10, 20], "no duplicates")
        for p in 100..<140 { h.activated(Int32(p)) }
        expect(h.order.count == 32, "bounded")

        expect(wantedProfile(voiceOver: true, preference: nil, current: "standard") == "accessibility", "VoiceOver on")
        expect(wantedProfile(voiceOver: true, preference: "auto", current: "accessibility") == nil, "already set")
        expect(wantedProfile(voiceOver: false, preference: nil, current: "accessibility") == "standard", "VoiceOver off")
        expect(wantedProfile(voiceOver: true, preference: "off", current: "standard") == nil, "preference off")
        expect(wantedProfile(voiceOver: false, preference: nil, current: nil) == "standard", "no published value")
        let apps = ["com.example.paint"]
        expect(wantedProfile(voiceOver: false, preference: nil, current: "standard", frontmost: "com.example.paint",
                             rawApps: apps) == "raw", "raw app frontmost")
        expect(wantedProfile(voiceOver: false, preference: nil, current: "raw", frontmost: "com.apple.finder",
                             rawApps: apps) == "standard", "raw app left")
        expect(wantedProfile(voiceOver: true, preference: nil, current: "raw", frontmost: "com.example.paint",
                             rawApps: apps) == "accessibility", "VoiceOver wins")
        // the AppKit touch receiver is raw with an empty RawTouchApps; others stay standard.
        expect(wantedProfile(voiceOver: false, preference: nil, current: "standard",
                             frontmost: "org.bigsurf.touch-receiver") == "raw", "touch receiver frontmost")
        expect(wantedProfile(voiceOver: false, preference: nil, current: "standard", frontmost: "org.bigsurf.touch-receiver",
                             rawApps: apps) == "raw", "touch receiver beside RawTouchApps")
        expect(wantedProfile(voiceOver: false, preference: nil, current: "raw",
                             frontmost: "com.apple.finder") == "standard", "touch receiver left")
        expect(wantedProfile(voiceOver: false, preference: nil, current: "raw", frontmost: nil) == "standard",
               "no frontmost app")
        expect(wantedProfile(voiceOver: false, preference: "off", current: "standard",
                             frontmost: "org.bigsurf.touch-receiver") == nil, "preference off with the receiver")
        expect(rotationSetting(90) == "90" && rotationSetting(0) == "0" && rotationSetting(270.0) == "270", "rotations")
        expect(rotationSetting(360) == "0" && rotationSetting(45) == nil, "other angles")

        testAppClassification()
        testBundleLookup()
        testAppClassReporterAndSocket()
        print("PASS shell policy: \(checks) checks")
    }

    static func testAppClassification() {
        expect(Set(AppClass.allCases.map(\.rawValue))
               == Set(["browser", "dev", "media", "office", "terminal", "game", "system", "other"]),
               "exact 8 app classes")

        // Well-known bundle IDs win over misleading or missing LSApplicationCategoryType values.
        expect(classifyApp(bundleIdentifier: "com.apple.Terminal", categoryType: "public.app-category.utilities") == .terminal, "Apple Terminal")
        expect(classifyApp(bundleIdentifier: "com.googlecode.iterm2", categoryType: nil) == .terminal, "iTerm2")
        expect(classifyApp(bundleIdentifier: "com.mitchellh.ghostty", categoryType: "public.app-category.developer-tools") == .terminal, "Ghostty")
        expect(classifyApp(bundleIdentifier: "net.kovidgoyal.kitty", categoryType: nil) == .terminal, "kitty")
        expect(classifyApp(bundleIdentifier: "com.github.wez.wezterm", categoryType: nil) == .terminal, "WezTerm")
        expect(classifyApp(bundleIdentifier: "dev.warp.warp-stable", categoryType: nil) == .terminal, "Warp")

        expect(classifyApp(bundleIdentifier: "com.apple.Safari", categoryType: "public.app-category.productivity") == .browser, "Safari")
        expect(classifyApp(bundleIdentifier: "com.apple.SafariTechnologyPreview", categoryType: nil) == .browser, "Safari TP")
        expect(classifyApp(bundleIdentifier: "com.google.Chrome", categoryType: nil) == .browser, "Chrome")
        expect(classifyApp(bundleIdentifier: "org.mozilla.firefox", categoryType: nil) == .browser, "Firefox")
        expect(classifyApp(bundleIdentifier: "com.brave.browser", categoryType: nil) == .browser, "Brave")
        expect(classifyApp(bundleIdentifier: "com.microsoft.edgemac", categoryType: nil) == .browser, "Edge")
        expect(classifyApp(bundleIdentifier: "company.thebrowser.browser", categoryType: nil) == .browser, "Arc")
        expect(classifyApp(bundleIdentifier: "  COM.APPLE.SAFARI  ", categoryType: nil) == .browser, "trimmed case-insensitive bundle ID")

        expect(classifyApp(bundleIdentifier: "com.apple.dt.Xcode", categoryType: "public.app-category.developer-tools") == .dev, "Xcode")
        expect(classifyApp(bundleIdentifier: "com.microsoft.VSCode", categoryType: nil) == .dev, "VS Code")
        expect(classifyApp(bundleIdentifier: "com.jetbrains.clion", categoryType: nil) == .dev, "JetBrains prefix")
        expect(classifyApp(bundleIdentifier: "dev.zed.zed", categoryType: nil) == .dev, "Zed")

        expect(classifyApp(bundleIdentifier: "com.apple.Music", categoryType: nil) == .media, "Music")
        expect(classifyApp(bundleIdentifier: "com.apple.QuickTimePlayerX", categoryType: "public.app-category.video") == .media, "QuickTime")
        expect(classifyApp(bundleIdentifier: "org.videolan.vlc", categoryType: nil) == .media, "VLC")
        expect(classifyApp(bundleIdentifier: "com.spotify.client", categoryType: nil) == .media, "Spotify")

        expect(classifyApp(bundleIdentifier: "com.apple.iWork.Pages", categoryType: nil) == .office, "Pages")
        expect(classifyApp(bundleIdentifier: "com.apple.mail", categoryType: nil) == .office, "Mail")
        expect(classifyApp(bundleIdentifier: "com.microsoft.Word", categoryType: nil) == .office, "Word")
        expect(classifyApp(bundleIdentifier: "md.obsidian", categoryType: nil) == .office, "Obsidian")

        expect(classifyApp(bundleIdentifier: "com.apple.Chess", categoryType: "public.app-category.board-games") == .game, "Chess")
        expect(classifyApp(bundleIdentifier: "com.valvesoftware.steam", categoryType: nil) == .game, "Steam")

        expect(classifyApp(bundleIdentifier: "com.apple.finder", categoryType: "public.app-category.productivity") == .system, "Finder")
        expect(classifyApp(bundleIdentifier: "com.apple.loginwindow", categoryType: nil) == .system, "loginwindow")
        expect(classifyApp(bundleIdentifier: "com.apple.systempreferences", categoryType: "public.app-category.utilities") == .system, "System Settings")
        expect(classifyApp(bundleIdentifier: "com.apple.dock", categoryType: nil) == .system, "Dock")
        expect(classifyApp(bundleIdentifier: "com.apple.Spotlight", categoryType: nil) == .system, "Spotlight")
        expect(classifyApp(bundleIdentifier: "org.bigsurf.BigSurfAce", categoryType: nil) == .system, "BigSurf prefix")

        // LSApplicationCategoryType mapping for un-listed third-party apps.
        expect(classifyApp(bundleIdentifier: "com.example.ide", categoryType: "public.app-category.developer-tools") == .dev, "cat dev")
        expect(classifyApp(bundleIdentifier: "com.example.game1", categoryType: "public.app-category.games") == .game, "cat games")
        expect(classifyApp(bundleIdentifier: "com.example.game2", categoryType: "public.app-category.action-games") == .game, "cat sub-games")
        expect(classifyApp(bundleIdentifier: "com.example.video", categoryType: "public.app-category.video") == .media, "cat video")
        expect(classifyApp(bundleIdentifier: "com.example.music", categoryType: "public.app-category.music") == .media, "cat music")
        expect(classifyApp(bundleIdentifier: "com.example.photo", categoryType: "public.app-category.photography") == .media, "cat photography")
        expect(classifyApp(bundleIdentifier: "com.example.design", categoryType: "public.app-category.graphics-design") == .media, "cat graphics-design")
        expect(classifyApp(bundleIdentifier: "com.example.biz", categoryType: "public.app-category.business") == .office, "cat business")
        expect(classifyApp(bundleIdentifier: "com.example.fin", categoryType: "public.app-category.finance") == .office, "cat finance")
        expect(classifyApp(bundleIdentifier: "com.example.prod", categoryType: "public.app-category.productivity") == .office, "cat productivity")
        expect(classifyApp(bundleIdentifier: "com.example.util", categoryType: "public.app-category.utilities") == .system, "cat utilities")
        expect(classifyApp(bundleIdentifier: "com.example.social", categoryType: "public.app-category.social-networking") == .other, "cat social -> other")
        expect(classifyApp(bundleIdentifier: "com.example.unknown", categoryType: nil) == .other, "unknown -> other")
        expect(classifyApp(bundleIdentifier: nil, categoryType: nil) == .other, "nil -> other")

        // CoreServices / Apple Utilities path fallbacks when LSApplicationCategoryType is missing.
        expect(classifyApp(bundleIdentifier: "com.apple.SecurityAgent", categoryType: nil,
                           bundleURL: URL(fileURLWithPath: "/System/Library/CoreServices/SecurityAgent.app")) == .system,
               "CoreServices fallback")
        expect(classifyApp(bundleIdentifier: "com.apple.DiskUtility", categoryType: nil,
                           bundleURL: URL(fileURLWithPath: "/System/Applications/Utilities/Disk Utility.app")) == .system,
               "Utilities fallback")
        expect(classifyApp(bundleIdentifier: "com.example.App", categoryType: nil,
                           bundleURL: URL(fileURLWithPath: "/Applications/App.app")) == .other,
               "third-party /Applications without category")
    }

    static func testBundleLookup() {
        let fm = FileManager.default
        let dir = fm.temporaryDirectory.appendingPathComponent("bigsurf-appclass-\(getpid())-\(UUID().uuidString)")
        defer { try? fm.removeItem(at: dir) }

        func makeApp(_ name: String, plist: [String: Any]) -> URL {
            let appURL = dir.appendingPathComponent("\(name).app")
            let contents = appURL.appendingPathComponent("Contents")
            try! fm.createDirectory(at: contents, withIntermediateDirectories: true)
            let data = try! PropertyListSerialization.data(fromPropertyList: plist, format: .xml, options: 0)
            try! data.write(to: contents.appendingPathComponent("Info.plist"))
            return appURL
        }

        let devApp = makeApp("FakeIDE", plist: [
            "CFBundleIdentifier": "com.example.fakeide",
            "LSApplicationCategoryType": "public.app-category.developer-tools",
        ])
        expect(classifyApp(bundleURL: devApp, bundleIdentifier: nil) == .dev, "reads bundle ID and category from Bundle(url:)")

        let safariApp = makeApp("FakeSafari", plist: [
            "CFBundleIdentifier": "com.apple.Safari",
            "LSApplicationCategoryType": "public.app-category.productivity",
        ])
        expect(classifyApp(bundleURL: safariApp, bundleIdentifier: "com.apple.Safari") == .browser, "bundle override beats productivity")

        let plainApp = makeApp("PlainApp", plist: [
            "CFBundleIdentifier": "com.example.plain",
        ])
        expect(classifyApp(bundleURL: plainApp, bundleIdentifier: "com.example.plain") == .other, "missing category falls back to other")
        expect(classifyApp(bundleURL: nil, bundleIdentifier: nil) == .other, "nil URL and nil bundle ID")
    }

    static func testAppClassReporterAndSocket() {
        // Deduplication and retry after transient failure.
        var sent: [String] = []
        var allowSend = true
        var reporter = AppClassReporter { line in
            if allowSend { sent.append(line) }
            return allowSend
        }
        expect(reporter.observe(.browser) && sent == ["app browser"], "first send")
        expect(!reporter.observe(.browser) && sent == ["app browser"], "deduped same class")
        expect(reporter.observe(.terminal) && sent == ["app browser", "app terminal"], "class changed")
        expect(reporter.observe(.browser) && sent == ["app browser", "app terminal", "app browser"], "switched back")

        allowSend = false
        expect(reporter.observe(.dev) && reporter.lastSent == .browser, "failed send leaves lastSent at browser")
        allowSend = true
        expect(reporter.observe(.dev) && reporter.lastSent == .dev && sent.last == "app dev", "retries and recovers")
        expect(!reporter.observe(.dev), "deduped after recovery")

        // Missing and overlong socket paths fail fast without blocking.
        let sockDir = "/tmp/bsf-app-\(getpid())"
        try? FileManager.default.removeItem(atPath: sockDir)
        let missing = sockDir + "/missing.sock"
        let startNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW)
        expect(!sendFieldSocketLine("app browser", path: missing), "missing socket returns false")
        let elapsedMs = Double(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - startNs) / 1e6
        expect(elapsedMs < 200, "missing socket returns promptly (\(elapsedMs) ms)")
        expect(!sendFieldSocketLine("app browser", path: String(repeating: "a", count: 200)), "overlong socket path refused")

        // Real AF_UNIX socket integration: FieldAppClassClient sends deduped `app <class>` lines non-blockingly.
        try! FileManager.default.createDirectory(atPath: sockDir, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(atPath: sockDir) }
        let sockPath = sockDir + "/field.sock"
        let lfd = socket(AF_UNIX, SOCK_STREAM, 0)
        expect(lfd >= 0, "listener socket")
        defer { if lfd >= 0 { close(lfd) } }

        var addr = sockaddr_un()
        addr.sun_len = UInt8(MemoryLayout<sockaddr_un>.size)
        addr.sun_family = sa_family_t(AF_UNIX)
        let bytes = Array(sockPath.utf8CString)
        withUnsafeMutableBytes(of: &addr.sun_path) { raw in
            for i in 0..<bytes.count { raw[i] = UInt8(bitPattern: bytes[i]) }
        }
        let brc = withUnsafePointer(to: &addr) {
            $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                Darwin.bind(lfd, $0, socklen_t(MemoryLayout<sockaddr_un>.size))
            }
        }
        expect(brc == 0 && listen(lfd, 8) == 0, "bind and listen")

        var received: [String] = []
        let acceptDone = DispatchGroup()
        acceptDone.enter()
        DispatchQueue.global(qos: .userInitiated).async {
            for _ in 0..<3 {
                let cfd = accept(lfd, nil, nil)
                if cfd < 0 { break }
                var buf = [UInt8](repeating: 0, count: 256)
                var msg = ""
                while true {
                    let n = read(cfd, &buf, buf.count)
                    if n <= 0 { break }
                    msg += String(decoding: buf.prefix(n), as: UTF8.self)
                }
                close(cfd)
                received.append(msg)
            }
            acceptDone.leave()
        }

        let client = FieldAppClassClient(socketPath: sockPath)
        let t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW)
        client.report(.browser)
        client.report(.browser)
        client.report(.terminal)
        client.report(.terminal)
        client.report(.system)
        let reportMs = Double(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1e6
        expect(reportMs < 50, "report() returns immediately on caller thread (\(reportMs) ms)")
        expect(acceptDone.wait(timeout: .now() + 2) == .success, "listener received 3 deduped messages")
        expect(received == ["app browser\n", "app terminal\n", "app system\n"], "exact wire lines: \(received)")
    }
}
