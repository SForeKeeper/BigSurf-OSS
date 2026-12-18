// SPDX-License-Identifier: BSD-3-Clause
// Runs the actions of the Switch 2 controller buttons routed to Ace, and reads and
// writes macOS's own Home button action for the Controller pane.
//
// bigsurf-switch2 withholds an Ace-routed button (Capture, Home, C) from the virtual pad
// and posts org.bigsurf.switch2.buttons on each press and release, with a press word in
// the notify state (Switch2PressWord). ControllerButtons, started once at launch
// (AceApp) and kept for the app's lifetime, reads that word on the main queue, turns it
// into presses (Switch2PressCounter) and runs each with the action in aced's
// controller.switch2.<button>-action setting. It also publishes the held buttons for the
// pane's tester, since those never reach the pad the tester reads.
import AppKit
import CoreGraphics
import Foundation
import ImageIO
import notify
import Observation
import os
import ScreenCaptureKit
import UniformTypeIdentifiers

@MainActor @Observable
final class ControllerButtons {
    static let shared = ControllerButtons()
    /// The Ace-routed buttons down now, from the last press word.
    private(set) var held: Set<Switch2Button> = []
    @ObservationIgnored private var model: AppModel?
    @ObservationIgnored private var token: Int32 = NOTIFY_TOKEN_INVALID
    @ObservationIgnored private var counter = Switch2PressCounter()
    @ObservationIgnored private let log = Logger(subsystem: "org.bigsurf.ace", category: "controller")

    func start(_ model: AppModel) {
        guard token == NOTIFY_TOKEN_INVALID else { return }
        self.model = model
        let status = notify_register_dispatch(Switch2Settings.buttonsNotification, &token, .main) { t in
            MainActor.assumeIsolated { ControllerButtons.shared.read(t) }
        }
        guard status == UInt32(NOTIFY_STATUS_OK) else {
            token = NOTIFY_TOKEN_INVALID
            log.error("controller: cannot observe \(Switch2Settings.buttonsNotification, privacy: .public) (\(status))")
            return
        }
        // The first read only sets the counter's baseline: presses before launch do not run.
        read(token)
    }

    private func read(_ t: Int32) {
        var raw: UInt64 = 0
        guard notify_get_state(t, &raw) == UInt32(NOTIFY_STATUS_OK) else { return }
        let next = Switch2PressWord(raw)?.held ?? []
        if next != held { held = next }
        for (button, count) in counter.accept(raw) {
            for _ in 0..<count { perform(button) }
        }
    }

    private func perform(_ button: Switch2Button) {
        let stored = model?.state(button.actionID).flatMap { s -> GestureAction? in
            if case .action(let a)? = s.value { return a } else { return nil }
        }
        let action = stored.flatMap(Switch2Settings.aceAction) ?? button.defaultAction
        log.info("controller: \(button.id, privacy: .public) press runs \(action.type, privacy: .public)")
        switch action.type {
        case "screenshot": ControllerScreenshot.take(log: log)
        case "open-app":
            guard let bundle = action.bundle,
                  let url = NSWorkspace.shared.urlForApplication(withBundleIdentifier: bundle) else { return }
            NSWorkspace.shared.openApplication(at: url, configuration: NSWorkspace.OpenConfiguration())
        case GestureBindings.acePanel: QuickPanelController.shared.handle(PanelRequest(via: "controller"))
        case "field-mark": model?.field.mark(via: "controller")
        default: break
        }
    }
}

/// A screenshot of the display the frontmost window is on, saved as macOS saves one: a PNG
/// in the user's screenshot location (com.apple.screencapture `location`, else the
/// Desktop), named "Screenshot <date> at <time>.png", with the system screenshot sound.
/// ScreenCaptureKit needs Ace's Screen Recording grant, which the install writes
/// (tools/provision.py screen_capture_grant); without it the capture fails and is logged.
enum ControllerScreenshot {
    static let sound = "/System/Library/Components/CoreAudio.component/Contents/SharedSupport/SystemSounds/system/Screen Capture.aif"

    @MainActor
    static func take(log: Logger) {
        let display = frontmostDisplay()
        let url = destination(now: Date())
        Task {
            do {
                let content = try await SCShareableContent.excludingDesktopWindows(false, onScreenWindowsOnly: true)
                guard let target = content.displays.first(where: { $0.displayID == display }) ?? content.displays.first else {
                    log.error("controller: screenshot found no display"); return
                }
                let filter = SCContentFilter(display: target, excludingWindows: [])
                let config = SCStreamConfiguration()
                let scale = CGFloat(filter.pointPixelScale)
                config.width = Int(filter.contentRect.width * scale)
                config.height = Int(filter.contentRect.height * scale)
                config.showsCursor = false
                let image = try await SCScreenshotManager.captureImage(contentFilter: filter, configuration: config)
                guard let dest = CGImageDestinationCreateWithURL(url as CFURL, UTType.png.identifier as CFString, 1, nil) else {
                    log.error("controller: screenshot cannot write \(url.path, privacy: .public)"); return
                }
                CGImageDestinationAddImage(dest, image, nil)
                guard CGImageDestinationFinalize(dest) else {
                    log.error("controller: screenshot cannot write \(url.path, privacy: .public)"); return
                }
                await MainActor.run { _ = NSSound(contentsOfFile: sound, byReference: true)?.play() }
                log.info("controller: screenshot of display \(target.displayID) saved to \(url.path, privacy: .public)")
            } catch {
                log.error("controller: screenshot failed: \(error.localizedDescription, privacy: .public)")
            }
        }
    }

