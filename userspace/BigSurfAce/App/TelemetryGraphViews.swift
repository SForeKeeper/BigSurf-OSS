// SPDX-License-Identifier: BSD-3-Clause
// SwiftUI `Canvas` hardware telemetry instruments for BigSurf Ace's Quick Panel and
// Full-Screen Cockpit: stacked RAPL vs. whole-board power, #1041 dark-standby C-states,
// Lunar Lake P/E CPU clusters + 8-core bars, Xe2 GPU/Media + live VRR flip trace,
// thermal headroom gauge + Fan RPM, BE201 Wi-Fi 7 + Flex link, and iPad Hecate stream.
// Compiled without SwiftUIMacros so CLT `swiftc -warnings-as-errors` builds cleanly.
import SwiftUI

enum CockpitPalette {
    static let boardAmber = Color(red: 1.00, green: 0.72, blue: 0.22)
    static let pp0Cyan = Color(red: 0.16, green: 0.68, blue: 0.96)
    static let pp1Indigo = Color(red: 0.44, green: 0.42, blue: 0.96)
    static let socMint = Color(red: 0.20, green: 0.82, blue: 0.56)
    static let pCoreBlue = Color(red: 0.12, green: 0.56, blue: 1.00)
    static let eCoreGreen = Color(red: 0.22, green: 0.80, blue: 0.46)
    static let gpuViolet = Color(red: 0.56, green: 0.44, blue: 0.98)
    static let vrrCyan = Color(red: 0.24, green: 0.86, blue: 0.94)
    static let pkgCoral = Color(red: 0.98, green: 0.42, blue: 0.24)
    static let skinGold = Color(red: 0.98, green: 0.66, blue: 0.18)
    static let wifiSky = Color(red: 0.34, green: 0.78, blue: 0.98)
    static let standbyEmerald = Color(red: 0.19, green: 0.82, blue: 0.35)

    static func gridLine(_ scheme: ColorScheme) -> Color {
        scheme == .dark ? Color.white.opacity(0.08) : Color.black.opacity(0.06)
    }

    static func badgeFill(_ color: Color, _ scheme: ColorScheme) -> Color {
        color.opacity(scheme == .dark ? 0.20 : 0.14)
    }
}

/// Overshoot-safe monotone cubic Hermite spline generator for `Canvas` telemetry traces.
enum TelemetrySpline {
    static func points(values: [Double], in rect: CGRect, minValue: Double, maxValue: Double) -> [CGPoint] {
        guard !values.isEmpty else { return [] }
        let span = max(1e-6, maxValue - minValue)
        if values.count == 1 {
            let norm = min(1, max(0, (values[0] - minValue) / span))
            let y = rect.maxY - CGFloat(norm) * rect.height
            return [CGPoint(x: rect.minX, y: y), CGPoint(x: rect.maxX, y: y)]
        }
        let stepX = rect.width / CGFloat(values.count - 1)
        return values.enumerated().map { idx, v in
            let norm = min(1, max(0, (v - minValue) / span))
            return CGPoint(
                x: rect.minX + CGFloat(idx) * stepX,
                y: rect.maxY - CGFloat(norm) * rect.height
            )
        }
    }

    static func strokePath(points pts: [CGPoint]) -> Path {
        var path = Path()
        guard let first = pts.first else { return path }
        path.move(to: first)
        if pts.count == 2 {
            path.addLine(to: pts[1])
            return path
        }
        let n = pts.count
        var tangents = [CGFloat](repeating: 0, count: n)
        for i in 0..<n {
            if i == 0 {
                tangents[i] = pts[1].y - pts[0].y
            } else if i == n - 1 {
                tangents[i] = pts[n - 1].y - pts[n - 2].y
            } else {
                let d0 = pts[i].y - pts[i - 1].y
                let d1 = pts[i + 1].y - pts[i].y
                // Zero tangent at local extrema prevents cubic Bezier overshoot past 0% or 100%.
                tangents[i] = (d0 * d1 <= 0) ? 0 : (d0 + d1) * 0.5
            }
        }
        for i in 0..<(n - 1) {
            let p0 = pts[i]
            let p1 = pts[i + 1]
            let dx = (p1.x - p0.x) / 3.0
            let c1 = CGPoint(x: p0.x + dx, y: p0.y + tangents[i] / 3.0)
            let c2 = CGPoint(x: p1.x - dx, y: p1.y - tangents[i + 1] / 3.0)
            path.addCurve(to: p1, control1: c1, control2: c2)
        }
        return path
    }

    static func areaPath(points pts: [CGPoint], baselineY: CGFloat) -> Path {
        guard let first = pts.first, let last = pts.last else { return Path() }
        var path = strokePath(points: pts)
        path.addLine(to: CGPoint(x: last.x, y: baselineY))
        path.addLine(to: CGPoint(x: first.x, y: baselineY))
        path.closeSubpath()
        return path
    }

    static func bandPath(upper: [CGPoint], lower: [CGPoint]) -> Path {
        guard upper.count == lower.count, !upper.isEmpty else { return Path() }
        var path = strokePath(points: upper)
        let revLower = Array(lower.reversed())
        path.addLine(to: revLower[0])
        if revLower.count >= 2 {
            let back = strokePath(points: revLower)
            path.addPath(back)
        }
        path.closeSubpath()
        return path
    }
}

struct TelemetryPillBadge: View {
    let text: String
    var color: Color = .accentColor
    @Environment(\.colorScheme) private var scheme

    var body: some View {
        Text(text)
            .font(.system(size: 9.5, weight: .bold))
            .monospacedDigit()
            .foregroundStyle(color)
            .lineLimit(1)
            .padding(.horizontal, 6)
            .padding(.vertical, 2.5)
            .background(Capsule().fill(CockpitPalette.badgeFill(color, scheme)))
    }
}

struct TelemetryLegendDot: View {
    let label: String
    let value: String
    let color: Color

    var body: some View {
        HStack(spacing: 4) {
            Circle().fill(color).frame(width: 6, height: 6)
            Text(label)
                .font(.system(size: 9.5, weight: .medium))
                .foregroundStyle(.secondary)
            Text(value)
                .font(.system(size: 10, weight: .semibold))
                .monospacedDigit()
        }
        .lineLimit(1)
    }
}

