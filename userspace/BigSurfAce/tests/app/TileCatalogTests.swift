// SPDX-License-Identifier: BSD-3-Clause
// Host unit tests for Ace 2.0 customizable tile catalog (39 tiles across 6 categories
// and all 7 hardware telemetry families), UserDefaults layout persistence, 2D dense
// column bin-packing (2/4/6 columns), menu-bar live pill sleep gate, 15 s throttled
// WidgetSnapshot writes 2 s post-mark quiet freeze, and widget-intent execution.
import Foundation
import notify

private func sampleCockpitStatus(at time: Double, wattsOffset: Double = 0) -> StatusReport {
    let items: [StatusItem] = [
        StatusItem(id: StatusIDs.batteryCharge, group: .battery, title: "Charge", unit: "%",
                   number: 80, source: "SAMPowerSource", sampled: time),
        StatusItem(id: StatusIDs.batteryState, group: .battery, title: "Charging",
                   text: "on battery", source: "SAMPowerSource", sampled: time),
        StatusItem(id: StatusIDs.batteryPower, group: .battery, title: "Power",
                   text: String(format: "%.1f W from the battery", 6.2 + wattsOffset),
                   source: "SAMPowerSource", sampled: time),
        StatusItem(id: StatusIDs.powerPkgW, group: .power, title: "Package RAPL", unit: "W",
                   number: 4.1 + wattsOffset, source: "kern.bigsurf_sched.energy", sampled: time),
        StatusItem(id: StatusIDs.powerPp0W, group: .power, title: "CPU PP0", unit: "W",
                   number: 1.8, source: "kern.bigsurf_sched.energy", sampled: time),
        StatusItem(id: StatusIDs.powerPp1W, group: .power, title: "GPU PP1", unit: "W",
                   number: 1.1, source: "kern.bigsurf_sched.energy", sampled: time),
        StatusItem(id: StatusIDs.powerSocRestW, group: .power, title: "SoC Rest", unit: "W",
                   number: 1.2, source: "kern.bigsurf_sched.energy", sampled: time),
        StatusItem(id: StatusIDs.cpuPLoadPct, group: .power, title: "P-core load", unit: "%",
                   number: 30, source: "BigSurfPowerSample0..3", sampled: time),
        StatusItem(id: StatusIDs.cpuELoadPct, group: .power, title: "E-core load", unit: "%",
                   number: 10, source: "BigSurfPowerSample4..7", sampled: time),
        StatusItem(id: StatusIDs.gpuUsage, group: .graphics, title: "GPU usage", unit: "%",
                   number: 25, source: "BigSurfAccel", sampled: time),
        StatusItem(id: StatusIDs.displayLiveFps, group: .displays, title: "Live FPS", unit: "fps",
                   number: 120, source: "debug.bigsurfxe_display_flip_heads", sampled: time),
        StatusItem(id: StatusIDs.temperatureCpuPackage, group: .temperatures, title: "CPU package", unit: "°C",
                   number: 43, source: "kern.bigsurf_power.status", sampled: time),
        StatusItem(id: StatusIDs.standbyLastPkgW, group: .power, title: "Last standby package power", unit: "W",
                   number: 0.93, source: "standby_report", sampled: time),
        StatusItem(id: StatusIDs.standbyLastPc10Pct, group: .power, title: "Last standby PC10", unit: "%",
                   number: 53, source: "standby_report", sampled: time),
        StatusItem(id: StatusIDs.standbyLastDurationS, group: .power, title: "Last standby duration", unit: "s",
                   number: 65, source: "standby_report", sampled: time),
    ]
    return StatusReport(collected: time, interval: 2.0, items: items)
}

func testTileCatalogInventoryAndSearch() {
    check(TileCatalog.all.count >= 32, "catalog provides 32+ selectable control and telemetry tiles (\(TileCatalog.all.count))")
    let ids = Set(TileCatalog.all.map(\.id))
    check(ids.count == TileCatalog.all.count, "every catalog tile ID is unique")

    for category in TileCategory.allCases {
        check(!TileCatalog.tiles(in: category).isEmpty, "category \(category.rawValue) is populated")
    }

    for family in TelemetryTileFamily.allCases {
        let def = TileCatalog.definition(for: family.rawValue)
        check(def != nil && def?.kind == .telemetry(family: family),
              "telemetry family \(family.rawValue) registered in TileCatalog")
    }

    check(TileCatalog.definition(for: QuickPanel.markID)?.kind == .fieldMark,
          "QuickPanel.markID registered as fieldMark tile")

    for def in TileCatalog.all {
        check(def.supportedSizes.contains(def.defaultSize),
              "defaultSize is supported for \(def.id)")
    }

    let raplHits = TileCatalog.search("rapl pp0")
    check(raplHits.map(\.id) == [TelemetryTileFamily.powerSplit.rawValue],
          "multi-word search matches power-split keywords")
    let standbyHits = TileCatalog.search("pc10", category: .powerAndStandby)
    check(standbyHits.map(\.id) == [TelemetryTileFamily.standby.rawValue],
          "category-scoped search finds standby tile")
    let wifiHits = TileCatalog.search("be201")
    check(wifiHits.count >= 2 && wifiHits.contains { $0.id == TelemetryTileFamily.networkLinks.rawValue },
          "BE201 search finds Wi-Fi 7 telemetry and radio tiles")
}

