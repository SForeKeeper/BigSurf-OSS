// SPDX-License-Identifier: BSD-3-Clause
// App Group file wire schemas shared between BigSurf Ace.app and BigSurfAceWidgets.appex
// in ~/Library/Group Containers/EXAMPLE123.org.bigsurf.ace:
//   - widget-snapshot.json: written atomically by BigSurf Ace.app while the screen is lit
//     and read by BigSurfAceWidgets.appex without XPC from the sandboxed extension;
//   - widget-intent.json: written atomically by interactive Desktop Widget AppIntents
//     before posting notify_post("org.bigsurf.ace.widget-intent") for BigSurf Ace.app to consume.
import Foundation

/// Compact 60-sample sparkline series carried in a `WidgetSnapshot`.
/// Each array is ordered oldest-to-newest and capped at `WidgetSnapshot.maxSparklinePoints`
/// so a serialized snapshot stays under a few kilobytes for `chronod` timeline reloads.
public struct WidgetSparklines: Codable, Equatable, Sendable {
    public var boardWatts: [Double]
    public var pkgWatts: [Double]
    public var pp0Watts: [Double]
    public var pp1Watts: [Double]
    public var socRestWatts: [Double]
    public var pCoreLoad: [Double]
    public var eCoreLoad: [Double]
    public var gpuUsage: [Double]
    public var mediaRc6Active: [Double]
    public var liveFps: [Double]
    public var pkgTempC: [Double]
    public var skinMaxTempC: [Double]
    public var wifiTempC: [Double]
    public var wifiTxMbps: [Double]

    public init(boardWatts: [Double] = [], pkgWatts: [Double] = [], pp0Watts: [Double] = [],
                pp1Watts: [Double] = [], socRestWatts: [Double] = [], pCoreLoad: [Double] = [],
                eCoreLoad: [Double] = [], gpuUsage: [Double] = [], mediaRc6Active: [Double] = [],
                liveFps: [Double] = [], pkgTempC: [Double] = [], skinMaxTempC: [Double] = [],
                wifiTempC: [Double] = [], wifiTxMbps: [Double] = []) {
        self.boardWatts = Self.trim(boardWatts)
        self.pkgWatts = Self.trim(pkgWatts)
        self.pp0Watts = Self.trim(pp0Watts)
        self.pp1Watts = Self.trim(pp1Watts)
        self.socRestWatts = Self.trim(socRestWatts)
        self.pCoreLoad = Self.trim(pCoreLoad)
        self.eCoreLoad = Self.trim(eCoreLoad)
        self.gpuUsage = Self.trim(gpuUsage)
        self.mediaRc6Active = Self.trim(mediaRc6Active)
        self.liveFps = Self.trim(liveFps)
        self.pkgTempC = Self.trim(pkgTempC)
        self.skinMaxTempC = Self.trim(skinMaxTempC)
        self.wifiTempC = Self.trim(wifiTempC)
        self.wifiTxMbps = Self.trim(wifiTxMbps)
    }

    public init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        self.init(
            boardWatts: try c.decodeIfPresent([Double].self, forKey: .boardWatts) ?? [],
            pkgWatts: try c.decodeIfPresent([Double].self, forKey: .pkgWatts) ?? [],
            pp0Watts: try c.decodeIfPresent([Double].self, forKey: .pp0Watts) ?? [],
            pp1Watts: try c.decodeIfPresent([Double].self, forKey: .pp1Watts) ?? [],
            socRestWatts: try c.decodeIfPresent([Double].self, forKey: .socRestWatts) ?? [],
            pCoreLoad: try c.decodeIfPresent([Double].self, forKey: .pCoreLoad) ?? [],
            eCoreLoad: try c.decodeIfPresent([Double].self, forKey: .eCoreLoad) ?? [],
            gpuUsage: try c.decodeIfPresent([Double].self, forKey: .gpuUsage) ?? [],
            mediaRc6Active: try c.decodeIfPresent([Double].self, forKey: .mediaRc6Active) ?? [],
            liveFps: try c.decodeIfPresent([Double].self, forKey: .liveFps) ?? [],
            pkgTempC: try c.decodeIfPresent([Double].self, forKey: .pkgTempC) ?? [],
            skinMaxTempC: try c.decodeIfPresent([Double].self, forKey: .skinMaxTempC) ?? [],
            wifiTempC: try c.decodeIfPresent([Double].self, forKey: .wifiTempC) ?? [],
            wifiTxMbps: try c.decodeIfPresent([Double].self, forKey: .wifiTxMbps) ?? []
        )
    }

    private static func trim(_ values: [Double]) -> [Double] {
        values.count <= WidgetSnapshot.maxSparklinePoints
            ? values
            : Array(values.suffix(WidgetSnapshot.maxSparklinePoints))
    }
}

