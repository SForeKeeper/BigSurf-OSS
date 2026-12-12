// SPDX-License-Identifier: BSD-3-Clause
// performance.engine-mode and performance.scheduler-mode: the engine with
// doubles of the BigSurfPower engine and bigsurf-schedd; the real
// SchedulerService, EngineService and SchedulerSocket against a scripted
// daemon and sysctl; and the real PerformanceBus on a scratch directory with a
// process table double.
import Darwin
import Foundation

let engineModeID = "performance.engine-mode"
let schedulerModeID = "performance.scheduler-mode"

/// Example status with independently controlled state, mode and request.
func engineStatus(state: String = "dynamic", mode: String = "performance", requested: String = "performance") -> String {
    "state=\(state) mode=\(mode) requested=\(requested) capped=0 cap_trip_c=0 cap_release_c=0 temp_c=45 temp_valid=1 "
        + "prochot=0 power_limit=0 trips=0 losses=0 last_trip_s=0 last_trip_c=0 last_trip_prochot=0 last_release_s=0 "
        + "commits=1 statics=0 foreign_cpu=-1 foreign_value=0 fault_cpu=-1 ticks=100 cpu0=11112222/11112222"
}

/// bigsurf-schedd's statusText() first lines.
func schedStatus(_ effective: String, owner: Bool, automatic: String = "performance") -> String {
    "bigsurf-schedd stage 3: the kext's H1 places wake-ups in `enforce` (balanced, performance; saver passes)\n"
        + "rules: /Library/Application Support/BigSurf/sched/rules.json ok\n"
        + "mode: \(effective) (\(owner ? "owner" : "auto"); auto \(automatic))\n"
        + "power: external\npower engine: not written yet (boot mode performance)\n"
}

/// The engine's sysctl as engineModeSysctl answers: a request shows as requested= at once.
func fakeEngine(id: UInt64 = 1, requested: String = "performance", answer: Int32 = IOReturnCode.success) -> FakeService {
    let s = FakeService(registryID: id, properties: [PerformanceModes.engineModeKey: requested])
    s.respond = { request, store in
        guard request.count == 1, let m = request[PerformanceModes.engineModeKey] as? String else { return IOReturnCode.badArgument }
        if answer == IOReturnCode.success { store(PerformanceModes.engineModeKey, m) }
        return answer
    }
    return s
}

func fakeScheduler(pid: UInt64, mode: String = "auto", answer: Int32 = IOReturnCode.success) -> FakeService {
    let s = FakeService(registryID: pid, properties: [PerformanceModes.schedulerModeKey: mode])
    s.respond = { request, store in
        guard let m = request[PerformanceModes.schedulerModeKey] as? String else { return IOReturnCode.badArgument }
        if answer == IOReturnCode.success { store(PerformanceModes.schedulerModeKey, m) }
        return answer
    }
    return s
}

