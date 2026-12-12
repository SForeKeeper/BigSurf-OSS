// SPDX-License-Identifier: BSD-3-Clause
// aced host tests: the real Engine, SettingsStore, Handlers, AceServer and
// AceClient over anonymous XPC, against the doubles in FakeBus.swift.
import Foundation
import XPC

var checks = 0
func check(_ condition: @autoclosure () -> Bool, _ what: String, file: StaticString = #file, line: UInt = #line) {
    checks += 1
    if !condition() {
        FileHandle.standardError.write(Data("FAIL \(what) (\(file):\(line))\n".utf8))
        exit(1)
    }
}

let profileID = "performance.platform-profile"
let sam = "SAMTelemetry"
let quietID = "keyboard.touchpad-quiet-after-typing"
let remapID = "keyboard.key-remap"
let swapID = "keyboard.swap-option-command"
let functionKeysID = "keyboard.function-keys"
let copilotID = "keyboard.copilot-key"
let touchpadClass = "VoodooI2CPrecisionTouchpadHIDEventDriver"
let hidDriverClass = "SurfaceHIDDriver"

struct Rig {
    let engine: Engine
    let bus: FakeBus
    let scheduler: FakeScheduler
    let path: String
    func flush() { engine.queue.sync {} }
    func state(_ id: String = profileID) -> SettingState { engine.snapshot().settings.first { $0.descriptor.id == id }! }
    func set(_ value: String) -> Result<SettingState, WireError> { engine.set(profileID, .choice(value), revalidate: { nil }) }
}

var rigCount = 0
func makeRig(_ root: String, file: Data? = nil, start: Bool = true, handlers: [SettingHandler] = Handlers.installed) -> Rig {
    rigCount += 1
    let dir = root + "/rig\(rigCount)"
    try! FileManager.default.createDirectory(atPath: dir, withIntermediateDirectories: true)
    let path = dir + "/org.bigsurf.ace.plist"
    if let file { FileManager.default.createFile(atPath: path, contents: file) }
    let bus = FakeBus(), scheduler = FakeScheduler()
    let engine = Engine(storePath: path, bus: bus, scheduler: scheduler, handlers: handlers)
    if start { engine.start() }
    return Rig(engine: engine, bus: bus, scheduler: scheduler, path: path)
}

func plist(_ object: Any) -> Data {
    try! PropertyListSerialization.data(fromPropertyList: object, format: .xml, options: 0)
}
func storedFile(_ value: String, version: Int = 1) -> Data {
    plist(["Version": version, "Settings": [profileID: ["type": "choice", "value": value]]])
}
func fileProfile(_ path: String) -> String? {
    guard let d = FileManager.default.contents(atPath: path),
          let p = try? PropertyListSerialization.propertyList(from: d, format: nil) as? [String: Any],
          let s = p["Settings"] as? [String: Any], let e = s[profileID] as? [String: Any] else { return nil }
    return e["value"] as? String
}

func testSchema(_ root: String) {
    let r = makeRig(root)
    let snapshot = r.engine.snapshot()
    check(snapshot.settings.count == Catalog.all.count, "every catalog setting is listed")
    check(snapshot.settings.filter { $0.descriptor.available }.map { $0.descriptor.id }
            == [functionKeysID, swapID, copilotID, quietID, "touchpad.force-click-threshold", "keyboard.flex-haptic-strength", "keyboard.flex-click-pressure",
                remapID, profileID],
          "with no driver present, the settings of covers that come and go and the SAM profile are available")
    let fnLock = snapshot.settings.first { $0.descriptor.id == "keyboard.fn-lock" }!
    check(fnLock.apply.state == .unavailable && fnLock.descriptor.unavailableReason!.contains("0x98"),
          "Fn lock is unavailable: the covers report it as an input only")
    let touch = snapshot.settings.first { $0.descriptor.id == "touch.mode" }!
    check(touch.apply.state == .unavailable && touch.descriptor.unavailableReason!.contains("BigSurfTouchAdapter) is not running"),
          "touch mode is unavailable without the touch adapter")
    let curve = snapshot.settings.first { $0.descriptor.id == "pen.pressure-curve" }!
    check(curve.apply.state == .unavailable && curve.descriptor.unavailableReason!.contains("bigsurf-pen-session) is not installed"),
          "the pen settings are unavailable without the pen helper")
    let drag = snapshot.settings.first { $0.descriptor.id == "touch.one-finger-drag" }!
    check(drag.apply.state == .unavailable && drag.descriptor.unavailableReason!.contains("BigSurfTouchAdapter) is not running"),
          "one-finger drag is unavailable without the touch adapter")
    check(r.state().apply.state == .notStored && r.state().value == nil, "nothing stored, no driver: no value")
    if case .failure(let e) = r.engine.set("touch.mode", .choice("off"), revalidate: { nil }) {
        check(e.code == .unavailable, "an unavailable setting cannot be set")
    } else { check(false, "set of an unavailable setting succeeded") }
    if case .failure(let e) = r.engine.set("no.such", .bool(true), revalidate: { nil }) {
        check(e.code == .unknownSetting, "unknown setting")
    } else { check(false, "unknown setting accepted") }
    if case .failure(let e) = r.set("turbo") { check(e.code == .invalidValue, "a choice not offered is invalid") }
    else { check(false, "invalid choice accepted") }
    if case .failure(let e) = r.engine.set(profileID, .bool(true), revalidate: { nil }) {
        check(e.code == .invalidValue, "a value of the wrong type is invalid")
    } else { check(false, "wrong-typed value accepted") }
    check(!FileManager.default.fileExists(atPath: r.path), "rejected sets write no file")
    // Without a stored value the driver's own value is shown and nothing is written.
    let s = FakeSAM(id: 0x10, profile: 3)
    r.bus.publish(sam, s.service); r.flush()
    check(s.service.writeCount == 0, "a driver with nothing stored is left at its default")
    check(r.state().value == .choice("better-performance") && !r.state().stored, "unset value reads back from the driver")
}