/// Snapshot of Surface hardware telemetry, compact sparklines, and quick-control states
/// shared between `BigSurf Ace.app` and `BigSurfAceWidgets.appex`.
public struct WidgetSnapshot: Codable, Equatable, Sendable {
    public static let schemaVersion = 1
    public static let maxSparklinePoints = 60
    public static let appGroupIdentifier = "EXAMPLE123.org.bigsurf.ace"
    public static let fileName = "widget-snapshot.json"

    public var schemaVersion: Int
    /// Unix timestamp (`TimeInterval` since 1970) when this snapshot was produced.
    public var capturedAt: Double
    /// Active status collection cadence in seconds.
    public var interval: Double

    // Battery & Per-Domain Power
    public var batteryChargePct: Double?
    public var batteryState: String?
    public var batteryTimeRemaining: String?
    public var onBattery: Bool?
    public var boardWatts: Double?
    public var pkgWatts: Double?
    public var pp0Watts: Double?
    public var pp1Watts: Double?
    public var socRestWatts: Double?
    public var psysWatts: Double?

    // Lunar Lake CPU Clusters & Scheduler
    public var pCoreLoadPct: Double?
    public var eCoreLoadPct: Double?
    public var pCoreMHz: Double?
    public var eCoreMHz: Double?
    public var schedRoute: String?
    public var schedBinds: Double?

    // Xe2 GPU, Media Engine & VRR Display
    public var gpuUsagePct: Double?
    public var gt0MHz: Double?
    public var gt1MHz: Double?
    public var gt0Rc6Pct: Double?
    public var gt1Rc6Pct: Double?
    public var liveFps: Double?
    public var panelRefreshHz: Double?
    public var vrrActive: String?

    // Thermals & Fan
    public var pkgTempC: Double?
    public var coreMaxTempC: Double?
    public var skinMaxTempC: Double?
    public var wifiTempC: Double?
    public var thermalHeadroomC: Double?
    public var fanRPM: Double?

    // Runtime Standby & Package C-States
    public var standbyEverydayStatus: String?
    public var standbyIntervals: Double?
    public var standbyFailures: Double?
    public var standbyLastDurationS: Double?
    public var standbyLastPkgW: Double?
    public var standbyLastPc2Pct: Double?
    public var standbyLastPc6Pct: Double?
    public var standbyLastPc10Pct: Double?

    // Wi-Fi 7 & Bluetooth
    public var wifiSummary: String?
    public var wifiTxMbps: Double?
    public var wifiRxMbps: Double?
    public var wifiPowerSave: String?
    public var bluetoothSummary: String?

    // Compact 60-point sparklines
    public var sparklines: WidgetSparklines

    // Quick-control states for interactive Desktop Widgets
    public var adapterMode: String?
    public var touchOn: Bool?
    public var fnLock: Bool?
    public var chargeLimit: Int?
    public var hecateRunning: Bool
    public var hecateStreaming: Bool

