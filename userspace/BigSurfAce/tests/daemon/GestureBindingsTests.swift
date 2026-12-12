// SPDX-License-Identifier: BSD-3-Clause
// Ace S3a: touch.gesture-bindings compiled into the adapter's TouchBindings
// and the touch agent's TouchBindingActions under one generation.
import Foundation
import XPC

let gesturesID = GestureBindings.settingID

/// BigSurfTouchAdapter::setBindings (TouchAdapter.cpp, TouchBindingsRegistry.hpp
/// parseBindings): TouchBindings and TouchBindingsGeneration alone, ten numbers per
/// row, published back with the generation and TouchBindingsSource. The A5 kernel
/// on main takes edge rows only (validateBindings) and refuses any other kind with
/// BadArgument, counting TouchBindingsRejected; `multiFinger` is the A6 kernel.
final class FakeBindingsAdapter {
    let service: FakeService
    var multiFinger = false
    /// Touch A8: corner rows (Kind 5).
    var corners = false
    /// Touch A11 hold rows (an eleventh key Hold, 20-100) and A12 pointer targets (outputs 11-18).
    var holds = true, targets = true
    var ready = true
    /// rows, TouchBindingsOverlap as an optional third key, zones that overlap only
    /// on an edge whose bit it sets. false is the kernel before it: 32 rows, two keys, no overlap.
    var zones972 = true
    private(set) var rejected = 0
    /// validateBindings' overlap check: two edge rows of one edge with different stretches that meet.
    static func overlapRefused(_ rows: [[String: Any]], mask: Int) -> Bool {
        let edges = rows.map { $0.mapValues { GestureBindings.int($0) ?? -1 } }.filter { $0["Kind"] == 1 }
        return edges.contains { a in
            edges.contains { b in
                a["Where"] == b["Where"] && (a["From"], a["To"]) != (b["From"], b["To"]) && a["From"]! < b["To"]! && b["From"]! < a["To"]!
                    && mask >> (a["Where"]! - 1) & 1 == 0
            }
        }
    }
    init(id: UInt64, virtual: Bool = false) {
        var initial: [String: Any] = [
            "TouchBindings": [[String: Any]](), "TouchBindingsGeneration": NSNumber(value: 0),
            "TouchBindingsSource": "trackpad", "TouchShellGestures": "trackpad"]
        if virtual { initial["VirtualTouchClientOpen"] = false }
        service = FakeService(registryID: id, properties: initial)
        service.respond = { [weak self] request, store in
            guard let self else { return IOReturnCode.error }
            let mask = GestureBindings.int(request["TouchBindingsOverlap"])
            guard request.count == (mask == nil ? 2 : 3), mask.map({ self.zones972 && (0...15).contains($0) }) ?? true,
                  let g = GestureBindings.int(request["TouchBindingsGeneration"]), (0...0xffff).contains(g),
                  let rows = request["TouchBindings"] as? [[String: Any]] else { return IOReturnCode.badArgument }
            guard self.ready else { return IOReturnCode.notReady }
            let valid = rows.count <= (self.zones972 ? 255 : 32) && !Self.overlapRefused(rows, mask: mask ?? 0) && rows.allSatisfy { row in
                (row.count == 10 || (self.holds && row.count == 11 && (20...100).contains(GestureBindings.int(row["Hold"]) ?? 0)))
                    && GestureBindings.rowKeys.allSatisfy { GestureBindings.int(row[$0]) != nil }
                    && (self.targets || !(11...18).contains(GestureBindings.int(row["Output"]) ?? 0))
                    && (GestureBindings.int(row["Kind"]) == 1 || (self.multiFinger && (2...4).contains(GestureBindings.int(row["Kind"]) ?? 0))
                        || (self.corners && GestureBindings.int(row["Kind"]) == 5))
            }
            guard valid else { self.rejected += 1; return IOReturnCode.badArgument }
            store("TouchBindings", rows); store("TouchBindingsGeneration", NSNumber(value: g))
            store("TouchBindingsSource", rows.isEmpty ? "trackpad" : "custom")
            if self.zones972 { store("TouchBindingsOverlap", NSNumber(value: mask ?? 0)) }
            return IOReturnCode.success
        }
    }
    var rows: [[String: Int]] {
        (service.property("TouchBindings") as? [[String: Any]] ?? []).map { $0.mapValues { GestureBindings.int($0) ?? -1 } }
    }
    var generation: Int { GestureBindings.int(service.property("TouchBindingsGeneration")) ?? -1 }
    var source: String? { service.property("TouchBindingsSource") as? String }
}

func agentTable(_ agent: FakeAgentPreferences) -> (generation: Int, actions: [[String: Any]])? {
    guard let t = agent.service.property(GestureBindings.actionsKey) as? [String: Any],
          let g = GestureBindings.int(t["Generation"]), let a = t["Actions"] as? [[String: Any]] else { return nil }
    return (g, a)
}

func encodedSetting(_ value: SettingValue) -> Any {
    let data = try! PropertyListEncoder().encode(value)
    return try! PropertyListSerialization.propertyList(from: data, format: nil)
}

func edgeBinding(_ e: String, _ from: Int, _ to: Int, _ type: String, travel: Int = 0) -> GestureBinding {
    GestureBinding(.edge(e, from: from, to: to, depth: 5, travel: travel), GestureAction(type))
}

/// The design's example: the bottom edge in thirds and three fingers up as Command-Space.
let thirdsExample: [GestureBinding] = [
    edgeBinding("bottom", 0, 333, "launcher"), edgeBinding("bottom", 333, 667, "dock"),
    edgeBinding("bottom", 667, 1000, "control-center"),
    GestureBinding(.swipe("up", fingers: 3), GestureAction("shortcut", usage: 0x2C, modifiers: ["command"])),
]
let edgeThirds = Array(thirdsExample.prefix(3))

func gestureRig(_ root: String, file: Data? = nil, agentInstalled: Bool = true) -> (Rig, FakeAgentPreferences) {
    let agent = FakeAgentPreferences()
    let handler = Handlers.gestureBindings(agent: { agentInstalled ? agent.service : nil })
    return (makeRig(root, file: file, handlers: [handler]), agent)
}

func testGestureCompile() {
    let (rows, actions) = GestureBindings.compile(thirdsExample)
    check(rows.map { $0["Id"]! } == [1, 2, 3, 4] && rows.allSatisfy { $0.count == 10 }, "one ten-key row per gesture, ids in order")
    check(rows[0] == ["Id": 1, "Kind": 1, "Where": 2, "FingersLo": 1, "FingersHi": 1, "Output": 1, "From": 0, "To": 10912,
                      "Depth": 50, "Travel": 0], "bottom-left third: an agent edge row 0..10912, 5 mm deep")
    check(rows[1]["Output"] == 12 && rows[1]["From"] == 10912 && rows[1]["To"] == 21856,
          "middle third: the Dock reveal, the pointer to the Dock's edge (bottom, A12 output 12)")
    check(rows[2]["Output"] == 1 && rows[2]["From"] == 21856 && rows[2]["To"] == 32768, "right third: agent")
    check(rows[3] == ["Id": 4, "Kind": 2, "Where": 1, "FingersLo": 3, "FingersHi": 3, "Output": 1, "From": 0, "To": 0,
                      "Depth": 0, "Travel": 0], "three fingers up: a swipe row")
    check(actions.map { GestureBindings.int($0["Id"])! } == [1, 3, 4], "the agent gets only the rows it performs")
    check(actions[2]["Type"] as? String == "shortcut" && GestureBindings.int(actions[2]["Usage"]) == 0x2C
          && actions[2]["Modifiers"] as? [String] == ["command"], "the shortcut carries its usage and modifiers")
    check((0...1000).allSatisfy { GestureBindings.permille(GestureBindings.units($0)) == $0 }, "permille to units and back is exact")
    // The side edges' Notification Center at the slop is the kernel's finger-following swipe.
    let side = GestureBindings.compile([edgeBinding("left", 0, 1000, "notification-center"),
                                        edgeBinding("top", 0, 500, "notification-center")])
    check(side.rows[0]["Output"] == 3 && side.rows[1]["Output"] == 1 && side.actions.count == 1,
          "Notification Center: kernel swipe on a side edge, agent on the top edge")

    // The limits validateBindings checks, refused before anything is written.
    let tooShort = 54   // 54/1000 of 32768 units on a 183.1 mm side is 9.9 mm
    check(GestureBindings.problem([edgeBinding("top", 0, tooShort, "launcher")])?.contains("10 mm") == true
          && GestureBindings.problem([edgeBinding("top", 0, 55, "launcher")]) == nil, "the 10 mm zone minimum at its boundary")
    check(GestureBindings.problem([edgeBinding("top", 0, 600, "launcher"), edgeBinding("top", 500, 1000, "dock")]) != nil,
          "overlapping zones refused")
    check(GestureBindings.problem([edgeBinding("bottom", 0, 500, "dock"), edgeBinding("bottom", 0, 500, "launcher", travel: 40),
                                   edgeBinding("bottom", 0, 500, "mute", travel: 60)]) != nil, "three stages refused")
    check(GestureBindings.problem([edgeBinding("left", 0, 1000, "notification-center"),
                                   edgeBinding("left", 0, 1000, "launcher", travel: 40)]) != nil,
          "the finger-following Notification Center swipe shares no zone")
    check(GestureBindings.problem([GestureBinding(.edge("top", from: 0, to: 500, depth: 1, travel: 0), GestureAction("mute"))]) != nil
          && GestureBindings.problem([GestureBinding(.edge("top", from: 0, to: 500, depth: 5, travel: 3), GestureAction("mute"))]) != nil,
          "depth under 2 mm and travel under 5 mm refused")
    check(GestureBindings.problem([GestureBinding(.swipe("up", fingers: 2), GestureAction("mute"))]) != nil
          && GestureBindings.problem([GestureBinding(.tap(fingers: 6), GestureAction("mute"))]) != nil, "finger counts 3 to 5 only")
    check(GestureBindings.problem([GestureBinding(.pinch("in", fingers: 4), GestureAction("mute")),
                                   GestureBinding(.pinch("in", fingers: 4), GestureAction("launcher"))]) != nil, "a gesture bound twice")
    check(GestureBindings.problem((0..<256).map { GestureBinding(.tap(fingers: 3 + $0 % 3), GestureAction("mute")) })?
            .contains("too many") == true, "at most 255 rows")
}

