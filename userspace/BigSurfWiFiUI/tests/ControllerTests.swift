// SPDX-License-Identifier: BSD-3-Clause
// View-model tests against FakeBroker: state transitions, error mapping and
// security-mode choice. No XPC, broker or AppKit.
import BigSurfControl
import Foundation

nonisolated(unsafe) var checks = 0
func expect(_ condition: @autoclosure () -> Bool, _ message: @autoclosure () -> String = "",
            file: StaticString = #fileID, line: UInt = #line) {
    checks += 1
    if !condition() {
        FileHandle.standardError.write("FAIL \(file):\(line): \(message())\n".data(using: .utf8)!)
        exit(1)
    }
}

let secretText = "correct-horse-battery"

private func bss(_ name: String, _ rssi: Int32, _ bits: SecurityBits, last: UInt8 = 1) -> BSSEntry {
    BSSEntry(bssid: [2, 0, 0, 0, 0, last], frequencyMHz: 5180, rssi: rssi, security: bits, ssid: SSID(name))
}

/// Every user-visible string in the state.
private func strings(_ s: WiFiState) -> [String] {
    var all = [s.readProblem, s.activity, s.notice?.message, s.linkName].compactMap { $0 }
    all += s.saved.map { $0.ssid.display } + s.networks.map { $0.ssid.display }
    return all
}

private func harness(_ configure: (FakeBroker) -> Void = { _ in }) -> (FakeBroker, InlineScheduler, WiFiController) {
    let broker = FakeBroker(), scheduler = InlineScheduler()
    configure(broker)
    let controller = WiFiController(broker: broker, scheduler: scheduler,
                                    addressLookup: { AddressInfo(interface: "en7", ipv4: ["192.0.2.7"], router: "192.0.2.1") })
    controller.joinPolls = 6
    controller.scanPolls = 3
    return (broker, scheduler, controller)
}

func testSecurityChoice() {
    expect(joinChoice(for: [.wpa2]) == .mode(.wpa2))
    expect(joinChoice(for: [.wpa2, .wpa1]) == .mode(.wpa2), "WPA/WPA2 mixed joins as WPA2")
    expect(joinChoice(for: [.sae]) == .mode(.sae))
    expect(joinChoice(for: [.sae, .wpa2]) == .mode(.transition))
    expect(joinChoice(for: [.sae, .wpa2, .unsupportedAKM]) == .mode(.transition), "FT suites alongside PSK+SAE")
    expect(joinChoice(for: [.open]) == .mode(.open))
    for bits: SecurityBits in [[.owe], [.wep], [.wpa1], [.unknown], [.unsupportedAKM], []] {
        if case .unsupported(let reason) = joinChoice(for: bits) { expect(!reason.isEmpty) }
        else { expect(false, "bits \(bits.rawValue) must be unsupported") }
    }
    expect(securityLabel([.enterprise]) == "Enterprise" && securityLabel([.sae, .wpa2]) == "WPA2/WPA3")
    expect(joinChoice(for: [.enterprise]) == .mode(.eapWPA2) && joinChoice(for: [.enterprise, .pmfRequired]) == .mode(.eapWPA3))
    // 802.1X settings: readable refusals before the broker's own rule.
    let ca = Array("-----BEGIN CERTIFICATE-----\nMIIB\n-----END CERTIFICATE-----\n".utf8)
    let peap = EnterpriseSettings(method: .peap, trust: .file, identity: Array("bob".utf8), ca: ca)
    let pw = Array("pw".utf8)
    expect(Messages.enterpriseProblem(peap, secret: pw) == nil)
    var e = peap; e.ca = []; expect(Messages.enterpriseProblem(e, secret: pw)?.contains("CA certificate") == true)
    e = peap; e.trust = .system; expect(Messages.enterpriseProblem(e, secret: pw)?.contains("server name") == true)
    e.serverName = Array("radius.example.org".utf8); e.ca = []; expect(Messages.enterpriseProblem(e, secret: pw) == nil)
    e = peap; e.method = .ttlsPAP; e.trust = .none; e.ca = []
    expect(Messages.enterpriseProblem(e, secret: pw)?.contains("clear text") == true)
    e = peap; e.trust = .none; e.ca = []; expect(Messages.enterpriseProblem(e, secret: pw) == nil, "explicit no validation")
    e = peap; e.method = .tls; expect(Messages.enterpriseProblem(e, secret: pw)?.contains(".p12") == true)
    e.client = [0x30, 0x82] + [UInt8](repeating: 1, count: 30); expect(Messages.enterpriseProblem(e, secret: pw) == nil)
    e = peap; e.identity = []; expect(Messages.enterpriseProblem(e, secret: pw)?.contains("identity") == true)
    expect(Messages.enterpriseProblem(peap, secret: [])?.contains("password") == true)
    // Raw bit values are the broker's.
    expect(SecurityBits.sae.rawValue == 4 && SecurityBits.owe.rawValue == 512)
    // Grouping: one row per SSID, strongest RSSI, union of security; empty SSIDs hidden.
    let grouped = groupNetworks([bss("a", -70, [.wpa2], last: 1), bss("a", -50, [.sae], last: 2),
                                 bss("b", -60, [.open], last: 3), bss("", -30, [.open], last: 4),
                                 BSSEntry(bssid: [2, 0, 0, 0, 0, 5], frequencyMHz: 2412, rssi: -20, security: [.open],
                                          ssid: SSID([0, 0, 0]))])
    expect(grouped.count == 2 && grouped[0].ssid == SSID("a") && grouped[0].rssi == -50 && grouped[0].bssCount == 2)
    expect(grouped[0].choice == .mode(.transition) && grouped[1].ssid == SSID("b"))
    expect(signalBars(-50) == 4 && signalBars(-60) == 3 && signalBars(-70) == 2 && signalBars(-90) == 1)
    // Binary-safe names come from the broker client's formatter.
    expect(SSID([0x61, 0x1b, 0x5b, 0x6d]).display == "a\\x1b[m")
    expect(SSID([0xff, 0x00]).display == "\\xff\\x00")
    expect(SSID("Café").display == "Café")
}

