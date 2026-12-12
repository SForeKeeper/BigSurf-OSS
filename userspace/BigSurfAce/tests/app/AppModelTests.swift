// SPDX-License-Identifier: BSD-3-Clause
// View-model tests: the real AppModel against FakeDaemon, callbacks delivered
// inline and reconnect timers run by hand.
import Foundation

var checks = 0
func check(_ condition: @autoclosure () -> Bool, _ what: String, file: StaticString = #file, line: UInt = #line) {
    checks += 1
    if !condition() {
        FileHandle.standardError.write(Data("FAIL \(what) (\(file):\(line))\n".utf8))
        exit(1)
    }
}

final class Harness {
    var daemons: [FakeDaemon] = []
    var timers: [(Double, () -> Void)] = []
    /// macOS's Low Power Mode as NSProcessInfo would read it.
    var lowPower = false
    /// macOS behind the panel's system controls; set before the model is first used. nil: a model with none.
    var system: FakeSystem?
    lazy var model = AppModel(makeDaemon: { [unowned self] in let d = FakeDaemon(); self.daemons.append(d); return d },
                              deliver: { $0() }, after: { [unowned self] s, b in self.timers.append((s, b)) },
                              lowPowerMode: { [unowned self] in self.lowPower }, system: system)
    var daemon: FakeDaemon { daemons.last! }
    func connected() -> AppModel {
        model.connect()
        daemon.answer(.success(Reply(snapshot: Snapshot(file: "ok", settings: catalogStates()))))
        return model
    }
    func row(_ id: String) -> SettingState { model.state(id)! }
}

func testListing() {
    let h = Harness()
    h.model.connect()
    check(h.model.connection == .connecting && h.daemon.requests == [Request(op: .subscribe)], "subscribes on connect")
    check(!h.model.isEnabled(profileState("balanced", ApplyStatus(.applied))), "nothing is editable before the snapshot")
    h.daemon.answer(.success(Reply(snapshot: Snapshot(file: "ok", settings: catalogStates()))))
    let m = h.model
    check(m.connection == .connected, "connected after the snapshot")
    check(m.panes == [.touch, .pen, .keyboard, .controller, .buttons, .performance, .battery, .field, .status], "one pane per area, in order")
    check(m.settings(in: .performance).first?.descriptor.id == profileID, "the profile is in the performance pane")
    check(m.quickSettings.map { $0.descriptor.id } == ["touch.mode", "touch.one-finger-drag", "touch.onscreen-keyboard",
                                                    "keyboard.fn-lock", profileID],
          "the menu-bar panel lists the quick settings")
    let touch = h.row("touch.mode")
    check(!m.isEnabled(touch) && m.statusLine(touch).contains("no handler for the touch driver's TouchMode"),
          "unavailable: disabled, with reason")
    check(m.settings(in: .status).isEmpty && m.statusGroups.isEmpty, "the status pane has no settings and no report yet")
    check(m.isEnabled(h.row(profileID)) && m.statusLine(h.row(profileID)) == "Applied", "the handled setting is editable")
    check(m.choiceID(h.row(profileID)) == "balanced" && m.choiceID(touch) == "", "picker selection follows the value")
}

