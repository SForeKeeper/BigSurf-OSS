// The session event tap forwards only action identity to the root hint writer.
// Dock's Exposé notification also acknowledges an opening or closing input.
import CoreGraphics
import Foundation

enum AnimationAction: Equatable { case open, close, space }

struct ActionPolicy {
    var shortcuts = [UInt16: [UInt64: Bool]]() // true for Mission Control, false for Spaces
    var corners = [(rect: CGRect, modifiers: UInt64)]()
    private var previousCorner: Int?
    private(set) var missionControlOpen = false
    private var predicted: (action: AnimationAction, until: UInt64)?

    // Keypad and Fn accompany arrow keys even on the unmodified built-in keyboard.
    private static func modifiers(_ flags: UInt64, key: UInt16) -> UInt64 {
        let standard: UInt64 = 0x1e0000
        return flags & (standard | ((123...126).contains(key) ? 0 : 0x800000))
    }

    // A missing entry uses the system default. Disabled or unbound custom keys
    // stay disabled, including a shortcut that the user moved to a mouse button.
    mutating func configureKeys(_ table: [String: Any]) {
        shortcuts.removeAll(keepingCapacity: true)
        for id in [32, 79, 81] + Array(118...126) {
            let entry = table[String(id)] as? [String: Any]
            if entry?["enabled"] as? Bool == false { continue }
            let value = entry?["value"] as? [String: Any]
            let key: UInt16, flags: UInt64
            if let value {
                guard value["type"] as? String == "standard",
                      let p = value["parameters"] as? [Int], p.count == 3,
                      let code = UInt16(exactly: p[1]), code < 256,
                      let mask = UInt64(exactly: p[2]) else { continue }
                key = code
                flags = mask
            } else {
                guard let code = [32: UInt16(126), 79: 123, 81: 124][id] else { continue }
                key = code
                flags = CGEventFlags.maskControl.rawValue
            }
            shortcuts[key, default: [:]][Self.modifiers(flags, key: key)] = id == 32
        }
    }

    var toggle: AnimationAction { missionControlOpen ? .close : .open }

    func keyDown(_ key: UInt16, flags: UInt64, repeating: Bool) -> AnimationAction? {
        guard !repeating else { return nil }
        let mods = Self.modifiers(flags, key: key)
        if key == 53 && mods == 0 && missionControlOpen { return .close }
        // The dedicated Mission Control usage is virtual key 0xa0. Plain F3
        // remains an application key unless the user bound it explicitly.
        if key == 0xa0 && mods == 0 { return toggle }
        guard let mission = shortcuts[key]?[mods] else { return nil }
        return mission ? toggle : .space
    }

    mutating func move(_ point: CGPoint, flags: UInt64, buttonDown: Bool) -> AnimationAction? {
        let corner = buttonDown ? nil : corners.indices.first {
            corners[$0].rect.contains(point) && corners[$0].modifiers == flags & 0x1e0000
        }
        defer { previousCorner = corner }
        return corner != nil && previousCorner != corner ? toggle : nil
    }

    // WebKit CoreGraphicsTestSPI.h: DockControl carries HID type, motion and phase.
    // IOHIDSwipeUp/Down identify directed vertical motion. An undirected begin
    // can also mean App Exposé, so wait for Dock to identify that transition.
    func dockSwipe(hid: Int64, motion: Int64, phase: Int64, direction: Int64) -> AnimationAction? {
        guard hid == 23, phase == 1 else { return nil }
        if motion == 1 { return .space }
        guard motion == 2 else { return nil }
        if direction == 1 && !missionControlOpen { return .open }
        if direction == 2 && missionControlOpen { return .close }
        return nil
    }

    mutating func sent(_ action: AnimationAction, now: UInt64) {
        if action != .space { predicted = (action, now + 200_000_000) }
    }

    mutating func dockVisibility(_ visible: Bool, now: UInt64) -> AnimationAction? {
        guard missionControlOpen != visible else { return nil }
        missionControlOpen = visible
        let action: AnimationAction = visible ? .open : .close
        defer { predicted = nil }
        if let predicted, predicted.action == action && now < predicted.until { return nil }
        return action
    }

    mutating func dockRestarted() {
        missionControlOpen = false
        predicted = nil
    }
}
