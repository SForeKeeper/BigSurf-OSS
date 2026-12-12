// SPDX-License-Identifier: BSD-3-Clause
// Shared SwiftUI instrument primitives, vector Path sparklines, domain split bars,
// and vibrancy-aware styling for BigSurfAceWidgets.appex.
// Adapts stroke/fill contrast across WidgetRenderingMode (.fullColor in Notification
// Center and active Desktop focus vs .vibrant / .accented when faded onto the Desktop).
import AppIntents
import SwiftUI
import WidgetKit

/// Semantic hardware instrument palette tuned for both full-color cards and vibrant desktop tinting.
enum InstrumentPalette {
    static let emerald = Color(red: 0.16, green: 0.82, blue: 0.56)
    static let cyan    = Color(red: 0.20, green: 0.74, blue: 0.96)
    static let indigo  = Color(red: 0.44, green: 0.52, blue: 0.98)
    static let amber   = Color(red: 0.98, green: 0.68, blue: 0.18)
    static let coral   = Color(red: 0.96, green: 0.36, blue: 0.34)
    static let mint    = Color(red: 0.32, green: 0.88, blue: 0.76)

    static func thermalColor(tempC: Double?) -> Color {
        guard let tempC, tempC.isFinite else { return cyan }
        if tempC >= 82 { return coral }
        if tempC >= 68 { return amber }
        return emerald
    }

    static func powerColor(watts: Double?, onBattery: Bool?) -> Color {
        guard let watts, watts.isFinite else { return emerald }
        if onBattery == true && watts >= 16.0 { return coral }
        if watts >= 12.0 { return amber }
        return emerald
    }
}

/// One trace rendered inside a `SparklinePlot`.
struct SparklineTrace {
    var samples: [Double]
    var color: Color
    var lineWidth: CGFloat = 1.6
    var filled: Bool = false
    var dashed: Bool = false
}

/// Multi-series SwiftUI `Path` sparkline with subtle reference hairlines, gradient area fill,
/// and a live terminal dot on the primary series.
struct SparklinePlot: View {
    var traces: [SparklineTrace]
    var fixedRange: ClosedRange<Double>? = nil
    @Environment(\.widgetRenderingMode) private var renderingMode

    private var computedRange: ClosedRange<Double>? {
        if let fixedRange { return fixedRange }
        let all = traces.flatMap { $0.samples.filter(\.isFinite) }
        guard all.count >= 2, let lo = all.min(), let hi = all.max() else { return nil }
        if hi - lo < 0.001 {
            return max(0, lo - 1.0)...(hi + 1.0)
        }
        let pad = (hi - lo) * 0.08
        return max(0, lo - pad)...(hi + pad)
    }

    var body: some View {
        GeometryReader { geo in
            let w = max(1, geo.size.width)
            let h = max(1, geo.size.height)
            let range = computedRange
            let isFullColor = renderingMode == .fullColor

            ZStack {
                // Subtle 25% / 50% / 75% instrument grid hairlines.
                Path { path in
                    for frac in [0.25, 0.5, 0.75] {
                        let y = h * frac
                        path.move(to: CGPoint(x: 0, y: y))
                        path.addLine(to: CGPoint(x: w, y: y))
                    }
                }
                .stroke(Color.primary.opacity(isFullColor ? 0.08 : 0.12), lineWidth: 0.5)

                let normalizedList = traces.map {
                    SurfaceWidgetFormatting.normalizedPoints($0.samples, fixedRange: range)
                }

                if normalizedList.allSatisfy(\.isEmpty) {
                    Path { path in
                        let mid = h * 0.55
                        path.move(to: CGPoint(x: 0, y: mid))
                        path.addLine(to: CGPoint(x: w, y: mid))
                    }
                    .stroke(
                        Color.secondary.opacity(0.35),
                        style: StrokeStyle(lineWidth: 1.0, dash: [3, 3])
                    )
                } else {
                    ForEach(Array(traces.enumerated().reversed()), id: \.offset) { idx, trace in
                        let pts = normalizedList[idx]
                        if pts.count >= 2 {
                            if trace.filled {
                                sparklineAreaPath(points: pts, width: w, height: h)
                                    .fill(
                                        LinearGradient(
                                            colors: [
                                                trace.color.opacity(isFullColor ? 0.30 : 0.18),
                                                trace.color.opacity(0.01)
                                            ],
                                            startPoint: .top,
                                            endPoint: .bottom
                                        )
                                    )
                            }

                            let strokeView = sparklineStrokePath(points: pts, width: w, height: h)
                                .stroke(
                                    trace.color.opacity(idx == 0 ? 1.0 : (isFullColor ? 0.80 : 0.60)),
                                    style: StrokeStyle(
                                        lineWidth: trace.lineWidth,
                                        lineCap: .round,
                                        lineJoin: .round,
                                        dash: trace.dashed ? [3, 2.5] : []
                                    )
                                )

                            if idx == 0 {
                                strokeView.widgetAccentable()
                            } else {
                                strokeView
                            }

                            if idx == 0, let last = pts.last {
                                let endY = h - CGFloat(last) * (h - 4) - 2
                                Circle()
                                    .fill(trace.color)
                                    .frame(width: 4.5, height: 4.5)
                                    .position(x: w - 2.25, y: endY)
                                    .widgetAccentable()
                            }
                        }
                    }
                }
            }
        }
    }

