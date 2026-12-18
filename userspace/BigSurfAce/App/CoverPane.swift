// SPDX-License-Identifier: BSD-3-Clause
// #935 the Keyboard and Touchpad pane: the attached cover's state; its keys as a
// picture on which a key is clicked (or found by pressing it) and given what it
// sends, with only the changed keys listed; the Flex touchpad's click tuned by
// feel beside a live reading of the pad; scrolling, typing and Bluetooth pairing.
import AppKit
import IOKit
import SwiftUI

// MARK: keys

struct KeyboardPicture: View {
    let map: KeyMap
    let selected: String?
    /// Keys "Press a key" could not tell apart.
    let candidates: Set<String>
    let selectable: (CoverKey) -> Bool
    let tap: (CoverKey) -> Void

    var body: some View {
        GeometryReader { g in
            let gap = 3.0, unit = (g.size.width + gap) / 15
            VStack(spacing: gap) {
                ForEach(Array(CoverKeyboard.rows.enumerated()), id: \.offset) { r, row in
                    let scale = 15 / row.reduce(0) { $0 + $1.width }
                    HStack(spacing: gap) {
                        ForEach(row) { key in
                            cap(key).frame(width: max(6, key.width * scale * unit - gap), height: (r == 0 ? 0.7 : 1) * (unit - gap))
                        }
                    }
                }
            }
        }
        .aspectRatio(15 / 5.75, contentMode: .fit)
        .frame(maxWidth: 560)
    }

    private func cap(_ key: CoverKey) -> some View {
        let change = key.refs.compactMap { map.change($0) }.first
        let isSelected = selected == key.id, isCandidate = candidates.contains(key.id)
        let fill = isSelected ? Color.accentColor : isCandidate ? Color.orange.opacity(0.6)
            : change != nil ? Color.accentColor.opacity(0.28) : Color.secondary.opacity(0.14)
        let name = key.refs.map { $0.name }.joined(separator: " or ")
        return Button { tap(key) } label: {
            ZStack {
                RoundedRectangle(cornerRadius: 4).fill(fill)
                VStack(spacing: 0) {
                    Text(key.legend).font(.system(size: 10, weight: .medium)).lineLimit(1).minimumScaleFactor(0.6)
                    if let change { Text("→ " + change.to).font(.system(size: 7)).lineLimit(1).minimumScaleFactor(0.7) }
                }
                .padding(.horizontal, 2)
                .foregroundStyle(isSelected ? Color.white : Color.primary)
            }
            .contentShape(Rectangle())
        }
        .buttonStyle(.plain)
        .disabled(!selectable(key))
        .opacity(selectable(key) ? 1 : 0.45)
        .help(change.map { "\($0.from) sends \($0.to)" } ?? name)
        .accessibilityLabel(name)
        .accessibilityValue(change.map { "sends " + $0.to } ?? "")
    }
}

/// The keys a key can send: a search field over the key groups, the key's own first.
struct KeyTargetButton: View {
    let title: String
    let own: KeyRef?
    let choose: (KeyRef) -> Void
    @State private var open = false
    @State private var query = ""

    var body: some View {
        Button { open = true } label: {
            HStack(spacing: 4) {
                Text(title).lineLimit(1)
                Image(systemName: "chevron.up.chevron.down").font(.caption2).foregroundStyle(.secondary)
            }
        }
        .popover(isPresented: $open, arrowEdge: .bottom) {
            VStack(spacing: 8) {
                TextField("Search keys", text: $query).textFieldStyle(.roundedBorder)
                List {
                    if let own, query.isEmpty {
                        Section { item(own.name + " (its own key)", own) }
                    }
                    ForEach(KeyGroups.groups(matching: query), id: \.title) { group in
                        Section(group.title) {
                            ForEach(group.keys.filter { KeyRef($0.page, $0.usage) != own }, id: \.tag) { item($0.name, KeyRef($0.page, $0.usage)) }
                        }
                    }
                }
                .listStyle(.sidebar)
            }
            .padding(10)
            .frame(width: 260, height: 380)
        }
    }

    private func item(_ name: String, _ ref: KeyRef) -> some View {
        Button { choose(ref); open = false } label: { HStack { Text(name); Spacer() }.contentShape(Rectangle()) }.buttonStyle(.plain)
    }
}

