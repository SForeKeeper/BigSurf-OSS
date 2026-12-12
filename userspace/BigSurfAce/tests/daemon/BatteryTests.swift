// SPDX-License-Identifier: BSD-3-Clause
// the Battery pane: the real StatusCollector's battery readings (time
// remaining, power, health, a held reading) and the real Engine's Low Power and
// Mode on battery holds on the engine and scheduler mode settings, against
// SAMPowerSource, BigSurfPower engine and bigsurf-schedd doubles.
import Foundation

extension Outcome: Equatable where T: Equatable {
    static func == (a: Outcome<T>, b: Outcome<T>) -> Bool {
        switch (a, b) {
        case (.ok(let x), .ok(let y)): return x == y
        case (.no(let x), .no(let y)): return x == y
        default: return false
        }
    }
}

final class FakePowerSignal: PowerSourceSignal {
    var fire: (() -> Void)?
    var queue: DispatchQueue?
    func watch(queue: DispatchQueue, _ changed: @escaping () -> Void) { self.queue = queue; fire = changed }
    /// powerd's kIOPSNotifyPowerSource, delivered on the engine queue.
    func post() { queue!.sync { fire!() } }
}

/// macOS's Low Power Mode: `enabled` is what NSProcessInfo would read; `post` is
/// NSProcessInfoPowerStateDidChange, delivered on the engine queue.
final class FakeLowPowerSignal: LowPowerModeSignal {
    var enabled = false
    var fire: (() -> Void)?
    var queue: DispatchQueue?
    func watch(queue: DispatchQueue, _ changed: @escaping () -> Void) { self.queue = queue; fire = changed }
    func set(_ on: Bool) { enabled = on; queue!.sync { fire!() } }
}

func testBatteryEstimate() {
    check(Value.minutes(remaining: 2500, full: 5000, charging: false, rate: 1250) == .ok(120), "discharging: remaining / rate")
    check(Value.minutes(remaining: 4000, full: 5000, charging: true, rate: 2000) == .ok(30), "charging: (full - remaining) / rate")
    check(Value.minutes(remaining: 5000, full: 4900, charging: true, rate: 2000) == .ok(0), "remaining above full: nothing to fill")
    if case .no(let why) = Value.minutes(remaining: 2500, full: 5000, charging: false, rate: nil) {
        check(why.contains("no current"), "no rate: no estimate")
    } else { check(false, "no rate") }
    if case .no = Value.minutes(remaining: 2500, full: 5000, charging: false, rate: 0) {} else { check(false, "zero rate: no estimate") }
    if case .no = Value.minutes(remaining: 2500, full: 5000, charging: false, rate: -300) {} else { check(false, "negative rate: no estimate") }
    if case .no(let why) = Value.minutes(remaining: 5000, full: 5000, charging: false, rate: 1) {
        check(why.contains("too small"), "5000 h is not an estimate")
    } else { check(false, "implausibly long") }
    check(Value.duration(45) == "45 min" && Value.duration(125) == "2 h 5 min", "durations")

    var w = RateWindow()
    w.add(at: 0, mA: -1000, charging: false)
    w.add(at: 30, mA: -2000, charging: false)
    check(w.mean == 1500 && w.span(now: 30) == 30, "the mean of the window, in the direction of the flow")
    w.add(at: 60, mA: 0, charging: false)
    w.add(at: 65, mA: 500, charging: false)
    w.add(at: 70, mA: -40_000, charging: false)
    check(w.samples.count == 2 && w.mean == 1500, "zero, the wrong sign and 40 A are not samples")
    w.add(at: 140, mA: -3000, charging: false)
    check(w.samples.map { $0.mA } == [2000, 3000], "samples older than the window drop out")
    w.add(at: 150, mA: 2500, charging: true)
    check(w.samples.map { $0.mA } == [2500], "charging after discharging starts a new window")
    w.add(at: 100, mA: 1000, charging: true)
    check(w.samples.map { $0.mA } == [1000], "a clock step back drops the later samples")

    func text(_ r: Reading) -> String? { if case .text(let t) = r { return t }; return nil }
    func why(_ r: Reading) -> String? { if case .unavailable(let t) = r { return t }; return nil }
    check(text(Value.power(amperage: NSNumber(value: -1100), voltage: NSNumber(value: 7600))) == "8.4 W from the battery",
          "discharging power")
    check(text(Value.power(amperage: NSNumber(value: UInt32(4_294_966_196)), voltage: NSNumber(value: 7600)))
          == "8.4 W from the battery", "a 32-bit Amperage read unsigned is its two's complement")
    check(text(Value.power(amperage: NSNumber(value: 2000), voltage: NSNumber(value: 8000))) == "16.0 W into the battery",
          "charging power")
    check(text(Value.power(amperage: NSNumber(value: 0), voltage: NSNumber(value: 8000))) == "none: no current flows", "no current")
    check(why(Value.power(amperage: NSNumber(value: -1100), voltage: NSNumber(value: 0))) == "Voltage unknown", "no voltage")
    check(why(Value.power(amperage: NSNumber(value: -30000), voltage: NSNumber(value: 8000)))?.hasPrefix("implausible") == true,
          "240 W is implausible")
    check(why(Value.power(amperage: true, voltage: NSNumber(value: 8000))) == "malformed Amperage or Voltage", "a Bool is not a number")

    func number(_ r: Reading) -> Double? { if case .number(let n) = r { return n }; return nil }
    check(number(Value.health(full: NSNumber(value: 47700), design: NSNumber(value: 53000))) == 90, "health")
    check(why(Value.health(full: NSNumber(value: 47700), design: nil))?.hasPrefix("DesignCapacity unknown") == true,
          "missing design capacity: no health")
    check(why(Value.health(full: NSNumber(value: 47700), design: NSNumber(value: 0)))?.hasPrefix("DesignCapacity unknown") == true,
          "design capacity 0: no health")
    check(why(Value.health(full: nil, design: NSNumber(value: 53000))) == "FullCapacity unknown", "missing full capacity")
}

