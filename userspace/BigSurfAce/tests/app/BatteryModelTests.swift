// SPDX-License-Identifier: BSD-3-Clause
// the Battery pane's view model: the mode line from BatteryPolicy, a held
// mode setting's line, a held reading's age, and the charge limit's one row.
import Foundation

/// The catalog with the given settings available and valued, the rest unavailable.
func batteryStates(_ values: [String: SettingValue?], held: [String: String] = [:]) -> [SettingState] {
    catalogStates().map { s in
        var s = s
        guard let v = values[s.descriptor.id] else { return s }
        s.descriptor.unavailableReason = nil
        s.value = v; s.stored = v != nil
        s.apply = held[s.descriptor.id].map { ApplyStatus(.held, instances: 1, detail: $0) } ?? ApplyStatus(.applied, instances: 1)
        return s
    }
}

func batteryReport(state: String, scheduler: String = "enable on, daemon connected, builtin policy performance",
                   age: Double? = nil) -> StatusReport {
    var charge = StatusItem(id: "battery.charge", group: .battery, title: "Charge", unit: "%", number: 64,
                            source: "SAMPowerSource", sampled: 1000)
    charge.age = age
    return StatusReport(collected: 1000, interval: 5, items: [
        charge,
        StatusItem(id: "battery.state", group: .battery, title: "Charging", text: state, source: "SAMPowerSource", sampled: 1000),
        StatusItem(id: "power.scheduler", group: .power, title: "Scheduler", text: scheduler, source: "kern.bigsurf_sched.status",
                   sampled: 1000)])
}

func connectedBattery(_ states: [SettingState], _ report: StatusReport, lowPower: Bool = false) -> (Harness, AppModel) {
    let h = Harness()
    h.lowPower = lowPower
    h.model.connect()
    h.daemon.answer(.success(Reply(snapshot: Snapshot(file: "ok", settings: states))))
    h.model.showStatus("battery", true)
    h.daemon.answer(.success(Reply(status: report)))
    return (h, h.model)
}

func testBatteryModeLine() {
    let engine = "performance.engine-mode", sched = "performance.scheduler-mode"
    // The engine takes modes, nothing on the Battery pane is set.
    var (h, m) = connectedBattery(batteryStates([engine: .choice("default"), BatteryPolicy.batteryModeID: nil]),
                                  batteryReport(state: "charging"))
    check(m.onBattery == false && m.batteryModeLine == "On power adapter: the power engine runs its boot mode, as chosen for the power adapter.",
          "nothing set: the Performance choice, Default named as the boot mode")

    // macOS's Low Power Mode on: saver, whatever the owner chose; the pane has no switch of its own.
    (h, m) = connectedBattery(batteryStates([engine: .choice("balanced")],
                                            held: [engine: "Low Power (saver) while Low Power Mode is on"]),
                              batteryReport(state: "charging"), lowPower: true)
    check(m.systemLowPower && m.batteryModeLine == "On power adapter: the power engine runs Low Power (saver) because Low Power Mode is on.",
          "Low Power Mode names saver and itself")
    check(m.choiceID(h.row(engine)) == "balanced"
          && m.statusLine(h.row(engine)) == "Held by the power mode: Low Power (saver) while Low Power Mode is on",
          "the held engine row keeps the owner's choice and says what holds it")
    check(m.state("battery.low-power") == nil, "no Ace Low Power switch: the system's is the one switch")
    // Switched off in Control Center: the next NSProcessInfoPowerStateDidChange reads it.
    h.lowPower = false
    m.refreshLowPowerMode()
    check(!m.systemLowPower && m.batteryModeLine == "On power adapter: the power engine runs Balanced, as chosen for the power adapter.",
          "Low Power Mode off: the Performance choice")

    // On battery with Mode on battery Balanced; the scheduler daemon takes the mode.
    (h, m) = connectedBattery(batteryStates([sched: .choice("auto"), engine: .choice("default"),
                                             BatteryPolicy.batteryModeID: .choice("balanced")]),
                              batteryReport(state: "on battery"))
    check(m.batteryModeLine == "On battery: bigsurf-schedd runs Balanced because on battery, Mode on battery is Balanced.",
          "on battery: the battery mode, applied to the daemon while it runs")
    (h, m) = connectedBattery(batteryStates([sched: .choice("auto"), BatteryPolicy.batteryModeID: .choice("balanced")]),
                              batteryReport(state: "charging"))
    check(m.batteryModeLine == "On power adapter: bigsurf-schedd runs Automatic, as chosen for the power adapter.",
          "plugged in: the Performance choice again")

    // Neither takes a mode: the scheduler's boot guard says why (wording).
    (h, m) = connectedBattery(batteryStates([:]), batteryReport(state: "on battery", scheduler: "off: its boot guard is not armed (no record; "
                                            + "python3 -I tools/bigsurf.py install sched, then reboot); enable off, daemon none"))
    check(m.batteryModeLine == "On battery. Neither bigsurf-schedd nor the power engine takes a mode now. Scheduler off: its "
          + "boot guard is not armed (no record; python3 -I tools/bigsurf.py install sched, then reboot)",
          "no mode taker: the guard verdict")
    _ = h
}