func testRefreshAndStatus() {
    let (broker, _, controller) = harness { b in
        b.saved = [SavedNetwork(handle: 0xabc, mode: .wpa2, hidden: false, priority: 5, ssid: SSID("lab"))]
        b.scanEntries = [bss("lab", -48, [.wpa2], last: 1), bss("cafe", -71, [.open], last: 9)]
        var s = makeStatus()
        s.phase = .completed; s.portAuthorized = true; s.currentHandle = 0xabc
        s.bssid = [2, 0, 0, 0, 0, 1]; s.ssid = SSID("lab"); s.frequencyMHz = 5180
        b.base = s
    }
    var changes = 0
    controller.onChange = { _ in changes += 1 }
    expect(controller.state.reachable == nil)
    controller.refresh()
    let s = controller.state
    expect(changes > 0)
    expect(s.reachable == true && s.readProblem == nil)
    expect(s.status?.connected == true && s.linkName == "lab" && s.currentNetwork?.handle == 0xabc)
    expect(s.signal == -48, "signal comes from the associated BSS in the snapshot")
    expect(s.address?.ipv4 == ["192.0.2.7"], "address only while connected")
    expect(s.networks.map { $0.ssid.display } == ["lab", "cafe"])
    expect(s.radioControl == .unsupported, "radio bit absent from supportedOperations")
    expect(broker.calls == ["status", "list", "scanResults"])

    // Port not authorized: not "connected", no address lookup.
    broker.base.portAuthorized = false
    controller.refresh(scanResults: false)
    expect(controller.state.status?.connected == false && controller.state.status?.joining == true)
    expect(controller.state.address == nil)

    // Radio available when advertised.
    broker.base.supportedOperations |= 1 << UInt64(BS_CONTROL_RADIO.rawValue)
    broker.base.radio = .on
    controller.refresh(scanResults: false)
    expect(controller.state.radioControl == .available(on: true))
    broker.base.radio = .unknown; broker.base.requestedRadio = .off
    controller.refresh(scanResults: false)
    expect(controller.state.radioControl == .available(on: false), "transitioning to off reports the requested state")

    // Broker unreachable: truthful message, status dropped.
    broker.throwing["status"] = .client(Int32(BS_CONTROL_CLIENT_TRANSPORT.rawValue))
    controller.refresh()
    expect(controller.state.reachable == false && controller.state.status == nil)
    expect(controller.state.readProblem?.contains("not responding") == true)
    // Denied read: reachable, but explained.
    broker.throwing["status"] = .refused(BS_CONTROL_DENIED.rawValue)
    controller.refresh()
    expect(controller.state.reachable == true && controller.state.readProblem?.contains("logged in") == true)
    // Malformed reply / untrusted peer have their own messages.
    broker.throwing["status"] = .client(Int32(BS_CONTROL_CLIENT_UNTRUSTED_PEER.rawValue))
    controller.refresh()
    expect(controller.state.readProblem?.contains("system WiFi service") == true)
    broker.throwing["list"] = .refused(BS_CONTROL_UNAVAILABLE.rawValue)
    controller.refresh()
    expect(controller.state.readProblem?.contains("store is unavailable") == true)
    controller.refresh()
    expect(controller.state.reachable == true && controller.state.readProblem == nil, "recovers on the next read")
}

