// SPDX-License-Identifier: BSD-3-Clause
// Pure-Swift view-data extractors mapping `AppModel`'s `StatusReport`, `TelemetryHistoryModel`,
// and `HecateState` into structured snapshots for the 7 hardware telemetry tile families.
// Core catalog types, 2D bin-packing, and `UserDefaults` persistence live in `Shared/AceTileLayout.swift`
// so both `BigSurf Ace.app` and host `ace-app-tests` share one schema.
import Foundation

public struct PowerSplitTelemetryData: Equatable, Sendable {
    public var boardWatts: Double?
    public var powerSourceLabel: String?
    public var psysWatts: Double?
    public var pkgWatts: Double?
    public var pp0Watts: Double?
    public var pp1Watts: Double?
    public var socRestWatts: Double?
    public var batteryChargePct: Double?
    public var batteryState: String?
    public var batteryTime: String?
    public var onBattery: Bool?
    public var boardSeries: [Double]
    public var pp0Series: [Double]
    public var pp1Series: [Double]
    public var socSeries: [Double]
    public var pkgSeries: [Double]
}

public struct StandbyTelemetryData: Equatable, Sendable {
    public var statusText: String?
    public var intervals: Int?
    public var failures: Int?
    public var lastDurationS: Double?
    public var lastPkgW: Double?
    public var pc2Pct: Double?
    public var pc6Pct: Double?
    public var pc10Pct: Double?

    /// Compact headline summary (`"0.93 W · 53% PC10 · 65 s"`) when a standby cycle has been recorded.
    public var headline: String {
        guard let w = lastPkgW else {
            return statusText ?? "No standby cycle recorded yet"
        }
        var parts = [String(format: "%.2f W", w)]
        if let pc10 = pc10Pct {
            parts.append(String(format: "%.0f%% PC10", pc10))
        }
        if let dur = lastDurationS {
            parts.append(String(format: "%.0f s", dur))
        }
        return parts.joined(separator: " · ")
    }
}

public struct CpuCoreTelemetryReading: Equatable, Identifiable, Sendable {
    public let index: Int
    public let isPerformanceCore: Bool
    public var loadPct: Double?
    public var mhz: Double?
    public var tempC: Double?

    public var id: Int { index }
    public var shortLabel: String { (isPerformanceCore ? "P" : "E") + "\(index)" }
}

public struct CpuClusterTelemetryData: Equatable, Sendable {
    public var pLoadPct: Double?
    public var eLoadPct: Double?
    public var pMHz: Double?
    public var eMHz: Double?
    public var schedRoute: String?
    public var schedBinds: Int?
    public var cores: [CpuCoreTelemetryReading]
    public var pLoadSeries: [Double]
    public var eLoadSeries: [Double]

    public var schedBadge: String {
        guard let route = schedRoute, !route.isEmpty else { return "Sched Idle" }
        if route.lowercased().contains("installed") || route.lowercased().contains("active") {
            if let binds = schedBinds, binds > 0 {
                return "UI→P · \(binds)"
            }
            return "UI→P Active"
        }
        return route
    }
}

public struct GpuVrrTelemetryData: Equatable, Sendable {
    public var gpuUsagePct: Double?
    public var renderPct: Double?
    public var videoPct: Double?
    public var computePct: Double?
    public var blitPct: Double?
    public var gt0MHz: Double?
    public var gt1MHz: Double?
    public var gt0Rc6Pct: Double?
    public var gt1Rc6Pct: Double?
    public var liveFps: Double?
    public var panelRefreshHz: Double?
    public var vrrActive: String?
    public var gpuSeries: [Double]
    public var mediaSeries: [Double]
    public var fpsSeries: [Double]

    public var isVrrOn: Bool {
        guard let vrrActive else { return false }
        let lower = vrrActive.lowercased()
        return lower.hasPrefix("on") || lower.contains("vrr") || lower.contains("promotion")
    }
}

public struct ThermalFanTelemetryData: Equatable, Sendable {
    public static let tjMaxCelsius = 95.0
    public static let warningCelsius = 90.0

    public var pkgTempC: Double?
    public var coreMaxTempC: Double?
    public var skinMaxTempC: Double?
    public var wifiTempC: Double?
    public var headroomC: Double?
    public var fanRPM: Double?
    public var pkgTempSeries: [Double]
    public var skinTempSeries: [Double]
    public var wifiTempSeries: [Double]

