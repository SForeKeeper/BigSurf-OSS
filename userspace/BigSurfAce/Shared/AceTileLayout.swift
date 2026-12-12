// SPDX-License-Identifier: BSD-3-Clause
// Customizable tile catalog, 2D dense grid bin-packer, UserDefaults layout store,
// Liquid Glass / Clear Glass / Frosted material style, menu-bar live pill configuration,
// and distributed widget-intent command parser shared by BigSurf Ace's Quick Panel /
// Full-Screen Cockpit and host unit tests.
import Foundation

/// Footprint of a tile inside the multi-column Quick Panel / Cockpit grid.
public enum TileSize: String, Codable, CaseIterable, Equatable, Hashable, Sendable {
    /// 1 column wide by 1 row tall.
    case small = "1x1"
    /// 2 columns wide by 1 row tall.
    case wide = "2x1"
    /// 2 columns wide by 2 rows tall.
    case medium = "2x2"
    /// 4 columns wide by 2 rows tall (clamped to grid width in 2-column compact mode).
    case large = "4x2"

    public var columns: Int {
        switch self {
        case .small: return 1
        case .wide, .medium: return 2
        case .large: return 4
        }
    }

    public var rows: Int {
        switch self {
        case .small, .wide: return 1
        case .medium, .large: return 2
        }
    }

    public var badge: String {
        switch self {
        case .small: return "1×1"
        case .wide: return "2×1"
        case .medium: return "2×2"
        case .large: return "4×2"
        }
    }

    public var title: String {
        switch self {
        case .small: return "Small"
        case .wide: return "Wide"
        case .medium: return "Medium"
        case .large: return "Large"
        }
    }

    /// Effective column span inside a grid with `gridColumns` columns, preserving stored `.large`
    /// preference while fitting inside 2-column `.compact` layouts without horizontal overflow.
    public func effectiveColumns(in gridColumns: Int) -> Int {
        min(columns, max(1, gridColumns))
    }

    /// Returns the next supported size in cyclic order, or `self` when `supported` has one entry.
    public func next(in supported: [TileSize]) -> TileSize {
        guard !supported.isEmpty else { return self }
        guard let idx = supported.firstIndex(of: self) else { return supported[0] }
        return supported[(idx + 1) % supported.count]
    }
}

/// Functional grouping used by `TileGallerySheet` and search filters.
public enum TileCategory: String, Codable, CaseIterable, Equatable, Hashable, Sendable {
    case controls
    case powerAndStandby
    case cpuAndScheduler
    case gpuAndDisplay
    case thermalsAndAcoustics
    case connectivityAndDevices

    public var title: String {
        switch self {
        case .controls: return "Controls"
        case .powerAndStandby: return "Power & Standby"
        case .cpuAndScheduler: return "CPU & Scheduler"
        case .gpuAndDisplay: return "GPU & Display"
        case .thermalsAndAcoustics: return "Thermals & Acoustics"
        case .connectivityAndDevices: return "Connectivity & Devices"
        }
    }

    public var symbol: String {
        switch self {
        case .controls: return "slider.horizontal.3"
        case .powerAndStandby: return "bolt.batteryblock.fill"
        case .cpuAndScheduler: return "cpu.fill"
        case .gpuAndDisplay: return "display.2"
        case .thermalsAndAcoustics: return "thermometer.medium"
        case .connectivityAndDevices: return "wifi"
        }
    }
}

/// One placed tile instance in the user's ordered grid layout.
public struct PlacedTile: Codable, Equatable, Hashable, Identifiable, Sendable {
    public var id: String
    public var size: TileSize

    public init(id: String, size: TileSize) {
        self.id = id
        self.size = size
    }
}

/// Elastic width and column geometry mode for the Quick Panel and Full-Screen Hardware Cockpit.
public enum PanelExpansionMode: String, Codable, CaseIterable, Equatable, Hashable, Sendable {
    /// 2-column Control-Center popover width.
    case compact
    /// 4-column multi-card dashboard width.
    case expanded
    /// 6-column mission-control hardware cockpit filling `screen.visibleFrame`.
    case fullScreen

    public var columns: Int {
        switch self {
        case .compact: return 2
        case .expanded: return 4
        case .fullScreen: return 6
        }
    }

    public var title: String {
        switch self {
        case .compact: return "Compact"
        case .expanded: return "Expanded"
        case .fullScreen: return "Full Cockpit"
        }
    }

    public var symbol: String {
        switch self {
        case .compact: return "rectangle.portrait.tophalf.inset.filled"
        case .expanded: return "rectangle.split.2x2"
        case .fullScreen: return "arrow.up.left.and.arrow.down.right"
        }
    }

    public var next: PanelExpansionMode {
        switch self {
        case .compact: return .expanded
        case .expanded: return .fullScreen
        case .fullScreen: return .compact
        }
    }
}

/// Visual backdrop mode for the Quick Panel and Full-Screen Hardware Cockpit.
/// `.liquidGlass` and `.clearGlass` render individual macOS 26 `SwiftUI.Glass` lenses per tile
/// over a transparent, shadowless borderless `NSPanel` so live desktop content shows through
/// inter-tile gaps; `.frosted` enables the unified `NSVisualEffectView` backdrop card.
public enum PanelMaterialStyle: String, CaseIterable, Codable, Equatable, Hashable, Sendable {
    /// macOS 26 Control Center `SwiftUI.Glass.regular` per-tile lenses over a clear window (default).
    case liquidGlass = "liquid-glass"
    /// Ultra-sheer `SwiftUI.Glass.clear` per-tile lenses over a clear window.
    case clearGlass = "clear-glass"
    /// Classic unified `NSVisualEffectView` backdrop card with framed panel shadow.
    case frosted = "frosted"

    /// True when tiles float as independent `SwiftUI.Glass` lenses over a clear window without an outer backdrop slab.
    public var usesLiquidGlass: Bool { self != .frosted }

    public var title: String {
        switch self {
        case .liquidGlass: return "Liquid Glass"
        case .clearGlass: return "Clear Glass"
        case .frosted: return "Frosted"
        }
    }

    public var shortTitle: String {
        switch self {
        case .liquidGlass: return "Liquid"
        case .clearGlass: return "Clear"
        case .frosted: return "Frosted"
        }
    }

    public var symbol: String {
        switch self {
        case .liquidGlass: return "sparkles"
        case .clearGlass: return "drop"
        case .frosted: return "rectangle.portrait.on.rectangle.portrait"
        }
    }
}

/// Resolves primary board power in watts and an optional fallback source label (`"PSYS"` or `"SoC Pkg"`).
/// On AC at a charge limit, `battery.power` reads `0.0–0.2 W` while the wall adapter feeds the board;
/// whenever `boardWatts == nil || abs(boardWatts) < 0.5`, this falls back to `psysWatts` (`> 0.5 W`) or
/// `pkgWatts` (`> 0.5 W`), while preserving true battery discharge watts whenever `>= 0.5 W`.
public struct ResolvedBoardPower: Equatable, Sendable {
    public var watts: Double?
    public var fallbackSource: String?

    public init(watts: Double?, fallbackSource: String? = nil) {
        self.watts = watts
        self.fallbackSource = fallbackSource
    }

