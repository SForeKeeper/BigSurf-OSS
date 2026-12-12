// SPDX-License-Identifier: BSD-3-Clause
// View model for the menu-bar app: owns the latest broker snapshots, runs every
// broker exchange on one worker, and turns replies into truthful state and
// messages. AppKit-free so host tests can drive it with a fake broker.
import BigSurfControl
import Foundation

struct AddressInfo: Equatable {
    var interface: String
    var ipv4: [String]
    var router: String?
}

struct Notice: Equatable {
    var message: String
    var isError: Bool
    /// Set when re-entering the password is the likely fix.
    var passwordHandle: UInt64? = nil
    /// Distinguishes repeated, otherwise identical notices.
    var serial: Int = 0
}

enum RadioControl: Equatable {
    case unknown
    case unsupported
    case available(on: Bool)
}

struct WiFiState: Equatable {
    /// nil until the first read finishes.
    var reachable: Bool? = nil
    var readProblem: String? = nil
    var status: StatusSnapshot? = nil
    var saved: [SavedNetwork] = []
    var scan: ScanSnapshot? = nil
    var networks: [ScanNetwork] = []
    var address: AddressInfo? = nil
    /// Captive-portal probe of the current connection; nil when not
    /// connected with an address, or not probed.
    var captive: CaptiveResult? = nil
    /// A user-started action (save, join) is running; the menu disables
    /// actions while it is set.
    var activity: String? = nil
    /// A scan is in flight. Not busy: actions stay available meanwhile.
    var scanning = false
    var notice: Notice? = nil

    var busy: Bool { activity != nil }

    var currentNetwork: SavedNetwork? {
        guard let s = status, s.currentHandle != 0 else { return nil }
        return saved.first { $0.handle == s.currentHandle }
    }
    /// Name of the network the link is on (or being joined), from STATUS.
    var linkName: String? {
        guard let s = status else { return nil }
        if !s.ssid.isEmpty { return s.ssid.display }
        if let n = currentNetwork { return n.ssid.display }
        return nil
    }
    /// RSSI of the associated BSS in the latest scan snapshot, if listed.
    var signal: Int32? {
        guard let s = status, s.connected || s.joining, s.bssid.contains(where: { $0 != 0 }) else { return nil }
        return scan?.entries.first { $0.bssid == s.bssid }?.rssi
    }
    var radioControl: RadioControl {
        guard let s = status else { return .unknown }
        if !s.supports(BS_CONTROL_RADIO) || s.radio == .unsupported { return .unsupported }
        switch s.radio {
        case .on: return .available(on: true)
        case .off: return .available(on: false)
        default:
            if s.requestedRadio == .off { return .available(on: false) }
            if s.requestedRadio == .on { return .available(on: true) }
            return .unknown
        }
    }
    func saved(ssid: SSID) -> SavedNetwork? { saved.first { $0.ssid == ssid } }
}

/// Where work and state delivery run. Production: a serial queue and main;
/// tests: inline.
protocol Scheduler: AnyObject {
    func work(_ block: @escaping () -> Void)
    func deliver(_ block: @escaping () -> Void)
    func sleep(milliseconds: Int)
    /// Runs `block` as a separate work item after the delay, so work queued
    /// meanwhile runs first.
    func later(milliseconds: Int, _ block: @escaping () -> Void)
}

final class DispatchScheduler: Scheduler {
    private let queue = DispatchQueue(label: "org.bigsurf.wifi.ui.broker", qos: .userInitiated)
    func work(_ block: @escaping () -> Void) { queue.async(execute: block) }
    func deliver(_ block: @escaping () -> Void) { DispatchQueue.main.async(execute: block) }
    func sleep(milliseconds: Int) { usleep(useconds_t(milliseconds) * 1000) }
    func later(milliseconds: Int, _ block: @escaping () -> Void) {
        queue.asyncAfter(deadline: .now() + .milliseconds(milliseconds), execute: block)
    }
}

final class WiFiController {
    private(set) var state = WiFiState() { didSet { if state != oldValue { onChange?(state) } } }
    var onChange: ((WiFiState) -> Void)?

    private let broker: WiFiBroker
    private let scheduler: Scheduler
    private let addressLookup: () -> AddressInfo?
    /// Join monitoring: polls x interval.
    var joinPolls = 60, pollIntervalMs = 500, scanPolls = 20
    /// Main thread only.
    private var serial = 0
    /// Whether this process belongs to the active console session (nil when
    /// unknown). The broker drops connections from anyone else without a
    /// reply, so a transport failure is explained with this local fact.
    var isConsoleSession: () -> Bool? = { nil }

