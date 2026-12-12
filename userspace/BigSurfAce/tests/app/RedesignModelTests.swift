// SPDX-License-Identifier: BSD-3-Clause
// the pane layout, the slider scales, the key map and its capture, the action
// catalogue and shortcut recorder, the gesture groups and the coalescing setter.
import Foundation

/// The catalog as aced lists it with `values` handled and applied on one instance.
func redesignStates(_ values: [String: SettingValue]) -> [SettingState] {
    catalogStates().map { s in
        guard let v = values[s.descriptor.id] else { return s }
        var d = s.descriptor; d.unavailableReason = nil
        return SettingState(descriptor: d, value: v, stored: true, apply: ApplyStatus(.applied, instances: 1))
    }
}

func redesignModel(_ values: [String: SettingValue]) -> Harness {
    let h = Harness()
    h.model.connect()
    h.daemon.answer(.success(Reply(snapshot: Snapshot(file: "ok", settings: redesignStates(values)))))
    return h
}

func testPaneLayout() {
    let named = PaneLayout.sections.values.flatMap { $0 }.flatMap { $0.settings }
    check(Set(named).count == named.count, "no setting is in two sections")
    for d in Catalog.all {
        check(named.contains(d.id) != (PaneLayout.dropped[d.id] != nil), "\(d.id) has one section, or a reason for none")
    }
    check(named.allSatisfy { Catalog.descriptor($0) != nil }, "sections name catalog settings only")
    let actions = PaneLayout.sections.values.flatMap { $0 }.flatMap { $0.actions }
    check(Set(actions) == Set(ActionCatalog.all.map { $0.id }), "every listed action has a section")
    check(PaneLayout.pane(of: "keyboard.flex-haptic-strength", area: .keyboard) == .cover
          && PaneLayout.pane(of: "scroll.invert-touchscreen", area: .keyboard) == .touchscreen
          && PaneLayout.pane(of: "scroll.invert-mouse", area: .keyboard) == .system
          && PaneLayout.pane(of: "performance.charge-limit", area: .battery) == .battery
          && PaneLayout.pane(of: PanelRefreshSetting.settingID, area: .battery) == .display
          && PaneLayout.pane(of: FrameMeterSetting.settingID, area: .field) == .display
          && PaneLayout.pane(of: Catalog.postureRulesID, area: .touch) == .system, "settings sit with their device")

    // A setting aced lists that no section names is shown, with its device.
    var extra = Catalog.descriptor("pen.tilt")!
    extra.id = "display.colour-profile"; extra.area = .battery; extra.title = "Colour profile"; extra.unavailableReason = nil
    check(PaneLayout.pane(of: extra.id, area: extra.area) == .display, "a display.* setting falls to the Display pane")
    check(PaneLayout.unplaced(Catalog.all + [extra], in: .display) == [extra.id]
          && PaneLayout.unplaced(Catalog.all + [extra], in: .battery).isEmpty, "it is unplaced there and nowhere else")
    let h = Harness()
    h.model.connect()
    h.daemon.answer(.success(Reply(snapshot: Snapshot(file: "ok", settings: catalogStates()
        + [SettingState(descriptor: extra, value: .bool(false), stored: false, apply: ApplyStatus(.applied, instances: 1))]))))
    check(h.model.sections(.display).map { $0.id } == ["panel", "meter", "more"] && h.model.sections(.display).last?.settings == [extra.id],
          "the Display pane gets a last section for it")
    check(h.model.sections(.cover).map { $0.id } == ["keys", "click", "touchpad", "bluetooth"]
          && h.model.sections(.cover)[3].actions.isEmpty, "sections keep their order; an action aced does not list is left out")
    check(AcePane.devices == [.cover, .touchscreen, .pen, .controller, .display, .ipad, .battery, .system]
          && AcePane.diagnostics == [.problems, .status, .displayTest, .speakerTest], "devices first, then diagnostics")

    let hits = PaneLayout.search("haptic", settings: Catalog.all)
    check(hits == [SearchHit(pane: .cover, section: "Touchpad click", id: "keyboard.flex-haptic-strength", title: "Flex click strength")],
          "haptic finds the one setting, with its pane and section")
    check(PaneLayout.search("120 hz", settings: Catalog.all).map { $0.id } == [PanelRefreshSetting.settingID], "every word must match")
    check(PaneLayout.search("pen", settings: Catalog.all).first == SearchHit(pane: .pen, section: "", id: nil, title: "Pen"),
          "a pane's name is a hit")
    check(PaneLayout.search("fn lock", settings: Catalog.all).allSatisfy { $0.id != "keyboard.fn-lock" }, "a dropped setting is not found")
    check(PaneLayout.search("deadzone", settings: Catalog.all).map { $0.id } == [Switch2Settings.deadzoneID],
          "deadzone search finds the Switch 2 deadzone setting")
    check(PaneLayout.search("controller", settings: Catalog.all).first == SearchHit(pane: .controller, section: "", id: nil, title: "Controller"),
          "Controller pane is searchable")
    check(PaneLayout.search("  ", settings: Catalog.all).isEmpty, "no words, no hits")
}