func testBatteryReadingAge() {
    let (_, m) = connectedBattery(batteryStates([:]), batteryReport(state: "on battery", age: 42))
    let charge = m.statusItem("battery.charge")!
    check(charge.display == "64 %" && m.statusLine(charge) == "Last reading 42 s ago: SAM holds it while the battery read fails",
          "a held reading shows its value and its age")
    let (_, fresh) = connectedBattery(batteryStates([:]), batteryReport(state: "on battery"))
    check(fresh.statusLine(fresh.statusItem("battery.charge")!) == nil, "a current reading has no line")
}

func testChargeLimitRow() {
    let (_, m) = connectedBattery(batteryStates(["performance.charge-limit": .integer(80)]), batteryReport(state: "charging"))
    check(m.settings(in: .battery).map { $0.descriptor.id }.first == "performance.charge-limit"
          && !m.settings(in: .performance).contains { $0.descriptor.id == "performance.charge-limit" },
          "the charge limit is on the Battery pane only")
}

/// the panel refresh rate: one row on the Battery pane, written as the panes write any choice,
/// and a refusal (no 60 Hz mode) shown with aced's words.
func testPanelRefreshRow() {
    let id = PanelRefreshSetting.settingID
    let (h, m) = connectedBattery(batteryStates([id: .choice("120")]), batteryReport(state: "charging"))
    check(m.settings(in: .battery).map { $0.descriptor.id }.contains(id) && m.choiceID(h.row(id)) == "120",
          "the Battery pane lists the rate: 120 Hz")
    check(m.quickControl(id)?.setting == id && m.quickControl(id)?.value == "120 Hz", "and the menu-bar panel's Display module has it (Ace S12)")
    m.set(id, .choice("60"))
    check(h.daemon.requests.last == Request(op: .set, id: id, value: .choice("60")), "60 is sent as display.panel-refresh 60")
    h.daemon.answer(.failure(WireError(.refused, "bigsurf-touch-keyboard refused 60: unavailable: the panel publishes no 60 Hz mode "
                                       + "at its current resolution")))
    check(m.errors[id]?.contains("no 60 Hz mode") == true && m.choiceID(h.row(id)) == "120",
          "a refusal is shown with its reason; the row stays at 120")
    m.set(id, .choice("60"))
    var after = h.row(id); after.value = .choice("60")
    h.daemon.answer(.success(Reply(state: after)))
    check(m.choiceID(h.row(id)) == "60" && m.errors[id] == nil, "aced's answer: 60")
    // the third choice.
    check(m.row(id).descriptor.kind.choices?.map { $0.title } == ["120 Hz", "60 Hz", "ProMotion"], "three choices: a segmented control")
    m.set(id, .choice("promotion"))
    check(h.daemon.requests.last == Request(op: .set, id: id, value: .choice("promotion")), "ProMotion is sent as display.panel-refresh promotion")
    after.value = .choice("promotion")
    h.daemon.answer(.success(Reply(state: after)))
    check(m.choiceID(h.row(id)) == "promotion" && m.quickControl(id)?.value == "ProMotion", "aced's answer: ProMotion, in the panel too")
}

func runBatteryModelTests() {
    testPanelRefreshRow()
    testBatteryModeLine()
    testBatteryReadingAge()
    testChargeLimitRow()
}
