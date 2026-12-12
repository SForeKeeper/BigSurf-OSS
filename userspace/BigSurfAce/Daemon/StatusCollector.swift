// SPDX-License-Identifier: BSD-3-Clause
// Hardware telemetry and status collectors. aced watches the driver
// classes below (IOKit matched and terminated notifications, no polling) and
// reads their registry properties, the sysctls below, two NVRAM variables and
// one record file only when a client asks (`status`) or, while at least one
// client watches, at `min(intervals)` across active watchers (pushing to each
// watcher when its own interval is due, and running zero timers when no watcher
// remains). Each item is read on its own: a driver that is missing, has gone,
// or publishes a malformed value makes only its own items unavailable, with the
// reason. Runs on the engine queue (the IOKit notification port is dispatched
// there), so a read never races an arrival.
//
// Sources:
//  - SAMPowerSource (IOPMPowerSource under SAMTelemetry, registered at
//    drivers/SAMClients/SAMTelemetry.cpp): SampleValid, ExternalConnected,
//    IsCharging, FullyCharged, CurrentCapacity and MaxCapacity (mAh),
//    Amperage (mA, negative discharging), Voltage (mV), CycleCount
//    (SAMPowerSource.cpp, PowerCore.hpp power()).
//  - SAMTelemetry BatteryStale and BatteryStaleSinceNs (SAMTelemetry.cpp):
//    the battery values are a failed field's last good reading, taken at that uptime.
//  - IOPSCopyPowerSourcesInfo InternalBattery: Time to Empty and Time to Full
//    Charge, powerd's estimate that `pmset -g batt` prints.
//  - SAMTelemetry Telemetry dictionary, replaced once per 30 s poll or SAM
//    event and removed while the transport is down (SAMTelemetry.cpp):
//    DesignCapacity, FullCapacity, CapacityUnit, StateBits (bit 3 is ACPI
//    charge limiting, PowerCore.hpp), Temperatures, PostureState, FanRPM.
//  - SurfaceSerialHubDriver TypeCoverConnected (SurfaceSerialHubDriver.cpp),
//    SurfaceHIDNub HIDIdentityKeyboardProduct and HIDIdentityParked
//    (SurfaceHIDDriver.cpp), SurfaceHIDDevice KeyboardFnLock,
//    KeyboardFnLockDeclared, TypeCoverParked (SurfaceHIDDevice.cpp), and
//    FlexKeyboardHIDEventDriver (FlexKeyboardHIDEventDriver.cpp) for Flex BLE.
//  - BigSurfIntelFramebuffer and BigSurfHeadFramebuffer BigSurfPanelTiming
//    (PanelFacts.hpp), BigSurfFramebufferModes/CurrentMode, BigSurfHeadFormat,
//    BigSurfKmsHead, BigSurfHeadSlot, BigSurfHeadDepth; BigSurfXe
//    BigSurfXeDisplay (bsxe_display_xnu.cpp) and debug.bigsurfxe_display_flip_heads
//    (FlipHeads, 64 B binary).
//  - IODisplayWrangler IOPowerManagement.CurrentPowerState: checked before any
//    debug.bigsurfxe_gpu_power or debug.bigsurfxe_display_flip_heads read. When
//    CurrentPowerState < 3 (or IODisplayWrangler is absent), neither sysctl is
//    called so 00:02.0 BAR0 MMIO never wakes SAF_PLL or VNN_SOC in dark standby.
//  - BigSurfAccel PerformanceStatistics dictionary (Statistics.cpp):
//    "Device Utilization %" plus optional per-engine utilization keys when present;
//    debug.bigsurfxe_gpu_power (BigSurfXe::gpuPowerText, StageXnu.cpp stagePowerText)
//    for GT0 (3D/Render) and GT1 (Media) act MHz and 32-bit 1.28 us RC6/MC6 residency.
//  - kern.bigsurf_power.status, kern.bigsurf_power.energy,
//    kern.bigsurf_power.standby_control and kern.bigsurf_power.standby_report,
//    and IORegistry root BigSurfPowerPackage, BigSurfPowerCPU0..7,
//    BigSurfPowerSample0..7 and BigSurfPowerThermal0..7 (BigSurfPower.cpp),
//    with XNU host_processor_info(PROCESSOR_CPU_LOAD_INFO) tick deltas as the
//    everyday per-core and P/E cluster load fallback when -bsp-telemetry is off.
//  - kern.bigsurf_sched.status and kern.bigsurf_sched.energy (BigSurfSched.cpp,
//    MSR 0x606 unit and 32-bit wrapping RAPL counters 0x611/0x639/0x641/0x64d).
//  - kern.bigsurf_watchdog.status and .disk (BigSurfWatchdog.cpp).
//  - BigSurfWiFi (ItlMld.cpp: IOLinkStatus, LinkMode, LinkWidthMHz, TxRateKbps,
//    RxRateKbps, FirmwarePowerSave, TemperatureCelsius), MldTransport (MldTransport.cpp),
//    and BigSurfBluetooth (Controller.cpp: LastStage, FirmwarePowerState).
//  - NVRAM opencore-version (ExposeSensitiveData 6, tools/build-efi.py) and
//    boot-args; the ESP record file below. aced never mounts or reads the ESP.
import Foundation

public final class StatusCollector {
    public static let interval = StatusWatch.defaultInterval
    /// `tools/surface.py` attempts to refresh this record after a successful
    /// read-write session on the default ESP, before unmounting it.
    public static let recordPath = "/Library/Application Support/BigSurf/esp-record.json"
    static let recordLimit = 64 * 1024

    static let samClass = "SAMTelemetry", powerClass = "SAMPowerSource", hubClass = "SurfaceSerialHubDriver"
    static let nubClass = "SurfaceHIDNub", hidClass = "SurfaceHIDDevice", flexClass = "FlexKeyboardHIDEventDriver"
    static let panelClass = "BigSurfIntelFramebuffer", headClass = "BigSurfHeadFramebuffer"
    static let accelClass = "BigSurfAccel", xeClass = "BigSurfXe", wranglerClass = "IODisplayWrangler"
    static let wifiClass = "BigSurfWiFi", mldTransportClass = "MldTransport", btClass = "BigSurfBluetooth"
    public static let classes = [
        samClass, powerClass, hubClass, nubClass, hidClass, flexClass,
        panelClass, headClass, accelClass, xeClass, wranglerClass,
        wifiClass, mldTransportClass, btClass,
    ]
    static let openCoreGUID = "4D1FDA02-38C7-4A6A-9CC6-4BCCA8B30102"
    static let thermalTripC = 95.0

    struct Watcher {
        var interval: Double
        var elapsed: Double
        let handler: (StatusReport) -> Void
    }

    public let queue: DispatchQueue
    private let bus: DriverBus
    private let system: SystemReader
    private let scheduler: Scheduler
    private let recordPath: String
    private let log: (String) -> Void

    private var instances: [String: [UInt64: DriverService]] = [:]
    private var unwatched: Set<String> = []
    private var watchers: [UInt64: Watcher] = [:]
    private var nextToken: UInt64 = 1
    private var timerGeneration = 0
    private var activeTimerDelay: Double?
    private var pushQueued = false
    private var started = false
    private var rates = RateWindow()
    private var energyDelta = EnergyDeltaTracker()
    private var gtResidencyDelta = GtResidencyTracker()
    private var flipRateDelta = FlipRateTracker()
    private var cpuTickDelta = CpuTickDeltaTracker()

    public init(bus: DriverBus, system: SystemReader, queue: DispatchQueue, scheduler: Scheduler? = nil,
                recordPath: String = StatusCollector.recordPath, log: @escaping (String) -> Void = { _ in }) {
        self.bus = bus; self.system = system; self.queue = queue
        self.scheduler = scheduler ?? QueueScheduler(queue: queue)
        self.recordPath = recordPath; self.log = log
    }

    // MARK: public API (any queue but `queue`)

    public func start() {
        queue.sync {
            precondition(!started); started = true
            _ = cpuTickDelta.step(ticks: system.cpuCoreTicks(), uptimeNs: system.uptimeNs())
            for c in Self.classes {
                let ok = bus.watch(className: c, queue: queue, arrived: { [weak self] in self?.arrived(c, $0) },
                                   departed: { [weak self] in self?.departed(c, $0) })
                if !ok { unwatched.insert(c); log("status: cannot watch " + c) }
            }
        }
    }

    public func report() -> StatusReport { queue.sync { collect() } }

    /// Registers a watcher with an optional cadence in seconds (clamped to `0.5...30.0` s,
    /// defaulting to `5.0` s) and returns its token and a fresh report. Multiple watchers
    /// share one timer running at `min(intervals)` and receive pushes when due and on
    /// driver arrival or departure.
    public func watch(interval: Double? = nil, _ handler: @escaping (StatusReport) -> Void) -> (UInt64, StatusReport) {
        queue.sync {
            let clamped = StatusWatch.clamp(interval)
            let token = nextToken; nextToken += 1
            watchers[token] = Watcher(interval: clamped, elapsed: 0, handler: handler)
            let target = effectiveInterval
            if activeTimerDelay == nil || target < activeTimerDelay! {
                timerGeneration += 1
                schedule(timerGeneration, delay: target)
            }
            return (token, collect())
        }
    }

    /// Updates an existing watcher's cadence and returns a fresh report.
    public func setInterval(_ token: UInt64, interval: Double?) -> StatusReport {
        queue.sync {
            let clamped = StatusWatch.clamp(interval)
            if watchers[token] != nil, watchers[token]!.interval != clamped {
                watchers[token]!.interval = clamped
                watchers[token]!.elapsed = 0
                let target = effectiveInterval
                if activeTimerDelay != target {
                    timerGeneration += 1
                    schedule(timerGeneration, delay: target)
                }
            }
            return collect()
        }
    }

    public func unwatch(_ token: UInt64) {
        queue.async {
            guard self.watchers.removeValue(forKey: token) != nil else { return }
            if self.watchers.isEmpty {
                self.timerGeneration += 1   // invalidates any pending tick; zero timers run without watchers
                self.activeTimerDelay = nil
                return
            }
            let target = self.effectiveInterval
            if self.activeTimerDelay != target {
                self.timerGeneration += 1
                self.schedule(self.timerGeneration, delay: target)
            }
        }
    }

    public var watcherCount: Int { queue.sync { watchers.count } }

    // MARK: queue

