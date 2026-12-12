// SPDX-License-Identifier: BSD-3-Clause
// Native macOS WidgetKit bundle and Desktop / Notification Center views for
// BigSurf Ace 2.0:
//   1. SurfacePowerWidget          ("Power & Battery")
//   2. SurfaceComputeWidget        ("CPU, Xe2 GPU & Display")
//   3. SurfaceThermalStandbyWidget ("Thermals & Standby")
//   4. SurfaceQuickControlsWidget  ("Surface Quick Controls")
//
// Standby invariant: SurfaceWidgetProvider schedules only a calm 300 s
// `.after(...)` fallback reload and never `.atEnd`, so chronod remains idle
// across display sleep and dark standby stays below 1.0 W.
import AppIntents
import SwiftUI
import WidgetKit

/// Timeline entry shared by all four Surface Desktop & Notification Center widgets.
public struct SurfaceWidgetEntry: TimelineEntry {
    public let date: Date
    public let snapshot: WidgetSnapshot
    public let hasLiveSnapshot: Bool
    public let recentMarkAt: Double?

    public init(date: Date,
                snapshot: WidgetSnapshot,
                hasLiveSnapshot: Bool,
                recentMarkAt: Double? = nil) {
        self.date = date
        self.snapshot = snapshot
        self.hasLiveSnapshot = hasLiveSnapshot
        self.recentMarkAt = recentMarkAt
    }

    public var isRecentlyMarked: Bool {
        guard let recentMarkAt else { return false }
        let age = date.timeIntervalSince1970 - recentMarkAt
        return age >= -2.0 && age <= SurfaceWidgetStore.markConfirmationWindowS
    }

    public static func placeholder(at date: Date = Date()) -> SurfaceWidgetEntry {
        SurfaceWidgetEntry(date: date, snapshot: .galleryPreview, hasLiveSnapshot: true)
    }
}

/// Shared App Group file-backed `TimelineProvider` for all four Surface widgets.
public struct SurfaceWidgetProvider: TimelineProvider {
    public init() {}

    public func placeholder(in context: Context) -> SurfaceWidgetEntry {
        .placeholder()
    }

    public func getSnapshot(in context: Context, completion: @escaping (SurfaceWidgetEntry) -> Void) {
        let now = Date()
        if let live = SurfaceWidgetStore.loadSnapshot() {
            completion(SurfaceWidgetEntry(
                date: now,
                snapshot: live,
                hasLiveSnapshot: true,
                recentMarkAt: SurfaceWidgetStore.loadLastMarkTimestamp()
            ))
            return
        }
        if context.isPreview {
            completion(.placeholder(at: now))
        } else {
            completion(SurfaceWidgetEntry(
                date: now,
                snapshot: WidgetSnapshot(capturedAt: now.timeIntervalSince1970),
                hasLiveSnapshot: false
            ))
        }
    }

    public func getTimeline(in context: Context, completion: @escaping (Timeline<SurfaceWidgetEntry>) -> Void) {
        completion(Self.buildTimeline(at: Date()))
    }

    /// Builds a single-entry timeline with a calm 300 s `.after(...)` fallback policy.
    public static func buildTimeline(at now: Date = Date(),
                                     fileManager: FileManager = .default) -> Timeline<SurfaceWidgetEntry> {
        let live = SurfaceWidgetStore.loadSnapshot(fileManager: fileManager)
        let entry = SurfaceWidgetEntry(
            date: now,
            snapshot: live ?? WidgetSnapshot(capturedAt: now.timeIntervalSince1970),
            hasLiveSnapshot: live != nil,
            recentMarkAt: SurfaceWidgetStore.loadLastMarkTimestamp(fileManager: fileManager)
        )
        let nextReload = now.addingTimeInterval(SurfaceWidgetStore.timelineFallbackInterval)
        return Timeline(entries: [entry], policy: .after(nextReload))
    }
}

// MARK: - 1. Power & Battery Widget

private struct SurfacePowerWidgetView: View {
    let entry: SurfaceWidgetEntry
    @Environment(\.widgetFamily) private var family

    private var s: WidgetSnapshot { entry.snapshot }
    private var headlineWatts: Double? { s.boardWatts ?? s.pkgWatts }
    private var headlineLabel: String { s.boardWatts != nil ? "BOARD" : "PKG" }
    private var powerTint: Color { InstrumentPalette.powerColor(watts: headlineWatts, onBattery: s.onBattery) }

    private var batteryIcon: String {
        if s.batteryState == "charging" { return "battery.100percent.bolt" }
        guard let pct = s.batteryChargePct else { return "battery.75percent" }
        if pct >= 88 { return "battery.100percent" }
        if pct >= 62 { return "battery.75percent" }
        if pct >= 38 { return "battery.50percent" }
        if pct >= 15 { return "battery.25percent" }
        return "battery.0percent"
    }

    private var sourceSubtitle: String {
        if let eta = s.batteryTimeRemaining, !eta.isEmpty, eta != "calculating" {
            return s.onBattery == true ? "\(eta) left" : "\(eta) to full"
        }
        if let state = s.batteryState, !state.isEmpty {
            return state.capitalized
        }
        return entry.hasLiveSnapshot ? "AC Power" : "Open BigSurf Ace"
    }

    var body: some View {
        Group {
            switch family {
            case .systemSmall:
                smallBody
            case .systemMedium:
                mediumBody
            default:
                largeBody
            }
        }
        .containerBackground(.fill.tertiary, for: .widget)
    }

    private var smallBody: some View {
        VStack(alignment: .leading, spacing: 6) {
            HStack(spacing: 4) {
                Image(systemName: batteryIcon)
                    .font(.system(size: 11, weight: .semibold))
                    .foregroundStyle(powerTint)
                    .widgetAccentable()
                Text(SurfaceWidgetFormatting.percent(s.batteryChargePct))
                    .font(.system(size: 11.5, weight: .bold, design: .rounded))
                    .monospacedDigit()
                Spacer(minLength: 2)
                if let lim = s.chargeLimit, lim > 0 && lim < 100 {
                    InstrumentPill(text: "\(lim)%", tint: InstrumentPalette.cyan, accented: true)
                }
            }

            HStack(alignment: .firstTextBaseline, spacing: 4) {
                Text(SurfaceWidgetFormatting.wattsNumber(headlineWatts))
                    .font(.system(size: 26, weight: .bold, design: .rounded))
                    .monospacedDigit()
                    .lineLimit(1)
                    .minimumScaleFactor(0.75)
                Text("W")
                    .font(.system(size: 12, weight: .bold, design: .rounded))
                    .foregroundStyle(.secondary)
                Spacer(minLength: 2)
                Text(headlineLabel)
                    .font(.system(size: 8.5, weight: .bold))
                    .tracking(0.5)
                    .foregroundStyle(.secondary)
            }

            SparklinePlot(traces: [
                SparklineTrace(
                    samples: s.sparklines.boardWatts.isEmpty ? s.sparklines.pkgWatts : s.sparklines.boardWatts,
                    color: powerTint,
                    lineWidth: 1.7,
                    filled: true
                ),
                SparklineTrace(
                    samples: s.sparklines.boardWatts.isEmpty ? [] : s.sparklines.pkgWatts,
                    color: InstrumentPalette.cyan,
                    lineWidth: 1.2
                )
            ])
            .frame(maxHeight: .infinity)

            HStack(spacing: 4) {
                Text("PKG \(SurfaceWidgetFormatting.watts(s.pkgWatts))")
                    .font(.system(size: 9.5, weight: .semibold, design: .rounded))
                    .monospacedDigit()
                    .foregroundStyle(.secondary)
                Spacer(minLength: 2)
                Text(sourceSubtitle)
                    .font(.system(size: 9.5, weight: .medium))
                    .foregroundStyle(.secondary)
                    .lineLimit(1)
            }
        }
    }