/// Interactive hover/tap scrub overlay shared across SwiftUI `Canvas` telemetry plots.
private struct GraphScrubModifier: ViewModifier {
    @Binding var ratio: CGFloat?
    let width: CGFloat

    func body(content: Content) -> some View {
        content
            .onContinuousHover { phase in
                switch phase {
                case .active(let pt):
                    guard width > 1 else { return }
                    ratio = min(1, max(0, pt.x / width))
                case .ended:
                    ratio = nil
                }
            }
            .onTapGesture { pt in
                guard width > 1 else { return }
                let r = min(1, max(0, pt.x / width))
                if let current = ratio, abs(current - r) < 0.06 {
                    ratio = nil
                } else {
                    ratio = r
                }
            }
    }
}

private func scrubbedValue(_ series: [Double], ratio: CGFloat?) -> Double? {
    guard !series.isEmpty else { return nil }
    guard let ratio else { return series.last }
    let idx = min(series.count - 1, max(0, Int((CGFloat(series.count - 1) * ratio).rounded())))
    return series[idx]
}

// MARK: 1. Board vs. SoC Power Split (`stats.power-split`)

struct StackedPowerGraphView: View {
    let data: PowerSplitTelemetryData
    let size: TileSize
    @State private var scrubRatio: CGFloat?
    @Environment(\.colorScheme) private var scheme

    private func fmtW(_ v: Double?) -> String {
        guard let v else { return "—" }
        return String(format: "%.1fW", v)
    }

    var body: some View {
        let boardNow = scrubbedValue(data.boardSeries, ratio: scrubRatio) ?? data.boardWatts
        let pp0Now = scrubbedValue(data.pp0Series, ratio: scrubRatio) ?? data.pp0Watts
        let pp1Now = scrubbedValue(data.pp1Series, ratio: scrubRatio) ?? data.pp1Watts
        let socNow = scrubbedValue(data.socSeries, ratio: scrubRatio) ?? data.socRestWatts

        VStack(alignment: .leading, spacing: size == .wide ? 5 : 7) {
            HStack(spacing: 6) {
                Image(systemName: "bolt.ring.closed")
                    .font(.system(size: 11, weight: .bold))
                    .foregroundStyle(CockpitPalette.boardAmber)
                Text("BOARD vs. SOC POWER")
                    .font(.system(size: 9.5, weight: .bold))
                    .tracking(0.4)
                    .foregroundStyle(.secondary)
                Spacer(minLength: 4)
                if let src = data.powerSourceLabel {
                    TelemetryPillBadge(text: src, color: CockpitPalette.boardAmber)
                }
                if let pct = data.batteryChargePct {
                    let eta = data.batteryTime.flatMap { t -> String? in
                        let short = t.components(separatedBy: " until").first ?? t
                        return short.isEmpty ? nil : short
                    }
                    TelemetryPillBadge(
                        text: String(format: "%.0f%%", pct) + (eta.map { " · " + $0 } ?? ""),
                        color: data.onBattery == true ? CockpitPalette.boardAmber : CockpitPalette.standbyEmerald
                    )
                }
                Text(fmtW(boardNow))
                    .font(.system(size: size == .wide ? 14 : 16, weight: .bold))
                    .monospacedDigit()
            }

            if size == .wide {
                GeometryReader { geo in
                    let total = max(0.5, boardNow ?? ((pp0Now ?? 0) + (pp1Now ?? 0) + (socNow ?? 0)))
                    let w0 = CGFloat(min(1, max(0, (pp0Now ?? 0) / total))) * geo.size.width
                    let w1 = CGFloat(min(1, max(0, (pp1Now ?? 0) / total))) * geo.size.width
                    let w2 = CGFloat(min(1, max(0, (socNow ?? 0) / total))) * geo.size.width
                    ZStack(alignment: .leading) {
                        Capsule().fill(QuickStyle.well(scheme))
                        HStack(spacing: 1) {
                            Rectangle().fill(CockpitPalette.pp0Cyan).frame(width: max(0, w0))
                            Rectangle().fill(CockpitPalette.pp1Indigo).frame(width: max(0, w1))
                            Rectangle().fill(CockpitPalette.socMint).frame(width: max(0, w2))
                        }
                        .clipShape(Capsule())
                    }
                }
                .frame(height: 10)
            } else {
                GeometryReader { geo in
                    // Qualified as `SwiftUI.Canvas` because `DisplayTestModel.swift` defines a module-scoped `Canvas` struct.
                    SwiftUI.Canvas { ctx, canvasSize in
                        let rect = CGRect(origin: .zero, size: canvasSize).insetBy(dx: 1, dy: 3)
                        guard rect.width > 4, rect.height > 4 else { return }

                        for frac in [0.25, 0.5, 0.75] {
                            let y = rect.minY + rect.height * frac
                            var grid = Path()
                            grid.move(to: CGPoint(x: rect.minX, y: y))
                            grid.addLine(to: CGPoint(x: rect.maxX, y: y))
                            ctx.stroke(grid, with: .color(CockpitPalette.gridLine(scheme)), lineWidth: 0.5)
                        }

                        let n = max(data.boardSeries.count, max(data.pp0Series.count, data.pkgSeries.count))
                        guard n > 0 else { return }

                        func tail(_ arr: [Double], count: Int) -> [Double] {
                            if arr.isEmpty { return [Double](repeating: 0, count: count) }
                            if arr.count >= count { return Array(arr.suffix(count)) }
                            return [Double](repeating: arr[0], count: count - arr.count) + arr
                        }

                        let soc = tail(data.socSeries, count: n)
                        let pp1 = tail(data.pp1Series, count: n)
                        let pp0 = tail(data.pp0Series, count: n)
                        let topSoc = soc
                        let topPp1 = zip(topSoc, pp1).map(+)
                        let topPp0 = zip(topPp1, pp0).map(+)
                        let board = data.boardSeries.isEmpty ? tail(data.pkgSeries, count: n) : tail(data.boardSeries, count: n)

                        let peak = max(6.0, max(board.max() ?? 0, topPp0.max() ?? 0) * 1.15)
                        let zeroPts = TelemetrySpline.points(values: [Double](repeating: 0, count: n), in: rect, minValue: 0, maxValue: peak)
                        let socPts = TelemetrySpline.points(values: topSoc, in: rect, minValue: 0, maxValue: peak)
                        let pp1Pts = TelemetrySpline.points(values: topPp1, in: rect, minValue: 0, maxValue: peak)
                        let pp0Pts = TelemetrySpline.points(values: topPp0, in: rect, minValue: 0, maxValue: peak)
                        let boardPts = TelemetrySpline.points(values: board, in: rect, minValue: 0, maxValue: peak)

                        ctx.fill(
                            TelemetrySpline.bandPath(upper: socPts, lower: zeroPts),
                            with: .linearGradient(
                                Gradient(colors: [CockpitPalette.socMint.opacity(0.38), CockpitPalette.socMint.opacity(0.10)]),
                                startPoint: CGPoint(x: 0, y: rect.minY),
                                endPoint: CGPoint(x: 0, y: rect.maxY)
                            )
                        )
                        ctx.fill(
                            TelemetrySpline.bandPath(upper: pp1Pts, lower: socPts),
                            with: .linearGradient(
                                Gradient(colors: [CockpitPalette.pp1Indigo.opacity(0.42), CockpitPalette.pp1Indigo.opacity(0.14)]),
                                startPoint: CGPoint(x: 0, y: rect.minY),
                                endPoint: CGPoint(x: 0, y: rect.maxY)
                            )
                        )
                        ctx.fill(
                            TelemetrySpline.bandPath(upper: pp0Pts, lower: pp1Pts),
                            with: .linearGradient(
                                Gradient(colors: [CockpitPalette.pp0Cyan.opacity(0.45), CockpitPalette.pp0Cyan.opacity(0.14)]),
                                startPoint: CGPoint(x: 0, y: rect.minY),
                                endPoint: CGPoint(x: 0, y: rect.maxY)
                            )
                        )

                        ctx.stroke(TelemetrySpline.strokePath(points: pp0Pts),
                                   with: .color(CockpitPalette.pp0Cyan.opacity(0.85)), lineWidth: 1.2)
                        ctx.stroke(TelemetrySpline.strokePath(points: boardPts),
                                   with: .color(CockpitPalette.boardAmber), lineWidth: 1.8)

                        if let r = scrubRatio {
                            let x = rect.minX + r * rect.width
                            var cursor = Path()
                            cursor.move(to: CGPoint(x: x, y: rect.minY))
                            cursor.addLine(to: CGPoint(x: x, y: rect.maxY))
                            ctx.stroke(cursor, with: .color(.primary.opacity(0.35)), lineWidth: 1)
                        } else if let tip = boardPts.last {
                            ctx.fill(Path(ellipseIn: CGRect(x: tip.x - 3, y: tip.y - 3, width: 6, height: 6)),
                                     with: .color(CockpitPalette.boardAmber))
                        }
                    }
                    .modifier(GraphScrubModifier(ratio: $scrubRatio, width: geo.size.width))
                }
                .frame(maxHeight: .infinity)
            }

            HStack(spacing: 10) {
                TelemetryLegendDot(label: "CPU", value: fmtW(pp0Now), color: CockpitPalette.pp0Cyan)
                TelemetryLegendDot(label: "GPU", value: fmtW(pp1Now), color: CockpitPalette.pp1Indigo)
                TelemetryLegendDot(label: "SoC", value: fmtW(socNow), color: CockpitPalette.socMint)
                if size == .large {
                    TelemetryLegendDot(label: "Pkg", value: fmtW(data.pkgWatts), color: CockpitPalette.boardAmber)
                }
                Spacer(minLength: 0)
            }
        }
        .padding(.horizontal, 12)
        .padding(.vertical, 10)
        .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .topLeading)
        .quickTileGlass(id: "tile.\(TelemetryTileFamily.powerSplit.rawValue)", radius: 22)
    }
}