    private var effectiveInterval: Double {
        watchers.values.map(\.interval).min() ?? Self.interval
    }

    private func schedule(_ generation: Int, delay: Double) {
        activeTimerDelay = delay
        scheduler.after(seconds: delay) { [weak self] in
            guard let self, self.timerGeneration == generation, !self.watchers.isEmpty else { return }
            var due: [UInt64] = []
            for id in self.watchers.keys {
                self.watchers[id]!.elapsed += delay
                if self.watchers[id]!.elapsed + 1e-9 >= self.watchers[id]!.interval {
                    self.watchers[id]!.elapsed = 0
                    due.append(id)
                }
            }
            if !due.isEmpty {
                let r = self.collect()
                for id in due { self.watchers[id]?.handler(r) }
            }
            self.schedule(generation, delay: self.effectiveInterval)
        }
    }

    private func pushAll() {
        let r = collect()
        for id in watchers.keys { watchers[id]!.elapsed = 0 }
        for w in watchers.values { w.handler(r) }
    }

    /// A driver came or went: one push for a burst of notifications.
    private func changed() {
        guard !watchers.isEmpty, !pushQueued else { return }
        pushQueued = true
        queue.async { self.pushQueued = false; if !self.watchers.isEmpty { self.pushAll() } }
    }

    private func arrived(_ c: String, _ s: DriverService) {
        guard instances[c]?[s.registryID] == nil else { return }
        instances[c, default: [:]][s.registryID] = s
        changed()
    }

    private func departed(_ c: String, _ id: UInt64) {
        guard instances[c]?.removeValue(forKey: id) != nil else { return }
        changed()
    }

    private func all(_ c: String) -> [DriverService] {
        (instances[c] ?? [:]).sorted { $0.key < $1.key }.map { $0.value }
    }
    private func first(_ c: String) -> DriverService? { all(c).first }
    private func absent(_ c: String) -> String {
        unwatched.contains(c) ? "aced cannot watch " + c : c + " is not present"
    }

    func collect() -> StatusReport {
        let m = Maker(now: system.now())
        let draw = powerDraw()
        let lit = displayLitCheck()
        if case .no = lit {
            gtResidencyDelta.reset()
            flipRateDelta.reset()
        }
        var items: [StatusItem] = []
        items += batteryItems(m, draw: draw)
        items += temperatureItems(m)
        items += coverItems(m)
        items += displayItems(m, lit: lit)
        items += graphicsItems(m, lit: lit)
        items += powerItems(m, draw: draw)
        items += watchdogItems(m)
        items += networkItems(m)
        items += kitItems(m)
        return StatusReport(collected: m.now, interval: effectiveInterval, items: items)
    }

    // MARK: display power guard

    /// Checks `IODisplayWrangler` `IOPowerManagement.CurrentPowerState >= 3` before any GPU BAR0 or flip-head
    /// sysctl runs. In dark standby (`CurrentPowerState < 3`), reading `debug.bigsurfxe_gpu_power` performs
    /// `00:02.0` BAR0 MMIO across the System Agent Fabric and wakes `SAF_PLL`, `FABRIC_PLL`, and `VNN_SOC_REQ`.
    private func displayLitCheck() -> Outcome<Void> {
        guard let wrangler = first(Self.wranglerClass) else {
            return .no(absent(Self.wranglerClass))
        }
        let rawState: Any?
        if let pm = wrangler.property("IOPowerManagement") as? [String: Any] {
            rawState = pm["CurrentPowerState"]
        } else {
            rawState = wrangler.property("IOPowerManagement.CurrentPowerState")
        }
        guard let stateNum = Value.number(rawState) else {
            return .no("malformed or absent IODisplayWrangler IOPowerManagement.CurrentPowerState")
        }
        let state = Int(stateNum)
        guard state >= 3 else {
            return .no("display is off (IODisplayWrangler CurrentPowerState \(state) < 3; skipped in dark standby)")
        }
        return .ok(())
    }

    // MARK: battery

    private func telemetry() -> Outcome<[String: Any]> {
        guard let sam = first(Self.samClass) else { return .no(absent(Self.samClass)) }
        guard let any = sam.property("Telemetry") else {
            return .no("SAMTelemetry publishes no Telemetry: the SAM transport is down")
        }
        guard let d = any as? [String: Any] else { return .no("malformed Telemetry: not a dictionary") }
        return .ok(d)
    }

    private func batteryItems(_ m: Maker, draw: PowerDraw) -> [StatusItem] {
        let g = StatusGroup.battery
        let ps = first(Self.powerClass)
        func fromPS(_ id: String, _ title: String, unit: String? = nil, _ src: String,
                    _ read: (DriverService) -> Reading) -> StatusItem {
            let source = "SAMPowerSource " + src
            guard let ps else { return m.item(id, g, title, unit: unit, source, .unavailable(absent(Self.powerClass))) }
            switch Value.flag(ps.property("SampleValid")) {
            case nil: return m.item(id, g, title, unit: unit, source, .unavailable("malformed SampleValid"))
            case false?: return m.item(id, g, title, unit: unit, source,
                                       .unavailable("SAM battery data unavailable (SampleValid false)"))
            case true?: return m.item(id, g, title, unit: unit, source, read(ps))
            }
        }
        var items: [StatusItem] = []
        items.append(fromPS(StatusIDs.batteryCharge, "Charge", unit: "%",
                            "CurrentCapacity / MaxCapacity (drivers/SAMClients/SAMPowerSource.cpp:20)") { ps in
            guard let cur = Value.number(ps.property("CurrentCapacity")), let max = Value.number(ps.property("MaxCapacity"))
            else { return .unavailable("malformed CurrentCapacity or MaxCapacity") }
            guard max > 0 else { return .unavailable("MaxCapacity is 0") }
            return .number((cur * 100 / max).rounded())
        })
        items.append(fromPS(StatusIDs.batteryState, "Charging",
                            "ExternalConnected, IsCharging, FullyCharged (SAMPowerSource.cpp:7-15)") { ps in
            guard let ac = Value.flag(ps.property("ExternalConnected")), let charging = Value.flag(ps.property("IsCharging"))
            else { return .unavailable("malformed ExternalConnected or IsCharging") }
            let full = Value.flag(ps.property("FullyCharged")) ?? false
            if !ac { return .text("on battery") }
            if charging { return .text("charging") }
            return .text(full ? "charged" : "on AC, not charging")
        })
        items.append(fromPS(StatusIDs.batteryCycles, "Cycle count", "CycleCount (SAMPowerSource.cpp:22)") { ps in
            Value.number(ps.property("CycleCount")).map { .number($0) } ?? .unavailable("malformed CycleCount")
        })
        // a held reading's rate is old: the time and the power are not shown from it.
        let stale = staleAge()
        let staleWhy = stale.map { "last reading \(Int($0)) s ago: the SAM battery read is failing, so its rate is old" }
        items.append(fromPS(StatusIDs.batteryTime, "Time remaining",
                            "IOPS InternalBattery Time to Empty / Time to Full Charge (powerd, as pmset -g batt), else "
                            + "aced's estimate: CurrentCapacity, MaxCapacity and the mean Amperage of the last "
                            + "\(Int(RateWindow.window)) s (SAMPowerSource.cpp:20-21)") { ps in
            if let staleWhy { return .unavailable(staleWhy) }
            return timeRemaining(ps)
        })
        items.append(fromPS(StatusIDs.batteryPower, "Power",
                            "Amperage × Voltage (SAMPowerSource.cpp:21, PowerCore.hpp power())") { ps in
            if let staleWhy { return .unavailable(staleWhy) }
            return Value.power(amperage: ps.property("Amperage"), voltage: ps.property("Voltage"))
        })
        // What the machine draws, and what the charger supplies.
        func watts(_ w: Double) -> Reading { .number((w * 10).rounded() / 10) }
        func fromDraw(_ id: String, _ title: String, _ field: String, _ value: Outcome<Double>) -> StatusItem {
            let reading: Reading
            switch value {
            case .ok(let w): reading = watts(w)
            case .no(let why): reading = .unavailable(why)
            }
            return m.item(id, g, title, unit: "W", Value.drawOID + " " + field
                          + " (kexts/BigSurfPower/BigSurfPower.cpp energySysctl)", reading)
        }
        items.append(fromDraw(StatusIDs.batteryPackagePower, "CPU and GPU power", "pkg_mw", draw.package))
        items.append(fromDraw(StatusIDs.batterySystemPower, "System power", "psys_mw", draw.system))
        // The charger feeds the system and, while it charges, the battery. A battery that helps
        // the charger out has a negative Amperage and lowers the sum. The two terms are not read
        // at the same instant: the battery reading is from SAMTelemetry's 30 s poll, the system
        // power from BigSurfPower's 1 s tick.
        items.append(fromPS(StatusIDs.batteryChargerPower, "Charger input", unit: "W",
                            "ExternalConnected and Amperage × Voltage (SAMPowerSource.cpp:7-21), plus "
                            + Value.drawOID + " psys_mw") { ps in
            guard let ac = Value.flag(ps.property("ExternalConnected")) else { return .unavailable("malformed ExternalConnected") }
            if !ac { return .text("none: on battery") }
            let drawn: Double
            switch draw.system {
            case .ok(let w): drawn = w
            case .no(let why): return .unavailable("no system power: " + why)
            }
            if let staleWhy { return .unavailable(staleWhy) }
            guard let battery = Value.batteryWatts(amperage: ps.property("Amperage"), voltage: ps.property("Voltage"))
            else { return .unavailable("no battery power: malformed or implausible Amperage or Voltage") }
            guard drawn + battery >= 0 else {
                return .unavailable(String(format: "implausible: the battery supplies %.1f W and the system draws %.1f W",
                                           -battery, drawn))
            }
            return watts(drawn + battery)
        })

        let t = telemetry()
        func fromTelemetry(_ id: String, _ title: String, unit: String? = nil, _ src: String,
                           _ read: ([String: Any]) -> Reading) -> StatusItem {
            let source = "SAMTelemetry Telemetry." + src
            switch t {
            case .no(let why): return m.item(id, g, title, unit: unit, source, .unavailable(why))
            case .ok(let d): return m.item(id, g, title, unit: unit, source, read(d))
            }
        }
        // _BIX: the unit is the battery's power unit; both capacities share it.
        let unit: String? = { if case .ok(let d) = t { return d["CapacityUnit"] as? String }; return nil }()
        func information(_ d: [String: Any]) -> String? {
            switch Value.flag(d["InformationValid"]) {
            case true?: return unit == "mAh" || unit == "mWh" ? nil : "malformed CapacityUnit"
            case false?: return "the SAM battery information read failed (InformationValid false)"
            case nil: return "malformed InformationValid"
            }
        }
        items.append(fromTelemetry(StatusIDs.batteryDesign, "Design capacity", unit: unit,
                                   "DesignCapacity (drivers/SAMClients/SAMTelemetry.cpp:207-211)") { d in
            if let why = information(d) { return .unavailable(why) }
            return Value.number(d["DesignCapacity"]).map { .number($0) } ?? .unavailable("DesignCapacity unknown")
        })
        items.append(fromTelemetry(StatusIDs.batteryFull, "Full charge capacity", unit: unit,
                                   "FullCapacity (SAMTelemetry.cpp:207-211)") { d in
            if let why = information(d) { return .unavailable(why) }
            return Value.number(d["FullCapacity"]).map { .number($0) } ?? .unavailable("FullCapacity unknown")
        })
        items.append(fromTelemetry(StatusIDs.batteryHealth, "Health", unit: "%",
                                   "FullCapacity / DesignCapacity (SAMTelemetry.cpp:207-211)") { d in
            if let why = information(d) { return .unavailable(why) }
            return Value.health(full: d["FullCapacity"], design: d["DesignCapacity"])
        })
        items.append(fromTelemetry(StatusIDs.batteryChargeLimit, "Charge limit",
                                   "StateBits bit 3, ACPI charge limiting (SAMTelemetry.cpp:217, PowerCore.hpp:19); "
                                   + "the threshold is a firmware setting no driver publishes") { d in
            guard Value.flag(d["StatusValid"]) == true else { return .unavailable("the SAM battery status read failed") }
            guard let bits = Value.number(d["StateBits"]) else { return .unavailable("StateBits unknown") }
            return .text(Int(bits) & 8 != 0 ? "holding at the firmware limit" : "not limiting")
        })
        if let stale {
            for i in items.indices where items[i].available { items[i].age = stale }
        }
        return items
    }

