// SPDX-License-Identifier: BSD-3-Clause
// Live IOHIDManager reader for the virtual "BigSurf Switch 2 Pro Controller"
// (VID 0x045E, PID 0x0B20, userspace/BigSurfBluetooth/switch2/BTSwitch2HID.c).
// Started on ControllerPane.onAppear and torn down cleanly on onDisappear so
// no HID handle is kept open while the pane is hidden. Capture has no control
// on this pad, and a button routed to Ace or nowhere is withheld from it; the
// pane reads those from ControllerButtons instead.
import Foundation
import IOKit.hid
import Observation

/// Live input state reported by the virtual Switch 2 Pro Controller HID device.
public struct GamepadState: Equatable {
    /// Analog stick coordinates normalized to -1.0 ... 1.0 (y < 0 is up, matching SwiftUI).
    public var leftX: Double = 0
    public var leftY: Double = 0
    public var rightX: Double = 0
    public var rightY: Double = 0

    /// Analog triggers normalized to 0.0 ... 1.0.
    public var zl: Double = 0
    public var zr: Double = 0

    /// Hat switch directions.
    public var dpadUp = false
    public var dpadDown = false
    public var dpadLeft = false
    public var dpadRight = false

    /// Face buttons by HID Button usage (1, 2, 4, 5):
    /// In Xbox layout: 1=A (bottom), 2=B (right), 4=X (left), 5=Y (top).
    /// In Nintendo layout: 1=A (right), 2=B (bottom), 4=X (top), 5=Y (left).
    public var button1 = false
    public var button2 = false
    public var button4 = false
    public var button5 = false

    /// Back paddles, bumpers, center cluster, and stick clicks.
    public var gl = false      // Usage 3
    public var gr = false      // Usage 6
    public var l = false       // Usage 7
    public var r = false       // Usage 8
    public var chatC = false   // Usage 9
    public var minus = false   // Usage 11
    public var plus = false    // Usage 12
    public var home = false    // Usage 13
    public var l3 = false      // Usage 14
    public var r3 = false      // Usage 15

    public init() {}

    /// Updates D-pad booleans from a 1..8 north-clockwise HID hat switch value (0 = centered).
    mutating func setHat(_ value: Int) {
        dpadUp = (value == 8 || value == 1 || value == 2)
        dpadRight = (value == 2 || value == 3 || value == 4)
        dpadDown = (value == 4 || value == 5 || value == 6)
        dpadLeft = (value == 6 || value == 7 || value == 8)
    }
}

/// Observes HID input values from "BigSurf Switch 2 Pro Controller" on the main run loop.
@Observable
final class GamepadMonitor {
    static let vendorID = 0x045E
    static let productID = 0x0B20
    static let productName = "BigSurf Switch 2 Pro Controller"

    private(set) var connected = false
    private(set) var state = GamepadState()

    @ObservationIgnored private var manager: IOHIDManager?
    @ObservationIgnored private var matchedDevices: Set<ObjectIdentifier> = []

    deinit {
        stop()
    }

    func start() {
        guard manager == nil else { return }
        let mgr = IOHIDManagerCreate(kCFAllocatorDefault, IOOptionBits(kIOHIDOptionsTypeNone))
        let criteria: [String: Any] = [
            kIOHIDVendorIDKey as String: Self.vendorID,
            kIOHIDProductIDKey as String: Self.productID,
            kIOHIDProductKey as String: Self.productName,
        ]
        IOHIDManagerSetDeviceMatching(mgr, criteria as CFDictionary)

        let ctx = Unmanaged.passUnretained(self).toOpaque()
        IOHIDManagerRegisterDeviceMatchingCallback(mgr, { context, _, _, device in
            guard let context else { return }
            Unmanaged<GamepadMonitor>.fromOpaque(context).takeUnretainedValue().deviceMatched(device)
        }, ctx)
        IOHIDManagerRegisterDeviceRemovalCallback(mgr, { context, _, _, device in
            guard let context else { return }
            Unmanaged<GamepadMonitor>.fromOpaque(context).takeUnretainedValue().deviceRemoved(device)
        }, ctx)
        IOHIDManagerRegisterInputValueCallback(mgr, { context, _, _, value in
            guard let context else { return }
            Unmanaged<GamepadMonitor>.fromOpaque(context).takeUnretainedValue().inputValue(value)
        }, ctx)

        IOHIDManagerScheduleWithRunLoop(mgr, CFRunLoopGetMain(), CFRunLoopMode.commonModes.rawValue)
        let rc = IOHIDManagerOpen(mgr, IOOptionBits(kIOHIDOptionsTypeNone))
        if rc != kIOReturnSuccess {
            IOHIDManagerUnscheduleFromRunLoop(mgr, CFRunLoopGetMain(), CFRunLoopMode.commonModes.rawValue)
            return
        }
        manager = mgr
    }