    /// Captive-portal probe over the named interface (CaptiveProbe.run in the
    /// app); nil disables probing. Runs on the worker.
    private let captiveProbe: ((String) -> CaptiveResult)?
    private let uptime: () -> TimeInterval
    /// Worker only: the connection last probed and its result. A connection
    /// is probed once when it has an address; a captive or failed result is
    /// probed again at most every `captiveRetrySeconds`, so signing in clears it.
    private var probedConnection: String?
    private var probedAt: TimeInterval = 0
    private var probeResult: CaptiveResult?
    var captiveRetrySeconds: TimeInterval = 20

    init(broker: WiFiBroker, scheduler: Scheduler, addressLookup: @escaping () -> AddressInfo? = { nil },
         captiveProbe: ((String) -> CaptiveResult)? = nil,
         uptime: @escaping () -> TimeInterval = { ProcessInfo.processInfo.systemUptime }) {
        self.broker = broker
        self.scheduler = scheduler
        self.addressLookup = addressLookup
        self.captiveProbe = captiveProbe
        self.uptime = uptime
    }

    /// Worker only.
    private func captiveState(_ status: StatusSnapshot, _ address: AddressInfo?) -> CaptiveResult? {
        guard let captiveProbe, status.connected, let address, let ipv4 = address.ipv4.first else {
            probedConnection = nil; probeResult = nil
            return nil
        }
        let connection = "\(status.currentHandle) \(status.bssid) \(address.interface) \(ipv4)"
        let now = uptime()
        let retry = probeResult != .online && now - probedAt >= captiveRetrySeconds
        if connection != probedConnection || retry {
            let result = captiveProbe(address.interface)
            if result != probeResult || connection != probedConnection {
                switch result {
                case .online: CaptiveProbe.log.info("probe \(address.interface, privacy: .public): online")
                case .captive(let portal):
                    CaptiveProbe.log.notice("probe \(address.interface, privacy: .public): captive portal=\(portal, privacy: .private)")
                case .failed(let why):
                    CaptiveProbe.log.notice("probe \(address.interface, privacy: .public): failed \(why, privacy: .public)")
                }
            }
            probedConnection = connection; probedAt = now; probeResult = result
        }
        return probeResult
    }

    /// Main thread: forget the result so the next read probes again (after
    /// the user signed in, or asked to check).
    func recheckCaptive() {
        scheduler.work { [self] in probedConnection = nil; readAll(scanResults: false) }
    }

    // MARK: worker helpers (run on the worker only)

    private func post(_ change: @escaping (inout WiFiState) -> Void) {
        scheduler.deliver { [weak self] in
            guard let self else { return }
            var s = self.state
            change(&s)
            self.state = s
        }
    }
    /// `endsActivity`: the notice is the outcome of the running action.
    private func notice(_ message: String, error: Bool, password: UInt64? = nil, endsActivity: Bool = true) {
        post { [weak self] s in
            guard let self else { return }
            self.serial += 1
            s.notice = Notice(message: message, isError: error, passwordHandle: password, serial: self.serial)
            if endsActivity { s.activity = nil }
        }
    }
    private func activity(_ text: String?) { post { $0.activity = text } }

    @discardableResult
    private func readAll(scanResults: Bool) -> StatusSnapshot? {
        do {
            let status = try broker.status(epoch: 0)
            let (_, saved) = try broker.list(epoch: status.context.epoch)
            var scan: ScanSnapshot? = nil
            var scanProblem = false
            if scanResults {
                do { scan = try broker.scanResults(epoch: status.context.epoch) }
                catch BrokerError.refused(_) { scanProblem = true }
            }
            let address = status.connected ? addressLookup() : nil
            let captive = captiveState(status, address)
            post {
                $0.captive = captive
                $0.reachable = true
                $0.readProblem = nil
                $0.status = status
                $0.saved = saved
                if let scan { $0.scan = scan; $0.networks = groupNetworks(scan.entries) }
                else if scanProblem { $0.scan = nil; $0.networks = [] }
                $0.address = address
            }
            return status
        } catch {
            let message = explain(error)
            var denied = error as? BrokerError == .refused(BS_CONTROL_DENIED.rawValue)
            if case BrokerError.admission(_) = error { denied = true } // the broker answered
            post {
                $0.reachable = denied
                $0.readProblem = message
                if !denied { $0.status = nil; $0.address = nil; $0.captive = nil }
            }
            return nil
        }
    }

