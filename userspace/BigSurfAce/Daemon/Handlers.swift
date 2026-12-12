// SPDX-License-Identifier: BSD-3-Clause
// Setting handlers: each one applies a setting to one driver class through
// that driver's whitelisted setProperties key and reads the value back from
// the driver's registry entry. A setting without a handler stays unavailable
// with its catalog reason.
//
// Drivers with a runtime setter today (2026-11-14):
//  - SAMTelemetry (drivers/SAMClients/SAMTelemetry.cpp:314) takes exactly one
//    numeric PlatformProfile 1..4 from an administrator, writes TMP, reads it
//    back, sends the FAN profile, and publishes PlatformProfile and
//    PlatformProfileValid (:366). NotReady until the SAM hub sends Ready;
//    IOError after a failed write (it has already tried a rollback).
//    It also takes ChargeLimit 50..100 alone: SAM battery command 0x0a,
//    100 adaptive charging, 50-99 a user limit; offered when SAM command 0x3a
//    has bit 4 (ChargeLimitSupported); ChargeLimit/ChargeLimitValid read back
//    the last limit SAM acknowledged, since SAM has no read for it.
//  - The cover touchpad's VoodooI2CPrecisionTouchpadHIDEventDriver takes
//    QuietTimeAfterTyping (ms, 0..2000, alone in the dictionary) and
//    publishes it back; each cover's touchpad is its own instance, and a
//    parked cover keeps its instance and value.
//  - SurfaceHIDDriver takes KeyRemap, an array of at most 32
//    {FromPage, FromUsage, ToPage, ToUsage} dictionaries, all or nothing, and
//    publishes it back in the same order. One driver serves every cover the
//    SAM HID nub attaches, so one table covers the Type Cover and the Flex.
//    KeyModifierSwap (Bool) and KeyFunctionRow ("special" or "standard"),
//    each alone in the dictionary, set the same driver's built-in rewrites
//    (Option/Command exchange, top row) and are published back.
//    KeyCopilotTarget (, one of KeyRemap.hpp kCopilotTargets' names, alone)
//    chooses what the Copilot key sends; published back. "action" sends
//    nothing and messages the touch agent, which performs keyboard.copilot-action
//    (CopilotKeyAction in its preferences); "fn" is Fn (Globe).
//    The Flex over
//    Bluetooth Flex keyboards expose the same properties through
//    FlexKeyboardHIDEventDriver; KeyboardBus watches both classes.
//  - USBMouseStopsTrackpad is ignored by the cover personalities
//    (ProcessUSBMouseStopsTrackpad false) and belongs to System Settings.
//  - BigSurfTouchAdapter (drivers/LPSS/HID/TouchAdapter.cpp setProperties)
//    takes one OSString setting alone in the dictionary, from an administrator
//    or the console user (settingKeys, :117): TouchOneFingerDrag, TouchMode,
//    TouchEdgeSwipes, TouchTrackpadGestures, TouchShellGestures, TouchProfile
//    and TouchRotation, with the values BigSurfTouch::applySetting
//    (TouchGestures.hpp:245) accepts; it applies from the next touch and
//    BigSurfTouch::publishGestures (TouchGestures.hpp:817) publishes each back
//    as a string; the edge-swipe counter is TouchEdgeSwipeCount. TouchRotation is the
//    touch agent's (it follows CGDisplayRotation), so aced only reads it.
//    BigSurfVirtualTouch exposes the same writable properties with
//    TouchRotation fixed at 0; TouchBus watches both classes.
//  - The Flex touchpad's VoodooI2CPrecisionTouchpadHIDEventDriver (92f7b73)
//    takes TouchpadHapticIntensity and TouchpadButtonPressThreshold, OSNumbers
//    within the instance's published ...Min/...Max, from an administrator or
//    the console user, and publishes each back; Unsupported on an instance
//    without the feature (the Type Cover's), so only instances that publish
//    the ...Min key are served. The device answers no feature GET: the
//    published value is the last one written.
//  - bigsurf-touch-keyboard (userspace/BigSurfTouch) is a per-user agent, not a
//    driver: aced writes its OnscreenKeyboard switch to the any-user
//    preferences of org.bigsurf.touch-keyboard (AgentPreferences in
//    DriverBus.swift), present only where the agent's LaunchAgent is installed.
//    The same agent (ShellAgent.swift setProfile) reads TouchAccessibilityProfile
//    ("auto", the default, or "off") and RawTouchApps (bundle IDs) there and
//    writes the adapter's TouchProfile from them.
//    Its scroll event tap reads ScrollInvertMouse, ScrollInvertTouchpad
//    and ScrollInvertTouchscreen (Bools, absent = false) there and inverts that
//    kind's scroll events relative to the system's Natural scrolling switch.
//  - bigsurf-pen-session (, drivers/LPSS/HID/Session/PenSession.cpp
//    loadSettings) reads PenPressureCurve, PenBarrelButton, PenEraser, PenTilt
//    and PenHoverCursor from the any-user preferences of org.bigsurf.pen-session
//    at start and on the Darwin notification org.bigsurf.pen-session.settings,
//    which AgentPreferences posts after each write. It takes an unknown string as
//    the default and an absent switch as on; the readback does the same.
//  - bigsurf-btusb, the Bluetooth bridge (, BridgeSettings.swift), reads
//    FlexAutomaticPairing (Bool, absent = on) from the any-user preferences of
//    org.bigsurf.bluetooth at start and on org.bigsurf.bluetooth.settings,
//    and publishes the value it uses in a notify state that BridgeBus reads
//    back. Bridges before bt-usb-030 publish nothing and leave the setting
//    unavailable.
//  - The same adapter takes TouchBindings with TouchBindingsGeneration, and
//    the touch agent reads TouchBindingActions: touch.gesture-bindings
//    (GestureBindingsHandler.swift) writes both.
//  - touch.posture-rules is aced's own (PostureRules.swift): stored like the
//    others, available while SAMTelemetry is present, and applied as sets of
//    the other settings when Telemetry.TabletMode changes.
//  - PlatformButtons (drivers/LPSS/Buttons/PlatformButtons.cpp setProperties) takes PowerKeyAction (lock-screen, native-power, count-only) or
//    VolumeChordAction (none, screenshot), one OSString alone in the
//    dictionary, from an administrator; BadArgument for any other value,
//    NotReady without EnableButtonInput. It publishes both back and counts
//    chords in VolumeChordCount. Kexts before it publish only PowerKeyAction.
//  - battery.mode-on-battery (, PowerSourceWatch.swift) is aced's own, on
//    SAMPowerSource: nothing is written to the driver; the engine holds
//    performance.engine-mode and performance.scheduler-mode at its mode while it
//    applies, and at saver while macOS's Low Power Mode is on (Engine.followPower).
//  - display.panel-refresh (, Shared/PanelRefreshSetting.swift) is the touch
//    agent's PanelRefreshRate; the agent configures the panel mode in the session.
//  - SurfaceSerialHubDriver's TypeCoverDeviceControl is a power operation, not
//    a setting; BigSurfBacklight is brightness, which System Settings owns.
import Foundation

