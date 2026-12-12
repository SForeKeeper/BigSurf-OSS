// SPDX-License-Identifier: BSD-3-Clause
// aced's one-shot actions:
//  - keyboard.flex-repair sends SIGUSR1 to the Bluetooth bridge
//    (userspace/BigSurfBluetooth/usb/BTUSBFlexHID.m btusb_flex_hid_start),
//    which marks the Flex keyboard's recorded bond stale and re-runs the
//    pairing exchange when the keyboard is attached (Bond
//    state). The bridge sets SIGUSR1 to SIG_IGN and takes it through a
//    dispatch source only once its Flex watcher is running; before that, and
//    in a bridge started without one, SIGUSR1 has its default action and ends
//    the process. So aced signals only a root process at the installed path
//    whose SIGUSR1 is ignored or caught (kinfo_proc p_sigignore/p_sigcatch,
//    xnu bsd/kern/kern_sysctl.c fill_user64_externproc), and looks it up again
//    right before the signal.
//  - field.mark and field.annotate forward one line to the field
//    recorder (FieldRecorder.swift) and return its run name.
//  - system.power-setting writes macOS's Low Power Mode or "dim on
//    battery" for a power source with pmset(1), the system's own tool for
//    powerd's preferences, which only root may write (Shared/SystemPower.swift).
//    aced stores nothing: the setting stays powerd's, and the app reads it back.
//  - system.lock-time sets one of the quick panel's lock-time presets
//    (Shared/LockTime.swift) through LockTimeWriter; likewise stored nowhere.
import Darwin
import Foundation

public struct ProcessEntry: Equatable {
    public var pid: pid_t
    public var uid: uid_t
    /// Signal masks, bit (n - 1) for signal n.
    public var ignored: UInt32
    public var caught: UInt32
    public init(pid: pid_t, uid: uid_t, ignored: UInt32, caught: UInt32) {
        self.pid = pid; self.uid = uid; self.ignored = ignored; self.caught = caught
    }
    public func handles(_ signal: Int32) -> Bool { (ignored | caught) & (UInt32(1) << UInt32(signal - 1)) != 0 }
}

public protocol ProcessTable: AnyObject {
    /// Running processes whose executable is `path`.
    func processes(atPath path: String) -> [ProcessEntry]
    /// 0, or the errno of kill(2).
    func signal(_ pid: pid_t, _ signal: Int32) -> Int32
}

public final class LiveProcessTable: ProcessTable {
    public init() {}

    public func processes(atPath path: String) -> [ProcessEntry] {
        let count = proc_listallpids(nil, 0)
        guard count > 0 else { return [] }
        var pids = [pid_t](repeating: 0, count: Int(count) + 64)
        let got = pids.withUnsafeMutableBytes { proc_listallpids($0.baseAddress, Int32($0.count)) }
        guard got > 0 else { return [] }
        var found: [ProcessEntry] = []
        var buffer = [CChar](repeating: 0, count: 4 * Int(MAXPATHLEN))  // PROC_PIDPATHINFO_MAXSIZE
        for pid in pids.prefix(Int(got)) where pid > 0 {
            guard proc_pidpath(pid, &buffer, UInt32(buffer.count)) > 0, String(cString: buffer) == path else { continue }
            var info = kinfo_proc()
            var size = MemoryLayout<kinfo_proc>.stride
            var mib: [Int32] = [CTL_KERN, KERN_PROC, KERN_PROC_PID, pid]
            guard sysctl(&mib, 4, &info, &size, nil, 0) == 0, size == MemoryLayout<kinfo_proc>.stride,
                  info.kp_proc.p_pid == pid else { continue }
            found.append(ProcessEntry(pid: pid, uid: info.kp_eproc.e_ucred.cr_uid,
                                      ignored: info.kp_proc.p_sigignore, caught: info.kp_proc.p_sigcatch))
        }
        return found
    }

    public func signal(_ pid: pid_t, _ signal: Int32) -> Int32 { kill(pid, signal) == 0 ? 0 : errno }
}

