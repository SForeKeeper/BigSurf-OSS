// SPDX-License-Identifier: BSD-3-Clause
// the Pen pane's logic: the pressure curve the graph draws and
// sends, the live pen reading and the helper line.
import Foundation

func testPressureCurve() {
    // The presets are the helper's points (PenSettings.hpp preset) and give its values:
    // PenSettingsTests.cpp bounds soft and firm at half force to 54000..56000 and 10000..11500.
    check(PressureCurve.soft.unitPoints == [0, 0.5, 0.5, 1] && PressureCurve.firm.unitPoints == [0.5, 0, 1, 0.5]
          && PressureCurve.linear.unitPoints == [0, 0, 1, 1], "presets are the helper's control points")
    let soft = PressureCurve.soft.evaluate(32768.0 / 65535), firm = PressureCurve.firm.evaluate(32768.0 / 65535)
    check(soft * 65535 > 54000 && soft * 65535 < 56000, "soft at half force is about 0.84: \(soft)")
    check(firm * 65535 > 10000 && firm * 65535 < 11500, "firm at half force is about 0.16: \(firm)")
    check([0, 0.1, 0.5, 0.77, 1].allSatisfy { PressureCurve.linear.evaluate($0) == $0 }, "Medium is the identity")
    check(PressureCurve(300, 300, 700, 700).evaluate(0.42) == 0.42, "control points on the diagonal are the identity")
    // Every curve in the square: ends fixed, monotonic, clamped.
    let grid = [0, 100, 500, 900, 1000]
    var curves = 0, ok = true
    for x1 in grid { for y1 in grid { for x2 in grid { for y2 in grid {
        let c = PressureCurve(x1, y1, x2, y2); curves += 1
        ok = ok && c.problem == nil && abs(c.evaluate(0)) < 1e-9 && abs(c.evaluate(1) - 1) < 1e-9
            && c.evaluate(-0.5) == c.evaluate(0) && c.evaluate(7) == c.evaluate(1) && c.evaluate(.nan) == 0
        var last = -1.0
        for i in 0...200 { let v = c.evaluate(Double(i) / 200); ok = ok && v >= last - 1e-9 && v >= 0 && v <= 1; last = v }
    } } } }
    check(curves == 625 && ok, "625 curves in the square: ends fixed, monotonic and clamped")
    check(PressureCurve(-1, 0, 1000, 1000).problem != nil && PressureCurve(0, 0, 1000, 1001).problem != nil,
          "points outside the square have a problem")
    check(PressureCurve(unitPoints: [0.2, 0.6, 0.4, 0.9]) == PressureCurve(200, 600, 400, 900)
          && PressureCurve(unitPoints: [0.2, 0.6, 0.4]) == nil && PressureCurve(unitPoints: [0.2, .infinity, 0.4, 1]) == nil,
          "the helper's four numbers convert both ways")
    check(PressureCurve.soft.moving(1, to: -0.3, 1.4) == PressureCurve(0, 1000, 500, 1000)
          && PressureCurve.soft.moving(2, to: 0.25, 0.75) == PressureCurve(0, 500, 250, 750), "a dragged handle stays in the square")
    check(PressureCurve.firm.presetID == "firm" && PressureCurve(1, 2, 3, 4).presetID == nil, "presets are recognised")
}

