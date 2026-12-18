// SPDX-License-Identifier: BSD-3-Clause
// Customizable multi-column Control-Center & Hardware Cockpit view for BigSurf Ace:
// renders `1×1`, `2×1`, `2×2`, and `4×2` control and telemetry tiles packed by
// `TileGridPacker`, native macOS 26 per-tile Liquid Glass (`SwiftUI.Glass` inside
// `GlassEffectContainer`) vs. classic `.frosted` surfaces (#1054), Customize mode,
// `TileGallerySheet`, elastic expansion from 2-column popover to 4-column dashboard
// to 6-column Full-Screen Cockpit, and the #882 zero-animation quiet-window "Mark a problem" tile.
// Avoids SwiftUIMacros (`#Preview`, `@Entry`) so CLT `swiftc -warnings-as-errors` builds cleanly.
import AppKit
import SwiftUI

enum QuickStyle {
    static let width: CGFloat = 396
    static let expandedWidth: CGFloat = 784
    static let target: CGFloat = 44
    /// Seconds between two readings of macOS's controls while a panel is shown.
    static let systemPoll = 2.0
    static let spring = Animation.spring(response: 0.32, dampingFraction: 0.76)
    static let press = Animation.spring(response: 0.22, dampingFraction: 0.62)

    static func module(_ scheme: ColorScheme) -> Color {
        scheme == .dark ? Color.white.opacity(0.078) : Color.white.opacity(0.66)
    }
    static func rim(_ scheme: ColorScheme) -> Color {
        scheme == .dark ? Color.white.opacity(0.115) : Color.black.opacity(0.075)
    }
    static func well(_ scheme: ColorScheme) -> Color {
        scheme == .dark ? Color.white.opacity(0.14) : Color.black.opacity(0.085)
    }
    static let fill = LinearGradient(
        colors: [Color.accentColor.opacity(0.92), Color.accentColor],
        startPoint: .top,
        endPoint: .bottom
    )
    static let alarm = LinearGradient(
        colors: [Color(red: 1.0, green: 0.60, blue: 0.18), Color(red: 0.95, green: 0.34, blue: 0.16)],
        startPoint: .topLeading,
        endPoint: .bottomTrailing
    )
}

/// Tactile press feedback for interactive controls (never applied to `QuickMarkTile`, #882).
struct QuickPressStyle: ButtonStyle {
    var scale = 0.96
    func makeBody(configuration: Configuration) -> some View {
        configuration.label
            .scaleEffect(configuration.isPressed ? scale : 1)
            .brightness(configuration.isPressed ? -0.07 : 0)
            .animation(QuickStyle.press, value: configuration.isPressed)
    }
}

/// Translucent card surface with hairline specular border used in `.frosted` mode.
struct QuickModuleGround: View {
    @Environment(\.colorScheme) private var scheme
    var radius: CGFloat = 22
    var body: some View {
        RoundedRectangle(cornerRadius: radius, style: .continuous)
            .fill(QuickStyle.module(scheme))
            .overlay(
                RoundedRectangle(cornerRadius: radius, style: .continuous)
                    .strokeBorder(QuickStyle.rim(scheme), lineWidth: 0.6)
            )
            .shadow(color: .black.opacity(scheme == .dark ? 0.24 : 0.06), radius: 3, y: 1)
    }
}

/// Carries the active `PanelMaterialStyle` and shared `GlassEffectContainer` namespace down to
/// every tile, banner, header capsule, and footer chip without `@Entry` (`SwiftUIMacros`).
struct QuickGlassContext: Equatable {
    var style: PanelMaterialStyle = .liquidGlass
    var namespace: Namespace.ID? = nil
}

private struct QuickGlassContextKey: EnvironmentKey {
    static let defaultValue = QuickGlassContext()
}

extension EnvironmentValues {
    var quickGlass: QuickGlassContext {
        get { self[QuickGlassContextKey.self] }
        set { self[QuickGlassContextKey.self] = newValue }
    }
}

/// Renders an individual macOS 26 `SwiftUI.Glass` lens (`Glass.regular` in `.liquidGlass`,
/// `Glass.clear` in `.clearGlass`) paired with `.glassEffectID(id, in: glassNamespace)` when
/// `style.usesLiquidGlass` is true, or falls back to `QuickModuleGround` in `.frosted` mode (#1054).
struct QuickTileSurface: ViewModifier {
    let id: String
    var radius: CGFloat = 22
    var tint: Color? = nil
    var interactive: Bool = false
    var frostedAlarm: Bool = false

    @Environment(\.quickGlass) private var glassContext
    @Namespace private var fallbackNamespace

    func body(content: Content) -> some View {
        let style = glassContext.style
        if style.usesLiquidGlass {
            let base: Glass = (style == .clearGlass) ? .clear : .regular
            let tinted = tint != nil ? base.tint(tint) : base
            let configured = interactive ? tinted.interactive() : tinted
            let shape = RoundedRectangle(cornerRadius: radius, style: .continuous)
            content
                .glassEffect(configured, in: shape)
                .glassEffectID(id, in: glassContext.namespace ?? fallbackNamespace)
        } else if frostedAlarm {
            content
                .background(
                    RoundedRectangle(cornerRadius: radius, style: .continuous)
                        .fill(QuickStyle.alarm)
                        .shadow(color: Color(red: 0.9, green: 0.35, blue: 0.1).opacity(0.30), radius: 4, y: 2)
                )
        } else {
            content
                .background(QuickModuleGround(radius: radius))
        }
    }
}

/// Renders a floating `Capsule` Liquid Glass lens for top-header pills and bottom-footer action chips
/// when `style.usesLiquidGlass` is true, or a classic Control-Center capsule fill in `.frosted` mode.
struct QuickCapsuleSurface: ViewModifier {
    let id: String
    var active: Bool = false
    var interactive: Bool = true
    var frostedTransparent: Bool = false

    @Environment(\.quickGlass) private var glassContext
    @Environment(\.colorScheme) private var scheme
    @Namespace private var fallbackNamespace

    func body(content: Content) -> some View {
        let style = glassContext.style
        if style.usesLiquidGlass {
            let base: Glass = (style == .clearGlass) ? .clear : .regular
            let tinted = active ? base.tint(Color.accentColor.opacity(0.42)) : base
            let configured = interactive ? tinted.interactive() : tinted
            content
                .background {
                    if active {
                        Capsule().fill(QuickStyle.fill.opacity(0.68))
                    }
                }
                .glassEffect(configured, in: Capsule())
                .glassEffectID(id, in: glassContext.namespace ?? fallbackNamespace)
        } else if active {
            content.background(Capsule().fill(QuickStyle.fill))
        } else if frostedTransparent {
            content
        } else {
            content.background(Capsule().fill(QuickStyle.well(scheme)))
        }
    }
}

extension View {
    func quickTileGlass(
        id: String,
        radius: CGFloat = 22,
        tint: Color? = nil,
        interactive: Bool = false,
        frostedAlarm: Bool = false
    ) -> some View {
        modifier(QuickTileSurface(
            id: id,
            radius: radius,
            tint: tint,
            interactive: interactive,
            frostedAlarm: frostedAlarm
        ))
    }

    func quickCapsuleGlass(
        id: String,
        active: Bool = false,
        interactive: Bool = true,
        frostedTransparent: Bool = false
    ) -> some View {
        modifier(QuickCapsuleSurface(
            id: id,
            active: active,
            interactive: interactive,
            frostedTransparent: frostedTransparent
        ))
    }
}