    private var mediumBody: some View {
        HStack(spacing: 12) {
            VStack(alignment: .leading, spacing: 5) {
                InstrumentSectionTitle(icon: "bolt.fill", title: "POWER & BATTERY", tint: powerTint)

                HStack(alignment: .firstTextBaseline, spacing: 3) {
                    Text(SurfaceWidgetFormatting.wattsNumber(headlineWatts))
                        .font(.system(size: 29, weight: .bold, design: .rounded))
                        .monospacedDigit()
                        .lineLimit(1)
                        .minimumScaleFactor(0.75)
                    Text("W \(headlineLabel.lowercased())")
                        .font(.system(size: 11, weight: .semibold, design: .rounded))
                        .foregroundStyle(.secondary)
                }

                Spacer(minLength: 0)

                HStack(spacing: 5) {
                    Image(systemName: batteryIcon)
                        .font(.system(size: 12, weight: .semibold))
                        .foregroundStyle(powerTint)
                        .widgetAccentable()
                    Text(SurfaceWidgetFormatting.percent(s.batteryChargePct))
                        .font(.system(size: 13, weight: .bold, design: .rounded))
                        .monospacedDigit()
                    Text("· \(sourceSubtitle)")
                        .font(.system(size: 10.5, weight: .medium))
                        .foregroundStyle(.secondary)
                        .lineLimit(1)
                }

                HStack(spacing: 5) {
                    if let lim = s.chargeLimit, lim > 0 && lim < 100 {
                        InstrumentPill(icon: "shield.lefthalf.filled", text: "\(lim)% Cap", tint: InstrumentPalette.cyan, accented: true)
                    } else {
                        InstrumentPill(text: "100% Full", tint: InstrumentPalette.emerald)
                    }
                    if let mode = s.adapterMode {
                        InstrumentPill(text: SurfaceWidgetFormatting.powerModeShort(mode), tint: InstrumentPalette.indigo)
                    }
                }
            }
            .frame(width: 136, alignment: .leading)

            VStack(alignment: .leading, spacing: 6) {
                SparklinePlot(traces: [
                    SparklineTrace(
                        samples: s.sparklines.boardWatts.isEmpty ? s.sparklines.pkgWatts : s.sparklines.boardWatts,
                        color: powerTint,
                        lineWidth: 1.7,
                        filled: true
                    ),
                    SparklineTrace(
                        samples: s.sparklines.boardWatts.isEmpty ? [] : s.sparklines.pkgWatts,
                        color: InstrumentPalette.cyan,
                        lineWidth: 1.25
                    )
                ])
                .frame(maxHeight: .infinity)

                ProportionalSplitBar(segments: domainSegments)

                HStack(spacing: 6) {
                    railLabel("PKG", watts: s.pkgWatts, tint: InstrumentPalette.cyan)
                    Spacer(minLength: 0)
                    railLabel("CPU", watts: s.pp0Watts, tint: InstrumentPalette.indigo)
                    Spacer(minLength: 0)
                    railLabel("GPU", watts: s.pp1Watts, tint: InstrumentPalette.emerald)
                    Spacer(minLength: 0)
                    railLabel("SoC", watts: s.socRestWatts, tint: InstrumentPalette.amber)
                }
            }
        }
    }

    private var largeBody: some View {
        VStack(alignment: .leading, spacing: 10) {
            HStack {
                InstrumentSectionTitle(icon: "bolt.fill", title: "SURFACE POWER & BATTERY", tint: powerTint)
                Spacer()
                if let lim = s.chargeLimit, lim > 0 && lim < 100 {
                    InstrumentPill(icon: "shield.lefthalf.filled", text: "\(lim)% Limit", tint: InstrumentPalette.cyan, accented: true)
                }
                InstrumentPill(
                    icon: s.onBattery == true ? "battery.75percent" : "powerplug.fill",
                    text: SurfaceWidgetFormatting.powerModeTitle(s.adapterMode),
                    tint: powerTint
                )
            }

            HStack(alignment: .bottom, spacing: 14) {
                VStack(alignment: .leading, spacing: 2) {
                    Text("WHOLE BOARD")
                        .font(.system(size: 8.5, weight: .bold))
                        .tracking(0.6)
                        .foregroundStyle(.secondary)
                    HStack(alignment: .firstTextBaseline, spacing: 3) {
                        Text(SurfaceWidgetFormatting.wattsNumber(headlineWatts))
                            .font(.system(size: 34, weight: .bold, design: .rounded))
                            .monospacedDigit()
                        Text("W")
                            .font(.system(size: 14, weight: .bold, design: .rounded))
                            .foregroundStyle(.secondary)
                    }
                }

                VStack(alignment: .leading, spacing: 2) {
                    Text("LUNAR LAKE PKG")
                        .font(.system(size: 8.5, weight: .bold))
                        .tracking(0.6)
                        .foregroundStyle(.secondary)
                    Text(SurfaceWidgetFormatting.watts(s.pkgWatts))
                        .font(.system(size: 20, weight: .bold, design: .rounded))
                        .monospacedDigit()
                        .foregroundStyle(InstrumentPalette.cyan)
                }

                Spacer()

                VStack(alignment: .trailing, spacing: 2) {
                    HStack(spacing: 4) {
                        Image(systemName: batteryIcon)
                            .font(.system(size: 13, weight: .semibold))
                            .foregroundStyle(powerTint)
                            .widgetAccentable()
                        Text(SurfaceWidgetFormatting.percent(s.batteryChargePct))
                            .font(.system(size: 18, weight: .bold, design: .rounded))
                            .monospacedDigit()
                    }
                    Text(sourceSubtitle)
                        .font(.system(size: 10.5, weight: .medium))
                        .foregroundStyle(.secondary)
                }
            }

            SubtleInstrumentCard(padding: 8) {
                VStack(alignment: .leading, spacing: 5) {
                    HStack {
                        Text("60-Sample Board vs Package Power")
                            .font(.system(size: 9.5, weight: .semibold))
                            .foregroundStyle(.secondary)
                        Spacer()
                        let peak = (s.sparklines.boardWatts.isEmpty ? s.sparklines.pkgWatts : s.sparklines.boardWatts).max()
                        Text("Peak \(SurfaceWidgetFormatting.watts(peak))")
                            .font(.system(size: 9.5, weight: .medium, design: .rounded))
                            .monospacedDigit()
                            .foregroundStyle(.secondary)
                    }
                    SparklinePlot(traces: [
                        SparklineTrace(
                            samples: s.sparklines.boardWatts.isEmpty ? s.sparklines.pkgWatts : s.sparklines.boardWatts,
                            color: powerTint,
                            lineWidth: 1.8,
                            filled: true
                        ),
                        SparklineTrace(
                            samples: s.sparklines.boardWatts.isEmpty ? [] : s.sparklines.pkgWatts,
                            color: InstrumentPalette.cyan,
                            lineWidth: 1.35
                        )
                    ])
                    .frame(height: 86)
                }
            }

            VStack(alignment: .leading, spacing: 6) {
                ProportionalSplitBar(segments: domainSegments, height: 7)
                HStack(spacing: 8) {
                    domainCard(title: "CPU PP0", watts: s.pp0Watts, tint: InstrumentPalette.indigo)
                    domainCard(title: "XE2 PP1", watts: s.pp1Watts, tint: InstrumentPalette.emerald)
                    domainCard(title: "SOC REST", watts: s.socRestWatts, tint: InstrumentPalette.amber)
                    domainCard(title: "PANEL/REST", watts: boardRestWatts, tint: InstrumentPalette.cyan)
                }
            }
        }
    }

