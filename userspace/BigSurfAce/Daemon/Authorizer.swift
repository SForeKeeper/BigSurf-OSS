// SPDX-License-Identifier: BSD-3-Clause
// Caller checks, as BigSurfSupplicant's BSControlAuthorize: the peer uid comes
// from the XPC connection (audit token); root is always allowed; any other
// uid must be the current console user, and a set rechecks that immediately
// before it commits.
import Foundation
import SystemConfiguration

public protocol ConsoleLookup {
    /// The uid of the user logged in at the console, or nil (nobody, loginwindow).
    func consoleUser() -> uid_t?
}

public struct SCConsoleLookup: ConsoleLookup {
    public init() {}
    public func consoleUser() -> uid_t? {
        var uid: uid_t = 0, gid: gid_t = 0
        guard let name = SCDynamicStoreCopyConsoleUser(nil, &uid, &gid) as String?,
              name != "loginwindow", uid != 0 else { return nil }
        return uid
    }
}

public struct Authorizer {
    public let console: ConsoleLookup
    public init(console: ConsoleLookup) { self.console = console }

    /// nil when `peerUid` may read and change settings now.
    public func check(peerUid: uid_t) -> WireError? {
        if peerUid == 0 { return nil }
        guard let user = console.consoleUser() else { return WireError(.noConsole, "no user is logged in at the console") }
        return peerUid == user ? nil : WireError(.denied, "uid \(peerUid) is not the console user")
    }

    /// nil when `peerUid` is the console user itself (a layout report describes
    /// the console user's session, so root may not send one).
    public func checkConsole(peerUid: uid_t) -> WireError? {
        guard let user = console.consoleUser() else { return WireError(.noConsole, "no user is logged in at the console") }
        return peerUid == user ? nil : WireError(.denied, "a layout report comes from the console user, not uid \(peerUid)")
    }
}
