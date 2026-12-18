// SPDX-License-Identifier: BSD-3-Clause
// Controller pane for BigSurf Ace: manages Nintendo Switch 2 Pro Controller
// pairing, connection state, live HID gamepad testing, and live-applied
// customization (face button layout, stick deadzone, GL/GR back paddles,
// where Capture, Home and C go, macOS's Home action, and connection policy).
import SwiftUI

struct ControllerSections: View {
    let model: AppModel
    @State private var statusMonitor = Switch2StatusMonitor()
    @State private var gamepad = GamepadMonitor()
    @State private var liveDeadzone: Int?
    @State private var homePrefs = GameControllerHomePrefs()

    private var effectiveLayout: String {
        if let s = model.state(Switch2Settings.layoutID), case .choice(let v)? = s.value { return v }
        return statusMonitor.status.layout ?? Switch2Settings.defaultLayout
    }

    private var effectiveDeadzone: Int {
        if let liveDeadzone { return liveDeadzone }
        if let s = model.state(Switch2Settings.deadzoneID), case .integer(let v)? = s.value { return v }
        return statusMonitor.status.deadzone ?? Switch2Settings.defaultDeadzone
    }

    private var effectiveGL: String {
        if let s = model.state(Switch2Settings.glMappingID), case .choice(let v)? = s.value { return v }
        return statusMonitor.status.glMapping ?? Switch2Settings.defaultPaddleMapping
    }

    private var effectiveGR: String {
        if let s = model.state(Switch2Settings.grMappingID), case .choice(let v)? = s.value { return v }
        return statusMonitor.status.grMapping ?? Switch2Settings.defaultPaddleMapping
    }

    var body: some View {
        Section {
            HeroStatusCard(model: model, monitor: statusMonitor)
                .onAppear {
                    statusMonitor.start()
                    gamepad.start()
                    homePrefs.reload()
                    model.refreshActions()
                }
                .onDisappear {
                    statusMonitor.stop()
                    gamepad.stop()
                    liveDeadzone = nil
                }
        }
        .listRowInsets(EdgeInsets(top: 10, leading: 12, bottom: 10, trailing: 12))

        Section {
            GamepadTesterCard(
                gamepad: gamepad,
                layout: effectiveLayout,
                deadzonePercent: effectiveDeadzone,
                glMapping: effectiveGL,
                grMapping: effectiveGR,
                aceHeld: ControllerButtons.shared.held
            )
        } header: {
            Text("Live Gamepad Tester")
        } footer: {
            Text("Reads live HID reports directly from BigSurf Switch 2 Pro Controller while this pane is open. "
                 + "The translucent ring inside each stick well previews your deadzone radius.")
                .font(.caption)
        }

        Section {
            if let s = model.state(Switch2Settings.layoutID) {
                VStack(alignment: .leading, spacing: 4) {
                    Picker("Face button layout",
                           selection: Binding(get: { effectiveLayout },
                                              set: { model.set(Switch2Settings.layoutID, .choice($0)) })) {
                        ForEach(Switch2Settings.layouts, id: \.id) { choice in
                            Text(choice.title).tag(choice.id)
                        }
                    }
                    .pickerStyle(.segmented)
                    .disabled(!model.isEnabled(s))
                    Text(effectiveLayout == "nintendo"
                         ? "Nintendo label mapping: keeps printed A/B/X/Y labels matching Switch muscle memory."
                         : "Xbox positional mapping: maps bottom/right/left/top to standard macOS & game A/B/X/Y positions.")
                        .font(.caption)
                        .foregroundStyle(.secondary)
                    NoteLine(model: model, state: s)
                }
            }

            if model.state(Switch2Settings.deadzoneID) != nil {
                StepSlider(
                    model: model,
                    id: Switch2Settings.deadzoneID,
                    title: "Analog stick deadzone",
                    scale: { SliderScale($0) },
                    low: "0%",
                    high: "25%",
                    text: { _, v in "\(v)%" },
                    unset: "\(Switch2Settings.defaultDeadzone)%",
                    moved: { liveDeadzone = $0 }
                )
            }

            if let s = model.state(Switch2Settings.glMappingID) {
                SettingControl(model: model, state: s, title: "GL back paddle")
            }
            if let s = model.state(Switch2Settings.grMappingID) {
                SettingControl(model: model, state: s, title: "GR back paddle")
            }
        } header: {
            Text("Customization")
        } footer: {
            Text("All changes apply immediately to the connected controller without re-pairing.")
                .font(.caption)
        }

        ButtonsSection(model: model, status: statusMonitor.status, home: homePrefs)

        Section {
            if let s = model.state(Switch2Settings.connectionModeID) {
                SettingControl(model: model, state: s, title: "Connection policy")
            }
        } header: {
            Text("Pairing & Connection Policy")
        } footer: {
            Text("BigSurf never grabs unpaired controllers outside an explicit pairing window started from Ace.")
                .font(.caption)
        }

        OtherSettings(model: model, pane: .controller)
    }
}