    private var boardRestWatts: Double? {
        guard let b = s.boardWatts, let p = s.pkgWatts, b.isFinite, p.isFinite else { return nil }
        return max(0, b - p)
    }

    private var domainSegments: [SplitSegment] {
        [
            SplitSegment(id: "pp0", value: s.pp0Watts ?? 0, color: InstrumentPalette.indigo, accented: true),
            SplitSegment(id: "pp1", value: s.pp1Watts ?? 0, color: InstrumentPalette.emerald),
            SplitSegment(id: "soc", value: s.socRestWatts ?? 0, color: InstrumentPalette.amber),
            SplitSegment(id: "rest", value: boardRestWatts ?? 0, color: InstrumentPalette.cyan)
        ]
    }

    private func railLabel(_ label: String, watts: Double?, tint: Color) -> some View {
        VStack(alignment: .leading, spacing: 1) {
            Text(label)
                .font(.system(size: 8, weight: .bold))
                .tracking(0.4)
                .foregroundStyle(.secondary)
            Text(SurfaceWidgetFormatting.watts(watts))
                .font(.system(size: 9.5, weight: .semibold, design: .rounded))
                .monospacedDigit()
        }
    }

    private func domainCard(title: String, watts: Double?, tint: Color) -> some View {
        SubtleInstrumentCard(padding: 6.5) {
            VStack(alignment: .leading, spacing: 2) {
                HStack(spacing: 4) {
                    Circle()
                        .fill(tint)
                        .frame(width: 5, height: 5)
                    Text(title)
                        .font(.system(size: 8, weight: .bold))
                        .tracking(0.35)
                        .foregroundStyle(.secondary)
                        .lineLimit(1)
                }
                Text(SurfaceWidgetFormatting.watts(watts))
                    .font(.system(size: 12, weight: .bold, design: .rounded))
                    .monospacedDigit()
                    .lineLimit(1)
            }
            .frame(maxWidth: .infinity, alignment: .leading)
        }
    }
}

public struct SurfacePowerWidget: Widget {
    public init() {}

    public var body: some WidgetConfiguration {
        StaticConfiguration(kind: SurfaceWidgetKind.power, provider: SurfaceWidgetProvider()) { entry in
            SurfacePowerWidgetView(entry: entry)
        }
        .configurationDisplayName("Power & Battery")
        .description("Whole-board vs Lunar Lake CPU/GPU/SoC rail watts, 60-sample power sparkline, battery ETA, and charge ceiling.")
        .supportedFamilies([.systemSmall, .systemMedium, .systemLarge])
    }
}

// MARK: - 2. CPU, Xe2 GPU & Display Widget

private struct SurfaceComputeWidgetView: View {
    let entry: SurfaceWidgetEntry
    @Environment(\.widgetFamily) private var family

    private var s: WidgetSnapshot { entry.snapshot }
    private var displayRateText: String {
        if let fps = s.liveFps, fps.isFinite {
            return String(format: "%.0f FPS", fps.rounded())
        }
        return SurfaceWidgetFormatting.hz(s.panelRefreshHz)
    }

    var body: some View {
        Group {
            switch family {
            case .systemSmall:
                smallBody
            case .systemMedium:
                mediumBody
            default:
                largeBody
            }
        }
        .containerBackground(.fill.tertiary, for: .widget)
    }

    private var smallBody: some View {
        VStack(alignment: .leading, spacing: 5.5) {
            HStack {
                InstrumentSectionTitle(icon: "cpu", title: "COMPUTE", tint: InstrumentPalette.cyan)
                Spacer(minLength: 2)
                InstrumentPill(text: displayRateText, tint: InstrumentPalette.emerald, accented: true)
            }

            HStack(spacing: 8) {
                compactClusterStat("P-CORE", pct: s.pCoreLoadPct, sub: SurfaceWidgetFormatting.frequency(s.pCoreMHz), tint: InstrumentPalette.cyan)
                compactClusterStat("E-CORE", pct: s.eCoreLoadPct, sub: SurfaceWidgetFormatting.frequency(s.eCoreMHz), tint: InstrumentPalette.mint)
            }

            SparklinePlot(
                traces: [
                    SparklineTrace(samples: s.sparklines.pCoreLoad, color: InstrumentPalette.cyan, lineWidth: 1.6, filled: true),
                    SparklineTrace(samples: s.sparklines.gpuUsage, color: InstrumentPalette.indigo, lineWidth: 1.35)
                ],
                fixedRange: 0...100
            )
            .frame(maxHeight: .infinity)

            HStack {
                Text("Xe2 \(SurfaceWidgetFormatting.percent(s.gpuUsagePct))")
                    .font(.system(size: 9.5, weight: .semibold, design: .rounded))
                    .monospacedDigit()
                Spacer()
                Text(SurfaceWidgetFormatting.frequency(s.gt0MHz))
                    .font(.system(size: 9.5, weight: .medium, design: .rounded))
                    .monospacedDigit()
                    .foregroundStyle(.secondary)
            }
        }
    }