/// Writes one of macOS's battery settings for one power source.
public protocol SystemPowerWriter: AnyObject {
    /// nil when the system took the value, else why it did not. Blocks until the write is over.
    func write(_ write: SystemPower.Write) -> String?
}

/// pmset(1) as root: `pmset -b lowpowermode 1`. Not IOPMSetPMPreferences directly, so the write is
/// whatever this macOS's own tool does for the setting.
public final class PmsetPowerWriter: SystemPowerWriter {
    public static let tool = "/usr/bin/pmset"
    private let tool: String
    private let deadline: TimeInterval

    public init(tool: String = PmsetPowerWriter.tool, deadline: TimeInterval = 5) {
        self.tool = tool; self.deadline = deadline
    }

    public func write(_ write: SystemPower.Write) -> String? {
        runTool(tool, write.pmsetArguments, name: "pmset", deadline: deadline)
    }
}

/// Runs `tool` with `words` and waits for it: nil when it exits 0, else why not, beginning with `name` and the
/// words. These tools (pmset, defaults, launchctl) normally answer in milliseconds; one that has not finished by
/// `deadline` seconds (the daemon behind it not answering) is killed and counts as failed. Blocks the caller.
func runTool(_ tool: String, _ words: [String], name: String, deadline: TimeInterval) -> String? {
    let process = Process(), errors = Pipe(), exited = DispatchSemaphore(value: 0)
    let said = ([name] + words).joined(separator: " ")
    process.executableURL = URL(fileURLWithPath: tool)
    process.arguments = words
    process.standardInput = FileHandle.nullDevice
    process.standardOutput = FileHandle.nullDevice
    process.standardError = errors
    process.terminationHandler = { _ in exited.signal() }
    do { try process.run() } catch { return name + " did not start: " + error.localizedDescription }
    guard exited.wait(timeout: .now() + deadline) == .success else {
        kill(process.processIdentifier, SIGKILL)
        return said + " did not finish in \(Int(deadline.rounded(.up))) s"
    }
    // Read after the exit: a refusal is a line or two, far below what the pipe holds, so the tool never
    // waits on a full pipe.
    let text = String(decoding: errors.fileHandleForReading.readDataToEndOfFile(), as: UTF8.self)
    guard process.terminationStatus == 0 else {
        let line = text.split(whereSeparator: \.isNewline).first.map(String.init) ?? "no message"
        return said + " failed (exit \(process.terminationStatus)): " + line
    }
    return nil
}

public final class ActionRunner {
    public static let bridgePath = "/Library/Application Support/BigSurf/Bluetooth/bin/bigsurf-btusb"
    public static let switch2Path = Switch2Settings.binaryPath
    private let table: ProcessTable
    private let field: FieldRecorder
    /// nil in an aced that changes no battery setting (the development daemon and the tests of other actions).
    private let power: SystemPowerWriter?
    /// nil in an aced that changes no lock time, likewise.
    private let lockTime: LockTimeWriter?
    private let switch2Preferences: () -> DriverService
    private let log: (String) -> Void
    /// The bridge lookup and signal, and the availability `descriptors` reads from them.
    private let lock = NSLock()
    /// The battery settings' and the lock time's writes, one request at a time (both run pmset). Not `lock`: a pmset that takes its whole deadline
    /// then delays only other power requests, never a snapshot (which reads `descriptors`).
    private let powerLock = NSLock()

    public init(table: ProcessTable, field: FieldRecorder = LiveFieldRecorder(), power: SystemPowerWriter? = nil,
                lockTime: LockTimeWriter? = nil,
                switch2Preferences: @escaping () -> DriverService = {
                    AgentPreferences(domain: Switch2Settings.domain,
                                     notification: Switch2Settings.controlNotification)
                },
                log: @escaping (String) -> Void = { _ in }) {
        self.table = table; self.field = field; self.power = power; self.lockTime = lockTime
        self.switch2Preferences = switch2Preferences; self.log = log
    }

