// SPDX-License-Identifier: BSD-3-Clause
// App Group snapshot reader, optimistic quick-control state mutator, and
// sandbox-safe AppIntent command dispatcher for BigSurfAceWidgets.appex.
// Reads ~/Library/Group Containers/EXAMPLE123.org.bigsurf.ace/widget-snapshot.json
// produced by BigSurf Ace.app while the screen is lit, and writes widget-intent.json
// plus a Darwin notify_post("org.bigsurf.ace.widget-intent") when an interactive
// Desktop Widget button runs, requiring zero XPC or temporary sandbox exceptions.
import Foundation
import notify

/// Stable widget kind identifiers shared between `WidgetConfiguration` and targeted `WidgetCenter` reloads.
public enum SurfaceWidgetKind {
    public static let power = "SurfacePowerWidget"
    public static let compute = "SurfaceComputeWidget"
    public static let thermalStandby = "SurfaceThermalStandbyWidget"
    public static let quickControls = "SurfaceQuickControlsWidget"
}

/// Shared storage, optimistic mutation, and formatting helpers for all four Surface widgets.
public enum SurfaceWidgetStore {
    /// Calm 5-minute fallback timeline reload interval.
    /// Never `.atEnd`: while the display is lit `BigSurf Ace.app` reloads timelines after writing snapshots,
    /// and while the display is asleep `chronod` stays quiet so dark standby remains under 1.0 W.
    public static let timelineFallbackInterval: TimeInterval = 300

    /// Lunar Lake package `TJMax` in °C (`StatusCollector` thermal headroom reference).
    public static let packageTjMaxC: Double = 95.0

    /// Seconds during which `SurfaceQuickControlsWidget` highlights "Marked" after a field-mark tap.
    public static let markConfirmationWindowS: TimeInterval = 15.0
    public static let markTimestampFileName = "widget-last-mark.txt"

    private static let lock = NSLock()
    private static var _overrideContainerDirectory: URL?

    /// Host-test container override so AddressSanitizer tests never touch `~/Library/Group Containers`.
    public static var overrideContainerDirectory: URL? {
        get { lock.lock(); defer { lock.unlock() }; return _overrideContainerDirectory }
        set { lock.lock(); defer { lock.unlock() }; _overrideContainerDirectory = newValue }
    }

    public static func containerDirectory(fileManager: FileManager = .default) -> URL? {
        if let override = overrideContainerDirectory {
            return override
        }
        return fileManager.containerURL(forSecurityApplicationGroupIdentifier: WidgetSnapshot.appGroupIdentifier)
    }

    public static func snapshotURL(fileManager: FileManager = .default) -> URL? {
        containerDirectory(fileManager: fileManager)?
            .appendingPathComponent(WidgetSnapshot.fileName, isDirectory: false)
    }

    public static func intentURL(fileManager: FileManager = .default) -> URL? {
        containerDirectory(fileManager: fileManager)?
            .appendingPathComponent(WidgetIntentCommand.fileName, isDirectory: false)
    }

    public static func markTimestampURL(fileManager: FileManager = .default) -> URL? {
        containerDirectory(fileManager: fileManager)?
            .appendingPathComponent(markTimestampFileName, isDirectory: false)
    }

    /// Reads the latest `WidgetSnapshot` from the shared App Group container, or nil when absent or corrupt.
    public static func loadSnapshot(fileManager: FileManager = .default) -> WidgetSnapshot? {
        guard let url = snapshotURL(fileManager: fileManager) else { return nil }
        return WidgetSnapshot.read(from: url)
    }

    /// Reads the Unix timestamp of the last widget-triggered field mark, if any.
    public static func loadLastMarkTimestamp(fileManager: FileManager = .default) -> Double? {
        guard let url = markTimestampURL(fileManager: fileManager),
              let raw = try? String(contentsOf: url, encoding: .utf8),
              let ts = Double(raw.trimmingCharacters(in: .whitespacesAndNewlines)),
              ts.isFinite else { return nil }
        return ts
    }

