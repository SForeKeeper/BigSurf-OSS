// SPDX-License-Identifier: BSD-3-Clause
// Field F2b: field.mark and field.annotate in ActionRunner against a
// recorder double, LiveFieldRecorder against a socket server in the test's
// directory (the recorder's one-line protocol), and the perform op's result
// over XPC.
import Darwin
import Foundation
import XPC

final class FakeFieldRecorder: FieldRecorder {
    var reason: String? = nil
    var replies: [Result<String, Errno>] = []
    private(set) var lines: [String] = []
    func unavailableReason() -> String? { reason }
    func request(_ line: String) -> Result<String, Errno> {
        lines.append(line)
        return replies.isEmpty ? .failure(Errno(ECONNREFUSED)) : replies.removeFirst()
    }
}

func fieldReason(_ r: ActionRunner) -> String?? {
    r.descriptors().first { $0.id == ActionCatalog.fieldMark }.map { $0.unavailableReason }
}

func testFieldRunner() {
    let rec = FakeFieldRecorder()
    let runner = ActionRunner(table: FakeProcessTable(), field: rec)
    check(!runner.descriptors().contains { $0.id == ActionCatalog.fieldAnnotate }, "annotate is not listed")

    // Not installed: unavailable in the catalog and refused, nothing sent.
    rec.reason = FieldMark.notInstalled
    check(fieldReason(runner) == .some(FieldMark.notInstalled), "no recorder: the mark is unavailable")
    if case .failure(let e) = runner.run(ActionCatalog.fieldMark, arguments: ["via": "hotkey"], revalidate: { nil }) {
        check(e.code == .unavailable && e.message == FieldMark.notInstalled, "no recorder: refused cleanly")
    } else { check(false, "a mark without a recorder succeeded") }
    check(rec.lines.isEmpty, "nothing sent without a recorder")

    rec.reason = nil
    check(fieldReason(runner) == .some(nil), "installed: available")
    rec.replies = [.success("ok run=field-20010101-123456-abcdef snap_ms=212 dir=/tmp/example/runs/field-20010101-123456-abcdef")]
    let r = runner.run(ActionCatalog.fieldMark, arguments: ["via": "hotkey"], revalidate: { nil })
    check(rec.lines == ["mark\thotkey\t\t"], "the mark line names its via and no category")
    check((try? r.get()) == ["run": "field-20010101-123456-abcdef", "snap_ms": "212"], "the run and snap_ms come back")

    rec.replies = [.success("ok run=field-x coalesced=1")]
    check((try? runner.run(ActionCatalog.fieldMark, arguments: nil, revalidate: { nil }).get()) == ["run": "field-x", "coalesced": "1"],
          "a coalesced mark returns the run it joined")
    check(rec.lines.last == "mark\tace\t\t", "no via: ace")

    if case .failure(let e) = runner.run(ActionCatalog.fieldMark, arguments: ["via": "a\tb"], revalidate: { nil }) {
        check(e.code == .badRequest, "an unknown via is refused")
    } else { check(false, "an unknown via was sent") }

    // Recorder refusals and a stopped recorder.
    rec.replies = [.success("error: the 10-minute note window has closed")]
    if case .failure(let e) = runner.run(ActionCatalog.fieldAnnotate, arguments: ["run": "field-x", "category": "lag", "note": "a\nb"],
                                         revalidate: { nil }) {
        check(e.code == .refused && e.message == "the 10-minute note window has closed", "the recorder's refusal is passed on")
    } else { check(false, "a refused annotate succeeded") }
    check(rec.lines.last == "annotate\tfield-x\tlag\ta b", "annotate sends one line with the note flattened")
    rec.replies = []
    if case .failure(let e) = runner.run(ActionCatalog.fieldMark, arguments: nil, revalidate: { nil }) {
        check(e.code == .unavailable && e.message == FieldRecorderReply.notRunning, "connection refused: not running")
    } else { check(false, "a mark to a stopped recorder succeeded") }

    // Annotate argument checks happen before anything is sent.
    let before = rec.lines.count
    for bad: [String: String] in [[:], ["run": "../etc", "category": "lag"], ["run": "field-x", "category": "slow"],
                                  ["run": "field-x", "category": "", "note": " "], ["run": "field-x\tmark", "category": "lag"]] {
        if case .failure(let e) = runner.run(ActionCatalog.fieldAnnotate, arguments: bad, revalidate: { nil }) {
            check(e.code == .badRequest, "bad annotate arguments are refused: \(bad)")
        } else { check(false, "bad annotate arguments accepted: \(bad)") }
    }
    check(rec.lines.count == before, "refused arguments send nothing")

    // The commit-time recheck.
    rec.replies = [.success("ok run=field-y snap_ms=1 dir=/x")]
    if case .failure(let e) = runner.run(ActionCatalog.fieldMark, arguments: nil, revalidate: { WireError(.denied, "console changed") }) {
        check(e.code == .denied && rec.lines.count == before, "a denied mark sends nothing")
    } else { check(false, "a denied mark succeeded") }
}