    public static func resolve(boardWatts: Double?, psysWatts: Double?, pkgWatts: Double?) -> ResolvedBoardPower {
        if let b = boardWatts, b.isFinite, abs(b) >= 0.5 {
            return ResolvedBoardPower(watts: abs(b), fallbackSource: nil)
        }
        if let psys = psysWatts, psys.isFinite, psys > 0.5 {
            return ResolvedBoardPower(watts: psys, fallbackSource: "PSYS")
        }
        if let pkg = pkgWatts, pkg.isFinite, pkg > 0.5 {
            return ResolvedBoardPower(watts: pkg, fallbackSource: "SoC Pkg")
        }
        return ResolvedBoardPower(watts: boardWatts, fallbackSource: nil)
    }

    public static func from(report: StatusReport?) -> ResolvedBoardPower {
        guard let report else { return ResolvedBoardPower(watts: nil, fallbackSource: nil) }
        func num(_ id: String) -> Double? {
            guard let item = report.item(id), item.available else { return nil }
            return item.number
        }
        let psys = num(StatusIDs.powerPsysW) ?? num(StatusIDs.batterySystemPower)
        let pkg = num(StatusIDs.powerPkgW) ?? num(StatusIDs.batteryPackagePower)
        return resolve(
            boardWatts: report.batteryDischargeOrIdleWatts(psysAvailable: (psys ?? 0) > 0.5),
            psysWatts: psys,
            pkgWatts: pkg
        )
    }
}

/// Toggleable `Stats`-style live readings shown inline beside the menu-bar icon.
/// All flags default to `false` so zero background status polling occurs unless enabled.
public struct MenuBarPillConfig: Codable, Equatable, Hashable, Sendable {
    public var showPower: Bool
    public var showCpuGpu: Bool
    public var showTemp: Bool
    public var showFps: Bool

    public init(showPower: Bool = false, showCpuGpu: Bool = false,
                showTemp: Bool = false, showFps: Bool = false) {
        self.showPower = showPower
        self.showCpuGpu = showCpuGpu
        self.showTemp = showTemp
        self.showFps = showFps
    }

    public var anyEnabled: Bool {
        showPower || showCpuGpu || showTemp || showFps
    }

    /// True only when at least one pill is enabled and the display is awake.
    public func shouldWatchStatus(screenAsleep: Bool) -> Bool {
        anyEnabled && !screenAsleep
    }

    /// Formats the enabled readings from `report` into a compact tabular menu-bar string
    /// (for example `"6.2W · 43°C"`), or returns `nil` when disabled or no readings are available.
    public func format(report: StatusReport?) -> String? {
        guard anyEnabled, let report else { return nil }
        func num(_ id: String) -> Double? {
            guard let item = report.item(id), item.available else { return nil }
            return item.number
        }
        var parts: [String] = []
        if showPower {
            if let watts = ResolvedBoardPower.from(report: report).watts {
                parts.append(String(format: "%.1fW", watts))
            }
        }
        if showCpuGpu {
            var util: [String] = []
            if let p = num(StatusIDs.cpuPLoadPct), let e = num(StatusIDs.cpuELoadPct) {
                util.append(String(format: "C%.0f%%", (p + e) * 0.5))
            } else if let p = num(StatusIDs.cpuPLoadPct) {
                util.append(String(format: "C%.0f%%", p))
            }
            if let g = num(StatusIDs.gpuUsage) {
                util.append(String(format: "G%.0f%%", g))
            }
            if !util.isEmpty {
                parts.append(util.joined(separator: " "))
            }
        }
        if showTemp {
            if let temp = num(StatusIDs.temperatureCpuPackage) ?? num(StatusIDs.temperatureCoreMax) {
                parts.append(String(format: "%.0f°C", temp))
            }
        }
        if showFps {
            if let fps = num(StatusIDs.displayLiveFps) ?? num(StatusIDs.displayPanelRefresh) {
                parts.append(String(format: "%.0fHz", fps))
            }
        }
        return parts.isEmpty ? nil : parts.joined(separator: " · ")
    }
}

/// First-hand hardware telemetry and live-graph families backed by `StatusIDs` and `TelemetryHistoryModel`.
public enum TelemetryTileFamily: String, Codable, CaseIterable, Equatable, Hashable, Sendable {
    case powerSplit = "stats.power-split"
    case standby = "stats.standby"
    case cpuClusters = "stats.cpu-clusters"
    case gpuVrr = "stats.gpu-vrr"
    case thermalsFan = "stats.thermals-fan"
    case networkLinks = "stats.network-links"
    case hecateStream = "stats.hecate-stream"
}

/// Underlying behavior and data source for a catalog tile.
public enum TileKind: Codable, Equatable, Hashable, Sendable {
    /// Renders one `QuickControl` from `AppModel` (system or `aced` setting).
    case quickControl(controlID: String)
    /// Renders Hecate iPad Start/Extend/Disconnect, VA-API/Software encoder, and inline 4-digit PIN pairing.
    case hecateControl
    /// Renders one of the 7 live hardware telemetry / SwiftUI `Canvas` graph cards.
    case telemetry(family: TelemetryTileFamily)
    /// Renders a hardware status readout paired with an optional setting action or pane link.
    case statusReadout(primaryStatusID: String, settingID: String?, targetPaneRawValue: String)
    /// Renders the `` zero-animation quiet-window "Mark a Problem" incident button.
    case fieldMark
    /// Launches a specific settings or diagnostics pane in BigSurf Ace.
    case paneLauncher(paneRawValue: String)
}

/// Immutable catalog metadata describing one selectable control or telemetry tile.
public struct TileDefinition: Equatable, Identifiable, Sendable {
    public let id: String
    public let title: String
    public let subtitle: String
    public let symbol: String
    public let category: TileCategory
    public let defaultSize: TileSize
    public let supportedSizes: [TileSize]
    public let keywords: [String]
    public let kind: TileKind

    public init(id: String, title: String, subtitle: String, symbol: String,
                category: TileCategory, defaultSize: TileSize, supportedSizes: [TileSize],
                keywords: [String] = [], kind: TileKind) {
        self.id = id
        self.title = title
        self.subtitle = subtitle
        self.symbol = symbol
        self.category = category
        self.defaultSize = defaultSize
        self.supportedSizes = supportedSizes.isEmpty ? [defaultSize] : supportedSizes
        self.keywords = keywords
        self.kind = kind
    }
}

/// Built-in curated layouts selectable from the Customize toolbar.
public enum TilePreset: String, Codable, CaseIterable, Equatable, Hashable, Sendable {
    case compactControls = "compact-controls"
    case controlAndStats = "control-and-stats"
    case fullHardwareCockpit = "full-hardware-cockpit"

    public static let defaultPreset: TilePreset = .controlAndStats

    public var title: String {
        switch self {
        case .compactControls: return "Compact Controls"
        case .controlAndStats: return "Control + Stats"
        case .fullHardwareCockpit: return "Full Hardware Cockpit"
        }
    }

    public var subtitle: String {
        switch self {
        case .compactControls: return "Essential everyday Surface & macOS switches and sliders"
        case .controlAndStats: return "Everyday controls paired with live Lunar Lake & Xe2 graphs"
        case .fullHardwareCockpit: return "Complete 6-column mission-control instrument deck"
        }
    }

