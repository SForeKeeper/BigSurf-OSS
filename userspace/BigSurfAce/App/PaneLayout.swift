// SPDX-License-Identifier: BSD-3-Clause
// the settings window's organisation: one pane per physical device the owner
// thinks in (the cover, the touchscreen, the pen, the display, the battery, the
// Surface itself), then the diagnostics. A pane's sections name the settings and
// actions they show; a setting aced lists that no section names still appears, in
// its pane's last section, so a new setting is never hidden. Settings with no
// control say why. The catalog's Area stays what aced and its CLI group by.
// No SwiftUI here, so it is host-tested.
import Foundation

public enum AcePane: String, CaseIterable, Hashable {
    case cover, touchscreen, pen, controller, display, ipad, battery, system, problems, status, displayTest, speakerTest

    public var title: String {
        switch self {
        case .cover: return "Keyboard and Touchpad"
        case .touchscreen: return "Touchscreen"
        case .pen: return "Pen"
        case .controller: return "Controller"
        case .display: return "Display"
        case .ipad: return "iPad Display"
        case .battery: return "Battery and Power"
        case .system: return "Surface"
        case .problems: return "Problem Reports"
        case .status: return "Status"
        case .displayTest: return "Display Test"
        case .speakerTest: return "Speaker Test"
        }
    }

    public var symbol: String {
        switch self {
        case .cover: return "keyboard"
        case .touchscreen: return "hand.point.up.left"
        case .pen: return "pencil.tip"
        case .controller: return "gamecontroller"
        case .display: return "display"
        case .ipad: return "ipad.landscape"
        case .battery: return "battery.75percent"
        case .system: return "laptopcomputer"
        case .problems: return "exclamationmark.bubble"
        case .status: return "info.circle"
        case .displayTest: return "sun.max"
        case .speakerTest: return "speaker.wave.2"
        }
    }

    /// The sidebar's two groups: the devices, then the diagnostics.
    public var diagnostic: Bool { self == .problems || self == .status || self == .displayTest || self == .speakerTest }
    public static let devices = allCases.filter { !$0.diagnostic }
    public static let diagnostics = allCases.filter { $0.diagnostic }
}

public struct PaneSection: Equatable {
    public var id: String
    public var title: String
    public var settings: [String]
    public var actions: [String] = []
}

public struct SearchHit: Equatable {
    public var pane: AcePane
    public var section: String
    /// The setting or action found, or nil for a hit on the pane's own name.
    public var id: String?
    public var title: String
}