    /// kern.bigsurf_power.energy as watts per domain, or why there are none.
    private func powerDraw() -> PowerDraw {
        switch system.sysctlText(Value.drawOID) {
        case .text(let text): return Value.draw(text)
        case .failed(let e): return PowerDraw(neither: "sysctl failed: errno \(e)")
        case .missing:
            return PowerDraw(neither: Value.drawOID + " is absent: BigSurfPower is not loaded or is older than this "
                             + "readout, or bsp-engine=0 keeps the engine and its 1 s tick off")
        }
    }

    /// Seconds since the held battery reading, while SAMTelemetry says it holds one.
    private func staleAge() -> Double? {
        guard let sam = first(Self.samClass), Value.flag(sam.property("BatteryStale")) == true,
              let since = Value.number(sam.property("BatteryStaleSinceNs")), since > 0 else { return nil }
        return max(0, (Double(system.uptimeNs()) - since) / 1e9).rounded()
    }

    /// powerd's estimate when IOPS has one for the direction SAM reports, else aced's from the rate window.
    private func timeRemaining(_ ps: DriverService) -> Reading {
        guard let ac = Value.flag(ps.property("ExternalConnected")), let charging = Value.flag(ps.property("IsCharging"))
        else { return .unavailable("malformed ExternalConnected or IsCharging") }
        if ac && !charging {
            rates.reset()
            return .text(Value.flag(ps.property("FullyCharged")) == true ? "none: charged" : "none: not charging")
        }
        let now = system.now()
        if let a = Value.signed(ps.property("Amperage")) { rates.add(at: now, mA: a, charging: charging) }
        let iops = system.powerSources().first { ($0["Type"] as? String) == "InternalBattery" }
        if let m = Value.iopsMinutes(iops, charging: charging) {
            return .text(Value.duration(m) + (charging ? " until full" : " until empty") + " (macOS's estimate)")
        }
        guard let cur = Value.number(ps.property("CurrentCapacity")), let max = Value.number(ps.property("MaxCapacity"))
        else { return .unavailable("malformed CurrentCapacity or MaxCapacity") }
        switch Value.minutes(remaining: cur, full: max, charging: charging, rate: rates.mean) {
        case .no(let why): return .unavailable(why)
        case .ok(let m):
            return .text(Value.duration(m) + (charging ? " until full" : " until empty")
                         + " (aced's estimate over \(rates.span(now: now)) s)")
        }
    }

    // MARK: temperatures

    private func temperatureItems(_ m: Maker) -> [StatusItem] {
        let g = StatusGroup.temperatures
        var items: [StatusItem] = []
        let samSource = "SAMTelemetry Telemetry.Temperatures[].MilliCelsius (drivers/SAMClients/SAMTelemetry.cpp:316-323)"
        switch telemetry() {
        case .no(let why):
            items.append(m.item(StatusIDs.temperatureSam, g, "SAM sensors", unit: "°C", samSource, .unavailable(why)))
        case .ok(let d):
            if let list = d["Temperatures"] as? [Any] {
                for (i, e) in list.enumerated() {
                    guard let entry = e as? [String: Any], let n = Value.number(entry["Instance"]) else {
                        items.append(m.item("temperature.sam.entry\(i)", g, "SAM sensor", unit: "°C", samSource,
                                            .unavailable("malformed Temperatures entry \(i)")))
                        continue
                    }
                    let title = (entry["FirmwareLabel"] as? String).flatMap { $0.isEmpty ? nil : $0 } ?? "SAM sensor \(Int(n))"
                    let reading: Reading
                    if let text = entry["MilliCelsius"] as? String, let milli = Int(text) {
                        reading = .number(Double(milli) / 1000)
                    } else {
                        reading = .unavailable("malformed MilliCelsius")
                    }
                    items.append(m.item("temperature.sam.\(Int(n))", g, title, unit: "°C", samSource, reading))
                }
                if list.isEmpty {
                    items.append(m.item(StatusIDs.temperatureSam, g, "SAM sensors", unit: "°C", samSource,
                                        .unavailable(Value.flag(d["SensorsValid"]) == true
                                                     ? "SAM reports no valid sensor" : "the SAM sensor read failed")))
                }
            } else {
                items.append(m.item(StatusIDs.temperatureSam, g, "SAM sensors", unit: "°C", samSource,
                                    .unavailable("malformed Telemetry.Temperatures")))
            }
        }
        // Fan: only with the BigSurfPollFanRPM personality key.
        let fanSource = "SAMTelemetry Telemetry.FanRPM (SAMTelemetry.cpp:334-336)"
        switch telemetry() {
        case .no(let why): items.append(m.item(StatusIDs.temperatureFan, g, "Fan", unit: "rpm", fanSource, .unavailable(why)))
        case .ok(let d):
            let r: Reading
            switch Value.flag(d["FanValid"]) {
            case nil: r = .unavailable("fan polling is off (BigSurfPollFanRPM, SAMTelemetry.cpp:56)")
            case false?: r = .unavailable("the fan read failed")
            case true?: r = Value.number(d["FanRPM"]).map { .number($0) } ?? .unavailable("malformed FanRPM")
            }
            items.append(m.item(StatusIDs.temperatureFan, g, "Fan", unit: "rpm", fanSource, r))
        }

        let pkgItem = cpuPackage(m)
        items.append(pkgItem)

        // Per-core coretemp readings (BigSurfPowerThermal0..7 on IORegistry root, -bsp-telemetry).
        var coreTemps: [Double] = []
        for core in 0..<StatusIDs.cpuCoreCount {
            let key = "BigSurfPowerThermal\(core)"
            let src = "IORegistry root \(key) celsius (kexts/BigSurfPower/BigSurfPower.cpp report)"
            let reading: Reading
            if let raw = system.registryRootProperty(key) {
                if let text = raw as? String {
                    switch Value.coreThermalCelsius(text) {
                    case .ok(let deg):
                        coreTemps.append(deg)
                        reading = .number(deg)
                    case .no(let why):
                        reading = .unavailable(why)
                    }
                } else {
                    reading = .unavailable("malformed \(key)")
                }
            } else {
                reading = .unavailable("\(key) is absent (-bsp-telemetry is not active)")
            }
            items.append(m.item(StatusIDs.cpuCoreTempC(core), g, "CPU core \(core)", unit: "°C", src, reading))
        }

        let coreMaxSrc = "max(IORegistry root BigSurfPowerThermal0..7 celsius)"
        let coreMaxVal = coreTemps.max()
        items.append(m.item(StatusIDs.temperatureCoreMax, g, "CPU hottest core", unit: "°C", coreMaxSrc,
                            coreMaxVal.map { .number($0) }
                                ?? .unavailable("no valid BigSurfPowerThermal0..7 reading (-bsp-telemetry is not active)")))

        let headroomSrc = "95 °C thermal trip minus max(temperature.cpu-package, temperature.core-max)"
        let hottest: Double?
        switch (pkgItem.available ? pkgItem.number : nil, coreMaxVal) {
        case (let p?, let c?): hottest = max(p, c)
        case (let p?, nil): hottest = p
        case (nil, let c?): hottest = c
        case (nil, nil): hottest = nil
        }
        items.append(m.item(StatusIDs.temperatureHeadroomC, g, "Thermal headroom", unit: "°C", headroomSrc,
                            hottest.map { .number(((Self.thermalTripC - $0) * 10).rounded() / 10) }
                                ?? .unavailable("no valid CPU package or core temperature reading")))

        // BE201 Wi-Fi NIC temperature (BigSurfWiFi TemperatureCelsius).
        let wifiTempSrc = "BigSurfWiFi TemperatureCelsius (kexts/BigSurfWiFi/src/ItlMld.cpp)"
        if let wifi = first(Self.wifiClass) {
            let r: Reading
            if let any = wifi.property("TemperatureCelsius") {
                r = Value.number(any).map { .number($0) } ?? .unavailable("malformed TemperatureCelsius")
            } else {
                r = .unavailable("BigSurfWiFi has not reported TemperatureCelsius yet")
            }
            items.append(m.item(StatusIDs.temperatureWifi, g, "Wi-Fi", unit: "°C", wifiTempSrc, r))
        } else {
            items.append(m.item(StatusIDs.temperatureWifi, g, "Wi-Fi", unit: "°C", wifiTempSrc,
                                .unavailable(absent(Self.wifiClass))))
        }
        return items
    }