// what aced lists on the Surface with the touch adapter present and the
// on-screen keyboard agent not installed.
func testTouchPane() {
    let h = Harness()
    h.model.connect()
    let states = catalogStates().map { s -> SettingState in
        var s = s
        if s.descriptor.id == "touch.one-finger-drag" {
            s.descriptor.unavailableReason = nil
            s.value = .choice("scroll"); s.stored = true; s.apply = ApplyStatus(.applied, instances: 1)
        } else if s.descriptor.id == "touch.onscreen-keyboard" {
            s.descriptor.unavailableReason = "The on-screen keyboard agent (bigsurf-touch-keyboard) is not installed on this Mac."
            s.apply = ApplyStatus(.unavailable)
        }
        return s
    }
    h.daemon.answer(.success(Reply(snapshot: Snapshot(file: "ok", settings: states))))
    let m = h.model
    check(m.settings(in: .touch).map { $0.descriptor.id } == ["touch.mode", "touch.one-finger-drag", "touch.onscreen-keyboard",
                                                              "touch.edge-swipe-actions", "touch.trackpad-gestures",
                                                              "touch.shell-gestures", "touch.profile", "touch.automatic-profile",
                                                              "touch.raw-apps", "touch.gesture-bindings", "touch.rotation",
                                                              "touch.posture-rules"],
          "the touch pane lists its settings in catalog order")
    let drag = h.row("touch.one-finger-drag")
    check(m.isEnabled(drag) && m.statusLine(drag) == "Applied" && m.choiceID(drag) == "scroll", "one-finger drag: Applied, scroll")
    let keyboard = h.row("touch.onscreen-keyboard")
    check(!m.isEnabled(keyboard) && m.statusLine(keyboard).contains("not installed"), "keyboard agent absent: disabled with the reason")
    let edge = h.row("touch.edge-swipe-actions")
    check(!m.isEnabled(edge) && m.statusLine(edge).contains("TouchEdgeSwipes"), "edge swipes: no handler, with the reason")
    m.set("touch.one-finger-drag", .choice("pointer"))
    check(h.daemon.requests.last == Request(op: .set, id: "touch.one-finger-drag", value: .choice("pointer"))
          && m.statusLine(h.row("touch.one-finger-drag")) == "Applying…", "a pick is sent to aced")
    var applied = drag; applied.value = .choice("pointer")
    h.daemon.answer(.success(Reply(state: applied)))
    check(m.choiceID(h.row("touch.one-finger-drag")) == "pointer" && m.statusLine(h.row("touch.one-finger-drag")) == "Applied",
          "aced's answer shows Applied")
}

// RawTouchApps: the list editor sends the whole list with one entry added or removed.
func testRawAppsList() {
    let h = Harness()
    h.model.connect()
    let id = "touch.raw-apps"
    let states = catalogStates().map { s -> SettingState in
        var s = s
        if s.descriptor.id == id {
            s.descriptor.unavailableReason = nil
            s.value = .textList(["com.adobe.Photoshop"]); s.stored = true; s.apply = ApplyStatus(.applied, instances: 1)
        }
        return s
    }
    h.daemon.answer(.success(Reply(snapshot: Snapshot(file: "ok", settings: states))))
    let m = h.model
    check(m.isEnabled(h.row(id)) && m.listItems(h.row(id)) == ["com.adobe.Photoshop"], "the stored list is shown")
    var errors: [WireError?] = []
    m.addListItem(id, "  ") { errors.append($0) }
    check(errors.last??.code == .invalidValue && h.daemon.requests.last?.op != .set, "a blank entry is not sent")
    m.addListItem(id, " org.blenderfoundation.blender ") { errors.append($0) }
    check(h.daemon.requests.last == Request(op: .set, id: id, value: .textList(["com.adobe.Photoshop", "org.blenderfoundation.blender"])),
          "add sends the list with the trimmed entry appended")
    var two = h.row(id); two.value = .textList(["com.adobe.Photoshop", "org.blenderfoundation.blender"])
    h.daemon.answer(.success(Reply(state: two)))
    m.addListItem(id, "bad id") { errors.append($0) }
    check(errors.last??.code == .invalidValue, "an entry that is no bundle ID is refused before it is sent")
    m.removeListItem(id, at: 0)
    check(h.daemon.requests.last == Request(op: .set, id: id, value: .textList(["org.blenderfoundation.blender"])),
          "remove sends the rest")
}

