// SPDX-License-Identifier: BSD-3-Clause
// system.lock-time: ActionRunner's preset writes against a double of LockTimeWriter, which
// stands in for pmset, the console user's defaults and the keybag. What these hold: only the four
// presets reach a writer; the screen saver goes first and display sleep last, so a refusal on the
// way leaves the lock time as it was; the password is required immediately for a timed preset;
// Never leaves the password alone; the caller is checked right before the writes. The live writer
// is not run: it would change the host's lock settings.
import Foundation

final class FakeLockTimeWriter: LockTimeWriter {
    var steps: [String] = []
    var grace: Int? = LockTime.passwordOff
    /// The step that fails, as the system refusing it: "screen-saver", "password" or "display".
    var refuse: String?
    func requirePasswordImmediately() -> String? { step("password") ?? { grace = LockTime.immediately; return nil }() }
    func screenSaverNever() -> String? { step("screen-saver") }
    func displaySleep(minutes: Int) -> String? { step("display \(minutes)") }
    private func step(_ name: String) -> String? {
        if let refuse, name.hasPrefix(refuse) { return name + " refused" }
        steps.append(name)
        return nil
    }
}

func testLockTimeAction() {
    let writer = FakeLockTimeWriter()
    let runner = ActionRunner(table: FakeProcessTable(), lockTime: writer)
    func run(_ arguments: [String: String]?, allowed: Bool = true) -> WireError? {
        if case .failure(let e) = runner.run(ActionCatalog.lockTime, arguments: arguments,
                                             revalidate: { allowed ? nil : WireError(.denied, "not the console user") }) { return e }
        return nil
    }
    check(!runner.descriptors().contains { $0.id == ActionCatalog.lockTime }, "the action is not listed: a button has no preset to send")

    // From "no password" (grace period disabled) a timed preset makes the password immediate, then sets display sleep.
    check(run(LockTime.arguments(5)) == nil && writer.steps == ["screen-saver", "password", "display 5"],
          "5 min: screen saver never, password immediately, then pmset -a displaysleep 5")
    writer.steps = []
    check(run(LockTime.arguments(15)) == nil && writer.steps == ["screen-saver", "password", "display 15"],
          "each timed preset asks for the password immediately (the writer skips a grace period already at 0)")
    writer.steps = []
    writer.grace = LockTime.passwordOff
    check(run(LockTime.arguments(0)) == nil && writer.steps == ["screen-saver", "display 0"] && writer.grace == LockTime.passwordOff,
          "Never turns display sleep off and leaves the password as it is")

    // Anything but one preset reaches no writer.
    writer.steps = []
    let bad: [[String: String]?] = [nil, [:], ["minutes": "10"], ["minutes": "-1"], ["minutes": "05"], ["minutes": "5 "],
                                    ["minutes": "5; reboot"], ["minutes": "5", "grace": "0"], ["seconds": "300"]]
    check(bad.allSatisfy { a in run(a).map { $0.code == .badRequest || $0.code == .invalidValue } ?? false } && writer.steps.isEmpty,
          "a request that is not exactly one preset is refused before any write")
    check(run(LockTime.arguments(5), allowed: false)?.code == .denied && writer.steps.isEmpty,
          "a caller that is no longer the console user writes nothing")

    // A refusal stops the preset there; display sleep, which starts the lock, is never set after one.
    for (refused, done) in [("screen-saver", [String]()), ("password", ["screen-saver"])] {
        writer.steps = []; writer.grace = LockTime.passwordOff; writer.refuse = refused
        let e = run(LockTime.arguments(5))
        check(e?.code == .refused && e?.message.hasPrefix(refused) == true && writer.steps == done,
              "\(refused) refused: the action fails with the system's reason and display sleep stays as it was")
    }
    writer.refuse = nil

    let none = ActionRunner(table: FakeProcessTable())
    if case .failure(let e) = none.run(ActionCatalog.lockTime, arguments: LockTime.arguments(5), revalidate: { nil }) {
        check(e.code == .unavailable && e.message == ActionCatalog.noLockTime, "no writer: unavailable")
    } else { check(false, "an aced with no lock-time writer performed the action") }
}

