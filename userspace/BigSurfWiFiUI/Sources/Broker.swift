// SPDX-License-Identifier: BSD-3-Clause
// The typed broker interface the menu-bar app uses, and its production
// implementation over the broker's own C client (ControlClient.c).
import BigSurfControl
import Foundation

/// Synchronous; one caller at a time (the controller's worker queue).
/// Reads throw BrokerError on a client failure or a non-OK result. Mutations
/// throw only for client failures; a typed reply is returned as is, whatever
/// its result, so the caller can report dispositions exactly.
protocol WiFiBroker: AnyObject {
    func status(epoch: UInt64) throws -> StatusSnapshot
    func list(epoch: UInt64) throws -> (BrokerContext, [SavedNetwork])
    /// Every page of one snapshot of the broker's BSS table (no new scan).
    func scanResults(epoch: UInt64) throws -> ScanSnapshot
    func scan(epoch: UInt64) throws -> MutationReply
    func connect(_ context: BrokerContext, handle: UInt64) throws -> MutationReply
    func disconnect(epoch: UInt64) throws -> MutationReply
    func radio(epoch: UInt64, on: Bool) throws -> MutationReply
    func setPriority(_ context: BrokerContext, handle: UInt64, priority: Int32) throws -> MutationReply
    func forget(_ context: BrokerContext, handle: UInt64) throws -> MutationReply
    /// `secret` is borrowed; the caller clears it.
    func save(_ context: BrokerContext, profile: ProfileDraft, secret: [UInt8]) throws -> MutationReply
    func replaceSecret(_ context: BrokerContext, handle: UInt64, mode: SecurityMode, secret: [UInt8]) throws -> MutationReply
}

/// Clears a secret buffer in place (BSSecretClear cannot be optimized away).
func clearSecret(_ secret: inout [UInt8]) {
    secret.withUnsafeMutableBytes { BSSecretClear($0.baseAddress, $0.count) }
    secret.removeAll()
}

private func bytes<T>(_ tuple: T, count: Int) -> [UInt8] {
    withUnsafeBytes(of: tuple) { Array($0.prefix(count)) }
}

/// Production broker: one BSControlClient at a time, recreated after any
/// transport/protocol failure (which closes it). With the production factory
/// the client requires a root peer, so a fresh client is verified by a STATUS
/// read before any mutation (and therefore any secret) is sent.
final class ControlBroker: WiFiBroker {
    private let factory: () -> OpaquePointer?
    private var client: OpaquePointer?
    private var verified = false
    /// Client-side copy of the broker's per-peer token bucket
    /// (BS_CONTROL_SERVER_RATE_BURST tokens, one per ..._INTERVAL_NS). The
    /// broker closes a peer that runs dry, without a reply, which would turn a
    /// mutation into "outcome unknown"; so requests wait for a token here,
    /// keeping one in reserve for timing differences.
    private var tokens = Double(BS_CONTROL_SERVER_RATE_BURST) - 1
    private var refilledAt = clock_gettime_nsec_np(CLOCK_MONOTONIC)

    init(factory: @escaping () -> OpaquePointer?) { self.factory = factory }
    deinit { if let client { BSControlClientDestroy(client) } }

    static func production() -> ControlBroker { ControlBroker { BSControlClientCreate(nil) } }

    private func current() throws -> OpaquePointer {
        if let client, BSControlClientIsClosed(client) == 0 { return client }
        if let client { BSControlClientDestroy(client) }
        client = nil
        verified = false
        guard let fresh = factory() else { throw BrokerError.client(Int32(BS_CONTROL_CLIENT_TRANSPORT.rawValue)) }
        client = fresh
        return fresh
    }

    private func pace() {
        let interval = Double(BS_CONTROL_SERVER_RATE_INTERVAL_NS), capacity = Double(BS_CONTROL_SERVER_RATE_BURST) - 1
        func refill() {
            let now = clock_gettime_nsec_np(CLOCK_MONOTONIC)
            tokens = min(capacity, tokens + Double(now &- refilledAt) / interval)
            refilledAt = now
        }
        refill()
        if tokens < 1 {
            usleep(useconds_t((1 - tokens) * interval / 1000) + 1000)
            refill()
        }
        tokens -= 1
    }

