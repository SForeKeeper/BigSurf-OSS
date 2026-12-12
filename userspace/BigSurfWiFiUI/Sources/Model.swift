// SPDX-License-Identifier: BSD-3-Clause
// Value types for the BigSurf WiFi menu-bar app. They mirror ControlProtocol.h
// (version 2) field for field; nothing here carries a credential.
import BigSurfControl

/// Raw SSID bytes (1...32, or 0 for "unknown"). Never decoded lossily.
struct SSID: Hashable {
    let bytes: [UInt8]
    init(_ bytes: [UInt8]) { self.bytes = bytes }
    init(_ text: String) { self.bytes = Array(text.utf8) }
    var isEmpty: Bool { bytes.isEmpty }
    /// The broker client's binary-safe rendering (BSControlFormatSsid): text
    /// stays literal, control/bidi/invalid bytes appear as \xHH escapes.
    var display: String {
        var text = [CChar](repeating: 0, count: 4 * Int(BS_CONTROL_MAX_SSID) + 1) // BS_CONTROL_SSID_TEXT_MAX
        bytes.withUnsafeBufferPointer { b in
            _ = BSControlFormatSsid(b.baseAddress, b.count, &text, text.count)
        }
        return String(decoding: text.prefix { $0 != 0 }.map { UInt8(bitPattern: $0) }, as: UTF8.self)
    }
}

enum SecurityMode: UInt32, CaseIterable {
    case open = 0, wpa2 = 1, sae = 2, transition = 3, saeH2E = 4, transitionH2E = 5
    /// 802.1X: PMF optional (WPA2, or WPA2/WPA3 transition), and PMF required.
    case eapWPA2 = 6, eapWPA3 = 7
    var needsSecret: Bool { self != .open }
    var isEnterprise: Bool { self == .eapWPA2 || self == .eapWPA3 }
    static var personal: [SecurityMode] { allCases.filter { !$0.isEnterprise } }
    static var enterprise: [SecurityMode] { [.eapWPA2, .eapWPA3] }
    /// Store name, as `bigsurf-wifi save` spells it.
    var storeName: String { String(cString: BSControlModeName(rawValue)) }
    var title: String {
        switch self {
        case .open: return "None (open network)"
        case .wpa2: return "WPA2 Personal"
        case .sae: return "WPA3 Personal"
        case .transition: return "WPA2/WPA3 Personal"
        case .saeH2E: return "WPA3 Personal, H2E only"
        case .transitionH2E: return "WPA2/WPA3 Personal, H2E only"
        case .eapWPA2: return "WPA2/WPA3 Enterprise"
        case .eapWPA3: return "WPA3 Enterprise (PMF required)"
        }
    }
    var shortTitle: String {
        switch self {
        case .open: return "Open"
        case .wpa2: return "WPA2"
        case .sae, .saeH2E: return "WPA3"
        case .transition, .transitionH2E: return "WPA2/WPA3"
        case .eapWPA2, .eapWPA3: return "Enterprise"
        }
    }
}

struct SecurityBits: OptionSet, Hashable {
    let rawValue: UInt32
    static let open = SecurityBits(rawValue: BS_CONTROL_SECURITY_OPEN.rawValue)
    static let wpa2 = SecurityBits(rawValue: BS_CONTROL_SECURITY_WPA2.rawValue)
    static let sae = SecurityBits(rawValue: BS_CONTROL_SECURITY_SAE.rawValue)
    static let wep = SecurityBits(rawValue: BS_CONTROL_SECURITY_WEP.rawValue)
    static let enterprise = SecurityBits(rawValue: BS_CONTROL_SECURITY_ENTERPRISE.rawValue)
    static let wpa1 = SecurityBits(rawValue: BS_CONTROL_SECURITY_WPA1.rawValue)
    static let unknown = SecurityBits(rawValue: BS_CONTROL_SECURITY_UNKNOWN.rawValue)
    static let owe = SecurityBits(rawValue: BS_CONTROL_SECURITY_OWE.rawValue)
    static let unsupportedAKM = SecurityBits(rawValue: BS_CONTROL_SECURITY_UNSUPPORTED_AKM.rawValue)
    static let pmfRequired = SecurityBits(rawValue: BS_CONTROL_SECURITY_PMF_REQUIRED.rawValue)
}