/// Round switch tile used inside `1×1` and `2×1` toggle cards.
struct QuickToggleTile: View {
    let control: QuickControl
    let on: Bool
    var compact = false
    let toggle: (Bool) -> Void
    @Environment(\.colorScheme) private var scheme

    var body: some View {
        Button { toggle(!on) } label: {
            HStack(spacing: compact ? 8 : 10) {
                ZStack {
                    Circle().fill(QuickStyle.well(scheme))
                    Circle().fill(QuickStyle.fill).scaleEffect(on ? 1 : 0.4).opacity(on ? 1 : 0)
                    Image(systemName: control.symbol)
                        .font(.system(size: compact ? 14.5 : 16, weight: .semibold))
                        .foregroundStyle(on ? Color.white : Color.primary.opacity(0.75))
                }
                .frame(width: compact ? 36 : 40, height: compact ? 36 : 40)
                VStack(alignment: .leading, spacing: 1) {
                    Text(control.title)
                        .font(.system(size: compact ? 12 : 12.5, weight: .semibold))
                        .lineLimit(2)
                        .fixedSize(horizontal: false, vertical: true)
                    Text(control.value)
                        .font(.system(size: 10.5))
                        .foregroundStyle(.secondary)
                        .lineLimit(1)
                }
                Spacer(minLength: 0)
            }
            .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .leading)
            .contentShape(Rectangle())
        }
        .buttonStyle(QuickPressStyle())
        .focusEffectDisabled()
        .animation(QuickStyle.spring, value: on)
        .disabled(!control.enabled)
        .opacity(control.enabled ? 1 : 0.44)
        .help(control.note ?? control.detail)
        .accessibilityElement(children: .ignore)
        .accessibilityLabel(control.title)
        .accessibilityValue(control.value)
        .accessibilityHint(control.note ?? control.detail)
        .accessibilityAddTraits([.isButton, .isToggle])
    }
}

/// Segmented choice capsule with sliding selection pill.
struct QuickSegmentCapsule: View {
    let control: QuickControl
    let segments: [QuickControl.Segment]
    let selected: String
    var height: CGFloat = 38
    let select: (String) -> Void
    @Environment(\.colorScheme) private var scheme
    @Namespace private var pill

    var body: some View {
        HStack(spacing: 0) {
            ForEach(segments) { segment in
                let chosen = segment.id == selected
                Button { select(segment.id) } label: {
                    Text(segment.title)
                        .font(.system(size: 11.5, weight: .semibold))
                        .multilineTextAlignment(.center)
                        .lineLimit(1)
                        .minimumScaleFactor(0.78)
                        .foregroundStyle(chosen ? Color.white : Color.primary.opacity(0.85))
                        .padding(.horizontal, 5)
                        .frame(maxWidth: .infinity, minHeight: height)
                        .background {
                            if chosen {
                                Capsule().fill(QuickStyle.fill).padding(2.5)
                                    .shadow(color: .black.opacity(0.18), radius: 1.5, y: 1)
                                    .matchedGeometryEffect(id: "pill", in: pill)
                            }
                        }
                        .contentShape(Rectangle())
                }
                .buttonStyle(QuickPressStyle(scale: 0.94))
                .focusEffectDisabled()
                .disabled(segment.unavailable != nil)
                .opacity(segment.unavailable == nil ? 1 : 0.35)
                .help(segment.unavailable ?? control.detail)
                .accessibilityLabel(control.title + ": " + segment.title)
                .accessibilityHint(segment.unavailable ?? "")
                .accessibilityAddTraits(chosen ? [.isSelected] : [])
            }
        }
        .background(Capsule().fill(QuickStyle.well(scheme)))
        .frame(height: height)
        .animation(QuickStyle.spring, value: selected)
        .disabled(!control.enabled)
        .opacity(control.enabled ? 1 : 0.44)
        .accessibilityElement(children: .contain)
        .accessibilityLabel(control.title)
        .accessibilityValue(control.value)
    }
}

struct QuickStepButton: View {
    let symbol: String
    let label: String
    let action: () -> Void
    @Environment(\.colorScheme) private var scheme

    var body: some View {
        Button(action: action) {
            Image(systemName: symbol)
                .font(.system(size: 12, weight: .bold))
                .foregroundStyle(Color.primary.opacity(0.8))
                .frame(width: 28, height: 28)
                .background(Circle().fill(QuickStyle.well(scheme)))
                .frame(width: 36, height: 36)
                .contentShape(Rectangle())
        }
        .buttonStyle(QuickPressStyle(scale: 0.88))
        .focusEffectDisabled()
        .accessibilityLabel(label)
    }
}

/// Filled Control-Center capsule slider with thumb-grab safety (`SliderScale.grabs`).
struct QuickLevelCapsule: View {
    let model: AppModel
    let control: QuickControl
    let scale: SliderScale
    let value: Int?
    private struct Touch: Equatable { var onThumb: Bool, from: Int, to: Int }
    @GestureState private var touch: Touch?
    @Environment(\.colorScheme) private var scheme

    private func stepButton(_ symbol: String, _ steps: Int, _ label: String) -> some View {
        QuickStepButton(symbol: symbol, label: label) { model.quickStep(control.id, by: steps) }
    }

    var body: some View {
        let rest = value ?? scale.hi
        let held = touch.flatMap { $0.onThumb ? $0.to : nil }
        let shown = held ?? rest
        VStack(alignment: .leading, spacing: 2) {
            HStack {
                Text(control.title)
                    .font(.system(size: 11, weight: .semibold))
                    .foregroundStyle(.secondary)
                Spacer()
                Text(held.map { scale.label($0) } ?? control.value)
                    .font(.system(size: 11, weight: .bold))
                    .monospacedDigit()
                    .foregroundStyle(held == nil ? Color.secondary : Color.primary)
            }
            HStack(spacing: 2) {
                stepButton("minus", -1, "Lower the " + control.title.lowercased())
                GeometryReader { geo in
                    let h = 28.0, w = max(h + 1, geo.size.width)
                    let part = Double(shown - scale.lo) / Double(max(1, scale.hi - scale.lo))
                    let x = part * (w - h)
                    ZStack(alignment: .leading) {
                        Capsule().fill(QuickStyle.well(scheme))
                        Capsule().fill(QuickStyle.fill).frame(width: x + h)
                        Image(systemName: control.symbol)
                            .font(.system(size: 11.5, weight: .semibold))
                            .foregroundStyle(Color.white.opacity(0.95))
                            .padding(.leading, 8)
                        Circle()
                            .fill(Color.white)
                            .shadow(color: .black.opacity(0.28), radius: 2, y: 1)
                            .frame(width: h - 4, height: h - 4)
                            .offset(x: x + 2)
                            .scaleEffect(held == nil ? 1 : 1.08)
                    }
                    .frame(width: w, height: h)
                    .frame(maxHeight: .infinity)
                    .contentShape(Rectangle())
                    .gesture(DragGesture(minimumDistance: 4)
                        .updating($touch) { g, touch, _ in
                            let from = touch?.from ?? rest
                            let onThumb = touch?.onThumb ?? scale.grabs(
                                at: g.startLocation.x, value: from, width: w, thumb: h, reach: QuickStyle.target / 2
                            )
                            touch = Touch(
                                onThumb: onThumb,
                                from: from,
                                to: onThumb ? scale.dragged(from: from, moved: g.translation.width, width: w, thumb: h) : from
                            )
                        }
                        .onEnded { g in
                            guard !control.live,
                                  scale.grabs(at: g.startLocation.x, value: rest, width: w, thumb: h, reach: QuickStyle.target / 2)
                            else { return }
                            model.quickSetLevel(control.id, scale.dragged(from: rest, moved: g.translation.width, width: w, thumb: h))
                        })
                    .onChange(of: held) { _, to in
                        if control.live, let to { model.quickSetLevel(control.id, to) }
                    }
                    .animation(QuickStyle.spring, value: shown)
                }
                .frame(height: 36)
                .focusable()
                .focusEffectDisabled()
                .onKeyPress(.leftArrow) { model.quickStep(control.id, by: -1); return .handled }
                .onKeyPress(.rightArrow) { model.quickStep(control.id, by: 1); return .handled }
                .accessibilityElement(children: .ignore)
                .accessibilityLabel(control.title)
                .accessibilityValue(control.value)
                .accessibilityHint(control.note ?? control.detail)
                .accessibilityAdjustableAction { direction in
                    model.quickStep(control.id, by: direction == .increment ? 1 : -1)
                }
                stepButton("plus", 1, "Raise the " + control.title.lowercased())
            }
        }
        .disabled(!control.enabled)
        .opacity(control.enabled ? 1 : 0.44)
        .help(control.note ?? control.detail)
    }
}