    private func cpuPackage(_ m: Maker) -> StatusItem {
        let g = StatusGroup.temperatures, id = StatusIDs.temperatureCpuPackage, title = "CPU package"
        switch system.sysctlText("kern.bigsurf_power.status") {
        case .text(let text):
            let f = Value.fields(text)
            let source = "kern.bigsurf_power.status temp_c (kexts/BigSurfPower/BigSurfPower.cpp, packageThermal)"
            guard let valid = f["temp_valid"], let c = f["temp_c"].flatMap({ Int($0) }) else {
                return m.item(id, g, title, unit: "°C", source, .unavailable("malformed kern.bigsurf_power.status"))
            }
            return m.item(id, g, title, unit: "°C", source,
                          valid == "1" ? .number(Double(c)) : .unavailable("the engine's last package read was invalid"))
        case .failed(let e):
            return m.item(id, g, title, unit: "°C", "kern.bigsurf_power.status", .unavailable("sysctl failed: errno \(e)"))
        case .missing:
            let source = "IORegistry root BigSurfPowerPackage celsius (BigSurfPower.cpp)"
            guard let any = system.registryRootProperty("BigSurfPowerPackage") else {
                return m.item(id, g, title, unit: "°C", "kern.bigsurf_power.status or BigSurfPowerPackage",
                              .unavailable("BigSurfPower publishes no package temperature: the engine is off "
                                           + "(kern.bigsurf_power.status; bsp-engine=0) and -bsp-telemetry "
                                           + "(BigSurfPowerPackage) is not set"))
            }
            guard let text = any as? String else { return m.item(id, g, title, unit: "°C", source, .unavailable("malformed BigSurfPowerPackage")) }
            let f = Value.fields(text)
            guard let valid = f["valid"], let c = f["celsius"].flatMap({ Int($0) }) else {
                return m.item(id, g, title, unit: "°C", source, .unavailable("malformed BigSurfPowerPackage"))
            }
            return m.item(id, g, title, unit: "°C", source,
                          valid == "1" ? .number(Double(c)) : .unavailable("the last package read was invalid"))
        }
    }

    // MARK: cover

    static func coverName(_ product: Int) -> String {
        switch product {
        case 0: return "none"
        case 0x09ae: return "Type Cover (045e:09ae)"
        case 0x0c8b: return "Flex Keyboard (045e:0c8b)"
        default: return String(format: "045e:%04x", product)
        }
    }

    private func coverItems(_ m: Maker) -> [StatusItem] {
        let g = StatusGroup.cover
        var items: [StatusItem] = []
        let hubSource = "SurfaceSerialHubDriver TypeCoverConnected (drivers/TypeCover/BigSurface/.../SurfaceSerialHubDriver.cpp)"
        if let hub = first(Self.hubClass) {
            let any = hub.property("TypeCoverConnected")
            let r: Reading = any == nil ? .unavailable("the hub has not queried the cover yet")
                : Value.flag(any).map { .text($0 ? "attached" : "detached") } ?? .unavailable("malformed TypeCoverConnected")
            items.append(m.item(StatusIDs.coverConnection, g, "Connection", hubSource, r))
        } else {
            items.append(m.item(StatusIDs.coverConnection, g, "Connection", hubSource, .unavailable(absent(Self.hubClass))))
        }
        let nubSource = "SurfaceHIDNub HIDIdentityKeyboardProduct (drivers/TypeCover/BigSurfaceHIDDriver/.../SurfaceHIDDriver.cpp)"
        let parkedSource = "SurfaceHIDNub HIDIdentityParked (SurfaceHIDDriver.cpp)"
        if let nub = first(Self.nubClass) {
            items.append(m.item(StatusIDs.coverIdentity, g, "Active cover", nubSource,
                                Value.number(nub.property("HIDIdentityKeyboardProduct")).map { .text(Self.coverName(Int($0))) }
                                    ?? .unavailable("malformed or absent HIDIdentityKeyboardProduct")))
            items.append(m.item(StatusIDs.coverParked, g, "Parked covers", parkedSource,
                                Value.number(nub.property("HIDIdentityParked")).map { .number($0) }
                                    ?? .unavailable("malformed or absent HIDIdentityParked")))
        } else {
            items.append(m.item(StatusIDs.coverIdentity, g, "Active cover", nubSource, .unavailable(absent(Self.nubClass))))
            items.append(m.item(StatusIDs.coverParked, g, "Parked covers", parkedSource, .unavailable(absent(Self.nubClass))))
        }
        let fnSource = "SurfaceHIDDevice KeyboardFnLock (drivers/TypeCover/BigSurfaceHIDDriver/.../SurfaceHIDDevice.cpp)"
        let keyboards = all(Self.hidClass).filter {
            $0.property("KeyboardFnDeclared") != nil && Value.flag($0.property("TypeCoverParked")) != true
        }
        let fn: Reading
        if let k = keyboards.first {
            if Value.flag(k.property("KeyboardFnLockDeclared")) != true {
                fn = .unavailable("the active cover declares no Fn lock input (KeyboardFnLockDeclared, SurfaceHIDDevice.cpp:159)")
            } else if let any = k.property("KeyboardFnLock") {
                fn = Value.flag(any).map { .text($0 ? "on" : "off") } ?? .unavailable("malformed KeyboardFnLock")
            } else {
                fn = .unavailable("the cover has not reported its Fn lock state yet")
            }
        } else {
            fn = .unavailable(instances[Self.hidClass]?.isEmpty == false ? "no active cover keyboard" : absent(Self.hidClass))
        }
        items.append(m.item(StatusIDs.coverFnLock, g, "Fn lock", fnSource, fn))
        // Fn is offered as a remap source only once the active cover has sent it (KeyboardFnPresses).
        let fnKeySource = "SurfaceHIDDevice KeyboardFnDeclared, KeyboardFnPresses (drivers/TypeCover/BigSurfaceHIDDriver/.../SurfaceHIDDevice.cpp)"
        let fnKey: Reading
        if let k = keyboards.first {
            if Value.flag(k.property("KeyboardFnDeclared")) != true {
                fnKey = .unavailable("the active cover declares no Fn input (KeyboardFnDeclared, SurfaceHIDDevice.cpp:158)")
            } else if let n = Value.number(k.property("KeyboardFnPresses")) {
                fnKey = .text(n > 0 ? "reported" : "not pressed yet")
            } else {
                fnKey = .unavailable("malformed or absent KeyboardFnPresses")
            }
        } else {
            fnKey = .unavailable(instances[Self.hidClass]?.isEmpty == false ? "no active cover keyboard" : absent(Self.hidClass))
        }
        items.append(m.item(StatusIDs.fnKey, g, "Fn key", fnKeySource, fnKey))
        let postureSource = "SAMTelemetry Telemetry.PostureState (SAMTelemetry.cpp)"
        switch telemetry() {
        case .no(let why): items.append(m.item(StatusIDs.coverPosture, g, "Posture", postureSource, .unavailable(why)))
        case .ok(let d):
            let r: Reading
            switch Value.flag(d["PostureValid"]) {
            case nil: r = .unavailable("posture polling is off (BigSurfPollPosture, SAMTelemetry.cpp:58)")
            case false?: r = .unavailable("the posture read failed")
            case true?: r = Value.number(d["PostureState"]).map { .text("state \(Int($0))") } ?? .unavailable("malformed PostureState")
            }
            items.append(m.item(StatusIDs.coverPosture, g, "Posture", postureSource, r))
        }
        return items
    }

    // MARK: displays

    private func displayItems(_ m: Maker, lit: Outcome<Void>) -> [StatusItem] {
        let g = StatusGroup.displays
        let panels = all(Self.panelClass), heads = all(Self.headClass)
        var items: [StatusItem] = []
        if panels.isEmpty && heads.isEmpty {
            items.append(m.item("display", g, "Displays", "BigSurfIntelFramebuffer or BigSurfHeadFramebuffer",
                                .unavailable("no BigSurf framebuffer is present")))
        } else {
            func timing(_ id: String, _ name: String, _ fb: DriverService, _ file: String) {
                let src = "\(name == "Internal panel" ? Self.panelClass : Self.headClass) BigSurfPanelTiming (\(file); fields PanelFacts.hpp:13)"
                let r = Value.timing(fb.property("BigSurfPanelTiming"))
                switch r {
                case .no(let why):
                    items.append(m.item(id + ".resolution", g, name + " resolution", src, .unavailable(why)))
                    items.append(m.item(id + ".refresh", g, name + " refresh", unit: "Hz", src, .unavailable(why)))
                case .ok(let t):
                    items.append(m.item(id + ".resolution", g, name + " resolution", src, .text("\(t.width) × \(t.height)")))
                    items.append(m.item(id + ".refresh", g, name + " refresh", unit: "Hz", src, .number(t.hz)))
                }
            }
            for (i, fb) in panels.enumerated() {
                let id = i == 0 ? "display.panel" : "display.panel\(i + 1)", name = "Internal panel"
                timing(id, name, fb, "drivers/Display/BigSurfFramebuffer.cpp")
                let modes = Value.number(fb.property("BigSurfFramebufferModes")), cur = Value.number(fb.property("BigSurfFramebufferCurrentMode"))
                items.append(m.item(id + ".mode", g, name + " mode",
                                    "BigSurfFramebufferCurrentMode, BigSurfFramebufferModes (BigSurfFramebuffer.cpp)",
                                    modes.flatMap { n in cur.map { Reading.text("\(Int($0)) of \(Int(n))") } }
                                        ?? .unavailable("malformed or absent BigSurfFramebufferCurrentMode")))
                items.append(m.item(id + ".format", g, name + " pixel format", "BigSurfHeadFormat format= (BigSurfFramebuffer.cpp)",
                                    (fb.property("BigSurfHeadFormat") as? String).flatMap { Value.fields($0)["format"] }.map { .text($0) }
                                        ?? .unavailable("BigSurfHeadFormat absent (published after the first head format set)")))
                items.append(m.item(id + ".head", g, name + " head", "BigSurfKmsHead (BigSurfFramebuffer.cpp)",
                                    (fb.property("BigSurfKmsHead") as? String).map { .text($0) }
                                        ?? .unavailable("BigSurfKmsHead absent (no KMS head bound)")))
            }
            for fb in heads {
                let slot = Value.number(fb.property("BigSurfHeadSlot")).map { Int($0) }
                let id = "display.head" + (slot.map(String.init) ?? String(fb.registryID, radix: 16)), name = "Head \(slot.map(String.init) ?? "?")"
                timing(id, name, fb, "drivers/Display/BigSurfHeadFramebuffer.cpp")
                let depth = (fb.property("BigSurfHeadDepth") as? String).map(Value.fields)
                items.append(m.item(id + ".format", g, name + " depth and format", "BigSurfHeadDepth (BigSurfHeadFramebuffer.cpp)",
                                    depth.flatMap { f in f["format"].map { Reading.text($0 + ", depth \(f["depth"] ?? "?")") } }
                                        ?? .unavailable("BigSurfHeadDepth absent")))
            }
        }

        // Live panel flip rate from slot 0 of debug.bigsurfxe_display_flip_heads (guarded by IODisplayWrangler >= 3).
        let flipSrc = "debug.bigsurfxe_display_flip_heads slot 0 count (kexts/BigSurfXe/glue/xnu/display/bsxe_display_xnu.cpp FlipHeads)"
        let liveFps: Reading
        switch lit {
        case .no(let why):
            liveFps = .unavailable(why)
        case .ok:
            switch system.sysctlData("debug.bigsurfxe_display_flip_heads") {
            case .missing:
                flipRateDelta.reset()
                liveFps = .unavailable("debug.bigsurfxe_display_flip_heads is absent: BigSurfXe is not loaded")
            case .failed(let e):
                flipRateDelta.reset()
                liveFps = .unavailable("sysctl failed: errno \(e)")
            case .data(let raw):
                if let count0 = Value.flipHeadSlot0Count(raw) {
                    liveFps = flipRateDelta.step(count: count0, uptimeNs: system.uptimeNs())
                } else {
                    flipRateDelta.reset()
                    liveFps = .unavailable("malformed debug.bigsurfxe_display_flip_heads")
                }
            }
        }
        items.append(m.item(StatusIDs.displayLiveFps, g, "Live panel flip rate", unit: "fps", flipSrc, liveFps))

        // VRR state from BigSurfXe's cached BigSurfXeDisplay registry dictionary (no MMIO on registry read).
        let vrrSrc = "BigSurfXe BigSurfXeDisplay (kexts/BigSurfXe/glue/xnu/display/bsxe_display_xnu.cpp putVrrRecord)"
        let vrr: Reading
        if let xe = first(Self.xeClass) {
            if let dict = xe.property("BigSurfXeDisplay") as? [String: Any] {
                vrr = .text(Value.vrrActiveText(dict))
            } else {
                vrr = .unavailable("malformed or absent BigSurfXeDisplay")
            }
        } else {
            vrr = .unavailable(absent(Self.xeClass))
        }
        items.append(m.item(StatusIDs.displayVrrActive, g, "Variable refresh (VRR)", vrrSrc, vrr))
        return items
    }