    /// The catalog with each action's availability now.
    public func descriptors() -> [ActionDescriptor] {
        lock.lock(); defer { lock.unlock() }
        let switch2Why: String? = {
            if case .failure(let why) = switch2Process() { return why.message }
            return nil
        }()
        return ActionCatalog.all.map { d in
            var d = d
            switch d.id {
            case ActionCatalog.flexRepair:
                if case .failure(let why) = bridge() { d.unavailableReason = why.message } else { d.unavailableReason = nil }
            case ActionCatalog.fieldMark: d.unavailableReason = field.unavailableReason()
            case let id where ActionCatalog.switch2Commands[id] != nil:
                d.unavailableReason = switch2Why
            default: break
            }
            return d
        }
    }

    /// Runs `id` once. `revalidate` is the caller's authorisation, rechecked
    /// right before the action takes effect.
    public func perform(_ id: String, revalidate: () -> WireError?) -> WireError? {
        if case .failure(let e) = run(id, arguments: nil, revalidate: revalidate) { return e }
        return nil
    }

    /// Runs `id` once with `arguments`; its result (empty for an action that returns nothing).
    public func run(_ id: String, arguments: [String: String]?, revalidate: () -> WireError?) -> Result<[String: String], WireError> {
        guard ActionCatalog.descriptor(id) != nil else { return .failure(WireError(.unknownAction, id)) }
        // The recorder serializes its own requests and the power writes have their own lock; `lock` covers only
        // the bridge lookup and signal.
        if id == ActionCatalog.fieldMark || id == ActionCatalog.fieldAnnotate { return fieldRequest(id, arguments, revalidate) }
        if id == ActionCatalog.powerSetting { return powerSetting(arguments, revalidate) }
        if id == ActionCatalog.lockTime { return lockTimeRequest(arguments, revalidate) }
        lock.lock(); defer { lock.unlock() }
        if let command = ActionCatalog.switch2Commands[id] {
            if let e = switch2Control(id: id, command: command, revalidate: revalidate) { return .failure(e) }
            return .success([:])
        }
        if let e = flexRepair(revalidate) { return .failure(e) }
        return .success([:])
    }

    /// Each write the request names, in order, stopping at the first the system refuses or does not finish.
    /// Under `powerLock`, so two requests never interleave their per-source writes.
    private func powerSetting(_ arguments: [String: String]?, _ revalidate: () -> WireError?) -> Result<[String: String], WireError> {
        let writes: [SystemPower.Write]
        switch SystemPower.writes(arguments) {
        case .failure(let e): return .failure(e)
        case .success(let w): writes = w
        }
        guard let power else { return .failure(WireError(.unavailable, ActionCatalog.noPowerSettings)) }
        powerLock.lock(); defer { powerLock.unlock() }
        if let denied = revalidate() { return .failure(denied) }
        for w in writes {
            if let why = power.write(w) { return .failure(WireError(.refused, why)) }
            log(ActionCatalog.powerSetting + ": pmset " + w.pmsetArguments.joined(separator: " "))
        }
        return .success([:])
    }

    /// One lock-time preset, under `powerLock`. Display sleep goes last: it is the part that makes the session lock,
    /// so a step that fails before it leaves the lock time as it was. The password is required immediately only for a
    /// timed preset: Never leaves it as it is, since the keybag takes a shorter grace period without the user's
    /// password but refuses a longer one (LockTimeWriter.swift), and Ace never asks for the password.
    private func lockTimeRequest(_ arguments: [String: String]?, _ revalidate: () -> WireError?) -> Result<[String: String], WireError> {
        let minutes: Int
        switch LockTime.minutes(arguments) {
        case .failure(let e): return .failure(e)
        case .success(let m): minutes = m
        }
        guard let lockTime else { return .failure(WireError(.unavailable, ActionCatalog.noLockTime)) }
        powerLock.lock(); defer { powerLock.unlock() }
        if let denied = revalidate() { return .failure(denied) }
        if let why = lockTime.screenSaverNever() { return .failure(WireError(.refused, why)) }
        if minutes > 0 {
            if let why = lockTime.requirePasswordImmediately() { return .failure(WireError(.refused, why)) }
            log(ActionCatalog.lockTime + ": password required immediately")
        }
        if let why = lockTime.displaySleep(minutes: minutes) { return .failure(WireError(.refused, why)) }
        log(ActionCatalog.lockTime + ": screen saver never, pmset -a displaysleep \(minutes)")
        return .success([:])
    }