func testBatteryReadings() {
    let r = makeStatusRig(system: StatusFixture.system())
    let sam = publishSurface(r)
    let ps = StatusFixture.powerSource(id: 0x101)
    ps.publish("Voltage", NSNumber(value: 7600))
    ps.publish("Amperage", NSNumber(value: 0))
    ps.publish("FullyCharged", true)
    r.bus.terminate("SAMPowerSource", 0x101); r.bus.publish("SAMPowerSource", ps); r.flush()
    check(r.item("battery.time").text == "none: charged" && r.item("battery.power").text == "none: no current flows",
          "on the adapter, charged: no time, no power")

    // Unplugged: powerd has no estimate yet, so aced's from the window.
    ps.publish("ExternalConnected", false); ps.publish("FullyCharged", false)
    ps.publish("Amperage", NSNumber(value: -1010))
    r.system.sources = [["Type": "InternalBattery", "Name": "InternalBattery-0", "Time to Empty": NSNumber(value: -1)]]
    check(r.item("battery.time").text == "4 h 0 min until empty (aced's estimate over 0 s)", "4040 mAh at 1010 mA")
    r.system.clock += 30
    ps.publish("Amperage", NSNumber(value: -2020))
    check(r.item("battery.time").text == "2 h 40 min until empty (aced's estimate over 30 s)", "4040 mAh at the mean 1515 mA")
    check(r.item("battery.power").text == "15.4 W from the battery", "2020 mA at 7.6 V")
    // powerd's estimate, when it has one, is the one pmset shows.
    r.system.sources = [["Type": "InternalBattery", "Time to Empty": NSNumber(value: 95)]]
    check(r.item("battery.time").text == "1 h 35 min until empty (macOS's estimate)", "IOPS Time to Empty")
    // Charging: Time to Full Charge.
    ps.publish("ExternalConnected", true); ps.publish("IsCharging", true); ps.publish("Amperage", NSNumber(value: 1920))
    r.system.sources = [["Type": "InternalBattery", "Time to Full Charge": NSNumber(value: 30)]]
    check(r.item("battery.time").text == "30 min until full (macOS's estimate)", "IOPS Time to Full Charge")
    r.system.sources = [["Type": "InternalBattery", "Time to Full Charge": NSNumber(value: 100_000)]]
    check(r.item("battery.time").text == "30 min until full (aced's estimate over 0 s)",
          "an implausible IOPS estimate falls back to aced's: 960 mAh at 1920 mA")

    // A held reading: SAMTelemetry says the values are 42 s old.
    sam.publish("BatteryStale", true)
    sam.publish("BatteryStaleSinceNs", NSNumber(value: r.system.uptime - 42_000_000_000))
    let held = r.collector.report()
    check(held.item("battery.charge")?.number == 81 && held.item("battery.charge")?.age == 42
          && held.item("battery.health")?.age == 42, "held values are shown with their age")
    check(held.item("battery.time")?.unavailable?.hasPrefix("last reading 42 s ago") == true
          && held.item("battery.power")?.unavailable?.hasPrefix("last reading 42 s ago") == true,
          "no time or power from a held rate")
    sam.publish("BatteryStale", false)
    check(r.item("battery.charge").age == nil && r.item("battery.time").available, "a fresh reading has no age")
    ps.publish("SampleValid", false)
    check(r.item("battery.time").unavailable == "SAM battery data unavailable (SampleValid false)", "invalid sample")
}

