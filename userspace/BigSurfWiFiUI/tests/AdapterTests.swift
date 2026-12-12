// SPDX-License-Identifier: BSD-3-Clause
// The app's ControlBroker and WiFiController over real anonymous XPC into the
// broker's own ControlServer, BrokerExecutor and ProfileStore (BrokerFixture.c):
// every request is encoded and every reply decoded by the shipped client code
// against the broker's own protocol definitions.
import BigSurfBrokerFixture
import BigSurfControl
import Foundation

private func hex(_ bytes: [UInt8]) -> String { bytes.map { String(format: "%02x", $0) }.joined() }

private func credential(_ ssid: [UInt8]) -> [UInt8]? {
    var buffer = [UInt8](repeating: 0, count: 2048)
    let n = BSUIFixtureCredential(hex(ssid), &buffer, buffer.count)
    return n < 0 ? nil : Array(buffer.prefix(n))
}

private func configContains(_ text: String) -> Bool {
    let bytes = Array(text.utf8)
    return BSUIFixtureConfigContains(bytes, bytes.count) == 1
}

func runAdapterTests(root: String) {
    expect(BSUIFixtureStart(root, 40) == 0, "fixture start")
    let broker = ControlBroker { BSUIFixtureClient() }

    // Reads.
    var status = try! broker.status(epoch: 0)
    expect(status.context.epoch != 0 && status.context.generation == 1)
    expect(status.service == .ready && status.phase == .disconnected && !status.portAuthorized)
    expect(status.supplicantFresh && status.kernelFresh && status.hiddenSupported && status.supportedModes == 0xFF)
    expect(!status.supports(BS_CONTROL_RADIO) && status.radio == .unsupported, "no radio capability, reported as such")
    expect(status.supports(BS_CONTROL_SAVE) && status.supports(BS_CONTROL_SCAN_RESULTS))
    let epoch = status.context.epoch
    var (context, saved) = try! broker.list(epoch: 0)
    expect(saved.isEmpty && context == status.context)

    // Scan results: 40 BSSs over two 32-entry pages of one snapshot.
    let scan = try! broker.scanResults(epoch: epoch)
    expect(scan.entries.count == 40 && scan.snapshotId != 0 && !scan.truncated, "paged snapshot \(scan.entries.count)")
    expect(scan.entries[0].ssid.bytes == [0x61, 0x1b, 0x5b, 0x6d] && scan.entries[0].security == .open)
    expect(scan.entries[0].ssid.display == "a\\x1b[m", "binary-safe display")
    expect(scan.entries[1].ssid == SSID("lab") && scan.entries[1].security == [.wpa2, .sae] && scan.entries[1].rssi == -41)
    expect(scan.entries[2].security == .enterprise && scan.entries[3].security == .wpa2)
    expect(scan.entries[39].bssid == [2, 0, 0, 0, 0, 39] && scan.entries[39].frequencyMHz == 2412)
    let networks = groupNetworks(scan.entries)
    expect(networks.map { $0.ssid.display } == ["a\\x1b[m", "lab", "net"])
    expect(networks[1].choice == .mode(.transition))
    expect(networks[2].security == [.wpa2, .enterprise] && networks[2].choice == .mode(.wpa2))

    // SAVE: exact secret bytes reach the credential store, never the config.
    let secret = Array(secretText.utf8)
    var reply = try! broker.save(context, profile: ProfileDraft(handle: 0, mode: .wpa2, hidden: false, priority: 7,
                                                                 ssid: SSID("lab")), secret: secret)
    expect(reply.ok && reply.disposition == BS_CONTROL_COMMITTED_APPLIED.rawValue && reply.handle != 0)
    expect(reply.context.generation == 2 && reply.context.epoch == epoch)
    let lab = reply.handle
    expect(credential(Array("lab".utf8)) == secret && !configContains(secretText))
    // A stale generation is refused by the broker, nothing committed.
    reply = try! broker.save(context, profile: ProfileDraft(handle: 0, mode: .open, hidden: false, priority: 0,
                                                            ssid: SSID("other")), secret: [])
    expect(reply.result == BS_CONTROL_CONFLICT.rawValue && !reply.committed && reply.handle == 0)
    // Binary, hidden, open profile.
    (context, saved) = try! broker.list(epoch: epoch)
    reply = try! broker.save(context, profile: ProfileDraft(handle: 0, mode: .open, hidden: true, priority: -5,
                                                            ssid: SSID([0x00, 0xff, 0x1b])), secret: [])
    expect(reply.ok && reply.committed)
    let binary = reply.handle
    (context, saved) = try! broker.list(epoch: epoch)
    expect(saved.count == 2 && context.generation == 3)
    expect(saved.contains(SavedNetwork(handle: lab, mode: .wpa2, hidden: false, priority: 7, ssid: SSID("lab"))))
    expect(saved.contains(SavedNetwork(handle: binary, mode: .open, hidden: true, priority: -5, ssid: SSID([0, 0xff, 0x1b]))))

    // Priority, password replacement and its local credential check.
    reply = try! broker.setPriority(context, handle: lab, priority: -999)
    expect(reply.ok && reply.handle == lab && reply.context.generation == 4)
    context = reply.context
    reply = try! broker.replaceSecret(context, handle: lab, mode: .wpa2, secret: Array("second-secret-value".utf8))
    expect(reply.ok && credential(Array("lab".utf8)) == Array("second-secret-value".utf8))
    context = reply.context
    do {
        _ = try broker.replaceSecret(context, handle: lab, mode: .wpa2, secret: Array("short".utf8))
        expect(false, "a too-short WPA2 secret must be refused locally")
    } catch BrokerError.client(let s) { expect(s == Int32(BS_CONTROL_CLIENT_INVALID_ARGUMENT.rawValue)) }
    catch { expect(false) }

    // Commands.
    reply = try! broker.connect(context, handle: 0x1234_5678)
    expect(reply.result == BS_CONTROL_NOT_FOUND.rawValue)
    reply = try! broker.scan(epoch: epoch)
    expect(reply.ok && reply.disposition == BS_CONTROL_ACCEPTED.rawValue && BSUIFixtureMutations(UInt32(BS_WPA_SCAN_ONLY.rawValue)) == 1)
    reply = try! broker.radio(epoch: epoch, on: false)
    expect(reply.result == BS_CONTROL_UNSUPPORTED.rawValue && !reply.committed, "radio without the kernel capability")
    reply = try! broker.disconnect(epoch: epoch)
    expect(reply.ok && BSUIFixtureMutations(UInt32(BS_WPA_DISCONNECT.rawValue)) == 1)
    do { _ = try broker.status(epoch: epoch ^ 1); expect(false, "stale epoch read") }
    catch BrokerError.refused(let r) { expect(r == BS_CONTROL_STALE_EPOCH.rawValue) }
    catch { expect(false, "\(error)") }

    // The view model over the real broker.
    let scheduler = InlineScheduler()
    let controller = WiFiController(broker: broker, scheduler: scheduler)
    controller.joinPolls = 8
    controller.refresh()
    expect(controller.state.reachable == true && controller.state.saved.count == 2 && controller.state.networks.count == 3)
    BSUIFixtureSetJoin(BSUI_JOIN_SUCCEEDS)
    controller.connect(handle: lab)
    expect(controller.state.notice?.message == "Connected to “lab”.", controller.state.notice?.message ?? "nil")
    expect(BSUIFixtureMutations(UInt32(BS_WPA_SELECT_NETWORK.rawValue)) == 1)
    status = controller.state.status!
    expect(status.connected && status.currentHandle == lab && status.ssid == SSID("lab") && status.frequencyMHz == 5180)
    expect(controller.state.signal == -41 && controller.state.currentNetwork?.handle == lab)

    // Wrong password, from the supplicant's WRONG_KEY event through the
    // broker's lastError to the user.
    BSUIFixtureSetJoin(BSUI_JOIN_WRONG_KEY)
    var newSecret = Array("not-the-password".utf8)
    controller.join(ssid: SSID("net"), mode: .wpa2, hidden: false, secret: &newSecret)
    var notice = controller.state.notice
    expect(notice?.isError == true && notice?.message == "Could not join “net”: Wrong password.", notice?.message ?? "nil")
    let net = controller.state.saved.first { $0.ssid == SSID("net") }
    expect(net != nil && notice?.passwordHandle == net?.handle && credential(Array("net".utf8)) == Array("not-the-password".utf8))
    // Not found.
    BSUIFixtureSetJoin(BSUI_JOIN_NOT_FOUND)
    controller.connect(handle: lab)
    notice = controller.state.notice
    expect(notice?.message == "Could not join “lab”: Network not found.", notice?.message ?? "nil")
    // Forget removes the profile and its credential.
    controller.forget(handle: net!.handle)
    expect(controller.state.saved.count == 2 && credential(Array("net".utf8)) == nil, "forgotten credential")

    // Radio capability: advertised, and the request reaches the supplicant.
    BSUIFixtureSetRadioCapability(1)
    controller.refresh(scanResults: false)
    expect(controller.state.radioControl == .available(on: true))
    let before = BSUIFixtureMutations(UInt32(BS_WPA_RADIO_DISABLE.rawValue))
    controller.setRadio(on: false)
    expect(BSUIFixtureMutations(UInt32(BS_WPA_RADIO_DISABLE.rawValue)) == before + 1)
    expect(controller.state.notice != nil)
    BSUIFixtureSetRadioCapability(0)

    // Not the console user: a typed DENIED from the broker's admission
    // policy (epoch 0), for reads and changes alike; nothing is saved.
    BSUIFixtureSetConsole(getuid() + 1, 1)
    let saves = controller.state.saved.count
    controller.refresh()
    expect(controller.state.reachable == true && controller.state.readProblem == Messages.result(BS_CONTROL_DENIED.rawValue),
           controller.state.readProblem ?? "nil")
    var denied = Array("denied-secret-1".utf8)
    controller.join(ssid: SSID("intruder"), mode: .wpa2, hidden: false, secret: &denied)
    expect(controller.state.notice?.message == "Saving “intruder” failed: " + Messages.result(BS_CONTROL_DENIED.rawValue),
           controller.state.notice?.message ?? "nil")
    expect(denied.isEmpty)
    BSUIFixtureSetConsole(getuid(), 1)
    controller.refresh()
    expect(controller.state.readProblem == nil && controller.state.saved.count == saves && credential(Array("intruder".utf8)) == nil)

    // Boot before login: the broker starts at the login window, then the
    // user logs in and the console notification is lost. The first request
    // after login must succeed without a broker restart.
    BSUIFixtureSetConsole(0, 1)
    controller.refresh()
    expect(controller.state.readProblem == Messages.admission(BS_CONTROL_UNAVAILABLE.rawValue),
           controller.state.readProblem ?? "nil")
    BSUIFixtureSetConsole(getuid(), 0)
    controller.refresh()
    expect(controller.state.reachable == true && controller.state.readProblem == nil && controller.state.status != nil,
           controller.state.readProblem ?? "nil")
    // The same through the CLI's own client calls: a fresh connection works.
    BSUIFixtureSetConsole(0, 1)
    BSUIFixtureSetConsole(getuid(), 0)
    let fresh = ControlBroker { BSUIFixtureClient() }
    expect((try? fresh.status(epoch: 0))?.service == .ready, "fresh client after a missed login notification")

    // 802.1X over the real protocol: PEAP with a CA file and server name.
    // The password reaches the credential store only; the configuration
    // holds hex identities and ext: references.
    let pem = Array("-----BEGIN CERTIFICATE-----\nMIIBui\n-----END CERTIFICATE-----\n".utf8)
    let corp = EnterpriseSettings(method: .peap, trust: .file, identity: Array("alice@corp".utf8),
                                  serverName: Array("radius.corp".utf8), ca: pem)
    expect(Messages.enterpriseProblem(corp, secret: Array(secretText.utf8)) == nil)
    var (enterpriseContext, _) = try! broker.list(epoch: 0)
    var enterpriseReply = try! broker.save(enterpriseContext,
        profile: ProfileDraft(handle: 0, mode: .eapWPA3, hidden: false, priority: 1, ssid: SSID("corp"), enterprise: corp),
        secret: Array(secretText.utf8))
    expect(enterpriseReply.ok && enterpriseReply.committed, "enterprise save over XPC")
    expect(configContains(" eap=PEAP\n") && configContains(" ieee80211w=2\n") && configContains(" password=ext:c-") &&
           configContains(" domain_suffix_match=\"radius.corp\"\n") && !configContains(secretText) &&
           !configContains("alice") && credential(Array("corp".utf8)) == Array(secretText.utf8))
    (enterpriseContext, _) = try! broker.list(epoch: 0)
    expect(try! broker.list(epoch: 0).1.contains { $0.ssid == SSID("corp") && $0.mode == .eapWPA3 })
    // Trust FILE without the certificate is refused locally and by the broker.
    var missing = corp; missing.ca = []
    expect(Messages.enterpriseProblem(missing, secret: Array(secretText.utf8))?.contains("CA certificate") == true)
    enterpriseReply = (try? broker.save(enterpriseContext,
        profile: ProfileDraft(handle: 0, mode: .eapWPA2, hidden: false, priority: 1, ssid: SSID("corp2"), enterprise: missing),
        secret: Array(secretText.utf8))) ?? MutationReply(operation: 0, result: BS_CONTROL_INVALID.rawValue, disposition: 0,
                                                          handle: 0, context: enterpriseContext)
    expect(!enterpriseReply.committed, "missing CA never committed")

    // Broker gone: reads say so; nothing was changed.
    BSUIFixtureStop()
    controller.refresh()
    expect(controller.state.reachable == false && controller.state.readProblem?.contains("not responding") == true)
}
