// SPDX-License-Identifier: BSD-3-Clause
// Ace S8.2: display.panel-refresh, the touch agent's PanelRefreshRate. aced writes a
// rate only while the agent's report says it switches the rate (panel-refresh) and the panel
// publishes that rate at its size (panel-refresh-<Hz>); each refusal says which is missing.
import Foundation

let panelID = PanelRefreshSetting.settingID
func panelLayout(_ entries: [String]) -> SystemLayout {
    SystemLayout(dock: "bottom", stageManager: false, vocabulary: (GestureBindings.actionTypes.map { $0.id } + entries).sorted())
}
// The agent's reports: the rates at the current size and the rate the panel runs (panel-refresh-runs-<Hz>).
let bothRates = panelLayout(["panel-refresh", "panel-refresh-120", "panel-refresh-60", "panel-refresh-runs-120"])
let at60 = panelLayout(["panel-refresh", "panel-refresh-120", "panel-refresh-60", "panel-refresh-runs-60"])
let stuck120 = panelLayout(["panel-refresh", "panel-refresh-120", "panel-refresh-60", "panel-refresh-runs-120",
                            "panel-refresh-failed-60"])
let noReadback = panelLayout(["panel-refresh", "panel-refresh-120", "panel-refresh-60"])
let only120 = panelLayout(["panel-refresh", "panel-refresh-120", "panel-refresh-runs-120"])
let beforeAgent906 = panelLayout(["copilot-key"])
// the agent with ProMotion: the twin listed at the current size (panel-refresh-promotion).
let promoAt120 = panelLayout(["panel-refresh", "panel-refresh-120", "panel-refresh-60", "panel-refresh-promotion",
                              "panel-refresh-runs-120"])
let promoRuns = panelLayout(["panel-refresh", "panel-refresh-120", "panel-refresh-60", "panel-refresh-promotion",
                             "panel-refresh-runs-promotion"])
let promoStuck = panelLayout(["panel-refresh", "panel-refresh-120", "panel-refresh-60", "panel-refresh-promotion",
                              "panel-refresh-runs-120", "panel-refresh-failed-promotion"])

func panelRig(_ root: String, file: Data? = nil) -> (Rig, FakeAgentPreferences) {
    let r = makeRig(root, file: file, handlers: [Handlers.panelRefresh()])
    let agent = FakeAgentPreferences()
    r.bus.publish(AgentPreferences.touchKeyboardClass, agent.service); r.flush()
    return (r, agent)
}
func storedRate(_ agent: FakeAgentPreferences) -> Int? { (agent.service.property(PanelRefreshSetting.key) as? NSNumber)?.intValue }

