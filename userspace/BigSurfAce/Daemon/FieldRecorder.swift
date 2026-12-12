// SPDX-License-Identifier: BSD-3-Clause
// Field F2b: aced's side of the owner mark. `field.mark` and
// `field.annotate` forward one request line to the field recorder's socket
// (userspace/BigSurfField/bigsurf-field.cpp, /var/run/bigsurf-field.sock: one
// tab-separated line per connection, answered with one line, "ok ..." or
// "error: ..."). aced runs as root, which the recorder answers. The recorder
// decides the rate limit and the note window; aced checks only the arguments.
// No polling: the socket is looked at when the catalog is listed or an action runs.
import Darwin
import Foundation

public protocol FieldRecorder: AnyObject {
    /// nil when the recorder is installed and its socket exists, else why the mark actions are unavailable.
    func unavailableReason() -> String?
    /// One request line; the reply line, or errno.
    func request(_ line: String) -> Result<String, Errno>
}

/// errno of a failed socket step.
public struct Errno: Error, Equatable {
    public let code: Int32
    public init(_ code: Int32) { self.code = code }
}

public final class LiveFieldRecorder: FieldRecorder {
    public static let socketPath = "/var/run/bigsurf-field.sock"
    public static let plistPath = "/Library/LaunchDaemons/org.bigsurf.field.plist"
    let socketPath: String, plistPath: String

    public init(socketPath: String = LiveFieldRecorder.socketPath, plistPath: String = LiveFieldRecorder.plistPath) {
        self.socketPath = socketPath; self.plistPath = plistPath
    }

    public func unavailableReason() -> String? {
        let fm = FileManager.default
        if !fm.fileExists(atPath: plistPath) && !fm.fileExists(atPath: socketPath) { return FieldMark.notInstalled }
        if !fm.fileExists(atPath: socketPath) { return FieldRecorderReply.notRunning }
        return nil
    }

    public func request(_ line: String) -> Result<String, Errno> {
        var addr = sockaddr_un()
        addr.sun_family = sa_family_t(AF_UNIX)
        let path = Array(socketPath.utf8)
        guard path.count < MemoryLayout.size(ofValue: addr.sun_path) else { return .failure(Errno(ENAMETOOLONG)) }
        withUnsafeMutableBytes(of: &addr.sun_path) { raw in
            for (i, b) in path.enumerated() { raw[i] = b }
            raw[path.count] = 0
        }
        let fd = socket(AF_UNIX, SOCK_STREAM, 0)
        guard fd >= 0 else { return .failure(Errno(errno)) }
        defer { close(fd) }
        // Phase A of a mark targets at most 1 s; the recorder's own client waits 5 s.
        var tv = timeval(tv_sec: 5, tv_usec: 0)
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))
        var one: Int32 = 1
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
        let connected = withUnsafePointer(to: &addr) {
            $0.withMemoryRebound(to: sockaddr.self, capacity: 1) { connect(fd, $0, socklen_t(MemoryLayout<sockaddr_un>.size)) }
        }
        guard connected == 0 else { return .failure(Errno(errno == ENOENT ? ECONNREFUSED : errno)) }
        let data = Array((line + "\n").utf8)
        guard write(fd, data, data.count) == data.count else { return .failure(Errno(EIO)) }
        shutdown(fd, SHUT_WR)
        var reply = [UInt8]()
        var buffer = [UInt8](repeating: 0, count: 4096)
        while reply.count < 65536 {
            let n = read(fd, &buffer, buffer.count)
            if n < 0 { return .failure(Errno(errno)) }
            if n == 0 { break }
            reply.append(contentsOf: buffer.prefix(n))
        }
        guard !reply.isEmpty else { return .failure(Errno(ENODATA)) }
        return .success(String(decoding: reply, as: UTF8.self).trimmingCharacters(in: .whitespacesAndNewlines))
    }
}

/// The recorder's request lines and replies.
public enum FieldRecorderReply {
    public static let notRunning = "The field recorder (org.bigsurf.field) is installed but not running."

    /// `mark <via> <category> <note>`: the app marks with no category (it is picked afterwards).
    public static func markLine(via: String) -> String { "mark\t" + via + "\t\t" }

    public static func annotateLine(run: String, category: String, note: String) -> String {
        "annotate\t" + run + "\t" + category + "\t" + FieldMark.clean(note)
    }

    /// "ok run=R snap_ms=N dir=D" or "ok run=R coalesced=1" to the result; "error: why" to a refusal.
    public static func parse(_ reply: String) -> Result<[String: String], WireError> {
        if reply.hasPrefix("error: ") { return .failure(WireError(.refused, String(reply.dropFirst(7)))) }
        guard reply == "ok" || reply.hasPrefix("ok ") else {
            return .failure(WireError(.refused, "unexpected reply from the field recorder: " + String(reply.prefix(200))))
        }
        var out: [String: String] = [:]
        for word in reply.split(separator: " ").dropFirst() {
            guard let eq = word.firstIndex(of: "=") else { continue }
            let key = String(word[..<eq]), value = String(word[word.index(after: eq)...])
            if ["run", "snap_ms", "coalesced"].contains(key) { out[key] = value }
        }
        return .success(out)
    }

    /// The recorder request line for a field.mark or field.annotate perform, or why its arguments are refused.
    public static func line(for id: String, _ arguments: [String: String]?) -> Result<String, WireError> {
        let a = arguments ?? [:]
        switch id {
        case ActionCatalog.fieldMark:
            let via = a["via"] ?? "ace"
            guard FieldMark.vias.contains(via) else { return .failure(WireError(.badRequest, "via must be one of " + FieldMark.vias.joined(separator: " "))) }
            return .success(markLine(via: via))
        case ActionCatalog.fieldAnnotate:
            guard let run = a["run"], run.hasPrefix("field-"), run.count <= 64,
                  run.allSatisfy({ $0.isASCII && ($0.isLetter || $0.isNumber || $0 == "-") }) else {
                return .failure(WireError(.badRequest, "field.annotate needs the run a mark returned"))
            }
            let category = a["category"] ?? ""
            guard category.isEmpty || FieldMark.categories.contains(category) else {
                return .failure(WireError(.badRequest, "category must be one of " + FieldMark.categories.joined(separator: " ")))
            }
            let note = a["note"] ?? ""
            guard !category.isEmpty || !FieldMark.clean(note).isEmpty else {
                return .failure(WireError(.badRequest, "field.annotate needs a category or a note"))
            }
            return .success(annotateLine(run: run, category: category, note: note))
        default:
            return .failure(WireError(.unknownAction, id))
        }
    }
}

extension Handlers {
    /// The app's mark-a-problem shortcut. aced stores it; the app reads it from the snapshot, and from this
    /// preference when aced is unreachable.
    public static let fieldMarkHotkey = SettingHandler(
        settingID: FieldHotKey.settingID, className: AgentPreferences.aceAppClass,
        apply: { value, service in
            guard case .choice(let chord) = value, chord == FieldHotKey.off || FieldHotKey.parse(chord).key != nil
            else { return IOReturnCode.badArgument }
            return service.setProperties([FieldHotKey.preferenceKey: chord])
        },
        readback: { service in .choice((service.property(FieldHotKey.preferenceKey) as? String) ?? FieldHotKey.defaultChord) },
        retryable: [],
        absentReason: "The BigSurf Ace app is not installed on this Mac.")
}

extension AgentPreferences {
    public static let aceAppClass = "bigsurf-ace-app"
    public static let aceAppLaunchAgent = "/Library/LaunchAgents/org.bigsurf.ace.plist"
}
