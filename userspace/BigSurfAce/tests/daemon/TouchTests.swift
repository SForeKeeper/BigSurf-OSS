// SPDX-License-Identifier: BSD-3-Clause
// touch pane: TouchOneFingerDrag on the touch adapter, the on-screen
// keyboard agent's OnscreenKeyboard preference, and AgentBus routing.
import Foundation

let dragID = "touch.one-finger-drag"
let keyboardID = "touch.onscreen-keyboard"
let adapterClass = "BigSurfTouchAdapter"

func storedChoice(_ path: String, _ id: String) -> SettingValue? {
    guard let d = FileManager.default.contents(atPath: path),
          let p = try? PropertyListSerialization.propertyList(from: d, format: nil) as? [String: Any],
          let s = p["Settings"] as? [String: Any], let e = s[id] as? [String: Any] else { return nil }
    switch e["type"] as? String {
    case "choice": return (e["value"] as? String).map { .choice($0) }
    case "bool": return (e["value"] as? Bool).map { .bool($0) }
    case "integer": return (e["value"] as? Int).map { .integer($0) }
    case "curve":
        guard let v = e["value"] as? [String: Int], let x1 = v["x1"], let y1 = v["y1"], let x2 = v["x2"], let y2 = v["y2"] else { return nil }
        return .curve(PressureCurve(x1, y1, x2, y2))
    default: return nil
    }
}

func testOneFingerDrag(_ root: String) {
    // No adapter (a Mac without the touchscreen): unavailable, nothing written, the stored value kept.
    let r = makeRig(root, file: storedSettings([dragID: ["type": "choice", "value": "scroll"]]))
    check(r.state(dragID).apply.state == .unavailable && !r.state(dragID).descriptor.available
          && r.state(dragID).descriptor.unavailableReason!.contains("not running"), "absent adapter: unavailable with the reason")
    if case .failure(let e) = r.engine.set(dragID, .choice("pointer"), revalidate: { nil }) {
        check(e.code == .unavailable && e.message.contains("BigSurfTouchAdapter"), "absent adapter: a set is refused as unavailable")
    } else { check(false, "set without the adapter succeeded") }
    check(storedChoice(r.path, dragID) == .choice("scroll"), "the refused set keeps the stored value")

    // The adapter appears (boot, kext load): the stored mode is written alone and read back.
    let adapter = FakeTouchAdapter(id: 0x500)
    r.bus.publish(adapterClass, adapter.service); r.flush()
    check(adapter.service.writes.count == 1 && adapter.service.writes[0].count == 1 && adapter.mode == "scroll",
          "stored mode written alone on arrival")
    check(r.state(dragID).descriptor.available && r.state(dragID).apply == ApplyStatus(.applied, instances: 1),
          "available and applied once the adapter is present")

    guard case .success(let set) = r.engine.set(dragID, .choice("pointer"), revalidate: { nil })
    else { return check(false, "set pointer") }
    check(set.apply.state == .applied && adapter.mode == "pointer" && storedChoice(r.path, dragID) == .choice("pointer"),
          "set reaches the adapter and is persisted")
    if case .failure(let e) = r.engine.set(dragID, .choice("tap"), revalidate: { nil }) {
        check(e.code == .invalidValue, "a mode the adapter does not offer is invalid")
    } else { check(false, "invalid mode accepted") }

    // The adapter refuses a caller that is neither administrator nor console user.
    adapter.service.respond = { _, _ in IOReturnCode.notPrivileged }
    if case .failure(let e) = r.engine.set(dragID, .choice("scroll"), revalidate: { nil }) {
        check(e.code == .refused && e.message.contains("not-privileged"), "the adapter's refusal is reported with its code")
    } else { check(false, "a refused mode was accepted") }
    check(storedChoice(r.path, dragID) == .choice("pointer") && adapter.mode == "pointer", "a refused mode is not stored")

    // Driver reload: unavailable while gone; the new instance before its gate exists is retried.
    r.bus.terminate(adapterClass, 0x500); r.flush()
    check(r.state(dragID).apply.state == .unavailable, "unavailable again after the adapter terminates")
    let fresh = FakeTouchAdapter(id: 0x501, mode: "pointer")
    fresh.ready = false
    fresh.service.publish("TouchOneFingerDrag", "scroll")
    r.bus.publish(adapterClass, fresh.service); r.flush()
    check(r.state(dragID).apply.state == .pending && r.scheduler.delays == [1], "NotReady on arrival is retried")
    fresh.ready = true
    r.scheduler.runDue(on: r.engine.queue)
    check(fresh.mode == "pointer" && r.state(dragID).apply.state == .applied, "the stored mode reaches the new instance")

    // Nothing stored: the adapter's own mode is shown and nothing is written.
    let u = makeRig(root)
    let own = FakeTouchAdapter(id: 0x510, mode: "scroll")
    u.bus.publish(adapterClass, own.service); u.flush()
    check(own.service.writeCount == 0 && u.state(dragID).value == .choice("scroll") && u.state(dragID).apply.state == .notStored,
          "unset mode reads back from the adapter")
}