    private var mediumBody: some View {
        VStack(alignment: .leading, spacing: 7) {
            HStack {
                InstrumentSectionTitle(icon: "cpu.fill", title: "LION COVE · SKYMONT · XE2", tint: InstrumentPalette.cyan)
                Spacer()
                InstrumentPill(
                    icon: "display",
                    text: "\(displayRateText) · \(s.panelRefreshHz.map { String(format: "%.0f Hz", $0) } ?? "VRR")",
                    tint: InstrumentPalette.emerald,
                    accented: true
                )
            }

            HStack(spacing: 10) {
                clusterHeaderBlock(
                    name: "LION COVE P",
                    load: s.pCoreLoadPct,
                    detail: SurfaceWidgetFormatting.frequency(s.pCoreMHz),
                    tint: InstrumentPalette.cyan
                )
                clusterHeaderBlock(
                    name: "SKYMONT E",
                    load: s.eCoreLoadPct,
                    detail: SurfaceWidgetFormatting.frequency(s.eCoreMHz),
                    tint: InstrumentPalette.mint
                )
                clusterHeaderBlock(
                    name: "XE2 GPU",
                    load: s.gpuUsagePct,
                    detail: SurfaceWidgetFormatting.frequency(s.gt0MHz),
                    tint: InstrumentPalette.indigo
                )
            }

            HStack(spacing: 10) {
                VStack(alignment: .leading, spacing: 2) {
                    Text("CPU P / E %")
                        .font(.system(size: 8, weight: .bold))
                        .tracking(0.45)
                        .foregroundStyle(.secondary)
                    SparklinePlot(
                        traces: [
                            SparklineTrace(samples: s.sparklines.pCoreLoad, color: InstrumentPalette.cyan, lineWidth: 1.6, filled: true),
                            SparklineTrace(samples: s.sparklines.eCoreLoad, color: InstrumentPalette.mint, lineWidth: 1.25)
                        ],
                        fixedRange: 0...100
                    )
                }
                VStack(alignment: .leading, spacing: 2) {
                    Text("XE2 % & LIVE FPS")
                        .font(.system(size: 8, weight: .bold))
                        .tracking(0.45)
                        .foregroundStyle(.secondary)
                    SparklinePlot(
                        traces: [
                            SparklineTrace(samples: s.sparklines.gpuUsage, color: InstrumentPalette.indigo, lineWidth: 1.6, filled: true),
                            SparklineTrace(
                                samples: s.sparklines.liveFps.map { min(100.0, ($0 / 120.0) * 100.0) },
                                color: InstrumentPalette.emerald,
                                lineWidth: 1.2,
                                dashed: true
                            )
                        ],
                        fixedRange: 0...100
                    )
                }
            }
            .frame(maxHeight: .infinity)
        }
    }

    private var largeBody: some View {
        VStack(alignment: .leading, spacing: 9) {
            HStack {
                InstrumentSectionTitle(icon: "cpu.fill", title: "CPU, XE2 GPU & VRR DISPLAY", tint: InstrumentPalette.cyan)
                Spacer()
                if let route = s.schedRoute, !route.isEmpty {
                    InstrumentPill(text: route, tint: InstrumentPalette.indigo)
                }
                InstrumentPill(
                    icon: "display",
                    text: "\(displayRateText) · \(SurfaceWidgetFormatting.hz(s.panelRefreshHz))",
                    tint: InstrumentPalette.emerald,
                    accented: true
                )
            }

            HStack(spacing: 8) {
                largeEngineTile(
                    title: "LION COVE P",
                    hero: SurfaceWidgetFormatting.percent(s.pCoreLoadPct),
                    sub: SurfaceWidgetFormatting.frequency(s.pCoreMHz),
                    tint: InstrumentPalette.cyan
                )
                largeEngineTile(
                    title: "SKYMONT E",
                    hero: SurfaceWidgetFormatting.percent(s.eCoreLoadPct),
                    sub: SurfaceWidgetFormatting.frequency(s.eCoreMHz),
                    tint: InstrumentPalette.mint
                )
                largeEngineTile(
                    title: "XE2 3D GT0",
                    hero: SurfaceWidgetFormatting.percent(s.gpuUsagePct),
                    sub: "\(SurfaceWidgetFormatting.frequency(s.gt0MHz)) · RC6 \(SurfaceWidgetFormatting.percent(s.gt0Rc6Pct))",
                    tint: InstrumentPalette.indigo
                )
            }

            SubtleInstrumentCard(padding: 8) {
                VStack(alignment: .leading, spacing: 4) {
                    HStack {
                        Text("Lunar Lake Lion Cove P vs Skymont E Load")
                            .font(.system(size: 9.5, weight: .semibold))
                            .foregroundStyle(.secondary)
                        Spacer()
                        if let binds = s.schedBinds {
                            Text("\(Int(binds)) sched binds")
                                .font(.system(size: 9, weight: .medium, design: .rounded))
                                .monospacedDigit()
                                .foregroundStyle(.secondary)
                        }
                    }
                    SparklinePlot(
                        traces: [
                            SparklineTrace(samples: s.sparklines.pCoreLoad, color: InstrumentPalette.cyan, lineWidth: 1.75, filled: true),
                            SparklineTrace(samples: s.sparklines.eCoreLoad, color: InstrumentPalette.mint, lineWidth: 1.35)
                        ],
                        fixedRange: 0...100
                    )
                    .frame(height: 68)
                }
            }

            SubtleInstrumentCard(padding: 8) {
                VStack(alignment: .leading, spacing: 4) {
                    HStack {
                        Text("Xe2 GPU Busy % & VRR Flip Cadence")
                            .font(.system(size: 9.5, weight: .semibold))
                            .foregroundStyle(.secondary)
                        Spacer()
                        Text(s.vrrActive ?? "VRR Panel")
                            .font(.system(size: 9, weight: .medium))
                            .foregroundStyle(.secondary)
                            .lineLimit(1)
                    }
                    SparklinePlot(
                        traces: [
                            SparklineTrace(samples: s.sparklines.gpuUsage, color: InstrumentPalette.indigo, lineWidth: 1.75, filled: true),
                            SparklineTrace(
                                samples: s.sparklines.liveFps.map { min(100.0, ($0 / 120.0) * 100.0) },
                                color: InstrumentPalette.emerald,
                                lineWidth: 1.3,
                                dashed: true
                            )
                        ],
                        fixedRange: 0...100
                    )
                    .frame(height: 68)
                }
            }
        }
    }

    private func compactClusterStat(_ label: String, pct: Double?, sub: String, tint: Color) -> some View {
        VStack(alignment: .leading, spacing: 1) {
            Text(label)
                .font(.system(size: 8, weight: .bold))
                .tracking(0.4)
                .foregroundStyle(.secondary)
            Text(SurfaceWidgetFormatting.percent(pct))
                .font(.system(size: 16, weight: .bold, design: .rounded))
                .monospacedDigit()
            Text(sub)
                .font(.system(size: 8.5, weight: .medium, design: .rounded))
                .monospacedDigit()
                .foregroundStyle(.secondary)
                .lineLimit(1)
        }
        .frame(maxWidth: .infinity, alignment: .leading)
    }

