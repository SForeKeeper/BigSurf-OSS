// SPDX-License-Identifier: BSD-3-Clause
// Status pane collectors: the real StatusCollector and AceServer against
// FakeBus driver instances and FakeSystem sysctls, NVRAM and record file.
import Foundation
import XPC

struct StatusRig {
    let collector: StatusCollector
    let bus: FakeBus
    let system: FakeSystem
    let scheduler: FakeScheduler
    let queue: DispatchQueue
    func flush() { queue.sync {} }
    func item(_ id: String) -> StatusItem { collector.report().item(id) ?? StatusItem(id: id, group: .kit, title: "missing", source: "", sampled: 0) }
}

func makeStatusRig(system: FakeSystem = FakeSystem(), bus: FakeBus = FakeBus()) -> StatusRig {
    let queue = DispatchQueue(label: "status-test")
    let scheduler = FakeScheduler()
    let c = StatusCollector(bus: bus, system: system, queue: queue, scheduler: scheduler)
    c.start()
    return StatusRig(collector: c, bus: bus, system: system, scheduler: scheduler, queue: queue)
}

/// Every driver of a running Surface, published as IOKit first-match delivers them.
@discardableResult
func publishSurface(_ r: StatusRig) -> FakeService {
    let samService = FakeService(registryID: 0x100, properties: ["Telemetry": StatusFixture.telemetry()])
    r.bus.publish("SAMTelemetry", samService)
    r.bus.publish("SAMPowerSource", StatusFixture.powerSource(id: 0x101))
    r.bus.publish("SurfaceSerialHubDriver", StatusFixture.hub(id: 0x102))
    r.bus.publish("SurfaceHIDNub", StatusFixture.nub(id: 0x103))
    r.bus.publish("SurfaceHIDDevice", StatusFixture.keyboard(id: 0x104))
    r.bus.publish("BigSurfIntelFramebuffer", StatusFixture.panel(id: 0x105))
    r.bus.publish("BigSurfAccel", FakeService(registryID: 0x106, properties: [
        "PerformanceStatistics": ["Device Utilization %": NSNumber(value: 37), "textureCount": NSNumber(value: 12)]]))
    r.flush()
    return samService
}

func testStatusAllSources() {
    let r = makeStatusRig(system: StatusFixture.system())
    publishSurface(r)
    let report = r.collector.report()
    check(report.items.allSatisfy { $0.sampled == r.system.clock && !$0.source.isEmpty }, "every item has its time and source")
    check(Set(report.items.map { $0.id }).count == report.items.count, "item ids are unique")
    check(Set(report.items.map { $0.group }) == Set(StatusGroup.allCases), "every group is listed")
    func n(_ id: String) -> Double? { report.item(id)?.number }
    func t(_ id: String) -> String? { report.item(id)?.text }
    check(n("battery.charge") == 81 && report.item("battery.charge")?.unit == "%", "charge from CurrentCapacity/MaxCapacity")
    check(t("battery.state") == "on AC, not charging" && n("battery.cycles") == 112, "charging state and cycles")
    check(n("battery.design") == 53000 && report.item("battery.design")?.unit == "mWh" && n("battery.full") == 47700,
          "capacities in the battery's own unit")
    check(n("battery.health") == 90 && t("battery.charge-limit") == "holding at the firmware limit", "health and charge limit bit")
    check(n("temperature.sam.1") == 41.25 && report.item("temperature.sam.2")?.unit == "°C", "SAM sensors in °C")
    check(n("gpu.usage") == 37 && report.item("gpu.usage")?.unit == "%", "GPU usage from PerformanceStatistics")
    check(report.item("temperature.fan")?.unavailable?.contains("BigSurfPollFanRPM") == true, "fan polling off is said")
    check(n("temperature.cpu-package") == 52 && report.item("temperature.cpu-package")!.source.contains("temp_c"),
          "CPU package from kern.bigsurf_power.status")
    check(t("cover.connection") == "attached" && t("cover.identity") == "Type Cover (045e:09ae)" && n("cover.parked") == 0,
          "cover connection, identity and parked covers")
    check(t("cover.fn-lock") == "off" && t("cover.posture") == "state 3", "Fn lock and posture")
    check(t(StatusIDs.fnKey) == "not pressed yet", "Fn declared, not pressed since the cover started")
    check(t("display.panel.resolution") == "2880 × 1920" && n("display.panel.refresh") == 120
          && report.item("display.panel.refresh")?.display == "120.00 Hz", "panel mode and refresh")
    check(t("display.panel.mode") == "1 of 3" && t("display.panel.format") == "XR24" && t("display.panel.head") == "bound",
          "mode index, format and head state")
    check(t("power.engine") == "dynamic, balanced" && t("power.cap") == "armed (trip 95 °C, release 90 °C)"
          && n("power.trips") == 2 && n("power.losses") == 0 && t("power.boost") == "off", "power engine fields")
    check(t("power.scheduler") == "enable off, daemon none, builtin policy balanced",
          "scheduler: the policy's mode, not the kext's mode=hook")
    check(t("watchdog.mode") == "armed, timeout 60s" && n("watchdog.failures") == 1 && t("watchdog.last-failure") == "net/60(400s)",
          "watchdog fields, quoted status text skipped")
    check(t("watchdog.disk")?.hasPrefix("disk0 ops still 0s") == true, "disk line")
    check(t("kit.opencore") == "REL-110-2026-10-01" && t("kit.boot-args") == "-v keepsyms=1", "NVRAM readouts")
    check(t("kit.installed")?.hasPrefix("display-fb-kit-257, 20261114T080000") == true
          && t("kit.fallback.1") == "2026-11-13 21:00 display-fb-kit-256"
          && report.item("kit.fallback.3")?.unavailable == "slot 3 is empty in the record", "kit and fallbacks from the record")
    check(report.item("network.wifi")?.unavailable == "BigSurfWiFi is not present"
          && report.item("network.bluetooth")?.unavailable == "MldTransport is not present",
          "absent Wi-Fi and Bluetooth classes say why they are unavailable")
    check(n(StatusIDs.temperatureHeadroomC) == 43, "95 °C minus 52 °C package temperature")
    check(t(StatusIDs.schedRoute) == "installed (H1 H2 H3)", "scheduler route from kern.bigsurf_sched.status")

    // A head framebuffer adds its own rows.
    let t2: [UInt64] = [594_000_000, 3840, 4400, 4016, 4104, 2160, 2250, 2168, 2178, 3]
    r.bus.publish("BigSurfHeadFramebuffer", FakeService(registryID: 0x106, properties: [
        "BigSurfHeadSlot": NSNumber(value: 1), "BigSurfPanelTiming": t2.map { NSNumber(value: $0) },
        "BigSurfHeadDepth": "depth=1 format=L10R sets=2"]))
    r.flush()
    check(r.item("display.head1.refresh").number == 60 && r.item("display.head1.format").text == "L10R, depth 1",
          "head refresh and depth")
    // The package temperature falls back to the -bsp-telemetry registry readout.
    r.system.set("kern.bigsurf_power.status", .missing)
    r.system.root["BigSurfPowerPackage"] = "source=linux_x86_pkg_temp_intel_rapl apic=0 package_therm_raw=8 valid=1 celsius=47 prochot=0"
    check(r.item("temperature.cpu-package").number == 47 && r.item("temperature.cpu-package").source.contains("BigSurfPowerPackage"),
          "package temperature from BigSurfPowerPackage")
}