/// kern.bigsurf_power.energy as BigSurfPower.cpp energySysctl formats it; the counter values are made up.
func energyText(pkg: String = "counting", pkgMw: Int = 4321, psys: String = "counting", psysMw: Int = 9876,
                age: Int = 400, unitOK: Int = 1) -> String {
    "unit_ok=\(unitOK) unit_raw=a0e03 esu=14 generation=1 interval_ms=1000 age_ms=\(age) "
        + "pkg=\(pkg) pkg_raw=70795 pkg_mw=\(pkgMw) psys=\(psys) psys_raw=161808 psys_mw=\(psysMw)"
}

/// Package, system and charger power: Value.draw on the kext's text, and the real
/// StatusCollector's three items against the sysctl and SAMPowerSource doubles.
func testPowerDraw() {
    func why(_ o: Outcome<Double>) -> String { if case .no(let t) = o { return t }; return "" }
    var d = Value.draw(energyText())
    check(d.package == .ok(4.321) && d.system == .ok(9.876), "both counters count: milliwatts to watts")
    // The platform counter is not fed on the board: it reads 0, or holds one value.
    d = Value.draw(energyText(psys: "zero", psysMw: 0))
    check(d.package == .ok(4.321) && why(d.system).contains("reads 0"), "a platform counter at 0 is no system power")
    d = Value.draw(energyText(psys: "stalled", psysMw: 0))
    check(d.package == .ok(4.321) && why(d.system).contains("does not advance"), "a stalled platform counter is not 0 W")
    d = Value.draw(energyText(psys: "fault", psysMw: 0))
    check(d.package == .ok(4.321) && why(d.system).contains("MSR 0x64D") && why(d.system).contains("faults"),
          "an MSR that is not implemented")
    d = Value.draw(energyText(pkg: "fault", pkgMw: 0, psys: "fault", psysMw: 0, unitOK: 0))
    check(why(d.package).contains("0x606") && why(d.system).contains("0x606"), "no energy unit: neither domain")
    d = Value.draw(energyText(pkg: "priming", pkgMw: 0, psys: "priming", psysMw: 0))
    check(why(d.package).hasPrefix("measuring") && why(d.system).hasPrefix("measuring"), "the first tick after a wake has no rate")
    // The engine went static: the kext keeps its last sample and its age grows.
    d = Value.draw(energyText(age: 61_000))
    check(why(d.package).contains("61 s old") && why(d.system).contains("61 s old"), "a held sample is not shown as the draw")
    check(Value.draw(energyText(age: 5000)).system == .ok(9.876), "a sample up to 5 s old is current")
    d = Value.draw("garbage")
    check(why(d.package) == "malformed kern.bigsurf_power.energy" && why(d.system) == why(d.package), "malformed text")
    d = Value.draw(energyText().replacingOccurrences(of: "psys_mw=9876", with: "psys_mw=x"))
    check(d.package == .ok(4.321) && why(d.system) == "malformed psys_mw", "a malformed rate fails only its own domain")

    let r = makeStatusRig(system: StatusFixture.system())
    publishSurface(r)
    let ps = StatusFixture.powerSource(id: 0x101)
    ps.publish("Voltage", NSNumber(value: 7600)); ps.publish("Amperage", NSNumber(value: 1920)); ps.publish("IsCharging", true)
    r.bus.terminate("SAMPowerSource", 0x101); r.bus.publish("SAMPowerSource", ps); r.flush()
    // A BigSurfPower without the readout: nothing is shown as 0 W.
    check(r.item("battery.package-power").unavailable?.contains("is absent") == true
          && r.item("battery.system-power").unavailable?.contains("is absent") == true
          && r.item("battery.charger-power").unavailable?.hasPrefix("no system power") == true, "no energy sysctl")
    r.system.set(Value.drawOID, .text(energyText()))
    check(r.item("battery.package-power").number == 4.3 && r.item("battery.package-power").unit == "W"
          && r.item("battery.system-power").number == 9.9, "package and system power, one decimal")
    check(r.item("battery.charger-power").number == 24.5, "charging: 9.876 W system + 1920 mA at 7.6 V into the battery")
    ps.publish("Amperage", NSNumber(value: 0)); ps.publish("IsCharging", false); ps.publish("FullyCharged", true)
    check(r.item("battery.charger-power").number == 9.9, "charged: the charger feeds the system only")
    ps.publish("Amperage", NSNumber(value: -500)); ps.publish("FullyCharged", false)
    check(r.item("battery.charger-power").number == 6.1, "the battery helps with 3.8 W: the charger supplies the rest")
    ps.publish("Amperage", NSNumber(value: -2000))
    check(r.item("battery.charger-power").unavailable?.hasPrefix("implausible") == true,
          "15.2 W from the battery into a 9.9 W system on the adapter")
    // System power unavailable: the charger input is too, the package power is not.
    ps.publish("Amperage", NSNumber(value: 1920)); ps.publish("IsCharging", true)
    r.system.set(Value.drawOID, .text(energyText(psys: "stalled", psysMw: 0)))
    check(r.item("battery.system-power").unavailable?.contains("does not advance") == true
          && r.item("battery.charger-power").unavailable?.hasPrefix("no system power") == true
          && r.item("battery.package-power").number == 4.3, "a stalled platform counter")
    r.system.set(Value.drawOID, .failed(35))
    check(r.item("battery.package-power").unavailable == "sysctl failed: errno 35", "the kext's EAGAIN")
    // On battery there is no charger input; the system power still shows.
    r.system.set(Value.drawOID, .text(energyText()))
    ps.publish("ExternalConnected", false); ps.publish("IsCharging", false); ps.publish("Amperage", NSNumber(value: -1300))
    check(r.item("battery.charger-power").text == "none: on battery" && r.item("battery.system-power").number == 9.9, "on battery")
}