func testOnscreenKeyboard(_ root: String) {
    let r = makeRig(root)
    check(r.state(keyboardID).apply.state == .unavailable
          && r.state(keyboardID).descriptor.unavailableReason!.contains("not installed"), "no agent: unavailable with the reason")
    let prefs = FakeAgentPreferences()
    r.bus.publish(AgentPreferences.touchKeyboardClass, prefs.service); r.flush()
    check(prefs.service.writeCount == 0 && r.state(keyboardID).value == .bool(true), "unset: the agent's default, on")
    guard case .success(let off) = r.engine.set(keyboardID, .bool(false), revalidate: { nil }) else { return check(false, "set off") }
    check(off.apply == ApplyStatus(.applied, instances: 1) && prefs.onscreenKeyboard == false
          && prefs.service.writes.last?.count == 1 && storedChoice(r.path, keyboardID) == .bool(false),
          "off is written to the agent's preference and persisted")
    prefs.writable = false
    if case .failure(let e) = r.engine.set(keyboardID, .bool(true), revalidate: { nil }) {
        check(e.code == .refused && e.message.contains("io-error"), "a failed preferences write is a refusal")
    } else { check(false, "an unwritable preference was accepted") }
    check(storedChoice(r.path, keyboardID) == .bool(false), "the refused value is not stored")

    // aced restarts (boot): the stored switch is written again.
    let again = makeRig(root, file: storedSettings([keyboardID: ["type": "bool", "value": false]]))
    let p2 = FakeAgentPreferences()
    p2.service.publish(AgentPreferences.onscreenKeyboardKey, true)
    again.bus.publish(AgentPreferences.touchKeyboardClass, p2.service); again.flush()
    check(p2.onscreenKeyboard == false && again.state(keyboardID).apply.state == .applied, "stored switch reapplied at start")
}

