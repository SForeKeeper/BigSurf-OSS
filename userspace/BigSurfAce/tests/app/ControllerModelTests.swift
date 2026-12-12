// SPDX-License-Identifier: BSD-3-Clause
// Host tests for the Controller pane's live status parsing, notify/JSON merge,
// pairing countdown progress tracking, and UUID formatting.
import Foundation

func testSwitch2StatusSnapshot() {
    // Offline when notify state is 0, even if a stale JSON file exists.
    let staleJSON = Data("""
    {"pid":123,"state":"connected","controllerName":"Pro Controller"}
    """.utf8)
    let offline = Switch2StatusSnapshot.merge(notifyRaw: 0, jsonData: staleJSON)
    check(!offline.running && offline.state == .idle && offline.stateBadge == "Service Offline",
          "unpublished notify state reports service offline")

    // Pairing with countdown and no JSON yet.
    let pairingRaw = Switch2Settings.encodeState(pid: 400, state: .pairing, pairingRemainingSec: 42, hasRemembered: false)
    let pairing = Switch2StatusSnapshot.merge(notifyRaw: pairingRaw, jsonData: nil)
    check(pairing.running && pairing.pid == 400 && pairing.state == .pairing
          && pairing.pairingRemainingSec == 42 && !pairing.hasRemembered
          && pairing.stateBadge == "Pairing — 42s",
          "pairing notify state works without JSON")

    // Connected with matching JSON metadata.
    let connectedRaw = Switch2Settings.encodeState(pid: 400, state: .connected, pairingRemainingSec: 0, hasRemembered: true)
    let liveJSON = Data("""
    {
      "pid": 400,
      "state": "connected",
      "pairingRemainingSec": 0,
      "controllerName": "Nintendo Switch 2 Pro Controller",
      "controllerUUID": "11223344-5566-7788-99AA-BBCCDDEEFF00",
      "rememberedUUID": "11223344-5566-7788-99AA-BBCCDDEEFF00",
      "connectionMode": "remembered",
      "layout": "nintendo",
      "deadzone": 8,
      "glMapping": "l3",
      "grMapping": "r3",
      "inputMode": "BLE HID"
    }
    """.utf8)
    let connected = Switch2StatusSnapshot.merge(notifyRaw: connectedRaw, jsonData: liveJSON)
    check(connected.running && connected.state == .connected && connected.hasRemembered
          && connected.displayName == "Nintendo Switch 2 Pro Controller"
          && connected.controllerUUID == "11223344-5566-7788-99AA-BBCCDDEEFF00"
          && connected.layout == "nintendo" && connected.deadzone == 8
          && connected.glMapping == "l3" && connected.grMapping == "r3"
          && connected.inputMode == "BLE HID" && connected.stateBadge == "Connected",
          "matching JSON populates live controller metadata")

    // Mismatched pid JSON is ignored so stale files from a previous daemon never leak.
    let mismatched = Switch2StatusSnapshot.merge(
        notifyRaw: Switch2Settings.encodeState(pid: 999, state: .idle, hasRemembered: false),
        jsonData: liveJSON
    )
    check(mismatched.running && mismatched.pid == 999 && mismatched.controllerName == nil
          && mismatched.controllerUUID == nil && !mismatched.hasRemembered,
          "JSON with mismatched pid is ignored")

    // Short UUID formatting.
    check(Switch2Settings.shortUUID("11223344-5566-7788-99AA-BBCCDDEEFF00") == "11223344…FF00",
          "long UUID is truncated cleanly")
    check(Switch2Settings.shortUUID("SHORT") == "SHORT", "short UUID stays intact")
    check(Switch2Settings.shortUUID("   ") == nil, "blank UUID is nil")
}

func testSwitch2StatusMonitorProgress() {
    let monitor = Switch2StatusMonitor(stateName: "org.bigsurf.switch2.state.unused", jsonPath: "/nonexistent")
    check(monitor.pairingProgress == 0, "initial pairing progress is 0")

    monitor.apply(Switch2StatusSnapshot(running: true, pid: 10, state: .pairing, pairingRemainingSec: 60))
    check(monitor.pairingWindowMax == 60 && abs(monitor.pairingProgress - 1.0) < 0.001,
          "entering pairing captures window max")

    monitor.apply(Switch2StatusSnapshot(running: true, pid: 10, state: .pairing, pairingRemainingSec: 30))
    check(monitor.pairingWindowMax == 60 && abs(monitor.pairingProgress - 0.5) < 0.001,
          "halfway through pairing shows 50% progress")

    monitor.apply(Switch2StatusSnapshot(running: true, pid: 10, state: .connected, pairingRemainingSec: 0, hasRemembered: true))
    check(monitor.pairingProgress == 0 && monitor.status.state == .connected,
          "leaving pairing resets progress to 0")
}

func runControllerModelTests() {
    testSwitch2StatusSnapshot()
    testSwitch2StatusMonitorProgress()
}
