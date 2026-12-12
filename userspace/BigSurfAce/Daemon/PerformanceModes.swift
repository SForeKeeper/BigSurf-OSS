// SPDX-License-Identifier: BSD-3-Clause
// The Performance pane's modes: the scheduler daemon's owner mode and
// the BigSurfPower engine's mode. Neither is a driver, so each stands in for
// one (as the Bluetooth bridge does in BridgeSettings.swift) and the engine's
// handlers, persistence and re-apply work unchanged. Nothing is written until
// the owner sets a value: the boot's modes (performance on AC) stay otherwise.
//
//  - bigsurf-schedd (userspace/BigSurfSched/bigsurf-schedd.cpp) answers
//    one request per connection on /var/run/bigsurf-schedd.sock (mode 0600,
//    root or its own uid): "mode\t<auto|performance|balanced|saver>\n" sets
//    the owner mode, which holds until `mode auto` or a daemon restart, and
//    "status\n" names it on the line "mode: <effective> (<owner|auto>; auto
//    <automatic>)". A reply starting with "error:" is a refusal. The daemon
//    also sets the engine's mode from its own (F2, Rules.hpp
//    powerModeFor), so while it runs the engine mode is its, not aced's.
//    Everyday boots do not start it (kern.bigsurf_sched.status daemon=none).
//  - kern.bigsurf_power.mode (kexts/BigSurfPower/BigSurfPower.cpp
//    engineModeSysctl, root write) takes performance, balanced or saver, stores
//    the request for the engine's next 1 s tick and answers EBUSY unless the
//    engine is dynamic, EINVAL for another word. The request shows at once as
//    `requested=` in kern.bigsurf_power.status; `mode=` follows at the tick.
//    Both OIDs are registered once the engine starts (on unless bsp-engine=0), five seconds after the kext loads.
//
// PerformanceBus answers the two class names: the scheduler while a root
// process runs at the daemon's installed path and its socket exists (registry
// ID = the pid), the engine while its status reads state=dynamic and the
// scheduler is absent. It checks again when /var/run changes (the daemon
// creates and unlinks its socket there) and when the daemon exits.
import Darwin
import Foundation

public enum PerformanceModes {
    public static let schedulerClass = "bigsurf-schedd"
    public static let engineClass = "BigSurfPower engine"
    /// The DriverService keys the two services take and read back.
    public static let schedulerModeKey = "SchedulerMode"
    public static let engineModeKey = "EngineMode"
    public static let schedulerPath = "/Library/Application Support/BigSurf/sched/bigsurf-schedd"
    public static let schedulerSocket = "/var/run/bigsurf-schedd.sock"
    public static let engineModeOID = "kern.bigsurf_power.mode"
    public static let engineStatusOID = "kern.bigsurf_power.status"
    /// What each one accepts (bigsurf-schedd command(), bsp::engine::parseMode).
    public static let schedulerModes: Set<String> = ["auto", "performance", "balanced", "saver"]
    public static let engineModes: Set<String> = ["performance", "balanced", "saver"]

    public static let schedulerAbsent = "bigsurf-schedd (org.bigsurf.schedd) is not running; everyday boots do not "
        + "start it (kern.bigsurf_sched.status daemon=none)."
    public static let engineAbsent = "The BigSurfPower engine takes a mode only while kern.bigsurf_power.status reads "
        + "state=dynamic and bigsurf-schedd is not running (the daemon sets the engine's mode from the scheduler mode)."

    /// The owner mode a `status` reply names: the effective mode when the
    /// owner set it, "auto" when the daemon chooses; nil without a mode line.
    public static func ownerMode(status: String) -> String? {
        guard let line = status.split(separator: "\n").first(where: { $0.hasPrefix("mode: ") }) else { return nil }
        let words = line.dropFirst("mode: ".count).split(separator: " ")
        guard words.count >= 2, words[1].hasPrefix("(") else { return nil }
        let effective = String(words[0])
        let source = words[1].dropFirst().prefix { $0 != ";" && $0 != ")" }
        switch source {
        case "owner": return schedulerModes.contains(effective) ? effective : nil
        case "auto": return "auto"
        default: return nil
        }
    }

    /// The boot argument that fixes the engine's mode for this boot: the first
    /// whole kern.bootargs token that is `bsp-mode=<anything>` or exactly
    /// `bsp-engine=0` (BigSurfPower.cpp reads both with lilu_get_boot_args).
    /// A measurement boot's explicit argument wins over the stored mode.
    public static func engineBootHold(bootArgs: String?) -> String? {
        guard let bootArgs else { return nil }
        for token in bootArgs.split(whereSeparator: { $0 == " " || $0 == "\t" || $0 == "\n" }) {
            if token.hasPrefix("bsp-mode=") || token == "bsp-engine=0" { return String(token) }
        }
        return nil
    }

    /// kern.bootargs does not change during a boot: read once.
    public static let liveEngineBootHold: String? = {
        guard case .text(let t) = LiveSystem().sysctlText("kern.bootargs") else { return nil }
        return engineBootHold(bootArgs: t)
    }()

