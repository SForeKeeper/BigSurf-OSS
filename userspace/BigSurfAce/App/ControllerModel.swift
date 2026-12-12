// SPDX-License-Identifier: BSD-3-Clause
// Live status model for the Controller pane: merges the Darwin notify state of
// org.bigsurf.switch2.state with /var/run/bigsurf-switch2.json so the UI shows
// real-time pairing countdowns, connection transitions, controller identity,
// and remembered-device state without polling. No SwiftUI or IOKit here, so
// host tests exercise it directly.
import Foundation
import Observation
import notify

/// Merged view of bigsurf-switch2's current state from notifyd and its status JSON.
public struct Switch2StatusSnapshot: Equatable {
    public var running: Bool
    public var pid: pid_t?
    public var state: Switch2State
    public var pairingRemainingSec: Int
    public var hasRemembered: Bool
    public var controllerName: String?
    public var controllerUUID: String?
    public var rememberedUUID: String?
    public var connectionMode: String?
    public var layout: String?
    public var deadzone: Int?
    public var glMapping: String?
    public var grMapping: String?
    public var inputMode: String?
    public var captureRoute: String?
    public var homeRoute: String?
    public var cRoute: String?

    public init(running: Bool = false, pid: pid_t? = nil, state: Switch2State = .idle,
                pairingRemainingSec: Int = 0, hasRemembered: Bool = false,
                controllerName: String? = nil, controllerUUID: String? = nil,
                rememberedUUID: String? = nil, connectionMode: String? = nil,
                layout: String? = nil, deadzone: Int? = nil,
                glMapping: String? = nil, grMapping: String? = nil, inputMode: String? = nil,
                captureRoute: String? = nil, homeRoute: String? = nil, cRoute: String? = nil) {
        self.running = running
        self.pid = pid
        self.state = state
        self.pairingRemainingSec = pairingRemainingSec
        self.hasRemembered = hasRemembered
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

    /// Combines the atomic notify state word (primary source for running, state,
    /// countdown, and hasRemembered) with optional JSON metadata from /var/run/bigsurf-switch2.json.
    /// When the notify word is 0 (unpublished), falls back to not running unless
    /// a valid JSON payload is explicitly provided with a matching pid.
    public static func merge(notifyRaw: UInt64, jsonData: Data?) -> Switch2StatusSnapshot {
        let notify = Switch2Settings.decodeState(notifyRaw)
        let json: Switch2LiveStatus? = jsonData.flatMap { try? JSONDecoder().decode(Switch2LiveStatus.self, from: $0) }

        guard let notify else {
            return Switch2StatusSnapshot(running: false)
        }

        // Only attach JSON fields when the file belongs to the same daemon pid (or omits pid).
        let matchingJSON: Switch2LiveStatus? = {
            guard let json else { return nil }
            if let jsonPid = json.pid, jsonPid != Int(notify.pid) { return nil }
            return json
        }()

        let remembered = nonEmpty(matchingJSON?.rememberedUUID)
        let hasRemembered = notify.hasRemembered || remembered != nil
        let remaining = notify.state == .pairing ? notify.pairingRemainingSec : 0

        return Switch2StatusSnapshot(
            running: true,
            pid: notify.pid,
            state: notify.state,
            pairingRemainingSec: remaining,
            hasRemembered: hasRemembered,
            controllerName: nonEmpty(matchingJSON?.controllerName),
            controllerUUID: nonEmpty(matchingJSON?.controllerUUID),
            rememberedUUID: remembered,
            connectionMode: nonEmpty(matchingJSON?.connectionMode),
            layout: nonEmpty(matchingJSON?.layout),
            deadzone: matchingJSON?.deadzone,
            glMapping: nonEmpty(matchingJSON?.glMapping),
            grMapping: nonEmpty(matchingJSON?.grMapping),
            inputMode: nonEmpty(matchingJSON?.inputMode),
            captureRoute: nonEmpty(matchingJSON?.captureRoute),
            homeRoute: nonEmpty(matchingJSON?.homeRoute),
            cRoute: nonEmpty(matchingJSON?.cRoute)
        )
    }

    private static func nonEmpty(_ s: String?) -> String? {
        guard let trimmed = s?.trimmingCharacters(in: .whitespacesAndNewlines), !trimmed.isEmpty else { return nil }
        return trimmed
    }

    /// Display title for the Hero Status Card.
    public var displayName: String {
        if let name = controllerName { return name }
        return "Switch 2 Pro Controller"
    }

    /// Short badge text for the current operational state.
    public var stateBadge: String {
        if !running { return "Service Offline" }
        switch state {
        case .idle: return "Idle"
        case .pairing: return pairingRemainingSec > 0 ? "Pairing — \(pairingRemainingSec)s" : "Pairing"
        case .connecting: return "Connecting"
        case .connected: return "Connected"
        }
    }
}

/// Observes org.bigsurf.switch2.state and /var/run/bigsurf-switch2.json while the
/// Controller pane is visible, publishing Switch2StatusSnapshot updates on the main queue.
@Observable
public final class Switch2StatusMonitor {
    public private(set) var status = Switch2StatusSnapshot()
    /// Tracks the initial pairing window duration so the countdown bar scales accurately.
    public private(set) var pairingWindowMax: Int = 60

