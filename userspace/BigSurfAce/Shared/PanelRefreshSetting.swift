// SPDX-License-Identifier: BSD-3-Clause
// Ace S8.2: the built-in panel's refresh rate, a manual 120 Hz / 60 Hz choice.
// aced writes PanelRefreshRate (Int) to the touch agent's preferences
// (org.bigsurf.touch-keyboard, AgentPreferences) and posts its settings notification;
// the agent (userspace/BigSurfTouch/PanelRefresh.swift) configures the mode of the
// current size at that rate for the login session and applies it again at each login.
// The agent's layout report says what it can do: `panel-refresh` in its vocabulary
// (it performs the switch) and `panel-refresh-<Hz>` for each rate the panel publishes
// at the current size. Since the fix of 2026-11-21 it also reports `panel-refresh-runs-<Hz>`,
// the rate the built-in panel runs now (CoreGraphics' current mode), and
// `panel-refresh-failed-<Hz>` while its last switch to that rate did not take; aced calls the
// stored rate applied only while the panel runs it. adds the choice `promotion` (the
// panel's variable-refresh mode) with the entries panel-refresh-promotion,
// panel-refresh-runs-promotion and panel-refresh-failed-promotion; `runs-120` means the fixed 120 Hz mode.
import Foundation

public enum PanelRefreshSetting {
    public static let settingID = "display.panel-refresh"
    public static let key = "PanelRefreshRate"
    public static let rates = [120, 60]
    /// the panel's variable-refresh mode (the kext's VRR twin of 120 Hz), stored as
    /// PanelRefreshRate = "promotion" (a String; the fixed rates stay Ints).
    public static let promotion = "promotion"
    public static let ids = rates.map { String($0) } + [promotion]
    public static let choices = ids.map { Choice($0, title($0)) }
    public static let capability = "panel-refresh"
    public static func title(_ id: String) -> String { id == promotion ? "ProMotion" : "\(id) Hz" }
    public static func entry(_ id: String) -> String { "panel-refresh-\(id)" }

    /// The value written to the agent's PanelRefreshRate for choice `id`, nil for no choice.
    public static func stored(_ id: String) -> Any? {
        if id == promotion { return promotion }
        return Int(id).flatMap { rates.contains($0) ? $0 : nil }
    }
    /// The choice a stored PanelRefreshRate means (120, 60 or "promotion"), or nil.
    public static func choice(stored value: Any?) -> String? {
        if let s = value as? String { return s == promotion ? s : nil }
        guard let n = value as? NSNumber, rates.contains(n.intValue) else { return nil }
        return String(n.intValue)
    }

    /// Why choice `id` cannot be set under `vocabulary` (the agent's last report), or nil.
    public static func problem(_ id: String, vocabulary: [String]?) -> String? {
        let v = Set(vocabulary ?? [])
        if !v.contains(capability) { return "the touch agent does not switch the panel's refresh rate" }
        if !v.contains(entry(id)) {
            return id == promotion ? "unavailable: the panel publishes no ProMotion (variable refresh) mode at its current resolution"
                : "unavailable: the panel publishes no \(id) Hz mode at its current resolution"
        }
        return nil
    }

    /// Why choice `id` is greyed out under a report of an agent that switches the rate: the panel
    /// publishes no such mode at its size (or the agent predates the choice); nil otherwise.
    public static func unpublished(_ id: String, vocabulary: [String]?) -> String? {
        guard let v = vocabulary, v.contains(capability), !v.contains(entry(id)) else { return nil }
        return problem(id, vocabulary: v)
    }

    public static func runsEntry(_ id: String) -> String { "panel-refresh-runs-\(id)" }
    public static func failedEntry(_ id: String) -> String { "panel-refresh-failed-\(id)" }
    /// The choice the agent last reported the panel at, or nil (no report, or an agent before the readback).
    public static func runs(vocabulary: [String]?) -> String? {
        let prefix = "panel-refresh-runs-"
        return (vocabulary ?? []).lazy.compactMap { $0.hasPrefix(prefix) ? String($0.dropFirst(prefix.count)) : nil }.first
    }
    /// Whether stored choice `id` is in effect under `vocabulary`: nil when the panel runs it, else
    /// refused (the agent's switch did not take, or the mode is not published) or pending
    /// (the agent has not switched yet: a write it has not seen, or a locked session).
    public static func confirmation(_ id: String, vocabulary: [String]?) -> (refused: Bool, detail: String)? {
        let v = Set(vocabulary ?? [])
        if let why = problem(id, vocabulary: vocabulary) { return (true, why) }
        guard let now = runs(vocabulary: vocabulary) else {
            return (false, "the touch agent does not report the panel's rate")
        }
        if now == id { return nil }
        if v.contains(failedEntry(id)) {
            return (true, "the touch agent's switch to \(title(id)) did not take: the panel runs \(title(now)) (PanelRefreshLastResult)")
        }
        return (false, "the panel runs \(title(now)); waiting for the touch agent to switch it (it waits while the session is locked)")
    }
}