    public var symbol: String {
        switch self {
        case .compactControls: return "switch.2"
        case .controlAndStats: return "chart.xyaxis.line"
        case .fullHardwareCockpit: return "gauge.with.dots.needle.67percent"
        }
    }

    public var recommendedExpansion: PanelExpansionMode {
        switch self {
        case .compactControls: return .compact
        case .controlAndStats: return .compact
        case .fullHardwareCockpit: return .fullScreen
        }
    }

    public var tiles: [PlacedTile] {
        switch self {
        case .compactControls:
            return [
                PlacedTile(id: "control.brightness", size: .wide),
                PlacedTile(id: "control.volume", size: .wide),
                PlacedTile(id: "control.touch-power", size: .small),
                PlacedTile(id: "control.night-shift", size: .small),
                PlacedTile(id: "control.bluetooth", size: .small),
                PlacedTile(id: "control.mute", size: .small),
                PlacedTile(id: "control.panel-refresh", size: .wide),
                PlacedTile(id: "control.adapter-mode", size: .wide),
                PlacedTile(id: "control.lock-time", size: .wide),
                PlacedTile(id: "control.charge-limit", size: .wide),
                PlacedTile(id: "control.hecate", size: .wide),
                PlacedTile(id: TileCatalog.markTileID, size: .wide),
            ]
        case .controlAndStats:
            return [
                PlacedTile(id: "control.brightness", size: .wide),
                PlacedTile(id: "control.volume", size: .wide),
                PlacedTile(id: "control.touch-power", size: .small),
                PlacedTile(id: "control.bluetooth", size: .small),
                PlacedTile(id: "control.night-shift", size: .small),
                PlacedTile(id: "control.dark-mode", size: .small),
                PlacedTile(id: "control.panel-refresh", size: .wide),
                PlacedTile(id: "control.adapter-mode", size: .wide),
                PlacedTile(id: "control.lock-time", size: .wide),
                PlacedTile(id: TelemetryTileFamily.powerSplit.rawValue, size: .medium),
                PlacedTile(id: TelemetryTileFamily.cpuClusters.rawValue, size: .medium),
                PlacedTile(id: TelemetryTileFamily.gpuVrr.rawValue, size: .medium),
                PlacedTile(id: TelemetryTileFamily.thermalsFan.rawValue, size: .wide),
                PlacedTile(id: TelemetryTileFamily.standby.rawValue, size: .wide),
                PlacedTile(id: "control.charge-limit", size: .wide),
                PlacedTile(id: TileCatalog.markTileID, size: .wide),
            ]
        case .fullHardwareCockpit:
            return [
                PlacedTile(id: TelemetryTileFamily.powerSplit.rawValue, size: .large),
                PlacedTile(id: TelemetryTileFamily.standby.rawValue, size: .medium),
                PlacedTile(id: TelemetryTileFamily.cpuClusters.rawValue, size: .large),
                PlacedTile(id: TelemetryTileFamily.thermalsFan.rawValue, size: .medium),
                PlacedTile(id: TelemetryTileFamily.gpuVrr.rawValue, size: .large),
                PlacedTile(id: TelemetryTileFamily.networkLinks.rawValue, size: .wide),
                PlacedTile(id: TelemetryTileFamily.hecateStream.rawValue, size: .wide),
                PlacedTile(id: "control.brightness", size: .wide),
                PlacedTile(id: "control.volume", size: .wide),
                PlacedTile(id: "control.panel-refresh", size: .wide),
                PlacedTile(id: "control.adapter-mode", size: .wide),
                PlacedTile(id: "control.platform-profile", size: .wide),
                PlacedTile(id: "control.charge-limit", size: .wide),
                PlacedTile(id: "control.touch-power", size: .small),
                PlacedTile(id: "control.bluetooth", size: .small),
                PlacedTile(id: "control.night-shift", size: .small),
                PlacedTile(id: "control.dark-mode", size: .small),
                PlacedTile(id: TileCatalog.markTileID, size: .wide),
            ]
        }
    }
}

/// Complete catalog of 39 hardware-backed control, telemetry, readout, and launcher tiles.
public enum TileCatalog {
    public static let markTileID = ActionCatalog.fieldMark

