// SPDX-License-Identifier: BSD-3-Clause
// Read-only hardware telemetry and status readings aced collects from BigSurf
// drivers' registry entries, sysctls, NVRAM and ESP records, consumed by the
// Status pane, Quick Panel / Cockpit tiles, TelemetryHistoryModel and
// WidgetSnapshot. Each item carries its timestamp, unit and driver
// source, or why it is unavailable.
import Foundation

/// Watch cadence bounds and standard presets shared by aced and its clients.
public enum StatusWatch {
    /// Background Status pane and default `watchStatus` cadence when a client omits `interval`.
    public static let defaultInterval = 5.0
    /// Menu-bar live telemetry pill cadence while the screen is lit.
    public static let pillInterval = 2.0
    /// Interactive Quick Panel and Full-Screen Hardware Cockpit cadence.
    public static let cockpitInterval = 1.0
    public static let minInterval = 0.5
    public static let maxInterval = 30.0
    public static let range = minInterval...maxInterval

    /// Clamps a requested watch interval to `0.5...30.0` s, substituting `defaultInterval` for nil or non-finite input.
    public static func clamp(_ interval: Double?) -> Double {
        guard let interval, interval.isFinite else { return defaultInterval }
        return min(max(interval, minInterval), maxInterval)
    }
}

public enum StatusGroup: String, Codable, CaseIterable, Sendable {
    case battery, temperatures, cover, displays, graphics, power, watchdog, network, kit
    public var title: String {
        switch self {
        case .battery: return "Battery"
        case .temperatures: return "Temperatures"
        case .cover: return "Type Cover"
        case .displays: return "Displays"
        case .graphics: return "Graphics"
        case .power: return "Power engine"
        case .watchdog: return "Watchdog"
        case .network: return "Wi-Fi and Bluetooth"
        case .kit: return "Kit and fallbacks"
        }
    }
}

public struct StatusItem: Codable, Equatable, Sendable {
    public var id: String
    public var group: StatusGroup
    public var title: String
    /// The unit of `number`; nil for text.
    public var unit: String?
    public var number: Double?
    public var text: String?
    /// Why there is no reading; nil when there is one.
    public var unavailable: String?
    /// The driver key or sysctl the value comes from, with the publishing file:line.
    public var source: String
    /// Unix time of the read that produced this value.
    public var sampled: Double
    /// seconds since the driver's last good reading, set while the driver holds that reading after
    /// failed reads (SAMTelemetry BatteryStale); nil while the value is current.
    public var age: Double?

    public init(id: String, group: StatusGroup, title: String, unit: String? = nil, number: Double? = nil,
                text: String? = nil, unavailable: String? = nil, source: String, sampled: Double) {
        self.id = id; self.group = group; self.title = title; self.unit = unit; self.number = number
        self.text = text; self.unavailable = unavailable; self.source = source; self.sampled = sampled
    }

    public var available: Bool { unavailable == nil && (number != nil || text != nil) }

    /// The value as the pane shows it.
    public var display: String {
        if unavailable != nil { return "Unavailable" }
        if let number {
            let digits = unit == "Hz" ? 2 : (number.rounded() == number ? 0 : 1)
            let n = String(format: "%.\(digits)f", number)
            return unit.map { n + " " + $0 } ?? n
        }
        return text ?? "No reading"
    }
}

public struct StatusReport: Codable, Equatable, Sendable {
    public var version: Int = AceWire.protocolVersion
    /// Unix time of the collection.
    public var collected: Double
    /// Active collection cadence in seconds while at least one client watches.
    public var interval: Double
    public var items: [StatusItem]
    public init(collected: Double, interval: Double, items: [StatusItem]) {
        self.collected = collected; self.interval = interval; self.items = items
    }
    public func item(_ id: String) -> StatusItem? { items.first { $0.id == id } }

    /// Whole-board power in watts: keeps true battery discharge watts whenever `>= 0.5 W`, and falls
    /// back to platform RAPL (`power.psys-w` / `battery.system-power` > `0.5 W`) or package RAPL
    /// (`power.pkg-w` / `battery.package-power` > `0.5 W`) when the battery is idle on AC.
    public var boardPowerWatts: Double? {
        ResolvedBoardPower.from(report: self).watts
    }

    /// Raw battery terminal power in watts for `ResolvedBoardPower`, preferring platform RAPL when
    /// `battery.power` reports charging current (`into the battery`) rather than board discharge.
    public func batteryDischargeOrIdleWatts(psysAvailable: Bool = false) -> Double? {
        guard let batt = item(StatusIDs.batteryPower), batt.available else { return nil }
        if let n = batt.number { return abs(n) }
        guard let text = batt.text else { return nil }
        if text.hasPrefix("none:") { return 0 }
        guard let watts = Self.leadingWatts(text) else { return nil }
        if text.hasSuffix("into the battery"), psysAvailable { return nil }
        return watts
    }

    /// Highest SAM board/skin temperature in °C across available `temperature.sam.<n>` entries.
    public var skinMaxTemperatureC: Double? {
        items.lazy
            .filter { $0.id.hasPrefix(StatusIDs.temperatureSamPrefix) && $0.available }
            .compactMap(\.number)
            .max()
    }

    private static func leadingWatts(_ text: String) -> Double? {
        guard let space = text.firstIndex(of: " "), text[space...].hasPrefix(" W"),
              let value = Double(text[..<space]), value.isFinite else { return nil }
        return abs(value)
    }
}

