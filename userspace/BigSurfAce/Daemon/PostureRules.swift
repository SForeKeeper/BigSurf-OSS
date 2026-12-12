// SPDX-License-Identifier: BSD-3-Clause
// Posture rules. The rule set is the stored value of touch.posture-rules;
// aced follows SAMTelemetry's Telemetry.TabletMode while the set is not empty
// and, when the posture changes, sets each of the new posture's settings as a
// set from the app would (stored, applied to every instance, reapplied on
// arrival). A rule applies once per change: a setting changed by hand
// afterwards stays until the next change. The posture aced first reads, and the
// same posture read again after a SAM reset or a driver reload, is not a change.
//
// The engine lives in aced, not in the per-user touch agent: aced already
// owns every setting's validation, storage and driver writes and runs whether
// or not anyone is logged in, so a rule is one more set.
//
// SAMTelemetry publishes the posture as a registry property only
// (drivers/SAMClients/SAMTelemetry.cpp:241-243, replaced within a few ms of a
// SAM posture event, :126 and :143) and sends no IOKit message, so aced reads
// it every `pollSeconds` while there are rules.
import Foundation

public enum PostureRules {
    public static let settingID = Catalog.postureRulesID
    public static let className = "SAMTelemetry"
    public static let pollSeconds = 1.0

    /// The posture SAMTelemetry reports now; nil while it has none (posture
    /// polling off, a failed read, an unknown source or state, the transport down).
    public static func posture(_ service: DriverService) -> String? {
        guard let d = service.property("Telemetry") as? [String: Any], (d["PostureValid"] as? Bool) == true,
              let tablet = d["TabletMode"] as? Bool else { return nil }
        return tablet ? "tablet" : "laptop"
    }

    /// The settings `posture`'s rules set, in rule order.
    public static func assignments(_ rules: [PostureRule], entering posture: String) -> [(String, SettingValue)] {
        rules.filter { $0.posture == posture }.map { ($0.setting, $0.value) }
    }

    /// The rule set is aced's own: nothing is written to SAMTelemetry, whose
    /// presence makes the setting available.
    public static let handler = SettingHandler(
        settingID: settingID, className: className,
        apply: { value, _ in
            guard case .postureRules = value else { return IOReturnCode.badArgument }
            return IOReturnCode.success
        },
        readback: { _ in nil },
        retryable: [],
        absentReason: "SAMTelemetry, which reports the posture, is not running on this Mac.")
}

/// The last posture read and whether a new reading is a change.
public struct PostureTracker {
    public private(set) var current: String?
    public init() {}

    /// Records `reading`; returns the posture entered when it differs from a
    /// known previous one. A nil reading keeps the last known posture.
    public mutating func observe(_ reading: String?) -> String? {
        guard let reading else { return nil }
        defer { current = reading }
        guard let last = current, last != reading else { return nil }
        return reading
    }

    public mutating func reset() { current = nil }
}
