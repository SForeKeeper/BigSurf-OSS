// SPDX-License-Identifier: BSD-3-Clause
// Exercises the production IOHID wrapper's cancellation contract, persisted
// mapping match and device-set ownership for both reconnect callback orders.
import Foundation

private var checks = 0
private func expect(_ value: @autoclosure () -> Bool, _ what: String) {
    checks += 1
    if !value() { fputs("FAIL: \(what)\n", stderr); exit(1) }
}

private let button = PenButtonElement(cookie: 7, usagePage: 0x09, usage: 1)
private let mapping = PenButtonStoredMapping(product: "Surface Slim Pen 2", vendor: 0x045e,
                                             productID: 0x1234, usagePage: 0x09, usage: 1)
private func mapped(_ id: UInt64) -> PenButtonDeviceState {
    PenButtonDeviceState(id: id, product: "Surface Slim Pen 2", vendor: 0x045e, productID: 0x1234,
                         candidates: [button], selected: button, evidence: PenButtonEvidence(), mapped: true)
}
private func unmapped(_ id: UInt64) -> PenButtonDeviceState {
    PenButtonDeviceState(id: id, product: "Surface Slim Pen 2", vendor: 0x045e, productID: 0x1234,
                         candidates: [button], selected: button)
}

private func mappingMatch() {
    expect(PenButtonStoredMapping(mapping.propertyList) == mapping, "mapping property-list round trip")
    expect(mapping.matches(product: "Surface Slim Pen 2", vendor: 0x045e, productID: 0x1234, element: button),
           "exact runtime identity and descriptor match")
    expect(!mapping.matches(product: "Surface Slim Pen 2", vendor: 0x045e, productID: 0x9999, element: button),
           "different runtime product ID refuses stored mapping")
    expect(!mapping.matches(product: "Surface Slim Pen 2", vendor: 0x045e, productID: 0x1234,
                            element: PenButtonElement(cookie: 8, usagePage: 0x09, usage: 2)),
           "different descriptor usage refuses stored mapping")
}

private func evidenceGate() {
    var device = PenButtonDeviceState(id: 5, product: "Surface Slim Pen 2", vendor: 0x045e,
                                      productID: 0x1234, candidates: [button], selected: button)
    expect(!device.observeEvidence(0) && !device.mapped, "release without press cannot establish mapping")
    expect(!device.observeEvidence(1) && !device.mapped, "first press is evidence, not an action-ready mapping")
    expect(device.observeEvidence(0) && device.mapped, "complete press and release establish the live mapping")
    expect(!device.observeEvidence(1), "mapped device does not consume another evidence transition")

    var ambiguous = PenButtonDeviceState(id: 6, product: "Surface Slim Pen 2", vendor: 0x045e,
        productID: 0x1234, candidates: [button, PenButtonElement(cookie: 8, usagePage: 0x09, usage: 2)],
        selected: nil)
    expect(!ambiguous.observeEvidence(1) && !ambiguous.mapped,
           "multiple descriptor candidates remain passive despite input")
}