    public static let all: [TileDefinition] = [
        // MARK: 7 First-Hand Telemetry & Live Graph Families
        TileDefinition(
            id: TelemetryTileFamily.powerSplit.rawValue,
            title: "Board vs. SoC Power Split",
            subtitle: "SAM whole-board watts vs. stacked PP0 CPU, PP1 GPU & SoC RAPL + battery ETA",
            symbol: "bolt.ring.closed",
            category: .powerAndStandby,
            defaultSize: .medium,
            supportedSizes: [.wide, .medium, .large],
            keywords: ["watts", "rapl", "pp0", "pp1", "psys", "battery", "discharge", "power", "sam"],
            kind: .telemetry(family: .powerSplit)
        ),
        TileDefinition(
            id: TelemetryTileFamily.standby.rawValue,
            title: "Dark-Standby & C-States",
            subtitle: "Last standby package watts, PC2/PC6/PC10 residency bars & cycle health",
            symbol: "moon.zzz.fill",
            category: .powerAndStandby,
            defaultSize: .wide,
            supportedSizes: [.wide, .medium],
            keywords: ["standby", "pc10", "pc6", "pc2", "sleep", "idle", "0.93", "c-state"],
            kind: .telemetry(family: .standby)
        ),
        TileDefinition(
            id: TelemetryTileFamily.cpuClusters.rawValue,
            title: "Lion Cove P-Cores vs. Skymont E-Cores",
            subtitle: "Dual cluster sparklines, 8-core load/MHz/°C bars & BigSurfSched UI→P routing",
            symbol: "cpu.fill",
            category: .cpuAndScheduler,
            defaultSize: .medium,
            supportedSizes: [.wide, .medium, .large],
            keywords: ["cpu", "lion cove", "skymont", "p-core", "e-core", "mhz", "scheduler", "cores"],
            kind: .telemetry(family: .cpuClusters)
        ),
        TileDefinition(
            id: TelemetryTileFamily.gpuVrr.rawValue,
            title: "Xe2 GPU Engines & Live VRR",
            subtitle: "Xe2 utilization, GT0/GT1 MHz, RC6/MC6 residency & 24–120 Hz flip-FPS curve",
            symbol: "sparkles.tv.fill",
            category: .gpuAndDisplay,
            defaultSize: .medium,
            supportedSizes: [.wide, .medium, .large],
            keywords: ["gpu", "xe2", "vrr", "fps", "hz", "promotion", "rc6", "mc6", "gt0", "gt1", "media"],
            kind: .telemetry(family: .gpuVrr)
        ),
        TileDefinition(
            id: TelemetryTileFamily.thermalsFan.rawValue,
            title: "Thermals & Acoustic Headroom",
            subtitle: "CPU package, SAM skin & Wi-Fi °C traces, 95 °C headroom gauge & Fan RPM",
            symbol: "thermometer.high",
            category: .thermalsAndAcoustics,
            defaultSize: .medium,
            supportedSizes: [.small, .wide, .medium],
            keywords: ["temperature", "thermal", "fan", "rpm", "skin", "headroom", "celsius", "acoustics"],
            kind: .telemetry(family: .thermalsFan)
        ),
        TileDefinition(
            id: TelemetryTileFamily.networkLinks.rawValue,
            title: "Wi-Fi 7 (BE201) & Flex Link",
            subtitle: "Tx/Rx Mbps sparkline, EHT channel width, power-save & Wired UART vs. BLE",
            symbol: "wifi.router.fill",
            category: .connectivityAndDevices,
            defaultSize: .wide,
            supportedSizes: [.wide, .medium],
            keywords: ["wifi", "be201", "mbps", "eht", "320", "bluetooth", "ble", "uart", "flex"],
            kind: .telemetry(family: .networkLinks)
        ),
        TileDefinition(
            id: TelemetryTileFamily.hecateStream.rawValue,
            title: "iPad Hecate Stream",
            subtitle: "Live codec, VA-API zero-copy badge, resolution @ FPS & inline Extend/Disconnect",
            symbol: "ipad.and.iphone",
            category: .connectivityAndDevices,
            defaultSize: .wide,
            supportedSizes: [.wide, .medium],
            keywords: ["ipad", "hecate", "stream", "vaapi", "hevc", "h264", "sidecar", "extend", "usb"],
            kind: .telemetry(family: .hecateStream)
        ),

        // MARK: Display & Appearance Controls
        TileDefinition(
            id: "control.brightness",
            title: "Display Brightness",
            subtitle: "Built-in PixelSense panel backlight level",
            symbol: "sun.max.fill",
            category: .controls,
            defaultSize: .wide,
            supportedSizes: [.wide],
            keywords: ["brightness", "backlight", "screen", "nits", "display"],
            kind: .quickControl(controlID: "system.brightness")
        ),
        TileDefinition(
            id: "control.display-size",
            title: "Resolution & Scale",
            subtitle: "Confirmed HiDPI scaled display size stepper",
            symbol: "aspectratio.fill",
            category: .gpuAndDisplay,
            defaultSize: .wide,
            supportedSizes: [.wide],
            keywords: ["resolution", "scale", "hidpi", "size", "points", "1760", "1440"],
            kind: .quickControl(controlID: "system.display-size")
        ),
        TileDefinition(
            id: "control.panel-refresh",
            title: "Panel Refresh Rate",
            subtitle: "Switch between 60 Hz, 120 Hz, and ProMotion VRR",
            symbol: "dial.high.fill",
            category: .gpuAndDisplay,
            defaultSize: .wide,
            supportedSizes: [.wide],
            keywords: ["refresh", "60", "120", "promotion", "vrr", "hz"],
            kind: .quickControl(controlID: PanelRefreshSetting.settingID)
        ),
        TileDefinition(
            id: "control.night-shift",
            title: "Night Shift",
            subtitle: "Warm display color balance via CoreBrightness",
            symbol: "sunset.fill",
            category: .controls,
            defaultSize: .small,
            supportedSizes: [.small, .wide],
            keywords: ["night shift", "warm", "blue light", "display"],
            kind: .quickControl(controlID: "system.night-shift")
        ),
        TileDefinition(
            id: "control.dark-mode",
            title: "Dark Mode",
            subtitle: "Toggle macOS system-wide Dark / Light appearance",
            symbol: "moon.circle.fill",
            category: .controls,
            defaultSize: .small,
            supportedSizes: [.small, .wide],
            keywords: ["dark mode", "appearance", "light", "theme"],
            kind: .quickControl(controlID: "system.dark-mode")
        ),
        TileDefinition(
            id: "control.true-tone",
            title: "True Tone",
            subtitle: "Ambient light color adaptation when supported",
            symbol: "circle.lefthalf.filled",
            category: .gpuAndDisplay,
            defaultSize: .small,
            supportedSizes: [.small, .wide],
            keywords: ["true tone", "ambient", "color"],
            kind: .quickControl(controlID: "system.true-tone")
        ),
        TileDefinition(
            id: "control.frame-meter",
            title: "Frame Meter HUD",
            subtitle: "On-screen compositor frame-time & pacing overlay",
            symbol: "speedometer",
            category: .gpuAndDisplay,
            defaultSize: .small,
            supportedSizes: [.small, .wide],
            keywords: ["frame meter", "fps", "hud", "pacing", "latency"],
            kind: .quickControl(controlID: FrameMeterSetting.settingID)
        ),

        // MARK: Sound & Acoustic Controls
        TileDefinition(
            id: "control.volume",
            title: "Sound Volume",
            subtitle: "Default CoreAudio output volume slider",
            symbol: "speaker.wave.2.fill",
            category: .controls,
            defaultSize: .wide,
            supportedSizes: [.wide],
            keywords: ["volume", "audio", "sound", "speaker", "loudness"],
            kind: .quickControl(controlID: "system.volume")
        ),
        TileDefinition(
            id: "control.mute",
            title: "Mute Audio",
            subtitle: "Silence audio output while preserving volume level",
            symbol: "speaker.slash.fill",
            category: .controls,
            defaultSize: .small,
            supportedSizes: [.small, .wide],
            keywords: ["mute", "silence", "audio", "speaker"],
            kind: .quickControl(controlID: "system.mute")
        ),
        TileDefinition(
            id: "control.speaker-safety",
            title: "Speaker Safety Ceiling",
            subtitle: "BigSurfAudio DSP excursion/thermal protection & Speaker Test",
            symbol: "waveform.badge.shield.checkmark.fill",
            category: .thermalsAndAcoustics,
            defaultSize: .wide,
            supportedSizes: [.small, .wide],
            keywords: ["speaker", "safety", "ceiling", "limiter", "audio", "dsp", "test"],
            kind: .statusReadout(primaryStatusID: StatusIDs.temperatureSam, settingID: nil, targetPaneRawValue: "speakerTest")
        ),

        // MARK: Connectivity & Windowing Controls
        TileDefinition(
            id: "control.wifi",
            title: "Wi-Fi 7 Radio",
            subtitle: "Intel BE201 link state, channel width & rate summary",
            symbol: "wifi",
            category: .connectivityAndDevices,
            defaultSize: .small,
            supportedSizes: [.small, .wide],
            keywords: ["wifi", "wireless", "be201", "network", "internet"],
            kind: .statusReadout(primaryStatusID: StatusIDs.networkWifi, settingID: nil, targetPaneRawValue: "status")
        ),
        TileDefinition(
            id: "control.bluetooth",
            title: "Bluetooth",
            subtitle: "Controller power switch & MldTransport HCI state",
            symbol: "wave.3.right",
            category: .connectivityAndDevices,
            defaultSize: .small,
            supportedSizes: [.small, .wide],
            keywords: ["bluetooth", "ble", "wireless", "controller"],
            kind: .quickControl(controlID: "system.bluetooth")
        ),
        TileDefinition(
            id: "control.stage-manager",
            title: "Stage Manager",
            subtitle: "macOS Stage Manager workspace strip switch",
            symbol: "squares.leading.rectangle",
            category: .controls,
            defaultSize: .small,
            supportedSizes: [.small, .wide],
            keywords: ["stage manager", "windows", "spaces", "multitasking"],
            kind: .quickControl(controlID: "system.stage-manager")
        ),
        TileDefinition(
            id: "control.flex-repair",
            title: "Re-pair Flex BLE",
            subtitle: "Reset and re-bond the Surface Pro Flex keyboard over BLE",
            symbol: "keyboard.badge.ellipsis",
            category: .connectivityAndDevices,
            defaultSize: .small,
            supportedSizes: [.small, .wide],
            keywords: ["flex", "pair", "bluetooth", "bond", "keyboard"],
            kind: .statusReadout(primaryStatusID: StatusIDs.coverConnection, settingID: ActionCatalog.flexRepair, targetPaneRawValue: "cover")
        ),

        // MARK: Touchscreen & Slim Pen Controls
        TileDefinition(
            id: "control.touch-power",
            title: "Touchscreen",
            subtitle: "Enable or disable touch input while remembering your mode",
            symbol: "hand.tap.fill",
            category: .controls,
            defaultSize: .small,
            supportedSizes: [.small, .wide],
            keywords: ["touch", "touchscreen", "digitizer", "finger", "palm"],
            kind: .quickControl(controlID: "touch.power")
        ),
        TileDefinition(
            id: "control.touch-mode",
            title: "Touch Mode",
            subtitle: "Direct + Gestures, Direct Pointer, or Trackpad mode",
            symbol: "hand.point.up.left.fill",
            category: .controls,
            defaultSize: .wide,
            supportedSizes: [.wide],
            keywords: ["touch mode", "direct", "trackpad", "gestures", "pointer"],
            kind: .quickControl(controlID: "touch.mode")
        ),
        TileDefinition(
            id: "control.one-finger-drag",
            title: "One-Finger Drag",
            subtitle: "Choose Pointer drag vs. inertial Momentum Scroll",
            symbol: "hand.draw.fill",
            category: .controls,
            defaultSize: .wide,
            supportedSizes: [.small, .wide],
            keywords: ["drag", "scroll", "touch", "finger"],
            kind: .quickControl(controlID: "touch.one-finger-drag")
        ),
        TileDefinition(
            id: "control.onscreen-keyboard",
            title: "On-Screen Keyboard",
            subtitle: "Auto-present Accessibility Keyboard when detached",
            symbol: "keyboard",
            category: .controls,
            defaultSize: .small,
            supportedSizes: [.small, .wide],
            keywords: ["onscreen", "virtual keyboard", "typing", "tablet"],
            kind: .quickControl(controlID: "touch.onscreen-keyboard")
        ),
        TileDefinition(
            id: "control.pen-curve",
            title: "Pen Pressure Curve",
            subtitle: "Slim Pen tip force curve: Soft, Medium, Firm, or Custom",
            symbol: "pencil.tip",
            category: .controls,
            defaultSize: .wide,
            supportedSizes: [.wide],
            keywords: ["pen", "stylus", "pressure", "curve", "ink", "slim pen"],
            kind: .quickControl(controlID: "pen.pressure-curve")
        ),
        TileDefinition(
            id: "control.pen-top-button",
            title: "Slim Pen Top Button",
            subtitle: "BLE eraser-cap click action & Pen settings",
            symbol: "pencil.and.scribble",
            category: .connectivityAndDevices,
            defaultSize: .small,
            supportedSizes: [.small, .wide],
            keywords: ["pen", "top button", "click", "bluetooth", "eraser"],
            kind: .statusReadout(primaryStatusID: StatusIDs.networkBluetooth, settingID: PenTopButton.clickSettingID, targetPaneRawValue: "pen")
        ),

        // MARK: Flex Cover, Fn-Lock & Touchpad Controls
        TileDefinition(
            id: "control.keyboard-backlight",
            title: "Flex Backlight",
            subtitle: "Keyboard illumination level & cover connection posture",
            symbol: "light.max",
            category: .connectivityAndDevices,
            defaultSize: .wide,
            supportedSizes: [.small, .wide],
            keywords: ["keyboard", "backlight", "illumination", "flex", "cover"],
            kind: .quickControl(controlID: "system.keyboard-backlight")
        ),
        TileDefinition(
            id: "control.fn-lock",
            title: "Fn-Lock & Function Row",
            subtitle: "Cover Fn-Lock LED state & F1–F12 vs. media keys toggle",
            symbol: "globe",
            category: .connectivityAndDevices,
            defaultSize: .small,
            supportedSizes: [.small, .wide],
            keywords: ["fn", "fn-lock", "function keys", "f1", "f12", "media", "cover"],
            kind: .statusReadout(primaryStatusID: StatusIDs.coverFnLock, settingID: "keyboard.function-keys", targetPaneRawValue: "cover")
        ),
        TileDefinition(
            id: "control.swap-option-command",
            title: "Swap Option & Command",
            subtitle: "Map Windows/Alt cover keys to Mac Command/Option positions",
            symbol: "command",
            category: .connectivityAndDevices,
            defaultSize: .small,
            supportedSizes: [.small, .wide],
            keywords: ["command", "option", "alt", "windows", "swap", "modifiers"],
            kind: .quickControl(controlID: "keyboard.swap-option-command")
        ),
        TileDefinition(
            id: "control.touchpad",
            title: "Flex Haptic Touchpad",
            subtitle: "Haptic click intensity & palm-rejection settings",
            symbol: "rectangle.and.hand.point.up.left.filled",
            category: .connectivityAndDevices,
            defaultSize: .wide,
            supportedSizes: [.small, .wide],
            keywords: ["touchpad", "trackpad", "haptic", "click", "pressure", "flex"],
            kind: .quickControl(controlID: "keyboard.flex-haptic-strength")
        ),

        // MARK: Power, Battery & Scheduler Controls
        TileDefinition(
            id: "control.adapter-mode",
            title: "Power Adapter Mode",
            subtitle: "BigSurfSched / Power Engine policy: Auto, Performance, Balanced",
            symbol: "powerplug.fill",
            category: .powerAndStandby,
            defaultSize: .wide,
            supportedSizes: [.wide],
            keywords: ["power", "adapter", "scheduler", "performance", "balanced", "mode"],
            kind: .quickControl(controlID: "power.adapter-mode")
        ),
        TileDefinition(
            id: "control.battery-mode",
            title: "Battery Policy Mode",
            subtitle: "Run as plugged in or switch to Low Power on battery",
            symbol: "battery.75percent",
            category: .powerAndStandby,
            defaultSize: .wide,
            supportedSizes: [.small, .wide],
            keywords: ["battery", "saver", "policy", "unplugged"],
            kind: .quickControl(controlID: BatteryPolicy.batteryModeID)
        ),
        TileDefinition(
            id: "control.charge-limit",
            title: "Charge Limit (80%)",
            subtitle: "SAM battery charge ceiling from 50% to 100% adaptive",
            symbol: "bolt.shield.fill",
            category: .powerAndStandby,
            defaultSize: .wide,
            supportedSizes: [.small, .wide],
            keywords: ["charge limit", "80%", "battery health", "sam", "charging"],
            kind: .quickControl(controlID: "performance.charge-limit")
        ),
        TileDefinition(
            id: "control.platform-profile",
            title: "SAM Fan & Power Profile",
            subtitle: "Firmware thermal & PL1/PL2 profile: Saver, Balanced, Better, Best",
            symbol: "fan.fill",
            category: .thermalsAndAcoustics,
            defaultSize: .wide,
            supportedSizes: [.wide],
            keywords: ["fan", "profile", "sam", "pl1", "pl2", "saver", "best performance"],
            kind: .quickControl(controlID: "performance.platform-profile")
        ),
        TileDefinition(
            id: "control.low-power",
            title: "macOS Low Power Mode",
            subtitle: "Per-source macOS Low Power policy (Never / Battery / Adapter / Always)",
            symbol: "battery.25percent",
            category: .powerAndStandby,
            defaultSize: .wide,
            supportedSizes: [.wide],
            keywords: ["low power", "macos", "pmset", "energy"],
            kind: .quickControl(controlID: "system.low-power")
        ),
        TileDefinition(
            id: "control.dim-on-battery",
            title: "Dim on Battery",
            subtitle: "Slightly lower backlight brightness when unplugged",
            symbol: "sun.min.fill",
            category: .powerAndStandby,
            defaultSize: .small,
            supportedSizes: [.small, .wide],
            keywords: ["dim", "battery", "backlight", "pmset"],
            kind: .quickControl(controlID: "system.dim-on-battery")
        ),
        TileDefinition(
            id: "control.lock-time",
            title: "Lock Screen",
            subtitle: "Idle time before the display turns off and the Mac locks (2 / 5 / 15 min / Never)",
            symbol: "lock.display",
            category: .powerAndStandby,
            defaultSize: .wide,
            supportedSizes: [.small, .wide],
            keywords: ["lock", "lock screen", "display sleep", "screen saver", "password", "idle", "pmset"],
            kind: .quickControl(controlID: "system.lock-time")
        ),

        // MARK: Hecate iPad Control, Field Mark & Quick Settings Launchers
        TileDefinition(
            id: "control.hecate",
            title: "iPad Hecate Control",
            subtitle: "Start/Extend/Disconnect iPad display, VA-API toggle & 4-digit PIN",
            symbol: "ipad.landscape",
            category: .connectivityAndDevices,
            defaultSize: .wide,
            supportedSizes: [.small, .wide],
            keywords: ["ipad", "hecate", "extend", "pin", "pair", "vaapi", "encoder"],
            kind: .hecateControl
        ),
        TileDefinition(
            id: markTileID,
            title: "Mark a Problem",
            subtitle: "Freeze field telemetry rings with a 2 s zero-animation quiet window",
            symbol: "exclamationmark.bubble.fill",
            category: .controls,
            defaultSize: .wide,
            supportedSizes: [.small, .wide],
            keywords: ["mark", "problem", "incident", "field", "bug", "freeze", "snapshot"],
            kind: .fieldMark
        ),
        TileDefinition(
            id: "launcher.settings",
            title: "BigSurf Settings",
            subtitle: "Open full device settings, key remapping & gesture zones",
            symbol: "gearshape.2.fill",
            category: .controls,
            defaultSize: .small,
            supportedSizes: [.small, .wide],
            keywords: ["settings", "preferences", "remap", "gestures", "window"],
            kind: .paneLauncher(paneRawValue: "cover")
        ),
        TileDefinition(
            id: "launcher.display-test",
            title: "Display & Panel Test",
            subtitle: "Open uniformity, VRR & pixel diagnostic patterns",
            symbol: "sparkles.rectangle.stack.fill",
            category: .gpuAndDisplay,
            defaultSize: .small,
            supportedSizes: [.small, .wide],
            keywords: ["display test", "diagnostics", "pixels", "uniformity"],
            kind: .paneLauncher(paneRawValue: "displayTest")
        ),
    ]