func testGestureShortcutsRefused(_ root: String) {
    let (r, _) = gestureRig(root)
    let adapter = FakeBindingsAdapter(id: 0x900)
    r.bus.publish(adapterClass, adapter.service); r.flush()
    for mods in [["control", "command"], ["shift", "command"], ["option", "shift", "command"]] {
        let v = SettingValue.gestureBindings([GestureBinding(.edge("top", from: 0, to: 500, depth: 5, travel: 0),
                                                             GestureAction("shortcut", usage: 0x14, modifiers: mods))])
        if case .failure(let e) = r.engine.set(gesturesID, v, revalidate: { nil }) {
            check(e.code == .invalidValue && e.message.contains("lock the screen or log out"), "\(mods)-Q refused as invalid")
        } else { check(false, "\(mods)-Q accepted") }
    }
    check(adapter.service.writeCount == 0, "a refused shortcut writes nothing")
    check(GestureBindings.problem([GestureBinding(.tap(fingers: 3), GestureAction("shortcut", usage: 0x14, modifiers: ["command"]))]) == nil,
          "Command-Q alone is allowed")
    check(GestureBindings.problem([GestureBinding(.tap(fingers: 3), GestureAction("shortcut", usage: 0x39))])?.contains("0x39") == true,
          "a key the agent cannot post (Caps Lock) is refused")
    let app = GestureBindings.compile([GestureBinding(.tap(fingers: 3), GestureAction("open-app", bundle: "com.apple.TextEdit"))])
    check(app.actions[0]["BundleId"] as? String == "com.apple.TextEdit", "open-app carries BundleId, the agent's key")
}

func testGestureSet(_ root: String) {
    let (r, agent) = gestureRig(root)
    check(r.state(gesturesID).apply.state == .unavailable
          && r.state(gesturesID).descriptor.unavailableReason?.contains("TouchBindings") == true,
          "no A5 adapter: unavailable with the reason")
    // An adapter before A5 publishes no TouchBindingsGeneration and is not served.
    let old = FakeTouchAdapter(id: 0x8ff)
    r.bus.publish(adapterClass, old.service); r.flush()
    check(r.state(gesturesID).apply.state == .unavailable, "a kext before A5 is not served")
    let adapter = FakeBindingsAdapter(id: 0x900)
    r.bus.publish(adapterClass, adapter.service); r.flush()
    // Nothing stored: the system preset, which needs A9 types; no layout yet, so it waits for the agent's report.
    let none = r.state(gesturesID)
    check(none.apply.state == .pending && none.apply.detail?.contains("nothing stored: the system preset") == true
          && none.apply.detail?.contains("layout") == true && !none.stored
          && none.value == .gestureBindings(GestureBindings.preset(named: "system")!) && adapter.service.writeCount == 0,
          "nothing stored: the system preset waits for a layout, nothing written")

    // Edge thirds on the A5 kernel: the agent's table first, then the rows, one generation.
    var order: [String] = []
    agent.service.respond = { request, store in order.append("agent"); for (k, v) in request { store(k, v) }; return IOReturnCode.success }
    let kernel = adapter.service.respond
    adapter.service.respond = { request, store in order.append("adapter"); return kernel(request, store) }
    guard case .success(let s) = r.engine.set(gesturesID, .gestureBindings(edgeThirds), revalidate: { nil })
    else { return check(false, "edge thirds refused") }
    check(order == ["agent", "adapter"], "the agent's table is written before the adapter's rows")
    check(adapter.service.writes.last?.count == 2, "TouchBindings and TouchBindingsGeneration alone in the dictionary")
    check(adapter.generation == 1 && agentTable(agent)?.generation == 1, "both halves carry generation 1")
    check(adapter.rows == GestureBindings.compile(edgeThirds).rows && adapter.source == "custom", "the adapter took the rows")
    check(agentTable(agent)?.actions.map { $0["Type"] as? String } == ["launcher", "control-center"], "the agent took rows 1 and 3")
    check(s.apply == ApplyStatus(.applied, instances: 1) && s.value == .gestureBindings(edgeThirds) && s.stored,
          "applied, read back from both halves, stored")
    check(r.engine.store.values[gesturesID] == .gestureBindings(edgeThirds), "persisted")

    // The swipe row on the A5 kernel: BadArgument; nothing stored, the agent's table restored.
    let before = agent.service.property(GestureBindings.actionsKey) as? NSDictionary
    if case .failure(let e) = r.engine.set(gesturesID, .gestureBindings(thirdsExample), revalidate: { nil }) {
        check(e.code == .refused && e.message.contains("BigSurfTouchAdapter refused") && e.message.contains("bad-argument"),
              "the kernel's refusal is reported with its code")
    } else { check(false, "a swipe row was accepted by the A5 kernel") }
    check(adapter.rejected == 1 && adapter.generation == 1 && adapter.rows == GestureBindings.compile(edgeThirds).rows,
          "the adapter kept its table")
    check((agent.service.property(GestureBindings.actionsKey) as? NSDictionary) == before && agentTable(agent)?.generation == 1,
          "the agent has its previous table back")
    check(r.engine.store.values[gesturesID] == .gestureBindings(edgeThirds) && r.state(gesturesID).apply.state == .applied,
          "the refused value is not stored")

    // The A6 kernel takes it: the next generation in both halves.
    adapter.multiFinger = true
    guard case .success = r.engine.set(gesturesID, .gestureBindings(thirdsExample), revalidate: { nil })
    else { return check(false, "the A6 kernel refused the example") }
    check(adapter.generation == 2 && agentTable(agent)?.generation == 2 && agentTable(agent)?.actions.count == 3,
          "generation 2 with three agent rows")

    // Empty list: the preset; the agent keeps no rows.
    guard case .success(let empty) = r.engine.set(gesturesID, .gestureBindings([]), revalidate: { nil })
    else { return check(false, "the empty list was refused") }
    check(adapter.rows.isEmpty && adapter.source == "trackpad" && adapter.generation == 3
          && agentTable(agent)?.actions.isEmpty == true && agentTable(agent)?.generation == 3, "the empty list is the preset")
    check(empty.value == .gestureBindings([]) && empty.stored && empty.value?.description == "preset", "stored as the preset")

    // Without the agent a table with agent rows is refused; kernel emitters alone still work.
    let (r2, _) = gestureRig(root, agentInstalled: false)
    let a2 = FakeBindingsAdapter(id: 0x901)
    r2.bus.publish(adapterClass, a2.service); r2.flush()
    if case .failure(let e) = r2.engine.set(gesturesID, .gestureBindings(edgeThirds), revalidate: { nil }) {
        check(e.message.contains("unsupported") && a2.service.writeCount == 0, "no agent: agent rows refused, nothing written")
    } else { check(false, "agent rows accepted without the agent") }
    let kernelOnly = [edgeBinding("bottom", 0, 1000, "dock"), edgeBinding("right", 0, 1000, "notification-center")]
    guard case .success = r2.engine.set(gesturesID, .gestureBindings(kernelOnly), revalidate: { nil })
    else { return check(false, "kernel-only table refused without the agent") }
    check(a2.generation == 1 && a2.source == "custom", "kernel emitters need no agent")
}

func testGestureReapplyAndLoad(_ root: String) {
    // Stored edge thirds; the agent kept generation 7 from an earlier boot.
    let file = storedSettings([gesturesID: encodedSetting(.gestureBindings(edgeThirds))])
    let (r, agent) = gestureRig(root, file: file)
    _ = agent.service.setProperties([GestureBindings.actionsKey: ["Generation": 7, "Actions": [[String: Any]]()]])
    check(r.engine.store.status == "ok", "the stored list loads")
    let adapter = FakeBindingsAdapter(id: 0x910)
    adapter.ready = false
    r.bus.publish(adapterClass, adapter.service); r.flush()
    check(r.state(gesturesID).apply.state == .pending, "the adapter before its gate: pending")
    adapter.ready = true
    r.scheduler.runDue(on: r.engine.queue); r.flush()
    check(adapter.generation == 8 && agentTable(agent)?.generation == 8 && adapter.source == "custom",
          "reapplied on retry above the agent's generation (the NotReady attempt restored 7), both halves equal")
    check(r.state(gesturesID).apply == ApplyStatus(.applied, instances: 1), "applied after the retry")
    // A kext reload: a new instance at generation 0 gets the stored table again.
    r.bus.terminate(adapterClass, 0x910)
    let fresh = FakeBindingsAdapter(id: 0x911)
    r.bus.publish(adapterClass, fresh.service); r.flush()
    check(fresh.generation == 9 && agentTable(agent)?.generation == 9 && fresh.rows == GestureBindings.compile(edgeThirds).rows,
          "reapplied when the adapter arrives")

    // An invalid stored list (Shift-Command-Q) is dropped on load and never written.
    let bad = SettingValue.gestureBindings([GestureBinding(.tap(fingers: 3),
                                                           GestureAction("shortcut", usage: 0x14, modifiers: ["shift", "command"]))])
    let (r2, _) = gestureRig(root, file: storedSettings([gesturesID: encodedSetting(bad)]))
    check(r2.engine.store.status.contains("dropped " + gesturesID) && r2.engine.store.values[gesturesID] == nil,
          "an invalid stored list is dropped on load")
    let a2 = FakeBindingsAdapter(id: 0x912)
    r2.bus.publish(adapterClass, a2.service); r2.flush()
    check(a2.service.writeCount == 0 && a2.source == "trackpad", "the stored list is not applied; the system preset needs a vocabulary")
}