struct BatteryRig {
    let engine: Engine, bus: FakeBus, signal: FakePowerSignal, path: String
    let source: FakeService
    let lowPowerMode: FakeLowPowerSignal
    func flush() { engine.queue.sync {} }
    func state(_ id: String) -> SettingState { engine.snapshot().settings.first { $0.descriptor.id == id }! }
    @discardableResult func set(_ id: String, _ value: SettingValue) -> Result<SettingState, WireError> {
        engine.set(id, value, revalidate: { nil })
    }
    /// The adapter is pulled or plugged: the driver republishes its properties and powerd posts.
    func plug(_ external: Bool, valid: Bool = true) {
        source.publish("ExternalConnected", external); source.publish("SampleValid", valid); signal.post()
    }
}

func makeBatteryRig(_ root: String, bootHold: String? = nil, lowPowerMode: Bool = false, file: Data? = nil) -> BatteryRig {
    rigCount += 1
    let dir = root + "/battery\(rigCount)"
    try! FileManager.default.createDirectory(atPath: dir, withIntermediateDirectories: true)
    let bus = FakeBus(), signal = FakePowerSignal(), low = FakeLowPowerSignal()
    low.enabled = lowPowerMode
    if let file { try! file.write(to: URL(fileURLWithPath: dir + "/org.bigsurf.ace.plist")) }
    let source = StatusFixture.powerSource(id: 0x101)
    bus.publish(PowerSource.className, source)
    let engine = Engine(storePath: dir + "/org.bigsurf.ace.plist", bus: bus, scheduler: FakeScheduler(),
                        handlers: [Handlers.engineMode(bootHold: { bootHold }), Handlers.schedulerMode,
                                   PowerSource.batteryMode],
                        powerSignal: signal, lowPowerSignal: low)
    engine.start()
    let r = BatteryRig(engine: engine, bus: bus, signal: signal, path: dir + "/org.bigsurf.ace.plist", source: source,
                       lowPowerMode: low)
    r.flush()
    return r
}