    private func clusterHeaderBlock(name: String, load: Double?, detail: String, tint: Color) -> some View {
        VStack(alignment: .leading, spacing: 1) {
            HStack(spacing: 4) {
                Circle()
                    .fill(tint)
                    .frame(width: 5, height: 5)
                Text(name)
                    .font(.system(size: 8, weight: .bold))
                    .tracking(0.4)
                    .foregroundStyle(.secondary)
                    .lineLimit(1)
            }
            HStack(alignment: .firstTextBaseline, spacing: 4) {
                Text(SurfaceWidgetFormatting.percent(load))
                    .font(.system(size: 17, weight: .bold, design: .rounded))
                    .monospacedDigit()
                Text(detail)
                    .font(.system(size: 9, weight: .medium, design: .rounded))
                    .monospacedDigit()
                    .foregroundStyle(.secondary)
                    .lineLimit(1)
            }
        }
        .frame(maxWidth: .infinity, alignment: .leading)
    }

    private func largeEngineTile(title: String, hero: String, sub: String, tint: Color) -> some View {
        SubtleInstrumentCard(padding: 7) {
            VStack(alignment: .leading, spacing: 2) {
                HStack(spacing: 4) {
                    Circle().fill(tint).frame(width: 5, height: 5)
                    Text(title)
                        .font(.system(size: 8, weight: .bold))
                        .tracking(0.4)
                        .foregroundStyle(.secondary)
                        .lineLimit(1)
                }
                Text(hero)
                    .font(.system(size: 19, weight: .bold, design: .rounded))
                    .monospacedDigit()
                Text(sub)
                    .font(.system(size: 8.5, weight: .medium, design: .rounded))
                    .monospacedDigit()
                    .foregroundStyle(.secondary)
                    .lineLimit(1)
                    .minimumScaleFactor(0.8)
            }
            .frame(maxWidth: .infinity, alignment: .leading)
        }
    }
}

public struct SurfaceComputeWidget: Widget {
    public init() {}

    public var body: some WidgetConfiguration {
        StaticConfiguration(kind: SurfaceWidgetKind.compute, provider: SurfaceWidgetProvider()) { entry in
            SurfaceComputeWidgetView(entry: entry)
        }
        .configurationDisplayName("CPU, Xe2 GPU & Display")
        .description("Lion Cove P-core and Skymont E-core load/clocks, Xe2 GPU activity, live VRR Hz, and dual sparklines.")
        .supportedFamilies([.systemSmall, .systemMedium, .systemLarge])
    }
}

// MARK: - 3. Thermals & Standby Widget

private struct SurfaceThermalStandbyWidgetView: View {
    let entry: SurfaceWidgetEntry
    @Environment(\.widgetFamily) private var family

    private var s: WidgetSnapshot { entry.snapshot }
    private var thermalTint: Color { InstrumentPalette.thermalColor(tempC: s.pkgTempC) }
    private var headroom: Double? { SurfaceWidgetFormatting.headroomC(s) }
    private var standbyLine: String { SurfaceWidgetFormatting.standbyHeadline(s) }

    private var standbyHealthy: Bool {
        if let fails = s.standbyFailures, fails > 0 { return false }
        if let w = s.standbyLastPkgW { return w < 1.5 }
        return true
    }

    var body: some View {
        Group {
            switch family {
            case .systemSmall:
                smallBody
            case .systemMedium:
                mediumBody
            default:
                largeBody
            }
        }
        .containerBackground(.fill.tertiary, for: .widget)
    }

    private var smallBody: some View {
        VStack(alignment: .leading, spacing: 5.5) {
            HStack {
                InstrumentSectionTitle(icon: "thermometer.medium", title: "THERMAL", tint: thermalTint)
                Spacer(minLength: 2)
                InstrumentPill(icon: "fan", text: SurfaceWidgetFormatting.fanShort(s.fanRPM), tint: InstrumentPalette.cyan)
            }

            HStack(alignment: .firstTextBaseline, spacing: 5) {
                Text(SurfaceWidgetFormatting.tempC(s.pkgTempC))
                    .font(.system(size: 24, weight: .bold, design: .rounded))
                    .monospacedDigit()
                Spacer(minLength: 2)
                Text(headroom.map { String(format: "+%.0f° to 95°", $0) } ?? "95°C cap")
                    .font(.system(size: 9, weight: .semibold, design: .rounded))
                    .monospacedDigit()
                    .foregroundStyle(.secondary)
            }

            ThermalHeadroomBar(pkgTempC: s.pkgTempC)

            SparklinePlot(traces: [
                SparklineTrace(samples: s.sparklines.pkgTempC, color: thermalTint, lineWidth: 1.6, filled: true),
                SparklineTrace(samples: s.sparklines.skinMaxTempC, color: InstrumentPalette.cyan, lineWidth: 1.2)
            ])
            .frame(maxHeight: .infinity)

            HStack(spacing: 4) {
                Image(systemName: "moon.zzz.fill")
                    .font(.system(size: 8.5, weight: .bold))
                    .foregroundStyle(standbyHealthy ? InstrumentPalette.emerald : InstrumentPalette.amber)
                    .widgetAccentable()
                Text(standbyLine)
                    .font(.system(size: 9, weight: .semibold, design: .rounded))
                    .monospacedDigit()
                    .foregroundStyle(.secondary)
                    .lineLimit(1)
                    .minimumScaleFactor(0.8)
            }
        }
    }

    private var mediumBody: some View {
        VStack(alignment: .leading, spacing: 7) {
            HStack {
                InstrumentSectionTitle(icon: "thermometer.medium", title: "THERMALS & DARK STANDBY", tint: thermalTint)
                Spacer()
                InstrumentPill(icon: "fan", text: SurfaceWidgetFormatting.fan(s.fanRPM), tint: InstrumentPalette.cyan)
            }

            HStack(spacing: 12) {
                VStack(alignment: .leading, spacing: 5) {
                    HStack(spacing: 10) {
                        sensorPair("PKG", temp: s.pkgTempC, tint: thermalTint)
                        sensorPair("SKIN", temp: s.skinMaxTempC, tint: InstrumentPalette.cyan)
                        sensorPair("WI-FI", temp: s.wifiTempC, tint: InstrumentPalette.indigo)
                    }
                    ThermalHeadroomBar(pkgTempC: s.pkgTempC)
                    Text(headroom.map { String(format: "%.0f °C headroom to 95 °C limit", $0) } ?? "95 °C package ceiling")
                        .font(.system(size: 9, weight: .medium, design: .rounded))
                        .monospacedDigit()
                        .foregroundStyle(.secondary)
                }
                .frame(width: 158, alignment: .leading)

                SparklinePlot(traces: [
                    SparklineTrace(samples: s.sparklines.pkgTempC, color: thermalTint, lineWidth: 1.7, filled: true),
                    SparklineTrace(samples: s.sparklines.wifiTempC, color: InstrumentPalette.indigo, lineWidth: 1.25),
                    SparklineTrace(samples: s.sparklines.skinMaxTempC, color: InstrumentPalette.cyan, lineWidth: 1.2)
                ])
                .frame(maxHeight: .infinity)
            }

            SubtleInstrumentCard(padding: 6) {
                HStack(spacing: 6) {
                    Image(systemName: "moon.zzz.fill")
                        .font(.system(size: 10, weight: .bold))
                        .foregroundStyle(standbyHealthy ? InstrumentPalette.emerald : InstrumentPalette.amber)
                        .widgetAccentable()
                    Text("LAST STANDBY")
                        .font(.system(size: 8, weight: .bold))
                        .tracking(0.45)
                        .foregroundStyle(.secondary)
                    Text(standbyLine)
                        .font(.system(size: 10, weight: .bold, design: .rounded))
                        .monospacedDigit()
                        .lineLimit(1)
                    Spacer(minLength: 2)
                    if let pc6 = s.standbyLastPc6Pct {
                        Text(String(format: "PC6 %.0f%%", pc6))
                            .font(.system(size: 9, weight: .medium, design: .rounded))
                            .monospacedDigit()
                            .foregroundStyle(.secondary)
                    }
                }
            }
        }
    }

