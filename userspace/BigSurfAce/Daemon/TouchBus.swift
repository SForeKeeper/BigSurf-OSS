// SPDX-License-Identifier: BSD-3-Clause
// Routes both BigSurfTouchAdapter (the built-in touchscreen) and BigSurfVirtualTouch
// (the virtual touch device for remote displays such as Hecate) into aced's
// touch setting handlers so stored settings apply to both services on set and when
// either service arrives later.
import Foundation

public final class TouchBus: DriverBus {
    public static let adapterClass = "BigSurfTouchAdapter"
    public static let virtualClass = "BigSurfVirtualTouch"
    let inner: DriverBus

    public init(inner: DriverBus) { self.inner = inner }

    public func watch(className: String, queue: DispatchQueue, arrived: @escaping (DriverService) -> Void,
                      departed: @escaping (UInt64) -> Void) -> Bool {
        let adapter = inner.watch(className: className, queue: queue, arrived: arrived, departed: departed)
        guard className == Self.adapterClass else { return adapter }
        let virtual = inner.watch(className: Self.virtualClass, queue: queue, arrived: arrived, departed: departed)
        return adapter && virtual
    }
}