struct KeysSection: View {
    let model: AppModel
    @State private var selected: String?
    @State private var capture = KeyCapture()
    @State private var monitor = KeyMonitor()
    @State private var problem: String?
    @State private var copilotKey = false
    @State private var copilotAction = false

    private var candidates: Set<String> {
        guard case .found(let refs) = capture.state, refs.count > 1 else { return [] }
        return Set(refs.compactMap { CoverKeyboard.key(sending: $0)?.id })
    }

    var body: some View {
        let map = model.keyMap
        let remap = model.state(KeyMap.remapID)
        let editable = remap.map(model.isEnabled) ?? false
        Section {
            KeyboardPicture(map: map, selected: selected, candidates: candidates, selectable: { editable && model.selectable($0) }) { key in
                stop()
                selected = selected == key.id ? nil : key.id
            }
            .frame(maxWidth: .infinity)
            HStack {
                Button(capture.state == .listening ? "Cancel" : "Press a Key") { capture.state == .listening ? stop() : listen() }
                    .disabled(!editable)
                Text(captureLine).font(.callout).foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true)
            }
            if let key = CoverKeyboard.keys.first(where: { $0.id == selected }) {
                ForEach(key.refs, id: \.self) { ref in
                    if ref == KeyMap.copilot { copilot(map) } else { target(ref, of: key, map) }
                }
            }
            ForEach(map.changes) { change in
                HStack {
                    Text(change.from).fontWeight(.medium)
                    Image(systemName: "arrow.right").foregroundStyle(.secondary)
                    Text(change.source == KeyMap.copilot ? map.copilotSummary { ActionCatalogue.summary($0, appName: Apps.name) } : change.to)
                    Spacer()
                    Button { write(map.reset(change.source)) } label: { Image(systemName: "minus.circle") }
                        .buttonStyle(.borderless).help("Back to its own key").disabled(!editable)
                }
            }
            ForEach(map.lost, id: \.self) { lost in
                HStack {
                    Label("No key sends \(lost.name) now.", systemImage: "exclamationmark.triangle").foregroundStyle(.orange)
                    Spacer()
                    if let partner = map.swapPartner(of: lost) {
                        Button("Swap with \(partner.name)") { write(map.assign(partner, to: lost)) }
                    }
                }
                .font(.callout)
            }
            if let s = model.state("keyboard.swap-option-command") { SettingControl(model: model, state: s, title: "Mac modifier layout: Alt is Command, ⊞ is Option") }
            if let s = model.state("keyboard.function-keys") { SettingControl(model: model, state: s, title: "Top row without Fn") }
        } header: {
            Text("Keys")
        } footer: {
            VStack(alignment: .leading, spacing: 4) {
                if let problem { Text(problem).foregroundStyle(.red) }
                if let remap { NoteLine(model: model, state: remap) }
                if let line = model.fnRemapLine { Text(line) }
                Text("Applies to the Type Cover and the Flex keyboard, attached or over Bluetooth.")
            }
            .font(.caption)
        }
        .onDisappear { stop() }
    }

    private var captureLine: String {
        switch capture.state {
        case .idle: return selected == nil ? "or click a key on the picture, then choose what it sends." : ""
        case .listening: return "Press the key on the cover now."
        case .found(let refs): return refs.count > 1 ? "Two keys send that now. Click the one you mean." : ""
        case .unknown(let why): return why
        }
    }

    private func listen() {
        selected = nil
        capture.start()
        monitor.start { press in
            var c = capture
            let map = model.keyMap
            switch press {
            case .key(let code, _), .modifier(let code): c.keyDown(keyCode: code, map: map)
            case .media(let type): c.mediaKey(type, map: map)
            }
            capture = c
            guard c.state != .listening else { return }
            monitor.stop()
            if case .found(let refs) = c.state, refs.count == 1 { selected = CoverKeyboard.key(sending: refs[0])?.id }
        }
    }

    private func stop() {
        monitor.stop()
        capture.cancel()
    }

    private func write(_ result: Result<[SettingWrite], WireError>) {
        switch result {
        case .success(let writes): write(writes)
        case .failure(let e): problem = e.message
        }
    }

    private func write(_ writes: [SettingWrite]) {
        problem = nil
        model.apply(writes) { problem = $0?.message }
    }

    /// One usage of the selected key and what it sends.
    private func target(_ ref: KeyRef, of key: CoverKey, _ map: KeyMap) -> some View {
        let now = map.sends(ref)
        return VStack(alignment: .leading, spacing: 3) {
            LabeledContent(key.refs.count > 1 ? "\(ref.name) (\(key.legend) key) sends" : "\(ref.name) sends") {
                KeyTargetButton(title: now?.name ?? "Nothing macOS sees", own: ref) { write(map.assign(ref, to: $0)) }
            }
            if map.pair(ref) == nil, let now, now != ref {
                Text("Its own key is \(ref.name); the layout settings below make it \(now.name).").font(.caption).foregroundStyle(.secondary)
            }
        }
    }

    private static let copilotModifiers = [Choice("right-command", "Right Command"), Choice("right-option", "Right Option"),
                                           Choice("right-control", "Right Control"), Choice("fn", "Fn (Globe)")]
    private static let copilotKeys = [Choice("context-menu", "Menu key")] + (13...19).map { Choice("f\($0)", "F\($0)") }

    private func copilot(_ map: KeyMap) -> some View {
        let key = model.state(CopilotKey.settingID), action = model.state(CopilotKey.actionSettingID)
        let actionWhy = action?.descriptor.unavailableReason
        func item(_ c: Choice) -> some View { Button(c.title) { write(map.setCopilot(c.id)) } }
        return VStack(alignment: .leading, spacing: 3) {
            LabeledContent("Copilot key") {
                Menu(map.copilotSummary { ActionCatalogue.summary($0, appName: Apps.name) }) {
                    Section("A modifier key") { ForEach(Self.copilotModifiers, id: \.id) { item($0) } }
                    Section("A key") {
                        ForEach(Self.copilotKeys, id: \.id) { item($0) }
                        Button("Another Key…") { copilotKey = true }
                    }
                    Section("An action") {
                        Button("Choose an Action…") { copilotAction = true }.disabled(actionWhy != nil)
                    }
                    Section {
                        item(Choice("none", "Nothing"))
                        item(Choice("as-sent", "As the cover sends it"))
                    }
                }
                .fixedSize()
                .disabled(!(key.map(model.isEnabled) ?? false))
                .popover(isPresented: $copilotAction, arrowEdge: .bottom) {
                    ActionPicker(action: map.copilotTarget == CopilotKey.actionTarget ? map.copilotAction : GestureAction("none"),
                                 edge: nil, layout: model.layout) { a in
                        copilotAction = false
                        write(map.setCopilot(CopilotKey.actionTarget, action: a))
                    }
                }
            }
            if copilotKey {
                LabeledContent("Send") {
                    KeyTargetButton(title: map.pair(KeyMap.copilot)?.name ?? "Choose a key", own: nil) { ref in
                        copilotKey = false
                        write(map.assign(KeyMap.copilot, to: ref))
                    }
                }
            }
            if map.copilotTarget == CopilotKey.actionTarget && map.pair(KeyMap.copilot) == nil {
                Text(CopilotKey.loginWindowNote).font(.caption).foregroundStyle(.secondary)
            }
            if let actionWhy { Text("Actions: " + actionWhy).font(.caption).foregroundStyle(.secondary) }
            if let key { NoteLine(model: model, state: key) }
            if let action, action.descriptor.available { NoteLine(model: model, state: action) }
        }
    }
}