    /// The engine's pending request when its state is dynamic, else nil.
    public static func engineRequest(status: String) -> String? {
        let f = Value.fields(status)
        guard f["state"] == "dynamic", let r = f["requested"], engineModes.contains(r) else { return nil }
        return r
    }
}

/// One request to bigsurf-schedd; nil when it is not reachable.
public protocol SchedulerTransport: AnyObject {
    func ask(_ line: String) -> String?
}

/// The daemon's socket, as bigsurf-sched's ask() uses it, with a time limit so
/// a stuck daemon cannot hold the engine queue.
public final class SchedulerSocket: SchedulerTransport {
    let path: String
    let timeout: Int
    public init(path: String = PerformanceModes.schedulerSocket, timeout: Int = 2) { self.path = path; self.timeout = timeout }

    public func ask(_ line: String) -> String? {
        var a = sockaddr_un()
        a.sun_family = sa_family_t(AF_UNIX)
        let bytes = Array(path.utf8)
        guard bytes.count < MemoryLayout.size(ofValue: a.sun_path) else { return nil }
        withUnsafeMutableBytes(of: &a.sun_path) { buffer in
            buffer.copyBytes(from: bytes)
            buffer[bytes.count] = 0
        }
        let fd = socket(AF_UNIX, SOCK_STREAM, 0)
        guard fd >= 0 else { return nil }
        defer { close(fd) }
        var tv = timeval(tv_sec: timeout, tv_usec: 0)
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))
        var one: Int32 = 1
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
        let connected = withUnsafePointer(to: &a) {
            $0.withMemoryRebound(to: sockaddr.self, capacity: 1) { connect(fd, $0, socklen_t(MemoryLayout<sockaddr_un>.size)) }
        }
        guard connected == 0 else { return nil }
        let request = Array((line + "\n").utf8)
        var at = 0
        while at < request.count {
            let n = request[at...].withUnsafeBytes { write(fd, $0.baseAddress, $0.count) }
            guard n > 0 else { return nil }
            at += n
        }
        shutdown(fd, SHUT_WR)
        var reply = Data()
        var buffer = [UInt8](repeating: 0, count: 4096)
        while true {
            let n = read(fd, &buffer, buffer.count)
            if n < 0 { return nil }
            if n == 0 { break }
            reply.append(contentsOf: buffer[0..<n])
            if reply.count > 1 << 20 { return nil }
        }
        return String(decoding: reply, as: UTF8.self)
    }
}

/// The running bigsurf-schedd as a DriverService.
public final class SchedulerService: DriverService {
    public let pid: pid_t
    public var registryID: UInt64 { UInt64(UInt32(bitPattern: pid)) }
    let transport: SchedulerTransport

    public init(pid: pid_t, transport: SchedulerTransport) { self.pid = pid; self.transport = transport }

    /// One SchedulerMode string. NotReady when the daemon does not answer
    /// (between its bind and listen, or busy); BadArgument for its refusal.
    public func setProperties(_ properties: [String: Any]) -> Int32 {
        guard properties.count == 1, let mode = properties[PerformanceModes.schedulerModeKey] as? String,
              PerformanceModes.schedulerModes.contains(mode) else { return IOReturnCode.badArgument }
        guard let reply = transport.ask("mode\t" + mode) else { return IOReturnCode.notReady }
        return reply.hasPrefix("error:") ? IOReturnCode.badArgument : IOReturnCode.success
    }

    public func property(_ key: String) -> Any? {
        guard key == PerformanceModes.schedulerModeKey, let status = transport.ask("status") else { return nil }
        return PerformanceModes.ownerMode(status: status)
    }
}

/// The BigSurfPower engine's mode sysctl as a DriverService.
public final class EngineService: DriverService {
    public let registryID: UInt64 = 1
    let system: SystemReader
    /// Writes `kern.bigsurf_power.mode`; 0 or the errno.
    let write: (String) -> Int32

    public init(system: SystemReader, write: @escaping (String) -> Int32 = EngineService.liveWrite) {
        self.system = system; self.write = write
    }

    public static func liveWrite(_ mode: String) -> Int32 {
        var bytes = Array(mode.utf8)
        return sysctlbyname(PerformanceModes.engineModeOID, nil, nil, &bytes, bytes.count) == 0 ? 0 : errno
    }

    /// One EngineMode string, as the sysctl answers it.
    public func setProperties(_ properties: [String: Any]) -> Int32 {
        guard properties.count == 1, let mode = properties[PerformanceModes.engineModeKey] as? String,
              PerformanceModes.engineModes.contains(mode) else { return IOReturnCode.badArgument }
        switch write(mode) {
        case 0: return IOReturnCode.success
        case EBUSY: return IOReturnCode.busy
        case EINVAL: return IOReturnCode.badArgument
        case EPERM, EACCES: return IOReturnCode.notPrivileged
        case ENOENT: return IOReturnCode.noDevice
        default: return IOReturnCode.error
        }
    }

    public func property(_ key: String) -> Any? {
        guard key == PerformanceModes.engineModeKey, case .text(let t) = system.sysctlText(PerformanceModes.engineStatusOID)
        else { return nil }
        return PerformanceModes.engineRequest(status: t)
    }
}

