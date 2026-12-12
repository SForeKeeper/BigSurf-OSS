// SPDX-License-Identifier: BSD-3-Clause
// Host tests for Nintendo Switch 2 Pro Controller settings, Switch2Bus,
// Switch2Service, notify state bit encoding, and ActionRunner control commands.
import Foundation
import notify

private func fakeSwitch2Service(id: UInt64, properties: [String: Any] = [:]) -> FakeService {
    let s = FakeService(registryID: id, properties: properties)
    s.respond = { request, store in
        for (k, v) in request { store(k, v) }
        return IOReturnCode.success
    }
    return s
}

private final class Switch2StatePublisher {
    let name: String
    var token: Int32 = NOTIFY_TOKEN_INVALID
    init(_ name: String) { self.name = name; _ = notify_register_check(name, &token) }
    deinit { if token != NOTIFY_TOKEN_INVALID { notify_cancel(token) } }
    func publish(_ raw: UInt64) {
        notify_set_state(token, raw)
        notify_post(name)
    }
}

func testSwitch2StateCodec() {
    check(Switch2Settings.decodeState(0) == nil, "zero notify state is unpublished")
    check(Switch2Settings.decodeState(1) == nil, "published bit with pid 0 is invalid")

    let pairing = Switch2Settings.encodeState(pid: 4242, state: .pairing, pairingRemainingSec: 47, hasRemembered: true)
    let decoded = Switch2Settings.decodeState(pairing)
    check(decoded == Switch2NotifyState(pid: 4242, state: .pairing, pairingRemainingSec: 47, hasRemembered: true),
          "pairing notify state round-trips pid, state, countdown, and remembered flag")

    let connected = Switch2Settings.encodeState(pid: 99, state: .connected, pairingRemainingSec: 0, hasRemembered: true)
    check(Switch2Settings.decodeState(connected)
          == Switch2NotifyState(pid: 99, state: .connected, pairingRemainingSec: 0, hasRemembered: true),
          "connected notify state round-trips")

    let idle = Switch2Settings.encodeState(pid: 77, state: .idle, pairingRemainingSec: 0, hasRemembered: false)
    check(Switch2Settings.decodeState(idle)
          == Switch2NotifyState(pid: 77, state: .idle, pairingRemainingSec: 0, hasRemembered: false),
          "idle notify state round-trips")
}

