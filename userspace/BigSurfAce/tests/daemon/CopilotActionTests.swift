// SPDX-License-Identifier: BSD-3-Clause
// the Copilot key runs an Ace action: keyboard.copilot-key "action" on the cover
// driver, and keyboard.copilot-action in the touch agent's preferences (CopilotKeyAction),
// one action of the gesture editor's vocabulary.
import Foundation

let copilotActionID = CopilotKey.actionSettingID
/// The agent's layout report once it performs the key's action: the binding types plus the
/// pointer types and `copilot-key` (BigSurfTouch BindingPolicy.swift reportedVocabulary).
let copilotLayout = SystemLayout(dock: "bottom", stageManager: false,
                                 vocabulary: (GestureBindings.actionTypes.map { $0.id } + ["copilot-key"]).sorted())

func copilotActionRig(_ root: String, file: Data? = nil) -> (Rig, FakeAgentPreferences) {
    let r = makeRig(root, file: file, handlers: [Handlers.copilotAction()])
    let agent = FakeAgentPreferences()
    r.bus.publish(AgentPreferences.touchKeyboardClass, agent.service); r.flush()
    return (r, agent)
}

func storedAction(_ agent: FakeAgentPreferences) -> [String: Any]? { agent.service.property(Handlers.copilotActionKey) as? [String: Any] }

/// The target: "action" is refused while no touch agent is installed, since nothing would run it.
func testCopilotActionTarget(_ root: String) {
    var installed = false
    let agent = FakeAgentPreferences()
    let r = makeRig(root, handlers: [Handlers.copilotKey(agent: { installed ? agent.service : nil })])
    let driver = FakeHIDDriver(id: 0x430)
    r.bus.publish(hidDriverClass, driver.service); r.flush()
    if case .failure(let e) = r.engine.set(copilotID, .choice("action"), revalidate: { nil }) {
        check(e.message.contains("unsupported") && driver.service.writeCount == 0, "no touch agent: action refused, nothing written")
    } else { check(false, "action accepted without the touch agent") }
    installed = true
    guard case .success = r.engine.set(copilotID, .choice("action"), revalidate: { nil }) else { return check(false, "action") }
    check(driver.service.writes.last as? [String: String] == ["KeyCopilotTarget": "action"]
          && r.state(copilotID).value == .choice("action") && r.state(copilotID).apply.state == .applied,
          "with the agent: action is written alone and read back")
    guard case .success = r.engine.set(copilotID, .choice("fn"), revalidate: { nil }) else { return check(false, "fn") }
    check(driver.service.property("KeyCopilotTarget") as? String == "fn", "fn reaches the driver")
    check(Catalog.descriptor(copilotID)?.kind.choices?.map { $0.id }.sorted() == Handlers.copilotTargets.sorted(),
          "the pane offers every driver target, action and fn among them")
}

