// SPDX-License-Identifier: BSD-3-Clause
// Captive-portal detection for the BigSurf WiFi service.
//
// macOS probes captive networks only on Wi-Fi: CaptiveNetworkSupport (the
// configd plugin) and captiveagent take the network from the Wi-Fi manager
// (NetIFCopyCurrentWiFiNetwork for the interface). BigSurf WiFi is an
// IOEthernetController and the broker creates its service with an Ethernet
// interface (NetworkConfig.c), so the system never probes it and Captive
// Network Assistant never opens. The app therefore makes the same probe
// itself, as the console user, over that one interface: an HTTP GET of
// Apple's probe page, which a portal intercepts. It parses only a status
// line, a Location header and the body, never runs as root, and opens the
// portal in the user's browser only when the user chooses the menu item.
import Foundation
import Network
import os

enum CaptiveResult: Equatable {
    case online
    /// The page to open for sign-in (the portal's redirect, or the probe URL,
    /// which the portal intercepts).
    case captive(portal: String)
    case failed(String)
}

enum CaptiveProbe {
    static let host = "captive.apple.com"
    static let probeURL = "http://captive.apple.com/hotspot-detect.html"
    static let maximumResponse = 65536
    static let log = Logger(subsystem: "org.bigsurf.wifi.ui", category: "captive")

    static var request: [UInt8] {
        Array(("GET /hotspot-detect.html HTTP/1.0\r\nHost: \(host)\r\n"
               + "User-Agent: CaptiveNetworkSupport wispr\r\nAccept: */*\r\nConnection: close\r\n\r\n").utf8)
    }

    /// Classifies a complete HTTP response to the probe. Apple's page is
    /// HTTP 200 with the title "Success"; anything else that is a valid HTTP
    /// response is a network intercepting the request.
    static func classify(_ response: [UInt8]) -> CaptiveResult {
        guard response.count <= maximumResponse else { return .failed("response too large") }
        let separator: [UInt8] = [13, 10, 13, 10]
        guard let end = response.indices.first(where: { response[$0...].starts(with: separator) }),
              let head = String(bytes: response[..<end], encoding: .isoLatin1) else {
            return .failed("no HTTP response")
        }
        let body = String(decoding: response[(end + 4)...], as: UTF8.self)
        let lines = head.components(separatedBy: "\r\n")
        let status = lines[0].split(separator: " ", maxSplits: 2)
        guard status.count >= 2, status[0].hasPrefix("HTTP/1."), let code = Int(status[1]), (100...599).contains(code) else {
            return .failed("no HTTP status")
        }
        if code == 200 && body.range(of: "<TITLE>Success</TITLE>", options: .caseInsensitive) != nil { return .online }
        var portal = probeURL
        if (300...399).contains(code),
           let location = lines.dropFirst().first(where: { $0.lowercased().hasPrefix("location:") }) {
            let value = location.dropFirst("location:".count).trimmingCharacters(in: .whitespaces)
            let lower = value.lowercased()
            if (lower.hasPrefix("http://") || lower.hasPrefix("https://")) && value.utf8.count <= 2048 &&
               value.unicodeScalars.allSatisfy({ $0.value > 0x20 && $0.value < 0x7f }) {
                portal = value
            }
        }
        return .captive(portal: portal)
    }

    /// Production probe over the named interface only (never another route).
    /// Blocking; call it on the controller's worker. Bounded by `timeout`.
    static func run(interface name: String, timeout: TimeInterval = 6) -> CaptiveResult {
        let queue = DispatchQueue(label: "org.bigsurf.wifi.ui.captive")
        let state = ProbeState()
        let monitor = NWPathMonitor()
        monitor.pathUpdateHandler = { path in
            if let match = path.availableInterfaces.first(where: { $0.name == name }) { state.found(match) }
        }
        monitor.start(queue: queue)
        let interface = state.waitInterface(seconds: 1)
        monitor.cancel()
        guard let interface else { return .failed("interface \(name) not available") }
        let parameters = NWParameters.tcp
        parameters.requiredInterface = interface
        let connection = NWConnection(host: NWEndpoint.Host(host), port: 80, using: parameters)
        connection.stateUpdateHandler = { update in
            switch update {
            case .ready:
                connection.send(content: Data(request), completion: .contentProcessed { error in
                    if let error { state.finish(.failed("send: \(error)")) } else { receive(connection, state) }
                })
            case .failed(let error): state.finish(.failed("connect: \(error)"))
            case .waiting(let error): state.finish(.failed("no route: \(error)"))
            default: break
            }
        }
        connection.start(queue: queue)
        let result = state.wait(seconds: timeout) ?? .failed("timeout")
        connection.cancel()
        return result
    }

    private static func receive(_ connection: NWConnection, _ state: ProbeState) {
        connection.receive(minimumIncompleteLength: 1, maximumLength: 16384) { data, _, complete, error in
            if let data, !state.append(data) { state.finish(.failed("response too large")); return }
            if complete { state.finish(classify(state.bytes())); return }
            if let error { state.finish(.failed("receive: \(error)")); return }
            receive(connection, state)
        }
    }
}

/// Shared between Network.framework callbacks and the waiting worker.
private final class ProbeState: @unchecked Sendable {
    private let lock = NSCondition()
    private var interface: NWInterface?
    private var result: CaptiveResult?
    private var buffer: [UInt8] = []

    func found(_ i: NWInterface) { lock.lock(); if interface == nil { interface = i }; lock.broadcast(); lock.unlock() }
    func waitInterface(seconds: TimeInterval) -> NWInterface? {
        let deadline = Date().addingTimeInterval(seconds)
        lock.lock(); defer { lock.unlock() }
        while interface == nil && lock.wait(until: deadline) {}
        return interface
    }
    func append(_ data: Data) -> Bool {
        lock.lock(); defer { lock.unlock() }
        buffer += data
        return buffer.count <= CaptiveProbe.maximumResponse
    }
    func bytes() -> [UInt8] { lock.lock(); defer { lock.unlock() }; return buffer }
    func finish(_ r: CaptiveResult) { lock.lock(); if result == nil { result = r }; lock.broadcast(); lock.unlock() }
    func wait(seconds: TimeInterval) -> CaptiveResult? {
        let deadline = Date().addingTimeInterval(seconds)
        lock.lock(); defer { lock.unlock() }
        while result == nil && lock.wait(until: deadline) {}
        return result
    }
}
