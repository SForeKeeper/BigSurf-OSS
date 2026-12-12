// SPDX-License-Identifier: BSD-3-Clause
// In-memory broker for view-model tests: profile store with generations and
// handles, scripted STATUS sequences and scripted replies/failures.
import BigSurfControl

final class InlineScheduler: Scheduler {
    var onSleep: (() -> Void)?
    var sleeps = 0
    func work(_ block: @escaping () -> Void) { block() }
    func deliver(_ block: @escaping () -> Void) { block() }
    func sleep(milliseconds: Int) { sleeps += 1; onSleep?() }
    /// With `deferLater`, delayed work waits in `pending` until `runPending`,
    /// so a test can start other work in between, as the serial queue allows.
    var deferLater = false
    var pending: [() -> Void] = []
    func later(milliseconds: Int, _ block: @escaping () -> Void) {
        sleeps += 1
        if deferLater { pending.append(block) } else { block() }
    }
    func runPending() {
        while !pending.isEmpty { pending.removeFirst()() }
    }
}

func makeStatus(epoch: UInt64 = 0xE90C, generation: UInt64 = 1) -> StatusSnapshot {
    let all = (UInt64(BS_CONTROL_STATUS.rawValue)...UInt64(BS_CONTROL_SCAN_RESULTS.rawValue))
        .filter { $0 != UInt64(BS_CONTROL_RADIO.rawValue) }.reduce(UInt64(0)) { $0 | (1 << $1) }
    return StatusSnapshot(context: BrokerContext(epoch: epoch, generation: generation), supportedOperations: all,
                          currentHandle: 0, targetHandle: 0, service: .ready, phase: .disconnected,
                          portAuthorized: false, supplicantFresh: true, kernelFresh: true, radio: .unsupported,
                          requestedRadio: .unknown, lastError: 0, frequencyMHz: 0, bssid: [0, 0, 0, 0, 0, 0],
                          ssid: SSID([]), supportedModes: 0xFF, hiddenSupported: true)
}

final class FakeBroker: WiFiBroker {
    var epoch: UInt64 = 0xE90C
    var generation: UInt64 = 1
    var saved: [SavedNetwork] = []
    var secrets: [UInt64: [UInt8]] = [:]
    var nextHandle: UInt64 = 0x1000
    var base = makeStatus()
    /// Consumed one per STATUS call; the last one sticks.
    var statusQueue: [StatusSnapshot] = []
    var scanEntries: [BSSEntry] = []
    var scanStates: [ScanState] = []
    var calls: [String] = []
    /// Thrown once by the named call.
    var throwing: [String: BrokerError] = [:]
    /// (result, disposition) returned once by the named mutation.
    var replies: [String: (UInt32, UInt32)] = [:]
    /// What SAVE received (secret bytes are kept to assert exact transfer).
    var savedDrafts: [ProfileDraft] = []
    var connected: [UInt64] = []

    private func enter(_ name: String) throws {
        calls.append(name)
        if let error = throwing.removeValue(forKey: name) { throw error }
    }
    private func context() -> BrokerContext { BrokerContext(epoch: epoch, generation: generation) }
    private func scripted(_ name: String, op: BSControlOperation, handle: UInt64) -> MutationReply? {
        guard let (result, disposition) = replies.removeValue(forKey: name) else { return nil }
        return MutationReply(operation: op.rawValue, result: result, disposition: disposition, handle: handle, context: context())
    }
    private func checkContext(_ c: BrokerContext, op: BSControlOperation) -> MutationReply? {
        if c.epoch != epoch { return MutationReply(operation: op.rawValue, result: BS_CONTROL_STALE_EPOCH.rawValue,
                                                   disposition: 0, handle: 0, context: context()) }
        if c.generation != generation { return MutationReply(operation: op.rawValue, result: BS_CONTROL_CONFLICT.rawValue,
                                                             disposition: 0, handle: 0, context: context()) }
        return nil
    }
    private func committed(_ op: BSControlOperation, handle: UInt64) -> MutationReply {
        generation += 1
        return MutationReply(operation: op.rawValue, result: BS_CONTROL_OK.rawValue,
                             disposition: BS_CONTROL_COMMITTED_APPLIED.rawValue, handle: handle, context: context())
    }