public struct SettingHandler {
    public let settingID: String
    /// IOKit class whose instances take the value (IOServiceMatching).
    public let className: String
    public let apply: (SettingValue, DriverService) -> Int32
    /// The value the driver reports now, or nil when it publishes none.
    public let readback: (DriverService) -> SettingValue?
    /// IOReturn codes after which the same value may succeed later.
    public let retryable: Set<Int32>
    /// When set, the setting is unavailable with this reason while no instance
    /// of `className` is present (hardware that is built in or absent, rather
    /// than a cover that comes and goes); a stored value still waits for it.
    public let absentReason: String?
    /// Whether an instance of `className` has this setting at all (one class
    /// serves the Type Cover's and the Flex's touchpads; only the Flex has
    /// haptics). Instances it rejects are neither written nor counted.
    public let serves: (DriverService) -> Bool
    /// The catalog kind narrowed to what an instance publishes (its range).
    public let liveKind: ((SettingKind, DriverService) -> SettingKind)?
    /// The boot argument that sets this value for the current boot (as it
    /// appears in kern.bootargs), or nil. While it returns one, aced does not
    /// reapply the stored value when an instance appears and reports the live
    /// value; a set by the owner still writes and is stored.
    public let bootHold: () -> String?
    /// Set for a choice setting whose catalog offers `defaultChoice`: setting
    /// it removes the stored value and writes nothing, and while nothing is
    /// stored the setting reads `defaultChoice` with apply state engineDefault
    /// and this closure's text about the live value as its detail.
    public let defaultLive: ((DriverService) -> String?)?
    public static let defaultChoice = "default"
    /// Whether the instance holds `value` now, for a setting whose stored value is
    /// not what the driver reads back (a gesture list compiled against the layout);
    /// nil compares `readback` with the value.
    public let matches: ((SettingValue, DriverService) -> Bool)?
    /// The value applied while nothing is stored (the system gesture preset)
    /// and its name; nil leaves the driver's own default.
    public let fallback: (value: SettingValue, title: String)?
    /// Takes the session layout: set when aced starts and on every new
    /// report; the instances are then rewritten where `matches` no longer holds.
    public let followLayout: ((SystemLayout) -> Void)?
    /// Receives the live serving instances before each apply so multi-instance
    /// generation-coupled settings (`touch.gesture-bindings`) keep one shared
    /// generation across present services.
    public let followInstances: (([DriverService]) -> Void)?
    /// Whether writing `value` needs the session's reported layout (its vocabulary,
    /// ): while aced has none (nothing stored, no report this run) an instance
    /// that appears waits, and the first report writes it; nil never waits.
    public let needsLayout: ((SettingValue) -> Bool)?
    /// What a refusal with this IOReturn code means, in words, for the refusal message
    /// and the apply detail (the rate the panel does not publish); nil names the code.
    public let refusalDetail: ((Int32) -> String?)?
    /// Whether a stored value the instances took is in effect (the panel runs the stored
    /// rate, as the touch agent reports it): nil when it is, else whether it was refused and why.
    /// While it returns one, the apply state is that instead of applied; nil never asks.
    public let confirm: ((SettingValue) -> (refused: Bool, detail: String)?)?

    public init(settingID: String, className: String, apply: @escaping (SettingValue, DriverService) -> Int32,
                readback: @escaping (DriverService) -> SettingValue?, retryable: Set<Int32>,
                absentReason: String? = nil, serves: @escaping (DriverService) -> Bool = { _ in true },
                liveKind: ((SettingKind, DriverService) -> SettingKind)? = nil,
                bootHold: @escaping () -> String? = { nil },
                defaultLive: ((DriverService) -> String?)? = nil,
                matches: ((SettingValue, DriverService) -> Bool)? = nil,
                fallback: (value: SettingValue, title: String)? = nil, followLayout: ((SystemLayout) -> Void)? = nil,
                followInstances: (([DriverService]) -> Void)? = nil,
                needsLayout: ((SettingValue) -> Bool)? = nil, refusalDetail: ((Int32) -> String?)? = nil,
                confirm: ((SettingValue) -> (refused: Bool, detail: String)?)? = nil) {
        self.settingID = settingID; self.className = className; self.apply = apply
        self.readback = readback; self.retryable = retryable; self.absentReason = absentReason
        self.serves = serves; self.liveKind = liveKind; self.bootHold = bootHold; self.defaultLive = defaultLive
        self.matches = matches; self.fallback = fallback; self.followLayout = followLayout
        self.followInstances = followInstances; self.needsLayout = needsLayout
        self.refusalDetail = refusalDetail; self.confirm = confirm
    }

