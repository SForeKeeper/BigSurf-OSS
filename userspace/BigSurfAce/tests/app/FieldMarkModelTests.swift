// SPDX-License-Identifier: BSD-3-Clause
// Field F2b: the pending-mark model (quiet period, one pending at a time,
// window expiry, annotate after expiry refused) against a fake perform and clock,
// the chord setting's parse, and the model's requests through AppModel.
import Foundation

final class FieldClock {
    var t = 1000.0
    var timers: [(at: Double, run: () -> Void)] = []
    /// Moves the clock and fires the timers that are due, in order.
    func advance(_ s: Double) {
        t += s
        while let i = timers.indices.filter({ timers[$0].at <= t }).min(by: { timers[$0].at < timers[$1].at }) {
            let timer = timers.remove(at: i)
            timer.run()
        }
    }
}

final class FieldHarness {
    let clock = FieldClock()
    var sent: [(String, [String: String])] = []
    var done: [(Result<[String: String], WireError>) -> Void] = []
    lazy var model = FieldMarkModel(perform: { [unowned self] id, a, d in self.sent.append((id, a)); self.done.append(d) },
                                    now: { [unowned self] in self.clock.t },
                                    after: { [unowned self] s, b in self.clock.timers.append((self.clock.t + s, b)) })
    func reply(_ r: Result<[String: String], WireError>) { done.removeFirst()(r) }
}

func testFieldQuietAndPending() {
    let h = FieldHarness(), m = h.model
    m.mark(via: "hotkey")
    check(h.sent.count == 1 && h.sent[0].0 == ActionCatalog.fieldMark && h.sent[0].1 == ["via": "hotkey"], "a mark sends field.mark with its via")
    m.mark(via: "hotkey")
    check(h.sent.count == 1, "a second press while the first is in flight sends nothing")
    h.clock.advance(0.3)
    h.reply(.success(["run": "field-a", "snap_ms": "212"]))
    check(m.shown == nil && m.line == nil, "nothing is drawn right after the mark")
    h.clock.advance(1.6)
    check(m.shown == nil, "still nothing at 1.9 s")
    h.clock.advance(0.2)
    check(m.shown?.run == "field-a" && m.line == "Marked field-a", "the pending mark shows after 2 s")

    // A newer mark replaces it: one pending at a time.
    h.clock.advance(60)
    m.mark(via: "menu")
    h.reply(.success(["run": "field-b", "snap_ms": "90"]))
    check(m.shown?.run == "field-a", "the old pending mark stays drawn during the new quiet period")
    h.clock.advance(2)
    check(m.shown?.run == "field-b", "the newer mark replaces the pending one")

    // A coalesced mark into the same run keeps that run's window.
    let opened = m.shown!.markedAt
    h.clock.advance(30)
    m.mark(via: "hotkey")
    h.reply(.success(["run": "field-b", "coalesced": "1"]))
    h.clock.advance(2)
    check(m.shown?.run == "field-b" && m.shown?.markedAt == opened, "a coalesced mark keeps its window")
}

func testFieldWindowExpiry() {
    let h = FieldHarness(), m = h.model
    m.mark(via: "hotkey")
    h.reply(.success(["run": "field-c", "snap_ms": "10"]))
    h.clock.advance(2)
    check(m.remaining.map { $0 > 597 && $0 <= 598 } == true, "the window runs from the mark")
    h.clock.advance(FieldMark.noteWindow - 2 + 0.1)
    check(m.shown == nil && m.remaining == nil, "the pending mark expires after 10 minutes")
    var refused: WireError?
    m.annotate(category: "lag", note: "late") { refused = $0 }
    check(refused != nil && h.sent.count == 1, "annotate after expiry is refused without a request")

    // Expiry checked at annotate time as well (the timer has not run yet).
    let h2 = FieldHarness(), m2 = h2.model
    m2.mark(via: "hotkey")
    h2.reply(.success(["run": "field-d", "snap_ms": "10"]))
    h2.clock.advance(2)
    h2.clock.t += FieldMark.noteWindow   // no timers fired
    var e2: WireError?
    m2.annotate(category: "lag", note: "") { e2 = $0 }
    check(e2?.code == .refused && h2.sent.count == 1 && m2.shown == nil, "an expired window refuses and clears")
}