// MARK: - Buttons

/// Where Capture, Home and C go (bigsurf-switch2's routes), the Ace action of a button
/// routed to Ace, and what macOS does with a Home press that reaches it as the Xbox Guide.
private struct ButtonsSection: View {
    let model: AppModel
    let status: Switch2StatusSnapshot
    let home: GameControllerHomePrefs

    /// The stored route, else the one the daemon reports, else the default.
    private func route(_ b: Switch2Button) -> String {
        if case .choice(let v)? = model.state(b.routeID)?.value, b.routeValues.contains(v) { return v }
        let reported = [status.captureRoute, status.homeRoute, status.cRoute][b.rawValue]
        return reported.flatMap { b.routeValues.contains($0) ? $0 : nil } ?? b.defaultRoute
    }

    private func action(_ b: Switch2Button) -> GestureAction {
        if case .action(let a)? = model.state(b.actionID)?.value, let a = Switch2Settings.aceAction(a) { return a }
        return b.defaultAction
    }

    var body: some View {
        Section {
            ForEach(Switch2Button.allCases) { b in
                if let s = model.state(b.routeID) {
                    VStack(alignment: .leading, spacing: 4) {
                        Picker("\(b.title) button", selection: Binding(get: { route(b) }, set: { model.set(b.routeID, .choice($0)) })) {
                            ForEach(b.routes, id: \.id) { Text($0.title).tag($0.id) }
                        }
                        .disabled(!model.isEnabled(s))
                        NoteLine(model: model, state: s)
                        if route(b) == "ace", let a = model.state(b.actionID) {
                            LabeledContent("\(b.title) action") {
                                ActionButton(action: action(b), edge: nil, layout: model.layout,
                                             only: Switch2Settings.aceActionTypes) { model.set(b.actionID, .action($0)) }
                                    .disabled(!model.isEnabled(a))
                            }
                            NoteLine(model: model, state: a)
                        }
                        if b == .home && route(b) == "pad" { macOSHome }
                    }
                }
            }
        } header: {
            Text("Buttons")
        } footer: {
            Text("A button on BigSurf Ace action or Nothing never reaches games. Screenshots go where macOS saves its own.")
                .font(.caption)
        }
    }

    @ViewBuilder private var macOSHome: some View {
        LabeledContent("When Home goes to the pad, macOS opens:") {
            Menu(home.title) {
                ForEach(GameControllerHome.choices, id: \.id) { c in Button(c.title) { home.setAction(c.id) } }
                Divider()
                Button("Other App…") { if let bundle = Apps.choose() { home.setAction(bundle) } }
            }
            .fixedSize()
            .disabled(home.shortcutsOff)
        }
        Toggle("Turn off macOS controller shortcuts",
               isOn: Binding(get: { home.shortcutsOff }, set: { home.setShortcutsOff($0) }))
        Text(GameControllerHome.shortcutsNote).font(.caption).foregroundStyle(.secondary)
    }
}

// MARK: - Hero Status Card

private struct HeroStatusCard: View {
    let model: AppModel
    let monitor: Switch2StatusMonitor
    @State private var pulse = false

