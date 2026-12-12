// SPDX-License-Identifier: BSD-3-Clause
// posture rules: the Engine follows SAMTelemetry's Telemetry.TabletMode
// while rules are stored and sets the entered posture's settings once per change.
import Foundation

let rulesID = Catalog.postureRulesID
let touchModeID = "touch.mode"

/// SAMTelemetry's Telemetry dictionary with posture polling on (SAMTelemetry.cpp:240-243).
func postureTelemetry(tablet: Bool?) -> [String: Any] {
    var d = StatusFixture.telemetry()
    guard let tablet else { d["PostureValid"] = false; d["PostureSource"] = nil; d["PostureState"] = nil; return d }
    d["PostureSource"] = NSNumber(value: 0)
    d["PostureState"] = NSNumber(value: tablet ? 5 : 3)
    d["TabletMode"] = tablet
    return d
}

func samWithPosture(_ id: UInt64, tablet: Bool?) -> FakeSAM {
    let s = FakeSAM(id: id)
    s.service.publish("Telemetry", postureTelemetry(tablet: tablet))
    return s
}

let tabletLaptopRules: [PostureRule] = [
    PostureRule(posture: "tablet", setting: touchModeID, value: .choice("direct-pointer")),
    PostureRule(posture: "tablet", setting: "touch.onscreen-keyboard", value: .bool(true)),
    PostureRule(posture: "laptop", setting: touchModeID, value: .choice("direct-pointer+trackpad-gestures")),
    PostureRule(posture: "laptop", setting: "touch.onscreen-keyboard", value: .bool(false)),
]

struct PostureRig {
    let r: Rig
    let sam: FakeSAM
    let adapter: FakeTouchAdapter
    let prefs: FakeAgentPreferences
    /// One poll interval passes.
    func tick() { r.scheduler.runDue(on: r.engine.queue); r.flush() }
    func posture(_ tablet: Bool?) { sam.service.publish("Telemetry", postureTelemetry(tablet: tablet)) }
    var writes: Int { adapter.service.writeCount + prefs.service.writeCount }
}

func makePostureRig(_ root: String, tablet: Bool?, file: Data? = nil) -> PostureRig {
    let r = makeRig(root, file: file)
    let adapter = FakeTouchAdapter(id: 0x700), prefs = FakeAgentPreferences()
    r.bus.publish(adapterClass, adapter.service)
    r.bus.publish(AgentPreferences.touchKeyboardClass, prefs.service)
    let s = samWithPosture(0x710, tablet: tablet)
    r.bus.publish(sam, s.service); r.flush()
    return PostureRig(r: r, sam: s, adapter: adapter, prefs: prefs)
}

func testPostureRuleSchema(_ root: String) {
    let none = makeRig(root)
    check(!none.state(rulesID).descriptor.available && none.state(rulesID).descriptor.unavailableReason!.contains("SAMTelemetry"),
          "no SAMTelemetry: posture rules unavailable")
    let p = makePostureRig(root, tablet: false)
    check(p.r.state(rulesID).descriptor.available && p.r.state(rulesID).value == nil, "available, no rules by default")
    func refused(_ rules: [PostureRule], _ what: String) {
        if case .failure(let e) = p.r.engine.set(rulesID, .postureRules(rules), revalidate: { nil }) {
            check(e.code == .invalidValue, what)
        } else { check(false, what + ": accepted") }
    }
    refused([PostureRule(posture: "book", setting: touchModeID, value: .choice("off"))], "unknown posture refused")
    refused([PostureRule(posture: "tablet", setting: "touch.rotation", value: .integer(90))], "a read-only setting refused")
    refused([PostureRule(posture: "tablet", setting: rulesID, value: .postureRules([]))], "rules cannot set rules")
    refused([PostureRule(posture: "tablet", setting: touchModeID, value: .choice("tap"))], "a value the setting refuses")
    refused([PostureRule(posture: "tablet", setting: touchModeID, value: .choice("off")),
             PostureRule(posture: "tablet", setting: touchModeID, value: .choice("direct-pointer"))], "one setting twice")
    refused([PostureRule(posture: "tablet", setting: "keyboard.fn-lock", value: .bool(true))], "a setting without a handler")
    check(p.writes == 0, "refused rule sets write nothing")
    let relative = [PostureRule(posture: "laptop", setting: touchModeID, value: .choice("trackpad"))]
    guard case .success = p.r.engine.set(rulesID, .postureRules(relative), revalidate: { nil }) else {
        return check(false, "trackpad is accepted by posture rule enum validation")
    }
    p.posture(true); p.tick(); p.posture(false); p.tick()
    check(p.adapter.string("TouchMode") == "trackpad", "entering laptop posture applies relative trackpad mode")

    // The CLI text round-trips through parseValue.
    let d = p.r.state(rulesID).descriptor
    let text = PostureRule.text(tabletLaptopRules)
    check(parseValue(text, for: d) == .postureRules(tabletLaptopRules), "aced set text parses: " + text)
    check(parseValue("none", for: d) == .postureRules([]) && parseValue("tablet:touch.mode", for: d) == nil,
          "none is empty, a rule without a value is not parsed")
    check(parseValue("tablet:touch.trackpad-gestures=zoom,rotate", for: d)
          == .postureRules([PostureRule(posture: "tablet", setting: "touch.trackpad-gestures", value: .choice("zoom,rotate"))]),
          "a choice value with a comma")
}

