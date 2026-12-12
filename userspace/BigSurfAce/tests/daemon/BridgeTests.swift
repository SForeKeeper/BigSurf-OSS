// SPDX-License-Identifier: BSD-3-Clause
// keyboard.flex-automatic-pairing on the Bluetooth bridge: the engine
// with a bridge double (absent, present, refused, slow, restarted), and the
// real BridgeBus and BridgeService on notifyd with a test state name and a
// process table double naming this process as the bridge.
import Foundation
import notify

let autoPairID = "keyboard.flex-automatic-pairing"

/// bigsurf-btusb as BridgeService answers it: one Bool FlexAutomaticPairing,
/// read back once the bridge publishes it.
func fakeBridge(id: UInt64, on: Bool = true, answer: Int32 = IOReturnCode.success) -> FakeService {
    let s = FakeService(registryID: id, properties: [BridgeSettings.automaticPairingKey: on])
    s.respond = { request, store in
        guard request.count == 1, let v = request[BridgeSettings.automaticPairingKey] as? Bool else {
            return IOReturnCode.badArgument
        }
        if answer == IOReturnCode.success { store(BridgeSettings.automaticPairingKey, v) }
        return answer
    }
    return s
}

func waitUntil(_ seconds: Double = 5, _ done: () -> Bool) -> Bool {
    let deadline = Date().addingTimeInterval(seconds)
    while !done() { if Date() >= deadline { return false }; usleep(1000) }
    return true
}

func testBridgeSetting(_ root: String) {
    let r = makeRig(root)
    check(r.state(autoPairID).apply.state == .unavailable
          && r.state(autoPairID).descriptor.unavailableReason!.contains("is not running"),
          "no bridge: unavailable with the bridge reason")
    if case .failure(let e) = r.engine.set(autoPairID, .bool(false), revalidate: { nil }) {
        check(e.code == .unavailable, "no bridge: a set is refused as unavailable")
    } else { check(false, "set without a bridge refused") }
    let b = fakeBridge(id: 301)
    r.bus.publish(BridgeSettings.className, b); r.flush()
    check(b.writeCount == 0 && r.state(autoPairID).value == .bool(true)
          && r.state(autoPairID).apply == ApplyStatus(.notStored, instances: 1), "nothing stored: the bridge's on is read back")
    guard case .success(let s) = r.engine.set(autoPairID, .bool(false), revalidate: { nil }) else {
        check(false, "set off"); return
    }
    check(s.apply == ApplyStatus(.applied, instances: 1) && b.writes.last as? [String: Bool] == [BridgeSettings.automaticPairingKey: false]
          && b.property(BridgeSettings.automaticPairingKey) as? Bool == false && storedChoice(r.path, autoPairID) == .bool(false),
          "off: written to FlexAutomaticPairing, read back from the bridge and persisted")
    if case .failure(let e) = r.engine.set(autoPairID, .choice("off"), revalidate: { nil }) {
        check(e.code == .invalidValue, "a non-Bool value is refused")
    } else { check(false, "choice refused") }
    // The bridge publishes another value than it was given: refused, the stored value stays.
    b.respond = { _, store in store(BridgeSettings.automaticPairingKey, false); return IOReturnCode.success }
    if case .failure(let e) = r.engine.set(autoPairID, .bool(true), revalidate: { nil }) {
        check(e.code == .refused && storedChoice(r.path, autoPairID) == .bool(false), "a wrong readback refuses the set")
    } else { check(false, "mismatch refused") }
    // The bridge exits: unavailable again; a restarted bridge gets the stored value.
    r.bus.terminate(BridgeSettings.className, 301); r.flush()
    check(r.state(autoPairID).apply.state == .unavailable, "bridge gone: unavailable")
    let restarted = fakeBridge(id: 302)
    r.bus.publish(BridgeSettings.className, restarted); r.flush()
    check(restarted.writeCount == 1 && restarted.property(BridgeSettings.automaticPairingKey) as? Bool == false
          && r.state(autoPairID).apply.state == .applied, "a restarted bridge gets the stored off")
    // A bridge that has not published the value yet: retried, not refused.
    let again = makeRig(root, file: storedSettings([autoPairID: ["type": "bool", "value": true]]))
    let slow = fakeBridge(id: 303, on: false, answer: IOReturnCode.notReady)
    again.bus.publish(BridgeSettings.className, slow); again.flush()
    check(again.state(autoPairID).apply.state == .pending && again.scheduler.delays.count == 1,
          "NotReady from the bridge: pending with a retry")
    slow.respond = { _, store in store(BridgeSettings.automaticPairingKey, true); return IOReturnCode.success }
    again.scheduler.runDue(on: again.engine.queue); again.flush()
    check(again.state(autoPairID).apply.state == .applied && slow.property(BridgeSettings.automaticPairingKey) as? Bool == true,
          "the retry applies the stored on")
}