    private var status: Switch2StatusSnapshot { monitor.status }

    private var tintColor: Color {
        guard status.running else { return .secondary }
        switch status.state {
        case .idle: return .secondary
        case .pairing: return .accentColor
        case .connecting: return .orange
        case .connected: return .green
        }
    }

    private func actionDescriptor(_ id: String) -> ActionDescriptor? {
        model.actions.first { $0.id == id }
    }

    private func canPerform(_ id: String) -> Bool {
        guard let a = actionDescriptor(id) else { return false }
        return model.isEnabled(a)
    }

    private func runAction(_ id: String) {
        model.perform(id) { _ in
            monitor.refresh()
        }
    }

    private var latestActionError: String? {
        for id in ActionCatalog.switch2Commands.keys.sorted() {
            if let result = model.actionResults[id], result != "Done" {
                return result
            }
        }
        return nil
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 12) {
            HStack(alignment: .center, spacing: 14) {
                ZStack {
                    if status.running && status.state == .pairing {
                        Circle()
                            .stroke(Color.accentColor.opacity(pulse ? 0.12 : 0.45), lineWidth: 3)
                            .frame(width: pulse ? 58 : 48, height: pulse ? 58 : 48)
                            .animation(.easeInOut(duration: 1.1).repeatForever(autoreverses: true), value: pulse)
                    }
                    Circle()
                        .fill(tintColor.opacity(status.running && status.state != .idle ? 0.16 : 0.10))
                        .frame(width: 48, height: 48)
                        .overlay(
                            Circle()
                                .strokeBorder(tintColor.opacity(0.35), lineWidth: 1)
                        )
                    Image(systemName: "gamecontroller.fill")
                        .font(.system(size: 22, weight: .medium))
                        .foregroundStyle(status.running && status.state != .idle ? tintColor : .secondary)
                }
                .frame(width: 58, height: 58)

                VStack(alignment: .leading, spacing: 4) {
                    HStack(spacing: 8) {
                        Text(status.displayName)
                            .font(.headline)
                        StateBadgePill(text: status.stateBadge, tint: tintColor, active: status.running && status.state != .idle)
                    }

                    Text(subtitleLine)
                        .font(.callout)
                        .foregroundStyle(.secondary)
                        .fixedSize(horizontal: false, vertical: true)

                    if let meta = metadataLine {
                        Text(meta)
                            .font(.caption.monospaced())
                            .foregroundStyle(.tertiary)
                    }
                }

                Spacer(minLength: 8)

                actionButtons
            }

            if status.running && status.state == .pairing {
                VStack(alignment: .leading, spacing: 4) {
                    GeometryReader { g in
                        ZStack(alignment: .leading) {
                            Capsule().fill(Color.accentColor.opacity(0.15))
                            Capsule()
                                .fill(Color.accentColor)
                                .frame(width: max(4, g.size.width * monitor.pairingProgress))
                                .animation(.linear(duration: 0.35), value: monitor.pairingProgress)
                        }
                    }
                    .frame(height: 6)
                    HStack {
                        Text("Press and hold the Sync button on the top edge of the controller.")
                            .font(.caption)
                            .foregroundStyle(.secondary)
                        Spacer()
                        Text("\(status.pairingRemainingSec)s remaining")
                            .font(.caption.monospacedDigit())
                            .foregroundStyle(.secondary)
                    }
                }
            }

            if let error = latestActionError {
                Label(error, systemImage: "exclamationmark.triangle.fill")
                    .font(.caption)
                    .foregroundStyle(.red)
            }
        }
        .padding(14)
        .background(
            RoundedRectangle(cornerRadius: 12, style: .continuous)
                .fill(tintColor.opacity(status.running && status.state != .idle ? 0.06 : 0.03))
                .overlay(
                    RoundedRectangle(cornerRadius: 12, style: .continuous)
                        .strokeBorder(tintColor.opacity(status.running && status.state != .idle ? 0.24 : 0.14), lineWidth: 1)
                )
        )
        .onAppear { pulse = true }
        .onChange(of: status.state) { _, next in
            pulse = (next == .pairing)
        }
    }

    @ViewBuilder
    private var actionButtons: some View {
        HStack(spacing: 8) {
            if !status.running {
                Button("Pair New Controller") { runAction(ActionCatalog.switch2Pair) }
                    .buttonStyle(.borderedProminent)
                    .disabled(true)
            } else {
                switch status.state {
                case .idle:
                    if status.hasRemembered {
                        Button("Forget") { runAction(ActionCatalog.switch2Forget) }
                            .disabled(!canPerform(ActionCatalog.switch2Forget))
                        Button("Connect") { runAction(ActionCatalog.switch2Connect) }
                            .disabled(!canPerform(ActionCatalog.switch2Connect))
                    }
                    Button("Pair New Controller") { runAction(ActionCatalog.switch2Pair) }
                        .buttonStyle(.borderedProminent)
                        .disabled(!canPerform(ActionCatalog.switch2Pair))

                case .pairing, .connecting:
                    Button("Cancel") { runAction(ActionCatalog.switch2Cancel) }
                        .disabled(!canPerform(ActionCatalog.switch2Cancel))

                case .connected:
                    Button("Forget") { runAction(ActionCatalog.switch2Forget) }
                        .disabled(!canPerform(ActionCatalog.switch2Forget))
                    Button("Disconnect") { runAction(ActionCatalog.switch2Disconnect) }
                        .disabled(!canPerform(ActionCatalog.switch2Disconnect))
                }
            }
        }
    }

    private var subtitleLine: String {
        guard status.running else {
            return Switch2Settings.notRunning
        }
        switch status.state {
        case .idle:
            if status.hasRemembered {
                return "Ready to reconnect to your remembered controller or pair a new one."
            }
            return "No controller paired yet. Start a pairing window to connect."
        case .pairing:
            return "Listening for a Nintendo Switch 2 Pro Controller in pairing mode…"
        case .connecting:
            return "Establishing Bluetooth LE link to the remembered controller…"
        case .connected:
            if let mode = status.inputMode {
                return "Connected and active (\(mode))."
            }
            return "Connected and publishing live gamepad input."
        }
    }

    private var metadataLine: String? {
        guard status.running else { return nil }
        var parts: [String] = []
        if status.state == .connected, let uuid = Switch2Settings.shortUUID(status.controllerUUID) {
            parts.append("UUID \(uuid)")
        } else if let rem = Switch2Settings.shortUUID(status.rememberedUUID) {
            parts.append("Remembered \(rem)")
        } else if status.hasRemembered {
            parts.append("Remembered controller saved")
        }
        return parts.isEmpty ? nil : parts.joined(separator: " · ")
    }
}

