// SPDX-License-Identifier: BSD-3-Clause
// Ace S3b: the gestures editor's model (GestureDraft, AppModel) against FakeDaemon.
import Foundation

/// The built-in tables as drivers/LPSS/HID/TouchBindings.hpp has them:
/// {id, kind, where, fingersLo, fingersHi, output, from, to, depth, travel}.
let kernelTrackpadRows: [[Int]] = [
    [1, 1, 4, 1, 1, 3, 0, 32768, 0, 0], [2, 1, 3, 1, 1, 3, 0, 32768, 0, 0],
    [3, 1, 1, 1, 1, 10, 0, 26214, 0, 0], [4, 1, 1, 1, 1, 9, 26214, 32768, 0, 0],
    [5, 1, 2, 1, 1, 4, 0, 32768, 0, 0],
]
let kernelWindowsRows: [[Int]] = Array(kernelTrackpadRows.prefix(4)) + [
    [5, 1, 2, 1, 1, 4, 0, 26214, 0, 0], [6, 1, 2, 1, 1, 8, 0, 26214, 0, 400],
    [7, 1, 2, 1, 1, 9, 26214, 32768, 0, 0], [8, 2, 3, 3, 3, 7, 0, 0, 0, 0], [9, 2, 4, 3, 3, 7, 0, 0, 0, 0],
    [10, 2, 2, 2, 10, 6, 0, 0, 0, 0],
]
/// The 0x585 shell outputs of the built-in rows and the agent action that performs each in a custom table.
let shellOutputActions = [7: "app-switch", 8: "launcher", 9: "control-center", 10: "mission-control"]

/// A built-in row as the custom row the preset seed should compile to: shell
/// outputs become agent rows, depth 0 (the configured band) becomes 5 mm.
func customEquivalent(_ k: [Int]) -> [String: Int] {
    var row = Dictionary(uniqueKeysWithValues: zip(GestureBindings.rowKeys, k))
    if shellOutputActions[k[5]] != nil { row["Output"] = 1 }
    // S3f: the bottom edge's Dock reveal (output 4) is the A12 pointer to the Dock's edge,
    // bottom with no layout: output 12, which also starts where the touch started.
    if k[5] == 4 && k[1] == 1 && k[2] == 2 { row["Output"] = 12 }
    if k[1] == 1 && k[8] == 0 { row["Depth"] = 50 }
    return row
}

func checkSeed(windows: Bool, _ kernel: [[Int]]) {
    let seed = GestureBindings.preset(windows: windows)
    let compiled = GestureBindings.compile(seed)
    check(GestureBindings.problem(seed) == nil, "the \(windows ? "windows" : "trackpad") seed is within the limits")
    let same = windows ? 9 : kernel.count
    check(compiled.rows.count == kernel.count && Array(compiled.rows.prefix(same)) == kernel.prefix(same).map(customEquivalent),
          "the \(windows ? "windows" : "trackpad") seed equals the built-in table row for row")
    let performed = Dictionary(uniqueKeysWithValues: compiled.actions.map { (GestureBindings.int($0["Id"])!, $0["Type"] as! String) })
    for k in kernel.prefix(same) where shellOutputActions[k[5]] != nil {
        check(performed[k[0]] == shellOutputActions[k[5]], "row \(k[0]): the agent performs the built-in shell action")
    }
    if windows {
        check(compiled.rows[9] == ["Id": 10, "Kind": 2, "Where": 2, "FingersLo": 3, "FingersHi": 3, "Output": 1, "From": 0, "To": 0,
                                   "Depth": 0, "Travel": 0] && performed[10] == "show-desktop",
              "row 10: three fingers down to Show Desktop in place of the 2-10 finger spread")
    }
}

let gestureSettingID = GestureBindings.settingID

func gestureStates(_ stored: [GestureBinding]?, shell: String = "windows", overlap: [String] = []) -> [SettingState] {
    catalogStates().map { s in
        var d = s.descriptor
        switch d.id {
        case gestureSettingID:
            d.unavailableReason = nil
            return SettingState(descriptor: d, value: .gestureBindings(stored ?? [], overlap: overlap), stored: stored != nil,
                                apply: stored == nil ? ApplyStatus(.notStored, instances: 1) : ApplyStatus(.applied, instances: 1))
        case "touch.shell-gestures":
            d.unavailableReason = nil
            return SettingState(descriptor: d, value: .choice(shell), stored: true, apply: ApplyStatus(.applied, instances: 1))
        default: return s
        }
    }
}

func testGestureSeeds() {
    checkSeed(windows: false, kernelTrackpadRows)
    checkSeed(windows: true, kernelWindowsRows)

    let h = Harness()
    h.model.connect()
    h.daemon.answer(.success(Reply(snapshot: Snapshot(file: "ok", settings: gestureStates(nil)))))
    check(h.model.gestureDraft() == GestureDraft(GestureBindings.preset(windows: true)), "nothing stored: seeded from the windows preset")
    let h2 = Harness()
    h2.model.connect()
    h2.daemon.answer(.success(Reply(snapshot: Snapshot(file: "ok", settings: gestureStates(nil, shell: "trackpad")))))
    check(h2.model.gestureDraft() == GestureDraft(GestureBindings.preset(windows: false)), "the trackpad preset seeds its own table")
    let stored = [GestureBinding(.tap(fingers: 4), GestureAction("keyboard-toggle"))]
    let h3 = Harness()
    h3.model.connect()
    h3.daemon.answer(.success(Reply(snapshot: Snapshot(file: "ok", settings: gestureStates(stored)))))
    check(h3.model.gestureDraft().bindings == stored, "a stored list is edited as it is")
}