func testStatusMissing() {
    let r = makeStatusRig()
    let report = r.collector.report()
    check(report.items.allSatisfy { $0.unavailable != nil && !$0.available && $0.display == "Unavailable" },
          "with no driver loaded every item is unavailable")
    check(r.item("battery.charge").unavailable == "SAMPowerSource is not present", "missing class is named")
    check(r.item("gpu.usage").unavailable == "BigSurfAccel is not present", "no accelerator is said")
    check(r.item("power.engine").unavailable!.contains("bsp-engine=0"), "missing power sysctl names its boot-arg")
    check(r.item("power.scheduler").unavailable!.contains("BigSurfSched is not loaded"), "missing scheduler kext")
    check(r.item("temperature.cpu-package").unavailable!.contains("-bsp-telemetry"), "no package source")
    check(r.item("watchdog.mode").unavailable!.contains("BigSurfWatchdog is not loaded"), "missing watchdog")
    check(r.item("kit.installed").unavailable!.contains("esp-record.json"), "the missing record names its path")
    check(r.item("display").unavailable == "no BigSurf framebuffer is present", "no framebuffer")

    // One driver missing does not take the others' items with it.
    r.bus.publish("SAMTelemetry", FakeService(registryID: 0x200, properties: ["Telemetry": StatusFixture.telemetry()]))
    r.flush()
    check(r.item("battery.charge").unavailable == "SAMPowerSource is not present" && r.item("battery.design").number == 53000,
          "telemetry items without the power source")
    check(r.item("cover.connection").unavailable == "SurfaceSerialHubDriver is not present" && r.item("cover.posture").text == "state 3",
          "posture without the hub")
    // Transport down: SAMTelemetry removes Telemetry (SAMTelemetry.cpp:120).
    let sam2 = FakeService(registryID: 0x201, properties: [:])
    r.bus.terminate("SAMTelemetry", 0x200); r.bus.publish("SAMTelemetry", sam2); r.flush()
    check(r.item("battery.design").unavailable!.contains("transport is down"), "no Telemetry while the transport is down")
    // Parked keyboard only: no active cover keyboard.
    r.bus.publish("SurfaceHIDDevice", FakeService(registryID: 0x202, properties: ["KeyboardFnDeclared": true, "TypeCoverParked": true]))
    r.flush()
    check(r.item("cover.fn-lock").unavailable == "no active cover keyboard", "a parked keyboard is not the active one")
    // A cover without Fn lock, and one that has not reported it yet.
    let flex = FakeService(registryID: 0x203, properties: ["KeyboardFnDeclared": true, "KeyboardFnLockDeclared": false])
    r.bus.publish("SurfaceHIDDevice", flex); r.flush()
    check(r.item("cover.fn-lock").unavailable!.contains("declares no Fn lock"), "Fn lock not declared")
    flex.publish("KeyboardFnLockDeclared", true)
    check(r.item("cover.fn-lock").unavailable!.contains("not reported"), "Fn lock not reported yet")
    // the Fn key counts as reported after the first press.
    check(r.item(StatusIDs.fnKey).unavailable!.contains("KeyboardFnPresses"), "no press count published")
    flex.publish("KeyboardFnPresses", NSNumber(value: 0))
    check(r.item(StatusIDs.fnKey).text == "not pressed yet", "Fn not pressed yet")
    flex.publish("KeyboardFnPresses", NSNumber(value: 1))
    check(r.item(StatusIDs.fnKey).text == "reported", "Fn reported after one press")
    flex.publish("KeyboardFnDeclared", false)
    check(r.item(StatusIDs.fnKey).unavailable!.contains("declares no Fn input"), "a cover without Fn")

    // A bus that cannot install watches says so per class.
    let bus = FakeBus(); bus.refuseWatch = true
    let refused = makeStatusRig(bus: bus)
    check(refused.item("battery.charge").unavailable == "aced cannot watch SAMPowerSource", "watch failure is reported")
}

