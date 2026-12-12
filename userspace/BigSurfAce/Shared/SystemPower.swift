// SPDX-License-Identifier: BSD-3-Clause
// macOS's two battery settings the quick panel changes: Low Power Mode, which System
// Settings > Battery keeps per power source, and "Slightly dim the display on battery". They
// are powerd's preferences, and only root may write them, so the app (which runs as the
// console user) asks aced: the action ActionCatalog.powerSetting carries the setting and the
// value for each source, and aced runs pmset(1) once per source (Daemon/ActionRunner.swift).
// Neither side keeps the value: the app reads it back from IOPMCopyPMPreferences
// (App/SystemControlsLive.swift). This file is the names both sides share and the check of
// the action's arguments.
import Foundation

public enum SystemPower {
    public enum Setting: String, CaseIterable {
        case lowPower = "low-power", dimOnBattery = "dim-on-battery"

        /// The setting's name for pmset(1) (`man pmset`, macOS 26).
        public var pmsetKey: String { self == .lowPower ? "lowpowermode" : "lessbright" }
        /// Its key in a power source's dictionary of IOPMCopyPMPreferences
        /// (IOKitUser IOPMLibPrivate.h kIOPMLowPowerModeKey, kIOPMReduceBrightnessKey).
        public var preferenceKey: String { self == .lowPower ? "LowPowerMode" : "ReduceBrightness" }
        /// The sources that have the setting: pmset lists lessbright under Battery Power only
        /// (`pmset -g custom` on the Surface, macOS 26 as MacBookPro16,2).
        public var sources: [Source] { self == .lowPower ? [.battery, .adapter] : [.battery] }
    }

    public enum Source: String, CaseIterable {
        case battery, adapter

        /// pmset's flag for the source: -b battery, -c charger.
        public var pmsetFlag: String { self == .battery ? "-b" : "-c" }
        /// The source's dictionary in IOPMCopyPMPreferences (kIOPMBatteryPowerKey, kIOPMACPowerKey).
        public var preferenceKey: String { self == .battery ? "Battery Power" : "AC Power" }
    }

    /// One value for one source.
    public struct Write: Equatable {
        public var setting: Setting, source: Source, on: Bool
        public init(_ setting: Setting, _ source: Source, _ on: Bool) { self.setting = setting; self.source = source; self.on = on }
        /// pmset's arguments for it. Every word comes from the enums above, never from the request.
        public var pmsetArguments: [String] { [source.pmsetFlag, setting.pmsetKey, on ? "1" : "0"] }
    }

    static let settingKey = "setting"

    /// The action's arguments for `values`: `setting`, and "0" or "1" under each source's name.
    public static func arguments(_ setting: Setting, _ values: [Source: Bool]) -> [String: String] {
        var a = [settingKey: setting.rawValue]
        for (source, on) in values { a[source.rawValue] = on ? "1" : "0" }
        return a
    }

    /// The writes a request asks for, battery first; refused unless it names a known setting, at
    /// least one source that has it, nothing else, and only the values 0 and 1.
    public static func writes(_ arguments: [String: String]?) -> Result<[Write], WireError> {
        let a = arguments ?? [:]
        let names = Setting.allCases.map { $0.rawValue }.joined(separator: " or ")
        guard let setting = a[settingKey].flatMap(Setting.init(rawValue:)) else {
            return .failure(WireError(.badRequest, "setting must be " + names))
        }
        var writes: [Write] = []
        for source in Source.allCases {
            guard let text = a[source.rawValue] else { continue }
            guard setting.sources.contains(source) else {
                return .failure(WireError(.badRequest, "\(setting.rawValue) has no value on \(source.rawValue)"))
            }
            guard text == "0" || text == "1" else {
                return .failure(WireError(.invalidValue, "\(source.rawValue) must be 0 or 1"))
            }
            writes.append(Write(setting, source, text == "1"))
        }
        let known = Set([settingKey] + Source.allCases.map { $0.rawValue })
        if let extra = a.keys.sorted().first(where: { !known.contains($0) }) {
            return .failure(WireError(.badRequest, "unknown argument " + extra))
        }
        guard !writes.isEmpty else { return .failure(WireError(.badRequest, "no value for battery or adapter")) }
        return .success(writes)
    }
}
