// SPDX-License-Identifier: BSD-3-Clause
// Names for the HID usages the key remap editor offers: keyboard page
// 0x07, consumer page 0x0C (HID Usage Tables 1.5, sections 10 and 15) and the
// covers' Fn key, Generic Desktop 0x97.
import Foundation

public struct NamedKey: Equatable, Hashable {
    public var page: UInt32, usage: UInt32, name: String
    public init(_ page: UInt32, _ usage: UInt32, _ name: String) { self.page = page; self.usage = usage; self.name = name }
    /// "page:usage" in hex, the tag a picker uses.
    public var tag: String { String(format: "%x:%x", page, usage) }
}

public enum KeyNames {
    public static let fn = NamedKey(0x01, 0x97, "Fn")

    /// Keys a remapping may name on either side, in menu order.
    public static let keys: [NamedKey] = {
        var k: [NamedKey] = []
        for (i, c) in "ABCDEFGHIJKLMNOPQRSTUVWXYZ".enumerated() { k.append(NamedKey(0x07, 0x04 + UInt32(i), String(c))) }
        for (i, c) in "1234567890".enumerated() { k.append(NamedKey(0x07, 0x1E + UInt32(i), String(c))) }
        let named: [(UInt32, String)] = [
            (0x28, "Return"), (0x29, "Escape"), (0x2A, "Delete (Backspace)"), (0x2B, "Tab"), (0x2C, "Space"),
            (0x2D, "- _"), (0x2E, "= +"), (0x2F, "[ {"), (0x30, "] }"), (0x31, "\\ |"), (0x33, "; :"), (0x34, "' \""),
            (0x35, "` ~"), (0x36, ", <"), (0x37, ". >"), (0x38, "/ ?"), (0x39, "Caps Lock"),
        ]
        k += named.map { NamedKey(0x07, $0.0, $0.1) }
        for i in 0..<12 { k.append(NamedKey(0x07, 0x3A + UInt32(i), "F\(i + 1)")) }
        let nav: [(UInt32, String)] = [
            (0x46, "Print Screen"), (0x47, "Scroll Lock"), (0x48, "Pause"), (0x49, "Insert"), (0x4A, "Home"),
            (0x4B, "Page Up"), (0x4C, "Forward Delete"), (0x4D, "End"), (0x4E, "Page Down"), (0x4F, "Right Arrow"),
            (0x50, "Left Arrow"), (0x51, "Down Arrow"), (0x52, "Up Arrow"), (0x65, "Menu"),
        ]
        k += nav.map { NamedKey(0x07, $0.0, $0.1) }
        for i in 0..<12 { k.append(NamedKey(0x07, 0x68 + UInt32(i), "F\(i + 13)")) }
        let mods: [(UInt32, String)] = [
            (0xE0, "Left Control"), (0xE1, "Left Shift"), (0xE2, "Left Option (Alt)"), (0xE3, "Left Command (Windows)"),
            (0xE4, "Right Control"), (0xE5, "Right Shift"), (0xE6, "Right Option (Alt)"), (0xE7, "Right Command"),
        ]
        k += mods.map { NamedKey(0x07, $0.0, $0.1) }
        let media: [(UInt32, String)] = [
            (0x6F, "Brightness Up"), (0x70, "Brightness Down"), (0xB5, "Next Track"), (0xB6, "Previous Track"),
            (0xB7, "Stop"), (0xCD, "Play/Pause"), (0xE2, "Mute"), (0xE9, "Volume Up"), (0xEA, "Volume Down"),
            // the covers' driver presents the Copilot key, in either form, as this usage.
            (0x1CB, "Copilot"),
        ]
        k += media.map { NamedKey(0x0C, $0.0, $0.1) }
        return k
    }()

    public static func name(_ page: UInt32, _ usage: UInt32) -> String {
        if page == fn.page && usage == fn.usage { return fn.name }
        return keys.first { $0.page == page && $0.usage == usage }?.name ?? String(format: "page 0x%x usage 0x%x", page, usage)
    }

    public static func key(tag: String) -> NamedKey? { ([fn] + keys).first { $0.tag == tag } }
}