    func status(epoch e: UInt64) throws -> StatusSnapshot {
        try enter("status")
        var s = statusQueue.count > 1 ? statusQueue.removeFirst() : (statusQueue.first ?? base)
        s.context = context()
        return s
    }
    func list(epoch e: UInt64) throws -> (BrokerContext, [SavedNetwork]) {
        try enter("list")
        return (context(), saved)
    }
    func scanResults(epoch e: UInt64) throws -> ScanSnapshot {
        try enter("scanResults")
        let state = scanStates.count > 1 ? scanStates.removeFirst() : (scanStates.first ?? .ready)
        return ScanSnapshot(snapshotId: 7, ageMs: 1500, state: state, truncated: false, entries: scanEntries)
    }
    func scan(epoch e: UInt64) throws -> MutationReply {
        try enter("scan")
        return scripted("scan", op: BS_CONTROL_SCAN, handle: 0) ??
            MutationReply(operation: BS_CONTROL_SCAN.rawValue, result: 0, disposition: BS_CONTROL_ACCEPTED.rawValue,
                          handle: 0, context: context())
    }
    func connect(_ c: BrokerContext, handle: UInt64) throws -> MutationReply {
        try enter("connect")
        if let r = scripted("connect", op: BS_CONTROL_CONNECT, handle: handle) { return r }
        if let r = checkContext(c, op: BS_CONTROL_CONNECT) { return r }
        guard saved.contains(where: { $0.handle == handle }) else {
            return MutationReply(operation: BS_CONTROL_CONNECT.rawValue, result: BS_CONTROL_NOT_FOUND.rawValue,
                                 disposition: 0, handle: 0, context: context())
        }
        connected.append(handle)
        return MutationReply(operation: BS_CONTROL_CONNECT.rawValue, result: 0, disposition: BS_CONTROL_ACCEPTED.rawValue,
                             handle: handle, context: context())
    }
    func disconnect(epoch e: UInt64) throws -> MutationReply {
        try enter("disconnect")
        return scripted("disconnect", op: BS_CONTROL_DISCONNECT, handle: 0) ??
            MutationReply(operation: BS_CONTROL_DISCONNECT.rawValue, result: 0, disposition: BS_CONTROL_ACCEPTED.rawValue,
                          handle: 0, context: context())
    }
    func radio(epoch e: UInt64, on: Bool) throws -> MutationReply {
        try enter(on ? "radio-on" : "radio-off")
        return scripted("radio", op: BS_CONTROL_RADIO, handle: 0) ??
            MutationReply(operation: BS_CONTROL_RADIO.rawValue, result: 0, disposition: BS_CONTROL_COMMITTED_APPLIED.rawValue,
                          handle: 0, context: context())
    }
    func setPriority(_ c: BrokerContext, handle: UInt64, priority: Int32) throws -> MutationReply {
        try enter("priority")
        if let r = checkContext(c, op: BS_CONTROL_SET_PRIORITY) { return r }
        guard let i = saved.firstIndex(where: { $0.handle == handle }) else {
            return MutationReply(operation: BS_CONTROL_SET_PRIORITY.rawValue, result: BS_CONTROL_NOT_FOUND.rawValue,
                                 disposition: 0, handle: 0, context: context())
        }
        saved[i].priority = priority
        return committed(BS_CONTROL_SET_PRIORITY, handle: handle)
    }
    func forget(_ c: BrokerContext, handle: UInt64) throws -> MutationReply {
        try enter("forget")
        if let r = scripted("forget", op: BS_CONTROL_FORGET, handle: 0) { return r }
        if let r = checkContext(c, op: BS_CONTROL_FORGET) { return r }
        saved.removeAll { $0.handle == handle }
        secrets[handle] = nil
        return committed(BS_CONTROL_FORGET, handle: 0)
    }
    func save(_ c: BrokerContext, profile: ProfileDraft, secret: [UInt8]) throws -> MutationReply {
        try enter("save")
        savedDrafts.append(profile)
        if let r = scripted("save", op: BS_CONTROL_SAVE, handle: 0) { return r }
        if let r = checkContext(c, op: BS_CONTROL_SAVE) { return r }
        var handle = profile.handle
        if handle == 0 {
            if saved.contains(where: { $0.ssid == profile.ssid }) {
                return MutationReply(operation: BS_CONTROL_SAVE.rawValue, result: BS_CONTROL_CONFLICT.rawValue,
                                     disposition: 0, handle: 0, context: context())
            }
            handle = nextHandle; nextHandle += 1
            saved.append(SavedNetwork(handle: handle, mode: profile.mode, hidden: profile.hidden,
                                      priority: profile.priority, ssid: profile.ssid))
        } else if let i = saved.firstIndex(where: { $0.handle == handle }) {
            saved[i] = SavedNetwork(handle: handle, mode: profile.mode, hidden: profile.hidden,
                                    priority: profile.priority, ssid: profile.ssid)
        }
        secrets[handle] = secret
        return committed(BS_CONTROL_SAVE, handle: handle)
    }
    func replaceSecret(_ c: BrokerContext, handle: UInt64, mode: SecurityMode, secret: [UInt8]) throws -> MutationReply {
        try enter("replaceSecret")
        if let r = checkContext(c, op: BS_CONTROL_REPLACE_SECRET) { return r }
        secrets[handle] = secret
        return committed(BS_CONTROL_REPLACE_SECRET, handle: handle)
    }
}
