// SPDX-License-Identifier: BSD-3-Clause
// aced's half of the lock-time presets (, Shared/LockTime.swift): the writes ActionRunner's
// system.lock-time makes, and the autologin lock cookie aced keeps clear.
//
// Writes, each with the interface macOS itself uses for it:
//  - display sleep: `pmset -a displaysleep N` (powerd's preference, root only);
//  - the screen saver: `defaults -currentHost write com.apple.screensaver idleTime -int 0` run as the
//    console user inside that user's launchd session (`launchctl asuser`), so the write goes through
//    the user's own cfprefsd, which loginwindow reads, as System Settings > Lock Screen does;
//  - the password: MobileKeyBag's MKBDeviceSetGracePeriod, which `sysadminctl -screenLock` calls with
//    the user's password. With no password the keybag takes a shorter grace period and refuses a
//    longer one (error -2), for the console user and for root alike (macOS 26.7.1 25G241, read on
//    the Surface): Ace can require the password immediately, and only System Settings, with the
//    password, can turn it off again. The call answers only inside the user's launchd session: from
//    a system-domain daemon such as aced it fails with -17, and under `launchctl asuser <uid>` it
//    works (read on the Surface, 25G241). So aced runs itself there as a helper
//    (requirePasswordInSession, `aced require-password-immediately`).
//
// The cookie: when the session locks, loginwindow sets autoLoginUserScreenLocked in
// /Library/Preferences/com.apple.loginwindow and clears it on unlock. A boot that finds it set
// locks the automatic login about 98 s in (kLWLockFromCookieFile), and every later boot does
// the same until someone types the password. With the password required at each display
// sleep, any reboot while the display is off would end there. LoginLockCookie removes the key
// whenever it appears and once when aced starts (at boot, before loginwindow's
// lockScreenIfNeeded: aced 29 s after boot, loginwindow 34 s on the Surface). The session that
// is locked stays locked; only the next boot's login is unlocked. The automatic login setting
// (autoLoginUser) is never touched.
import Darwin
import Foundation

/// The three parts of the lock time aced writes. Each call blocks until macOS has taken the value or refused it,
/// and returns nil when the system took it, else why it did not.
public protocol LockTimeWriter: AnyObject {
    /// The grace period to 0 s; a no-op when it is already.
    func requirePasswordImmediately() -> String?
    func screenSaverNever() -> String?
    /// `minutes` of idle time before display sleep on both power sources; 0 is never.
    func displaySleep(minutes: Int) -> String?
}

public final class LiveLockTimeWriter: LockTimeWriter {
    /// aced's own command line for the keybag write (main.swift).
    public static let helperCommand = "require-password-immediately"
    private let console: ConsoleLookup
    private let deadline: TimeInterval
    private let helper: String?

    public init(console: ConsoleLookup = SCConsoleLookup(), deadline: TimeInterval = 5,
                helper: String? = Bundle.main.executablePath) {
        self.console = console; self.deadline = deadline; self.helper = helper
    }

    public func requirePasswordImmediately() -> String? {
        guard let helper else { return "aced does not know its own path" }
        guard let uid = console.consoleUser() else { return "no user is logged in at the console" }
        return runTool("/bin/launchctl", ["asuser", String(uid), helper, Self.helperCommand], name: "launchctl", deadline: deadline)
    }

    public func screenSaverNever() -> String? {
        guard let uid = console.consoleUser() else { return "no user is logged in at the console" }
        return runTool("/bin/launchctl", ["asuser", String(uid), "/usr/bin/sudo", "-u", "#\(uid)", "/usr/bin/defaults",
                                          "-currentHost", "write", "com.apple.screensaver", "idleTime", "-int", "0"],
                       name: "launchctl", deadline: deadline)
    }

    public func displaySleep(minutes: Int) -> String? {
        runTool(PmsetPowerWriter.tool, ["-a", "displaysleep", String(minutes)], name: "pmset", deadline: deadline)
    }
}

/// `aced require-password-immediately`, run by LiveLockTimeWriter as root inside the console user's launchd session:
/// the keybag's grace period to 0 s unless it already is. Returns the exit status: 0, or 1 with the reason on stderr.
public func requirePasswordInSession() -> Int32 {
    typealias GetGrace = @convention(c) (CFDictionary?) -> Unmanaged<CFDictionary>?
    typealias SetGrace = @convention(c) (CFData?, CFDictionary) -> Int32
    func fail(_ why: String) -> Int32 { FileHandle.standardError.write(Data((why + "\n").utf8)); return 1 }
    // MobileKeyBag has no header or stub in the SDK; its two calls are looked up at run time. Their signatures are
    // sysadminctl's calls (25G241): MKBDeviceGetGracePeriod(NULL) returns {GracePeriod: seconds} (NULL while no
    // login session's keybag is loaded); MKBDeviceSetGracePeriod(passcode, {GracePeriod: seconds}) returns 0 or an error.
    let keybag = dlopen("/System/Library/PrivateFrameworks/MobileKeyBag.framework/MobileKeyBag", RTLD_LAZY)
    guard let get = dlsym(keybag, "MKBDeviceGetGracePeriod").map({ unsafeBitCast($0, to: GetGrace.self) }),
          let set = dlsym(keybag, "MKBDeviceSetGracePeriod").map({ unsafeBitCast($0, to: SetGrace.self) }) else {
        return fail("this macOS has no MKBDeviceSetGracePeriod")
    }
    let key = "GracePeriod"
    let now = ((get(nil)?.takeRetainedValue() as? [String: Any])?[key] as? NSNumber)?.intValue
    if now == LockTime.immediately { return 0 }
    let rc = set(nil, [key: LockTime.immediately] as CFDictionary)
    return rc == 0 ? 0 : fail("the keybag refused a grace period of 0 s (MKBDeviceSetGracePeriod \(rc))")
}