func testReapplyOnArrival(_ root: String) {
    let r = makeRig(root, file: storedFile("best-performance"))
    check(r.state().apply.state == .noDriver && r.state().stored, "stored value waits for the driver")
    let first = FakeSAM(id: 0x100, profile: 1)
    r.bus.publish(sam, first.service); r.flush()
    check(first.service.writes.count == 1 && first.service.writes[0].count == 1, "one single-key write on arrival")
    check(first.profile == 4, "stored profile applied to the arriving driver")
    check(r.state().apply == ApplyStatus(.applied, instances: 1), "applied after read-back")
    // Detach/reattach or kext reload: the instance goes, a new one comes with its default.
    r.bus.terminate(sam, 0x100); r.flush()
    check(r.state().apply.state == .noDriver, "no instance after termination")
    let second = FakeSAM(id: 0x101, profile: 1)
    r.bus.publish(sam, second.service); r.flush()
    check(second.profile == 4 && second.service.writeCount == 1, "reapplied to the new instance")
    // Swap: the new instance appears before the old one terminates.
    let third = FakeSAM(id: 0x102, profile: 2)
    r.bus.publish(sam, third.service); r.flush()
    check(third.profile == 4 && second.service.writeCount == 1, "only the new instance is written")
    check(r.state().apply == ApplyStatus(.applied, instances: 2), "both instances hold the value")
    r.bus.terminate(sam, 0x101); r.flush()
    check(r.state().apply == ApplyStatus(.applied, instances: 1), "the remaining instance still holds it")
    // Quiesce -> Ready keeps the registry ID but loses the EC profile. A
    // matched re-publication must restore it without restarting the engine.
    third.service.publish("PlatformProfile", NSNumber(value: 1))
    var changes = 0
    let token = r.engine.subscribe { event in changes += event.changed.filter { $0.descriptor.id == profileID }.count }
    r.bus.publish(sam, third.service); r.flush()
    check(third.profile == 4 && third.service.writeCount == 2, "same-ID Ready re-publication restores the stored profile")
    check(r.state().apply == ApplyStatus(.applied, instances: 1), "re-publication does not duplicate the instance")
    check(changes == 0, "restoring the same state sends no duplicate observation")
    // Another reset remains observable; this is not a one-shot Ready path.
    third.service.publish("PlatformProfile", NSNumber(value: 2))
    r.bus.publish(sam, third.service); r.flush()
    check(third.profile == 4 && third.service.writeCount == 3, "a second Ready also reapplies once")
    r.bus.terminate(sam, third.service.registryID); r.flush()
    check(r.state().apply.state == .noDriver && changes == 1, "true departure removes the republished instance once")
    r.engine.unsubscribe(token)

    // An instance present when the watch is installed is applied just once.
    let initial = makeRig(root, file: storedFile("best-performance"), start: false)
    let existing = FakeSAM(id: 0x103)
    initial.bus.publish(sam, existing.service)
    initial.engine.start(); initial.flush()
    check(existing.profile == 4 && existing.service.writeCount == 1, "initial matching applies the profile exactly once")

    // Re-publication keeps the ordinary no-store, read-only and boot-hold rules.
    let unset = makeRig(root)
    let defaultSAM = FakeSAM(id: 0x104, profile: 3)
    unset.bus.publish(sam, defaultSAM.service); unset.flush()
    unset.bus.publish(sam, defaultSAM.service); unset.flush()
    check(defaultSAM.profile == 3 && defaultSAM.service.writeCount == 0, "re-publication without a stored profile writes nothing")
    let readOnly = makeRig(root, file: storedFile("best-performance", version: 999))
    let readOnlySAM = FakeSAM(id: 0x105, profile: 2)
    readOnly.bus.publish(sam, readOnlySAM.service); readOnly.flush()
    readOnly.bus.publish(sam, readOnlySAM.service); readOnly.flush()
    check(readOnly.engine.store.readOnly && readOnlySAM.profile == 2 && readOnlySAM.service.writeCount == 0,
          "re-publication with a read-only settings file writes nothing")
    let profile = Handlers.samPlatformProfile
    let heldHandler = SettingHandler(settingID: profile.settingID, className: profile.className,
                                     apply: profile.apply, readback: profile.readback, retryable: profile.retryable,
                                     bootHold: { "test-profile-hold" })
    let held = makeRig(root, file: storedFile("best-performance"), handlers: [heldHandler])
    let heldSAM = FakeSAM(id: 0x106, profile: 2)
    held.bus.publish(sam, heldSAM.service); held.flush()
    held.bus.publish(sam, heldSAM.service); held.flush()
    check(heldSAM.profile == 2 && heldSAM.service.writeCount == 0 && held.state().apply.state == .bootArgument,
          "re-publication preserves the boot-argument hold")
    check(fileProfile(held.path) == "best-performance", "boot-held re-publication preserves the stored preference")
}