// with bigsurf-pen-session installed, aced lists the five pen settings
// as available; the pane's pickers and switches send them.
// the posture rule editor adds, replaces and removes rules.
func testPostureRules() {
    let h = Harness()
    h.model.connect()
    let id = Catalog.postureRulesID
    let keyboardRule = PostureRule(posture: "tablet", setting: "touch.onscreen-keyboard", value: .bool(true))
    let states = catalogStates().map { s -> SettingState in
        var s = s
        if s.descriptor.id == id || s.descriptor.id == "touch.mode" || s.descriptor.id == "touch.onscreen-keyboard" {
            s.descriptor.unavailableReason = nil; s.apply = ApplyStatus(.applied, instances: 1)
        }
        if s.descriptor.id == id { s.value = .postureRules([keyboardRule]); s.stored = true }
        return s
    }
    h.daemon.answer(.success(Reply(snapshot: Snapshot(file: "ok", settings: states))))
    let m = h.model
    check(m.postureRules(h.row(id)) == [keyboardRule] && m.postureRuleLine(keyboardRule) == "Tablet: On-screen keyboard → on",
          "the stored rule is listed")
    check(m.postureTargets.map { $0.descriptor.id } == ["touch.mode", "touch.onscreen-keyboard", profileID],
          "only available switches and choices can be set by a rule")
    check(h.row("touch.mode").descriptor.kind.choices?.map { $0.id } ==
          ["direct-pointer+trackpad-gestures", "direct-pointer", "trackpad", "off"],
          "the generic touchscreen picker offers the optional trackpad mode without changing the default order")
    let mode = PostureRule(posture: "tablet", setting: "touch.mode", value: .choice("trackpad"))
    check(m.postureRuleLine(mode) == "Tablet: Touchscreen mode → Trackpad", "the trackpad posture choice is shown by its title")
    m.addPostureRule(id, mode)
    check(h.daemon.requests.last == Request(op: .set, id: id, value: .postureRules([keyboardRule, mode])), "add appends")
    var two = h.row(id); two.value = .postureRules([keyboardRule, mode])
    h.daemon.answer(.success(Reply(state: two)))
    let off = PostureRule(posture: "tablet", setting: "touch.onscreen-keyboard", value: .bool(false))
    m.addPostureRule(id, off)
    check(h.daemon.requests.last == Request(op: .set, id: id, value: .postureRules([off, mode])),
          "a second rule for the same posture and setting replaces the first")
    h.daemon.answer(.success(Reply(state: two)))
    m.removePostureRule(id, at: 0)
    check(h.daemon.requests.last == Request(op: .set, id: id, value: .postureRules([mode])), "remove sends the rest")
}

func testPenPane() {
    let h = Harness()
    h.model.connect()
    let defaults: [String: SettingValue] = ["pen.pressure-curve": .choice("linear"), "pen.barrel-button": .choice("right-click"),
                                            "pen.eraser": .choice("erase"), PenTopButton.clickSettingID: .action(GestureAction("none")),
                                            PenTopButton.doubleClickSettingID: .action(GestureAction("none")),
                                            PenTopButton.holdSettingID: .action(GestureAction("none")),
                                            "pen.tilt": .bool(true), "pen.hover-cursor": .bool(true),
                                            "pen.pressure-curve-points": .curve(.linear)]
    let states = catalogStates().map { s -> SettingState in
        var s = s
        if let v = defaults[s.descriptor.id] {
            s.descriptor.unavailableReason = nil; s.value = v; s.apply = ApplyStatus(.applied, instances: 1)
        }
        return s
    }
    h.daemon.answer(.success(Reply(snapshot: Snapshot(file: "ok", settings: states))))
    let m = h.model
    check(m.settings(in: .pen).map { $0.descriptor.id } == ["pen.pressure-curve", "pen.pressure-curve-points", "pen.barrel-button",
                                                            "pen.eraser", PenTopButton.clickSettingID,
                                                            PenTopButton.doubleClickSettingID, PenTopButton.holdSettingID,
                                                            "pen.tilt", "pen.hover-cursor"],
          "the pen pane lists digitizer and Bluetooth-button settings")
    check(m.settings(in: .pen).allSatisfy { m.isEnabled($0) }, "every pen setting is editable")
    check(m.choiceID(h.row("pen.barrel-button")) == "right-click", "the barrel picker shows the helper's default")
    m.set("pen.barrel-button", .choice("eraser"))
    check(h.daemon.requests.last == Request(op: .set, id: "pen.barrel-button", value: .choice("eraser")), "a barrel pick is sent")
    var barrel = h.row("pen.barrel-button"); barrel.value = .choice("eraser"); barrel.apply = ApplyStatus(.applied, instances: 1)
    h.daemon.answer(.success(Reply(state: barrel)))
    m.set("pen.hover-cursor", .bool(false))
    check(h.daemon.requests.last == Request(op: .set, id: "pen.hover-cursor", value: .bool(false)), "the hover switch is sent")
}