func testEngineModeSetting(_ root: String) {
    let r = makeRig(root)
    check(r.state(engineModeID).apply.state == .unavailable
          && r.state(engineModeID).descriptor.unavailableReason == PerformanceModes.engineAbsent,
          "no engine: engine mode unavailable with its reason")
    check(r.state(schedulerModeID).descriptor.unavailableReason == PerformanceModes.schedulerAbsent,
          "no daemon: scheduler mode unavailable with its reason")
    if case .failure(let e) = r.engine.set(engineModeID, .choice("balanced"), revalidate: { nil }) {
        check(e.code == .unavailable, "a set without the engine is refused as unavailable")
    } else { check(false, "set without engine refused") }

    let engine = fakeEngine()
    r.bus.publish(PerformanceModes.engineClass, engine); r.flush()
    check(engine.writeCount == 0 && r.state(engineModeID).value == .choice("default") && !r.state(engineModeID).stored
          && r.state(engineModeID).apply == ApplyStatus(.engineDefault, instances: 1, detail: "live mode performance"),
          "nothing stored: Default, the boot's performance named live, nothing written")
    if case .failure(let e) = r.engine.set(engineModeID, .choice("saver"), revalidate: { nil }) {
        check(e.code == .invalidValue && engine.writeCount == 0, "saver is not offered (2.0)")
    } else { check(false, "saver refused") }
    guard case .success(let s) = r.engine.set(engineModeID, .choice("balanced"), revalidate: { nil }) else {
        check(false, "set balanced"); return
    }
    check(s.apply == ApplyStatus(.applied, instances: 1) && engine.writes.last as? [String: String] == [PerformanceModes.engineModeKey: "balanced"]
          && storedChoice(r.path, engineModeID) == .choice("balanced"), "balanced: written, read back and stored")
    // The engine left the dynamic state (a foreign writer): EBUSY refuses, the stored value stays.
    engine.respond = { _, _ in IOReturnCode.busy }
    if case .failure(let e) = r.engine.set(engineModeID, .choice("performance"), revalidate: { nil }) {
        check(e.code == .refused && storedChoice(r.path, engineModeID) == .choice("balanced"), "Busy refuses the set")
    } else { check(false, "busy refused") }

    // The daemon starts: the engine is its; a stored scheduler mode goes to the daemon.
    r.bus.terminate(PerformanceModes.engineClass, 1)
    let daemon = fakeScheduler(pid: 900)
    r.bus.publish(PerformanceModes.schedulerClass, daemon); r.flush()
    check(r.state(engineModeID).apply.state == .unavailable, "daemon running: engine mode unavailable")
    check(daemon.writeCount == 0 && r.state(schedulerModeID).value == .choice("auto"),
          "nothing stored for the daemon: its auto is read back, nothing written")
    guard case .success(let d) = r.engine.set(schedulerModeID, .choice("performance"), revalidate: { nil }) else {
        check(false, "set scheduler performance"); return
    }
    check(d.apply.state == .applied && daemon.writes.last as? [String: String] == [PerformanceModes.schedulerModeKey: "performance"],
          "scheduler performance: sent to the daemon")
    // The daemon exits: the engine comes back and gets the stored balanced.
    r.bus.terminate(PerformanceModes.schedulerClass, 900)
    let again = fakeEngine(id: 2)
    r.bus.publish(PerformanceModes.engineClass, again); r.flush()
    check(again.writeCount == 1 && again.property(PerformanceModes.engineModeKey) as? String == "balanced"
          && r.state(engineModeID).apply.state == .applied, "the engine back: the stored balanced is reapplied")
    // A restarted daemon dropped the owner mode: the stored one is sent again.
    let restarted = fakeScheduler(pid: 901)
    r.bus.publish(PerformanceModes.schedulerClass, restarted); r.flush()
    check(restarted.writeCount == 1 && restarted.property(PerformanceModes.schedulerModeKey) as? String == "performance",
          "a restarted daemon gets the stored owner mode")

    // A daemon that does not answer yet: pending with a retry, then applied.
    let slow = makeRig(root, file: storedSettings([schedulerModeID: ["type": "choice", "value": "balanced"]]))
    let late = fakeScheduler(pid: 902, answer: IOReturnCode.notReady)
    slow.bus.publish(PerformanceModes.schedulerClass, late); slow.flush()
    check(slow.state(schedulerModeID).apply.state == .pending && slow.scheduler.delays.count == 1,
          "NotReady from the daemon: pending with a retry")
    late.respond = { request, store in
        store(PerformanceModes.schedulerModeKey, request[PerformanceModes.schedulerModeKey]!); return IOReturnCode.success
    }
    slow.scheduler.runDue(on: slow.engine.queue); slow.flush()
    check(slow.state(schedulerModeID).apply.state == .applied, "the retry applies the stored balanced")
}

/// bigsurf-schedd's control socket, scripted.
final class ScriptedDaemon: SchedulerTransport {
    var lines: [String] = []
    var reply: (String) -> String? = { _ in nil }
    func ask(_ line: String) -> String? { lines.append(line); return reply(line) }
}