func testJoinNewNetwork() {
    let (broker, scheduler, controller) = harness { b in
        b.scanEntries = [bss("home", -50, [.sae, .wpa2])]
    }
    controller.refresh()
    guard case .mode(let mode) = controller.state.networks[0].choice else { return expect(false) }
    expect(mode == .transition)
    var connectedStatus = makeStatus()
    connectedStatus.phase = .completed; connectedStatus.portAuthorized = true; connectedStatus.ssid = SSID("home")
    scheduler.onSleep = {
        // Two polls in the four-way handshake, then connected to the new handle.
        var joining = makeStatus(); joining.phase = .fourWay; joining.targetHandle = 0x1000
        connectedStatus.currentHandle = 0x1000
        if broker.statusQueue.isEmpty { broker.statusQueue = [joining, joining, connectedStatus] }
    }
    var secret = Array(secretText.utf8)
    controller.join(ssid: SSID("home"), mode: mode, hidden: false, secret: &secret)
    expect(secret.isEmpty, "the caller's secret buffer is cleared")
    expect(broker.savedDrafts == [ProfileDraft(handle: 0, mode: .transition, hidden: false, priority: 0, ssid: SSID("home"))])
    expect(broker.secrets[0x1000] == Array(secretText.utf8), "secret bytes reach the protocol exactly")
    expect(broker.connected == [0x1000], "connect uses SAVE's handle")
    expect(broker.calls.prefix(3) == ["status", "list", "scanResults"] && broker.calls[3...].starts(with: ["list", "save", "connect"]))
    let n = controller.state.notice
    expect(n?.isError == false && n?.message == "Connected to “home”.", n?.message ?? "nil")
    expect(controller.state.activity == nil)
    expect(!strings(controller.state).contains { $0.contains(secretText) })

    // Joining an SSID that is already saved replaces that profile (no CONFLICT).
    broker.statusQueue = [connectedStatus]
    var again = Array("another-password".utf8)
    controller.join(ssid: SSID("home"), mode: .sae, hidden: false, secret: &again)
    expect(broker.savedDrafts.last?.handle == 0x1000 && broker.savedDrafts.last?.mode == .sae)
    expect(broker.saved.count == 1 && broker.saved[0].mode == .sae)
}

