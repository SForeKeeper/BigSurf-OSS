// SPDX-License-Identifier: BSD-3-Clause
// How long the Mac stays idle before its session locks: the quick panel's lock-time presets.
// macOS has no single setting for it. An idle session locks when the display sleeps (powerd's
// display-sleep timer, `pmset displaysleep`, root) or the screen saver starts (the console user's
// ByHost com.apple.screensaver idleTime), and then asks for the password once the keybag's grace
// period ("Require password after screen saver begins or display is turned off") has passed.
// A preset therefore sets all three, through aced (ActionCatalog.lockTime, Daemon/LockTimeWriter.swift):
// the screen saver to never, so display sleep alone starts the lock and standby (which follows
// display sleep) starts with it; the grace period to immediately for a timed preset; and display
// sleep on both power sources to the preset's minutes, 0 for Never.
// Neither side keeps the value: the app reads the three back (App/SystemControlsLive.swift) and
// Reading says which preset they amount to. This file is what both sides share.
import Foundation

public enum LockTime {
    /// The presets in minutes of idle time, as the panel lists them; 0 is Never.
    public static let presets = [2, 5, 15, 0]
    static let minutesKey = "minutes"

    /// The keybag's grace period that means "require the password immediately", in seconds.
    public static let immediately = 0
    /// The grace period that means no password after display sleep or the screen saver
    /// (MobileKeyBag MKBDeviceGetGracePeriod "GracePeriod" while `sysadminctl -screenLock status`
    /// says "screenLock is off", macOS 26.7.1 25G241).
    public static let passwordOff = Int(Int32.max)
    /// macOS's screen-saver idle time while com.apple.screensaver has no idleTime, in seconds
    /// (loginwindow `_checkUserIdle` target 1200 on the Surface, 25G241).
    public static let defaultScreenSaverIdle = 1200

    /// The action's arguments for preset `minutes`.
    public static func arguments(_ minutes: Int) -> [String: String] { [minutesKey: String(minutes)] }

    /// The preset a request asks for; refused unless it names exactly one of `presets`.
    public static func minutes(_ arguments: [String: String]?) -> Result<Int, WireError> {
        let a = arguments ?? [:]
        if let extra = a.keys.sorted().first(where: { $0 != minutesKey }) {
            return .failure(WireError(.badRequest, "unknown argument " + extra))
        }
        guard let text = a[minutesKey] else { return .failure(WireError(.badRequest, "no value for minutes")) }
        guard let m = Int(text), String(m) == text, presets.contains(m) else {
            return .failure(WireError(.invalidValue, "minutes must be " + presets.map(String.init).joined(separator: ", ")))
        }
        return .success(m)
    }

    public static func title(_ minutes: Int) -> String { minutes == 0 ? "Never" : "\(minutes) min" }

    /// What macOS holds now for the three parts of the lock time.
    public struct Reading: Equatable {
        /// Display sleep per power source in minutes, 0 for never (IOPMCopyPMPreferences "Display Sleep Timer").
        public var displaySleep: [SystemPower.Source: Int]
        /// The keybag's grace period in seconds; nil while there is no reading (no login session's keybag is loaded).
        public var gracePeriod: Int?
        /// The screen saver's idle time in seconds, 0 for never; nil while the user has none set (macOS then uses
        /// defaultScreenSaverIdle).
        public var screenSaverIdle: Int?
        public init(displaySleep: [SystemPower.Source: Int], gracePeriod: Int?, screenSaverIdle: Int?) {
            self.displaySleep = displaySleep; self.gracePeriod = gracePeriod; self.screenSaverIdle = screenSaverIdle
        }

        /// Seconds of idle time on `source` before the session locks; nil when it never locks there, or when
        /// the grace period or that source's display sleep has no reading. Display sleep and the screen saver
        /// each start the grace period; whichever comes first counts.
        public func lockAfter(_ source: SystemPower.Source) -> Int? {
            guard let grace = gracePeriod, grace < passwordOff, let display = displaySleep[source] else { return nil }
            let saver = screenSaverIdle ?? defaultScreenSaverIdle
            let starts = [display * 60, saver].filter { $0 > 0 }
            return starts.min().map { $0 + grace }
        }

        /// The preset these values amount to across every power source, or nil when they are none of them
        /// (another time, a time per source, a missing display-sleep source reading, or no grace-period reading).
        public var chosen: Int? {
            guard let grace = gracePeriod, !displaySleep.isEmpty else { return nil }
            if grace >= LockTime.passwordOff { return 0 }
            guard SystemPower.Source.allCases.allSatisfy({ displaySleep[$0] != nil }) else { return nil }
            let after = Set(SystemPower.Source.allCases.map { lockAfter($0) })
            guard after.count == 1, let only = after.first else { return nil }
            guard let seconds = only else { return 0 }
            return presets.first { $0 > 0 && $0 * 60 == seconds }
        }

        /// The lock time on `source` (`nil` while the active power source has no reading) in words:
        /// `"Locks after 10 min"`, `"Never locks"`, `"Password delay unknown"`, or `"Lock time unknown"`.
        /// Distinguishes a missing display-sleep timer (`refs/powermanagement` `pmconfigd/PMSettings.m`
        /// `getAggressivenessFactorsFromProfile`) or an unknown active power source from a verified `0` /
        /// `passwordOff` configuration that genuinely never locks.
        public func summary(_ source: SystemPower.Source?) -> String {
            guard let grace = gracePeriod else { return "Password delay unknown" }
            if grace >= LockTime.passwordOff { return "Never locks" }
            let seconds: Int?
            if let source {
                guard displaySleep[source] != nil else { return "Lock time unknown" }
                seconds = lockAfter(source)
            } else {
                guard SystemPower.Source.allCases.allSatisfy({ displaySleep[$0] != nil }) else {
                    return "Lock time unknown"
                }
                let after = Set(SystemPower.Source.allCases.map { lockAfter($0) })
                guard after.count == 1, let common = after.first else { return "Lock time unknown" }
                seconds = common
            }
            guard let s = seconds else { return "Never locks" }
            return "Locks after " + (s % 60 == 0 ? "\(s / 60) min" : "\(s) s")
        }

        public func summary(_ source: SystemPower.Source) -> String {
            summary(Optional(source))
        }
    }
}
