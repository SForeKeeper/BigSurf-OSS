// SPDX-License-Identifier: BSD-3-Clause
// Ace S12: the quick controls (QuickPanel.swift) against FakeDaemon: which controls there
// are for what aced lists, what a tap writes, a change made elsewhere, the settings with
// no control, and the floating panel's request, place and state. These models have no macOS
// behind them, so the panel is BigSurf's controls alone; SystemControlsTests.swift adds macOS's.
import Foundation

/// Every setting the panel names, with a value aced holds and applies.
let quickValues: [String: SettingValue] = [
    "touch.mode": .choice("direct-pointer"), "touch.one-finger-drag": .choice("pointer"), "touch.onscreen-keyboard": .bool(true),
    PanelRefreshSetting.settingID: .choice("120"), FrameMeterSetting.settingID: .bool(false),
    "pen.pressure-curve": .choice("linear"), "performance.charge-limit": .integer(80),
    BatteryPolicy.batteryModeID: .choice("same"), profileID: .choice("balanced"), "performance.scheduler-mode": .choice("auto"),
]

func markAction(_ reason: String? = nil) -> ActionDescriptor {
    var a = ActionCatalog.descriptor(ActionCatalog.fieldMark)!
    a.unavailableReason = reason
    return a
}

func quickModel(_ values: [String: SettingValue] = quickValues, actions: [ActionDescriptor]? = [markAction()],
                more: [SettingState] = [], system: FakeSystem? = nil) -> Harness {
    let h = Harness()
    h.system = system
    h.model.connect()
    h.daemon.answer(.success(Reply(snapshot: Snapshot(file: "ok", settings: redesignStates(values) + more, actions: actions))))
    var remembered: String? = nil
    h.model.touchModeMemory = QuickMemory(read: { remembered }, write: { remembered = $0 })
    return h
}