// the Buttons pane with a PlatformButtons kext that takes both settings.
func testButtonsPane() {
    let h = Harness()
    h.model.connect()
    let live: [String: SettingValue] = ["buttons.power-key": .choice("lock-screen"), "buttons.volume-chord": .choice("none")]
    let states = catalogStates().map { s -> SettingState in
        var s = s
        if let v = live[s.descriptor.id] {
            s.descriptor.unavailableReason = nil; s.value = v; s.apply = ApplyStatus(.notStored, instances: 1)
        }
        return s
    }
    h.daemon.answer(.success(Reply(snapshot: Snapshot(file: "ok", settings: states))))
    let m = h.model
    check(m.settings(in: .buttons).map { $0.descriptor.id } == ["buttons.volume-chord", "buttons.power-key"],
          "the buttons pane lists the chord and the power key")
    check(m.settings(in: .buttons).allSatisfy { m.isEnabled($0) }, "both button settings are editable")
    check(m.choiceID(h.row("buttons.power-key")) == "lock-screen" && m.choiceID(h.row("buttons.volume-chord")) == "none",
          "the pickers show the kext's values")
    m.set("buttons.volume-chord", .choice("screenshot"))
    check(h.daemon.requests.last == Request(op: .set, id: "buttons.volume-chord", value: .choice("screenshot")),
          "a chord pick is sent")
    var chord = h.row("buttons.volume-chord"); chord.value = .choice("screenshot"); chord.apply = ApplyStatus(.applied, instances: 1)
    h.daemon.answer(.success(Reply(state: chord)))
    m.set("buttons.power-key", .choice("native-power"))
    check(h.daemon.requests.last == Request(op: .set, id: "buttons.power-key", value: .choice("native-power")),
          "a power key pick is sent")
    // An older kext: the catalog reason, not editable.
    let o = Harness(); o.model.connect()
    o.daemon.answer(.success(Reply(snapshot: Snapshot(file: "ok", settings: catalogStates()))))
    check(!o.model.isEnabled(o.row("buttons.power-key")) && o.model.statusLine(o.row("buttons.power-key")).contains("no setter"),
          "without the setter: disabled, with the catalog reason")
}

// the engine mode row offers Default, selected while nothing is stored.
func testEngineModeDefaultRow() {
    let id = "performance.engine-mode"
    let h = Harness()
    h.model.connect()
    let states = catalogStates().map { s -> SettingState in
        var s = s
        if s.descriptor.id == id {
            s.descriptor.unavailableReason = nil; s.value = .choice("default")
            s.apply = ApplyStatus(.engineDefault, instances: 1, detail: "live mode performance")
        }
        return s
    }
    h.daemon.answer(.success(Reply(snapshot: Snapshot(file: "ok", settings: states))))
    let m = h.model
    let offered = (h.row(id).descriptor.kind.choices ?? []).map { $0.id }
    check(offered == ["default", "performance", "balanced"],
          "the engine mode row offers Default, Performance and Balanced")
    check(m.isEnabled(h.row(id)) && m.choiceID(h.row(id)) == "default"
          && m.statusLine(h.row(id)) == "Default: live mode performance", "nothing stored: Default selected, the live mode named")
    m.set(id, .choice("balanced"))
    check(h.daemon.requests.last == Request(op: .set, id: id, value: .choice("balanced")), "a Balanced pick is sent")
    var set = h.row(id); set.value = .choice("balanced"); set.stored = true; set.apply = ApplyStatus(.applied, instances: 1)
    h.daemon.answer(.success(Reply(state: set)))
    m.set(id, .choice("default"))
    check(h.daemon.requests.last == Request(op: .set, id: id, value: .choice("default")), "a Default pick is sent")
}