    private func sparklineStrokePath(points: [Double], width: CGFloat, height: CGFloat) -> Path {
        Path { path in
            let insetX: CGFloat = 2.25
            let usableW = max(1, width - insetX * 2)
            let usableH = max(1, height - 4)
            let denom = CGFloat(max(1, points.count - 1))
            for (i, val) in points.enumerated() {
                let x = insetX + usableW * (CGFloat(i) / denom)
                let y = height - 2 - CGFloat(val) * usableH
                if i == 0 {
                    path.move(to: CGPoint(x: x, y: y))
                } else {
                    path.addLine(to: CGPoint(x: x, y: y))
                }
            }
        }
    }

    private func sparklineAreaPath(points: [Double], width: CGFloat, height: CGFloat) -> Path {
        Path { path in
            let insetX: CGFloat = 2.25
            let usableW = max(1, width - insetX * 2)
            let usableH = max(1, height - 4)
            let denom = CGFloat(max(1, points.count - 1))
            path.move(to: CGPoint(x: insetX, y: height))
            for (i, val) in points.enumerated() {
                let x = insetX + usableW * (CGFloat(i) / denom)
                let y = height - 2 - CGFloat(val) * usableH
                path.addLine(to: CGPoint(x: x, y: y))
            }
            path.addLine(to: CGPoint(x: width - insetX, y: height))
            path.closeSubpath()
        }
    }
}

/// Segment inside `ProportionalSplitBar`.
struct SplitSegment: Identifiable {
    var id: String
    var value: Double
    var color: Color
    var accented: Bool = false
}

/// Horizontal proportional multi-segment bar for power-rail and C-state breakdowns.
struct ProportionalSplitBar: View {
    var segments: [SplitSegment]
    var height: CGFloat = 6
    @Environment(\.widgetRenderingMode) private var renderingMode

    var body: some View {
        let positive = segments.filter { $0.value.isFinite && $0.value > 0.01 }
        let total = positive.reduce(0.0) { $0 + $1.value }

        GeometryReader { geo in
            let w = max(1, geo.size.width)
            if total <= 0 {
                Capsule()
                    .fill(Color.primary.opacity(0.10))
            } else {
                let gaps = CGFloat(max(0, positive.count - 1)) * 2.0
                let usable = max(0, w - gaps)
                HStack(spacing: 2) {
                    ForEach(Array(positive.enumerated()), id: \.element.id) { idx, seg in
                        let segW = max(3, usable * CGFloat(seg.value / total))
                        let bar = RoundedRectangle(cornerRadius: height / 2, style: .continuous)
                            .fill(renderingMode == .fullColor ? seg.color : Color.primary.opacity(0.35 + 0.20 * Double(positive.count - idx) / Double(max(1, positive.count))))
                            .frame(width: segW)
                        if seg.accented {
                            bar.widgetAccentable()
                        } else {
                            bar
                        }
                    }
                }
            }
        }
        .frame(height: height)
        .clipShape(Capsule())
    }
}

