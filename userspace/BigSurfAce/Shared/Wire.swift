// SPDX-License-Identifier: BSD-3-Clause
// aced's XPC protocol. Each message is an XPC dictionary whose "json" key
// holds one JSON-encoded Request, Reply or Event; nothing else in the
// dictionary is read. The caller's identity comes from the connection's
// audit token, never from the message.
import Foundation

public enum AceWire {
    public static let machService = "org.bigsurf.aced"
    public static let protocolVersion = 1
    public static let payloadKey = "json"
    /// Requests larger than this are dropped and the peer is closed.
    public static let maxRequestBytes = 16 * 1024
    public static let maxPeers = 16
}

public struct Request: Codable, Equatable {
    /// `status` reads the status pane once; `watchStatus` also sends a
    /// StatusReport event at the peer's requested `interval` (clamped to
    /// StatusWatch.minInterval...StatusWatch.maxInterval, defaulting to
    /// StatusWatch.defaultInterval when nil) until `unwatchStatus` or the
    /// connection closes. `perform` runs the action `id` once.
    /// `layout` (Ace S3d) reports the console user's Dock and Stage Manager
    /// layout in `layout`; only the console user may send it (the touch agent).
    public enum Op: String, Codable { case snapshot, set, subscribe, status, watchStatus, unwatchStatus, perform, layout }
    public var version: Int = AceWire.protocolVersion
    public var op: Op
    public var id: String? = nil
    public var value: SettingValue? = nil
    public var layout: SystemLayout? = nil
    /// `perform`: the action's arguments (field.mark `via`; field.annotate `run`, `category`, `note`).
    public var arguments: [String: String]? = nil
    /// `watchStatus`: requested seconds between pushed StatusReports; nil asks for StatusWatch.defaultInterval.
    public var interval: Double? = nil
    public init(op: Op, id: String? = nil, value: SettingValue? = nil, layout: SystemLayout? = nil,
                arguments: [String: String]? = nil, interval: Double? = nil) {
        self.op = op; self.id = id; self.value = value; self.layout = layout
        self.arguments = arguments; self.interval = interval
    }
}

/// What aced last achieved for a setting on its driver.
public struct ApplyStatus: Codable, Equatable {
    public enum State: String, Codable {
        case unavailable   // no handler, or the built-in hardware or agent it needs is absent
        case notStored     // nothing stored; the driver keeps its own default
        case noDriver      // stored, the driver is not present; applied when it appears
        case applied       // every present instance took the value (and read it back)
        case pending       // the driver was not ready; aced retries
        case refused       // the driver refused the stored value
        case bootArgument  // a boot argument sets the value this boot; the stored one is not reapplied
        case engineDefault // nothing stored for a setting with a Default choice: the engine's own default and the boot arguments decide
        case held          // the Battery pane's Low Power or Mode on battery holds another mode; the stored one returns after
    }
    public var state: State
    public var instances: Int = 0
    public var detail: String? = nil
    public init(_ state: State, instances: Int = 0, detail: String? = nil) {
        self.state = state; self.instances = instances; self.detail = detail
    }
}

public struct SettingState: Codable, Equatable {
    public var descriptor: SettingDescriptor
    /// The stored value, else the driver's read-back value, else nil.
    public var value: SettingValue?
    public var stored: Bool
    public var apply: ApplyStatus
    public init(descriptor: SettingDescriptor, value: SettingValue?, stored: Bool, apply: ApplyStatus) {
        self.descriptor = descriptor; self.value = value; self.stored = stored; self.apply = apply
    }
}

public struct Snapshot: Codable, Equatable {
    public var version: Int = AceWire.protocolVersion
    /// "ok", or what happened to the settings file at load.
    public var file: String
    public var settings: [SettingState]
    /// The one-shot actions and whether aced can perform each now.
    public var actions: [ActionDescriptor]? = nil
    /// The layout touch.gesture-bindings is compiled against: the last report, else SystemLayout.fallback.
    public var layout: SystemLayout? = nil
    public init(file: String, settings: [SettingState], actions: [ActionDescriptor]? = nil, layout: SystemLayout? = nil) {
        self.file = file; self.settings = settings; self.actions = actions; self.layout = layout
    }
}

public struct WireError: Codable, Equatable, Error, CustomStringConvertible {
    public enum Code: String, Codable {
        case denied            // peer is neither root nor the console user
        case noConsole         // no console user to authorise against
        case badRequest
        case unknownSetting
        case unknownAction
        case unavailable       // no handler for the setting, or the action's target is absent
        case invalidValue
        case refused           // the driver refused the value; nothing stored; or the action failed
        case readOnly          // the settings file is from a newer aced
        case storeFailed
        case transport         // client side: connection failed or reply lost
    }
    public var code: Code
    public var message: String
    public init(_ code: Code, _ message: String) { self.code = code; self.message = message }
    public var description: String { code.rawValue + ": " + message }
}

public struct Reply: Codable, Equatable {
    public var snapshot: Snapshot? = nil
    public var state: SettingState? = nil
    public var error: WireError? = nil
    public var status: StatusReport? = nil
    /// `perform`: what the action returned (field.mark `run`, `snap_ms` or `coalesced`).
    public var result: [String: String]? = nil
    public init(snapshot: Snapshot? = nil, state: SettingState? = nil, error: WireError? = nil, status: StatusReport? = nil,
                result: [String: String]? = nil) {
        self.snapshot = snapshot; self.state = state; self.error = error; self.status = status; self.result = result
    }
}