/// Two-step confirmed display resolution/scale control.
struct QuickConfirmedLevel: View {
    let model: AppModel
    let control: QuickControl
    let scale: SliderScale
    let value: Int?
    @State private var choice: Int?
    @Environment(\.colorScheme) private var scheme

    private func step(_ steps: Int) {
        let to = (choice ?? value).map { min(scale.hi, max(scale.lo, $0 + steps * scale.step)) } ?? (steps < 0 ? scale.lo : scale.hi)
        choice = to == value ? nil : to
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 2) {
            HStack {
                Text(control.title)
                    .font(.system(size: 11, weight: .semibold))
                    .foregroundStyle(.secondary)
                Spacer()
                Text(control.value)
                    .font(.system(size: 11, weight: .bold))
                    .monospacedDigit()
                    .foregroundStyle(.secondary)
            }
            HStack(spacing: 2) {
                QuickStepButton(symbol: "minus", label: "Larger text") { step(-1) }
                Group {
                    if let choice {
                        Button { model.quickSetLevel(control.id, choice); self.choice = nil } label: {
                            Text("Use " + scale.label(choice))
                                .font(.system(size: 11.5, weight: .semibold))
                                .foregroundStyle(.white)
                                .frame(maxWidth: .infinity, minHeight: 28)
                                .background(Capsule().fill(QuickStyle.fill))
                                .frame(height: 36)
                                .contentShape(Rectangle())
                        }
                        .buttonStyle(QuickPressStyle(scale: 0.96))
                        .focusEffectDisabled()
                        .accessibilityHint("Switches the display to this size")
                    } else {
                        Text(control.value)
                            .font(.system(size: 11.5, weight: .semibold))
                            .monospacedDigit()
                            .foregroundStyle(Color.primary.opacity(0.85))
                            .frame(maxWidth: .infinity, minHeight: 28)
                            .background(Capsule().fill(QuickStyle.well(scheme)))
                            .frame(height: 36)
                            .accessibilityLabel(control.title)
                            .accessibilityValue(control.value)
                    }
                }
                QuickStepButton(symbol: "plus", label: "More space") { step(1) }
            }
        }
        .onChange(of: value) { choice = nil }
        .disabled(!control.enabled)
        .opacity(control.enabled ? 1 : 0.44)
        .help(control.note ?? control.detail)
    }
}

struct QuickHecatePinRow: View {
    let model: AppModel
    @State private var pin = ""
    @Environment(\.colorScheme) private var scheme

    var body: some View {
        HStack(spacing: 6) {
            TextField("4-digit PIN", text: $pin)
                .textFieldStyle(.plain)
                .font(.system(size: 12, weight: .semibold, design: .monospaced))
                .padding(.horizontal, 8)
                .frame(height: 28)
                .background(RoundedRectangle(cornerRadius: 8, style: .continuous).fill(QuickStyle.well(scheme)))
                .onChange(of: pin) { _, updated in
                    let digits = String(updated.filter(\.isNumber).prefix(4))
                    if digits != updated { pin = digits }
                }
            Button {
                let digits = pin
                model.hecateApply(.pair(pin: digits, name: "iPad")) { result in
                    if case .success = result { pin = "" }
                }
            } label: {
                Text("Pair")
                    .font(.system(size: 11, weight: .semibold))
                    .foregroundStyle(.white)
                    .padding(.horizontal, 11)
                    .frame(height: 28)
                    .background(Capsule().fill(QuickStyle.fill))
            }
            .buttonStyle(QuickPressStyle(scale: 0.94))
            .disabled(pin.count != 4)
            .opacity(pin.count == 4 ? 1 : 0.45)
        }
    }
}

struct QuickChip: View {
    let title: String
    var symbol: String? = nil
    var chosen = false
    var prominent = false
    var glassID: String? = nil
    let action: @MainActor () -> Void
    @Environment(\.colorScheme) private var scheme

    var body: some View {
        let active = chosen || prominent
        Button(action: action) {
            let label = HStack(spacing: 5) {
                if let symbol { Image(systemName: symbol).font(.system(size: 11.5, weight: .semibold)) }
                if !title.isEmpty {
                    Text(title).font(.system(size: 11.5, weight: .semibold)).lineLimit(1).minimumScaleFactor(0.8)
                }
            }
            .foregroundStyle(active ? Color.white : Color.primary.opacity(0.85))
            .padding(.horizontal, title.isEmpty ? 0 : 11)
            .frame(minWidth: 32, minHeight: 32)

            Group {
                if let glassID {
                    label.quickCapsuleGlass(id: glassID, active: active, interactive: true)
                } else {
                    label.background {
                        if active { Capsule().fill(QuickStyle.fill) } else { Capsule().fill(QuickStyle.well(scheme)) }
                    }
                }
            }
            .frame(minHeight: 36)
            .contentShape(Rectangle())
        }
        .buttonStyle(QuickPressStyle(scale: 0.93))
        .focusEffectDisabled()
        .animation(QuickStyle.spring, value: chosen)
    }
}

/// 1-click segmented switcher between `.liquidGlass` (`sparkles`), `.clearGlass` (`drop`),
/// and `.frosted` (`rectangle.portrait.on.rectangle.portrait`), presented in both the Quick Panel
/// header bar and `CustomizeToolbarDeck` (#1054).
struct MaterialStyleSwitcherPill: View {
    let model: AppModel
    var compactLabels = false
    var glassID: String? = nil
    @Environment(\.colorScheme) private var scheme
    @Namespace private var selectionNamespace

    var body: some View {
        let current = model.tileLayout.materialStyle
        let content = HStack(spacing: 2) {
            ForEach(PanelMaterialStyle.allCases, id: \.self) { option in
                let selected = (current == option)
                Button {
                    withAnimation(QuickStyle.spring) {
                        model.tileLayout.setMaterialStyle(option)
                    }
                } label: {
                    HStack(spacing: 4) {
                        Image(systemName: option.symbol)
                            .font(.system(size: 10.5, weight: .semibold))
                        if !compactLabels {
                            Text(option.shortTitle)
                                .font(.system(size: 10.5, weight: .semibold))
                                .lineLimit(1)
                        }
                    }
                    .foregroundStyle(selected ? Color.white : Color.primary.opacity(0.82))
                    .padding(.horizontal, compactLabels ? 6.5 : 8.5)
                    .frame(minWidth: compactLabels ? 25 : nil, minHeight: 26)
                    .background {
                        if selected {
                            Capsule()
                                .fill(QuickStyle.fill)
                                .shadow(color: .black.opacity(0.16), radius: 1.5, y: 1)
                                .matchedGeometryEffect(id: "material-pill", in: selectionNamespace)
                        }
                    }
                    .contentShape(Rectangle())
                }
                .buttonStyle(QuickPressStyle(scale: 0.94))
                .focusEffectDisabled()
                .help(option.title)
                .accessibilityLabel("Material: \(option.title)")
                .accessibilityAddTraits(selected ? [.isSelected] : [])
            }
        }
        .padding(3)
        .frame(minHeight: 32)

        if let glassID {
            content.quickCapsuleGlass(id: glassID, active: false, interactive: true)
        } else {
            content.background(Capsule().fill(QuickStyle.well(scheme)))
        }
    }
}