    /// The refusal in words: the handler's own, else the code's name.
    public func refusal(_ code: Int32) -> String { refusalDetail?(code) ?? IOReturnCode.name(code) }

    /// Whether `value` is this setting's Default choice (never stored, never written).
    public func isDefault(_ value: SettingValue) -> Bool {
        defaultLive != nil && value == .choice(Self.defaultChoice)
    }
}

public enum Handlers {
    /// Linux surface_platform_profile.c TMP values.
    static let platformProfiles: [String: Int] = ["balanced": 1, "battery-saver": 2, "better-performance": 3,
                                                  "best-performance": 4]

    public static let samPlatformProfile = SettingHandler(
        settingID: "performance.platform-profile", className: "SAMTelemetry",
        apply: { value, service in
            guard case .choice(let id) = value, let profile = platformProfiles[id] else { return IOReturnCode.badArgument }
            // The driver rejects any other key in the same dictionary.
            return service.setProperties(["PlatformProfile": NSNumber(value: Int32(profile))])
        },
        readback: { service in
            guard (service.property("PlatformProfileValid") as? Bool) == true,
                  let n = (service.property("PlatformProfile") as? NSNumber)?.intValue,
                  let id = platformProfiles.first(where: { $0.value == n })?.key else { return nil }
            return .choice(id)
        },
        retryable: [IOReturnCode.notReady, IOReturnCode.ioError])

    /// SAMTelemetry's ChargeLimit, 50..100 alone in the dictionary (100 is adaptive charging), sent as
    /// SAM battery command 0x0a. SAM cannot read the mode back, so the readback is the last limit SAM
    /// acknowledged (ChargeLimitValid). An instance whose protection policy (SAM command 0x3a) lacks bit 4
    /// publishes ChargeLimitSupported false and is not served; before the policy is read it is served and
    /// the driver reads the policy on the first write.
    public static let samChargeLimit = SettingHandler(
        settingID: "performance.charge-limit", className: "SAMTelemetry",
        apply: { value, service in
            guard case .integer(let limit) = value, (50...100).contains(limit) else { return IOReturnCode.badArgument }
            return service.setProperties(["ChargeLimit": NSNumber(value: UInt32(limit))])
        },
        readback: { service in
            guard (service.property("ChargeLimitValid") as? Bool) == true,
                  let n = (service.property("ChargeLimit") as? NSNumber)?.intValue else { return nil }
            return .integer(n)
        },
        retryable: [IOReturnCode.notReady, IOReturnCode.ioError],
        absentReason: "SAM's protection policy (command 0x3a) does not offer the charge limit (bit 4), "
            + "or SAMTelemetry is not loaded.",
        serves: { ($0.property("ChargeLimitSupported") as? Bool) != false })

    public static let touchpadQuietTime = SettingHandler(
        settingID: "keyboard.touchpad-quiet-after-typing", className: "VoodooI2CPrecisionTouchpadHIDEventDriver",
        apply: { value, service in
            guard case .integer(let ms) = value, (0...2000).contains(ms) else { return IOReturnCode.badArgument }
            return service.setProperties(["QuietTimeAfterTyping": NSNumber(value: UInt32(ms))])
        },
        readback: { service in
            (service.property("QuietTimeAfterTyping") as? NSNumber).map { .integer($0.intValue) }
        },
        retryable: [])

    static let remapKeys = ["FromPage", "FromUsage", "ToPage", "ToUsage"]

    public static let keyRemap = SettingHandler(
        settingID: "keyboard.key-remap", className: "SurfaceHIDDriver",
        apply: { value, service in
            guard case .usageMap(let pairs) = value else { return IOReturnCode.badArgument }
            let table: [[String: NSNumber]] = pairs.map {
                ["FromPage": NSNumber(value: $0.fromPage), "FromUsage": NSNumber(value: $0.fromUsage),
                 "ToPage": NSNumber(value: $0.toPage), "ToUsage": NSNumber(value: $0.toUsage)]
            }
            return service.setProperties(["KeyRemap": table])
        },
        readback: { service in
            guard let list = service.property("KeyRemap") as? [[String: Any]] else { return nil }
            var pairs: [UsagePair] = []
            for entry in list {
                let n = remapKeys.compactMap { (entry[$0] as? NSNumber)?.uint32Value }
                guard n.count == 4 else { return nil }
                pairs.append(UsagePair(fromPage: n[0], fromUsage: n[1], toPage: n[2], toUsage: n[3]))
            }
            return .usageMap(pairs)
        },
        retryable: [IOReturnCode.notReady])

    /// The cover driver's built-in rewrites beside KeyRemap (KeyRemap.hpp
    /// KeyOptions): each key alone in the dictionary, published back.
    public static let modifierSwap = SettingHandler(
        settingID: "keyboard.swap-option-command", className: "SurfaceHIDDriver",
        apply: { value, service in
            guard case .bool(let on) = value else { return IOReturnCode.badArgument }
            return service.setProperties(["KeyModifierSwap": on])
        },
        readback: { service in (service.property("KeyModifierSwap") as? Bool).map { .bool($0) } },
        retryable: [IOReturnCode.notReady])