func testTileAddRemoveResizeReorderAndPersistence() {
    let suiteName = "org.bigsurf.ace.tests.layout.\(UUID().uuidString)"
    let defaults = UserDefaults(suiteName: suiteName)!
    defer { defaults.removePersistentDomain(forName: suiteName) }

    let store = TileLayoutStore(defaults: defaults)
    check(store.activePreset == .controlAndStats && store.tiles == TilePreset.controlAndStats.tiles,
          "fresh store starts on default Control + Stats preset")
    check(store.expansionMode == .compact && !store.pills.anyEnabled,
          "fresh store defaults to compact 2-column mode with all menu-bar pills off")

    // Add a tile, verify duplicate/unknown rejection, and verify size normalization.
    let beforeCount = store.tiles.count
    store.addTile("control.true-tone", size: .large, at: 2)
    check(store.tiles.count == beforeCount + 1
          && store.tiles[2] == PlacedTile(id: "control.true-tone", size: .small)
          && store.activePreset == nil,
          "adding tile normalizes unsupported .large to defaultSize .small and clears activePreset")
    store.addTile("control.true-tone")
    store.addTile("nonexistent.tile.id")
    check(store.tiles.count == beforeCount + 1, "duplicate and unknown tile IDs are ignored")

    // Cycle size on stats.power-split: .medium -> .large -> .wide -> .medium.
    check(store.tiles.first { $0.id == TelemetryTileFamily.powerSplit.rawValue }?.size == .medium,
          "power-split starts at .medium in Control + Stats")
    store.cycleSize(TelemetryTileFamily.powerSplit.rawValue)
    check(store.tiles.first { $0.id == TelemetryTileFamily.powerSplit.rawValue }?.size == .large,
          "cycleSize advances .medium -> .large")
    store.cycleSize(TelemetryTileFamily.powerSplit.rawValue)
    check(store.tiles.first { $0.id == TelemetryTileFamily.powerSplit.rawValue }?.size == .wide,
          "cycleSize wraps .large -> .wide")

    // Reorder via moveTile(by:) and drag-and-drop reorderTile(movingID:targetID:).
    let firstID = store.tiles[0].id
    let secondID = store.tiles[1].id
    store.moveTile(firstID, by: 1)
    check(store.tiles[0].id == secondID && store.tiles[1].id == firstID,
          "moveTile(by: 1) swaps adjacent tiles")
    store.reorderTile(movingID: firstID, targetID: secondID)
    check(store.tiles[0].id == firstID && store.tiles[1].id == secondID,
          "reorderTile(movingID:targetID:) restores order")

    // Remove tile and verify last-tile guard.
    store.removeTile("control.true-tone")
    check(!store.contains("control.true-tone"), "removeTile removes target tile")

    // Expansion mode & pills persistence across a second TileLayoutStore instance.
    store.setExpansionMode(.fullScreen)
    store.setPills(MenuBarPillConfig(showPower: true, showCpuGpu: false, showTemp: true, showFps: true))

    let reloaded = TileLayoutStore(defaults: defaults)
    check(reloaded.tiles == store.tiles
          && reloaded.expansionMode == .fullScreen
          && reloaded.pills == MenuBarPillConfig(showPower: true, showCpuGpu: false, showTemp: true, showFps: true),
          "custom tile list, sizes, expansion mode, and pill flags persist in UserDefaults")

    // Preset switching & last-tile removal guard.
    reloaded.applyPreset(.compactControls, updateExpansion: true)
    check(reloaded.activePreset == .compactControls
          && reloaded.expansionMode == .compact
          && reloaded.tiles == TilePreset.compactControls.tiles,
          "applyPreset(.compactControls, updateExpansion: true) loads preset and sets .compact")

    for id in reloaded.tiles.map(\.id) {
        reloaded.removeTile(id)
    }
    check(reloaded.tiles.count == 1, "store keeps at least one tile when removing all")
}

func testDenseColumnBinPacking() {
    // 1. Dense 4-column packing: 2x2 on left + 2x1 top-right + two 1x1s bottom-right -> 2 rows, 0 gaps!
    let sample4: [PlacedTile] = [
        PlacedTile(id: TelemetryTileFamily.powerSplit.rawValue, size: .medium), // 2x2 at (0,0)
        PlacedTile(id: "control.brightness", size: .wide),                      // 2x1 at (2,0)
        PlacedTile(id: "control.touch-power", size: .small),                    // 1x1 at (2,1)
        PlacedTile(id: "control.night-shift", size: .small),                    // 1x1 at (3,1)
    ]
    let packed4 = TileGridPacker.pack(sample4, columns: 4)
    check(packed4.isValidWithoutOverlaps
          && packed4.rowCount == 2
          && packed4.occupiedCellCount == 8
          && packed4.totalGridCells == 8,
          "4-column dense bin-packer fills 2x2 + 2x1 + 1x1 + 1x1 into 2 rows with zero gaps")
    check(packed4.placements[0].column == 0 && packed4.placements[0].row == 0
          && packed4.placements[1].column == 2 && packed4.placements[1].row == 0
          && packed4.placements[2].column == 2 && packed4.placements[2].row == 1
          && packed4.placements[3].column == 3 && packed4.placements[3].row == 1,
          "exact 2D coordinates for dense backfilling beside a 2-row graph")

    // 2. Out-of-order small tiles backfill gaps left before a 2x1/4x2 tile.
    let backfill: [PlacedTile] = [
        PlacedTile(id: "control.touch-power", size: .small),                    // (0,0) 1x1
        PlacedTile(id: "control.brightness", size: .wide),                      // (0,1) 2x1 in 2-col grid, leaving (1,0) open!
        PlacedTile(id: "control.night-shift", size: .small),                    // backfills (1,0) 1x1!
    ]
    let packed2 = TileGridPacker.pack(backfill, columns: 2)
    check(packed2.isValidWithoutOverlaps
          && packed2.rowCount == 2
          && packed2.occupiedCellCount == 4
          && packed2.placements[2].column == 1 && packed2.placements[2].row == 0,
          "dense packer backfills trailing 1x1 hole in earlier 2-column row")

    // 3. .large (4x2) clamps to 2 columns in .compact (2 cols), then expands to 4 columns in 4/6 cols.
    let largeTile = [PlacedTile(id: TelemetryTileFamily.powerSplit.rawValue, size: .large)]
    let clamped2 = TileGridPacker.pack(largeTile, columns: 2)
    let full4 = TileGridPacker.pack(largeTile, columns: 4)
    check(clamped2.isValidWithoutOverlaps && clamped2.placements[0].columnSpan == 2 && clamped2.placements[0].tile.size == .large
          && full4.isValidWithoutOverlaps && full4.placements[0].columnSpan == 4 && full4.rowCount == 2,
          "4x2 tile clamps cleanly in 2-column compact mode while preserving stored .large size")

    // 4. Full Hardware Cockpit preset in 6 columns fills every cell (54 / 54 cells) without gaps or overlaps!
    let cockpit6 = TileGridPacker.pack(TilePreset.fullHardwareCockpit.tiles, columns: 6)
    check(cockpit6.isValidWithoutOverlaps
          && cockpit6.rowCount == 9
          && cockpit6.occupiedCellCount == 54
          && cockpit6.totalGridCells == 54,
          "6-column Full Hardware Cockpit preset packs 18 tiles into 9x6 = 54 cells with zero gaps")

    for preset in TilePreset.allCases {
        for cols in [2, 4, 6] {
            let res = TileGridPacker.pack(preset.tiles, columns: cols)
            check(res.isValidWithoutOverlaps && res.placements.count == preset.tiles.count,
                  "preset \(preset.rawValue) packs without overlaps at \(cols) columns")
        }
    }
}