/// Written out without `@Entry` so Command Line Tools `swiftc` compiles without `SwiftUIMacros`.
private struct QuickPictureKey: EnvironmentKey { static let defaultValue = false }
extension EnvironmentValues {
    var quickPicture: Bool {
        get { self[QuickPictureKey.self] }
        set { self[QuickPictureKey.self] = newValue }
    }
}

/// Quiet-window "Mark a problem" tile (`QuickPanel.markID`).
/// Uses `.buttonStyle(.plain)` with no `.symbolEffect` and `interactive: false` on its Liquid Glass
/// lens, and synchronously orders out any open floating panel (`prepareQuietMark`) `45 ms` before
/// sending `field.mark` so WindowServer settles onto the un-occluded desktop across `[mark, mark + 2.0 s]` (#882).
struct QuickMarkTile: View {
    let model: AppModel
    let size: TileSize
    @Environment(\.quickGlass) private var glassContext
    @Environment(\.colorScheme) private var scheme

    var body: some View {
        let field = model.field!
        let markAction = model.actions.first { $0.id == QuickPanel.markID }
        let enabled = model.connection == .connected && (markAction?.available == true)
        let subtitle = field.line ?? markAction?.unavailableReason ?? "Freezes hardware rings now (2s quiet)"
        let usesGlass = glassContext.style.usesLiquidGlass
        let primaryFG: Color = (!usesGlass || scheme == .dark) ? .white : .primary
        let secondaryFG: Color = (!usesGlass || scheme == .dark) ? .white.opacity(0.88) : .secondary

        Button {
            QuickPanelController.shared.prepareQuietMark {
                field.mark(via: "menu")
            }
        } label: {
            if size == .small {
                VStack(alignment: .leading, spacing: 4) {
                    HStack {
                        ZStack {
                            Circle().fill(usesGlass ? AnyShapeStyle(QuickStyle.alarm) : AnyShapeStyle(Color.white.opacity(0.22)))
                            Image(systemName: "exclamationmark.bubble.fill")
                                .font(.system(size: 12.5, weight: .bold))
                                .foregroundStyle(.white)
                        }
                        .frame(width: 26, height: 26)
                        Spacer()
                        Image(systemName: "record.circle")
                            .font(.system(size: 14, weight: .semibold))
                            .foregroundStyle(usesGlass && scheme == .light ? Color.orange : .white.opacity(0.9))
                    }
                    Spacer(minLength: 0)
                    Text("Mark Problem")
                        .font(.system(size: 12, weight: .bold))
                        .foregroundStyle(primaryFG)
                        .lineLimit(1)
                    Text(field.line ?? "Freeze rings")
                        .font(.system(size: 10))
                        .foregroundStyle(secondaryFG)
                        .lineLimit(1)
                }
                .padding(11)
                .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .topLeading)
                .background {
                    if usesGlass {
                        RoundedRectangle(cornerRadius: 22, style: .continuous)
                            .fill(QuickStyle.alarm.opacity(scheme == .dark ? 0.28 : 0.16))
                    }
                }
                .quickTileGlass(
                    id: "tile.\(QuickPanel.markID)",
                    radius: 22,
                    tint: Color.orange.opacity(0.45),
                    interactive: false,
                    frostedAlarm: true
                )
                .contentShape(RoundedRectangle(cornerRadius: 22, style: .continuous))
            } else {
                HStack(spacing: 10) {
                    ZStack {
                        Circle().fill(usesGlass ? AnyShapeStyle(QuickStyle.alarm) : AnyShapeStyle(Color.white.opacity(0.24)))
                        Image(systemName: "exclamationmark.bubble.fill")
                            .font(.system(size: 16, weight: .semibold))
                            .foregroundStyle(.white)
                    }
                    .frame(width: 40, height: 40)
                    VStack(alignment: .leading, spacing: 1) {
                        Text(markAction?.title ?? "Mark a problem")
                            .font(.system(size: 13, weight: .bold))
                            .foregroundStyle(primaryFG)
                        Text(subtitle)
                            .font(.system(size: 10.5))
                            .foregroundStyle(secondaryFG)
                            .lineLimit(2)
                    }
                    Spacer(minLength: 0)
                    Image(systemName: "record.circle")
                        .font(.system(size: 18, weight: .semibold))
                        .foregroundStyle(usesGlass && scheme == .light ? Color.orange : .white.opacity(0.9))
                }
                .padding(.horizontal, 12)
                .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .leading)
                .background {
                    if usesGlass {
                        RoundedRectangle(cornerRadius: 22, style: .continuous)
                            .fill(QuickStyle.alarm.opacity(scheme == .dark ? 0.28 : 0.16))
                    }
                }
                .quickTileGlass(
                    id: "tile.\(QuickPanel.markID)",
                    radius: 22,
                    tint: Color.orange.opacity(0.45),
                    interactive: false,
                    frostedAlarm: true
                )
                .contentShape(RoundedRectangle(cornerRadius: 22, style: .continuous))
            }
        }
        .buttonStyle(.plain)
        .focusEffectDisabled()
        .disabled(!enabled)
        .saturation(enabled ? 1 : 0.25)
        .opacity(enabled ? 1 : 0.52)
        .help(markAction?.detail ?? "Freeze field telemetry rings")
        .accessibilityElement(children: .ignore)
        .accessibilityLabel(markAction?.title ?? "Mark a problem")
        .accessibilityValue(field.line ?? "")
        .accessibilityAddTraits(.isButton)
    }
}

/// Pending mark category & note banner revealed only AFTER `FieldMarkModel.quiet` (`2.0 s`) elapses (#882).
struct FieldMarkPendingBanner: View {
    let model: AppModel
    let pending: FieldMarkModel.Pending
    @State private var category = ""
    @State private var note = ""
    @Environment(\.colorScheme) private var scheme
    @Environment(\.quickPicture) private var picture

    private var empty: Bool {
        category.isEmpty && note.trimmingCharacters(in: .whitespaces).isEmpty
    }

    private func save(_ field: FieldMarkModel) {
        guard !empty else { return }
        field.annotate(category: category, note: note) { err in
            if err == nil { category = ""; note = "" }
        }
    }