    private func explain(_ error: Error) -> String {
        if case BrokerError.client(let status) = error,
           status == Int32(BS_CONTROL_CLIENT_TRANSPORT.rawValue) || status == Int32(BS_CONTROL_CLIENT_CLOSED.rawValue),
           isConsoleSession() == false {
            return Messages.notConsole
        }
        return Messages.error(error)
    }

    private func fail(_ error: Error, what: String) {
        notice("\(what) failed: \(explain(error))", error: true)
        readAll(scanResults: false)
    }

    private func report(_ reply: MutationReply, what: String) -> Bool {
        let (message, isError) = Messages.mutation(reply, what: what)
        notice(message, error: isError)
        return !isError
    }

    // MARK: public operations (call on the main thread)

    func refresh(scanResults: Bool = true) {
        scheduler.work { [self] in readAll(scanResults: scanResults) }
    }

    func clearNotice() { state.notice = nil }

    private func localNotice(_ message: String, isError: Bool) {
        serial += 1
        state.notice = Notice(message: message, isError: isError, serial: serial)
    }

    /// Starts a scan and follows it. A scan is not busy: it sets `scanning`,
    /// never `activity`, and each poll is its own work item, so an action
    /// started meanwhile runs between polls instead of after the scan. The
    /// broker does not gate CONNECT, DISCONNECT or RADIO on a running scan.
    func scan() {
        guard !state.scanning else { return }
        state.scanning = true
        scheduler.work { [self] in
            do {
                let status = try broker.status(epoch: 0)
                let reply = try broker.scan(epoch: status.context.epoch)
                if reply.ok { return pollScan(epoch: status.context.epoch, remaining: max(scanPolls, 1)) }
                if reply.result != BS_CONTROL_BUSY.rawValue {
                    let (message, isError) = Messages.mutation(reply, what: "Scan")
                    notice(message, error: isError, endsActivity: false)
                }
                endScan()
            } catch { failScan(error) }
        }
    }

    private func pollScan(epoch: UInt64, remaining: Int) {
        scheduler.later(milliseconds: pollIntervalMs) { [self] in
            do {
                let results = try broker.scanResults(epoch: epoch)
                post { $0.scan = results; $0.networks = groupNetworks(results.entries) }
                if results.state == .running && remaining > 1 { return pollScan(epoch: epoch, remaining: remaining - 1) }
                endScan()
            } catch BrokerError.refused(_) {
                // An action in between (radio off, a supplicant restart) ended
                // the scan or the epoch; the fresh read shows the outcome.
                endScan()
            } catch { failScan(error) }
        }
    }

    private func endScan() {
        readAll(scanResults: true)
        post { $0.scanning = false }
    }

    private func failScan(_ error: Error) {
        notice("Scan failed: \(explain(error))", error: true, endsActivity: false)
        readAll(scanResults: false)
        post { $0.scanning = false }
    }

    func connect(handle: UInt64) {
        scheduler.work { [self] in
            do {
                let (context, saved) = try broker.list(epoch: 0)
                guard let network = saved.first(where: { $0.handle == handle }) else {
                    notice(Messages.result(BS_CONTROL_NOT_FOUND.rawValue), error: true)
                    readAll(scanResults: false)
                    return
                }
                startJoin(network, context: context)
            } catch { fail(error, what: "Connect") }
        }
    }

