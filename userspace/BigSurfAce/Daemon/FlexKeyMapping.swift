// SPDX-License-Identifier: BSD-3-Clause
// The wired cover and the Flex Bluetooth event driver expose the same keyboard
// properties. Route both into the existing handlers and persisted settings.
import Foundation

public final class KeyboardBus: DriverBus {
    public static let coverClass = "SurfaceHIDDriver"
    public static let flexClass = "FlexKeyboardHIDEventDriver"
    let inner: DriverBus

    public init(inner: DriverBus) { self.inner = inner }

    public func watch(className: String, queue: DispatchQueue, arrived: @escaping (DriverService) -> Void,
                      departed: @escaping (UInt64) -> Void) -> Bool {
        let driver = inner.watch(className: className, queue: queue, arrived: arrived, departed: departed)
        guard className == Self.coverClass else { return driver }
        let flex = inner.watch(className: Self.flexClass, queue: queue, arrived: arrived, departed: departed)
        return driver && flex
    }
}