func testAgentBus(_ root: String) {
    let launchAgent = root + "/org.bigsurf.touch-keyboard.plist"
    let prefs = FakeAgentPreferences()
    func engine(_ dir: String) -> (Engine, FakeBus) {
        try! FileManager.default.createDirectory(atPath: root + "/" + dir, withIntermediateDirectories: true)
        let drivers = FakeBus()
        let bus = AgentBus(drivers: drivers, agents: [AgentPreferences.touchKeyboardClass:
                                                        AgentBus.Agent(launchAgentPath: launchAgent, service: { prefs.service })])
        let e = Engine(storePath: root + "/" + dir + "/org.bigsurf.ace.plist", bus: bus, scheduler: FakeScheduler())
        e.start(); e.queue.sync {}
        return (e, drivers)
    }
    func state(_ e: Engine, _ id: String) -> SettingState { e.snapshot().settings.first { $0.descriptor.id == id }! }
    let (without, drivers) = engine("agentbus1")
    check(state(without, keyboardID).apply.state == .unavailable, "no LaunchAgent plist: the agent is absent")
    let adapter = FakeTouchAdapter(id: 0x520)
    drivers.publish(adapterClass, adapter.service); without.queue.sync {}
    check(state(without, dragID).descriptor.available, "driver classes still go to the driver bus")
    FileManager.default.createFile(atPath: launchAgent, contents: Data())
    let (with, _) = engine("agentbus2")
    check(state(with, keyboardID).descriptor.available && state(with, keyboardID).value == .bool(true),
          "an installed LaunchAgent makes the agent present")

    // The real preferences service, against a domain given as an absolute
    // path (CFPreferences then uses that file, not ~/Library/Preferences).
    let domain = root + "/agent-preferences"
    let real = AgentPreferences(domain: domain, user: kCFPreferencesCurrentUser, host: kCFPreferencesAnyHost)
    check(real.property(AgentPreferences.onscreenKeyboardKey) == nil, "a fresh domain has no switch")
    check(real.setProperties([AgentPreferences.onscreenKeyboardKey: false]) == IOReturnCode.success
          && (real.property(AgentPreferences.onscreenKeyboardKey) as? Bool) == false, "the switch is written and read back")
    check(Handlers.onscreenKeyboard.readback(real) == .bool(false), "the handler reads the written switch")
    real.remove(AgentPreferences.onscreenKeyboardKey)
    check(real.property(AgentPreferences.onscreenKeyboardKey) == nil, "the test switch is removed")
    check(!FileManager.default.fileExists(atPath: NSHomeDirectory() + "/Library/Preferences/agent-preferences.plist"),
          "the test domain stays in the test directory")
}

// the adapter's other string settings: each written alone, read back
// from publishTouch, a stored set reapplied to a new adapter one key per write.
func testTouchDriverSettings(_ root: String) {
    let r = makeRig(root)
    for id in ["touch.mode", "touch.trackpad-gestures", "touch.shell-gestures", "touch.profile", "touch.rotation"] {
        check(r.state(id).apply.state == .unavailable && r.state(id).descriptor.unavailableReason!.contains("not running"),
              id + ": unavailable without the adapter")
    }
    let adapter = FakeTouchAdapter(id: 0x530)
    adapter.service.publish("TouchRotation", "90")
    r.bus.publish(adapterClass, adapter.service); r.flush()
    check(adapter.service.writeCount == 0 && r.state("touch.mode").value == .choice("direct-pointer+trackpad-gestures")
          && r.state("touch.trackpad-gestures").value == .choice("all") && r.state("touch.profile").value == .choice("standard"),
          "nothing stored: the adapter's published values are shown and nothing is written")
    check(r.state("touch.rotation").value == .integer(90) && r.state("touch.rotation").descriptor.available,
          "rotation reads the agent-set TouchRotation")
    if case .failure(let e) = r.engine.set("touch.rotation", .integer(180), revalidate: { nil }) {
        check(e.code == .invalidValue && adapter.service.writeCount == 0, "rotation is read-only: the agent owns it")
    } else { check(false, "rotation was set") }

    check(r.state("touch.edge-swipe-actions").value == .choice("trackpad"), "edge swipes read TouchEdgeSwipes back")
    let sets: [(String, String, String)] = [("touch.mode", "TouchMode", "trackpad"),
                                            ("touch.edge-swipe-actions", "TouchEdgeSwipes", "none"),
                                            ("touch.trackpad-gestures", "TouchTrackpadGestures", "rotate,multi"),
                                            ("touch.shell-gestures", "TouchShellGestures", "windows"),
                                            ("touch.profile", "TouchProfile", "raw")]
    for (id, key, value) in sets {
        guard case .success(let s) = r.engine.set(id, .choice(value), revalidate: { nil }) else { return check(false, "set " + id) }
        check(s.apply == ApplyStatus(.applied, instances: 1) && adapter.string(key) == value
              && adapter.service.writes.last.map { $0.count == 1 && ($0[key] as? String) == value } == true
              && storedChoice(r.path, id) == .choice(value), id + " is written alone, read back and stored")
    }
    if case .failure(let e) = r.engine.set("touch.trackpad-gestures", .choice("multi,zoom"), revalidate: { nil }) {
        check(e.code == .invalidValue, "a non-canonical gesture list is not offered")
    } else { check(false, "non-canonical gesture list accepted") }

    // The adapter reloads: every stored setting is written to the new instance, one key per write.
    r.bus.terminate(adapterClass, 0x530); r.flush()
    let fresh = FakeTouchAdapter(id: 0x531)
    r.bus.publish(adapterClass, fresh.service); r.flush()
    check(fresh.service.writes.count == 5 && fresh.service.writes.allSatisfy { $0.count == 1 }
          && fresh.string("TouchMode") == "trackpad" && fresh.string("TouchTrackpadGestures") == "rotate,multi"
          && fresh.string("TouchShellGestures") == "windows" && fresh.string("TouchProfile") == "raw"
          && fresh.string("TouchEdgeSwipes") == "none", "every stored touch setting reaches the new adapter, each alone")
    check(fresh.string("TouchRotation") == "0", "rotation is never written")
}