private struct StateBadgePill: View {
    let text: String
    let tint: Color
    let active: Bool

    var body: some View {
        HStack(spacing: 5) {
            Circle()
                .fill(active ? tint : Color.secondary.opacity(0.6))
                .frame(width: 6, height: 6)
            Text(text)
                .font(.caption.weight(.medium).monospacedDigit())
                .foregroundStyle(active ? tint : .secondary)
        }
        .padding(.horizontal, 8)
        .padding(.vertical, 3)
        .background(Capsule().fill(tint.opacity(active ? 0.14 : 0.08)))
    }
}

// MARK: - Interactive Live Gamepad Tester

private struct GamepadTesterCard: View {
    let gamepad: GamepadMonitor
    let layout: String
    let deadzonePercent: Int
    let glMapping: String
    let grMapping: String
    /// Buttons routed to Ace never reach the pad this card reads; their state comes from
    /// bigsurf-switch2's press word (ControllerButtons).
    let aceHeld: Set<Switch2Button>

    private var isNintendo: Bool { layout == "nintendo" }

    var body: some View {
        let s = gamepad.state
        VStack(spacing: 12) {
            HStack {
                HStack(spacing: 6) {
                    Circle()
                        .fill(gamepad.connected ? Color.green : Color.secondary.opacity(0.45))
                        .frame(width: 7, height: 7)
                    Text(gamepad.connected ? "HID Connected" : "Waiting for Controller HID")
                        .font(.caption.weight(.medium))
                        .foregroundStyle(gamepad.connected ? .primary : .secondary)
                }
                Spacer()
                Text(String(format: "L (%+.2f, %+.2f)  ·  R (%+.2f, %+.2f)", s.leftX, -s.leftY, s.rightX, -s.rightY))
                    .font(.caption.monospacedDigit())
                    .foregroundStyle(.secondary)
            }

            // Shoulder triggers (ZL / ZR) and bumpers (L / R)
            HStack(spacing: 18) {
                VStack(spacing: 5) {
                    TriggerBarView(label: "ZL", value: s.zl)
                    BumperPillView(label: "L", active: s.l)
                }
                .frame(maxWidth: 160)

                Spacer()

                VStack(spacing: 5) {
                    TriggerBarView(label: "ZR", value: s.zr)
                    BumperPillView(label: "R", active: s.r)
                }
                .frame(maxWidth: 160)
            }
            .padding(.horizontal, 12)

            // Main Pro Controller deck
            HStack(alignment: .center, spacing: 14) {
                // Left column: Left Stick + D-pad
                VStack(spacing: 12) {
                    StickWellView(
                        label: "L",
                        x: s.leftX,
                        y: s.leftY,
                        pressed: s.l3,
                        deadzoneFraction: Double(deadzonePercent) / 100.0
                    )
                    DPadView(up: s.dpadUp, down: s.dpadDown, left: s.dpadLeft, right: s.dpadRight)
                }
                .frame(maxWidth: .infinity)

                // Center cluster: Minus, Plus, Capture, Home, C
                VStack(spacing: 10) {
                    HStack(spacing: 16) {
                        SmallRoundButton(symbol: "minus", label: "Minus", active: s.minus)
                        SmallRoundButton(symbol: "plus", label: "Plus", active: s.plus)
                    }
                    HStack(spacing: 12) {
                        SmallSquareButton(symbol: "circle.inset.filled", label: "Capture", active: aceHeld.contains(.capture))
                        SmallRoundButton(symbol: "house.fill", label: "Home", active: s.home || aceHeld.contains(.home))
                    }
                    TextPillButton(label: "C", active: s.chatC || aceHeld.contains(.c))
                }
                .frame(width: 92)

                // Right column: Face Buttons Diamond + Right Stick
                VStack(spacing: 12) {
                    FaceDiamondView(
                        isNintendo: isNintendo,
                        button1: s.button1,
                        button2: s.button2,
                        button4: s.button4,
                        button5: s.button5
                    )
                    StickWellView(
                        label: "R",
                        x: s.rightX,
                        y: s.rightY,
                        pressed: s.r3,
                        deadzoneFraction: Double(deadzonePercent) / 100.0
                    )
                }
                .frame(maxWidth: .infinity)
            }
            .padding(.vertical, 6)

            // Back grip paddles (GL / GR)
            HStack(spacing: 18) {
                PaddlePillView(
                    paddle: "GL",
                    mapping: Switch2Settings.paddleShortTitle(glMapping),
                    active: s.gl
                )
                Spacer()
                PaddlePillView(
                    paddle: "GR",
                    mapping: Switch2Settings.paddleShortTitle(grMapping),
                    active: s.gr
                )
            }
            .padding(.horizontal, 12)
        }
        .padding(14)
        .background(
            RoundedRectangle(cornerRadius: 12, style: .continuous)
                .fill(Color.secondary.opacity(0.06))
                .overlay(
                    RoundedRectangle(cornerRadius: 12, style: .continuous)
                        .strokeBorder(Color.secondary.opacity(0.14), lineWidth: 1)
                )
        )
    }
}