func testQuickControlsByCapability() {
    var h = quickModel()
    var m = h.model
    check(m.quickModules.map { $0.id } == ["display", "touch", "pen", "power", "problems"], "the modules, by device, then the mark")
    check(m.quickModules.map { $0.controls.map { $0.id } } == [
        [FrameMeterSetting.settingID, PanelRefreshSetting.settingID],
        ["touch.power", "touch.onscreen-keyboard", "touch.mode", "touch.one-finger-drag"], ["pen.pressure-curve"],
        ["performance.charge-limit", QuickPanel.adapterModeID, BatteryPolicy.batteryModeID, profileID], [ActionCatalog.fieldMark]],
          "each module's controls")
    check(m.quickModules.allSatisfy { $0.controls.allSatisfy { $0.enabled && $0.note == nil } }, "all there: enabled, nothing to say")
    check(m.quickControl("touch.power")?.form == .toggle(on: true) && m.quickControl("touch.power")?.setting == "touch.mode",
          "the Touch switch is on for any mode but Off")
    if case .segments(let s, let chosen)? = m.quickControl("touch.mode")?.form {
        check(s.map { $0.id } == ["direct-pointer+trackpad-gestures", "direct-pointer", "trackpad"] && chosen == "direct-pointer"
              && s.map { $0.title } == ["Direct + gestures", "Direct", "Trackpad"], "the modes without Off, in short words")
    } else { check(false, "the mode is a capsule") }
    if case .segments(let s, let chosen)? = m.quickControl(PanelRefreshSetting.settingID)?.form {
        check(s.map { $0.title } == ["60 Hz", "120 Hz", "ProMotion"] && s.map { $0.id } == ["60", "120", "promotion"] && chosen == "120"
              && s.allSatisfy { $0.unavailable == nil }, "60 Hz, 120 Hz, then ProMotion")
    } else { check(false, "the refresh rate is a capsule") }
    if case .level(let scale, let v)? = m.quickControl("performance.charge-limit")?.form {
        check(scale.lo == 50 && scale.hi == 100 && scale.step == 5 && v == 80 && m.quickControl("performance.charge-limit")?.value == "80%",
              "the charge limit over SAM's levels")
    } else { check(false, "the charge limit is a level") }
    check(m.quickControl(profileID)?.value == "Balanced" && m.quickControl(BatteryPolicy.batteryModeID)?.value == "As plugged in",
          "a capsule says its choice")
    let touch = m.quickModules[1], power = m.quickModules[3]
    check(touch.rows.map { $0.map { $0.id } } == [["touch.power", "touch.onscreen-keyboard"], ["touch.mode"], ["touch.one-finger-drag"]]
          && power.rows.count == 4 && m.quickModules[0].rows.count == 2,
          "two switches or a switch and two choices share a row; the three-way refresh capsule has a row of its own")

    // A capability that is absent: aced lists the setting with its reason. The control stays, switched off, and says why.
    var values = quickValues
    values["pen.pressure-curve"] = nil; values["touch.mode"] = nil; values[FrameMeterSetting.settingID] = nil
    h = quickModel(values, actions: [markAction(FieldMark.notInstalled)])
    m = h.model
    let pen = m.quickControl("pen.pressure-curve")
    check(pen?.enabled == false && pen?.value == "Unavailable" && pen?.note == Catalog.descriptor("pen.pressure-curve")?.unavailableReason,
          "no pen helper: the pen capsule is unavailable, with aced's reason")
    check(m.quickControl("touch.power")?.enabled == false && m.quickControl("touch.mode")?.enabled == false
          && m.quickModules[1].notes.count == 1, "no touch driver: both of its controls, and its reason once")
    check(m.quickControl(FrameMeterSetting.settingID)?.enabled == false && m.quickControl(PanelRefreshSetting.settingID)?.enabled == true,
          "one capability of a module away, the other there")
    check(m.quickControl(ActionCatalog.fieldMark)?.enabled == false && m.quickControl(ActionCatalog.fieldMark)?.note == FieldMark.notInstalled,
          "no field recorder: the mark is unavailable")
    m.quickSetOn(FrameMeterSetting.settingID, true); m.quickSelect("pen.pressure-curve", "soft")
    check(h.daemon.requests.count == 1, "an unavailable control writes nothing")

    // A setting aced does not list has no control; a module with none is not drawn.
    h = Harness()
    h.model.connect()
    let listed = redesignStates(quickValues).filter { !$0.descriptor.id.hasPrefix("pen.") && $0.descriptor.id != BatteryPolicy.batteryModeID }
    h.daemon.answer(.success(Reply(snapshot: Snapshot(file: "ok", settings: listed))))
    check(h.model.quickModules.map { $0.id } == ["display", "touch", "power"]
          && h.model.quickModules[2].controls.map { $0.id } == ["performance.charge-limit", QuickPanel.adapterModeID, profileID],
          "an aced without the pen settings, the battery mode or the mark: no control for them")

    // aced away: the last values stay, nothing can be changed.
    h = quickModel()
    h.daemon.close()
    check(h.model.quickModules.allSatisfy { $0.controls.allSatisfy { !$0.enabled } } && h.model.quickControl(profileID)?.value == "Balanced",
          "without aced every control is off and keeps its value")
}