func testPostureRuleSequence(_ root: String) {
    // Empty rule set (the default): posture changes read nothing and write nothing.
    let e = makePostureRig(root, tablet: false)
    check(e.r.scheduler.delays.isEmpty, "no rules: the posture is not read")
    e.posture(true); e.tick(); e.posture(false); e.tick()
    check(e.writes == 0 && e.adapter.string("TouchMode") == "direct-pointer+trackpad-gestures", "no rules: nothing changes")

    let p = makePostureRig(root, tablet: false)
    guard case .success(let set) = p.r.engine.set(rulesID, .postureRules(tabletLaptopRules), revalidate: { nil })
    else { return check(false, "set rules") }
    check(set.value == .postureRules(tabletLaptopRules) && set.stored, "rules stored")
    check(p.writes == 0 && p.r.scheduler.delays == [PostureRules.pollSeconds],
          "the posture aced first reads is not a change; it is read again after a second")
    p.tick(); p.tick()
    check(p.writes == 0, "laptop read again: nothing applied")

    // Tablet: the tablet rules apply once.
    p.posture(true); p.tick()
    check(p.adapter.string("TouchMode") == "direct-pointer" && p.prefs.onscreenKeyboard == true,
          "tablet: touch mode and on-screen keyboard set")
    check(storedChoice(p.r.path, touchModeID) == .choice("direct-pointer")
          && storedChoice(p.r.path, "touch.onscreen-keyboard") == .bool(true), "the rule's values are stored")
    let afterTablet = p.writes
    check(afterTablet == 2, "one write per rule")
    p.tick(); p.tick()
    check(p.writes == afterTablet, "tablet read again: no second application")

    // A change by hand after the posture change stays until the next change.
    guard case .success = p.r.engine.set(touchModeID, .choice("off"), revalidate: { nil }) else { return check(false, "manual set") }
    p.tick(); p.tick()
    check(p.adapter.string("TouchMode") == "off", "the manual setting is not overwritten in the same posture")
    // A failed posture read keeps the known posture.
    p.posture(nil); p.tick(); p.posture(true); p.tick()
    check(p.adapter.string("TouchMode") == "off", "an invalid reading is not a change")

    // Laptop: the laptop rules apply.
    p.posture(false); p.tick()
    check(p.adapter.string("TouchMode") == "direct-pointer+trackpad-gestures" && p.prefs.onscreenKeyboard == false,
          "laptop: its rules apply")

    // SAM reset: a new SAMTelemetry instance with the same posture is not a change; a different one is.
    let w = p.writes
    p.r.bus.terminate(sam, 0x710); p.r.flush()
    let again = samWithPosture(0x711, tablet: false)
    p.r.bus.publish(sam, again.service); p.r.flush(); p.tick()
    check(p.writes == w, "same posture after a SAMTelemetry reload: nothing applied")
    p.r.bus.terminate(sam, 0x711); p.r.flush()
    let changed = samWithPosture(0x712, tablet: true)
    p.r.bus.publish(sam, changed.service); p.r.flush()
    check(p.adapter.string("TouchMode") == "direct-pointer", "posture changed while SAMTelemetry was away: applied on arrival")

    // Emptying the rules stops following the posture.
    guard case .success = p.r.engine.set(rulesID, .postureRules([]), revalidate: { nil }) else { return check(false, "clear rules") }
    let cleared = p.writes
    changed.service.publish("Telemetry", postureTelemetry(tablet: false)); p.tick()
    check(p.writes == cleared && p.r.scheduler.delays.isEmpty, "empty rules: no reads, nothing applied")

    // Stored rules from the file apply after aced restarts, from the next change on.
    let file = storedSettings([rulesID: ["type": "posture-rules", "value": [
        ["posture": "tablet", "setting": touchModeID, "value": ["type": "choice", "value": "off"]]]]])
    let restart = makePostureRig(root, tablet: true, file: file)
    check(restart.writes == 0, "the posture at start is not a change")
    restart.posture(false); restart.tick()
    check(restart.writes == 0, "laptop has no rule")
    restart.posture(true); restart.tick()
    check(restart.adapter.string("TouchMode") == "off" && restart.writes == 1, "a stored rule applies on the change to tablet")
}