func testGestureZones() {
    var d = GestureDraft(GestureBindings.preset(windows: false))
    check(d.zones("bottom") == [GestureZone(from: 0, to: 1000, depth: 5, stages: [4])], "the trackpad bottom edge is one Dock zone")
    check(d.split("bottom", zone: 0) == nil && d.zones("bottom").map { [$0.from, $0.to] } == [[0, 500], [500, 1000]],
          "split in the middle")
    check(d.zones("bottom").allSatisfy { d.bindings[$0.stages[0]].action == GestureAction("dock") }, "both halves keep the action")
    check(d.split("bottom", zone: 1) == nil && d.split("bottom", zone: 0) == nil && d.zones("bottom").count == 4, "four zones")

    // Move: the first zone 0..250 shrinks and grows back; not into its neighbour, not under 10 mm.
    check(d.move("bottom", zone: 0, from: 0, to: 200) == nil && d.zones("bottom")[0].to == 200, "a zone end moves")
    check(d.move("bottom", zone: 0, from: 0, to: 300)?.contains("overlap") == true && d.zones("bottom")[0].to == 200,
          "a move into the neighbour is refused")
    check(d.move("bottom", zone: 0, from: 0, to: 50)?.contains("10 mm") == true, "a zone under 10 mm is refused")
    check(d.setDepth("bottom", zone: 0, 21) != nil && d.setDepth("bottom", zone: 0, 12) == nil && d.zones("bottom")[0].depth == 12,
          "depth within 2..20 mm")

    // Delete, then add over the longest free stretch.
    check(d.delete("bottom", zone: 1) == nil && d.zones("bottom").map { [$0.from, $0.to] } == [[0, 200], [500, 750], [750, 1000]],
          "delete leaves the stretch unbound")
    check(d.addZone("bottom") == ZoneChange(region: .zone(edge: "bottom", from: 200, to: 500), problem: nil)
          && d.zones("bottom").map { [$0.from, $0.to] } == [[0, 200], [200, 500], [500, 750], [750, 1000]],
          "a new zone fills the free stretch")

    // Stages: a second travel stage, a third refused; Notification Center from a side edge stays alone.
    var p = GestureDraft(GestureBindings.preset(windows: false))
    check(p.addStage("bottom", zone: 0, travel: 40, action: GestureAction("launcher")) == nil
          && p.zones("bottom")[0].stages.count == 2, "a long-swipe stage")
    check(p.addStage("bottom", zone: 0, travel: 60, action: GestureAction("mute")) != nil, "a third stage is refused")
    check(p.addStage("left", zone: 0, travel: 40, action: GestureAction("launcher"))?.contains("alone") == true,
          "Notification Center from the left edge takes no second stage")
}

func testGestureMultiFinger() {
    var d = GestureDraft(GestureBindings.preset(windows: false))
    for n in GestureBindings.fingerCounts {
        check(d.addMultiFinger(.swipe("up", fingers: n), GestureAction("mission-control")) == nil, "\(n)-finger swipe up")
    }
    check(d.addMultiFinger(.swipe("up", fingers: 2), GestureAction("mute")) != nil, "two fingers are refused")
    check(d.addMultiFinger(.swipe("up", fingers: 3), GestureAction("mute"))?.contains("twice") == true, "a gesture is bound once")
    check(d.addMultiFinger(.pinch("in", fingers: 4), GestureAction("show-desktop")) == nil
          && d.addMultiFinger(.tap(fingers: 5), GestureAction("keyboard-toggle")) == nil, "a pinch and a tap")
    let i = d.multiFinger[0]
    let before = d
    check(d.setAction(at: i, GestureAction("shortcut", usage: 0x14, modifiers: ["control", "command"]))?.contains("lock") == true
          && d == before, "Control-Command-Q is refused in the editor")
    check(d.setAction(at: i, GestureDraft.defaultAction("shortcut")) == nil
          && d.bindings[i].action == GestureAction("shortcut", usage: 0x2C, modifiers: ["command"]), "a shortcut starts as Command-Space")
    check(d.setAction(at: i, GestureAction("dock")) == nil, "S3f: the Dock reveal from a multi-finger gesture")
    check(d.setAction(at: i, GestureDraft.defaultAction("hot-corner")) == nil
          && d.bindings[i].action == GestureAction("hot-corner", corner: "bottom-right"), "a hot corner starts at the bottom right")
    check(d.setTrigger(at: i, .swipe("down", fingers: 3)) == nil && d.remove(at: i) == nil && d.multiFinger.count == 4,
          "change and remove a multi-finger gesture")
    check(GestureDraft.triggerTitle(.edge("bottom", from: 0, to: 333, depth: 5, travel: 0)) == "Bottom edge 0 %–33.3 %",
          "zone ends in percent")
}

func testGestureApply() {
    let h = Harness()
    h.model.connect()
    h.daemon.answer(.success(Reply(snapshot: Snapshot(file: "ok", settings: gestureStates(nil)))))
    let m = h.model
    var d = m.gestureDraft()
    check(d.addMultiFinger(.swipe("up", fingers: 3), GestureDraft.defaultAction("shortcut")) == nil, "edit the draft")
    m.applyGestures(d)
    check(h.daemon.requests.last == Request(op: .set, id: gestureSettingID, value: .gestureBindings(d.bindings)),
          "Apply sends the whole list")
    let message = "BigSurfTouchAdapter refused 11 gesture(s): bad-argument"
    h.daemon.answer(.failure(WireError(.refused, message)))
    let row = h.row(gestureSettingID)
    check(m.statusLine(row) == message && m.errors[gestureSettingID] == message, "the daemon's refusal is shown")
    check(row.value == .gestureBindings([]) && !row.stored, "the row keeps the preset after the refusal")

    m.applyGestures(d)
    var applied = row; applied.value = .gestureBindings(d.bindings); applied.stored = true; applied.apply = ApplyStatus(.applied, instances: 1)
    h.daemon.answer(.success(Reply(state: applied)))
    check(m.gestureBindings(h.row(gestureSettingID)) == d.bindings && m.statusLine(h.row(gestureSettingID)) == "Applied",
          "an accepted list is shown applied")
}

// MARK: Ace S3e: the screen picture, corners, preset seeds, the last swipe and the Test row

let ownerLayout = SystemLayout(dock: "left", stageManager: true, vocabulary: GestureBindings.agentTypesA9.sorted())
let bottomLayout = SystemLayout(dock: "bottom", stageManager: false)