    private var largeBody: some View {
        VStack(alignment: .leading, spacing: 9) {
            HStack {
                InstrumentSectionTitle(icon: "thermometer.medium", title: "THERMALS & S0IX STANDBY", tint: thermalTint)
                Spacer()
                InstrumentPill(icon: "fan", text: SurfaceWidgetFormatting.fan(s.fanRPM), tint: InstrumentPalette.cyan, accented: true)
            }

            HStack(spacing: 8) {
                sensorCard("CPU PKG", temp: s.pkgTempC, tint: thermalTint)
                sensorCard("CORE MAX", temp: s.coreMaxTempC, tint: InstrumentPalette.amber)
                sensorCard("SKIN MAX", temp: s.skinMaxTempC, tint: InstrumentPalette.cyan)
                sensorCard("WI-FI 7", temp: s.wifiTempC, tint: InstrumentPalette.indigo)
            }

            VStack(alignment: .leading, spacing: 4) {
                HStack {
                    Text(headroom.map { String(format: "%.0f °C Headroom to 95 °C Package Ceiling", $0) } ?? "95 °C Package Ceiling")
                        .font(.system(size: 9.5, weight: .semibold, design: .rounded))
                        .monospacedDigit()
                        .foregroundStyle(.secondary)
                    Spacer()
                    Text("TJMax 95 °C")
                        .font(.system(size: 9, weight: .bold, design: .rounded))
                        .foregroundStyle(.secondary)
                }
                ThermalHeadroomBar(pkgTempC: s.pkgTempC)
            }

            SubtleInstrumentCard(padding: 8) {
                VStack(alignment: .leading, spacing: 4) {
                    HStack {
                        Text("Package · Wi-Fi · Chassis Skin (°C)")
                            .font(.system(size: 9.5, weight: .semibold))
                            .foregroundStyle(.secondary)
                        Spacer()
                        if let pk = s.sparklines.pkgTempC.max() {
                            Text(String(format: "Peak %.0f°C", pk))
                                .font(.system(size: 9, weight: .medium, design: .rounded))
                                .monospacedDigit()
                                .foregroundStyle(.secondary)
                        }
                    }
                    SparklinePlot(traces: [
                        SparklineTrace(samples: s.sparklines.pkgTempC, color: thermalTint, lineWidth: 1.8, filled: true),
                        SparklineTrace(samples: s.sparklines.wifiTempC, color: InstrumentPalette.indigo, lineWidth: 1.3),
                        SparklineTrace(samples: s.sparklines.skinMaxTempC, color: InstrumentPalette.cyan, lineWidth: 1.25)
                    ])
                    .frame(height: 82)
                }
            }

            SubtleInstrumentCard(padding: 8) {
                VStack(alignment: .leading, spacing: 6) {
                    HStack {
                        Image(systemName: "moon.zzz.fill")
                            .font(.system(size: 11, weight: .bold))
                            .foregroundStyle(standbyHealthy ? InstrumentPalette.emerald : InstrumentPalette.amber)
                            .widgetAccentable()
                        Text("DARK STANDBY RESIDENCY")
                            .font(.system(size: 8.5, weight: .bold))
                            .tracking(0.5)
                            .foregroundStyle(.secondary)
                        Spacer()
                        if let count = s.standbyIntervals {
                            let fails = Int((s.standbyFailures ?? 0).rounded())
                            Text("\(Int(count.rounded())) runs · \(fails) fail")
                                .font(.system(size: 9, weight: .medium, design: .rounded))
                                .monospacedDigit()
                                .foregroundStyle(.secondary)
                        }
                    }

                    Text(standbyLine)
                        .font(.system(size: 15, weight: .bold, design: .rounded))
                        .monospacedDigit()

                    ProportionalSplitBar(segments: cStateSegments, height: 6)

                    HStack(spacing: 12) {
                        cStateLegend("PC10", pct: s.standbyLastPc10Pct, tint: InstrumentPalette.emerald)
                        cStateLegend("PC6", pct: s.standbyLastPc6Pct, tint: InstrumentPalette.cyan)
                        cStateLegend("PC2", pct: s.standbyLastPc2Pct, tint: InstrumentPalette.indigo)
                        Spacer()
                        if let status = s.standbyEverydayStatus {
                            Text(status)
                                .font(.system(size: 9, weight: .medium))
                                .foregroundStyle(.secondary)
                                .lineLimit(1)
                        }
                    }
                }
            }
        }
    }

    private var cStateSegments: [SplitSegment] {
        let pc10 = s.standbyLastPc10Pct ?? 0
        let pc6 = s.standbyLastPc6Pct ?? 0
        let pc2 = s.standbyLastPc2Pct ?? 0
        let rest = max(0, 100.0 - pc10 - pc6 - pc2)
        return [
            SplitSegment(id: "pc10", value: pc10, color: InstrumentPalette.emerald, accented: true),
            SplitSegment(id: "pc6", value: pc6, color: InstrumentPalette.cyan),
            SplitSegment(id: "pc2", value: pc2, color: InstrumentPalette.indigo),
            SplitSegment(id: "c0", value: rest, color: Color.secondary.opacity(0.35))
        ]
    }

    private func sensorPair(_ name: String, temp: Double?, tint: Color) -> some View {
        VStack(alignment: .leading, spacing: 1) {
            Text(name)
                .font(.system(size: 8, weight: .bold))
                .tracking(0.4)
                .foregroundStyle(.secondary)
            Text(SurfaceWidgetFormatting.tempShort(temp))
                .font(.system(size: 16, weight: .bold, design: .rounded))
                .monospacedDigit()
        }
    }

    private func sensorCard(_ name: String, temp: Double?, tint: Color) -> some View {
        SubtleInstrumentCard(padding: 6.5) {
            VStack(alignment: .leading, spacing: 2) {
                HStack(spacing: 4) {
                    Circle().fill(tint).frame(width: 5, height: 5)
                    Text(name)
                        .font(.system(size: 7.8, weight: .bold))
                        .tracking(0.35)
                        .foregroundStyle(.secondary)
                        .lineLimit(1)
                }
                Text(SurfaceWidgetFormatting.tempC(temp))
                    .font(.system(size: 14, weight: .bold, design: .rounded))
                    .monospacedDigit()
            }
            .frame(maxWidth: .infinity, alignment: .leading)
        }
    }