/// Compact pill badge used in widget headers and status strips.
struct InstrumentPill: View {
    var icon: String? = nil
    var text: String
    var tint: Color = InstrumentPalette.emerald
    var accented: Bool = false
    @Environment(\.widgetRenderingMode) private var renderingMode

    var body: some View {
        let isFullColor = renderingMode == .fullColor
        let content = HStack(spacing: 3) {
            if let icon {
                Image(systemName: icon)
                    .font(.system(size: 8.5, weight: .bold))
            }
            Text(text)
                .font(.system(size: 9.5, weight: .semibold, design: .rounded))
                .monospacedDigit()
                .lineLimit(1)
        }
        .foregroundStyle(isFullColor ? tint : .primary)
        .padding(.horizontal, 6)
        .padding(.vertical, 2.5)
        .background(
            Capsule(style: .continuous)
                .fill(isFullColor ? tint.opacity(0.15) : Color.primary.opacity(0.10))
        )
        .overlay(
            Capsule(style: .continuous)
                .strokeBorder(isFullColor ? tint.opacity(0.32) : Color.primary.opacity(0.18), lineWidth: 0.6)
        )

        if accented {
            content.widgetAccentable()
        } else {
            content
        }
    }
}

/// Uppercase tracked micro-header shared across the four Surface instrument widgets.
struct InstrumentSectionTitle: View {
    var icon: String
    var title: String
    var tint: Color

    @Environment(\.widgetRenderingMode) private var renderingMode

    var body: some View {
        HStack(spacing: 4.5) {
            Image(systemName: icon)
                .font(.system(size: 10, weight: .bold))
                .foregroundStyle(renderingMode == .fullColor ? tint : .primary)
                .widgetAccentable()
            Text(title)
                .font(.system(size: 9.5, weight: .bold))
                .tracking(0.65)
                .foregroundStyle(.secondary)
                .lineLimit(1)
        }
    }
}

/// Subtle container surface for internal metric cards that avoids opaque blocks under desktop vibrancy.
struct SubtleInstrumentCard<Content: View>: View {
    var padding: CGFloat = 8
    @ViewBuilder var content: () -> Content
    @Environment(\.widgetRenderingMode) private var renderingMode

    var body: some View {
        content()
            .padding(padding)
            .background(
                RoundedRectangle(cornerRadius: 10, style: .continuous)
                    .fill(Color.primary.opacity(renderingMode == .fullColor ? 0.055 : 0.07))
            )
            .overlay(
                RoundedRectangle(cornerRadius: 10, style: .continuous)
                    .strokeBorder(Color.primary.opacity(0.09), lineWidth: 0.6)
            )
    }
}

/// Thermal bar mapping `25 °C ... 95 °C` (`TJMax`) with live headroom tinting.
struct ThermalHeadroomBar: View {
    var pkgTempC: Double?
    @Environment(\.widgetRenderingMode) private var renderingMode

    private var fillFraction: CGFloat {
        guard let t = pkgTempC, t.isFinite else { return 0 }
        let normalized = (t - 25.0) / (SurfaceWidgetStore.packageTjMaxC - 25.0)
        return CGFloat(min(1.0, max(0.06, normalized)))
    }

    var body: some View {
        let color = InstrumentPalette.thermalColor(tempC: pkgTempC)
        GeometryReader { geo in
            ZStack(alignment: .leading) {
                Capsule()
                    .fill(Color.primary.opacity(0.10))
                Capsule()
                    .fill(
                        renderingMode == .fullColor
                            ? LinearGradient(
                                colors: [InstrumentPalette.emerald, color],
                                startPoint: .leading,
                                endPoint: .trailing
                            )
                            : LinearGradient(
                                colors: [Color.primary.opacity(0.55), Color.primary.opacity(0.85)],
                                startPoint: .leading,
                                endPoint: .trailing
                            )
                    )
                    .frame(width: geo.size.width * fillFraction)
                    .widgetAccentable()
            }
        }
        .frame(height: 5.5)
    }
}