func testQuickWrites() {
    let h = quickModel()
    let m = h.model
    func last() -> Request { h.daemon.requests.last! }
    func applied(_ id: String, _ v: SettingValue) {
        var s = m.state(id)!; s.value = v; s.stored = true
        h.daemon.answer(.success(Reply(state: s)))
    }
    m.quickSetOn(FrameMeterSetting.settingID, true)
    check(last() == Request(op: .set, id: FrameMeterSetting.settingID, value: .bool(true)) && m.quickControl(FrameMeterSetting.settingID)?.form == .toggle(on: true)
          && m.bool(h.row(FrameMeterSetting.settingID)), "a switch writes its pane's setting, and both show it at once")
    applied(FrameMeterSetting.settingID, .bool(true))

    m.quickSelect(PanelRefreshSetting.settingID, "60")
    check(last() == Request(op: .set, id: PanelRefreshSetting.settingID, value: .choice("60")), "60 Hz is display.panel-refresh 60")
    h.daemon.answer(.failure(WireError(.refused, "bigsurf-touch-keyboard refused 60: no 60 Hz mode")))
    let rate = m.quickControl(PanelRefreshSetting.settingID)
    check(rate?.value == "120 Hz" && rate?.note?.contains("no 60 Hz mode") == true && rate?.problem == true,
          "a refusal: back at 120 Hz, with aced's words")
    let before = h.daemon.requests.count
    m.quickSelect(PanelRefreshSetting.settingID, "90"); m.quickSelect(PanelRefreshSetting.settingID, "120")
    check(h.daemon.requests.count == before, "not a choice, or the choice in force: nothing sent")

    m.quickStep("performance.charge-limit", by: -1)
    check(last() == Request(op: .set, id: "performance.charge-limit", value: .integer(75)), "one step down from 80% is 75%")
    applied("performance.charge-limit", .integer(75))
    m.quickSetLevel("performance.charge-limit", 93)
    check(last().value == .integer(95), "a level between two steps goes to the nearer one")
    applied("performance.charge-limit", .integer(95))
    m.quickStep("performance.charge-limit", by: 3)
    check(last().value == .integer(100) && m.quickControl("performance.charge-limit")?.value == "100% (adaptive charging)", "the top is 100%")
    applied("performance.charge-limit", .integer(100))
    let top = h.daemon.requests.count
    m.quickStep("performance.charge-limit", by: 1)
    check(h.daemon.requests.count == top, "nothing beyond the top")

    // The Touch switch: Off, then back to the mode it switched off.
    m.quickSetOn("touch.power", false)
    check(last() == Request(op: .set, id: "touch.mode", value: .choice("off")) && m.quickControl("touch.power")?.form == .toggle(on: false)
          && m.quickControl("touch.mode")?.value == "Off", "Touch off writes the mode Off; the capsule has no choice")
    applied("touch.mode", .choice("off"))
    m.quickSetOn("touch.power", true)
    check(last().value == .choice("direct-pointer"), "Touch on returns to the mode it left")
    applied("touch.mode", .choice("direct-pointer"))
    m.quickSetOn("touch.power", false); applied("touch.mode", .choice("off"))
    m.quickSelect("touch.mode", "trackpad")
    check(last().value == .choice("trackpad") && m.quickControl("touch.power")?.form == .toggle(on: true), "a mode chosen while off switches touch on")
    applied("touch.mode", .choice("trackpad"))

    // The pen's Custom keeps a curve to follow (PenModel selectPressureCurve).
    m.quickSelect("pen.pressure-curve", "custom")
    check(last() == Request(op: .set, id: "pen.pressure-curve", value: .choice("custom")) && m.quickControl("pen.pressure-curve")?.value == "Custom",
          "the pen's preset is pen.pressure-curve")

    // Touch switched off elsewhere, with no mode remembered: on is the first mode.
    let fresh = quickModel(quickValues.merging(["touch.mode": .choice("off")]) { $1 })
    fresh.model.quickSetOn("touch.power", true)
    check(fresh.daemon.requests.last?.value == .choice("direct-pointer+trackpad-gestures"), "nothing remembered: the first mode")
}

/// The mode on a power adapter: one capsule over whichever of the scheduler and the power engine takes the mode now.
func testQuickAdapterMode() {
    var h = quickModel()
    var c = h.model.quickControl(QuickPanel.adapterModeID)
    if case .segments(let s, let chosen)? = c?.form {
        check(c?.setting == "performance.scheduler-mode" && s.map { $0.title } == ["Automatic", "Performance", "Balanced"] && chosen == "auto"
              && c?.title == "On power adapter", "the scheduler takes the mode while it runs")
    } else { check(false, "the adapter's mode is a capsule") }
    h.model.quickSelect(QuickPanel.adapterModeID, "performance")
    check(h.daemon.requests.last == Request(op: .set, id: "performance.scheduler-mode", value: .choice("performance")),
          "Performance on the adapter is the scheduler's mode")

    var values = quickValues
    values["performance.scheduler-mode"] = nil; values["performance.engine-mode"] = .choice("default")
    h = quickModel(values)
    c = h.model.quickControl(QuickPanel.adapterModeID)
    if case .segments(let s, _)? = c?.form {
        check(c?.setting == "performance.engine-mode" && s.map { $0.title } == ["As started", "Performance", "Balanced"] && c?.enabled == true,
              "else the power engine does")
    } else { check(false, "the engine's mode is a capsule") }
    h.model.quickSelect(QuickPanel.adapterModeID, "balanced")
    check(h.daemon.requests.last == Request(op: .set, id: "performance.engine-mode", value: .choice("balanced")), "and takes the write")
    var held = h.row("performance.engine-mode"); held.value = .choice("balanced"); held.apply = ApplyStatus(.held, instances: 1, detail: "on battery")
    h.daemon.answer(.success(Reply(state: held)))
    check(h.model.quickControl(QuickPanel.adapterModeID)?.note?.hasPrefix("Held by the power mode") == true, "a mode the battery policy holds says so")

    values["performance.engine-mode"] = nil
    h = quickModel(values)
    c = h.model.quickControl(QuickPanel.adapterModeID)
    check(c?.enabled == false && c?.value == "Unavailable" && c?.note == Catalog.descriptor("performance.scheduler-mode")?.unavailableReason,
          "neither takes a mode: the capsule is switched off and says why")
    let n = h.daemon.requests.count
    h.model.quickSelect(QuickPanel.adapterModeID, "performance")
    check(h.daemon.requests.count == n, "and writes nothing")
}