    public init(schemaVersion: Int = WidgetSnapshot.schemaVersion,
                capturedAt: Double,
                interval: Double = StatusWatch.defaultInterval,
                batteryChargePct: Double? = nil,
                batteryState: String? = nil,
                batteryTimeRemaining: String? = nil,
                onBattery: Bool? = nil,
                boardWatts: Double? = nil,
                pkgWatts: Double? = nil,
                pp0Watts: Double? = nil,
                pp1Watts: Double? = nil,
                socRestWatts: Double? = nil,
                psysWatts: Double? = nil,
                pCoreLoadPct: Double? = nil,
                eCoreLoadPct: Double? = nil,
                pCoreMHz: Double? = nil,
                eCoreMHz: Double? = nil,
                schedRoute: String? = nil,
                schedBinds: Double? = nil,
                gpuUsagePct: Double? = nil,
                gt0MHz: Double? = nil,
                gt1MHz: Double? = nil,
                gt0Rc6Pct: Double? = nil,
                gt1Rc6Pct: Double? = nil,
                liveFps: Double? = nil,
                panelRefreshHz: Double? = nil,
                vrrActive: String? = nil,
                pkgTempC: Double? = nil,
                coreMaxTempC: Double? = nil,
                skinMaxTempC: Double? = nil,
                wifiTempC: Double? = nil,
                thermalHeadroomC: Double? = nil,
                fanRPM: Double? = nil,
                standbyEverydayStatus: String? = nil,
                standbyIntervals: Double? = nil,
                standbyFailures: Double? = nil,
                standbyLastDurationS: Double? = nil,
                standbyLastPkgW: Double? = nil,
                standbyLastPc2Pct: Double? = nil,
                standbyLastPc6Pct: Double? = nil,
                standbyLastPc10Pct: Double? = nil,
                wifiSummary: String? = nil,
                wifiTxMbps: Double? = nil,
                wifiRxMbps: Double? = nil,
                wifiPowerSave: String? = nil,
                bluetoothSummary: String? = nil,
                sparklines: WidgetSparklines = WidgetSparklines(),
                adapterMode: String? = nil,
                touchOn: Bool? = nil,
                fnLock: Bool? = nil,
                chargeLimit: Int? = nil,
                hecateRunning: Bool = false,
                hecateStreaming: Bool = false) {
        self.schemaVersion = schemaVersion
        self.capturedAt = capturedAt
        self.interval = interval
        self.batteryChargePct = batteryChargePct
        self.batteryState = batteryState
        self.batteryTimeRemaining = batteryTimeRemaining
        self.onBattery = onBattery
        self.boardWatts = boardWatts
        self.pkgWatts = pkgWatts
        self.pp0Watts = pp0Watts
        self.pp1Watts = pp1Watts
        self.socRestWatts = socRestWatts
        self.psysWatts = psysWatts
        self.pCoreLoadPct = pCoreLoadPct
        self.eCoreLoadPct = eCoreLoadPct
        self.pCoreMHz = pCoreMHz
        self.eCoreMHz = eCoreMHz
        self.schedRoute = schedRoute
        self.schedBinds = schedBinds
        self.gpuUsagePct = gpuUsagePct
        self.gt0MHz = gt0MHz
        self.gt1MHz = gt1MHz
        self.gt0Rc6Pct = gt0Rc6Pct
        self.gt1Rc6Pct = gt1Rc6Pct
        self.liveFps = liveFps
        self.panelRefreshHz = panelRefreshHz
        self.vrrActive = vrrActive
        self.pkgTempC = pkgTempC
        self.coreMaxTempC = coreMaxTempC
        self.skinMaxTempC = skinMaxTempC
        self.wifiTempC = wifiTempC
        self.thermalHeadroomC = thermalHeadroomC
        self.fanRPM = fanRPM
        self.standbyEverydayStatus = standbyEverydayStatus
        self.standbyIntervals = standbyIntervals
        self.standbyFailures = standbyFailures
        self.standbyLastDurationS = standbyLastDurationS
        self.standbyLastPkgW = standbyLastPkgW
        self.standbyLastPc2Pct = standbyLastPc2Pct
        self.standbyLastPc6Pct = standbyLastPc6Pct
        self.standbyLastPc10Pct = standbyLastPc10Pct
        self.wifiSummary = wifiSummary
        self.wifiTxMbps = wifiTxMbps
        self.wifiRxMbps = wifiRxMbps
        self.wifiPowerSave = wifiPowerSave
        self.bluetoothSummary = bluetoothSummary
        self.sparklines = sparklines
        self.adapterMode = adapterMode
        self.touchOn = touchOn
        self.fnLock = fnLock
        self.chargeLimit = chargeLimit
        self.hecateRunning = hecateRunning
        self.hecateStreaming = hecateStreaming
    }