func testSwitch2Settings(_ root: String) {
    let r = makeRig(root)
    for id in [Switch2Settings.connectionModeID, Switch2Settings.layoutID, Switch2Settings.deadzoneID,
               Switch2Settings.glMappingID, Switch2Settings.grMappingID] {
        check(r.state(id).apply.state == .unavailable
              && r.state(id).descriptor.unavailableReason == Switch2Settings.notRunning,
              "\(id) is unavailable while bigsurf-switch2 is absent")
    }

    let svc = fakeSwitch2Service(id: 501)
    r.bus.publish(Switch2Settings.className, svc); r.flush()

    // Defaults read back when preference keys are absent.
    check(r.state(Switch2Settings.connectionModeID).value == .choice("manual"), "default connection mode is manual")
    check(r.state(Switch2Settings.layoutID).value == .choice("xbox"), "default layout is xbox")
    check(r.state(Switch2Settings.deadzoneID).value == .integer(5), "default deadzone is 5%")
    check(r.state(Switch2Settings.glMappingID).value == .choice("none"), "default GL mapping is none")
    check(r.state(Switch2Settings.grMappingID).value == .choice("none"), "default GR mapping is none")

    // Apply valid settings and verify preference keys written.
    guard case .success = r.engine.set(Switch2Settings.connectionModeID, .choice("remembered"), revalidate: { nil }),
          case .success = r.engine.set(Switch2Settings.layoutID, .choice("nintendo"), revalidate: { nil }),
          case .success = r.engine.set(Switch2Settings.deadzoneID, .integer(12), revalidate: { nil }),
          case .success = r.engine.set(Switch2Settings.glMappingID, .choice("l3"), revalidate: { nil }),
          case .success = r.engine.set(Switch2Settings.grMappingID, .choice("rb"), revalidate: { nil }) else {
        check(false, "setting valid Switch 2 preferences succeeds"); return
    }
    check(svc.property(Switch2Settings.connectionModeKey) as? String == "remembered", "ConnectionMode written")
    check(svc.property(Switch2Settings.layoutKey) as? String == "nintendo", "Layout written")
    check((svc.property(Switch2Settings.deadzoneKey) as? NSNumber)?.intValue == 12, "Deadzone written")
    check(svc.property(Switch2Settings.glMappingKey) as? String == "l3", "GLMapping written")
    check(svc.property(Switch2Settings.grMappingKey) as? String == "rb", "GRMapping written")

    // Invalid deadzone and choice values are refused.
    if case .failure(let e) = r.engine.set(Switch2Settings.deadzoneID, .integer(26), revalidate: { nil }) {
        check(e.code == .invalidValue, "deadzone above 25% is refused")
    } else { check(false, "deadzone 26 refused") }
    if case .failure(let e) = r.engine.set(Switch2Settings.layoutID, .choice("playstation"), revalidate: { nil }) {
        check(e.code == .invalidValue, "unknown layout is refused")
    } else { check(false, "unknown layout refused") }

    // Daemon restarts: stored values are reapplied automatically.
    r.bus.terminate(Switch2Settings.className, 501); r.flush()
    check(r.state(Switch2Settings.layoutID).apply.state == .unavailable, "service departed: unavailable")
    let restarted = fakeSwitch2Service(id: 502)
    r.bus.publish(Switch2Settings.className, restarted); r.flush()
    check(restarted.property(Switch2Settings.layoutKey) as? String == "nintendo"
          && (restarted.property(Switch2Settings.deadzoneKey) as? NSNumber)?.intValue == 12
          && restarted.property(Switch2Settings.glMappingKey) as? String == "l3",
          "restarted bigsurf-switch2 receives all stored settings")
}

func testSwitch2Bus(_ root: String) {
    let me = getpid()
    let name = Switch2Settings.stateNotification + ".test.\(me)"
    let path = root + "/bin/bigsurf-switch2"
    let table = FakeProcessTable()
    let publisher = Switch2StatePublisher(name)
    publisher.publish(0)

    let prefs = fakeSwitch2Service(id: 1)
    let bus = Switch2Bus(inner: FakeBus(), table: table, path: path, stateName: name, preferences: { prefs })
    let queue = DispatchQueue(label: "switch2-bus-test")
    let lock = NSLock()
    var arrived: [DriverService] = [], departed: [UInt64] = []
    func counts() -> (Int, Int) { lock.lock(); defer { lock.unlock() }; return (arrived.count, departed.count) }

    check(bus.watch(className: Switch2Settings.className, queue: queue,
                    arrived: { s in lock.lock(); arrived.append(s); lock.unlock() },
                    departed: { id in lock.lock(); departed.append(id); lock.unlock() }),
          "Switch2Bus watch starts")
    queue.sync {}
    check(counts() == (0, 0), "unpublished state does not arrive")

    // Non-root process is ignored.
    table.set(path, [ProcessEntry(pid: me, uid: 501, ignored: 0, caught: 0)])
    publisher.publish(Switch2Settings.encodeState(pid: me, state: .idle))
    usleep(50_000); queue.sync {}
    check(counts() == (0, 0), "non-root bigsurf-switch2 is ignored")

    // Root process arrives.
    table.set(path, [ProcessEntry(pid: me, uid: 0, ignored: 0, caught: 0)])
    publisher.publish(Switch2Settings.encodeState(pid: me, state: .idle))
    check(waitUntil { counts() == (1, 0) }, "root bigsurf-switch2 arrives")
    guard let service = { lock.lock(); defer { lock.unlock() }; return arrived.first }() else { return }
    check(service.registryID == UInt64(me), "registryID matches pid")
    check(Handlers.switch2Layout.apply(.choice("nintendo"), service) == IOReturnCode.success
          && Handlers.switch2Layout.readback(service) == .choice("nintendo"),
          "Switch2Service writes and reads back preferences")

    // State update from same pid does not cause a restart.
    publisher.publish(Switch2Settings.encodeState(pid: me, state: .pairing, pairingRemainingSec: 55))
    usleep(50_000); queue.sync {}
    check(counts() == (1, 0), "pairing state transition on same pid is not a restart")

    // Clearing state to 0 departs the service.
    publisher.publish(0)
    check(waitUntil { counts() == (1, 1) }, "state 0 departs Switch2Service")
    check(Handlers.switch2Layout.apply(.choice("xbox"), service) == IOReturnCode.noDevice,
          "departed Switch2Service returns NoDevice")
}

