// SPDX-License-Identifier: BSD-3-Clause
// The driver side of aced: watching for a driver class to be published or
// terminated, and writing whitelisted properties with setProperties. IOKitBus
// is the real one; host tests use a double with the same contract.
import Foundation
import IOKit
import notify

/// IOReturn values aced distinguishes (IOKit/IOReturn.h; the macros do not import into Swift).
public enum IOReturnCode {
    static func code(_ v: UInt32) -> Int32 { Int32(bitPattern: v) }
    public static let success: Int32 = 0
    public static let error = code(0xE000_02BC)
    public static let noDevice = code(0xE000_02C0)
    public static let notPrivileged = code(0xE000_02C1)
    public static let badArgument = code(0xE000_02C2)
    public static let unsupported = code(0xE000_02C7)
    public static let ioError = code(0xE000_02CA)
    public static let busy = code(0xE000_02D5)
    public static let notReady = code(0xE000_02D8)
    public static let notPermitted = code(0xE000_02E2)

    public static func name(_ c: Int32) -> String {
        let names: [Int32: String] = [success: "success", error: "error", noDevice: "no-device",
                                      notPrivileged: "not-privileged", badArgument: "bad-argument",
                                      unsupported: "unsupported", ioError: "io-error", busy: "busy",
                                      notReady: "not-ready", notPermitted: "not-permitted"]
        return names[c] ?? String(format: "0x%08x", UInt32(bitPattern: c))
    }
}

public protocol DriverService: AnyObject {
    /// The registry entry ID: a new instance (reload, reattach, swap) has a new one.
    var registryID: UInt64 { get }
    func setProperties(_ properties: [String: Any]) -> Int32
    func property(_ key: String) -> Any?
}

public protocol DriverBus: AnyObject {
    /// Delivers every instance of `className` present now and every later
    /// publication (including re-publication of the same registry ID) to
    /// `arrived`, and each termination to `departed`, all on `queue`.
    /// Returns false when the watch could not be installed.
    func watch(className: String, queue: DispatchQueue, arrived: @escaping (DriverService) -> Void,
               departed: @escaping (UInt64) -> Void) -> Bool
}

final class IOKitService: DriverService {
    let service: io_service_t
    let registryID: UInt64
    init(_ service: io_service_t) {
        self.service = service
        var id: UInt64 = 0
        IORegistryEntryGetRegistryEntryID(service, &id)
        registryID = id
    }
    deinit { IOObjectRelease(service) }
    func setProperties(_ properties: [String: Any]) -> Int32 {
        IORegistryEntrySetCFProperties(service, properties as CFDictionary)
    }
    func property(_ key: String) -> Any? {
        IORegistryEntryCreateCFProperty(service, key as CFString, kCFAllocatorDefault, 0)?.takeRetainedValue()
    }
}

public final class IOKitBus: DriverBus {
    final class Watch {
        let arrived: (DriverService) -> Void
        let departed: (UInt64) -> Void
        var matched: io_iterator_t = 0
        var terminated: io_iterator_t = 0
        init(arrived: @escaping (DriverService) -> Void, departed: @escaping (UInt64) -> Void) {
            self.arrived = arrived; self.departed = departed
        }
        func drainMatched() {
            while case let s = IOIteratorNext(matched), s != 0 { arrived(IOKitService(s)) }
        }
        func drainTerminated() {
            while case let s = IOIteratorNext(terminated), s != 0 {
                var id: UInt64 = 0
                IORegistryEntryGetRegistryEntryID(s, &id)
                IOObjectRelease(s)
                departed(id)
            }
        }
    }

    private var port: IONotificationPortRef?
    private var watches: [Watch] = []

    public init() {}