func testPerformanceServices() {
    check(PerformanceModes.ownerMode(status: schedStatus("balanced", owner: true)) == "balanced", "owner mode from status")
    check(PerformanceModes.ownerMode(status: schedStatus("performance", owner: false)) == "auto", "auto from status")
    check(PerformanceModes.ownerMode(status: "mode: balanced (auto; auto balanced); auto -> saver in 3000 ms\n") == "auto",
          "a pending auto change is still auto")
    check(PerformanceModes.ownerMode(status: "error: not allowed\n") == nil && PerformanceModes.ownerMode(status: "mode: x\n") == nil,
          "no mode line, no mode")
    check(PerformanceModes.engineRequest(status: engineStatus(mode: "performance", requested: "balanced")) == "balanced",
          "the engine's request before its tick")
    check(PerformanceModes.engineRequest(status: engineStatus(state: "static")) == nil, "a static engine has no mode to set")

    let daemon = ScriptedDaemon()
    var owner: String? = nil
    daemon.reply = { line in
        if line.hasPrefix("mode\t") {
            let m = String(line.dropFirst(5))
            if m == "saver-x" { return "error: mode auto|performance|balanced|saver\n" }
            owner = m == "auto" ? nil : m
            return "mode \(owner ?? "performance") (\(owner == nil ? "auto" : "owner"))\n"
        }
        return line == "status" ? schedStatus(owner ?? "performance", owner: owner != nil) : nil
    }
    let s = SchedulerService(pid: 77, transport: daemon)
    check(Handlers.schedulerMode.readback(s) == .choice("auto"), "the daemon's auto is read back")
    check(Handlers.schedulerMode.apply(.choice("balanced"), s) == IOReturnCode.success && daemon.lines.last == "mode\tbalanced"
          && Handlers.schedulerMode.readback(s) == .choice("balanced"), "balanced: one mode request, read back as owner")
    check(Handlers.schedulerMode.apply(.choice("auto"), s) == IOReturnCode.success && Handlers.schedulerMode.readback(s) == .choice("auto"),
          "auto hands the mode back to the daemon")
    check(s.setProperties([PerformanceModes.schedulerModeKey: "saver-x"]) == IOReturnCode.badArgument
          && daemon.lines.last == "status", "a mode the daemon does not take is not sent")
    daemon.reply = { _ in "error: busy\n" }
    check(Handlers.schedulerMode.apply(.choice("balanced"), s) == IOReturnCode.badArgument, "the daemon's error refuses")
    daemon.reply = { _ in nil }
    check(Handlers.schedulerMode.apply(.choice("balanced"), s) == IOReturnCode.notReady
          && Handlers.schedulerMode.readback(s) == nil, "an unreachable daemon: NotReady, nothing read back")

    let system = FakeSystem()
    system.set(PerformanceModes.engineStatusOID, .text(engineStatus()))
    var written: [String] = []
    var errno_: Int32 = 0
    let e = EngineService(system: system) { mode in
        written.append(mode)
        if errno_ == 0 { system.set(PerformanceModes.engineStatusOID, .text(engineStatus(requested: mode))) }
        return errno_
    }
    check(Handlers.engineMode.readback(e) == .choice("performance"), "the engine's performance is read back")
    check(Handlers.engineMode.apply(.choice("balanced"), e) == IOReturnCode.success && written == ["balanced"]
          && Handlers.engineMode.readback(e) == .choice("balanced"), "balanced is written and read back from requested=")
    for (code, ret) in [(EBUSY, IOReturnCode.busy), (EINVAL, IOReturnCode.badArgument), (EPERM, IOReturnCode.notPrivileged),
                        (ENOENT, IOReturnCode.noDevice)] {
        errno_ = code
        check(Handlers.engineMode.apply(.choice("performance"), e) == ret, "errno \(code) maps to \(IOReturnCode.name(ret))")
    }
    check(e.setProperties([PerformanceModes.engineModeKey: "auto"]) == IOReturnCode.badArgument && written.count == 5,
          "auto is not an engine mode and is not written")
    system.set(PerformanceModes.engineStatusOID, .missing)
    check(Handlers.engineMode.readback(e) == nil, "no status, nothing read back")
}