func testSliderScales() {
    let charge = SliderScale.chargeLimit(.integer(50, 100, step: 5, unit: "%"))
    check(charge.quantise(77.4) == 75 && charge.quantise(77.6) == 80 && charge.quantise(12) == 50 && charge.quantise(140) == 100,
          "a position becomes the nearest hardware step within the range")
    check(charge.steps == 11 && charge.ticks == 11 && charge.label(80) == "80%" && charge.label(100) == "100% (adaptive charging)",
          "one tick per step; 100 is named")
    let click = SliderScale.clickPressure(.integer(1, 3, step: 1, unit: ""))
    check(click.landmarks.map { $0.label } == ["Light (about 110 g)", "Medium (about 150 g)", "Firm (about 190 g)"] && click.ticks == 3,
          "the Flex's three press forces")
    let narrow = SliderScale.clickPressure(.integer(1, 2, step: 1, unit: ""))
    check(narrow.landmarks.map { $0.label } == ["Light (about 110 g)", "Firm (about 190 g)"] && narrow.quantise(2.9) == 2,
          "a pad that reports two levels gets two")
    let haptic = SliderScale.haptic(.integer(0, 100, step: 1, unit: "%"))
    check(haptic.ticks == 0 && haptic.label(0) == "Off" && haptic.label(40) == "40%", "101 steps: no ticks; 0 is Off")
    check(haptic.strength(0) == "Off" && haptic.strength(20) == "Light" && haptic.strength(50) == "Medium" && haptic.strength(90) == "Strong",
          "a strength in words")
    let quiet = SliderScale.quietTime(.integer(0, 2000, step: 100, unit: "ms"))
    check(quiet.quantise(149) == 100 && quiet.quantise(150) == 200 && quiet.label(0) == "Off" && quiet.label(300) == "300 ms", "quiet time")
    check(SliderScale(lo: 5, hi: 5, step: 0).quantise(9) == 5, "a range of one value")
}

func testTrackpadGestureSet() {
    for choice in ["all", "none", "zoom", "rotate", "multi", "zoom,rotate", "zoom,multi", "rotate,multi"] {
        check(TrackpadGestureSet(choice: choice).choice == choice, "\(choice) round-trips")
    }
    var set = TrackpadGestureSet(choice: "all")
    set.rotate = false
    check(set.choice == "zoom,multi", "all without rotate")
    set.zoom = false; set.multi = false
    check(set.choice == "none", "nothing left")
    let h = redesignModel(["touch.trackpad-gestures": .choice("zoom,rotate")])
    check(h.model.trackpadGestures == TrackpadGestureSet(zoom: true, rotate: true, multi: false), "the model reads the stored choice")
}

