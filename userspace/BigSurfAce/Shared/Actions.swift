// SPDX-License-Identifier: BSD-3-Clause
// One-shot actions: operations a pane offers as a button, which aced
// performs once and never stores, unlike settings. An action may take string
// arguments (Request.arguments) and return string results (Reply.result).
import Foundation

public struct ActionDescriptor: Codable, Equatable {
    public var id: String
    public var area: Area
    public var title: String
    public var detail: String
    public var issue: Int
    /// nil when aced can perform the action now; set by the daemon.
    public var unavailableReason: String?
    public var available: Bool { unavailableReason == nil }
    public init(id: String, area: Area, title: String, detail: String, issue: Int, unavailableReason: String?) {
        self.id = id; self.area = area; self.title = title; self.detail = detail; self.issue = issue
        self.unavailableReason = unavailableReason
    }
}

public enum ActionCatalog {
    public static let flexRepair = "keyboard.flex-repair"
    /// Field F2b: one owner mark through the field recorder (userspace/BigSurfField). Argument `via`
    /// (FieldMark.vias); result `run`, and `snap_ms` or `coalesced`.
    public static let fieldMark = "field.mark"
    /// The owner's category and note for a mark, inside its 10-minute window. Arguments `run`, `category`
    /// (FieldMark.categories), `note`. Not listed: only the app's pending-mark row sends it.
    public static let fieldAnnotate = "field.annotate"
    /// macOS's Low Power Mode or "dim on battery" for a power source (, SystemPower.swift). Arguments
    /// `setting` and `battery` and/or `adapter` (0 or 1). Not listed: only the quick panel's controls send it.
    public static let powerSetting = "system.power-setting"
    public static let noPowerSettings = "This aced does not change macOS's battery settings."
    /// One of the lock-time presets (, LockTime.swift): the screen saver to never, the password
    /// immediately for a timed preset, and display sleep on both power sources. Argument `minutes`
    /// (LockTime.presets). Not listed: only the quick panel's control sends it.
    public static let lockTime = "system.lock-time"
    public static let noLockTime = "This aced does not change macOS's lock time."

    /// One-shot control commands forwarded to bigsurf-switch2 via PendingCommand + PendingCommandSeq.
    public static let switch2Pair = "controller.switch2.pair"
    public static let switch2Connect = "controller.switch2.connect"
    public static let switch2Cancel = "controller.switch2.cancel"
    public static let switch2Disconnect = "controller.switch2.disconnect"
    public static let switch2Forget = "controller.switch2.forget"

    /// Maps each Switch 2 action ID to the PendingCommand string bigsurf-switch2 expects.
    public static let switch2Commands: [String: String] = [
        switch2Pair: "pair",
        switch2Connect: "connect",
        switch2Cancel: "cancel",
        switch2Disconnect: "disconnect",
        switch2Forget: "forget",
    ]

    public static let all: [ActionDescriptor] = [
        ActionDescriptor(id: flexRepair, area: .keyboard, title: "Pair the Flex keyboard again",
                         detail: "Forget the Flex keyboard's recorded Bluetooth bond and pair it again the next time "
                            + "it is attached, or now if it is attached. Use it after Forget This Device in System "
                            + "Settings or after the keyboard was paired with Windows.",
                         issue: 642, unavailableReason: "This aced cannot reach the Bluetooth bridge."),
        ActionDescriptor(id: fieldMark, area: .field, title: "Mark a problem",
                         detail: "Freeze what the Surface's instruments read right now into a field run, so the "
                            + "problem can be filed with its data. Afterwards pick what kind of problem it was and "
                            + "add a few words within 10 minutes.",
                         issue: 882, unavailableReason: FieldMark.notInstalled),
        ActionDescriptor(id: switch2Pair, area: .controller, title: "Pair new Switch 2 controller",
                         detail: "Open an explicit pairing window to discover and pair a Nintendo Switch 2 Pro Controller.",
                         issue: 0, unavailableReason: Switch2Settings.notRunning),
        ActionDescriptor(id: switch2Connect, area: .controller, title: "Connect remembered controller",
                         detail: "Connect to the previously paired Nintendo Switch 2 Pro Controller.",
                         issue: 0, unavailableReason: Switch2Settings.notRunning),
        ActionDescriptor(id: switch2Cancel, area: .controller, title: "Cancel pairing or connection",
                         detail: "Stop the active Switch 2 pairing window or connection attempt.",
                         issue: 0, unavailableReason: Switch2Settings.notRunning),
        ActionDescriptor(id: switch2Disconnect, area: .controller, title: "Disconnect controller",
                         detail: "Disconnect the currently connected Switch 2 Pro Controller.",
                         issue: 0, unavailableReason: Switch2Settings.notRunning),
        ActionDescriptor(id: switch2Forget, area: .controller, title: "Forget remembered controller",
                         detail: "Clear the remembered Switch 2 Pro Controller UUID so it will not auto-reconnect.",
                         issue: 0, unavailableReason: Switch2Settings.notRunning),
    ]

    /// Performed but not listed: they need arguments a button does not have.
    public static let unlisted: [ActionDescriptor] = [
        ActionDescriptor(id: fieldAnnotate, area: .field, title: "Describe a mark",
                         detail: "The category and note of a mark made in the last 10 minutes.",
                         issue: 882, unavailableReason: FieldMark.notInstalled),
        ActionDescriptor(id: powerSetting, area: .battery, title: "Change a macOS battery setting",
                         detail: "Low Power Mode, or dimming the display on battery, as System Settings > Battery keeps it.",
                         issue: 1049, unavailableReason: noPowerSettings),
        ActionDescriptor(id: lockTime, area: .battery, title: "Change when the Mac locks",
                         detail: "The idle time before the display turns off and the session locks, as System Settings > Lock Screen keeps it.",
                         issue: 1056, unavailableReason: noLockTime),
    ]

    public static func descriptor(_ id: String) -> ActionDescriptor? { (all + unlisted).first { $0.id == id } }
}

/// Field F2b: what the mark actions accept, shared by aced, the app and the CLI.
public enum FieldMark {
    public static let notInstalled = "The field recorder (org.bigsurf.field) is not installed on this Mac."
    public static let categories = ["lag", "input", "display", "network", "battery", "audio", "crash", "other"]
    /// incident.json `via`: which trigger made the mark.
    public static let vias = ["hotkey", "menu", "gesture", "ace", "cli"]
    /// The note window, seconds after the mark (the recorder's kNoteWindowS, Run.hpp).
    public static let noteWindow: Double = 600
    public static let maxNote = 500

    /// A note as the recorder's tab-separated request line can carry it: one line, at most maxNote characters.
    public static func clean(_ text: String) -> String {
        let flat = text.map { $0 == "\t" || $0.isNewline ? " " : $0 }
        return String(String(flat).trimmingCharacters(in: .whitespaces).prefix(maxNote))
    }
}