// MARK: 2. Dark-Standby & C-States (`stats.standby`, #1041)

struct StandbySummaryTileView: View {
    let data: StandbyTelemetryData
    let size: TileSize
    @Environment(\.colorScheme) private var scheme

    var body: some View {
        let pc10 = min(100, max(0, data.pc10Pct ?? 0))
        let pc6 = min(100 - pc10, max(0, data.pc6Pct ?? 0))
        let pc2 = min(100 - pc10 - pc6, max(0, data.pc2Pct ?? 0))
        let failCount = data.failures ?? 0

        VStack(alignment: .leading, spacing: size == .wide ? 5 : 8) {
            HStack(spacing: 6) {
                Image(systemName: "moon.zzz.fill")
                    .font(.system(size: 11, weight: .bold))
                    .foregroundStyle(CockpitPalette.standbyEmerald)
                Text("DARK STANDBY")
                    .font(.system(size: 9.5, weight: .bold))
                    .tracking(0.4)
                    .foregroundStyle(.secondary)
                Spacer(minLength: 4)
                if let cycles = data.intervals {
                    TelemetryPillBadge(
                        text: "\(cycles) cyc · \(failCount) fail",
                        color: failCount == 0 ? CockpitPalette.standbyEmerald : CockpitPalette.boardAmber
                    )
                }
            }

            Text(data.headline)
                .font(.system(size: size == .wide ? 13.5 : 16, weight: .bold))
                .monospacedDigit()
                .lineLimit(1)
                .minimumScaleFactor(0.8)

            GeometryReader { geo in
                let w = geo.size.width
                ZStack(alignment: .leading) {
                    Capsule().fill(QuickStyle.well(scheme))
                    HStack(spacing: 1) {
                        Rectangle().fill(CockpitPalette.standbyEmerald)
                            .frame(width: max(0, w * CGFloat(pc10 / 100.0)))
                        Rectangle().fill(CockpitPalette.pp0Cyan)
                            .frame(width: max(0, w * CGFloat(pc6 / 100.0)))
                        Rectangle().fill(CockpitPalette.boardAmber)
                            .frame(width: max(0, w * CGFloat(pc2 / 100.0)))
                    }
                    .clipShape(Capsule())
                }
            }
            .frame(height: size == .wide ? 8 : 12)

            if size == .medium {
                Spacer(minLength: 0)
                HStack(spacing: 10) {
                    TelemetryLegendDot(label: "PC10", value: data.pc10Pct.map { String(format: "%.0f%%", $0) } ?? "—",
                                       color: CockpitPalette.standbyEmerald)
                    TelemetryLegendDot(label: "PC6", value: data.pc6Pct.map { String(format: "%.0f%%", $0) } ?? "—",
                                       color: CockpitPalette.pp0Cyan)
                    TelemetryLegendDot(label: "PC2", value: data.pc2Pct.map { String(format: "%.0f%%", $0) } ?? "—",
                                       color: CockpitPalette.boardAmber)
                }
            }
        }
        .padding(.horizontal, 12)
        .padding(.vertical, 9)
        .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .topLeading)
        .quickTileGlass(
            id: "tile.\(TelemetryTileFamily.standby.rawValue)",
            radius: 22,
            tint: failCount > 0 ? CockpitPalette.boardAmber.opacity(0.24) : nil
        )
    }
}