func testJoinFailures() {
    // Wrong password: the broker's CREDENTIAL_REJECTED, offering re-entry.
    var (broker, scheduler, controller) = harness()
    var rejected = makeStatus(); rejected.lastError = BS_CONTROL_ERROR_CREDENTIAL_REJECTED.rawValue
    scheduler.onSleep = { broker.statusQueue = [rejected] }
    var secret = Array(secretText.utf8)
    controller.join(ssid: SSID("lab"), mode: .wpa2, hidden: false, secret: &secret)
    var n = controller.state.notice
    expect(n?.isError == true && n?.message.contains("Wrong password") == true, n?.message ?? "nil")
    expect(n?.passwordHandle == 0x1000 && broker.saved.count == 1, "profile kept; password re-entry offered")

    // Network not found: the supplicant keeps trying, reported at the end.
    (broker, scheduler, controller) = harness()
    var missing = makeStatus(); missing.lastError = BS_CONTROL_ERROR_NETWORK_NOT_FOUND.rawValue
    scheduler.onSleep = { broker.statusQueue = [missing] }
    secret = Array(secretText.utf8)
    controller.join(ssid: SSID("gone"), mode: .wpa2, hidden: true, secret: &secret)
    n = controller.state.notice
    expect(n?.isError == true && n?.message.contains("Network not found") == true && n?.passwordHandle == nil, n?.message ?? "")
    expect(scheduler.sleeps == controller.joinPolls, "polled the whole budget")
    expect(broker.savedDrafts.last?.hidden == true)

    // Never connects: honest timeout.
    (broker, scheduler, controller) = harness()
    secret = Array(secretText.utf8)
    controller.join(ssid: SSID("slow"), mode: .wpa2, hidden: false, secret: &secret)
    expect(controller.state.notice?.message.contains("Not connected to “slow” after 3 seconds") == true,
           controller.state.notice?.message ?? "")

    // Driver lease lost while joining: terminal, with the broker's guidance.
    (broker, scheduler, controller) = harness()
    var lost = makeStatus(); lost.service = .failed; lost.lastError = BS_CONTROL_ERROR_DRIVER_LEASE_LOST.rawValue
    scheduler.onSleep = { broker.statusQueue = [lost] }
    secret = Array(secretText.utf8)
    controller.join(ssid: SSID("lab"), mode: .wpa2, hidden: false, secret: &secret)
    expect(controller.state.notice?.message.contains("lost its WiFi driver connection") == true)

    // Local credential rules: nothing reaches the broker.
    (broker, scheduler, controller) = harness()
    secret = Array("short".utf8)
    controller.join(ssid: SSID("lab"), mode: .wpa2, hidden: false, secret: &secret)
    expect(secret.isEmpty && broker.calls.isEmpty)
    expect(controller.state.notice?.message.contains("8 to 63") == true)
    secret = Array("two\nlines".utf8)
    controller.join(ssid: SSID("lab"), mode: .sae, hidden: false, secret: &secret)
    expect(controller.state.notice?.message.contains("line breaks") == true && broker.calls.isEmpty)
    secret = []
    controller.join(ssid: SSID("lab"), mode: .sae, hidden: false, secret: &secret)
    expect(controller.state.notice?.message.contains("Enter the network's password") == true && broker.calls.isEmpty)
    secret = Array(repeating: UInt8(ascii: "z"), count: 64)
    controller.join(ssid: SSID("lab"), mode: .wpa2, hidden: false, secret: &secret)
    expect(controller.state.notice?.message.contains("64 hexadecimal") == true && broker.calls.isEmpty)
    secret = Array(repeating: UInt8(ascii: "a"), count: 1024)
    controller.join(ssid: SSID("lab"), mode: .sae, hidden: false, secret: &secret)
    expect(broker.calls.contains("save"), "SAE allows up to 1024 bytes")
    broker.calls = []
    secret = []
    controller.join(ssid: SSID(String(repeating: "x", count: 33)), mode: .open, hidden: false, secret: &secret)
    expect(controller.state.notice?.message.contains("1 to 32 bytes") == true && broker.calls.isEmpty)

    // Denied SAVE (not the console user): nothing joined, truthful reason.
    (broker, scheduler, controller) = harness()
    broker.replies["save"] = (BS_CONTROL_DENIED.rawValue, 0)
    secret = Array(secretText.utf8)
    controller.join(ssid: SSID("lab"), mode: .wpa2, hidden: false, secret: &secret)
    n = controller.state.notice
    expect(n?.isError == true && n?.message.contains("Only the user logged in") == true && n?.message.contains("Nothing was changed") == true)
    expect(!broker.calls.contains("connect"))

    // SAVE reply lost: outcome unknown, no join attempted, no claim either way.
    (broker, scheduler, controller) = harness()
    broker.throwing["save"] = .client(Int32(BS_CONTROL_CLIENT_OUTCOME_UNKNOWN.rawValue))
    secret = Array(secretText.utf8)
    controller.join(ssid: SSID("lab"), mode: .wpa2, hidden: false, secret: &secret)
    expect(controller.state.notice?.message.contains("may or may not have taken effect") == true)
    expect(!broker.calls.contains("connect"))

    // Saved, but committed-not-applied with unknown outcome: reported, not joined.
    (broker, scheduler, controller) = harness()
    broker.replies["save"] = (BS_CONTROL_OUTCOME_UNKNOWN.rawValue, BS_CONTROL_COMMITTED_NOT_APPLIED.rawValue)
    secret = Array(secretText.utf8)
    controller.join(ssid: SSID("lab"), mode: .wpa2, hidden: false, secret: &secret)
    expect(controller.state.notice?.message.contains("applying it to the supplicant had an unknown outcome") == true)
    expect(!broker.calls.contains("connect"))

    // Full store.
    (broker, scheduler, controller) = harness { b in
        b.saved = (0..<32).map { SavedNetwork(handle: UInt64($0 + 1), mode: .open, hidden: false, priority: 0, ssid: SSID("n\($0)")) }
    }
    secret = []
    controller.join(ssid: SSID("new"), mode: .open, hidden: false, secret: &secret)
    expect(controller.state.notice?.message.contains("At most 32") == true && !broker.calls.contains("save"))
}