func testQuickFollowsOtherChanges() {
    let h = quickModel()
    let m = h.model
    // The settings window, the CLI, a posture rule or the power source changed it: aced's event.
    var mode = h.row("touch.mode"); mode.value = .choice("off")
    var limit = h.row("performance.charge-limit"); limit.value = .integer(60)
    var meter = h.row(FrameMeterSetting.settingID); meter.value = .bool(true)
    var profile = h.row(profileID); profile.value = .choice("best-performance"); profile.apply = ApplyStatus(.held, instances: 1, detail: "on battery")
    h.daemon.emit([mode, limit, meter, profile])
    check(m.quickControl("touch.power")?.form == .toggle(on: false) && m.quickControl("performance.charge-limit")?.value == "60%"
          && m.quickControl(FrameMeterSetting.settingID)?.form == .toggle(on: true) && m.quickControl(profileID)?.value == "Best",
          "an event from aced shows in the panel")
    check(m.quickControl(profileID)?.note?.hasPrefix("Held by the power mode") == true, "and what aced says about the value")
    check(m.choiceID(h.row(profileID)) == "best-performance" && m.integer(h.row("performance.charge-limit")) == 60,
          "the panes read the same state")

    // The touch agent's report: the panel publishes no 60 Hz mode at this size.
    h.daemon.emit(SystemLayout(dock: "bottom", stageManager: false, vocabulary: ["panel-refresh", "panel-refresh-120"]))
    if case .segments(let s, _)? = m.quickControl(PanelRefreshSetting.settingID)?.form {
        check(s.first { $0.id == "60" }?.unavailable?.contains("no 60 Hz mode") == true && s.first { $0.id == "120" }?.unavailable == nil
              && s.first { $0.id == "promotion" }?.unavailable?.contains("no ProMotion (variable refresh) mode") == true,
              "a rate the panel does not publish, or ProMotion without the agent's entry, cannot be chosen")
    } else { check(false, "the refresh rate is a capsule") }
    let n = h.daemon.requests.count
    m.quickSelect(PanelRefreshSetting.settingID, "60"); m.quickSelect(PanelRefreshSetting.settingID, "promotion")
    check(h.daemon.requests.count == n, "and writes nothing")
    // the agent lists the twin: ProMotion can be chosen and is display.panel-refresh promotion.
    h.daemon.emit(SystemLayout(dock: "bottom", stageManager: false, vocabulary: ["panel-refresh", "panel-refresh-120", "panel-refresh-promotion"]))
    if case .segments(let s, _)? = m.quickControl(PanelRefreshSetting.settingID)?.form {
        check(s.count == 3 && s.first { $0.id == "promotion" }?.unavailable == nil && s.first { $0.id == "60" }?.unavailable != nil,
              "ProMotion offered, 60 still not")
    } else { check(false, "the refresh rate is a capsule") }
    m.quickSelect(PanelRefreshSetting.settingID, "promotion")
    check(h.daemon.requests.count == n + 1 && h.daemon.requests.last == Request(op: .set, id: PanelRefreshSetting.settingID, value: .choice("promotion")),
          "ProMotion is display.panel-refresh promotion")
}