func testStatusMalformed() {
    let r = makeStatusRig(system: StatusFixture.system())
    let sam = publishSurface(r)
    sam.publish("Telemetry", "not a dictionary")
    check(r.item("battery.design").unavailable == "malformed Telemetry: not a dictionary"
          && r.item("temperature.sam").unavailable == "malformed Telemetry: not a dictionary", "malformed Telemetry")
    check(r.item("battery.charge").number == 81 && r.item("display.panel.refresh").number == 120, "other sources unaffected")
    sam.publish("Telemetry", StatusFixture.telemetry(milliCelsius: ["oops", "-1500"]))
    check(r.item("temperature.sam.1").unavailable == "malformed MilliCelsius" && r.item("temperature.sam.2").number == -1.5,
          "a bad sensor value does not hide the others; negatives kept")
    var t = StatusFixture.telemetry(); t["CapacityUnit"] = "Wh"
    sam.publish("Telemetry", t)
    check(r.item("battery.health").unavailable == "malformed CapacityUnit", "unknown capacity unit")
    t = StatusFixture.telemetry(); t["InformationValid"] = false; t["DesignCapacity"] = nil
    sam.publish("Telemetry", t)
    check(r.item("battery.design").unavailable!.contains("InformationValid false") && r.item("battery.charge-limit").text != nil,
          "failed information read leaves the status bits")
    t = StatusFixture.telemetry(); t["StateBits"] = nil
    sam.publish("Telemetry", t)
    check(r.item("battery.charge-limit").unavailable == "StateBits unknown", "unknown state bits (known() omits Unknown)")

    let ps = StatusFixture.powerSource(id: 0x300)
    r.bus.terminate("SAMPowerSource", 0x101); r.bus.publish("SAMPowerSource", ps); r.flush()
    ps.publish("CurrentCapacity", true)
    check(r.item("battery.charge").unavailable == "malformed CurrentCapacity or MaxCapacity", "a boolean is not a number")
    ps.publish("CurrentCapacity", NSNumber(value: 0)); ps.publish("MaxCapacity", NSNumber(value: 0))
    check(r.item("battery.charge").unavailable == "MaxCapacity is 0", "zero maximum")
    ps.publish("SampleValid", false)
    check(r.item("battery.cycles").unavailable == "SAM battery data unavailable (SampleValid false)", "invalid sample")
    ps.publish("SampleValid", NSNumber(value: 1))
    check(r.item("battery.cycles").unavailable == "malformed SampleValid", "SampleValid must be a boolean")

    let panel = StatusFixture.panel(id: 0x301)
    r.bus.terminate("BigSurfIntelFramebuffer", 0x105); r.bus.publish("BigSurfIntelFramebuffer", panel); r.flush()
    panel.publish("BigSurfPanelTiming", [NSNumber(value: 1), NSNumber(value: 2)])
    check(r.item("display.panel.refresh").unavailable == "malformed BigSurfPanelTiming", "short timing array")
    panel.publish("BigSurfPanelTiming", [0, 2880, 3040, 0, 0, 1920, 1970, 0, 0, 0].map { NSNumber(value: $0) })
    check(r.item("display.panel.resolution").unavailable == "malformed BigSurfPanelTiming", "zero pixel clock")
    panel.publish("BigSurfPanelTiming", nil)
    check(r.item("display.panel.refresh").unavailable!.contains("no current KMS mode"), "unbound head")
    check(r.item("display.panel.mode").text == "1 of 3", "mode index survives an unbound timing")

    r.system.set("kern.bigsurf_sched.status", .text("mode=hook enable=off policy=none daemon=connected"))
    check(r.item("power.scheduler").text == "enable off, daemon connected", "no policy published yet")
    r.system.set("kern.bigsurf_sched.status", .text("mode=hook route=not-installed (guard record absent or malformed) "
        + "enable=off (last request: unchanged) self-off=0 guard=absent (bigsurf-sched guard reset writes clean:0) "
        + "policy=builtin gen=0 mode=performance daemon=none acting=no"))
    check(r.item("power.scheduler").text == "off: its boot guard is not armed (no record; python3 -I tools/bigsurf.py "
          + "install sched, then reboot); enable off, daemon none, builtin policy performance", "guard without a record")
    r.system.set("kern.bigsurf_sched.status", .text("mode=hook enable=off guard=held at-boot=clean:2 now=clean:2 "
        + "policy=none daemon=none"))
    check(r.item("power.scheduler").text!.hasPrefix("off: its boot guard is held"), "held guard")
    r.system.set("kern.bigsurf_sched.status", .text("mode=hook route=installed"))
    check(r.item("power.scheduler").unavailable == "malformed kern.bigsurf_sched.status", "scheduler status without its fields")
    r.system.set("kern.bigsurf_power.status", .text("garbage"))
    check(r.item("power.engine").unavailable == "malformed kern.bigsurf_power.status"
          && r.item("temperature.cpu-package").unavailable == "malformed kern.bigsurf_power.status", "malformed power status")
    r.system.set("kern.bigsurf_power.status", .text(StatusFixture.powerStatus.replacingOccurrences(of: "temp_valid=1", with: "temp_valid=0")))
    check(r.item("temperature.cpu-package").unavailable!.contains("invalid") && r.item("power.engine").text != nil,
          "invalid package read")
    r.system.set("kern.bigsurf_watchdog.status", .failed(EPERM))
    check(r.item("watchdog.failures").unavailable == "sysctl failed: errno \(EPERM)" && r.item("watchdog.disk").text != nil,
          "a failing sysctl is reported alone")
    r.system.files[StatusCollector.recordPath] = Data("{".utf8)
    check(r.item("kit.fallback.2").unavailable == "malformed ESP record" && r.item("kit.opencore").text != nil, "malformed record")
    r.system.files[StatusCollector.recordPath] = Data(#"{"schema": 2}"#.utf8)
    check(r.item("kit.installed").unavailable == "ESP record schema is not 1", "newer record schema")
    r.system.files[StatusCollector.recordPath] = Data(#"{"schema":1,"written":"x","installed":{"kit":"k"},"fallbacks":[{"slot":5,"label":"l"}]}"#.utf8)
    check(r.item("kit.installed").unavailable == "malformed ESP record fallback entry", "fallback slot out of range")
}

func testStatusWatch() {
    let r = makeStatusRig(system: StatusFixture.system())
    publishSurface(r)
    let reads = r.system.sysctlReads
    r.scheduler.runDue(on: r.queue)
    check(r.scheduler.delays.isEmpty && r.system.sysctlReads == reads, "nothing is collected while nobody watches")

    let got = Box<[StatusReport]>([])
    let (token, first) = r.collector.watch { got.value.append($0) }
    check(first.item("battery.design")?.number == 53000, "watch returns a fresh report")
    check(r.scheduler.delays == [StatusCollector.interval], "a watcher starts the slow timer")
    let (second, _) = r.collector.watch { _ in }
    check(r.scheduler.delays == [StatusCollector.interval], "a second watcher shares the timer")
    r.system.clock += 5
    r.scheduler.runDue(on: r.queue)
    check(got.value.count == 1 && got.value[0].collected == r.system.clock, "one report per tick, timestamped")
    check(r.scheduler.delays == [StatusCollector.interval], "the timer rearms")

    // The driver goes away while watched: one push with its items unavailable.
    r.bus.terminate("SAMTelemetry", 0x100); r.flush(); r.flush()
    check(got.value.count == 2 && got.value[1].item("battery.design")?.unavailable == "SAMTelemetry is not present"
          && got.value[1].item("battery.charge")?.number == 81, "departure pushes a report; other drivers unaffected")
    // One burst: both notifications are on the queue before it runs either
    // (changed() coalesces only what is already queued). Published from the
    // test thread one after the other, the queue could run the first arrival
    // and its push before the second was queued: two bursts, two pushes, which
    // is the collector's correct behaviour and made this check fail 4 in 40.
    r.queue.sync {
        r.bus.publish("SAMTelemetry", FakeService(registryID: 0x110, properties: ["Telemetry": StatusFixture.telemetry()]))
        r.bus.publish("SAMPowerSource", StatusFixture.powerSource(id: 0x111))
    }
    r.flush(); r.flush()
    check(got.value.count == 3 && got.value[2].item("battery.design")?.number == 53000, "a burst of arrivals pushes once")

    r.collector.unwatch(token); r.collector.unwatch(second); r.flush()
    check(r.collector.watcherCount == 0, "both watchers gone")
    let readsAfter = r.system.sysctlReads
    r.scheduler.runDue(on: r.queue)
    check(r.scheduler.delays.isEmpty && got.value.count == 3 && r.system.sysctlReads == readsAfter,
          "the last unwatch stops collection")
    r.bus.terminate("SAMTelemetry", 0x110); r.flush(); r.flush()
    check(got.value.count == 3 && r.system.sysctlReads == readsAfter, "no push without watchers")
}

func testStatusXPC(_ root: String) {
    let me = getuid()
    let console = FakeConsole(me)
    let rig = makeRig(root)
    let system = StatusFixture.system()
    let scheduler = FakeScheduler()
    let collector = StatusCollector(bus: rig.bus, system: system, queue: rig.engine.queue, scheduler: scheduler)
    collector.start()
    let listener = AceServer.anonymousListener()
    let server = AceServer(engine: rig.engine, status: collector, authorizer: Authorizer(console: console), listener: listener)
    server.start()
    let endpoint = xpc_endpoint_create(listener)
    rig.bus.publish("SAMTelemetry", FakeService(registryID: 0x400, properties: ["Telemetry": StatusFixture.telemetry()]))
    rig.flush()

    let client = AceClient(endpoint: endpoint, expectedServerUid: me)
    let reports = Box<[StatusReport]>([])
    let got = DispatchSemaphore(value: 0)
    client.start(onEvent: { e in if let s = e.status { reports.value.append(s); got.signal() } })
    guard case .success(let once) = client.sendSync(Request(op: .status)) else { return check(false, "status over XPC") }
    check(once.status?.item("battery.design")?.number == 53000 && collector.watcherCount == 0, "status reads once, no watch")
    guard case .success(let w) = client.sendSync(Request(op: .watchStatus)) else { return check(false, "watchStatus") }
    check(w.status != nil && collector.watcherCount == 1, "watchStatus replies with a report and watches")
    _ = client.sendSync(Request(op: .watchStatus))
    check(collector.watcherCount == 1, "a repeated watchStatus keeps one watch")
    scheduler.runDue(on: rig.engine.queue)
    check(got.wait(timeout: .now() + 5) == .success && reports.value.last?.item("battery.design")?.number == 53000, "tick event")
    rig.bus.terminate("SAMTelemetry", 0x400); rig.flush(); rig.flush()
    check(got.wait(timeout: .now() + 5) == .success
          && reports.value.last?.item("battery.design")?.unavailable == "SAMTelemetry is not present", "departure event")
    guard case .success = client.sendSync(Request(op: .unwatchStatus)) else { return check(false, "unwatchStatus") }
    rig.flush()
    check(collector.watcherCount == 0, "unwatchStatus ends the watch")

    // A peer that closes while watching is unwatched.
    let other = AceClient(endpoint: endpoint, expectedServerUid: me)
    _ = other.sendSync(Request(op: .watchStatus))
    check(collector.watcherCount == 1, "second peer watches")
    other.cancel()
    var waited = 0
    while collector.watcherCount != 0 && waited < 50 { usleep(100_000); waited += 1 }
    check(collector.watcherCount == 0, "a closed peer's watch is dropped")

    // Another user at the console is denied the status too.
    console.set(me + 1)
    let denied = AceClient(endpoint: endpoint, expectedServerUid: me)
    if case .failure(let e) = denied.sendSync(Request(op: .status)) { check(e.code == .denied, "status needs the console user") }
    else { check(false, "status read by another user") }
    console.set(me)

    // A server without a collector answers unavailable.
    let bare = AceServer.anonymousListener()
    let bareServer = AceServer(engine: rig.engine, authorizer: Authorizer(console: console), listener: bare)
    bareServer.start()
    let bareClient = AceClient(endpoint: xpc_endpoint_create(bare), expectedServerUid: me)
    if case .failure(let e) = bareClient.sendSync(Request(op: .status)) { check(e.code == .unavailable, "no collector") }
    else { check(false, "status without a collector") }
    withExtendedLifetime((server, bareServer)) {}
}

// Per-domain RAPL power from 32-bit wrapping counters in kern.bigsurf_sched.energy,
// with first-tick fallback to kern.bigsurf_power.energy.
func testDomainPowerAndWrapAround() {
    let sys = StatusFixture.system()
    sys.set(Value.drawOID, .text(
        "unit_ok=1 unit_raw=a0e03 esu=14 generation=2 interval_ms=1000 age_ms=200 "
        + "pkg=counting pkg_raw=1000 pkg_mw=4500 psys=counting psys_raw=2000 psys_mw=8200"
    ))
    sys.set("kern.bigsurf_sched.energy", .text(
        "time_ns=1000000000 msr606=0xa0e03 msr611=0xffffff00 msr639=0xfffffe00 msr641=0xffffff80 msr64d=0xfffffc00"
    ))
    let r = makeStatusRig(system: sys)
    publishSurface(r)

    // First tick: no delta on kern.bigsurf_sched.energy yet, so pkg and psys fall back to kern.bigsurf_power.energy.
    let first = r.collector.report()
    check(first.item(StatusIDs.powerPkgW)?.number == 4.5 && first.item(StatusIDs.powerPsysW)?.number == 8.2,
          "first tick falls back to kern.bigsurf_power.energy for pkg and psys")
    check(first.item(StatusIDs.powerPp0W)?.unavailable?.hasPrefix("priming") == true
          && first.item(StatusIDs.powerPp1W)?.unavailable?.hasPrefix("priming") == true
          && first.item(StatusIDs.powerSocRestW)?.unavailable?.hasPrefix("priming") == true,
          "first tick primes PP0, PP1 and SoC rest")

    // Second tick 1.0 s later across 32-bit wrap-around on all four MSRs (ESU=14: 16384 counts = 1.00 W over 1 s).
    // pkg delta:  0x0000fefe + 0x102 -> let's wrap cleanly:
    //   pkg:  0xffffff00 -> 0x00017f00 => delta = 0x18000 = 98304 counts = 6.00 W
    //   pp0:  0xfffffe00 -> 0x0000be00 => delta = 0x0c000 = 49152 counts = 3.00 W
    //   pp1:  0xffffff80 -> 0x00005f80 => delta = 0x06000 = 24576 counts = 1.50 W
    //   soc:  max(0, 6.00 - 3.00 - 1.50) = 1.50 W
    //   psys: 0xfffffc00 -> 0x00023c00 => delta = 0x24000 = 147456 counts = 9.00 W
    sys.set("kern.bigsurf_sched.energy", .text(
        "time_ns=2000000000 msr606=0xa0e03 msr611=0x17f00 msr639=0xbe00 msr641=0x5f80 msr64d=0x23c00"
    ))
    check(r.item(StatusIDs.powerPkgW).number == 6.0, "32-bit wrap-safe msr611 package power")
    check(r.item(StatusIDs.powerPp0W).number == 3.0, "32-bit wrap-safe msr639 PP0 power")
    check(r.item(StatusIDs.powerPp1W).number == 1.5, "32-bit wrap-safe msr641 PP1 power")
    check(r.item(StatusIDs.powerSocRestW).number == 1.5, "SoC rest = pkg - pp0 - pp1 (repeated report at same timestamp preserved)")
    check(r.item(StatusIDs.powerPsysW).number == 9.0, "32-bit wrap-safe msr64d PSys power")

    // MSR fault resets tracker and falls back cleanly.
    sys.set("kern.bigsurf_sched.energy", .text("time_ns=3000000000 fault"))
    check(r.item(StatusIDs.powerPp0W).unavailable?.contains("faulted") == true
          && r.item(StatusIDs.powerPkgW).number == 4.5,
          "MSR fault reports PP0 unavailable and falls back to kern.bigsurf_power.energy for pkg")
}

// Runtime standby control and last interval report: everyday status, interval counts,
// 0.929 W RAPL draw, and Lunar Lake base_ratio-scaled PC2/PC6/PC10 percentages.
func testStandbyAndPackageCStates() {
    let sys = StatusFixture.system()
    sys.set("kern.bigsurf_power.standby_control", .text(
        "state=active armed=1 generation=3 interval=4 deadline_ns=0 max_interval_ms=0 passive_triggers=0x2 "
        + "report_sequence=4 runtime_deep_status=\"active: runtime C10 armed\" everyday=1 everyday_boot=1 "
        + "everyday_status=\"armed: waiting for display sleep\" everyday_intervals=4 everyday_failures=0 "
        + "everyday_last_failure=none everyday_failed_interval=0"
    ))
    sys.set("kern.bigsurf_power.standby_report", .text("report=none"))
    let r = makeStatusRig(system: sys)

    check(r.item(StatusIDs.standbyEverydayStatus).text == "armed: waiting for display sleep"
          && r.item(StatusIDs.standbyIntervals).number == 4
          && r.item(StatusIDs.standbyFailures).number == 0,
          "standby_control everyday status, intervals and failures")
    check(r.item(StatusIDs.standbyLastPkgW).unavailable?.contains("report=none") == true
          && r.item(StatusIDs.standbyLastPc10Pct).unavailable?.contains("report=none") == true,
          "report=none before first standby interval")

    // 65 s interval at 0.929 W (60,385,000 uJ / 65 s) with base_ratio=22 (2.2 GHz => 143,000,000,000 residency ticks):
    // PC2 = 14,300,000,000 (10.0%), PC6 = 35,750,000,000 (25.0%), PC10 = 75,790,000,000 (53.0%).
    sys.set("kern.bigsurf_power.standby_report", .text(
        "generation=3 interval=4 outcome=completed state=active entry_reason=display exit_reason=display wake=device failure=none "
        + "start_ns=10000000000 end_ns=75000000000 duration_ns=65000000000 deadline_ns=0 "
        + "pkg_c2_valid=1 pkg_c2_entry=100 pkg_c2_exit=14300000100 pkg_c2_delta=14300000000 "
        + "pkg_c6_valid=1 pkg_c6_entry=200 pkg_c6_exit=35750000200 pkg_c6_delta=35750000000 "
        + "pkg_c10_valid=1 pkg_c10_entry=300 pkg_c10_exit=75790000300 pkg_c10_delta=75790000000 "
        + "rapl_valid=1 rapl_esu=14 rapl_entry=10 rapl_exit=1000 rapl_delta=990 rapl_delta_uj=60385000 "
        + "pkg_tsc_delta=149760000000 base_ratio_valid=1 base_ratio=22"
    ))
    check(r.item(StatusIDs.standbyLastDurationS).number == 65.0, "65.0 s standby duration")
    check(r.item(StatusIDs.standbyLastPkgW).number == 0.929, "0.929 W standby package power")
    check(r.item(StatusIDs.standbyLastPc2Pct).number == 10.0
          && r.item(StatusIDs.standbyLastPc6Pct).number == 25.0
          && r.item(StatusIDs.standbyLastPc10Pct).number == 53.0,
          "PC2/PC6/PC10 percentages scaled by Lunar Lake base_ratio")
}

// Per-core load, clock, coretemp, cluster aggregates, thermal headroom, and scheduler binds.
func testCpuClustersThermalsAndScheduler() {
    let sys = StatusFixture.system()
    sys.set("kern.bigsurf_sched.status", .text(StatusFixture.schedStatus
        + " bind=armed binds=1420 clears=1418 (enforce=1400 stepped-down=10 terminate=8) dropped=0 outlived=0 pending=2 skip-busy=5 skip-full=0"))
    // 4 Lion Cove P-cores (0..3, base_mhz=2200, 50% load at 3600 MHz) and
    // 4 Skymont E-cores (4..7, base_mhz=2200, 25% load at 1800 MHz).
    for core in 0..<8 {
        let isP = core < 4
        sys.root["BigSurfPowerCPU\(core)"] = "apic=\(core * 2) type=\(isP ? "40" : "20") valid=1"
        let dMperf: UInt64 = isP ? 1_100_000_000 : 550_000_000
        let mhz = isP ? 3600 : 1800
        sys.root["BigSurfPowerSample\(core)"] = "raw_valid=1 interval_valid=1 topology_valid=1 online=1 generation=5 "
            + "apic=\(core * 2) delta_aperf=1800000000 delta_mperf=\(dMperf) delta_tsc=2304000000 interval_ns=1000000000 "
            + "linux_turbostat_busy_mhz_estimate=\(mhz) estimate_valid=1 base_mhz=2200 age_ms=150"
        let temp = isP ? (58 + core) : (46 + core - 4)   // hottest core = P3 at 61 °C (> pkg 52 °C)
        sys.root["BigSurfPowerThermal\(core)"] = "source=linux_coretemp apic=\(core * 2) read_ok=1 valid=1 celsius=\(temp) prochot=0 critical=0 power_limit=0"
    }
    let r = makeStatusRig(system: sys)
    let report = r.collector.report()
    check(report.item(StatusIDs.cpuPLoadPct)?.number == 50.0 && report.item(StatusIDs.cpuPMHz)?.number == 3600,
          "P-core cluster load and MHz")
    check(report.item(StatusIDs.cpuELoadPct)?.number == 25.0 && report.item(StatusIDs.cpuEMHz)?.number == 1800,
          "E-core cluster load and MHz")
    check(report.item(StatusIDs.cpuCoreLoadPct(0))?.number == 50.0
          && report.item(StatusIDs.cpuCoreMHz(4))?.number == 1800
          && report.item(StatusIDs.cpuCoreTempC(3))?.number == 61.0,
          "per-core load, clock and temperature")
    check(report.item(StatusIDs.temperatureCoreMax)?.number == 61.0
          && report.item(StatusIDs.temperatureHeadroomC)?.number == 34.0,
          "core-max 61 °C beats package 52 °C -> 95 - 61 = 34 °C headroom")
    check(report.item(StatusIDs.schedRoute)?.text == "installed (H1 H2 H3)"
          && report.item(StatusIDs.schedBinds)?.number == 1420,
          "scheduler route and bind count")
}

// Critical dark-standby MMIO guard, Xe2 GT0/GT1 MHz & RC6/MC6 wrap-around,
// BigSurfAccel per-engine stats, live VRR flip FPS wrap-around, and BigSurfXeDisplay VRR state.
func testXeGpuVrrAndDarkDisplayGuard() {
    let sys = StatusFixture.system()
    sys.uptime = 10_000_000_000
    sys.set("debug.bigsurfxe_gpu_power", .text(
        "level=2 reason=session power-guard=0 boost=100 boosted=0 boosts=1 boost-ms=10 boost-fail=0 hold=0\n"
        + "gt=0 media=0 slpc=1 state=1 ready=1 fallback=0 min=400 max=2050 act=1850 c=c0 rpn=400 rpe=950 rp0=2050 rpe-live=950 rc6=4294900000 limits=0x0\n"
        + "gt=1 media=1 slpc=1 state=1 ready=1 fallback=0 min=400 max=1200 act=0 c=c6 rpn=400 rpe=600 rp0=1200 rpe-live=600 mc6=4294800000 limits=0x0\n"
    ))
    sys.setBinary("debug.bigsurfxe_display_flip_heads", .data(StatusFixture.flipHeads(count0: 0xFFFF_FFD0)))

    let r = makeStatusRig(system: sys)
    publishSurface(r)
    r.bus.publish("BigSurfXe", FakeService(registryID: 0x500, properties: [
        "BigSurfXeDisplay": ["vrr-enable": NSNumber(value: 1), "vrr-floor-hz": NSNumber(value: 24)]
    ]))
    r.bus.terminate("BigSurfAccel", 0x106)
    r.bus.publish("BigSurfAccel", FakeService(registryID: 0x502, properties: [
        "PerformanceStatistics": [
            "Device Utilization %": NSNumber(value: 64),
            "Renderer Utilization %": NSNumber(value: 64),
            "Video Utilization %": NSNumber(value: 28),
            "Blitter Utilization %": NSNumber(value: 5),
            "Compute Utilization %": NSNumber(value: 12),
        ]
    ]))
    r.flush()

    // 1. With IODisplayWrangler absent: ZERO calls to debug.bigsurfxe_gpu_power or flip_heads.
    sys.resetSysctlCounts()
    _ = r.collector.report()
    check(sys.sysctlCount("debug.bigsurfxe_gpu_power") == 0
          && sys.sysctlCount("debug.bigsurfxe_display_flip_heads") == 0,
          "no GPU BAR0 or flip-head sysctl when IODisplayWrangler is absent")

    // 2. With IODisplayWrangler power states 0, 1, and 2 (< 3, dark standby): ZERO calls!
    let wrangler = StatusFixture.wrangler(id: 0x501, powerState: 1)
    r.bus.publish("IODisplayWrangler", wrangler)
    r.flush()
    sys.resetSysctlCounts()
    for darkState in [0, 1, 2] {
        wrangler.publish("IOPowerManagement", ["CurrentPowerState": NSNumber(value: darkState)])
        let darkReport = r.collector.report()
        check(darkReport.item(StatusIDs.gpuGt0MHz)?.unavailable?.contains("CurrentPowerState \(darkState)") == true
              && darkReport.item(StatusIDs.displayLiveFps)?.unavailable?.contains("CurrentPowerState \(darkState)") == true,
              "dark power state \(darkState) marks GT and live-fps unavailable")
    }
    check(sys.sysctlCount("debug.bigsurfxe_gpu_power") == 0
          && sys.sysctlCount("debug.bigsurfxe_display_flip_heads") == 0,
          "ZERO calls to debug.bigsurfxe_gpu_power and flip_heads across dark power states 0, 1, 2")

    // 3. Display lights up (CurrentPowerState = 4): first lit sample reads clocks & VRR and primes deltas.
    wrangler.publish("IOPowerManagement", ["CurrentPowerState": NSNumber(value: 4)])
    let lit1 = r.collector.report()
    check(sys.sysctlCount("debug.bigsurfxe_gpu_power") == 1
          && sys.sysctlCount("debug.bigsurfxe_display_flip_heads") == 1,
          "lit display reads gpu_power and flip_heads once per collection")
    check(lit1.item(StatusIDs.gpuGt0MHz)?.number == 1850
          && lit1.item(StatusIDs.gpuGt1MHz)?.number == 0
          && lit1.item(StatusIDs.gpuGt0Rc6Pct)?.unavailable?.hasPrefix("priming") == true
          && lit1.item(StatusIDs.displayLiveFps)?.unavailable?.hasPrefix("priming") == true,
          "first lit sample reports GT clocks and primes RC6 and FPS")
    check(lit1.item(StatusIDs.gpuUsage)?.number == 64
          && lit1.item(StatusIDs.gpuRenderUsage)?.number == 64
          && lit1.item(StatusIDs.gpuVideoUsage)?.number == 28
          && lit1.item(StatusIDs.gpuBlitUsage)?.number == 5
          && lit1.item(StatusIDs.gpuComputeUsage)?.number == 12,
          "PerformanceStatistics per-engine utilization keys")
    check(lit1.item(StatusIDs.displayVrrActive)?.text == "on (24–120 Hz)", "VRR active with 24 Hz floor")

    // 4. Second lit sample 1.0 s later across 32-bit wrap-around on rc6, mc6, and flip_heads slot 0:
    //    - gt0 rc6: 4294900000 + 390625 = 4295290625 => wraps mod 2^32 to 323329 (390625 * 1.28 us = 500,000 us = 50.0%)
    //    - gt1 mc6: 4294800000 + 703125 = 4295503125 => wraps mod 2^32 to 535829 (703125 * 1.28 us = 900,000 us = 90.0%)
    //    - flips0:  0xFFFF_FFD0 + 120   = 0x0000_0048 => 120.0 fps
    sys.uptime = 11_000_000_000
    let gt0Wrapped = UInt32(4_294_900_000) &+ 390_625
    let gt1Wrapped = UInt32(4_294_800_000) &+ 703_125
    sys.set("debug.bigsurfxe_gpu_power", .text(
        "level=2 reason=session power-guard=0 boost=100 boosted=0 boosts=1 boost-ms=10 boost-fail=0 hold=0\n"
        + "gt=0 media=0 slpc=1 state=1 ready=1 fallback=0 min=400 max=2050 act=950 c=c6 rpn=400 rpe=950 rp0=2050 rpe-live=950 rc6=\(gt0Wrapped) limits=0x0\n"
        + "gt=1 media=1 slpc=1 state=1 ready=1 fallback=0 min=400 max=1200 act=400 c=c6 rpn=400 rpe=600 rp0=1200 rpe-live=600 mc6=\(gt1Wrapped) limits=0x0\n"
    ))
    sys.setBinary("debug.bigsurfxe_display_flip_heads", .data(StatusFixture.flipHeads(count0: 0x0000_0048)))
    let lit2 = r.collector.report()
    check(lit2.item(StatusIDs.gpuGt0Rc6Pct)?.number == 50.0
          && lit2.item(StatusIDs.gpuGt1Rc6Pct)?.number == 90.0
          && lit2.item(StatusIDs.displayLiveFps)?.number == 120.0,
          "32-bit wrap-safe GT0 RC6 %, GT1 MC6 %, and slot 0 live panel FPS")

    // 5. Panel sleeps again (state 1) then wakes (state 4): dark sample makes 0 MMIO calls and resets baselines.
    sys.resetSysctlCounts()
    wrangler.publish("IOPowerManagement", ["CurrentPowerState": NSNumber(value: 1)])
    _ = r.collector.report()
    check(sys.sysctlCount("debug.bigsurfxe_gpu_power") == 0
          && sys.sysctlCount("debug.bigsurfxe_display_flip_heads") == 0,
          "sleep transition performs zero GPU or flip-head sysctl calls")
    wrangler.publish("IOPowerManagement", ["CurrentPowerState": NSNumber(value: 4)])
    sys.uptime = 80_000_000_000
    let relit = r.collector.report()
    check(relit.item(StatusIDs.gpuGt0Rc6Pct)?.unavailable?.hasPrefix("priming") == true
          && relit.item(StatusIDs.displayLiveFps)?.unavailable?.hasPrefix("priming") == true,
          "relight after dark standby re-primes RC6 and flip baselines cleanly")
}

// BE201 Wi-Fi 7 link/rates/power-save/temperature and Bluetooth + Flex Wired UART vs BLE state.
func testWifiAndBluetoothFlex() {
    let r = makeStatusRig(system: StatusFixture.system())
    publishSurface(r)
    let wifi = FakeService(registryID: 0x600, properties: [
        "IOLinkStatus": NSNumber(value: 3),
        "LinkMode": "EHT",
        "LinkWidthMHz": NSNumber(value: 320),
        "TxRateKbps": NSNumber(value: 2_882_400),
        "RxRateKbps": NSNumber(value: 2_401_900),
        "FirmwarePowerSave": "CAM",
        "TemperatureCelsius": NSNumber(value: 48),
    ])
    let mld = FakeService(registryID: 0x601, properties: [
        "LastStage": "persistent-hci-online",
        "FirmwarePowerState": "D0",
    ])
    r.bus.publish("BigSurfWiFi", wifi)
    r.bus.publish("MldTransport", mld)
    // Docked Flex Keyboard (045e:0c8b) on SAM spine -> Wired UART.
    r.bus.terminate("SurfaceHIDNub", 0x103)
    r.bus.publish("SurfaceHIDNub", StatusFixture.nub(id: 0x603, product: 0x0c8b))
    r.flush()

    check(r.item(StatusIDs.networkWifi).text == "connected, EHT 320 MHz, TX 2882.4 / RX 2401.9 Mbps",
          "Wi-Fi 7 EHT 320 MHz summary")
    check(r.item(StatusIDs.networkWifiTxMbps).number == 2882.4
          && r.item(StatusIDs.networkWifiRxMbps).number == 2401.9
          && r.item(StatusIDs.networkWifiPowerSave).text == "CAM"
          && r.item(StatusIDs.temperatureWifi).number == 48.0,
          "Wi-Fi TX/RX Mbps, power save and temperature")
    check(r.item(StatusIDs.networkBluetooth).text == "persistent-hci-online (D0), Flex Wired UART",
          "Bluetooth online + docked Flex Wired UART")

    // Detach Flex from spine and publish FlexKeyboardHIDEventDriver -> switches to Flex BLE.
    r.bus.terminate("SurfaceSerialHubDriver", 0x102)
    r.bus.publish("SurfaceSerialHubDriver", FakeService(registryID: 0x604, properties: ["TypeCoverConnected": false]))
    r.bus.publish("FlexKeyboardHIDEventDriver", FakeService(registryID: 0x602, properties: ["AppleVendorSupported": true]))
    r.flush()
    check(r.item(StatusIDs.networkBluetooth).text == "persistent-hci-online (D0), Flex BLE",
          "detached Flex over BLE")

    // Disconnected Wi-Fi (`IOLinkStatus = 1`: valid, not active).
    wifi.publish("IOLinkStatus", NSNumber(value: 1))
    check(r.item(StatusIDs.networkWifi).text == "disconnected"
          && r.item(StatusIDs.networkWifiTxMbps).unavailable == "Wi-Fi is not associated",
          "unassociated Wi-Fi reports disconnected and omits stale link rates")
}

// Configurable watch interval: clamping to 0.5...30.0 s, multi-watcher min(intervals) scheduling,
// due-only pushes to slower watchers, XPC cadence updates, and zero timers at 0 watchers.
func testConfigurableWatchInterval(_ root: String) {
    check(StatusWatch.clamp(nil) == 5.0 && StatusWatch.clamp(.nan) == 5.0, "nil and NaN default to 5.0 s")
    check(StatusWatch.clamp(0.1) == 0.5 && StatusWatch.clamp(120.0) == 30.0 && StatusWatch.clamp(1.0) == 1.0,
          "watch interval clamps to 0.5...30.0 s")

    let r = makeStatusRig(system: StatusFixture.system())
    publishSurface(r)

    let slowPushes = Box<Int>(0)
    let fastPushes = Box<Int>(0)
    let (slowToken, slowInitial) = r.collector.watch(interval: 5.0) { _ in slowPushes.value += 1 }
    check(slowInitial.interval == 5.0 && r.scheduler.delays == [5.0], "slow watcher starts 5.0 s timer")

    let (fastToken, fastInitial) = r.collector.watch(interval: 1.0) { _ in fastPushes.value += 1 }
    check(fastInitial.interval == 1.0 && r.scheduler.delays.last == 1.0, "fast watcher shortens timer to min(5.0, 1.0) = 1.0 s")

    // Run 5 ticks of 1.0 s: fast watcher gets all 5 pushes, slow watcher gets 1 push on tick 5.
    for tick in 1...5 {
        r.system.clock += 1.0
        r.scheduler.runDue(on: r.queue)
        if tick < 5 {
            check(fastPushes.value == tick && slowPushes.value == 0, "tick \(tick): only 1.0 s watcher is due")
        } else {
            check(fastPushes.value == 5 && slowPushes.value == 1, "tick 5: both 1.0 s and 5.0 s watchers fire")
        }
    }

    // Unwatching the 1.0 s watcher restores 5.0 s timer; unwatching the last watcher leaves ZERO timers.
    r.collector.unwatch(fastToken); r.flush()
    check(r.scheduler.delays.last == 5.0, "removing fast watcher restores 5.0 s cadence")
    r.collector.unwatch(slowToken); r.flush()
    r.scheduler.runDue(on: r.queue)
    check(r.collector.watcherCount == 0 && r.scheduler.delays.isEmpty, "zero timers remain when 0 watchers remain")

    // Over XPC: watchStatus(interval: 0.2) clamps to 0.5 s, and updating to 2.0 s updates the live watch.
    let me = getuid()
    let rig = makeRig(root + "-interval")
    let collector = StatusCollector(bus: rig.bus, system: StatusFixture.system(), queue: rig.engine.queue, scheduler: FakeScheduler())
    collector.start()
    let listener = AceServer.anonymousListener()
    let server = AceServer(engine: rig.engine, status: collector, authorizer: Authorizer(console: FakeConsole(me)), listener: listener)
    server.start()
    let client = AceClient(endpoint: xpc_endpoint_create(listener), expectedServerUid: me)
    if case .success(let rep1) = client.sendSync(Request(op: .watchStatus, interval: 0.2)) {
        check(rep1.status?.interval == 0.5 && collector.watcherCount == 1, "XPC watchStatus clamps 0.2 s to 0.5 s")
    } else {
        check(false, "XPC watchStatus 0.2 s")
    }
    if case .success(let rep2) = client.sendSync(Request(op: .watchStatus, interval: 2.0)) {
        check(rep2.status?.interval == 2.0 && collector.watcherCount == 1, "XPC watchStatus updates interval to 2.0 s")
    } else {
        check(false, "XPC watchStatus 2.0 s")
    }
    _ = client.sendSync(Request(op: .unwatchStatus))
    rig.flush()
    check(collector.watcherCount == 0, "XPC unwatchStatus drops watcher")
    withExtendedLifetime(server) {}
}

// Everyday boot without `-bsp-telemetry`: XNU `host_processor_info(PROCESSOR_CPU_LOAD_INFO)` tick deltas
// drive `cpu.core.0..7.load-pct`, `cpu.p-load-pct`, and `cpu.e-load-pct` across 32-bit wrap-around.
func testEverydayXnuCpuLoadFallback() {
    let sys = StatusFixture.system()
    sys.uptime = 5_000_000_000
    // Prime at t = 5.0 s near UInt32.max to exercise 32-bit tick wrap-around.
    sys.cpuTicks = (0..<8).map { _ in
        CpuCoreTicks(user: 0xFFFF_FFF0, system: 100, idle: 0xFFFF_FFE0, nice: 0)
    }
    let r = makeStatusRig(system: sys)

    // Advance 1.0 s: P-cores 0..3 run 60% busy (40 user + 20 sys, 40 idle), E-cores 4..7 run 25% busy (20 user + 5 sys, 75 idle).
    sys.uptime = 6_000_000_000
    sys.cpuTicks = (0..<8).map { core in
        if core < 4 {
            return CpuCoreTicks(user: 0xFFFF_FFF0 &+ 40, system: 120, idle: 0xFFFF_FFE0 &+ 40, nice: 0)
        } else {
            return CpuCoreTicks(user: 0xFFFF_FFF0 &+ 20, system: 105, idle: 0xFFFF_FFE0 &+ 75, nice: 0)
        }
    }
    let report = r.collector.report()
    check(report.item(StatusIDs.cpuPLoadPct)?.number == 60.0
          && report.item(StatusIDs.cpuELoadPct)?.number == 25.0,
          "everyday XNU tick fallback populates P-core (60%) and E-core (25%) cluster load without -bsp-telemetry")
    for core in 0..<8 {
        let expected = core < 4 ? 60.0 : 25.0
        check(report.item(StatusIDs.cpuCoreLoadPct(core))?.number == expected, "core \(core) XNU load fallback == \(expected)%")
        check(report.item(StatusIDs.cpuCoreMHz(core))?.available == false, "core \(core) MHz stays unavailable without -bsp-telemetry")
    }

    // Exercise real Mach `host_processor_info` + `vm_deallocate` + `mach_port_deallocate` under native ASan.
    let liveTicks = LiveSystem().cpuCoreTicks()
    check(liveTicks != nil && !(liveTicks?.isEmpty ?? true), "LiveSystem.cpuCoreTicks reads real XNU processor load ticks")
}

func runStatusTests(root: String) {
    testStatusAllSources()
    testStatusMissing()
    testStatusMalformed()
    testStatusWatch()
    testStatusXPC(root)
    testDomainPowerAndWrapAround()
    testStandbyAndPackageCStates()
    testCpuClustersThermalsAndScheduler()
    testEverydayXnuCpuLoadFallback()
    testXeGpuVrrAndDarkDisplayGuard()
    testWifiAndBluetoothFlex()
    testConfigurableWatchInterval(root)
}
