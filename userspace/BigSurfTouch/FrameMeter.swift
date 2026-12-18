// SPDX-License-Identifier: BSD-3-Clause
// #939 Ace S10: the on-screen frame meter, a small click-through readout in the top-right corner of the main screen.
//
// Setting: FrameMeter (Bool; absent = off) in the agent domain org.bigsurf.touch-keyboard, written by aced
// (display.frame-meter) with the Darwin notification org.bigsurf.touch-keyboard.settings. Off, the meter has no
// window, no timer and names no process: it costs nothing.
//
// On, twice a second it:
//   - reads debug.bigsurfxe_display_flip_last (40 bytes) and, only when flips happened, debug.bigsurfxe_display_flips
//     (the 8192-flip ring, 256 KB, copied under the bridge's flip mutex for about the time of a 256 KB memcpy);
//   - shows the last second's panel flips (FrameMeterCore.window): flips per second, median and worst interval, the
//     intervals at 1/2/3/4+ panel periods, and the panel's refresh rate (its CGDisplayMode);
//   - names the frontmost app (NSWorkspace) in the state of org.bigsurf.framemeter.target, so that app's Metal plugin
//     publishes its frames (userspace/BigSurfMetal/plugin/nvmtl_live.h), and shows them: frames (drawables
//     reported shown, as Apple's Metal HUD counts them), presents that were never shown and commits per second,
//     encode and GPU ms per frame, frames late against the app's own frame period and why;
//   - redraws only when the text changed. A redraw on an idle desktop makes one compositor frame, which the window
//     sets apart as the meter's own when it lands within 3 periods and leaves out of the statistics (their count is
//     FrameMeterOwnFlips in the agent's state plist, not on screen, where a changing count would itself need
//     redraws). The panel lines read as idle while the last second has no interval under 100 ms
//     (FrameMeterCore.panelLines), so an isolated flip, the meter's own included whether recognised or not, changes
//     no text: an idle desktop shows a steady text and the meter causes no frames at all; on a busy one its 2 Hz text
//     change lands in frames the desktop draws anyway.
// The help line says where the numbers come from. `notifyutil -p org.bigsurf.framemeter.record` records the next
// 10 s of flips to ~/Library/Logs/BigSurf/FrameMeter/frames-<time>.csv (tick ns, interval ms, own).
import AppKit
import Darwin
import notify
import Foundation

final class FrameMeterAgent {
    static let settingKey = "FrameMeter"
    static let targetName = "org.bigsurf.framemeter.target"
    static let recordName = "org.bigsurf.framemeter.record"
    static let appWords = 5   // w0..w4 of NVLV_WORDS (w5, the running frame total, is for an operator's notifyutil)
    var log: (String) -> Void = { _ in }
    var stateChanged: () -> Void = {}

    private var panel: NSPanel?
    private var label: NSTextField?
    private var timer: Timer?
    private var tracker = FlipTracker()
    private var updates: [UInt64] = []          // the meter's own redraws, ns
    private var lastText = ""
    private var gate = StateWriteGate()
    private var stateValues: [Int] { [redraws, dumpReads, Int(tracker.lost), ownFlips, Int(appPid)] }
    private var targetToken: Int32 = -1
    private var appTokens: [Int32] = [], appPid: pid_t = 0
    private var app = AppTracker()
    private var recordUntil: UInt64 = 0, recordFrom: UInt64 = 0
    private(set) var on = false, redraws = 0, dumpReads = 0, ownFlips = 0
    private var hz = 120.0, hzRead: UInt64 = 0
    private let timebase: mach_timebase_info_data_t = { var t = mach_timebase_info_data_t(); mach_timebase_info(&t); return t }()

    private func ns(_ ticks: UInt64) -> UInt64 {
        timebase.numer == timebase.denom ? ticks : UInt64(Double(ticks) * Double(timebase.numer) / Double(timebase.denom))
    }
    private func now() -> UInt64 { ns(mach_absolute_time()) }

    static func readSetting() -> Bool {
        let domain = "org.bigsurf.touch-keyboard" as CFString
        CFPreferencesAppSynchronize(domain)
        return (CFPreferencesCopyAppValue(settingKey as CFString, domain) as? Bool) ?? false
    }