    // MARK: graphics

    private func graphicsItems(_ m: Maker, lit: Outcome<Void>) -> [StatusItem] {
        let g = StatusGroup.graphics
        let source = "BigSurfAccel PerformanceStatistics \"Device Utilization %\" (kexts/BigSurfAccel/src/Statistics.cpp writePerformanceStats)"
        var items: [StatusItem] = []
        if let accel = first(Self.accelClass) {
            if let stats = accel.property("PerformanceStatistics") as? [String: Any] {
                if let percent = Value.number(stats["Device Utilization %"]) {
                    items.append(m.item(StatusIDs.gpuUsage, g, "GPU usage", unit: "%", source, .number(percent)))
                } else {
                    items.append(m.item(StatusIDs.gpuUsage, g, "GPU usage", unit: "%", source,
                                        .unavailable("PerformanceStatistics has no Device Utilization % (a BigSurfAccel without GPU usage)")))
                }
                // Optional per-engine utilization keys when published in PerformanceStatistics.
                let engineKeys: [(id: String, title: String, candidates: [String])] = [
                    (StatusIDs.gpuRenderUsage, "GPU render engine", ["Renderer Utilization %", "Render Utilization %"]),
                    (StatusIDs.gpuVideoUsage, "GPU media engine", ["Video Utilization %", "Media Utilization %"]),
                    (StatusIDs.gpuBlitUsage, "GPU copy engine", ["Blitter Utilization %", "Copy Utilization %", "Blit Utilization %"]),
                    (StatusIDs.gpuComputeUsage, "GPU compute engine", ["Compute Utilization %", "Tiler Utilization %"]),
                ]
                for entry in engineKeys {
                    if let key = entry.candidates.first(where: { Value.number(stats[$0]) != nil }),
                       let val = Value.number(stats[key]) {
                        let engSrc = "BigSurfAccel PerformanceStatistics \"\(key)\" (Statistics.cpp)"
                        items.append(m.item(entry.id, g, entry.title, unit: "%", engSrc, .number(val)))
                    }
                }
            } else {
                items.append(m.item(StatusIDs.gpuUsage, g, "GPU usage", unit: "%", source,
                                    .unavailable("malformed or absent PerformanceStatistics")))
            }
        } else {
            items.append(m.item(StatusIDs.gpuUsage, g, "GPU usage", unit: "%", source, .unavailable(absent(Self.accelClass))))
        }

        // Xe2 GT0 (3D/Render) & GT1 (Media) clocks and RC6/MC6 residency from debug.bigsurfxe_gpu_power.
        // Strictly gated on `lit` (`IODisplayWrangler` CurrentPowerState >= 3) so dark standby never touches BAR0 MMIO.
        let gtSrc = "debug.bigsurfxe_gpu_power (kexts/BigSurfXe/glue/xnu/service/BigSurfXe.cpp gpuPowerText, StageXnu.cpp stagePowerText)"
        let gtDefs: [(gt: Int, mhzID: String, mhzTitle: String, rc6ID: String, rc6Title: String)] = [
            (0, StatusIDs.gpuGt0MHz, "GT0 3D clock", StatusIDs.gpuGt0Rc6Pct, "GT0 RC6 residency"),
            (1, StatusIDs.gpuGt1MHz, "GT1 Media clock", StatusIDs.gpuGt1Rc6Pct, "GT1 MC6 residency"),
        ]
        switch lit {
        case .no(let why):
            for d in gtDefs {
                items.append(m.item(d.mhzID, g, d.mhzTitle, unit: "MHz", gtSrc, .unavailable(why)))
                items.append(m.item(d.rc6ID, g, d.rc6Title, unit: "%", gtSrc, .unavailable(why)))
            }
        case .ok:
            switch system.sysctlText("debug.bigsurfxe_gpu_power") {
            case .missing:
                gtResidencyDelta.reset()
                let why = "debug.bigsurfxe_gpu_power is absent: BigSurfXe is not loaded"
                for d in gtDefs {
                    items.append(m.item(d.mhzID, g, d.mhzTitle, unit: "MHz", gtSrc, .unavailable(why)))
                    items.append(m.item(d.rc6ID, g, d.rc6Title, unit: "%", gtSrc, .unavailable(why)))
                }
            case .failed(let e):
                gtResidencyDelta.reset()
                let why = "sysctl failed: errno \(e)"
                for d in gtDefs {
                    items.append(m.item(d.mhzID, g, d.mhzTitle, unit: "MHz", gtSrc, .unavailable(why)))
                    items.append(m.item(d.rc6ID, g, d.rc6Title, unit: "%", gtSrc, .unavailable(why)))
                }
            case .text(let text):
                switch Value.gpuPower(text) {
                case .no(let why):
                    gtResidencyDelta.reset()
                    for d in gtDefs {
                        items.append(m.item(d.mhzID, g, d.mhzTitle, unit: "MHz", gtSrc, .unavailable(why)))
                        items.append(m.item(d.rc6ID, g, d.rc6Title, unit: "%", gtSrc, .unavailable(why)))
                    }
                case .ok(let parsed):
                    let rc6Readings = gtResidencyDelta.step(gts: parsed, uptimeNs: system.uptimeNs())
                    for d in gtDefs {
                        if let gt = parsed[d.gt] {
                            switch gt {
                            case .ok(let sample):
                                items.append(m.item(d.mhzID, g, d.mhzTitle, unit: "MHz", gtSrc, .number(Double(sample.actMHz))))
                                items.append(m.item(d.rc6ID, g, d.rc6Title, unit: "%", gtSrc,
                                                    rc6Readings[d.gt] ?? .unavailable("priming: waiting for the second debug.bigsurfxe_gpu_power sample")))
                            case .no(let why):
                                items.append(m.item(d.mhzID, g, d.mhzTitle, unit: "MHz", gtSrc, .unavailable(why)))
                                items.append(m.item(d.rc6ID, g, d.rc6Title, unit: "%", gtSrc, .unavailable(why)))
                            }
                        } else {
                            let why = "gt=\(d.gt) absent in debug.bigsurfxe_gpu_power"
                            items.append(m.item(d.mhzID, g, d.mhzTitle, unit: "MHz", gtSrc, .unavailable(why)))
                            items.append(m.item(d.rc6ID, g, d.rc6Title, unit: "%", gtSrc, .unavailable(why)))
                        }
                    }
                }
            }
        }
        return items
    }

    // MARK: power engine, RAPL domains, standby, CPU clusters and scheduler

    private func powerItems(_ m: Maker, draw: PowerDraw) -> [StatusItem] {
        enginePowerItems(m) + schedulerItems(m) + domainPowerItems(m, draw: draw) + standbyItems(m) + cpuClusterItems(m)
    }