    /// Cycles adapter power mode in `Performance -> Balanced -> Saver -> Performance` order.
    public static func nextPowerMode(after current: String?) -> String {
        switch current?.lowercased() {
        case "performance", "auto":
            return "balanced"
        case "balanced":
            return BatteryPolicy.saver
        case BatteryPolicy.saver:
            return "performance"
        default:
            return "balanced"
        }
    }

    /// Applies an interactive widget control optimistically to `widget-snapshot.json`, writes `widget-intent.json`
    /// atomically into the shared App Group container, and posts `org.bigsurf.ace.widget-intent` via `notifyd`.
    @discardableResult
    public static func dispatch(_ action: WidgetIntentAction,
                                now: Date = Date(),
                                fileManager: FileManager = .default) -> WidgetIntentCommand {
        let timestamp = now.timeIntervalSince1970
        var snapshot = loadSnapshot(fileManager: fileManager) ?? WidgetSnapshot(capturedAt: timestamp)
        let targetValue: String?

        switch action {
        case .cyclePowerMode:
            let next = nextPowerMode(after: snapshot.adapterMode)
            snapshot.adapterMode = next
            targetValue = next
        case .toggleTouch:
            let next = !(snapshot.touchOn ?? true)
            snapshot.touchOn = next
            targetValue = next ? "on" : "off"
        case .toggleFnLock:
            let next = !(snapshot.fnLock ?? false)
            snapshot.fnLock = next
            targetValue = next ? "on" : "off"
        case .toggleChargeLimit:
            let next = (snapshot.chargeLimit == 80) ? 100 : 80
            snapshot.chargeLimit = next
            targetValue = String(next)
        case .toggleHecate:
            let next = !snapshot.hecateStreaming
            snapshot.hecateStreaming = next
            if next {
                snapshot.hecateRunning = true
            }
            targetValue = next ? "start" : "stop"
        case .markProblem:
            targetValue = "widget"
            if let markURL = markTimestampURL(fileManager: fileManager) {
                try? fileManager.createDirectory(at: markURL.deletingLastPathComponent(), withIntermediateDirectories: true)
                try? String(format: "%.3f\n", timestamp).data(using: .utf8)?.write(to: markURL, options: .atomic)
            }
        }

        if action != .markProblem, let snapURL = snapshotURL(fileManager: fileManager) {
            snapshot.write(to: snapURL)
        }

        let command = WidgetIntentCommand(issuedAt: timestamp, command: action, targetValue: targetValue)
        if let cmdURL = intentURL(fileManager: fileManager) {
            command.write(to: cmdURL)
        }
        _ = notify_post(WidgetIntentCommand.notificationName)
        return command
    }
}

/// Formatting and normalization helpers shared by widget views and host tests.
public enum SurfaceWidgetFormatting {
    public static func watts(_ value: Double?, precision: Int = 1) -> String {
        guard let value, value.isFinite else { return "—" }
        return String(format: "%.\(precision)f W", value)
    }

    public static func wattsNumber(_ value: Double?, precision: Int = 1) -> String {
        guard let value, value.isFinite else { return "—" }
        return String(format: "%.\(precision)f", value)
    }

    public static func percent(_ value: Double?, decimals: Int = 0) -> String {
        guard let value, value.isFinite else { return "—" }
        return String(format: "%.\(decimals)f%%", value)
    }

    public static func tempC(_ value: Double?) -> String {
        guard let value, value.isFinite else { return "—" }
        return String(format: "%.0f°C", value.rounded())
    }

    public static func tempShort(_ value: Double?) -> String {
        guard let value, value.isFinite else { return "—" }
        return String(format: "%.0f°", value.rounded())
    }

    public static func frequency(_ mhz: Double?) -> String {
        guard let mhz, mhz.isFinite else { return "—" }
        if mhz >= 1000 {
            return String(format: "%.2f GHz", mhz / 1000.0)
        }
        return String(format: "%.0f MHz", mhz.rounded())
    }

    public static func hz(_ value: Double?) -> String {
        guard let value, value.isFinite else { return "—" }
        return String(format: "%.0f Hz", value.rounded())
    }