func testPressureCurveEditing() {
    let h = Harness()
    h.model.connect()
    let states = catalogStates().map { s -> SettingState in
        var s = s
        if s.descriptor.id == "pen.pressure-curve" { s.value = .choice("firm") }
        if s.descriptor.id == "pen.pressure-curve-points" { s.value = nil }
        if s.descriptor.area == .pen { s.descriptor.unavailableReason = nil; s.apply = ApplyStatus(.applied, instances: 1) }
        return s
    }
    h.daemon.answer(.success(Reply(snapshot: Snapshot(file: "ok", settings: states))))
    let m = h.model
    check(m.pressureCurve == .firm, "a preset choice draws the preset's curve")
    check(h.row("pen.pressure-curve").descriptor.kind.choices?.map { $0.title } == ["Soft", "Medium", "Firm", "Custom"],
          "the presets are Soft, Medium and Firm, then Custom")
    let before = h.daemon.requests.count
    m.selectPressureCurve("custom")
    check(Array(h.daemon.requests.dropFirst(before)) == [Request(op: .set, id: "pen.pressure-curve-points", value: .curve(.firm)),
                                                         Request(op: .set, id: "pen.pressure-curve", value: .choice("custom"))],
          "Custom with no stored points starts from the curve on screen, points first")
    var points = h.row("pen.pressure-curve-points"); points.value = .curve(.firm); h.daemon.answer(.success(Reply(state: points)))
    var choice = h.row("pen.pressure-curve"); choice.value = .choice("custom"); h.daemon.answer(.success(Reply(state: choice)))
    check(m.pressureCurve == .firm, "custom draws the stored points")
    let dragged = PressureCurve.firm.moving(1, to: 0.3, 0.1)
    let mark = h.daemon.requests.count
    m.setPressureCurve(dragged)
    check(Array(h.daemon.requests.dropFirst(mark)) == [Request(op: .set, id: "pen.pressure-curve-points", value: .curve(dragged))],
          "a drag sends the points; the choice is already Custom")
    points.value = .curve(dragged); h.daemon.answer(.success(Reply(state: points)))
    check(m.pressureCurve == dragged, "the graph shows the dragged curve")
    let mark2 = h.daemon.requests.count
    m.setPressureCurve(.soft)
    check(h.daemon.requests.dropFirst(mark2).last == Request(op: .set, id: "pen.pressure-curve", value: .choice("soft")),
          "a curve dragged onto a preset selects that preset")
    let mark3 = h.daemon.requests.count
    m.setPressureCurve(PressureCurve(0, 0, 1000, 1200))
    check(h.daemon.requests.count == mark3, "an invalid curve is not sent")
    points.value = .curve(.soft); h.daemon.answer(.success(Reply(state: points)))
    choice.value = .choice("soft"); h.daemon.answer(.success(Reply(state: choice)))
    m.selectPressureCurve("linear")
    check(h.daemon.requests.last == Request(op: .set, id: "pen.pressure-curve", value: .choice("linear")), "a preset pick is one write")
}

func testPenReading() {
    let upright = PenReading(pressure: 0.5, raw: 20000, tiltX: 0, tiltY: 0, tablet: true, tool: .tip, contact: true)
    check(upright.altitudeDegrees == 90 && upright.azimuthDegrees == nil, "upright: altitude 90, no azimuth")
    check(upright.pressureLine == "0.500   force before the curve 0.305 (20000 of 65535)", "pressure and raw force line")
    let leanX = PenReading(pressure: 0, raw: nil, tiltX: 0.5, tiltY: 0, tablet: true, tool: .tip, contact: false)
    check(abs(leanX.tiltXDegrees - 45) < 1e-9 && abs(leanX.altitudeDegrees - 45) < 1e-9 && abs(leanX.azimuthDegrees! - 0) < 1e-9,
          "45 degrees towards +X: altitude 45, azimuth 0")
    let leanY = PenReading(pressure: 0, raw: nil, tiltX: 0, tiltY: -1.0 / 3, tablet: true, tool: .eraser, contact: false)
    check(abs(leanY.altitudeDegrees - 60) < 1e-9 && abs(leanY.azimuthDegrees! - 270) < 1e-9, "30 degrees towards -Y: azimuth 270")
    check(leanX.tiltLine == "X +45°  Y +0°   altitude 45°  azimuth 0°", "tilt line")
    let plain = PenReading(pressure: 1, raw: nil, tiltX: 0, tiltY: 0, tablet: false, tool: .unknown, contact: true)
    check(plain.pressureLine.hasPrefix("No tablet data") && plain.tiltLine == "—", "a plain pointer event says it has no tablet data")
    check(PenHelperState(installed: false, helperOpen: true) == .notInstalled
          && PenHelperState(installed: true, helperOpen: true) == .holding
          && PenHelperState(installed: true, helperOpen: false) == .notHolding
          && PenHelperState(installed: true, helperOpen: nil) == .unknown, "helper line from the LaunchAgent and PenHelperOpen")
    check(PenHelperState.holding.detail == nil && PenHelperState.notHolding.detail != nil, "only a helper that is not posting warns")
}