    static let functionRows: Set<String> = ["special", "standard"]

    public static let functionRow = SettingHandler(
        settingID: "keyboard.function-keys", className: "SurfaceHIDDriver",
        apply: { value, service in
            guard case .choice(let row) = value, functionRows.contains(row) else { return IOReturnCode.badArgument }
            return service.setProperties(["KeyFunctionRow": row])
        },
        readback: { service in
            (service.property("KeyFunctionRow") as? String).flatMap { functionRows.contains($0) ? .choice($0) : nil }
        },
        retryable: [IOReturnCode.notReady])

    /// KeyRemap.hpp kCopilotTargets, in its order (action fn).
    public static let copilotTargets = ["as-sent", "none", "right-command", "right-option", "right-control",
                                        "context-menu", "f13", "f14", "f15", "f16", "f17", "f18", "f19", "action", "fn"]

    public static let copilotKey = copilotKey(agent: liveTouchAgent)

    /// `agent` is the touch agent's preferences, nil where it is not installed: "action"
    /// is then refused as unsupported, since nothing would perform the key's action.
    public static func copilotKey(agent: @escaping () -> DriverService?) -> SettingHandler {
        SettingHandler(
        settingID: CopilotKey.settingID, className: "SurfaceHIDDriver",
        apply: { value, service in
            guard case .choice(let target) = value, copilotTargets.contains(target) else { return IOReturnCode.badArgument }
            if target == CopilotKey.actionTarget && agent() == nil { return IOReturnCode.unsupported }
            return service.setProperties(["KeyCopilotTarget": target])
        },
        readback: { service in
            (service.property("KeyCopilotTarget") as? String).flatMap { copilotTargets.contains($0) ? .choice($0) : nil }
        },
        retryable: [IOReturnCode.notReady])
    }

    /// the Copilot key's action, in the touch agent's preferences (CopilotKeyAction,
    /// one entry of the gesture table's form, GestureBindings.agentEntry), read by the agent
    /// at every press. Refused as unsupported while the agent's reported vocabulary lacks
    /// `copilot-key` or the action's type (an agent older than never sees the key);
    /// rewritten when a new layout report brings one.
    public static func copilotAction(layout fixed: (() -> SystemLayout)? = nil) -> SettingHandler {
        let cell = LayoutCell()
        let layout = fixed ?? { cell.layout }
        func read(_ service: DriverService) -> SettingValue? {
            (service.property(copilotActionKey) as? [String: Any]).flatMap(GestureBindings.action(fromEntry:)).map { .action($0) }
        }
        return SettingHandler(
        settingID: CopilotKey.actionSettingID, className: AgentPreferences.touchKeyboardClass,
        apply: { value, service in
            guard case .action(let a) = value, GestureBindings.standaloneProblem(a) == nil else { return IOReturnCode.badArgument }
            let vocabulary = Set(layout().vocabulary ?? [])
            guard vocabulary.contains("copilot-key"), a.type == "none" || vocabulary.contains(a.type) else { return IOReturnCode.unsupported }
            // As for a gesture: no hot corner macOS has set to the screen saver, display sleep or lock.
            if GestureBindings.layoutProblem([GestureBinding(.tap(fingers: 3), a)], layout()) != nil { return IOReturnCode.unsupported }
            return service.setProperties([copilotActionKey: GestureBindings.agentEntry(a)])
        },
        readback: read,
        retryable: [IOReturnCode.notReady],
        absentReason: agentAbsent,
        matches: { value, service in read(service) == value },
        followLayout: { cell.layout = $0 },
        // copilot-key is in the vocabulary only: every action waits for the agent's report.
        needsLayout: fixed != nil ? nil : { _ in true })
    }
    /// the panel refresh rate, the touch agent's PanelRefreshRate (Shared/PanelRefreshSetting.swift).
    /// Refused as unsupported while the agent's last report lacks `panel-refresh` (no agent that
    /// switches the rate) or the rate's `panel-refresh-<Hz>` (the panel publishes no such mode at
    /// its current size); each refusal says which. Rewritten when a new report brings the rate.
    /// `promotion` (the variable-refresh mode) is stored as the String "promotion".
    public static func panelRefresh(layout fixed: (() -> SystemLayout)? = nil) -> SettingHandler {
        let cell = LayoutCell()
        let layout = fixed ?? { cell.layout }
        let wanted = RateCell()
        func read(_ service: DriverService) -> SettingValue? {
            PanelRefreshSetting.choice(stored: service.property(PanelRefreshSetting.key)).map { .choice($0) }
        }
        return SettingHandler(
        settingID: PanelRefreshSetting.settingID, className: AgentPreferences.touchKeyboardClass,
        apply: { value, service in
            guard case .choice(let c) = value, let stored = PanelRefreshSetting.stored(c) else { return IOReturnCode.badArgument }
            wanted.id = c
            if PanelRefreshSetting.problem(c, vocabulary: layout().vocabulary) != nil { return IOReturnCode.unsupported }
            return service.setProperties([PanelRefreshSetting.key: stored])
        },
        readback: read,
        retryable: [IOReturnCode.notReady],
        absentReason: agentAbsent,
        matches: { value, service in
            guard case .choice(let c) = value else { return false }
            return read(service) == value && PanelRefreshSetting.problem(c, vocabulary: layout().vocabulary) == nil
        },
        followLayout: { cell.layout = $0 },
        // The rates are in the vocabulary only: a stored rate waits for the agent's report.
        needsLayout: fixed != nil ? nil : { _ in true },
        refusalDetail: { code in
            guard code == IOReturnCode.unsupported, let id = wanted.id else { return nil }
            return PanelRefreshSetting.problem(id, vocabulary: layout().vocabulary)
        },
        // Written is not applied: applied only while the agent reports the panel at the stored rate.
        confirm: { value in
            guard case .choice(let c) = value else { return nil }
            return PanelRefreshSetting.confirmation(c, vocabulary: layout().vocabulary)
        })
    }
    public static let panelRefreshRate = panelRefresh()
    /// The choice of the last write, for the refusal's words.
    final class RateCell { var id: String? }