func testFieldAnnotate() {
    let h = FieldHarness(), m = h.model
    var e: WireError?
    m.annotate(category: "lag", note: "x") { e = $0 }
    check(e != nil && h.sent.isEmpty, "nothing pending: refused")
    m.mark(via: "gesture")
    h.reply(.success(["run": "field-e", "snap_ms": "10"]))
    h.clock.advance(2)
    m.annotate(category: "slow", note: "x") { e = $0 }
    check(e?.code == .badRequest && h.sent.count == 1, "an unknown category is refused")
    m.annotate(category: "", note: "  ") { e = $0 }
    check(e?.code == .badRequest && h.sent.count == 1, "nothing to add is refused")
    e = WireError(.transport, "unset")
    m.annotate(category: "display", note: "flicker\tafter\nwake") { e = $0 }
    check(h.sent.count == 2 && h.sent[1].0 == ActionCatalog.fieldAnnotate
          && h.sent[1].1 == ["run": "field-e", "category": "display", "note": "flicker after wake"],
          "annotate sends the run, category and a one-line note")
    h.reply(.failure(WireError(.refused, "the 10-minute note window has closed")))
    check(e?.code == .refused && m.shown?.run == "field-e", "a recorder refusal keeps the pending mark and reports")
    m.annotate(category: "display", note: "flicker") { e = $0 }
    h.reply(.success([:]))
    check(e == nil && m.shown == nil && m.line == "Described field-e", "a saved note clears the pending mark")
    h.clock.advance(FieldMark.noteWindow)
    check(m.line == "Described field-e", "the old expiry timer does nothing after the note")
}

func testFieldMarkRefused() {
    let h = FieldHarness(), m = h.model
    m.mark(via: "hotkey")
    h.reply(.failure(WireError(.unavailable, FieldMark.notInstalled)))
    check(m.line == nil, "a refusal is not drawn during the quiet period either")
    h.clock.advance(2)
    check(m.shown == nil && m.line == "Not marked: " + FieldMark.notInstalled, "then the refusal is shown")
    m.mark(via: "hotkey")
    check(h.sent.count == 2, "a refused mark does not block the next")
}

func testFieldHotKeyParse() {
    let d = FieldHotKey.parse(FieldHotKey.defaultChord).key
    check(d?.keyCode == 0x2E && d?.modifiers == FieldHotKey.control | FieldHotKey.option | FieldHotKey.command,
          "the default is Control-Option-Command-M (kVK_ANSI_M)")
    for c in FieldHotKey.choices {
        let p = FieldHotKey.parse(c.id)
        check(c.id == FieldHotKey.off ? p.key == nil && p.problem == nil : p.key != nil, "offered chord parses: " + c.id)
    }
    check(FieldHotKey.parse("control-option-command-f12").key?.keyCode == 0x6F, "F12 is kVK_F12")
    for bad in ["m", "command-m", "shift-command-m", "control-option-command-escape", "control-option-command-",
                "control-control-m", "command-option-m", "hyper-option-m", "control-command-q", ""] {
        check(FieldHotKey.parse(bad).key == nil && FieldHotKey.parse(bad).problem != nil, "refused chord: " + bad)
    }
    check(FieldHotKey.effective(setting: nil, preference: nil)?.text == FieldHotKey.defaultChord, "nothing stored: the default")
    check(FieldHotKey.effective(setting: "off", preference: "control-shift-command-m") == nil, "off registers nothing")
    check(FieldHotKey.effective(setting: nil, preference: "control-shift-command-m")?.text == "control-shift-command-m",
          "aced unreachable: the preference")
    check(FieldHotKey.effective(setting: "nonsense", preference: nil) == nil, "an unparsable value registers nothing")
    // The catalog offers only chords the daemon handler accepts.
    let kind = Catalog.descriptor(FieldHotKey.settingID)!.kind
    check(kind.validate(.choice("control-option-command-m")) == nil && kind.validate(.choice("command-m")) != nil,
          "the setting takes only the offered chords")
}

