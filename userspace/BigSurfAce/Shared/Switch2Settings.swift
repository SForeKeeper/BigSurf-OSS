// SPDX-License-Identifier: BSD-3-Clause
// Shared IPC contract, setting definitions, and live status decoding for the
// Nintendo Switch 2 Pro Controller daemon (bigsurf-switch2). Both aced and
// BigSurf Ace import this file so preference keys, notification names, notify
// state bit layouts, and status JSON fields stay in one place.
import Foundation

/// Operational state of bigsurf-switch2, matching the 2-bit field in
/// org.bigsurf.switch2.state and the "state" string in /var/run/bigsurf-switch2.json.
public enum Switch2State: String, Codable, Equatable, CaseIterable {
    case idle
    case pairing
    case connecting
    case connected

    public init?(rawCode: Int) {
        switch rawCode {
        case 0: self = .idle
        case 1: self = .pairing
        case 2: self = .connecting
        case 3: self = .connected
        default: return nil
        }
    }

    public var rawCode: Int {
        switch self {
        case .idle: return 0
        case .pairing: return 1
        case .connecting: return 2
        case .connected: return 3
        }
    }
}

/// Decoded payload of the Darwin notification state for org.bigsurf.switch2.state:
/// pid << 32 | 1 | ((state & 3) << 1) | ((remainingSec & 0xff) << 8) | (hasRemembered ? 1 << 16 : 0).
public struct Switch2NotifyState: Equatable {
    public var pid: pid_t
    public var state: Switch2State
    public var pairingRemainingSec: Int
    public var hasRemembered: Bool

    public init(pid: pid_t, state: Switch2State, pairingRemainingSec: Int, hasRemembered: Bool) {
        self.pid = pid
        self.state = state
        self.pairingRemainingSec = pairingRemainingSec
        self.hasRemembered = hasRemembered
    }
}

/// Live status written by bigsurf-switch2 to /var/run/bigsurf-switch2.json.
public struct Switch2LiveStatus: Codable, Equatable {
    public var pid: Int?
    public var state: String?
    public var pairingRemainingSec: Int?
    public var controllerName: String?
    public var controllerUUID: String?
    public var rememberedUUID: String?
    public var connectionMode: String?
    public var layout: String?
    public var deadzone: Int?
    public var glMapping: String?
    public var grMapping: String?
    public var inputMode: String?
    /// The routes bigsurf-switch2 applies ("pad", "ace", "none"); absent before the daemon had routes.
    public var captureRoute: String?
    public var homeRoute: String?
    public var cRoute: String?

    public init(pid: Int? = nil, state: String? = nil, pairingRemainingSec: Int? = nil,
                controllerName: String? = nil, controllerUUID: String? = nil, rememberedUUID: String? = nil,
                connectionMode: String? = nil, layout: String? = nil, deadzone: Int? = nil,
                glMapping: String? = nil, grMapping: String? = nil, inputMode: String? = nil,
                captureRoute: String? = nil, homeRoute: String? = nil, cRoute: String? = nil) {
        self.pid = pid
        self.state = state
        self.pairingRemainingSec = pairingRemainingSec
        self.controllerName = controllerName
        self.controllerUUID = controllerUUID
        self.rememberedUUID = rememberedUUID
        self.connectionMode = connectionMode
        self.layout = layout
        self.deadzone = deadzone
        self.glMapping = glMapping
        self.grMapping = grMapping
        self.inputMode = inputMode
        self.captureRoute = captureRoute
        self.homeRoute = homeRoute
        self.cRoute = cRoute
    }

    public var parsedState: Switch2State? {
        state.flatMap { Switch2State(rawValue: $0.lowercased()) }
    }
}

/// Constants and helpers for the bigsurf-switch2 IPC contract.
public enum Switch2Settings {
    public static let className = "bigsurf-switch2"
    public static let binaryPath = "/Library/Application Support/BigSurf/Bluetooth/bin/bigsurf-switch2"
    public static let domain = "org.bigsurf.switch2"
    public static let settingsNotification = "org.bigsurf.switch2.settings"
    public static let controlNotification = "org.bigsurf.switch2.control"
    public static let stateNotification = "org.bigsurf.switch2.state"
    /// Presses of the buttons routed to Ace, in its notify state word (Switch2PressWord).
    public static let buttonsNotification = "org.bigsurf.switch2.buttons"
    public static let statusJSONPath = "/var/run/bigsurf-switch2.json"
    public static let notRunning = "The Switch 2 controller service (bigsurf-switch2, org.bigsurf.switch2) is not running."

    // Any-user, any-host preference keys in /Library/Preferences/org.bigsurf.switch2.plist.
    public static let connectionModeKey = "ConnectionMode"
    public static let layoutKey = "Layout"
    public static let deadzoneKey = "Deadzone"
    public static let glMappingKey = "GLMapping"
    public static let grMappingKey = "GRMapping"
    public static let rememberedUUIDKey = "RememberedUUID"
    public static let pendingCommandKey = "PendingCommand"
    public static let pendingCommandSeqKey = "PendingCommandSeq"