    private func cStateLegend(_ label: String, pct: Double?, tint: Color) -> some View {
        HStack(spacing: 4) {
            Circle().fill(tint).frame(width: 5, height: 5)
            Text("\(label) \(SurfaceWidgetFormatting.percent(pct))")
                .font(.system(size: 9, weight: .semibold, design: .rounded))
                .monospacedDigit()
                .foregroundStyle(.secondary)
        }
    }
}

public struct SurfaceThermalStandbyWidget: Widget {
    public init() {}

    public var body: some WidgetConfiguration {
        StaticConfiguration(kind: SurfaceWidgetKind.thermalStandby, provider: SurfaceWidgetProvider()) { entry in
            SurfaceThermalStandbyWidgetView(entry: entry)
        }
        .configurationDisplayName("Thermals & Standby")
        .description("Package, skin, and Wi-Fi °C sparkline, headroom to 95 °C, fan RPM, and last dark-standby PC10 summary.")
        .supportedFamilies([.systemSmall, .systemMedium, .systemLarge])
    }
}

// MARK: - 4. Surface Quick Controls Widget

private struct SurfaceQuickControlsWidgetView: View {
    let entry: SurfaceWidgetEntry
    @Environment(\.widgetFamily) private var family

    private var s: WidgetSnapshot { entry.snapshot }

    private var powerSymbol: String {
        switch s.adapterMode?.lowercased() {
        case "performance": return "bolt.fill"
        case BatteryPolicy.saver: return "leaf.fill"
        default: return "dial.medium.fill"
        }
    }

    private var powerTint: Color {
        switch s.adapterMode?.lowercased() {
        case "performance": return InstrumentPalette.amber
        case BatteryPolicy.saver: return InstrumentPalette.emerald
        default: return InstrumentPalette.cyan
        }
    }

    private var touchActive: Bool { s.touchOn ?? true }
    private var fnLockActive: Bool { s.fnLock ?? false }
    private var limit80Active: Bool { (s.chargeLimit ?? 100) == 80 }

    private var hecateSubtitle: String {
        if s.hecateStreaming { return "Streaming" }
        if s.hecateRunning { return "Ready" }
        return "Off"
    }

    var body: some View {
        Group {
            switch family {
            case .systemSmall:
                smallBody
            case .systemMedium:
                mediumBody
            default:
                largeBody
            }
        }
        .containerBackground(.fill.tertiary, for: .widget)
    }

    private var smallBody: some View {
        VStack(alignment: .leading, spacing: 5) {
            InstrumentSectionTitle(icon: "slider.horizontal.below.rectangle", title: "SURFACE CONTROLS", tint: InstrumentPalette.cyan)

            VStack(spacing: 4.5) {
                HStack(spacing: 4.5) {
                    InteractiveControlTile(
                        intent: CyclePowerModeIntent(),
                        symbol: powerSymbol,
                        title: "Power",
                        subtitle: SurfaceWidgetFormatting.powerModeShort(s.adapterMode),
                        isActive: true,
                        tint: powerTint,
                        compact: true
                    )
                    InteractiveControlTile(
                        intent: ToggleTouchscreenIntent(),
                        symbol: touchActive ? "hand.tap.fill" : "hand.raised.slash.fill",
                        title: "Touch",
                        subtitle: touchActive ? "On" : "Off",
                        isActive: touchActive,
                        tint: InstrumentPalette.cyan,
                        compact: true
                    )
                }
                HStack(spacing: 4.5) {
                    InteractiveControlTile(
                        intent: ToggleFnLockIntent(),
                        symbol: fnLockActive ? "lock.fill" : "keyboard",
                        title: "Fn-Lock",
                        subtitle: fnLockActive ? "On" : "Off",
                        isActive: fnLockActive,
                        tint: InstrumentPalette.indigo,
                        compact: true
                    )
                    InteractiveControlTile(
                        intent: ToggleChargeLimitIntent(),
                        symbol: limit80Active ? "battery.75percent" : "battery.100percent",
                        title: "Limit",
                        subtitle: limit80Active ? "80%" : "100%",
                        isActive: limit80Active,
                        tint: InstrumentPalette.emerald,
                        compact: true
                    )
                }
                HStack(spacing: 4.5) {
                    InteractiveControlTile(
                        intent: ToggleHecateExtendIntent(),
                        symbol: s.hecateStreaming ? "ipad.and.arrow.forward" : "ipad",
                        title: "iPad",
                        subtitle: s.hecateStreaming ? "Live" : "Off",
                        isActive: s.hecateStreaming,
                        tint: InstrumentPalette.mint,
                        compact: true
                    )
                    InteractiveControlTile(
                        intent: MarkProblemIntent(),
                        symbol: entry.isRecentlyMarked ? "checkmark.circle.fill" : "exclamationmark.bubble.fill",
                        title: "Mark",
                        subtitle: entry.isRecentlyMarked ? "Saved" : "Issue",
                        isActive: entry.isRecentlyMarked,
                        tint: entry.isRecentlyMarked ? InstrumentPalette.emerald : InstrumentPalette.coral,
                        compact: true
                    )
                }
            }
        }
    }

    private var mediumBody: some View {
        VStack(alignment: .leading, spacing: 6.5) {
            HStack {
                InstrumentSectionTitle(icon: "slider.horizontal.below.rectangle", title: "SURFACE QUICK CONTROLS", tint: InstrumentPalette.cyan)
                Spacer()
                if let pct = s.batteryChargePct {
                    InstrumentPill(
                        icon: s.onBattery == true ? "battery.75percent" : "powerplug.fill",
                        text: "\(Int(pct.rounded()))% · \(SurfaceWidgetFormatting.watts(s.boardWatts ?? s.pkgWatts))",
                        tint: InstrumentPalette.emerald
                    )
                }
            }

            Grid(horizontalSpacing: 6.5, verticalSpacing: 6.5) {
                GridRow {
                    InteractiveControlTile(
                        intent: CyclePowerModeIntent(),
                        symbol: powerSymbol,
                        title: "Power",
                        subtitle: SurfaceWidgetFormatting.powerModeTitle(s.adapterMode),
                        isActive: true,
                        tint: powerTint
                    )
                    InteractiveControlTile(
                        intent: ToggleTouchscreenIntent(),
                        symbol: touchActive ? "hand.tap.fill" : "hand.raised.slash.fill",
                        title: "Touch",
                        subtitle: touchActive ? "Active" : "Off",
                        isActive: touchActive,
                        tint: InstrumentPalette.cyan
                    )
                    InteractiveControlTile(
                        intent: ToggleFnLockIntent(),
                        symbol: fnLockActive ? "lock.fill" : "keyboard",
                        title: "Fn-Lock",
                        subtitle: fnLockActive ? "F1–F12" : "Media",
                        isActive: fnLockActive,
                        tint: InstrumentPalette.indigo
                    )
                }
                GridRow {
                    InteractiveControlTile(
                        intent: ToggleChargeLimitIntent(),
                        symbol: limit80Active ? "shield.lefthalf.filled" : "battery.100percent",
                        title: "Charge Cap",
                        subtitle: limit80Active ? "80% Limit" : "100% Full",
                        isActive: limit80Active,
                        tint: InstrumentPalette.emerald
                    )
                    InteractiveControlTile(
                        intent: ToggleHecateExtendIntent(),
                        symbol: s.hecateStreaming ? "ipad.and.arrow.forward" : "ipad",
                        title: "iPad Extend",
                        subtitle: hecateSubtitle,
                        isActive: s.hecateStreaming,
                        tint: InstrumentPalette.mint
                    )
                    InteractiveControlTile(
                        intent: MarkProblemIntent(),
                        symbol: entry.isRecentlyMarked ? "checkmark.circle.fill" : "exclamationmark.bubble.fill",
                        title: "Mark Issue",
                        subtitle: entry.isRecentlyMarked ? "Marked" : "Field Run",
                        isActive: entry.isRecentlyMarked,
                        tint: entry.isRecentlyMarked ? InstrumentPalette.emerald : InstrumentPalette.coral
                    )
                }
            }
        }
    }