/// A one-connection-at-a-time server speaking the recorder's protocol; answers `reply(line)`.
final class LineServer {
    let path: String
    let fd: Int32
    private(set) var received: [String] = []
    init(path: String, reply: @escaping (String) -> String) {
        self.path = path
        unlink(path)
        fd = socket(AF_UNIX, SOCK_STREAM, 0)
        var a = sockaddr_un()
        a.sun_family = sa_family_t(AF_UNIX)
        precondition(path.utf8.count < MemoryLayout.size(ofValue: a.sun_path))
        withUnsafeMutableBytes(of: &a.sun_path) { raw in
            for (i, b) in path.utf8.enumerated() { raw[i] = b }
        }
        _ = withUnsafePointer(to: &a) { $0.withMemoryRebound(to: sockaddr.self, capacity: 1) { bind(fd, $0, socklen_t(MemoryLayout<sockaddr_un>.size)) } }
        listen(fd, 4)
        let listener = fd
        Thread.detachNewThread { [weak self] in
            while true {
                let c = accept(listener, nil, nil)
                if c < 0 { return }
                var req = [UInt8](), b = [UInt8](repeating: 0, count: 256)
                while true { let n = read(c, &b, b.count); if n <= 0 { break }; req += b.prefix(n) }
                let line = String(decoding: req, as: UTF8.self).components(separatedBy: "\n")[0]
                self?.received.append(line)
                let out = Array((reply(line) + "\n").utf8)
                _ = write(c, out, out.count)
                close(c)
            }
        }
    }
    func stop() { close(fd); unlink(path) }
}

func testLiveFieldRecorder(_ root: String) {
    let dir = root + "/field"
    try? FileManager.default.createDirectory(atPath: dir, withIntermediateDirectories: true)
    // sun_path holds 104 bytes; the test directory is longer, so the socket is named relative to it.
    let cwd = FileManager.default.currentDirectoryPath
    FileManager.default.changeCurrentDirectoryPath(dir)
    defer { FileManager.default.changeCurrentDirectoryPath(cwd) }
    let sock = "f.sock", plist = dir + "/org.bigsurf.field.plist"
    let live = LiveFieldRecorder(socketPath: sock, plistPath: plist)
    check(live.unavailableReason() == FieldMark.notInstalled, "no plist, no socket: not installed")
    FileManager.default.createFile(atPath: plist, contents: Data())
    check(live.unavailableReason() == FieldRecorderReply.notRunning, "plist without socket: not running")
    let server = LineServer(path: sock) { line in line.hasPrefix("mark\t") ? "ok run=field-live snap_ms=7 dir=/tmp/x" : "error: unknown request" }
    check(live.unavailableReason() == nil, "socket present: available")
    let runner = ActionRunner(table: FakeProcessTable(), field: live)
    let r = runner.run(ActionCatalog.fieldMark, arguments: ["via": "menu"], revalidate: { nil })
    check((try? r.get()) == ["run": "field-live", "snap_ms": "7"], "a mark over the real socket code: \(r)")
    check(server.received == ["mark\tmenu\t\t"], "the server got one line")
    server.stop()
    if case .failure(let e) = runner.run(ActionCatalog.fieldMark, arguments: nil, revalidate: { nil }) {
        check(e.code == .unavailable, "the recorder stopped: unavailable (\(e))")
    } else { check(false, "a mark after the recorder stopped succeeded") }
}

func testFieldMarkXPC(_ root: String) {
    let me = getuid()
    let rig = makeRig(root)
    let rec = FakeFieldRecorder()
    let listener = AceServer.anonymousListener()
    let server = AceServer(engine: rig.engine, actions: ActionRunner(table: FakeProcessTable(), field: rec),
                           authorizer: Authorizer(console: FakeConsole(me)), listener: listener)
    server.start()
    let client = AceClient(endpoint: xpc_endpoint_create(listener), expectedServerUid: me)
    rec.replies = [.success("ok run=field-xpc snap_ms=33 dir=/x")]
    guard case .success(let reply) = client.sendSync(Request(op: .perform, id: ActionCatalog.fieldMark, arguments: ["via": "gesture"]))
    else { return check(false, "field.mark over XPC") }
    check(reply.result == ["run": "field-xpc", "snap_ms": "33"] && rec.lines == ["mark\tgesture\t\t"], "the result crosses XPC")
    rec.reason = FieldMark.notInstalled
    if case .failure(let e) = client.sendSync(Request(op: .perform, id: ActionCatalog.fieldMark)) {
        check(e.code == .unavailable, "not installed over XPC")
    } else { check(false, "a mark without a recorder succeeded over XPC") }
    withExtendedLifetime(server) {}
}

func testFieldHotkeyHandler(_ root: String) {
    let prefs = AgentPreferences(domain: root + "/ace-app-preferences", user: kCFPreferencesCurrentUser, host: kCFPreferencesAnyHost)
    let h = Handlers.fieldMarkHotkey
    check(h.readback(prefs) == .choice(FieldHotKey.defaultChord), "nothing written: the default chord")
    check(h.apply(.choice("off"), prefs) == IOReturnCode.success && h.readback(prefs) == .choice("off"), "off is stored")
    check(h.apply(.choice("command-m"), prefs) == IOReturnCode.badArgument, "a weak chord is refused")
    check(h.apply(.choice("control-shift-command-m"), prefs) == IOReturnCode.success
          && prefs.property(FieldHotKey.preferenceKey) as? String == "control-shift-command-m", "a chord reaches the app's preference")
}

func runFieldTests(_ root: String) {
    testFieldRunner()
    testLiveFieldRecorder(root)
    testFieldMarkXPC(root)
    testFieldHotkeyHandler(root)
}