    func start() {
        let me = Unmanaged.passUnretained(self).toOpaque()
        let center = CFNotificationCenterGetDarwinNotifyCenter()
        CFNotificationCenterAddObserver(center, me, { _, observer, _, _, _ in
            let agent = Unmanaged<FrameMeterAgent>.fromOpaque(observer!).takeUnretainedValue()
            DispatchQueue.main.async { agent.apply() }
        }, "org.bigsurf.touch-keyboard.settings" as CFString, nil, .deliverImmediately)
        CFNotificationCenterAddObserver(center, me, { _, observer, _, _, _ in
            let agent = Unmanaged<FrameMeterAgent>.fromOpaque(observer!).takeUnretainedValue()
            DispatchQueue.main.async { agent.startRecording() }
        }, Self.recordName as CFString, nil, .deliverImmediately)
        // A previous agent that ended with the meter on left an app named: clear it once at start.
        if notify_register_check(Self.targetName, &targetToken) == NOTIFY_STATUS_OK {
            var named: UInt64 = 0
            notify_get_state(targetToken, &named)
            if named != 0 { notify_set_state(targetToken, 0); notify_post(Self.targetName) }
        }
        apply()
    }

    func apply() {
        let want = Self.readSetting()
        if want == on { return }
        on = want
        if on { show() } else { hide() }
        log("frame meter: \(on ? "on" : "off")")
        stateChanged()
    }

    private func show() {
        let p = NSPanel(contentRect: NSRect(x: 0, y: 0, width: 420, height: 120), styleMask: [.borderless, .nonactivatingPanel],
                        backing: .buffered, defer: false)
        p.level = NSWindow.Level(rawValue: Int(CGWindowLevelForKey(.overlayWindow)))
        p.ignoresMouseEvents = true
        p.isOpaque = false; p.hasShadow = false
        p.backgroundColor = NSColor(calibratedWhite: 0, alpha: 0.6)
        p.collectionBehavior = [.canJoinAllSpaces, .stationary, .fullScreenAuxiliary, .ignoresCycle]
        p.isReleasedWhenClosed = false
        let l = NSTextField(labelWithString: "frame meter")
        l.font = NSFont.monospacedSystemFont(ofSize: 11, weight: .regular)
        l.textColor = .white
        l.frame = NSRect(x: 6, y: 4, width: 408, height: 112)
        p.contentView?.addSubview(l)
        panel = p; label = l
        place()
        p.orderFrontRegardless()
        if targetToken < 0 { _ = notify_register_check(Self.targetName, &targetToken) }
        tracker = FlipTracker(); updates = []; lastText = ""; gate = StateWriteGate()
        let t = Timer(timeInterval: 0.5, repeats: true) { [weak self] _ in self?.tick() }
        RunLoop.main.add(t, forMode: .common)
        timer = t
        tick()
    }

    private func hide() {
        timer?.invalidate(); timer = nil
        panel?.orderOut(nil); panel = nil; label = nil
        name(0)
    }

    private func place() {
        guard let p = panel, let screen = NSScreen.main else { return }
        let v = screen.visibleFrame
        p.setFrameOrigin(NSPoint(x: v.maxX - p.frame.width - 8, y: v.maxY - p.frame.height - 8))
    }

    /// Names `pid` for the plugins (0: none) and follows its words.
    private func name(_ pid: pid_t) {
        if pid == appPid { return }
        for t in appTokens { notify_cancel(t) }
        appTokens = []; app = AppTracker(); appPid = pid
        if targetToken >= 0 { notify_set_state(targetToken, UInt64(max(pid, 0))); notify_post(Self.targetName) }
        guard pid > 0 else { return }
        log("frame meter: naming pid \(pid)")
        for i in 0..<Self.appWords {
            var t: Int32 = -1
            if notify_register_check("org.bigsurf.framemeter.p\(pid).w\(i)", &t) == NOTIFY_STATUS_OK { appTokens.append(t) }
        }
    }

    private func readApp(now t: UInt64) {
        guard appTokens.count == Self.appWords else { return }
        func words() -> [UInt64] { appTokens.map { var v: UInt64 = 0; notify_get_state($0, &v); return v } }
        if app.read(words(), words(), now: t) { log("frame meter: pid \(appPid) answered (window seq \(app.window?.seq ?? 0))") }
    }