private func reconnectOrders() {
    var overlap = PenButtonOwnership()
    overlap.put(mapped(1)); expect(overlap.activeID == 1, "old service active")
    overlap.put(mapped(2))
    expect(overlap.activeID == nil && overlap.currentAmbiguity == 2, "new-before-old overlap suspends actions")
    overlap.remove(1)
    expect(overlap.activeID == 2 && overlap.currentAmbiguity == 0, "old removal promotes new service")

    var removalFirst = PenButtonOwnership()
    removalFirst.put(mapped(1)); removalFirst.remove(1)
    expect(removalFirst.activeID == nil && removalFirst.currentAmbiguity == 0, "old removed first")
    removalFirst.put(mapped(2))
    expect(removalFirst.activeID == 2 && removalFirst.currentAmbiguity == 0, "later match becomes active")

    var passive = PenButtonOwnership()
    passive.put(PenButtonDeviceState(id: 3, product: "Surface Slim Pen 2", vendor: 1, productID: 2,
                                     candidates: [], selected: nil))
    expect(passive.isPassive(3) && passive.currentAmbiguity == 1 && passive.activeID == nil,
           "zero-candidate device stays passive")
    expect(penShouldSampleReports(passive, id: 3, total: 0), "raw evidence samples descriptor-passive devices")
    expect(!penShouldSampleReports(passive, id: 3, total: 8), "raw evidence stops at the bound")

    var unmatchedOverlap = PenButtonOwnership()
    unmatchedOverlap.put(unmapped(10))
    expect(unmatchedOverlap.observingID == 10 && unmatchedOverlap.currentAmbiguity == 0,
           "sole unmapped service can collect proof")
    unmatchedOverlap.put(unmapped(11))
    expect(unmatchedOverlap.observingID == nil && unmatchedOverlap.currentAmbiguity == 2
           && unmatchedOverlap.isPassive(10) && unmatchedOverlap.isPassive(11),
           "new-before-old unmapped overlap is ambiguous passive evidence")
    expect(penShouldSampleReports(unmatchedOverlap, id: 10, total: 0),
           "unmapped overlap can collect bounded raw evidence")
    unmatchedOverlap.remove(10)
    expect(unmatchedOverlap.observingID == 11 && unmatchedOverlap.currentAmbiguity == 0
           && !unmatchedOverlap.isPassive(11), "old removal promotes sole unmapped observer")

    var unmatchedRemovalFirst = PenButtonOwnership()
    unmatchedRemovalFirst.put(unmapped(12)); unmatchedRemovalFirst.remove(12); unmatchedRemovalFirst.put(unmapped(13))
    expect(unmatchedRemovalFirst.observingID == 13 && unmatchedRemovalFirst.currentAmbiguity == 0,
           "removal-before-match leaves the later unmapped service observable")

    var active = PenButtonOwnership(); active.put(mapped(4))
    expect(!penShouldSampleReports(active, id: 4, total: 0), "mapped active device never raw-sampled")
}

private func sessionEligibility() {
    var gate = PenButtonSessionGate()
    var down = PenButtonRecognition(); down.acceptedDown = true
    expect(gate.route(down, current: { true }).isEmpty, "first accepted down captures the active session")
    let click = gate.routeTimer([.click])
    expect(click.count == 1 && click[0].0 == .click && click[0].1,
           "delayed click keeps first-down eligibility")

    _ = gate.route(down, current: { false })
    let locked = gate.routeTimer([.hold])
    expect(locked.count == 1 && !locked[0].1, "ineligible first down stays locked through hold timing")

    _ = gate.route(down, current: { false })
    var rollover = PenButtonRecognition(); rollover.gestures = [.click]
    rollover.acceptedDown = true; rollover.clusterEnded = true
    let old = gate.route(rollover, current: { true })
    expect(old.count == 1 && !old[0].1, "late prior click uses its original session")
    let next = gate.routeTimer([.hold])
    expect(next.count == 1 && next[0].1, "same update captures the new cluster's session after prior emission")
}

private final class RetirementToken {}

private func cancellationLifetime() {
    var order: [String] = []
    var c = PenHIDCancellation()
    c.cancel(unregisterValue: { order.append("value") }, unregisterReport: { order.append("report") },
             unschedule: { order.append("unschedule") }, close: { order.append("close") })
    expect(order == ["value", "report", "unschedule", "close"] && c.cancelled,
           "callbacks unregister before unschedule and close")
    c.cancel(unregisterValue: { order.append("again") }, unregisterReport: {}, unschedule: {}, close: {})
    expect(order.count == 4, "cancellation is idempotent")

    var turns: [() -> Void] = []
    let retirement = PenHIDRetirement(schedule: { turns.append($0) })
    weak var token: RetirementToken?
    do {
        let owned = RetirementToken(); token = owned; retirement.retain(owned)
    }
    expect(token != nil && retirement.pendingCount == 1 && turns.count == 1,
           "cancelled callback context is retained through the queued turn")
    turns.removeFirst()()
    expect(token != nil && retirement.pendingCount == 1 && turns.count == 1,
           "queued callback can still read its context on the first turn")
    turns.removeFirst()()
    expect(token == nil && retirement.pendingCount == 0 && turns.isEmpty,
           "callback context is reclaimed after the bounded second turn")
}

private func initialAgentState() {
    let agent = PenButtonAgent(doubleClickMs: 300, logger: { _ in }, loadMapping: { mapping }, saveMapping: { _ in })
    expect(agent.state["PenTopButtonActive"] as? Bool == false
           && agent.state["PenTopButtonAmbiguous"] as? Int == 0,
           "live wrapper starts passive with no device")
}

@main struct PenButtonAgentTests {
    static func main() {
        mappingMatch(); evidenceGate(); reconnectOrders(); sessionEligibility(); cancellationLifetime(); initialAgentState()
        print("PenButtonAgentTests: \(checks) checks passed")
    }
}