func testPowerModeTargetAndNotes() {
    var h = redesignModel(["performance.scheduler-mode": .choice("auto"), "performance.engine-mode": .choice("balanced")])
    check(h.model.powerModeTarget?.settingID == "performance.scheduler-mode" && h.model.powerModeTarget?.selected == "auto"
          && h.model.powerModeTarget?.choices.map { $0.title } == ["Automatic", "Performance", "Balanced"],
          "the scheduler takes the mode while it runs")
    h = redesignModel(["performance.engine-mode": .choice("default")])
    check(h.model.powerModeTarget?.settingID == "performance.engine-mode"
          && h.model.powerModeTarget?.choices.first?.title == "As the Surface started", "else the power engine")
    h = redesignModel([:])
    check(h.model.powerModeTarget == nil, "neither: no picker")

    h = redesignModel(["pen.tilt": .bool(true)])
    var row = h.row("pen.tilt")
    check(h.model.note(row) == nil && !h.model.isProblem(row), "an applied value needs no words")
    row.apply = ApplyStatus(.refused, instances: 1, detail: "reads back off")
    check(h.model.note(row) == "The driver refused it: reads back off" && h.model.isProblem(row), "a refusal is said")
    row.apply = ApplyStatus(.noDriver, detail: "SurfaceHIDDriver is not present")
    check(h.model.note(row)?.hasPrefix("Saved; applied when the driver starts") == true, "a value that waits says so")
    check(h.model.note(h.row("pen.eraser")) == Catalog.descriptor("pen.eraser")?.unavailableReason, "an unavailable setting says why")
    check(h.model.hardwarePresent("pen.tilt") && !h.model.hardwarePresent("pen.eraser"), "hardware is present with a serving instance")
    check(h.model.feelDisabledReason("pen.tilt", absent: "x") == nil
          && h.model.feelDisabledReason("pen.eraser", absent: "x") == Catalog.descriptor("pen.eraser")?.unavailableReason,
          "a feel control is enabled on present hardware")
    var absent = redesignStates(["keyboard.flex-haptic-strength": .integer(40)])
    let i = absent.firstIndex { $0.descriptor.id == "keyboard.flex-haptic-strength" }!
    absent[i].apply = ApplyStatus(.noDriver)
    h.daemon.emit([absent[i]])
    check(h.model.feelDisabledReason("keyboard.flex-haptic-strength", absent: "Attach the Flex keyboard.") == "Attach the Flex keyboard.",
          "and disabled with what to attach while it is away")
    check(AppModel.scrollWord(inverted: false, systemNatural: true) == "natural"
          && AppModel.scrollWord(inverted: true, systemNatural: true) == "traditional"
          && AppModel.scrollWord(inverted: true, systemNatural: false) == "natural", "a device's direction")
}