func testNotReady(_ root: String) {
    let r = makeRig(root, file: storedFile("battery-saver"))
    let s = FakeSAM(id: 0x200, ready: false)
    r.bus.publish(sam, s.service); r.flush()
    check(r.state().apply.state == .pending, "NotReady leaves the value pending")
    check(r.scheduler.delays == [1], "first retry after 1 s")
    r.scheduler.runDue(on: r.engine.queue)
    check(r.scheduler.delays == [2] && s.service.writeCount == 2, "second attempt, next retry after 2 s")
    s.ready = true // the hub's Ready
    r.scheduler.runDue(on: r.engine.queue)
    check(s.profile == 2 && r.state().apply.state == .applied && r.scheduler.delays.isEmpty, "applied once ready")
    // A driver that never becomes ready is given up after the last delay.
    let r2 = makeRig(root, file: storedFile("battery-saver"))
    let never = FakeSAM(id: 0x201, ready: false)
    r2.bus.publish(sam, never.service); r2.flush()
    var seen: [Double] = []
    while !r2.scheduler.delays.isEmpty { seen += r2.scheduler.delays; r2.scheduler.runDue(on: r2.engine.queue) }
    check(seen == Engine.retryDelays, "retries follow 1, 2, 4, 8, 16, 30 s")
    check(never.service.writeCount == 1 + Engine.retryDelays.count, "one write per attempt")
    check(r2.state().apply.state == .refused && r2.state().apply.detail!.contains("not-ready"), "gives up as refused")
    never.ready = true
    r2.bus.publish(sam, never.service); r2.flush()
    check(never.profile == 2 && never.service.writeCount == 2 + Engine.retryDelays.count
            && r2.state().apply == ApplyStatus(.applied, instances: 1),
          "same-ID Ready recovers even after retries were exhausted")
    // A new instance (reattach) starts over.
    let fresh = FakeSAM(id: 0x202, ready: true)
    r2.bus.publish(sam, fresh.service); r2.flush()
    check(fresh.profile == 2, "a new instance is applied after the old one gave up")
    // A set while a retry is scheduled cancels the stale retry.
    let r3 = makeRig(root, file: storedFile("battery-saver"))
    let slow = FakeSAM(id: 0x203, ready: false)
    r3.bus.publish(sam, slow.service); r3.flush()
    slow.ready = true
    _ = r3.set("balanced")
    let before = slow.service.writeCount
    r3.scheduler.runDue(on: r3.engine.queue)
    check(slow.service.writeCount == before && slow.profile == 1, "a superseded retry does not rewrite")
    let r4 = makeRig(root, file: storedFile("best-performance"))
    let resuming = FakeSAM(id: 0x204, ready: false)
    r4.bus.publish(sam, resuming.service); r4.flush()
    resuming.ready = true
    r4.bus.publish(sam, resuming.service); r4.flush()
    check(resuming.profile == 4 && resuming.service.writeCount == 2, "Ready applies immediately while an old retry is pending")
    r4.scheduler.runDue(on: r4.engine.queue)
    check(resuming.service.writeCount == 2 && r4.scheduler.delays.isEmpty, "Ready invalidates the old retry instead of applying twice")
}