func testSavedNetworkOperations() {
    let (broker, scheduler, controller) = harness { b in
        b.saved = [SavedNetwork(handle: 0xabc, mode: .wpa2, hidden: false, priority: 5, ssid: SSID("lab")),
                   SavedNetwork(handle: 0xdef, mode: .open, hidden: true, priority: -3, ssid: SSID([0, 0xff]))]
    }
    controller.refresh()
    // Connect to a saved network: no password, connect with the listed context.
    var ok = makeStatus(); ok.phase = .completed; ok.portAuthorized = true; ok.currentHandle = 0xabc
    scheduler.onSleep = { broker.statusQueue = [ok] }
    controller.connect(handle: 0xabc)
    expect(broker.connected == [0xabc] && controller.state.notice?.message == "Connected to “lab”.")
    // A stale handle is refused truthfully, never sent.
    broker.calls = []
    controller.connect(handle: 0x999)
    expect(controller.state.notice?.message.contains("no longer exists") == true && !broker.calls.contains("connect"))
    // Broker-side refusal of CONNECT (radio off / lease lost): UNAVAILABLE.
    broker.replies["connect"] = (BS_CONTROL_UNAVAILABLE.rawValue, 0)
    controller.connect(handle: 0xabc)
    expect(controller.state.notice?.message.contains("Not possible right now") == true)

    controller.setPriority(handle: 0xabc, priority: 42)
    expect(broker.saved[0].priority == 42 && controller.state.saved[0].priority == 42)
    expect(controller.state.notice?.message == "Priority of “lab”: done.")
    broker.calls = []
    controller.setPriority(handle: 0xabc, priority: 1000)
    expect(controller.state.notice?.message.contains("-999 and 999") == true && broker.calls.isEmpty)

    var secret = Array("new-secret-123".utf8)
    controller.replaceSecret(handle: 0xabc, secret: &secret)
    expect(secret.isEmpty && broker.secrets[0xabc] == Array("new-secret-123".utf8))
    expect(controller.state.notice?.message == "Password for “lab”: done.")
    secret = Array("whatever1".utf8)
    broker.calls = []
    controller.replaceSecret(handle: 0xdef, secret: &secret)
    expect(controller.state.notice?.message == "Open networks have no password." && broker.calls.isEmpty && secret.isEmpty)

    // Replace and reconnect (after a wrong-password failure).
    broker.connected = []
    secret = Array("third-secret-9".utf8)
    controller.replaceSecret(handle: 0xabc, secret: &secret, thenConnect: true)
    expect(broker.connected == [0xabc] && controller.state.notice?.message == "Connected to “lab”.")

    // Conflict: someone else changed the store between LIST and the write.
    broker.replies["forget"] = (BS_CONTROL_CONFLICT.rawValue, 0)
    controller.forget(handle: 0xdef)
    expect(controller.state.notice?.message.contains("changed in the meantime") == true && broker.saved.count == 2)
    controller.forget(handle: 0xdef)
    expect(broker.saved.count == 1 && controller.state.saved.count == 1)
    expect(controller.state.notice?.message == "Forget “\\x00\\xff”: done.", controller.state.notice?.message ?? "")
}

