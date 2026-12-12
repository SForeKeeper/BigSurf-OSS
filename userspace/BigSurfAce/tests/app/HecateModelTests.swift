// SPDX-License-Identifier: BSD-3-Clause
// Host tests for BigSurf Ace's Hecate iPad-display state model, JSON status parser,
// Quick Panel module transitions, and AppModel.hecateApply error/PIN handling.
import Darwin
import Foundation

/// Serves one JSON line per connection over a temporary AF_UNIX socket to simulate
/// Hecate's POSIX host_control server during LiveHecateControls host tests.
private func withUnixStatusServer(replyJSON: String, expectedConnections: Int = 1, body: (String) -> Void) {
    let path = "/tmp/hecate-ace-\(getpid())-\(UUID().uuidString.prefix(8)).sock"
    Darwin.unlink(path)
    let fd = Darwin.socket(AF_UNIX, SOCK_STREAM, 0)
    check(fd >= 0, "test AF_UNIX socket creation succeeds")
    guard fd >= 0 else { return }

    var addr = sockaddr_un()
    addr.sun_family = sa_family_t(AF_UNIX)
    let bytes = Array(path.utf8CString)
    withUnsafeMutableBytes(of: &addr.sun_path) { raw in
        bytes.withUnsafeBytes { src in raw.copyMemory(from: src) }
    }
    let bindRC = withUnsafePointer(to: &addr) { ptr in
        ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sa in
            Darwin.bind(fd, sa, socklen_t(MemoryLayout<sockaddr_un>.size))
        }
    }
    check(bindRC == 0 && Darwin.listen(fd, 4) == 0, "test AF_UNIX socket bind/listen succeeds")
    guard bindRC == 0 else {
        Darwin.close(fd)
        Darwin.unlink(path)
        return
    }

    let done = DispatchSemaphore(value: 0)
    DispatchQueue.global(qos: .userInitiated).async {
        defer { done.signal() }
        for _ in 0..<expectedConnections {
            var pfd = pollfd(fd: fd, events: Int16(POLLIN), revents: 0)
            guard Darwin.poll(&pfd, 1, 3_000) > 0 else { break }
            let client = Darwin.accept(fd, nil, nil)
            guard client >= 0 else { break }
            var buf = [UInt8](repeating: 0, count: 1024)
            _ = Darwin.recv(client, &buf, buf.count, 0)
            let wire = Array((replyJSON + "\n").utf8)
            _ = wire.withUnsafeBytes { raw in
                Darwin.send(client, raw.baseAddress, wire.count, 0)
            }
            Darwin.close(client)
        }
    }

    body(path)
    _ = done.wait(timeout: .now() + 4.0)
    Darwin.close(fd)
    Darwin.unlink(path)
}

final class FakeHecateControls: HecateControlling {
    var onChange: (() -> Void)?
    var state: HecateState
    var applied: [HecateChange] = []
    var nextError: String?

    init(_ state: HecateState) { self.state = state }

    func read(_ deliver: @escaping (HecateState) -> Void) { deliver(state) }

    func apply(_ change: HecateChange, done: @escaping (Result<Void, HecateError>) -> Void) {
        applied.append(change)
        if let err = nextError {
            nextError = nil
            done(.failure(HecateError(err)))
            return
        }
        switch change {
        case .setRunning(let on): state.running = on
        case .disconnect: state.activeSessions = 0; state.activeSession = nil
        case .setEncoder(let enc): state.encoder = enc
        case .setUSBEnabled(let on): state.usbEnabled = on
        case .pair: state.pairingPending = false
        case .setDesktopSize(let uuid, let size):
            if let i = state.clients.firstIndex(where: { $0.id == uuid }) { state.clients[i].desktopSize = size }
        default: break
        }
        done(.success(()))
    }
}