func testRefusal(_ root: String) {
    let r = makeRig(root)
    let a = FakeSAM(id: 0x300), b = FakeSAM(id: 0x301)
    r.bus.publish(sam, a.service); r.bus.publish(sam, b.service); r.flush()
    guard case .success(let ok) = r.set("battery-saver") else { return check(false, "first set") }
    check(ok.apply == ApplyStatus(.applied, instances: 2) && fileProfile(r.path) == "battery-saver", "set stored and applied")
    // One instance refuses: nothing stored, the other gets the stored value back.
    b.service.respond = { _, _ in IOReturnCode.badArgument }
    if case .failure(let e) = r.set("best-performance") {
        check(e.code == .refused && e.message.contains("bad-argument"), "refusal reported with the driver's code")
    } else { check(false, "a refused value was accepted") }
    check(fileProfile(r.path) == "battery-saver", "the refused value is not stored")
    check(a.service.profileWrites.suffix(2) == [4, 2] && a.profile == 2, "the accepting instance is restored")
    check(r.state().value == .choice("battery-saver") && r.state().apply.state == .applied, "state shows the stored value")
    // A driver that acknowledges but reads back another value.
    b.service.respond = { _, store in store("PlatformProfile", NSNumber(value: 3)); return IOReturnCode.success }
    if case .failure(let e) = r.set("balanced") {
        check(e.code == .refused && e.message.contains("reads back better-performance"), "read-back mismatch is a refusal")
    } else { check(false, "a mismatching read-back was accepted") }
    check(fileProfile(r.path) == "battery-saver", "mismatch stores nothing")
    // Firmware IOError (failed TMP write, driver already rolled back) is retried, and stored.
    let r2 = makeRig(root)
    let f = FakeSAM(id: 0x302); f.failing = [4]
    r2.bus.publish(sam, f.service); r2.flush()
    guard case .success(let pending) = r2.set("best-performance") else { return check(false, "io-error set") }
    check(pending.apply.state == .pending && fileProfile(r2.path) == "best-performance", "IOError: stored and retried")
    f.failing = []
    r2.scheduler.runDue(on: r2.engine.queue)
    check(f.profile == 4 && r2.state().apply.state == .applied, "the retry applies it")
    // Store failure (disk full): nothing stored, the driver gets the old value back.
    r.engine.queue.sync { r.engine.store.writeFault = { ENOSPC } }
    b.service.respond = a.service.respond
    let writesBefore = a.service.writeCount
    if case .failure(let e) = r.set("better-performance") {
        check(e.code == .storeFailed && e.message.contains("No space"), "a full disk fails the set")
    } else { check(false, "set succeeded without a file") }
    check(fileProfile(r.path) == "battery-saver" && a.service.writeCount == writesBefore + 2 && a.profile == 2,
          "after a store failure the driver holds the stored value")
    let leftovers = (try? FileManager.default.contentsOfDirectory(atPath: (r.path as NSString).deletingLastPathComponent)) ?? []
    check(leftovers == ["org.bigsurf.ace.plist"], "no temporary file is left behind")
}

func testFiles(_ root: String) {
    // Garbage.
    let g = makeRig(root, file: Data("\u{0}\u{1}not a plist".utf8))
    check(g.engine.store.status.contains("moved to"), "a corrupt file is moved aside")
    check(FileManager.default.fileExists(atPath: g.path + ".corrupt") && !FileManager.default.fileExists(atPath: g.path),
          "the corrupt file is kept as .corrupt")
    let s = FakeSAM(id: 0x400)
    g.bus.publish(sam, s.service); g.flush()
    check(s.service.writeCount == 0, "nothing from a corrupt file is applied")
    if case .success = g.set("balanced") { check(fileProfile(g.path) == "balanced", "a new file is written after a reset") }
    else { check(false, "set after reset failed") }
    // No integer version, or an older version than any aced wrote.
    for bad in [plist(["Settings": [:]]), plist(["Version": true, "Settings": [:]]), storedFile("balanced", version: 0),
                plist(["Version": 1]), plist(["a", "b"])] {
        let r = makeRig(root, file: bad)
        check(r.engine.store.status.contains("unreadable") && r.engine.store.values.isEmpty, "unusable file reset")
    }
    // A newer aced's file: untouched, nothing applied, sets refused.
    let newer = storedFile("best-performance", version: 2)
    let n = makeRig(root, file: newer)
    check(n.engine.store.readOnly && n.engine.snapshot().file.contains("newer"), "newer file is read-only")
    let t = FakeSAM(id: 0x401)
    n.bus.publish(sam, t.service); n.flush()
    check(t.service.writeCount == 0, "nothing applied from a newer file")
    if case .failure(let e) = n.set("balanced") { check(e.code == .readOnly, "sets refused with a newer file") }
    else { check(false, "set over a newer file") }
    check(FileManager.default.contents(atPath: n.path) == newer, "the newer file is byte-identical")
    // Entries the current schema does not accept are dropped; the rest load.
    let mixed = plist(["Version": 1, "Settings": [
        profileID: ["type": "choice", "value": "better-performance"],
        "touch.retired-setting": ["type": "bool", "value": true],
        "pen.pressure-curve": ["type": "choice", "value": "extra-firm"],
        "keyboard.fn-lock": ["type": "colour", "value": "red"]]])
    let m = makeRig(root, file: mixed)
    check(m.engine.store.values == [profileID: .choice("better-performance")], "only valid entries load")
    check(m.engine.store.status.contains("touch.retired-setting") && m.engine.store.status.contains("pen.pressure-curve")
          && m.engine.store.status.contains("keyboard.fn-lock"), "dropped entries are named")
    // The written file round-trips.
    _ = m.set("balanced")
    let reread = makeRig(root, file: FileManager.default.contents(atPath: m.path)!)
    check(reread.engine.store.values == [profileID: .choice("balanced")] && reread.engine.store.status == "ok",
          "a written file loads back")
    let mode = (try? FileManager.default.attributesOfItem(atPath: m.path)[.posixPermissions] as? Int) ?? 0
    check(mode == 0o644, "the settings file is 0644")
}

