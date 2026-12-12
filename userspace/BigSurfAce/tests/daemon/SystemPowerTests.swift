// SPDX-License-Identifier: BSD-3-Clause
// system.power-setting: ActionRunner's write of macOS's Low Power Mode and "dim on
// battery" against a double of the pmset writer. aced runs as root, so what these hold is
// that a request reaches pmset only as words from SystemPower's own enums, only for an
// authorised caller, and never when it asks for anything else; and that a pmset which does
// not finish fails its own write without holding up a snapshot. The real writer runs only
// against stand-in scripts, never /usr/bin/pmset.
import Foundation

/// Takes the writes pmset would get; `refuse` makes one fail as pmset does with a non-zero exit.
final class FakePowerWriter: SystemPowerWriter {
    var written: [SystemPower.Write] = []
    var refuse: SystemPower.Write?
    func write(_ write: SystemPower.Write) -> String? {
        if write == refuse { return "pmset " + write.pmsetArguments.joined(separator: " ") + " failed (exit 1): no message" }
        written.append(write)
        return nil
    }
}

/// A write that does not return until the test lets it.
final class StuckPowerWriter: SystemPowerWriter {
    let entered = DispatchSemaphore(value: 0), release = DispatchSemaphore(value: 0)
    func write(_ write: SystemPower.Write) -> String? {
        entered.signal()
        release.wait()
        return nil
    }
}

/// PmsetPowerWriter against scripts in pmset's place: one that never finishes, one that fails, one that succeeds.
func testPmsetWriterDeadline() {
    let dir = URL(fileURLWithPath: NSTemporaryDirectory()).appendingPathComponent("ace-pmset-" + UUID().uuidString)
    try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
    defer { try? FileManager.default.removeItem(at: dir) }
    func tool(_ name: String, _ body: String) -> String {
        let path = dir.appendingPathComponent(name).path
        FileManager.default.createFile(atPath: path, contents: Data(("#!/bin/sh\n" + body + "\n").utf8), attributes: [.posixPermissions: 0o700])
        return path
    }
    let write = SystemPower.Write(.lowPower, .battery, true)

    let began = Date()
    let late = PmsetPowerWriter(tool: tool("stuck", "exec /bin/sleep 30"), deadline: 0.3).write(write)
    check(late?.contains("pmset -b lowpowermode 1 did not finish") == true && Date().timeIntervalSince(began) < 10,
          "a pmset that does not finish fails its write at the deadline")
    let failed = PmsetPowerWriter(tool: tool("fails", "echo 'pmset: not now' >&2; exit 1")).write(write)
    check(failed == "pmset -b lowpowermode 1 failed (exit 1): pmset: not now", "a pmset that fails says why")
    check(PmsetPowerWriter(tool: tool("works", "exit 0")).write(write) == nil, "a pmset that exits 0 is a write that was taken")
}

func testSystemPowerAction() {
    let power = FakePowerWriter()
    let runner = ActionRunner(table: FakeProcessTable(), power: power)
    func run(_ arguments: [String: String]?, allowed: Bool = true) -> WireError? {
        if case .failure(let e) = runner.run(ActionCatalog.powerSetting, arguments: arguments,
                                             revalidate: { allowed ? nil : WireError(.denied, "not the console user") }) { return e }
        return nil
    }
    check(!runner.descriptors().contains { $0.id == ActionCatalog.powerSetting }, "the action is not listed: a button has no value to send")

    // Low Power Mode for both sources: one pmset per source, battery first, in pmset's own words.
    check(run(SystemPower.arguments(.lowPower, [.battery: true, .adapter: false])) == nil, "both sources are taken")
    check(power.written == [SystemPower.Write(.lowPower, .battery, true), SystemPower.Write(.lowPower, .adapter, false)]
          && power.written.map { $0.pmsetArguments } == [["-b", "lowpowermode", "1"], ["-c", "lowpowermode", "0"]],
          "pmset -b lowpowermode 1, then pmset -c lowpowermode 0")
    power.written = []
    check(run(SystemPower.arguments(.dimOnBattery, [.battery: false])) == nil
          && power.written.map { $0.pmsetArguments } == [["-b", "lessbright", "0"]], "dim on battery is pmset -b lessbright")

    // Anything that is not one of the two settings with 0 or 1 reaches pmset in no form.
    power.written = []
    let bad: [[String: String]?] = [
        nil, [:], ["setting": "low-power"], ["battery": "1"], ["setting": "hibernatemode", "battery": "1"],
        ["setting": "low-power", "battery": "2"], ["setting": "low-power", "battery": "1; reboot"],
        ["setting": "low-power", "battery": "1", "all": "1"], ["setting": "dim-on-battery", "adapter": "1"],
        ["setting": "dim-on-battery", "battery": "1", "adapter": "1"],
    ]
    check(bad.allSatisfy { a in run(a).map { $0.code == .badRequest || $0.code == .invalidValue } ?? false } && power.written.isEmpty,
          "a request outside the two settings, their sources and 0 or 1 is refused before pmset")

    // The caller is checked again right before the write.
    check(run(SystemPower.arguments(.lowPower, [.battery: true]), allowed: false)?.code == .denied && power.written.isEmpty,
          "a caller that is no longer the console user writes nothing")

    // pmset refusing the first source stops the request there.
    power.refuse = SystemPower.Write(.lowPower, .battery, true)
    let refused = run(SystemPower.arguments(.lowPower, [.battery: true, .adapter: true]))
    check(refused?.code == .refused && refused?.message.contains("pmset -b lowpowermode 1") == true && power.written.isEmpty,
          "pmset's failure is the action's, and the second source is not written after it")

    // A write still under way holds up no snapshot: the catalog answers meanwhile.
    let stuck = StuckPowerWriter()
    let busy = ActionRunner(table: FakeProcessTable(), power: stuck)
    let finished = DispatchSemaphore(value: 0), listed = DispatchSemaphore(value: 0)
    DispatchQueue.global().async {
        _ = busy.run(ActionCatalog.powerSetting, arguments: SystemPower.arguments(.lowPower, [.battery: true]), revalidate: { nil })
        finished.signal()
    }
    check(stuck.entered.wait(timeout: .now() + 10) == .success, "the write began")
    DispatchQueue.global().async { _ = busy.descriptors(); listed.signal() }
    check(listed.wait(timeout: .now() + 10) == .success, "descriptors() answers while a power write is under way")
    stuck.release.signal()
    check(finished.wait(timeout: .now() + 10) == .success, "the write then finishes")

    // An aced with no writer (the development daemon) says so.
    let none = ActionRunner(table: FakeProcessTable())
    if case .failure(let e) = none.run(ActionCatalog.powerSetting, arguments: SystemPower.arguments(.lowPower, [.battery: true]),
                                       revalidate: { nil }) {
        check(e.code == .unavailable && e.message == ActionCatalog.noPowerSettings, "no writer: unavailable")
    } else { check(false, "an aced with no power writer performed the action") }
}