// MARK: 3. Lion Cove P-Cores vs. Skymont E-Cores (`stats.cpu-clusters`)

struct DualClusterSparklineView: View {
    let data: CpuClusterTelemetryData
    let size: TileSize
    @State private var scrubRatio: CGFloat?
    @Environment(\.colorScheme) private var scheme

    private func fmtPct(_ v: Double?) -> String {
        v.map { String(format: "%.0f%%", $0) } ?? "—"
    }

    private func fmtClock(_ mhz: Double?) -> String {
        guard let mhz else { return "" }
        return String(format: "%.2fGHz", mhz / 1000.0)
    }

    var body: some View {
        let pNow = scrubbedValue(data.pLoadSeries, ratio: scrubRatio) ?? data.pLoadPct
        let eNow = scrubbedValue(data.eLoadSeries, ratio: scrubRatio) ?? data.eLoadPct

        VStack(alignment: .leading, spacing: size == .wide ? 5 : 6) {
            HStack(spacing: 6) {
                Image(systemName: "cpu.fill")
                    .font(.system(size: 11, weight: .bold))
                    .foregroundStyle(CockpitPalette.pCoreBlue)
                Text("P-CORES vs. E-CORES")
                    .font(.system(size: 9.5, weight: .bold))
                    .tracking(0.4)
                    .foregroundStyle(.secondary)
                Spacer(minLength: 4)
                TelemetryPillBadge(text: data.schedBadge, color: CockpitPalette.pCoreBlue)
            }

            HStack(spacing: 12) {
                HStack(spacing: 4) {
                    Circle().fill(CockpitPalette.pCoreBlue).frame(width: 6, height: 6)
                    Text("P \(fmtPct(pNow))")
                        .font(.system(size: 12, weight: .bold)).monospacedDigit()
                    if let pm = data.pMHz {
                        Text(fmtClock(pm))
                            .font(.system(size: 10, weight: .medium)).monospacedDigit()
                            .foregroundStyle(.secondary)
                    }
                }
                HStack(spacing: 4) {
                    Circle().fill(CockpitPalette.eCoreGreen).frame(width: 6, height: 6)
                    Text("E \(fmtPct(eNow))")
                        .font(.system(size: 12, weight: .bold)).monospacedDigit()
                    if let em = data.eMHz {
                        Text(fmtClock(em))
                            .font(.system(size: 10, weight: .medium)).monospacedDigit()
                            .foregroundStyle(.secondary)
                    }
                }
                Spacer(minLength: 0)
            }

            if size != .wide {
                GeometryReader { geo in
                    // Qualified as `SwiftUI.Canvas` because `DisplayTestModel.swift` defines a module-scoped `Canvas` struct.
                    SwiftUI.Canvas { ctx, canvasSize in
                        let rect = CGRect(origin: .zero, size: canvasSize).insetBy(dx: 1, dy: 2)
                        guard rect.width > 4, rect.height > 4 else { return }

                        for frac in [0.5] {
                            let y = rect.minY + rect.height * frac
                            var grid = Path()
                            grid.move(to: CGPoint(x: rect.minX, y: y))
                            grid.addLine(to: CGPoint(x: rect.maxX, y: y))
                            ctx.stroke(grid, with: .color(CockpitPalette.gridLine(scheme)), lineWidth: 0.5)
                        }

                        let ePts = TelemetrySpline.points(values: data.eLoadSeries, in: rect, minValue: 0, maxValue: 100)
                        let pPts = TelemetrySpline.points(values: data.pLoadSeries, in: rect, minValue: 0, maxValue: 100)

                        if !ePts.isEmpty {
                            ctx.fill(
                                TelemetrySpline.areaPath(points: ePts, baselineY: rect.maxY),
                                with: .linearGradient(
                                    Gradient(colors: [CockpitPalette.eCoreGreen.opacity(0.28), CockpitPalette.eCoreGreen.opacity(0.03)]),
                                    startPoint: CGPoint(x: 0, y: rect.minY),
                                    endPoint: CGPoint(x: 0, y: rect.maxY)
                                )
                            )
                            ctx.stroke(TelemetrySpline.strokePath(points: ePts),
                                       with: .color(CockpitPalette.eCoreGreen), lineWidth: 1.4)
                        }
                        if !pPts.isEmpty {
                            ctx.fill(
                                TelemetrySpline.areaPath(points: pPts, baselineY: rect.maxY),
                                with: .linearGradient(
                                    Gradient(colors: [CockpitPalette.pCoreBlue.opacity(0.32), CockpitPalette.pCoreBlue.opacity(0.04)]),
                                    startPoint: CGPoint(x: 0, y: rect.minY),
                                    endPoint: CGPoint(x: 0, y: rect.maxY)
                                )
                            )
                            ctx.stroke(TelemetrySpline.strokePath(points: pPts),
                                       with: .color(CockpitPalette.pCoreBlue), lineWidth: 1.7)
                        }

                        if let r = scrubRatio {
                            let x = rect.minX + r * rect.width
                            var cursor = Path()
                            cursor.move(to: CGPoint(x: x, y: rect.minY))
                            cursor.addLine(to: CGPoint(x: x, y: rect.maxY))
                            ctx.stroke(cursor, with: .color(.primary.opacity(0.35)), lineWidth: 1)
                        }
                    }
                    .modifier(GraphScrubModifier(ratio: $scrubRatio, width: geo.size.width))
                }
                .frame(maxHeight: .infinity)
            }

            // 8-core mini bar strip (P0..P3 Lion Cove, E4..E7 Skymont)
            HStack(spacing: size == .large ? 6 : 3) {
                ForEach(data.cores) { core in
                    let load = min(100, max(0, core.loadPct ?? (core.isPerformanceCore ? (data.pLoadPct ?? 0) : (data.eLoadPct ?? 0))))
                    let barColor = core.isPerformanceCore ? CockpitPalette.pCoreBlue : CockpitPalette.eCoreGreen
                    VStack(spacing: 2) {
                        GeometryReader { barGeo in
                            ZStack(alignment: .bottom) {
                                RoundedRectangle(cornerRadius: 2.5, style: .continuous)
                                    .fill(QuickStyle.well(scheme))
                                RoundedRectangle(cornerRadius: 2.5, style: .continuous)
                                    .fill(barColor)
                                    .frame(height: max(2, barGeo.size.height * CGFloat(load / 100.0)))
                            }
                        }
                        .frame(height: size == .wide ? 12 : 18)
                        HStack(spacing: 2) {
                            Text(core.shortLabel)
                                .font(.system(size: 8.5, weight: .semibold))
                                .foregroundStyle(.secondary)
                            if size == .large, let t = core.tempC {
                                Text(String(format: "%.0f°", t))
                                    .font(.system(size: 8.5, weight: .medium))
                                    .monospacedDigit()
                                    .foregroundStyle(.secondary)
                            }
                        }
                    }
                    .frame(maxWidth: .infinity)
                }
            }
        }
        .padding(.horizontal, 12)
        .padding(.vertical, 9)
        .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .topLeading)
        .quickTileGlass(id: "tile.\(TelemetryTileFamily.cpuClusters.rawValue)", radius: 22)
    }
}