/// macOS's Low Power Mode holds the saver mode (Ace follows the system's switch; it has none of its own).
func testLowPowerHold(_ root: String) {
    check(Catalog.descriptor("battery.low-power") == nil && !Handlers.installed.contains { $0.settingID == "battery.low-power" },
          "Ace has no Low Power switch of its own")
    let r = makeBatteryRig(root)
    let engine = fakeEngine()
    r.bus.publish(PerformanceModes.engineClass, engine); r.flush()
    check(engine.writeCount == 0 && r.state(BatteryPolicy.batteryModeID).value == .choice(BatteryPolicy.same),
          "Low Power Mode off, nothing stored: nothing written")

    // Nothing chosen in Performance: Low Power Mode holds saver, and off gives the engine its boot mode back.
    r.lowPowerMode.set(true)
    check(engine.writes.last as? [String: String] == [PerformanceModes.engineModeKey: "saver"]
          && r.state(engineModeID).apply == ApplyStatus(.held, instances: 1, detail: "Low Power (saver) while Low Power Mode is on")
          && r.state(engineModeID).value == .choice("default") && !r.state(engineModeID).stored,
          "Low Power Mode: the engine runs saver; Default is still the owner's choice")
    let n0 = engine.writeCount
    r.lowPowerMode.set(true)
    check(engine.writeCount == n0, "a repeated notification with the same state writes nothing")
    r.lowPowerMode.set(false)
    check(engine.writes.last as? [String: String] == [PerformanceModes.engineModeKey: "performance"]
          && r.state(engineModeID).apply.state == .engineDefault, "off with nothing stored: the boot's performance")

    // An owner-chosen mode survives Low Power Mode, and a choice made while it is on waits for it to end.
    r.set(engineModeID, .choice("balanced"))
    r.lowPowerMode.set(true)
    check(engine.writes.last as? [String: String] == [PerformanceModes.engineModeKey: "saver"]
          && storedChoice(r.path, engineModeID) == .choice("balanced") && r.state(engineModeID).value == .choice("balanced"),
          "Low Power Mode holds saver; the stored balanced is kept")
    let before = engine.writeCount
    guard case .success(let s) = r.set(engineModeID, .choice("performance")) else { check(false, "set while held"); return }
    check(engine.writeCount == before + 1 && engine.writes.last as? [String: String] == [PerformanceModes.engineModeKey: "saver"]
          && storedChoice(r.path, engineModeID) == .choice("performance") && s.apply.state == .held,
          "a choice made under Low Power Mode is stored, the engine stays at saver")
    // The engine restarts under Low Power Mode (kext reload): it gets saver, not the stored mode.
    r.bus.terminate(PerformanceModes.engineClass, 1)
    let reloaded = fakeEngine()
    r.bus.publish(PerformanceModes.engineClass, reloaded); r.flush()
    check(reloaded.writes.last as? [String: String] == [PerformanceModes.engineModeKey: "saver"], "a new engine instance gets the hold")
    r.lowPowerMode.set(false)
    check(reloaded.writes.last as? [String: String] == [PerformanceModes.engineModeKey: "performance"]
          && r.state(engineModeID).apply == ApplyStatus(.applied, instances: 1), "off: the owner's last choice returns")
    // Low Power Mode on battery: unplugging changes nothing more, Mode on battery included.
    r.set(BatteryPolicy.batteryModeID, .choice("balanced"))
    r.lowPowerMode.set(true)
    let n = reloaded.writeCount
    r.plug(false)
    check(reloaded.writeCount == n, "Low Power Mode already holds saver on battery; it wins over Mode on battery")
    r.lowPowerMode.set(false)
    check(reloaded.writes.last as? [String: String] == [PerformanceModes.engineModeKey: "balanced"],
          "Low Power Mode off on battery: Mode on battery applies")

    // Low Power Mode already on when aced starts: the hold applies from the first instance.
    let early = makeBatteryRig(root, lowPowerMode: true)
    let first = fakeEngine()
    early.bus.publish(PerformanceModes.engineClass, first); early.flush()
    check(first.writes.last as? [String: String] == [PerformanceModes.engineModeKey: "saver"], "on at start: saver")

    // The daemon takes over: Low Power Mode holds the scheduler's owner mode; off gives it back to auto.
    let s2 = makeBatteryRig(root)
    let sched = fakeScheduler(pid: 77)
    s2.bus.publish(PerformanceModes.schedulerClass, sched); s2.flush()
    s2.lowPowerMode.set(true)
    check(sched.writes.last as? [String: String] == [PerformanceModes.schedulerModeKey: "saver"]
          && s2.state(schedulerModeID).value == .choice("auto") && s2.state(schedulerModeID).apply.state == .held,
          "the scheduler daemon runs saver; its choice shows Automatic")
    s2.lowPowerMode.set(false)
    check(sched.writes.last as? [String: String] == [PerformanceModes.schedulerModeKey: "auto"]
          && s2.state(schedulerModeID).apply.state == .notStored, "off: the daemon chooses again")

    // A measurement boot's bsp-mode= keeps the engine: Low Power Mode does not touch it.
    let held = makeBatteryRig(root, bootHold: "bsp-mode=performance")
    let fixed = fakeEngine()
    held.bus.publish(PerformanceModes.engineClass, fixed); held.flush()
    held.lowPowerMode.set(true)
    check(fixed.writeCount == 0 && held.state(engineModeID).apply.state == .bootArgument, "a boot argument wins over Low Power Mode")

    // A settings file from the build with Ace's own switch: the value is dropped, nothing is held.
    let old = try! PropertyListSerialization.data(fromPropertyList: ["Version": 1, "Settings": [
        "battery.low-power": ["type": "bool", "value": true]]], format: .binary, options: 0)
    let migrated = makeBatteryRig(root, file: old)
    let e3 = fakeEngine()
    migrated.bus.publish(PerformanceModes.engineClass, e3); migrated.flush()
    check(e3.writeCount == 0 && migrated.engine.snapshot().file.contains("battery.low-power (unknown setting)"),
          "a stored battery.low-power is dropped at load and holds nothing")
}