/// The panel writes only what a tap, a drag or a key asks for. A launch against
/// aced holding the settings, the views reading the rows, and aced's events send no set
/// and no action.
func testQuickWritesNothingUnasked() {
    let owner: [String: SettingValue] = [
        "touch.mode": .choice("trackpad"), "touch.one-finger-drag": .choice("scroll"), "touch.onscreen-keyboard": .bool(false),
        PanelRefreshSetting.settingID: .choice("promotion"), FrameMeterSetting.settingID: .bool(true),
        "pen.pressure-curve": .choice("firm"), "performance.charge-limit": .integer(95),
        BatteryPolicy.batteryModeID: .choice(BatteryPolicy.saver), profileID: .choice("best-performance"),
        "performance.scheduler-mode": .choice("performance"),
    ]
    let h = quickModel(owner)
    let m = h.model
    func asked() -> [Request] { h.daemon.requests.filter { [.set, .perform, .layout].contains($0.op) } }
    /// What the views read on every draw.
    func draw() {
        for module in m.quickModules {
            _ = module.rows; _ = module.notes
            for c in module.controls { _ = m.quickControl(c.id) }
        }
        _ = m.field.shown
    }
    func values() -> [String] {
        ["touch.mode", "touch.one-finger-drag", "touch.onscreen-keyboard", PanelRefreshSetting.settingID, FrameMeterSetting.settingID,
         "pen.pressure-curve", "performance.charge-limit", QuickPanel.adapterModeID, BatteryPolicy.batteryModeID, profileID]
            .map { m.quickControl($0)?.value ?? "-" }
    }
    draw()
    m.showStatus("panel", true)
    draw()
    check(asked().isEmpty, "the first sync and the first draw send no set and no action")
    check(values() == ["Trackpad", "Scroll", "Off", "ProMotion", "On", "Firm", "95%", "Performance", "Low Power", "Best"],
          "the panel shows aced's values (\(values()))")
    check(owner.allSatisfy { h.row($0.key).value == $0.value }, "and the model holds them unchanged")

    // aced's events: values changed elsewhere, the agent's report, a status report, the limit no longer stored.
    var limit = h.row("performance.charge-limit"); limit.value = .integer(60)
    var curve = h.row("pen.pressure-curve"); curve.value = .choice("custom")
    var mode = h.row("touch.mode"); mode.value = .choice("off")
    h.daemon.emit([limit, curve, mode]); draw()
    h.daemon.emit(SystemLayout(dock: "left", stageManager: true, vocabulary: ["panel-refresh", "panel-refresh-120"])); draw()
    limit.value = nil; limit.stored = false
    h.daemon.emit([limit]); draw()
    m.showStatus("panel", false)
    check(asked().isEmpty, "aced's events and the redraws after them send no set and no action")
    check(m.quickControl("performance.charge-limit")?.value == "Adaptive charging" && m.quickControl("pen.pressure-curve")?.value == "Custom"
          && m.quickControl("touch.power")?.form == .toggle(on: false), "and the panel follows them")

    // The user's own tap is the one write.
    m.quickSelect("pen.pressure-curve", "soft")
    check(asked() == [Request(op: .set, id: "pen.pressure-curve", value: .choice("soft"))], "a tap writes its one value")

    // A lost connection and the redraw after it add none.
    h.daemon.close()
    draw()
    check(asked().count == 1, "a lost connection sends no set")
}

func testQuickLeavesOut() {
    func extra(_ id: String, _ kind: SettingKind, _ value: SettingValue, quick: Bool = true) -> SettingState {
        SettingState(descriptor: SettingDescriptor(id: id, area: .battery, title: id, detail: "", kind: kind, issue: 0, quick: quick,
                                                   unavailableReason: nil),
                     value: value, stored: true, apply: ApplyStatus(.applied, instances: 1))
    }
    let h = quickModel(more: [extra("surface.new-switch", .toggle, .bool(true)),
                              extra("surface.long-list", .choice((1...6).map { Choice("c\($0)", "C\($0)") }), .choice("c1")),
                              extra("surface.not-quick", .toggle, .bool(true), quick: false)])
    let m = h.model
    check(m.quickSettings.contains { $0.descriptor.id == "keyboard.fn-lock" } && PaneLayout.dropped["keyboard.fn-lock"] != nil
          && m.quickControl("keyboard.fn-lock") == nil, "a setting with no control in the panes has none in the panel")
    check(m.quickModules.last?.id == "more" && m.quickModules.last?.controls.map { $0.id } == ["surface.new-switch"],
          "a quick setting no module names is not hidden; one that fits no control, or is not quick, stays in its pane")
}