    // Ace catalog setting identifiers.
    public static let connectionModeID = "controller.switch2.connection-mode"
    public static let layoutID = "controller.switch2.layout"
    public static let deadzoneID = "controller.switch2.deadzone"
    public static let glMappingID = "controller.switch2.gl-mapping"
    public static let grMappingID = "controller.switch2.gr-mapping"

    // Defaults applied when a preference key is absent.
    public static let defaultConnectionMode = "manual"
    public static let defaultLayout = "xbox"
    public static let defaultDeadzone = 5
    public static let deadzoneRange = 0...25
    public static let defaultPaddleMapping = "none"

    public static let connectionModes: [Choice] = [
        Choice("manual", "Manual (Ace only)"),
        Choice("remembered", "Auto-reconnect remembered"),
    ]

    public static let layouts: [Choice] = [
        Choice("xbox", "Xbox (A/B/X/Y)"),
        Choice("nintendo", "Nintendo (B/A/Y/X)"),
    ]

    public static let paddleMappings: [Choice] = [
        Choice("none", "Raw (GL / GR)"),
        Choice("l3", "L3 (Left Stick Click)"),
        Choice("r3", "R3 (Right Stick Click)"),
        Choice("lb", "LB (Left Bumper)"),
        Choice("rb", "RB (Right Bumper)"),
        Choice("a", "A"),
        Choice("b", "B"),
    ]

    public static let connectionModeValues: Set<String> = Set(connectionModes.map { $0.id })
    public static let layoutValues: Set<String> = Set(layouts.map { $0.id })
    public static let paddleMappingValues: Set<String> = Set(paddleMappings.map { $0.id })

    /// Short badge label for a back-paddle mapping choice.
    public static func paddleShortTitle(_ id: String) -> String {
        switch id {
        case "none": return "Raw"
        case "l3": return "L3"
        case "r3": return "R3"
        case "lb": return "LB"
        case "rb": return "RB"
        case "a": return "A"
        case "b": return "B"
        default: return id.uppercased()
        }
    }

    /// Decodes org.bigsurf.switch2.state, returning nil when bit 0 (published) is clear or pid is invalid.
    public static func decodeState(_ raw: UInt64) -> Switch2NotifyState? {
        guard (raw & 1) != 0 else { return nil }
        let rawPid = raw >> 32
        guard rawPid != 0, rawPid <= UInt64(Int32.max) else { return nil }
        let code = Int((raw >> 1) & 3)
        guard let state = Switch2State(rawCode: code) else { return nil }
        let remaining = Int((raw >> 8) & 0xff)
        let hasRemembered = (raw & (1 << 16)) != 0
        return Switch2NotifyState(pid: pid_t(rawPid), state: state,
                                  pairingRemainingSec: remaining, hasRemembered: hasRemembered)
    }

    /// Encodes a notify state word matching bigsurf-switch2's bit layout (used by tests).
    public static func encodeState(pid: pid_t, state: Switch2State, pairingRemainingSec: Int = 0,
                                   hasRemembered: Bool = false) -> UInt64 {
        let clamped = max(0, min(255, pairingRemainingSec))
        return (UInt64(UInt32(bitPattern: pid)) << 32)
            | 1
            | (UInt64(state.rawCode & 3) << 1)
            | (UInt64(clamped & 0xff) << 8)
            | (hasRemembered ? (UInt64(1) << 16) : 0)
    }

    /// Formats a controller UUID for compact UI display (e.g., "A1B2C3D4…90EF").
    public static func shortUUID(_ uuid: String?) -> String? {
        guard let raw = uuid?.trimmingCharacters(in: .whitespacesAndNewlines), !raw.isEmpty else { return nil }
        if raw.count <= 13 { return raw }
        return String(raw.prefix(8)) + "…" + String(raw.suffix(4))
    }
}

/// The controller buttons whose presses have a route: the pad, an Ace action, or nothing.
/// bigsurf-switch2 reads `routeKey` (BTSwitch2HID.h BTSwitch2ButtonRoute); only the app
/// reads `actionKey`, which aced stores in the same domain so one place holds the mapping.
/// The order is the order of the fields in the press word.
public enum Switch2Button: Int, CaseIterable, Identifiable {
    case capture, home, c

    public var id: String { ["capture", "home", "c"][rawValue] }
    public var title: String { ["Capture", "Home", "C"][rawValue] }
    public var routeID: String { "controller.switch2.\(id)-route" }
    public var actionID: String { "controller.switch2.\(id)-action" }
    public var routeKey: String { ["CaptureRoute", "HomeRoute", "CRoute"][rawValue] }
    public var actionKey: String { ["CaptureAction", "HomeAction", "CAction"][rawValue] }