func testMenuBarPillSleepGateAndFormatting() {
    let h = Harness()
    let m = h.connected()
    let initialReqCount = h.daemon.requests.count

    check(m.menuBarPillText == nil && !m.tileLayout.pills.anyEnabled,
          "pills start disabled with nil text and zero background status watches")

    // Enable Power + Temp pills -> immediately starts 2.0 s watch!
    m.tileLayout.setPills(MenuBarPillConfig(showPower: true, showCpuGpu: false, showTemp: true, showFps: false))
    check(h.daemon.requests.count == initialReqCount + 1
          && h.daemon.requests.last == Request(op: .watchStatus, interval: StatusWatch.pillInterval),
          "enabling menu-bar pills starts 2.0 s status watch")

    h.daemon.answer(.success(Reply(status: sampleCockpitStatus(at: 5000))))
    check(m.menuBarPillText == "6.2W · 43°C",
          "menuBarPillText formats enabled Power and Temp pills (\(m.menuBarPillText ?? "nil"))")

    m.tileLayout.setPills(MenuBarPillConfig(showPower: true, showCpuGpu: true, showTemp: true, showFps: true))
    check(m.menuBarPillText == "6.2W · C20% G25% · 43°C · 120Hz",
          "all 4 menu-bar pills format cleanly (\(m.menuBarPillText ?? "nil"))")

    // Screen sleep gate: immediately sends unwatchStatus and suppresses pill text.
    m.setScreenAsleep(true)
    check(h.daemon.requests.last == Request(op: .unwatchStatus) && m.menuBarPillText == nil,
          "screenAsleep immediately unwatches aced and hides pill polling")
    h.daemon.answer(.success(Reply()))

    let asleepReqCount = h.daemon.requests.count
    m.tileLayout.setPills(MenuBarPillConfig(showPower: true, showCpuGpu: false, showTemp: false, showFps: false))
    check(h.daemon.requests.count == asleepReqCount,
          "changing pill config while screenAsleep sends zero watchStatus requests")

    // Wake restores 2.0 s watch; turning all pills off drops watch to zero!
    m.setScreenAsleep(false)
    check(h.daemon.requests.last == Request(op: .watchStatus, interval: StatusWatch.pillInterval),
          "waking screen restores 2.0 s menu-bar pill watch")
    h.daemon.answer(.success(Reply(status: sampleCockpitStatus(at: 5070))))
    check(m.menuBarPillText == "6.2W", "waking screen restores live pill readout")

    m.tileLayout.setPills(MenuBarPillConfig())
    check(h.daemon.requests.last == Request(op: .unwatchStatus) && m.menuBarPillText == nil,
          "disabling all pills immediately drops aced status watch")
}

func testWidgetSnapshotThrottleAndQuietMarkFreeze() {
    let h = quickModel()
    let m = h.model
    let tempDir = FileManager.default.temporaryDirectory
        .appendingPathComponent("ace2-snap-\(UUID().uuidString)", isDirectory: true)
    defer { try? FileManager.default.removeItem(at: tempDir) }
    let snapURL = tempDir.appendingPathComponent(WidgetSnapshot.fileName, isDirectory: false)
    m.widgetSnapshotURL = snapURL
    m.widgetSnapshotMinInterval = 15.0

    // 1. Periodic 15 s lit cadence when no continuous watcher is open.
    m.refreshStatusOnceForWidget()
    check(h.daemon.requests.last == Request(op: .status),
          "refreshStatusOnceForWidget requests one-shot status when lit and unwatched")
    h.daemon.answer(.success(Reply(status: sampleCockpitStatus(at: 1000, wattsOffset: 0))))
    check(m.widgetSnapshotWriteCount == 1 && WidgetSnapshot.read(from: snapURL)?.capturedAt == 1000,
          "first lit status writes WidgetSnapshot atomically")

    // Reports at 1005 s and 1010 s (< 15 s elapsed) are recorded in history but throttled on disk.
    h.daemon.emit(sampleCockpitStatus(at: 1005, wattsOffset: 0.4))
    h.daemon.emit(sampleCockpitStatus(at: 1010, wattsOffset: 0.8))
    check(m.telemetry.boardWatts.count == 3 && m.widgetSnapshotWriteCount == 1,
          "1 Hz status ticks inside 15 s window update ring buffer without rewriting disk")

    // Report at 1015 s (>= 15 s elapsed and changed) writes atomically; identical repeat at 1031 s skips write.
    let report1015 = sampleCockpitStatus(at: 1015, wattsOffset: 1.0)
    h.daemon.emit(report1015)
    check(m.widgetSnapshotWriteCount == 2 && WidgetSnapshot.read(from: snapURL)?.capturedAt == 1015,
          "status at +15 s with changed telemetry writes snapshot")

    // Control toggle bypasses 15 s throttle and writes immediately!
    m.quickSetLevel(QuickPanel.chargeLimitID, 85)
    check(m.widgetSnapshotWriteCount == 3 && WidgetSnapshot.read(from: snapURL)?.chargeLimit == 85,
          "control toggle writes updated WidgetSnapshot immediately without waiting 15 s")
    var appliedLimit = h.row(QuickPanel.chargeLimitID)
    appliedLimit.value = .integer(85); appliedLimit.stored = true
    h.daemon.answer(.success(Reply(state: appliedLimit)))

    // 2. 2.0 s post-mark quiet window freezes telemetry & status updates completely.
    let historyBeforeMark = m.telemetry.boardWatts.count
    let writesBeforeMark = m.widgetSnapshotWriteCount
    m.field.mark(via: "menu")
    check(m.field.inQuietWindow, "field.mark immediately enters 2.0 s quiet window")
    h.daemon.answer(.success(Reply(result: ["run": "field-quiet-check", "snap_ms": "12"])))
    check(m.field.inQuietWindow && m.field.shown == nil, "still inside quiet window after aced reply")

    // Emit status report mid-quiet-window -> ignored so zero Canvas/UI composition happens in [t, t+2s]!
    h.daemon.emit(sampleCockpitStatus(at: 1016, wattsOffset: 3.5))
    check(m.telemetry.boardWatts.count == historyBeforeMark && m.widgetSnapshotWriteCount == writesBeforeMark,
          "telemetry ring and snapshot writes are frozen during the 2.0 s post-mark quiet window")

    // Advance past the 2.0 s quiet timer -> quiet window ends, pending mark shows, telemetry resumes!
    h.timers.removeFirst().1()
    check(!m.field.inQuietWindow && m.field.shown?.run == "field-quiet-check",
          "after 2.0 s quiet window ends and pending mark appears")
    h.daemon.emit(sampleCockpitStatus(at: 1035, wattsOffset: 4.0))
    check(m.telemetry.boardWatts.count == historyBeforeMark + 1 && m.widgetSnapshotWriteCount == writesBeforeMark + 1,
          "telemetry recording and snapshot writes resume cleanly after 2.0 s quiet window")
}