    private var largeBody: some View {
        VStack(alignment: .leading, spacing: 9) {
            HStack {
                InstrumentSectionTitle(icon: "slider.horizontal.below.rectangle", title: "SURFACE QUICK CONTROLS", tint: InstrumentPalette.cyan)
                Spacer()
                InstrumentPill(
                    icon: s.onBattery == true ? "battery.75percent" : "powerplug.fill",
                    text: "\(SurfaceWidgetFormatting.percent(s.batteryChargePct)) · \(SurfaceWidgetFormatting.watts(s.boardWatts ?? s.pkgWatts))",
                    tint: InstrumentPalette.emerald,
                    accented: true
                )
            }

            SubtleInstrumentCard(padding: 7.5) {
                HStack(spacing: 12) {
                    statusChip(icon: "cpu", label: "CPU P/E", value: "\(SurfaceWidgetFormatting.percent(s.pCoreLoadPct)) / \(SurfaceWidgetFormatting.percent(s.eCoreLoadPct))")
                    Spacer(minLength: 0)
                    statusChip(icon: "sparkles.tv", label: "Xe2 GPU", value: SurfaceWidgetFormatting.percent(s.gpuUsagePct))
                    Spacer(minLength: 0)
                    statusChip(icon: "thermometer.medium", label: "Pkg Temp", value: SurfaceWidgetFormatting.tempC(s.pkgTempC))
                    Spacer(minLength: 0)
                    statusChip(icon: "display", label: "Panel", value: SurfaceWidgetFormatting.hz(s.liveFps ?? s.panelRefreshHz))
                }
            }

            Grid(horizontalSpacing: 8, verticalSpacing: 8) {
                GridRow {
                    InteractiveControlTile(
                        intent: CyclePowerModeIntent(),
                        symbol: powerSymbol,
                        title: "Power Mode",
                        subtitle: SurfaceWidgetFormatting.powerModeTitle(s.adapterMode),
                        isActive: true,
                        tint: powerTint
                    )
                    InteractiveControlTile(
                        intent: ToggleTouchscreenIntent(),
                        symbol: touchActive ? "hand.tap.fill" : "hand.raised.slash.fill",
                        title: "Touchscreen",
                        subtitle: touchActive ? "PixelSense On" : "Disabled",
                        isActive: touchActive,
                        tint: InstrumentPalette.cyan
                    )
                }
                GridRow {
                    InteractiveControlTile(
                        intent: ToggleFnLockIntent(),
                        symbol: fnLockActive ? "lock.fill" : "keyboard",
                        title: "Cover Fn-Lock",
                        subtitle: fnLockActive ? "F1–F12 Locked" : "Media Standard",
                        isActive: fnLockActive,
                        tint: InstrumentPalette.indigo
                    )
                    InteractiveControlTile(
                        intent: ToggleChargeLimitIntent(),
                        symbol: limit80Active ? "shield.lefthalf.filled" : "battery.100percent",
                        title: "80% Charge Limit",
                        subtitle: limit80Active ? "80% Cap Active" : "100% Full Charge",
                        isActive: limit80Active,
                        tint: InstrumentPalette.emerald
                    )
                }
                GridRow {
                    InteractiveControlTile(
                        intent: ToggleHecateExtendIntent(),
                        symbol: s.hecateStreaming ? "ipad.and.arrow.forward" : "ipad",
                        title: "Hecate iPad Extend",
                        subtitle: hecateSubtitle,
                        isActive: s.hecateStreaming,
                        tint: InstrumentPalette.mint
                    )
                    InteractiveControlTile(
                        intent: MarkProblemIntent(),
                        symbol: entry.isRecentlyMarked ? "checkmark.circle.fill" : "exclamationmark.bubble.fill",
                        title: "Mark Problem",
                        subtitle: entry.isRecentlyMarked ? "Captured Run" : "Freeze Telemetry",
                        isActive: entry.isRecentlyMarked,
                        tint: entry.isRecentlyMarked ? InstrumentPalette.emerald : InstrumentPalette.coral
                    )
                }
            }
            .frame(maxHeight: .infinity)

            SubtleInstrumentCard(padding: 7) {
                HStack(spacing: 8) {
                    Image(systemName: "wifi")
                        .font(.system(size: 10, weight: .semibold))
                        .foregroundStyle(InstrumentPalette.cyan)
                    Text(s.wifiSummary ?? "Wi-Fi 7")
                        .font(.system(size: 9.5, weight: .medium))
                        .lineLimit(1)
                    Spacer()
                    if let bt = s.bluetoothSummary {
                        Text(bt)
                            .font(.system(size: 9.5, weight: .medium))
                            .foregroundStyle(.secondary)
                            .lineLimit(1)
                    }
                }
            }
        }
    }

    private func statusChip(icon: String, label: String, value: String) -> some View {
        VStack(alignment: .leading, spacing: 1.5) {
            HStack(spacing: 3) {
                Image(systemName: icon)
                    .font(.system(size: 8.5, weight: .semibold))
                    .foregroundStyle(.secondary)
                Text(label)
                    .font(.system(size: 8, weight: .bold))
                    .foregroundStyle(.secondary)
            }
            Text(value)
                .font(.system(size: 11, weight: .bold, design: .rounded))
                .monospacedDigit()
        }
    }
}

public struct SurfaceQuickControlsWidget: Widget {
    public init() {}

    public var body: some WidgetConfiguration {
        StaticConfiguration(kind: SurfaceWidgetKind.quickControls, provider: SurfaceWidgetProvider()) { entry in
            SurfaceQuickControlsWidgetView(entry: entry)
        }
        .configurationDisplayName("Surface Quick Controls")
        .description("Interactive Desktop controls for Power Mode, Touchscreen, Fn-Lock, 80% Charge Limit, Hecate iPad Extend, and Mark Problem.")
        .supportedFamilies([.systemSmall, .systemMedium, .systemLarge])
    }
}
