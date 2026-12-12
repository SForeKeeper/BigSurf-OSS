// SPDX-License-Identifier: BSD-3-Clause
// the app's one-shot actions against FakeDaemon.
import Foundation

func repairAction(_ reason: String? = nil) -> ActionDescriptor {
    var a = ActionCatalog.descriptor(ActionCatalog.flexRepair)!
    a.unavailableReason = reason
    return a
}

func testActions() {
    let h = Harness()
    h.model.connect()
    h.daemon.answer(.success(Reply(snapshot: Snapshot(file: "ok", settings: catalogStates(),
                                                       actions: [repairAction("The Bluetooth bridge is not running.")]))))
    let m = h.model
    let a = m.actions(in: .keyboard).first!
    check(a.id == ActionCatalog.flexRepair && m.actions(in: .touch).isEmpty, "the re-pair action is in the keyboard pane")
    check(!m.isEnabled(a) && m.actionLine(a) == "The Bluetooth bridge is not running.", "unavailable: disabled, with reason")
    let before = h.daemon.requests.count
    m.perform(a.id)
    check(h.daemon.requests.count == before, "an unavailable action is not sent")

    // The pane appears after the bridge started: aced is asked again.
    m.refreshActions()
    check(h.daemon.requests.last == Request(op: .snapshot), "refresh asks for a snapshot")
    h.daemon.answer(.success(Reply(snapshot: Snapshot(file: "ok", settings: catalogStates(), actions: [repairAction()]))))
    let ready = m.actions(in: .keyboard).first!
    check(m.isEnabled(ready) && m.actionLine(ready) == nil, "available after the refresh")

    m.perform(ready.id)
    check(h.daemon.requests.last == Request(op: .perform, id: ready.id), "perform is sent")
    check(!m.isEnabled(ready) && m.actionLine(ready) == "Working…", "disabled while in flight")
    h.daemon.answer(.success(Reply()))
    check(m.actionLine(ready) == "Done" && h.daemon.requests.last == Request(op: .snapshot), "done, then refreshed")
    h.daemon.answer(.success(Reply(snapshot: Snapshot(file: "ok", settings: catalogStates(), actions: [repairAction()]))))

    m.perform(ready.id)
    h.daemon.answer(.failure(WireError(.refused, "SIGUSR1 to bigsurf-btusb pid 9 failed: No such process")))
    check(m.actionLine(m.actions.first!)?.contains("No such process") == true && m.isEnabled(m.actions.first!),
          "a failure is shown and the action can be retried")
    h.daemon.answer(.success(Reply(snapshot: Snapshot(file: "ok", settings: catalogStates(), actions: [repairAction()]))))

    // A lost connection ends the in-flight action.
    m.perform(ready.id)
    h.daemon.close()
    check(m.performing.isEmpty && !m.isEnabled(m.actions.first!), "connection loss clears in-flight, disables actions")
}

func runActionModelTests() { testActions() }