    private func enginePowerItems(_ m: Maker) -> [StatusItem] {
        let g = StatusGroup.power
        let src = "kern.bigsurf_power.status (kexts/BigSurfPower/BigSurfPower.cpp)"
        let rows: [(String, String)] = [
            (StatusIDs.powerEngine, "Engine"),
            (StatusIDs.powerCap, "Thermal cap"),
            (StatusIDs.powerTrips, "Cap trips"),
            (StatusIDs.powerLosses, "Cap losses"),
            (StatusIDs.powerBoost, "Boost window"),
        ]
        let f: [String: String]
        switch system.sysctlText("kern.bigsurf_power.status") {
        case .text(let text): f = Value.fields(text)
        case .missing:
            return rows.map { m.item($0.0, g, $0.1, src, .unavailable(
                "kern.bigsurf_power.status is absent: BigSurfPower is not loaded, or bsp-engine=0 keeps the policy "
                    + "engine off (Engine.hpp configure)")) }
        case .failed(let e):
            return rows.map { m.item($0.0, g, $0.1, src, .unavailable("sysctl failed: errno \(e)")) }
        }
        guard let state = f["state"], let mode = f["mode"] else {
            return rows.map { m.item($0.0, g, $0.1, src, .unavailable("malformed kern.bigsurf_power.status")) }
        }
        var items: [StatusItem] = []
        let requested = f["requested"].flatMap { $0 == mode ? nil : $0 }
        items.append(m.item(StatusIDs.powerEngine, g, "Engine", src,
                            .text("\(state), \(mode)" + (requested.map { ", requested \($0)" } ?? ""))))
        let cap: Reading
        if let trip = f["cap_trip_c"].flatMap({ Int($0) }), let release = f["cap_release_c"].flatMap({ Int($0) }), let capped = f["capped"] {
            cap = .text(trip == 0 ? "off" : (capped == "1" ? "capped" : "armed") + " (trip \(trip) °C, release \(release) °C)")
        } else { cap = .unavailable("malformed cap fields") }
        items.append(m.item(StatusIDs.powerCap, g, "Thermal cap", src, cap))
        items.append(m.item(StatusIDs.powerTrips, g, "Cap trips", src,
                            f["trips"].flatMap { Double($0) }.map { .number($0) } ?? .unavailable("malformed trips")))
        items.append(m.item(StatusIDs.powerLosses, g, "Cap losses", src,
                            f["losses"].flatMap { Double($0) }.map { .number($0) } ?? .unavailable("malformed losses")))
        let boost: Reading = f["boost"] == "1"
            ? .text("opens \(f["opens"] ?? "?"), closes \(f["closes"] ?? "?"), IPIs \(f["ipis"] ?? "?"), handled \(f["handled"] ?? "?")")
            : .text("off")
        items.append(m.item(StatusIDs.powerBoost, g, "Boost window", src, boost))
        return items
    }

    /// Scheduler policy state, hook route, and thread bind counter from `kern.bigsurf_sched.status`.
    private func schedulerItems(_ m: Maker) -> [StatusItem] {
        let g = StatusGroup.power
        let src = "kern.bigsurf_sched.status (kexts/BigSurfSched/BigSurfSched.cpp statusSysctl)"
        switch system.sysctlText("kern.bigsurf_sched.status") {
        case .missing:
            let why = "kern.bigsurf_sched.status is absent: BigSurfSched is not loaded"
            return [
                m.item(StatusIDs.powerScheduler, g, "Scheduler", src, .unavailable(why)),
                m.item(StatusIDs.schedRoute, g, "Scheduler route", src, .unavailable(why)),
                m.item(StatusIDs.schedBinds, g, "Scheduler binds", src, .unavailable(why)),
            ]
        case .failed(let e):
            let why = "sysctl failed: errno \(e)"
            return [
                m.item(StatusIDs.powerScheduler, g, "Scheduler", src, .unavailable(why)),
                m.item(StatusIDs.schedRoute, g, "Scheduler route", src, .unavailable(why)),
                m.item(StatusIDs.schedBinds, g, "Scheduler binds", src, .unavailable(why)),
            ]
        case .text(let text):
            let summary = Value.scheduler(text).map { Reading.text($0) } ?? .unavailable("malformed kern.bigsurf_sched.status")
            let route = Value.schedulerRoute(text).map { Reading.text($0) } ?? .unavailable("malformed kern.bigsurf_sched.status")
            let binds: Reading
            switch Value.schedulerBinds(text) {
            case .ok(let count): binds = .number(Double(count))
            case .no(let why): binds = .unavailable(why)
            }
            return [
                m.item(StatusIDs.powerScheduler, g, "Scheduler", src, summary),
                m.item(StatusIDs.schedRoute, g, "Scheduler route", src, route),
                m.item(StatusIDs.schedBinds, g, "Scheduler binds", src, binds),
            ]
        }
    }

    /// Per-domain RAPL watts from 32-bit wrap-safe deltas of `kern.bigsurf_sched.energy`,
    /// falling back to `kern.bigsurf_power.energy` on the first tick before a delta exists.
    private func domainPowerItems(_ m: Maker, draw: PowerDraw) -> [StatusItem] {
        let g = StatusGroup.power
        let schedSrc = "kern.bigsurf_sched.energy (kexts/BigSurfSched/BigSurfSched.cpp energySysctl)"
        let fallbackSrc = schedSrc + ", fallback " + Value.drawOID
        func roundW(_ w: Double) -> Reading { .number((w * 100).rounded() / 100) }
        func fallback(_ outcome: Outcome<Double>, otherwise why: String) -> Reading {
            if case .ok(let w) = outcome { return roundW(w) }
            return .unavailable(why)
        }

        switch system.sysctlText("kern.bigsurf_sched.energy") {
        case .missing:
            energyDelta.reset()
            let why = "kern.bigsurf_sched.energy is absent: BigSurfSched is not loaded"
            return [
                m.item(StatusIDs.powerPp0W, g, "CPU cores (PP0)", unit: "W", schedSrc, .unavailable(why)),
                m.item(StatusIDs.powerPp1W, g, "GPU GT (PP1)", unit: "W", schedSrc, .unavailable(why)),
                m.item(StatusIDs.powerSocRestW, g, "Rest of SoC", unit: "W", schedSrc, .unavailable(why)),
                m.item(StatusIDs.powerPkgW, g, "Package RAPL", unit: "W", fallbackSrc, fallback(draw.package, otherwise: why)),
                m.item(StatusIDs.powerPsysW, g, "Platform RAPL (PSys)", unit: "W", fallbackSrc, fallback(draw.system, otherwise: why)),
            ]
        case .failed(let e):
            energyDelta.reset()
            let why = "sysctl failed: errno \(e)"
            return [
                m.item(StatusIDs.powerPp0W, g, "CPU cores (PP0)", unit: "W", schedSrc, .unavailable(why)),
                m.item(StatusIDs.powerPp1W, g, "GPU GT (PP1)", unit: "W", schedSrc, .unavailable(why)),
                m.item(StatusIDs.powerSocRestW, g, "Rest of SoC", unit: "W", schedSrc, .unavailable(why)),
                m.item(StatusIDs.powerPkgW, g, "Package RAPL", unit: "W", fallbackSrc, fallback(draw.package, otherwise: why)),
                m.item(StatusIDs.powerPsysW, g, "Platform RAPL (PSys)", unit: "W", fallbackSrc, fallback(draw.system, otherwise: why)),
            ]
        case .text(let text):
            switch Value.schedEnergy(text) {
            case .no(let why):
                energyDelta.reset()
                return [
                    m.item(StatusIDs.powerPp0W, g, "CPU cores (PP0)", unit: "W", schedSrc, .unavailable(why)),
                    m.item(StatusIDs.powerPp1W, g, "GPU GT (PP1)", unit: "W", schedSrc, .unavailable(why)),
                    m.item(StatusIDs.powerSocRestW, g, "Rest of SoC", unit: "W", schedSrc, .unavailable(why)),
                    m.item(StatusIDs.powerPkgW, g, "Package RAPL", unit: "W", fallbackSrc, fallback(draw.package, otherwise: why)),
                    m.item(StatusIDs.powerPsysW, g, "Platform RAPL (PSys)", unit: "W", fallbackSrc, fallback(draw.system, otherwise: why)),
                ]
            case .ok(let sample):
                guard let rates = energyDelta.step(sample) else {
                    let priming = "priming: waiting for the second kern.bigsurf_sched.energy sample"
                    return [
                        m.item(StatusIDs.powerPp0W, g, "CPU cores (PP0)", unit: "W", schedSrc, .unavailable(priming)),
                        m.item(StatusIDs.powerPp1W, g, "GPU GT (PP1)", unit: "W", schedSrc, .unavailable(priming)),
                        m.item(StatusIDs.powerSocRestW, g, "Rest of SoC", unit: "W", schedSrc, .unavailable(priming)),
                        m.item(StatusIDs.powerPkgW, g, "Package RAPL", unit: "W", fallbackSrc, fallback(draw.package, otherwise: priming)),
                        m.item(StatusIDs.powerPsysW, g, "Platform RAPL (PSys)", unit: "W", fallbackSrc, fallback(draw.system, otherwise: priming)),
                    ]
                }
                let pp0Reading = rates.pp0.map(roundW) ?? .unavailable("MSR 0x639 (PP0) absent or zero on this machine")
                let pp1Reading = rates.pp1.map(roundW) ?? .unavailable("MSR 0x641 (PP1) absent or zero on this machine")
                let socReading: Reading
                if let pp0 = rates.pp0, let pp1 = rates.pp1 {
                    socReading = roundW(max(0, rates.pkg - pp0 - pp1))
                } else {
                    socReading = .unavailable("requires package, PP0 and PP1 RAPL domains")
                }
                let psysReading: Reading
                if let psys = rates.psys {
                    psysReading = roundW(psys)
                } else {
                    psysReading = fallback(draw.system, otherwise: "MSR 0x64D (PSys) absent or zero on this board")
                }
                return [
                    m.item(StatusIDs.powerPp0W, g, "CPU cores (PP0)", unit: "W", schedSrc, pp0Reading),
                    m.item(StatusIDs.powerPp1W, g, "GPU GT (PP1)", unit: "W", schedSrc, pp1Reading),
                    m.item(StatusIDs.powerSocRestW, g, "Rest of SoC", unit: "W", schedSrc, socReading),
                    m.item(StatusIDs.powerPkgW, g, "Package RAPL", unit: "W", schedSrc, roundW(rates.pkg)),
                    m.item(StatusIDs.powerPsysW, g, "Platform RAPL (PSys)", unit: "W", fallbackSrc, psysReading),
                ]
            }
        }
    }