func testCopilotAction(_ root: String) {
    let (r, agent) = copilotActionRig(root)
    let mission = SettingValue.action(GestureAction("mission-control"))
    // An agent that has not reported the key in its vocabulary never sees the press.
    if case .failure(let e) = r.engine.set(copilotActionID, mission, revalidate: { nil }) {
        check(e.message.contains("unsupported") && agent.service.writeCount == 0, "no copilot-key in the vocabulary: refused")
    } else { check(false, "accepted without the agent's vocabulary") }
    check(r.engine.reportLayout(copilotLayout, revalidate: { nil }) == nil, "the agent's layout is taken")
    guard case .success = r.engine.set(copilotActionID, mission, revalidate: { nil }) else { return check(false, "mission control") }
    check(storedAction(agent) as? [String: String] == ["Type": "mission-control"] && agent.service.writes.last?.count == 1
          && r.state(copilotActionID).value == mission && r.state(copilotActionID).apply.state == .applied,
          "Mission Control: one CopilotKeyAction entry, read back")
    check(r.engine.store.values[copilotActionID] == mission, "persisted")
    // A shortcut with modifiers, an app, a hot corner: the gesture table's entry form.
    let shortcut = GestureAction("shortcut", usage: 0x2c, modifiers: ["control", "command"])
    guard case .success = r.engine.set(copilotActionID, .action(shortcut), revalidate: { nil }) else { return check(false, "shortcut") }
    let e = storedAction(agent)
    check(e?["Type"] as? String == "shortcut" && GestureBindings.int(e?["Usage"]) == 0x2c
          && e?["Modifiers"] as? [String] == ["control", "command"], "a shortcut carries its usage and modifiers")
    guard case .success = r.engine.set(copilotActionID, .action(GestureAction("open-app", bundle: "com.apple.Safari")), revalidate: { nil }),
          case .success = r.engine.set(copilotActionID, .action(GestureAction("hot-corner", corner: "top-right")), revalidate: { nil })
    else { return check(false, "open-app, hot-corner") }
    check(storedAction(agent) as? [String: String] == ["Type": "hot-corner", "Corner": "top-right"], "a hot corner names its corner")
    // Refusals: no fields where the type needs them, Follow macOS, lock screen, an unknown type.
    let writes = agent.service.writeCount
    for bad in [GestureAction("shortcut"), GestureAction(GestureBindings.systemEdge, dock: "toggle"),
                GestureAction("shortcut", usage: 0x14, modifiers: ["control", "command"]), GestureAction("teleport"),
                GestureAction("hot-corner")] {
        if case .failure(let err) = r.engine.set(copilotActionID, .action(bad), revalidate: { nil }) {
            check(err.code == .invalidValue && agent.service.writeCount == writes, "\(bad.type) refused unwritten")
        } else { check(false, "\(bad.type) accepted") }
    }
    // The shared registry: every action the gesture editor lists is offered for the key.
    let d = Catalog.descriptor(copilotActionID)!
    for c in GestureBindings.actionTypes {
        let a = c.id == "shortcut" ? GestureAction("shortcut", usage: 0x2c, modifiers: ["command"])
            : c.id == "open-app" ? GestureAction("open-app", bundle: "com.apple.finder")
            : c.id == "script" ? GestureAction("script", path: "/usr/local/bin/gesture.sh")
            : c.id == "hot-corner" ? GestureAction("hot-corner", corner: "bottom-right") : GestureAction(c.id)
        check(d.kind.validate(.action(a)) == nil, "\(c.id) is a Copilot key action")
        guard case .success = r.engine.set(copilotActionID, .action(a), revalidate: { nil }) else { check(false, "\(c.id) applied"); continue }
        check(storedAction(agent).flatMap(GestureBindings.action(fromEntry:)) == a, "\(c.id) reaches the agent as written")
    }
    // An agent whose vocabulary lacks a type (older than that type) gets nothing new.
    let older = SystemLayout(dock: "bottom", stageManager: false, vocabulary: ["copilot-key", "launcher"])
    check(r.engine.reportLayout(older, revalidate: { nil }) == nil, "an older agent's layout")
    let before = agent.service.writeCount
    if case .failure(let err) = r.engine.set(copilotActionID, .action(GestureAction("quick-note")), revalidate: { nil }) {
        check(err.message.contains("unsupported") && agent.service.writeCount == before, "a type the agent lacks: refused")
    } else { check(false, "quick-note accepted by an agent without it") }
    // A hot corner macOS has set to lock the screen is refused, as for a gesture.
    let locking = SystemLayout(dock: "bottom", stageManager: false, hotCorners: ["top-left": 13], vocabulary: copilotLayout.vocabulary)
    check(r.engine.reportLayout(locking, revalidate: { nil }) == nil, "a layout with a locking corner")
    if case .failure(let err) = r.engine.set(copilotActionID, .action(GestureAction("hot-corner", corner: "top-left")), revalidate: { nil }) {
        check(err.message.contains("unsupported"), "the locking corner: refused")
    } else { check(false, "a locking hot corner accepted") }
    // aced set text: a bare type, or JSON.
    check(parseValue("mission-control", for: d) == mission, "aced set keyboard.copilot-action mission-control")
    check(parseValue(#"{"type":"shortcut","usage":44,"modifiers":["command"]}"#, for: d)
          == .action(GestureAction("shortcut", usage: 44, modifiers: ["command"])), "aced set with a JSON action")
    check(parseValue("", for: d) == nil, "an empty action")
}

/// Stored before the agent's report: waiting for its layout, then written when the report arrives.
func testCopilotActionReapply(_ root: String) {
    let file = storedSettings([copilotActionID: encodedSetting(.action(GestureAction("launcher")))])
    let (r, agent) = copilotActionRig(root, file: file)
    check(agent.service.writeCount == 0 && r.state(copilotActionID).apply.state == .pending, "no layout yet: waiting, nothing written")
    check(r.engine.reportLayout(copilotLayout, revalidate: { nil }) == nil, "the agent reports")
    check(storedAction(agent) as? [String: String] == ["Type": "launcher"] && r.state(copilotActionID).apply.state == .applied,
          "the stored action reaches the agent with its report")
    let n = agent.service.writeCount
    let moved = SystemLayout(dock: "left", stageManager: true, vocabulary: copilotLayout.vocabulary)
    check(r.engine.reportLayout(moved, revalidate: { nil }) == nil && agent.service.writeCount == n,
          "a layout change does not rewrite an action the agent holds")
}

func runCopilotActionTests(root: String) {
    testCopilotActionTarget(root)
    testCopilotAction(root)
    testCopilotActionReapply(root)
}