func testGestureParse() {
    var d = Catalog.descriptor(gesturesID)!; d.unavailableReason = nil
    check(parseValue("none", for: d) == .gestureBindings([]) && parseValue("", for: d) == .gestureBindings([]), "none is the preset")
    let text = """
    [{"trigger":{"edge":"bottom","from":0,"to":333},"action":{"type":"launcher"}},
     {"trigger":{"edge":"bottom","from":333,"to":667},"action":{"type":"dock"}},
     {"trigger":{"edge":"bottom","from":667,"to":1000,"depth":5,"travel":0},"action":{"type":"control-center"}},
     {"trigger":{"swipe":"up","fingers":3},"action":{"type":"shortcut","usage":44,"modifiers":["command"]}}]
    """
    check(parseValue(text, for: d) == .gestureBindings(thirdsExample), "the aced set text, depth and travel defaulted")
    check(parseValue("[{\"trigger\":{\"edge\":\"top\",\"fingers\":3},\"action\":{\"type\":\"mute\"}}]", for: d) == nil,
          "an edge swipe with fingers does not parse")
    let tap = "[{\"trigger\":{\"tap\":\"once\",\"fingers\":4},\"action\":{\"type\":\"keyboard-toggle\"}}]"
    check(parseValue(tap, for: d) == .gestureBindings([GestureBinding(.tap(fingers: 4), GestureAction("keyboard-toggle"))]),
          "a four-finger tap")
}

// MARK: Ace S3c: corners, system-edge and the presets, compiled against a layout

let ownerLayout = SystemLayout(dock: "left", stageManager: true, vocabulary: GestureBindings.agentTypesA9.sorted())

/// One compiled row as the ten numbers in rowKeys order.
func rowNumbers(_ row: [String: Int]) -> [Int] { GestureBindings.rowKeys.map { row[$0] ?? -1 } }

func testSystemPresetCompile() {
    let system = GestureBindings.preset(named: "system")!
    check(system.count == 9 && GestureBindings.problem(system) == nil, "system: nine gestures, valid under every layout")
    // A left Dock layout: the design's nine rows.
    let owner = GestureBindings.compile(system, ownerLayout)
    let ownerRows: [[Int]] = [
        // Id Kind Where Lo Hi Out From To Depth Travel
        [1, 1, 3, 1, 1, 1, 0, 32768, 50, 0],       // left: agent dock-toggle
        [2, 1, 4, 1, 1, 14, 0, 32768, 50, 0],      // right: the pointer to the right edge (the strip, A12)
        [3, 1, 2, 1, 1, 1, 0, 32768, 50, 0],       // bottom: agent mission-control
        [4, 1, 1, 1, 1, 1, 0, 22938, 50, 0],       // top 0..70 %: agent notification-center
        [5, 1, 1, 1, 1, 1, 22938, 32768, 50, 0],   // top 70..100 %: agent control-center
        [6, 5, 1, 1, 1, 1, 0, 0, 150, 0], [7, 5, 2, 1, 1, 1, 0, 0, 150, 0],
        [8, 5, 3, 1, 1, 1, 0, 0, 150, 0], [9, 5, 4, 1, 1, 1, 0, 0, 150, 0],
    ]
    check(owner.rows.map(rowNumbers) == ownerRows, "the left Dock layout: the nine rows of the design")
    check(owner.actions.map { GestureBindings.int($0["Id"])! } == [1, 3, 4, 5, 6, 7, 8, 9]
          && owner.actions.map { $0["Type"] as! String } == ["dock-toggle", "mission-control", "notification-center", "control-center",
                                                             "launcher", "show-desktop", "screenshot", "quick-note"],
          "the left Dock layout: the agent performs every row but the strip")
    check(owner.actions.allSatisfy { $0.count == 2 }, "the new actions carry Id and Type only")

    // Each layout: the Output and agent type of rows 1-3 (left, right, bottom); rows 4-9 never move.
    let nc = "notification-center"
    let table: [(SystemLayout, [(Int, String?)])] = [
        (SystemLayout(dock: "left", stageManager: false), [(1, "dock-toggle"), (3, nil), (1, "mission-control")]),
        (SystemLayout(dock: "left", stageManager: true), [(1, "dock-toggle"), (14, nil), (1, "mission-control")]),
        (SystemLayout(dock: "bottom", stageManager: false), [(3, nil), (3, nil), (1, "dock-toggle")]),
        (SystemLayout(dock: "bottom", stageManager: true), [(13, nil), (3, nil), (1, "dock-toggle")]),
        (SystemLayout(dock: "right", stageManager: false), [(3, nil), (1, "dock-toggle"), (1, "mission-control")]),
        (SystemLayout(dock: "right", stageManager: true), [(13, nil), (1, "dock-toggle"), (1, "mission-control")]),
    ]
    check(Set(table.map { $0.0 }) == Set(SystemLayout.all), "the six layouts")
    for (layout, sides) in table {
        let c = GestureBindings.compile(system, layout)
        let types = Dictionary(uniqueKeysWithValues: c.actions.map { (GestureBindings.int($0["Id"])!, $0["Type"] as! String) })
        check(c.rows.map { $0["Id"]! } == Array(1...9), "\(layout.title): ids 1-9")
        for (i, (out, type)) in sides.enumerated() {
            var expected = ownerRows[i]; expected[5] = out
            check(rowNumbers(c.rows[i]) == expected && types[i + 1] == type, "\(layout.title): row \(i + 1) output \(out) \(type ?? "")")
        }
        check(c.rows[3...].map(rowNumbers) == Array(ownerRows[3...]), "\(layout.title): rows 4-9 as the owner's")
        check((4...9).map { types[$0] } == ["notification-center", "control-center", "launcher", "show-desktop", "screenshot", "quick-note"],
              "\(layout.title): rows 4-9 agent actions")
        check(!types.values.contains(nc) || types.filter { $0.value == nc }.keys.sorted() == [4],
              "\(layout.title): Notification Center from a side edge is the kernel's swipe, from the top the agent")
    }
    // The default layout (no report): Dock bottom, Stage Manager off.
    check(GestureBindings.compile(system).rows == GestureBindings.compile(system, SystemLayout(dock: "bottom", stageManager: false)).rows,
          "no layout: the Dock at the bottom, Stage Manager off")
}

func testSystemEdgeBranches() {
    func follow(_ mode: String?, _ otherwise: GestureAction?) -> GestureAction {
        GestureAction(GestureBindings.systemEdge, dock: mode, otherwise: otherwise)
    }
    let right = GestureTrigger.edge("right", from: 0, to: 1000, depth: 5, travel: 0)
    // A zone whose system-edge row is the Notification Center swipe under some layouts may not have a second stage.
    let staged = [GestureBinding(right, follow("toggle", GestureAction("notification-center"))),
                  edgeBinding("right", 0, 1000, "launcher", travel: 40)]
    let p = GestureBindings.problem(staged)
    check(p?.contains("alone in its zone") == true && p?.contains("with the Dock on the left, Stage Manager off") == true,
          "a branch invalid under one layout is refused with that layout")
    check(GestureBindings.problem([GestureBinding(right, follow("toggle", GestureAction("mission-control"))),
                                   edgeBinding("right", 0, 1000, "launcher", travel: 40)]) == nil,
          "the same zone with an agent else is valid under all six")
    let badKey = GestureAction("shortcut", usage: 0x14, modifiers: ["control", "command"])
    check(GestureBindings.problem([GestureBinding(right, follow("toggle", badKey))])?.contains("lock the screen") == true,
          "the else action is validated like any action")
    check(GestureBindings.problem([GestureBinding(right, follow(nil, nil))]) != nil
          && GestureBindings.problem([GestureBinding(right, follow("hide", nil))]) != nil, "dock is toggle or reveal")
    check(GestureBindings.problem([GestureBinding(right, follow("toggle", follow("reveal", nil)))]) != nil, "no Follow macOS inside its else")
    check(GestureBindings.problem([GestureBinding(.corner("top-left", size: 15, travel: 0), follow("toggle", nil))]) != nil
          && GestureBindings.problem([GestureBinding(.swipe("up", fingers: 3), follow("reveal", nil))]) != nil,
          "Follow macOS only from an edge")
    check(GestureBindings.problem([GestureBinding(.corner("top-left", size: 15, travel: 0), GestureAction("stage-manager"))]) == nil
          && GestureBindings.problem([GestureBinding(.swipe("up", fingers: 3), GestureAction("dock"))]) == nil,
          "S3f: the pointer reveals from any trigger")
    check(GestureBindings.problem([GestureBinding(right, GestureAction("launcher", dock: "toggle"))]) != nil,
          "dock and else belong to Follow macOS only")

    // Reveal with no else: a plain drag where neither the Dock nor the strip is; ids do not move.
    let ipad = GestureBindings.preset(named: "ipad")!
    check(GestureBindings.problem(ipad) == nil, "ipad: valid under every layout")
    let bottom = GestureBindings.compile(ipad, SystemLayout(dock: "bottom", stageManager: false))
    check(bottom.rows.map { $0["Id"]! } == [1, 2, 3, 4, 5, 7, 8, 9] && bottom.rows[2]["Output"] == 12 && bottom.rows[5]["Output"] == 3,
          "ipad, Dock bottom: the bottom edge points at the bottom, no left row (id 6 left out), the right edge is the Notification Center swipe")
    let left = GestureBindings.compile(ipad, ownerLayout)
    check(left.rows.map { $0["Id"]! } == Array(1...9) && left.rows[2]["Output"] == 13 && left.rows[5]["Output"] == 13
          && left.rows[6]["Output"] == 14
          && !left.actions.contains { ["dock", "stage-manager", "dock-toggle"].contains($0["Type"] as! String) },
          "ipad, the left Dock layout: the bottom and left edges reveal the Dock on the left, the right edge the strip, all kernel pointers")
    for layout in SystemLayout.all {
        for (id, _) in GestureBindings.resolved(ipad, layout) { check((1...9).contains(id), "ids are list positions") }
        let ids = GestureBindings.compile(GestureBindings.preset(named: "system")!, layout).rows.map { $0["Id"]! }
        check(ids == Array(1...9), "system ids stable with \(layout.title)")
    }
}

