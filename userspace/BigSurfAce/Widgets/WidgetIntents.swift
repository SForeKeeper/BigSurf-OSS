// SPDX-License-Identifier: BSD-3-Clause
// Interactive macOS AppIntents for SurfaceQuickControlsWidget.
// Each intent runs in-process inside BigSurfAceWidgets.appex without foregrounding
// BigSurf Ace.app, writes widget-intent.json atomically into the shared App Group
// container, posts notify_post("org.bigsurf.ace.widget-intent"), and triggers an
// optimistic timeline reload so the button state updates immediately on the Desktop.
import AppIntents
import Foundation
import WidgetKit

/// Cycles adapter power mode (`Performance -> Balanced -> Saver -> Performance`).
public struct CyclePowerModeIntent: AppIntent {
    public static var title: LocalizedStringResource = "Cycle Power Mode"
    public static var description = IntentDescription("Cycles Surface power mode between Performance, Balanced, and Saver.")
    public static var openAppWhenRun: Bool { false }

    public init() {}

    public func perform() async throws -> some IntentResult {
        SurfaceWidgetStore.dispatch(.cyclePowerMode)
        WidgetCenter.shared.reloadTimelines(ofKind: SurfaceWidgetKind.quickControls)
        WidgetCenter.shared.reloadTimelines(ofKind: SurfaceWidgetKind.power)
        return .result()
    }
}

/// Toggles the PixelSense touchscreen on or off.
public struct ToggleTouchscreenIntent: AppIntent {
    public static var title: LocalizedStringResource = "Toggle Touchscreen"
    public static var description = IntentDescription("Switches the Surface PixelSense touchscreen between active and off.")
    public static var openAppWhenRun: Bool { false }

    public init() {}

    public func perform() async throws -> some IntentResult {
        SurfaceWidgetStore.dispatch(.toggleTouch)
        WidgetCenter.shared.reloadTimelines(ofKind: SurfaceWidgetKind.quickControls)
        return .result()
    }
}

/// Toggles Type Cover / Flex Keyboard Fn-Lock.
public struct ToggleFnLockIntent: AppIntent {
    public static var title: LocalizedStringResource = "Toggle Fn-Lock"
    public static var description = IntentDescription("Switches the Surface keyboard top row between media keys and F1–F12.")
    public static var openAppWhenRun: Bool { false }

    public init() {}

    public func perform() async throws -> some IntentResult {
        SurfaceWidgetStore.dispatch(.toggleFnLock)
        WidgetCenter.shared.reloadTimelines(ofKind: SurfaceWidgetKind.quickControls)
        return .result()
    }
}

/// Toggles the SAM battery charge ceiling between 80% protection and 100% full charge.
public struct ToggleChargeLimitIntent: AppIntent {
    public static var title: LocalizedStringResource = "Toggle 80% Charge Limit"
    public static var description = IntentDescription("Switches battery charging between the 80% health limit and 100%.")
    public static var openAppWhenRun: Bool { false }

    public init() {}

    public func perform() async throws -> some IntentResult {
        SurfaceWidgetStore.dispatch(.toggleChargeLimit)
        WidgetCenter.shared.reloadTimelines(ofKind: SurfaceWidgetKind.quickControls)
        WidgetCenter.shared.reloadTimelines(ofKind: SurfaceWidgetKind.power)
        return .result()
    }
}

/// Starts or stops Hecate iPad display extension over USB/Wi-Fi.
public struct ToggleHecateExtendIntent: AppIntent {
    public static var title: LocalizedStringResource = "Toggle Hecate iPad Extend"
    public static var description = IntentDescription("Starts or disconnects the Hecate extended iPad display session.")
    public static var openAppWhenRun: Bool { false }

    public init() {}

    public func perform() async throws -> some IntentResult {
        SurfaceWidgetStore.dispatch(.toggleHecate)
        WidgetCenter.shared.reloadTimelines(ofKind: SurfaceWidgetKind.quickControls)
        return .result()
    }
}

/// Captures an immediate `bigsurf-field` diagnostic mark.
public struct MarkProblemIntent: AppIntent {
    public static var title: LocalizedStringResource = "Mark Surface Problem"
    public static var description = IntentDescription("Freezes current Surface hardware telemetry into a field diagnostic bundle.")
    public static var openAppWhenRun: Bool { false }

    public init() {}

    public func perform() async throws -> some IntentResult {
        SurfaceWidgetStore.dispatch(.markProblem)
        WidgetCenter.shared.reloadTimelines(ofKind: SurfaceWidgetKind.quickControls)
        return .result()
    }
}