    public static let copilotActionKey = "CopilotKeyAction"
    public static let copilotKeyAction = copilotAction()

    /// One Slim Pen top-button gesture's action in the touch agent preferences.
    /// The same standalone action validation, agent vocabulary and layout
    /// safety rules as the Copilot key apply to click, double-click and hold.
    public static func penTopButtonAction(settingID: String, key: String,
                                          layout fixed: (() -> SystemLayout)? = nil) -> SettingHandler {
        let cell = LayoutCell()
        let layout = fixed ?? { cell.layout }
        func read(_ service: DriverService) -> SettingValue? {
            (service.property(key) as? [String: Any]).flatMap(GestureBindings.action(fromEntry:)).map { .action($0) }
        }
        return SettingHandler(
        settingID: settingID, className: AgentPreferences.touchKeyboardClass,
        apply: { value, service in
            guard case .action(let action) = value, GestureBindings.standaloneProblem(action) == nil else {
                return IOReturnCode.badArgument
            }
            let vocabulary = Set(layout().vocabulary ?? [])
            guard vocabulary.contains("pen-top-button"), action.type == "none" || vocabulary.contains(action.type) else {
                return IOReturnCode.unsupported
            }
            if GestureBindings.layoutProblem([GestureBinding(.tap(fingers: 3), action)], layout()) != nil {
                return IOReturnCode.unsupported
            }
            return service.setProperties([key: GestureBindings.agentEntry(action)])
        },
        readback: read,
        retryable: [IOReturnCode.notReady],
        absentReason: agentAbsent,
        matches: { value, service in read(service) == value },
        followLayout: { cell.layout = $0 },
        needsLayout: fixed != nil ? nil : { _ in true })
    }
    public static let penTopButtonClick = penTopButtonAction(settingID: PenTopButton.clickSettingID, key: PenTopButton.clickKey)
    public static let penTopButtonDoubleClick = penTopButtonAction(settingID: PenTopButton.doubleClickSettingID,
                                                                   key: PenTopButton.doubleClickKey)
    public static let penTopButtonHold = penTopButtonAction(settingID: PenTopButton.holdSettingID, key: PenTopButton.holdKey)

    static let oneFingerModes: Set<String> = ["pointer", "scroll"]

    public static let touchOneFingerDrag = SettingHandler(
        settingID: "touch.one-finger-drag", className: "BigSurfTouchAdapter",
        apply: { value, service in
            guard case .choice(let mode) = value, oneFingerModes.contains(mode) else { return IOReturnCode.badArgument }
            // The adapter takes the key only alone in the dictionary.
            return service.setProperties(["TouchOneFingerDrag": mode])
        },
        readback: { service in
            (service.property("TouchOneFingerDrag") as? String).flatMap { oneFingerModes.contains($0) ? .choice($0) : nil }
        },
        retryable: [IOReturnCode.notReady],
        absentReason: touchAbsent)

    public static let onscreenKeyboard = SettingHandler(
        settingID: "touch.onscreen-keyboard", className: AgentPreferences.touchKeyboardClass,
        apply: { value, service in
            guard case .bool(let on) = value else { return IOReturnCode.badArgument }
            return service.setProperties([AgentPreferences.onscreenKeyboardKey: on])
        },
        readback: { service in
            // The agent shows the keyboard unless the switch is off.
            .bool((service.property(AgentPreferences.onscreenKeyboardKey) as? Bool) ?? true)
        },
        retryable: [],
        absentReason: "The on-screen keyboard agent (bigsurf-touch-keyboard) is not installed on this Mac.")

    static let touchAbsent = "The touch driver (BigSurfTouchAdapter) is not running on this Mac."
    static let agentAbsent = "The touch agent (bigsurf-touch-keyboard) is not installed on this Mac."

    /// One of the adapter's string settings: `values` are the strings applySetting accepts.
    static func touchString(_ id: String, key: String, _ values: Set<String>) -> SettingHandler {
        SettingHandler(
            settingID: id, className: "BigSurfTouchAdapter",
            apply: { value, service in
                guard case .choice(let v) = value, values.contains(v) else { return IOReturnCode.badArgument }
                return service.setProperties([key: v])
            },
            readback: { service in (service.property(key) as? String).flatMap { values.contains($0) ? .choice($0) : nil } },
            retryable: [IOReturnCode.notReady], absentReason: touchAbsent)
    }

    public static let touchMode = touchString("touch.mode", key: "TouchMode",
                                              ["direct-pointer+trackpad-gestures", "direct-pointer", "trackpad", "off"])
    public static let touchEdgeSwipes = touchString("touch.edge-swipe-actions", key: "TouchEdgeSwipes", ["trackpad", "none"])
    /// formatTrackpad's canonical strings (zoom, rotate, multi in that order; all three is "all").
    public static let touchTrackpadGestures = touchString(
        "touch.trackpad-gestures", key: "TouchTrackpadGestures",
        ["all", "none", "zoom", "rotate", "multi", "zoom,rotate", "zoom,multi", "rotate,multi"])
    public static let touchShellGestures = touchString("touch.shell-gestures", key: "TouchShellGestures",
                                                       ["trackpad", "windows"])
    public static let touchProfile = touchString("touch.profile", key: "TouchProfile", ["standard", "accessibility", "raw"])