// the automatic-pairing switch in the Keyboard pane, read back from the
// bridge, and its reason while the bridge is not running.
func testFlexPairingSwitch() {
    let id = "keyboard.flex-automatic-pairing"
    let h = Harness()
    h.model.connect()
    let states = catalogStates().map { s -> SettingState in
        var s = s
        if s.descriptor.id == id { s.descriptor.unavailableReason = nil; s.value = .bool(true); s.apply = ApplyStatus(.notStored, instances: 1) }
        return s
    }
    h.daemon.answer(.success(Reply(snapshot: Snapshot(file: "ok", settings: states))))
    let m = h.model
    check(m.settings(in: .keyboard).contains { $0.descriptor.id == id && $0.descriptor.kind.form == .toggle },
          "the keyboard pane has the automatic-pairing switch")
    check(m.isEnabled(h.row(id)) && m.bool(h.row(id)) && m.statusLine(h.row(id)) == "Driver default",
          "with the bridge: editable, on as the bridge reads back")
    m.set(id, .bool(false))
    check(h.daemon.requests.last == Request(op: .set, id: id, value: .bool(false)), "turning it off is sent")
    var off = h.row(id); off.value = .bool(false); off.apply = ApplyStatus(.applied, instances: 1)
    h.daemon.answer(.success(Reply(state: off)))
    check(!m.bool(h.row(id)) && m.statusLine(h.row(id)) == "Applied", "the bridge's off is shown")
    // The bridge stops: aced sends the row unavailable with the bridge reason.
    var gone = h.row(id)
    gone.descriptor.unavailableReason = "The Bluetooth bridge (bigsurf-btusb, org.bigsurf.bluetooth) is not running, or it "
        + "is a build that does not publish FlexAutomaticPairing (before bt-usb-030)."
    gone.apply = ApplyStatus(.unavailable)
    h.daemon.emit([gone])
    check(!m.isEnabled(h.row(id)) && m.statusLine(h.row(id)).contains("Bluetooth bridge (bigsurf-btusb, org.bigsurf.bluetooth) is not running"),
          "bridge not running: disabled, with the bridge reason")
}

// the scroll inversions: switches the panes show as a direction (AppModel.scrollWord).
func testScrollDirection() {
    let h = Harness()
    h.model.connect()
    let reason = "The touch agent cannot tell touchscreen scrolling from the touchpad's."
    let states = catalogStates().map { s -> SettingState in
        var s = s
        switch s.descriptor.id {
        case "scroll.invert-mouse", "scroll.invert-touchpad":
            s.descriptor.unavailableReason = nil; s.value = .bool(s.descriptor.id == "scroll.invert-mouse")
            s.apply = ApplyStatus(.applied, instances: 1)
        case "scroll.invert-touchscreen": s.descriptor.unavailableReason = reason
        default: break
        }
        return s
    }
    h.daemon.answer(.success(Reply(snapshot: Snapshot(file: "ok", settings: states))))
    let m = h.model
    check(m.bool(h.row("scroll.invert-mouse")) && !m.bool(h.row("scroll.invert-touchpad")), "each device's inversion as aced reports it")
    check(!m.isEnabled(h.row("scroll.invert-touchscreen")) && m.statusLine(h.row("scroll.invert-touchscreen")) == reason,
          "an unsupported kind: disabled with the reason")
    m.set("scroll.invert-touchpad", .bool(true))
    check(h.daemon.requests.last == Request(op: .set, id: "scroll.invert-touchpad", value: .bool(true)), "the switch is sent")
    h.daemon.answer(.failure(WireError(.refused, "bigsurf-touch-keyboard refused true: io-error")))
    check(!m.bool(h.row("scroll.invert-touchpad")) && m.statusLine(h.row("scroll.invert-touchpad")).contains("io-error"),
          "a refusal reverts the switch, and is shown")
}

