// SPDX-License-Identifier: BSD-3-Clause
// Host tests for TelemetryHistoryModel (120-sample ring rollover, all 14 metric
// channels, and screen-sleep pause gate), AppModel configurable watch cadence,
// and WidgetSnapshot wire round-trip and 60-point sparkline trimming.
import Foundation

private func richTelemetryReport(at time: Double, index: Int) -> StatusReport {
    let offset = Double(index)
    let items: [StatusItem] = [
        StatusItem(id: StatusIDs.batteryCharge, group: .battery, title: "Charge", unit: "%",
                   number: 82, source: "SAMPowerSource", sampled: time),
        StatusItem(id: StatusIDs.batteryState, group: .battery, title: "Charging",
                   text: "on battery", source: "SAMPowerSource", sampled: time),
        StatusItem(id: StatusIDs.batteryTime, group: .battery, title: "Time remaining",
                   text: "6 h 10 min until empty", source: "SAMPowerSource", sampled: time),
        StatusItem(id: StatusIDs.batteryPower, group: .battery, title: "Power",
                   text: String(format: "%.1f W from the battery", 7.0 + offset), source: "SAMPowerSource", sampled: time),
        StatusItem(id: StatusIDs.powerPkgW, group: .power, title: "Package RAPL", unit: "W",
                   number: 4.5 + offset, source: "kern.bigsurf_sched.energy", sampled: time),
        StatusItem(id: StatusIDs.powerPp0W, group: .power, title: "CPU cores (PP0)", unit: "W",
                   number: 2.0 + offset, source: "kern.bigsurf_sched.energy", sampled: time),
        StatusItem(id: StatusIDs.powerPp1W, group: .power, title: "GPU GT (PP1)", unit: "W",
                   number: 1.2 + offset, source: "kern.bigsurf_sched.energy", sampled: time),
        StatusItem(id: StatusIDs.powerSocRestW, group: .power, title: "Rest of SoC", unit: "W",
                   number: 1.3 + offset, source: "kern.bigsurf_sched.energy", sampled: time),
        StatusItem(id: StatusIDs.powerPsysW, group: .power, title: "Platform RAPL (PSys)", unit: "W",
                   number: 7.5 + offset, source: "kern.bigsurf_sched.energy", sampled: time),
        StatusItem(id: StatusIDs.cpuPLoadPct, group: .power, title: "P-core load", unit: "%",
                   number: 35.0, source: "BigSurfPowerSample0..3", sampled: time),
        StatusItem(id: StatusIDs.cpuELoadPct, group: .power, title: "E-core load", unit: "%",
                   number: 18.0, source: "BigSurfPowerSample4..7", sampled: time),
        StatusItem(id: StatusIDs.cpuPMHz, group: .power, title: "P-core clock", unit: "MHz",
                   number: 3400, source: "BigSurfPowerSample0..3", sampled: time),
        StatusItem(id: StatusIDs.cpuEMHz, group: .power, title: "E-core clock", unit: "MHz",
                   number: 1900, source: "BigSurfPowerSample4..7", sampled: time),
        StatusItem(id: StatusIDs.schedRoute, group: .power, title: "Scheduler route",
                   text: "installed (H1 H2 H3)", source: "kern.bigsurf_sched.status", sampled: time),
        StatusItem(id: StatusIDs.schedBinds, group: .power, title: "Scheduler binds",
                   number: 940, source: "kern.bigsurf_sched.status", sampled: time),
        StatusItem(id: StatusIDs.gpuUsage, group: .graphics, title: "GPU usage", unit: "%",
                   number: 42.0, source: "BigSurfAccel", sampled: time),
        StatusItem(id: StatusIDs.gpuGt0MHz, group: .graphics, title: "GT0 3D clock", unit: "MHz",
                   number: 1450, source: "debug.bigsurfxe_gpu_power", sampled: time),
        StatusItem(id: StatusIDs.gpuGt1MHz, group: .graphics, title: "GT1 Media clock", unit: "MHz",
                   number: 600, source: "debug.bigsurfxe_gpu_power", sampled: time),
        StatusItem(id: StatusIDs.gpuGt0Rc6Pct, group: .graphics, title: "GT0 RC6 residency", unit: "%",
                   number: 58.0, source: "debug.bigsurfxe_gpu_power", sampled: time),
        StatusItem(id: StatusIDs.gpuGt1Rc6Pct, group: .graphics, title: "GT1 MC6 residency", unit: "%",
                   number: 75.0, source: "debug.bigsurfxe_gpu_power", sampled: time),
        StatusItem(id: StatusIDs.displayLiveFps, group: .displays, title: "Live panel flip rate", unit: "fps",
                   number: 120.0, source: "debug.bigsurfxe_display_flip_heads", sampled: time),
        StatusItem(id: StatusIDs.displayPanelRefresh, group: .displays, title: "Internal panel refresh", unit: "Hz",
                   number: 120.0, source: "BigSurfPanelTiming", sampled: time),
        StatusItem(id: StatusIDs.displayVrrActive, group: .displays, title: "Variable refresh (VRR)",
                   text: "on (24–120 Hz)", source: "BigSurfXeDisplay", sampled: time),
        StatusItem(id: StatusIDs.temperatureCpuPackage, group: .temperatures, title: "CPU package", unit: "°C",
                   number: 54.0, source: "kern.bigsurf_power.status", sampled: time),
        StatusItem(id: StatusIDs.temperatureCoreMax, group: .temperatures, title: "CPU hottest core", unit: "°C",
                   number: 57.0, source: "BigSurfPowerThermal", sampled: time),
        StatusItem(id: StatusIDs.temperatureHeadroomC, group: .temperatures, title: "Thermal headroom", unit: "°C",
                   number: 38.0, source: "headroom", sampled: time),
        StatusItem(id: "temperature.sam.1", group: .temperatures, title: "Skin 1", unit: "°C",
                   number: 39.5, source: "SAMTelemetry", sampled: time),
        StatusItem(id: "temperature.sam.2", group: .temperatures, title: "Skin 2", unit: "°C",
                   number: 41.2, source: "SAMTelemetry", sampled: time),
        StatusItem(id: StatusIDs.temperatureFan, group: .temperatures, title: "Fan", unit: "rpm",
                   number: 2150, source: "SAMTelemetry", sampled: time),
        StatusItem(id: StatusIDs.temperatureWifi, group: .temperatures, title: "Wi-Fi", unit: "°C",
                   number: 46.0, source: "BigSurfWiFi", sampled: time),
        StatusItem(id: StatusIDs.standbyEverydayStatus, group: .power, title: "Standby status",
                   text: "armed: waiting for display sleep", source: "standby_control", sampled: time),
        StatusItem(id: StatusIDs.standbyIntervals, group: .power, title: "Standby intervals",
                   number: 5, source: "standby_control", sampled: time),
        StatusItem(id: StatusIDs.standbyFailures, group: .power, title: "Standby failures",
                   number: 0, source: "standby_control", sampled: time),
        StatusItem(id: StatusIDs.standbyLastDurationS, group: .power, title: "Last standby duration", unit: "s",
                   number: 65.0, source: "standby_report", sampled: time),
        StatusItem(id: StatusIDs.standbyLastPkgW, group: .power, title: "Last standby package power", unit: "W",
                   number: 0.929, source: "standby_report", sampled: time),
        StatusItem(id: StatusIDs.standbyLastPc2Pct, group: .power, title: "Last standby PC2", unit: "%",
                   number: 10.0, source: "standby_report", sampled: time),
        StatusItem(id: StatusIDs.standbyLastPc6Pct, group: .power, title: "Last standby PC6", unit: "%",
                   number: 24.5, source: "standby_report", sampled: time),
        StatusItem(id: StatusIDs.standbyLastPc10Pct, group: .power, title: "Last standby PC10", unit: "%",
                   number: 53.0, source: "standby_report", sampled: time),
        StatusItem(id: StatusIDs.networkWifi, group: .network, title: "Wi-Fi",
                   text: "connected, EHT 320 MHz, TX 2882.4 / RX 2401.9 Mbps", source: "BigSurfWiFi", sampled: time),
        StatusItem(id: StatusIDs.networkWifiTxMbps, group: .network, title: "Wi-Fi TX rate", unit: "Mbps",
                   number: 2882.4, source: "BigSurfWiFi", sampled: time),
        StatusItem(id: StatusIDs.networkWifiRxMbps, group: .network, title: "Wi-Fi RX rate", unit: "Mbps",
                   number: 2401.9, source: "BigSurfWiFi", sampled: time),
        StatusItem(id: StatusIDs.networkWifiPowerSave, group: .network, title: "Wi-Fi power save",
                   text: "CAM", source: "BigSurfWiFi", sampled: time),
        StatusItem(id: StatusIDs.networkBluetooth, group: .network, title: "Bluetooth",
                   text: "persistent-hci-online (D0), Flex BLE", source: "MldTransport", sampled: time),
        StatusItem(id: StatusIDs.coverFnLock, group: .cover, title: "Fn lock",
                   text: "on", source: "SurfaceHIDDevice", sampled: time),
    ]
    return StatusReport(collected: time, interval: 1.0, items: items)
}