    private static let byID: [String: TileDefinition] = {
        Dictionary(uniqueKeysWithValues: all.map { ($0.id, $0) })
    }()

    public static func definition(for id: String) -> TileDefinition? {
        byID[id]
    }

    public static func tiles(in category: TileCategory) -> [TileDefinition] {
        all.filter { $0.category == category }
    }

    /// Case-insensitive multi-word search across tile title, subtitle, category title, id, and keywords.
    public static func search(_ query: String, category: TileCategory? = nil) -> [TileDefinition] {
        let base = category.map { tiles(in: $0) } ?? all
        let tokens = query.lowercased()
            .split(whereSeparator: { !$0.isLetter && !$0.isNumber && $0 != "." && $0 != "-" })
            .map(String.init)
        guard !tokens.isEmpty else { return base }
        return base.filter { def in
            let haystack = ([def.id, def.title, def.subtitle, def.category.title] + def.keywords)
                .joined(separator: " ")
                .lowercased()
            return tokens.allSatisfy { haystack.contains($0) }
        }
    }

    /// Normalizes a requested size to one of the tile's `supportedSizes`, defaulting to `defaultSize`.
    public static func normalizedSize(_ requested: TileSize, for id: String) -> TileSize {
        guard let def = definition(for: id) else { return requested }
        return def.supportedSizes.contains(requested) ? requested : def.defaultSize
    }
}

