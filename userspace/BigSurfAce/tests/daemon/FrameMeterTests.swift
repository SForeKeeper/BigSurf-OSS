// SPDX-License-Identifier: BSD-3-Clause
// Ace S10: display.frame-meter, the touch agent's FrameMeter Bool: unavailable without the agent, off when unset,
// written alone and stored, a non-Bool refused, and a stored value reaching the agent when aced starts again.
import Foundation

func testFrameMeter(_ root: String) {
    let id = FrameMeterSetting.settingID
    let none = makeRig(root, handlers: [Handlers.frameMeter])
    check(none.state(id).apply.state == .unavailable && none.state(id).descriptor.unavailableReason!.contains("not installed"),
          "frame meter: unavailable without the agent")
    check(Catalog.descriptor(id)?.area == .field && Catalog.descriptor(id)?.kind == .toggle && Catalog.descriptor(id)?.quick == false,
          "frame meter: a toggle on the Field pane")

    let r = makeRig(root, handlers: [Handlers.frameMeter])
    let prefs = FakeAgentPreferences()
    r.bus.publish(AgentPreferences.touchKeyboardClass, prefs.service); r.flush()
    check(prefs.service.writeCount == 0 && r.state(id).value == .bool(false), "frame meter: unset is off, nothing written")
    guard case .success(let s) = r.engine.set(id, .bool(true), revalidate: { nil }) else { return check(false, "frame meter on") }
    check(s.apply == ApplyStatus(.applied, instances: 1) && prefs.service.property(FrameMeterSetting.key) as? Bool == true
          && prefs.service.writes.last.map { $0.count == 1 } == true && storedChoice(r.path, id) == .bool(true),
          "frame meter on: FrameMeter written alone, applied and stored")
    if case .failure(let e) = r.engine.set(id, .choice("on"), revalidate: { nil }) {
        check(e.code == .invalidValue && prefs.service.property(FrameMeterSetting.key) as? Bool == true, "a non-Bool is invalid")
    } else { check(false, "a non-Bool frame meter value was accepted") }
    guard case .success = r.engine.set(id, .bool(false), revalidate: { nil }) else { return check(false, "frame meter off") }
    check(prefs.service.property(FrameMeterSetting.key) as? Bool == false, "frame meter off: written as false")

    // aced restarts with the meter stored on: the agent's domain gets it on arrival.
    let again = makeRig(root, file: storedSettings([id: ["type": "bool", "value": true]]), handlers: [Handlers.frameMeter])
    let p2 = FakeAgentPreferences()
    again.bus.publish(AgentPreferences.touchKeyboardClass, p2.service); again.flush()
    check(p2.service.property(FrameMeterSetting.key) as? Bool == true && again.state(id).apply.state == .applied,
          "frame meter: the stored value reaches the agent after a restart")
}

func runFrameMeterTests(root: String) {
    testFrameMeter(root)
}