func testGesturePicture() {
    let system = GestureDraft.preset(named: "system")!
    func titles(_ p: ScreenPicture, _ edge: String) -> [[String]] { p.zones.filter { $0.region.edge == edge }.map { $0.titles } }
    let owner = system.picture(ownerLayout)
    check(owner.zones.map { $0.region } == [.zone(edge: "top", from: 0, to: 700), .zone(edge: "top", from: 700, to: 1000),
                                            .zone(edge: "bottom", from: 0, to: 1000), .zone(edge: "left", from: 0, to: 1000),
                                            .zone(edge: "right", from: 0, to: 1000)], "five zones on the four edges")
    check(titles(owner, "left") == [["Follow macOS (now: Hide or show the Dock)"]]
          && titles(owner, "right") == [["Follow macOS (now: Show the Stage Manager strip)"]]
          && titles(owner, "bottom") == [["Follow macOS (now: Mission Control)"]]
          && titles(owner, "top") == [["Notification Center"], ["Control Center"]], "the left Dock layout: what each edge does now")
    check(owner.corners.map { $0.region } == GestureBindings.corners.map { .corner($0) }
          && owner.corners.map { $0.titles } == [["Apps"], ["Show Desktop"], ["Screenshot"], ["Quick Note"]], "the four corners and their actions")
    let band = ScreenPicture.band, a = ScreenPicture.aspect
    check(owner.dock.x == band / a && owner.dock.h == 0.5 && owner.strip != nil && owner.strip!.x > 0.5,
          "the Dock drawn on the left edge, the strip on the right")
    let top = owner.zones[1].rect
    check(abs(top.x - 0.7) < 1e-9 && top.y == 0 && abs(top.w - 0.3) < 1e-9 && top.h == band, "a top zone spans its stretch of the edge")
    check(owner.zones[3].rect == UnitRect(0, 0, band / a, 1) && owner.corners[3].rect.x + owner.corners[3].rect.w == 1
          && owner.corners[3].rect.y + owner.corners[3].rect.h == 1, "the left strip and the bottom-right corner square")

    let moved = system.picture(bottomLayout)
    check(titles(moved, "left") == [["Follow macOS (now: Notification Center)"]] && titles(moved, "right") == titles(moved, "left")
          && titles(moved, "bottom") == [["Follow macOS (now: Hide or show the Dock)"]], "the Dock at the bottom: the titles follow")
    check(moved.dock.y + moved.dock.h < 1 && moved.dock.w == 0.5 && moved.strip == nil, "the Dock at the bottom, no strip")
    let ipad = GestureDraft.preset(named: "ipad")!.picture(bottomLayout)
    check(titles(ipad, "left") == [["Follow macOS (now: a plain drag)"]] && ipad.corners[0].titles.isEmpty
          && ipad.corners[2].titles == ["Screenshot"], "ipad: the left edge is a plain drag where neither the Dock nor the strip is")
    check(GestureDraft.actionTitle(GestureAction(GestureBindings.systemEdge, dock: "reveal"), edge: "right",
                                   SystemLayout(dock: "right", stageManager: true)) == "Follow macOS (now: Show the Dock)", "reveal on the Dock's edge")
    check(GestureDraft.defaultAction(GestureBindings.systemEdge) == GestureAction(GestureBindings.systemEdge, dock: "toggle"),
          "Follow macOS starts as the Dock toggle with no else")
    check(system.stages(.zone(edge: "top", from: 700, to: 1000)) == [4] && system.stages(.corner("bottom-right")) == [8],
          "a selected region's form shows its stages")
}

func testGestureCorners() {
    var d = GestureDraft.preset(named: "trackpad")!
    check(d.picture(bottomLayout).corners.allSatisfy { $0.titles.isEmpty }, "the trackpad preset binds no corner")
    check(d.addCorner("top-left", action: GestureAction("launcher")) == nil && d.cornerStages("top-left") == [5]
          && d.bindings[5] == GestureBinding(.corner("top-left", size: 15, travel: 0), GestureAction("launcher")), "add a corner")
    let before = d
    check(d.addCorner("top-left") != nil && d == before, "a second gesture on the corner is refused")
    check(d.setCornerSize("top-left", 26)?.contains("8..25") == true && d == before, "a 26 mm box refused")
    check(d.setCornerSize("top-left", 20) == nil && GestureBindings.size(d.bindings[5].trigger) == 20, "the box resized")
    check(d.addCornerStage("top-left", travel: 30, action: GestureAction("spotlight")) == nil && d.cornerStages("top-left") == [5, 6]
          && d.setTravel(at: 6, 40) == nil && GestureBindings.travel(d.bindings[6].trigger) == 40, "a second corner stage and its travel")
    check(d.addCornerStage("top-left", travel: 60, action: GestureAction("mute")) != nil, "a third corner stage refused")
    var reveal = d
    check(reveal.setAction(at: 5, GestureAction("dock")) == nil, "S3f: the Dock reveal from a corner")
    check(d.picture(bottomLayout).corners[0].titles == ["Apps", "Spotlight"], "the corner's picture shows both stages")
    check(d.removeCorner("top-left") == nil && d.cornerStages("top-left").isEmpty && d.bindings == GestureBindings.preset(windows: false),
          "remove the corner: back to the preset")
    check(d.removeCorner("top-left") != nil, "an unbound corner has nothing to remove")
    check(!d.multiFinger.contains(5), "a corner is not a multi-finger gesture")
}

func testGesturePresetSeeds() {
    for p in GestureBindings.presets {
        check(GestureDraft.preset(named: p.id)?.bindings == GestureBindings.preset(named: p.id), "the \(p.title) menu item seeds its list")
    }
    check(GestureDraft.preset(named: "mac") == nil, "no other preset")
}

func testGestureTestRow() {
    let system = GestureBindings.preset(named: "system")!
    let h = Harness()
    h.model.connect()
    var states = gestureStates(nil)
    if let i = states.firstIndex(where: { $0.descriptor.id == gestureSettingID }) {
        states[i].value = .gestureBindings(system)
        states[i].apply = ApplyStatus(.applied, instances: 1, detail: "nothing stored: the system preset")
    }
    h.daemon.answer(.success(Reply(snapshot: Snapshot(file: "ok", settings: states, layout: ownerLayout))))
    let m = h.model
    check(m.layout == ownerLayout && m.appliedGestures == system, "the layout and the applied list from the snapshot")
    var d = m.gestureDraft()
    check(d.bindings == system, "nothing stored: the draft opens on the system preset aced applies")
    check(m.testRow(d, at: 0) == 1 && m.testRow(d, at: 1) == nil && m.testRow(d, at: 2) == 3 && m.testRow(d, at: 8) == 9,
          "the left Dock layout: row 1 (Dock toggle) and 3 are agent rows, row 2 the kernel's strip reveal")
    h.daemon.emit(bottomLayout)
    check(m.layout == bottomLayout && m.testRow(d, at: 0) == nil && m.testRow(d, at: 2) == 3,
          "a layout event: row 1 is now the kernel's Notification Center swipe")
    check(d.addCorner("top-left") != nil && d.setAction(at: 3, GestureAction("spotlight")) == nil && m.testRow(d, at: 4) == nil,
          "an edited draft is not the applied table: no Test")
}