/// What the panel shows for the values macOS holds (LockTime.Reading).
func testLockTimeReading() {
    func reading(_ battery: Int, _ adapter: Int, grace: Int? = 0, saver: Int? = 0) -> LockTime.Reading {
        LockTime.Reading(displaySleep: [.battery: battery, .adapter: adapter], gracePeriod: grace, screenSaverIdle: saver)
    }
    check(LockTime.presets.allSatisfy { reading($0, $0).chosen == $0 }, "each preset's own values read as that preset")
    let owner = reading(5, 10, grace: LockTime.passwordOff, saver: nil)
    check(owner.chosen == 0 && owner.summary(.adapter) == "Never locks",
          "no password after display sleep: the session never locks, whatever the display does")
    let split = reading(5, 10, saver: nil)
    check(split.chosen == nil && split.summary(.battery) == "Locks after 5 min" && split.summary(.adapter) == "Locks after 10 min",
          "a time per source is no preset; each source says its own")
    check(reading(0, 0, saver: nil).lockAfter(.adapter) == LockTime.defaultScreenSaverIdle && reading(0, 0, saver: nil).chosen == nil,
          "display sleep never with the screen saver unset still locks at macOS's 20 minutes: not Never")
    check(reading(15, 15, saver: 300).summary(.adapter) == "Locks after 5 min" && reading(15, 15, saver: 300).chosen == 5,
          "a screen saver that starts before display sleep sets the time")
    check(reading(2, 2, grace: 60).summary(.adapter) == "Locks after 3 min" && reading(2, 2, grace: 5).summary(.adapter) == "Locks after 125 s",
          "the grace period adds to the idle time")
    check(reading(5, 5, grace: nil).chosen == nil && reading(5, 5, grace: nil).summary(.adapter) == "Password delay unknown",
          "no keybag reading (no login session): no preset is claimed")

    // Missing source timer or unknown active power source preserves the unknown reading instead of claiming Never locks.
    let missingAdapter = LockTime.Reading(displaySleep: [.battery: 5], gracePeriod: 0, screenSaverIdle: 0)
    check(missingAdapter.chosen == nil
          && missingAdapter.summary(.battery) == "Locks after 5 min"
          && missingAdapter.summary(.adapter) == "Lock time unknown"
          && missingAdapter.summary(nil) == "Lock time unknown",
          "absent adapter display-sleep reading stays unknown instead of claiming Never locks")
    let splitUnknownSource = reading(5, 0, grace: 0, saver: 0)
    check(splitUnknownSource.summary(nil) == "Lock time unknown"
          && splitUnknownSource.summary(.battery) == "Locks after 5 min"
          && splitUnknownSource.summary(.adapter) == "Never locks",
          "while power source is unknown, differing battery and adapter timers report Lock time unknown")
}

/// Runs LoginLockCookie against a directory where loginwindow's plist is written and replaced via rename(2),
/// as cfprefsd writes /Library/Preferences/com.apple.loginwindow.plist when the session locks.
func testLoginLockCookie(_ root: String) {
    let dir = root + "/login-cookie-prefs"
    try! FileManager.default.createDirectory(atPath: dir, withIntermediateDirectories: true)
    let plistPath = dir + "/" + LoginLockCookie.domainName + ".plist"

    func writePlist(_ dict: [String: Any], viaRename: Bool) {
        let data = try! PropertyListSerialization.data(fromPropertyList: dict, format: .binary, options: 0)
        if viaRename {
            let tmp = plistPath + ".tmp"
            try! data.write(to: URL(fileURLWithPath: tmp))
            _ = rename(tmp, plistPath)
        } else {
            try! data.write(to: URL(fileURLWithPath: plistPath))
        }
    }

    let lock = NSLock()
    var deletions: [(String, String)] = []
    var logs: [String] = []
    var injectStartupRewrite = true

    // Seed an existing cookie alongside autoLoginUser before aced starts (reboot while display-locked).
    writePlist(["autoLoginUser": "owner", LoginLockCookie.key: true], viaRename: false)

    let watcher = LoginLockCookie(
        directory: dir,
        debounce: 0.04,
        deleteKey: { domain, key in
            // Publish completion only after the replacement is visible to the waiting test.
            writePlist(["autoLoginUser": "owner"], viaRename: true)
            lock.lock()
            deletions.append((domain, key))
            lock.unlock()
            return nil
        },
        log: { line in
            var shouldRace = false
            lock.lock()
            logs.append(line)
            if injectStartupRewrite {
                injectStartupRewrite = false
                shouldRace = true
            }
            lock.unlock()
            // Fault injection: loginwindow/cfprefsd atomically writes a fresh cookie before the initial
            // startup clear returns; EVFILT_VNODE is already registered, so this write cannot be missed.
            if shouldRace {
                writePlist(["autoLoginUser": "owner", LoginLockCookie.key: true], viaRename: true)
            }
        }
    )
    defer { watcher.stop() }
    watcher.start()

    check(waitUntil {
        lock.lock(); defer { lock.unlock() }
        return deletions.count == 2
    }, "LoginLockCookie clears both a boot-time cookie and a cookie written during startup reconciliation")

    lock.lock()
    check(deletions.first?.0 == dir + "/" + LoginLockCookie.domainName
          && deletions.first?.1 == LoginLockCookie.key,
          "LoginLockCookie deletes only autoLoginUserScreenLocked from com.apple.loginwindow")
    lock.unlock()

    let afterRace = try? PropertyListSerialization.propertyList(
        from: Data(contentsOf: URL(fileURLWithPath: plistPath)),
        format: nil
    ) as? [String: Any]
    check(afterRace?[LoginLockCookie.key] == nil, "plist holds no residual cookie after startup replacement race")

    // Perform an explicit post-registration clean rewrite and wait past debounce to confirm watcher delivery
    // produces zero extra delete calls when autoLoginUserScreenLocked is absent.
    writePlist(["autoLoginUser": "owner", "unrelated": 1], viaRename: true)
    usleep(120_000)
    lock.lock()
    check(deletions.count == 2, "post-registration clean plist rewrite triggers no extra delete")
    lock.unlock()

    // Simulate loginwindow writing autoLoginUserScreenLocked via cfprefsd atomic rename during an idle lock.
    writePlist(["autoLoginUser": "owner", LoginLockCookie.key: true], viaRename: true)
    check(waitUntil {
        lock.lock(); defer { lock.unlock() }
        return deletions.count == 3
    }, "directory watcher detects cfprefsd atomic plist replacement and clears the new lock cookie")
}
