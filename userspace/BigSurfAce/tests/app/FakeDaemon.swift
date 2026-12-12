// SPDX-License-Identifier: BSD-3-Clause
// An in-memory aced for view-model tests: records requests, holds their
// completions until the test answers them, and pushes events or a close.
import Foundation

final class FakeDaemon: AceDaemon {
    var requests: [Request] = []
    var replies: [(Result<Reply, WireError>) -> Void] = []
    private var onEvent: ((Event) -> Void)?
    private var onClose: ((WireError) -> Void)?

    func start(onEvent: @escaping (Event) -> Void, onClose: @escaping (WireError) -> Void) {
        self.onEvent = onEvent; self.onClose = onClose
    }
    func send(_ request: Request, completion: @escaping (Result<Reply, WireError>) -> Void) {
        requests.append(request); replies.append(completion)
    }
    /// Answers the oldest unanswered request.
    func answer(_ result: Result<Reply, WireError>) { replies.removeFirst()(result) }
    func emit(_ states: [SettingState]) { onEvent?(Event(changed: states)) }
    func emit(_ report: StatusReport) { onEvent?(Event(status: report)) }
    func emit(_ layout: SystemLayout) { onEvent?(Event(layout: layout)) }
    func close() { onClose?(WireError(.transport, "connection to aced lost")) }
}

let profileID = "performance.platform-profile"

/// What aced lists with only the SAM profile handled.
func catalogStates(profile: SettingValue? = .choice("balanced"), apply: ApplyStatus = ApplyStatus(.applied, instances: 1))
    -> [SettingState] {
    Catalog.all.map { d in
        var d = d
        if d.id == profileID {
            d.unavailableReason = nil
            return SettingState(descriptor: d, value: profile, stored: profile != nil, apply: apply)
        }
        return SettingState(descriptor: d, value: nil, stored: false, apply: ApplyStatus(.unavailable))
    }
}

func profileState(_ value: String, _ apply: ApplyStatus) -> SettingState {
    var s = catalogStates().first { $0.descriptor.id == profileID }!
    s.value = .choice(value); s.apply = apply
    return s
}