    public static let touchRotation = SettingHandler(
        settingID: "touch.rotation", className: "BigSurfTouchAdapter",
        apply: { _, _ in IOReturnCode.badArgument },
        readback: { service in
            (service.property("TouchRotation") as? String).flatMap { Int($0) }
                .flatMap { [0, 90, 180, 270].contains($0) ? .integer($0) : nil }
        },
        retryable: [], absentReason: touchAbsent,
        // BigSurfVirtualTouch keeps TouchRotation at 0 for remote logical coordinates;
        // touch.rotation reports only the built-in panel's TouchRotation.
        serves: { $0.property("VirtualTouchClientOpen") == nil })

    public static let touchAutomaticProfile = SettingHandler(
        settingID: "touch.automatic-profile", className: AgentPreferences.touchKeyboardClass,
        apply: { value, service in
            guard case .choice(let v) = value, v == "auto" || v == "off" else { return IOReturnCode.badArgument }
            return service.setProperties([AgentPreferences.accessibilityProfileKey: v])
        },
        readback: { service in
            // The agent treats anything but "auto" as off and an absent key as "auto".
            .choice((service.property(AgentPreferences.accessibilityProfileKey) as? String ?? "auto") == "auto" ? "auto" : "off")
        },
        retryable: [], absentReason: agentAbsent)

    public static let touchRawApps = SettingHandler(
        settingID: "touch.raw-apps", className: AgentPreferences.touchKeyboardClass,
        apply: { value, service in
            guard case .textList(let ids) = value else { return IOReturnCode.badArgument }
            return service.setProperties([AgentPreferences.rawTouchAppsKey: ids])
        },
        readback: { service in .textList(service.property(AgentPreferences.rawTouchAppsKey) as? [String] ?? []) },
        retryable: [], absentReason: agentAbsent)

    /// one of the touch agent's scroll inversions: a Bool written alone, absent = not inverted.
    static func scrollInvert(_ id: String, key: String) -> SettingHandler {
        SettingHandler(
            settingID: id, className: AgentPreferences.touchKeyboardClass,
            apply: { value, service in
                guard case .bool(let on) = value else { return IOReturnCode.badArgument }
                return service.setProperties([key: on])
            },
            readback: { service in .bool((service.property(key) as? Bool) ?? false) },
            retryable: [], absentReason: agentAbsent)
    }

    public static let scrollInvertMouse = scrollInvert("scroll.invert-mouse", key: AgentPreferences.scrollInvertMouseKey)
    public static let scrollInvertTouchpad = scrollInvert("scroll.invert-touchpad",
                                                          key: AgentPreferences.scrollInvertTouchpadKey)
    public static let scrollInvertTouchscreen = scrollInvert("scroll.invert-touchscreen",
                                                             key: AgentPreferences.scrollInvertTouchscreenKey)

    static let penAbsent = "The pen helper (bigsurf-pen-session) is not installed on this Mac."

    /// One of the pen helper's string preferences (PenSettings.hpp parse); `fallback` is its default.
    static func penChoice(_ id: String, key: String, _ values: Set<String>, fallback: String) -> SettingHandler {
        SettingHandler(
            settingID: id, className: AgentPreferences.penSessionClass,
            apply: { value, service in
                guard case .choice(let v) = value, values.contains(v) else { return IOReturnCode.badArgument }
                return service.setProperties([key: v])
            },
            readback: { service in
                .choice((service.property(key) as? String).flatMap { values.contains($0) ? $0 : nil } ?? fallback)
            },
            retryable: [], absentReason: penAbsent)
    }

    /// One of the pen helper's switches; absent is on.
    static func penSwitch(_ id: String, key: String) -> SettingHandler {
        SettingHandler(
            settingID: id, className: AgentPreferences.penSessionClass,
            apply: { value, service in
                guard case .bool(let on) = value else { return IOReturnCode.badArgument }
                return service.setProperties([key: on])
            },
            readback: { service in .bool((service.property(key) as? Bool) ?? true) },
            retryable: [], absentReason: penAbsent)
    }

    public static let penPressureCurve = penChoice("pen.pressure-curve", key: AgentPreferences.penPressureCurveKey,
                                                   ["soft", "linear", "firm", "custom"], fallback: "linear")
    /// the custom curve's control points, as the four numbers the helper reads
    /// (PenSession.cpp `preference` for PenPressureCurvePoints); unset reads back as linear.
    public static let penPressureCurvePoints = SettingHandler(
        settingID: "pen.pressure-curve-points", className: AgentPreferences.penSessionClass,
        apply: { value, service in
            guard case .curve(let c) = value, c.problem == nil else { return IOReturnCode.badArgument }
            return service.setProperties([AgentPreferences.penPressureCurvePointsKey: c.unitPoints])
        },
        readback: { service in
            .curve((service.property(AgentPreferences.penPressureCurvePointsKey) as? [NSNumber])
                .flatMap { PressureCurve(unitPoints: $0.map { $0.doubleValue }) } ?? .linear)
        },
        retryable: [], absentReason: penAbsent)
    public static let penBarrelButton = penChoice("pen.barrel-button", key: AgentPreferences.penBarrelButtonKey,
                                                  ["right-click", "middle-click", "eraser", "none"], fallback: "right-click")
    public static let penEraser = penChoice("pen.eraser", key: AgentPreferences.penEraserKey,
                                            ["erase", "undo", "none"], fallback: "erase")
    public static let penTilt = penSwitch("pen.tilt", key: AgentPreferences.penTiltKey)
    public static let penHoverCursor = penSwitch("pen.hover-cursor", key: AgentPreferences.penHoverCursorKey)