// the touch agent's TouchAccessibilityProfile and RawTouchApps preferences.
func testTouchAgentPreferences(_ root: String) {
    let r = makeRig(root)
    check(r.state("touch.raw-apps").apply.state == .unavailable
          && r.state("touch.automatic-profile").descriptor.unavailableReason!.contains("not installed"),
          "no agent: unavailable with the reason")
    let prefs = FakeAgentPreferences()
    r.bus.publish(AgentPreferences.touchKeyboardClass, prefs.service); r.flush()
    check(r.state("touch.automatic-profile").value == .choice("auto") && r.state("touch.raw-apps").value == .textList([]),
          "unset: the agent's defaults, automatic and no raw apps")
    guard case .success = r.engine.set("touch.automatic-profile", .choice("off"), revalidate: { nil })
    else { return check(false, "set automatic profile") }
    check(prefs.service.property(AgentPreferences.accessibilityProfileKey) as? String == "off",
          "off is written as TouchAccessibilityProfile")
    let apps = ["com.adobe.Photoshop", "org.blenderfoundation.blender"]
    guard case .success(let s) = r.engine.set("touch.raw-apps", .textList(apps), revalidate: { nil })
    else { return check(false, "set raw apps") }
    check(s.apply.state == .applied && prefs.service.property(AgentPreferences.rawTouchAppsKey) as? [String] == apps
          && prefs.service.writes.last?.count == 1, "the bundle IDs are written as the RawTouchApps array")
    for (bad, what) in [(["com.example app"], "a space"), (["a.b", "a.b"], "a duplicate"), ([""], "an empty entry"),
                        ((0...32).map { "app.n\($0)" }, "33 entries")] {
        if case .failure(let e) = r.engine.set("touch.raw-apps", .textList(bad), revalidate: { nil }) {
            check(e.code == .invalidValue, "a list with " + what + " is invalid")
        } else { check(false, "a list with " + what + " was accepted") }
    }
    check(prefs.service.property(AgentPreferences.rawTouchAppsKey) as? [String] == apps, "invalid lists write nothing")
    let other = prefs.service.property(AgentPreferences.accessibilityProfileKey)
    prefs.service.publish(AgentPreferences.accessibilityProfileKey, "something")
    check(Handlers.touchAutomaticProfile.readback(prefs.service) == .choice("off"), "the agent treats any other string as off")
    prefs.service.publish(AgentPreferences.accessibilityProfileKey, other)

    // The real preferences service stores the array as a plist array.
    let real = AgentPreferences(domain: root + "/agent-raw-apps", user: kCFPreferencesCurrentUser, host: kCFPreferencesAnyHost)
    check(Handlers.touchRawApps.apply(.textList(apps), real) == IOReturnCode.success
          && Handlers.touchRawApps.readback(real) == .textList(apps), "RawTouchApps round-trips through CFPreferences")
    real.remove(AgentPreferences.rawTouchAppsKey)

    // The command line takes a comma-separated list; "none" clears it.
    let d = Catalog.descriptor("touch.raw-apps")!
    check(parseValue("com.a.b, org.c", for: d) == .textList(["com.a.b", "org.c"]) && parseValue("none", for: d) == .textList([])
          && parseValue("a,,b", for: d) == .textList(["a", "", "b"]), "aced set parses a bundle ID list")
}