// MARK: 4. Xe2 GPU Engines & Live VRR Refresh (`stats.gpu-vrr`)

struct GpuVrrGraphView: View {
    let data: GpuVrrTelemetryData
    let size: TileSize
    @State private var scrubRatio: CGFloat?
    @Environment(\.colorScheme) private var scheme

    var body: some View {
        let gpuNow = scrubbedValue(data.gpuSeries, ratio: scrubRatio) ?? data.gpuUsagePct
        let fpsNow = scrubbedValue(data.fpsSeries, ratio: scrubRatio) ?? data.liveFps ?? data.panelRefreshHz

        VStack(alignment: .leading, spacing: size == .wide ? 5 : 6) {
            HStack(spacing: 6) {
                Image(systemName: "sparkles.tv.fill")
                    .font(.system(size: 11, weight: .bold))
                    .foregroundStyle(CockpitPalette.vrrCyan)
                Text("XE2 GPU & LIVE VRR")
                    .font(.system(size: 9.5, weight: .bold))
                    .tracking(0.4)
                    .foregroundStyle(.secondary)
                Spacer(minLength: 4)
                TelemetryPillBadge(
                    text: data.isVrrOn ? "VRR 24–120Hz" : (data.panelRefreshHz.map { String(format: "%.0fHz Fixed", $0) } ?? "Panel"),
                    color: data.isVrrOn ? CockpitPalette.vrrCyan : CockpitPalette.gpuViolet
                )
            }

            HStack(spacing: 12) {
                HStack(spacing: 4) {
                    Circle().fill(CockpitPalette.gpuViolet).frame(width: 6, height: 6)
                    Text(gpuNow.map { String(format: "Xe2 %.0f%%", $0) } ?? "Xe2 —")
                        .font(.system(size: 12.5, weight: .bold)).monospacedDigit()
                }
                HStack(spacing: 4) {
                    Circle().fill(CockpitPalette.vrrCyan).frame(width: 6, height: 6)
                    Text(fpsNow.map { String(format: "%.0f fps", $0) } ?? "— fps")
                        .font(.system(size: 12.5, weight: .bold)).monospacedDigit()
                }
                Spacer(minLength: 0)
                if size == .large {
                    if let r = data.renderPct {
                        Text(String(format: "3D %.0f%%", r))
                            .font(.system(size: 10, weight: .medium)).monospacedDigit().foregroundStyle(.secondary)
                    }
                    if let v = data.videoPct {
                        Text(String(format: "Media %.0f%%", v))
                            .font(.system(size: 10, weight: .medium)).monospacedDigit().foregroundStyle(.secondary)
                    }
                }
            }

            if size != .wide {
                GeometryReader { geo in
                    // Qualified as `SwiftUI.Canvas` because `DisplayTestModel.swift` defines a module-scoped `Canvas` struct.
                    SwiftUI.Canvas { ctx, canvasSize in
                        let rect = CGRect(origin: .zero, size: canvasSize).insetBy(dx: 1, dy: 2)
                        guard rect.width > 4, rect.height > 4 else { return }

                        // 60 Hz & 120 Hz reference hairlines
                        for hz in [60.0, 120.0] {
                            let y = rect.maxY - CGFloat(hz / 125.0) * rect.height
                            var line = Path()
                            line.move(to: CGPoint(x: rect.minX, y: y))
                            line.addLine(to: CGPoint(x: rect.maxX, y: y))
                            ctx.stroke(line, with: .color(CockpitPalette.gridLine(scheme)), lineWidth: 0.5)
                        }

                        let gpuPts = TelemetrySpline.points(values: data.gpuSeries, in: rect, minValue: 0, maxValue: 100)
                        let fpsPts = TelemetrySpline.points(values: data.fpsSeries, in: rect, minValue: 0, maxValue: 125)

                        if !gpuPts.isEmpty {
                            ctx.fill(
                                TelemetrySpline.areaPath(points: gpuPts, baselineY: rect.maxY),
                                with: .linearGradient(
                                    Gradient(colors: [CockpitPalette.gpuViolet.opacity(0.34), CockpitPalette.gpuViolet.opacity(0.04)]),
                                    startPoint: CGPoint(x: 0, y: rect.minY),
                                    endPoint: CGPoint(x: 0, y: rect.maxY)
                                )
                            )
                            ctx.stroke(TelemetrySpline.strokePath(points: gpuPts),
                                       with: .color(CockpitPalette.gpuViolet), lineWidth: 1.4)
                        }

                        if !fpsPts.isEmpty {
                            ctx.stroke(TelemetrySpline.strokePath(points: fpsPts),
                                       with: .color(CockpitPalette.vrrCyan), lineWidth: 1.8)
                            if scrubRatio == nil, let tip = fpsPts.last {
                                ctx.fill(Path(ellipseIn: CGRect(x: tip.x - 3, y: tip.y - 3, width: 6, height: 6)),
                                         with: .color(CockpitPalette.vrrCyan))
                            }
                        }

                        if let r = scrubRatio {
                            let x = rect.minX + r * rect.width
                            var cursor = Path()
                            cursor.move(to: CGPoint(x: x, y: rect.minY))
                            cursor.addLine(to: CGPoint(x: x, y: rect.maxY))
                            ctx.stroke(cursor, with: .color(.primary.opacity(0.35)), lineWidth: 1)
                        }
                    }
                    .modifier(GraphScrubModifier(ratio: $scrubRatio, width: geo.size.width))
                }
                .frame(maxHeight: .infinity)
            }

            // GT0 3D & GT1 Media clocks + RC6/MC6 sleep residency bars
            HStack(spacing: 10) {
                let gt0Text = [
                    data.gt0MHz.map { String(format: "GT0 %.0fMHz", $0) },
                    data.gt0Rc6Pct.map { String(format: "RC6 %.0f%%", $0) },
                ].compactMap { $0 }.joined(separator: " · ")
                let gt1Text = [
                    data.gt1MHz.map { String(format: "GT1 %.0fMHz", $0) },
                    data.gt1Rc6Pct.map { String(format: "MC6 %.0f%%", $0) },
                ].compactMap { $0 }.joined(separator: " · ")

                Text(gt0Text.isEmpty ? "GT0 idle" : gt0Text)
                    .font(.system(size: 9.5, weight: .medium)).monospacedDigit().foregroundStyle(.secondary)
                    .lineLimit(1)
                Spacer(minLength: 4)
                Text(gt1Text.isEmpty ? "GT1 idle" : gt1Text)
                    .font(.system(size: 9.5, weight: .medium)).monospacedDigit().foregroundStyle(.secondary)
                    .lineLimit(1)
            }
        }
        .padding(.horizontal, 12)
        .padding(.vertical, 9)
        .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .topLeading)
        .quickTileGlass(id: "tile.\(TelemetryTileFamily.gpuVrr.rawValue)", radius: 22)
    }
}