    /// A Flex touchpad setting: an OSNumber within the instance's Min/Max keys.
    static func flexTouchpad(_ id: String, key: String) -> SettingHandler {
        func range(_ service: DriverService) -> ClosedRange<Int>? {
            guard let lo = (service.property(key + "Min") as? NSNumber)?.intValue,
                  let hi = (service.property(key + "Max") as? NSNumber)?.intValue, lo <= hi else { return nil }
            return lo...hi
        }
        return SettingHandler(
            settingID: id, className: "VoodooI2CPrecisionTouchpadHIDEventDriver",
            apply: { value, service in
                guard case .integer(let v) = value, let r = range(service), r.contains(v) else { return IOReturnCode.badArgument }
                return service.setProperties([key: NSNumber(value: UInt32(v))])
            },
            readback: { service in (service.property(key) as? NSNumber).map { .integer($0.intValue) } },
            retryable: [],
            serves: { range($0) != nil },
            liveKind: { kind, service in
                guard let r = range(service) else { return kind }
                var k = kind; k.minimum = r.lowerBound; k.maximum = r.upperBound; return k
            })
    }

    public static let forceClickThreshold = flexTouchpad("touchpad.force-click-threshold", key: "TouchpadForceClickThreshold")
    public static let flexHapticIntensity = flexTouchpad("keyboard.flex-haptic-strength", key: "TouchpadHapticIntensity")
    public static let flexButtonThreshold = flexTouchpad("keyboard.flex-click-pressure", key: "TouchpadButtonPressThreshold")

    /// One of PlatformButtons' string settings (, drivers/LPSS/Buttons
    /// PlatformButtons.cpp setProperties, ButtonReports.hpp parse). Served only
    /// by an instance that publishes VolumeChordAction (older kexts fix the
    /// power key at start and have no setter) with ButtonInputEnabled; otherwise
    /// the setting stays unavailable with its catalog reason.
    static func buttons(_ id: String, key: String, _ values: Set<String>) -> SettingHandler {
        SettingHandler(
            settingID: id, className: "PlatformButtons",
            apply: { value, service in
                guard case .choice(let v) = value, values.contains(v) else { return IOReturnCode.badArgument }
                return service.setProperties([key: v])
            },
            readback: { service in (service.property(key) as? String).flatMap { values.contains($0) ? .choice($0) : nil } },
            retryable: [IOReturnCode.notReady],
            absentReason: Catalog.descriptor(id)?.unavailableReason,
            serves: { service in
                service.property("VolumeChordAction") is String && (service.property("ButtonInputEnabled") as? Bool) == true
            })
    }

    public static let powerKey = buttons("buttons.power-key", key: "PowerKeyAction",
                                         ["lock-screen", "native-power", "count-only"])
    public static let volumeChord = buttons("buttons.volume-chord", key: "VolumeChordAction", ["none", "screenshot"])

    /// The Bluetooth bridge's automatic Flex pairing (BridgeSettings.swift).
    /// NotReady: the bridge did not publish the value in time; retried.
    public static let flexAutomaticPairing = SettingHandler(
        settingID: "keyboard.flex-automatic-pairing", className: BridgeSettings.className,
        apply: { value, service in
            guard case .bool(let on) = value else { return IOReturnCode.badArgument }
            return service.setProperties([BridgeSettings.automaticPairingKey: on])
        },
        readback: { service in (service.property(BridgeSettings.automaticPairingKey) as? Bool).map { .bool($0) } },
        retryable: [IOReturnCode.notReady],
        absentReason: String(BridgeSettings.notRunning.dropLast()) + ", or it is a build that does not publish "
            + "FlexAutomaticPairing (before bt-usb-030).")

    /// One of bigsurf-switch2's string preferences (Switch2Daemon.swift); `fallback` is its default.
    static func switch2Choice(_ id: String, key: String, _ values: Set<String>, fallback: String) -> SettingHandler {
        SettingHandler(
            settingID: id, className: Switch2Settings.className,
            apply: { value, service in
                guard case .choice(let v) = value, values.contains(v) else { return IOReturnCode.badArgument }
                return service.setProperties([key: v])
            },
            readback: { service in
                .choice((service.property(key) as? String).flatMap { values.contains($0) ? $0 : nil } ?? fallback)
            },
            retryable: [IOReturnCode.notReady],
            absentReason: Switch2Settings.notRunning)
    }

    public static let switch2ConnectionMode = switch2Choice(
        Switch2Settings.connectionModeID, key: Switch2Settings.connectionModeKey,
        Switch2Settings.connectionModeValues, fallback: Switch2Settings.defaultConnectionMode)

    public static let switch2Layout = switch2Choice(
        Switch2Settings.layoutID, key: Switch2Settings.layoutKey,
        Switch2Settings.layoutValues, fallback: Switch2Settings.defaultLayout)

    public static let switch2Deadzone = SettingHandler(
        settingID: Switch2Settings.deadzoneID, className: Switch2Settings.className,
        apply: { value, service in
            guard case .integer(let pct) = value, Switch2Settings.deadzoneRange.contains(pct) else {
                return IOReturnCode.badArgument
            }
            return service.setProperties([Switch2Settings.deadzoneKey: NSNumber(value: pct)])
        },
        readback: { service in
            if let n = (service.property(Switch2Settings.deadzoneKey) as? NSNumber)?.intValue,
               Switch2Settings.deadzoneRange.contains(n) {
                return .integer(n)
            }
            return .integer(Switch2Settings.defaultDeadzone)
        },
        retryable: [IOReturnCode.notReady],
        absentReason: Switch2Settings.notRunning)