private struct TriggerBarView: View {
    let label: String
    let value: Double

    var body: some View {
        HStack(spacing: 6) {
            Text(label)
                .font(.caption2.weight(.semibold))
                .foregroundStyle(value > 0.05 ? Color.accentColor : .secondary)
                .frame(width: 18, alignment: .leading)
            GeometryReader { g in
                ZStack(alignment: .leading) {
                    Capsule().fill(Color.secondary.opacity(0.16))
                    Capsule()
                        .fill(Color.accentColor)
                        .frame(width: max(0, min(1, value)) * g.size.width)
                }
            }
            .frame(height: 8)
        }
    }
}

private struct BumperPillView: View {
    let label: String
    let active: Bool

    var body: some View {
        Text(label)
            .font(.caption.weight(.semibold))
            .foregroundStyle(active ? Color.white : .primary)
            .frame(maxWidth: .infinity)
            .padding(.vertical, 4)
            .background(
                Capsule()
                    .fill(active ? Color.accentColor : Color.secondary.opacity(0.14))
            )
    }
}

private struct StickWellView: View {
    let label: String
    let x: Double
    let y: Double
    let pressed: Bool
    let deadzoneFraction: Double

    private let size: CGFloat = 76
    private let dotSize: CGFloat = 12

    var body: some View {
        let radius = (size - dotSize) / 2
        let dzDiameter = max(0, min(1, deadzoneFraction)) * size
        ZStack {
            Circle()
                .fill(pressed ? Color.accentColor.opacity(0.18) : Color.secondary.opacity(0.10))
                .overlay(
                    Circle()
                        .strokeBorder(pressed ? Color.accentColor : Color.secondary.opacity(0.28),
                                      lineWidth: pressed ? 2 : 1)
                )

            // Subtle crosshairs
            Path { p in
                p.move(to: CGPoint(x: size / 2, y: 6))
                p.addLine(to: CGPoint(x: size / 2, y: size - 6))
                p.move(to: CGPoint(x: 6, y: size / 2))
                p.addLine(to: CGPoint(x: size - 6, y: size / 2))
            }
            .stroke(Color.secondary.opacity(0.18), lineWidth: 0.75)

            // Live deadzone circle preview
            if dzDiameter > 0.5 {
                Circle()
                    .fill(Color.accentColor.opacity(0.14))
                    .overlay(
                        Circle()
                            .stroke(Color.accentColor.opacity(0.45), style: StrokeStyle(lineWidth: 1, dash: [3, 2]))
                    )
                    .frame(width: dzDiameter, height: dzDiameter)
            }

            // Live stick position dot
            Circle()
                .fill(pressed || hypot(x, y) > 0.02 ? Color.accentColor : Color.primary.opacity(0.75))
                .frame(width: dotSize, height: dotSize)
                .shadow(color: .black.opacity(0.18), radius: 1.5, y: 1)
                .offset(x: CGFloat(x) * radius, y: CGFloat(y) * radius)
        }
        .frame(width: size, height: size)
        .overlay(alignment: .bottomTrailing) {
            Text(pressed ? "\(label)3" : label)
                .font(.system(size: 9, weight: .semibold))
                .foregroundStyle(pressed ? Color.accentColor : .secondary)
                .padding(.trailing, 2)
        }
        .accessibilityLabel("\(label) analog stick")
    }
}