    private static func sysctlBytes(_ name: String) -> [UInt8]? {
        var len = 0
        guard sysctlbyname(name, nil, &len, nil, 0) == 0, len > 0 else { return nil }
        var b = [UInt8](repeating: 0, count: len)
        guard sysctlbyname(name, &b, &len, nil, 0) == 0 else { return nil }
        return Array(b.prefix(len))
    }

    private func readFlips() -> Bool {
        guard let last = Self.sysctlBytes("debug.bigsurfxe_display_flip_last").flatMap(FrameMeterCore.parseLast) else { return false }
        if last.recorded == tracker.lastRecorded { return true }
        guard let d = Self.sysctlBytes("debug.bigsurfxe_display_flips").flatMap(FrameMeterCore.parseDump) else { return false }
        dumpReads += 1
        tracker.ingest(recorded: d.recorded, ticks: d.ticks.map(ns))
        return true
    }

    private func tick() {
        guard on else { return }
        let source = readFlips()
        let t = now()
        if hzRead == 0 || t - hzRead > 5_000_000_000 {   // a WindowServer call: every 5 s, not every tick
            hz = PanelRefreshAgent.builtin().flatMap { CGDisplayCopyDisplayMode($0)?.refreshRate }.flatMap { $0 > 0 ? $0 : nil } ?? 120
            hzRead = t
        }
        let period = UInt64(1e9 / max(hz, 1))
        let w = FrameMeterCore.window(tracker.flips, now: t, periodNs: period, updates: updates)
        ownFlips = w.own
        let front = NSWorkspace.shared.frontmostApplication
        let pid = front?.processIdentifier ?? 0
        name(pid == getpid() ? 0 : pid)
        readApp(now: t)
        var lines = source ? FrameMeterCore.panelLines(w, hz: hz, lost: tracker.lost)
                           : ["panel: no flip readout (BigSurfXe display not active)"]
        lines += app.lines(name: front?.localizedName ?? "?", now: t)
        lines.append("2 Hz; panel: display driver flips; app: its Metal plugin")
        if recordUntil > 0 && t >= recordUntil { finishRecording() }
        let text = lines.joined(separator: "\n")
        if text != lastText, let l = label {
            lastText = text; l.stringValue = text; redraws += 1
            updates.append(t); updates.removeAll { $0 + FrameMeterCore.windowNs * 2 < t }
        }
        // The counters reach the state plist at most once a second, and only when one changed.
        if gate.shouldWrite(now: t, values: stateValues) { stateChanged() }
    }

    private func startRecording() {
        guard on, recordUntil == 0 else { return }
        recordFrom = now(); recordUntil = recordFrom + 10_000_000_000
        log("frame meter: recording 10 s")
    }

    private func finishRecording() {
        let from = recordFrom, until = recordUntil
        recordUntil = 0
        let flips = tracker.flips.filter { $0 >= from && $0 <= until }
        var csv = "tick_ns,interval_ms,own\n"
        var prev: UInt64?
        for f in flips {
            let own = updates.contains { $0 <= f && f - $0 <= 25_000_000 } && (prev.map { f - $0 >= FrameMeterCore.pauseNs } ?? true)
            csv += "\(f),\(prev.map { String(format: "%.3f", Double(f - $0) / 1e6) } ?? ""),\(own ? 1 : 0)\n"
            prev = f
        }
        let dir = FileManager.default.homeDirectoryForCurrentUser.appendingPathComponent("Library/Logs/BigSurf/FrameMeter")
        try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        let stamp = ISO8601DateFormatter().string(from: Date()).replacingOccurrences(of: ":", with: "")
        let url = dir.appendingPathComponent("frames-\(stamp).csv")
        do { try csv.write(to: url, atomically: true, encoding: .utf8); log("frame meter: recorded \(flips.count) flips to \(url.path)") }
        catch { log("frame meter: record write failed: \(error)") }
    }

    var state: [String: Any] {
        ["FrameMeterOn": on, "FrameMeterRedraws": redraws, "FrameMeterDumpReads": dumpReads,
         "FrameMeterLostFlips": tracker.lost, "FrameMeterOwnFlips": ownFlips, "FrameMeterTarget": Int(appPid)]
    }
}
