// SPDX-License-Identifier: BSD-3-Clause
// User-facing text for broker results, dispositions and link errors. Every
// message states what the broker reported; none guesses beyond it.
import BigSurfControl

enum Messages {
    static let notConsole = "The WiFi service answers only the user logged in at this Mac's screen, and this session is not the active console session. Nothing was changed."

    static func client(_ status: Int32) -> String {
        switch status {
        case Int32(BS_CONTROL_CLIENT_TRANSPORT.rawValue), Int32(BS_CONTROL_CLIENT_CLOSED.rawValue):
            return "The BigSurf WiFi service is not responding. Nothing was changed."
        case Int32(BS_CONTROL_CLIENT_OUTCOME_UNKNOWN.rawValue):
            return "The request was sent but no reply arrived; it may or may not have taken effect."
        case Int32(BS_CONTROL_CLIENT_UNTRUSTED_PEER.rawValue):
            return "The reply did not come from the system WiFi service; refusing to continue."
        case Int32(BS_CONTROL_CLIENT_PROTOCOL.rawValue):
            return "The WiFi service sent a malformed reply."
        case Int32(BS_CONTROL_CLIENT_UNVERIFIED_PEER.rawValue):
            return "The WiFi service's identity was not verified; nothing was sent."
        default:
            return "The request was rejected locally and not sent."
        }
    }

    /// Epoch-0 refusals come from the broker's admission policy.
    static func admission(_ code: UInt32) -> String {
        switch code {
        case BS_CONTROL_DENIED.rawValue: return result(code)
        case BS_CONTROL_UNAVAILABLE.rawValue:
            return "No user is logged in at this Mac's screen; the WiFi service answers only the console user."
        case BS_CONTROL_BUSY.rawValue: return "The WiFi service has too many open connections. Try again in a moment."
        default: return result(code)
        }
    }

    static func result(_ result: UInt32) -> String {
        switch result {
        case BS_CONTROL_DENIED.rawValue:
            return "Only the user logged in at this Mac's screen can control WiFi."
        case BS_CONTROL_UNAVAILABLE.rawValue:
            return "Not possible right now: the WiFi supplicant is not running, the driver connection was lost, the radio is off, or the saved-network store is unavailable."
        case BS_CONTROL_STALE_CONSOLE.rawValue:
            return "The logged-in user changed. Try again."
        case BS_CONTROL_NOT_FOUND.rawValue:
            return "That saved network no longer exists."
        case BS_CONTROL_BUSY.rawValue:
            return "The WiFi service is busy. Try again in a moment."
        case BS_CONTROL_CONFLICT.rawValue:
            return "Saved networks changed in the meantime, or this network is already saved. Nothing was changed; try again."
        case BS_CONTROL_STALE_EPOCH.rawValue:
            return "The WiFi service restarted. Nothing was changed; try again."
        case BS_CONTROL_UNSUPPORTED.rawValue:
            return "Not supported by this WiFi driver or service."
        case BS_CONTROL_INVALID.rawValue:
            return "The WiFi service rejected the request as invalid."
        case BS_CONTROL_TIMEOUT.rawValue:
            return "The WiFi service timed out."
        case BS_CONTROL_OUTCOME_UNKNOWN.rawValue:
            return "The WiFi service could not determine whether this took effect."
        default:
            return "The operation failed."
        }
    }

    static func error(_ error: Error) -> String {
        switch error {
        case BrokerError.client(let status): return client(status)
        case BrokerError.refused(let code): return result(code)
        case BrokerError.admission(let code): return admission(code)
        case let local as LocalProblem: return local.message
        default: return "Unexpected error."
        }
    }