// MARK: the touchpad, live

/// The touchpad driver's snapshot (MultitouchLive, #403); missing fields stay unavailable rather than read as zero force.
private struct PadReading {
    let contacts: [(x: Double, y: Double)]
    let maxX: Double, maxY: Double
    let force: Int?, forceMax: Int?

    init?(_ values: [NSNumber]) {
        guard values.count >= 18 else { return nil }
        contacts = (0..<min(2, max(0, values[2].intValue))).compactMap { i in
            let base = 6 + i * 6
            return values[base + 1].boolValue ? (values[base + 4].doubleValue, values[base + 5].doubleValue) : nil
        }
        maxX = values[3].doubleValue; maxY = values[4].doubleValue
        if values.count > 56 && values[56].intValue > 0 { force = values[55].intValue; forceMax = values[56].intValue }
        else { force = nil; forceMax = nil }
    }
}

private struct PadLive {
    var attached = false
    var reading: PadReading?
    var clicks: Int?

    /// The pad that reports force (the Flex's) when there is one, else any attached pad.
    static func poll() -> PadLive {
        var iterator: io_iterator_t = 0
        guard IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("VoodooI2CPrecisionTouchpadHIDEventDriver"),
                                           &iterator) == KERN_SUCCESS else { return PadLive() }
        defer { IOObjectRelease(iterator) }
        var best = PadLive()
        while case let service = IOIteratorNext(iterator), service != 0 {
            defer { IOObjectRelease(service) }
            func property(_ key: String) -> Any? {
                IORegistryEntryCreateCFProperty(service, key as CFString, kCFAllocatorDefault, 0)?.takeRetainedValue()
            }
            let reading = (property("MultitouchLive") as? [NSNumber]).flatMap(PadReading.init)
            let this = PadLive(attached: true, reading: reading, clicks: (property("MultitouchClicks") as? NSNumber)?.intValue)
            if reading?.forceMax != nil { return this }
            if !best.attached || best.reading == nil { best = this }
        }
        return best
    }
}