func testCornersAndNewActions() {
    let json = "{\"trigger\":{\"corner\":\"bottom-left\",\"size\":15},\"action\":{\"type\":\"screenshot\"}}"
    let b = WireCoding.decode(GestureBinding.self, Data(json.utf8))
    check(b == GestureBinding(.corner("bottom-left", size: 15, travel: 0), GestureAction("screenshot")), "a corner decodes, travel 0")
    check(WireCoding.decode(GestureBinding.self, Data("{\"trigger\":{\"corner\":\"top-left\"},\"action\":{\"type\":\"launcher\"}}".utf8))?
            .trigger == .corner("top-left", size: 15, travel: 0), "size defaults to 15 mm")
    check(WireCoding.decode(GestureBinding.self, Data("{\"trigger\":{\"corner\":\"top-left\",\"fingers\":3},\"action\":{\"type\":\"mute\"}}".utf8)) == nil
          && WireCoding.decode(GestureBinding.self, Data("{\"trigger\":{\"corner\":\"top-left\",\"depth\":5},\"action\":{\"type\":\"mute\"}}".utf8)) == nil,
          "a corner has no fingers or depth")
    func corner(_ k: String, _ size: Int, _ type: String, travel: Int = 0) -> GestureBinding {
        GestureBinding(.corner(k, size: size, travel: travel), GestureAction(type))
    }
    check(GestureBindings.problem([corner("top-left", 8, "launcher")]) == nil && GestureBindings.problem([corner("top-left", 25, "launcher")]) == nil
          && GestureBindings.problem([corner("top-left", 7, "launcher")]) != nil && GestureBindings.problem([corner("top-left", 26, "launcher")]) != nil,
          "corner size 8..25 mm")
    check(GestureBindings.problem([corner("middle", 15, "launcher")]) != nil, "four corners only")
    check(GestureBindings.problem([corner("top-left", 15, "launcher"), corner("top-left", 15, "spotlight", travel: 30)]) == nil,
          "a corner takes a second stage")
    check(GestureBindings.problem([corner("top-left", 15, "launcher"), corner("top-left", 15, "spotlight", travel: 30),
                                   corner("top-left", 15, "mute", travel: 60)]) != nil, "a third corner stage refused")
    check(GestureBindings.problem([corner("top-left", 15, "launcher"), corner("top-left", 20, "spotlight", travel: 30)]) != nil,
          "one box per corner")
    check(GestureBindings.problem([corner("top-left", 15, "launcher"), corner("top-left", 15, "spotlight")]) != nil,
          "two corner stages with one travel refused")
    let c = GestureBindings.compile([corner("bottom-right", 20, "none", travel: 30), corner("top-right", 15, "notification-center")])
    check(c.rows.map(rowNumbers) == [[1, 5, 4, 1, 1, 2, 0, 0, 200, 300], [2, 5, 2, 1, 1, 1, 0, 0, 150, 0]],
          "corner rows: Kind 5, Where 1-4, Depth the box side in 0.1 mm, From/To 0, one finger; none swallows")
    check(GestureBindings.decompile(rows: c.rows, generation: 3, actions: ["Generation": 3, "Actions": c.actions])
            == [corner("bottom-right", 20, "none", travel: 30), corner("top-right", 15, "notification-center")], "corner rows read back")
    for type in GestureBindings.agentTypesA9.sorted() {
        let one = GestureBindings.compile([GestureBinding(.tap(fingers: 3), GestureAction(type))])
        check(GestureBindings.problem([GestureBinding(.tap(fingers: 3), GestureAction(type))]) == nil
              && one.rows[0]["Output"] == 1 && one.actions[0]["Type"] as? String == type, type + " is an agent row")
    }
    let strip = GestureBindings.compile([edgeBinding("left", 0, 1000, "stage-manager")], SystemLayout(dock: "bottom", stageManager: true))
    check(strip.rows[0]["Output"] == 13 && strip.actions.isEmpty, "stage-manager: the pointer to the strip's edge")
    check(GestureBindings.compile([edgeBinding("left", 0, 1000, "stage-manager")]).rows.isEmpty,
          "stage-manager while Stage Manager is off: no row")
}

func testOldListsDecode(_ root: String) {
    // The S3a stored example, as SettingsStore wrote it.
    let xml = """
    <?xml version="1.0" encoding="UTF-8"?>
    <!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
    <plist version="1.0"><dict><key>type</key><string>gesture-bindings</string><key>value</key><array>
    <dict><key>action</key><dict><key>type</key><string>launcher</string></dict>
      <key>trigger</key><dict><key>depth</key><integer>5</integer><key>edge</key><string>bottom</string>
      <key>from</key><integer>0</integer><key>to</key><integer>333</integer><key>travel</key><integer>0</integer></dict></dict>
    <dict><key>action</key><dict><key>type</key><string>dock</string></dict>
      <key>trigger</key><dict><key>depth</key><integer>5</integer><key>edge</key><string>bottom</string>
      <key>from</key><integer>333</integer><key>to</key><integer>667</integer><key>travel</key><integer>0</integer></dict></dict>
    <dict><key>action</key><dict><key>type</key><string>control-center</string></dict>
      <key>trigger</key><dict><key>depth</key><integer>5</integer><key>edge</key><string>bottom</string>
      <key>from</key><integer>667</integer><key>to</key><integer>1000</integer><key>travel</key><integer>0</integer></dict></dict>
    <dict><key>action</key><dict><key>modifiers</key><array><string>command</string></array>
      <key>type</key><string>shortcut</string><key>usage</key><integer>44</integer></dict>
      <key>trigger</key><dict><key>fingers</key><integer>3</integer><key>swipe</key><string>up</string></dict></dict>
    </array></dict></plist>
    """
    check((try? PropertyListDecoder().decode(SettingValue.self, from: Data(xml.utf8))) == .gestureBindings(thirdsExample),
          "the S3a stored list decodes unchanged")
    let file = storedSettings([gesturesID: encodedSetting(.gestureBindings(thirdsExample))])
    let (r, _) = gestureRig(root, file: file)
    check(r.engine.store.status == "ok" && r.engine.store.values[gesturesID] == .gestureBindings(thirdsExample), "and loads as stored")
    // An action without the new fields encodes as before.
    check(String(decoding: WireCoding.encode(GestureAction("shortcut", usage: 44, modifiers: ["command"])), as: UTF8.self)
          == "{\"modifiers\":[\"command\"],\"type\":\"shortcut\",\"usage\":44}", "old actions encode as before")
    // S3f: only the Dock reveal follows the layout (the pointer to the Dock's edge).
    let fallbackRows = GestureBindings.compile(thirdsExample).rows, ownerRows = GestureBindings.compile(thirdsExample, ownerLayout).rows
    check(fallbackRows[1]["Output"] == 12 && ownerRows[1]["Output"] == 13
          && fallbackRows.enumerated().allSatisfy { $0.offset == 1 || $0.element == ownerRows[$0.offset] },
          "a list without Follow macOS compiles the same under every layout but for the Dock's edge")
    let follow = GestureAction(GestureBindings.systemEdge, dock: "toggle", otherwise: GestureAction("notification-center"))
    check(String(decoding: WireCoding.encode(follow), as: UTF8.self)
          == "{\"dock\":\"toggle\",\"else\":{\"type\":\"notification-center\"},\"type\":\"system-edge\"}", "Follow macOS stores dock and else")
    check(WireCoding.decode(GestureAction.self, WireCoding.encode(follow)) == follow, "and decodes back")
}

func testPresetNames() {
    var d = Catalog.descriptor(gesturesID)!; d.unavailableReason = nil
    for name in ["system", "ipad", "trackpad", "windows"] {
        let list = GestureBindings.preset(named: name)
        check(list != nil && parseValue(name, for: d) == .gestureBindings(list!) && GestureBindings.problem(list!) == nil,
              "aced set \(name) expands the preset")
    }
    check(GestureBindings.preset(named: "trackpad") == GestureBindings.preset(windows: false)
          && GestureBindings.preset(named: "windows") == GestureBindings.preset(windows: true), "trackpad and windows as the editor's seeds")
    check(GestureBindings.presets.map { $0.id } == ["system", "trackpad", "windows", "ipad"], "four presets")
    check(parseValue("System", for: d) == nil && parseValue(" system ", for: d) == .gestureBindings(GestureBindings.preset(named: "system")!),
          "names are lower case, spaces trimmed")
}

func testSystemPresetApplied(_ root: String) {
    // aced compiles the stored system list against the layout it is given.
    let agent = FakeAgentPreferences()
    var layout = ownerLayout
    let handler = Handlers.gestureBindings(agent: { agent.service }, layout: { layout })
    let r = makeRig(root, handlers: [handler])
    let adapter = FakeBindingsAdapter(id: 0x920)
    adapter.corners = true
    r.bus.publish(adapterClass, adapter.service); r.flush()
    let system = GestureBindings.preset(named: "system")!
    guard case .success(let s) = r.engine.set(gesturesID, .gestureBindings(system), revalidate: { nil })
    else { return check(false, "the system preset was refused") }
    check(s.apply == ApplyStatus(.applied, instances: 1) && s.value == .gestureBindings(system) && s.stored,
          "applied: the live rows are the compile of the stored list")
    check(adapter.rows == GestureBindings.compile(system, ownerLayout).rows && agentTable(agent)?.actions.count == 8,
          "nine rows, eight agent actions")
    layout = SystemLayout(dock: "bottom", stageManager: false)
    check(!handler.matches!(.gestureBindings(system), adapter.service), "another layout: the live rows no longer hold the list")
    // A kernel before A8 refuses corner rows.
    let a2 = FakeBindingsAdapter(id: 0x921)
    let r2 = makeRig(root, handlers: [Handlers.gestureBindings(agent: { agent.service }, layout: { ownerLayout })])
    r2.bus.publish(adapterClass, a2.service); r2.flush()
    if case .failure(let e) = r2.engine.set(gesturesID, .gestureBindings(system), revalidate: { nil }) {
        check(e.message.contains("bad-argument") && a2.rejected == 2, "the A5 kernel refuses corner rows (at arrival and at the set)")
    } else { check(false, "corner rows accepted before A8") }
}