/// 802.1X settings of a profile (BSControlClientEnterprise). Text fields are
/// UTF-8; the certificate files are read by the app and handed to the broker,
/// which keeps them in its root-only store.
enum EAPMethod: Equatable, CaseIterable {
    case peap, ttlsMSCHAPv2, ttlsPAP, tls
    var title: String {
        switch self {
        case .peap: return "PEAP (MSCHAPv2)"
        case .ttlsMSCHAPv2: return "TTLS (MSCHAPv2)"
        case .ttlsPAP: return "TTLS (PAP)"
        case .tls: return "TLS (client certificate)"
        }
    }
    var method: UInt32 {
        switch self {
        case .peap: return BS_CONTROL_EAP_PEAP.rawValue
        case .ttlsMSCHAPv2, .ttlsPAP: return BS_CONTROL_EAP_TTLS.rawValue
        case .tls: return BS_CONTROL_EAP_TLS.rawValue
        }
    }
    var phase2: UInt32 {
        switch self {
        case .peap, .ttlsMSCHAPv2: return BS_CONTROL_EAP_PHASE2_MSCHAPV2.rawValue
        case .ttlsPAP: return BS_CONTROL_EAP_PHASE2_PAP.rawValue
        case .tls: return BS_CONTROL_EAP_PHASE2_NONE.rawValue
        }
    }
}
/// Largest certificate file the broker accepts (BS_CONTROL_MAX_EAP_FILE).
let maxEAPFileBytes = Int(BS_CONTROL_MAX_EAP_FILE)
enum EAPTrust: UInt32, Equatable {
    case none = 0, file = 1, system = 2
}
struct EnterpriseSettings: Equatable {
    var method: EAPMethod
    var trust: EAPTrust
    var identity: [UInt8]
    var anonymous: [UInt8] = []
    var serverName: [UInt8] = []
    /// PEM trust anchors (trust .file) and DER PKCS#12 identity (.tls).
    var ca: [UInt8] = []
    var client: [UInt8] = []
}

/// How to join a network seen in a scan.
enum JoinChoice: Equatable {
    case mode(SecurityMode)
    case unsupported(String)
}

/// Picks the profile mode from the broker's scan security bits (derived from
/// the beacon's RSN/WPA AKM suites). The bits carry no PMF or H2E detail, so
/// SAE maps to plain "sae": the service renders sae_pwe=2 globally, which
/// accepts both hunting-and-pecking and H2E access points. The H2E-only modes
/// are offered only by explicit choice ("Join Other Network...").
func joinChoice(for bits: SecurityBits) -> JoinChoice {
    if bits.contains(.sae) && bits.contains(.wpa2) { return .mode(.transition) }
    if bits.contains(.sae) { return .mode(.sae) }
    if bits.contains(.wpa2) { return .mode(.wpa2) }
    if bits.contains(.enterprise) { return .mode(bits.contains(.pmfRequired) ? .eapWPA3 : .eapWPA2) }
    if bits.contains(.owe) { return .unsupported("Enhanced Open (OWE) is not supported by BigSurf WiFi.") }
    if bits.contains(.wep) { return .unsupported("WEP is insecure and not supported.") }
    if bits.contains(.wpa1) { return .unsupported("WPA (version 1) is not supported; the network must offer WPA2 or WPA3.") }
    if bits.contains(.unsupportedAKM) { return .unsupported("This network uses a key management suite BigSurf WiFi does not support.") }
    if bits.contains(.unknown) { return .unsupported("The network's security could not be determined from the scan.") }
    if bits.contains(.open) { return .mode(.open) }
    return .unsupported("The network's security could not be determined from the scan.")
}

func securityLabel(_ bits: SecurityBits) -> String {
    switch joinChoice(for: bits) {
    case .mode(let mode): return mode.shortTitle
    case .unsupported:
        if bits.contains(.owe) { return "OWE" }
        if bits.contains(.wep) { return "WEP" }
        if bits.contains(.wpa1) { return "WPA" }
        return "Unsupported"
    }
}

/// Broker epoch plus profile-store generation from the latest read.
struct BrokerContext: Equatable {
    var epoch: UInt64
    var generation: UInt64
}

enum ServiceState: UInt32 { case unavailable = 0, starting, ready, failed, stopping }
enum LinkPhase: UInt32 {
    case unknown = 0, disconnected, scanning, authenticating, associating, fourWay, groupKey, completed
}
enum RadioState: UInt32 { case unknown = 0, off, on, unsupported }
enum ScanState: UInt32 { case idle = 0, running, ready, failed }