    public func watch(className: String, queue: DispatchQueue, arrived: @escaping (DriverService) -> Void,
                      departed: @escaping (UInt64) -> Void) -> Bool {
        if port == nil {
            port = IONotificationPortCreate(kIOMainPortDefault)
            guard let port else { return false }
            IONotificationPortSetDispatchQueue(port, queue)
        }
        let w = Watch(arrived: arrived, departed: departed)
        let context = Unmanaged.passUnretained(w).toOpaque()
        let onMatch: IOServiceMatchingCallback = { ref, _ in
            Unmanaged<Watch>.fromOpaque(ref!).takeUnretainedValue().drainMatched()
        }
        let onTerminate: IOServiceMatchingCallback = { ref, _ in
            Unmanaged<Watch>.fromOpaque(ref!).takeUnretainedValue().drainTerminated()
        }
        // Each call consumes its matching dictionary.
        func matching() -> CFMutableDictionary { IOServiceMatching(className) }
        // One matched watch covers both initial discovery and registerService
        // re-publications (SAMTelemetry republishes after a hub Ready). A
        // first-match watch misses those; adding both would apply twice at start.
        guard IOServiceAddMatchingNotification(port, kIOTerminatedNotification, matching(),
                                               onTerminate, context, &w.terminated) == KERN_SUCCESS,
              IOServiceAddMatchingNotification(port, kIOMatchedNotification, matching(),
                                               onMatch, context, &w.matched) == KERN_SUCCESS
        else { return false }
        watches.append(w)
        // Draining arms the notifications and reports the instances already present.
        queue.async { w.drainTerminated(); w.drainMatched() }
        return true
    }
}

/// A per-user agent's switches, kept in a preferences domain the agent reads
/// (CFPreferencesCopyAppValue searches the any-user domain after the user's
/// own). aced runs as root, so it writes the any-user, any-host domain:
/// /Library/Preferences/<domain>.plist. Not a driver: it stands in for one so
/// the engine's handlers, persistence and re-apply work unchanged.
public final class AgentPreferences: DriverService {
    /// The class name the handler watches; AgentBus answers it.
    public static let touchKeyboardClass = "bigsurf-touch-keyboard"
    public static let touchKeyboardDomain = "org.bigsurf.touch-keyboard"
    public static let touchKeyboardLaunchAgent = "/Library/LaunchAgents/org.bigsurf.touch-keyboard.plist"
    /// Posted after each write: the agent re-reads its preferences at once, not at its 3 s poll.
    public static let touchKeyboardNotification = "org.bigsurf.touch-keyboard.settings"
    /// Bool; absent or true: the agent shows the keyboard as describes; false: it never shows it.
    public static let onscreenKeyboardKey = "OnscreenKeyboard"
    /// String; absent or "auto": the agent sets TouchProfile from VoiceOver and the front app; "off": it leaves it alone.
    public static let accessibilityProfileKey = "TouchAccessibilityProfile"
    /// Array of bundle IDs; the agent selects TouchProfile "raw" while one of them is in front.
    public static let rawTouchAppsKey = "RawTouchApps"
    /// Bools, absent = false: the agent's scroll event tap inverts the
    /// scroll events of that device kind relative to the system's Natural
    /// scrolling switch (com.apple.swipescrolldirection).
    public static let scrollInvertMouseKey = "ScrollInvertMouse"
    public static let scrollInvertTouchpadKey = "ScrollInvertTouchpad"
    public static let scrollInvertTouchscreenKey = "ScrollInvertTouchscreen"

    /// bigsurf-pen-session (drivers/LPSS/HID/Session/PenSession.cpp loadSettings,
    /// PenSettings.hpp): it reads these at start and again on `penSessionNotification`.
    public static let penSessionClass = "bigsurf-pen-session"
    public static let penSessionDomain = "org.bigsurf.pen-session"
    public static let penSessionLaunchAgent = "/Library/LaunchAgents/org.bigsurf.pen-session.plist"
    public static let penSessionNotification = "org.bigsurf.pen-session.settings"
    /// String "soft", "linear" (absent), "firm" or "custom".
    public static let penPressureCurveKey = "PenPressureCurve"
    /// four numbers x1, y1, x2, y2 in 0..1: the custom curve's control points.
    public static let penPressureCurvePointsKey = "PenPressureCurvePoints"
    /// String "right-click" (absent), "middle-click", "eraser" or "none".
    public static let penBarrelButtonKey = "PenBarrelButton"
    /// String "erase" (absent), "undo" or "none".
    public static let penEraserKey = "PenEraser"
    /// Bools, absent = on.
    public static let penTiltKey = "PenTilt"
    public static let penHoverCursorKey = "PenHoverCursor"