    @ObservationIgnored private let stateName: String
    @ObservationIgnored private let jsonPath: String
    @ObservationIgnored private let queue = DispatchQueue(label: "org.bigsurf.ace.switch2.status")
    @ObservationIgnored private var token: Int32 = NOTIFY_TOKEN_INVALID
    @ObservationIgnored private var started = false

    public init(stateName: String = Switch2Settings.stateNotification,
                jsonPath: String = Switch2Settings.statusJSONPath) {
        self.stateName = stateName
        self.jsonPath = jsonPath
    }

    deinit {
        stop()
    }

    public func start() {
        guard !started else { return }
        started = true
        var tok: Int32 = NOTIFY_TOKEN_INVALID
        let rc = notify_register_dispatch(stateName, &tok, queue) { [weak self] _ in
            self?.reloadOnQueue()
        }
        if rc == UInt32(NOTIFY_STATUS_OK) {
            token = tok
        }
        queue.async { [weak self] in
            self?.reloadOnQueue()
        }
    }

    public func stop() {
        guard started else { return }
        started = false
        let tok = token
        token = NOTIFY_TOKEN_INVALID
        if tok != NOTIFY_TOKEN_INVALID {
            notify_cancel(tok)
        }
    }

    /// Forces a fresh read of notify state and status JSON (e.g., right after an action).
    public func refresh() {
        queue.async { [weak self] in
            self?.reloadOnQueue()
        }
    }

    private func reloadOnQueue() {
        var rawState: UInt64 = 0
        if token != NOTIFY_TOKEN_INVALID {
            _ = notify_get_state(token, &rawState)
        } else {
            var tmp: Int32 = NOTIFY_TOKEN_INVALID
            if notify_register_check(stateName, &tmp) == UInt32(NOTIFY_STATUS_OK) {
                _ = notify_get_state(tmp, &rawState)
                notify_cancel(tmp)
            }
        }
        let data = try? Data(contentsOf: URL(fileURLWithPath: jsonPath))
        let merged = Switch2StatusSnapshot.merge(notifyRaw: rawState, jsonData: data)
        DispatchQueue.main.async { [weak self] in
            guard let self else { return }
            self.apply(merged)
        }
    }

    public func apply(_ next: Switch2StatusSnapshot) {
        if next.state == .pairing {
            if status.state != .pairing {
                pairingWindowMax = max(1, next.pairingRemainingSec)
            } else if next.pairingRemainingSec > pairingWindowMax {
                pairingWindowMax = next.pairingRemainingSec
            }
        } else {
            pairingWindowMax = 60
        }
        if status != next {
            status = next
        }
    }

    /// Progress fraction in 0...1 for the pairing countdown bar.
    public var pairingProgress: Double {
        guard status.state == .pairing, pairingWindowMax > 0 else { return 0 }
        return min(1, max(0, Double(status.pairingRemainingSec) / Double(pairingWindowMax)))
    }
}