    /// Remaining margin below Lunar Lake's 95 °C TjMax, falling back to `95 - max(pkgTempC, coreMaxTempC)` when
    /// explicit headroom is absent (matching `StatusCollector` `temperature.headroom-c`).
    public var resolvedHeadroomC: Double? {
        if let headroomC, headroomC.isFinite { return max(0, headroomC) }
        let hottest = [pkgTempC, coreMaxTempC].compactMap { $0?.isFinite == true ? $0 : nil }.max()
        if let hottest { return max(0, Self.tjMaxCelsius - hottest) }
        return nil
    }

    /// True when live CPU temperature is within 5 °C of Lunar Lake's 95 °C thermal trip (`>= 90 °C` live
    /// package or hottest core, or `headroomC <= 5 °C`). Uses live telemetry only so scrubbing historical
    /// samples in `ThermalHeadroomGraphView` never clears or triggers an active warning; indicates a live
    /// temperature warning rather than `MSR_IA32_THERM_STATUS` PROCHOT throttling
    /// (`intel_thermal_interrupt` in `drivers/thermal/intel/therm_throt.c`).
    public var isHighTemperatureWarning: Bool {
        if let headroomC, headroomC.isFinite, headroomC <= Self.tjMaxCelsius - Self.warningCelsius {
            return true
        }
        if let hottest = [pkgTempC, coreMaxTempC].compactMap({ $0?.isFinite == true ? $0 : nil }).max() {
            return hottest >= Self.warningCelsius
        }
        return false
    }
}

public struct NetworkLinksTelemetryData: Equatable, Sendable {
    public var wifiSummary: String?
    public var txMbps: Double?
    public var rxMbps: Double?
    public var powerSave: String?
    public var bluetoothSummary: String?
    public var coverConnection: String?
    public var coverIdentity: String?
    public var txMbpsSeries: [Double]

    /// Resolves whether the Surface Pro Flex / Type Cover is attached over SAM UART or connected over BLE.
    public var flexLinkBadge: String {
        let bt = (bluetoothSummary ?? "").lowercased()
        let conn = (coverConnection ?? "").lowercased()
        if conn.contains("attached") || conn == "wired" || conn.contains("uart") {
            return "Wired UART"
        }
        if bt.contains("flex ble") || bt.contains("ble") || conn.contains("ble") || conn.contains("bluetooth") {
            return "Detached BLE"
        }
        if conn.contains("detached") {
            return "Detached"
        }
        return coverConnection ?? "No Cover"
    }

    /// Extracts concise link mode and width (for example `"EHT 320 MHz"`) from `network.wifi`.
    public var linkModeBadge: String {
        guard let wifiSummary, !wifiSummary.isEmpty else { return "Offline" }
        let parts = wifiSummary.split(separator: ",").map { $0.trimmingCharacters(in: .whitespaces) }
        if parts.count >= 2 {
            return parts[1]
        }
        return parts[0]
    }
}

public struct HecateStreamTelemetryData: Equatable, Sendable {
    public var installed: Bool
    public var running: Bool
    public var isStreaming: Bool
    public var usbConnected: Bool
    public var pairingPending: Bool
    public var isZeroCopyVAAPI: Bool
    public var codecLabel: String
    public var modeSummary: String
    public var clientSummary: String
    public var warningText: String?
}

/// Extracts typed telemetry view-data from `AppModel` without mutating model or hardware state.
public enum CockpitTelemetryExtractor {
    private static func num(_ report: StatusReport?, _ id: String) -> Double? {
        guard let item = report?.item(id), item.available else { return nil }
        return item.number
    }

    private static func txt(_ report: StatusReport?, _ id: String) -> String? {
        guard let item = report?.item(id), item.available else { return nil }
        return item.text
    }