func testQuickMark() {
    let h = quickModel()
    let m = h.model
    let mark = m.quickControl(ActionCatalog.fieldMark)
    check(mark?.form == .action && mark?.enabled == true && mark?.setting == nil && mark?.note == nil, "the mark is a button")
    m.field.mark(via: "menu")
    check(h.daemon.requests.last?.id == ActionCatalog.fieldMark && h.daemon.requests.last?.arguments == ["via": "menu"], "it marks through aced")
    h.daemon.answer(.success(Reply(result: ["run": "field-q", "snap_ms": "4"])))
    h.timers.removeFirst().1()
    check(m.quickControl(ActionCatalog.fieldMark)?.note == "Marked field-q" && m.field.shown?.run == "field-q",
          "after the quiet period the tile names the run and the note form shows")
}

func testAcePanelAction() {
    let type = GestureBindings.acePanel
    check(type == "ace-panel" && GestureBindings.actionTypes.contains { $0.id == type }
          && ActionCatalogue.categories.first { $0.id == "bigsurf" }?.types.contains(type) == true
          && ActionCatalogue.title(type) == "Show or hide BigSurf controls", "the action is in the vocabulary and the picker's BigSurf group")
    check(ActionCatalogue.groups(matching: "bigsurf controls", vocabulary: [type]).flatMap { $0.entries }.map { $0.type } == [type],
          "and a search finds it")
    // Bindable from every trigger: an edge zone, a corner, a multi-finger gesture, and the Copilot key.
    for trigger in GestureBindings.preset(named: "trackpad")!.map({ $0.trigger }) {
        check(GestureBindings.problem([GestureBinding(trigger, GestureAction(type))]) == nil, "bindable to \(trigger)")
    }
    check(GestureBindings.standaloneProblem(GestureAction(type)) == nil, "the Copilot key may take it")
    check(GestureBindings.vocabularyTypes.contains(type) && ActionCatalogue.unsupported(type, vocabulary: ["field-mark"]) != nil
          && ActionCatalogue.unsupported(type, vocabulary: [type]) == nil, "offered only with a touch agent that performs it")

    // The agent's notification: where the gesture started.
    check(PanelRequest(payload: "via=gesture kind=1 where=4 start=250") == PanelRequest(via: "gesture", origin: .edge("right", permille: 250))
          && PanelRequest(payload: "via=gesture kind=1 where=2 start=1023").origin == .edge("bottom", permille: 1000)
          && PanelRequest(payload: "via=gesture kind=5 where=3 start=0").origin == .corner("bottom-left"), "an edge with its place, a corner")
    check(PanelRequest(payload: "via=gesture kind=2 where=1 start=0").origin == .centre && PanelRequest(payload: "via=hotkey") == PanelRequest(via: "hotkey")
          && PanelRequest(payload: nil).origin == .centre && PanelRequest(payload: "kind=1 where=9").origin == .centre,
          "a swipe, the key, or anything unreadable: centred")

    // One action shows the panel, the same action hides it.
    let state = QuickPanelState()
    check(!state.shown && state.toggle(PanelRequest(payload: "via=gesture kind=1 where=4 start=250")) && state.shown
          && state.origin == .edge("right", permille: 250), "the action shows the panel where the gesture was")
    check(!state.toggle(PanelRequest(payload: "via=hotkey")) && !state.shown, "the action again hides it, from any trigger")
    check(state.toggle(PanelRequest(payload: "via=hotkey")) && state.origin == .centre, "shown again, centred for the key")
    state.dismiss()
    check(!state.shown, "a tap outside hides it")

    // One panel at a time: the menu-bar item's window and the floating panel show the same controls.
    check(state.display == .pointer && PanelRequest(payload: "via=gesture kind=1 where=4 start=250").display == .builtIn
          && PanelRequest(payload: nil).display == .pointer, "a gesture is on the touchscreen, a key where the pointer is")
    check(!state.menu(open: true) && state.menuOpen && !state.closesMenu, "the menu-bar window opens with no panel shown")
    check(state.toggle(PanelRequest(payload: "via=gesture kind=1 where=4 start=250")) && state.closesMenu && state.display == .builtIn,
          "the action while the menu-bar window is open: the panel shows and the window has to close")
    state.menu(open: false)
    check(state.shown && !state.closesMenu, "the window closed, the panel stays")
    check(state.menu(open: true) && !state.shown, "the menu-bar window opening hides the panel")
}