// MARK: XPC

final class Box<T> { private let lock = NSLock(); private var v: T; init(_ v: T) { self.v = v }
    var value: T { get { lock.lock(); defer { lock.unlock() }; return v } set { lock.lock(); v = newValue; lock.unlock() } } }

func serve(_ root: String, console: FakeConsole, file: Data? = nil) -> (Rig, AceServer, xpc_endpoint_t) {
    let r = makeRig(root, file: file)
    let listener = AceServer.anonymousListener()
    let server = AceServer(engine: r.engine, authorizer: Authorizer(console: console), listener: listener)
    server.start()
    return (r, server, xpc_endpoint_create(listener))
}

func testXPC(_ root: String) {
    let me = getuid()
    let console = FakeConsole(me)
    let (r, server, endpoint) = serve(root, console: console)
    let s = FakeSAM(id: 0x500)
    r.bus.publish(sam, s.service); r.flush()

    let client = AceClient(endpoint: endpoint, expectedServerUid: me)
    let events = Box<[SettingState]>([])
    let got = DispatchSemaphore(value: 0)
    let closed = DispatchSemaphore(value: 0)
    client.start(onEvent: { e in events.value += e.changed; got.signal() }, onClose: { _ in closed.signal() })
    guard case .success(let sub) = client.sendSync(Request(op: .subscribe)) else { return check(false, "subscribe") }
    check(sub.snapshot?.settings.count == Catalog.all.count, "subscribe returns the snapshot")
    guard case .success(let set) = client.sendSync(Request(op: .set, id: profileID, value: .choice("best-performance")))
    else { return check(false, "set over XPC") }
    check(set.state?.apply.state == .applied && s.profile == 4, "set over XPC reaches the driver")
    check(got.wait(timeout: .now() + 5) == .success && events.value.last?.value == .choice("best-performance"),
          "subscriber is told about the change")
    // Driver arrival is pushed too. SAMTelemetry also serves touch.posture-rules,
    // whose event may come first: wait for the profile's.
    func profileEvent(_ state: ApplyStatus.State) -> Bool {
        while got.wait(timeout: .now() + 5) == .success {
            if events.value.last(where: { $0.descriptor.id == profileID })?.apply.state == state { return true }
        }
        return false
    }
    r.bus.terminate(sam, 0x500); r.flush()
    check(profileEvent(.noDriver), "departure event")
    let s2 = FakeSAM(id: 0x501)
    r.bus.publish(sam, s2.service); r.flush()
    check(profileEvent(.applied) && s2.profile == 4, "reattach event after the reapply")

    // A client that expects a root daemon refuses this one.
    let wantsRoot = AceClient(endpoint: endpoint, expectedServerUid: 0)
    if case .failure(let e) = wantsRoot.sendSync(Request(op: .snapshot)) {
        check(e.code == .transport && e.message.contains("not 0"), "client checks the daemon's uid")
    } else { check(false, "client accepted a non-root daemon") }

    // Unauthorised: another user at the console.
    console.set(me + 1)
    let writes = s2.service.writeCount
    let other = AceClient(endpoint: endpoint, expectedServerUid: me)
    if case .failure(let e) = other.sendSync(Request(op: .set, id: profileID, value: .choice("balanced"))) {
        check(e.code == .denied, "a peer that is not the console user is denied")
    } else { check(false, "unauthorised set accepted") }
    check(s2.service.writeCount == writes && fileProfile(r.path) == "best-performance", "denied set changes nothing")
    if case .failure(let e) = other.sendSync(Request(op: .snapshot)) {
        // The closed connection reconnects as a new peer, which is denied again.
        check(e.code == .denied || e.code == .transport, "a denied peer stays denied: \(e)")
    } else { check(false, "a denied peer got a snapshot") }
    // The subscription of the previous console user ends at its next event.
    r.bus.terminate(sam, 0x501); r.flush()
    check(closed.wait(timeout: .now() + 5) == .success, "a console change closes the old subscription")
    // Nobody at the console (loginwindow).
    console.set(nil)
    let nobody = AceClient(endpoint: endpoint, expectedServerUid: me)
    if case .failure(let e) = nobody.sendSync(Request(op: .snapshot)) { check(e.code == .noConsole, "no console user: \(e)") }
    else { check(false, "read allowed without a console user") }
    // The console changes between admission and commit: the set is not committed.
    console.set(me)
    let late = makeRig(root)
    let s3 = FakeSAM(id: 0x502)
    late.bus.publish(sam, s3.service); late.flush()
    let result = late.engine.set(profileID, .choice("balanced"), revalidate: {
        console.set(me + 1); return Authorizer(console: console).check(peerUid: me)
    })
    if case .failure(let e) = result { check(e.code == .denied, "commit-time recheck denies") }
    else { check(false, "a set committed after the console changed") }
    check(s3.service.writeCount == 0 && !FileManager.default.fileExists(atPath: late.path), "nothing written or stored")
    console.set(me)

    // A malformed request closes its peer.
    let raw = xpc_connection_create_from_endpoint(endpoint)
    let rawClosed = DispatchSemaphore(value: 0)
    xpc_connection_set_event_handler(raw) { o in if xpc_get_type(o) == XPC_TYPE_ERROR { rawClosed.signal() } }
    xpc_connection_resume(raw)
    let junk = xpc_dictionary_create(nil, nil, 0)
    xpc_dictionary_set_string(junk, "json", "not data")
    let junkReply = xpc_connection_send_message_with_reply_sync(raw, junk)
    check(xpc_get_type(junkReply) == XPC_TYPE_ERROR, "a malformed request gets no reply")
    xpc_connection_cancel(raw)
    withExtendedLifetime(server) {}
}