func runGestureBindingsTests(_ root: String) {
    testGestureCompile()
    testGestureShortcutsRefused(root)
    testGestureSet(root)
    testGestureReapplyAndLoad(root)
    testGestureParse()
    testSystemPresetCompile()
    testSystemEdgeBranches()
    testCornersAndNewActions()
    testHoldStagesAndTargets(root)
    testOldListsDecode(root)
    testPresetNames()
    testSystemPresetApplied(root)
    testLayoutReports(root)
    testLayoutReportAuthorised(root)
    testLayoutWait(root)
    testZonesAnyNumber()
    testZoneOverlapRule()
    testZonesStoredAndPresetsAsBefore(root)
    testZoneOverlapApplied(root)
}

// MARK: Ace S13 any number of zones per edge, overlap only where the edge allows it

/// The fullest table without overlap: 18 zones of 55/1000 on each edge with a short, a long and
/// a hold stage, the corners with three stages, and every multi-finger gesture. 249 gestures.
func fullestTable() -> [GestureBinding] {
    var list: [GestureBinding] = []
    for e in GestureBindings.edges {
        for i in 0..<18 {
            list.append(edgeBinding(e, i * 55, i * 55 + 55, "launcher"))
            list.append(edgeBinding(e, i * 55, i * 55 + 55, "mission-control", travel: 40))
            list.append(GestureBinding(.edge(e, from: i * 55, to: i * 55 + 55, depth: 5, travel: 15), GestureAction("mute"), hold: 300))
        }
    }
    for k in GestureBindings.corners {
        list.append(GestureBinding(.corner(k, size: 15, travel: 0), GestureAction("launcher")))
        list.append(GestureBinding(.corner(k, size: 15, travel: 40), GestureAction("mute")))
        list.append(GestureBinding(.corner(k, size: 15, travel: 15), GestureAction("spotlight"), hold: 300))
    }
    for n in GestureBindings.fingerCounts {
        list += GestureBindings.swipeDirections.map { GestureBinding(.swipe($0, fingers: n), GestureAction("mute")) }
        list += GestureBindings.pinchDirections.map { GestureBinding(.pinch($0, fingers: n), GestureAction("mute")) }
        list.append(GestureBinding(.tap(fingers: n), GestureAction("mute")))
    }
    return list
}

func testZonesAnyNumber() {
    let min = GestureBindings.minZonePermille
    check(min == 55 && (0...(1000 - min)).allSatisfy { GestureBindings.problem([edgeBinding("left", $0, $0 + min, "launcher")]) == nil }
          && (0...(1001 - min)).allSatisfy { GestureBindings.problem([edgeBinding("left", $0, $0 + min - 1, "launcher")])?.contains("10 mm") == true },
          "the shortest zone is 55/1000 of an edge wherever it lies, and 54/1000 never is one")
    for e in GestureBindings.edges {
        let zones = (0..<18).map { edgeBinding(e, $0 * min, $0 * min + min, "launcher") }
        check(GestureBindings.problem(zones) == nil && GestureBindings.zones(zones, edge: e).count == 18, "18 zones on the \(e) edge")
    }
    var table = fullestTable()
    check(table.count == 249 && GestureBindings.problem(table) == nil, "the fullest table without overlap is 249 gestures and valid")
    let (rows, actions) = GestureBindings.compile(table)
    check(rows.count == 249 && rows.last?["Id"] == 249 && actions.count == 249, "and compiles to 249 rows, ids 1...249")
    // Six more zones lie over others: 255, with the top edge allowing overlap; one more is too many.
    table += (0..<6).map { edgeBinding("top", $0 * 150 + 5, $0 * 150 + 65, "spotlight") }
    check(GestureBindings.problem(table)?.contains("overlap") == true && GestureBindings.problem(table, overlap: ["top"]) == nil
          && GestureBindings.compile(table).rows.last?["Id"] == 255, "255 gestures with overlap allowed on the top edge")
    check(GestureBindings.problem(table + [edgeBinding("top", 900, 1000, "mute")], overlap: ["top"])?.contains("too many") == true
          && Catalog.descriptor(gesturesID)!.kind.validate(.gestureBindings(table + [edgeBinding("top", 900, 1000, "mute")], overlap: ["top"]))?
            .contains("too many") == true, "256 gestures are too many")
}

func testZoneOverlapRule() {
    let over = [edgeBinding("top", 0, 1000, "launcher"), edgeBinding("top", 300, 500, "mission-control"),
                edgeBinding("bottom", 0, 500, "dock"), edgeBinding("bottom", 500, 1000, "mute")]
    check(GestureBindings.problem(over) == "zones overlap on the top edge"
          && GestureBindings.problem(over, overlap: ["bottom"]) == "zones overlap on the top edge"
          && GestureBindings.problem(over, overlap: ["bottom", "left", "right"]) != nil
          && GestureBindings.problem(over, overlap: ["top"]) == nil && GestureBindings.problem(over, overlap: GestureBindings.edges) == nil,
          "zones overlap only on an edge that allows it")
    check(GestureBindings.problem(over, overlap: ["top", "top"]) != nil && GestureBindings.problem(over, overlap: ["side"]) != nil
          && GestureBindings.problem(over, overlap: ["left", "top"]) != nil, "the overlap edges: edges, once each, in order")
    check(GestureBindings.overlapMask(["top", "left"]) == 5 && GestureBindings.overlapEdges(5) == ["top", "left"]
          && GestureBindings.overlapEdges(15) == GestureBindings.edges && GestureBindings.overlapMask([]) == 0
          && (0...15).allSatisfy { GestureBindings.overlapMask(GestureBindings.overlapEdges($0)) == $0 }, "the mask is bit Where-1")
    check(GestureBindings.overlapping(over, edge: "top").map { [$0.from, $0.to] } == [[0, 1000], [300, 500]]
          && GestureBindings.overlapping(over, edge: "bottom").isEmpty, "the zones that lie over another")
    // The stages of one zone are one zone, not an overlap.
    check(GestureBindings.problem([edgeBinding("top", 0, 500, "launcher"), edgeBinding("top", 0, 500, "mute", travel: 40)]) == nil,
          "two stages of one zone do not overlap")

    // The rule, with the vectors of the kernel's EdgeZonesTests.cpp shorterZoneThenListOrder (units along the top edge).
    func row(_ id: Int, _ place: Int, _ from: Int, _ to: Int, travel: Int = 0, depth: Int = 50) -> [String: Int] {
        ["Id": id, "Kind": 1, "Where": place, "FingersLo": 1, "FingersHi": 1, "Output": 1, "From": from, "To": to, "Depth": depth, "Travel": travel]
    }
    let rows = [row(1, 1, 0, 32768), row(2, 1, 8000, 16000), row(3, 1, 10000, 12000), row(4, 1, 14000, 20000),
                row(5, 1, 20000, 26000), row(6, 1, 23000, 29000)]
    let along = [0, 7999, 8000, 9999, 10000, 11999, 12000, 13999, 14000, 15999, 16000, 19999, 20000, 22999, 23000, 25999,
                 26000, 28999, 29000, 32767]
    let want = [1, 1, 2, 2, 3, 3, 2, 2, 4, 4, 4, 4, 5, 5, 5, 5, 6, 6, 1, 1]
    check(along.map { GestureBindings.takingRow(rows, edge: "top", x: $0, y: 100) ?? 0 } == want,
          "the shorter zone takes the swipe; of two as long, the one listed first")
    check(along.map { GestureBindings.takingRow(rows.reversed(), edge: "top", x: $0, y: 100) ?? 0 }
            == zip(along, want).map { (23000..<26000).contains($0) ? 6 : $1 }, "listed the other way round, only the tie changes")
    let side = [row(1, 3, 0, 32768), row(2, 3, 12000, 20000)]
    check([11999, 12000, 19999, 20000].map { GestureBindings.takingRow(side, edge: "left", x: 100, y: $0) ?? 0 } == [1, 2, 2, 1],
          "the same along a side edge")
    // The zone, then its stages (theZoneThenItsStages): the short zone's only stage has more travel than the long zone's.
    let stages = [row(1, 2, 0, 32768), row(2, 2, 0, 32768, travel: 200), row(3, 2, 10000, 14000, travel: 300),
                  row(4, 2, 20000, 24000), row(5, 2, 20000, 24000, travel: 400)]
    check([12000, 5000, 22000].map { GestureBindings.takingRow(stages, edge: "bottom", x: $0, y: 32667) ?? 0 } == [3, 1, 4],
          "the zone is chosen first, then its stage with the least travel")
    // A zone holds the start only inside its own band (bandAndModeDecideBeforeLength): 2 mm over 20 mm.
    let bands = [row(1, 1, 0, 32768, depth: 200), row(2, 1, 10000, 14000, depth: 20)]
    let at5mm = 5000 * 32768 / GestureBindings.shortEdgeUm
    check(GestureBindings.takingRow(bands, edge: "top", x: 12000, y: 100) == 2
          && GestureBindings.takingRow(bands, edge: "top", x: 12000, y: at5mm) == 1
          && GestureBindings.takingRow(bands, edge: "top", x: 12000, y: 20000) == nil, "the band decides before the length")
    var hold = row(7, 1, 0, 32768, travel: 0); hold["Hold"] = 30
    check(GestureBindings.takingRow([hold], edge: "top", x: 5, y: 5) == nil && GestureBindings.takingRow(rows, edge: "bottom", x: 5, y: 32760) == nil,
          "a hold stage does not start a zone, and another edge's rows do not count")
}

/// The rule before of the edge's travel rows whose stretch holds the start, the one with the least travel.
func rowBefore972(_ rows: [[String: Int]], place: Int, along: Int) -> Int? {
    rows.filter { $0["Kind"] == 1 && $0["Where"] == place && $0["Hold"] == nil && $0["From"]! <= along && along < $0["To"]! }
        .min { $0["Travel"]! < $1["Travel"]! }?["Id"]
}