/// Interactive Desktop & Notification Center control tile backed by an `AppIntent`.
struct InteractiveControlTile<IntentType: AppIntent>: View {
    var intent: IntentType
    var symbol: String
    var title: String
    var subtitle: String
    var isActive: Bool
    var tint: Color
    var compact: Bool = false

    @Environment(\.widgetRenderingMode) private var renderingMode

    var body: some View {
        let isFullColor = renderingMode == .fullColor
        Button(intent: intent) {
            Group {
                if compact {
                    HStack(spacing: 5) {
                        Image(systemName: symbol)
                            .font(.system(size: 11, weight: .semibold))
                            .foregroundStyle(iconColor(isFullColor: isFullColor))
                            .frame(width: 14)
                        VStack(alignment: .leading, spacing: 0.5) {
                            Text(title)
                                .font(.system(size: 9.5, weight: .semibold))
                                .foregroundStyle(.primary)
                                .lineLimit(1)
                            Text(subtitle)
                                .font(.system(size: 8.5, weight: .medium, design: .rounded))
                                .foregroundStyle(isActive && isFullColor ? tint : .secondary)
                                .lineLimit(1)
                        }
                        Spacer(minLength: 0)
                    }
                    .padding(.horizontal, 7)
                    .padding(.vertical, 5.5)
                } else {
                    HStack(spacing: 7) {
                        ZStack {
                            Circle()
                                .fill(circleFill(isFullColor: isFullColor))
                                .frame(width: 24, height: 24)
                            Image(systemName: symbol)
                                .font(.system(size: 11.5, weight: .semibold))
                                .foregroundStyle(iconColor(isFullColor: isFullColor))
                        }
                        VStack(alignment: .leading, spacing: 1) {
                            Text(title)
                                .font(.system(size: 10.5, weight: .semibold))
                                .foregroundStyle(.primary)
                                .lineLimit(1)
                            Text(subtitle)
                                .font(.system(size: 9.5, weight: .medium, design: .rounded))
                                .monospacedDigit()
                                .foregroundStyle(isActive && isFullColor ? tint : .secondary)
                                .lineLimit(1)
                        }
                        Spacer(minLength: 0)
                    }
                    .padding(.horizontal, 8)
                    .padding(.vertical, 6.5)
                }
            }
            .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .leading)
            .background(
                RoundedRectangle(cornerRadius: compact ? 8 : 10, style: .continuous)
                    .fill(tileFill(isFullColor: isFullColor))
            )
            .overlay(
                RoundedRectangle(cornerRadius: compact ? 8 : 10, style: .continuous)
                    .strokeBorder(tileBorder(isFullColor: isFullColor), lineWidth: isActive ? 0.9 : 0.6)
            )
            .contentShape(RoundedRectangle(cornerRadius: compact ? 8 : 10, style: .continuous))
        }
        .buttonStyle(.plain)
        .accessibilityLabel("\(title): \(subtitle)")
    }

    private func tileFill(isFullColor: Bool) -> Color {
        if isActive {
            return isFullColor ? tint.opacity(0.16) : Color.primary.opacity(0.16)
        }
        return Color.primary.opacity(isFullColor ? 0.055 : 0.06)
    }

    private func tileBorder(isFullColor: Bool) -> Color {
        if isActive {
            return isFullColor ? tint.opacity(0.42) : Color.primary.opacity(0.32)
        }
        return Color.primary.opacity(0.10)
    }

    private func circleFill(isFullColor: Bool) -> Color {
        if isActive {
            return isFullColor ? tint.opacity(0.24) : Color.primary.opacity(0.20)
        }
        return Color.primary.opacity(0.08)
    }

    private func iconColor(isFullColor: Bool) -> Color {
        if isActive {
            return isFullColor ? tint : .primary
        }
        return .secondary
    }
}