// the touch agent's scroll inversions: one Bool per device kind in its domain.
func testScrollInversion(_ root: String) {
    let kinds = [("scroll.invert-mouse", AgentPreferences.scrollInvertMouseKey),
                 ("scroll.invert-touchpad", AgentPreferences.scrollInvertTouchpadKey),
                 ("scroll.invert-touchscreen", AgentPreferences.scrollInvertTouchscreenKey)]
    let r = makeRig(root)
    for (id, _) in kinds {
        check(r.state(id).apply.state == .unavailable && r.state(id).descriptor.unavailableReason!.contains("not installed"),
              id + ": unavailable without the agent")
    }
    let prefs = FakeAgentPreferences()
    r.bus.publish(AgentPreferences.touchKeyboardClass, prefs.service); r.flush()
    check(prefs.service.writeCount == 0 && kinds.allSatisfy { r.state($0.0).value == .bool(false) },
          "unset: nothing written, no kind inverted")
    guard case .success(let s) = r.engine.set("scroll.invert-mouse", .bool(true), revalidate: { nil })
    else { return check(false, "set mouse inverted") }
    check(s.apply == ApplyStatus(.applied, instances: 1)
          && prefs.service.property(AgentPreferences.scrollInvertMouseKey) as? Bool == true
          && prefs.service.writes.last.map { $0.count == 1 } == true && storedChoice(r.path, "scroll.invert-mouse") == .bool(true),
          "mouse inverted: ScrollInvertMouse written alone and stored")
    guard case .success = r.engine.set("scroll.invert-touchpad", .bool(false), revalidate: { nil })
    else { return check(false, "set touchpad") }
    check(prefs.service.property(AgentPreferences.scrollInvertTouchpadKey) as? Bool == false
          && prefs.service.property(AgentPreferences.scrollInvertTouchscreenKey) == nil,
          "touchpad written as false; the touchscreen key is untouched")
    if case .failure(let e) = r.engine.set("scroll.invert-touchscreen", .choice("yes"), revalidate: { nil }) {
        check(e.code == .invalidValue && prefs.service.property(AgentPreferences.scrollInvertTouchscreenKey) == nil,
              "a non-Bool is invalid and writes nothing")
    } else { check(false, "a non-Bool inversion was accepted") }
    prefs.writable = false
    if case .failure(let e) = r.engine.set("scroll.invert-mouse", .bool(false), revalidate: { nil }) {
        check(e.code == .refused && e.message.contains("io-error"), "a failed preferences write is a refusal")
    } else { check(false, "an unwritable preference was accepted") }
    check(storedChoice(r.path, "scroll.invert-mouse") == .bool(true), "the refused value is not stored")

    // aced restarts: both stored inversions reach the agent's domain on arrival, each alone.
    let again = makeRig(root, file: storedSettings(["scroll.invert-mouse": ["type": "bool", "value": true],
                                                    "scroll.invert-touchpad": ["type": "bool", "value": false]]))
    let p2 = FakeAgentPreferences()
    p2.service.publish(AgentPreferences.scrollInvertTouchpadKey, true)
    again.bus.publish(AgentPreferences.touchKeyboardClass, p2.service); again.flush()
    check(p2.service.property(AgentPreferences.scrollInvertMouseKey) as? Bool == true
          && p2.service.property(AgentPreferences.scrollInvertTouchpadKey) as? Bool == false
          && p2.service.writes.allSatisfy { $0.count == 1 }
          && again.state("scroll.invert-mouse").apply.state == .applied
          && again.state("scroll.invert-touchscreen").apply.state == .notStored,
          "stored inversions reapplied when the agent arrives")

    let real = AgentPreferences(domain: root + "/agent-scroll", user: kCFPreferencesCurrentUser, host: kCFPreferencesAnyHost)
    check(Handlers.scrollInvertMouse.apply(.bool(true), real) == IOReturnCode.success
          && Handlers.scrollInvertMouse.readback(real) == .bool(true), "ScrollInvertMouse round-trips through CFPreferences")
    real.remove(AgentPreferences.scrollInvertMouseKey)
    check(Handlers.scrollInvertMouse.readback(real) == .bool(false), "an absent key reads as not inverted")
    let standard = AgentBus.standardAgents[AgentPreferences.touchKeyboardClass]!.service() as? AgentPreferences
    check(standard?.notification == "org.bigsurf.touch-keyboard.settings",
          "the agent's preferences post org.bigsurf.touch-keyboard.settings after a write, so it applies them at once")
}