public final class PerformanceBus: DriverBus {
    let inner: DriverBus
    let table: ProcessTable
    let system: SystemReader
    let path: String, socket: String, directory: String
    let transport: SchedulerTransport
    let engineWrite: (String) -> Int32
    /// Seconds after which an engine that is not up yet is looked for again
    /// (its OIDs appear five seconds after the kext loads).
    let engineRetries: [Double]

    public init(inner: DriverBus, table: ProcessTable = LiveProcessTable(), system: SystemReader = LiveSystem(),
                path: String = PerformanceModes.schedulerPath, socket: String = PerformanceModes.schedulerSocket,
                directory: String = "/var/run", transport: SchedulerTransport? = nil,
                engineWrite: @escaping (String) -> Int32 = EngineService.liveWrite,
                engineRetries: [Double] = [1, 2, 4, 8, 16, 30]) {
        self.inner = inner; self.table = table; self.system = system; self.path = path; self.socket = socket
        self.directory = directory; self.transport = transport ?? SchedulerSocket(path: socket)
        self.engineWrite = engineWrite; self.engineRetries = engineRetries
    }

    struct Client { let arrived: (DriverService) -> Void; let departed: (UInt64) -> Void }

    /// Both watches share one tracker on the engine queue.
    final class Tracker {
        let bus: PerformanceBus
        let queue: DispatchQueue
        var clients: [String: [Client]] = [:]
        var scheduler: SchedulerService?
        var engine: EngineService?
        var exit: DispatchSourceProcess?
        var directorySource: DispatchSourceFileSystemObject?
        var engineAttempt = 0

        init(bus: PerformanceBus, queue: DispatchQueue) { self.bus = bus; self.queue = queue }

        func start() {
            let fd = open(bus.directory, O_EVTONLY)
            if fd >= 0 {
                let source = DispatchSource.makeFileSystemObjectSource(fileDescriptor: fd, eventMask: .write, queue: queue)
                source.setEventHandler { [weak self] in self?.check() }
                source.setCancelHandler { close(fd) }
                source.resume()
                directorySource = source
            }
        }

        func runningScheduler() -> pid_t? {
            guard FileManager.default.fileExists(atPath: bus.socket) else { return nil }
            return bus.table.processes(atPath: bus.path).first { $0.uid == 0 }?.pid
        }

        func engineUp() -> Bool {
            guard case .text(let t) = bus.system.sysctlText(PerformanceModes.engineStatusOID) else { return false }
            return Value.fields(t)["state"] == "dynamic"
        }

        func send(_ className: String, arrived service: DriverService) {
            for c in clients[className] ?? [] { c.arrived(service) }
        }
        func send(_ className: String, departed id: UInt64) {
            for c in clients[className] ?? [] { c.departed(id) }
        }

        func check() {
            let pid = runningScheduler()
            if let s = scheduler, s.pid != pid {
                exit?.cancel(); exit = nil; scheduler = nil
                send(PerformanceModes.schedulerClass, departed: s.registryID)
            }
            if scheduler == nil, let pid {
                let s = SchedulerService(pid: pid, transport: bus.transport)
                scheduler = s
                let source = DispatchSource.makeProcessSource(identifier: pid, eventMask: .exit, queue: queue)
                source.setEventHandler { [weak self] in self?.check() }
                source.resume()
                exit = source
                send(PerformanceModes.schedulerClass, arrived: s)
                // Exited between the lookup and the source: the source may not fire.
                if kill(pid, 0) != 0 && errno == ESRCH { check(); return }
            }
            let up = scheduler == nil && engineUp()
            if let e = engine, !up {
                engine = nil
                send(PerformanceModes.engineClass, departed: e.registryID)
            } else if engine == nil && up {
                let e = EngineService(system: bus.system, write: bus.engineWrite)
                engine = e
                send(PerformanceModes.engineClass, arrived: e)
            }
            if engine == nil && scheduler == nil && engineAttempt < bus.engineRetries.count {
                let delay = bus.engineRetries[engineAttempt]
                engineAttempt += 1
                queue.asyncAfter(deadline: .now() + delay) { [weak self] in self?.check() }
            }
        }
    }

    var tracker: Tracker?

    public func watch(className: String, queue: DispatchQueue, arrived: @escaping (DriverService) -> Void,
                      departed: @escaping (UInt64) -> Void) -> Bool {
        guard className == PerformanceModes.schedulerClass || className == PerformanceModes.engineClass else {
            return inner.watch(className: className, queue: queue, arrived: arrived, departed: departed)
        }
        let t: Tracker
        if let tracker { t = tracker } else { t = Tracker(bus: self, queue: queue); tracker = t; t.start() }
        precondition(t.queue === queue, "both performance watches run on the engine queue")
        queue.async {
            t.clients[className, default: []].append(Client(arrived: arrived, departed: departed))
            if className == PerformanceModes.schedulerClass, let s = t.scheduler { arrived(s) }
            if className == PerformanceModes.engineClass, let e = t.engine { arrived(e) }
            t.check()
        }
        return true
    }
}