/// Coordinates of one packed tile inside a `columns`-wide 2D grid.
public struct PackedTilePlacement: Equatable, Identifiable, Sendable {
    public let tile: PlacedTile
    public let column: Int
    public let row: Int
    public let columnSpan: Int
    public let rowSpan: Int

    public var id: String { tile.id }

    public init(tile: PlacedTile, column: Int, row: Int, columnSpan: Int, rowSpan: Int) {
        self.tile = tile
        self.column = column
        self.row = row
        self.columnSpan = columnSpan
        self.rowSpan = rowSpan
    }
}

/// Output of `TileGridPacker.pack(_:columns:)`, holding exact cell coordinates and grid height in rows.
public struct TileGridPackResult: Equatable, Sendable {
    public let columns: Int
    public let rowCount: Int
    public let placements: [PackedTilePlacement]

    public var occupiedCellCount: Int {
        placements.reduce(0) { $0 + ($1.columnSpan * $1.rowSpan) }
    }

    public var totalGridCells: Int {
        columns * rowCount
    }

    /// Verifies that every placement stays in bounds and no two placements share a grid cell.
    public var isValidWithoutOverlaps: Bool {
        guard columns > 0 else { return false }
        var seen = Set<Int>()
        for p in placements {
            guard p.column >= 0, p.row >= 0,
                  p.columnSpan >= 1, p.rowSpan >= 1,
                  p.column + p.columnSpan <= columns,
                  p.row + p.rowSpan <= rowCount else { return false }
            for r in p.row..<(p.row + p.rowSpan) {
                for c in p.column..<(p.column + p.columnSpan) {
                    if !seen.insert(r * columns + c).inserted {
                        return false
                    }
                }
            }
        }
        return true
    }
}