    public static func powerSplit(from model: AppModel) -> PowerSplitTelemetryData {
        let r = model.status
        let h = model.telemetry
        let psys = num(r, StatusIDs.powerPsysW) ?? num(r, StatusIDs.batterySystemPower)
        let pkg = num(r, StatusIDs.powerPkgW) ?? num(r, StatusIDs.batteryPackagePower) ?? h.pkgWatts.latest
        let resolved: ResolvedBoardPower
        if let r {
            resolved = ResolvedBoardPower.resolve(
                boardWatts: r.batteryDischargeOrIdleWatts(psysAvailable: (psys ?? 0) > 0.5),
                psysWatts: psys,
                pkgWatts: pkg
            )
        } else {
            resolved = ResolvedBoardPower.resolve(boardWatts: h.boardWatts.latest, psysWatts: psys, pkgWatts: pkg)
        }
        return PowerSplitTelemetryData(
            boardWatts: resolved.watts ?? h.boardWatts.latest,
            powerSourceLabel: resolved.fallbackSource,
            psysWatts: psys,
            pkgWatts: pkg,
            pp0Watts: num(r, StatusIDs.powerPp0W) ?? h.pp0Watts.latest,
            pp1Watts: num(r, StatusIDs.powerPp1W) ?? h.pp1Watts.latest,
            socRestWatts: num(r, StatusIDs.powerSocRestW) ?? h.socRestWatts.latest,
            batteryChargePct: num(r, StatusIDs.batteryCharge),
            batteryState: txt(r, StatusIDs.batteryState),
            batteryTime: txt(r, StatusIDs.batteryTime),
            onBattery: model.onBattery,
            boardSeries: h.boardWatts.values,
            pp0Series: h.pp0Watts.values,
            pp1Series: h.pp1Watts.values,
            socSeries: h.socRestWatts.values,
            pkgSeries: h.pkgWatts.values
        )
    }

    public static func standby(from model: AppModel) -> StandbyTelemetryData {
        let r = model.status
        return StandbyTelemetryData(
            statusText: txt(r, StatusIDs.standbyEverydayStatus),
            intervals: num(r, StatusIDs.standbyIntervals).map(Int.init),
            failures: num(r, StatusIDs.standbyFailures).map(Int.init),
            lastDurationS: num(r, StatusIDs.standbyLastDurationS),
            lastPkgW: num(r, StatusIDs.standbyLastPkgW),
            pc2Pct: num(r, StatusIDs.standbyLastPc2Pct),
            pc6Pct: num(r, StatusIDs.standbyLastPc6Pct),
            pc10Pct: num(r, StatusIDs.standbyLastPc10Pct)
        )
    }

    public static func cpuClusters(from model: AppModel) -> CpuClusterTelemetryData {
        let r = model.status
        let h = model.telemetry
        let cores = (0..<StatusIDs.cpuCoreCount).map { idx in
            CpuCoreTelemetryReading(
                index: idx,
                isPerformanceCore: idx < 4,
                loadPct: num(r, StatusIDs.cpuCoreLoadPct(idx)),
                mhz: num(r, StatusIDs.cpuCoreMHz(idx)),
                tempC: num(r, StatusIDs.cpuCoreTempC(idx))
            )
        }
        return CpuClusterTelemetryData(
            pLoadPct: num(r, StatusIDs.cpuPLoadPct) ?? h.pCoreLoad.latest,
            eLoadPct: num(r, StatusIDs.cpuELoadPct) ?? h.eCoreLoad.latest,
            pMHz: num(r, StatusIDs.cpuPMHz),
            eMHz: num(r, StatusIDs.cpuEMHz),
            schedRoute: txt(r, StatusIDs.schedRoute),
            schedBinds: num(r, StatusIDs.schedBinds).map(Int.init),
            cores: cores,
            pLoadSeries: h.pCoreLoad.values,
            eLoadSeries: h.eCoreLoad.values
        )
    }