    /// Builds a `WidgetSnapshot` from an optional `StatusReport`, sparklines, and quick-control state.
    /// Unavailable items map to `nil` so widgets never display missing hardware as zero.
    public static func from(report: StatusReport?,
                            capturedAt: Double? = nil,
                            sparklines: WidgetSparklines = WidgetSparklines(),
                            adapterMode: String? = nil,
                            touchOn: Bool? = nil,
                            fnLock: Bool? = nil,
                            chargeLimit: Int? = nil,
                            hecateRunning: Bool = false,
                            hecateStreaming: Bool = false) -> WidgetSnapshot {
        func num(_ id: String) -> Double? {
            guard let item = report?.item(id), item.available else { return nil }
            return item.number
        }
        func txt(_ id: String) -> String? {
            guard let item = report?.item(id), item.available else { return nil }
            return item.text
        }
        let stateText = txt(StatusIDs.batteryState)
        let resolvedFnLock = fnLock ?? txt(StatusIDs.coverFnLock).flatMap {
            $0 == "on" ? true : ($0 == "off" ? false : nil)
        }
        let psys = num(StatusIDs.powerPsysW) ?? num(StatusIDs.batterySystemPower)
        let pkg = num(StatusIDs.powerPkgW) ?? num(StatusIDs.batteryPackagePower)
        let resolvedBoard = ResolvedBoardPower.resolve(
            boardWatts: report?.batteryDischargeOrIdleWatts(psysAvailable: (psys ?? 0) > 0.5),
            psysWatts: psys,
            pkgWatts: pkg
        )
        return WidgetSnapshot(
            capturedAt: capturedAt ?? report?.collected ?? 0,
            interval: report?.interval ?? StatusWatch.defaultInterval,
            batteryChargePct: num(StatusIDs.batteryCharge),
            batteryState: stateText,
            batteryTimeRemaining: txt(StatusIDs.batteryTime),
            onBattery: stateText.map { $0 == "on battery" },
            boardWatts: resolvedBoard.watts,
            pkgWatts: pkg,
            pp0Watts: num(StatusIDs.powerPp0W),
            pp1Watts: num(StatusIDs.powerPp1W),
            socRestWatts: num(StatusIDs.powerSocRestW),
            psysWatts: psys,
            pCoreLoadPct: num(StatusIDs.cpuPLoadPct),
            eCoreLoadPct: num(StatusIDs.cpuELoadPct),
            pCoreMHz: num(StatusIDs.cpuPMHz),
            eCoreMHz: num(StatusIDs.cpuEMHz),
            schedRoute: txt(StatusIDs.schedRoute),
            schedBinds: num(StatusIDs.schedBinds),
            gpuUsagePct: num(StatusIDs.gpuUsage),
            gt0MHz: num(StatusIDs.gpuGt0MHz),
            gt1MHz: num(StatusIDs.gpuGt1MHz),
            gt0Rc6Pct: num(StatusIDs.gpuGt0Rc6Pct),
            gt1Rc6Pct: num(StatusIDs.gpuGt1Rc6Pct),
            liveFps: num(StatusIDs.displayLiveFps),
            panelRefreshHz: num(StatusIDs.displayPanelRefresh),
            vrrActive: txt(StatusIDs.displayVrrActive),
            pkgTempC: num(StatusIDs.temperatureCpuPackage),
            coreMaxTempC: num(StatusIDs.temperatureCoreMax),
            skinMaxTempC: report?.skinMaxTemperatureC,
            wifiTempC: num(StatusIDs.temperatureWifi),
            thermalHeadroomC: num(StatusIDs.temperatureHeadroomC),
            fanRPM: num(StatusIDs.temperatureFan),
            standbyEverydayStatus: txt(StatusIDs.standbyEverydayStatus),
            standbyIntervals: num(StatusIDs.standbyIntervals),
            standbyFailures: num(StatusIDs.standbyFailures),
            standbyLastDurationS: num(StatusIDs.standbyLastDurationS),
            standbyLastPkgW: num(StatusIDs.standbyLastPkgW),
            standbyLastPc2Pct: num(StatusIDs.standbyLastPc2Pct),
            standbyLastPc6Pct: num(StatusIDs.standbyLastPc6Pct),
            standbyLastPc10Pct: num(StatusIDs.standbyLastPc10Pct),
            wifiSummary: txt(StatusIDs.networkWifi),
            wifiTxMbps: num(StatusIDs.networkWifiTxMbps),
            wifiRxMbps: num(StatusIDs.networkWifiRxMbps),
            wifiPowerSave: txt(StatusIDs.networkWifiPowerSave),
            bluetoothSummary: txt(StatusIDs.networkBluetooth),
            sparklines: sparklines,
            adapterMode: adapterMode,
            touchOn: touchOn,
            fnLock: resolvedFnLock,
            chargeLimit: chargeLimit,
            hecateRunning: hecateRunning,
            hecateStreaming: hecateStreaming
        )
    }