public enum PaneLayout {
    public static let sections: [AcePane: [PaneSection]] = [
        .cover: [
            PaneSection(id: "keys", title: "Keys",
                        settings: ["keyboard.key-remap", CopilotKey.settingID, CopilotKey.actionSettingID,
                                   "keyboard.swap-option-command", "keyboard.function-keys"]),
            PaneSection(id: "click", title: "Touchpad click",
                        settings: ["keyboard.flex-click-pressure", "keyboard.flex-haptic-strength",
                                   "touchpad.force-click-threshold"]),
            PaneSection(id: "touchpad", title: "Touchpad",
                        settings: ["scroll.invert-touchpad", "keyboard.touchpad-quiet-after-typing"]),
            PaneSection(id: "bluetooth", title: "Flex keyboard over Bluetooth",
                        settings: ["keyboard.flex-automatic-pairing"], actions: [ActionCatalog.flexRepair]),
        ],
        .touchscreen: [
            PaneSection(id: "pointer", title: "Touch", settings: ["touch.mode", "touch.one-finger-drag", "scroll.invert-touchscreen"]),
            PaneSection(id: "gestures", title: "Gestures",
                        settings: ["touch.edge-swipe-actions", GestureBindings.settingID, "touch.shell-gestures",
                                   "touch.trackpad-gestures"]),
            PaneSection(id: "typing", title: "Typing", settings: ["touch.onscreen-keyboard"]),
            PaneSection(id: "apps", title: "Per app", settings: ["touch.automatic-profile", "touch.profile", "touch.raw-apps"]),
        ],
        .pen: [
            PaneSection(id: "buttons", title: "Buttons", settings: ["pen.barrel-button", "pen.eraser",
                PenTopButton.clickSettingID, PenTopButton.doubleClickSettingID, PenTopButton.holdSettingID]),
            PaneSection(id: "tip", title: "Tip", settings: ["pen.pressure-curve", "pen.pressure-curve-points", "pen.tilt",
                                                                     "pen.hover-cursor"]),
        ],
        .controller: [
            PaneSection(id: "connection", title: "Connection",
                        settings: [Switch2Settings.connectionModeID],
                        actions: [ActionCatalog.switch2Pair, ActionCatalog.switch2Connect,
                                  ActionCatalog.switch2Cancel, ActionCatalog.switch2Disconnect,
                                  ActionCatalog.switch2Forget]),
            PaneSection(id: "customization", title: "Customization",
                        settings: [Switch2Settings.layoutID, Switch2Settings.deadzoneID,
                                   Switch2Settings.glMappingID, Switch2Settings.grMappingID]),
            PaneSection(id: "buttons", title: "Buttons",
                        settings: Switch2Button.allCases.flatMap { [$0.routeID, $0.actionID] }),
        ],
        .display: [
            PaneSection(id: "panel", title: "Built-in panel", settings: [PanelRefreshSetting.settingID]),
            PaneSection(id: "meter", title: "Frame meter", settings: [FrameMeterSetting.settingID]),
        ],
        .battery: [
            PaneSection(id: "charging", title: "Charging", settings: ["performance.charge-limit"]),
            PaneSection(id: "modes", title: "Power mode",
                        settings: ["performance.scheduler-mode", "performance.engine-mode", BatteryPolicy.batteryModeID,
                                   "performance.platform-profile"]),
        ],
        .system: [
            PaneSection(id: "buttons", title: "Buttons", settings: ["buttons.power-key", "buttons.volume-chord"]),
            PaneSection(id: "posture", title: "Posture", settings: [Catalog.postureRulesID]),
            PaneSection(id: "mouse", title: "Mouse", settings: ["scroll.invert-mouse"]),
        ],
        .problems: [
            PaneSection(id: "mark", title: "Mark a problem", settings: [FieldHotKey.settingID], actions: [ActionCatalog.fieldMark]),
        ],
    ]

    /// Settings the catalog lists that get no control, and why.
    public static let dropped: [String: String] = [
        "keyboard.fn-lock": "The cover's firmware keeps Fn lock and offers no way to set it; the pane shows its state.",
        "keyboard.touchpad-off-when-detached": "A detached Flex is a Bluetooth keyboard macOS drives itself; there is nothing to switch.",
        "touch.rotation": "A reading, not a setting: the touchscreen follows the display's rotation by itself.",
    ]

    /// Where a setting no section names goes: by its id's device prefix, else by the catalog's area.
    public static func fallbackPane(id: String, area: Area) -> AcePane {
        if id.hasPrefix("controller.") { return .controller }
        if id.hasPrefix("display.") { return .display }
        if id.hasPrefix("battery.") { return .battery }
        switch area {
        case .touch: return .touchscreen
        case .pen: return .pen
        case .keyboard: return .cover
        case .controller: return .controller
        case .buttons: return .system
        case .performance, .battery: return .battery
        case .field: return .problems
        case .status: return .status
        }
    }

    public static func pane(of id: String, area: Area) -> AcePane {
        for (pane, list) in sections where list.contains(where: { $0.settings.contains(id) || $0.actions.contains(id) }) { return pane }
        return fallbackPane(id: id, area: area)
    }

    /// The settings of `descriptors` that belong to `pane` and that none of its sections names, in catalog order.
    public static func unplaced(_ descriptors: [SettingDescriptor], in pane: AcePane) -> [String] {
        let named = Set(sections.values.flatMap { $0 }.flatMap { $0.settings })
        return descriptors.filter { !named.contains($0.id) && dropped[$0.id] == nil && fallbackPane(id: $0.id, area: $0.area) == pane }
            .map { $0.id }
    }