func runHecateModelTests() {
    // 1. Parse full host_control status JSON including permissions, pairing.pending, USB, clients.
    let json = """
    {
      "status": true,
      "running": true,
      "health": "ready",
      "encoder": "vaapi",
      "usb_transport": "enabled",
      "restart_required": false,
      "display_available": true,
      "active_sessions": 0,
      "pairing": { "pending": true },
      "permissions": { "screen_recording": false, "accessibility": true },
      "usb": { "state": "ready", "message": "USB connected. Choose Mirror or Extend on the iPad." },
      "clients": [
        {
          "uuid": "ipad-1",
          "name": "iPad Pro",
          "connected": false,
          "display_ready": true,
          "display_instance": "inst-42",
          "display_available": true
        }
      ]
    }
    """
    let parsed = HecateState.fromStatusJSON(Data(json.utf8), installed: true)
    check(parsed != nil, "parses valid host_control status JSON")
    if let parsed {
        check(parsed.running && parsed.usbConnected && parsed.pairingPending, "USB ready and pairing pending parsed")
        check(parsed.screenRecording == false && parsed.accessibility == true, "macOS permissions parsed")
        check(parsed.readyClient?.id == "ipad-1" && parsed.readyClient?.displayInstance == "inst-42", "ready client parsed")
    }

    // 2. Quick Panel module transitions: stopped -> ready client -> streaming -> disconnect.
    let fake = FakeHecateControls(HecateState(installed: true, running: false, encoder: "vaapi"))
    let model = AppModel(makeDaemon: { FakeDaemon() }, deliver: { $0() }, after: { _, _ in }, hecate: fake)
    model.refreshHecate()

    let stoppedModule = model.quickModules.first { $0.id == "ipad" }
    check(stoppedModule != nil, "iPad Display quick module appears when Hecate is installed")
    check(stoppedModule?.controls.first?.value == "Off", "stopped host shows Off")
    model.quickSetOn(HecateQuickControl.primary.rawValue, true)
    check(fake.applied.last == .setRunning(true), "tapping Off tile starts Hecate")

    // Ready client over USB -> tapping primary tile sends connect_display.
    fake.state = parsed!
    model.refreshHecate()
    let readyModule = model.quickModules.first { $0.id == "ipad" }
    check(readyModule?.controls.first?.title == "Extend to iPad Pro", "ready client title")
    check(readyModule?.controls.first?.value == "USB Ready", "USB Ready badge")
    check(readyModule?.notes.contains(where: { $0.text.contains("Screen Recording") && $0.problem }) == true,
          "missing Screen Recording permission surfaces as problem note")
    model.quickSetOn(HecateQuickControl.primary.rawValue, true)
    check(fake.applied.last == .connectDisplay(uuid: "ipad-1", instance: "inst-42"), "tapping ready tile requests Extend")

    // Active stream -> tapping primary tile sends disconnect.
    fake.state.activeSessions = 1
    fake.state.activeSession = HecateActiveSession(sessionID: "s1", encoder: "vaapi", codec: "hevc",
                                                   width: 2732, height: 2048, fps: 120)
    model.refreshHecate()
    check(model.quickModules.first(where: { $0.id == "ipad" })?.controls.first?.value == "2732×2048",
          "streaming tile shows active resolution")
    model.quickSetOn(HecateQuickControl.primary.rawValue, false)
    check(fake.applied.last == .disconnect(uuid: nil), "tapping streaming tile disconnects stream")

    // Desktop sizes: parsed per client, offered as a confirmed level for the iPad that streams, written by index.
    let sizesJSON = """
    {"status": true, "running": true, "clients": [
      {"uuid": "old", "name": "Old iPad", "desktop_sizes": ["1024x768", "1366x1024"], "desktop_size": "1024x768"},
      {"uuid": "ipad-1", "name": "iPad Pro", "connected": true, "desktop_size_live": true,
       "desktop_sizes": ["1024x768", "1200x900", "1366x1024", "1600x1200", "2048x1536"], "desktop_size": "1366x1024"},
      {"uuid": "new", "name": "New iPad"}]}
    """
    let sized = HecateState.fromStatusJSON(Data(sizesJSON.utf8), installed: true)
    check(sized?.desktopSizeClient?.id == "ipad-1", "the streaming iPad's desktop size is the one offered")
    check(sized?.clients.last?.desktopSizes.isEmpty == true, "a client that never streamed lists no sizes")
    let savedState = fake.state
    fake.state = sized!
    model.refreshHecate()
    let sizeControl = model.quickModules.first { $0.id == "ipad" }?.controls.first { $0.id == HecateQuickControl.desktopSize.rawValue }
    if case .level(let scale, let now)? = sizeControl?.form {
        check(scale.hi == 4 && now == 2 && sizeControl?.value == "1366 × 1024" && sizeControl?.confirmed == true,
              "desktop size control shows five sizes at 1366 × 1024 and waits for a confirming tap")
    } else {
        check(false, "desktop size control is a level")
    }
    model.quickStep(HecateQuickControl.desktopSize.rawValue, by: 1)
    check(fake.applied.last != .setDesktopSize(uuid: "ipad-1", size: "1600x1200"), "a step alone does not switch the size")
    model.quickSetLevel(HecateQuickControl.desktopSize.rawValue, 3)
    check(fake.applied.last == .setDesktopSize(uuid: "ipad-1", size: "1600x1200"), "confirming 1600 × 1200 sends it for the iPad")
    fake.state = savedState
    model.refreshHecate()

    // Encoder segment switching and PIN pairing.
    model.quickSelect(HecateQuickControl.encoder.rawValue, "software")
    check(fake.applied.last == .setEncoder("software") && model.hecate.encoder == "software",
          "encoder segment switches to software")

    model.hecateApply(.pair(pin: "4821", name: "iPad"))
    check(fake.applied.last == .pair(pin: "4821", name: "iPad") && !model.hecate.pairingPending,
          "PIN submission clears pairing pending")

    // Refusal surfaces error on model.hecateError.
    fake.nextError = "Invalid PIN"
    model.hecateApply(.pair(pin: "0000", name: "iPad"))
    check(model.hecateError == "Invalid PIN", "backend refusal surfaces on hecateError")

    // 3. LiveHecateControls installation detection & launchd running-state fallback.
    let fm = FileManager.default
    let sandbox = fm.temporaryDirectory.appendingPathComponent("hecate-live-test-\(UUID().uuidString)", isDirectory: true)
    try? fm.createDirectory(at: sandbox, withIntermediateDirectories: true)
    defer { try? fm.removeItem(at: sandbox) }

    let missingSocket = "/tmp/hecate-missing-\(UUID().uuidString.prefix(8)).sock"
    var launchctlCalls: [[String]] = []
    let uninstalled = LiveHecateControls(
        environment: ["HECATE_INSTALL_ROOT": sandbox.appendingPathComponent("opt").path,
                      "HECATE_CONTROL_SOCKET": missingSocket],
        homeDirectory: sandbox,
        uid: 501,
        launchctlRunner: { args in
            launchctlCalls.append(args)
            return (0, "state = running")
        }
    )
    let uninstalledState = uninstalled.readSync()
    check(!uninstalledState.installed && launchctlCalls.isEmpty,
          "uninstalled host reports installed=false without probing launchctl")

    // Installing LaunchAgent plist + disk config simulates installed Hecate before socket bind.
    let launchAgentsDir = sandbox.appendingPathComponent("Library/LaunchAgents", isDirectory: true)
    let configDir = sandbox.appendingPathComponent(".config/sunshine", isDirectory: true)
    try? fm.createDirectory(at: launchAgentsDir, withIntermediateDirectories: true)
    try? fm.createDirectory(at: configDir, withIntermediateDirectories: true)
    let plistURL = launchAgentsDir.appendingPathComponent("org.bigsurf.hecate.plist")
    fm.createFile(atPath: plistURL.path, contents: Data("<plist/>".utf8))
    let confText = """
    # manual setting
    encoder = software
    usb_transport = disabled
    """
    try? confText.write(to: configDir.appendingPathComponent("bigsurf-hecate.conf"), atomically: true, encoding: .utf8)

    var launchctlReply: (status: Int32, output: String) = (0, "\tstate = running\n\tjob state = running")
    let fallbackControls = LiveHecateControls(
        environment: ["HECATE_INSTALL_ROOT": sandbox.appendingPathComponent("opt").path,
                      "HECATE_CONTROL_SOCKET": missingSocket],
        homeDirectory: sandbox,
        uid: 501,
        launchctlRunner: { args in
            launchctlCalls.append(args)
            return launchctlReply
        }
    )

    let startingState = fallbackControls.readSync()
    check(launchctlCalls.last == ["print", "gui/501/org.bigsurf.hecate"],
          "fallback probes launchctl print gui/<uid>/org.bigsurf.hecate")
    check(startingState.installed && startingState.running && startingState.health == "starting",
          "launchd state=running reports installed+running starting state when socket is unreachable")
    check(startingState.encoder == "software" && !startingState.usbEnabled,
          "fallback preserves disk encoder and usb_transport settings")
    check(!startingState.healthIssues.isEmpty && !startingState.usbMessage.isEmpty,
          "fallback surfaces starting/unreachable diagnostic note")

    // Turning off a fallback-running host boots out the LaunchAgent cleanly.
    let stopDone = DispatchSemaphore(value: 0)
    var stopResult: Result<Void, HecateError>?
    fallbackControls.apply(.setRunning(false)) { res in
        stopResult = res
        stopDone.signal()
    }
    check(stopDone.wait(timeout: .now() + 2.0) == .success, "setRunning(false) completes")
    if case .success = stopResult { } else { check(false, "setRunning(false) returns success") }
    check(launchctlCalls.last == ["bootout", "gui/501/org.bigsurf.hecate"],
          "setRunning(false) issues launchctl bootout for fallback-running host")

    // Non-running or failing launchctl responses report running=false.
    launchctlReply = (0, "\tstate = not running")
    let stoppedState = fallbackControls.readSync()
    check(stoppedState.installed && !stoppedState.running && stoppedState.health == "stopped"
          && stoppedState.encoder == "software" && !stoppedState.usbEnabled,
          "launchd state=not running reports stopped host")

    launchctlReply = (113, "\tstate = running")
    check(!fallbackControls.readSync().running,
          "nonzero launchctl print status reports stopped even if text matches")

    // Non-status JSON over a live socket also falls back to launchd running state.
    withUnixStatusServer(replyJSON: #"{"status":false,"error":"initializing"}"#) { sockPath in
        let nonStatusControls = LiveHecateControls(
            environment: ["HECATE_INSTALL_ROOT": sandbox.appendingPathComponent("opt").path,
                          "HECATE_CONTROL_SOCKET": sockPath],
            homeDirectory: sandbox,
            uid: 501,
            isServiceRunning: { true }
        )
        let state = nonStatusControls.readSync()
        check(state.installed && state.running && state.health == "starting",
              "non-status socket JSON falls back to injected launchd liveness check")
    }

    // Valid status JSON over the Unix socket supersedes launchctl without invoking it.
    withUnixStatusServer(replyJSON: #"{"status":true,"running":true,"health":"ready","encoder":"vaapi","usb_transport":"enabled"}"#) { sockPath in
        var socketProbeCalls = 0
        let liveSocketControls = LiveHecateControls(
            environment: ["HECATE_INSTALL_ROOT": sandbox.appendingPathComponent("opt").path,
                          "HECATE_CONTROL_SOCKET": sockPath],
            homeDirectory: sandbox,
            uid: 501,
            launchctlRunner: { _ in
                socketProbeCalls += 1
                return (1, "")
            }
        )
        let liveState = liveSocketControls.readSync()
        check(liveState.installed && liveState.running && liveState.health == "ready"
              && liveState.encoder == "vaapi" && liveState.usbEnabled && socketProbeCalls == 0,
              "valid host_control JSON skips launchd fallback")
    }

    // 4. AppModel.refreshHecate on-demand refresh & dark-standby gating (used by HecateSections.task).
    let gateLock = NSLock()
    var standbyProbeCount = 0
    var standbyRunning = true
    let standbyControls = LiveHecateControls(
        environment: ["HECATE_INSTALL_ROOT": sandbox.appendingPathComponent("opt").path,
                      "HECATE_CONTROL_SOCKET": missingSocket],
        homeDirectory: sandbox,
        uid: 501,
        isServiceRunning: {
            gateLock.lock()
            defer { gateLock.unlock() }
            standbyProbeCount += 1
            return standbyRunning
        }
    )
    let delivered = DispatchSemaphore(value: 0)
    let paneModel = AppModel(
        makeDaemon: { FakeDaemon() },
        deliver: { work in
            work()
            delivered.signal()
        },
        after: { _, _ in },
        hecate: standbyControls
    )
    gateLock.lock()
    let initialProbes = standbyProbeCount
    gateLock.unlock()
    check(!paneModel.hecate.installed && initialProbes == 0,
          "AppModel performs zero Hecate probes at launch before HecateSections or Quick Panel opens")

    // Simulates HecateSections's .task(id: model.screenAsleep) initial refresh when opened directly.
    paneModel.refreshHecate()
    check(delivered.wait(timeout: .now() + 2.0) == .success, "initial HecateSections refresh delivers")
    check(paneModel.hecate.installed && paneModel.hecate.running && paneModel.hecate.health == "starting",
          "opening iPad Display pane directly refreshes Hecate state from uninitialized default")

    // Entering dark standby prevents refreshHecate from touching backend controls.
    paneModel.setScreenAsleep(true)
    gateLock.lock()
    let probesBeforeSleep = standbyProbeCount
    gateLock.unlock()
    paneModel.refreshHecate()
    Thread.sleep(forTimeInterval: 0.05)
    gateLock.lock()
    let probesWhileAsleep = standbyProbeCount
    gateLock.unlock()
    check(probesWhileAsleep == probesBeforeSleep,
          "screenAsleep == true suppresses Hecate refresh probes")

    // Waking display resumes refreshHecate and picks up stopped launchd state.
    gateLock.lock()
    standbyRunning = false
    gateLock.unlock()
    paneModel.setScreenAsleep(false)
    paneModel.refreshHecate()
    check(delivered.wait(timeout: .now() + 2.0) == .success, "wake HecateSections refresh delivers")
    check(!paneModel.hecate.running && paneModel.hecate.health == "stopped",
          "waking from screenAsleep resumes live Hecate state refresh")
}