/// Flex BLE descriptor: 112.75 × 57.30 mm (fixtures/flex-ble-touchpad.hex).
private let padAspect = 112.75 / 57.30

private struct PadPicture: View {
    let live: PadLive
    let clicked: Bool

    var body: some View {
        GeometryReader { g in
            RoundedRectangle(cornerRadius: 8).fill(clicked ? Color.accentColor.opacity(0.35) : Color.secondary.opacity(0.12))
                .overlay(alignment: .topLeading) {
                    if let r = live.reading, r.maxX > 0, r.maxY > 0 {
                        ForEach(Array(r.contacts.enumerated()), id: \.offset) { _, c in
                            Circle().fill(Color.accentColor).frame(width: 12, height: 12)
                                .offset(x: max(0, min(1, c.x / r.maxX)) * max(0, g.size.width - 12),
                                        y: max(0, min(1, c.y / r.maxY)) * max(0, g.size.height - 12))
                        }
                    }
                }
        }
        .aspectRatio(padAspect, contentMode: .fit)
        .accessibilityElement(children: .ignore)
        .accessibilityLabel("Touchpad")
        .accessibilityIdentifier("touchpad-map")
        .accessibilityValue(!live.attached ? "not attached" : clicked ? "clicked"
                            : (live.reading?.contacts.isEmpty ?? true) ? "no contact" : "\(live.reading?.contacts.count ?? 0) contact(s)")
    }
}

/// The pad's force as a bar, with the Force Click pressure marked on it.
private struct ForceBar: View {
    let fraction: Double
    let threshold: Double?

    var body: some View {
        GeometryReader { g in
            ZStack(alignment: .leading) {
                Capsule().fill(Color.secondary.opacity(0.15))
                Capsule().fill(threshold.map { fraction >= $0 } == true ? Color.orange : Color.accentColor)
                    .frame(width: max(0, min(1, fraction)) * g.size.width)
                if let threshold {
                    Rectangle().fill(Color.primary).frame(width: 2).offset(x: max(0, min(1, threshold)) * (g.size.width - 2))
                }
            }
        }
        .frame(height: 8)
    }
}

struct ClickSection: View {
    let model: AppModel
    @State private var live = PadLive()
    @State private var clickedAt = Date.distantPast
    @State private var now = Date()
    @State private var forceMark: Int?

    static let absent = "Attach the Flex keyboard to change this: only its touchpad clicks by haptics. A value already chosen is kept."