struct StatusSnapshot: Equatable {
    var context: BrokerContext
    var supportedOperations: UInt64
    var currentHandle: UInt64
    var targetHandle: UInt64
    var service: ServiceState
    var phase: LinkPhase
    var portAuthorized: Bool
    var supplicantFresh: Bool
    var kernelFresh: Bool
    var radio: RadioState
    var requestedRadio: RadioState
    var lastError: UInt32
    var frequencyMHz: UInt32
    var bssid: [UInt8]
    var ssid: SSID
    var supportedModes: UInt32
    var hiddenSupported: Bool

    func supports(_ operation: BSControlOperation) -> Bool {
        supportedOperations & (UInt64(1) << UInt64(operation.rawValue)) != 0
    }
    /// The broker's own definition of a usable link: COMPLETED with the
    /// kernel's controlled port authorized in the same observation.
    var connected: Bool { phase == .completed && portAuthorized }
    var joining: Bool {
        switch phase {
        case .authenticating, .associating, .fourWay, .groupKey: return true
        case .completed: return !portAuthorized
        default: return false
        }
    }
}

struct SavedNetwork: Equatable {
    var handle: UInt64
    var mode: SecurityMode
    var hidden: Bool
    var priority: Int32
    var ssid: SSID
}

struct BSSEntry: Equatable {
    var bssid: [UInt8]
    var frequencyMHz: UInt32
    var rssi: Int32
    var security: SecurityBits
    var ssid: SSID
}

struct ScanSnapshot: Equatable {
    var snapshotId: UInt64
    var ageMs: UInt32
    var state: ScanState
    var truncated: Bool
    var entries: [BSSEntry]
}

/// One SSID as seen in a scan: the strongest BSS plus the union of the
/// security of every BSS that advertises it.
struct ScanNetwork: Equatable {
    var ssid: SSID
    var rssi: Int32
    var frequencyMHz: UInt32
    var security: SecurityBits
    var bssCount: Int
    var choice: JoinChoice { joinChoice(for: security) }
}

func groupNetworks(_ entries: [BSSEntry]) -> [ScanNetwork] {
    var byName: [SSID: ScanNetwork] = [:]
    var order: [SSID] = []
    for entry in entries where !entry.ssid.isEmpty && !entry.ssid.bytes.allSatisfy({ $0 == 0 }) {
        if var network = byName[entry.ssid] {
            network.security.formUnion(entry.security)
            network.bssCount += 1
            if entry.rssi > network.rssi { network.rssi = entry.rssi; network.frequencyMHz = entry.frequencyMHz }
            byName[entry.ssid] = network
        } else {
            byName[entry.ssid] = ScanNetwork(ssid: entry.ssid, rssi: entry.rssi, frequencyMHz: entry.frequencyMHz,
                                             security: entry.security, bssCount: 1)
            order.append(entry.ssid)
        }
    }
    return order.compactMap { byName[$0] }.sorted {
        $0.rssi != $1.rssi ? $0.rssi > $1.rssi : $0.ssid.display < $1.ssid.display
    }
}

/// 0...4 bars from RSSI in dBm.
func signalBars(_ rssi: Int32) -> Int {
    if rssi >= -55 { return 4 }
    if rssi >= -67 { return 3 }
    if rssi >= -75 { return 2 }
    if rssi > -100 { return 1 }
    return 0
}

/// The reply to a mutation, exactly as the broker stated it.
struct MutationReply: Equatable {
    var operation: UInt32
    var result: UInt32
    var disposition: UInt32
    var handle: UInt64
    var context: BrokerContext
    var ok: Bool { result == BS_CONTROL_OK.rawValue }
    var committed: Bool {
        disposition == BS_CONTROL_COMMITTED_APPLIED.rawValue || disposition == BS_CONTROL_COMMITTED_NOT_APPLIED.rawValue
    }
}

/// A failure before a typed reply existed (BSControlClientStatus), or a
/// read the broker refused (BSControlResult).
enum BrokerError: Error, Equatable {
    case client(Int32)
    case refused(UInt32)
    /// Refused before any broker state was consulted (epoch 0): the broker's
    /// admission policy, e.g. not the console user or no console user.
    case admission(UInt32)
}

/// What to save. `handle` 0 creates; nonzero replaces that profile.
struct ProfileDraft: Equatable {
    var handle: UInt64
    var mode: SecurityMode
    var hidden: Bool
    var priority: Int32
    var ssid: SSID
    /// Present exactly for the enterprise modes.
    var enterprise: EnterpriseSettings? = nil
}