func testConcurrentSets(_ root: String) {
    let me = getuid()
    let (r, server, endpoint) = serve(root, console: FakeConsole(me))
    let s = FakeSAM(id: 0x600)
    r.bus.publish(sam, s.service); r.flush()
    let choices = ["battery-saver", "balanced", "better-performance", "best-performance"]
    let failures = Box(0)
    let clients = (0..<8).map { _ in AceClient(endpoint: endpoint, expectedServerUid: me) }
    DispatchQueue.concurrentPerform(iterations: clients.count) { i in
        for n in 0..<12 {
            let value = choices[(i + n) % choices.count]
            if case .failure = clients[i].sendSync(Request(op: .set, id: profileID, value: .choice(value))) {
                failures.value += 1
            }
        }
    }
    r.flush()
    check(failures.value == 0, "every concurrent set succeeds")
    check(s.service.overlaps == 0, "the driver never sees two writes at once")
    check(s.service.writeCount == 8 * 12, "one driver write per set")
    let stored = fileProfile(r.path)
    let profileName = Handlers.platformProfiles.first { $0.value == s.profile! }!.key
    check(stored == profileName, "the file holds the value the driver last took")
    check(r.state().value == .choice(profileName) && r.state().apply.state == .applied, "the engine agrees")
    // Peer limit: aced keeps at most maxPeers connections.
    let extra = (0..<(AceWire.maxPeers - clients.count)).map { _ in AceClient(endpoint: endpoint, expectedServerUid: me) }
    for c in extra { if case .failure = c.sendSync(Request(op: .snapshot)) { failures.value += 1 } }
    check(failures.value == 0, "up to maxPeers peers are served")
    let overflow = AceClient(endpoint: endpoint, expectedServerUid: me)
    if case .failure(let e) = overflow.sendSync(Request(op: .snapshot)) { check(e.code == .transport, "one more peer is refused") }
    else { check(false, "peer limit not enforced") }
    clients[0].cancel()
    usleep(200_000)
    let after = AceClient(endpoint: endpoint, expectedServerUid: me)
    if case .success = after.sendSync(Request(op: .snapshot)) { check(true, "a closed peer frees its slot") }
    else { check(false, "slot not freed") }
    withExtendedLifetime(server) {}
}

func storedSettings(_ settings: [String: Any]) -> Data { plist(["Version": 1, "Settings": settings]) }

// QuietTimeAfterTyping on each cover touchpad instance: applied from
// the app, reapplied to a reattached or swapped cover's new instance.
func testTouchpadQuietTime(_ root: String) {
    let r = makeRig(root, file: storedSettings([quietID: ["type": "integer", "value": 800]]))
    let typeCover = FakeTouchpad(id: 0x300)
    r.bus.publish(touchpadClass, typeCover.service); r.flush()
    check(typeCover.quiet == 800 && typeCover.service.writes.count == 1 && typeCover.service.writes[0].count == 1,
          "stored quiet time written alone on arrival")
    check(r.state(quietID).apply == ApplyStatus(.applied, instances: 1), "quiet time applied after read-back")
    // Cover swap: the Flex's touchpad is a second instance; the parked Type
    // Cover keeps its instance and value.
    let flex = FakeTouchpad(id: 0x301)
    r.bus.publish(touchpadClass, flex.service); r.flush()
    check(flex.quiet == 800 && typeCover.service.writeCount == 1, "the new cover's touchpad gets the stored value")
    guard case .success = r.engine.set(quietID, .integer(0), revalidate: { nil }) else { return check(false, "set 0 ms") }
    check(typeCover.quiet == 0 && flex.quiet == 0, "a set reaches every cover touchpad")
    if case .failure(let e) = r.engine.set(quietID, .integer(150), revalidate: { nil }) {
        check(e.code == .invalidValue, "a value off the 100 ms step is invalid")
    } else { check(false, "150 ms accepted") }
    if case .failure(let e) = r.engine.set(quietID, .integer(2100), revalidate: { nil }) {
        check(e.code == .invalidValue, "a value above 2000 ms is invalid")
    } else { check(false, "2100 ms accepted") }
    check(typeCover.service.writeCount == 2, "invalid values write nothing")
    // Detach/reattach that re-creates the event driver: a new instance.
    r.bus.terminate(touchpadClass, 0x300); r.flush()
    let again = FakeTouchpad(id: 0x302)
    r.bus.publish(touchpadClass, again.service); r.flush()
    check(again.quiet == 0, "reapplied to the re-created touchpad driver")
}