func testFieldThroughAppModel() {
    let h = Harness()
    let m = h.connected()
    check(m.panes.contains(.field), "the Field pane lists the shortcut setting")
    check(m.markHotKey(preference: nil)?.text == FieldHotKey.defaultChord, "nothing stored: the default chord")
    var off = m.state(FieldHotKey.settingID)!
    off.value = .choice("off"); off.stored = true
    h.daemon.emit([off])
    check(m.markHotKey(preference: "control-shift-command-m") == nil, "the stored setting wins over the preference")

    m.field.mark(via: "menu")
    let r = h.daemon.requests.last!
    check(r.op == .perform && r.id == ActionCatalog.fieldMark && r.arguments == ["via": "menu"], "the mark goes to aced's perform op")
    h.daemon.answer(.success(Reply(result: ["run": "field-f", "snap_ms": "5"])))
    check(m.performing.isEmpty && m.actionResults.isEmpty, "a mark changes no action row")
    let quietTimer = h.timers.removeFirst()
    check(quietTimer.0 > 1.9 && quietTimer.0 <= FieldMarkModel.quiet, "quiet window schedules ~2.0 s timer")
    quietTimer.1()

    // Active status watchers immediately unwatch `aced` on entering `inQuietWindow` and resume after `FieldMarkModel.quiet`.
    m.showStatus("cockpit", true, interval: StatusWatch.cockpitInterval)
    check(h.daemon.requests.last == Request(op: .watchStatus, interval: StatusWatch.cockpitInterval),
          "cockpit starts 1.0 s watchStatus before mark")
    h.daemon.answer(.success(Reply()))

    let beforeWatchedMark = h.daemon.requests.count
    m.field.mark(via: "menu")
    check(m.field.inQuietWindow, "field.mark sets inQuietWindow == true immediately")
    check(h.daemon.requests.count == beforeWatchedMark + 2
          && h.daemon.requests[beforeWatchedMark] == Request(op: .unwatchStatus)
          && h.daemon.requests[beforeWatchedMark + 1] == Request(op: .perform, id: ActionCatalog.fieldMark, arguments: ["via": "menu"]),
          "entering inQuietWindow immediately sends unwatchStatus before field.mark")
    h.daemon.answer(.success(Reply()))
    h.daemon.answer(.success(Reply(result: ["run": "field-g", "snap_ms": "8"])))

    // Attempting to register another viewer during the quiet window sends zero watchStatus calls.
    let duringQuietCount = h.daemon.requests.count
    m.showStatus("menubar-pills", true, interval: StatusWatch.pillInterval)
    check(h.daemon.requests.count == duringQuietCount, "no watchStatus sent while field.inQuietWindow == true")

    // Advancing past `FieldMarkModel.quiet` (2.0 s) exits quiet window and automatically resumes `watchStatus`!
    let watchedQuietTimer = h.timers.removeLast()
    check(watchedQuietTimer.0 > 1.9 && watchedQuietTimer.0 <= FieldMarkModel.quiet, "watched mark schedules ~2.0 s quiet timer")
    watchedQuietTimer.1()
    check(!m.field.inQuietWindow && h.daemon.requests.last == Request(op: .watchStatus, interval: StatusWatch.cockpitInterval),
          "after FieldMarkModel.quiet (2.0 s) elapses, watchStatus resumes automatically at min(1.0, 2.0) = 1.0 s")
    h.daemon.answer(.success(Reply()))
}

func runFieldMarkModelTests() {
    testFieldQuietAndPending()
    testFieldWindowExpiry()
    testFieldAnnotate()
    testFieldMarkRefused()
    testFieldHotKeyParse()
    testFieldThroughAppModel()
}
