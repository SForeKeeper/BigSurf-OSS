// SPDX-License-Identifier: BSD-3-Clause
// the pen's pressure curve as Ace stores it: the two inner control points
// of the cubic Bezier from (0,0) to (1,1) that bigsurf-pen-session maps the
// pen's force through (drivers/LPSS/HID/PenSettings.hpp Mapper, the curve
// xf86-input-wacom's PressCurve takes). Coordinates are thousandths, 0...1000,
// so stored and wire values compare exactly; the helper gets them as 0..1.
import Foundation

public struct PressureCurve: Codable, Equatable, Hashable, CustomStringConvertible {
    public static let scale = 1000
    public var x1: Int, y1: Int, x2: Int, y2: Int
    public init(_ x1: Int, _ y1: Int, _ x2: Int, _ y2: Int) { self.x1 = x1; self.y1 = y1; self.x2 = x2; self.y2 = y2 }

    /// The presets of `pen.pressure-curve`, the points PenSettings.hpp `preset` gives each.
    public static let soft = PressureCurve(0, 500, 500, 1000)
    public static let linear = PressureCurve(0, 0, 1000, 1000)
    public static let firm = PressureCurve(500, 0, 1000, 500)
    public static func preset(_ id: String) -> PressureCurve? {
        switch id { case "soft": return soft; case "linear": return linear; case "firm": return firm; default: return nil }
    }
    /// The preset these points are, if any.
    public var presetID: String? { ["soft", "linear", "firm"].first { PressureCurve.preset($0) == self } }

    /// nil when every coordinate is inside the unit square, else the reason. Inside
    /// it the curve is monotonic: x(t) and y(t) have derivatives linear in the points
    /// and non-negative at the square's corners.
    public var problem: String? {
        [x1, y1, x2, y2].allSatisfy { (0...PressureCurve.scale).contains($0) } ? nil
            : "a control point is outside 0...\(PressureCurve.scale): \(description)"
    }

    /// The helper's preference value, PenPressureCurvePoints.
    public var unitPoints: [Double] { [x1, y1, x2, y2].map { Double($0) / Double(PressureCurve.scale) } }
    public init?(unitPoints p: [Double]) {
        guard p.count == 4, p.allSatisfy({ $0.isFinite && $0 >= 0 && $0 <= 1 }) else { return nil }
        let v = p.map { Int(($0 * Double(PressureCurve.scale)).rounded()) }
        self.init(v[0], v[1], v[2], v[3])
    }

    /// "x1,y1,x2,y2" in 0..1, as `aced set` takes it.
    public var description: String { unitPoints.map { String(format: "%.3f", $0) }.joined(separator: ",") }
    public init?(text: String) {
        let t = text.trimmingCharacters(in: .whitespaces)
        if let p = PressureCurve.preset(t) { self = p; return }
        let parts = t.split(separator: ",").map { Double($0.trimmingCharacters(in: .whitespaces)) }
        guard parts.count == 4, !parts.contains(where: { $0 == nil }) else { return nil }
        self.init(unitPoints: parts.map { $0! })
    }

    /// The point on the curve at parameter t.
    public func point(_ t: Double) -> (x: Double, y: Double) {
        let p = unitPoints, u = 1 - t
        return (3 * u * u * t * p[0] + 3 * u * t * t * p[2] + t * t * t,
                3 * u * u * t * p[1] + 3 * u * t * t * p[3] + t * t * t)
    }

    /// The output for an input force in 0..1, clamped to 0..1: y at the t where x(t)
    /// reaches the input, found by bisection (x(t) is non-decreasing).
    public func evaluate(_ input: Double) -> Double {
        guard input.isFinite else { return 0 }
        let x = min(1, max(0, input))
        if x1 == y1 && x2 == y2 { return x }    // control points on the diagonal: the identity
        if x == 0 || x == 1 { return x }        // the ends are fixed (bisection stops short where x(t) is flat)
        var lo = 0.0, hi = 1.0
        for _ in 0..<40 {
            let mid = (lo + hi) / 2
            if point(mid).x < x { lo = mid } else { hi = mid }
        }
        return min(1, max(0, point(hi).y))
    }

    /// Moves control point 1 or 2 to a position in the graph's unit square, clamped into it.
    public func moving(_ handle: Int, to x: Double, _ y: Double) -> PressureCurve {
        func q(_ v: Double) -> Int { Int((min(1, max(0, v.isFinite ? v : 0)) * Double(PressureCurve.scale)).rounded()) }
        var c = self
        if handle == 1 { c.x1 = q(x); c.y1 = q(y) } else { c.x2 = q(x); c.y2 = q(y) }
        return c
    }
}