/// Sent to subscribed peers whenever a setting's value or apply status
/// changes, and to status watchers with each collection.
public struct Event: Codable, Equatable {
    public var changed: [SettingState]
    public var status: StatusReport? = nil
    /// A new layout report.
    public var layout: SystemLayout? = nil
    public init(changed: [SettingState]) { self.changed = changed }
    public init(status: StatusReport) { changed = []; self.status = status }
    public init(layout: SystemLayout) { changed = []; self.layout = layout }
}

/// The Dock and Stage Manager layout of the console user's session (Ace S3c),
/// which `touch.gesture-bindings` compiles against (GestureBindings.compile). The touch
/// agent reads it from com.apple.dock (`orientation`, absent = bottom; `autohide`;
/// `wvous-{tl,tr,bl,br}-corner`) and com.apple.WindowManager (`GloballyEnabled`,
/// `AutoHide`). JSON form: {"dock":"left","dockAutohide":false,"stageManager":true,
/// "stripAutoHide":false,"hotCorners":{"top-left":0,...},"vocabulary":["dock-toggle",...]}.
/// Only `dock` and `stageManager` are required; the booleans default to false.
///
/// Ace S3d, the report: the touch agent, running as the console user, connects
/// to the Mach service org.bigsurf.aced (privileged, the root daemon) and sends one
/// XPC dictionary whose "json" key holds the data of
///     {"version":1,"op":"layout","layout":{"dock":"left","dockAutohide":false,
///      "stageManager":true,"stripAutoHide":false,"hotCorners":{"bottom-right":14},
///      "vocabulary":["app-expose","dock-toggle",...]}}
/// The reply's "json" is {} when aced took it, else {"error":{"code":C,"message":M}}
/// with C one of denied (not the console user, root included), noConsole,
/// invalidValue (an enumerated value out of range), readOnly or storeFailed.
/// `vocabulary` lists every binding action type the agent performs (at least
/// GestureBindings.agentTypesA9 it supports); without it aced refuses a table that
/// needs one of those types as unsupported. aced keeps the last report across
/// restarts and recompiles the gestures only when the rows or actions change.
public struct SystemLayout: Codable, Hashable {
    public static let dockEdges = ["left", "bottom", "right"]
    public static let cornerNames = ["top-left", "top-right", "bottom-left", "bottom-right"]
    /// The edge of the rotated screen the Dock is on: left, bottom or right.
    public var dock: String
    public var dockAutohide: Bool
    public var stageManager: Bool
    public var stripAutoHide: Bool
    /// The hot corner actions (`wvous-*-corner` values) by corner name; absent corners are 0 (none).
    public var hotCorners: [String: Int]?
    /// The binding action types the reporting agent performs; nil from an agent before Touch A10.
    public var vocabulary: [String]?

    public init(dock: String, dockAutohide: Bool = false, stageManager: Bool, stripAutoHide: Bool = false,
                hotCorners: [String: Int]? = nil, vocabulary: [String]? = nil) {
        self.dock = dock; self.dockAutohide = dockAutohide; self.stageManager = stageManager
        self.stripAutoHide = stripAutoHide; self.hotCorners = hotCorners; self.vocabulary = vocabulary
    }

    private enum Keys: String, CodingKey { case dock, dockAutohide, stageManager, stripAutoHide, hotCorners, vocabulary }
    public init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: Keys.self)
        dock = try c.decode(String.self, forKey: .dock)
        stageManager = try c.decode(Bool.self, forKey: .stageManager)
        dockAutohide = try c.decodeIfPresent(Bool.self, forKey: .dockAutohide) ?? false
        stripAutoHide = try c.decodeIfPresent(Bool.self, forKey: .stripAutoHide) ?? false
        hotCorners = try c.decodeIfPresent([String: Int].self, forKey: .hotCorners)
        vocabulary = try c.decodeIfPresent([String].self, forKey: .vocabulary)
    }

    /// No report yet and none stored: macOS's own defaults.
    public static let fallback = SystemLayout(dock: "bottom", stageManager: false)

    /// The edge the Stage Manager strip is on while Stage Manager is on: the right
    /// edge when the Dock is on the left, else the left edge.
    public var stripEdge: String? { stageManager ? (dock == "left" ? "right" : "left") : nil }

    /// The six layouts a stored table is validated under: the Dock on each of its edges, Stage Manager off and on.
    public static let all: [SystemLayout] = dockEdges.flatMap { d in
        [false, true].map { SystemLayout(dock: d, stageManager: $0) }
    }

    /// The layout's place in words, for messages: "the Dock on the left, Stage Manager on".
    public var title: String { "the Dock on the \(dock), Stage Manager \(stageManager ? "on" : "off")" }

    /// The layout without the fields the compile does not read.
    public var placement: SystemLayout { SystemLayout(dock: dock, stageManager: stageManager) }

    /// nil when every enumerated value is one the agent can report.
    public var problem: String? {
        guard Self.dockEdges.contains(dock) else { return "not a Dock edge: " + dock }
        for (corner, value) in hotCorners ?? [:] {
            guard Self.cornerNames.contains(corner) else { return "not a corner: " + corner }
            guard (0...99).contains(value) else { return "hot corner \(corner) value \(value) is not within 0..99" }
        }
        if let v = vocabulary {
            if v.count > 64 { return "a vocabulary of \(v.count) types" }
            if let bad = v.first(where: { $0.isEmpty || $0.utf8.count > 64 }) { return "not an action type: \"\(bad)\"" }
        }
        return nil
    }
}

public enum WireCoding {
    public static func encode<T: Encodable>(_ value: T) -> Data {
        let e = JSONEncoder(); e.outputFormatting = [.sortedKeys]
        return (try? e.encode(value)) ?? Data()
    }
    public static func decode<T: Decodable>(_ type: T.Type, _ data: Data) -> T? {
        try? JSONDecoder().decode(type, from: data)
    }
}