func testTelemetryRingRolloverAndChannels() {
    let history = TelemetryHistoryModel()
    check(history.capacity == 120 && history.boardWatts.isEmpty, "starts empty with capacity 120")

    // Feed 155 samples to roll over the 120-point ring buffer cleanly.
    for i in 0..<155 {
        history.record(richTelemetryReport(at: 1000.0 + Double(i), index: i))
    }

    check(history.boardWatts.count == 120 && history.pkgWatts.count == 120, "120-sample ring buffer cap")
    let expectedPkg = (35..<155).map { 4.5 + Double($0) }
    check(history.pkgWatts.values == expectedPkg, "chronological order preserved across ring rollover")
    check(history.pkgWatts.latest == 4.5 + 154.0, "latest returns newest sample")
    check(history.pkgWatts.recent(60) == Array(expectedPkg.suffix(60)), "recent(60) returns newest 60 samples in order")

    // Verify all 14 ring buffers recorded their channels accurately.
    check(history.boardWatts.latest == 7.0 + 154.0, "boardWatts from discharging battery.power")
    check(history.pp0Watts.latest == 2.0 + 154.0 && history.pp1Watts.latest == 1.2 + 154.0
          && history.socRestWatts.latest == 1.3 + 154.0, "PP0, PP1 and SoC rest rings")
    check(history.pCoreLoad.latest == 35.0 && history.eCoreLoad.latest == 18.0, "P-core and E-core load rings")
    check(history.gpuUsage.latest == 42.0 && history.mediaRc6Active.latest == 25.0,
          "GPU usage and Media active % (100 - 75% MC6 = 25%)")
    check(history.liveFps.latest == 120.0, "live FPS ring")
    check(history.pkgTempC.latest == 54.0 && history.skinMaxTempC.latest == 41.2
          && history.wifiTempC.latest == 46.0, "package, skin-max and Wi-Fi temperature rings")
    check(history.wifiTxMbps.latest == 2882.4, "Wi-Fi TX Mbps ring")

    let spark = history.sparklines()
    check(spark.pkgWatts.count == 60 && spark.boardWatts.count == 60 && spark.mediaRc6Active.count == 60,
          "sparklines() exports 60-point arrays")
}