// MARK: 5. Thermals & Acoustic Headroom (`stats.thermals-fan`)

struct ThermalHeadroomGraphView: View {
    let data: ThermalFanTelemetryData
    let size: TileSize
    @State private var scrubRatio: CGFloat?
    @Environment(\.colorScheme) private var scheme

    private func fmtC(_ v: Double?) -> String {
        v.map { String(format: "%.0f°C", $0) } ?? "—"
    }

    var body: some View {
        let pkgNow = scrubbedValue(data.pkgTempSeries, ratio: scrubRatio) ?? data.pkgTempC
        let skinNow = scrubbedValue(data.skinTempSeries, ratio: scrubRatio) ?? data.skinMaxTempC
        let wifiNow = scrubbedValue(data.wifiTempSeries, ratio: scrubRatio) ?? data.wifiTempC
        let headroom = data.resolvedHeadroomC
        let fanLabel: String = {
            guard let rpm = data.fanRPM else { return "Fan —" }
            return rpm < 50 ? "0 rpm · Silent" : String(format: "%.0f rpm", rpm)
        }()

        if size == .small {
            VStack(alignment: .leading, spacing: 4) {
                HStack {
                    Image(systemName: "thermometer.medium")
                        .font(.system(size: 13, weight: .semibold))
                        .foregroundStyle(CockpitPalette.pkgCoral)
                    Spacer()
                    Text(fmtC(pkgNow))
                        .font(.system(size: 14, weight: .bold)).monospacedDigit()
                }
                Spacer(minLength: 0)
                Text(headroom.map { String(format: "+%.0f°C headroom", $0) } ?? "Thermals")
                    .font(.system(size: 10.5, weight: .semibold)).monospacedDigit()
                Text(fanLabel)
                    .font(.system(size: 10)).monospacedDigit().foregroundStyle(.secondary)
                    .lineLimit(1)
            }
            .padding(11)
            .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .topLeading)
            .quickTileGlass(
                id: "tile.\(TelemetryTileFamily.thermalsFan.rawValue)",
                radius: 22,
                tint: data.isHighTemperatureWarning ? CockpitPalette.pkgCoral.opacity(0.28) : nil
            )
        } else {
            VStack(alignment: .leading, spacing: size == .wide ? 5 : 6) {
                HStack(spacing: 6) {
                    Image(systemName: "thermometer.high")
                        .font(.system(size: 11, weight: .bold))
                        .foregroundStyle(CockpitPalette.pkgCoral)
                    Text("THERMALS & ACOUSTICS")
                        .font(.system(size: 9.5, weight: .bold))
                        .tracking(0.4)
                        .foregroundStyle(.secondary)
                    Spacer(minLength: 4)
                    TelemetryPillBadge(
                        text: fanLabel,
                        color: (data.fanRPM ?? 0) < 50 ? CockpitPalette.standbyEmerald : CockpitPalette.skinGold
                    )
                }

                if size == .medium {
                    GeometryReader { geo in
                        // Qualified as `SwiftUI.Canvas` because `DisplayTestModel.swift` defines a module-scoped `Canvas` struct.
                    SwiftUI.Canvas { ctx, canvasSize in
                            let rect = CGRect(origin: .zero, size: canvasSize).insetBy(dx: 1, dy: 2)
                            guard rect.width > 4, rect.height > 4 else { return }

                            for temp in [50.0, 75.0, 95.0] {
                                let y = rect.maxY - CGFloat((temp - 25.0) / 75.0) * rect.height
                                var line = Path()
                                line.move(to: CGPoint(x: rect.minX, y: y))
                                line.addLine(to: CGPoint(x: rect.maxX, y: y))
                                ctx.stroke(
                                    line,
                                    with: .color(temp == 95.0 ? CockpitPalette.pkgCoral.opacity(0.35) : CockpitPalette.gridLine(scheme)),
                                    lineWidth: 0.6
                                )
                            }

                            let wifiPts = TelemetrySpline.points(values: data.wifiTempSeries, in: rect, minValue: 25, maxValue: 100)
                            let skinPts = TelemetrySpline.points(values: data.skinTempSeries, in: rect, minValue: 25, maxValue: 100)
                            let pkgPts = TelemetrySpline.points(values: data.pkgTempSeries, in: rect, minValue: 25, maxValue: 100)

                            if !wifiPts.isEmpty {
                                ctx.stroke(TelemetrySpline.strokePath(points: wifiPts),
                                           with: .color(CockpitPalette.wifiSky), lineWidth: 1.2)
                            }
                            if !skinPts.isEmpty {
                                ctx.stroke(TelemetrySpline.strokePath(points: skinPts),
                                           with: .color(CockpitPalette.skinGold), lineWidth: 1.4)
                            }
                            if !pkgPts.isEmpty {
                                ctx.fill(
                                    TelemetrySpline.areaPath(points: pkgPts, baselineY: rect.maxY),
                                    with: .linearGradient(
                                        Gradient(colors: [CockpitPalette.pkgCoral.opacity(0.28), CockpitPalette.pkgCoral.opacity(0.03)]),
                                        startPoint: CGPoint(x: 0, y: rect.minY),
                                        endPoint: CGPoint(x: 0, y: rect.maxY)
                                    )
                                )
                                ctx.stroke(TelemetrySpline.strokePath(points: pkgPts),
                                           with: .color(CockpitPalette.pkgCoral), lineWidth: 1.7)
                            }

                            if let r = scrubRatio {
                                let x = rect.minX + r * rect.width
                                var cursor = Path()
                                cursor.move(to: CGPoint(x: x, y: rect.minY))
                                cursor.addLine(to: CGPoint(x: x, y: rect.maxY))
                                ctx.stroke(cursor, with: .color(.primary.opacity(0.35)), lineWidth: 1)
                            }
                        }
                        .modifier(GraphScrubModifier(ratio: $scrubRatio, width: geo.size.width))
                    }
                    .frame(maxHeight: .infinity)
                }

                // 95 °C TjMax thermal headroom gauge bar
                GeometryReader { geo in
                    let usedRatio = min(1, max(0, ((pkgNow ?? 40) - 25.0) / 70.0))
                    ZStack(alignment: .leading) {
                        Capsule().fill(QuickStyle.well(scheme))
                        Capsule()
                            .fill(LinearGradient(
                                colors: [CockpitPalette.standbyEmerald, CockpitPalette.skinGold, CockpitPalette.pkgCoral],
                                startPoint: .leading,
                                endPoint: .trailing
                            ))
                            .frame(width: max(8, geo.size.width * CGFloat(usedRatio)))
                    }
                }
                .frame(height: 7)

                HStack(spacing: 9) {
                    TelemetryLegendDot(label: "Pkg", value: fmtC(pkgNow), color: CockpitPalette.pkgCoral)
                    TelemetryLegendDot(label: "Skin", value: fmtC(skinNow), color: CockpitPalette.skinGold)
                    TelemetryLegendDot(label: "Wi-Fi", value: fmtC(wifiNow), color: CockpitPalette.wifiSky)
                    Spacer(minLength: 0)
                    if let headroom {
                        Text(String(format: "%.0f° margin", headroom))
                            .font(.system(size: 9.5, weight: .semibold)).monospacedDigit()
                            .foregroundStyle(.secondary)
                    }
                }
            }
            .padding(.horizontal, 12)
            .padding(.vertical, 9)
            .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .topLeading)
            .quickTileGlass(
                id: "tile.\(TelemetryTileFamily.thermalsFan.rawValue)",
                radius: 22,
                tint: data.isHighTemperatureWarning ? CockpitPalette.pkgCoral.opacity(0.28) : nil
            )
        }
    }
}