/// Deterministic 2D dense first-fit bin-packer (`grid-auto-flow: dense` semantics) that packs
/// `1×1`, `2×1`, `2×2`, and `4×2` tiles into `2`, `4`, or `6` columns without gaps.
public enum TileGridPacker {
    public static func pack(_ tiles: [PlacedTile], columns requestedColumns: Int) -> TileGridPackResult {
        let cols = max(1, requestedColumns)
        guard !tiles.isEmpty else {
            return TileGridPackResult(columns: cols, rowCount: 0, placements: [])
        }
        var grid: [[Bool]] = []
        var placements: [PackedTilePlacement] = []
        placements.reserveCapacity(tiles.count)

        func ensureRows(_ needed: Int) {
            while grid.count < needed {
                grid.append([Bool](repeating: false, count: cols))
            }
        }

        func fits(row: Int, col: Int, w: Int, h: Int) -> Bool {
            guard col + w <= cols else { return false }
            ensureRows(row + h)
            for r in row..<(row + h) {
                for c in col..<(col + w) where grid[r][c] {
                    return false
                }
            }
            return true
        }

        func occupy(row: Int, col: Int, w: Int, h: Int) {
            ensureRows(row + h)
            for r in row..<(row + h) {
                for c in col..<(col + w) {
                    grid[r][c] = true
                }
            }
        }

        for tile in tiles {
            let w = tile.size.effectiveColumns(in: cols)
            let h = tile.size.rows
            var row = 0
            placedLoop: while true {
                ensureRows(row + h)
                if cols >= w {
                    for col in 0...(cols - w) {
                        if fits(row: row, col: col, w: w, h: h) {
                            occupy(row: row, col: col, w: w, h: h)
                            placements.append(PackedTilePlacement(tile: tile, column: col, row: row,
                                                                  columnSpan: w, rowSpan: h))
                            break placedLoop
                        }
                    }
                }
                row += 1
            }
        }

        let usedRows = placements.map { $0.row + $0.rowSpan }.max() ?? 0
        return TileGridPackResult(columns: cols, rowCount: usedRows, placements: placements)
    }
}

/// `UserDefaults`-backed persistence store for custom placed tiles, sizes, panel expansion mode,
/// panel material style (`Liquid Glass` / `Clear Glass` / `Frosted`), active preset tracking,
/// and menu-bar live telemetry pills.
public final class TileLayoutStore {
    private let defaults: UserDefaults
    private let tilesKey: String
    private let expansionKey: String
    private let materialKey: String
    private let pillsKey: String
    private let presetKey: String

    public private(set) var tiles: [PlacedTile]
    public private(set) var expansionMode: PanelExpansionMode
    public private(set) var materialStyle: PanelMaterialStyle
    public private(set) var pills: MenuBarPillConfig
    public private(set) var activePreset: TilePreset?

    public var onChange: (() -> Void)?

    public init(defaults: UserDefaults = .standard, keyPrefix: String = "Ace2.") {
        self.defaults = defaults
        self.tilesKey = keyPrefix + "PlacedTiles"
        self.expansionKey = keyPrefix + "ExpansionMode"
        self.materialKey = keyPrefix + "MaterialStyle"
        self.pillsKey = keyPrefix + "MenuBarPills"
        self.presetKey = keyPrefix + "ActivePreset"

        if let data = defaults.data(forKey: tilesKey),
           let decoded = try? JSONDecoder().decode([PlacedTile].self, from: data) {
            let sanitized = Self.sanitize(decoded)
            self.tiles = sanitized.isEmpty ? TilePreset.defaultPreset.tiles : sanitized
        } else {
            self.tiles = TilePreset.defaultPreset.tiles
        }

        if let raw = defaults.string(forKey: expansionKey),
           let mode = PanelExpansionMode(rawValue: raw) {
            self.expansionMode = mode
        } else {
            self.expansionMode = .compact
        }

        if let raw = defaults.string(forKey: materialKey),
           let style = PanelMaterialStyle(rawValue: raw) {
            self.materialStyle = style
        } else {
            self.materialStyle = .liquidGlass
        }

        if let data = defaults.data(forKey: pillsKey),
           let decoded = try? JSONDecoder().decode(MenuBarPillConfig.self, from: data) {
            self.pills = decoded
        } else {
            self.pills = MenuBarPillConfig()
        }

        if let raw = defaults.string(forKey: presetKey),
           let preset = TilePreset(rawValue: raw),
           preset.tiles == self.tiles {
            self.activePreset = preset
        } else {
            self.activePreset = TilePreset.allCases.first { $0.tiles == self.tiles }
        }
    }

    /// Deduplicates tile IDs, removes unknown catalog IDs, and normalizes unsupported sizes.
    public static func sanitize(_ input: [PlacedTile]) -> [PlacedTile] {
        var seen = Set<String>()
        var out: [PlacedTile] = []
        out.reserveCapacity(input.count)
        for item in input {
            guard TileCatalog.definition(for: item.id) != nil,
                  seen.insert(item.id).inserted else { continue }
            let validSize = TileCatalog.normalizedSize(item.size, for: item.id)
            out.append(PlacedTile(id: item.id, size: validSize))
        }
        return out
    }

    public func contains(_ id: String) -> Bool {
        tiles.contains { $0.id == id }
    }

    public func addTile(_ id: String, size: TileSize? = nil, at index: Int? = nil) {
        guard let def = TileCatalog.definition(for: id), !contains(id) else { return }
        let chosen = TileCatalog.normalizedSize(size ?? def.defaultSize, for: id)
        let item = PlacedTile(id: id, size: chosen)
        if let index, index >= 0, index <= tiles.count {
            tiles.insert(item, at: index)
        } else {
            tiles.append(item)
        }
        persistTiles()
    }

    public func removeTile(_ id: String) {
        guard tiles.count > 1 else { return }
        let before = tiles.count
        tiles.removeAll { $0.id == id }
        guard tiles.count != before else { return }
        persistTiles()
    }

    public func setSize(_ id: String, _ size: TileSize) {
        guard let idx = tiles.firstIndex(where: { $0.id == id }) else { return }
        let normalized = TileCatalog.normalizedSize(size, for: id)
        guard tiles[idx].size != normalized else { return }
        tiles[idx].size = normalized
        persistTiles()
    }

    public func cycleSize(_ id: String) {
        guard let idx = tiles.firstIndex(where: { $0.id == id }),
              let def = TileCatalog.definition(for: id) else { return }
        let next = tiles[idx].size.next(in: def.supportedSizes)
        guard next != tiles[idx].size else { return }
        tiles[idx].size = next
        persistTiles()
    }

    public func moveTile(_ id: String, by offset: Int) {
        guard offset != 0, let from = tiles.firstIndex(where: { $0.id == id }) else { return }
        let to = min(max(0, from + offset), tiles.count - 1)
        guard to != from else { return }
        let item = tiles.remove(at: from)
        tiles.insert(item, at: to)
        persistTiles()
    }

    public func reorderTile(from sourceIndex: Int, to destinationIndex: Int) {
        guard tiles.indices.contains(sourceIndex) else { return }
        let clamped = min(max(0, destinationIndex), tiles.count - 1)
        guard sourceIndex != clamped else { return }
        let item = tiles.remove(at: sourceIndex)
        tiles.insert(item, at: clamped)
        persistTiles()
    }

    public func reorderTile(movingID: String, targetID: String) {
        guard movingID != targetID,
              let from = tiles.firstIndex(where: { $0.id == movingID }),
              let to = tiles.firstIndex(where: { $0.id == targetID }) else { return }
        let item = tiles.remove(at: from)
        tiles.insert(item, at: to)
        persistTiles()
    }

    public func applyPreset(_ preset: TilePreset, updateExpansion: Bool = false) {
        tiles = preset.tiles
        activePreset = preset
        if let data = try? JSONEncoder().encode(tiles) {
            defaults.set(data, forKey: tilesKey)
        }
        defaults.set(preset.rawValue, forKey: presetKey)
        if updateExpansion {
            expansionMode = preset.recommendedExpansion
            defaults.set(expansionMode.rawValue, forKey: expansionKey)
        }
        onChange?()
    }

