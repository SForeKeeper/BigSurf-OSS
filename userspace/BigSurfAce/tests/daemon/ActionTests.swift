// SPDX-License-Identifier: BSD-3-Clause
// keyboard.flex-repair: ActionRunner and the perform op over XPC against
// a process table double (the bridge absent, starting, duplicated, exited).
import Foundation
import XPC

final class FakeProcessTable: ProcessTable {
    private let lock = NSLock()
    private var entries: [String: [ProcessEntry]] = [:]
    private(set) var sent: [(pid_t, Int32)] = []
    /// kill(2)'s errno, as for a bridge that exited after the lookup.
    var killErrno: Int32 = 0

    func set(_ path: String, _ list: [ProcessEntry]) { lock.lock(); entries[path] = list; lock.unlock() }
    func processes(atPath path: String) -> [ProcessEntry] {
        lock.lock(); defer { lock.unlock() }
        return entries[path] ?? []
    }
    func signal(_ pid: pid_t, _ signal: Int32) -> Int32 {
        lock.lock(); defer { lock.unlock() }
        if killErrno != 0 { return killErrno }
        sent.append((pid, signal)); return 0
    }
}

let usr1Bit = UInt32(1) << UInt32(SIGUSR1 - 1)
func bridge(pid: pid_t, uid: uid_t = 0, ignoresUSR1: Bool = true) -> ProcessEntry {
    ProcessEntry(pid: pid, uid: uid, ignored: ignoresUSR1 ? usr1Bit : 0, caught: 0)
}

func repairReason(_ r: ActionRunner) -> String? {
    r.descriptors().first { $0.id == ActionCatalog.flexRepair }!.unavailableReason
}

func testFlexRepairRunner() {
    let table = FakeProcessTable()
    let runner = ActionRunner(table: table)
    let path = ActionRunner.bridgePath
    check(runner.descriptors().map { $0.id } == ActionCatalog.all.map { $0.id }, "every catalog action is listed")

    // Not installed or not running.
    check(repairReason(runner)?.contains("not running") == true, "no bridge: unavailable")
    if let e = runner.perform(ActionCatalog.flexRepair, revalidate: { nil }) {
        check(e.code == .unavailable, "no bridge: perform is unavailable")
    } else { check(false, "perform without a bridge succeeded") }

    // A process at the path that is not root is not the bridge.
    table.set(path, [bridge(pid: 300, uid: 501)])
    check(repairReason(runner)?.contains("not running") == true, "a non-root process at the path is ignored")

    // Started, its Flex watcher not yet up: SIGUSR1 would end it.
    table.set(path, [bridge(pid: 301, ignoresUSR1: false)])
    check(repairReason(runner)?.contains("Flex watcher") == true, "SIGUSR1 at its default action: unavailable")
    _ = runner.perform(ActionCatalog.flexRepair, revalidate: { nil })
    check(table.sent.isEmpty, "a bridge that would die of SIGUSR1 is not signalled")

    // A caught SIGUSR1 counts as handled as well.
    table.set(path, [ProcessEntry(pid: 302, uid: 0, ignored: 0, caught: usr1Bit)])
    check(repairReason(runner) == nil, "a caught SIGUSR1 is handled")

    // Two bridges (launchd restarting one): ambiguous, refused.
    table.set(path, [bridge(pid: 303), bridge(pid: 304)])
    check(repairReason(runner)?.contains("303, 304") == true, "two bridges: unavailable")
    _ = runner.perform(ActionCatalog.flexRepair, revalidate: { nil })
    check(table.sent.isEmpty, "two bridges: nothing signalled")

    // Running with its watcher: one SIGUSR1 to that pid.
    table.set(path, [bridge(pid: 305)])
    check(repairReason(runner) == nil, "running bridge: available")
    check(runner.perform(ActionCatalog.flexRepair, revalidate: { nil }) == nil, "perform succeeds")
    check(table.sent.count == 1 && table.sent[0].0 == 305 && table.sent[0].1 == SIGUSR1, "SIGUSR1 reaches the bridge")

    // The caller loses authorisation between the lookup and the signal.
    let denied = runner.perform(ActionCatalog.flexRepair, revalidate: { WireError(.denied, "console changed") })
    check(denied?.code == .denied && table.sent.count == 1, "commit-time recheck denies and sends nothing")

    // The bridge exits between the lookup and the signal.
    table.killErrno = ESRCH
    let gone = runner.perform(ActionCatalog.flexRepair, revalidate: { nil })
    check(gone?.code == .refused && gone?.message.contains("305") == true, "an exited bridge is reported")
    table.killErrno = 0

    check(runner.perform("keyboard.no-such-action", revalidate: { nil })?.code == .unknownAction, "unknown action")
}

func testFlexRepairXPC(_ root: String) {
    let me = getuid()
    let console = FakeConsole(me)
    let rig = makeRig(root)
    let table = FakeProcessTable()
    let listener = AceServer.anonymousListener()
    let server = AceServer(engine: rig.engine, actions: ActionRunner(table: table), authorizer: Authorizer(console: console),
                           listener: listener)
    server.start()
    let endpoint = xpc_endpoint_create(listener)
    let client = AceClient(endpoint: endpoint, expectedServerUid: me)

    guard case .success(let r1) = client.sendSync(Request(op: .snapshot)),
          let a1 = r1.snapshot?.actions?.first(where: { $0.id == ActionCatalog.flexRepair })
    else { return check(false, "snapshot lists the actions") }
    check(!a1.available, "no bridge: the snapshot shows the action unavailable")
    if case .failure(let e) = client.sendSync(Request(op: .perform, id: ActionCatalog.flexRepair)) {
        check(e.code == .unavailable, "perform over XPC without a bridge: \(e)")
    } else { check(false, "perform over XPC without a bridge succeeded") }

    table.set(ActionRunner.bridgePath, [bridge(pid: 410)])
    guard case .success(let r2) = client.sendSync(Request(op: .subscribe)) else { return check(false, "subscribe") }
    check(r2.snapshot?.actions?.first?.available == true, "the subscribe snapshot shows it available")
    guard case .success = client.sendSync(Request(op: .perform, id: ActionCatalog.flexRepair))
    else { return check(false, "perform over XPC") }
    check(table.sent.count == 1 && table.sent[0].0 == 410, "perform over XPC signals the bridge")
    if case .failure(let e) = client.sendSync(Request(op: .perform)) { check(e.code == .badRequest, "perform needs an id") }
    else { check(false, "perform without id accepted") }

    // Another user at the console is denied and nothing is sent.
    console.set(me + 1)
    let other = AceClient(endpoint: endpoint, expectedServerUid: me)
    if case .failure(let e) = other.sendSync(Request(op: .perform, id: ActionCatalog.flexRepair)) {
        check(e.code == .denied, "perform from a peer that is not the console user is denied")
    } else { check(false, "unauthorised perform accepted") }
    check(table.sent.count == 1, "a denied perform sends nothing")
    withExtendedLifetime(server) {}
}