func testSwitch2Actions() {
    let table = FakeProcessTable()
    let prefs = fakeSwitch2Service(id: 1)
    let runner = ActionRunner(table: table, switch2Preferences: { prefs })
    let path = ActionRunner.switch2Path

    // Unavailable when bigsurf-switch2 is not running.
    let pairDesc = runner.descriptors().first { $0.id == ActionCatalog.switch2Pair }
    check(pairDesc?.unavailableReason == Switch2Settings.notRunning, "Switch 2 pair action unavailable without daemon")
    if let e = runner.perform(ActionCatalog.switch2Pair, revalidate: { nil }) {
        check(e.code == .unavailable, "perform pair without daemon returns unavailable")
    } else { check(false, "perform pair without daemon refused") }

    // Available when 1 root process runs; sequence increments per command.
    table.set(path, [ProcessEntry(pid: 601, uid: 0, ignored: 0, caught: 0)])
    check(runner.descriptors().first { $0.id == ActionCatalog.switch2Pair }?.unavailableReason == nil,
          "Switch 2 pair action available when root daemon runs")

    check(runner.perform(ActionCatalog.switch2Pair, revalidate: { nil }) == nil, "pair command succeeds")
    check(prefs.property(Switch2Settings.pendingCommandKey) as? String == "pair"
          && (prefs.property(Switch2Settings.pendingCommandSeqKey) as? NSNumber)?.intValue == 1,
          "pair writes PendingCommand=pair and PendingCommandSeq=1")

    check(runner.perform(ActionCatalog.switch2Cancel, revalidate: { nil }) == nil, "cancel command succeeds")
    check(prefs.property(Switch2Settings.pendingCommandKey) as? String == "cancel"
          && (prefs.property(Switch2Settings.pendingCommandSeqKey) as? NSNumber)?.intValue == 2,
          "cancel increments PendingCommandSeq to 2")

    check(runner.perform(ActionCatalog.switch2Connect, revalidate: { nil }) == nil, "connect command succeeds")
    check(prefs.property(Switch2Settings.pendingCommandKey) as? String == "connect"
          && (prefs.property(Switch2Settings.pendingCommandSeqKey) as? NSNumber)?.intValue == 3,
          "connect increments PendingCommandSeq to 3")

    check(runner.perform(ActionCatalog.switch2Disconnect, revalidate: { nil }) == nil, "disconnect command succeeds")
    check(prefs.property(Switch2Settings.pendingCommandKey) as? String == "disconnect"
          && (prefs.property(Switch2Settings.pendingCommandSeqKey) as? NSNumber)?.intValue == 4,
          "disconnect increments PendingCommandSeq to 4")

    check(runner.perform(ActionCatalog.switch2Forget, revalidate: { nil }) == nil, "forget command succeeds")
    check(prefs.property(Switch2Settings.pendingCommandKey) as? String == "forget"
          && (prefs.property(Switch2Settings.pendingCommandSeqKey) as? NSNumber)?.intValue == 5,
          "forget increments PendingCommandSeq to 5")

    // Authorization recheck denial writes nothing.
    let denied = runner.perform(ActionCatalog.switch2Pair, revalidate: { WireError(.denied, "not console") })
    check(denied?.code == .denied && (prefs.property(Switch2Settings.pendingCommandSeqKey) as? NSNumber)?.intValue == 5,
          "denied action does not increment seq")

    // Duplicate daemon processes are refused as unavailable.
    table.set(path, [ProcessEntry(pid: 601, uid: 0, ignored: 0, caught: 0),
                     ProcessEntry(pid: 602, uid: 0, ignored: 0, caught: 0)])
    check(runner.perform(ActionCatalog.switch2Pair, revalidate: { nil })?.code == .unavailable,
          "duplicate bigsurf-switch2 processes refused")
}