func testZonesStoredAndPresetsAsBefore(_ root: String) {
    // A value without overlap is stored and sent as before: the same keys, the same bytes.
    let value = SettingValue.gestureBindings(edgeThirds)
    let text = String(decoding: WireCoding.encode(value), as: UTF8.self)
    check(text.hasPrefix("{\"type\":\"gesture-bindings\",\"value\":[{") && !text.contains("overlap"), "no overlap key without an edge")
    check(WireCoding.decode(SettingValue.self, Data(text.utf8)) == value, "and it decodes to the same list, no edge allowing overlap")
    check((encodedSetting(value) as? [String: Any])?.keys.sorted() == ["type", "value"], "the settings file's entry has type and value only")
    let over = SettingValue.gestureBindings(edgeThirds, overlap: ["bottom", "left"])
    check(WireCoding.decode(SettingValue.self, WireCoding.encode(over)) == over && over != value
          && (encodedSetting(over) as? [String: Any])?["overlap"] as? [String] == ["bottom", "left"]
          && over.description == "3 gesture(s), zones may overlap on bottom, left" && value.description == "3 gesture(s)",
          "the edges that allow overlap are stored beside the list")
    // A file written before loads, validates and is applied with the two keys it always had.
    let file = storedSettings([gesturesID: encodedSetting(value)])
    let (r, _) = gestureRig(root, file: file)
    let adapter = FakeBindingsAdapter(id: 0x972)
    r.bus.publish(adapterClass, adapter.service); r.flush()
    check(r.engine.store.values[gesturesID] == value && r.state(gesturesID).apply.state == .applied
          && adapter.service.writes.last?.keys.sorted() == ["TouchBindings", "TouchBindingsGeneration"]
          && adapter.rows == GestureBindings.compile(edgeThirds).rows, "a stored list from before is applied as before")

    // Every preset under every layout: valid with no edge allowing overlap, and each start along
    // each edge goes to the row it went to before.
    for preset in GestureBindings.presets {
        let list = GestureBindings.preset(named: preset.id)!
        check(GestureBindings.problem(list) == nil && GestureBindings.edges.allSatisfy { GestureBindings.overlapping(list, edge: $0).isEmpty },
              "\(preset.id): valid, no zone over another")
        for layout in SystemLayout.all {
            let rows = GestureBindings.compile(list, layout).rows
            var same = true
            for (i, e) in GestureBindings.edges.enumerated() {
                for along in stride(from: 0, through: 32767, by: 61) + [22937, 22938, 26213, 26214, 32767] {
                    let x = e == "left" ? 50 : e == "right" ? 32717 : along, y = e == "top" ? 50 : e == "bottom" ? 32717 : along
                    same = same && GestureBindings.takingRow(rows, edge: e, x: x, y: y) == rowBefore972(rows, place: i + 1, along: along)
                }
            }
            check(same, "\(preset.id) with \(layout.title): every start goes to the row it went to before")
        }
    }
}

func testZoneOverlapApplied(_ root: String) {
    let (r, agent) = gestureRig(root)
    let adapter = FakeBindingsAdapter(id: 0x973)
    r.bus.publish(adapterClass, adapter.service); r.flush()
    let over = [edgeBinding("top", 0, 1000, "launcher"), edgeBinding("top", 300, 500, "mission-control"),
                edgeBinding("top", 400, 600, "control-center")]
    // Without the edge's leave: refused by the limits, nothing written.
    let writes = adapter.service.writeCount
    if case .failure(let e) = r.engine.set(gesturesID, .gestureBindings(over), revalidate: { nil }) {
        check(e.code == .invalidValue && e.message.contains("zones overlap on the top edge") && adapter.service.writeCount == writes,
              "overlapping zones are refused before anything is written")
    } else { check(false, "overlapping zones were taken without the edge allowing it") }
    // With it: the mask goes beside the rows, the value reads back with the edge.
    guard case .success(let s) = r.engine.set(gesturesID, .gestureBindings(over, overlap: ["top"]), revalidate: { nil })
    else { return check(false, "overlap on an edge that allows it refused") }
    let write = adapter.service.writes.last ?? [:]
    check(write.count == 3 && GestureBindings.int(write["TouchBindingsOverlap"]) == 1, "TouchBindingsOverlap 1 (top) as the third key")
    check(s.apply == ApplyStatus(.applied, instances: 1) && s.value == .gestureBindings(over, overlap: ["top"]) && s.stored
          && r.engine.store.values[gesturesID] == .gestureBindings(over, overlap: ["top"]), "applied, read back with its edge, stored")
    check(agentTable(agent)?.actions.count == 3 && adapter.rows.count == 3, "three zones, three rows, three actions")
    // Three zones of one edge, each its own row: the driver's rule on the compiled rows.
    check([100, 350, 450, 550, 700].map { GestureBindings.takingRow(adapter.rows, edge: "top", x: $0 * 32768 / 1000, y: 50) ?? 0 } == [1, 2, 2, 3, 1],
          "each start goes to its zone: the shorter one, then the one listed first")
    // Back to a table without overlap: two keys again, and the live mask clears.
    guard case .success(let plain) = r.engine.set(gesturesID, .gestureBindings(edgeThirds), revalidate: { nil })
    else { return check(false, "edge thirds refused after an overlap table") }
    check(adapter.service.writes.last?.count == 2 && plain.value == .gestureBindings(edgeThirds)
          && GestureBindings.int(adapter.service.property("TouchBindingsOverlap")) == 0, "a table without overlap is written with two keys")
    // A touch driver before takes neither the third key nor a fifth zone's worth of rows: refused, the table kept.
    adapter.zones972 = false
    if case .failure(let e) = r.engine.set(gesturesID, .gestureBindings(over, overlap: ["top"]), revalidate: { nil }) {
        check(e.code == .refused && r.engine.store.values[gesturesID] == .gestureBindings(edgeThirds)
              && adapter.rows == GestureBindings.compile(edgeThirds).rows, "a driver before refuses overlap; the table stays")
    } else { check(false, "a driver before took an overlap table") }
}

// MARK: the touch driver appears before the session has reported a layout

/// At boot with no layout stored the adapter appears about 35 s before the touch
/// agent starts at login and reports one: the system preset (corners to screenshot
/// and quick-note, types the vocabulary must list) waits on the adapter instead of
/// being refused, and the first report writes it once.
func testLayoutWait(_ root: String) {
    let system = GestureBindings.preset(named: "system")!
    let (r, agent, adapter) = layoutRig(root)
    r.bus.publish(adapterClass, adapter.service); r.flush()
    var s = r.state(gesturesID)
    check(s.apply == ApplyStatus(.pending, instances: 1, detail: "nothing stored: the system preset; " + Engine.awaitingLayoutDetail)
          && adapter.service.writeCount == 0 && agent.service.writeCount == 0 && r.scheduler.delays.isEmpty,
          "the adapter before any layout: waiting, nothing written, no retry timer")
    // The first report, equal to an earlier boot's (nothing stored): written once, applied.
    check(r.engine.reportLayout(ownerLayout, revalidate: { nil }) == nil, "the agent's first report")
    s = r.state(gesturesID)
    check(adapter.service.writeCount == 1 && adapter.rows == GestureBindings.compile(system, ownerLayout).rows
          && adapter.generation == 1 && agentTable(agent)?.generation == 1 && s.apply.state == .applied,
          "the first report writes the waiting table once")
    // The same report again and the adapter publishing again: nothing waits, nothing more is written.
    _ = r.engine.reportLayout(ownerLayout, revalidate: { nil })
    check(adapter.service.writeCount == 1, "a repeated report writes nothing")
    let second = FakeBindingsAdapter(id: 0x931); second.multiFinger = true; second.corners = true
    r.bus.publish(adapterClass, second.service); r.flush()
    check(second.service.writeCount == 1 && second.rows == adapter.rows && adapter.service.writeCount == 1,
          "an adapter after the report is written at once, the first one is not rewritten")

    // The adapter not ready when the report comes: retried 1 s later, then held.
    let (r2, _, busy) = layoutRig(root)
    busy.ready = false
    r2.bus.publish(adapterClass, busy.service); r2.flush()
    _ = r2.engine.reportLayout(ownerLayout, revalidate: { nil })
    check(busy.service.writeCount == 1 && r2.scheduler.delays == [1] && r2.state(gesturesID).apply.state == .pending,
          "not ready at the report: one attempt, a retry after 1 s")
    busy.ready = true
    r2.scheduler.runDue(on: r2.engine.queue)
    check(busy.service.writeCount == 2 && busy.rows == GestureBindings.compile(system, ownerLayout).rows
          && r2.scheduler.delays.isEmpty && r2.state(gesturesID).apply.state == .applied, "the retry is taken, no further retry")

    // The adapter leaves while it waits: the report writes nothing and nothing waits any more.
    let (r3, agent3, gone) = layoutRig(root)
    r3.bus.publish(adapterClass, gone.service); r3.flush()
    r3.bus.terminate(adapterClass, gone.service.registryID); r3.flush()
    _ = r3.engine.reportLayout(ownerLayout, revalidate: { nil })
    check(gone.service.writeCount == 0 && agent3.service.writeCount == 0 && r3.state(gesturesID).apply.state != .pending,
          "a departed adapter is not written at the report")

    // A table without vocabulary types does not wait: written at arrival under the fallback layout.
    let file = storedSettings([gesturesID: encodedSetting(.gestureBindings(edgeThirds))])
    let (r4, _, plain) = layoutRig(root, file: file)
    r4.bus.publish(adapterClass, plain.service); r4.flush()
    check(plain.service.writeCount == 1 && r4.state(gesturesID).apply.state == .applied, "kernel-only rows: written at arrival")

    // No touch agent installed: nothing will report, so the table is refused at once, not left waiting.
    let r5 = makeRig(root, handlers: [Handlers.gestureBindings(agent: { nil })])
    let lone = FakeBindingsAdapter(id: 0x932); lone.multiFinger = true; lone.corners = true
    r5.bus.publish(adapterClass, lone.service); r5.flush()
    check(r5.state(gesturesID).apply.state == .refused && lone.service.writeCount == 0, "no agent: unsupported, not waiting")
}

// MARK: Ace S3d: the layout report

