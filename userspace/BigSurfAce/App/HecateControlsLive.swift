// SPDX-License-Identifier: BSD-3-Clause
// User-session backend behind BigSurf Ace's iPad Display controls: communicates with
// Hecate's POSIX host_control Unix socket (~/.config/sunshine/bigsurf-hecate.sock),
// starts/stops the gui/<uid>/org.bigsurf.hecate LaunchAgent via launchctl, and opens
// macOS Privacy panes when Screen Recording or Accessibility grants are missing.
import AppKit
import Darwin
import Foundation

final class LiveHecateControls: HecateControlling {
    typealias LaunchctlRunner = ([String]) -> (status: Int32, output: String)

    var onChange: (() -> Void)?

    private let queue = DispatchQueue(label: "org.bigsurf.ace.hecate", qos: .userInitiated)
    private let installRoot: String
    private let configURL: URL
    private let socketPath: String
    private let launchAgentURL: URL
    private let launchdDomain: String
    private let launchdTarget: String
    private let runLaunchctlImpl: LaunchctlRunner
    private let isServiceRunningImpl: () -> Bool

    /// Creates a user-session controller; optional overrides let host tests substitute
    /// a temporary home directory, UID, launchctl runner, or service-liveness probe.
    init(
        environment: [String: String] = ProcessInfo.processInfo.environment,
        homeDirectory: URL = FileManager.default.homeDirectoryForCurrentUser,
        uid: uid_t = getuid(),
        launchctlRunner: LaunchctlRunner? = nil,
        isServiceRunning: (() -> Bool)? = nil
    ) {
        installRoot = environment["HECATE_INSTALL_ROOT"] ?? "/opt/bigsurf-hecate"
        let configDir = homeDirectory.appendingPathComponent(".config/sunshine", isDirectory: true)
        configURL = configDir.appendingPathComponent("bigsurf-hecate.conf")
        socketPath = environment["HECATE_CONTROL_SOCKET"] ?? configDir.appendingPathComponent("bigsurf-hecate.sock").path
        launchAgentURL = homeDirectory.appendingPathComponent("Library/LaunchAgents/org.bigsurf.hecate.plist")
        let domain = "gui/\(uid)"
        let target = "\(domain)/org.bigsurf.hecate"
        launchdDomain = domain
        launchdTarget = target
        let runner = launchctlRunner ?? Self.defaultRunLaunchctl
        runLaunchctlImpl = runner
        isServiceRunningImpl = isServiceRunning ?? {
            let result = runner(["print", target])
            return result.status == 0 && result.output.contains("state = running")
        }
    }

    func read(_ deliver: @escaping (HecateState) -> Void) {
        queue.async { [self] in
            deliver(readSync())
        }
    }

    func apply(_ change: HecateChange, done: @escaping (Result<Void, HecateError>) -> Void) {
        queue.async { [self] in
            let result = applySync(change)
            done(result)
            onChange?()
        }
    }

    private func isInstalled() -> Bool {
        let fm = FileManager.default
        return fm.isExecutableFile(atPath: installRoot + "/bin/sunshine")
            || fm.fileExists(atPath: socketPath)
            || fm.fileExists(atPath: launchAgentURL.path)
    }

    private func readConfigDefaults() -> (encoder: String, usbEnabled: Bool) {
        guard let text = try? String(contentsOf: configURL, encoding: .utf8) else {
            return ("vaapi", true)
        }
        var encoder = "vaapi"
        var usbEnabled = true
        for rawLine in text.split(whereSeparator: \.isNewline) {
            let trimmed = rawLine.trimmingCharacters(in: .whitespaces)
            if trimmed.isEmpty || trimmed.hasPrefix("#") { continue }
            let parts = trimmed.split(separator: "=", maxSplits: 1)
            guard parts.count == 2 else { continue }
            let key = parts[0].trimmingCharacters(in: .whitespaces)
            let val = parts[1].trimmingCharacters(in: .whitespaces)
            if key == "encoder", !val.isEmpty { encoder = val }
            if key == "usb_transport" {
                let lower = val.lowercased()
                usbEnabled = (lower == "enabled" || lower == "true" || lower == "1")
            }
        }
        return (encoder, usbEnabled)
    }

    func readSync() -> HecateState {
        let installed = isInstalled()
        let disk = readConfigDefaults()
        guard installed else { return HecateState(installed: false) }
        switch sendSocket(["version": 1, "action": "status"]) {
        case .success(let data):
            if let parsed = HecateState.fromStatusJSON(data, installed: true,
                                                       fallbackEncoder: disk.encoder,
                                                       fallbackUSB: disk.usbEnabled) {
                return parsed
            }
            return fallbackUnreachableState(disk: disk)
        case .failure:
            return fallbackUnreachableState(disk: disk)
        }
    }