func testKeyMap() {
    let caps = KeyRef(0x07, 0x39), esc = KeyRef(0x07, 0x29), a = KeyRef(0x07, 0x04), b = KeyRef(0x07, 0x05)
    let lalt = KeyRef(0x07, 0xE2), lgui = KeyRef(0x07, 0xE3), f1 = KeyRef(0x07, 0x3A), dim = KeyRef(0x0C, 0x70)
    func pair(_ f: KeyRef, _ t: KeyRef) -> UsagePair { UsagePair(fromPage: f.page, fromUsage: f.usage, toPage: t.page, toUsage: t.usage) }

    // The cover driver's order: the owner's entry, else the built-in rewrites.
    var map = KeyMap(swap: true, standardFunctionKeys: true)
    check(map.sends(lalt) == lgui && map.sends(lgui) == lalt && map.sends(f1) == dim && map.sends(dim) == f1 && map.sends(a) == a,
          "the Option/Command exchange and the function-row exchange")
    map.pairs = [pair(lalt, esc)]
    check(map.sends(lalt) == esc && map.sends(lgui) == lalt, "a remapping wins over the exchange for the key it names")
    check(map.sources(sending: lalt) == [lgui] && map.sources(sending: esc).contains(lalt), "the mapping run backwards")
    check(KeyMap().sends(KeyMap.fn) == nil && KeyMap().sends(KeyMap.copilot) == nil, "Fn and the Copilot key as sent reach macOS as no key")

    // The keyboard picture carries every key once; the top row has the action and the F-key.
    check(Set(CoverKeyboard.keys.map { $0.id }).count == CoverKeyboard.keys.count && Set(CoverKeyboard.refs).count == CoverKeyboard.refs.count,
          "each key and each usage once")
    check(CoverKeyboard.key(sending: dim)?.id == "f1" && CoverKeyboard.key(sending: f1)?.refs == [dim, f1], "F1 sends brightness down or F1")
    check(CoverKeyboard.refs.allSatisfy { $0 == KeyMap.fn || pair($0, $0 == a ? b : a).problem == nil },
          "every key of the picture is one the cover driver takes as a source")
    check(CoverKeyboard.rows.dropFirst().map { $0.reduce(0) { $0 + $1.width } }.allSatisfy { $0 == 15 }, "the rows are 15 units wide")

    // Changes as the settings they write.
    map = KeyMap()
    check(try! map.assign(caps, to: esc).get() == [SettingWrite(KeyMap.remapID, .usageMap([pair(caps, esc)]))], "one remapping")
    map.pairs = [pair(caps, esc), pair(a, b)]
    check(try! map.assign(caps, to: lgui).get() == [SettingWrite(KeyMap.remapID, .usageMap([pair(a, b), pair(caps, lgui)]))],
          "a key's new target replaces its old one")
    check(try! map.assign(caps, to: caps).get() == [SettingWrite(KeyMap.remapID, .usageMap([pair(a, b)]))], "its own key removes it")
    check(try! map.assign(esc, to: esc).get().isEmpty, "nothing to remove, nothing written")
    check(map.changes.map { $0.from + ">" + $0.to } == ["Caps Lock>Escape", "A>B"] && map.change(esc) == nil, "only the changed keys are listed")
    check(map.lost == [caps, a] && map.swapPartner(of: caps) == esc && map.swapPartner(of: a) == b, "nothing sends Caps Lock or A now")
    map.pairs.append(pair(esc, caps))
    check(map.lost == [a] && map.swapPartner(of: caps) == nil, "a swap loses neither key")
    var full = KeyMap(pairs: (0..<32).map { pair(KeyRef(0x07, 0x04 + UInt32($0)), esc) })
    if case .failure(let e) = full.assign(caps, to: esc) { check(e.message.hasPrefix("32 keys are remapped"), "a full table says so") }
    else { check(false, "a 33rd remapping is refused") }
    full.pairs.removeLast()
    check((try? full.assign(caps, to: esc).get())?.count == 1, "room again")
    if case .failure = map.assign(caps, to: KeyMap.fn) {} else { check(false, "Fn is no target") }

    // The Copilot key: one key, three settings.
    map = KeyMap(pairs: [pair(KeyMap.copilot, esc)], copilotTarget: "f13")
    check(map.copilotSummary() == "Escape" && map.changes.map { $0.to } == ["Escape"], "its remapping wins and is listed once")
    let mission = GestureAction("mission-control")
    check(map.setCopilot(CopilotKey.actionTarget, action: mission)
          == [SettingWrite(KeyMap.remapID, .usageMap([])), SettingWrite(CopilotKey.actionSettingID, .action(mission)),
              SettingWrite(CopilotKey.settingID, .choice("action"))], "the remapping goes, the action is stored, then the key is switched")
    map = KeyMap(copilotTarget: "action", copilotAction: mission)
    check(map.setCopilot("action", action: mission).isEmpty && map.copilotSummary() == "Mission Control"
          && map.changes.map { $0.from + ">" + $0.to } == ["Copilot>Mission Control"], "the same choice writes nothing")
    check(map.reset(KeyMap.copilot) == [SettingWrite(CopilotKey.settingID, .choice("as-sent"))], "back to as sent")
    map = KeyMap(copilotTarget: "right-command")
    check(map.sends(KeyMap.copilot) == KeyRef(0x07, 0xE7) && map.sources(sending: KeyRef(0x07, 0xE7)) == [KeyMap.copilot],
          "the Copilot key as Right Command is found by its press")
    check(Handlers_copilotTargetNames.allSatisfy { KeyMap(copilotTarget: $0).copilotSummary() != $0 }, "every target has words")

    // Through the model: the writes go in order and stop at a refusal.
    let h = redesignModel([KeyMap.remapID: .usageMap([pair(KeyMap.copilot, esc)]), CopilotKey.settingID: .choice("as-sent"),
                           CopilotKey.actionSettingID: .action(GestureAction("none")), "keyboard.swap-option-command": .bool(true),
                           "keyboard.function-keys": .choice("standard")])
    check(h.model.keyMap == KeyMap(pairs: [pair(KeyMap.copilot, esc)], swap: true, standardFunctionKeys: true), "the model's key map")
    var done: [WireError?] = []
    h.model.apply(h.model.keyMap.setCopilot("action", action: mission)) { done.append($0) }
    check(h.daemon.requests.last == Request(op: .set, id: KeyMap.remapID, value: .usageMap([])), "the first write")
    h.daemon.answer(.success(Reply(state: redesignStates([KeyMap.remapID: .usageMap([])]).first { $0.descriptor.id == KeyMap.remapID })))
    check(h.daemon.requests.last == Request(op: .set, id: CopilotKey.actionSettingID, value: .action(mission)), "then the second")
    h.daemon.answer(.failure(WireError(.refused, "the agent refused")))
    check(done.count == 1 && done[0]?.message == "the agent refused" && h.daemon.requests.count == 3, "a refusal ends the change")
    check(!h.model.selectable(CoverKeyboard.keys.first { $0.refs == [KeyMap.fn] }!) && h.model.selectable(CoverKeyboard.keys[0]),
          "Fn is selectable only on a cover that has sent it")
}