    var body: some View {
        let field = model.field!
        VStack(alignment: .leading, spacing: 6) {
            HStack {
                Text("What happened? (\(pending.run))")
                    .font(.system(size: 12, weight: .semibold))
                Spacer()
                if let left = field.remaining {
                    Text("\(Int(left / 60) + 1) min left")
                        .font(.system(size: 10.5))
                        .monospacedDigit()
                        .foregroundStyle(.secondary)
                }
            }
            LazyVGrid(columns: Array(repeating: GridItem(.flexible(), spacing: 6), count: 4), spacing: 4) {
                ForEach(FieldMark.categories, id: \.self) { c in
                    QuickChip(title: c.capitalized, chosen: category == c) {
                        category = (category == c) ? "" : c
                    }
                }
            }
            HStack(spacing: 6) {
                Group {
                    if picture {
                        Text("In a few words")
                            .foregroundStyle(.tertiary)
                            .frame(maxWidth: .infinity, alignment: .leading)
                    } else {
                        TextField("In a few words", text: $note)
                            .textFieldStyle(.plain)
                            .onSubmit { save(field) }
                    }
                }
                .font(.system(size: 12))
                .padding(.horizontal, 12)
                .frame(minHeight: 34)
                .background(Capsule().fill(QuickStyle.well(scheme)))

                QuickChip(title: "", symbol: "trash") {
                    field.dismiss(); category = ""; note = ""
                }
                .accessibilityLabel("Discard the mark's note")
                .help("Discard")

                QuickChip(title: "Save", prominent: true) { save(field) }
                    .disabled(empty)
                    .opacity(empty ? 0.42 : 1)
            }
        }
        .padding(.horizontal, 12)
        .padding(.vertical, 9)
        .quickTileGlass(id: "banner.field-mark", radius: 18, tint: Color.orange.opacity(0.22), interactive: false)
    }
}

// MARK: Individual Tile Renderers

private func quickControlGlassTint(_ control: QuickControl, size: TileSize) -> Color? {
    switch control.glassTone(size: size) {
    case .neutral: return nil
    case .selected: return Color.accentColor.opacity(0.22)
    case .active: return Color.accentColor.opacity(0.36)
    case .problem: return Color.orange.opacity(0.28)
    }
}

private struct CockpitControlTileView: View {
    let model: AppModel
    let definition: TileDefinition
    let controlID: String
    let size: TileSize
    @Environment(\.colorScheme) private var scheme

    var body: some View {
        let tileID = "tile.\(definition.id)"
        if let control = model.tileQuickControl(controlID) {
            let glassTint = quickControlGlassTint(control, size: size)
            switch control.form {
            case .toggle(let on):
                QuickToggleTile(control: control, on: on, compact: size == .small) {
                    model.quickSetOn(control.id, $0)
                }
                .padding(.horizontal, 11)
                .padding(.vertical, 8)
                .frame(maxWidth: .infinity, maxHeight: .infinity)
                .quickTileGlass(
                    id: tileID,
                    radius: 22,
                    tint: glassTint,
                    interactive: control.enabled
                )

            case .segments(let segments, let selected):
                if size == .small {
                    Button {
                        let avail = segments.filter { $0.unavailable == nil }.map(\.id)
                        guard !avail.isEmpty else { return }
                        let next: String
                        if let i = avail.firstIndex(of: selected) {
                            next = avail[(i + 1) % avail.count]
                        } else {
                            next = avail[0]
                        }
                        model.quickSelect(control.id, next)
                    } label: {
                        VStack(alignment: .leading, spacing: 4) {
                            Image(systemName: control.symbol)
                                .font(.system(size: 14, weight: .semibold))
                                .foregroundStyle(Color.accentColor)
                            Spacer(minLength: 0)
                            Text(control.title)
                                .font(.system(size: 11.5, weight: .semibold))
                                .lineLimit(1)
                            Text(control.value)
                                .font(.system(size: 10.5, weight: .medium))
                                .foregroundStyle(.secondary)
                                .lineLimit(1)
                        }
                        .padding(11)
                        .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .leading)
                    }
                    .buttonStyle(QuickPressStyle())
                    .focusEffectDisabled()
                    .disabled(!control.enabled)
                    .opacity(control.enabled ? 1 : 0.44)
                    .quickTileGlass(
                        id: tileID,
                        radius: 22,
                        tint: glassTint,
                        interactive: control.enabled
                    )
                } else {
                    VStack(alignment: .leading, spacing: 4) {
                        HStack(spacing: 5) {
                            Image(systemName: control.symbol)
                                .font(.system(size: 10.5, weight: .semibold))
                                .foregroundStyle(.secondary)
                            Text(control.title)
                                .font(.system(size: 11, weight: .semibold))
                                .foregroundStyle(.secondary)
                            Spacer()
                            if let note = control.note {
                                Text(note)
                                    .font(.system(size: 9.5))
                                    .foregroundStyle(control.problem ? .red : .secondary)
                                    .lineLimit(1)
                            } else if !control.value.isEmpty {
                                // Segment controls whose active reading can fall outside the preset list
                                // (for example `system.lock-time` reporting "Locks after 10 min", "Never locks",
                                // or "Lock time unknown", #1056) surface that reading here when no error note overrides it.
                                Text(control.value)
                                    .font(.system(size: 10, weight: .semibold))
                                    .monospacedDigit()
                                    .foregroundStyle(.secondary)
                                    .lineLimit(1)
                            }
                        }
                        QuickSegmentCapsule(control: control, segments: segments, selected: selected) {
                            model.quickSelect(control.id, $0)
                        }
                    }
                    .padding(.horizontal, 11)
                    .padding(.vertical, 8)
                    .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .leading)
                    .quickTileGlass(id: tileID, radius: 22, tint: glassTint, interactive: control.enabled)
                }

            case .level(let scale, let value):
                if size == .small {
                    Button {
                        if control.id == QuickPanel.chargeLimitID {
                            let target = (value ?? 100) < 100 ? 100 : 80
                            model.quickSetLevel(control.id, target)
                        } else {
                            model.quickStep(control.id, by: 1)
                        }
                    } label: {
                        VStack(alignment: .leading, spacing: 4) {
                            HStack {
                                Image(systemName: control.symbol)
                                    .font(.system(size: 14, weight: .semibold))
                                    .foregroundStyle(Color.accentColor)
                                Spacer()
                                Text(control.value)
                                    .font(.system(size: 11.5, weight: .bold))
                                    .monospacedDigit()
                            }
                            Spacer(minLength: 0)
                            Text(control.title)
                                .font(.system(size: 11.5, weight: .semibold))
                                .lineLimit(2)
                        }
                        .padding(11)
                        .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .leading)
                    }
                    .buttonStyle(QuickPressStyle())
                    .focusEffectDisabled()
                    .disabled(!control.enabled)
                    .opacity(control.enabled ? 1 : 0.44)
                    .quickTileGlass(id: tileID, radius: 22, tint: glassTint, interactive: control.enabled)
                } else {
                    Group {
                        if control.confirmed {
                            QuickConfirmedLevel(model: model, control: control, scale: scale, value: value)
                        } else {
                            QuickLevelCapsule(model: model, control: control, scale: scale, value: value)
                        }
                    }
                    .padding(.horizontal, 11)
                    .padding(.vertical, 8)
                    .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .leading)
                    .quickTileGlass(id: tileID, radius: 22, tint: glassTint, interactive: control.enabled)
                }

            case .action:
                QuickMarkTile(model: model, size: size)
            }
        } else {
            // Fallback tile when a hardware capability is not published on the current machine
            // (for example True Tone without an ambient sensor or cover firmware backlight).
            HStack(spacing: 9) {
                ZStack {
                    Circle().fill(QuickStyle.well(scheme))
                    Image(systemName: definition.symbol)
                        .font(.system(size: 14, weight: .semibold))
                        .foregroundStyle(.secondary)
                }
                .frame(width: 34, height: 34)
                VStack(alignment: .leading, spacing: 1) {
                    Text(definition.title)
                        .font(.system(size: 12, weight: .semibold))
                        .lineLimit(1)
                    Text("Unavailable on this Mac")
                        .font(.system(size: 10))
                        .foregroundStyle(.secondary)
                        .lineLimit(1)
                }
                Spacer(minLength: 0)
            }
            .padding(.horizontal, 11)
            .padding(.vertical, 8)
            .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .leading)
            .opacity(0.6)
            .quickTileGlass(id: tileID, radius: 22, interactive: false)
        }
    }
}