// MARK: 6. Wi-Fi 7 (`BE201`) & Flex Link (`stats.network-links`)

struct NetworkLinkTileView: View {
    let data: NetworkLinksTelemetryData
    let size: TileSize
    @State private var scrubRatio: CGFloat?
    @Environment(\.colorScheme) private var scheme

    private func fmtMbps(_ v: Double?) -> String {
        guard let v else { return "—" }
        return v >= 1000 ? String(format: "%.2f Gbps", v / 1000.0) : String(format: "%.0f Mbps", v)
    }

    var body: some View {
        let txNow = scrubbedValue(data.txMbpsSeries, ratio: scrubRatio) ?? data.txMbps
        let badge = data.flexLinkBadge

        VStack(alignment: .leading, spacing: size == .wide ? 5 : 7) {
            HStack(spacing: 6) {
                Image(systemName: "wifi.router.fill")
                    .font(.system(size: 11, weight: .bold))
                    .foregroundStyle(CockpitPalette.wifiSky)
                Text("WI-FI 7 & FLEX LINK")
                    .font(.system(size: 9.5, weight: .bold))
                    .tracking(0.4)
                    .foregroundStyle(.secondary)
                Spacer(minLength: 4)
                if let ps = data.powerSave, !ps.isEmpty {
                    TelemetryPillBadge(text: ps, color: CockpitPalette.socMint)
                }
                TelemetryPillBadge(
                    text: badge,
                    color: badge == "Wired UART" ? CockpitPalette.standbyEmerald : CockpitPalette.pCoreBlue
                )
            }

            HStack(spacing: 10) {
                Text(data.linkModeBadge)
                    .font(.system(size: 12.5, weight: .bold))
                    .lineLimit(1)
                Spacer(minLength: 4)
                Text("↑ " + fmtMbps(txNow))
                    .font(.system(size: 11.5, weight: .semibold)).monospacedDigit()
                    .foregroundStyle(CockpitPalette.wifiSky)
                Text("↓ " + fmtMbps(data.rxMbps))
                    .font(.system(size: 11.5, weight: .semibold)).monospacedDigit()
                    .foregroundStyle(CockpitPalette.socMint)
            }

            if size == .medium {
                GeometryReader { geo in
                    // Qualified as `SwiftUI.Canvas` because `DisplayTestModel.swift` defines a module-scoped `Canvas` struct.
                    SwiftUI.Canvas { ctx, canvasSize in
                        let rect = CGRect(origin: .zero, size: canvasSize).insetBy(dx: 1, dy: 2)
                        guard rect.width > 4, rect.height > 4 else { return }
                        let peak = max(100.0, (data.txMbpsSeries.max() ?? 100.0) * 1.15)
                        let pts = TelemetrySpline.points(values: data.txMbpsSeries, in: rect, minValue: 0, maxValue: peak)
                        if !pts.isEmpty {
                            ctx.fill(
                                TelemetrySpline.areaPath(points: pts, baselineY: rect.maxY),
                                with: .linearGradient(
                                    Gradient(colors: [CockpitPalette.wifiSky.opacity(0.35), CockpitPalette.wifiSky.opacity(0.03)]),
                                    startPoint: CGPoint(x: 0, y: rect.minY),
                                    endPoint: CGPoint(x: 0, y: rect.maxY)
                                )
                            )
                            ctx.stroke(TelemetrySpline.strokePath(points: pts),
                                       with: .color(CockpitPalette.wifiSky), lineWidth: 1.7)
                        }
                    }
                    .modifier(GraphScrubModifier(ratio: $scrubRatio, width: geo.size.width))
                }
                .frame(maxHeight: .infinity)

                if let bt = data.bluetoothSummary {
                    Text("BT: " + bt)
                        .font(.system(size: 10))
                        .foregroundStyle(.secondary)
                        .lineLimit(1)
                }
            }
        }
        .padding(.horizontal, 12)
        .padding(.vertical, 9)
        .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .topLeading)
        .quickTileGlass(id: "tile.\(TelemetryTileFamily.networkLinks.rawValue)", radius: 22)
    }
}

