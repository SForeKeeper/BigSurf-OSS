// SPDX-License-Identifier: BSD-3-Clause
// aced's XPC listener. Every request is authorised from the connection's euid
// (audit token) against the console user; a set is rechecked on the engine
// queue right before it commits. A denied peer gets the error and is closed.
// At most AceWire.maxPeers connections; a malformed request closes its peer.
import Foundation
import XPC

public final class AceServer {
    private let engine: Engine
    private let status: StatusCollector?
    private let actions: ActionRunner?
    private let authorizer: Authorizer
    private let listener: xpc_connection_t
    private let queue = DispatchQueue(label: "org.bigsurf.aced.peers", attributes: .concurrent)
    private let log: (String) -> Void
    private let lock = NSLock()
    private var peers: Set<ObjectIdentifier> = []
    private var subscriptions: [ObjectIdentifier: UInt64] = [:]
    private var statusWatches: [ObjectIdentifier: UInt64] = [:]
    /// Denied peers: their reply is still sent, every later message cancels them.
    private var closing: Set<ObjectIdentifier> = []

    public static func machListener(_ name: String = AceWire.machService) -> xpc_connection_t {
        xpc_connection_create_mach_service(name, nil, UInt64(XPC_CONNECTION_MACH_SERVICE_LISTENER))
    }

    /// For host tests: connect with `xpc_endpoint_create(listener)`.
    public static func anonymousListener() -> xpc_connection_t { xpc_connection_create(nil, nil) }

    public init(engine: Engine, status: StatusCollector? = nil, actions: ActionRunner? = nil, authorizer: Authorizer,
                listener: xpc_connection_t, log: @escaping (String) -> Void = { _ in }) {
        self.engine = engine; self.status = status; self.actions = actions; self.authorizer = authorizer
        self.listener = listener; self.log = log
    }

    /// The engine's snapshot with the actions' availability now.
    private func snapshot() -> Snapshot {
        var s = engine.snapshot()
        s.actions = actions?.descriptors()
        return s
    }

    public func start() {
        xpc_connection_set_target_queue(listener, queue)
        xpc_connection_set_event_handler(listener) { [weak self] object in
            guard let self, xpc_get_type(object) == XPC_TYPE_CONNECTION else { return }
            self.accept(object)
        }
        xpc_connection_resume(listener)
    }

    public func stop() { xpc_connection_cancel(listener) }

    private func accept(_ peer: xpc_connection_t) {
        let key = ObjectIdentifier(peer)
        lock.lock()
        let full = peers.count >= AceWire.maxPeers
        if !full { peers.insert(key) }
        lock.unlock()
        if full {
            log("refused a connection from pid \(xpc_connection_get_pid(peer)): \(AceWire.maxPeers) peers")
            xpc_connection_cancel(peer)
            return
        }
        xpc_connection_set_target_queue(peer, DispatchQueue(label: "org.bigsurf.aced.peer", target: queue))
        xpc_connection_set_event_handler(peer) { [weak self] message in
            guard let self else { return }
            if xpc_get_type(message) == XPC_TYPE_ERROR { self.drop(key); return }
            self.handle(peer, message)
        }
        xpc_connection_resume(peer)
    }

    private func drop(_ key: ObjectIdentifier) {
        lock.lock()
        peers.remove(key)
        closing.remove(key)
        let token = subscriptions.removeValue(forKey: key)
        let watch = statusWatches.removeValue(forKey: key)
        lock.unlock()
        if let token { engine.unsubscribe(token) }
        if let watch { status?.unwatch(watch) }
    }

    private func close(_ peer: xpc_connection_t) {
        // Cancelling right after the send can beat the reply to the client
        // (the interruption travels on another port), so the peer is closed a
        // second later; until then its further messages only cancel it.
        lock.lock(); closing.insert(ObjectIdentifier(peer)); lock.unlock()
        queue.asyncAfter(deadline: .now() + 1) { xpc_connection_cancel(peer) }
    }