/// One connection at a time on a Unix socket, answering as bigsurf-schedd's serve() does.
func serveOnce(_ path: String, _ answer: @escaping (String) -> String) -> Int32 {
    unlink(path)
    let fd = socket(AF_UNIX, SOCK_STREAM, 0)
    var a = sockaddr_un()
    a.sun_family = sa_family_t(AF_UNIX)
    withUnsafeMutableBytes(of: &a.sun_path) { b in b.copyBytes(from: Array(path.utf8)); b[path.utf8.count] = 0 }
    let bound = withUnsafePointer(to: &a) { $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
        bind(fd, $0, socklen_t(MemoryLayout<sockaddr_un>.size)) } }
    guard bound == 0, listen(fd, 4) == 0 else { return -1 }
    Thread.detachNewThread {
        while true {
            let c = accept(fd, nil, nil)
            if c < 0 { return }
            var request = Data(), buffer = [UInt8](repeating: 0, count: 256)
            while case let n = read(c, &buffer, buffer.count), n > 0 { request.append(contentsOf: buffer[0..<n]) }
            let line = String(decoding: request, as: UTF8.self).split(separator: "\n", omittingEmptySubsequences: false)[0]
            let reply = Array(answer(String(line)).utf8)
            _ = reply.withUnsafeBytes { write(c, $0.baseAddress, $0.count) }
            close(c)
        }
    }
    return fd
}

func testSchedulerSocket(_ root: String) {
    let path = (root.utf8.count < 80 ? root : "/tmp") + "/ace-sched-\(getpid()).sock"
    var seen: [String] = []
    let lock = NSLock()
    let fd = serveOnce(path) { line in lock.lock(); seen.append(line); lock.unlock(); return line == "status" ? schedStatus("balanced", owner: true) : "mode balanced (owner)\n" }
    check(fd >= 0, "the test daemon listens")
    let socket = SchedulerSocket(path: path, timeout: 2)
    check(socket.ask("mode\tbalanced") == "mode balanced (owner)\n", "a request gets the daemon's reply")
    let s = SchedulerService(pid: 1, transport: socket)
    check(Handlers.schedulerMode.readback(s) == .choice("balanced"), "status over the socket")
    lock.lock(); check(seen == ["mode\tbalanced", "status"], "one line per connection, tab-separated"); lock.unlock()
    close(fd); unlink(path)
    check(SchedulerSocket(path: path).ask("status") == nil, "no socket: unreachable")
    check(SchedulerSocket(path: "/" + String(repeating: "x", count: 120)).ask("status") == nil, "a path too long for sun_path")
}

func testPerformanceBus(_ root: String) {
    let dir = root + "/perf-run"
    try! FileManager.default.createDirectory(atPath: dir, withIntermediateDirectories: true)
    let sock = dir + "/bigsurf-schedd.sock", path = root + "/bin/bigsurf-schedd"
    let table = FakeProcessTable(), system = FakeSystem()
    let bus = PerformanceBus(inner: FakeBus(), table: table, system: system, path: path, socket: sock, directory: dir,
                             transport: ScriptedDaemon(), engineWrite: { _ in 0 }, engineRetries: [0.3, 0.6])
    let queue = DispatchQueue(label: "performance-bus-test")
    let lock = NSLock()
    var events: [String] = []
    func log(_ e: String) { lock.lock(); events.append(e); lock.unlock() }
    func seen() -> [String] { lock.lock(); defer { lock.unlock() }; return events }
    for c in [PerformanceModes.engineClass, PerformanceModes.schedulerClass] {
        check(bus.watch(className: c, queue: queue, arrived: { log("+" + c + " \($0.registryID)") },
                        departed: { log("-" + c + " \($0)") }), "watch " + c)
    }
    queue.sync {}
    check(seen().isEmpty, "no engine status and no daemon: nothing present")
    // The engine's OIDs appear after the kext's five-second start: found by the retry.
    system.set(PerformanceModes.engineStatusOID, .text(engineStatus()))
    check(waitUntil { seen() == ["+BigSurfPower engine 1"] }, "the engine arrives once its status reads dynamic")

    // A non-root process at the daemon's path with its socket: ignored.
    let me = getpid()
    table.set(path, [ProcessEntry(pid: me, uid: 501, ignored: 0, caught: 0)])
    FileManager.default.createFile(atPath: sock, contents: Data())
    usleep(100_000); queue.sync {}
    check(seen() == ["+BigSurfPower engine 1"], "a non-root process is not the daemon")
    // The root daemon: it arrives, the engine departs.
    table.set(path, [ProcessEntry(pid: me, uid: 0, ignored: 0, caught: 0)])
    unlink(sock); FileManager.default.createFile(atPath: sock, contents: Data())
    check(waitUntil { seen().count == 3 }, "the daemon's socket appearing is seen")
    check(Array(seen().suffix(2)) == ["+bigsurf-schedd \(me)", "-BigSurfPower engine 1"], "daemon arrives, engine departs")
    // The daemon stops and unlinks its socket: it departs, the engine is back.
    unlink(sock)
    check(waitUntil { seen().count == 5 }, "the socket going away is seen")
    check(Array(seen().suffix(2)) == ["-bigsurf-schedd \(me)", "+BigSurfPower engine 1"], "daemon departs, engine returns")
    // The engine goes static: it departs at the next check.
    system.set(PerformanceModes.engineStatusOID, .text(engineStatus(state: "static")))
    FileManager.default.createFile(atPath: dir + "/other.pid", contents: Data())
    check(waitUntil { seen().count == 6 } && seen().last == "-BigSurfPower engine 1", "a static engine departs")
}