    public func encoded() -> Data {
        WireCoding.encode(self)
    }

    /// Decodes a snapshot and verifies `schemaVersion == WidgetSnapshot.schemaVersion`.
    public static func decode(_ data: Data) -> WidgetSnapshot? {
        guard let decoded = WireCoding.decode(WidgetSnapshot.self, data),
              decoded.schemaVersion == Self.schemaVersion else { return nil }
        return decoded
    }

    /// Snapshot file URL inside the shared App Group container, or nil if the container is unavailable.
    public static func defaultFileURL(fileManager: FileManager = .default) -> URL? {
        fileManager.containerURL(forSecurityApplicationGroupIdentifier: appGroupIdentifier)?
            .appendingPathComponent(fileName, isDirectory: false)
    }

    /// Atomically writes the snapshot JSON to `url` so a concurrent widget timeline read never observes a partial file.
    @discardableResult
    public func write(to url: URL) -> Bool {
        let directory = url.deletingLastPathComponent()
        try? FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        guard let _ = try? encoded().write(to: url, options: .atomic) else { return false }
        return true
    }

    public static func read(from url: URL) -> WidgetSnapshot? {
        guard let data = try? Data(contentsOf: url) else { return nil }
        return decode(data)
    }
}

/// Interactive actions offered by `SurfaceQuickControlsWidget` and consumed by `BigSurf Ace.app`.
public enum WidgetIntentAction: String, Codable, CaseIterable, Equatable, Sendable {
    case cyclePowerMode = "cycle-power-mode"
    case toggleTouch = "toggle-touch"
    case toggleFnLock = "toggle-fn-lock"
    case toggleChargeLimit = "toggle-charge-limit"
    case toggleHecate = "toggle-hecate"
    case markProblem = "mark-problem"
}

/// Atomic command payload written by `BigSurfAceWidgets.appex` into the shared App Group container
/// before posting `WidgetIntentCommand.notificationName` to wake `BigSurf Ace.app`.
public struct WidgetIntentCommand: Codable, Equatable, Sendable {
    public static let schemaVersion = 1
    public static let fileName = "widget-intent.json"
    public static let notificationName = "org.bigsurf.ace.widget-intent"

    public var schemaVersion: Int
    /// Unique request identifier so `BigSurf Ace.app` deduplicates repeated Darwin notifications.
    public var id: String
    /// Unix timestamp (`TimeInterval` since 1970) when the user triggered the widget button.
    public var issuedAt: Double
    public var command: WidgetIntentAction
    /// Target state computed from the snapshot at click time (`"performance"`, `"balanced"`, `"saver"`,
    /// `"on"`, `"off"`, `"80"`, `"100"`, `"start"`, `"stop"`, or `"widget"` for field marks).
    public var targetValue: String?

    public init(schemaVersion: Int = WidgetIntentCommand.schemaVersion,
                id: String = UUID().uuidString,
                issuedAt: Double,
                command: WidgetIntentAction,
                targetValue: String? = nil) {
        self.schemaVersion = schemaVersion
        self.id = id
        self.issuedAt = issuedAt
        self.command = command
        self.targetValue = targetValue
    }

    public func encoded() -> Data {
        WireCoding.encode(self)
    }

    public static func decode(_ data: Data) -> WidgetIntentCommand? {
        guard let decoded = WireCoding.decode(WidgetIntentCommand.self, data),
              decoded.schemaVersion == Self.schemaVersion else { return nil }
        return decoded
    }

    public static func defaultFileURL(fileManager: FileManager = .default) -> URL? {
        fileManager.containerURL(forSecurityApplicationGroupIdentifier: WidgetSnapshot.appGroupIdentifier)?
            .appendingPathComponent(fileName, isDirectory: false)
    }

    @discardableResult
    public func write(to url: URL) -> Bool {
        let directory = url.deletingLastPathComponent()
        try? FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        guard (try? encoded().write(to: url, options: .atomic)) != nil else { return false }
        return true
    }

    public static func read(from url: URL) -> WidgetIntentCommand? {
        guard let data = try? Data(contentsOf: url) else { return nil }
        return decode(data)
    }
}