// TouchBus: stored and live touch settings apply to both BigSurfTouchAdapter and
// BigSurfVirtualTouch, including late arrival and reload, while BigSurfVirtualTouch's
// TouchRotation stays 0 and touch.rotation continues reading the built-in panel.
func runVirtualTouchSettingsTests(root: String) {
    let dir = root + "/virtual-touch"
    try! FileManager.default.createDirectory(atPath: dir, withIntermediateDirectories: true)
    let path = dir + "/org.bigsurf.ace.plist"
    FileManager.default.createFile(atPath: path, contents: storedSettings([
        "touch.one-finger-drag": ["type": "choice", "value": "scroll"],
        "touch.mode": ["type": "choice", "value": "trackpad"],
        "touch.edge-swipe-actions": ["type": "choice", "value": "none"],
        "touch.trackpad-gestures": ["type": "choice", "value": "rotate,multi"],
        "touch.shell-gestures": ["type": "choice", "value": "windows"],
        "touch.profile": ["type": "choice", "value": "raw"],
        gesturesID: encodedSetting(.gestureBindings(edgeThirds)),
    ]))
    let agent = FakeAgentPreferences()
    let handlers = Handlers.installed.map { $0.settingID == gesturesID ? Handlers.gestureBindings(agent: { agent.service }) : $0 }
    let bus = FakeBus(), scheduler = FakeScheduler()
    let engine = Engine(storePath: path, bus: TouchBus(inner: bus), scheduler: scheduler, handlers: handlers)
    engine.start()
    let r = Rig(engine: engine, bus: bus, scheduler: scheduler, path: path)
    r.flush()

    // Built-in panel arrives first with TouchRotation=90 from bigsurf-touch-keyboard.
    let panel = FakeTouchAdapter(id: 0x620)
    panel.service.publish("TouchRotation", "90")
    bus.publish(TouchBus.adapterClass, panel.service); r.flush()
    check(panel.string("TouchMode") == "trackpad" && panel.mode == "scroll"
          && panel.string("TouchRotation") == "90" && r.state("touch.rotation").value == .integer(90),
          "panel takes stored settings and keeps its 90-degree rotation")

    // BigSurfVirtualTouch arrives later with a lower registry ID (IOResources matches early):
    // it receives every stored touch setting, its TouchRotation stays 0, and touch.rotation
    // still reports the built-in panel's 90 degrees.
    let virtual = FakeTouchAdapter(id: 0x510, virtual: true)
    bus.publish(TouchBus.virtualClass, virtual.service); r.flush()
    check(virtual.mode == "scroll" && virtual.string("TouchMode") == "trackpad"
          && virtual.string("TouchEdgeSwipes") == "none" && virtual.string("TouchTrackpadGestures") == "rotate,multi"
          && virtual.string("TouchShellGestures") == "windows" && virtual.string("TouchProfile") == "raw",
          "late-arriving BigSurfVirtualTouch receives every stored touch setting")
    check(virtual.string("TouchRotation") == "0", "virtual TouchRotation stays 0")
    check(r.state("touch.rotation").value == .integer(90) && r.state("touch.rotation").apply.instances == 1,
          "touch.rotation reads the built-in panel even when BigSurfVirtualTouch has a lower registry ID")
    check(r.state("touch.mode").apply == ApplyStatus(.applied, instances: 2),
          "touch.mode tracks both touch services")

    // Acceptance: `aced set touch.mode direct-pointer` sets both services to direct-pointer,
    // while virtual TouchRotation stays 0.
    guard case .success(let modeState) = engine.set("touch.mode", .choice("direct-pointer"), revalidate: { nil })
    else { return check(false, "set touch.mode direct-pointer") }
    check(modeState.apply == ApplyStatus(.applied, instances: 2)
          && panel.string("TouchMode") == "direct-pointer" && virtual.string("TouchMode") == "direct-pointer"
          && virtual.string("TouchRotation") == "0",
          "direct-pointer reaches both BigSurfTouchAdapter and BigSurfVirtualTouch with virtual TouchRotation=0")

    // Virtual device restarts/reloads: fresh instance gets direct-pointer without touching panel.
    let panelWrites = panel.service.writeCount
    bus.terminate(TouchBus.virtualClass, 0x510); r.flush()
    check(r.state("touch.mode").apply == ApplyStatus(.applied, instances: 1), "one instance while virtual device is absent")
    let virtualFresh = FakeTouchAdapter(id: 0x511, virtual: true)
    bus.publish(TouchBus.virtualClass, virtualFresh.service); r.flush()
    check(virtualFresh.string("TouchMode") == "direct-pointer" && virtualFresh.mode == "scroll"
          && virtualFresh.string("TouchRotation") == "0" && panel.service.writeCount == panelWrites
          && r.state("touch.mode").apply == ApplyStatus(.applied, instances: 2),
          "republished BigSurfVirtualTouch receives stored settings while panel is untouched")

    // GestureBindings across both services share one generation on set and on late arrival.
    let bindPanel = FakeBindingsAdapter(id: 0x710)
    let bindVirtual = FakeBindingsAdapter(id: 0x705, virtual: true)
    let bus2 = FakeBus(), sched2 = FakeScheduler()
    let agent2 = FakeAgentPreferences()
    let engine2 = Engine(storePath: dir + "/bindings.plist", bus: TouchBus(inner: bus2), scheduler: sched2,
                         handlers: [Handlers.gestureBindings(agent: { agent2.service })])
    engine2.start()
    let r2 = Rig(engine: engine2, bus: bus2, scheduler: sched2, path: dir + "/bindings.plist")
    bus2.publish(TouchBus.adapterClass, bindPanel.service); r2.flush()
    guard case .success = engine2.set(gesturesID, .gestureBindings(edgeThirds), revalidate: { nil })
    else { return check(false, "set bindings on panel") }
    check(bindPanel.generation == 1 && agentTable(agent2)?.generation == 1, "panel and agent start at generation 1")
    bus2.publish(TouchBus.virtualClass, bindVirtual.service); r2.flush()
    check(bindVirtual.generation == 1 && bindPanel.generation == 1 && agentTable(agent2)?.generation == 1
          && r2.state(gesturesID).apply == ApplyStatus(.applied, instances: 2),
          "late-arriving BigSurfVirtualTouch shares active gesture bindings generation with panel and agent")
    let kernelOnly = [edgeBinding("bottom", 0, 1000, "dock")]
    guard case .success = engine2.set(gesturesID, .gestureBindings(kernelOnly), revalidate: { nil })
    else { return check(false, "update bindings on both services") }
    check(bindVirtual.generation == 2 && bindPanel.generation == 2 && agentTable(agent2)?.generation == 2
          && r2.state(gesturesID).apply == ApplyStatus(.applied, instances: 2),
          "live gesture-bindings update advances both touch services and the agent together to generation 2")
}