/// A measurement boot's bsp-mode= (or bsp-engine=0) wins over the stored engine mode.
func testEngineBootHold(_ root: String) {
    let hold = PerformanceModes.engineBootHold
    check(hold("-v keepsyms=1 bsp-mode=balanced bigsurf-sched-bind=1") == "bsp-mode=balanced", "bsp-mode= token held")
    check(hold("bsp-engine=0 -v") == "bsp-engine=0", "bsp-engine=0 token held")
    check(hold("-v keepsyms=1") == nil && hold(nil) == nil && hold("") == nil, "no token: nothing held")
    check(hold("xbsp-mode=balanced -bsp-mode=saver bsp-modes=x bsp-mode bsp-engine=1 bsp-engine=00 bsp-engine=0x "
                + "abs-engine=0") == nil, "similar-looking tokens are not held")
    check(hold("a\tbsp-mode=performance") == "bsp-mode=performance", "a tab separates tokens")

    // Everyday boot: the handler as installed with no token reapplies the stored mode.
    let stored = plist(["Version": 1, "Settings": [engineModeID: ["type": "choice", "value": "performance"]]])
    let free = makeRig(root, file: stored, handlers: [Handlers.engineMode(bootHold: { nil })])
    let everyday = fakeEngine(requested: "balanced")
    free.bus.publish(PerformanceModes.engineClass, everyday); free.flush()
    check(everyday.writeCount == 1 && free.state(engineModeID).apply == ApplyStatus(.applied, instances: 1),
          "no boot argument: the stored performance is reapplied")

    // bsp-mode=balanced: the stored performance is not written at start nor on reappearance.
    let token = "bsp-mode=balanced"
    let r = makeRig(root, file: stored, handlers: [Handlers.engineMode(bootHold: { token })])
    let engine = fakeEngine(requested: "balanced")
    r.bus.publish(PerformanceModes.engineClass, engine); r.flush()
    var s = r.state(engineModeID)
    check(engine.writeCount == 0 && s.value == .choice("balanced") && s.stored
          && s.apply == ApplyStatus(.bootArgument, instances: 1, detail: token + " in kern.bootargs sets it for this boot"),
          "boot argument: nothing written, the live balanced shown with the argument named")
    r.bus.terminate(PerformanceModes.engineClass, 1)
    let back = fakeEngine(id: 2, requested: "balanced")
    r.bus.publish(PerformanceModes.engineClass, back); r.flush()
    check(back.writeCount == 0 && r.state(engineModeID).apply.state == .bootArgument
          && r.state(engineModeID).value == .choice("balanced"), "boot argument: the engine's reappearance writes nothing")

    // The owner's own set during that boot applies and is stored.
    guard case .success(let set) = r.engine.set(engineModeID, .choice("performance"), revalidate: { nil }) else {
        check(false, "owner set under a boot argument"); return
    }
    check(back.writes.last as? [String: String] == [PerformanceModes.engineModeKey: "performance"]
          && set.apply == ApplyStatus(.applied, instances: 1) && set.value == .choice("performance")
          && storedChoice(r.path, engineModeID) == .choice("performance"), "boot argument: the owner's set writes and stores")
    // The engine goes and returns: still not reapplied, the live mode shown again.
    r.bus.terminate(PerformanceModes.engineClass, 2)
    let third = fakeEngine(id: 3, requested: "balanced")
    r.bus.publish(PerformanceModes.engineClass, third); r.flush()
    s = r.state(engineModeID)
    check(third.writeCount == 0 && s.apply.state == .bootArgument && s.value == .choice("balanced"),
          "boot argument: a later reappearance still writes nothing")

    // bsp-engine=0: the engine never comes up; the reason names the argument.
    let off = makeRig(root, file: stored, handlers: [Handlers.engineMode(bootHold: { "bsp-engine=0" })])
    check(off.state(engineModeID).descriptor.unavailableReason == PerformanceModes.engineAbsent
            + " kern.bootargs carries bsp-engine=0.", "bsp-engine=0: unavailable, the argument named")
}

