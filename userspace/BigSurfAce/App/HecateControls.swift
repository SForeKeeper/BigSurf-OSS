// SPDX-License-Identifier: BSD-3-Clause
// Hecate iPad-display state and actions for BigSurf Ace: parses the JSON v1 status
// reply from Hecate's user-session Unix control socket, describes the Quick Panel's
// iPad Display module, and defines the HecateControlling backend protocol.
// Pure Swift with no AppKit or SwiftUI imports so it is host-tested under ASan.
import Foundation

public struct HecateClientInfo: Equatable, Identifiable {
    public var id: String
    public var name: String
    public var connected: Bool
    public var displayReady: Bool
    public var displayInstance: String
    public var displayAvailable: Bool
    /// The HiDPI desktop sizes Hecate offers this iPad ("1366x1024", points), smallest first; empty until it has
    /// streamed once, when the host learns its resolution.
    public var desktopSizes: [String]
    /// The size its display runs while `desktopSizeLive`, else the size its next connection starts in.
    public var desktopSize: String
    public var desktopSizeLive: Bool

    public init(id: String, name: String, connected: Bool = false, displayReady: Bool = false,
                displayInstance: String = "", displayAvailable: Bool = false,
                desktopSizes: [String] = [], desktopSize: String = "", desktopSizeLive: Bool = false) {
        self.id = id
        self.name = name
        self.connected = connected
        self.displayReady = displayReady
        self.displayInstance = displayInstance
        self.displayAvailable = displayAvailable
        self.desktopSizes = desktopSizes
        self.desktopSize = desktopSize
        self.desktopSizeLive = desktopSizeLive
    }
}

public struct HecateActiveSession: Equatable {
    public var sessionID: String
    public var encoder: String
    public var codec: String
    public var width: Int
    public var height: Int
    public var fps: Int

    public init(sessionID: String, encoder: String, codec: String, width: Int, height: Int, fps: Int) {
        self.sessionID = sessionID
        self.encoder = encoder
        self.codec = codec
        self.width = width
        self.height = height
        self.fps = fps
    }
}

public struct HecateState: Equatable {
    public var installed = false
    public var running = false
    public var health = "stopped"
    public var healthIssues: [String] = []
    public var screenRecording: Bool?
    public var accessibility: Bool?
    public var usbState = "stopped"
    public var usbMessage = ""
    public var pairingPending = false
    public var encoder = "vaapi"
    public var usbEnabled = true
    public var restartRequired = false
    public var displayAvailable = false
    public var clients: [HecateClientInfo] = []
    public var activeSessions = 0
    public var activeSession: HecateActiveSession?

    public init(installed: Bool = false, running: Bool = false, health: String = "stopped",
                healthIssues: [String] = [], screenRecording: Bool? = nil, accessibility: Bool? = nil,
                usbState: String = "stopped", usbMessage: String = "", pairingPending: Bool = false,
                encoder: String = "vaapi", usbEnabled: Bool = true, restartRequired: Bool = false,
                displayAvailable: Bool = false, clients: [HecateClientInfo] = [],
                activeSessions: Int = 0, activeSession: HecateActiveSession? = nil) {
        self.installed = installed
        self.running = running
        self.health = health
        self.healthIssues = healthIssues
        self.screenRecording = screenRecording
        self.accessibility = accessibility
        self.usbState = usbState
        self.usbMessage = usbMessage
        self.pairingPending = pairingPending
        self.encoder = encoder
        self.usbEnabled = usbEnabled
        self.restartRequired = restartRequired
        self.displayAvailable = displayAvailable
        self.clients = clients
        self.activeSessions = activeSessions
        self.activeSession = activeSession
    }

    public var isStreaming: Bool { activeSessions > 0 || clients.contains(where: \.connected) }
    public var usbConnected: Bool { usbState == "ready" }
    public var readyClient: HecateClientInfo? {
        clients.first { $0.displayReady && $0.displayAvailable && !$0.displayInstance.isEmpty }
    }
    /// The iPad whose desktop size the panel offers: the one streaming, else the one ready to extend, else the
    /// first that has streamed before.
    public var desktopSizeClient: HecateClientInfo? {
        let known = clients.filter { $0.desktopSizes.count > 1 }
        return known.first { $0.desktopSizeLive } ?? known.first { $0.connected }
            ?? known.first { $0.id == readyClient?.id } ?? known.first
    }