private struct FaceDiamondView: View {
    let isNintendo: Bool
    let button1: Bool
    let button2: Bool
    let button4: Bool
    let button5: Bool

    var body: some View {
        // Xbox: bottom=A(1), right=B(2), left=X(4), top=Y(5).
        // Nintendo: right=A(1), bottom=B(2), top=X(4), left=Y(5).
        let topLabel = isNintendo ? "X" : "Y"
        let topActive = isNintendo ? button4 : button5
        let leftLabel = isNintendo ? "Y" : "X"
        let leftActive = isNintendo ? button5 : button4
        let rightLabel = isNintendo ? "A" : "B"
        let rightActive = isNintendo ? button1 : button2
        let bottomLabel = isNintendo ? "B" : "A"
        let bottomActive = isNintendo ? button2 : button1

        VStack(spacing: 4) {
            FaceButtonCircle(label: topLabel, active: topActive)
            HStack(spacing: 24) {
                FaceButtonCircle(label: leftLabel, active: leftActive)
                FaceButtonCircle(label: rightLabel, active: rightActive)
            }
            FaceButtonCircle(label: bottomLabel, active: bottomActive)
        }
        .frame(height: 76)
    }
}

private struct FaceButtonCircle: View {
    let label: String
    let active: Bool

    var body: some View {
        ZStack {
            Circle()
                .fill(active ? Color.accentColor : Color.secondary.opacity(0.16))
                .overlay(
                    Circle()
                        .strokeBorder(active ? Color.accentColor : Color.secondary.opacity(0.28), lineWidth: 1)
                )
            Text(label)
                .font(.system(size: 11, weight: .bold))
                .foregroundStyle(active ? Color.white : .primary)
        }
        .frame(width: 24, height: 24)
    }
}