/// Handlers.copilotTargets (the daemon's list is not linked into the app tests).
let Handlers_copilotTargetNames = ["none", "right-command", "right-option", "right-control", "context-menu", "f13", "f14", "f15", "f16",
                                   "f17", "f18", "f19", "fn"]

func testKeyCapture() {
    let caps = KeyRef(0x07, 0x39), a = KeyRef(0x07, 0x04), b = KeyRef(0x07, 0x05)
    var capture = KeyCapture()
    capture.keyDown(keyCode: 0x39, map: KeyMap())
    check(capture.state == .idle, "a key while not listening is nothing")
    capture.start()
    capture.keyDown(keyCode: 0x39, map: KeyMap())
    check(capture.state == .found([caps]), "Caps Lock pressed, Caps Lock found")
    capture.start()
    capture.keyDown(keyCode: 0x0b, map: KeyMap(pairs: [UsagePair(fromPage: 0x07, fromUsage: 0x04, toPage: 0x07, toUsage: 0x05)]))
    check(capture.state == .found([a, b]), "A sends B: a B may be either key")
    capture.start()
    capture.mediaKey(3, map: KeyMap())
    check(capture.state == .found([KeyRef(0x0C, 0x70)]), "the brightness-down key")
    capture.start()
    capture.mediaKey(3, map: KeyMap(standardFunctionKeys: true))
    check(capture.state == .found([KeyRef(0x07, 0x3A)]), "with F1-F12 as the row, brightness down came from the key's F1 layer")
    capture.start()
    capture.keyDown(keyCode: 0x7f, map: KeyMap())
    if case .unknown(let why) = capture.state { check(why.contains("key code 127"), "an unknown key code says so") } else { check(false, "unknown") }
    capture.start()
    capture.keyDown(keyCode: 0x69, map: KeyMap())
    if case .unknown(let why) = capture.state { check(why.contains("F13"), "no cover key sends F13") } else { check(false, "no source") }
    capture.cancel()
    check(capture.state == .idle, "cancelled")

    check(GestureBindings.shortcutUsages.allSatisfy { u in
        KeyCodes.keyCode(usage: UInt32(u)).flatMap { KeyCodes.usage(keyCode: $0) } == KeyRef(0x07, UInt32(u)) },
          "every shortcut key has a key code and comes back from it")
    check(CoverKeyboard.refs.filter { $0.page == 0x07 }.allSatisfy { KeyCodes.keyCode(usage: $0.usage) != nil },
          "every keyboard-page key of the picture can be captured")
}

