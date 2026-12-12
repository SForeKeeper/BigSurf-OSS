// SPDX-License-Identifier: BSD-3-Clause
// /Library/Preferences/org.bigsurf.ace.plist: {Version: 1, Settings: {id:
// {type, value}}}. Only values the owner chose are stored; a setting without
// an entry keeps the driver's built-in default. Writes go to a temporary file
// in the same directory, are fsynced and renamed over the old file, so a
// crash or power loss leaves either the old or the new file.
//
// Ace S3d: an optional top-level Layout holds the last layout the touch agent
// reported (SystemLayout); an older aced ignores the key and drops it on its next write.
import Foundation

public final class SettingsStore {
    public static let currentVersion = 1
    public static let defaultPath = "/Library/Preferences/org.bigsurf.ace.plist"

    struct FileFormat: Codable {
        var Version: Int
        var Settings: [String: SettingValue]
        var Layout: SystemLayout?
    }

    public let path: String
    private let validate: (String, SettingValue) -> String?
    public private(set) var values: [String: SettingValue] = [:]
    /// The last-known layout, or nil when none was reported.
    public private(set) var layout: SystemLayout?
    /// What load found; "ok" unless something was dropped, moved aside or kept read-only.
    public private(set) var status = "ok"
    /// A file from a newer aced: left untouched, nothing applied, sets refused.
    public private(set) var readOnly = false
    /// Write fault injection (tests): return an errno to fail the write before the rename.
    var writeFault: (() -> Int32?)?

    /// `validate` returns nil for a value the current schema accepts for that id.
    public init(path: String = SettingsStore.defaultPath, validate: @escaping (String, SettingValue) -> String?) {
        self.path = path
        self.validate = validate
    }

    public func load() {
        values = [:]; layout = nil; readOnly = false; status = "ok"
        guard FileManager.default.fileExists(atPath: path) else { return }
        guard let data = FileManager.default.contents(atPath: path),
              let top = try? PropertyListSerialization.propertyList(from: data, options: [], format: nil),
              let dict = top as? [String: Any] else { return moveAside("not a property list dictionary") }
        guard let number = dict["Version"] as? NSNumber, CFGetTypeID(number) == CFNumberGetTypeID() else {
            return moveAside("no integer Version")
        }
        let version = number.intValue
        if version > Self.currentVersion {
            readOnly = true
            status = "settings file version \(version) is newer than this aced (\(Self.currentVersion)); "
                + "kept unchanged, nothing applied, changes refused"
            return
        }
        // Version 1 is the first format; an older number is no format aced ever wrote.
        guard version == Self.currentVersion else { return moveAside("unsupported Version \(version)") }
        guard let entries = dict["Settings"] as? [String: Any] else { return moveAside("no Settings dictionary") }
        var dropped: [String] = []
        for (id, raw) in entries.sorted(by: { $0.key < $1.key }) {
            guard let encoded = try? PropertyListSerialization.data(fromPropertyList: raw, format: .binary, options: 0),
                  let value = try? PropertyListDecoder().decode(SettingValue.self, from: encoded) else {
                dropped.append(id + " (undecodable)"); continue
            }
            if let reason = validate(id, value) { dropped.append(id + " (" + reason + ")"); continue }
            values[id] = value
        }
        if let raw = dict["Layout"] {
            if let encoded = try? PropertyListSerialization.data(fromPropertyList: raw, format: .binary, options: 0),
               let l = try? PropertyListDecoder().decode(SystemLayout.self, from: encoded), l.problem == nil {
                layout = l
            } else { dropped.append("Layout") }
        }
        if !dropped.isEmpty { status = "ok; dropped " + dropped.joined(separator: ", ") }
    }

    private func moveAside(_ reason: String) {
        let aside = path + ".corrupt"
        unlink(aside)
        let moved = rename(path, aside) == 0
        status = "settings file unreadable (" + reason + "); " + (moved ? "moved to " + aside : "could not move it")
            + "; starting with no stored values"
    }

    /// Replaces the file with `newValues`. Returns nil on success, else the error;
    /// on failure the old file and `values` are unchanged.
    public func write(_ newValues: [String: SettingValue]) -> String? { write(newValues, layout: layout) }

    /// Replaces the file with `newValues` and `newLayout`; on failure nothing changes.
    public func write(_ newValues: [String: SettingValue], layout newLayout: SystemLayout?) -> String? {
        if readOnly { return "the settings file is from a newer aced" }
        let encoder = PropertyListEncoder(); encoder.outputFormat = .xml
        guard let data = try? encoder.encode(FileFormat(Version: Self.currentVersion, Settings: newValues, Layout: newLayout)) else {
            return "encoding failed"
        }
        let directory = (path as NSString).deletingLastPathComponent
        var template = Array((directory + "/.org.bigsurf.ace.plist.XXXXXX").utf8CString)
        let fd = mkstemp(&template)
        guard fd >= 0 else { return "mkstemp: " + String(cString: strerror(errno)) }
        let temporary = String(cString: template)
        var failure: Int32? = writeFault?()
        if failure == nil {
            let written = data.withUnsafeBytes { Darwin.write(fd, $0.baseAddress!, data.count) }
            if written != data.count { failure = errno == 0 ? EIO : errno }
        }
        if failure == nil && (fchmod(fd, 0o644) != 0 || fsync(fd) != 0) { failure = errno }
        close(fd)
        if failure == nil && rename(temporary, path) != 0 { failure = errno }
        if let e = failure {
            unlink(temporary)
            return "writing " + path + ": " + String(cString: strerror(e))
        }
        let dirfd = open(directory, O_RDONLY)
        if dirfd >= 0 { fsync(dirfd); close(dirfd) }
        values = newValues
        layout = newLayout
        return nil
    }
}