private struct DPadView: View {
    let up: Bool
    let down: Bool
    let left: Bool
    let right: Bool

    private let arm: CGFloat = 20

    var body: some View {
        VStack(spacing: 2) {
            dpadSegment(active: up, symbol: "chevron.up")
            HStack(spacing: 2) {
                dpadSegment(active: left, symbol: "chevron.left")
                RoundedRectangle(cornerRadius: 3)
                    .fill(Color.secondary.opacity(0.12))
                    .frame(width: arm, height: arm)
                dpadSegment(active: right, symbol: "chevron.right")
            }
            dpadSegment(active: down, symbol: "chevron.down")
        }
        .frame(height: 66)
    }

    private func dpadSegment(active: Bool, symbol: String) -> some View {
        ZStack {
            RoundedRectangle(cornerRadius: 4)
                .fill(active ? Color.accentColor : Color.secondary.opacity(0.16))
            Image(systemName: symbol)
                .font(.system(size: 9, weight: .bold))
                .foregroundStyle(active ? Color.white : .secondary)
        }
        .frame(width: arm, height: arm)
    }
}

private struct SmallRoundButton: View {
    let symbol: String
    let label: String
    let active: Bool

    var body: some View {
        ZStack {
            Circle()
                .fill(active ? Color.accentColor : Color.secondary.opacity(0.16))
            Image(systemName: symbol)
                .font(.system(size: 10, weight: .semibold))
                .foregroundStyle(active ? Color.white : .secondary)
        }
        .frame(width: 22, height: 22)
        .help(label)
    }
}

private struct SmallSquareButton: View {
    let symbol: String
    let label: String
    let active: Bool

    var body: some View {
        ZStack {
            RoundedRectangle(cornerRadius: 5)
                .fill(active ? Color.accentColor : Color.secondary.opacity(0.16))
            Image(systemName: symbol)
                .font(.system(size: 10, weight: .semibold))
                .foregroundStyle(active ? Color.white : .secondary)
        }
        .frame(width: 22, height: 22)
        .help(label)
    }
}

private struct TextPillButton: View {
    let label: String
    let active: Bool

    var body: some View {
        Text(label)
            .font(.system(size: 10, weight: .bold))
            .foregroundStyle(active ? Color.white : .secondary)
            .padding(.horizontal, 10)
            .padding(.vertical, 3)
            .background(Capsule().fill(active ? Color.accentColor : Color.secondary.opacity(0.16)))
            .help("Chat button")
    }
}

private struct PaddlePillView: View {
    let paddle: String
    let mapping: String
    let active: Bool

    var body: some View {
        HStack(spacing: 6) {
            Text(paddle)
                .font(.caption.weight(.bold))
                .foregroundStyle(active ? Color.white : .primary)
            Text("·")
                .foregroundStyle(active ? Color.white.opacity(0.7) : .secondary)
            Text(mapping)
                .font(.caption.weight(.medium))
                .foregroundStyle(active ? Color.white.opacity(0.92) : .secondary)
        }
        .padding(.horizontal, 14)
        .padding(.vertical, 5)
        .background(
            Capsule()
                .fill(active ? Color.accentColor : Color.secondary.opacity(0.12))
                .overlay(
                    Capsule()
                        .strokeBorder(active ? Color.accentColor : Color.secondary.opacity(0.20), lineWidth: 1)
                )
        )
    }
}
