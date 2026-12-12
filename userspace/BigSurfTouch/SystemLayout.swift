// SPDX-License-Identifier: BSD-3-Clause
// Touch A10: the console user's Dock and Stage Manager layout, reported to aced
// so it can compile layout-aware gestures (`system-edge`, Ace S3c/S3d ).
// The agent reads com.apple.dock (`orientation`, absent = bottom; `autohide`;
// `wvous-{tl,tr,bl,br}-corner`) and com.apple.WindowManager (`GloballyEnabled`,
// `AutoHide`) and sends {dock, dockAutohide, stageManager, stripAutoHide, hotCorners,
// vocabulary} over aced's XPC service (op `layout`, userspace/BigSurfAce/Shared/Wire.swift
// SystemLayout), only when it changed and with one retry after a failed send.
import Foundation
import XPC

/// The layout as the agent reports it.
public struct SystemLayoutReport: Equatable {
    public static let dockEdges = ["left", "bottom", "right"]
    /// wvous corner key suffix to aced's corner name.
    public static let corners = [("tl", "top-left"), ("tr", "top-right"), ("bl", "bottom-left"), ("br", "bottom-right")]
    public var dock: String
    public var dockAutohide: Bool
    public var stageManager: Bool
    public var stripAutoHide: Bool
    public var hotCorners: [String: Int]
    public var vocabulary: [String]

    /// From the two preference domains' values (nil or missing keys are macOS's
    /// defaults: Dock at the bottom and shown, Stage Manager off, no hot corners).
    /// An orientation the Dock does not have reads as bottom; a hot corner value
    /// outside 0..99 is left out.
    public init(dock prefs: [String: Any]?, windowManager wm: [String: Any]?, vocabulary: [String]) {
        let d = prefs ?? [:], w = wm ?? [:]
        let orientation = d["orientation"] as? String ?? "bottom"
        dock = Self.dockEdges.contains(orientation) ? orientation : "bottom"
        dockAutohide = Self.flag(d["autohide"])
        stageManager = Self.flag(w["GloballyEnabled"])
        stripAutoHide = Self.flag(w["AutoHide"])
        var hc: [String: Int] = [:]
        for (key, name) in Self.corners {
            if let v = (d["wvous-\(key)-corner"] as? NSNumber)?.intValue, (0...99).contains(v) { hc[name] = v }
        }
        hotCorners = hc
        self.vocabulary = vocabulary.sorted()
    }
    static func flag(_ v: Any?) -> Bool { (v as? NSNumber)?.boolValue ?? false }

    /// The edge the Stage Manager strip is on (aced's SystemLayout.stripEdge rule):
    /// right when the Dock is on the left, else left; nil with Stage Manager off.
    public var stripEdge: String? { stageManager ? (dock == "left" ? "right" : "left") : nil }

    /// The `layout` object of aced's request.
    public var wire: [String: Any] {
        ["dock": dock, "dockAutohide": dockAutohide, "stageManager": stageManager, "stripAutoHide": stripAutoHide,
         "hotCorners": hotCorners, "vocabulary": vocabulary]
    }
    /// The state plist's SystemLayout (the wire form without the vocabulary, plus the strip's edge).
    public var state: [String: Any] {
        ["dock": dock, "dockAutohide": dockAutohide, "stageManager": stageManager, "stripAutoHide": stripAutoHide,
         "hotCorners": hotCorners, "strip": stripEdge ?? "none", "vocabularyCount": vocabulary.count]
    }
}

/// Which reports go out: one per change, one retry after a failed send. A report
/// equal to the last acknowledged one, or to the one in flight, is not sent.
public struct LayoutReporter {
    public private(set) var reported: SystemLayoutReport?
    public private(set) var inFlight: SystemLayoutReport?
    public private(set) var acknowledged = 0, failed = 0
    var retried = false
    public init() {}
    /// A fresh reading; the report to send, or nil.
    public mutating func observe(_ layout: SystemLayoutReport) -> SystemLayoutReport? {
        guard layout != reported, layout != inFlight else { return nil }
        inFlight = layout; retried = false
        return layout
    }
    /// A send finished; the report to send again (once), or nil.
    public mutating func finished(_ layout: SystemLayoutReport, ok: Bool) -> SystemLayoutReport? {
        guard layout == inFlight else {
            if ok { reported = layout; acknowledged += 1 }
            return nil
        }
        if ok { reported = layout; inFlight = nil; acknowledged += 1; return nil }
        if !retried { retried = true; return layout }
        inFlight = nil; failed += 1
        return nil
    }
}

/// aced's reply to `layout`: {} when taken, else {"error":{"code":C,"message":M}}. The
/// service must be run by root (the installed daemon).
public func layoutReplyResult(_ json: Data?, serverUid: uid_t) -> (ok: Bool, detail: String) {
    guard serverUid == 0 else { return (false, "the service is run by uid \(serverUid), not root") }
    guard let data = json, let reply = try? JSONSerialization.jsonObject(with: data) as? [String: Any] else {
        return (false, "malformed reply")
    }
    if let error = reply["error"] as? [String: Any] {
        return (false, "refused: \(error["code"] as? String ?? "?") \(error["message"] as? String ?? "")")
    }
    return (true, "taken")
}