/// Keeps loginwindow's autoLoginUserScreenLocked cleared (see the file header). Started once by runDaemon.
public final class LoginLockCookie {
    public static let defaultDirectory = "/Library/Preferences"
    public static let domainName = "com.apple.loginwindow"
    public static let key = "autoLoginUserScreenLocked"

    private let directory: String
    private let plistPath: String
    private let domainPath: String
    private let debounce: TimeInterval
    private let deleteKey: (String, String) -> String?
    private let queue = DispatchQueue(label: "org.bigsurf.aced.login-cookie")
    private let log: (String) -> Void
    private var source: DispatchSourceFileSystemObject?
    private var pending = false

    public init(
        directory: String = LoginLockCookie.defaultDirectory,
        debounce: TimeInterval = 0.5,
        deleteKey: ((String, String) -> String?)? = nil,
        log: @escaping (String) -> Void
    ) {
        self.directory = directory
        self.plistPath = directory + "/" + Self.domainName + ".plist"
        self.domainPath = directory + "/" + Self.domainName
        self.debounce = debounce
        self.deleteKey = deleteKey ?? { domain, key in
            runTool("/usr/bin/defaults", ["delete", domain, key], name: "defaults", deadline: 5)
        }
        self.log = log
    }

    /// Clears the cookie once the preferences directory watcher is registered and whenever the directory changes.
    /// cfprefsd replaces a plist by renaming a new file over it, so the directory is watched, not the file, whose
    /// descriptor would keep the replaced inode. The initial scan runs inside `setRegistrationHandler` after
    /// libdispatch installs the `EVFILT_VNODE` knote in XNU (`refs/xnu` `bsd/vfs/vfs_vnops.c` `vn_kqfilter`),
    /// matching `ssam_cdev_poll` in `drivers/platform/surface/surface_aggregator_cdev.c` subscribing before
    /// inspecting state so a cookie written during startup cannot slip between the initial read and knote registration.
    public func start() {
        queue.async {
            guard self.source == nil else { return }
            let fd = open(self.directory, O_EVTONLY)
            guard fd >= 0 else {
                self.clearIfSet()
                return self.log("login cookie: cannot watch \(self.directory): " + String(cString: strerror(errno)))
            }
            let s = DispatchSource.makeFileSystemObjectSource(fileDescriptor: fd, eventMask: .write, queue: self.queue)
            // Strong in production (runDaemon keeps LoginLockCookie alive for the lifetime of aced);
            // stop() cancels the source in host tests to release `self` and close `fd`.
            s.setRegistrationHandler {
                guard self.source === s else { return }
                self.clearIfSet()
            }
            s.setEventHandler { self.changed() }
            s.setCancelHandler { close(fd) }
            self.source = s
            s.resume()
        }
    }

    /// Cancels the directory watcher and waits for its queue to drain. Called by host tests on teardown.
    public func stop() {
        queue.sync {
            source?.cancel()
            source = nil
            pending = false
        }
    }

    /// A burst of changes (cfprefsd's temporary file, then the rename) is read once after `debounce` seconds.
    private func changed() {
        guard !pending else { return }
        pending = true
        let delay = debounce
        queue.asyncAfter(deadline: .now() + delay) {
            guard self.pending else { return }
            self.pending = false
            self.clearIfSet()
        }
    }

    /// The file is read directly, which is cheap and needs no cfprefsd; the key is removed through `deleteKey`
    /// (`defaults delete` in production), so cfprefsd's cached copy of the domain loses it too and never writes it back.
    private func clearIfSet() {
        guard let data = FileManager.default.contents(atPath: plistPath),
              let prefs = try? PropertyListSerialization.propertyList(from: data, format: nil) as? [String: Any],
              prefs[Self.key] != nil else { return }
        if let why = deleteKey(domainPath, Self.key) {
            log("login cookie: " + why)
        } else {
            log("login cookie: \(Self.key) cleared, the next automatic login is unlocked")
        }
    }
}