func testLastSwipe() {
    let last = LastSwipe(["TouchLastEdgeStartX": NSNumber(value: 32767), "TouchLastEdgeStartY": NSNumber(value: 0),
                          "TouchLastEdgeZone": "corner-top-right", "TouchLastBindingRow": NSNumber(value: 7)])
    check(last == nil ? false : last!.x == 1 && last!.y == 0 && last!.zone == "corner-top-right" && last!.row == 7,
          "the start point in the picture's square, the zone and the row")
    check(last?.unitsX == 32767 && last?.unitsY == 0 && last?.count == 0
          && LastSwipe(["TouchLastEdgeStartX": NSNumber(value: 5), "TouchLastEdgeStartY": NSNumber(value: 9),
                        "TouchEdgeSwipeCount": NSNumber(value: 17), "TouchCornerSwipeCount": NSNumber(value: 3)])?.count == 20,
          "the start as published, and the swipes counted")
    check(LastSwipe(["TouchLastBindingRow": NSNumber(value: 3)]) == nil, "no swipe yet: no dot")
    check(LastSwipe(["TouchLastEdgeStartX": NSNumber(value: 16384), "TouchLastEdgeStartY": NSNumber(value: 40000)]) == nil,
          "outside the logical range: no dot")
    check(LastSwipe(["TouchLastEdgeStartX": NSNumber(value: 0), "TouchLastEdgeStartY": NSNumber(value: 32767)])?.row == 0,
          "no row fired: row 0")
}

func runGestureModelTests() {
    testGestureSeeds()
    testGestureZones()
    testGestureMultiFinger()
    testGestureApply()
    testGesturePicture()
    testGestureCorners()
    testGesturePresetSeeds()
    testGestureTestRow()
    testLastSwipe()
    testGestureHoldStages()
    testZoneDragPushesItsNeighbour()
    testZoneSlideStopsAtNeighbours()
    testZoneAddTakesFreeSpaceOrHalves()
    testZoneOverlapAllowedPerEdge()
    testZoneHitAndHighlight()
    testZoneTouch()
    testZoneOverlapSent()
}

// MARK: Ace S13: any number of zones per edge, dragged on the picture

private func zoneBinding(_ e: String, _ from: Int, _ to: Int, _ type: String, travel: Int = 0) -> GestureBinding {
    GestureBinding(.edge(e, from: from, to: to, depth: 5, travel: travel), GestureAction(type))
}
private func spans(_ d: GestureDraft, _ e: String) -> [[Int]] { d.zones(e).map { [$0.from, $0.to] } }
private func noOverlap(_ d: GestureDraft, _ e: String) -> Bool {
    let z = d.zones(e)
    return zip(z, z.dropFirst()).allSatisfy { $0.to <= $1.from } && GestureBindings.overlapping(d.bindings, edge: e).isEmpty
}

func testZoneDragPushesItsNeighbour() {
    let top = [zoneBinding("top", 0, 300, "mission-control"), zoneBinding("top", 300, 700, "notification-center"),
               zoneBinding("top", 300, 700, "launcher", travel: 40), zoneBinding("top", 700, 1000, "control-center")]
    var d = GestureDraft(top)
    // The first zone's end into the middle zone: the middle zone's start goes with it, both of its stages.
    check(d.dragEnd("top", from: 0, to: 300, end: .end, to: 452) == .zone(edge: "top", from: 0, to: 450)
          && spans(d, "top") == [[0, 450], [450, 700], [700, 1000]] && d.zones("top")[1].stages.count == 2,
          "an end dragged into its neighbour pushes the neighbour's end, snapped to 5/1000")
    // Further than the neighbour can give: it stops with the neighbour at the shortest length; the third zone never moves.
    d = GestureDraft(top)
    check(d.dragEnd("top", from: 0, to: 300, end: .end, to: 990) == .zone(edge: "top", from: 0, to: 645)
          && spans(d, "top") == [[0, 645], [645, 700], [700, 1000]], "the pushed zone keeps 55/1000 (10 mm) and the end stops there")
    check(GestureBindings.problem(d.bindings) == nil && noOverlap(d, "top"), "and the table is one the driver takes, with no overlap")
    // Away from the neighbour: a gap opens, the neighbour stays.
    d = GestureDraft(top)
    check(d.dragEnd("top", from: 0, to: 300, end: .end, to: 200) == .zone(edge: "top", from: 0, to: 200)
          && spans(d, "top") == [[0, 200], [300, 700], [700, 1000]], "dragged away, the neighbour stays where it was")
    // Never under the shortest length, at either end.
    d = GestureDraft(top)
    check(d.dragEnd("top", from: 0, to: 300, end: .end, to: 10) == .zone(edge: "top", from: 0, to: 55)
          && d.dragEnd("top", from: 700, to: 1000, end: .start, to: 1000) == .zone(edge: "top", from: 945, to: 1000),
          "a zone dragged shut keeps 55/1000")
    // The start end, mirrored: the last zone's start into the middle zone.
    d = GestureDraft(top)
    check(d.dragEnd("top", from: 700, to: 1000, end: .start, to: 100) == .zone(edge: "top", from: 355, to: 1000)
          && spans(d, "top") == [[0, 300], [300, 355], [355, 1000]], "the start end pushes the zone before it, down to the shortest")
    // The screen's ends stop a drag, and a zone that is no zone is nothing.
    d = GestureDraft([zoneBinding("left", 200, 600, "launcher")])
    check(d.dragEnd("left", from: 200, to: 600, end: .start, to: -300) == .zone(edge: "left", from: 0, to: 600)
          && d.dragEnd("left", from: 0, to: 600, end: .end, to: 4000) == .zone(edge: "left", from: 0, to: 1000)
          && d.dragEnd("left", from: 1, to: 2, end: .end, to: 500) == nil, "the screen's ends stop a drag")
    // Every position of every end of a three-zone edge: never an overlap, never a refusal, always a valid table.
    var sound = true
    for position in stride(from: -50, through: 1050, by: 7) {
        for (from, to) in [(0, 300), (300, 700), (700, 1000)] {
            for end in [ZoneEnd.start, ZoneEnd.end] {
                var t = GestureDraft(top)
                sound = sound && t.dragEnd("top", from: from, to: to, end: end, to: position) != nil
                    && GestureBindings.problem(t.bindings) == nil && noOverlap(t, "top") && t.zones("top").count == 3
            }
        }
    }
    check(sound, "no drag of any end to any place makes two zones overlap")
}