private struct CockpitHecateControlTileView: View {
    let model: AppModel
    let size: TileSize
    @Environment(\.colorScheme) private var scheme

    var body: some View {
        let tileID = "tile.control.hecate"
        if let module = model.hecateQuickModule, let primary = module.controls.first {
            let glassTint = quickControlGlassTint(primary, size: size)
            if size == .small, case .toggle(let on) = primary.form {
                QuickToggleTile(control: primary, on: on, compact: true) {
                    model.quickSetOn(primary.id, $0)
                }
                .padding(.horizontal, 11)
                .padding(.vertical, 8)
                .frame(maxWidth: .infinity, maxHeight: .infinity)
                .quickTileGlass(
                    id: tileID,
                    radius: 22,
                    tint: glassTint,
                    interactive: primary.enabled
                )
            } else {
                HStack(spacing: 10) {
                    if case .toggle(let on) = primary.form {
                        QuickToggleTile(control: primary, on: on, compact: true) {
                            model.quickSetOn(primary.id, $0)
                        }
                    }
                    if model.hecate.pairingPending {
                        QuickHecatePinRow(model: model)
                    } else if module.controls.count > 1,
                              case .segments(let segs, let sel) = module.controls[1].form {
                        QuickSegmentCapsule(control: module.controls[1], segments: segs, selected: sel, height: 34) {
                            model.quickSelect(module.controls[1].id, $0)
                        }
                        .frame(maxWidth: 156)
                    }
                }
                .padding(.horizontal, 11)
                .padding(.vertical, 8)
                .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .leading)
                .quickTileGlass(
                    id: tileID,
                    radius: 22,
                    tint: glassTint,
                    interactive: primary.enabled
                )
            }
        } else {
            HStack(spacing: 9) {
                ZStack {
                    Circle().fill(QuickStyle.well(scheme))
                    Image(systemName: "ipad.landscape")
                        .font(.system(size: 14, weight: .semibold))
                        .foregroundStyle(.secondary)
                }
                .frame(width: 34, height: 34)
                VStack(alignment: .leading, spacing: 1) {
                    Text("iPad Display")
                        .font(.system(size: 12, weight: .semibold))
                    Text("Hecate not installed")
                        .font(.system(size: 10))
                        .foregroundStyle(.secondary)
                }
                Spacer(minLength: 0)
            }
            .padding(.horizontal, 11)
            .padding(.vertical, 8)
            .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .leading)
            .opacity(0.6)
            .quickTileGlass(id: tileID, radius: 22, interactive: false)
        }
    }
}

private struct CockpitStatusReadoutTileView: View {
    let model: AppModel
    let definition: TileDefinition
    let primaryStatusID: String
    let settingID: String?
    let targetPaneRawValue: String
    let size: TileSize
    let openPane: @MainActor (AcePane) -> Void
    @Environment(\.colorScheme) private var scheme

    private var statusValueText: String {
        if definition.id == "control.speaker-safety" {
            return "DSP Protected (-20 dBFS test)"
        }
        if let item = model.status?.item(primaryStatusID), item.available {
            return item.display
        }
        if let sid = settingID, let s = model.state(sid) {
            return s.value?.description ?? "Default"
        }
        return "Ready"
    }

    var body: some View {
        Button {
            if let sid = settingID {
                if ActionCatalog.descriptor(sid) != nil {
                    model.perform(sid)
                    return
                }
                if sid == "keyboard.function-keys", let s = model.state(sid), model.isEnabled(s) {
                    let next = model.choiceID(s) == "standard" ? "special" : "standard"
                    model.setLatest(sid, .choice(next))
                    return
                }
            }
            if let pane = AcePane(rawValue: targetPaneRawValue) {
                openPane(pane)
            }
        } label: {
            HStack(spacing: 9) {
                ZStack {
                    Circle().fill(QuickStyle.well(scheme))
                    Image(systemName: definition.symbol)
                        .font(.system(size: 14.5, weight: .semibold))
                        .foregroundStyle(Color.accentColor)
                }
                .frame(width: 36, height: 36)
                VStack(alignment: .leading, spacing: 1) {
                    Text(definition.title)
                        .font(.system(size: 12, weight: .semibold))
                        .lineLimit(1)
                    Text(statusValueText)
                        .font(.system(size: 10.5))
                        .monospacedDigit()
                        .foregroundStyle(.secondary)
                        .lineLimit(2)
                }
                Spacer(minLength: 0)
            }
            .padding(.horizontal, 11)
            .padding(.vertical, 8)
            .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .leading)
            .contentShape(Rectangle())
        }
        .buttonStyle(QuickPressStyle())
        .focusEffectDisabled()
        .quickTileGlass(id: "tile.\(definition.id)", radius: 22, interactive: true)
    }
}

private struct CockpitLauncherTileView: View {
    let definition: TileDefinition
    let paneRawValue: String
    let openSettings: @MainActor () -> Void
    let openDisplayTest: @MainActor () -> Void
    let openPane: @MainActor (AcePane) -> Void
    @Environment(\.colorScheme) private var scheme

    var body: some View {
        Button {
            if paneRawValue == "displayTest" {
                openDisplayTest()
            } else if let pane = AcePane(rawValue: paneRawValue) {
                openPane(pane)
            } else {
                openSettings()
            }
        } label: {
            HStack(spacing: 9) {
                ZStack {
                    Circle().fill(QuickStyle.fill)
                    Image(systemName: definition.symbol)
                        .font(.system(size: 14, weight: .semibold))
                        .foregroundStyle(.white)
                }
                .frame(width: 36, height: 36)
                VStack(alignment: .leading, spacing: 1) {
                    Text(definition.title)
                        .font(.system(size: 12, weight: .semibold))
                        .lineLimit(1)
                    Text("Open")
                        .font(.system(size: 10.5))
                        .foregroundStyle(.secondary)
                }
                Spacer(minLength: 0)
            }
            .padding(.horizontal, 11)
            .padding(.vertical, 8)
            .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .leading)
            .contentShape(Rectangle())
        }
        .buttonStyle(QuickPressStyle())
        .focusEffectDisabled()
        .quickTileGlass(id: "tile.\(definition.id)", radius: 22, interactive: true)
    }
}

// MARK: 2D Dense Grid SwiftUI Layout

/// Places packed `1×1`, `2×1`, `2×2`, and `4×2` tiles at exact coordinates computed by `TileGridPacker`.
struct CockpitTileGridLayout: Layout {
    let packed: TileGridPackResult
    let unitHeight: CGFloat
    let spacing: CGFloat

    func sizeThatFits(proposal: ProposedViewSize, subviews: Subviews, cache: inout ()) -> CGSize {
        let width = proposal.width ?? QuickStyle.width - 28
        guard packed.rowCount > 0 else {
            return CGSize(width: width, height: 0)
        }
        let totalHeight = CGFloat(packed.rowCount) * unitHeight + CGFloat(max(0, packed.rowCount - 1)) * spacing
        return CGSize(width: width, height: totalHeight)
    }

    func placeSubviews(in bounds: CGRect, proposal: ProposedViewSize, subviews: Subviews, cache: inout ()) {
        let cols = max(1, packed.columns)
        let cellWidth = max(20, (bounds.width - CGFloat(cols - 1) * spacing) / CGFloat(cols))
        let count = min(subviews.count, packed.placements.count)

        for i in 0..<count {
            let p = packed.placements[i]
            let w = CGFloat(p.columnSpan) * cellWidth + CGFloat(p.columnSpan - 1) * spacing
            let h = CGFloat(p.rowSpan) * unitHeight + CGFloat(p.rowSpan - 1) * spacing
            let x = bounds.minX + CGFloat(p.column) * (cellWidth + spacing)
            let y = bounds.minY + CGFloat(p.row) * (unitHeight + spacing)
            subviews[i].place(
                at: CGPoint(x: x, y: y),
                anchor: .topLeading,
                proposal: ProposedViewSize(width: w, height: h)
            )
        }
    }
}