/// Default: clears the stored mode, writes nothing at the set, at start or
/// when the engine reappears; the engine keeps its live mode.
func testEngineModeDefault(_ root: String) {
    let stored = plist(["Version": 1, "Settings": [engineModeID: ["type": "choice", "value": "balanced"]]])
    let r = makeRig(root, file: stored, handlers: [Handlers.engineMode(bootHold: { nil })])
    let engine = fakeEngine(requested: "performance")
    r.bus.publish(PerformanceModes.engineClass, engine); r.flush()
    check(engine.writeCount == 1 && r.state(engineModeID).value == .choice("balanced") && r.state(engineModeID).stored,
          "an older build's stored balanced still loads and is applied")
    guard case .success(let s) = r.engine.set(engineModeID, .choice("default"), revalidate: { nil }) else {
        check(false, "set default"); return
    }
    check(engine.writeCount == 1 && storedChoice(r.path, engineModeID) == nil && !s.stored && s.value == .choice("default")
          && s.apply == ApplyStatus(.engineDefault, instances: 1, detail: "live mode balanced"),
          "default: the stored mode is removed, nothing written, the engine keeps balanced")
    check(describe(r.state(engineModeID))
            == "performance.engine-mode = default (not stored) [engineDefault, 1 instance(s): live mode balanced]",
          "get reports default, not stored, with the live mode")
    guard case .success = r.engine.set(engineModeID, .choice("default"), revalidate: { nil }) else {
        check(false, "default again"); return
    }
    check(engine.writeCount == 1, "default with nothing stored: still nothing written")
    r.bus.terminate(PerformanceModes.engineClass, 1)
    let back = fakeEngine(id: 2, requested: "performance")
    r.bus.publish(PerformanceModes.engineClass, back); r.flush()
    check(back.writeCount == 0 && r.state(engineModeID).apply.detail == "live mode performance",
          "nothing stored: the engine's reappearance writes nothing")

    // A fresh start with nothing stored writes nothing; a file holding default drops it.
    let fresh = makeRig(root, handlers: [Handlers.engineMode(bootHold: { nil })])
    let first = fakeEngine(requested: "performance")
    fresh.bus.publish(PerformanceModes.engineClass, first); fresh.flush()
    check(first.writeCount == 0 && fresh.state(engineModeID).apply.state == .engineDefault, "start, nothing stored: no write")
    let literal = plist(["Version": 1, "Settings": [engineModeID: ["type": "choice", "value": "default"]]])
    let odd = makeRig(root, file: literal, handlers: [Handlers.engineMode(bootHold: { nil })])
    let third = fakeEngine(requested: "performance")
    odd.bus.publish(PerformanceModes.engineClass, third); odd.flush()
    check(third.writeCount == 0 && !odd.state(engineModeID).stored && odd.engine.snapshot().file.contains("dropped"),
          "a stored literal default is dropped at load, not written")

    // Under bsp-mode=: the boot argument still wins; default clears an owner set made this boot.
    let held = makeRig(root, file: stored, handlers: [Handlers.engineMode(bootHold: { "bsp-mode=performance" })])
    let e = fakeEngine(requested: "performance")
    held.bus.publish(PerformanceModes.engineClass, e); held.flush()
    _ = held.engine.set(engineModeID, .choice("balanced"), revalidate: { nil })
    guard case .success(let h) = held.engine.set(engineModeID, .choice("default"), revalidate: { nil }) else {
        check(false, "default under a boot argument"); return
    }
    check(e.writeCount == 1 && h.apply.state == .bootArgument && h.value == .choice("balanced") && !h.stored
          && storedChoice(held.path, engineModeID) == nil,
          "boot argument: default clears the store, writes nothing and the argument's state returns")

    // Without the engine (daemon running) default still clears the store.
    let away = makeRig(root, file: stored, handlers: [Handlers.engineMode(bootHold: { nil })])
    guard case .success(let a) = away.engine.set(engineModeID, .choice("default"), revalidate: { nil }) else {
        check(false, "default without the engine"); return
    }
    check(a.apply.state == .unavailable && storedChoice(away.path, engineModeID) == nil, "no engine: default clears the store")
}

