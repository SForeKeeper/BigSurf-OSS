// SPDX-License-Identifier: BSD-3-Clause
// Ace S10: display.frame-meter, the touch agent's FrameMeter Bool (Shared/FrameMeterSetting.swift).
import Foundation

extension Handlers {
    /// Written alone; absent reads as off.
    public static let frameMeter = SettingHandler(
        settingID: FrameMeterSetting.settingID, className: AgentPreferences.touchKeyboardClass,
        apply: { value, service in
            guard case .bool(let on) = value else { return IOReturnCode.badArgument }
            return service.setProperties([FrameMeterSetting.key: on])
        },
        readback: { service in .bool((service.property(FrameMeterSetting.key) as? Bool) ?? false) },
        retryable: [], absentReason: agentAbsent)
}