func testModeOnBattery(_ root: String) {
    let mode = BatteryPolicy.batteryModeID
    let r = makeBatteryRig(root)
    let engine = fakeEngine()
    r.bus.publish(PerformanceModes.engineClass, engine); r.flush()
    if case .failure(let e) = r.set(mode, .choice("performance")) {
        check(e.code == .invalidValue, "only same, balanced and Low Power are offered")
    } else { check(false, "performance refused") }
    r.set(mode, .choice("balanced"))
    check(engine.writeCount == 0, "on the adapter: Mode on battery writes nothing")
    r.plug(false)
    check(engine.writes.last as? [String: String] == [PerformanceModes.engineModeKey: "balanced"]
          && r.state(engineModeID).apply.detail == "Balanced while on battery, Mode on battery is Balanced",
          "unplugged: balanced, with the reason")
    // A transport loss publishes ExternalConnected false with SampleValid false: not a change.
    r.plug(true, valid: false)
    check(engine.writes.last as? [String: String] == [PerformanceModes.engineModeKey: "balanced"], "an invalid sample keeps the source")
    r.plug(true)
    check(engine.writes.last as? [String: String] == [PerformanceModes.engineModeKey: "performance"]
          && r.state(engineModeID).apply.state == .engineDefault, "plugged in: the boot's mode returns")
    let n = engine.writeCount
    r.plug(true)
    check(engine.writeCount == n, "a repeated notification writes nothing")
    r.set(mode, .choice(BatteryPolicy.same))
    r.plug(false)
    check(engine.writeCount == n, "As on power adapter: unplugging changes nothing")
    // The setting needs the power source.
    r.bus.terminate(PowerSource.className, 0x101); r.flush()
    check(r.state(mode).descriptor.unavailableReason?.contains("SAMPowerSource") == true
          , "Mode on battery needs SAMPowerSource")
}

/// The charge limit has one setting, on the Battery pane, with one handler.
func testChargeLimitOnce() {
    let limits = Catalog.all.filter { $0.id.contains("charge-limit") }
    check(limits.map { $0.id } == ["performance.charge-limit"] && limits[0].area == .battery,
          "one charge limit setting, on the Battery pane (its id keeps a stored limit)")
    check(Handlers.installed.filter { $0.settingID == "performance.charge-limit" }.count == 1, "one handler writes it")
    check(Catalog.all.filter { $0.area == .battery }.map { $0.id }
          == ["performance.charge-limit", BatteryPolicy.batteryModeID, PanelRefreshSetting.settingID], "the Battery pane's settings")
}

func runBatteryTests(_ root: String) {
    testBatteryEstimate()
    testBatteryReadings()
    testPowerDraw()
    testLowPowerHold(root)
    testModeOnBattery(root)
    testChargeLimitOnce()
}