    public static let switch2GLMapping = switch2Choice(
        Switch2Settings.glMappingID, key: Switch2Settings.glMappingKey,
        Switch2Settings.paddleMappingValues, fallback: Switch2Settings.defaultPaddleMapping)

    public static let switch2GRMapping = switch2Choice(
        Switch2Settings.grMappingID, key: Switch2Settings.grMappingKey,
        Switch2Settings.paddleMappingValues, fallback: Switch2Settings.defaultPaddleMapping)

    /// Where bigsurf-switch2 sends a press of `button` (CaptureRoute, HomeRoute, CRoute):
    /// "pad", "ace" or "none"; the daemon refuses "pad" for Capture as well.
    static func switch2Route(_ button: Switch2Button) -> SettingHandler {
        switch2Choice(button.routeID, key: button.routeKey, button.routeValues, fallback: button.defaultRoute)
    }

    /// The action the Ace app runs for a press of `button` routed to it, stored as one
    /// gesture-table entry (GestureBindings.agentEntry) beside the route so the mapping
    /// lives in one domain; bigsurf-switch2 does not read it. Only the actions the app
    /// performs itself are accepted (Switch2Settings.aceActionTypes).
    static func switch2Action(_ button: Switch2Button) -> SettingHandler {
        func read(_ service: DriverService) -> SettingValue {
            .action((service.property(button.actionKey) as? [String: Any]).flatMap(GestureBindings.action(fromEntry:))
                .flatMap(Switch2Settings.aceAction) ?? button.defaultAction)
        }
        return SettingHandler(
            settingID: button.actionID, className: Switch2Settings.className,
            apply: { value, service in
                guard case .action(let a) = value, Switch2Settings.aceAction(a) != nil else { return IOReturnCode.badArgument }
                return service.setProperties([button.actionKey: GestureBindings.agentEntry(a)])
            },
            readback: read,
            retryable: [IOReturnCode.notReady],
            absentReason: Switch2Settings.notRunning,
            matches: { value, service in read(service) == value })
    }

    public static let switch2Routes = Switch2Button.allCases.map(switch2Route)
    public static let switch2Actions = Switch2Button.allCases.map(switch2Action)

    /// bigsurf-schedd's owner mode (PerformanceModes.swift). NotReady:
    /// the daemon did not answer; retried.
    public static let schedulerMode = SettingHandler(
        settingID: "performance.scheduler-mode", className: PerformanceModes.schedulerClass,
        apply: { value, service in
            guard case .choice(let mode) = value else { return IOReturnCode.badArgument }
            return service.setProperties([PerformanceModes.schedulerModeKey: mode])
        },
        readback: { service in (service.property(PerformanceModes.schedulerModeKey) as? String).map { .choice($0) } },
        retryable: [IOReturnCode.notReady],
        absentReason: PerformanceModes.schedulerAbsent)

    /// the BigSurfPower engine's mode while bigsurf-schedd is not running
    /// (PerformanceModes.swift). Busy: the engine left the dynamic state. A
    /// boot whose kern.bootargs carries bsp-mode= or bsp-engine=0 keeps its
    /// mode: the stored one is not reapplied (PerformanceModes.engineBootHold).
    /// Default clears the stored mode and writes nothing: kern.bigsurf_power.mode
    /// has no operation that drops a request (it takes performance, balanced or
    /// saver), so the engine keeps its mode until the next boot's bsp-mode= or
    /// its own default (performance).
    public static let engineMode = engineMode(bootHold: { PerformanceModes.liveEngineBootHold })

    public static func engineMode(bootHold: @escaping () -> String?) -> SettingHandler { SettingHandler(
        settingID: "performance.engine-mode", className: PerformanceModes.engineClass,
        apply: { value, service in
            guard case .choice(let mode) = value else { return IOReturnCode.badArgument }
            return service.setProperties([PerformanceModes.engineModeKey: mode])
        },
        readback: { service in (service.property(PerformanceModes.engineModeKey) as? String).map { .choice($0) } },
        retryable: [],
        absentReason: PerformanceModes.engineAbsent,
        bootHold: bootHold,
        defaultLive: { service in (service.property(PerformanceModes.engineModeKey) as? String).map { "live mode " + $0 } }) }

    public static let installed: [SettingHandler] = [samPlatformProfile, samChargeLimit, engineMode, schedulerMode, touchpadQuietTime, keyRemap, modifierSwap, functionRow, copilotKey, copilotKeyAction,
                                                     touchOneFingerDrag, onscreenKeyboard, touchMode, touchEdgeSwipes,
                                                     touchTrackpadGestures, touchShellGestures, touchProfile,
                                                     touchGestureBindings, touchRotation, touchAutomaticProfile, touchRawApps,
                                                     scrollInvertMouse, scrollInvertTouchpad, scrollInvertTouchscreen,
                                                     forceClickThreshold, flexHapticIntensity, flexButtonThreshold,
                                                     penPressureCurve, penPressureCurvePoints, penBarrelButton, penEraser, penTilt, penHoverCursor,
                                                     penTopButtonClick, penTopButtonDoubleClick, penTopButtonHold,
                                                     powerKey, volumeChord, flexAutomaticPairing, PostureRules.handler,
                                                     fieldMarkHotkey, PowerSource.batteryMode,
                                                     panelRefreshRate, frameMeter,
                                                     switch2ConnectionMode, switch2Layout, switch2Deadzone,
                                                     switch2GLMapping, switch2GRMapping] + switch2Routes + switch2Actions
}