    /// Parses a JSON v1 `status` response from Hecate's POSIX host_control socket.
    /// Returns nil when the payload is not valid JSON or reports `status: false`.
    public static func fromStatusJSON(_ data: Data, installed: Bool,
                                      fallbackEncoder: String = "vaapi",
                                      fallbackUSB: Bool = true) -> HecateState? {
        guard let root = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any],
              (root["status"] as? Bool) == true else {
            return nil
        }
        var state = HecateState(installed: installed, running: (root["running"] as? Bool) ?? true)
        state.health = (root["health"] as? String) ?? "ready"
        if let issues = root["health_issues"] as? [[String: Any]] {
            state.healthIssues = issues.compactMap { $0["message"] as? String }
        }
        if let perms = root["permissions"] as? [String: Any] {
            state.screenRecording = perms["screen_recording"] as? Bool
            state.accessibility = perms["accessibility"] as? Bool
        }
        if let usb = root["usb"] as? [String: Any] {
            state.usbState = (usb["state"] as? String) ?? "stopped"
            state.usbMessage = (usb["message"] as? String) ?? ""
        }
        if let pairing = root["pairing"] as? [String: Any] {
            state.pairingPending = (pairing["pending"] as? Bool) ?? false
        }
        if let enc = root["encoder"] as? String, !enc.isEmpty {
            state.encoder = enc
        } else {
            state.encoder = fallbackEncoder
        }
        if let usbFlag = root["usb_transport"] as? String {
            let lowered = usbFlag.lowercased()
            state.usbEnabled = (lowered == "enabled" || lowered == "true" || lowered == "1")
        } else {
            state.usbEnabled = fallbackUSB
        }
        state.restartRequired = (root["restart_required"] as? Bool) ?? false
        state.displayAvailable = (root["display_available"] as? Bool) ?? false
        state.activeSessions = (root["active_sessions"] as? Int) ?? 0
        if let list = root["clients"] as? [[String: Any]] {
            state.clients = list.compactMap { item in
                guard let uuid = item["uuid"] as? String, !uuid.isEmpty else { return nil }
                let rawName = (item["name"] as? String) ?? ""
                return HecateClientInfo(
                    id: uuid,
                    name: rawName.isEmpty ? "iPad" : rawName,
                    connected: (item["connected"] as? Bool) ?? false,
                    displayReady: (item["display_ready"] as? Bool) ?? false,
                    displayInstance: (item["display_instance"] as? String) ?? "",
                    displayAvailable: (item["display_available"] as? Bool) ?? false,
                    desktopSizes: (item["desktop_sizes"] as? [String]) ?? [],
                    desktopSize: (item["desktop_size"] as? String) ?? "",
                    desktopSizeLive: (item["desktop_size_live"] as? Bool) ?? false
                )
            }
        }
        if let detail = root["active_sessions_detail"] as? [[String: Any]], let first = detail.first {
            state.activeSession = HecateActiveSession(
                sessionID: (first["session_id"] as? String) ?? "",
                encoder: (first["encoder"] as? String) ?? "",
                codec: (first["codec"] as? String) ?? "",
                width: (first["width"] as? Int) ?? 0,
                height: (first["height"] as? Int) ?? 0,
                fps: (first["target_fps"] as? Int) ?? 0
            )
        }
        return state
    }
}

public enum HecatePrivacyPane: String, Equatable {
    case screenRecording
    case accessibility
}

public enum HecateChange: Equatable {
    case setRunning(Bool)
    case restart
    case pair(pin: String, name: String)
    case connectDisplay(uuid: String, instance: String)
    case disconnect(uuid: String?)
    case unpair(uuid: String)
    case setEncoder(String)
    case setUSBEnabled(Bool)
    /// A HiDPI desktop size from the client's `desktopSizes`, kept by Hecate for its next connections.
    case setDesktopSize(uuid: String, size: String)
    case openPrivacy(HecatePrivacyPane)
}

public struct HecateError: Error, Equatable {
    public let message: String
    public init(_ message: String) { self.message = message }
}

/// User-session backend behind AppModel's Hecate controls. Methods run off the main thread
/// and invoke their completion callbacks on an arbitrary queue; AppModel moves updates onto
/// the UI queue through `deliver`.
public protocol HecateControlling: AnyObject {
    var onChange: (() -> Void)? { get set }
    func read(_ deliver: @escaping (HecateState) -> Void)
    func apply(_ change: HecateChange, done: @escaping (Result<Void, HecateError>) -> Void)
}

public enum HecateQuickControl: String {
    case primary = "hecate.primary"
    case encoder = "hecate.encoder"
    case desktopSize = "hecate.desktop-size"
}

/// "1366x1024" as the panel shows it, "1366 × 1024".
func hecateSizeTitle(_ size: String) -> String {
    size.replacingOccurrences(of: "x", with: " × ")
}

