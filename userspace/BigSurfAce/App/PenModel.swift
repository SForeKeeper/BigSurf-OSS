// SPDX-License-Identifier: BSD-3-Clause
// the Pen pane's logic: which curve the graph shows and how an
// edit is sent, the live reading of one pen event, and what the pane says
// about the helper. The views are in DevicePanes.swift.
import Foundation

public extension AppModel {
    static let curveChoiceID = "pen.pressure-curve", curvePointsID = "pen.pressure-curve-points"

    /// The curve the graph shows: the chosen preset's points, or the stored custom points.
    var pressureCurve: PressureCurve {
        let choice = state(AppModel.curveChoiceID).map(choiceID) ?? "linear"
        if let preset = PressureCurve.preset(choice) { return preset }
        if case .curve(let c)? = state(AppModel.curvePointsID)?.value { return c }
        return .linear
    }

    /// A curve drawn on the graph: the points go first so the helper never runs
    /// "custom" with the previous points; a curve that is a preset selects it.
    func setPressureCurve(_ curve: PressureCurve) {
        guard curve.problem == nil else { return }
        set(AppModel.curvePointsID, .curve(curve))
        set(AppModel.curveChoiceID, .choice(curve.presetID ?? "custom"))
    }

    /// A preset picked above the graph. Custom keeps the stored points, or starts
    /// from the curve on screen when none are stored.
    func selectPressureCurve(_ id: String) {
        if id == "custom", state(AppModel.curvePointsID)?.value == nil { set(AppModel.curvePointsID, .curve(pressureCurve)) }
        set(AppModel.curveChoiceID, .choice(id))
    }
}

/// What one pen event carries, as an app reads it.
public struct PenReading: Equatable {
    public enum Tool: String { case tip = "Tip", eraser = "Eraser", unknown = "Pen" }
    /// The pressure the app receives (after the curve), 0...1.
    public var pressure: Double
    /// The force before the curve, 0...65535, from the helper's kCGTabletEventVendor1.
    public var raw: Int?
    /// kCGTabletEventTiltX/Y: -1...1, one unit is 90 degrees (PenEvents.hpp quartzTiltX/Y).
    public var tiltX: Double, tiltY: Double
    /// The event had the tablet-point subtype: the pen helper posted it.
    public var tablet: Bool
    public var tool: Tool
    public var contact: Bool

    public init(pressure: Double, raw: Int?, tiltX: Double, tiltY: Double, tablet: Bool, tool: Tool, contact: Bool) {
        self.pressure = pressure; self.raw = raw; self.tiltX = tiltX; self.tiltY = tiltY
        self.tablet = tablet; self.tool = tool; self.contact = contact
    }

    public var tiltXDegrees: Double { tiltX * 90 }
    public var tiltYDegrees: Double { tiltY * 90 }
    /// Altitude above the screen and azimuth around it from the two tilt angles,
    /// as the W3C Pointer Events conversion: 90 degrees altitude is upright.
    public var altitudeDegrees: Double {
        let tx = tan(tiltXDegrees * .pi / 180), ty = tan(tiltYDegrees * .pi / 180)
        let r = (tx * tx + ty * ty).squareRoot()
        return r == 0 ? 90 : atan(1 / r) * 180 / .pi
    }
    /// 0 degrees leans towards +X, 90 towards +Y; nil while upright.
    public var azimuthDegrees: Double? {
        let tx = tan(tiltXDegrees * .pi / 180), ty = tan(tiltYDegrees * .pi / 180)
        if tx == 0 && ty == 0 { return nil }
        let a = atan2(ty, tx) * 180 / .pi
        return a < 0 ? a + 360 : a
    }

    public var pressureLine: String {
        guard tablet else { return "No tablet data: apps get a plain pointer, pressure 0 or 1" }
        var line = String(format: "%.3f", pressure)
        if let raw { line += String(format: "   force before the curve %.3f (%d of 65535)", Double(raw) / 65535, raw) }
        return line
    }
    public var tiltLine: String {
        guard tablet else { return "—" }
        var line = String(format: "X %+.0f°  Y %+.0f°   altitude %.0f°", tiltXDegrees, tiltYDegrees, altitudeDegrees)
        if let a = azimuthDegrees { line += String(format: "  azimuth %.0f°", a) }
        return line
    }
}

/// The helper line: whether bigsurf-pen-session is installed and whether it holds
/// the pen bridge (BigSurfNativePen PenHelperOpen). Without it the kernel pointer
/// delivers the pen with no tablet data.
public enum PenHelperState: Equatable {
    case notInstalled, notHolding, holding, unknown

    public init(installed: Bool, helperOpen: Bool?) {
        if !installed { self = .notInstalled } else if let open = helperOpen { self = open ? .holding : .notHolding }
        else { self = .unknown }
    }

    public var line: String {
        switch self {
        case .notInstalled: return "Not installed"
        case .notHolding: return "Installed, not holding the pen"
        case .holding: return "Holds the pen"
        case .unknown: return "Installed; no pen bridge found"
        }
    }
    public var detail: String? {
        switch self {
        case .notHolding, .unknown:
            return "Apps get the pen as a plain pointer, with no pressure or tilt, until bigsurf-pen-session opens the pen bridge."
        default: return nil
        }
    }
}