func testSetRoundTrip() {
    let h = Harness(); let m = h.connected()
    var done: [WireError?] = []
    m.set(profileID, .choice("best-performance")) { done.append($0) }
    check(h.daemon.requests.last == Request(op: .set, id: profileID, value: .choice("best-performance")), "set goes to aced")
    check(m.choiceID(h.row(profileID)) == "best-performance" && !m.isEnabled(h.row(profileID)), "shown while in flight")
    check(m.statusLine(h.row(profileID)) == "Applying…", "in-flight line")
    h.daemon.answer(.success(Reply(state: profileState("best-performance", ApplyStatus(.applied, instances: 1)))))
    check(done.count == 1 && done[0] == nil && m.isEnabled(h.row(profileID)), "reply completes the set")
    check(m.statusLine(h.row(profileID)) == "Applied", "applied line from aced's state")
    // Saved without the driver.
    m.set(profileID, .choice("battery-saver"))
    h.daemon.answer(.success(Reply(state: profileState("battery-saver", ApplyStatus(.noDriver, detail: "SAMTelemetry is not present")))))
    check(m.statusLine(h.row(profileID)) == "Saved; applied when the driver starts: SAMTelemetry is not present",
          "no-driver line")
}

/// the Copilot key action row: the gesture vocabulary, "Nothing" until one is stored, a
/// set sent as an action value, the row placed after the Copilot key in the Keyboard pane.
func testCopilotActionRow() {
    let h = Harness(); let m = h.model
    m.connect()
    let states = catalogStates().map { s -> SettingState in
        guard s.descriptor.id == CopilotKey.actionSettingID else { return s }
        var d = s.descriptor; d.unavailableReason = nil
        return SettingState(descriptor: d, value: nil, stored: false, apply: ApplyStatus(.applied, instances: 1))
    }
    h.daemon.answer(.success(Reply(snapshot: Snapshot(file: "ok", settings: states))))
    let row = h.row(CopilotKey.actionSettingID)
    check(row.descriptor.kind.form == .action && row.descriptor.area == .keyboard, "an action row in the Keyboard pane")
    check(m.action(row) == GestureAction("none"), "nothing stored: Nothing")
    let ids = Catalog.all.filter { $0.area == .keyboard }.map { $0.id }
    check(ids.firstIndex(of: CopilotKey.actionSettingID) == ids.firstIndex(of: CopilotKey.settingID).map { $0 + 1 },
          "right after the Copilot key")
    check(row.descriptor.kind.choices == nil, "no list of its own: the picker reads GestureBindings.actionTypes")
    let note = GestureAction("quick-note")
    m.set(CopilotKey.actionSettingID, .action(note))
    check(h.daemon.requests.last == Request(op: .set, id: CopilotKey.actionSettingID, value: .action(note)), "set goes to aced")
    check(m.action(h.row(CopilotKey.actionSettingID)) == note, "shown while in flight")
    check(Catalog.descriptor(CopilotKey.settingID)?.kind.choices?.contains(Choice("action", "Ace action")) == true
          && Catalog.descriptor(CopilotKey.settingID)?.kind.choices?.contains(Choice("fn", "Fn (Globe)")) == true,
          "the Copilot key offers Ace action and Fn")
}

func testRefusal() {
    let h = Harness(); let m = h.connected()
    m.set(profileID, .choice("best-performance"))
    h.daemon.answer(.failure(WireError(.refused, "SAMTelemetry refused best-performance: bad-argument")))
    check(m.choiceID(h.row(profileID)) == "balanced", "a refused value reverts")
    check(m.statusLine(h.row(profileID)).contains("bad-argument") && m.errors[profileID] != nil, "the refusal is shown")
    m.set(profileID, .choice("better-performance"))
    check(m.errors[profileID] == nil, "a new attempt clears the error")
    // An event published while the set is in flight is used if the set fails.
    h.daemon.emit([profileState("balanced", ApplyStatus(.pending, instances: 1, detail: "SAMTelemetry not-ready; retrying"))])
    check(m.choiceID(h.row(profileID)) == "better-performance", "in-flight row is not overwritten by an event")
    h.daemon.answer(.failure(WireError(.storeFailed, "writing: No space left on device")))
    check(m.row(profileID).apply.state == .pending && m.choiceID(h.row(profileID)) == "balanced",
          "after a failure the row shows aced's latest state")
    // Events for settings not in flight apply at once.
    h.daemon.emit([profileState("battery-saver", ApplyStatus(.applied, instances: 1))])
    check(m.choiceID(h.row(profileID)) == "battery-saver", "an event from another client updates the row")
}