// MARK: QuickPanelView

struct QuickPanelView: View {
    let model: AppModel
    var viewer = "menu"
    var floating = false
    var isVisible = true
    var maxHeight: CGFloat = 900
    var maxWidth: CGFloat = 1400
    var openSettings: @MainActor () -> Void = {}
    var openDisplayTest: @MainActor () -> Void = {}
    var openPane: @MainActor (AcePane) -> Void = { _ in }
    var promoteToFloating: @MainActor (PanelExpansionMode) -> Void = { _ in }
    var close: @MainActor () -> Void = {}
    var geometryChanged: @MainActor (QuickPanelGeometry) -> Void = { _ in }

    /// Optional explicit column override used by `DevHooks.drawPanel` (`1`, `2`, `3`).
    var columns: Int? = nil

    @State private var showingGallery = false
    @Namespace private var glassNamespace
    @Environment(\.colorScheme) private var scheme
    @Environment(\.quickPicture) private var picture

    private var effectiveMode: PanelExpansionMode {
        if let columns {
            if columns >= 3 { return .fullScreen }
            if columns == 2 { return .expanded }
            return .compact
        }
        if !floating { return .compact }
        return model.tileLayout.expansionMode
    }

    private var gridColumns: Int { effectiveMode.columns }

    private var targetPanelWidth: CGFloat {
        switch effectiveMode {
        case .compact:
            return min(maxWidth, QuickStyle.width)
        case .expanded:
            return min(maxWidth, QuickStyle.expandedWidth)
        case .fullScreen:
            return columns != nil ? min(maxWidth, 1180) : maxWidth
        }
    }

    private func unitHeight(for rowCount: Int) -> CGFloat {
        guard effectiveMode == .fullScreen, columns == nil, rowCount > 0 else {
            return 78
        }
        let chromeAllowance: CGFloat = model.tileLayout.isCustomizing ? 218 : 118
        let usable = max(320, maxHeight - chromeAllowance)
        let candidate = (usable - CGFloat(max(0, rowCount - 1)) * 10) / CGFloat(rowCount)
        return min(108, max(78, candidate.rounded(.down)))
    }

    private func selectExpansion(_ target: PanelExpansionMode) {
        if !floating && target != .compact {
            promoteToFloating(target)
        } else {
            withAnimation(QuickStyle.spring) {
                model.tileLayout.setExpansionMode(target)
            }
        }
    }

    @ViewBuilder
    private func renderTile(_ placed: PlacedTile) -> some View {
        let renderedSize: TileSize = (gridColumns < 4 && placed.size == .large) ? .medium : placed.size
        if let def = TileCatalog.definition(for: placed.id) {
            switch def.kind {
            case .telemetry(let family):
                switch family {
                case .powerSplit:
                    StackedPowerGraphView(data: CockpitTelemetryExtractor.powerSplit(from: model), size: renderedSize)
                case .standby:
                    StandbySummaryTileView(data: CockpitTelemetryExtractor.standby(from: model), size: renderedSize)
                case .cpuClusters:
                    DualClusterSparklineView(data: CockpitTelemetryExtractor.cpuClusters(from: model), size: renderedSize)
                case .gpuVrr:
                    GpuVrrGraphView(data: CockpitTelemetryExtractor.gpuVrr(from: model), size: renderedSize)
                case .thermalsFan:
                    ThermalHeadroomGraphView(data: CockpitTelemetryExtractor.thermalsFan(from: model), size: renderedSize)
                case .networkLinks:
                    NetworkLinkTileView(data: CockpitTelemetryExtractor.networkLinks(from: model), size: renderedSize)
                case .hecateStream:
                    HecateStreamTileView(model: model, data: CockpitTelemetryExtractor.hecateStream(from: model), size: renderedSize)
                }
            case .quickControl(let controlID):
                CockpitControlTileView(model: model, definition: def, controlID: controlID, size: renderedSize)
            case .hecateControl:
                CockpitHecateControlTileView(model: model, size: renderedSize)
            case .statusReadout(let statusID, let settingID, let paneRaw):
                CockpitStatusReadoutTileView(
                    model: model,
                    definition: def,
                    primaryStatusID: statusID,
                    settingID: settingID,
                    targetPaneRawValue: paneRaw,
                    size: renderedSize,
                    openPane: { pane in openPane(pane) }
                )
            case .fieldMark:
                QuickMarkTile(model: model, size: renderedSize)
            case .paneLauncher(let paneRaw):
                CockpitLauncherTileView(
                    definition: def,
                    paneRawValue: paneRaw,
                    openSettings: openSettings,
                    openDisplayTest: openDisplayTest,
                    openPane: { pane in openPane(pane) }
                )
            }
        }
    }