func testWidgetIntentExecution() {
    final class RecordingHecate: HecateControlling {
        var onChange: (() -> Void)?
        var state = HecateState(
            installed: true,
            running: true,
            clients: [HecateClientInfo(id: "ipad-1", name: "Liam's iPad", connected: false,
                                       displayReady: true, displayInstance: "disp-0", displayAvailable: true)]
        )
        var applied: [HecateChange] = []
        func read(_ deliver: @escaping (HecateState) -> Void) { deliver(state) }
        func apply(_ change: HecateChange, done: @escaping (Result<Void, HecateError>) -> Void) {
            applied.append(change)
            done(.success(()))
        }
    }

    let system = FakeSystem()
    var sysState = FakeSystem.surface()
    sysState.darkMode = false
    system.state = sysState

    let hecate = RecordingHecate()
    let daemon = FakeDaemon()
    let widgetStates = redesignStates(quickValues.merging(["keyboard.function-keys": .choice("special")]) { $1 })
    let model = AppModel(makeDaemon: { daemon }, deliver: { $0() }, after: { _, _ in }, system: system, hecate: hecate)
    model.connect()
    daemon.answer(.success(Reply(snapshot: Snapshot(file: "ok", settings: widgetStates, actions: [markAction()]))))
    model.refreshSystem()
    model.refreshHecate()

    func ackSet(_ id: String, _ value: SettingValue) {
        var s = model.state(id)!
        s.value = value; s.stored = true
        daemon.answer(.success(Reply(state: s)))
    }

    // 1. Cycle power adapter mode via key=value payload ("auto" -> "performance").
    check(model.handleWidgetIntent(object: "action=adapter-mode"), "adapter-mode cycle recognized")
    check(daemon.requests.last == Request(op: .set, id: "performance.scheduler-mode", value: .choice("performance")),
          "widget intent cycles scheduler mode auto -> performance")
    ackSet("performance.scheduler-mode", .choice("performance"))

    // 2. Toggle touchscreen via JSON object payload (on -> off -> restored direct-pointer).
    check(model.handleWidgetIntent(object: #"{"intent":"toggleTouch"}"#), "JSON toggleTouch recognized")
    check(daemon.requests.last == Request(op: .set, id: "touch.mode", value: .choice("off")),
          "widget toggleTouch turns touchscreen off")
    ackSet("touch.mode", .choice("off"))
    check(model.handleWidgetIntent(userInfo: ["action": "touch", "on": true]), "userInfo touch=true recognized")
    check(daemon.requests.last == Request(op: .set, id: "touch.mode", value: .choice("direct-pointer")),
          "widget touch=true restores remembered direct-pointer mode")
    ackSet("touch.mode", .choice("direct-pointer"))

    // 3. Toggle Charge Limit (80% -> 100% -> 80%).
    check(model.handleWidgetIntent(object: "charge-limit"), "bare token charge-limit recognized")
    check(daemon.requests.last == Request(op: .set, id: QuickPanel.chargeLimitID, value: .integer(100)),
          "charge-limit at 80% toggles to 100%")
    ackSet(QuickPanel.chargeLimitID, .integer(100))
    check(model.handleWidgetIntent(object: "action=charge-limit"), "charge-limit toggle back to 80%")
    check(daemon.requests.last == Request(op: .set, id: QuickPanel.chargeLimitID, value: .integer(80)),
          "charge-limit at 100% toggles to 80%")
    ackSet(QuickPanel.chargeLimitID, .integer(80))

    // 4. Toggle Fn-Lock / function keys ("special" -> "standard").
    check(model.handleWidgetIntent(object: "action=fn-lock"), "fn-lock intent toggles keyboard.function-keys")
    check(daemon.requests.last == Request(op: .set, id: "keyboard.function-keys", value: .choice("standard")),
          "fn-lock intent switches function row to standard F1-F12")
    ackSet("keyboard.function-keys", .choice("standard"))

    // 5. Hecate Extend via widget intent.
    check(model.handleWidgetIntent(object: "action=hecate value=extend"), "hecate extend recognized")
    check(hecate.applied.last == .connectDisplay(uuid: "ipad-1", instance: "disp-0"),
          "hecate widget intent connects ready iPad display")

    // 6. Dark Mode toggle via system control widget intent.
    check(model.handleWidgetIntent(object: "id=system.dark-mode"), "system.dark-mode toggle recognized")
    check(system.changes.last == .darkMode(true) && model.system.darkMode == true,
          "widget intent toggles macOS Dark Mode through SystemControlling")

    // 7. Field mark incident via widget intent (defaults via="ace").
    check(model.handleWidgetIntent(object: "field.mark"), "field.mark widget intent recognized")
    check(daemon.requests.last?.op == .perform
          && daemon.requests.last?.id == ActionCatalog.fieldMark
          && daemon.requests.last?.arguments == ["via": "ace"],
          "widget field.mark invokes aced with valid via=ace")
}

/// Verifies the shared App Group `widget-intent.json` + `notify_register_dispatch` bridge
/// and lit-only `onWidgetSnapshotWritten` timeline reload hook end-to-end across all six
/// `SurfaceQuickControlsWidget` interactive actions.
func testWidgetIntentFileAndDarwinBridge() {
    final class RecordingHecate: HecateControlling {
        var onChange: (() -> Void)?
        var state = HecateState(
            installed: true,
            running: true,
            clients: [HecateClientInfo(id: "ipad-1", name: "Liam's iPad", connected: false,
                                       displayReady: true, displayInstance: "disp-0", displayAvailable: true)]
        )
        var applied: [HecateChange] = []
        func read(_ deliver: @escaping (HecateState) -> Void) { deliver(state) }
        func apply(_ change: HecateChange, done: @escaping (Result<Void, HecateError>) -> Void) {
            applied.append(change)
            switch change {
            case .connectDisplay:
                state.activeSessions = 1
                state.clients[0].connected = true
            case .disconnect:
                state.activeSessions = 0
                state.clients[0].connected = false
            default:
                break
            }
            done(.success(()))
        }
    }

    let tempDir = FileManager.default.temporaryDirectory
        .appendingPathComponent("ace-widget-bridge-\(UUID().uuidString)", isDirectory: true)
    try? FileManager.default.createDirectory(at: tempDir, withIntermediateDirectories: true)
    defer { try? FileManager.default.removeItem(at: tempDir) }

    let snapURL = tempDir.appendingPathComponent(WidgetSnapshot.fileName, isDirectory: false)
    let intentURL = tempDir.appendingPathComponent(WidgetIntentCommand.fileName, isDirectory: false)

    let system = FakeSystem()
    system.state = FakeSystem.surface()
    let hecate = RecordingHecate()
    let daemon = FakeDaemon()
    var rememberedTouch: String?
    let states = redesignStates(quickValues.merging([
        "performance.scheduler-mode": .choice("performance"),
        "keyboard.function-keys": .choice("special"),
    ]) { $1 })

    let model = AppModel(makeDaemon: { daemon }, deliver: { $0() }, after: { _, _ in },
                         system: system, hecate: hecate)
    model.touchModeMemory = QuickMemory(read: { rememberedTouch }, write: { rememberedTouch = $0 })
    model.widgetSnapshotURL = snapURL
    model.widgetIntentURL = intentURL
    var reloadCount = 0
    model.onWidgetSnapshotWritten = { reloadCount += 1 }

    model.connect()
    daemon.answer(.success(Reply(snapshot: Snapshot(file: "ok", settings: states, actions: [markAction()]))))
    model.refreshSystem()
    model.refreshHecate()

    func ackSet(_ id: String, _ value: SettingValue) {
        var s = model.state(id)!
        s.value = value; s.stored = true
        daemon.answer(.success(Reply(state: s)))
    }

    // Lit snapshot write triggers `onWidgetSnapshotWritten` (which `AceApp` wires to `WidgetCenter.shared.reloadAllTimelines()`),
    // while `screenAsleep == true` suppresses both disk writes and timeline reloads.
    // On battery with `FakeSystem.surface()` (`lowPower[.battery] == true`), `WidgetSnapshot` reports `"saver"`;
    // switching to AC (`lowPower[.adapter] == false`) reports `"performance"`.
    let reloadsBeforeReport = reloadCount
    daemon.emit(sampleCockpitStatus(at: 2_000, wattsOffset: 0))
    check(reloadCount == reloadsBeforeReport + 1
          && WidgetSnapshot.read(from: snapURL)?.adapterMode == BatteryPolicy.saver,
          "lit on-battery status write triggers timeline reload callback with battery Low Power saver")
    model.setScreenAsleep(true)
    check(!model.writeWidgetSnapshotIfNeeded(force: true) && reloadCount == reloadsBeforeReport + 1,
          "screenAsleep suppresses snapshot writes and WidgetCenter timeline reloads")
    model.setScreenAsleep(false)

    // Switch battery state to AC so adapter power-mode cycling exercises scheduler-mode + AC Low Power Mode cleanly.
    var acReport = sampleCockpitStatus(at: 2_020, wattsOffset: 0.2)
    acReport.items = acReport.items.map { item in
        guard item.id == StatusIDs.batteryState else { return item }
        var copy = item; copy.text = "charging"; return copy
    }
    daemon.emit(acReport)
    check(reloadCount == reloadsBeforeReport + 2
          && WidgetSnapshot.read(from: snapURL)?.adapterMode == "performance",
          "AC status write updates WidgetSnapshot adapterMode to performance and reloads timelines")

    @discardableResult
    func writeAndConsume(_ action: WidgetIntentAction, target: String?, id: String = UUID().uuidString) -> Bool {
        let cmd = WidgetIntentCommand(id: id, issuedAt: Date().timeIntervalSince1970, command: action, targetValue: target)
        check(cmd.write(to: intentURL), "write widget-intent.json for \(action.rawValue)")
        let ok = model.consumeWidgetIntentFile()
        check(!FileManager.default.fileExists(atPath: intentURL.path),
              "consumeWidgetIntentFile removes consumed widget-intent.json")
        return ok
    }

    // 1. Power Mode cycle: performance -> balanced -> saver -> performance.
    check(writeAndConsume(.cyclePowerMode, target: "balanced"), "consume cyclePowerMode -> balanced")
    check(daemon.requests.last == Request(op: .set, id: "performance.scheduler-mode", value: .choice("balanced")),
          "widget-intent.json balanced sets performance.scheduler-mode=balanced")
    ackSet("performance.scheduler-mode", .choice("balanced"))
    check(WidgetSnapshot.read(from: snapURL)?.adapterMode == "balanced", "snapshot updates to balanced")

    check(writeAndConsume(.cyclePowerMode, target: "saver"), "consume cyclePowerMode -> saver")
    check(daemon.requests.last == Request(op: .perform, id: ActionCatalog.powerSetting,
                                          arguments: ["setting": "low-power", "adapter": "1"]),
          "widget-intent.json saver enables Low Power Mode via system.power-setting")
    system.state.lowPower[.adapter] = true
    daemon.answer(.success(Reply(result: [:])))
    check(WidgetSnapshot.read(from: snapURL)?.adapterMode == BatteryPolicy.saver, "snapshot updates to saver")

    check(writeAndConsume(.cyclePowerMode, target: "performance"), "consume cyclePowerMode -> performance")
    // Low Power Mode on adapter is cleared first, then scheduler-mode is set to performance.
    check(daemon.requests.contains(Request(op: .perform, id: ActionCatalog.powerSetting,
                                           arguments: ["setting": "low-power", "adapter": "0"]))
          && daemon.requests.last == Request(op: .set, id: "performance.scheduler-mode", value: .choice("performance")),
          "widget-intent.json performance clears adapter Low Power Mode and sets scheduler-mode=performance")
    system.state.lowPower[.adapter] = false
    // Answer both in-flight requests (`system.power-setting` then `performance.scheduler-mode`).
    daemon.answer(.success(Reply(result: [:])))
    ackSet("performance.scheduler-mode", .choice("performance"))
    check(WidgetSnapshot.read(from: snapURL)?.adapterMode == "performance", "snapshot returns to performance")

    // 2. Touch toggle: off -> remembered direct-pointer on.
    check(writeAndConsume(.toggleTouch, target: "off"), "consume toggleTouch -> off")
    check(daemon.requests.last == Request(op: .set, id: QuickPanel.touchModeID, value: .choice("off")),
          "widget-intent.json toggleTouch off sets touch.mode=off")
    ackSet(QuickPanel.touchModeID, .choice("off"))
    check(WidgetSnapshot.read(from: snapURL)?.touchOn == false, "snapshot touchOn == false")

    check(writeAndConsume(.toggleTouch, target: "on"), "consume toggleTouch -> on")
    check(daemon.requests.last == Request(op: .set, id: QuickPanel.touchModeID, value: .choice("direct-pointer")),
          "widget-intent.json toggleTouch on restores direct-pointer")
    ackSet(QuickPanel.touchModeID, .choice("direct-pointer"))
    check(WidgetSnapshot.read(from: snapURL)?.touchOn == true, "snapshot touchOn == true")

    // 3. Fn-Lock toggle: on ("standard") -> off ("special").
    check(writeAndConsume(.toggleFnLock, target: "on"), "consume toggleFnLock -> on")
    check(daemon.requests.last == Request(op: .set, id: "keyboard.function-keys", value: .choice("standard")),
          "widget-intent.json toggleFnLock on sets keyboard.function-keys=standard")
    ackSet("keyboard.function-keys", .choice("standard"))
    check(WidgetSnapshot.read(from: snapURL)?.fnLock == true, "snapshot fnLock == true")

    check(writeAndConsume(.toggleFnLock, target: "off"), "consume toggleFnLock -> off")
    check(daemon.requests.last == Request(op: .set, id: "keyboard.function-keys", value: .choice("special")),
          "widget-intent.json toggleFnLock off sets keyboard.function-keys=special")
    ackSet("keyboard.function-keys", .choice("special"))
    check(WidgetSnapshot.read(from: snapURL)?.fnLock == false, "snapshot fnLock == false")

    // 4. Charge Limit 80% toggle: 100 -> 80 (exercising real `notify_post("org.bigsurf.ace.widget-intent")`!).
    check(writeAndConsume(.toggleChargeLimit, target: "100", id: "limit-100"), "consume toggleChargeLimit -> 100")
    check(daemon.requests.last == Request(op: .set, id: QuickPanel.chargeLimitID, value: .integer(100)),
          "widget-intent.json toggleChargeLimit 100 sets performance.charge-limit=100")
    ackSet(QuickPanel.chargeLimitID, .integer(100))
    // Replaying the same command ID is suppressed by deduplication.
    check(!writeAndConsume(.toggleChargeLimit, target: "100", id: "limit-100"),
          "duplicate WidgetIntentCommand ID is ignored")

    // Live Darwin notification round-trip via `startWidgetIntentObserver()` + `notify_post`.
    model.startWidgetIntentObserver()
    let liveCmd = WidgetIntentCommand(id: "live-notify-80", issuedAt: Date().timeIntervalSince1970,
                                      command: .toggleChargeLimit, targetValue: "80")
    check(liveCmd.write(to: intentURL), "stage widget-intent.json before notify_post")
    let reqCountBeforeNotify = daemon.requests.count
    _ = notify_post(WidgetIntentCommand.notificationName)
    let notifyDeadline = Date().addingTimeInterval(1.5)
    while daemon.requests.count == reqCountBeforeNotify && Date() < notifyDeadline {
        RunLoop.main.run(until: Date().addingTimeInterval(0.01))
    }
    check(daemon.requests.last == Request(op: .set, id: QuickPanel.chargeLimitID, value: .integer(80)),
          "Darwin notify_post wakes startWidgetIntentObserver, consumes widget-intent.json, and sets charge-limit=80")
    ackSet(QuickPanel.chargeLimitID, .integer(80))
    check(WidgetSnapshot.read(from: snapURL)?.chargeLimit == 80, "snapshot chargeLimit == 80")

    // 5. Hecate Extend: start -> connectDisplay, stop -> disconnect.
    check(writeAndConsume(.toggleHecate, target: "start"), "consume toggleHecate -> start")
    check(hecate.applied.last == .connectDisplay(uuid: "ipad-1", instance: "disp-0")
          && WidgetSnapshot.read(from: snapURL)?.hecateStreaming == true,
          "widget-intent.json toggleHecate start connects ready iPad display and updates snapshot")
    check(writeAndConsume(.toggleHecate, target: "stop"), "consume toggleHecate -> stop")
    check(hecate.applied.last == .disconnect(uuid: nil)
          && WidgetSnapshot.read(from: snapURL)?.hecateStreaming == false,
          "widget-intent.json toggleHecate stop disconnects active Hecate session")

    // 6. Mark Problem: targetValue "widget" normalizes to valid FieldMark via="ace".
    check(writeAndConsume(.markProblem, target: "widget"), "consume markProblem -> field.mark")
    check(daemon.requests.last == Request(op: .perform, id: ActionCatalog.fieldMark, arguments: ["via": "ace"]),
          "widget-intent.json markProblem dispatches field.mark with normalized via=ace")
}

/// Verifies AC wall power fallback when the battery sits idle (`0.0–0.2 W`) at the 80% charge limit,
/// while preserving true battery discharge readings whenever `>= 0.5 W`.
func testAcChargeLimitPowerFallback() {
    let h = quickModel()
    let m = h.model
    m.tileLayout.setPills(MenuBarPillConfig(showPower: true))
    h.daemon.answer(.success(Reply()))

    // 1. Idle battery (`none: 0 mA`) with both PSYS (21.7 W) and Pkg (14.8 W) -> PSYS wins ("PSYS" badge).
    let acPsysReport = StatusReport(collected: 4_000, interval: 1.0, items: [
        StatusItem(id: StatusIDs.batteryCharge, group: .battery, title: "Charge", unit: "%",
                   number: 80, source: "SAMPowerSource", sampled: 4_000),
        StatusItem(id: StatusIDs.batteryState, group: .battery, title: "Charging",
                   text: "on AC, not charging", source: "SAMPowerSource", sampled: 4_000),
        StatusItem(id: StatusIDs.batteryPower, group: .battery, title: "Power",
                   text: "none: 0 mA", source: "SAMPowerSource", sampled: 4_000),
        StatusItem(id: StatusIDs.powerPsysW, group: .power, title: "Platform RAPL", unit: "W",
                   number: 21.7, source: "kern.bigsurf_sched.energy", sampled: 4_000),
        StatusItem(id: StatusIDs.powerPkgW, group: .power, title: "Package RAPL", unit: "W",
                   number: 14.8, source: "kern.bigsurf_sched.energy", sampled: 4_000),
    ])
    h.daemon.emit(acPsysReport)
    let splitPsys = CockpitTelemetryExtractor.powerSplit(from: m)
    check(splitPsys.boardWatts == 21.7 && splitPsys.powerSourceLabel == "PSYS",
          "AC idle battery falls back to PSYS (21.7 W) with PSYS label")
    check(m.menuBarPillText == "21.7W", "menu-bar W pill shows 21.7W instead of 0.0W on AC charge limit")
    check(m.widgetSnapshot().boardWatts == 21.7, "WidgetSnapshot.boardWatts falls back to 21.7 W")

    // 2. Trickle battery (`0.2 W from the battery`, < 0.5 W) without PSYS -> SoC Pkg (14.8 W, "SoC Pkg" badge).
    let acPkgReport = StatusReport(collected: 4_002, interval: 1.0, items: [
        StatusItem(id: StatusIDs.batteryCharge, group: .battery, title: "Charge", unit: "%",
                   number: 80, source: "SAMPowerSource", sampled: 4_002),
        StatusItem(id: StatusIDs.batteryState, group: .battery, title: "Charging",
                   text: "on AC, not charging", source: "SAMPowerSource", sampled: 4_002),
        StatusItem(id: StatusIDs.batteryPower, group: .battery, title: "Power",
                   text: "0.2 W from the battery", source: "SAMPowerSource", sampled: 4_002),
        StatusItem(id: StatusIDs.powerPkgW, group: .power, title: "Package RAPL", unit: "W",
                   number: 14.8, source: "kern.bigsurf_sched.energy", sampled: 4_002),
    ])
    h.daemon.emit(acPkgReport)
    let splitPkg = CockpitTelemetryExtractor.powerSplit(from: m)
    check(splitPkg.boardWatts == 14.8 && splitPkg.powerSourceLabel == "SoC Pkg",
          "AC trickle < 0.5 W without PSYS falls back to SoC Pkg (14.8 W) with SoC Pkg label")
    check(m.menuBarPillText == "14.8W" && m.widgetSnapshot().boardWatts == 14.8,
          "menu-bar pill and WidgetSnapshot fall back to SoC Pkg when PSYS is absent")

    // 3. True battery discharge >= 0.5 W (`9.4 W from the battery`) stays authoritative even when PSYS is present.
    let dischargingReport = StatusReport(collected: 4_004, interval: 1.0, items: [
        StatusItem(id: StatusIDs.batteryCharge, group: .battery, title: "Charge", unit: "%",
                   number: 79, source: "SAMPowerSource", sampled: 4_004),
        StatusItem(id: StatusIDs.batteryState, group: .battery, title: "Charging",
                   text: "on battery", source: "SAMPowerSource", sampled: 4_004),
        StatusItem(id: StatusIDs.batteryPower, group: .battery, title: "Power",
                   text: "9.4 W from the battery", source: "SAMPowerSource", sampled: 4_004),
        StatusItem(id: StatusIDs.powerPsysW, group: .power, title: "Platform RAPL", unit: "W",
                   number: 11.2, source: "kern.bigsurf_sched.energy", sampled: 4_004),
        StatusItem(id: StatusIDs.powerPkgW, group: .power, title: "Package RAPL", unit: "W",
                   number: 6.8, source: "kern.bigsurf_sched.energy", sampled: 4_004),
    ])
    h.daemon.emit(dischargingReport)
    let splitDischarge = CockpitTelemetryExtractor.powerSplit(from: m)
    check(splitDischarge.boardWatts == 9.4 && splitDischarge.powerSourceLabel == nil,
          "true battery discharge >= 0.5 W stays 9.4 W with nil fallback source")
}

/// Verifies `PanelMaterialStyle` metadata, `"Ace2.MaterialStyle"` persistence, `TileLayoutModel`
/// observation callbacks, and fallback to `.liquidGlass` when corrupt defaults exist.
func testPanelMaterialStylePersistence() {
    check(PanelMaterialStyle.allCases == [.liquidGlass, .clearGlass, .frosted],
          "PanelMaterialStyle exposes liquidGlass, clearGlass, and frosted in order")
    check(PanelMaterialStyle.liquidGlass.rawValue == "liquid-glass"
          && PanelMaterialStyle.clearGlass.rawValue == "clear-glass"
          && PanelMaterialStyle.frosted.rawValue == "frosted",
          "PanelMaterialStyle raw values match Ace2.MaterialStyle wire keys")
    check(PanelMaterialStyle.liquidGlass.usesLiquidGlass
          && PanelMaterialStyle.clearGlass.usesLiquidGlass
          && !PanelMaterialStyle.frosted.usesLiquidGlass,
          "usesLiquidGlass is true for liquidGlass/clearGlass and false for frosted")
    check(PanelMaterialStyle.liquidGlass.title == "Liquid Glass"
          && PanelMaterialStyle.clearGlass.title == "Clear Glass"
          && PanelMaterialStyle.frosted.title == "Frosted",
          "PanelMaterialStyle display titles")
    check(PanelMaterialStyle.liquidGlass.shortTitle == "Liquid"
          && PanelMaterialStyle.clearGlass.shortTitle == "Clear"
          && PanelMaterialStyle.frosted.shortTitle == "Frosted"
          && PanelMaterialStyle.liquidGlass.symbol == "sparkles"
          && PanelMaterialStyle.clearGlass.symbol == "drop"
          && PanelMaterialStyle.frosted.symbol == "rectangle.portrait.on.rectangle.portrait",
          "PanelMaterialStyle switcher short titles and SF Symbols")

    let suiteName = "org.bigsurf.ace.tests.material.\(UUID().uuidString)"
    let defaults = UserDefaults(suiteName: suiteName)!
    defer { defaults.removePersistentDomain(forName: suiteName) }

    let store = TileLayoutStore(defaults: defaults)
    let model = TileLayoutModel(store: store)
    var changeNotifications = 0
    model.onChange = { changeNotifications += 1 }

    check(store.materialStyle == .liquidGlass && model.materialStyle == .liquidGlass,
          "fresh TileLayoutStore and TileLayoutModel default to .liquidGlass")

    model.setMaterialStyle(.clearGlass)
    check(store.materialStyle == .clearGlass
          && model.materialStyle == .clearGlass
          && defaults.string(forKey: "Ace2.MaterialStyle") == "clear-glass"
          && changeNotifications == 1,
          "setMaterialStyle(.clearGlass) updates model, persists Ace2.MaterialStyle, and fires onChange")

    model.setMaterialStyle(.clearGlass)
    check(changeNotifications == 1, "setting identical materialStyle is a no-op")

    let reloadedClear = TileLayoutStore(defaults: defaults)
    check(reloadedClear.materialStyle == .clearGlass && reloadedClear.materialStyle.usesLiquidGlass,
          "reloaded TileLayoutStore restores .clearGlass")

    model.setMaterialStyle(.frosted)
    let reloadedFrosted = TileLayoutStore(defaults: defaults)
    check(reloadedFrosted.materialStyle == .frosted && !reloadedFrosted.materialStyle.usesLiquidGlass,
          "reloaded TileLayoutStore restores .frosted")

    defaults.set("unknown-material", forKey: "Ace2.MaterialStyle")
    let fallbackStore = TileLayoutStore(defaults: defaults)
    check(fallbackStore.materialStyle == .liquidGlass,
          "unrecognized Ace2.MaterialStyle value falls back to .liquidGlass")

    // Lock-screen time tile catalog & tileQuickControl resolution across battery and adapter.
    let lockDef = TileCatalog.definition(for: "control.lock-time")
    check(lockDef?.defaultSize == .wide
          && lockDef?.supportedSizes == [.small, .wide]
          && lockDef?.kind == .quickControl(controlID: "system.lock-time"),
          "control.lock-time supports both 1x1 compact cycling and 2x1 4-preset capsule")
    check(TilePreset.compactControls.tiles.contains { $0.id == "control.lock-time" }
          && TilePreset.controlAndStats.tiles.contains { $0.id == "control.lock-time" },
          "compactControls and controlAndStats presets include control.lock-time")

    var sysState = FakeSystem.surface()
    sysState.lockTime = LockTime.Reading(displaySleep: [.battery: 2, .adapter: 10], gracePeriod: 0, screenSaverIdle: 0)
    let (lh, _) = systemModel(sysState)
    lh.daemon.emit(sampleCockpitStatus(at: 6_000)) // on battery
    check(lh.model.tileQuickControl("system.lock-time")?.value == "Locks after 2 min",
          "tileQuickControl(system.lock-time) reports active battery lock summary")
    let adapterStatus = StatusReport(collected: 6_010, interval: 2.0, items: [
        StatusItem(id: StatusIDs.batteryState, group: .battery, title: "Charging",
                   text: "charging", source: "SAMPowerSource", sampled: 6_010),
    ])
    lh.daemon.emit(adapterStatus)
    check(lh.model.tileQuickControl("system.lock-time")?.value == "Locks after 10 min",
          "tileQuickControl(system.lock-time) switches summary to adapter lock time when plugged in")

    // Thermal warning tint uses live CPU temperature/headroom only, never historical graph scrub samples.
    let liveHot = ThermalFanTelemetryData(
        pkgTempC: 92, coreMaxTempC: 90, skinMaxTempC: 44, wifiTempC: 49,
        headroomC: 3, fanRPM: 3_400,
        pkgTempSeries: [68, 70, 92], skinTempSeries: [40, 44], wifiTempSeries: [46, 49]
    )
    let liveCool = ThermalFanTelemetryData(
        pkgTempC: 72, coreMaxTempC: 74, skinMaxTempC: 41, wifiTempC: 45,
        headroomC: nil, fanRPM: 0,
        pkgTempSeries: [93, 91, 72], skinTempSeries: [44, 41], wifiTempSeries: [49, 45]
    )
    check(liveHot.isHighTemperatureWarning && liveHot.resolvedHeadroomC == 3,
          "live 92 °C package / 3 °C headroom keeps thermal warning active despite cooler history samples")
    check(!liveCool.isHighTemperatureWarning && liveCool.resolvedHeadroomC == 21,
          "live 72 °C package / 74 °C hottest core clears thermal warning despite >= 90 °C historical peak")

    // Hecate 1x1 (.small) and 2x1 (.wide) glass tone keeps problem precedence when Screen Recording is denied.
    let fakeHecate = FakeHecateControls(HecateState(
        installed: true, running: true, health: "degraded", screenRecording: false, usbState: "ready"
    ))
    let hecateModel = AppModel(makeDaemon: { FakeDaemon() }, deliver: { $0() }, after: { _, _ in }, hecate: fakeHecate)
    hecateModel.refreshHecate()
    let hecatePrimary = hecateModel.hecateQuickModule?.controls.first
    check(hecatePrimary?.problem == true
          && hecatePrimary?.glassTone(size: .small) == .problem
          && hecatePrimary?.glassTone(size: .wide) == .problem,
          "resizing Hecate tile to 1x1 preserves problem alarm glass tone while Screen Recording is denied")
}

func runTileCatalogTests() {
    testTileCatalogInventoryAndSearch()
    testTileAddRemoveResizeReorderAndPersistence()
    testDenseColumnBinPacking()
    testMenuBarPillSleepGateAndFormatting()
    testWidgetSnapshotThrottleAndQuietMarkFreeze()
    testWidgetIntentExecution()
    testWidgetIntentFileAndDarwinBridge()
    testAcChargeLimitPowerFallback()
    testPanelMaterialStylePersistence()
}
