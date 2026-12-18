// SPDX-License-Identifier: BSD-3-Clause
// The Battery and Power pane (#895, #935): the SAM battery's readings from aced's status
// report, the charge limit as a slider over the levels SAM takes, and one Power mode
// section: the mode on a power adapter (the scheduler's while it runs, else the power
// engine's), the mode on battery, macOS's Low Power Mode, and the firmware's fan and
// power profile. aced collects the report only while a status view is visible.
import SwiftUI

/// A choice setting whose choices run from one end to the other (the SAM profile), as a slider with one stop each.
struct ChoiceSlider: View {
    let model: AppModel
    let state: SettingState
    let title: String
    @State private var position = 0.0
    @State private var editing = false

    var body: some View {
        let choices = state.descriptor.kind.choices ?? []
        let index = min(max(0, Int(position.rounded())), max(0, choices.count - 1))
        VStack(alignment: .leading, spacing: 4) {
            LabeledContent(title) { Text(choices.indices.contains(index) ? choices[index].title : "—").foregroundStyle(.secondary) }
            if choices.count > 1 {
                Slider(value: $position, in: 0...Double(choices.count - 1), step: 1) { Text(title) }
                    minimumValueLabel: { Text(choices[0].title).font(.caption) }
                    maximumValueLabel: { Text(choices[choices.count - 1].title).font(.caption) }
                    onEditingChanged: { active in
                        editing = active
                        if !active { model.setLatest(state.descriptor.id, .choice(choices[index].id)) }
                    }
                    .labelsHidden()
                    .disabled(!model.isEnabled(state) && !model.inFlight.contains(state.descriptor.id))
            }
            NoteLine(model: model, state: state)
        }
        .help(state.descriptor.detail)
        .onAppear { sync(choices) }
        .onChange(of: state.value) { if !editing { sync(choices) } }
    }

    private func sync(_ choices: [Choice]) {
        position = Double(choices.firstIndex { $0.id == model.choiceID(state) } ?? 0)
    }
}

struct BatterySections: View {
    let model: AppModel

    var body: some View {
        Section("Battery") {
            DeviceState(model: model, viewer: "battery", ids: AppModel.batteryNow + AppModel.batteryHealth)
        }
        Section {
            StepSlider(model: model, id: "performance.charge-limit", title: "Stop charging at", scale: SliderScale.chargeLimit,
                       low: "50%", high: "100%", unset: "Not set: adaptive charging")
            if let item = model.statusItem("battery.charge-limit") { StatusRow(model: model, item: item) }
        } header: {
            Text("Charging")
        } footer: {
            Text("A lower limit keeps the battery healthier when the Surface is mostly plugged in. 100% is the firmware's adaptive charging.")
                .font(.caption)
        }
        Section {
            if let target = model.powerModeTarget, let s = model.state(target.settingID) {
                VStack(alignment: .leading, spacing: 3) {
                    Picker("On power adapter", selection: Binding(get: { target.selected }, set: { model.set(target.settingID, .choice($0)) })) {
                        if target.selected.isEmpty { Text("Not set").tag("") }
                        ForEach(target.choices, id: \.id) { Text($0.title).tag($0.id) }
                    }
                    .disabled(!model.isEnabled(s))
                    NoteLine(model: model, state: s)
                }
                .help(s.descriptor.detail)
            }
            if let s = model.state(BatteryPolicy.batteryModeID) { SettingControl(model: model, state: s, title: "On battery") }
            LabeledContent("Low Power Mode", value: model.systemLowPower ? "On: the saver mode applies" : "Off")
            Text(model.batteryModeLine).font(.callout).foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true)
            if let s = model.state("performance.platform-profile") { ChoiceSlider(model: model, state: s, title: "Fan and power limits") }
        } header: {
            Text("Power mode")
        } footer: {
            Text("Low Power Mode is macOS's own setting: BigSurf's menu bar panel, System Settings > Battery and Control Center "
                 + "all switch the same one. "
                 + "Fan and power limits is the Surface firmware's own profile.").font(.caption)
        }
        OtherSettings(model: model, pane: .battery)
        if let status = model.status {
            Section {
                EmptyView()
            } footer: {
                Text("Read \(Date(timeIntervalSince1970: status.collected).formatted(date: .omitted, time: .standard)); "
                     + "every \(Int(status.interval)) s while this pane is open. SAM reads the battery every 30 s "
                     + "and when the battery or the adapter changes.")
                    .font(.caption)
            }
        }
    }
}