func testZoneSlideStopsAtNeighbours() {
    var d = GestureDraft([zoneBinding("bottom", 0, 200, "dock"), zoneBinding("bottom", 400, 600, "launcher"),
                          zoneBinding("bottom", 900, 1000, "mute")])
    check(d.slide("bottom", from: 400, to: 600, toStart: 522) == .zone(edge: "bottom", from: 520, to: 720), "a zone slides, keeping its length")
    check(d.slide("bottom", from: 520, to: 720, toStart: 50) == .zone(edge: "bottom", from: 200, to: 400)
          && d.slide("bottom", from: 200, to: 400, toStart: 990) == .zone(edge: "bottom", from: 700, to: 900),
          "it stops at the zone before it and at the zone after it")
    check(spans(d, "bottom") == [[0, 200], [700, 900], [900, 1000]] && noOverlap(d, "bottom"), "and pushes neither")
    check(d.slide("bottom", from: 900, to: 1000, toStart: 2000) == .zone(edge: "bottom", from: 900, to: 1000)
          && d.slide("bottom", from: 0, to: 200, toStart: -80) == .zone(edge: "bottom", from: 0, to: 200), "the screen's ends stop a slide")
}

func testZoneAddTakesFreeSpaceOrHalves() {
    // Free space first: the longest stretch no zone covers.
    var d = GestureDraft([zoneBinding("right", 0, 300, "launcher"), zoneBinding("right", 400, 600, "mute")])
    check(d.addZone("right") == ZoneChange(region: .zone(edge: "right", from: 600, to: 1000), problem: nil)
          && d.addZone("right") == ZoneChange(region: .zone(edge: "right", from: 300, to: 400), problem: nil),
          "a new zone takes the longest free stretch")
    // No free stretch: the selected zone is halved, and both halves keep its swipes.
    d = GestureDraft([zoneBinding("top", 0, 700, "notification-center"), zoneBinding("top", 0, 700, "launcher", travel: 40),
                      zoneBinding("top", 700, 1000, "control-center")])
    check(d.addZone("top", selected: .zone(edge: "top", from: 700, to: 1000)) == ZoneChange(region: .zone(edge: "top", from: 850, to: 1000), problem: nil)
          && spans(d, "top") == [[0, 700], [700, 850], [850, 1000]]
          && d.zones("top")[1...].allSatisfy { d.bindings[$0.stages[0]].action == GestureAction("control-center") },
          "with no free stretch the selected zone is halved; both halves keep its action")
    check(d.addZone("top").region == .zone(edge: "top", from: 350, to: 700) && d.zones("top")[0].stages.count == 2
          && d.zones("top")[1].stages.count == 2, "with none selected the longest zone is halved, both stages in each half")
    // A free stretch under 10 mm is not one, and a zone under 20 mm is not halved: the longest that can be is.
    d = GestureDraft([zoneBinding("left", 0, 100, "mute"), zoneBinding("left", 100, 960, "launcher")])
    check(d.addZone("left", selected: .zone(edge: "left", from: 0, to: 100)).region == .zone(edge: "left", from: 530, to: 960),
          "a 4 % gap and a zone too short to halve: the long zone is halved")
    // Any number: 18 zones of the shortest length, then the edge is full.
    d = GestureDraft([zoneBinding("bottom", 0, 1000, "dock")])
    var count = 1
    while d.addZone("bottom").problem == nil { count += 1 }
    check(count >= 9 && count == d.zones("bottom").count && noOverlap(d, "bottom") && GestureBindings.problem(d.bindings) == nil,
          "zones are added until none can be halved: \(count) of them, none overlapping")
    let full = GestureDraft((0..<18).map { zoneBinding("bottom", $0 * 55, $0 * 55 + 55, "dock") })
    var f = full
    check(f.zones("bottom").count == 18 && f.addZone("bottom").problem?.contains("full") == true && f == full,
          "18 zones of 10 mm fill an edge; a 19th is refused and the draft kept")
}

func testZoneOverlapAllowedPerEdge() {
    let top = [zoneBinding("top", 0, 300, "mission-control"), zoneBinding("top", 300, 700, "notification-center"),
               zoneBinding("top", 700, 1000, "control-center"), zoneBinding("bottom", 0, 500, "dock"), zoneBinding("bottom", 500, 1000, "mute")]
    var d = GestureDraft(top)
    check(!d.allowsOverlap("top") && d.setOverlap("top", true) == nil && d.overlap == ["top"] && d.allowsOverlap("top")
          && !d.allowsOverlap("bottom"), "overlap is allowed edge by edge")
    // With it, an end passes over its neighbour and nothing is pushed.
    check(d.dragEnd("top", from: 0, to: 300, end: .end, to: 500) == .zone(edge: "top", from: 0, to: 500)
          && spans(d, "top") == [[0, 500], [300, 700], [700, 1000]], "with overlap allowed an end passes over its neighbour")
    check(GestureBindings.problem(d.bindings, overlap: d.overlap) == nil && GestureBindings.problem(d.bindings) != nil,
          "the table is valid with the edge's overlap, and not without")
    check(d.slide("top", from: 700, to: 1000, toStart: 100) == .zone(edge: "top", from: 100, to: 400), "and a zone slides over others")
    // One stretch is one zone: a zone never takes another's.
    let before = d
    check(d.dragEnd("top", from: 100, to: 400, end: .start, to: 0) == .zone(edge: "top", from: 0, to: 400)
          && d.dragEnd("top", from: 0, to: 400, end: .end, to: 500) == nil && d.zones("top").count == 3,
          "a drag onto another zone's exact stretch is not taken")
    d = before
    check(d.move("top", zone: 0, from: 300, to: 700) == "another zone has that stretch" && d == before,
          "nor do the sliders move a zone onto another's stretch")
    // The other edge still does not overlap: its ends push.
    check(d.dragEnd("bottom", from: 0, to: 500, end: .end, to: 800) == .zone(edge: "bottom", from: 0, to: 800)
          && spans(d, "bottom") == [[0, 800], [800, 1000]], "an edge without overlap keeps pushing")
    // Forbidding it again is refused while two zones overlap, and taken once they are apart.
    check(d.setOverlap("top", false)?.contains("overlap") == true && d.overlap == ["top"], "overlap is not forbidden while two zones overlap")
    check(d.slide("top", from: 100, to: 400, toStart: 700) == .zone(edge: "top", from: 700, to: 1000)
          && d.dragEnd("top", from: 0, to: 500, end: .end, to: 300) != nil && d.setOverlap("top", false) == nil && d.overlap.isEmpty,
          "apart again, overlap can be forbidden")
    check(d.setOverlap("left", true) == nil && d.setOverlap("top", true) == nil && d.overlap == ["top", "left"]
          && d.setOverlap("side", true) != nil, "the edges that allow overlap stay in the order top, bottom, left, right")
    // The precedence the picture draws: the shorter zone first, of two as long the one listed first.
    let over = GestureDraft([zoneBinding("top", 0, 1000, "launcher"), zoneBinding("top", 200, 400, "mute"),
                             zoneBinding("top", 300, 500, "spotlight"), zoneBinding("top", 350, 450, "dock")], overlap: ["top"])
    check(over.precedence("top").map { [$0.from, $0.to] } == [[350, 450], [200, 400], [300, 500], [0, 1000]], "shorter first, then list order")
    check([100, 250, 320, 349, 350, 449, 450, 499, 500].map { p -> [Int] in
              if case .zone(_, let f, let t)? = over.zone("top", at: p) { return [f, t] }; return [] }
            == [[0, 1000], [200, 400], [200, 400], [200, 400], [350, 450], [350, 450], [300, 500], [300, 500], [0, 1000]],
          "the zone on top at each place")
    // What shows of each zone: its longest stretch that no zone above covers.
    check(over.zones("top").map { z in over.open("top", z).map { [$0.from, $0.to] } ?? [] } == [[500, 1000], [200, 350], [450, 500], [350, 450]]
          && over.covered("top").isEmpty, "the stretch of each zone that takes swipes")
    let hidden = GestureDraft([zoneBinding("left", 100, 300, "launcher"), zoneBinding("left", 100, 200, "mute"),
                               zoneBinding("left", 200, 300, "dock")], overlap: ["left"])
    check(hidden.open("left", hidden.zones("left")[1]) == nil && hidden.covered("left").map { [$0.from, $0.to] } == [[100, 300]]
          && (100..<300).allSatisfy { hidden.zone("left", at: $0) != .zone(edge: "left", from: 100, to: 300) },
          "a zone covered whole by shorter ones takes no swipe, and the editor says so")
}