func testPanelPlacement() {
    let visible = CGRect(x: 0, y: 70, width: 1440, height: 860)     // a Dock below, the menu bar above
    let size = CGSize(width: 372, height: 600)
    func frame(_ o: PanelOrigin) -> CGRect { PanelPlacement.frame(size: size, visible: visible, origin: o) }
    let m = PanelPlacement.margin
    check(frame(.centre) == CGRect(x: 534, y: 200, width: 372, height: 600), "centred")
    check(frame(.edge("right", permille: 500)) == CGRect(x: 1440 - m - 372, y: 200, width: 372, height: 600), "against the right edge, where the swipe started")
    check(frame(.edge("right", permille: 0)).maxY == visible.maxY - m && frame(.edge("left", permille: 1000)).minY == visible.minY + m
          && frame(.edge("left", permille: 1000)).minX == m, "kept whole on the screen at an edge's ends")
    check(frame(.edge("top", permille: 250)) == CGRect(x: 360 - 186, y: 930 - m - 600, width: 372, height: 600)
          && frame(.edge("bottom", permille: 1000)) == CGRect(x: 1440 - m - 372, y: 70 + m, width: 372, height: 600), "under the top edge, above the bottom edge")
    check(frame(.corner("top-left")).origin == CGPoint(x: m, y: 930 - m - 600) && frame(.corner("bottom-right")).origin == CGPoint(x: 1440 - m - 372, y: 70 + m),
          "in a corner")
    // The display: the built-in panel for a gesture, the one under the pointer for a key.
    let screens = [CGRect(x: 0, y: 0, width: 1440, height: 960), CGRect(x: 1440, y: 0, width: 2560, height: 1440)]
    let onExternal = CGPoint(x: 2000, y: 500), nowhere = CGPoint(x: -50, y: -50)
    check(PanelPlacement.screen(.builtIn, frames: screens, builtIn: 0, pointer: onExternal) == 0
          && PanelPlacement.screen(.pointer, frames: screens, builtIn: 0, pointer: onExternal) == 1
          && PanelPlacement.screen(.pointer, frames: screens, builtIn: 0, pointer: CGPoint(x: 10, y: 10)) == 0,
          "a gesture's panel on the built-in display, a key's on the pointer's")
    check(PanelPlacement.screen(.builtIn, frames: [screens[1]], builtIn: nil, pointer: onExternal) == 0
          && PanelPlacement.screen(.pointer, frames: screens, builtIn: 0, pointer: nowhere) == 0
          && PanelPlacement.screen(.pointer, frames: screens, builtIn: nil, pointer: nowhere) == 0
          && PanelPlacement.screen(.pointer, frames: [], builtIn: nil, pointer: nowhere) == nil,
          "no built-in display, or a pointer on none: a screen all the same")
    let tall = PanelPlacement.frame(size: CGSize(width: 372, height: 2000), visible: visible, origin: .edge("right", permille: 100))
    check(tall.height == 860 - 2 * m && tall.minY == visible.minY + m, "a panel taller than the screen is cut to it")

    // Full-screen Hardware Cockpit and 4-column Expanded placement math.
    let surfaceVisible = CGRect(x: 0, y: 0, width: 1760, height: 1173)
    check(PanelPlacement.frame(size: size, visible: surfaceVisible, origin: .edge("right", permille: 500), mode: .fullScreen) == surfaceVisible
          && PanelPlacement.frame(size: size, visible: visible, origin: .corner("top-left"), mode: .fullScreen) == visible,
          "fullScreen mode fills screen.visibleFrame whole regardless of gesture origin")
    let expanded = PanelPlacement.frame(size: CGSize(width: 784, height: 680), visible: surfaceVisible, origin: .centre, mode: .expanded)
    check(expanded == CGRect(x: 488, y: 247, width: 784, height: 680),
          "expanded 4-column mode centres cleanly inside visibleFrame")

    // Status-item anchored placement: .compact aligns topRight with statusItem maxX 6 pt below visible.maxY,
    // clamped inside [visible.minX + margin, visible.maxX - margin], while .expanded centres and .fullScreen fills visibleFrame.
    let compactSize = CGSize(width: 396, height: 620)
    let anchored = PanelPlacement.frame(size: compactSize, visible: surfaceVisible, origin: .statusItem(maxX: 1668), mode: .compact)
    check(anchored == CGRect(x: 1272, y: 547, width: 396, height: 620)
          && anchored.maxX == 1668
          && anchored.maxY == surfaceVisible.maxY - PanelPlacement.statusItemGap,
          "compact status-item placement aligns top-right 6 pt below menu bar")
    let clampedRight = PanelPlacement.frame(size: compactSize, visible: surfaceVisible, origin: .statusItem(maxX: 1758), mode: .compact)
    let clampedLeft = PanelPlacement.frame(size: compactSize, visible: surfaceVisible, origin: .statusItem(maxX: 80), mode: .compact)
    check(clampedRight.maxX == surfaceVisible.maxX - m && clampedLeft.minX == surfaceVisible.minX + m,
          "status-item placement clamps horizontally inside visibleFrame margins")
    let statusExpanded = PanelPlacement.frame(size: CGSize(width: 784, height: 680), visible: surfaceVisible,
                                              origin: .statusItem(maxX: 1668), mode: .expanded)
    let statusFull = PanelPlacement.frame(size: compactSize, visible: surfaceVisible,
                                          origin: .statusItem(maxX: 1668), mode: .fullScreen)
    check(statusExpanded == CGRect(x: 488, y: 247, width: 784, height: 680) && statusFull == surfaceVisible,
          "promoting status-item panel to .expanded centres smoothly and .fullScreen fills visibleFrame")

    // Status-item request toggle, failed-show recovery, and equal-size mode transition.
    let statusState = QuickPanelState()
    let statusReq = PanelRequest(via: "status-item", origin: .statusItem(maxX: 1668))
    check(statusReq.display == .pointer, "status-item panel opens on the pointer/anchor display")
    check(statusState.toggle(statusReq) && statusState.shown && statusState.origin == .statusItem(maxX: 1668),
          "status-item toggle opens panel anchored to status-item maxX")
    statusState.abortShowIfUnopened(hasWindow: false)
    check(!statusState.shown && statusState.toggle(statusReq) && statusState.shown,
          "failed show with no window clears shown so the next click opens the panel")
    statusState.abortShowIfUnopened(hasWindow: true)
    check(statusState.shown, "duplicate show while window exists leaves shown true")

    // Narrow display + 1-row layout where compact and expanded clamp to the exact same CGSize:
    // switching from .compact to .expanded still repositions from the menu bar to screen centre with animation,
    // and leaves no pending animation for a subsequent same-mode resize.
    let narrowVisible = CGRect(x: 0, y: 0, width: 420, height: 800)
    let narrowState = QuickPanelState()
    _ = narrowState.toggle(PanelRequest(via: "status-item", origin: .statusItem(maxX: 408)))
    let oneRowSize = CGSize(width: 396, height: 190)
    let compactNarrow = narrowState.beginPlacement(size: oneRowSize, visible: narrowVisible, mode: .compact)
    check(compactNarrow == CGRect(x: 12, y: 604, width: 396, height: 190),
          "compact status-item placement on narrow screen anchors 6 pt below menu bar")
    check(narrowState.updateGeometry(QuickPanelGeometry(size: oneRowSize, mode: .compact), visible: narrowVisible) == nil,
          "unchanged compact geometry produces no redundant placement")
    let expandedEqualSize = narrowState.updateGeometry(QuickPanelGeometry(size: oneRowSize, mode: .expanded), visible: narrowVisible)
    check(expandedEqualSize == QuickPanelState.PlacementUpdate(
        frame: CGRect(x: 12, y: 305, width: 396, height: 190),
        animated: true,
        modeChanged: true
    ), "expanding with identical CGSize still animates panel from menu bar to screen centre")
    let unrelatedResize = narrowState.updateGeometry(QuickPanelGeometry(size: CGSize(width: 396, height: 270), mode: .expanded),
                                                     visible: narrowVisible)
    check(unrelatedResize?.animated == false && unrelatedResize?.modeChanged == false
          && unrelatedResize?.frame == CGRect(x: 12, y: 265, width: 396, height: 270),
          "subsequent content resize in the same mode updates synchronously without a leaked animation")
}

func runQuickPanelTests() {
    testQuickControlsByCapability()
    testQuickWrites()
    testQuickAdapterMode()
    testQuickFollowsOtherChanges()
    testQuickWritesNothingUnasked()
    testQuickLeavesOut()
    testQuickMark()
    runSystemControlsTests()
    testAcePanelAction()
    testPanelPlacement()
}