// one KeyRemap table on SurfaceHIDDriver, written in order and read back.
func testKeyRemap(_ root: String) {
    let ctrlFn = UsagePair(fromPage: 0x01, fromUsage: 0x97, toPage: 0x07, toUsage: 0xE0)
    let swapA = UsagePair(fromPage: 0x07, fromUsage: 0xE0, toPage: 0x07, toUsage: 0xE3)
    let swapB = UsagePair(fromPage: 0x07, fromUsage: 0xE3, toPage: 0x07, toUsage: 0xE0)
    let media = UsagePair(fromPage: 0x07, fromUsage: 0x40, toPage: 0x0C, toUsage: 0xCD)
    let r = makeRig(root)
    let driver = FakeHIDDriver(id: 0x400)
    r.bus.publish(hidDriverClass, driver.service); r.flush()
    check(driver.service.writeCount == 0 && r.state(remapID).value == .usageMap([]), "nothing stored: the driver's empty table")
    guard case .success = r.engine.set(remapID, .usageMap([swapA, swapB, media]), revalidate: { nil })
    else { return check(false, "modifier swap and media key accepted") }
    let sent = driver.service.writes.last?["KeyRemap"] as? [[String: NSNumber]]
    check(sent?.count == 3 && sent?[2]["ToPage"] == 0x0C && sent?[2]["ToUsage"] == 0xCD && driver.service.writes.last?.count == 1,
          "the table goes alone, in order")
    check(r.state(remapID).apply == ApplyStatus(.applied, instances: 1), "remap applied after read-back")
    for bad in [[UsagePair(fromPage: 0x07, fromUsage: 0x04, toPage: 0x07, toUsage: 0x04)],
                [UsagePair(fromPage: 0x07, fromUsage: 0xE0, toPage: 0x01, toUsage: 0x97)],
                [UsagePair(fromPage: 0x09, fromUsage: 0x01, toPage: 0x07, toUsage: 0x04)],
                [swapA, UsagePair(fromPage: 0x07, fromUsage: 0xE0, toPage: 0x07, toUsage: 0xE2)],
                Array(repeating: media, count: 33)] {
        if case .failure(let e) = r.engine.set(remapID, .usageMap(bad), revalidate: { nil }) {
            check(e.code == .invalidValue, "invalid table refused before any write: \(bad.count) pair(s)")
        } else { check(false, "invalid table accepted") }
    }
    check(driver.service.writeCount == 1, "refused tables write nothing")
    guard case .success = r.engine.set(remapID, .usageMap([ctrlFn]), revalidate: { nil })
    else { return check(false, "Fn as a source accepted") }
    // The SAM HID nub re-created (cover reprobe, kext reload): a new driver
    // instance, not ready at first, gets the stored table on the retry.
    r.bus.terminate(hidDriverClass, 0x400); r.flush()
    let fresh = FakeHIDDriver(id: 0x401)
    fresh.ready = false
    r.bus.publish(hidDriverClass, fresh.service); r.flush()
    check(r.state(remapID).apply.state == .pending && r.scheduler.delays == [1], "NotReady is retried")
    fresh.ready = true
    r.scheduler.runDue(on: r.engine.queue)
    check(fresh.table?.count == 1 && (fresh.table?[0]["FromUsage"] as? NSNumber) == 0x97
          && r.state(remapID).apply.state == .applied, "the stored table reaches the new instance")
}

// the Option/Command exchange and the top-row choice on SurfaceHIDDriver:
// each key written alone, read back, and written again to a re-created driver.
func testKeyOptions(_ root: String) {
    let r = makeRig(root, file: storedSettings([swapID: ["type": "bool", "value": true]]))
    let driver = FakeHIDDriver(id: 0x410)
    r.bus.publish(hidDriverClass, driver.service); r.flush()
    check(driver.service.writes.count == 1 && driver.service.writes[0].count == 1
          && driver.service.writes[0]["KeyModifierSwap"] as? Bool == true,
          "the stored swap is written alone on arrival; nothing else is stored")
    check(r.state(swapID).apply == ApplyStatus(.applied, instances: 1) && r.state(swapID).value == .bool(true),
          "swap applied after read-back")
    check(r.state(functionKeysID).value == .choice("special"), "the driver's default top row is read back")
    guard case .success = r.engine.set(functionKeysID, .choice("standard"), revalidate: { nil })
    else { return check(false, "standard function keys accepted") }
    check(driver.service.writes.last?.count == 1 && driver.service.writes.last?["KeyFunctionRow"] as? String == "standard"
          && r.state(functionKeysID).apply.state == .applied, "the top-row choice goes alone and is read back")
    if case .failure(let e) = r.engine.set(functionKeysID, .choice("media"), revalidate: { nil }) {
        check(e.code == .invalidValue, "an unknown top-row choice is invalid")
    } else { check(false, "unknown choice accepted") }
    check(driver.service.writeCount == 2, "the refused choice writes nothing")
    // Detach/reattach that re-creates the SAM HID nub: a new driver instance
    // starts with the defaults and gets both stored values.
    r.bus.terminate(hidDriverClass, 0x410); r.flush()
    let fresh = FakeHIDDriver(id: 0x411)
    r.bus.publish(hidDriverClass, fresh.service); r.flush()
    check(fresh.service.property("KeyModifierSwap") as? Bool == true
          && fresh.service.property("KeyFunctionRow") as? String == "standard"
          && fresh.service.writes.allSatisfy { $0.count == 1 },
          "both stored values reach the new instance, one key per write")
    guard case .success = r.engine.set(swapID, .bool(false), revalidate: { nil }) else { return check(false, "swap off") }
    check(fresh.service.property("KeyModifierSwap") as? Bool == false && r.state(swapID).value == .bool(false),
          "swap turned off")
}