/// The bridge side of the real protocol, played by this process: sets the
/// test state name as BTUSBFlexHID.m publish_automatic does.
final class StatePublisher {
    let name: String
    var token: Int32 = NOTIFY_TOKEN_INVALID
    init(_ name: String) { self.name = name; _ = notify_register_check(name, &token) }
    deinit { notify_cancel(token) }
    func publish(pid: pid_t, on: Bool?) {
        let state: UInt64 = on.map { UInt64(UInt32(bitPattern: pid)) << 32 | 2 | ($0 ? 1 : 0) } ?? 0
        notify_set_state(token, state)
        notify_post(name)
    }
}

func testBridgeBus(_ root: String) {
    let me = getpid()
    let name = BridgeSettings.automaticPairingState + ".test.\(me)"
    let path = root + "/bin/bigsurf-btusb"
    let table = FakeProcessTable()
    let publisher = StatePublisher(name)
    publisher.publish(pid: me, on: nil)
    // The preference write stands in for the bridge reading it: it publishes the value it was given.
    let prefs = FakeService(registryID: 1)
    var publishes = true
    prefs.respond = { request, store in
        guard let on = request[BridgeSettings.automaticPairingKey] as? Bool else { return IOReturnCode.badArgument }
        store(BridgeSettings.automaticPairingKey, on)
        if publishes { publisher.publish(pid: me, on: on) }
        return IOReturnCode.success
    }
    let bus = BridgeBus(inner: FakeBus(), table: table, path: path, stateName: name, preferences: { prefs }, timeout: 0.2)
    let queue = DispatchQueue(label: "bridge-bus-test")
    let lock = NSLock()
    var arrived: [DriverService] = [], departed: [UInt64] = []
    func counts() -> (Int, Int) { lock.lock(); defer { lock.unlock() }; return (arrived.count, departed.count) }
    check(bus.watch(className: BridgeSettings.className, queue: queue,
                    arrived: { s in lock.lock(); arrived.append(s); lock.unlock() },
                    departed: { id in lock.lock(); departed.append(id); lock.unlock() }), "the bridge watch starts")
    queue.sync {}
    check(counts() == (0, 0), "no published state: no bridge")

    // Published by a pid that is not a root bridge at the installed path: ignored.
    publisher.publish(pid: me, on: true)
    usleep(50_000); queue.sync {}
    check(counts() == (0, 0), "a state from a process that is not the bridge is ignored")
    table.set(path, [ProcessEntry(pid: me, uid: 501, ignored: 0, caught: 0)])
    publisher.publish(pid: me, on: true)
    usleep(50_000); queue.sync {}
    check(counts() == (0, 0), "a non-root process at the bridge path is ignored")

    table.set(path, [ProcessEntry(pid: me, uid: 0, ignored: 0, caught: 0)])
    publisher.publish(pid: me, on: true)
    check(waitUntil { counts() == (1, 0) }, "the bridge publishing its state arrives")
    guard let service = { lock.lock(); defer { lock.unlock() }; return arrived.first }() else { return }
    check(service.registryID == UInt64(me), "its registry ID is the pid")
    check(Handlers.flexAutomaticPairing.readback(service) == .bool(true), "on is read back from the bridge's state")
    check(Handlers.flexAutomaticPairing.apply(.bool(false), service) == IOReturnCode.success
          && prefs.property(BridgeSettings.automaticPairingKey) as? Bool == false
          && Handlers.flexAutomaticPairing.readback(service) == .bool(false),
          "off: written to the preference and read back once the bridge publishes it")
    queue.sync {}
    check(counts() == (1, 0), "a new value from the same bridge is not a restart")
    publishes = false
    check(Handlers.flexAutomaticPairing.apply(.bool(true), service) == IOReturnCode.notReady
          && Handlers.flexAutomaticPairing.readback(service) == .bool(false),
          "a bridge that does not take the change in time: NotReady, still reads back off")
    check(service.setProperties([BridgeSettings.automaticPairingKey: "on"]) == IOReturnCode.badArgument,
          "only a Bool is written")

    // Another pid takes over (the bridge restarted): the old one departs, the new one arrives.
    let other = me &+ 1
    table.set(path, [ProcessEntry(pid: me, uid: 0, ignored: 0, caught: 0), ProcessEntry(pid: other, uid: 0, ignored: 0, caught: 0)])
    publisher.publish(pid: other, on: false)
    check(waitUntil { counts() == (2, 1) }, "a restarted bridge departs and arrives")
    check(Handlers.flexAutomaticPairing.readback(service) == nil
          && Handlers.flexAutomaticPairing.apply(.bool(true), service) == IOReturnCode.noDevice,
          "the old instance reads nothing back and a write to it is NoDevice")
    if let s = { lock.lock(); defer { lock.unlock() }; return arrived.last as? BridgeService }() {
        check(s.pid == other && Handlers.flexAutomaticPairing.readback(s) == .bool(false), "the new bridge's off is read back")
    } else { check(false, "the new bridge is a BridgeService") }

    // The watcher stops: state 0 departs.
    publisher.publish(pid: other, on: nil)
    check(waitUntil { counts() == (2, 2) }, "state 0 departs")
}