func testScreenSleepPausesWatchesAndHistory() {
    let h = Harness()
    let m = h.connected()
    let base = h.daemon.requests.count

    // 1. Cockpit opens at 1.0 s cadence, Status pane joins at default cadence -> stays at min = 1.0 s.
    m.showStatus("cockpit", true, interval: 1.0)
    check(h.daemon.requests.count == base + 1
          && h.daemon.requests.last == Request(op: .watchStatus, interval: 1.0),
          "cockpit starts 1.0 s watch")
    h.daemon.answer(.success(Reply(status: richTelemetryReport(at: 2000, index: 0))))
    check(m.telemetry.pkgWatts.count == 1, "lit reply recorded in history")

    m.showStatus("pane", true)
    check(h.daemon.requests.count == base + 1, "slower viewer does not slow 1.0 s watch")
    m.showStatus("pills", true, interval: 2.0)
    check(h.daemon.requests.count == base + 1, "2.0 s viewer keeps min = 1.0 s watch")

    // Closing cockpit shifts cadence up to min(2.0, 5.0) = 2.0 s.
    m.showStatus("cockpit", false)
    check(h.daemon.requests.last == Request(op: .watchStatus, interval: 2.0),
          "closing 1.0 s viewer relaxes cadence to 2.0 s")
    h.daemon.answer(.success(Reply(status: richTelemetryReport(at: 2001, index: 1))))
    check(m.telemetry.pkgWatts.count == 2, "second lit reply recorded")

    // 2. Display goes to sleep (NSWorkspace.screensDidSleepNotification): immediately unwatches aced!
    m.setScreenAsleep(true)
    check(m.screenAsleep && h.daemon.requests.last == Request(op: .unwatchStatus),
          "screenAsleep == true immediately drops aced status watch")
    h.daemon.answer(.success(Reply()))

    // Late pushed event or new viewer while asleep records nothing and starts zero watches.
    let reqBeforeSleepEvent = h.daemon.requests.count
    h.daemon.emit(richTelemetryReport(at: 2005, index: 99))
    m.showStatus("cockpit", true, interval: 1.0)
    check(m.telemetry.pkgWatts.count == 2 && h.daemon.requests.count == reqBeforeSleepEvent,
          "while screenAsleep == true, history is frozen and zero watchStatus calls are sent")

    // 3. Display wakes (NSWorkspace.screensDidWakeNotification): resumes at min(1.0, 2.0, 5.0) = 1.0 s!
    m.setScreenAsleep(false)
    check(!m.screenAsleep && h.daemon.requests.last == Request(op: .watchStatus, interval: 1.0),
          "waking screen automatically restores active 1.0 s watch")
    h.daemon.answer(.success(Reply(status: richTelemetryReport(at: 2070, index: 2))))
    check(m.telemetry.pkgWatts.count == 3, "history recording resumes on wake")
}