    /// Words the owner may search for that the titles do not carry.
    static let keywords: [String: String] = [
        "keyboard.key-remap": "remap keys shortcut swap caps lock",
        CopilotKey.settingID: "copilot key remap",
        "keyboard.flex-click-pressure": "click force firm light press",
        "keyboard.flex-haptic-strength": "haptic vibration feedback strength intensity click",
        "touchpad.force-click-threshold": "force click deep press pressure",
        "scroll.invert-touchpad": "natural scrolling direction reverse",
        "scroll.invert-touchscreen": "natural scrolling direction reverse",
        "scroll.invert-mouse": "natural scrolling direction reverse wheel",
        "keyboard.touchpad-quiet-after-typing": "palm typing ignore",
        GestureBindings.settingID: "edge swipe corner fingers gesture dock mission control",
        "touch.trackpad-gestures": "pinch zoom rotate swipe",
        PanelRefreshSetting.settingID: "hz 120 60 promotion refresh rate",
        FrameMeterSetting.settingID: "fps hud frame time overlay stutter",
        "performance.charge-limit": "charge limit 80 battery health",
        "performance.platform-profile": "fan performance quiet profile",
        "buttons.power-key": "power button lock hibernate",
        "buttons.volume-chord": "volume buttons screenshot",
        Catalog.postureRulesID: "tablet laptop fold posture rules",
        FieldHotKey.settingID: "mark problem shortcut report",
        Switch2Settings.connectionModeID: "switch 2 pro controller bluetooth pair auto reconnect manual",
        Switch2Settings.layoutID: "switch 2 pro controller xbox nintendo face buttons abxy",
        Switch2Settings.deadzoneID: "switch 2 pro controller stick analog deadzone drift",
        Switch2Settings.glMappingID: "switch 2 pro controller back paddle grip gl remap",
        Switch2Settings.grMappingID: "switch 2 pro controller back paddle grip gr remap",
        Switch2Button.capture.routeID: "switch 2 pro controller capture button screenshot",
        Switch2Button.capture.actionID: "switch 2 pro controller capture button screenshot action",
        Switch2Button.home.routeID: "switch 2 pro controller home button guide xbox games",
        Switch2Button.home.actionID: "switch 2 pro controller home button action",
        Switch2Button.c.routeID: "switch 2 pro controller c chat button",
        Switch2Button.c.actionID: "switch 2 pro controller c chat button action",
    ]

    /// Settings, actions and panes whose words contain every word of `query`, in pane order.
    public static func search(_ query: String, settings: [SettingDescriptor], actions: [ActionDescriptor] = []) -> [SearchHit] {
        let words = query.lowercased().split(whereSeparator: { !$0.isLetter && !$0.isNumber }).map(String.init)
        guard !words.isEmpty else { return [] }
        func matches(_ text: String) -> Bool { let t = text.lowercased(); return words.allSatisfy { t.contains($0) } }
        var hits: [SearchHit] = []
        for pane in AcePane.allCases {
            if matches(pane.title) { hits.append(SearchHit(pane: pane, section: "", id: nil, title: pane.title)) }
            let list = sections[pane] ?? []
            for d in settings where dropped[d.id] == nil && self.pane(of: d.id, area: d.area) == pane {
                guard matches(d.title + " " + d.detail + " " + (keywords[d.id] ?? "")) else { continue }
                let section = list.first { $0.settings.contains(d.id) }?.title ?? ""
                hits.append(SearchHit(pane: pane, section: section, id: d.id, title: d.title))
            }
            for a in actions where self.pane(of: a.id, area: a.area) == pane && matches(a.title + " " + a.detail) {
                hits.append(SearchHit(pane: pane, section: list.first { $0.actions.contains(a.id) }?.title ?? "", id: a.id, title: a.title))
            }
        }
        return hits
    }
}