// MARK: 7. iPad Hecate Stream (`stats.hecate-stream`)

struct HecateStreamTileView: View {
    let model: AppModel
    let data: HecateStreamTelemetryData
    let size: TileSize

    var body: some View {
        let actionTitle: String = {
            if !data.running { return "Start" }
            if data.isStreaming { return "Disconnect" }
            if model.hecate.readyClient != nil { return "Extend" }
            return "Stop"
        }()

        VStack(alignment: .leading, spacing: size == .wide ? 5 : 8) {
            HStack(spacing: 6) {
                Image(systemName: data.usbConnected ? "cable.connector" : "ipad.landscape")
                    .font(.system(size: 11, weight: .bold))
                    .foregroundStyle(CockpitPalette.pp1Indigo)
                Text("IPAD HECATE STREAM")
                    .font(.system(size: 9.5, weight: .bold))
                    .tracking(0.4)
                    .foregroundStyle(.secondary)
                Spacer(minLength: 4)
                TelemetryPillBadge(
                    text: data.isZeroCopyVAAPI ? "VA-API Zero-Copy" : "Software",
                    color: data.isZeroCopyVAAPI ? CockpitPalette.standbyEmerald : CockpitPalette.skinGold
                )
            }

            HStack(alignment: .center, spacing: 8) {
                VStack(alignment: .leading, spacing: 1) {
                    Text(data.codecLabel + " · " + data.modeSummary)
                        .font(.system(size: 12.5, weight: .bold))
                        .monospacedDigit()
                        .lineLimit(1)
                    Text(data.warningText ?? data.clientSummary)
                        .font(.system(size: 10.5))
                        .foregroundStyle(data.warningText != nil ? CockpitPalette.pkgCoral : .secondary)
                        .lineLimit(1)
                }
                Spacer(minLength: 4)
                if data.installed {
                    Button {
                        let active = data.isStreaming || (data.running && model.hecate.readyClient == nil)
                        model.hecateQuickToggle(!active)
                    } label: {
                        Text(actionTitle)
                            .font(.system(size: 11.5, weight: .semibold))
                            .foregroundStyle(.white)
                            .padding(.horizontal, 11)
                            .frame(height: 28)
                            .background(Capsule().fill(QuickStyle.fill))
                    }
                    .buttonStyle(QuickPressStyle(scale: 0.95))
                    .focusEffectDisabled()
                }
            }

            if size == .medium {
                if data.pairingPending {
                    QuickHecatePinRow(model: model)
                } else {
                    Spacer(minLength: 0)
                    HStack(spacing: 8) {
                        Text("Encoder")
                            .font(.system(size: 10.5, weight: .medium))
                            .foregroundStyle(.secondary)
                        Spacer()
                        ForEach(["vaapi", "software"], id: \.self) { enc in
                            let chosen = (enc == "vaapi") == data.isZeroCopyVAAPI
                            Button {
                                model.hecateQuickSelect(enc)
                            } label: {
                                Text(enc == "vaapi" ? "VA-API HW" : "Software")
                                    .font(.system(size: 10.5, weight: .semibold))
                                    .foregroundStyle(chosen ? .white : .primary.opacity(0.8))
                                    .padding(.horizontal, 9)
                                    .frame(height: 24)
                                    .background(
                                        Capsule().fill(chosen ? AnyShapeStyle(QuickStyle.fill) : AnyShapeStyle(Color.secondary.opacity(0.15)))
                                    )
                            }
                            .buttonStyle(QuickPressStyle(scale: 0.95))
                            .focusEffectDisabled()
                        }
                    }
                }
            }
        }
        .padding(.horizontal, 12)
        .padding(.vertical, 9)
        .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .topLeading)
        .quickTileGlass(
            id: "tile.\(TelemetryTileFamily.hecateStream.rawValue)",
            radius: 22,
            tint: data.warningText != nil ? CockpitPalette.pkgCoral.opacity(0.24) : nil,
            interactive: data.installed
        )
    }
}