    public static func gpuVrr(from model: AppModel) -> GpuVrrTelemetryData {
        let r = model.status
        let h = model.telemetry
        return GpuVrrTelemetryData(
            gpuUsagePct: num(r, StatusIDs.gpuUsage) ?? h.gpuUsage.latest,
            renderPct: num(r, StatusIDs.gpuRenderUsage),
            videoPct: num(r, StatusIDs.gpuVideoUsage),
            computePct: num(r, StatusIDs.gpuComputeUsage),
            blitPct: num(r, StatusIDs.gpuBlitUsage),
            gt0MHz: num(r, StatusIDs.gpuGt0MHz),
            gt1MHz: num(r, StatusIDs.gpuGt1MHz),
            gt0Rc6Pct: num(r, StatusIDs.gpuGt0Rc6Pct),
            gt1Rc6Pct: num(r, StatusIDs.gpuGt1Rc6Pct),
            liveFps: num(r, StatusIDs.displayLiveFps) ?? h.liveFps.latest,
            panelRefreshHz: num(r, StatusIDs.displayPanelRefresh),
            vrrActive: txt(r, StatusIDs.displayVrrActive),
            gpuSeries: h.gpuUsage.values,
            mediaSeries: h.mediaRc6Active.values,
            fpsSeries: h.liveFps.values
        )
    }

    public static func thermalsFan(from model: AppModel) -> ThermalFanTelemetryData {
        let r = model.status
        let h = model.telemetry
        return ThermalFanTelemetryData(
            pkgTempC: num(r, StatusIDs.temperatureCpuPackage) ?? h.pkgTempC.latest,
            coreMaxTempC: num(r, StatusIDs.temperatureCoreMax),
            skinMaxTempC: r?.skinMaxTemperatureC ?? h.skinMaxTempC.latest,
            wifiTempC: num(r, StatusIDs.temperatureWifi) ?? h.wifiTempC.latest,
            headroomC: num(r, StatusIDs.temperatureHeadroomC),
            fanRPM: num(r, StatusIDs.temperatureFan),
            pkgTempSeries: h.pkgTempC.values,
            skinTempSeries: h.skinMaxTempC.values,
            wifiTempSeries: h.wifiTempC.values
        )
    }

    public static func networkLinks(from model: AppModel) -> NetworkLinksTelemetryData {
        let r = model.status
        let h = model.telemetry
        return NetworkLinksTelemetryData(
            wifiSummary: txt(r, StatusIDs.networkWifi),
            txMbps: num(r, StatusIDs.networkWifiTxMbps) ?? h.wifiTxMbps.latest,
            rxMbps: num(r, StatusIDs.networkWifiRxMbps),
            powerSave: txt(r, StatusIDs.networkWifiPowerSave),
            bluetoothSummary: txt(r, StatusIDs.networkBluetooth),
            coverConnection: txt(r, StatusIDs.coverConnection),
            coverIdentity: txt(r, StatusIDs.coverIdentity),
            txMbpsSeries: h.wifiTxMbps.values
        )
    }

    public static func hecateStream(from model: AppModel) -> HecateStreamTelemetryData {
        let s = model.hecate
        let isVAAPI = s.encoder != "software"
        let codec: String
        let mode: String
        if let active = s.activeSession {
            codec = active.codec.isEmpty ? "HEVC" : active.codec.uppercased()
            if active.width > 0, active.height > 0 {
                let fpsPart = active.fps > 0 ? " @ \(active.fps) fps" : ""
                mode = "\(active.width)×\(active.height)\(fpsPart)"
            } else {
                mode = "Streaming"
            }
        } else {
            codec = isVAAPI ? "HEVC / H.264" : "Software"
            mode = s.running ? (s.usbConnected ? "USB Ready" : "Idle · Ready") : "Host Stopped"
        }

        let clientText: String
        if let connected = s.clients.first(where: \.connected) {
            clientText = connected.name + (s.usbConnected ? " · USB" : " · Wi-Fi")
        } else if let ready = s.readyClient {
            clientText = ready.name + " ready to extend"
        } else if !s.installed {
            clientText = "Hecate host not installed"
        } else {
            clientText = s.usbConnected ? "USB cable detected" : "No iPad session"
        }

        var warning: String? = model.hecateError
        if warning == nil, s.running, s.screenRecording == false {
            warning = "Grant Screen Recording in Privacy Settings"
        } else if warning == nil, s.restartRequired {
            warning = "Restart Hecate to apply encoder change"
        }

        return HecateStreamTelemetryData(
            installed: s.installed,
            running: s.running,
            isStreaming: s.isStreaming,
            usbConnected: s.usbConnected,
            pairingPending: s.pairingPending,
            isZeroCopyVAAPI: isVAAPI,
            codecLabel: codec,
            modeSummary: mode,
            clientSummary: clientText,
            warningText: warning
        )
    }
}