/// performance.charge-limit on SAMTelemetry's ChargeLimit (SAM battery command 0x0a): set and
/// read back the acknowledged limit, 100 as adaptive charging, reapplied on arrival, unavailable when the
/// protection policy lacks bit 4, NotReady and IOError retried.
func testChargeLimit(_ root: String) {
    let id = "performance.charge-limit"
    let r = makeRig(root, handlers: [Handlers.samChargeLimit])
    check(r.state(id).apply.state == .unavailable, "no SAMTelemetry: the charge limit is unavailable")
    let s = FakeSAM(id: 0x10)
    r.bus.publish(sam, s.service); r.flush()
    check(s.service.writeCount == 0 && r.state(id).value == nil && r.state(id).apply.state == .notStored,
          "nothing stored: nothing written, and SAM has no read of the mode")
    guard case .success(let set) = r.engine.set(id, .integer(80), revalidate: { nil }) else { check(false, "set 80"); return }
    check(s.service.writes.last.map { $0.count == 1 && ($0["ChargeLimit"] as? NSNumber)?.intValue == 80 } == true,
          "one single-key ChargeLimit write")
    check(set.value == .integer(80) && set.apply == ApplyStatus(.applied, instances: 1), "80 reads back as acknowledged")
    check(storedChoice(r.path, id) == .integer(80), "80 is stored")
    guard case .success(let full) = r.engine.set(id, .integer(100), revalidate: { nil }) else { check(false, "set 100"); return }
    check(full.value == .integer(100) && full.apply.state == .applied, "100 (adaptive charging) reads back")
    if case .failure(let e) = r.engine.set(id, .integer(45), revalidate: { nil }) { check(e.code == .invalidValue, "45 is below the range") }
    else { check(false, "45 accepted") }
    // A new instance (kext reload) gets the stored value; the driver reads the policy on that write.
    r.bus.terminate(sam, 0x10)
    let next = FakeSAM(id: 0x11)
    r.bus.publish(sam, next.service); r.flush()
    check(next.service.writeCount == 1 && r.state(id).apply.state == .applied && r.state(id).value == .integer(100),
          "the stored limit is reapplied to the arriving instance")
    // Firmware without the charge limit: the policy read turns the instance away.
    r.bus.terminate(sam, 0x11)
    let old = FakeSAM(id: 0x12); old.chargeLimitOffered = false; old.policyRead()
    r.bus.publish(sam, old.service); r.flush()
    check(old.service.writeCount == 0 && r.state(id).apply.state == .unavailable,
          "policy without bit 4: not written, unavailable")
    // NotReady (SAM hub quiesced) and IOError (no ACK) are retried.
    r.bus.terminate(sam, 0x12)
    let busy = FakeSAM(id: 0x13, ready: false)
    r.bus.publish(sam, busy.service); r.flush()
    check(r.state(id).apply.state == .pending, "NotReady leaves the limit pending")
    busy.ready = true; busy.chargeWriteFails = true
    r.scheduler.runDue(on: r.engine.queue)
    check(r.state(id).apply.state == .pending && busy.service.writeCount == 2, "IOError is retried")
    busy.chargeWriteFails = false
    r.scheduler.runDue(on: r.engine.queue)
    check(r.state(id).apply.state == .applied && r.state(id).value == .integer(100), "applied once SAM acknowledges")
}

func runPerformanceTests(_ root: String) {
    testChargeLimit(root)
    testEngineModeSetting(root)
    testEngineModeDefault(root)
    testEngineBootHold(root)
    testPerformanceServices()
    testSchedulerSocket(root)
    testPerformanceBus(root)
}