    private func fieldRequest(_ id: String, _ arguments: [String: String]?, _ revalidate: () -> WireError?)
        -> Result<[String: String], WireError> {
        let line: String
        switch FieldRecorderReply.line(for: id, arguments) {
        case .failure(let e): return .failure(e)
        case .success(let l): line = l
        }
        if let why = field.unavailableReason() { return .failure(WireError(.unavailable, why)) }
        if let denied = revalidate() { return .failure(denied) }
        switch field.request(line) {
        case .failure(let err):
            let why = err.code == ECONNREFUSED ? FieldRecorderReply.notRunning
                : "the field recorder did not answer: " + String(cString: strerror(err.code))
            return .failure(WireError(.unavailable, why))
        case .success(let reply):
            let result = FieldRecorderReply.parse(reply)
            log("\(id): " + reply)
            return result
        }
    }

    private func flexRepair(_ revalidate: () -> WireError?) -> WireError? {
        switch bridge() {
        case .failure(let e): return e
        case .success(let p):
            if let denied = revalidate() { return denied }
            let err = table.signal(p.pid, SIGUSR1)
            if err != 0 {
                return WireError(.refused, "SIGUSR1 to bigsurf-btusb pid \(p.pid) failed: " + String(cString: strerror(err)))
            }
            log(ActionCatalog.flexRepair + ": SIGUSR1 sent to bigsurf-btusb pid \(p.pid)")
            return nil
        }
    }

    private func bridge() -> Result<ProcessEntry, WireError> {
        let running = table.processes(atPath: Self.bridgePath).filter { $0.uid == 0 }
        guard let p = running.first else {
            return .failure(WireError(.unavailable, BridgeSettings.notRunning))
        }
        guard running.count == 1 else {
            return .failure(WireError(.unavailable, "More than one bigsurf-btusb is running (pids "
                + running.map { String($0.pid) }.joined(separator: ", ") + ")."))
        }
        guard p.handles(SIGUSR1) else {
            return .failure(WireError(.unavailable, "The Bluetooth bridge's Flex watcher is not running (bigsurf-btusb "
                + "pid \(p.pid) does not take SIGUSR1 yet), so there is nothing to re-pair."))
        }
        return .success(p)
    }

    private func switch2Process() -> Result<ProcessEntry, WireError> {
        let running = table.processes(atPath: Self.switch2Path).filter { $0.uid == 0 }
        guard let p = running.first else {
            return .failure(WireError(.unavailable, Switch2Settings.notRunning))
        }
        guard running.count == 1 else {
            return .failure(WireError(.unavailable, "More than one bigsurf-switch2 is running (pids "
                + running.map { String($0.pid) }.joined(separator: ", ") + ")."))
        }
        return .success(p)
    }

    /// Writes PendingCommand and an incremented PendingCommandSeq to org.bigsurf.switch2
    /// and posts org.bigsurf.switch2.control (via AgentPreferences).
    private func switch2Control(id: String, command: String, revalidate: () -> WireError?) -> WireError? {
        switch switch2Process() {
        case .failure(let e): return e
        case .success(let p):
            if let denied = revalidate() { return denied }
            let prefs = switch2Preferences()
            let currentSeq = (prefs.property(Switch2Settings.pendingCommandSeqKey) as? NSNumber)?.intValue ?? 0
            let nextSeq = currentSeq + 1
            let status = prefs.setProperties([
                Switch2Settings.pendingCommandKey: command,
                Switch2Settings.pendingCommandSeqKey: NSNumber(value: nextSeq),
            ])
            guard status == IOReturnCode.success else {
                return WireError(.refused, "failed to deliver \(command) to bigsurf-switch2 pid \(p.pid): "
                    + IOReturnCode.name(status))
            }
            log("\(id): sent \(command) (seq \(nextSeq)) to bigsurf-switch2 pid \(p.pid)")
            return nil
        }
    }
}