    private func handle(_ peer: xpc_connection_t, _ message: xpc_object_t) {
        let uid = xpc_connection_get_euid(peer), pid = xpc_connection_get_pid(peer)
        lock.lock(); let denied = closing.contains(ObjectIdentifier(peer)); lock.unlock()
        if denied { xpc_connection_cancel(peer); return }
        guard let data = XPCPayload.data(message, limit: AceWire.maxRequestBytes),
              let request = WireCoding.decode(Request.self, data),
              let reply = xpc_dictionary_create_reply(message) else {
            log("malformed request from uid \(uid) pid \(pid); closing")
            xpc_connection_cancel(peer)
            return
        }
        var answer: Reply
        var closeAfter = false
        if request.version != AceWire.protocolVersion {
            answer = Reply(error: WireError(.badRequest, "protocol version \(request.version), aced speaks \(AceWire.protocolVersion)"))
        } else if let denied = authorizer.check(peerUid: uid) {
            log("denied \(request.op.rawValue) from uid \(uid) pid \(pid): \(denied)")
            answer = Reply(error: denied)
            closeAfter = true
        } else {
            switch request.op {
            case .snapshot:
                answer = Reply(snapshot: snapshot())
            case .set:
                guard let id = request.id, let value = request.value else {
                    answer = Reply(error: WireError(.badRequest, "set needs id and value")); break
                }
                switch engine.set(id, value, revalidate: { authorizer.check(peerUid: uid) }) {
                case .success(let state): answer = Reply(state: state)
                case .failure(let error): answer = Reply(error: error)
                }
                log("set \(id)=\(value) from uid \(uid) pid \(pid): " + (answer.error?.description ?? "ok"))
            case .subscribe:
                lock.lock(); let already = subscriptions[ObjectIdentifier(peer)] != nil; lock.unlock()
                if !already {
                    let authorizer = self.authorizer
                    let token = engine.subscribe { event in
                        // A console change ends a non-root subscription.
                        if authorizer.check(peerUid: uid) != nil { xpc_connection_cancel(peer); return }
                        xpc_connection_send_message(peer, XPCPayload.message(WireCoding.encode(event)))
                    }
                    lock.lock(); subscriptions[ObjectIdentifier(peer)] = token; lock.unlock()
                }
                answer = Reply(snapshot: snapshot())
            case .perform:
                guard let id = request.id else { answer = Reply(error: WireError(.badRequest, "perform needs id")); break }
                guard let actions else { answer = Reply(error: WireError(.unavailable, "this aced has no actions")); break }
                switch actions.run(id, arguments: request.arguments, revalidate: { authorizer.check(peerUid: uid) }) {
                case .success(let result): answer = Reply(result: result.isEmpty ? nil : result)
                case .failure(let error): answer = Reply(error: error)
                }
                log("perform \(id) from uid \(uid) pid \(pid): " + (answer.error?.description ?? "ok"))
            case .layout:
                guard let layout = request.layout else { answer = Reply(error: WireError(.badRequest, "layout needs layout")); break }
                answer = Reply(error: engine.reportLayout(layout, revalidate: { authorizer.checkConsole(peerUid: uid) }))
                log("layout \(layout.title) from uid \(uid) pid \(pid): " + (answer.error?.description ?? "ok"))
            case .status, .watchStatus, .unwatchStatus:
                answer = statusRequest(request, peer, uid)
            }
        }
        let data2 = WireCoding.encode(answer)
        data2.withUnsafeBytes { xpc_dictionary_set_data(reply, AceWire.payloadKey, $0.baseAddress!, data2.count) }
        xpc_connection_send_message(peer, reply)
        if closeAfter { close(peer) }
    }

    private func statusRequest(_ request: Request, _ peer: xpc_connection_t, _ uid: uid_t) -> Reply {
        guard let status else { return Reply(error: WireError(.unavailable, "this aced has no status collector")) }
        let key = ObjectIdentifier(peer)
        switch request.op {
        case .watchStatus:
            lock.lock(); let existing = statusWatches[key]; lock.unlock()
            if let existing {
                return Reply(status: status.setInterval(existing, interval: request.interval))
            }
            let authorizer = self.authorizer
            let (token, report) = status.watch(interval: request.interval) { report in
                if authorizer.check(peerUid: uid) != nil { xpc_connection_cancel(peer); return }
                xpc_connection_send_message(peer, XPCPayload.message(WireCoding.encode(Event(status: report))))
            }
            lock.lock(); statusWatches[key] = token; lock.unlock()
            return Reply(status: report)
        case .unwatchStatus:
            lock.lock(); let token = statusWatches.removeValue(forKey: key); lock.unlock()
            if let token { status.unwatch(token) }
            return Reply()
        default:
            return Reply(status: status.report())
        }
    }
}