    private func read(_ call: (OpaquePointer, UnsafeMutablePointer<BSControlReply>) -> Int32) throws -> BSControlReply {
        var c = try current()
        let established = verified
        pace()
        var reply = BSControlReply()
        var status = call(c, &reply)
        if status == Int32(BS_CONTROL_CLIENT_TRANSPORT.rawValue) && established {
            // The broker closes established connections when the console
            // session changes (lock, switch, login). A read is safe to repeat
            // once on a new connection; mutations never are.
            c = try current()
            pace()
            status = call(c, &reply)
        }
        guard status == Int32(BS_CONTROL_CLIENT_REPLY.rawValue) else { throw BrokerError.client(status) }
        verified = true
        guard reply.result == BS_CONTROL_OK.rawValue else {
            throw reply.brokerEpoch == 0 ? BrokerError.admission(reply.result) : BrokerError.refused(reply.result)
        }
        return reply
    }

    private func mutate(_ call: (OpaquePointer, UnsafeMutablePointer<BSControlReply>) -> Int32) throws -> MutationReply {
        var c = try current()
        if !verified {
            // A new connection: let a read establish (and check) the peer.
            // A refused STATUS still came from the verified peer.
            do { _ = try read { BSControlClientStatus($0, 0, $1) } }
            catch BrokerError.refused(_) {} catch BrokerError.admission(_) {}
            c = try current()
            if !verified { throw BrokerError.client(Int32(BS_CONTROL_CLIENT_UNVERIFIED_PEER.rawValue)) }
        }
        var reply = BSControlReply()
        pace()
        let status = call(c, &reply)
        guard status == Int32(BS_CONTROL_CLIENT_REPLY.rawValue) else { throw BrokerError.client(status) }
        return MutationReply(operation: reply.operation, result: reply.result,
                             disposition: reply.body.mutation.disposition,
                             handle: reply.body.mutation.profileHandle,
                             context: BrokerContext(epoch: reply.brokerEpoch, generation: reply.storeGeneration))
    }

    func status(epoch: UInt64) throws -> StatusSnapshot {
        let r = try read { BSControlClientStatus($0, epoch, $1) }
        let s = r.body.status
        return StatusSnapshot(
            context: BrokerContext(epoch: r.brokerEpoch, generation: r.storeGeneration),
            supportedOperations: s.supportedOperations, currentHandle: s.currentProfileHandle,
            targetHandle: s.targetProfileHandle,
            service: ServiceState(rawValue: s.serviceState) ?? .unavailable,
            phase: LinkPhase(rawValue: s.phase) ?? .unknown, portAuthorized: s.portAuthorized == 1,
            supplicantFresh: s.observationFlags & BS_CONTROL_OBSERVATION_SUPPLICANT_FRESH.rawValue != 0,
            kernelFresh: s.observationFlags & BS_CONTROL_OBSERVATION_KERNEL_FRESH.rawValue != 0,
            radio: RadioState(rawValue: s.radioState) ?? .unknown,
            requestedRadio: RadioState(rawValue: s.requestedRadioState) ?? .unknown,
            lastError: s.lastError, frequencyMHz: s.frequencyMHz, bssid: bytes(s.bssid, count: 6),
            ssid: SSID(bytes(s.ssid, count: Int(s.ssidLength))), supportedModes: s.supportedProfileModes,
            hiddenSupported: s.hiddenProfilesSupported == 1)
    }

    func list(epoch: UInt64) throws -> (BrokerContext, [SavedNetwork]) {
        var r = try read { BSControlClientList($0, epoch, $1) }
        let count = Int(r.body.list.count)
        let networks: [SavedNetwork] = withUnsafeBytes(of: &r.body.list.entries) { raw in
            let entries = raw.bindMemory(to: BSControlProfile.self)
            return (0..<count).map { i in
                let p = entries[i]
                return SavedNetwork(handle: p.profileHandle, mode: SecurityMode(rawValue: p.mode) ?? .open,
                                    hidden: p.hidden == 1, priority: p.priority,
                                    ssid: SSID(bytes(p.ssid, count: Int(p.ssidLength))))
            }
        }
        return (BrokerContext(epoch: r.brokerEpoch, generation: r.storeGeneration), networks)
    }

    func scanResults(epoch: UInt64) throws -> ScanSnapshot {
        var r = try read { BSControlClientScanResults($0, epoch, 0, 0, $1) }
        let snapshot = r.body.scan.snapshotId, total = r.body.scan.totalCount
        var result = ScanSnapshot(snapshotId: snapshot, ageMs: r.body.scan.ageMs,
                                  state: ScanState(rawValue: r.body.scan.state) ?? .idle,
                                  truncated: r.body.scan.flags & BS_CONTROL_SCAN_TRUNCATED.rawValue != 0, entries: [])
        while true {
            let count = Int(r.body.scan.count)
            withUnsafeBytes(of: &r.body.scan.entries) { raw in
                let entries = raw.bindMemory(to: BSControlBSS.self)
                for i in 0..<count {
                    let b = entries[i]
                    result.entries.append(BSSEntry(bssid: bytes(b.bssid, count: 6), frequencyMHz: b.frequencyMHz,
                                                   rssi: b.rssiDbm, security: SecurityBits(rawValue: b.securityBits),
                                                   ssid: SSID(bytes(b.ssid, count: Int(b.ssidLength)))))
                }
            }
            let next = r.body.scan.nextOffset
            if next == BS_CONTROL_SCAN_END { break }
            r = try read { BSControlClientScanResults($0, epoch, snapshot, next, $1) }
            // The client validated paging against this request; the snapshot
            // must also keep its size across pages.
            if r.body.scan.totalCount != total { throw BrokerError.client(Int32(BS_CONTROL_CLIENT_PROTOCOL.rawValue)) }
        }
        return result
    }

