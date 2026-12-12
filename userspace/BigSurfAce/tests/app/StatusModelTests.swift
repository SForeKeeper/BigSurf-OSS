// SPDX-License-Identifier: BSD-3-Clause
// Status pane view model: watching only while a view shows status,
// reports and events, unavailable and malformed items, and the menu summary.
import Foundation

func statusReport(at time: Double = 1000, charge: Double? = 81, cover: String = "attached",
                  cpu: StatusItem? = nil) -> StatusReport {
    var items = [
        StatusItem(id: "battery.charge", group: .battery, title: "Charge", unit: "%", number: charge,
                   unavailable: charge == nil ? "SAMPowerSource is not present" : nil, source: "SAMPowerSource", sampled: time),
        StatusItem(id: "battery.state", group: .battery, title: "Charging", text: "charging", source: "SAMPowerSource", sampled: time),
        StatusItem(id: "cover.connection", group: .cover, title: "Connection", text: cover, source: "hub", sampled: time),
        StatusItem(id: "cover.identity", group: .cover, title: "Active cover", text: "Type Cover (045e:09ae)", source: "nub", sampled: time),
        StatusItem(id: "display.panel.refresh", group: .displays, title: "Internal panel refresh", unit: "Hz", number: 120,
                   source: "BigSurfPanelTiming", sampled: time),
    ]
    items.append(cpu ?? StatusItem(id: "temperature.cpu-package", group: .temperatures, title: "CPU package", unit: "°C",
                                   number: 52, source: "kern.bigsurf_power.status", sampled: time))
    return StatusReport(collected: time, interval: 5, items: items)
}

func testStatusWatchFollowsViews() {
    let h = Harness()
    let m = h.connected()
    let base = h.daemon.requests.count
    m.showStatus("pane", true)
    check(h.daemon.requests.count == base + 1 && h.daemon.requests.last == Request(op: .watchStatus), "first view watches")
    m.showStatus("menu", true)
    check(h.daemon.requests.count == base + 1, "a second view does not watch again")
    h.daemon.answer(.success(Reply(status: statusReport())))
    check(m.status?.item("battery.charge")?.number == 81 && m.statusGroups == [.battery, .temperatures, .cover, .displays],
          "the reply fills the pane, groups in order")
    m.showStatus("pane", false)
    check(h.daemon.requests.count == base + 1, "one view left: still watching")
    m.showStatus("menu", false)
    check(h.daemon.requests.last == Request(op: .unwatchStatus), "the last view going away unwatches")
    h.daemon.answer(.success(Reply()))
    check(m.status != nil, "the last report stays for the next open")
}

func testStatusEvents() {
    let h = Harness()
    let m = h.connected()
    m.showStatus("pane", true)
    h.daemon.answer(.success(Reply(status: statusReport())))
    // The driver goes away while subscribed: aced sends the item unavailable.
    h.daemon.emit(statusReport(at: 1005, charge: nil))
    let charge = m.statusItem("battery.charge")!
    check(!charge.available && charge.display == "Unavailable" && m.statusLine(charge) == "SAMPowerSource is not present",
          "an unavailable item shows its reason")
    check(m.status?.collected == 1005, "the event replaces the report")
    check(m.statusSummary == "Type Cover · CPU 52 °C", "summary: cover and CPU; the battery is macOS's menu-bar item")
    // A setting event carries no report and leaves the status alone.
    h.daemon.emit([profileState("best-performance", ApplyStatus(.applied, instances: 1))])
    check(m.status?.collected == 1005, "setting events do not touch the status")
    // An item with neither value nor reason (a newer aced's kind) is not shown as a value.
    let odd = StatusItem(id: "temperature.cpu-package", group: .temperatures, title: "CPU package", unit: "°C",
                         source: "kern.bigsurf_power.status", sampled: 1010)
    h.daemon.emit(statusReport(at: 1010, cpu: odd))
    let cpu = m.statusItem("temperature.cpu-package")!
    check(!cpu.available && cpu.display == "No reading" && m.statusLine(cpu) == "aced sent no value", "valueless item")
    check(m.statusSummary == "Type Cover", "summary leaves out a valueless item and the battery")
    h.daemon.emit(statusReport(at: 1015, cover: "detached"))
    check(m.statusSummary.contains("no cover") && !m.statusSummary.contains("Type Cover"), "a detached cover")
    check(m.statusItem("display.panel.refresh")?.display == "120.00 Hz", "refresh shown with two decimals")
}

func testStatusReconnect() {
    let h = Harness()
    let m = h.connected()
    m.showStatus("pane", true)
    h.daemon.answer(.failure(WireError(.unavailable, "this aced has no status collector")))
    check(m.statusError == "this aced has no status collector" && m.status == nil, "a refused watch is shown")
    h.daemon.close()
    h.timers.removeFirst().1()
    check(h.daemon.requests == [Request(op: .subscribe)], "reconnect subscribes first")
    h.daemon.answer(.success(Reply(snapshot: Snapshot(file: "ok", settings: catalogStates()))))
    check(h.daemon.requests.last == Request(op: .watchStatus), "and watches again while the pane is open")
    h.daemon.answer(.success(Reply(status: statusReport())))
    check(m.statusError == nil && m.status != nil, "the report clears the error")
    // A view appearing before the connection is up watches once it is.
    let h2 = Harness()
    h2.model.showStatus("menu", true)
    h2.model.connect()
    check(h2.daemon.requests == [Request(op: .subscribe)], "no watch before connecting")
    h2.daemon.answer(.success(Reply(snapshot: Snapshot(file: "ok", settings: catalogStates()))))
    check(h2.daemon.requests.last == Request(op: .watchStatus), "watch after the snapshot")
    // Replies of a dead connection are dropped.
    h2.daemon.close()
    h2.daemon.answer(.success(Reply(status: statusReport())))
    check(h2.model.status == nil, "a late reply after the connection died is ignored")
}

func runStatusModelTests() {
    testStatusWatchFollowsViews()
    testStatusEvents()
    testStatusReconnect()
}
