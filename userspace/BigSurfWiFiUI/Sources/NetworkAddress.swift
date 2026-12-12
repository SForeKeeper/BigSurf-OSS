// SPDX-License-Identifier: BSD-3-Clause
// Read-only IP lookup for the network service the broker creates ("BigSurf
// WiFi"). The broker's STATUS is link state only; addresses come from
// SystemConfiguration's dynamic store, as System Settings shows them.
import Foundation
import SystemConfiguration

enum NetworkAddress {
    static let serviceName = "BigSurf WiFi"

    static func lookup() -> AddressInfo? {
        guard let preferences = SCPreferencesCreate(nil, "org.bigsurf.wifi.ui" as CFString, nil),
              let services = SCNetworkServiceCopyAll(preferences) as? [SCNetworkService] else { return nil }
        guard let service = services.first(where: { SCNetworkServiceGetName($0) as String? == serviceName }),
              let interface = SCNetworkServiceGetInterface(service),
              let bsd = SCNetworkInterfaceGetBSDName(interface) as String?,
              let serviceID = SCNetworkServiceGetServiceID(service) as String? else { return nil }
        guard let store = SCDynamicStoreCreate(nil, "org.bigsurf.wifi.ui" as CFString, nil, nil) else { return nil }
        var info = AddressInfo(interface: bsd, ipv4: [], router: nil)
        if let ipv4 = SCDynamicStoreCopyValue(store, "State:/Network/Service/\(serviceID)/IPv4" as CFString) as? [String: Any] {
            info.ipv4 = ipv4["Addresses"] as? [String] ?? []
            info.router = ipv4["Router"] as? String
        }
        if info.ipv4.isEmpty,
           let ipv4 = SCDynamicStoreCopyValue(store, "State:/Network/Interface/\(bsd)/IPv4" as CFString) as? [String: Any] {
            info.ipv4 = ipv4["Addresses"] as? [String] ?? []
        }
        return info
    }
}

enum ConsoleSession {
    /// True when the active console user is this process's user.
    static func isCurrent() -> Bool? {
        var uid: uid_t = 0
        guard SCDynamicStoreCopyConsoleUser(nil, &uid, nil) != nil else { return nil }
        return uid == getuid()
    }
}