    /// STATUS lastError (BSControlError).
    static func linkError(_ code: UInt32, enterprise: Bool = false) -> String? {
        if enterprise && code == BS_CONTROL_ERROR_CREDENTIAL_REJECTED.rawValue {
            return "The authentication server refused the identity, password or client certificate."
        }
        switch code {
        case BS_CONTROL_ERROR_NONE.rawValue: return nil
        case BS_CONTROL_ERROR_BACKEND_UNAVAILABLE.rawValue: return "The WiFi backend is unavailable."
        case BS_CONTROL_ERROR_AUTH_REJECTED.rawValue: return "The network rejected authentication."
        case BS_CONTROL_ERROR_ASSOC_REJECTED.rawValue: return "The network refused the association."
        case BS_CONTROL_ERROR_NETWORK_NOT_FOUND.rawValue: return "Network not found."
        case BS_CONTROL_ERROR_CREDENTIAL_REJECTED.rawValue: return "Wrong password."
        case BS_CONTROL_ERROR_SERVER_UNTRUSTED.rawValue:
            return "The authentication server's certificate does not match the saved CA certificate or server name."
        case BS_CONTROL_ERROR_STORE.rawValue: return "The saved-network store reported an error."
        case BS_CONTROL_ERROR_APPLICATION.rawValue: return "Saved settings were not applied to the running WiFi supplicant."
        case BS_CONTROL_ERROR_CHILD_EXIT.rawValue: return "The WiFi supplicant stopped."
        case BS_CONTROL_ERROR_DRIVER_LEASE_LOST.rawValue:
            return "The supplicant lost its WiFi driver connection. Connecting to a network (or turning WiFi on) restarts it."
        case BS_CONTROL_ERROR_DRIVER_FAILED.rawValue:
            return "The WiFi driver failed. Connecting to a network (or turning WiFi on) restarts the supplicant."
        default: return "Unknown WiFi error."
        }
    }

    static func service(_ state: ServiceState) -> String {
        switch state {
        case .unavailable: return "WiFi service unavailable"
        case .starting: return "WiFi service starting"
        case .ready: return "WiFi service ready"
        case .failed: return "WiFi service failed"
        case .stopping: return "WiFi service stopping"
        }
    }

    static func phase(_ phase: LinkPhase, authorized: Bool) -> String {
        switch phase {
        case .unknown: return "Link state unknown"
        case .disconnected: return "Not connected"
        case .scanning: return "Scanning"
        case .authenticating: return "Authenticating"
        case .associating: return "Associating"
        case .fourWay: return "Exchanging keys"
        case .groupKey: return "Exchanging group key"
        case .completed: return authorized ? "Connected" : "Associated, port not yet authorized"
        }
    }

    static func radio(_ state: RadioState) -> String {
        switch state {
        case .unknown: return "Radio state unknown"
        case .off: return "WiFi radio off"
        case .on: return "WiFi radio on"
        case .unsupported: return "Radio power control not supported by the driver"
        }
    }

    /// Outcome text for a mutation reply, mirroring the CLI's report().
    /// Returns (message, isError).
    static func mutation(_ reply: MutationReply, what: String) -> (String, Bool) {
        let d = reply.disposition
        switch reply.result {
        case BS_CONTROL_OK.rawValue:
            if d == BS_CONTROL_ACCEPTED.rawValue { return ("\(what): requested.", false) }
            if d == BS_CONTROL_COMMITTED_APPLIED.rawValue { return ("\(what): done.", false) }
            if reply.operation == BS_CONTROL_RADIO.rawValue { return ("\(what): recorded; the radio is changing state.", false) }
            return ("\(what): saved, but not yet applied to the running supplicant (it applies on the next connect or service start).", false)
        case BS_CONTROL_OUTCOME_UNKNOWN.rawValue:
            if d == BS_CONTROL_COMMITTED_NOT_APPLIED.rawValue {
                return ("\(what): saved, but applying it to the supplicant had an unknown outcome.", true)
            }
            return ("\(what): the outcome is unknown; it may or may not have taken effect.", true)
        case BS_CONTROL_FAILED.rawValue where d == BS_CONTROL_COMMITTED_NOT_APPLIED.rawValue:
            return ("\(what): the request was recorded, but the radio transition failed.", true)
        default:
            let text = reply.context.epoch == 0 ? admission(reply.result) : result(reply.result)
            return ("\(what) failed: \(text) Nothing was changed.", true)
        }
    }