    func stop() {
        guard let mgr = manager else { return }
        manager = nil
        IOHIDManagerRegisterDeviceMatchingCallback(mgr, nil, nil)
        IOHIDManagerRegisterDeviceRemovalCallback(mgr, nil, nil)
        IOHIDManagerRegisterInputValueCallback(mgr, nil, nil)
        IOHIDManagerUnscheduleFromRunLoop(mgr, CFRunLoopGetMain(), CFRunLoopMode.commonModes.rawValue)
        IOHIDManagerClose(mgr, IOOptionBits(kIOHIDOptionsTypeNone))
        matchedDevices.removeAll()
        connected = false
        state = GamepadState()
    }

    private func deviceMatched(_ device: IOHIDDevice) {
        matchedDevices.insert(ObjectIdentifier(device))
        connected = !matchedDevices.isEmpty
    }

    private func deviceRemoved(_ device: IOHIDDevice) {
        matchedDevices.remove(ObjectIdentifier(device))
        connected = !matchedDevices.isEmpty
        if !connected {
            state = GamepadState()
        }
    }

    private func inputValue(_ value: IOHIDValue) {
        let element = IOHIDValueGetElement(value)
        let page = IOHIDElementGetUsagePage(element)
        let usage = IOHIDElementGetUsage(element)
        let intVal = IOHIDValueGetIntegerValue(value)

        var next = state
        switch (page, usage) {
        // Generic Desktop: sticks (0..65535, center 32768) and hat switch (1..8, 0 center)
        case (UInt32(kHIDPage_GenericDesktop), UInt32(kHIDUsage_GD_X)):
            next.leftX = Self.normalizeAxis(intVal)
        case (UInt32(kHIDPage_GenericDesktop), UInt32(kHIDUsage_GD_Y)):
            next.leftY = Self.normalizeAxis(intVal)
        case (UInt32(kHIDPage_GenericDesktop), UInt32(kHIDUsage_GD_Z)):
            next.rightX = Self.normalizeAxis(intVal)
        case (UInt32(kHIDPage_GenericDesktop), UInt32(kHIDUsage_GD_Rz)):
            next.rightY = Self.normalizeAxis(intVal)
        case (UInt32(kHIDPage_GenericDesktop), UInt32(kHIDUsage_GD_Hatswitch)):
            next.setHat(intVal)

        // Simulation Controls: Brake (ZL/LT) and Accelerator (ZR/RT), 0..1023
        case (UInt32(kHIDPage_Simulation), 0xC5):
            next.zl = Self.normalizeTrigger(intVal)
        case (UInt32(kHIDPage_Simulation), 0xC4):
            next.zr = Self.normalizeTrigger(intVal)

        // Button Page (1-based usages matching bt_switch2_encode_hid_report)
        case (UInt32(kHIDPage_Button), 1): next.button1 = (intVal != 0)
        case (UInt32(kHIDPage_Button), 2): next.button2 = (intVal != 0)
        case (UInt32(kHIDPage_Button), 3): next.gl = (intVal != 0)
        case (UInt32(kHIDPage_Button), 4): next.button4 = (intVal != 0)
        case (UInt32(kHIDPage_Button), 5): next.button5 = (intVal != 0)
        case (UInt32(kHIDPage_Button), 6): next.gr = (intVal != 0)
        case (UInt32(kHIDPage_Button), 7): next.l = (intVal != 0)
        case (UInt32(kHIDPage_Button), 8): next.r = (intVal != 0)
        case (UInt32(kHIDPage_Button), 9): next.chatC = (intVal != 0)
        case (UInt32(kHIDPage_Button), 11): next.minus = (intVal != 0)
        case (UInt32(kHIDPage_Button), 12): next.plus = (intVal != 0)
        case (UInt32(kHIDPage_Button), 13): next.home = (intVal != 0)
        case (UInt32(kHIDPage_Button), 14): next.l3 = (intVal != 0)
        case (UInt32(kHIDPage_Button), 15): next.r3 = (intVal != 0)


        default:
            return
        }

        if next != state {
            state = next
        }
    }

    private static func normalizeAxis(_ raw: Int) -> Double {
        let clamped = max(0, min(65535, raw))
        let centered = (Double(clamped) - 32767.5) / 32767.5
        return max(-1.0, min(1.0, centered))
    }

    private static func normalizeTrigger(_ raw: Int) -> Double {
        let clamped = max(0, min(1023, raw))
        return Double(clamped) / 1023.0
    }
}