    /// Runtime standby everyday status and last interval report.
    private func standbyItems(_ m: Maker) -> [StatusItem] {
        let g = StatusGroup.power
        let ctlSrc = "kern.bigsurf_power.standby_control (kexts/BigSurfPower/BigSurfPower.cpp standbyStatusAction)"
        var items: [StatusItem] = []
        switch system.sysctlText("kern.bigsurf_power.standby_control") {
        case .missing:
            let why = "kern.bigsurf_power.standby_control is absent: BigSurfPower standby is not loaded"
            items.append(m.item(StatusIDs.standbyEverydayStatus, g, "Standby status", ctlSrc, .unavailable(why)))
            items.append(m.item(StatusIDs.standbyIntervals, g, "Standby intervals", ctlSrc, .unavailable(why)))
            items.append(m.item(StatusIDs.standbyFailures, g, "Standby failures", ctlSrc, .unavailable(why)))
        case .failed(let e):
            let why = "sysctl failed: errno \(e)"
            items.append(m.item(StatusIDs.standbyEverydayStatus, g, "Standby status", ctlSrc, .unavailable(why)))
            items.append(m.item(StatusIDs.standbyIntervals, g, "Standby intervals", ctlSrc, .unavailable(why)))
            items.append(m.item(StatusIDs.standbyFailures, g, "Standby failures", ctlSrc, .unavailable(why)))
        case .text(let text):
            let f = Value.fields(text)
            let status = f["everyday_status"] ?? f["state"]
            items.append(m.item(StatusIDs.standbyEverydayStatus, g, "Standby status", ctlSrc,
                                status.map { .text($0) } ?? .unavailable("malformed kern.bigsurf_power.standby_control")))
            items.append(m.item(StatusIDs.standbyIntervals, g, "Standby intervals", ctlSrc,
                                f["everyday_intervals"].flatMap(Double.init).map { .number($0) }
                                    ?? .unavailable("malformed everyday_intervals")))
            items.append(m.item(StatusIDs.standbyFailures, g, "Standby failures", ctlSrc,
                                f["everyday_failures"].flatMap(Double.init).map { .number($0) }
                                    ?? .unavailable("malformed everyday_failures")))
        }

        let repSrc = "kern.bigsurf_power.standby_report (kexts/BigSurfPower/BigSurfPower.cpp formatStandbyReport)"
        let reportRows: [(id: String, title: String, unit: String?)] = [
            (StatusIDs.standbyLastDurationS, "Last standby duration", "s"),
            (StatusIDs.standbyLastPkgW, "Last standby package power", "W"),
            (StatusIDs.standbyLastPc2Pct, "Last standby PC2", "%"),
            (StatusIDs.standbyLastPc6Pct, "Last standby PC6", "%"),
            (StatusIDs.standbyLastPc10Pct, "Last standby PC10", "%"),
        ]
        switch system.sysctlText("kern.bigsurf_power.standby_report") {
        case .missing:
            let why = "kern.bigsurf_power.standby_report is absent: BigSurfPower standby is not loaded"
            for r in reportRows { items.append(m.item(r.id, g, r.title, unit: r.unit, repSrc, .unavailable(why))) }
        case .failed(let e):
            let why = "sysctl failed: errno \(e)"
            for r in reportRows { items.append(m.item(r.id, g, r.title, unit: r.unit, repSrc, .unavailable(why))) }
        case .text(let text):
            let parsed = Value.standbyReport(text)
            items.append(m.item(StatusIDs.standbyLastDurationS, g, "Last standby duration", unit: "s", repSrc, parsed.durationS))
            items.append(m.item(StatusIDs.standbyLastPkgW, g, "Last standby package power", unit: "W", repSrc, parsed.pkgWatts))
            items.append(m.item(StatusIDs.standbyLastPc2Pct, g, "Last standby PC2", unit: "%", repSrc, parsed.pc2Pct))
            items.append(m.item(StatusIDs.standbyLastPc6Pct, g, "Last standby PC6", unit: "%", repSrc, parsed.pc6Pct))
            items.append(m.item(StatusIDs.standbyLastPc10Pct, g, "Last standby PC10", unit: "%", repSrc, parsed.pc10Pct))
        }
        return items
    }

    /// Lunar Lake P-core (Lion Cove, `0..3`) and E-core (Skymont, `4..7`) cluster and per-core load/MHz
    /// from `BigSurfPowerSample0..7`, falling back to XNU `host_processor_info(PROCESSOR_CPU_LOAD_INFO)`
    /// tick deltas for per-core and cluster load `%` when `-bsp-telemetry` is omitted on everyday boots.
    private func cpuClusterItems(_ m: Maker) -> [StatusItem] {
        let g = StatusGroup.power
        var items: [StatusItem] = []
        var pLoads: [Double] = [], eLoads: [Double] = []
        var pMHz: [Double] = [], eMHz: [Double] = []
        let xnuLoads = cpuTickDelta.step(ticks: system.cpuCoreTicks(), uptimeNs: system.uptimeNs())
        let xnuSrc = "host_processor_info(PROCESSOR_CPU_LOAD_INFO) (osfmk/kern/processor.c processor_info)"
        var usedXnuLoad = false

        for core in 0..<StatusIDs.cpuCoreCount {
            let sampleKey = "BigSurfPowerSample\(core)"
            let src = "IORegistry root \(sampleKey) (kexts/BigSurfPower/BigSurfPower.cpp report)"
            let isPCore = coreIsPerformance(core)
            var bspSample: Value.CpuCoreSample?
            let bspUnavailableWhy: String

            if let raw = system.registryRootProperty(sampleKey) {
                if let text = raw as? String {
                    switch Value.cpuSample(text) {
                    case .ok(let sample):
                        bspSample = sample
                        bspUnavailableWhy = ""
                    case .no(let why):
                        bspUnavailableWhy = why
                    }
                } else {
                    bspUnavailableWhy = "malformed \(sampleKey)"
                }
            } else {
                bspUnavailableWhy = "\(sampleKey) is absent (-bsp-telemetry is not active)"
            }

            if let sample = bspSample {
                if isPCore {
                    pLoads.append(sample.loadPct); pMHz.append(sample.mhz)
                } else {
                    eLoads.append(sample.loadPct); eMHz.append(sample.mhz)
                }
                items.append(m.item(StatusIDs.cpuCoreLoadPct(core), g, "CPU core \(core) load", unit: "%", src,
                                    .number(sample.loadPct)))
                items.append(m.item(StatusIDs.cpuCoreMHz(core), g, "CPU core \(core) clock", unit: "MHz", src,
                                    .number(sample.mhz)))
            } else {
                if let fallback = xnuLoads[core] {
                    usedXnuLoad = true
                    if case .number(let pct) = fallback {
                        if isPCore { pLoads.append(pct) } else { eLoads.append(pct) }
                    }
                    items.append(m.item(StatusIDs.cpuCoreLoadPct(core), g, "CPU core \(core) load", unit: "%", xnuSrc, fallback))
                } else {
                    items.append(m.item(StatusIDs.cpuCoreLoadPct(core), g, "CPU core \(core) load", unit: "%", src,
                                        .unavailable(bspUnavailableWhy)))
                }
                items.append(m.item(StatusIDs.cpuCoreMHz(core), g, "CPU core \(core) clock", unit: "MHz", src,
                                    .unavailable(bspUnavailableWhy)))
            }
        }

        let clusterSrc = "IORegistry root BigSurfPowerSample0..7 (kexts/BigSurfPower/BigSurfPower.cpp report)"
        let clusterLoadSrc = usedXnuLoad
            ? "host_processor_info(PROCESSOR_CPU_LOAD_INFO) (Lunar Lake 0..3 P-cores, 4..7 E-cores)"
            : clusterSrc
        func meanPct(_ values: [Double], _ label: String, cores: Range<Int>) -> Reading {
            if !values.isEmpty {
                let mean = values.reduce(0, +) / Double(values.count)
                return .number((mean * 10).rounded() / 10)
            }
            for c in cores {
                if case .unavailable(let why)? = xnuLoads[c] {
                    return .unavailable(why)
                }
            }
            return .unavailable("no valid \(label) BigSurfPowerSample reading")
        }
        func meanMHz(_ values: [Double], _ label: String) -> Reading {
            guard !values.isEmpty else { return .unavailable("no valid \(label) BigSurfPowerSample reading") }
            let mean = values.reduce(0, +) / Double(values.count)
            return .number(mean.rounded())
        }
        let clusterItems = [
            m.item(StatusIDs.cpuPLoadPct, g, "P-core load", unit: "%", clusterLoadSrc, meanPct(pLoads, "P-core", cores: 0..<4)),
            m.item(StatusIDs.cpuELoadPct, g, "E-core load", unit: "%", clusterLoadSrc, meanPct(eLoads, "E-core", cores: 4..<8)),
            m.item(StatusIDs.cpuPMHz, g, "P-core clock", unit: "MHz", clusterSrc, meanMHz(pMHz, "P-core")),
            m.item(StatusIDs.cpuEMHz, g, "E-core clock", unit: "MHz", clusterSrc, meanMHz(eMHz, "E-core")),
        ]
        return clusterItems + items
    }

    /// CPUID.1AH core type from `BigSurfPowerCPU<n>` when published (`type=40` Lion Cove P-core, `type=20` Skymont E-core),
    /// defaulting to Lunar Lake's topology (`0..3` P-cores, `4..7` E-cores) when `BigSurfPowerCPU<n>` is absent.
    private func coreIsPerformance(_ core: Int) -> Bool {
        if let text = system.registryRootProperty("BigSurfPowerCPU\(core)") as? String {
            let f = Value.fields(text)
            if f["type"] == "40" { return true }
            if f["type"] == "20" { return false }
        }
        return core < 4
    }

    // MARK: watchdog

    private func watchdogItems(_ m: Maker) -> [StatusItem] {
        let g = StatusGroup.watchdog
        let src = "kern.bigsurf_watchdog.status (kexts/BigSurfWatchdog/BigSurfWatchdog.cpp)"
        var items: [StatusItem] = []
        switch system.sysctlText("kern.bigsurf_watchdog.status") {
        case .text(let text):
            let f = Value.fields(text)
            items.append(m.item(StatusIDs.watchdogMode, g, "Mode", src,
                                f["mode"].map { .text($0 + (f["timeout"].map { ", timeout \($0)" } ?? "")) }
                                    ?? .unavailable("malformed kern.bigsurf_watchdog.status")))
            items.append(m.item(StatusIDs.watchdogFailures, g, "Failures", src,
                                f["failures"].flatMap { Double($0) }.map { .number($0) }
                                    ?? .unavailable("malformed failures")))
            items.append(m.item(StatusIDs.watchdogLastFailure, g, "Last failure", src,
                                f["last-failure"].map { .text($0) }
                                    ?? .unavailable("malformed last-failure")))
        case .missing:
            for (id, t) in [(StatusIDs.watchdogMode, "Mode"), (StatusIDs.watchdogFailures, "Failures"),
                            (StatusIDs.watchdogLastFailure, "Last failure")] {
                items.append(m.item(id, g, t, src, .unavailable("kern.bigsurf_watchdog is absent: BigSurfWatchdog is not loaded")))
            }
        case .failed(let e):
            for (id, t) in [(StatusIDs.watchdogMode, "Mode"), (StatusIDs.watchdogFailures, "Failures"),
                            (StatusIDs.watchdogLastFailure, "Last failure")] {
                items.append(m.item(id, g, t, src, .unavailable("sysctl failed: errno \(e)")))
            }
        }
        let diskSrc = "kern.bigsurf_watchdog.disk (BigSurfWatchdog.cpp)"
        switch system.sysctlText("kern.bigsurf_watchdog.disk") {
        case .text(let text): items.append(m.item(StatusIDs.watchdogDisk, g, "Disks", diskSrc,
                                                  text.isEmpty ? .unavailable("empty") : .text(text)))
        case .missing: items.append(m.item(StatusIDs.watchdogDisk, g, "Disks", diskSrc,
                                           .unavailable("kern.bigsurf_watchdog.disk is absent")))
        case .failed(let e): items.append(m.item(StatusIDs.watchdogDisk, g, "Disks", diskSrc,
                                                 .unavailable("sysctl failed: errno \(e)")))
        }
        return items
    }