/// A rig whose gesture handler follows the engine's layout, with an A8 adapter present.
func layoutRig(_ root: String, file: Data? = nil, path: String? = nil) -> (Rig, FakeAgentPreferences, FakeBindingsAdapter) {
    let agent = FakeAgentPreferences()
    let handler = Handlers.gestureBindings(agent: { agent.service })
    let r: Rig
    if let path {
        let bus = FakeBus(), scheduler = FakeScheduler()
        let engine = Engine(storePath: path, bus: bus, scheduler: scheduler, handlers: [handler])
        engine.start()
        r = Rig(engine: engine, bus: bus, scheduler: scheduler, path: path)
    } else { r = makeRig(root, file: file, handlers: [handler]) }
    let adapter = FakeBindingsAdapter(id: 0x930)
    adapter.multiFinger = true; adapter.corners = true
    return (r, agent, adapter)
}

func testLayoutReports(_ root: String) {
    let system = GestureBindings.preset(named: "system")!
    let bottom = SystemLayout(dock: "bottom", stageManager: false, vocabulary: ownerLayout.vocabulary)
    // Nothing stored and no report: the system preset waits for the first report, nothing written.
    let (r, agent, adapter) = layoutRig(root)
    check(r.engine.snapshot().layout == .fallback, "no report and none stored: the Dock at the bottom, Stage Manager off")
    r.bus.publish(adapterClass, adapter.service); r.flush()
    check(r.state(gesturesID).apply.state == .pending && adapter.service.writeCount == 0, "no layout yet: waiting, nothing written")

    // The layout report: the system preset applies, row for row.
    check(r.engine.reportLayout(ownerLayout, revalidate: { nil }) == nil, "the left Dock layout is taken")
    let s = r.state(gesturesID)
    check(adapter.rows == GestureBindings.compile(system, ownerLayout).rows && adapter.generation == 1 && agentTable(agent)?.generation == 1,
          "nothing stored applies the system preset: the nine rows of the left Dock layout, generation 1")
    check(s.apply == ApplyStatus(.applied, instances: 1, detail: "nothing stored: the system preset") && !s.stored
          && s.value == .gestureBindings(system), "applied, not stored, the value is the symbolic list")
    check(r.engine.snapshot().layout == ownerLayout && r.engine.store.layout == ownerLayout, "the report is the last-known layout")

    // Auto-hide alone, or the same report again: the compile does not change, nothing is written.
    let writes = adapter.service.writeCount
    var hidden = ownerLayout; hidden.dockAutohide = true
    check(r.engine.reportLayout(hidden, revalidate: { nil }) == nil && r.engine.reportLayout(hidden, revalidate: { nil }) == nil,
          "an auto-hide change is taken")
    check(adapter.service.writeCount == writes && adapter.generation == 1 && agentTable(agent)?.generation == 1,
          "an unchanged compile writes nothing (a Dock toggle bumps no generation)")

    // The Dock moves to the bottom: one write, the next generation.
    check(r.engine.reportLayout(bottom, revalidate: { nil }) == nil, "the Dock at the bottom")
    check(adapter.service.writeCount == writes + 1 && adapter.generation == 2 && agentTable(agent)?.generation == 2,
          "a changed compile bumps the generation once")
    check(adapter.rows[0]["Output"] == 3 && adapter.rows[1]["Output"] == 3 && adapter.rows[2]["Output"] == 1
          && agentTable(agent)?.actions.first { GestureBindings.int($0["Id"]) == 3 }?["Type"] as? String == "dock-toggle",
          "row 3 is the Dock toggle, rows 1 and 2 the Notification Center swipe")
    check(r.state(gesturesID).apply.state == .applied, "applied under the new layout")

    // A stored list follows the layout too; one without system-edge rows is not rewritten.
    guard case .success = r.engine.set(gesturesID, .gestureBindings(edgeThirds), revalidate: { nil })
    else { return check(false, "edge thirds refused") }
    let w2 = adapter.service.writeCount
    _ = r.engine.reportLayout(ownerLayout, revalidate: { nil })
    check(adapter.service.writeCount == w2, "a list that does not follow the layout is not rewritten")

    // Invalid reports change nothing.
    check(r.engine.reportLayout(SystemLayout(dock: "top", stageManager: false), revalidate: { nil })?.code == .invalidValue
          && r.engine.reportLayout(SystemLayout(dock: "left", stageManager: true, hotCorners: ["middle": 2]), revalidate: { nil })?.code == .invalidValue,
          "the Dock at the top and an unknown corner are refused")
    check(r.engine.reportLayout(bottom, revalidate: { WireError(.denied, "not the console user") })?.code == .denied
          && r.engine.snapshot().layout == ownerLayout, "a denied report is not taken")

    // A restart keeps the last-known layout and compiles against it when the adapter appears.
    guard case .success = r.engine.set(gesturesID, .gestureBindings(system), revalidate: { nil })
    else { return check(false, "system refused") }
    let (r2, agent2, a2) = layoutRig(root, path: r.path)
    check(r2.engine.store.status == "ok" && r2.engine.snapshot().layout == ownerLayout, "the last-known layout survives a restart")
    r2.bus.publish(adapterClass, a2.service); r2.flush()
    check(a2.rows == GestureBindings.compile(system, ownerLayout).rows && r2.state(gesturesID).apply.state == .applied,
          "applied on arrival under the last-known layout")

    // An agent that reports no vocabulary: the new action types are unsupported; the kernel keeps its table.
    var old = ownerLayout; old.vocabulary = nil; old.dock = "bottom"
    let w3 = a2.service.writeCount
    check(r2.engine.reportLayout(old, revalidate: { nil }) == nil, "a report without a vocabulary is taken")
    check(a2.service.writeCount == w3 && r2.state(gesturesID).apply.state == .refused
          && r2.state(gesturesID).apply.detail?.contains("unsupported") == true, "no vocabulary gives unsupported")
    check(r2.engine.reportLayout(bottom, revalidate: { nil }) == nil && a2.service.writeCount == w3 + 1
          && a2.rows == GestureBindings.compile(system, bottom).rows && r2.state(gesturesID).apply.state == .applied,
          "the vocabulary back: applied")
    // A list of A7 types only needs no vocabulary.
    guard case .success = r2.engine.set(gesturesID, .gestureBindings(GestureBindings.preset(named: "trackpad")!), revalidate: { nil })
    else { return check(false, "trackpad refused") }
    check(r2.engine.reportLayout(old, revalidate: { nil }) == nil && r2.state(gesturesID).apply.state == .applied,
          "the trackpad preset with an old agent")
    // field-mark is an agent action written only to an agent whose vocabulary lists it.
    var marking = GestureBindings.preset(named: "trackpad")!
    marking[0].action = GestureAction("field-mark")
    check(GestureBindings.problem(marking) == nil, "field-mark is an action a gesture may take")
    let w4 = a2.service.writeCount
    var refusedMark = false
    if case .failure = r2.engine.set(gesturesID, .gestureBindings(marking), revalidate: { nil }) { refusedMark = true }
    check(refusedMark && a2.service.writeCount == w4, "field-mark with an agent that reports no vocabulary: refused, nothing written")
    var current = ownerLayout; current.vocabulary = (ownerLayout.vocabulary ?? []) + ["field-mark"]
    check(r2.engine.reportLayout(current, revalidate: { nil }) == nil, "a vocabulary with field-mark is taken")
    guard case .success = r2.engine.set(gesturesID, .gestureBindings(marking), revalidate: { nil })
    else { return check(false, "field-mark refused with its vocabulary") }
    check(agentTable(agent2)?.actions.contains { $0["Type"] as? String == "field-mark" } == true,
          "the agent's table carries field-mark")
    // Ace S12 ace-panel likewise: refused for an agent that does not list it, written for one that does.
    var paneling = GestureBindings.preset(named: "trackpad")!
    paneling[0].action = GestureAction(GestureBindings.acePanel)
    var refusedPanel = false
    if case .failure = r2.engine.set(gesturesID, .gestureBindings(paneling), revalidate: { nil }) { refusedPanel = true }
    check(GestureBindings.problem(paneling) == nil && refusedPanel, "ace-panel with an agent that does not list it: refused")
    current.vocabulary = (current.vocabulary ?? []) + [GestureBindings.acePanel]
    check(r2.engine.reportLayout(current, revalidate: { nil }) == nil, "a vocabulary with ace-panel is taken")
    guard case .success = r2.engine.set(gesturesID, .gestureBindings(paneling), revalidate: { nil })
    else { return check(false, "ace-panel refused with its vocabulary") }
    check(agentTable(agent2)?.actions.contains { $0["Type"] as? String == GestureBindings.acePanel } == true,
          "the agent's table carries ace-panel")

    // An older file without Layout loads with none.
    let (r3, _, _) = layoutRig(root, file: storedSettings([gesturesID: encodedSetting(.gestureBindings(edgeThirds))]))
    check(r3.engine.store.status == "ok" && r3.engine.store.layout == nil && r3.engine.snapshot().layout == .fallback,
          "a file without Layout: the fallback")
}

