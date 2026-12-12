// SPDX-License-Identifier: BSD-3-Clause
// Switch 2 Pro Controller daemon bridge for aced. bigsurf-switch2 reads its
// settings from the any-user, any-host preferences of org.bigsurf.switch2
// (/Library/Preferences/org.bigsurf.switch2.plist) at start and on the Darwin
// notification org.bigsurf.switch2.settings, and publishes its live state in
// the notify state of org.bigsurf.switch2.state (Switch2Settings.decodeState).
//
// Switch2Bus answers Switch2Settings.className with one Switch2Service
// (registryID = pid) while that notify state names a running root process at
// Switch2Settings.binaryPath, and departs it when the state clears, changes
// pid, or the process exits.
import Darwin
import Foundation
import notify

/// The running bigsurf-switch2 daemon represented as a DriverService.
public final class Switch2Service: DriverService {
    public let pid: pid_t
    public var registryID: UInt64 { UInt64(UInt32(bitPattern: pid)) }
    private let preferences: DriverService
    private let state: () -> UInt64

    public init(pid: pid_t, preferences: DriverService, state: @escaping () -> UInt64) {
        self.pid = pid
        self.preferences = preferences
        self.state = state
    }

    private var isAlive: Bool {
        Switch2Settings.decodeState(state())?.pid == pid
    }

    public func setProperties(_ properties: [String: Any]) -> Int32 {
        guard isAlive else { return IOReturnCode.noDevice }
        return preferences.setProperties(properties)
    }

    public func property(_ key: String) -> Any? {
        guard isAlive else { return nil }
        return preferences.property(key)
    }
}

/// Watches org.bigsurf.switch2.state and ProcessTable to publish Switch2Service
/// instances to Engine while bigsurf-switch2 is running as root.
public final class Switch2Bus: DriverBus {
    let inner: DriverBus
    let table: ProcessTable
    let stateName: String
    let preferences: () -> DriverService
    let path: String

    public init(inner: DriverBus, table: ProcessTable = LiveProcessTable(),
                path: String = Switch2Settings.binaryPath,
                stateName: String = Switch2Settings.stateNotification,
                preferences: @escaping () -> DriverService = {
                    AgentPreferences(domain: Switch2Settings.domain,
                                     notification: Switch2Settings.settingsNotification)
                }) {
        self.inner = inner
        self.table = table
        self.path = path
        self.stateName = stateName
        self.preferences = preferences
    }

    /// One watch of bigsurf-switch2; all state mutations run on `queue`.
    final class Watch {
        let bus: Switch2Bus
        let queue: DispatchQueue
        let arrived: (DriverService) -> Void
        let departed: (UInt64) -> Void
        let reader: NotifyState
        var token: Int32 = NOTIFY_TOKEN_INVALID
        var current: Switch2Service?
        var exit: DispatchSourceProcess?

        init(bus: Switch2Bus, queue: DispatchQueue,
             arrived: @escaping (DriverService) -> Void,
             departed: @escaping (UInt64) -> Void) {
            self.bus = bus
            self.queue = queue
            self.arrived = arrived
            self.departed = departed
            self.reader = NotifyState(bus.stateName)
        }

        deinit {
            if token != NOTIFY_TOKEN_INVALID { notify_cancel(token) }
            exit?.cancel()
        }

        /// Returns the pid named by org.bigsurf.switch2.state when a root
        /// process at `bus.path` owns that pid.
        func named() -> pid_t? {
            guard let s = Switch2Settings.decodeState(reader.read()) else { return nil }
            return bus.table.processes(atPath: bus.path).contains { $0.pid == s.pid && $0.uid == 0 } ? s.pid : nil
        }

        func check() {
            let pid = named()
            if let c = current, c.pid == pid { return }
            if let c = current {
                exit?.cancel()
                exit = nil
                current = nil
                departed(c.registryID)
            }
            guard let pid else { return }
            let reader = self.reader
            let service = Switch2Service(pid: pid, preferences: bus.preferences(), state: { reader.read() })
            current = service
            let source = DispatchSource.makeProcessSource(identifier: pid, eventMask: .exit, queue: queue)
            source.setEventHandler { [weak self] in self?.check() }
            source.resume()
            exit = source
            arrived(service)
            // Process may have exited between the table lookup and attaching the dispatch source.
            if kill(pid, 0) != 0 && errno == ESRCH { check() }
        }
    }

    private var watches: [Watch] = []

    public func watch(className: String, queue: DispatchQueue,
                      arrived: @escaping (DriverService) -> Void,
                      departed: @escaping (UInt64) -> Void) -> Bool {
        guard className == Switch2Settings.className else {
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