func testPanelRefresh(_ root: String) {
    // No touch agent installed: unavailable, nothing written.
    let none = makeRig(root, handlers: [Handlers.panelRefresh()])
    if case .failure(let e) = none.engine.set(panelID, .choice("60"), revalidate: { nil }) {
        check(e.code == .unavailable && e.message.contains("not installed"), "no agent: unavailable")
    } else { check(false, "accepted without the agent") }
    check(Catalog.descriptor(panelID)?.kind.choices?.map { $0.id } == ["120", "60", "promotion"]
          && Catalog.descriptor(panelID)?.kind.choices?.map { $0.title } == ["120 Hz", "60 Hz", "ProMotion"]
          && Catalog.descriptor(panelID)?.area == .battery, "120 Hz, 60 Hz and ProMotion, on the Battery pane")

    let (r, agent) = panelRig(root)
    check(r.state(panelID).apply.state == .notStored && agent.service.writeCount == 0, "nothing stored: the agent changes nothing")
    // An agent that does not perform display control (before ): refused, with the reason.
    check(r.engine.reportLayout(beforeAgent906, revalidate: { nil }) == nil, "an old agent's report")
    if case .failure(let e) = r.engine.set(panelID, .choice("60"), revalidate: { nil }) {
        check(e.code == .refused && e.message.contains("does not switch the panel's refresh rate") && agent.service.writeCount == 0,
              "an agent without panel-refresh: refused, nothing written (\(e.message))")
    } else { check(false, "accepted by an agent without display control") }
    // The panel publishes no 60 Hz mode at its size.
    check(r.engine.reportLayout(only120, revalidate: { nil }) == nil, "report taken")
    if case .failure(let e) = r.engine.set(panelID, .choice("60"), revalidate: { nil }) {
        check(e.message.contains("unavailable: the panel publishes no 60 Hz mode") && agent.service.writeCount == 0,
              "no 60 Hz mode: refused as unavailable (\(e.message))")
    } else { check(false, "60 accepted without a 60 Hz mode") }
    check(r.engine.store.values[panelID] == nil, "a refused rate is not stored")
    guard case .success = r.engine.set(panelID, .choice("120"), revalidate: { nil }) else { return check(false, "120") }
    check(storedRate(agent) == 120, "120 is written")

    check(r.state(panelID).apply.state == .applied, "120 stored, the panel runs 120: applied")

    // Both rates published: 60 is one PanelRefreshRate write, stored, and pending until the agent
    // reports the panel at 60 (written is not applied: run-1121b showed [applied] at 120.00 Hz).
    check(r.engine.reportLayout(bothRates, revalidate: { nil }) == nil, "report taken")
    guard case .success(let s60) = r.engine.set(panelID, .choice("60"), revalidate: { nil }) else { return check(false, "60") }
    check(storedRate(agent) == 60 && agent.service.writes.last?.count == 1 && s60.apply.state == .pending
          && s60.apply.detail?.contains("the panel runs 120 Hz") == true
          && r.engine.store.values[panelID] == .choice("60"), "60: written alone, stored, pending (\(s60.apply.detail ?? "-"))")
    check(r.engine.reportLayout(at60, revalidate: { nil }) == nil && r.state(panelID).apply.state == .applied,
          "the agent reports the panel at 60: applied")
    // The agent's switch did not take (the panel stays at 120): refused, with the agent's readout named.
    check(r.engine.reportLayout(stuck120, revalidate: { nil }) == nil, "report taken")
    let stuck = r.state(panelID).apply
    check(stuck.state == .refused && stuck.detail?.contains("did not take: the panel runs 120 Hz") == true
          && r.state(panelID).value == .choice("60"), "a switch that did not take: refused (\(stuck.detail ?? "-"))")
    // An agent without the readback: never applied on its word alone.
    check(r.engine.reportLayout(noReadback, revalidate: { nil }) == nil, "report taken")
    let unread = r.state(panelID).apply
    check(unread.state == .pending && unread.detail?.contains("does not report the panel's rate") == true,
          "no readback: pending (\(unread.detail ?? "-"))")
    check(r.engine.reportLayout(at60, revalidate: { nil }) == nil && r.state(panelID).apply.state == .applied, "at 60 again")
    if case .failure(let e) = r.engine.set(panelID, .choice("90"), revalidate: { nil }) {
        check(e.code == .invalidValue, "90 is not offered")
    } else { check(false, "90 accepted") }

    // The resolution changes to one without 60 Hz: the stored 60 shows refused with the reason; back: applied.
    check(r.engine.reportLayout(only120, revalidate: { nil }) == nil, "report taken")
    let refused = r.state(panelID).apply
    check(refused.state == .refused && refused.detail?.contains("no 60 Hz mode") == true && r.state(panelID).value == .choice("60"),
          "a layout without 60: refused, the stored choice kept (\(refused.detail ?? "-"))")
    check(r.engine.reportLayout(at60, revalidate: { nil }) == nil, "report taken")
    check(r.state(panelID).apply.state == .applied, "60 published again and running: applied")

    // Persistence: a new aced (reboot) keeps 60 and the last report, and writes 60 to the agent's
    // preferences when they appear; the agent applies it at login from there.
    let saved = try! Data(contentsOf: URL(fileURLWithPath: r.path))
    let (again, agent2) = panelRig(root, file: saved)
    check(again.state(panelID).value == .choice("60") && storedRate(agent2) == 60 && again.state(panelID).apply.state == .applied,
          "after a restart: 60 stored and written again")
    // After the reboot the agent reports the panel at 120 (its switch at login has not run or did not take): not applied.
    check(again.engine.reportLayout(bothRates, revalidate: { nil }) == nil && again.state(panelID).apply.state == .pending,
          "after a reboot at 120: pending, not applied")
    // A first boot with no report stored: the stored rate waits for the agent's report.
    let bare = try! PropertyListSerialization.data(fromPropertyList: ["Version": 1, "Settings": [
        panelID: ["type": "choice", "value": "60"]]], format: .binary, options: 0)
    let (fresh, agent3) = panelRig(root, file: bare)
    check(agent3.service.writeCount == 0 && fresh.state(panelID).apply.state == .pending, "no layout yet: waits")
    check(fresh.engine.reportLayout(bothRates, revalidate: { nil }) == nil, "report taken")
    check(storedRate(agent3) == 60 && fresh.state(panelID).apply.state == .pending, "the first report writes the stored 60")
    check(fresh.engine.reportLayout(at60, revalidate: { nil }) == nil && fresh.state(panelID).apply.state == .applied,
          "the agent's switch at login: applied")
}

