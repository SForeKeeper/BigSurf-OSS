// SPDX-License-Identifier: BSD-3-Clause
// Development hooks, compiled only with -D ACE_DEV (tools/build-ace.py dev):
// talk to a development aced in the user's own launchd domain, open the
// settings window at launch, drive changes through the view model as the
// controls do, and write what the model then shows. The installed app has none.
// The panel's macOS controls get a stand-in too (DevSystemControls), so a development
// run never reads or moves the developer's own brightness, volume or Bluetooth.
import Foundation

#if ACE_DEV
import AppKit
import SwiftUI

/// macOS's controls for the development build: fixed readings of a Surface-like Mac, changed only in memory.
final class DevSystemControls: SystemControlling {
    var onChange: (() -> Void)?
    private var state: SystemState = {
        var s = SystemState()
        s.brightness = 0.62; s.volume = 0.4; s.muted = false
        s.displaySizes = [DisplaySize(1280, 853), DisplaySize(1440, 960), DisplaySize(1520, 1013), DisplaySize(1600, 1067),
                          DisplaySize(1680, 1120), DisplaySize(1760, 1173)]
        s.displaySize = DisplaySize(1440, 960)
        s.nightShift = false; s.stageManager = false
        s.bluetooth = true
        s.lowPower = [.battery: true, .adapter: false]; s.dimOnBattery = true
        s.lockTime = LockTime.Reading(displaySleep: [.battery: 5, .adapter: 10], gracePeriod: LockTime.passwordOff, screenSaverIdle: nil)
        return s
    }()

    func read(_ done: @escaping (SystemState) -> Void) { done(state) }

    func apply(_ change: SystemChange, _ done: @escaping (SystemState) -> Void) {
        switch change {
        case .brightness(let v): state.brightness = v
        case .displaySize(let v): state.displaySize = v
        case .nightShift(let v): state.nightShift = v
        case .trueTone(let v): state.trueTone = v
        case .darkMode(let v): state.darkMode = v
        case .volume(let v): state.volume = v
        case .mute(let v): state.muted = v
        case .bluetooth(let v): state.bluetooth = v
        case .stageManager(let v): state.stageManager = v
        case .keyboardBacklight(let v): state.keyboardBacklight = v
        }
        done(state)
    }
}

struct DevHooks {
    let model: AppModel
    let openSettings: Bool
    let script: [(String, String)]
    let report: String?
    let exitAfter: Bool
    /// The pane the settings window opens on, and where to write a picture of it (#935).
    var pane: AcePane? = nil
    var snapshot: String? = nil
    /// #972 `--zone EDGE:FROM:TO` or `--zone CORNER`: what the zone editor opens with selected, for a picture of it.
    static var zone: GestureRegion?
    /// Ace S12 the quick controls: a picture of the panel in light and dark, one column and two, and in three
    /// (PATH-light.png, PATH-dark.png, PATH-wide-light.png, PATH-wide-dark.png, PATH-three-light.png),
    /// the floating panel opened as the `ace-panel` action with this payload opens it, and the appearance to run in.
    var panelSnapshot: String? = nil
    var panel: String? = nil
    var appearance: String? = nil
    /// Marks a problem before the pictures, so they show the pending mark's form.
    var mark = false

