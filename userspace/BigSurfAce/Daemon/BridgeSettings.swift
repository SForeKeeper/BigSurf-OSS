// SPDX-License-Identifier: BSD-3-Clause
// The Bluetooth bridge's settings. bigsurf-btusb
// (userspace/BigSurfBluetooth/usb/BTUSBFlexHID.m) reads the Bool
// FlexAutomaticPairing from the any-user, any-host preferences of
// org.bigsurf.bluetooth (/Library/Preferences/org.bigsurf.bluetooth.plist;
// absent is on) when its Flex watcher starts and again on the Darwin
// notification org.bigsurf.bluetooth.settings. It publishes the value it uses
// as the notify state of org.bigsurf.bluetooth.flex-automatic-pairing:
// pid << 32 | 2 | on, and 0 when the watcher stops, posting the name after
// each change.
//
// BridgeBus answers the class name `BridgeSettings.className`: one instance
// (registry ID = the pid) while that state names a running root process at
// the bridge's installed path. It departs when the state goes to 0, names
// another pid, or the process exits. BridgeService writes the preference,
// posts the notification and waits for the bridge to publish the new value,
// so the readback is the bridge's own.
import Darwin
import Foundation
import notify

public enum BridgeSettings {
    public static let className = "bigsurf-btusb"
    public static let domain = "org.bigsurf.bluetooth"
    public static let notification = "org.bigsurf.bluetooth.settings"
    public static let automaticPairingKey = "FlexAutomaticPairing"
    public static let automaticPairingState = "org.bigsurf.bluetooth.flex-automatic-pairing"
    public static let notRunning = "The Bluetooth bridge (bigsurf-btusb, org.bigsurf.bluetooth) is not running."

    /// The pid and value a state names, or nil for 0 or a state without the published bit.
    public static func decode(_ state: UInt64) -> (pid: pid_t, on: Bool)? {
        guard state & 2 != 0, state >> 32 != 0, state >> 32 <= UInt64(Int32.max) else { return nil }
        return (pid_t(state >> 32), state & 1 != 0)
    }
}

/// Reads a notify name's state through one registration.
public final class NotifyState {
    let name: String
    private var token: Int32 = NOTIFY_TOKEN_INVALID
    public init(_ name: String) { self.name = name }
    deinit { if token != NOTIFY_TOKEN_INVALID { notify_cancel(token) } }

    public func read() -> UInt64 {
        if token == NOTIFY_TOKEN_INVALID, notify_register_check(name, &token) != UInt32(NOTIFY_STATUS_OK) {
            token = NOTIFY_TOKEN_INVALID
            return 0
        }
        var state: UInt64 = 0
        return notify_get_state(token, &state) == UInt32(NOTIFY_STATUS_OK) ? state : 0
    }
}

/// The running bridge as a DriverService.
public final class BridgeService: DriverService {
    public let pid: pid_t
    public var registryID: UInt64 { UInt64(UInt32(bitPattern: pid)) }
    let preferences: DriverService
    let state: () -> UInt64
    let timeout: Double

    public init(pid: pid_t, preferences: DriverService, state: @escaping () -> UInt64, timeout: Double = 2) {
        self.pid = pid; self.preferences = preferences; self.state = state; self.timeout = timeout
    }

    /// The value this bridge publishes now.
    func published() -> Bool? {
        guard let s = BridgeSettings.decode(state()), s.pid == pid else { return nil }
        return s.on
    }

    /// One Bool FlexAutomaticPairing. Success once the bridge publishes it;
    /// NotReady when it has not within `timeout` (the preference stays written
    /// and the bridge reads it when it next starts); NoDevice when it stopped.
    public func setProperties(_ properties: [String: Any]) -> Int32 {
        guard properties.count == 1, let on = properties[BridgeSettings.automaticPairingKey] as? Bool
        else { return IOReturnCode.badArgument }
        let written = preferences.setProperties(properties)
        guard written == IOReturnCode.success else { return written }
        let deadline = Date().addingTimeInterval(timeout)
        while true {
            let s = BridgeSettings.decode(state())
            if let s, s.pid == pid, s.on == on { return IOReturnCode.success }
            if s?.pid != pid { return IOReturnCode.noDevice }
            if Date() >= deadline { return IOReturnCode.notReady }
            usleep(5000)
        }
    }

    public func property(_ key: String) -> Any? {
        key == BridgeSettings.automaticPairingKey ? published() : nil
    }
}

public final class BridgeBus: DriverBus {
    let inner: DriverBus
    let table: ProcessTable
    let stateName: String
    let preferences: () -> DriverService
    let path: String
    let timeout: Double

    public init(inner: DriverBus, table: ProcessTable = LiveProcessTable(), path: String = ActionRunner.bridgePath,
                stateName: String = BridgeSettings.automaticPairingState,
                preferences: @escaping () -> DriverService = {
                    AgentPreferences(domain: BridgeSettings.domain, notification: BridgeSettings.notification)
                },
                timeout: Double = 2) {
        self.inner = inner; self.table = table; self.path = path; self.stateName = stateName
        self.preferences = preferences; self.timeout = timeout
    }

    /// One watch of the bridge; everything runs on the watch's queue.
    final class Watch {
        let bus: BridgeBus
        let queue: DispatchQueue
        let arrived: (DriverService) -> Void, departed: (UInt64) -> Void
        let reader: NotifyState
        var token: Int32 = NOTIFY_TOKEN_INVALID
        var current: BridgeService?
        var exit: DispatchSourceProcess?

        init(bus: BridgeBus, queue: DispatchQueue, arrived: @escaping (DriverService) -> Void,
             departed: @escaping (UInt64) -> Void) {
            self.bus = bus; self.queue = queue; self.arrived = arrived; self.departed = departed
            reader = NotifyState(bus.stateName)
        }

        /// The bridge the state names, if it is a root process at the installed path.
        func named() -> pid_t? {
            guard let s = BridgeSettings.decode(reader.read()) else { return nil }
            return bus.table.processes(atPath: bus.path).contains { $0.pid == s.pid && $0.uid == 0 } ? s.pid : nil
        }

        func check() {
            let pid = named()
            if let c = current, c.pid == pid { return }
            if let c = current {
                exit?.cancel(); exit = nil; current = nil
                departed(c.registryID)
            }
            guard let pid else { return }
            let reader = self.reader
            let service = BridgeService(pid: pid, preferences: bus.preferences(), state: { reader.read() },
                                        timeout: bus.timeout)
            current = service
            let source = DispatchSource.makeProcessSource(identifier: pid, eventMask: .exit, queue: queue)
            source.setEventHandler { [weak self] in self?.check() }
            source.resume()
            exit = source
            arrived(service)
            // Exited between the lookup and the source: the source may not fire.
            if kill(pid, 0) != 0 && errno == ESRCH { check() }
        }
    }

    var watches: [Watch] = []

    public func watch(className: String, queue: DispatchQueue, arrived: @escaping (DriverService) -> Void,
                      departed: @escaping (UInt64) -> Void) -> Bool {
        guard className == BridgeSettings.className else {
            return inner.watch(className: className, queue: queue, arrived: arrived, departed: departed)
        }
        let w = Watch(bus: self, queue: queue, arrived: arrived, departed: departed)
        let status = notify_register_dispatch(stateName, &w.token, queue) { [weak w] _ in w?.check() }
        guard status == UInt32(NOTIFY_STATUS_OK) else { return false }
        watches.append(w)
        queue.async { w.check() }
        return true
    }
}