func testZoneHitAndHighlight() {
    let d = GestureDraft([zoneBinding("top", 0, 1000, "launcher"), zoneBinding("top", 200, 400, "mute"),
                          zoneBinding("top", 300, 500, "spotlight"), zoneBinding("left", 0, 1000, "notification-center"),
                          GestureBinding(.corner("top-right", size: 15, travel: 0), GestureAction("show-desktop"))], overlap: ["top"])
    let layout = SystemLayout.fallback
    func x(_ permille: Int) -> Int { GestureBindings.units(permille) }
    // What the driver takes is what the picture has on top.
    check((0..<1000).allSatisfy { p in d.zoneTaking("top", x: x(p), y: 60, layout) == d.zone("top", at: p) },
          "the zone the driver's rule takes is the zone drawn on top, at every place along the edge")
    check(d.zoneTaking("top", x: x(250), y: 60, layout) == .zone(edge: "top", from: 200, to: 400)
          && d.zoneTaking("top", x: x(250), y: 2000, layout) == nil && d.zoneTaking("bottom", x: x(250), y: 32700, layout) == nil,
          "inside the band only, and only where a zone is")
    func swipe(_ zone: String, _ px: Int, _ py: Int) -> LastSwipe {
        LastSwipe(["TouchLastEdgeStartX": NSNumber(value: px), "TouchLastEdgeStartY": NSNumber(value: py), "TouchLastEdgeZone": zone])!
    }
    check(d.region(of: swipe("top", x(350), 40), layout) == .zone(edge: "top", from: 200, to: 400)
          && d.region(of: swipe("top-right", x(900), 40), layout) == .zone(edge: "top", from: 0, to: 1000)
          && d.region(of: swipe("left", 40, 20000), layout) == .zone(edge: "left", from: 0, to: 1000)
          && d.region(of: swipe("corner-top-right", 32700, 60), layout) == .corner("top-right")
          && d.region(of: swipe("corner-bottom-left", 60, 32700), layout) == nil && d.region(of: swipe("bottom", x(500), 32700), layout) == nil,
          "the last swipe's start lights the zone or corner that took it")
    check(GestureDraft.millimetres("top", from: 0, to: 1000) == 275 && GestureDraft.millimetres("left", from: 0, to: 55) == 10
          && GestureDraft.millimetres("bottom", from: 0, to: 55) == 15, "a zone's length in millimetres")
    check(d.zoneLabel(d.zones("left")[0], edge: "left", layout) == "Notification Center"
          && GestureDraft([zoneBinding("top", 0, 500, "launcher"), zoneBinding("top", 0, 500, "mute", travel: 40)])
            .zoneLabel(GestureZone(from: 0, to: 500, depth: 5, stages: [0, 1]), edge: "top", layout) == "Apps +1", "a zone's label")
    check(GestureDraft.snapped(452) == 450 && GestureDraft.snapped(453) == 455 && GestureDraft.snapped(-9) == 0 && GestureDraft.snapped(2000) == 1000,
          "positions snap to 5/1000")
}