    /// Falls back to launchd job state when the control socket has not bound yet or rejects
    /// status, so Ace reports `running = true` and lets the user stop or restart the service.
    private func fallbackUnreachableState(disk: (encoder: String, usbEnabled: Bool)) -> HecateState {
        guard isServiceRunningImpl() else {
            return HecateState(installed: true, running: false, encoder: disk.encoder, usbEnabled: disk.usbEnabled)
        }
        let note = "Hecate service is running; control socket is unavailable."
        return HecateState(
            installed: true,
            running: true,
            health: "starting",
            healthIssues: [note],
            usbMessage: note,
            encoder: disk.encoder,
            usbEnabled: disk.usbEnabled
        )
    }

    private func applySync(_ change: HecateChange) -> Result<Void, HecateError> {
        switch change {
        case .setRunning(true):
            guard FileManager.default.fileExists(atPath: launchAgentURL.path) else {
                return .failure(HecateError("LaunchAgent org.bigsurf.hecate is not installed."))
            }
            _ = runLaunchctlImpl(["enable", launchdTarget])
            let boot = runLaunchctlImpl(["bootstrap", launchdDomain, launchAgentURL.path])
            if boot.status != 0 {
                let kick = runLaunchctlImpl(["kickstart", launchdTarget])
                if kick.status != 0 {
                    return .failure(HecateError(kick.output.isEmpty ? "Could not start Hecate." : kick.output))
                }
            }
            // Wait briefly for the Unix control socket to bind before Ace re-reads status.
            for _ in 0..<10 {
                if case .success = sendSocket(["version": 1, "action": "diagnostics"]) { break }
                Thread.sleep(forTimeInterval: 0.08)
            }
            return .success(())

        case .setRunning(false):
            _ = sendSocket(["version": 1, "action": "stop"])
            _ = runLaunchctlImpl(["bootout", launchdTarget])
            return .success(())

        case .restart:
            let kick = runLaunchctlImpl(["kickstart", "-k", launchdTarget])
            if kick.status == 0 { return .success(()) }
            return sendSimple(["version": 1, "action": "restart"])

        case .pair(let pin, let name):
            let digits = pin.trimmingCharacters(in: .whitespacesAndNewlines)
            guard digits.count == 4, digits.allSatisfy(\.isNumber) else {
                return .failure(HecateError("Enter the 4-digit PIN shown on the iPad."))
            }
            let cleanName = name.trimmingCharacters(in: .whitespacesAndNewlines)
            return sendSimple(["version": 1, "action": "pin", "pin": digits, "name": cleanName.isEmpty ? "iPad" : cleanName])

        case .connectDisplay(let uuid, let instance):
            return sendSimple(["version": 1, "action": "connect_display", "uuid": uuid, "instance": instance])

        case .disconnect(let uuid):
            var payload: [String: Any] = ["version": 1, "action": "disconnect"]
            if let uuid, !uuid.isEmpty { payload["uuid"] = uuid }
            return sendSimple(payload)

        case .unpair(let uuid):
            return sendSimple(["version": 1, "action": "unpair", "uuid": uuid])

        case .setEncoder(let mode):
            guard mode == "vaapi" || mode == "software" else {
                return .failure(HecateError("Unsupported encoder: \(mode)"))
            }
            var values: [String: String] = ["encoder": mode]
            if mode == "vaapi" { values["adapter_name"] = "/dev/dri/renderD128" }
            return saveSettings(values)

        case .setUSBEnabled(let enabled):
            return saveSettings(["usb_transport": enabled ? "enabled" : "disabled"])

        case .setDesktopSize(let uuid, let size):
            // The host switches a connected iPad's display before it replies, so this can take seconds.
            return sendSimple(["version": 1, "action": "set_desktop_size", "uuid": uuid, "size": size], timeout: 8)

        case .openPrivacy(let pane):
            let urlString = pane == .screenRecording
                ? "x-apple.systempreferences:com.apple.preference.security?Privacy_ScreenCapture"
                : "x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility"
            if let url = URL(string: urlString) {
                DispatchQueue.main.async { NSWorkspace.shared.open(url) }
            }
            return .success(())
        }
    }

    private func saveSettings(_ values: [String: String]) -> Result<Void, HecateError> {
        let current = readSync()
        if current.running {
            let saved = sendSimple(["version": 1, "action": "save", "values": values])
            guard case .success = saved else { return saved }
            if !current.isStreaming {
                _ = runLaunchctlImpl(["kickstart", "-k", launchdTarget])
            }
            return .success(())
        }
        return patchConfigFile(values)
    }