    public static func fan(_ rpm: Double?) -> String {
        guard let rpm, rpm.isFinite else { return "—" }
        let rounded = Int(rpm.rounded())
        return rounded == 0 ? "0 RPM · Silent" : "\(rounded) RPM"
    }

    public static func fanShort(_ rpm: Double?) -> String {
        guard let rpm, rpm.isFinite else { return "—" }
        let rounded = Int(rpm.rounded())
        return rounded == 0 ? "Silent" : "\(rounded) RPM"
    }

    /// Headroom in °C before Lunar Lake's 95 °C package limit (`thermalHeadroomC` or `95 - pkgTempC`).
    public static func headroomC(_ snapshot: WidgetSnapshot) -> Double? {
        if let h = snapshot.thermalHeadroomC, h.isFinite {
            return max(0, h)
        }
        if let pkg = snapshot.pkgTempC, pkg.isFinite {
            return max(0, SurfaceWidgetStore.packageTjMaxC - pkg)
        }
        return nil
    }

    /// Concise `` dark-standby summary (`"0.93 W · 53% PC10 · 65 s"`), or status fallback when no interval exists.
    public static func standbyHeadline(_ snapshot: WidgetSnapshot) -> String {
        var parts: [String] = []
        if let w = snapshot.standbyLastPkgW, w.isFinite {
            parts.append(String(format: "%.2f W", w))
        }
        if let pc10 = snapshot.standbyLastPc10Pct, pc10.isFinite {
            parts.append(String(format: "%.0f%% PC10", pc10.rounded()))
        }
        if let dur = snapshot.standbyLastDurationS, dur.isFinite {
            if dur >= 600 {
                parts.append(String(format: "%.0f m", (dur / 60.0).rounded()))
            } else {
                parts.append(String(format: "%.0f s", dur.rounded()))
            }
        }
        if !parts.isEmpty {
            return parts.joined(separator: " · ")
        }
        if let status = snapshot.standbyEverydayStatus, !status.isEmpty {
            return status
        }
        return "No dark-standby interval yet"
    }

    public static func powerModeTitle(_ mode: String?) -> String {
        switch mode?.lowercased() {
        case "performance": return "Performance"
        case "balanced": return "Balanced"
        case BatteryPolicy.saver: return "Saver"
        case "auto": return "Automatic"
        default: return "Balanced"
        }
    }

    public static func powerModeShort(_ mode: String?) -> String {
        switch mode?.lowercased() {
        case "performance": return "Perf"
        case "balanced": return "Balanced"
        case BatteryPolicy.saver: return "Saver"
        case "auto": return "Auto"
        default: return "Auto"
        }
    }

    /// Normalizes a sparkline sample series into `0...1` coordinates while filtering non-finite points.
    /// Returns an empty array when fewer than two finite samples are present so callers draw a calm baseline.
    public static func normalizedPoints(_ series: [Double],
                                        fixedRange: ClosedRange<Double>? = nil) -> [Double] {
        let finite = series.filter(\.isFinite)
        guard finite.count >= 2 else { return [] }
        let lo: Double
        let hi: Double
        if let fixedRange {
            lo = fixedRange.lowerBound
            hi = fixedRange.upperBound
        } else {
            let rawMin = finite.min() ?? 0
            let rawMax = finite.max() ?? 1
            if rawMax - rawMin < 0.001 {
                lo = max(0, rawMin - 1.0)
                hi = rawMax + 1.0
            } else {
                let pad = (rawMax - rawMin) * 0.08
                lo = max(0, rawMin - pad)
                hi = rawMax + pad
            }
        }
        let span = max(0.0001, hi - lo)
        return finite.map { min(1.0, max(0.0, ($0 - lo) / span)) }
    }
}