    public let registryID: UInt64
    let domain: CFString, user: CFString, host: CFString
    /// A Darwin notification posted after each successful write, for an agent
    /// that applies its preferences on change rather than on its next use.
    let notification: String?

    public init(domain: String, registryID: UInt64 = 1, user: CFString = kCFPreferencesAnyUser,
                host: CFString = kCFPreferencesAnyHost, notification: String? = nil) {
        self.domain = domain as CFString; self.registryID = registryID; self.user = user; self.host = host
        self.notification = notification
    }

    public func setProperties(_ properties: [String: Any]) -> Int32 {
        for (key, value) in properties {
            guard let v = value as? NSObject, PropertyListSerialization.propertyList(v, isValidFor: .binary)
            else { return IOReturnCode.badArgument }
            CFPreferencesSetValue(key as CFString, v as CFPropertyList, domain, user, host)
        }
        guard CFPreferencesSynchronize(domain, user, host) else { return IOReturnCode.ioError }
        if let notification { notify_post(notification) }
        return IOReturnCode.success
    }

    public func property(_ key: String) -> Any? {
        CFPreferencesCopyValue(key as CFString, domain, user, host)
    }

    /// Removes `key` (tests and uninstall).
    public func remove(_ key: String) {
        CFPreferencesSetValue(key as CFString, nil, domain, user, host)
        CFPreferencesSynchronize(domain, user, host)
    }
}

/// Routes agent class names to their preference services and every other
/// class to `drivers`. An agent counts as present when its LaunchAgent plist
/// is installed when the watch starts; installing or removing the agent takes
/// an aced restart, as the provisioning does.
public final class AgentBus: DriverBus {
    public struct Agent {
        public let launchAgentPath: String
        public let service: () -> DriverService
        public init(launchAgentPath: String, service: @escaping () -> DriverService) {
            self.launchAgentPath = launchAgentPath; self.service = service
        }
    }
    let drivers: DriverBus
    let agents: [String: Agent]

    public static let standardAgents: [String: Agent] = [
        AgentPreferences.touchKeyboardClass: Agent(launchAgentPath: AgentPreferences.touchKeyboardLaunchAgent,
                                                   service: { AgentPreferences(domain: AgentPreferences.touchKeyboardDomain,
                                                                               notification: AgentPreferences.touchKeyboardNotification) }),
        AgentPreferences.penSessionClass: Agent(launchAgentPath: AgentPreferences.penSessionLaunchAgent,
                                                service: { AgentPreferences(domain: AgentPreferences.penSessionDomain,
                                                                            notification: AgentPreferences.penSessionNotification) }),
        // the app's own shortcut preference (FieldRecorder.swift Handlers.fieldMarkHotkey).
        AgentPreferences.aceAppClass: Agent(launchAgentPath: AgentPreferences.aceAppLaunchAgent,
                                            service: { AgentPreferences(domain: FieldHotKey.preferenceDomain,
                                                                        notification: FieldHotKey.notification) }),
    ]

    public init(drivers: DriverBus, agents: [String: Agent] = AgentBus.standardAgents) {
        self.drivers = drivers; self.agents = agents
    }

    public func watch(className: String, queue: DispatchQueue, arrived: @escaping (DriverService) -> Void,
                      departed: @escaping (UInt64) -> Void) -> Bool {
        guard let agent = agents[className] else {
            return drivers.watch(className: className, queue: queue, arrived: arrived, departed: departed)
        }
        if FileManager.default.fileExists(atPath: agent.launchAgentPath) {
            let service = agent.service()
            queue.async { arrived(service) }
        }
        return true
    }
}