    /// `--service NAME [--open-settings] [--pane NAME] [--zone EDGE:FROM:TO] [--snapshot PNG] [--script ID=VALUE;...] [--report PATH] [--exit]`
    /// `[--panel-snapshot PATH] [--panel PAYLOAD] [--appearance light|dark] [--mark]`
    static func fromArguments() -> DevHooks? {
        var args = Array(CommandLine.arguments.dropFirst())[...]
        var service: String?, open = false, script: [(String, String)] = [], report: String?, exitAfter = false
        var pane: AcePane?, snapshot: String?, panelSnapshot: String?, panel: String?, appearance: String?, mark = false
        while let a = args.popFirst() {
            switch a {
            case "--service": service = args.popFirst()
            case "--open-settings": open = true
            case "--script":
                script = (args.popFirst() ?? "").split(separator: ";").compactMap { item in
                    let p = item.split(separator: "=", maxSplits: 1).map(String.init)
                    return p.count == 2 ? (p[0], p[1]) : nil
                }
            case "--report": report = args.popFirst()
            case "--pane": pane = args.popFirst().flatMap(AcePane.init(rawValue:))
            case "--snapshot": snapshot = args.popFirst()
            case "--zone":
                let p = (args.popFirst() ?? "").split(separator: ":").map(String.init)
                if p.count == 3, let from = Int(p[1]), let to = Int(p[2]) { zone = .zone(edge: p[0], from: from, to: to) }
                else if p.count == 1 { zone = .corner(p[0]) }
            case "--panel-snapshot": panelSnapshot = args.popFirst()
            case "--panel": panel = args.popFirst()
            case "--appearance": appearance = args.popFirst()
            case "--mark": mark = true
            case "--exit": exitAfter = true
            default: continue
            }
        }
        guard let service else { return nil }
        let model = AppModel.live({ AceClient(machService: service, privileged: false, expectedServerUid: getuid()) },
                                  system: DevSystemControls())
        // The development aced has no touch agent: report a session layout with every action in its vocabulary,
        // so the gestures and the Copilot key's action are editable (#935).
        let agent = AceClient(machService: service, privileged: false, expectedServerUid: getuid())
        agent.start(onEvent: { _ in }, onClose: { _ in })
        let vocabulary = GestureBindings.actionTypes.map { $0.id } + ["copilot-key", "pen-top-button", "panel-refresh", "panel-refresh-60", "panel-refresh-120", "panel-refresh-promotion", "panel-refresh-runs-120"]
        agent.send(Request(op: .layout, layout: SystemLayout(dock: "bottom", stageManager: false, vocabulary: vocabulary))) { _ in _ = agent }
        return DevHooks(model: model, openSettings: open, script: script, report: report, exitAfter: exitAfter, pane: pane, snapshot: snapshot,
                        panelSnapshot: panelSnapshot, panel: panel, appearance: appearance, mark: mark)
    }

    /// The panel as its own views draw it, on a flat stand-in for the window's material (no screen capture).
    @MainActor static func drawPanel(_ model: AppModel, to path: String) {
        for (name, scheme, columns) in [("light", ColorScheme.light, 1), ("dark", ColorScheme.dark, 1),
                                        ("wide-light", ColorScheme.light, 2), ("wide-dark", ColorScheme.dark, 2),
                                        ("three-light", ColorScheme.light, 3)] {
            let ground = scheme == .dark ? Color(red: 0.165, green: 0.165, blue: 0.18) : Color(red: 0.905, green: 0.905, blue: 0.92)
            let view = QuickPanelView(model: model, viewer: "dev-picture", maxHeight: 4000, columns: columns)
                .background(ground)
                .clipShape(RoundedRectangle(cornerRadius: 24, style: .continuous))
                .padding(14)
                .background(scheme == .dark ? Color(red: 0.07, green: 0.08, blue: 0.11) : Color(red: 0.62, green: 0.70, blue: 0.80))
                .environment(\.colorScheme, scheme)
                .environment(\.quickPicture, true)
            let renderer = ImageRenderer(content: view)
            renderer.scale = 2
            guard let cg = renderer.cgImage else { FileHandle.standardError.write(Data("no picture of the panel\n".utf8)); continue }
            try? NSBitmapImageRep(cgImage: cg).representation(using: .png, properties: [:])?
                .write(to: URL(fileURLWithPath: "\(path)-\(name).png"))
        }
    }