    public func setExpansionMode(_ mode: PanelExpansionMode) {
        guard expansionMode != mode else { return }
        expansionMode = mode
        defaults.set(mode.rawValue, forKey: expansionKey)
        onChange?()
    }

    public func setMaterialStyle(_ style: PanelMaterialStyle) {
        guard materialStyle != style else { return }
        materialStyle = style
        defaults.set(style.rawValue, forKey: materialKey)
        onChange?()
    }

    public func setPills(_ updated: MenuBarPillConfig) {
        guard pills != updated else { return }
        pills = updated
        if let data = try? JSONEncoder().encode(updated) {
            defaults.set(data, forKey: pillsKey)
        }
        onChange?()
    }

    private func persistTiles() {
        activePreset = TilePreset.allCases.first { $0.tiles == tiles }
        if let data = try? JSONEncoder().encode(tiles) {
            defaults.set(data, forKey: tilesKey)
        }
        if let activePreset {
            defaults.set(activePreset.rawValue, forKey: presetKey)
        } else {
            defaults.removeObject(forKey: presetKey)
        }
        onChange?()
    }
}

/// Distributed notification wire contract (`"org.bigsurf.ace.widget-intent"`) posted by
/// Desktop Widget `AppIntents` and executed by `AppModel` against `aced` and live controllers.
public enum WidgetIntentNotification {
    public static let name = "org.bigsurf.ace.widget-intent"

    public enum Command: Equatable, Sendable {
        case cycleAdapterMode
        case setAdapterMode(String)
        case toggleTouch
        case setTouch(Bool)
        case setTouchMode(String)
        case toggleFnLock
        case setFnLock(Bool)
        case toggleChargeLimit
        case setChargeLimit(Int)
        case toggleHecate
        case setHecate(Bool)
        case markProblem(via: String)
        case quickToggle(id: String, on: Bool?)
        case quickSelect(id: String, choice: String)
        case quickLevel(id: String, value: Int)
        case performAction(id: String)
    }

    /// Parses `DistributedNotificationCenter` payloads regardless of whether the sender encoded
    /// `userInfo` key-value pairs, a JSON object string in `object`, a `key=value` string in `object`,
    /// or a plain command token.
    public static func parse(object: Any? = nil, userInfo: [AnyHashable: Any]? = nil) -> Command? {
        var fields: [String: String] = [:]

        if let userInfo {
            for (k, v) in userInfo {
                guard let key = k as? String else { continue }
                if let s = v as? String {
                    fields[key] = s
                } else if let b = v as? Bool {
                    fields[key] = b ? "true" : "false"
                } else if let n = v as? NSNumber {
                    fields[key] = n.stringValue
                }
            }
        }

        if let text = object as? String {
            let trimmed = text.trimmingCharacters(in: .whitespacesAndNewlines)
            if trimmed.hasPrefix("{"),
               let data = trimmed.data(using: .utf8),
               let json = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any] {
                for (k, v) in json {
                    if let s = v as? String {
                        fields[k] = s
                    } else if let b = v as? Bool {
                        fields[k] = b ? "true" : "false"
                    } else if let n = v as? NSNumber {
                        fields[k] = n.stringValue
                    }
                }
            } else if trimmed.contains("=") {
                for word in trimmed.split(separator: " ") {
                    let pair = word.split(separator: "=", maxSplits: 1).map(String.init)
                    if pair.count == 2 {
                        fields[pair[0]] = pair[1]
                    }
                }
            } else if !trimmed.isEmpty, fields["action"] == nil, fields["intent"] == nil,
                      fields["command"] == nil, fields["id"] == nil {
                fields["action"] = trimmed
            }
        }

        let rawAction = fields["action"] ?? fields["intent"] ?? fields["command"] ?? fields["cmd"]
            ?? fields["kind"] ?? fields["toggle"] ?? fields["id"] ?? fields["setting"]
        guard let rawAction, !rawAction.isEmpty else { return nil }

        let normalized = rawAction.lowercased()
            .replacingOccurrences(of: "_", with: "-")
        let value = fields["value"] ?? fields["choice"] ?? fields["mode"] ?? fields["state"] ?? fields["on"]

        func parseBool(_ s: String?) -> Bool? {
            guard let s = s?.lowercased() else { return nil }
            switch s {
            case "1", "true", "on", "yes", "enable", "enabled": return true
            case "0", "false", "off", "no", "disable", "disabled": return false
            default: return nil
            }
        }

        switch normalized {
        case "adapter-mode", "adaptermode", "power-mode", "powermode", "cycle-power-mode",
             "cyclepowermode", "power.adapter-mode", "performance.scheduler-mode", "performance.engine-mode":
            if let value, !value.isEmpty, value.lowercased() != "cycle", value.lowercased() != "toggle" {
                return .setAdapterMode(value)
            }
            return .cycleAdapterMode

        case "touch", "touch-power", "touch.power", "touchon", "touch-on", "toggle-touch", "toggletouch":
            if let b = parseBool(value) { return .setTouch(b) }
            return .toggleTouch

        case "touch.mode", "touch-mode", "touchmode":
            if let b = parseBool(value) { return .setTouch(b) }
            if let value, !value.isEmpty, value.lowercased() != "toggle" { return .setTouchMode(value) }
            return .toggleTouch

        case "fn-lock", "fnlock", "toggle-fn-lock", "togglefnlock", "keyboard.fn-lock", "keyboard.function-keys":
            if let b = parseBool(value) { return .setFnLock(b) }
            return .toggleFnLock

        case "charge-limit", "chargelimit", "toggle-charge-limit", "togglechargelimit", "performance.charge-limit":
            if let value, let level = Int(value) { return .setChargeLimit(level) }
            return .toggleChargeLimit

        case "hecate", "ipad", "hecate.primary", "hecate-toggle", "toggle-hecate", "togglehecate",
             "hecate-extend", "hecateextend":
            if let b = parseBool(value) { return .setHecate(b) }
            if let v = value?.lowercased() {
                if v == "disconnect" || v == "stop" { return .setHecate(false) }
                if v == "extend" || v == "start" || v == "connect" { return .setHecate(true) }
            }
            return .toggleHecate

        case "field.mark", "field-mark", "fieldmark", "mark", "mark-problem", "markproblem",
             "mark-incident", "markincident":
            let requestedVia = fields["via"] ?? "ace"
            let validVia = FieldMark.vias.contains(requestedVia) ? requestedVia : "ace"
            return .markProblem(via: validVia)

        default:
            if let value, let intVal = Int(value), fields["level"] != nil || rawAction.contains("brightness") || rawAction.contains("volume") {
                return .quickLevel(id: rawAction, value: intVal)
            }
            if let b = parseBool(value) {
                return .quickToggle(id: rawAction, on: b)
            }
            if let value, !value.isEmpty, value.lowercased() != "toggle" {
                return .quickSelect(id: rawAction, choice: value)
            }
            if ActionCatalog.descriptor(rawAction) != nil {
                return .performAction(id: rawAction)
            }
            return .quickToggle(id: rawAction, on: nil)
        }
    }
}