func testWidgetSnapshotRoundTrip() {
    let states = catalogStates().map { s -> SettingState in
        var s = s
        switch s.descriptor.id {
        case "performance.scheduler-mode":
            s.descriptor.unavailableReason = nil
            s.value = .choice("performance"); s.stored = true; s.apply = ApplyStatus(.applied, instances: 1)
        case QuickPanel.touchModeID:
            s.descriptor.unavailableReason = nil
            s.value = .choice("direct-pointer+trackpad-gestures"); s.stored = true; s.apply = ApplyStatus(.applied, instances: 1)
        case "keyboard.fn-lock":
            s.descriptor.unavailableReason = nil
            s.value = .bool(true); s.stored = true; s.apply = ApplyStatus(.applied, instances: 1)
        case QuickPanel.chargeLimitID:
            s.descriptor.unavailableReason = nil
            s.value = .integer(80); s.stored = true; s.apply = ApplyStatus(.applied, instances: 1)
        default:
            break
        }
        return s
    }

    final class StubHecate: HecateControlling {
        var onChange: (() -> Void)?
        func read(_ done: @escaping (HecateState) -> Void) {
            done(HecateState(installed: true, running: true, activeSessions: 1))
        }
        func apply(_ change: HecateChange, done: @escaping (Result<Void, HecateError>) -> Void) {
            done(.success(()))
        }
    }

    let daemon = FakeDaemon()
    let model = AppModel(makeDaemon: { daemon }, deliver: { $0() }, after: { _, _ in }, hecate: StubHecate())
    let tempDir = FileManager.default.temporaryDirectory.appendingPathComponent("ace-widget-\(UUID().uuidString)", isDirectory: true)
    defer { try? FileManager.default.removeItem(at: tempDir) }
    let fileURL = tempDir.appendingPathComponent(WidgetSnapshot.fileName, isDirectory: false)
    model.widgetSnapshotURL = fileURL

    model.connect()
    daemon.answer(.success(Reply(snapshot: Snapshot(file: "ok", settings: states))))
    model.refreshHecate()

    for i in 0..<85 {
        daemon.emit(richTelemetryReport(at: 3000.0 + Double(i), index: i))
    }

    let snap = model.widgetSnapshot()
    check(snap.schemaVersion == WidgetSnapshot.schemaVersion, "snapshot schema version")
    check(snap.adapterMode == "performance"
          && snap.touchOn == true
          && snap.fnLock == true
          && snap.chargeLimit == 80
          && snap.hecateRunning == true
          && snap.hecateStreaming == true,
          "snapshot captures all quick-control states")
    check(snap.standbyLastPkgW == 0.929 && snap.standbyLastPc10Pct == 53.0
          && snap.pCoreLoadPct == 35.0 && snap.eCoreLoadPct == 18.0
          && snap.gt0MHz == 1450 && snap.liveFps == 120.0
          && snap.wifiTxMbps == 2882.4 && snap.bluetoothSummary == "persistent-hci-online (D0), Flex BLE",
          "snapshot captures hardware readings across domains")
    check(snap.sparklines.pkgWatts.count == 60 && snap.sparklines.boardWatts.count == 60,
          "snapshot trims 85 history points down to newest 60 sparkline points")

    // JSON encode/decode round-trip and atomic file persistence round-trip.
    let data = snap.encoded()
    let decoded = WidgetSnapshot.decode(data)
    check(decoded == snap, "WidgetSnapshot JSON round-trip preserves exact equality")
    let fromDisk = WidgetSnapshot.read(from: fileURL)
    check(fromDisk == snap, "AppModel writes WidgetSnapshot atomically to widgetSnapshotURL")

    // Oversized sparkline array in external JSON is trimmed to 60 on decode; mismatched schemaVersion is rejected.
    let oversized = WidgetSparklines(boardWatts: (0..<95).map(Double.init))
    check(oversized.boardWatts.count == 60 && oversized.boardWatts.first == 35 && oversized.boardWatts.last == 94,
          "WidgetSparklines trims > 60 points to newest 60")
    var future = snap
    future.schemaVersion = 999
    check(WidgetSnapshot.decode(future.encoded()) == nil, "WidgetSnapshot rejects unknown schemaVersion")
}

func runTelemetryModelTests() {
    testTelemetryRingRolloverAndChannels()
    testScreenSleepPausesWatchesAndHistory()
    testWidgetSnapshotRoundTrip()
}
