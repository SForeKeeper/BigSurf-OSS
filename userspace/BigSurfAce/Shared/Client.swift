// SPDX-License-Identifier: BSD-3-Clause
// XPC client for aced, used by the app and `aced get|set|watch`. A reply is
// accepted only when the connection's peer has the expected uid (root for the
// installed daemon), as BigSurfSupplicant's ControlClient checks the broker.
import Foundation
import XPC

public enum XPCPayload {
    public static func message(_ data: Data) -> xpc_object_t {
        let m = xpc_dictionary_create(nil, nil, 0)
        data.withUnsafeBytes { xpc_dictionary_set_data(m, AceWire.payloadKey, $0.baseAddress!, data.count) }
        return m
    }
    public static func data(_ object: xpc_object_t, limit: Int) -> Data? {
        guard xpc_get_type(object) == XPC_TYPE_DICTIONARY else { return nil }
        var length = 0
        guard let bytes = xpc_dictionary_get_data(object, AceWire.payloadKey, &length), length > 0, length <= limit
        else { return nil }
        return Data(bytes: bytes, count: length)
    }
}

public final class AceClient {
    private let connection: xpc_connection_t
    private let expectedServerUid: uid_t
    private let queue = DispatchQueue(label: "org.bigsurf.ace.client")
    private var started = false

    /// The installed daemon: a privileged (system-domain) Mach service run by root.
    public init(machService: String = AceWire.machService, privileged: Bool = true, expectedServerUid: uid_t = 0) {
        let flags = privileged ? UInt64(XPC_CONNECTION_MACH_SERVICE_PRIVILEGED) : 0
        connection = xpc_connection_create_mach_service(machService, queue, flags)
        self.expectedServerUid = expectedServerUid
    }

    /// An anonymous listener (host tests).
    public init(endpoint: xpc_endpoint_t, expectedServerUid: uid_t) {
        connection = xpc_connection_create_from_endpoint(endpoint)
        xpc_connection_set_target_queue(connection, queue)
        self.expectedServerUid = expectedServerUid
    }

    /// Events arrive on the client's queue. `onClose` runs once when the
    /// connection is invalidated or interrupted (daemon restart).
    public func start(onEvent: @escaping (Event) -> Void = { _ in },
                      onClose: @escaping (WireError) -> Void = { _ in }) {
        precondition(!started); started = true
        var closed = false
        xpc_connection_set_event_handler(connection) { object in
            if xpc_get_type(object) == XPC_TYPE_ERROR {
                if !closed { closed = true; onClose(WireError(.transport, "connection to aced lost")) }
                return
            }
            if let data = XPCPayload.data(object, limit: 4 << 20), let event = WireCoding.decode(Event.self, data) {
                onEvent(event)
            }
        }
        xpc_connection_resume(connection)
    }

    public func send(_ request: Request, completion: @escaping (Result<Reply, WireError>) -> Void) {
        if !started { start() }
        let message = XPCPayload.message(WireCoding.encode(request))
        xpc_connection_send_message_with_reply(connection, message, queue) { [self] reply in
            completion(decodeReply(reply))
        }
    }

    public func sendSync(_ request: Request) -> Result<Reply, WireError> {
        if !started { start() }
        let reply = xpc_connection_send_message_with_reply_sync(connection, XPCPayload.message(WireCoding.encode(request)))
        return decodeReply(reply)
    }

    public func cancel() { xpc_connection_cancel(connection) }

    deinit {
        // libxpc traps when a connection that was never resumed is released.
        if !started {
            xpc_connection_set_event_handler(connection) { _ in }
            xpc_connection_resume(connection)
        }
        xpc_connection_cancel(connection)
    }

    private func decodeReply(_ reply: xpc_object_t) -> Result<Reply, WireError> {
        if xpc_get_type(reply) == XPC_TYPE_ERROR { return .failure(WireError(.transport, "no reply from aced")) }
        let server = xpc_connection_get_euid(connection)
        guard server == expectedServerUid else {
            xpc_connection_cancel(connection)
            return .failure(WireError(.transport, "the service is run by uid \(server), not \(expectedServerUid)"))
        }
        guard let data = XPCPayload.data(reply, limit: 4 << 20), let decoded = WireCoding.decode(Reply.self, data) else {
            return .failure(WireError(.transport, "malformed reply"))
        }
        if let error = decoded.error { return .failure(error) }
        return .success(decoded)
    }
}