func testCommandsAndRadio() {
    let (broker, scheduler, controller) = harness { b in
        b.scanEntries = [BSSEntry(bssid: [2, 0, 0, 0, 0, 1], frequencyMHz: 2412, rssi: -40, security: [.open], ssid: SSID("x"))]
    }
    controller.refresh()
    // Disconnect is asynchronous: "requested", not "disconnected".
    controller.disconnect()
    expect(broker.calls.suffix(4) == ["status", "disconnect", "status", "list"])
    expect(controller.state.notice?.message == "Disconnect: requested.")
    // Radio without the capability is not even sent.
    broker.calls = []
    controller.setRadio(on: false)
    expect(!broker.calls.contains("radio-off") && controller.state.notice?.message.contains("not supported") == true)
    broker.base.supportedOperations |= 1 << UInt64(BS_CONTROL_RADIO.rawValue)
    broker.base.radio = .on
    controller.setRadio(on: false)
    expect(broker.calls.contains("radio-off") && controller.state.notice?.message == "Turn WiFi off: done.")
    broker.replies["radio"] = (BS_CONTROL_FAILED.rawValue, BS_CONTROL_COMMITTED_NOT_APPLIED.rawValue)
    controller.setRadio(on: true)
    expect(controller.state.notice?.message.contains("radio transition failed") == true && controller.state.notice?.isError == true)
    broker.replies["radio"] = (BS_CONTROL_UNSUPPORTED.rawValue, 0)
    controller.setRadio(on: true)
    expect(controller.state.notice?.message.contains("Not supported by this WiFi driver") == true)

    // Scan: polls while RUNNING, then publishes the grouped snapshot.
    broker.scanStates = [.running, .running, .ready]
    var sleeps = scheduler.sleeps
    controller.scan()
    expect(scheduler.sleeps - sleeps == 3 && controller.state.networks.count == 1 && controller.state.activity == nil)
    // Busy scan still shows the latest results; other refusals are reported.
    broker.replies["scan"] = (BS_CONTROL_BUSY.rawValue, 0)
    sleeps = scheduler.sleeps
    controller.scan()
    expect(scheduler.sleeps == sleeps && controller.state.networks.count == 1)
    broker.replies["scan"] = (BS_CONTROL_UNAVAILABLE.rawValue, 0)
    controller.scan()
    expect(controller.state.notice?.message.contains("Scan failed") == true)
    broker.throwing["scan"] = .client(Int32(BS_CONTROL_CLIENT_OUTCOME_UNKNOWN.rawValue))
    controller.scan()
    expect(controller.state.notice?.message.contains("may or may not") == true && controller.state.activity == nil)
    // Notices carry distinct serials even when the text repeats.
    let first = controller.state.notice?.serial ?? 0
    broker.throwing["scan"] = .client(Int32(BS_CONTROL_CLIENT_OUTCOME_UNKNOWN.rawValue))
    controller.scan()
    expect((controller.state.notice?.serial ?? 0) > first)
}

/// A scan is not busy: actions started during it reach the broker, and its
/// end leaves a running action's state alone.
func testScanDoesNotBlockActions() {
    let (broker, scheduler, controller) = harness { b in
        b.scanEntries = [bss("lab", -48, [.wpa2])]
        b.saved = [SavedNetwork(handle: 0xabc, mode: .wpa2, hidden: false, priority: 0, ssid: SSID("lab"))]
        b.base.supportedOperations |= 1 << UInt64(BS_CONTROL_RADIO.rawValue)
        b.base.radio = .on
    }
    controller.refresh()
    scheduler.deferLater = true
    broker.scanStates = [.running, .ready]
    controller.scan()
    expect(controller.state.scanning && !controller.state.busy && controller.state.networks.count == 1)
    expect(scheduler.pending.count == 1, "the first poll waits as its own work item")
    // Actions during the scan run before its next poll.
    broker.calls = []
    controller.disconnect()
    controller.setRadio(on: false)
    expect(broker.calls.contains("disconnect") && broker.calls.contains("radio-off") && !broker.calls.contains("scanResults"))
    expect(controller.state.scanning && !controller.state.busy)
    controller.scan()
    expect(scheduler.pending.count == 1, "no second scan while one runs")
    scheduler.runPending()
    expect(!controller.state.scanning && broker.scanStates == [.ready])

    // The scan ends while a join is running: the join stays busy.
    broker.scanStates = [.running, .ready]
    controller.scan()
    var connected = makeStatus()
    connected.phase = .completed; connected.portAuthorized = true; connected.currentHandle = 0xabc
    var joining = makeStatus(); joining.phase = .fourWay; joining.targetHandle = 0xabc
    var busyAfterScan: Bool? = nil
    scheduler.onSleep = {
        if scheduler.pending.isEmpty { return }
        scheduler.runPending()
        busyAfterScan = controller.state.busy && !controller.state.scanning
        broker.statusQueue = [joining, connected]
    }
    controller.connect(handle: 0xabc)
    expect(busyAfterScan == true && broker.connected == [0xabc])
    expect(!controller.state.busy && controller.state.notice?.isError == false)
}

