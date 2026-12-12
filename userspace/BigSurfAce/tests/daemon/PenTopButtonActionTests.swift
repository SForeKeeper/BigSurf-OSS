// SPDX-License-Identifier: BSD-3-Clause
// The Slim Pen's click, double-click and hold settings use the gesture action
// registry and write three independent preferences for bigsurf-touch-keyboard.
import Foundation

private let penActionLayout = SystemLayout(dock: "bottom", stageManager: false,
    vocabulary: (GestureBindings.actionTypes.map { $0.id } + ["pen-top-button"]).sorted())

private func penRig(_ root: String, id: String, key: String) -> (Rig, FakeAgentPreferences) {
    let handler = Handlers.penTopButtonAction(settingID: id, key: key)
    let rig = makeRig(root, handlers: [handler])
    let agent = FakeAgentPreferences()
    rig.bus.publish(AgentPreferences.touchKeyboardClass, agent.service); rig.flush()
    return (rig, agent)
}

private func testPenAction(_ root: String, id: String, key: String) {
    let (rig, agent) = penRig(root, id: id, key: key)
    let mission = SettingValue.action(GestureAction("mission-control"))
    if case .failure(let error) = rig.engine.set(id, mission, revalidate: { nil }) {
        check(error.message.contains("unsupported") && agent.service.writeCount == 0,
              "\(id): no pen-top-button vocabulary, nothing written")
    } else { check(false, "\(id): accepted without the source vocabulary") }
    check(rig.engine.reportLayout(penActionLayout, revalidate: { nil }) == nil, "\(id): agent layout")
    guard case .success = rig.engine.set(id, mission, revalidate: { nil }) else {
        return check(false, "\(id): mission control")
    }
    check(agent.service.property(key) as? [String: String] == ["Type": "mission-control"]
          && agent.service.writes.last?.count == 1 && rig.state(id).value == mission,
          "\(id): one independent action preference, read back")
    guard case .success = rig.engine.set(id, .action(GestureAction("none")), revalidate: { nil }) else {
        return check(false, "\(id): Nothing")
    }
    check(agent.service.property(key) as? [String: String] == ["Type": "none"], "\(id): explicit Nothing is stored independently")
}

func runPenTopButtonActionTests(root: String) {
    let settings = [(PenTopButton.clickSettingID, PenTopButton.clickKey),
                    (PenTopButton.doubleClickSettingID, PenTopButton.doubleClickKey),
                    (PenTopButton.holdSettingID, PenTopButton.holdKey)]
    for (id, key) in settings {
        check(Catalog.descriptor(id)?.kind.form == .action, "\(id): shared action picker")
        testPenAction(root, id: id, key: key)
    }

    let (rig, agent) = penRig(root, id: PenTopButton.clickSettingID, key: PenTopButton.clickKey)
    check(rig.engine.reportLayout(penActionLayout, revalidate: { nil }) == nil, "click registry layout")
    let descriptor = Catalog.descriptor(PenTopButton.clickSettingID)!
    for choice in GestureBindings.actionTypes {
        let action = choice.id == "shortcut" ? GestureAction("shortcut", usage: 0x2c, modifiers: ["command"])
            : choice.id == "open-app" ? GestureAction("open-app", bundle: "com.apple.finder")
            : choice.id == "script" ? GestureAction("script", path: "/usr/local/bin/gesture.sh")
            : choice.id == "hot-corner" ? GestureAction("hot-corner", corner: "bottom-right") : GestureAction(choice.id)
        check(descriptor.kind.validate(.action(action)) == nil, "\(choice.id): pen action uses the gesture registry")
        guard case .success = rig.engine.set(PenTopButton.clickSettingID, .action(action), revalidate: { nil }) else {
            check(false, "\(choice.id): pen click applied"); continue
        }
        let stored = agent.service.property(PenTopButton.clickKey) as? [String: Any]
        check(stored.flatMap(GestureBindings.action(fromEntry:)) == action, "\(choice.id): pen action reaches the agent")
    }
}
