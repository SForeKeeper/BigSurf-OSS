// SPDX-License-Identifier: BSD-3-Clause
// #935 the action picker: a button that names the action and opens a searchable list
// in categories (ActionCatalogue). A shortcut is recorded by pressing it, an app and a
// script are chosen from a file chooser, a hot corner from the four corners. On an edge
// the list offers Follow macOS, which does what the Dock or the Stage Manager strip on
// that edge calls for. The Copilot key and every gesture pick their action here.
import AppKit
import SwiftUI

struct ActionButton: View {
    let action: GestureAction
    /// The edge of an edge gesture, which may follow macOS; nil elsewhere.
    let edge: String?
    let layout: SystemLayout
    /// The only action types offered, for a caller that performs a subset; nil offers all.
    var only: Set<String>? = nil
    let set: (GestureAction) -> Void
    @State private var open = false

    static func title(_ a: GestureAction, edge: String?, _ layout: SystemLayout) -> String {
        if let edge, a.type == GestureBindings.systemEdge { return GestureDraft.actionTitle(a, edge: edge, layout) }
        return ActionCatalogue.summary(a, appName: Apps.name)
    }

    var body: some View {
        Button { open = true } label: {
            HStack(spacing: 4) {
                Text(Self.title(action, edge: edge, layout)).lineLimit(1).truncationMode(.middle)
                Image(systemName: "chevron.up.chevron.down").font(.caption2).foregroundStyle(.secondary)
            }
        }
        .popover(isPresented: $open, arrowEdge: .bottom) {
            ActionPicker(action: action, edge: edge, layout: layout, only: only) { set($0); open = false }
        }
    }
}

struct ActionPicker: View {
    let action: GestureAction
    let edge: String?
    let layout: SystemLayout
    var only: Set<String>? = nil
    let choose: (GestureAction) -> Void

    private enum Step { case list, shortcut, corner, follow }
    @State private var step = Step.list
    @State private var query = ""
    @State private var recorder = ShortcutRecorder()
    @State private var monitor = KeyMonitor()
    @State private var follow = GestureDraft.defaultAction(GestureBindings.systemEdge)

    var body: some View {
        VStack(alignment: .leading, spacing: 8) {
            switch step {
            case .list: list
            case .shortcut: shortcut
            case .corner: corner
            case .follow: followOptions
            }
        }
        .padding(10)
        .frame(width: 300, height: step == .list ? 400 : 190)
        .onDisappear { monitor.stop() }
    }

    private func row(_ title: String, _ type: String, disabled why: String? = nil) -> some View {
        Button { pick(type) } label: {
            HStack {
                Text(title)
                Spacer()
                if action.type == type { Image(systemName: "checkmark").foregroundStyle(.tint) }
            }
            .contentShape(Rectangle())
        }
        .buttonStyle(.plain)
        .disabled(why != nil)
        .help(why ?? "")
    }

    @ViewBuilder private var list: some View {
        TextField("Search actions", text: $query).textFieldStyle(.roundedBorder)
        let groups = ActionCatalogue.groups(matching: query, vocabulary: layout.vocabulary, only: only)
        List {
            if query.isEmpty {
                Section {
                    row("Nothing", "none")
                    if let edge {
                        row(GestureDraft.actionTitle(action.type == GestureBindings.systemEdge ? action : follow, edge: edge, layout),
                            GestureBindings.systemEdge)
                    }
                }
            }
            ForEach(groups, id: \.category.id) { group in
                Section(group.category.title) {
                    ForEach(group.entries) { row($0.title, $0.type, disabled: $0.unsupported) }
                }
            }
            if groups.isEmpty { Text("No action matches “\(query)”").foregroundStyle(.secondary) }
        }
        .listStyle(.sidebar)
    }

    private func pick(_ type: String) {
        switch type {
        case "shortcut":
            step = .shortcut
            recorder.start()
            monitor.start { press in
                guard case .key(let code, let modifiers) = press else { return }
                var r = recorder
                r.key(keyCode: code, modifiers: modifiers)
                recorder = r
                if case .recorded(let a) = r.state { monitor.stop(); choose(a) }
                if r.state == .idle { monitor.stop(); step = .list }
            }
        case "open-app":
            if let bundle = Apps.choose() { choose(GestureAction("open-app", bundle: bundle)) }
        case "script":
            if let path = Apps.chooseScript() { choose(GestureAction("script", path: path)) }
        case "hot-corner": step = .corner
        case GestureBindings.systemEdge:
            if action.type == GestureBindings.systemEdge { follow = action }
            step = .follow
        default: choose(GestureAction(type))
        }
    }

    @ViewBuilder private var shortcut: some View {
        Text("Press the shortcut").font(.headline)
        Text("Hold the modifier keys and press the key. Escape cancels.").font(.callout).foregroundStyle(.secondary)
        if case .refused(let why) = recorder.state { Text(why).font(.callout).foregroundStyle(.red).fixedSize(horizontal: false, vertical: true) }
        Spacer()
        Button("Back") { monitor.stop(); recorder.cancel(); step = .list }
    }

    @ViewBuilder private var corner: some View {
        Text("Which hot corner?").font(.headline)
        Text("The pointer goes there, and macOS does what System Settings > Desktop & Dock > Hot Corners sets for it.")
            .font(.callout).foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true)
        Grid(horizontalSpacing: 60, verticalSpacing: 20) {
            GridRow { cornerButton("top-left", "arrow.up.left"); cornerButton("top-right", "arrow.up.right") }
            GridRow { cornerButton("bottom-left", "arrow.down.left"); cornerButton("bottom-right", "arrow.down.right") }
        }
        .frame(maxWidth: .infinity)
        Button("Back") { step = .list }
    }

    private func cornerButton(_ name: String, _ symbol: String) -> some View {
        let refused = GestureBindings.refusedHotCorners.contains(layout.hotCorners?[name] ?? 0)
        return Button { choose(GestureAction("hot-corner", corner: name)) } label: { Image(systemName: symbol).frame(width: 36, height: 22) }
            .disabled(refused)
            .help(refused ? "macOS has this corner set to the screen saver, display sleep or the lock screen." : name.replacingOccurrences(of: "-", with: " "))
    }

    private static let plain = GestureBindings.actionTypes.filter { !ActionCatalogue.needsDetail.contains($0.id) }

    @ViewBuilder private var followOptions: some View {
        Text(GestureDraft.followTitle).font(.headline)
        Picker("On the Dock's edge", selection: Binding(get: { follow.dock ?? "toggle" }, set: { follow.dock = $0 })) {
            Text("Hide or show the Dock").tag("toggle")
            Text("Show the Dock").tag("reveal")
        }
        Picker("On another edge", selection: Binding(get: { follow.otherwise?.type ?? "" },
                                                     set: { follow.otherwise = $0.isEmpty ? nil : GestureAction($0) })) {
            Text("A plain drag").tag("")
            ForEach(Self.plain, id: \.id) { Text($0.title).tag($0.id) }
        }
        Text("On the Stage Manager strip's edge the swipe shows the strip.").font(.caption).foregroundStyle(.secondary)
        Spacer()
        HStack {
            Button("Back") { step = .list }
            Spacer()
            Button("Use") { choose(follow) }.keyboardShortcut(.defaultAction)
        }
    }
}
