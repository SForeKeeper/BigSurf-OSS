// SPDX-License-Identifier: BSD-3-Clause
// macOS's Low Power Mode and Mode on battery (Shared/BatteryPolicy.swift),
// applied by the engine as a hold on the two mode settings (Engine.followPower).
// Mode on battery is aced's own setting, stored like the others. It lives on SAMPowerSource, the
// IOPMPowerSource SAMTelemetry registers (drivers/SAMClients/SAMPowerSource.cpp),
// whose ExternalConnected tells the power source.
//
// When the source changes: powerd posts kIOPSNotifyPowerSource
// ("com.apple.system.powersources.source") when the providing power source
// changes, which it derives from this IOPMPowerSource. aced registers for that
// notification once and reads ExternalConnected when it arrives; there is no
// timer. A reading counts only while SampleValid is true: a transport loss
// publishes ExternalConnected false with SampleValid false (PowerCore.hpp
// power()), which must not look like an unplug.
//
// Low Power Mode: aced reads NSProcessInfo isLowPowerModeEnabled (powerd's
// system-wide state, what System Settings > Battery and Control Center switch)
// at start and when Foundation posts NSProcessInfoPowerStateDidChange; there is
// no timer. bigsurf-schedd reads the same property for its Automatic mode.
import Foundation
import notify

public enum PowerSource {
    public static let className = "SAMPowerSource"
    public static let notification = "com.apple.system.powersources.source"

    /// true on battery, false on a power adapter, nil without a valid reading.
    public static func onBattery(_ service: DriverService) -> Bool? {
        guard Value.flag(service.property("SampleValid")) == true,
              let external = Value.flag(service.property("ExternalConnected")) else { return nil }
        return !external
    }

    /// `fallback` is what the setting reads while nothing is stored: As on power adapter, which holds nothing.
    static func own(_ id: String, absentReason: String?, fallback: (value: SettingValue, title: String)) -> SettingHandler {
        SettingHandler(settingID: id, className: className,
                       apply: { value, _ in
                           if case .choice = value, id == BatteryPolicy.batteryModeID { return IOReturnCode.success }
                           return IOReturnCode.badArgument
                       },
                       readback: { _ in nil }, retryable: [], absentReason: absentReason, fallback: fallback)
    }

    public static let batteryMode = own(BatteryPolicy.batteryModeID,
                                        absentReason: "SAMPowerSource, which reports the power source, is not running.",
                                        fallback: (.choice(BatteryPolicy.same), "As on power adapter"))
}

/// Calls back on `queue` when the providing power source may have changed.
public protocol PowerSourceSignal: AnyObject {
    func watch(queue: DispatchQueue, _ changed: @escaping () -> Void)
}

public final class NotifyPowerSourceSignal: PowerSourceSignal {
    private var token: Int32 = NOTIFY_TOKEN_INVALID
    public init() {}
    public func watch(queue: DispatchQueue, _ changed: @escaping () -> Void) {
        guard token == NOTIFY_TOKEN_INVALID else { return }
        if notify_register_dispatch(PowerSource.notification, &token, queue, { _ in changed() }) != NOTIFY_STATUS_OK {
            token = NOTIFY_TOKEN_INVALID
            aceLog("cannot register for " + PowerSource.notification + ": Mode on battery follows SAMPowerSource arrivals only")
        }
    }
    deinit { if token != NOTIFY_TOKEN_INVALID { notify_cancel(token) } }
}

/// macOS's Low Power Mode: its state now, and a call back on `queue` when it may have changed.
public protocol LowPowerModeSignal: AnyObject {
    var enabled: Bool { get }
    func watch(queue: DispatchQueue, _ changed: @escaping () -> Void)
}

public final class ProcessInfoLowPowerSignal: LowPowerModeSignal {
    private var observer: NSObjectProtocol?
    public init() {}
    public var enabled: Bool { ProcessInfo.processInfo.isLowPowerModeEnabled }
    public func watch(queue: DispatchQueue, _ changed: @escaping () -> Void) {
        guard observer == nil else { return }
        // Posted on a global queue; the engine's work runs on its own.
        observer = NotificationCenter.default.addObserver(forName: Notification.Name.NSProcessInfoPowerStateDidChange,
                                                          object: nil, queue: nil) { _ in queue.async(execute: changed) }
    }
    deinit { if let observer { NotificationCenter.default.removeObserver(observer) } }
}