    func run(_ model: AppModel) {
        guard !script.isEmpty || report != nil || snapshot != nil || panelSnapshot != nil || panel != nil || appearance != nil else { return }
        model.refreshSystem()
        // The report lists the status pane too, so the hooks watch it as the pane does.
        if report != nil { model.showStatus("dev", true) }
        var results: [[String: String]] = []
        func value(_ text: String, _ s: SettingState) -> SettingValue? {
            switch s.descriptor.kind.form {
            case .toggle: return .bool(text == "on" || text == "true")
            case .integer: return Int(text).map { .integer($0) }
            case .choice: return .choice(text)
            default: return nil
            }
        }
        func step(_ remaining: ArraySlice<(String, String)>) {
            guard let (id, text) = remaining.first else { return finish() }
            guard let s = model.state(id), let v = value(text, s) else {
                results.append(["set": id + "=" + text, "result": "no such setting or value"])
                return step(remaining.dropFirst())
            }
            model.set(id, v) { error in
                results.append(["set": id + "=" + text, "result": error?.description ?? "ok",
                                "row": model.statusLine(model.state(id)!), "value": model.state(id)?.value?.description ?? "-"])
                step(remaining.dropFirst())
            }
        }
        var marked = false
        func finish() {
            if mark && !marked {
                marked = true
                model.field.mark(via: "menu")
                return DispatchQueue.main.asyncAfter(deadline: .now() + FieldMarkModel.quiet + 0.6) { finish() }
            }
            if let report {
                let rows = model.settings.map { s -> [String: Any] in
                    ["id": s.descriptor.id, "pane": s.descriptor.area.title, "enabled": model.isEnabled(s),
                     "value": s.value?.description ?? "-", "row": model.statusLine(s)]
                }
                let status = (model.status?.items ?? []).map { i -> [String: Any] in
                    ["id": i.id, "group": i.group.title, "value": i.display, "line": model.statusLine(i) ?? "", "source": i.source]
                }
                let object: [String: Any] = ["connection": "\(model.connection)", "panes": model.panes.map { $0.title },
                                             "status": status, "summary": model.statusSummary,
                                             "quick": model.quickSettings.map { $0.descriptor.id },
                                             "panel": model.quickModules.map { m -> [String: Any] in
                                                 ["module": m.id, "controls": m.controls.map { c -> [String: Any] in
                                                     ["id": c.id, "setting": c.setting ?? "", "value": c.value, "enabled": c.enabled,
                                                      "note": c.note ?? ""] }] },
                                             "script": results, "settings": rows]
                if let data = try? JSONSerialization.data(withJSONObject: object, options: [.prettyPrinted, .sortedKeys]) {
                    FileManager.default.createFile(atPath: report, contents: data)
                }
            }
            if let panelSnapshot { MainActor.assumeIsolated { DevHooks.drawPanel(model, to: panelSnapshot) } }
            if let panel {
                MainActor.assumeIsolated {
                    QuickPanelController.shared.handle(PanelRequest(payload: panel))
                    FileHandle.standardError.write(Data("panel window \(QuickPanelController.shared.windowNumber ?? 0)\n".utf8))
                }
            }
            guard let snapshot else { if exitAfter { NSApp.terminate(nil) }; return }
            // The settings window as it is drawn, two seconds after the script: the app's own view, so no screen capture.
            // The pane's whole scrolled content, drawn by the app's own views (no screen capture), in tiles
            // of 480 points written as PATH-0.png, PATH-1.png, ... at one pixel per point.
            DispatchQueue.main.asyncAfter(deadline: .now() + 2) {
                var scrolls: [NSScrollView] = []
                func walk(_ v: NSView) { if let s = v as? NSScrollView { scrolls.append(s) }; v.subviews.forEach(walk) }
                NSApp.windows.filter { $0.isVisible && $0.frame.width > 400 }.forEach { $0.contentView.map(walk) }
                if let view = scrolls.max(by: { $0.frame.width * $0.frame.height < $1.frame.width * $1.frame.height })?.documentView {
                    let tile = 480.0
                    var index = 0, top = 0.0
                    while top < view.bounds.height {
                        let h = min(tile, view.bounds.height - top)
                        let rect = NSRect(x: 0, y: view.isFlipped ? top : view.bounds.height - top - h, width: view.bounds.width, height: h)
                        if let rep = NSBitmapImageRep(bitmapDataPlanes: nil, pixelsWide: Int(rect.width), pixelsHigh: Int(h), bitsPerSample: 8,
                                                      samplesPerPixel: 4, hasAlpha: true, isPlanar: false, colorSpaceName: .deviceRGB,
                                                      bytesPerRow: 0, bitsPerPixel: 0) {
                            rep.size = rect.size
                            view.cacheDisplay(in: rect, to: rep)
                            try? rep.representation(using: .png, properties: [:])?.write(to: URL(fileURLWithPath: "\(snapshot)-\(index).png"))
                        }
                        index += 1; top += tile
                    }
                } else {
                    FileHandle.standardError.write(Data("no settings window to draw\n".utf8))
                }
                if exitAfter { NSApp.terminate(nil) }
            }
        }
        var waited = 0
        func waitForConnection() {
            if let appearance, NSApp != nil, NSApp.appearance == nil {
                NSApp.appearance = NSAppearance(named: appearance == "dark" ? .darkAqua : .aqua)
            }
            if model.connection == .connected && (report == nil || model.status != nil) { return step(script[...]) }
            waited += 1
            if waited > 100 { results.append(["connect": "\(model.connection)"]); return finish() }
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.1, execute: waitForConnection)
        }
        DispatchQueue.main.async(execute: waitForConnection)
    }
}
#else
struct DevHooks {
    var model: AppModel? { nil }
    var openSettings: Bool { false }
    var pane: AcePane? { nil }
    static func fromArguments() -> DevHooks? { nil }
    func run(_ model: AppModel) {}
}
#endif