    /// Saves (creating, or replacing the profile with the same SSID) and
    /// joins. Takes the secret: the caller's copy is cleared before return.
    func join(ssid: SSID, mode: SecurityMode, hidden: Bool, secret: inout [UInt8],
              enterprise: EnterpriseSettings? = nil) {
        let name = ssid.display
        if ssid.bytes.isEmpty || ssid.bytes.count > Int(BS_CONTROL_MAX_SSID) {
            clearSecret(&secret)
            localNotice("A network name is 1 to 32 bytes.", isError: true)
            return
        }
        let problem: String?
        if mode.isEnterprise {
            problem = enterprise.map { Messages.enterpriseProblem($0, secret: secret) } ?? "Enter the enterprise settings."
        } else {
            problem = enterprise == nil ? Messages.credentialProblem(mode: mode, secret: secret)
                                        : "Personal networks have no enterprise settings."
        }
        if let problem {
            clearSecret(&secret)
            localNotice(problem, isError: true)
            return
        }
        var owned = secret
        clearSecret(&secret)
        scheduler.work { [self] in
            defer { clearSecret(&owned) }
            activity("Saving “\(name)”…")
            do {
                let (context, saved) = try broker.list(epoch: 0)
                let existing = saved.first { $0.ssid == ssid }
                if existing == nil && saved.count >= Int(BS_CONTROL_MAX_PROFILES) {
                    notice("At most \(BS_CONTROL_MAX_PROFILES) networks can be saved; forget one first.", error: true)
                    return
                }
                let draft = ProfileDraft(handle: existing?.handle ?? 0, mode: mode, hidden: hidden,
                                         priority: existing?.priority ?? 0, ssid: ssid, enterprise: enterprise)
                let reply = try broker.save(context, profile: draft, secret: owned)
                clearSecret(&owned)
                guard reply.committed, reply.result == BS_CONTROL_OK.rawValue else {
                    _ = report(reply, what: "Saving “\(name)”")
                    readAll(scanResults: false)
                    return
                }
                let network = SavedNetwork(handle: reply.handle, mode: mode, hidden: hidden,
                                           priority: draft.priority, ssid: ssid)
                startJoin(network, context: reply.context)
            } catch BrokerError.client(let status) where status == Int32(BS_CONTROL_CLIENT_OUTCOME_UNKNOWN.rawValue) {
                notice("Saving “\(name)”: \(Messages.client(status)) Check Saved Networks before trying again.", error: true)
                readAll(scanResults: false)
            } catch { fail(error, what: "Saving “\(name)”") }
        }
    }

    /// Worker only: CONNECT, then follow STATUS until the port is authorized,
    /// a terminal error is reported, or the poll budget runs out.
    private func startJoin(_ network: SavedNetwork, context: BrokerContext) {
        let name = network.ssid.display
        activity("Joining “\(name)”…")
        let reply: MutationReply
        do { reply = try broker.connect(context, handle: network.handle) }
        catch { activity(nil); fail(error, what: "Joining “\(name)”"); return }
        guard reply.ok else {
            _ = report(reply, what: "Joining “\(name)”")
            readAll(scanResults: false)
            return
        }
        var pending: UInt32 = BS_CONTROL_ERROR_NONE.rawValue
        for _ in 0..<max(joinPolls, 1) {
            scheduler.sleep(milliseconds: pollIntervalMs)
            let status: StatusSnapshot
            do { status = try broker.status(epoch: reply.context.epoch) }
            catch { activity(nil); fail(error, what: "Joining “\(name)”"); return }
            post { $0.status = status }
            if status.connected && status.currentHandle == network.handle {
                notice("Connected to “\(name)”.", error: false)
                readAll(scanResults: true)
                return
            }
            let code = status.lastError
            switch code {
            case BS_CONTROL_ERROR_NONE.rawValue:
                break
            case BS_CONTROL_ERROR_NETWORK_NOT_FOUND.rawValue, BS_CONTROL_ERROR_ASSOC_REJECTED.rawValue:
                // The supplicant keeps trying; report only if it never succeeds.
                if pending != code {
                    pending = code
                    activity("Joining “\(name)”: \(Messages.linkError(code) ?? "") Still trying…")
                }
            default:
                // An untrusted server is never answered with a new password.
                let rejected = code == BS_CONTROL_ERROR_CREDENTIAL_REJECTED.rawValue ||
                               code == BS_CONTROL_ERROR_AUTH_REJECTED.rawValue
                notice("Could not join “\(name)”: \(Messages.linkError(code, enterprise: network.mode.isEnterprise) ?? "")", error: true,
                       password: rejected && network.mode.needsSecret ? network.handle : nil)
                readAll(scanResults: false)
                return
            }
            if status.service == .failed || status.service == .stopping {
                notice("Could not join “\(name)”: \(Messages.service(status.service)).", error: true)
                readAll(scanResults: false)
                return
            }
        }
        let seconds = max(joinPolls, 1) * pollIntervalMs / 1000
        if let text = Messages.linkError(pending) {
            notice("Could not join “\(name)”: \(text)", error: true)
        } else {
            notice("Not connected to “\(name)” after \(seconds) seconds; the supplicant keeps trying.", error: true)
        }
        readAll(scanResults: true)
    }