    /// Capture has no control on the virtual pad (045e:0b20 carries no Share button), so no pad route.
    public var routes: [Choice] {
        let pad = Choice("pad", self == .home ? "Game controller (Xbox Guide)" : "Game controller (button 9)")
        return (self == .capture ? [] : [pad]) + [Choice("ace", "BigSurf Ace action"), Choice("none", "Nothing")]
    }
    public var routeValues: Set<String> { Set(routes.map(\.id)) }
    public var defaultRoute: String { self == .capture ? "ace" : "pad" }
    public var defaultAction: GestureAction { GestureAction(self == .capture ? "screenshot" : "none") }

    /// The route the live status reports, when the daemon reports one.
    public func route(in status: Switch2LiveStatus) -> String? {
        [status.captureRoute, status.homeRoute, status.cRoute][rawValue]
    }
}

extension Switch2Settings {
    /// The actions the Ace app performs for a button press itself (ControllerButtons.swift):
    /// gesture actions run in the touch agent, which a controller press does not reach.
    public static let aceActionTypes: Set<String> = ["screenshot", "open-app", GestureBindings.acePanel, "field-mark", "none"]
    public static let unsupportedAceAction = "Ace does not perform this action for a controller button."

    /// A stored action for a button, or nil when it is not one Ace performs.
    public static func aceAction(_ a: GestureAction) -> GestureAction? {
        guard aceActionTypes.contains(a.type), GestureBindings.standaloneProblem(a) == nil else { return nil }
        return a
    }
}

/// The notify state word of org.bigsurf.switch2.buttons, written by bigsurf-switch2
/// (BTSwitch2HID.h bt_switch2_encode_ace_press_word): bit 0 published, bits 1-15 the
/// daemon's pid & 0x7fff, then one 16-bit field per Switch2Button from bit 16, each a
/// 15-bit press count and a held bit (bit 15).
public struct Switch2PressWord: Equatable {
    public var generation: Int
    public var presses: [Int]
    public var held: Set<Switch2Button>

    public init?(_ raw: UInt64) {
        guard raw & 1 != 0 else { return nil }
        generation = Int((raw >> 1) & 0x7fff)
        presses = Switch2Button.allCases.map { Int((raw >> UInt64(16 + 16 * $0.rawValue)) & 0x7fff) }
        held = Set(Switch2Button.allCases.filter { (raw >> UInt64(31 + 16 * $0.rawValue)) & 1 != 0 })
    }
}

/// Turns successive press words into presses to run. A notify word holds only the last
/// value, so posts that arrive together show as one word whose count moved by more than
/// one; running the difference neither loses nor doubles a press.
public struct Switch2PressCounter {
    /// More presses than this between two reads is not a person pressing a button
    /// (the daemon posts every press within one input report period); it is dropped.
    public static let maxBurst = 8
    private var last: Switch2PressWord?
    private var seeded = false

    public init() {}

    /// The presses since the previous word, per button. The first word read sets the
    /// baseline and runs nothing, so starting Ace never replays old presses; a word from
    /// a restarted daemon (another generation) counts from 0.
    public mutating func accept(_ raw: UInt64) -> [Switch2Button: Int] {
        let word = Switch2PressWord(raw)
        defer { seeded = true; last = word }
        guard seeded, let word else { return [:] }
        let base = last.flatMap { $0.generation == word.generation ? $0.presses : nil } ?? [0, 0, 0]
        var out: [Switch2Button: Int] = [:]
        for b in Switch2Button.allCases {
            let n = (word.presses[b.rawValue] - base[b.rawValue]) & 0x7fff
            if n > 0 && n <= Self.maxBurst { out[b] = n }
        }
        return out
    }
}

/// The Home button action macOS runs when a pad's Home (Xbox Guide) press reaches it:
/// `homeButtonLongPressAction`, one string in the user's com.apple.GameController
/// domain, read from GameController.framework `_GCDefaultLogicalDevice` on macOS 26.7.1.
/// Missing or `$GamesApp` opens Games, `$AppLibrary` the games library, `""` does nothing,
/// any other value is the bundle id of an app to open. gamecontrolleragentd reads it on
/// every press. `bluetoothPrefsMenuLongPressAction = false` turns all controller shortcuts
/// off: the Games overlay and the Share gestures too.
public enum GameControllerHome {
    public static let domain = "com.apple.GameController"
    public static let actionKey = "homeButtonLongPressAction"
    public static let shortcutsKey = "bluetoothPrefsMenuLongPressAction"
    public static let games = "$GamesApp", appLibrary = "$AppLibrary", nothing = ""
    public static let chrome = "com.google.Chrome"
    public static let shortcutsNote = "Also stops the Games overlay and the Share button gestures."

    /// The menu entries; another bundle id shows as an app of its own.
    public static let choices: [Choice] = [Choice(nothing, "Nothing"), Choice(games, "Games"),
                                           Choice(appLibrary, "App Library"), Choice(chrome, "Google Chrome")]

    /// The stored value as macOS reads it: missing is Games.
    public static func effective(_ stored: String?) -> String { stored ?? games }
}