    // MARK: network (BE201 Wi-Fi 7 & Bluetooth + Flex keyboard transport)

    private func networkItems(_ m: Maker) -> [StatusItem] {
        let g = StatusGroup.network
        var items: [StatusItem] = []

        let wifiSrc = "BigSurfWiFi IOLinkStatus, LinkMode, LinkWidthMHz, TxRateKbps, RxRateKbps (kexts/BigSurfWiFi/src/ItlMld.cpp)"
        let wifiPsSrc = "BigSurfWiFi FirmwarePowerSave (kexts/BigSurfWiFi/src/ItlMld.cpp publishPowerSave)"
        if let wifi = first(Self.wifiClass) {
            let linkRaw = wifi.property("IOLinkStatus")
            let linkFlags = Value.number(linkRaw).map { Int($0) }
            // IONetworkController kIONetworkLinkValid = 1, kIONetworkLinkActive = 2; when IOLinkStatus is absent
            // in a partial fixture, treat negotiated LinkMode with positive rate as associated.
            let mode = wifi.property("LinkMode") as? String
            let widthMHz = Value.number(wifi.property("LinkWidthMHz")).map { Int($0) }
            let txKbps = Value.number(wifi.property("TxRateKbps"))
            let rxKbps = Value.number(wifi.property("RxRateKbps"))
            let associated: Bool
            if let flags = linkFlags {
                associated = (flags & 3) == 3
            } else {
                associated = mode != nil && ((txKbps ?? 0) > 0 || (rxKbps ?? 0) > 0)
            }

            let txMbps = txKbps.map { ($0 / 100.0).rounded() / 10.0 }
            let rxMbps = rxKbps.map { ($0 / 100.0).rounded() / 10.0 }

            if linkRaw != nil && linkFlags == nil {
                let why = "malformed IOLinkStatus"
                items.append(m.item(StatusIDs.networkWifi, g, "Wi-Fi", wifiSrc, .unavailable(why)))
                items.append(m.item(StatusIDs.networkWifiTxMbps, g, "Wi-Fi TX rate", unit: "Mbps", wifiSrc, .unavailable(why)))
                items.append(m.item(StatusIDs.networkWifiRxMbps, g, "Wi-Fi RX rate", unit: "Mbps", wifiSrc, .unavailable(why)))
            } else if !associated {
                items.append(m.item(StatusIDs.networkWifi, g, "Wi-Fi", wifiSrc, .text("disconnected")))
                items.append(m.item(StatusIDs.networkWifiTxMbps, g, "Wi-Fi TX rate", unit: "Mbps", wifiSrc,
                                    .unavailable("Wi-Fi is not associated")))
                items.append(m.item(StatusIDs.networkWifiRxMbps, g, "Wi-Fi RX rate", unit: "Mbps", wifiSrc,
                                    .unavailable("Wi-Fi is not associated")))
            } else {
                var parts = ["connected"]
                if let mode, !mode.isEmpty {
                    if let widthMHz, widthMHz > 0 {
                        parts.append("\(mode) \(widthMHz) MHz")
                    } else {
                        parts.append(mode)
                    }
                }
                if let txMbps, let rxMbps {
                    parts.append(String(format: "TX %.1f / RX %.1f Mbps", txMbps, rxMbps))
                } else if let txMbps {
                    parts.append(String(format: "TX %.1f Mbps", txMbps))
                } else if let rxMbps {
                    parts.append(String(format: "RX %.1f Mbps", rxMbps))
                }
                items.append(m.item(StatusIDs.networkWifi, g, "Wi-Fi", wifiSrc, .text(parts.joined(separator: ", "))))
                items.append(m.item(StatusIDs.networkWifiTxMbps, g, "Wi-Fi TX rate", unit: "Mbps", wifiSrc,
                                    txMbps.map { .number($0) } ?? .unavailable("TxRateKbps absent")))
                items.append(m.item(StatusIDs.networkWifiRxMbps, g, "Wi-Fi RX rate", unit: "Mbps", wifiSrc,
                                    rxMbps.map { .number($0) } ?? .unavailable("RxRateKbps absent")))
            }

            if let ps = wifi.property("FirmwarePowerSave") as? String, !ps.isEmpty {
                items.append(m.item(StatusIDs.networkWifiPowerSave, g, "Wi-Fi power save", wifiPsSrc, .text(ps)))
            } else {
                items.append(m.item(StatusIDs.networkWifiPowerSave, g, "Wi-Fi power save", wifiPsSrc,
                                    .unavailable("FirmwarePowerSave absent")))
            }
        } else {
            let why = absent(Self.wifiClass)
            items.append(m.item(StatusIDs.networkWifi, g, "Wi-Fi", wifiSrc, .unavailable(why)))
            items.append(m.item(StatusIDs.networkWifiTxMbps, g, "Wi-Fi TX rate", unit: "Mbps", wifiSrc, .unavailable(why)))
            items.append(m.item(StatusIDs.networkWifiRxMbps, g, "Wi-Fi RX rate", unit: "Mbps", wifiSrc, .unavailable(why)))
            items.append(m.item(StatusIDs.networkWifiPowerSave, g, "Wi-Fi power save", wifiPsSrc, .unavailable(why)))
        }

        // Bluetooth controller (BigSurfBluetooth / MldTransport CNVi peer) + Flex keyboard Wired UART vs BLE route.
        let btSrc = "BigSurfBluetooth / MldTransport LastStage, FirmwarePowerState (kexts/BigSurfBluetooth/Controller.cpp) "
            + "and SurfaceSerialHubDriver / FlexKeyboardHIDEventDriver"
        items.append(m.item(StatusIDs.networkBluetooth, g, "Bluetooth", btSrc, bluetoothReading()))
        return items
    }

    private func bluetoothReading() -> Reading {
        let bt = first(Self.btClass)
        let mld = first(Self.mldTransportClass)
        let stage = (bt?.property("LastStage") as? String)
            ?? (mld?.property("LastStage") as? String)
            ?? (mld?.property("Stage") as? String)
        let power = (bt?.property("FirmwarePowerState") as? String)
            ?? (mld?.property("FirmwarePowerState") as? String)

        guard stage != nil || power != nil else {
            if bt != nil || mld != nil {
                return .unavailable("BigSurfBluetooth is not present (enable with bigsurfbt=1)")
            }
            return .unavailable(absent(Self.mldTransportClass))
        }
        var summary: String
        switch (stage, power) {
        case (let s?, let p?) where !s.isEmpty && !p.isEmpty: summary = "\(s) (\(p))"
        case (let s?, _) where !s.isEmpty: summary = s
        case (_, let p?) where !p.isEmpty: summary = p
        default: return .unavailable("malformed LastStage or FirmwarePowerState")
        }
        if let flex = flexTransportState() {
            summary += ", " + flex
        }
        return .text(summary)
    }

    /// Surface Pro Flex Keyboard (045e:0c8b) route: Wired UART while docked on the SAM spine,
    /// BLE while `FlexKeyboardHIDEventDriver` is active with the spine detached, or nil for non-Flex covers.
    private func flexTransportState() -> String? {
        let attached = first(Self.hubClass).flatMap { Value.flag($0.property("TypeCoverConnected")) }
        let product = first(Self.nubClass).flatMap { Value.number($0.property("HIDIdentityKeyboardProduct")).map { Int($0) } }
        let bleActive = !all(Self.flexClass).isEmpty
        if attached == true && product == 0x0c8b {
            return "Flex Wired UART"
        }
        if bleActive {
            return "Flex BLE"
        }
        if attached == false && product == 0x0c8b {
            return "Flex detached"
        }
        return nil
    }

    // MARK: kit and fallbacks

    private func kitItems(_ m: Maker) -> [StatusItem] {
        let g = StatusGroup.kit
        var items: [StatusItem] = []
        let ocName = Self.openCoreGUID + ":opencore-version"
        items.append(m.item(StatusIDs.kitOpenCore, g, "OpenCore", "NVRAM \(ocName) (ExposeSensitiveData 6, tools/build-efi.py)",
                            system.nvram(ocName).map { .text($0) } ?? .unavailable("opencore-version is not in NVRAM")))
        items.append(m.item(StatusIDs.kitBootArgs, g, "Boot arguments", "NVRAM boot-args",
                            system.nvram("boot-args").map { .text($0.isEmpty ? "(none)" : $0) } ?? .unavailable("boot-args is not set")))
        let src = "record " + recordPath + " (tools/surface.py install)"
        let ids = [StatusIDs.kitInstalled] + (1...4).map { "kit.fallback.\($0)" }
        let titles = ["Installed kit"] + (1...4).map { "Fallback \($0)" }
        switch Value.record(system.file(recordPath, limit: Self.recordLimit)) {
        case .no(let why):
            for (id, t) in zip(ids, titles) { items.append(m.item(id, g, t, src, .unavailable(why))) }
        case .ok(let r):
            items.append(m.item(ids[0], g, titles[0], src, .text(r.installed + " (recorded " + r.written + ")")))
            for slot in 1...4 {
                items.append(m.item(ids[slot], g, titles[slot], src,
                                    r.fallbacks[slot].map { .text($0) } ?? .unavailable("slot \(slot) is empty in the record")))
            }
        }
        return items
    }
}