extension AppModel { func row(_ id: String) -> SettingState { state(id)! } }

func testGuards() {
    let h = Harness(); let m = h.connected()
    let sent = h.daemon.requests.count
    var errors: [WireError?] = []
    m.set("touch.mode", .choice("off")) { errors.append($0) }
    m.set(profileID, .choice("balanced")) { errors.append($0) }       // unchanged
    m.set(profileID, .choice("turbo")) { errors.append($0) }          // not offered
    m.set("no.such", .bool(true)) { errors.append($0) }
    check(h.daemon.requests.count == sent, "unavailable, unchanged, invalid and unknown sets send nothing")
    check(errors.map { $0?.code } == [.badRequest, nil, .invalidValue, .badRequest], "each guard reports")
    m.set(profileID, .choice("best-performance"))
    m.set(profileID, .choice("battery-saver"))
    check(h.daemon.requests.count == sent + 1, "a second change waits for the first reply")
}

func testReconnect() {
    let h = Harness(); let m = h.connected()
    var late: WireError?? = .none
    m.set(profileID, .choice("best-performance")) { late = .some($0) }
    h.daemon.close()
    check(m.connection == .failed("aced is not reachable") && m.inFlight.isEmpty, "loss shows and clears in-flight")
    check(!m.isEnabled(h.row(profileID)), "nothing is editable while disconnected")
    check(h.timers.count == 1 && h.timers[0].0 == AppModel.reconnectDelay, "a reconnect is scheduled")
    let old = h.daemon
    old.answer(.success(Reply(state: profileState("best-performance", ApplyStatus(.applied)))))
    check(late??.code == .transport, "a reply from the dead connection is dropped")
    old.emit([profileState("battery-saver", ApplyStatus(.applied))])
    check(m.choiceID(h.row(profileID)) != "battery-saver", "events from the dead connection are dropped")
    h.timers.removeFirst().1()
    check(h.daemons.count == 2 && m.connection == .connecting, "reconnects with a new connection")
    h.daemon.answer(.success(Reply(snapshot: Snapshot(file: "ok", settings: catalogStates(profile: .choice("best-performance"))))))
    check(m.connection == .connected && m.choiceID(h.row(profileID)) == "best-performance", "state reloads after reconnect")
    // Denied (not the console user): shown, no reconnect loop.
    let d = Harness()
    d.model.connect()
    d.daemon.answer(.failure(WireError(.denied, "uid 502 is not the console user")))
    check(d.model.connection == .failed("uid 502 is not the console user") && d.timers.isEmpty, "denied is final")
    // A file problem is shown with the snapshot.
    let f = Harness()
    f.model.connect()
    f.daemon.answer(.success(Reply(snapshot: Snapshot(file: "settings file unreadable (no integer Version); moved to x",
                                                      settings: catalogStates()))))
    check(f.model.fileStatus.contains("moved to"), "file status reaches the window")
}

func runAppModelTests() {
    testCopilotActionRow()
    testListing()
    testTouchPane()
    testRawAppsList()
    testPostureRules()
    testPenPane()
    testPressureCurve()
    testPressureCurveEditing()
    testPenReading()
    testButtonsPane()
    testEngineModeDefaultRow()
    testFlexPairingSwitch()
    testScrollDirection()
    testSetRoundTrip()
    testRefusal()
    testGuards()
    testReconnect()
    runActionModelTests()
    runFieldMarkModelTests()
    runRemapModelTests()
    runGestureModelTests()
    runStatusModelTests()
    runQuickPanelTests()
    runHecateModelTests()
    runBatteryModelTests()
    runDisplayTestModelTests()
    runControllerModelTests()
    runRedesignModelTests()
    runTelemetryModelTests()
    runTileCatalogTests()
}