    /// The display holding the centre of the frontmost app's frontmost normal window (layer 0),
    /// else the main display. Window bounds and owners need no Screen Recording grant.
    static func frontmostDisplay() -> CGDirectDisplayID {
        guard let pid = NSWorkspace.shared.frontmostApplication?.processIdentifier,
              let windows = CGWindowListCopyWindowInfo([.optionOnScreenOnly, .excludeDesktopElements], kCGNullWindowID)
                as? [[String: Any]],
              let window = windows.first(where: {
                  ($0[kCGWindowOwnerPID as String] as? pid_t) == pid && ($0[kCGWindowLayer as String] as? Int) == 0
              }),
              let bounds = window[kCGWindowBounds as String].flatMap({ CGRect(dictionaryRepresentation: $0 as! CFDictionary) })
        else { return CGMainDisplayID() }
        var display: CGDirectDisplayID = 0, count: UInt32 = 0
        guard CGGetDisplaysWithPoint(CGPoint(x: bounds.midX, y: bounds.midY), 1, &display, &count) == .success, count > 0 else {
            return CGMainDisplayID()
        }
        return display
    }

    /// A free file name in the screenshot location, " (2)" and up added as macOS adds them.
    static func destination(now: Date) -> URL {
        let defaults = UserDefaults(suiteName: "com.apple.screencapture")
        var folder = FileManager.default.homeDirectoryForCurrentUser.appendingPathComponent("Desktop")
        var isDir: ObjCBool = false
        if let stored = defaults?.string(forKey: "location"), !stored.isEmpty {
            let path = (stored as NSString).expandingTildeInPath
            if FileManager.default.fileExists(atPath: path, isDirectory: &isDir), isDir.boolValue {
                folder = URL(fileURLWithPath: path, isDirectory: true)
            }
        }
        let prefix = defaults?.string(forKey: "name").flatMap { $0.isEmpty ? nil : $0 } ?? "Screenshot"
        let date = DateFormatter()
        date.dateFormat = "yyyy-MM-dd"
        let time = DateFormatter()
        time.dateStyle = .none
        time.timeStyle = .medium
        let base = "\(prefix) \(date.string(from: now)) at \(time.string(from: now).replacingOccurrences(of: ":", with: "."))"
        var url = folder.appendingPathComponent(base + ".png")
        var n = 2
        while FileManager.default.fileExists(atPath: url.path) {
            url = folder.appendingPathComponent("\(base) (\(n)).png")
            n += 1
        }
        return url
    }
}

/// macOS's Home button action and controller shortcuts switch for the logged-in user
/// (GameControllerHome), read and written through CFPreferences in the app domain
/// com.apple.GameController, which gamecontrolleragentd reads on every Home press.
@MainActor @Observable
final class GameControllerHomePrefs {
    /// The stored action; nil when unset, which macOS treats as Games.
    private(set) var action: String?
    private(set) var shortcutsOff = false

    private static let domain = GameControllerHome.domain as CFString

    func reload() {
        CFPreferencesAppSynchronize(Self.domain)
        action = CFPreferencesCopyAppValue(GameControllerHome.actionKey as CFString, Self.domain) as? String
        shortcutsOff = (CFPreferencesCopyAppValue(GameControllerHome.shortcutsKey as CFString, Self.domain) as? Bool) == false
    }

    func setAction(_ value: String) {
        CFPreferencesSetAppValue(GameControllerHome.actionKey as CFString, value as CFString, Self.domain)
        CFPreferencesAppSynchronize(Self.domain)
        reload()
    }

    /// Off writes false; on removes the key, which is macOS's default (shortcuts on).
    func setShortcutsOff(_ off: Bool) {
        CFPreferencesSetAppValue(GameControllerHome.shortcutsKey as CFString, off ? kCFBooleanFalse : nil, Self.domain)
        CFPreferencesAppSynchronize(Self.domain)
        reload()
    }

    /// The menu title of the stored action.
    var title: String {
        let value = GameControllerHome.effective(action)
        if let c = GameControllerHome.choices.first(where: { $0.id == value }) { return c.title }
        return Apps.name(value) ?? value
    }
}