/// The probe's classification of what a network answers.
func testCaptiveClassify() {
    func response(_ text: String) -> [UInt8] { Array(text.utf8) }
    let apple = "HTTP/1.0 200 OK\r\nContent-Type: text/html\r\n\r\n<HTML><HEAD><TITLE>Success</TITLE></HEAD><BODY>Success</BODY></HTML>"
    expect(CaptiveProbe.classify(response(apple)) == .online)
    expect(CaptiveProbe.classify(response("HTTP/1.1 302 Found\r\nLocation: http://10.73.0.1/portal?x=1\r\n\r\n")) ==
           .captive(portal: "http://10.73.0.1/portal?x=1"))
    // A portal that answers the probe itself with its login page.
    expect(CaptiveProbe.classify(response("HTTP/1.1 200 OK\r\n\r\n<html><title>Hotel login</title></html>")) ==
           .captive(portal: CaptiveProbe.probeURL))
    // Unusable redirect targets fall back to the probe URL.
    expect(CaptiveProbe.classify(response("HTTP/1.1 302 Found\r\nLocation: javascript:alert(1)\r\n\r\n")) ==
           .captive(portal: CaptiveProbe.probeURL))
    expect(CaptiveProbe.classify(response("HTTP/1.1 302 Found\r\nLocation: http://a b\r\n\r\n")) ==
           .captive(portal: CaptiveProbe.probeURL))
    if case .failed = CaptiveProbe.classify(response("garbage")) {} else { expect(false, "garbage is not a verdict") }
    if case .failed = CaptiveProbe.classify(response("SSH-2.0-x\r\n\r\n")) {} else { expect(false, "non-HTTP") }
    if case .failed = CaptiveProbe.classify([UInt8](repeating: 65, count: CaptiveProbe.maximumResponse + 1)) {}
    else { expect(false, "oversized") }
}

/// Probed once per connection; a captive result is probed again after
/// the retry interval (so signing in clears it), an online one is not.
func testCaptiveProbing() {
    var answers: [CaptiveResult] = [.captive(portal: "http://portal/"), .captive(portal: "http://portal/"), .online]
    var probes: [String] = []
    var clock: TimeInterval = 100
    let broker = FakeBroker(), scheduler = InlineScheduler()
    let controller = WiFiController(broker: broker, scheduler: scheduler,
                                    addressLookup: { AddressInfo(interface: "en7", ipv4: ["10.73.0.20"], router: "10.73.0.1") },
                                    captiveProbe: { probes.append($0); return answers.isEmpty ? .online : answers.removeFirst() },
                                    uptime: { clock })
    controller.refresh()
    expect(probes.isEmpty && controller.state.captive == nil, "no probe while disconnected")
    var connected = makeStatus(); connected.phase = .completed; connected.portAuthorized = true
    connected.currentHandle = 0x1000; connected.bssid = [2, 0, 0, 0, 0, 1]
    broker.base = connected
    controller.refresh()
    expect(probes == ["en7"] && controller.state.captive == .captive(portal: "http://portal/"), "probe on connect")
    controller.refresh()
    expect(probes.count == 1, "no repeat within the retry interval")
    clock += controller.captiveRetrySeconds
    controller.refresh()
    expect(probes.count == 2 && controller.state.captive == .captive(portal: "http://portal/"))
    controller.recheckCaptive()
    expect(probes.count == 3 && controller.state.captive == .online, "check again after signing in")
    clock += 1000
    controller.refresh()
    expect(probes.count == 3, "an online connection is not probed again")
    connected.bssid = [2, 0, 0, 0, 0, 2]; broker.base = connected
    controller.refresh()
    expect(probes.count == 4, "a new connection is probed")
    broker.base = makeStatus()
    controller.refresh()
    expect(controller.state.captive == nil, "cleared on disconnect")
}

func runControllerTests() {
    testCaptiveClassify()
    testCaptiveProbing()
    testSecurityChoice()
    testRefreshAndStatus()
    testJoinNewNetwork()
    testJoinFailures()
    testSavedNetworkOperations()
    testCommandsAndRadio()
    testScanDoesNotBlockActions()
}