func testActionCatalogue() {
    let placed = ActionCatalogue.categories.flatMap { $0.types }
    check(Set(placed).count == placed.count
          && Set(placed) == Set(GestureBindings.actionTypes.map { $0.id }).subtracting(["none"]), "every action is in one category")
    let all = ["field-mark", "spotlight", "app-expose"]
    check(ActionCatalogue.groups(matching: "miss", vocabulary: all).flatMap { $0.entries }.map { $0.type } == ["mission-control"],
          "a search narrows the list")
    check(ActionCatalogue.groups(matching: "sound", vocabulary: all).first?.entries.count == 5, "a category's name finds its actions")
    check(ActionCatalogue.groups(matching: "zzz", vocabulary: all).isEmpty, "nothing found, no groups")
    check(ActionCatalogue.unsupported("spotlight", vocabulary: all) == nil && ActionCatalogue.unsupported("quick-note", vocabulary: all) != nil
          && ActionCatalogue.unsupported("quick-note", vocabulary: nil) != nil && ActionCatalogue.unsupported("mission-control", vocabulary: nil) == nil,
          "an action the agent must list is offered only when it does")
    check(ActionCatalogue.summary(GestureAction("shortcut", usage: 0x2C, modifiers: ["command", "control"])) == "⌃⌘Space"
          && ActionCatalogue.summary(GestureAction("open-app", bundle: "com.apple.Safari"), appName: { _ in "Safari" }) == "Open Safari"
          && ActionCatalogue.summary(GestureAction("open-app", bundle: "com.apple.Safari")) == "Open com.apple.Safari"
          && ActionCatalogue.summary(GestureAction("script", path: "/usr/local/bin/x.sh")) == "Run x.sh"
          && ActionCatalogue.summary(GestureAction("none")) == "Nothing", "an action in a few words")

    var r = ShortcutRecorder()
    r.key(keyCode: 0x31, modifiers: ["command"])
    check(r.state == .idle, "not recording: nothing")
    r.start()
    r.key(keyCode: 0x31, modifiers: ["shift", "command"])
    check(r.state == .recorded(GestureAction("shortcut", usage: 0x2C, modifiers: ["shift", "command"])), "Shift-Command-Space, modifiers in order")
    r.start()
    r.key(keyCode: 0x39, modifiers: [])
    if case .refused = r.state {} else { check(false, "Caps Lock is no shortcut key") }
    r.key(keyCode: 0x69, modifiers: [])
    check(r.state == .recorded(GestureAction("shortcut", usage: 0x68, modifiers: [])), "after a refusal the next key counts; F13 alone is a shortcut")
    r.start()
    r.key(keyCode: 0x0c, modifiers: ["control", "command"])
    if case .refused(let why) = r.state { check(!why.isEmpty, "Control-Command-Q is refused") } else { check(false, "the lock shortcut is refused") }
    r.key(keyCode: 0x35, modifiers: [])
    check(r.state == .idle, "Escape alone cancels")
}