    var body: some View {
        let active = isVisible && !model.screenAsleep && !model.field.inQuietWindow
        let tiles = model.tileLayout.tiles
        let packed = TileGridPacker.pack(tiles, columns: gridColumns)
        let rowUnit = unitHeight(for: packed.rowCount)
        let isFullCockpit = effectiveMode == .fullScreen && columns == nil
        let panelWidth = targetPanelWidth

        let materialStyle = model.tileLayout.materialStyle

        GlassEffectContainer(spacing: 10) {
            ZStack {
                VStack(alignment: .leading, spacing: 10) {
                    // Header toolbar: Floating Brand Capsule + Material Switcher + Customize + Expansion + Close
                    HStack(spacing: 6) {
                        HStack(spacing: 7) {
                            Image(systemName: "dial.medium.fill")
                                .font(.system(size: 13.5, weight: .semibold))
                                .foregroundStyle(.white)
                                .frame(width: 26, height: 26)
                                .background(Circle().fill(QuickStyle.fill))
                                .accessibilityHidden(true)

                            VStack(alignment: .leading, spacing: 0) {
                                HStack(spacing: 5) {
                                    Text(effectiveMode == .fullScreen ? "BigSurf Hardware Cockpit" : "BigSurf")
                                        .font(.system(size: 13.5, weight: .bold))
                                        .lineLimit(1)
                                    if let preset = model.tileLayout.activePreset, effectiveMode != .compact {
                                        TelemetryPillBadge(text: preset.title, color: .accentColor)
                                    }
                                }
                                if !model.statusSummary.isEmpty {
                                    Text(model.statusSummary)
                                        .font(.system(size: 10))
                                        .monospacedDigit()
                                        .foregroundStyle(.secondary)
                                        .lineLimit(1)
                                }
                            }
                        }
                        .padding(.leading, materialStyle.usesLiquidGlass ? 5 : 0)
                        .padding(.trailing, materialStyle.usesLiquidGlass ? 11 : 0)
                        .padding(.vertical, materialStyle.usesLiquidGlass ? 4 : 0)
                        .quickCapsuleGlass(
                            id: "header.brand",
                            active: false,
                            interactive: false,
                            frostedTransparent: true
                        )

                        Spacer(minLength: 4)

                        MaterialStyleSwitcherPill(
                            model: model,
                            compactLabels: effectiveMode == .compact,
                            glassID: "header.material"
                        )

                        // Customize toggle
                        QuickChip(
                            title: effectiveMode == .compact ? "" : (model.tileLayout.isCustomizing ? "Done" : "Customize"),
                            symbol: "slider.horizontal.2.square.on.square",
                            chosen: model.tileLayout.isCustomizing,
                            glassID: "header.customize"
                        ) {
                            withAnimation(QuickStyle.spring) {
                                model.tileLayout.isCustomizing.toggle()
                                if !model.tileLayout.isCustomizing {
                                    showingGallery = false
                                }
                            }
                        }
                        .help("Customize tiles, sizes, material, presets & menu-bar pills")
                        .accessibilityLabel("Customize tiles")

                        // Elastic Expansion / Full-Screen Cockpit switcher
                        if effectiveMode == .compact {
                            QuickChip(title: "", symbol: "rectangle.split.2x2", glassID: "header.expand") {
                                selectExpansion(.expanded)
                            }
                            .help("Expand to 4-column dashboard")
                            .accessibilityLabel("Expand panel")

                            QuickChip(title: "", symbol: "arrow.up.left.and.arrow.down.right", glassID: "header.cockpit") {
                                selectExpansion(.fullScreen)
                            }
                            .help("Maximize to Full-Screen Hardware Cockpit")
                            .accessibilityLabel("Full-Screen Hardware Cockpit")
                        } else {
                            ForEach(PanelExpansionMode.allCases, id: \.self) { mode in
                                QuickChip(
                                    title: effectiveMode == .fullScreen ? mode.title : "",
                                    symbol: mode.symbol,
                                    chosen: effectiveMode == mode,
                                    glassID: "header.mode.\(mode.rawValue)"
                                ) {
                                    selectExpansion(mode)
                                }
                                .help(mode.title)
                                .accessibilityLabel(mode.title)
                            }
                        }

                        if floating {
                            QuickChip(title: "", symbol: "xmark", glassID: "header.close", action: close)
                                .accessibilityLabel("Close")
                                .help("Close")
                        }
                    }
                    .frame(minHeight: 36)

                    if model.connection != .connected {
                        let connectionFailed: Bool = {
                            if case .failed = model.connection { return true }
                            return false
                        }()
                        ConnectionBanner(model: model)
                            .font(.system(size: 12, weight: .medium))
                            .padding(.horizontal, 12)
                            .frame(maxWidth: .infinity, minHeight: 38, alignment: .leading)
                            .quickTileGlass(
                                id: "banner.connection",
                                radius: 14,
                                tint: connectionFailed ? Color.orange.opacity(0.28) : nil,
                                interactive: false
                            )
                    }

                    if model.tileLayout.isCustomizing {
                        CustomizeToolbarDeck(
                            model: model,
                            openGallery: { withAnimation(QuickStyle.spring) { showingGallery = true } },
                            onSelectPreset: { preset in
                                withAnimation(QuickStyle.spring) {
                                    model.tileLayout.applyPreset(preset, updateExpansion: floating)
                                }
                                if !floating && preset == .fullHardwareCockpit {
                                    promoteToFloating(.fullScreen)
                                }
                            }
                        )
                    }

                    if let pending = model.field.shown {
                        FieldMarkPendingBanner(model: model, pending: pending)
                    }

                    // Packed 2D tile grid (scrolls smoothly when taller than available viewport)
                    let gridHeight = CGFloat(packed.rowCount) * rowUnit + CGFloat(max(0, packed.rowCount - 1)) * 10
                    let availableBodyHeight = max(
                        180,
                        maxHeight - (model.tileLayout.isCustomizing ? 218 : 115) - (model.field.shown != nil ? 130 : 0)
                    )

                    if columns != nil || gridHeight <= availableBodyHeight {
                        CockpitTileGridLayout(packed: packed, unitHeight: rowUnit, spacing: 10) {
                            ForEach(Array(tiles.enumerated()), id: \.element.id) { idx, placed in
                                CustomizableTileContainer(
                                    model: model,
                                    tile: placed,
                                    index: idx,
                                    totalCount: tiles.count
                                ) {
                                    renderTile(placed)
                                }
                            }
                        }
                    } else {
                        ScrollView(.vertical, showsIndicators: false) {
                            CockpitTileGridLayout(packed: packed, unitHeight: rowUnit, spacing: 10) {
                                ForEach(Array(tiles.enumerated()), id: \.element.id) { idx, placed in
                                    CustomizableTileContainer(
                                        model: model,
                                        tile: placed,
                                        index: idx,
                                        totalCount: tiles.count
                                    ) {
                                        renderTile(placed)
                                    }
                                }
                            }
                        }
                        // An explicit `height:` is required here because `NSHostingView.fittingSize` queries
                        // the root view with an unspecified vertical proposal, collapsing a `maxHeight:`-only
                        // `ScrollView` (#1053).
                        .frame(height: min(gridHeight, availableBodyHeight))
                    }

                    if isFullCockpit {
                        Spacer(minLength: 0)
                    }

                    // Footer actions: floating Liquid Glass capsules over the clear desktop backdrop
                    HStack(spacing: 8) {
                        QuickChip(
                            title: "Settings…",
                            symbol: "gearshape.fill",
                            glassID: "footer.settings",
                            action: openSettings
                        )
                        .help("Open the BigSurf Ace settings window")

                        QuickChip(
                            title: "Display Test",
                            symbol: "sun.max.fill",
                            glassID: "footer.display-test",
                            action: openDisplayTest
                        )

                        if model.tileLayout.isCustomizing {
                            QuickChip(
                                title: "Add Tile…",
                                symbol: "plus",
                                prominent: true,
                                glassID: "footer.add-tile"
                            ) {
                                withAnimation(QuickStyle.spring) { showingGallery = true }
                            }
                        }
                        Spacer()
                        if !picture {
                            QuickChip(title: "", symbol: "power", glassID: "footer.quit") {
                                NSApp.terminate(nil)
                            }
                            .accessibilityLabel("Quit BigSurf Ace")
                            .help("Quit BigSurf Ace")
                        }
                    }
                }
                .padding(14)
                .frame(width: panelWidth)
                .frame(minHeight: isFullCockpit ? maxHeight : nil, maxHeight: isFullCockpit ? maxHeight : nil, alignment: .top)

                if showingGallery {
                    Color.black.opacity(scheme == .dark ? 0.45 : 0.22)
                        .ignoresSafeArea()
                        .onTapGesture {
                            withAnimation(QuickStyle.spring) { showingGallery = false }
                        }
                    TileGallerySheet(model: model) {
                        withAnimation(QuickStyle.spring) { showingGallery = false }
                    }
                    .padding(14)
                    .frame(maxWidth: min(panelWidth - 8, 756))
                    .transition(.opacity.combined(with: .scale(scale: 0.96)))
                }
            }
        }
        .environment(\.quickGlass, QuickGlassContext(style: materialStyle, namespace: glassNamespace))
        .onGeometryChange(for: QuickPanelGeometry.self) {
            QuickPanelGeometry(size: $0.size, mode: effectiveMode)
        } action: {
            geometryChanged($0)
        }
        .onAppear { model.showStatus(viewer, active, interval: StatusWatch.cockpitInterval) }
        .onChange(of: active) { _, updated in
            model.showStatus(viewer, updated, interval: StatusWatch.cockpitInterval)
        }
        .onDisappear { model.showStatus(viewer, false) }
        // Polls live macOS and Hecate controls only while onscreen, lit, and outside the 2 s mark window (#1041, #882).
        .task(id: active) {
            guard active else { return }
            while !Task.isCancelled {
                model.refreshSystem()
                model.refreshHecate()
                try? await Task.sleep(for: .seconds(QuickStyle.systemPoll))
            }
        }
    }
}
