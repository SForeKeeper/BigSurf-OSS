// SPDX-License-Identifier: BSD-3-Clause
// The Status pane (#643): aced's read-only status report, one section per
// group. aced collects only while this pane or the menu panel is visible.
import SwiftUI

struct StatusSections: View {
    let model: AppModel

    var body: some View {
        Group {
            if model.status == nil {
                Section { Text(model.statusError ?? "Waiting for aced…").foregroundStyle(.secondary) }
            }
            ForEach(model.statusGroups, id: \.self) { group in
                Section(group.title) {
                    ForEach(model.statusItems(in: group), id: \.id) { StatusRow(model: model, item: $0) }
                }
            }
            if let status = model.status {
                Section {
                    EmptyView()
                } footer: {
                    Text("Read \(Date(timeIntervalSince1970: status.collected).formatted(date: .omitted, time: .standard)); "
                         + "every \(Int(status.interval)) s while this pane is open.")
                        .font(.caption)
                }
            }
        }
        .onAppear { model.showStatus("pane", true) }
        .onDisappear { model.showStatus("pane", false) }
    }
}

struct StatusRow: View {
    let model: AppModel
    let item: StatusItem

    var body: some View {
        VStack(alignment: .leading, spacing: 3) {
            LabeledContent(item.title, value: item.display)
                .foregroundStyle(item.available ? Color.primary : Color.secondary)
            if let line = model.statusLine(item) {
                Text(line).font(.caption).foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true)
            }
        }
        .help(item.source)
    }
}
