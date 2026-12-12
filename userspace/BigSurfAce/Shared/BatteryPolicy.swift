// SPDX-License-Identifier: BSD-3-Clause
// the Battery pane's per-power-source modes. Two inputs choose a mode
// that, while it applies, holds the two existing mode settings
// (performance.engine-mode and performance.scheduler-mode) without touching
// what the owner stored for them:
//  - macOS's Low Power Mode (System Settings > Battery, NSProcessInfo
//    isLowPowerModeEnabled): the saver mode on any power source. There is one
//    switch, the system's; Ace follows it (until 2026-11-20 Ace had its own
//    battery.low-power switch, which duplicated it; a stored value is dropped);
//  - battery.mode-on-battery, aced's own setting: the mode on battery; "same"
//    (the default) holds nothing, so the modes chosen in Performance apply on
//    both sources.
// Nothing is held while neither applies: AC behaviour and the boot's modes are
// unchanged. aced applies the decision (Daemon/Engine.swift followPower); the
// app explains it from the same function.
import Foundation

public enum BatteryPolicy {
    public static let batteryModeID = "battery.mode-on-battery"
    /// The battery mode that holds nothing.
    public static let same = "same"
    /// Low Power's mode: BigSurfPower's and bigsurf-schedd's saver.
    public static let saver = "saver"
    public static let batteryModes = [Choice(same, "As on power adapter"), Choice("balanced", "Balanced"),
                                      Choice(saver, "Low Power")]
    /// The settings a decision holds, and the value each is given back when the
    /// decision lifts while the owner stored nothing for it: the engine's boot
    /// mode (performance, BigSurfPower Engine.hpp) and the daemon's own choice.
    public static let held: [(id: String, restore: String)] = [("performance.engine-mode", "performance"),
                                                               ("performance.scheduler-mode", "auto")]

    public struct Decision: Equatable {
        public let mode: String
        /// Why, in the words the pane shows ("Low Power Mode is on").
        public let reason: String
    }

    /// The mode held now, or nil when the Performance choices apply.
    /// `lowPower` is macOS's Low Power Mode. `onBattery` nil (no valid power source reading yet) counts as on a power adapter.
    public static func decide(lowPower: Bool, onBattery: Bool?, batteryMode: String?) -> Decision? {
        if lowPower { return Decision(mode: saver, reason: "Low Power Mode is on") }
        guard onBattery == true, let mode = batteryMode, mode != same,
              let title = batteryModes.first(where: { $0.id == mode })?.title else { return nil }
        return Decision(mode: mode, reason: "on battery, Mode on battery is " + title)
    }

    /// The pane's word for a mode the two settings and the readouts use.
    public static func title(_ mode: String) -> String {
        switch mode {
        case "auto": return "Automatic"
        case "performance": return "Performance"
        case "balanced": return "Balanced"
        case saver: return "Low Power (saver)"
        default: return mode
        }
    }
}