extension WidgetSnapshot {
    /// Representative Surface Pro 11 (Lunar Lake + Xe2 + VRR + standby) preview snapshot
    /// shown only in the macOS Widget Gallery before adding a widget or when `context.isPreview` has no live data.
    public static var galleryPreview: WidgetSnapshot {
        let n = 40
        let board = (0..<n).map { i -> Double in
            let t = Double(i) / Double(n - 1)
            return 6.2 + 2.4 * sin(t * .pi * 2.6) + 0.9 * cos(t * .pi * 5.2)
        }
        let pkg = board.enumerated().map { idx, b in
            max(1.8, b * 0.58 + 0.35 * sin(Double(idx) * 0.4))
        }
        let pLoad = (0..<n).map { i -> Double in
            let t = Double(i) / Double(n - 1)
            return 22.0 + 18.0 * sin(t * .pi * 3.0) + 7.0 * cos(t * .pi * 7.0)
        }
        let eLoad = (0..<n).map { i -> Double in
            let t = Double(i) / Double(n - 1)
            return 14.0 + 9.0 * cos(t * .pi * 2.2)
        }
        let gpu = (0..<n).map { i -> Double in
            let t = Double(i) / Double(n - 1)
            return 16.0 + 14.0 * sin(t * .pi * 2.4 + 0.7)
        }
        let fps = (0..<n).map { i -> Double in
            i % 7 == 0 ? 60.0 : 120.0
        }
        let pkgTemp = (0..<n).map { i -> Double in
            let t = Double(i) / Double(n - 1)
            return 44.0 + 4.5 * sin(t * .pi * 1.8)
        }
        let skinTemp = (0..<n).map { i -> Double in
            let t = Double(i) / Double(n - 1)
            return 34.5 + 1.8 * sin(t * .pi * 1.4)
        }
        let wifiTemp = (0..<n).map { i -> Double in
            let t = Double(i) / Double(n - 1)
            return 39.0 + 2.1 * cos(t * .pi * 1.6)
        }

        return WidgetSnapshot(
            capturedAt: Date().timeIntervalSince1970,
            interval: StatusWatch.pillInterval,
            batteryChargePct: 82,
            batteryState: "on battery",
            batteryTimeRemaining: "5:40",
            onBattery: true,
            boardWatts: 6.4,
            pkgWatts: 3.7,
            pp0Watts: 1.5,
            pp1Watts: 1.1,
            socRestWatts: 1.1,
            psysWatts: 6.4,
            pCoreLoadPct: 24,
            eCoreLoadPct: 15,
            pCoreMHz: 3400,
            eCoreMHz: 2100,
            schedRoute: "P+E interactive",
            schedBinds: 128,
            gpuUsagePct: 19,
            gt0MHz: 1150,
            gt1MHz: 600,
            gt0Rc6Pct: 78,
            gt1Rc6Pct: 92,
            liveFps: 120,
            panelRefreshHz: 120,
            vrrActive: "48–120 Hz ProMotion",
            pkgTempC: 46,
            coreMaxTempC: 48,
            skinMaxTempC: 35,
            wifiTempC: 40,
            thermalHeadroomC: 49,
            fanRPM: 0,
            standbyEverydayStatus: "0.93 W · clean",
            standbyIntervals: 6,
            standbyFailures: 0,
            standbyLastDurationS: 65,
            standbyLastPkgW: 0.93,
            standbyLastPc2Pct: 24,
            standbyLastPc6Pct: 18,
            standbyLastPc10Pct: 53,
            wifiSummary: "Wi-Fi 7 · 6 GHz · 320 MHz",
            wifiTxMbps: 840,
            wifiRxMbps: 1120,
            wifiPowerSave: "active",
            bluetoothSummary: "Flex Keyboard · 89%",
            sparklines: WidgetSparklines(
                boardWatts: board,
                pkgWatts: pkg,
                pp0Watts: pkg.map { $0 * 0.42 },
                pp1Watts: pkg.map { $0 * 0.30 },
                socRestWatts: pkg.map { $0 * 0.28 },
                pCoreLoad: pLoad,
                eCoreLoad: eLoad,
                gpuUsage: gpu,
                mediaRc6Active: gpu.map { max(2, $0 * 0.4) },
                liveFps: fps,
                pkgTempC: pkgTemp,
                skinMaxTempC: skinTemp,
                wifiTempC: wifiTemp
            ),
            adapterMode: "balanced",
            touchOn: true,
            fnLock: false,
            chargeLimit: 80,
            hecateRunning: true,
            hecateStreaming: false
        )
    }
}