    func disconnect() {
        scheduler.work { [self] in
            do {
                let status = try broker.status(epoch: 0)
                _ = report(try broker.disconnect(epoch: status.context.epoch), what: "Disconnect")
            } catch { fail(error, what: "Disconnect"); return }
            readAll(scanResults: false)
        }
    }

    func setRadio(on: Bool) {
        let what = on ? "Turn WiFi on" : "Turn WiFi off"
        scheduler.work { [self] in
            do {
                let status = try broker.status(epoch: 0)
                guard status.supports(BS_CONTROL_RADIO) else {
                    notice("\(what): \(Messages.radio(.unsupported)).", error: true)
                    readAll(scanResults: false)
                    return
                }
                _ = report(try broker.radio(epoch: status.context.epoch, on: on), what: what)
            } catch { fail(error, what: what); return }
            readAll(scanResults: false)
        }
    }

    /// Runs a profile mutation against a fresh LIST, so handle and store
    /// generation are current.
    private func profileOperation(_ handle: UInt64, what: @escaping (SavedNetwork) -> String,
                                  onSuccess: ((MutationReply, SavedNetwork) -> Void)? = nil,
                                  _ body: @escaping (BrokerContext, SavedNetwork) throws -> MutationReply?) {
        let label = what
        scheduler.work { [self] in
            var title = "Change"
            do {
                let (context, saved) = try broker.list(epoch: 0)
                guard let network = saved.first(where: { $0.handle == handle }) else {
                    notice(Messages.result(BS_CONTROL_NOT_FOUND.rawValue), error: true)
                    readAll(scanResults: false)
                    return
                }
                title = label(network)
                if let reply = try body(context, network), report(reply, what: title), let onSuccess {
                    onSuccess(reply, network)
                    return
                }
            } catch { fail(error, what: title); return }
            readAll(scanResults: false)
        }
    }

    func forget(handle: UInt64) {
        profileOperation(handle, what: { "Forget “\($0.ssid.display)”" }) { [broker] context, _ in
            try broker.forget(context, handle: handle)
        }
    }

    func setPriority(handle: UInt64, priority: Int) {
        guard (-999...999).contains(priority) else {
            localNotice("Priority must be between -999 and 999.", isError: true)
            return
        }
        profileOperation(handle, what: { "Priority of “\($0.ssid.display)”" }) { [broker] context, _ in
            try broker.setPriority(context, handle: handle, priority: Int32(priority))
        }
    }

    /// Takes the secret: the caller's copy is cleared before return. With
    /// `thenConnect`, a committed replacement is followed by a join.
    func replaceSecret(handle: UInt64, secret: inout [UInt8], thenConnect: Bool = false) {
        guard let listed = state.saved.first(where: { $0.handle == handle }) else {
            clearSecret(&secret)
            localNotice(Messages.result(BS_CONTROL_NOT_FOUND.rawValue), isError: true)
            return
        }
        if !listed.mode.needsSecret {
            clearSecret(&secret)
            localNotice("Open networks have no password.", isError: true)
            return
        }
        if let problem = Messages.credentialProblem(mode: listed.mode, secret: secret) {
            clearSecret(&secret)
            localNotice(problem, isError: true)
            return
        }
        let box = SecretBox(secret)
        clearSecret(&secret)
        let join: ((MutationReply, SavedNetwork) -> Void)? = thenConnect ? { [unowned self] reply, network in
            self.startJoin(network, context: reply.context)
        } : nil
        profileOperation(handle, what: { "Password for “\($0.ssid.display)”" }, onSuccess: join) { [broker] context, network in
            defer { box.clear() }
            // The mode the broker lists now, not the one shown earlier.
            if let problem = Messages.credentialProblem(mode: network.mode, secret: box.bytes) {
                throw LocalProblem(message: problem)
            }
            return try broker.replaceSecret(context, handle: handle, mode: network.mode, secret: box.bytes)
        }
    }
}

/// A secret shared with a worker closure; cleared after use.
private final class SecretBox {
    var bytes: [UInt8]
    init(_ bytes: [UInt8]) { self.bytes = bytes }
    func clear() { clearSecret(&bytes) }
    deinit { clear() }
}

struct LocalProblem: Error { var message: String }