func storedValue(_ agent: FakeAgentPreferences) -> Any? { agent.service.property(PanelRefreshSetting.key) }

/// promotion: stored as the String "promotion", refused without the agent's panel-refresh-promotion,
/// applied only while the agent reports the panel at the twin; 120 then means the fixed mode.
func testPanelRefreshPromotion(_ root: String) {
    let (r, agent) = panelRig(root)
    // An agent before (or a panel without a twin at its size): refused with the reason, nothing written.
    check(r.engine.reportLayout(bothRates, revalidate: { nil }) == nil, "report taken")
    if case .failure(let e) = r.engine.set(panelID, .choice("promotion"), revalidate: { nil }) {
        check(e.code == .refused
              && e.message.contains("unavailable: the panel publishes no ProMotion (variable refresh) mode at its current resolution")
              && agent.service.writeCount == 0 && r.engine.store.values[panelID] == nil,
              "no promotion entry: refused, nothing written or stored (\(e.message))")
    } else { check(false, "promotion accepted without the agent's entry") }

    check(r.engine.reportLayout(promoAt120, revalidate: { nil }) == nil, "report taken")
    guard case .success(let s) = r.engine.set(panelID, .choice("promotion"), revalidate: { nil }) else { return check(false, "promotion") }
    check(storedValue(agent) as? String == "promotion" && agent.service.writes.last?.count == 1 && s.apply.state == .pending
          && s.apply.detail?.contains("the panel runs 120 Hz; waiting") == true,
          "promotion: the String written alone, pending while the panel runs fixed 120 (\(s.apply.detail ?? "-"))")
    check(r.engine.reportLayout(promoRuns, revalidate: { nil }) == nil && r.state(panelID).apply.state == .applied,
          "the agent reports the twin: applied")
    check(r.engine.reportLayout(promoStuck, revalidate: { nil }) == nil, "report taken")
    let stuck = r.state(panelID).apply
    check(stuck.state == .refused && stuck.detail?.contains("switch to ProMotion did not take: the panel runs 120 Hz") == true,
          "the switch to the twin did not take: refused (\(stuck.detail ?? "-"))")
    // The twin leaves the list (another resolution): refused, the stored choice kept.
    check(r.engine.reportLayout(bothRates, revalidate: { nil }) == nil, "report taken")
    check(r.state(panelID).apply.state == .refused && r.state(panelID).value == .choice("promotion"), "no twin now: refused, kept")

    // 120 is the fixed mode: stored 120 while the panel runs the twin is pending, not applied.
    check(r.engine.reportLayout(promoRuns, revalidate: { nil }) == nil, "report taken")
    guard case .success(let s120) = r.engine.set(panelID, .choice("120"), revalidate: { nil }) else { return check(false, "120") }
    check(storedRate(agent) == 120 && s120.apply.state == .pending && s120.apply.detail?.contains("the panel runs ProMotion") == true,
          "120 under the twin: pending (\(s120.apply.detail ?? "-"))")
    check(r.engine.reportLayout(promoAt120, revalidate: { nil }) == nil && r.state(panelID).apply.state == .applied, "fixed 120: applied")

    // Persistence: promotion survives a restart and is written again.
    guard case .success = r.engine.set(panelID, .choice("promotion"), revalidate: { nil }) else { return check(false, "promotion again") }
    let saved = try! Data(contentsOf: URL(fileURLWithPath: r.path))
    let (again, agent2) = panelRig(root, file: saved)
    check(again.state(panelID).value == .choice("promotion") && storedValue(agent2) as? String == "promotion",
          "after a restart: promotion stored and written again")
    // A stored value aced does not know is no choice.
    _ = agent2.service.setProperties([PanelRefreshSetting.key: "vrr"])
    check(PanelRefreshSetting.choice(stored: storedValue(agent2)) == nil && PanelRefreshSetting.choice(stored: NSNumber(value: 60)) == "60",
          "an unknown String is no choice; an old 60 still is")
}

func runPanelRefreshTests(root: String) {
    testPanelRefresh(root)
    testPanelRefreshPromotion(root)
}