    /// Local credential rules, shared with the broker (BSServiceValidateCredential).
    static func credentialProblem(mode: SecurityMode, secret: [UInt8]) -> String? {
        if !mode.needsSecret { return secret.isEmpty ? nil : "Open networks have no password." }
        if secret.isEmpty { return "Enter the network's password." }
        if secret.count > Int(BS_SECRET_MAX) { return "The password is longer than 1024 bytes." }
        if secret.contains(0) || secret.contains(10) || secret.contains(13) {
            return "The password cannot contain line breaks or NUL characters."
        }
        if mode.isEnterprise { return nil } // the EAP password itself has no further rule
        let valid = secret.withUnsafeBufferPointer { BSServiceValidateCredential(UInt32(mode.rawValue), $0.baseAddress, $0.count) == 0 }
        if valid { return nil }
        switch mode {
        case .wpa2: return "WPA2 passwords are 8 to 63 characters (or exactly 64 hexadecimal digits)."
        case .transition, .transitionH2E: return "WPA2/WPA3 passwords are 8 to 63 characters."
        default: return "The password is not valid for this security type."
        }
    }

    /// 802.1X settings, checked with the broker's own rule
    /// (BSEnterpriseValidateCredentials) after these readable checks.
    static func enterpriseProblem(_ e: EnterpriseSettings, secret: [UInt8]) -> String? {
        let what = e.method == .tls ? "the client certificate's passphrase" : "the password"
        if secret.isEmpty { return "Enter \(what)." }
        if let p = credentialProblem(mode: .eapWPA2, secret: secret) { return p }
        let text = Int(BS_CONTROL_MAX_EAP_TEXT)
        if e.identity.isEmpty { return "Enter the identity (user name)." }
        if e.identity.count > text || e.anonymous.count > text || e.serverName.count > text {
            return "Identities and the server name are at most \(text) bytes."
        }
        if (e.identity + e.anonymous).contains(where: { $0 < 0x20 || $0 == 0x7f }) {
            return "Identities cannot contain control characters."
        }
        switch e.trust {
        case .file where e.ca.isEmpty: return "Choose the CA certificate that signed the server's certificate."
        case .system where e.serverName.isEmpty: return "With the system's root certificates, the server name is required."
        case .none where e.method == .ttlsPAP:
            return "TTLS with PAP sends the password in clear text to the server; it requires server validation."
        default: break
        }
        if e.trust == .none && !e.serverName.isEmpty { return "A server name needs a CA certificate to check it against." }
        if e.method == .tls && e.client.isEmpty { return "Choose the client certificate (.p12)." }
        if e.ca.count > Int(BS_CONTROL_MAX_EAP_FILE) || e.client.count > Int(BS_CONTROL_MAX_EAP_FILE) {
            return "Certificate files are at most \(BS_CONTROL_MAX_EAP_FILE) bytes."
        }
        var c = BSEnterpriseProfile()
        c.method = e.method.method; c.phase2 = e.method.phase2; c.ca = e.trust.rawValue
        func put<T>(_ bytes: [UInt8], into field: inout T) {
            withUnsafeMutableBytes(of: &field) { raw in raw.copyBytes(from: bytes.prefix(raw.count - 1)) }
        }
        put(e.identity, into: &c.identity); put(e.anonymous, into: &c.anonymous); put(e.serverName, into: &c.serverName)
        let valid = secret.withUnsafeBufferPointer { s in e.ca.withUnsafeBufferPointer { ca in e.client.withUnsafeBufferPointer { cl in
            BSEnterpriseValidateCredentials(&c, s.baseAddress, s.count, ca.baseAddress, ca.count, cl.baseAddress, cl.count) == 0
        }}}
        if valid { return nil }
        if !e.ca.isEmpty && !e.ca.starts(with: Array("-----BEGIN CERTIFICATE-----".utf8)) {
            return "The CA certificate file is not a certificate."
        }
        if e.method == .tls && e.client.first != 0x30 { return "The client certificate must be a PKCS#12 (.p12) file." }
        if !e.serverName.allSatisfy({ ($0 >= 0x30 && $0 <= 0x39) || ($0 | 0x20 >= 0x61 && $0 | 0x20 <= 0x7a) || $0 == 0x2d || $0 == 0x2e }) {
            return "The server name is a DNS name, such as radius.example.org."
        }
        return "These enterprise settings are not valid."
    }
}