func runSwitch2Tests(_ root: String) {
    testSwitch2StateCodec()
    testSwitch2Settings(root)
    testSwitch2Bus(root)
    testSwitch2Actions()
    testSwitch2ButtonSettings(root)
    testSwitch2PressCounter()
}

/// The button routes and Ace actions through aced's handlers: defaults, Capture's
/// refused pad route, and only actions the app performs itself.
func testSwitch2ButtonSettings(_ root: String) {
    let r = makeRig(root)
    let svc = fakeSwitch2Service(id: 601)
    r.bus.publish(Switch2Settings.className, svc); r.flush()
    check(r.state(Switch2Button.capture.routeID).value == .choice("ace"), "Capture goes to Ace by default")
    check(r.state(Switch2Button.home.routeID).value == .choice("pad"), "Home goes to the pad by default")
    check(r.state(Switch2Button.c.routeID).value == .choice("pad"), "C goes to the pad by default")
    check(r.state(Switch2Button.capture.actionID).value == .action(GestureAction("screenshot")),
          "Capture's Ace action is a screenshot by default")
    if case .failure(let e) = r.engine.set(Switch2Button.capture.routeID, .choice("pad"), revalidate: { nil }) {
        check(e.code == .invalidValue, "Capture has no pad route")
    } else { check(false, "Capture pad route refused") }
    let chrome = GestureAction("open-app", bundle: "com.google.Chrome")
    guard case .success = r.engine.set(Switch2Button.home.routeID, .choice("ace"), revalidate: { nil }),
          case .success = r.engine.set(Switch2Button.home.actionID, .action(chrome), revalidate: { nil }) else {
        check(false, "Home to an Ace action that opens Chrome is accepted"); return
    }
    check(svc.property(Switch2Button.home.routeKey) as? String == "ace", "HomeRoute written")
    check(r.state(Switch2Button.home.actionID).value == .action(chrome), "HomeAction reads back")
    if case .success = r.engine.set(Switch2Button.c.actionID, .action(GestureAction("mission-control")), revalidate: { nil }) {
        check(false, "an action only the touch agent performs is refused for a controller button")
    }
}

/// Switch2PressCounter on press words as bigsurf-switch2 writes them
/// (bt_switch2_encode_ace_press_word): coalesced posts, restarts and the first read.
func testSwitch2PressCounter() {
    func word(gen: UInt64, capture: UInt64 = 0, home: UInt64 = 0, c: UInt64 = 0) -> UInt64 {
        1 | (gen << 1) | (capture << 16) | (home << 32) | (c << 48)
    }
    var counter = Switch2PressCounter()
    check(counter.accept(word(gen: 7, capture: 5)).isEmpty, "the first word is a baseline")
    check(counter.accept(word(gen: 7, capture: 0x8000 | 6)) == [.capture: 1], "one press")
    check(counter.accept(word(gen: 7, capture: 6)).isEmpty, "a release runs nothing")
    check(counter.accept(word(gen: 7, capture: 8, home: 1)) == [.capture: 2, .home: 1],
          "coalesced posts run every press once")
    check(Switch2PressWord(word(gen: 7, capture: 0x8000 | 8, c: 0x8000))?.held == [.capture, .c], "held bits decode")
    check(counter.accept(0).isEmpty, "the daemon stops")
    check(counter.accept(word(gen: 9, capture: 1)) == [.capture: 1], "a restarted daemon counts from 0")
    var wrap = Switch2PressCounter()
    _ = wrap.accept(word(gen: 3, capture: 0x7fff))
    check(wrap.accept(word(gen: 3, capture: 0)) == [.capture: 1], "the count wraps at 15 bits")
    check(wrap.accept(word(gen: 3, capture: 100)).isEmpty, "a jump no person makes is dropped")
}