    func scan(epoch: UInt64) throws -> MutationReply { try mutate { BSControlClientScan($0, epoch, $1) } }
    func disconnect(epoch: UInt64) throws -> MutationReply { try mutate { BSControlClientDisconnect($0, epoch, $1) } }
    func radio(epoch: UInt64, on: Bool) throws -> MutationReply {
        let state = on ? BS_CONTROL_RADIO_ON.rawValue : BS_CONTROL_RADIO_OFF.rawValue
        return try mutate { BSControlClientRadio($0, epoch, state, $1) }
    }
    func connect(_ c: BrokerContext, handle: UInt64) throws -> MutationReply {
        try mutate { BSControlClientConnect($0, c.epoch, c.generation, handle, $1) }
    }
    func setPriority(_ c: BrokerContext, handle: UInt64, priority: Int32) throws -> MutationReply {
        try mutate { BSControlClientSetPriority($0, c.epoch, c.generation, handle, priority, $1) }
    }
    func forget(_ c: BrokerContext, handle: UInt64) throws -> MutationReply {
        try mutate { BSControlClientForget($0, c.epoch, c.generation, handle, $1) }
    }
    func save(_ c: BrokerContext, profile: ProfileDraft, secret: [UInt8]) throws -> MutationReply {
        if let e = profile.enterprise { return try saveEnterprise(c, profile: profile, settings: e, secret: secret) }
        return try profile.ssid.bytes.withUnsafeBufferPointer { ssid in
            try secret.withUnsafeBufferPointer { s in
                var p = BSControlClientProfile(profileHandle: profile.handle, mode: profile.mode.rawValue,
                                               hidden: profile.hidden ? 1 : 0, priority: profile.priority,
                                               ssidLength: UInt32(ssid.count), ssid: ssid.baseAddress)
                return try mutate { BSControlClientSave($0, c.epoch, c.generation, &p, s.baseAddress, s.count, $1) }
            }
        }
    }
    private func saveEnterprise(_ c: BrokerContext, profile: ProfileDraft, settings e: EnterpriseSettings,
                                secret: [UInt8]) throws -> MutationReply {
        try profile.ssid.bytes.withUnsafeBufferPointer { ssid in
        try secret.withUnsafeBufferPointer { s in
        try e.identity.withUnsafeBufferPointer { identity in
        try e.anonymous.withUnsafeBufferPointer { anonymous in
        try e.serverName.withUnsafeBufferPointer { server in
        try e.ca.withUnsafeBufferPointer { ca in
        try e.client.withUnsafeBufferPointer { client in
            var p = BSControlClientProfile(profileHandle: profile.handle, mode: profile.mode.rawValue,
                                           hidden: profile.hidden ? 1 : 0, priority: profile.priority,
                                           ssidLength: UInt32(ssid.count), ssid: ssid.baseAddress)
            var x = BSControlClientEnterprise(method: e.method.method, phase2: e.method.phase2, trust: e.trust.rawValue,
                                              identity: identity.baseAddress, anonymous: anonymous.baseAddress,
                                              serverName: server.baseAddress, identityLength: UInt32(identity.count),
                                              anonymousLength: UInt32(anonymous.count), serverNameLength: UInt32(server.count),
                                              ca: ca.baseAddress, client: client.baseAddress,
                                              caLength: UInt32(ca.count), clientLength: UInt32(client.count))
            return try mutate { BSControlClientSaveEnterprise($0, c.epoch, c.generation, &p, &x, s.baseAddress, s.count, $1) }
        }}}}}}}
    }
    func replaceSecret(_ c: BrokerContext, handle: UInt64, mode: SecurityMode, secret: [UInt8]) throws -> MutationReply {
        try secret.withUnsafeBufferPointer { s in
            try mutate { BSControlClientReplaceSecret($0, c.epoch, c.generation, handle, mode.rawValue, s.baseAddress, s.count, $1) }
        }
    }
}