/// The editor's touch (ZoneTouch) on a drawing 1000 points wide: its margin is 60, the screen 880 wide, the tracks 54 thick.
func testZoneTouch() {
    let g = ZoneGeometry(size: CGSize(width: 1000, height: 1000 / ZoneGeometry.aspect))
    let layout = SystemLayout.fallback
    func tx(_ permille: Double) -> CGFloat { 60 + permille * 0.88 }
    func ly(_ permille: Double) -> CGFloat { g.screen.minY + permille / 1000 * g.screen.height }
    let middle = GestureRegion.zone(edge: "top", from: 300, to: 700), first = GestureRegion.zone(edge: "top", from: 0, to: 300)
    let whole = GestureRegion.zone(edge: "left", from: 0, to: 1000)
    let d = GestureDraft([zoneBinding("top", 0, 300, "mission-control"), zoneBinding("top", 300, 700, "notification-center"),
                          zoneBinding("top", 300, 700, "launcher", travel: 40), zoneBinding("top", 700, 1000, "control-center"),
                          zoneBinding("left", 0, 1000, "notification-center"),
                          GestureBinding(.corner("top-right", size: 15, travel: 0), GestureAction("show-desktop"))])
    func hit(_ x: CGFloat, _ y: CGFloat, _ selection: GestureRegion? = nil, editable: Bool = true) -> ZoneHit {
        ZoneTouch.hit(CGPoint(x: x, y: y), g, d, layout, selection: selection, editable: editable)
    }

    // Where the drawing puts things.
    let seg = g.segment("top", from: 300, to: 700)
    check(abs(g.screen.width / g.screen.height - 1.5) < 0.001 && abs(seg.minX - 324) < 0.001 && abs(seg.maxX - 676) < 0.001 && seg.minY == 0
          && abs(seg.height - 54) < 0.001 && abs(g.segment("left", from: 0, to: 500).maxY - ly(500)) < 0.001,
          "the screen is drawn 3:2 and a zone's segment lies along its part of the edge's track")
    check(g.trackEdge(CGPoint(x: 500, y: 20)) == "top" && g.trackEdge(CGPoint(x: 500, y: g.size.height - 20)) == "bottom"
          && g.trackEdge(CGPoint(x: 20, y: 300)) == "left" && g.trackEdge(CGPoint(x: 980, y: 300)) == "right"
          && g.trackEdge(CGPoint(x: 500, y: 300)) == nil && g.position("top", CGPoint(x: tx(500.5), y: 20)) == 500
          && g.position("left", CGPoint(x: 20, y: ly(250.5))) == 250, "a point's edge and its place along it")

    // What lies under a point.
    check(hit(tx(150), 20) == .grip(first, .body) && hit(tx(500), 20) == .grip(middle, .body) && hit(20, ly(400)) == .grip(whole, .body)
          && hit(500, 300) == .screen && hit(500, g.size.height - 20) == .track("bottom") && hit(930, 90) == .corner("top-right"),
          "a zone under its segment, an edge under its empty track, a corner inside the screen")
    check(hit(tx(700) + 20, 20, middle) == .grip(middle, .end) && hit(tx(700) - 10, 20, middle) == .grip(middle, .end)
          && hit(tx(300) - 20, 20, middle) == .grip(middle, .start) && hit(tx(300) + 10, 20, middle) == .grip(middle, .start)
          && hit(tx(700) - 20, 20, middle) == .grip(middle, .body) && hit(tx(700) + 40, 20, middle) == .grip(.zone(edge: "top", from: 700, to: 1000), .body),
          "the selected zone's knobs are taken a finger's width outside its ends, over the neighbour, and a little inside")
    check(hit(tx(700) + 20, 20, middle, editable: false) == .grip(.zone(edge: "top", from: 700, to: 1000), .body)
          && hit(tx(700) + 20, 20, first) == .grip(.zone(edge: "top", from: 700, to: 1000), .body), "knobs only on the selected zone, and only when it can be edited")

    // A tap selects.
    var t = ZoneTouch(selection: nil, edge: "left")
    check(t.lifted(from: CGPoint(x: tx(150), y: 20), g, d, layout, editable: true) == nil && t.selection == first && t.edge == "top",
          "a tap on a zone selects it and its edge, and sends nothing")
    check(t.lifted(from: CGPoint(x: tx(150), y: 20), g, d, layout, editable: true) == nil && t.selection == nil && t.edge == "top",
          "a tap on the selected zone selects nothing")
    _ = t.lifted(from: CGPoint(x: 930, y: 90), g, d, layout, editable: true)
    check(t.selection == .corner("top-right") && t.edge == "top", "a tap on a corner selects the corner")
    _ = t.lifted(from: CGPoint(x: 500, y: g.size.height - 20), g, d, layout, editable: true)
    check(t.selection == nil && t.edge == "bottom", "a tap on an empty track takes that edge")
    t.selection = middle
    _ = t.lifted(from: CGPoint(x: 500, y: 300), g, d, layout, editable: true)
    check(t.selection == nil, "a tap on the screen selects nothing")

    // A knob dragged: the end follows the finger from where it took the knob, and pushes the neighbour.
    t = ZoneTouch(selection: middle, edge: "left")
    let knob = CGPoint(x: tx(700) + 4, y: 20)
    check(t.moved(from: knob, to: CGPoint(x: knob.x + 2, y: 21), g, d, layout, editable: true) == nil && t.drag?.result == nil
          && t.edge == "top" && t.selection == middle, "a touch that moves no further than a tap changes nothing")
    var shown = t.moved(from: knob, to: CGPoint(x: tx(850) + 4, y: 30), g, d, layout, editable: true)
    check(shown.map { spans($0, "top") } == [[0, 300], [300, 850], [850, 1000]] && shown?.zones("top")[1].stages.count == 2
          && t.selection == .zone(edge: "top", from: 300, to: 850), "the end goes where the finger is, the neighbour's start with it")
    shown = t.moved(from: knob, to: CGPoint(x: 1100, y: 20), g, d, layout, editable: true)
    check(shown.map { spans($0, "top") } == [[0, 300], [300, 945], [945, 1000]], "past the neighbour's shortest length it stops")
    shown = t.moved(from: knob, to: CGPoint(x: tx(850) + 4, y: 30), g, d, layout, editable: true)
    check(shown.map { spans($0, "top") } == [[0, 300], [300, 850], [850, 1000]], "and coming back the neighbour comes back: every move starts from the table at the press")
    let sent = t.lifted(from: knob, g, d, layout, editable: true)
    check(sent == shown && sent != d && t.drag == nil && t.selection == .zone(edge: "top", from: 300, to: 850), "the lift sends the table as dragged")
    t = ZoneTouch(selection: middle, edge: "top")
    _ = t.moved(from: knob, to: CGPoint(x: tx(850), y: 20), g, d, layout, editable: true)
    check(t.moved(from: knob, to: knob, g, d, layout, editable: true) == d && t.selection == middle
          && t.lifted(from: knob, g, d, layout, editable: true) == nil && t.selection == middle && t.drag == nil,
          "dragged out and back to where it was, nothing is sent and the zone stays selected")
    t = ZoneTouch(selection: middle, edge: "top")
    shown = t.moved(from: CGPoint(x: tx(300) - 6, y: 20), to: CGPoint(x: tx(100) - 6, y: 20), g, d, layout, editable: true)
    check(shown.map { spans($0, "top") } == [[0, 100], [100, 700], [700, 1000]], "the start knob the same, the other way")

    // A zone dragged by its body slides, whether selected or not, and stops at its neighbours.
    let apart = GestureDraft([zoneBinding("top", 0, 200, "mission-control"), zoneBinding("top", 400, 600, "launcher"),
                              zoneBinding("top", 800, 1000, "control-center")])
    t = ZoneTouch(selection: nil, edge: "left")
    let body = CGPoint(x: tx(500), y: 20)
    shown = t.moved(from: body, to: CGPoint(x: tx(600.5), y: 24), g, apart, layout, editable: true)
    check(shown.map { spans($0, "top") } == [[0, 200], [500, 700], [800, 1000]] && t.selection == .zone(edge: "top", from: 500, to: 700) && t.edge == "top",
          "a zone slides by as much as the finger moved, and is selected")
    shown = t.moved(from: body, to: CGPoint(x: tx(990), y: 24), g, apart, layout, editable: true)
    check(shown.map { spans($0, "top") } == [[0, 200], [600, 800], [800, 1000]], "up to its neighbour")
    check(t.lifted(from: body, g, apart, layout, editable: true) == shown && t.drag == nil, "and the lift sends it")

    // A side edge runs down the drawing.
    t = ZoneTouch(selection: whole, edge: "left")
    shown = t.moved(from: CGPoint(x: 30, y: ly(1000)), to: CGPoint(x: 34, y: ly(501.2)), g, d, layout, editable: true)
    check(shown.map { spans($0, "left") } == [[0, 500]] && t.selection == .zone(edge: "left", from: 0, to: 500), "a side edge's knob moves along the height")

    // Nothing can be edited (no driver, or its table is not this one): a drag does nothing, a tap still selects.
    t = ZoneTouch(selection: middle, edge: "top")
    check(t.moved(from: knob, to: CGPoint(x: tx(850), y: 20), g, d, layout, editable: false) == nil && t.drag == nil
          && t.lifted(from: body, g, d, layout, editable: false) == nil && t.selection == nil, "not editable: no drag, and a tap as before")
}