extension AppModel {
    /// Builds the Quick Panel's iPad Display module while Hecate is installed.
    var hecateQuickModule: QuickModule? {
        guard hecate.installed else { return nil }
        let primaryTitle: String
        let primaryValue: String
        let primaryOn: Bool
        if !hecate.running {
            primaryTitle = "iPad Display"
            primaryValue = "Off"
            primaryOn = false
        } else if hecate.isStreaming {
            primaryTitle = "iPad Display"
            if let s = hecate.activeSession, s.width > 0, s.height > 0 {
                primaryValue = "\(s.width)×\(s.height)"
            } else {
                primaryValue = "Extending"
            }
            primaryOn = true
        } else if let ready = hecate.readyClient {
            primaryTitle = "Extend to \(ready.name)"
            primaryValue = hecate.usbConnected ? "USB Ready" : "Ready"
            primaryOn = false
        } else {
            primaryTitle = "iPad Display"
            primaryValue = hecate.usbConnected ? "USB Connected" : "Ready"
            primaryOn = true
        }

        var noteText: String? = hecateError
        var noteProblem = hecateError != nil
        if noteText == nil, hecate.running, hecate.screenRecording == false {
            noteText = "Allow Screen Recording for Hecate in Privacy Settings."
            noteProblem = true
        } else if noteText == nil, hecate.running, hecate.accessibility == false {
            noteText = "Allow Accessibility for Hecate to enable keyboard and pointer input."
            noteProblem = false
        } else if noteText == nil, hecate.restartRequired {
            noteText = "Restart Hecate to apply saved encoder or USB settings."
            noteProblem = false
        }

        let primary = QuickControl(
            id: HecateQuickControl.primary.rawValue,
            setting: nil,
            title: primaryTitle,
            symbol: hecate.usbConnected ? "cable.connector" : "ipad.landscape",
            form: .toggle(on: primaryOn),
            enabled: true,
            value: primaryValue,
            note: noteText,
            problem: noteProblem,
            detail: "Start or stop Hecate, extend to a ready iPad, or disconnect an active display session."
        )

        let selectedEncoder = hecate.encoder == "software" ? "software" : "vaapi"
        let encoder = QuickControl(
            id: HecateQuickControl.encoder.rawValue,
            setting: nil,
            title: "Encoder",
            symbol: "cpu",
            form: .segments([
                QuickControl.Segment(id: "vaapi", title: "VA-API", unavailable: nil),
                QuickControl.Segment(id: "software", title: "Software", unavailable: nil),
            ], selected: selectedEncoder),
            enabled: true,
            value: selectedEncoder == "vaapi" ? "VA-API" : "Software",
            note: nil,
            problem: false,
            detail: "Choose hardware VA-API encoding or the software fallback."
        )

        var controls = [primary, encoder]
        if hecate.running, let client = hecate.desktopSizeClient {
            let sizes = client.desktopSizes
            let marks = sizes.enumerated().map { SliderScale.Landmark($0.offset, hecateSizeTitle($0.element)) }
            let scale = SliderScale(lo: 0, hi: sizes.count - 1, step: 1, landmarks: marks)
            let now = sizes.firstIndex(of: client.desktopSize)
            controls.append(QuickControl(
                id: HecateQuickControl.desktopSize.rawValue,
                setting: nil,
                title: "iPad desktop size",
                symbol: "textformat.size",
                form: .level(scale, value: now),
                enabled: true,
                value: now.map { scale.label($0) } ?? "Another size",
                note: client.desktopSizeLive ? nil : "Used from the next connection.",
                problem: false,
                detail: "Larger text with minus, more space with plus, then a tap on the size to use it. Hecate keeps "
                    + "the size for this iPad; System Settings → Displays lists the same sizes while it is connected.",
                confirmed: true
            ))
        }
        return QuickModule(id: "ipad", title: "iPad Display", symbol: "ipad.landscape",
                           pane: .ipad, controls: controls)
    }

    func hecateQuickToggle(_ on: Bool) {
        if !hecate.running {
            hecateApply(.setRunning(true))
        } else if hecate.isStreaming {
            hecateApply(.disconnect(uuid: nil))
        } else if let ready = hecate.readyClient {
            hecateApply(.connectDisplay(uuid: ready.id, instance: ready.displayInstance))
        } else {
            hecateApply(.setRunning(on))
        }
    }

    /// The confirmed desktop size, an index into the chosen client's sizes.
    func hecateQuickSetSize(_ index: Int) {
        guard let client = hecate.desktopSizeClient, client.desktopSizes.indices.contains(index),
              client.desktopSizes[index] != client.desktopSize else { return }
        hecateApply(.setDesktopSize(uuid: client.id, size: client.desktopSizes[index]))
    }

    func hecateQuickSelect(_ choice: String) {
        guard choice == "vaapi" || choice == "software", choice != hecate.encoder else { return }
        hecateApply(.setEncoder(choice))
    }
}