    /// Patches only named keys in bigsurf-hecate.conf when Hecate is stopped, preserving
    /// comments and unrelated settings so Ace never clobbers manual configuration.
    private func patchConfigFile(_ values: [String: String]) -> Result<Void, HecateError> {
        let fm = FileManager.default
        let dir = configURL.deletingLastPathComponent()
        do {
            try fm.createDirectory(at: dir, withIntermediateDirectories: true)
            let existing = (try? String(contentsOf: configURL, encoding: .utf8)) ?? ""
            var remaining = values
            var outLines: [String] = []
            for raw in existing.components(separatedBy: "\n") {
                let trimmed = raw.trimmingCharacters(in: .whitespaces)
                if !trimmed.isEmpty, !trimmed.hasPrefix("#"),
                   let eq = trimmed.firstIndex(of: "=") {
                    let key = trimmed[..<eq].trimmingCharacters(in: .whitespaces)
                    if let replacement = remaining.removeValue(forKey: key) {
                        outLines.append("\(key) = \(replacement)")
                        continue
                    }
                }
                outLines.append(raw)
            }
            while let last = outLines.last, last.isEmpty { outLines.removeLast() }
            for key in remaining.keys.sorted() {
                if let val = remaining[key] { outLines.append("\(key) = \(val)") }
            }
            let text = outLines.joined(separator: "\n") + "\n"
            try text.write(to: configURL, atomically: true, encoding: .utf8)
            return .success(())
        } catch {
            return .failure(HecateError("Could not write Hecate configuration: \(error.localizedDescription)"))
        }
    }

    private func sendSimple(_ payload: [String: Any], timeout: Int = 0) -> Result<Void, HecateError> {
        switch sendSocket(payload, timeout: timeout) {
        case .failure(let err):
            return .failure(err)
        case .success(let data):
            guard let json = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any] else {
                return .failure(HecateError("Hecate returned an unreadable response."))
            }
            if (json["status"] as? Bool) == true { return .success(()) }
            return .failure(HecateError((json["error"] as? String) ?? "Hecate rejected the request."))
        }
    }

    /// `timeout` in whole seconds replaces the 1.5 s read and write timeout for a request the host answers late.
    private func sendSocket(_ payload: [String: Any], timeout: Int = 0) -> Result<Data, HecateError> {
        guard let encoded = try? JSONSerialization.data(withJSONObject: payload) else {
            return .failure(HecateError("Could not encode Hecate request."))
        }
        var wire = encoded
        wire.append(0x0A)  // newline-delimited JSON v1 framing

        let fd = Darwin.socket(AF_UNIX, SOCK_STREAM, 0)
        guard fd >= 0 else { return .failure(HecateError("Could not open Unix socket.")) }
        defer { Darwin.close(fd) }

        var one: Int32 = 1
        _ = setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
        var limit = timeout > 0 ? timeval(tv_sec: timeout, tv_usec: 0) : timeval(tv_sec: 1, tv_usec: 500_000)
        _ = setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, socklen_t(MemoryLayout<timeval>.size))
        _ = setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &limit, socklen_t(MemoryLayout<timeval>.size))

        var addr = sockaddr_un()
        addr.sun_family = sa_family_t(AF_UNIX)
        let pathBytes = Array(socketPath.utf8CString)
        let capacity = MemoryLayout.size(ofValue: addr.sun_path)
        guard pathBytes.count <= capacity else { return .failure(HecateError("Control socket path exceeds sun_path limit.")) }
        withUnsafeMutableBytes(of: &addr.sun_path) { raw in
            pathBytes.withUnsafeBytes { src in raw.copyMemory(from: src) }
        }

        let connectRC = withUnsafePointer(to: &addr) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sa in
                Darwin.connect(fd, sa, socklen_t(MemoryLayout<sockaddr_un>.size))
            }
        }
        guard connectRC == 0 else { return .failure(HecateError("Hecate host is not running.")) }

        let sent = wire.withUnsafeBytes { raw -> Bool in
            guard let base = raw.baseAddress else { return false }
            var offset = 0
            while offset < wire.count {
                let n = Darwin.send(fd, base.advanced(by: offset), wire.count - offset, 0)
                if n <= 0 { return false }
                offset += n
            }
            return true
        }
        guard sent else { return .failure(HecateError("Could not write to Hecate control socket.")) }

        var response = Data()
        var chunk = [UInt8](repeating: 0, count: 4096)
        while response.count < 65_536 {
            let n = Darwin.recv(fd, &chunk, chunk.count, 0)
            if n <= 0 { break }
            response.append(chunk, count: n)
            if response.contains(0x0A) { break }
        }
        guard !response.isEmpty else { return .failure(HecateError("Hecate closed the control connection without a reply.")) }
        return .success(response)
    }

    private static func defaultRunLaunchctl(_ arguments: [String]) -> (status: Int32, output: String) {
        let task = Process()
        task.executableURL = URL(fileURLWithPath: "/bin/launchctl")
        task.arguments = arguments
        let pipe = Pipe()
        task.standardOutput = pipe
        task.standardError = pipe
        do {
            try task.run()
            task.waitUntilExit()
            let data = pipe.fileHandleForReading.readDataToEndOfFile()
            let text = String(data: data, encoding: .utf8)?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
            return (task.terminationStatus, text)
        } catch {
            return (1, error.localizedDescription)
        }
    }
}