// the Copilot key's target on SurfaceHIDDriver: stored, written alone,
// read back, and re-sent to a re-created driver.
func testCopilotKey(_ root: String) {
    let r = makeRig(root, file: storedSettings([copilotID: ["type": "choice", "value": "right-option"]]))
    let driver = FakeHIDDriver(id: 0x420)
    r.bus.publish(hidDriverClass, driver.service); r.flush()
    check(driver.service.writes.count == 1 && driver.service.writes[0].count == 1
          && driver.service.writes[0]["KeyCopilotTarget"] as? String == "right-option"
          && r.state(copilotID).apply == ApplyStatus(.applied, instances: 1),
          "the stored Copilot target is written alone on arrival and read back")
    // "action" needs the touch agent, which this rig has not: CopilotActionTests.
    for target in Handlers.copilotTargets where target != CopilotKey.actionTarget {
        guard case .success = r.engine.set(copilotID, .choice(target), revalidate: { nil })
        else { return check(false, "Copilot target \(target) accepted") }
        check(driver.service.writes.last?.count == 1 && driver.service.property("KeyCopilotTarget") as? String == target
              && r.state(copilotID).value == .choice(target) && r.state(copilotID).apply.state == .applied,
              "Copilot target \(target) reaches the driver and reads back")
    }
    let writes = driver.service.writeCount
    if case .failure(let e) = r.engine.set(copilotID, .choice("launcher"), revalidate: { nil }) {
        check(e.code == .invalidValue && driver.service.writeCount == writes, "an unknown Copilot target is refused unwritten")
    } else { check(false, "unknown Copilot target accepted") }
    guard case .success = r.engine.set(copilotID, .choice("f13"), revalidate: { nil }) else { return check(false, "f13") }
    check(storedChoice(r.path, copilotID) == .choice("f13"), "the Copilot target is stored")
    // Detach/reattach: the new instance starts as-sent and gets the stored target.
    r.bus.terminate(hidDriverClass, 0x420); r.flush()
    let fresh = FakeHIDDriver(id: 0x421)
    fresh.ready = false
    r.bus.publish(hidDriverClass, fresh.service); r.flush()
    check(r.state(copilotID).apply.state == .pending, "NotReady is retried")
    fresh.ready = true
    r.scheduler.runDue(on: r.engine.queue)
    check(fresh.service.property("KeyCopilotTarget") as? String == "f13" && r.state(copilotID).apply.state == .applied,
          "the stored Copilot target reaches the new instance")
}

func runDaemonTests(root: String) {
    testSchema(root)
    testTouchpadQuietTime(root)
    testKeyRemap(root)
    testKeyOptions(root)
    testCopilotKey(root)
    runCopilotActionTests(root: root)
    runPenTopButtonActionTests(root: root)
    runPanelRefreshTests(root: root)
    runFrameMeterTests(root: root)   // Ace S10
    runFlexKeyMappingTests(root: root)
    testOneFingerDrag(root)
    testOnscreenKeyboard(root)
    testAgentBus(root)
    testTouchDriverSettings(root)
    runVirtualTouchSettingsTests(root: root)
    testTouchAgentPreferences(root)
    testScrollInversion(root)
    runGestureBindingsTests(root)
    testPenSettings(root)
    testPenCurvePoints(root)
    testFlexTouchpadSettings(root)
    testForceClickThreshold(root)
    testButtonSettings(root)
    testBridgeSetting(root)
    testBridgeBus(root)
    runSwitch2Tests(root)
    runPerformanceTests(root)
    runBatteryTests(root)
    testPostureRuleSchema(root)
    testPostureRuleSequence(root)
    testReapplyOnArrival(root)
    testNotReady(root)
    testRefusal(root)
    testFiles(root)
    testXPC(root)
    testConcurrentSets(root)
    testFlexRepairRunner()
    testFlexRepairXPC(root)
    testSystemPowerAction()
    testPmsetWriterDeadline()
    testLockTimeAction()
    testLockTimeReading()
    testLoginLockCookie(root)
    runFieldTests(root)
    runStatusTests(root: root)
}