    var body: some View {
        Section {
            StepSlider(model: model, id: "keyboard.flex-click-pressure", title: "Click pressure", scale: SliderScale.clickPressure,
                       low: "Light", high: "Firm", unset: "The keyboard's own", absent: Self.absent)
            StepSlider(model: model, id: "keyboard.flex-haptic-strength", title: "Click feedback", scale: SliderScale.haptic,
                       low: "Off", high: "Strong", text: { sc, v in v <= sc.lo && sc.lo == 0 ? "Off" : "\(sc.strength(v)), \(v)%" },
                       unset: "The keyboard's own", absent: Self.absent)
            StepSlider(model: model, id: "touchpad.force-click-threshold", title: "Force Click pressure", scale: { SliderScale($0) },
                       low: "Light", high: "Firm", text: { _, v in "\(v)% of a full press" }, absent: Self.absent,
                       moved: { forceMark = $0 })
            HStack(alignment: .center, spacing: 14) {
                PadPicture(live: live, clicked: now.timeIntervalSince(clickedAt) < 0.4).frame(width: 150)
                VStack(alignment: .leading, spacing: 6) {
                    Text(hint).font(.callout)
                    if let r = live.reading, let force = r.force, let max = r.forceMax {
                        let threshold = (forceMark ?? thresholdValue).map { Double($0) / 100 }
                        ForceBar(fraction: Double(force) / Double(max), threshold: threshold)
                        Text("Pressure \(Int((Double(force) / Double(max) * 100).rounded()))%"
                             + (threshold.map { Double(force) / Double(max) >= $0 } == true ? " — a Force Click" : ""))
                            .font(.caption).monospacedDigit().foregroundStyle(.secondary)
                    }
                }
            }
        } header: {
            Text("Touchpad click")
        } footer: {
            Text("The Flex touchpad cannot click on its own, so a change is felt at your next press. A slider applies when you let go of it. "
                 + "The keyboard does not report its values, so Ace shows the last one it set.").font(.caption)
        }
        .task {
            while !Task.isCancelled {
                let next = PadLive.poll()
                if let a = live.clicks, let b = next.clicks, b > a { clickedAt = Date() }
                live = next; now = Date()
                try? await Task.sleep(for: .milliseconds(100))
            }
        }
    }

    private var thresholdValue: Int? {
        guard let s = model.state("touchpad.force-click-threshold"), case .integer(let v)? = s.value else { return nil }
        return v
    }

    private var hint: String {
        if !live.attached { return "No touchpad is attached." }
        if live.reading?.forceMax == nil { return "This touchpad reports no pressure; the settings above are the Flex keyboard's." }
        return "Press the touchpad to feel the click."
    }
}

/// A device's scroll direction: with macOS's Natural scrolling, or against it, each named by the direction that results.
struct ScrollDirectionPicker: View {
    let model: AppModel
    let id: String
    let title: String
    @State private var systemNatural = AppModel.systemNaturalScrolling()

    var body: some View {
        if let s = model.state(id) {
            VStack(alignment: .leading, spacing: 3) {
                Picker(title, selection: Binding(get: { model.bool(s) }, set: { model.set(id, .bool($0)) })) {
                    Text("As macOS (\(AppModel.scrollWord(inverted: false, systemNatural: systemNatural)))").tag(false)
                    Text("Reversed (\(AppModel.scrollWord(inverted: true, systemNatural: systemNatural)))").tag(true)
                }
                .disabled(!model.isEnabled(s))
                NoteLine(model: model, state: s)
            }
            .help(s.descriptor.detail)
            .task {
                while !Task.isCancelled {
                    systemNatural = AppModel.systemNaturalScrolling()
                    try? await Task.sleep(for: .seconds(1))
                }
            }
        }
    }
}

struct CoverSections: View {
    let model: AppModel

    var body: some View {
        Section("Cover") {
            DeviceState(model: model, viewer: "cover", ids: ["cover.identity", "cover.connection", "cover.posture", "cover.fn-lock"])
        }
        KeysSection(model: model)
        ClickSection(model: model)
        Section {
            ScrollDirectionPicker(model: model, id: "scroll.invert-touchpad", title: "Scrolling")
            StepSlider(model: model, id: "keyboard.touchpad-quiet-after-typing", title: "Ignore the touchpad after a key press",
                       scale: SliderScale.quietTime, low: "Off", high: "2 s")
        } header: {
            Text("Touchpad")
        } footer: {
            Text("Pointer speed, tap to click and the trackpad gestures are in System Settings > Trackpad.").font(.caption)
        }
        Section("Flex keyboard over Bluetooth") {
            if let s = model.state("keyboard.flex-automatic-pairing") {
                SettingControl(model: model, state: s, title: "Pair automatically when attached")
            }
            ForEach(model.actions.filter { $0.id == ActionCatalog.flexRepair }, id: \.id) { ActionRow(model: model, action: $0, button: "Pair Again") }
        }
        OtherSettings(model: model, pane: .cover)
    }
}