/// Stable status item identifiers shared across `aced`, Quick Panel tiles, telemetry graphs, and Desktop Widgets.
public enum StatusIDs {
    // Type Cover & Flex Keyboard
    public static let coverConnection = "cover.connection"
    public static let coverIdentity = "cover.identity"
    public static let coverParked = "cover.parked"
    public static let coverFnLock = "cover.fn-lock"
    /// "reported" once the active cover has sent Fn to the host.
    public static let fnKey = "cover.fn-key"
    public static let coverPosture = "cover.posture"

    // Battery & Whole-Board Power
    public static let batteryCharge = "battery.charge"
    public static let batteryState = "battery.state"
    public static let batteryCycles = "battery.cycles"
    public static let batteryTime = "battery.time"
    public static let batteryPower = "battery.power"
    public static let batteryPackagePower = "battery.package-power"
    public static let batterySystemPower = "battery.system-power"
    public static let batteryChargerPower = "battery.charger-power"
    public static let batteryDesign = "battery.design"
    public static let batteryFull = "battery.full"
    public static let batteryHealth = "battery.health"
    public static let batteryChargeLimit = "battery.charge-limit"

    // Per-Domain RAPL Power (W)
    public static let powerPp0W = "power.pp0-w"
    public static let powerPp1W = "power.pp1-w"
    public static let powerSocRestW = "power.soc-rest-w"
    public static let powerPkgW = "power.pkg-w"
    public static let powerPsysW = "power.psys-w"

    // Power Engine & Scheduler
    public static let powerEngine = "power.engine"
    public static let powerCap = "power.cap"
    public static let powerTrips = "power.trips"
    public static let powerLosses = "power.losses"
    public static let powerBoost = "power.boost"
    public static let powerScheduler = "power.scheduler"
    public static let schedRoute = "sched.route"
    public static let schedBinds = "sched.binds"

    // Standby & Package C-States
    public static let standbyEverydayStatus = "standby.everyday-status"
    public static let standbyIntervals = "standby.intervals"
    public static let standbyFailures = "standby.failures"
    public static let standbyLastDurationS = "standby.last-duration-s"
    public static let standbyLastPkgW = "standby.last-pkg-w"
    public static let standbyLastPc2Pct = "standby.last-pc2-pct"
    public static let standbyLastPc6Pct = "standby.last-pc6-pct"
    public static let standbyLastPc10Pct = "standby.last-pc10-pct"

    // Lunar Lake CPU Clusters & Per-Core (0..7)
    public static let cpuCoreCount = 8
    public static let cpuPLoadPct = "cpu.p-load-pct"
    public static let cpuELoadPct = "cpu.e-load-pct"
    public static let cpuPMHz = "cpu.p-mhz"
    public static let cpuEMHz = "cpu.e-mhz"
    public static func cpuCoreLoadPct(_ core: Int) -> String { "cpu.core.\(core).load-pct" }
    public static func cpuCoreMHz(_ core: Int) -> String { "cpu.core.\(core).mhz" }
    public static func cpuCoreTempC(_ core: Int) -> String { "cpu.core.\(core).temp-c" }

    // Temperatures & Fan
    public static let temperatureSam = "temperature.sam"
    public static let temperatureSamPrefix = "temperature.sam."
    public static let temperatureFan = "temperature.fan"
    public static let temperatureCpuPackage = "temperature.cpu-package"
    public static let temperatureCoreMax = "temperature.core-max"
    public static let temperatureHeadroomC = "temperature.headroom-c"
    public static let temperatureWifi = "temperature.wifi"

    // Xe2 GPU, Media Engine & VRR Display
    public static let gpuUsage = "gpu.usage"
    public static let gpuRenderUsage = "gpu.render-usage"
    public static let gpuVideoUsage = "gpu.video-usage"
    public static let gpuBlitUsage = "gpu.blit-usage"
    public static let gpuComputeUsage = "gpu.compute-usage"
    public static let gpuGt0MHz = "gpu.gt0-mhz"
    public static let gpuGt1MHz = "gpu.gt1-mhz"
    public static let gpuGt0Rc6Pct = "gpu.gt0-rc6-pct"
    public static let gpuGt1Rc6Pct = "gpu.gt1-rc6-pct"
    public static let displayPanelResolution = "display.panel.resolution"
    public static let displayPanelRefresh = "display.panel.refresh"
    public static let displayLiveFps = "display.live-fps"
    public static let displayVrrActive = "display.vrr-active"

    // Wi-Fi 7 & Bluetooth
    public static let networkWifi = "network.wifi"
    public static let networkWifiTxMbps = "network.wifi-tx-mbps"
    public static let networkWifiRxMbps = "network.wifi-rx-mbps"
    public static let networkWifiPowerSave = "network.wifi-power-save"
    public static let networkBluetooth = "network.bluetooth"

    // Watchdog & Kit
    public static let watchdogMode = "watchdog.mode"
    public static let watchdogFailures = "watchdog.failures"
    public static let watchdogLastFailure = "watchdog.last-failure"
    public static let watchdogDisk = "watchdog.disk"
    public static let kitOpenCore = "kit.opencore"
    public static let kitBootArgs = "kit.boot-args"
    public static let kitInstalled = "kit.installed"
}