func testGestureGroups() {
    let draft = GestureDraft.preset(named: "system")!
    let layout = SystemLayout(dock: "bottom", stageManager: false)
    let groups = draft.groups(layout)
    check(groups.map { $0.id } == ["edge-top", "edge-bottom", "edge-left", "edge-right", "corners", "fingers-3", "fingers-4", "fingers-5"],
          "by where a gesture starts")
    check(groups[0].rows.map { $0.trigger } == ["0 % to 70 % from the left, swipe in", "70 % to 100 % from the left, swipe in"]
          && groups[0].rows.map { $0.action } == ["Notification Center", "Control Center"], "the top edge's two zones")
    check(groups[1].rows.map { $0.trigger + ": " + $0.action } == ["Whole edge, swipe in: Follow macOS (now: Hide or show the Dock)"],
          "the Dock's edge says what Follow macOS does now")
    check(groups[4].rows.count == 4 && groups[4].rows[0].trigger == "Top Left, swipe in" && groups[5].rows.isEmpty
          && groups[5].empty == "Go to macOS as trackpad gestures", "corners; no finger gestures in this preset")
    check(draft.isSystemPreset && draft.presetTitle == "Follows system layout" && GestureDraft.preset(named: "ipad")?.presetTitle == "iPad",
          "a draft that is a preset is named")
    var mine = GestureDraft.preset(named: "windows")!
    check(mine.groups(layout)[5].rows.map { $0.trigger } == ["Swipe left", "Swipe right", "Swipe down"], "three-finger swipes")
    check(mine.addMultiFinger(.tap(fingers: 4), GestureAction("shortcut", usage: 0x2C, modifiers: ["command"])) == nil
          && mine.groups(layout)[6].rows.map { $0.trigger + ": " + $0.action } == ["Tap: ⌘Space"] && mine.presetTitle == nil,
          "an added gesture lands in its group")
    let ipad = GestureDraft.preset(named: "ipad")!
    check(ipad.groups(layout)[1].rows.map { $0.trigger }
          == ["Whole edge, swipe in", "Whole edge, swipe in 15 mm and hold", "Whole edge, swipe in 60 mm"], "stages by reach")
    check(ipad.gestureLine(row: 4, layout) == "Bottom edge 0 %–100 %, 15 mm swipe, then hold 300 ms → Mission Control"
          && ipad.gestureLine(row: 0, layout) == nil && ipad.gestureLine(row: 99, layout) == nil, "the gesture a reported row names")
}

func testSetLatest() {
    let id = "keyboard.flex-haptic-strength"
    let h = redesignModel([id: .integer(40)])
    func reply(_ v: Int) -> Result<Reply, WireError> {
        .success(Reply(state: redesignStates([id: .integer(v)]).first { $0.descriptor.id == id }))
    }
    h.model.setLatest(id, .integer(50))
    h.model.setLatest(id, .integer(60))
    h.model.setLatest(id, .integer(70))
    check(h.daemon.requests.filter { $0.op == .set }.map { $0.value } == [.integer(50)], "one change in flight; the rest wait")
    h.daemon.answer(reply(50))
    check(h.daemon.requests.filter { $0.op == .set }.map { $0.value } == [.integer(50), .integer(70)], "then only the newest goes")
    h.daemon.answer(reply(70))
    check(h.daemon.requests.filter { $0.op == .set }.count == 2 && h.model.integer(h.row(id)) == 70, "and nothing after it")
    h.model.setLatest(id, .integer(70))
    check(h.daemon.requests.filter { $0.op == .set }.count == 2, "the value in force is not sent again")
}

func runRedesignModelTests() {
    testPaneLayout()
    testSliderScales()
    testTrackpadGestureSet()
    testPowerModeTargetAndNotes()
    testKeyMap()
    testKeyCapture()
    testActionCatalogue()
    testGestureGroups()
    testSetLatest()
}