func testLayoutReportAuthorised(_ root: String) {
    let me = getuid()
    let console = FakeConsole(me)
    let (r, _, adapter) = layoutRig(root)
    r.bus.publish(adapterClass, adapter.service); r.flush()
    let listener = AceServer.anonymousListener()
    let server = AceServer(engine: r.engine, authorizer: Authorizer(console: console), listener: listener)
    server.start()
    defer { server.stop() }
    let endpoint = xpc_endpoint_create(listener)
    let client = AceClient(endpoint: endpoint, expectedServerUid: me)
    guard case .success(let reply) = client.sendSync(Request(op: .layout, layout: ownerLayout))
    else { return check(false, "the console user's report over XPC") }
    check(reply == Reply() && r.engine.snapshot().layout == ownerLayout && adapter.generation == 1, "the console user's report is taken")
    guard case .success(let snap) = client.sendSync(Request(op: .snapshot)) else { return check(false, "snapshot") }
    check(snap.snapshot?.layout == ownerLayout, "the snapshot carries the layout")
    check(String(decoding: WireCoding.encode(Request(op: .layout, layout: SystemLayout(dock: "left", stageManager: true))), as: UTF8.self)
          == "{\"layout\":{\"dock\":\"left\",\"dockAutohide\":false,\"stageManager\":true,\"stripAutoHide\":false},\"op\":\"layout\",\"version\":1}",
          "the wire form of a report")
    console.set(me + 1)
    let other = AceClient(endpoint: endpoint, expectedServerUid: me)
    if case .failure(let e) = other.sendSync(Request(op: .layout, layout: SystemLayout(dock: "bottom", stageManager: false))) {
        check(e.code == .denied, "a report from a uid that is not the console user is refused")
    } else { check(false, "a report from another uid was taken") }
    check(r.engine.snapshot().layout == ownerLayout && adapter.generation == 1, "a refused report changes nothing")
    check(Authorizer(console: FakeConsole(501)).checkConsole(peerUid: 0)?.code == .denied
          && Authorizer(console: FakeConsole(nil)).checkConsole(peerUid: 501)?.code == .noConsole
          && Authorizer(console: FakeConsole(501)).checkConsole(peerUid: 501) == nil, "root may not report the console user's layout")
}

// Ace S3f: hold stages (Touch A11), the pointer targets (A12) and hot-corner.
func testHoldStagesAndTargets(_ root: String) {
    let holdJSON = "{\"action\":{\"type\":\"mission-control\"},\"trigger\":{\"depth\":5,\"edge\":\"bottom\",\"from\":0,\"hold\":300,\"to\":1000,\"travel\":15}}"
    let hold = GestureBinding(.edge("bottom", from: 0, to: 1000, depth: 5, travel: 15), GestureAction("mission-control"), hold: 300)
    check(WireCoding.decode(GestureBinding.self, Data(holdJSON.utf8)) == hold, "a hold stage decodes from its trigger")
    check(String(decoding: WireCoding.encode(hold), as: UTF8.self) == holdJSON, "and encodes the hold in its trigger")
    check(!String(decoding: WireCoding.encode(edgeBinding("bottom", 0, 1000, "dock")), as: UTF8.self).contains("hold"),
          "a travel stage encodes no hold")
    check(WireCoding.decode(GestureBinding.self, Data("{\"trigger\":{\"swipe\":\"up\",\"fingers\":3,\"hold\":300},\"action\":{\"type\":\"mute\"}}".utf8)) == nil,
          "a multi-finger gesture has no hold")
    let ipad = GestureBindings.preset(named: "ipad")!
    let plist = try! PropertyListEncoder().encode(SettingValue.gestureBindings(ipad))
    check((try? PropertyListDecoder().decode(SettingValue.self, from: plist)) == .gestureBindings(ipad), "the ipad list round-trips as a plist")

    func h(_ travel: Int, _ ms: Int, _ type: String = "mission-control") -> GestureBinding {
        GestureBinding(.edge("bottom", from: 0, to: 1000, depth: 5, travel: travel), GestureAction(type), hold: ms)
    }
    let short = edgeBinding("bottom", 0, 1000, "dock"), long = edgeBinding("bottom", 0, 1000, "launcher", travel: 60)
    check(GestureBindings.problem([short, h(15, 300), long]) == nil, "short, hold and long stages in one zone")
    check(GestureBindings.problem([short, h(15, 200)]) == nil && GestureBindings.problem([short, h(15, 1000)]) == nil,
          "hold 200 and 1000 ms")
    for (ms, what) in [(190, "under 200 ms"), (1010, "over 1000 ms"), (305, "off the 10 ms step")] {
        check(GestureBindings.problem([short, h(15, ms)])?.contains("hold") == true, "a hold " + what + " is refused")
    }
    check(GestureBindings.problem([h(15, 300)])?.contains("without a swipe stage") == true, "a hold alone is refused")
    check(GestureBindings.problem([short, h(15, 300), h(20, 400)])?.contains("more than one hold") == true, "two holds refused")
    check(GestureBindings.problem([short, h(60, 300), long])?.contains("as far as the longest") == true,
          "a hold as far as the long stage is refused")
    check(GestureBindings.problem([short, h(0, 300)]) == nil, "a hold at the start beside a short stage")
    check(GestureBindings.problem([short, edgeBinding("bottom", 0, 1000, "launcher", travel: 40), h(15, 300), long]) != nil,
          "three travel stages still refused")
    check(GestureBindings.problem([GestureBinding(.corner("top-left", size: 15, travel: 0), GestureAction("launcher")),
                                   GestureBinding(.corner("top-left", size: 15, travel: 20), GestureAction("spotlight"), hold: 400)]) == nil,
          "a corner takes a hold stage")
    check(GestureBindings.problem([edgeBinding("left", 0, 1000, "notification-center"),
                                   GestureBinding(.edge("left", from: 0, to: 1000, depth: 5, travel: 20), GestureAction("launcher"), hold: 300)])?
            .contains("alone in its zone") == true, "the finger-following Notification Center swipe takes no hold beside it")

    // ipad under all six layouts: the bottom zone is the Dock reveal, Mission Control after 15 mm + 300 ms, the launcher at 60 mm.
    check(GestureBindings.problem(ipad) == nil && ipad.count == 9, "ipad: nine gestures, valid under every layout")
    for layout in SystemLayout.all {
        let c = GestureBindings.compile(ipad, layout)
        let target = 11 + GestureBindings.edges.firstIndex(of: layout.dock)!
        check(c.rows[2]["Id"] == 3 && c.rows[2]["Output"] == target && c.rows[2].count == 10,
              "\(layout.title): row 3 points at the Dock's edge")
        check(c.rows[3] == ["Id": 4, "Kind": 1, "Where": 2, "FingersLo": 1, "FingersHi": 1, "Output": 1, "From": 0, "To": 32768,
                            "Depth": 50, "Travel": 150, "Hold": 30], "\(layout.title): row 4 the hold stage, Hold 30")
        check(c.rows[4]["Travel"] == 600 && c.rows[4]["Output"] == 1 && c.rows[4]["Hold"] == nil, "\(layout.title): row 5 the launcher")
        let types = Dictionary(uniqueKeysWithValues: c.actions.map { (GestureBindings.int($0["Id"])!, $0["Type"] as! String) })
        check(types[4] == "mission-control" && types[5] == "launcher" && types[3] == nil, "\(layout.title): the agent performs 4 and 5")
        check(GestureBindings.expected(ipad, layout).map { $0[3].hold } == 300, "\(layout.title): the hold reads back")
    }

    // The reveals from any trigger, and hot-corner.
    for dock in SystemLayout.dockEdges {
        let c = GestureBindings.compile([GestureBinding(.swipe("up", fingers: 4), GestureAction("dock"))], SystemLayout(dock: dock, stageManager: false))
        check(c.rows[0]["Output"] == 11 + GestureBindings.edges.firstIndex(of: dock)! && c.actions.isEmpty,
              "four fingers up: the pointer to the Dock on the \(dock)")
    }
    let strip = GestureBindings.compile([GestureBinding(.corner("top-right", size: 15, travel: 0), GestureAction("stage-manager"))], ownerLayout)
    check(strip.rows[0]["Output"] == 14, "a corner reveals the strip on the right")
    let corners = GestureBindings.corners.map { GestureBinding(.tap(fingers: 3 + GestureBindings.corners.firstIndex(of: $0)! % 3),
                                                               GestureAction("hot-corner", corner: $0)) }
    check(GestureBindings.problem(Array(corners.prefix(3))) == nil
          && GestureBindings.compile(Array(corners.prefix(3))).rows.map { $0["Output"]! } == [15, 16, 17],
          "hot-corner: outputs 15-18 in corner order")
    let br = GestureBinding(.corner("bottom-right", size: 15, travel: 0), GestureAction("hot-corner", corner: "bottom-right"))
    check(GestureBindings.compile([br]).rows[0]["Output"] == 18
          && GestureBindings.decompile(rows: GestureBindings.compile([br]).rows, generation: 1, actions: nil) == [br],
          "hot-corner reads back from output 18")
    check(GestureBindings.problem([GestureBinding(.tap(fingers: 3), GestureAction("hot-corner"))]) != nil
          && GestureBindings.problem([GestureBinding(.tap(fingers: 3), GestureAction("hot-corner", corner: "middle"))]) != nil
          && GestureBindings.problem([GestureBinding(.tap(fingers: 3), GestureAction("mute", corner: "top-left"))]) != nil,
          "hot-corner needs one of the four corners; no other type takes one")
    let locked = SystemLayout(dock: "bottom", stageManager: false, hotCorners: ["bottom-right": 13])
    check(GestureBindings.compile([br], locked).rows.isEmpty && GestureBindings.layoutProblem([br], locked)?.contains("lock the screen") == true
          && GestureBindings.layoutProblem([br], SystemLayout(dock: "bottom", stageManager: false, hotCorners: ["bottom-right": 14])) == nil,
          "a corner set to lock: the row is left out and a new list is refused in words; Quick Note (14) is fine")

    // On the adapter: Hold reaches the kernel and the table reads back as held; a kernel before A12 refuses the targets.
    let (r, _) = gestureRig(root)
    let adapter = FakeBindingsAdapter(id: 0x980); adapter.corners = true; adapter.multiFinger = true
    r.bus.publish(adapterClass, adapter.service); r.flush()
    let bottom = [short, h(15, 300), long]
    guard case .success(let s) = r.engine.set(gesturesID, .gestureBindings(bottom), revalidate: { nil })
    else { return check(false, "the hold zone refused") }
    check(s.apply.state == .applied && adapter.rows[1]["Hold"] == 30 && adapter.rows[0]["Output"] == 12,
          "the hold row carries Hold 30 and the Dock row points at the bottom; applied")
    adapter.targets = false
    if case .failure(let e) = r.engine.set(gesturesID, .gestureBindings([short, long]), revalidate: { nil }) {
        check(e.code == .refused && adapter.rejected == 1, "a kernel before A12 refuses a pointer target, and the owner sees it")
    } else { check(false, "a pointer target was taken by a kernel before A12") }
}