func testZoneOverlapSent() {
    let stored = [zoneBinding("top", 0, 600, "launcher"), zoneBinding("top", 400, 1000, "mute")]
    let h = Harness()
    h.model.connect()
    h.daemon.answer(.success(Reply(snapshot: Snapshot(file: "ok", settings: gestureStates(stored, overlap: ["top"])))))
    let m = h.model
    check(m.gestureDraft().overlap == ["top"] && m.gestureDraft().allowsOverlap("top") && m.gestureDraft().bindings == stored,
          "the stored overlap edges open in the draft")
    var d = m.gestureDraft()
    check(d.setOverlap("bottom", true) == nil, "another edge allowed")
    m.applyGestures(d)
    check(h.daemon.requests.last == Request(op: .set, id: gestureSettingID, value: .gestureBindings(stored, overlap: ["top", "bottom"])),
          "the edges that allow overlap go to aced with the list")
    // A list stored before opens with no edge allowing overlap, and goes back to aced as it was.
    let old = Harness()
    old.model.connect()
    old.daemon.answer(.success(Reply(snapshot: Snapshot(file: "ok", settings: gestureStates([stored[0]])))))
    var edited = old.model.gestureDraft()
    check(edited.overlap.isEmpty && edited.dragEnd("top", from: 0, to: 600, end: .end, to: 800) != nil, "a list stored before has no overlap edge")
    old.model.applyGestures(edited)
    check(old.daemon.requests.last == Request(op: .set, id: gestureSettingID, value: .gestureBindings([zoneBinding("top", 0, 800, "launcher")])),
          "and an edit of it goes to aced without one")
}

// MARK: Ace S3f: hold stages and hot corners in the editor

func testGestureHoldStages() {
    func edgeBinding(_ e: String, _ from: Int, _ to: Int, _ type: String, travel: Int = 0) -> GestureBinding {
        GestureBinding(.edge(e, from: from, to: to, depth: 5, travel: travel), GestureAction(type))
    }
    var d = GestureDraft([edgeBinding("bottom", 0, 1000, "dock"), edgeBinding("bottom", 0, 1000, "launcher", travel: 60)])
    let z = d.zones("bottom")[0]
    check(d.room(z.stages) == (travel: false, hold: true) && d.holdTravel(z.stages) == 15, "two travel stages: room for a hold at 15 mm")
    check(d.addStage("bottom", zone: 0, travel: 15, hold: 300, action: GestureAction("mission-control")) == nil
          && Set(d.bindings) == Set(GestureBindings.preset(named: "ipad")!.filter {
              if case .edge("bottom", _, _, _, _) = $0.trigger { return true }; return false }),
          "a hold stage is added: the ipad preset's bottom zone")
    let stages = d.zones("bottom")[0].stages
    check(stages.map { d.bindings[$0].hold } == [0, 300, 0] && stages.map { GestureBindings.travel(d.bindings[$0].trigger) } == [0, 15, 60],
          "stages in travel order: short, hold, long")
    check(d.room(stages) == (travel: false, hold: false), "no room for a second hold")
    let hold = stages[1]
    check(d.setHold(at: hold, 350) == nil && d.bindings[hold].hold == 350, "the hold time changes in 50 ms steps")
    let before = d
    check(d.setHold(at: hold, 150) != nil && d == before, "under 200 ms refused, the draft unchanged")
    check(d.setHold(at: stages[0], 300) != nil, "a travel stage is not made a hold stage")
    check(d.setTravel(at: hold, 60) != nil && d == before, "a hold as far as the long stage refused")
    check(d.split("bottom", zone: 0) == nil && d.bindings.filter { $0.hold == 350 }.count == 2, "a split keeps the hold in both halves")
    check(GestureDraft.stageTitle(d.bindings[hold]) == "Bottom edge 0 %–50 %, 15 mm swipe, then hold 350 ms", "a hold stage in words")

    var c = GestureDraft([])
    check(c.addCorner("top-left", action: GestureAction("launcher")) == nil
          && c.addCornerStage("top-left", travel: c.holdTravel(c.cornerStages("top-left")), hold: 300, action: GestureAction("spotlight")) == nil
          && c.cornerStages("top-left").map { c.bindings[$0].hold } == [0, 300], "a corner takes a hold stage")
    check(GestureDraft.actionTitle(GestureAction("hot-corner", corner: "top-left")) == "Pointer to a hot corner (top left)", "hot corner title")

    // Apply refuses a hot corner macOS has set to lock, before anything is sent.
    let h = Harness()
    h.model.connect()
    let locked = SystemLayout(dock: "left", stageManager: true, hotCorners: ["top-left": 13], vocabulary: GestureBindings.agentTypesA9.sorted())
    h.daemon.answer(.success(Reply(snapshot: Snapshot(file: "ok", settings: gestureStates(nil), layout: locked))))
    let m = h.model
    let sent = h.daemon.requests.count
    m.applyGestures(GestureDraft([GestureBinding(.corner("top-left", size: 15, travel: 0), GestureAction("hot-corner", corner: "top-left"))]))
    check(h.daemon.requests.count == sent && m.errors[gestureSettingID]?.contains("lock the screen") == true,
          "a hot corner set to lock is refused in words and not sent")
}
