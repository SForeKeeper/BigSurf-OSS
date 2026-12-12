// SPDX-License-Identifier: BSD-3-Clause
// The display test: what each HDR pattern shows, at which EDR value,
// where, and what the state file records. No AppKit, so the view-model tests
// reach it; DisplayTestPane.swift puts these elements on screen as CALayers.
//
// Values are EDR multiples in extended linear sRGB: 1.0 is SDR white, a value
// above 1.0 asks for that much headroom. "Max" is the screen's potential
// headroom (maximumPotentialExtendedDynamicRangeColorComponentValue); a value
// above it is shown at the potential and marked clipped.
import CoreGraphics
import Foundation

public struct Headroom: Equatable {
    public var current: Double
    public var potential: Double
    public var reference: Double
    public init(current: Double, potential: Double, reference: Double) {
        self.current = current; self.potential = potential; self.reference = reference
    }
    /// The brightest value the screen can show, never below SDR white.
    public var max: Double { Swift.max(1.0, potential) }
    public var hasHeadroom: Bool { potential > 1.0 + DisplayTest.epsilon }
    /// SDR white in cd/m2 when known: given by the operator, or 100 when the
    /// display runs a reference preset (reference headroom above 0), where EDR
    /// 1.0 is the preset's 100 cd/m2 SDR white.
    public func sdrWhiteNits(_ override: Double?) -> Double? {
        if let override, override > 0 { return override }
        return reference > 0 ? 100 : nil
    }
}

public enum DisplayTestKind: String, CaseIterable, Sendable { case fullscreen, zone }

public enum DisplayPattern: String, CaseIterable {
    case window, steps, ramp, blooming, sidebyside, fullfield
    public var title: String {
        switch self {
        case .window: return "Window size"
        case .steps: return "Clipping steps"
        case .ramp: return "Ramp"
        case .blooming: return "Black level and blooming"
        case .sidebyside: return "SDR versus HDR"
        case .fullfield: return "Full field"
        }
    }
    public var number: Int { DisplayPattern.allCases.firstIndex(of: self)! + 1 }
    public func step(_ by: Int) -> DisplayPattern {
        let all = DisplayPattern.allCases
        return all[((all.firstIndex(of: self)! + by) % all.count + all.count) % all.count]
    }
}

public enum BloomPosition: String, CaseIterable {
    case center, topLeft = "top-left", topRight = "top-right", bottomLeft = "bottom-left", bottomRight = "bottom-right", pointer
    public var next: BloomPosition {
        let all = BloomPosition.allCases
        return all[(all.firstIndex(of: self)! + 1) % all.count]
    }
}

public enum FieldLevel: String, CaseIterable {
    case black, sdr, max
    public var next: FieldLevel {
        let all = FieldLevel.allCases
        return all[(all.firstIndex(of: self)! + 1) % all.count]
    }
    public func value(_ h: Headroom) -> Double {
        switch self { case .black: return 0; case .sdr: return 1; case .max: return h.max }
    }
}

/// The bright zone's multiple: 1x SDR, 2x, 4x or the screen's potential.
public enum ZoneMultiple: String, CaseIterable {
    case sdr = "1", two = "2", four = "4", max
    public var title: String {
        switch self { case .sdr: return "1x SDR"; case .two: return "2x"; case .four: return "4x"; case .max: return "Max" }
    }
    public var requested: Double? {
        switch self { case .sdr: return 1; case .two: return 2; case .four: return 4; case .max: return nil }
    }
}

public struct DisplayTestOptions: Equatable {
    public var kind: DisplayTestKind = .fullscreen
    /// An index into NSScreen.screens or a part of a screen's name; nil is the main screen.
    public var display: String?
    public var pattern: DisplayPattern = .window
    public var areaPercent: Double = 10
    public var multiple: ZoneMultiple = .four
    public var level: FieldLevel = .black
    public var position: BloomPosition = .center
    public var starfield = false
    public var seconds: Double?
    public var sdrNits: Double?
    public init() {}

    public struct Invalid: Error, Equatable { public let message: String }

    /// `--display-test fullscreen|zone [--display INDEX|NAME] [--pattern P] [--area PERCENT]
    /// [--level black|sdr|max] [--position P] [--starfield] [--multiple 1|2|4|max] [--seconds N]
    /// [--sdr-nits N]`; nil without --display-test.
    public static func parse(_ arguments: [String]) throws -> DisplayTestOptions? {
        var args = arguments[...]
        var o = DisplayTestOptions(), found = false
        func value(_ flag: String) throws -> String {
            guard let v = args.popFirst() else { throw Invalid(message: flag + " needs a value") }
            return v
        }
        func number(_ flag: String, _ ok: (Double) -> Bool) throws -> Double {
            let text = try value(flag)
            guard let n = Double(text), ok(n) else { throw Invalid(message: flag + " " + text + " is out of range") }
            return n
        }
        func choice<T: RawRepresentable & CaseIterable>(_ flag: String, _: T.Type) throws -> T where T.RawValue == String {
            let text = try value(flag)
            guard let c = T(rawValue: text.lowercased()) else {
                throw Invalid(message: flag + " " + text + ": one of " + T.allCases.map { $0.rawValue }.joined(separator: ", "))
            }
            return c
        }
        while let a = args.popFirst() {
            switch a {
            case "--display-test": o.kind = try choice(a, DisplayTestKind.self); found = true
            case "--display": o.display = try value(a)
            case "--pattern": o.pattern = try choice(a, DisplayPattern.self)
            case "--area": o.areaPercent = try number(a) { $0 > 0 && $0 <= 100 }
            case "--level": o.level = try choice(a, FieldLevel.self)
            case "--position": o.position = try choice(a, BloomPosition.self)
            case "--starfield": o.starfield = true
            case "--multiple": o.multiple = try choice(a, ZoneMultiple.self)
            case "--seconds": o.seconds = try number(a) { $0 > 0 }
            case "--sdr-nits": o.sdrNits = try number(a) { $0 > 0 }
            default: continue
            }
        }
        return found ? o : nil
    }

    /// The screen `display` names: an index, else the first name containing it
    /// (any case); `fallback` without one; nil when nothing matches.
    public static func resolve(_ display: String?, names: [String], fallback: Int) -> Int? {
        guard let display, !display.isEmpty else { return names.indices.contains(fallback) ? fallback : nil }
        if let i = Int(display) { return names.indices.contains(i) ? i : nil }
        return names.firstIndex { $0.range(of: display, options: .caseInsensitive) != nil }
    }
}

/// One solid rectangle at an EDR value. `requested` is what the pattern asks
/// for, `shown` what the screen can show (requested clamped to the potential).
public struct Fill: Equatable {
    public var name: String
    public var rect: CGRect
    public var requested: Double
    public var shown: Double
    public var clipped: Bool { requested > shown + DisplayTest.epsilon }
}

/// A horizontal ramp of `samples` EDR values left to right, one per pixel column.
public struct Ramp: Equatable {
    public var name: String
    public var rect: CGRect
    public var samples: [Double]
    public var requested: Double
    public var shown: Double
}

/// Dim text placed under a patch.
public struct PatternLabel: Equatable {
    public var rect: CGRect
    public var text: String
}

public struct PatternFrame: Equatable {
    public var fills: [Fill] = []
    public var ramps: [Ramp] = []
    public var labels: [PatternLabel] = []
}

/// Points, bottom-left origin (a layer-backed NSView), and the backing scale.
public struct Canvas: Equatable {
    public var width: Double
    public var height: Double
    public var scale: Double
    public init(width: Double, height: Double, scale: Double) { self.width = width; self.height = height; self.scale = scale }
    public var bounds: CGRect { CGRect(x: 0, y: 0, width: width, height: height) }
    public var pixelWidth: Int { Swift.max(2, Int((width * scale).rounded())) }
}

public enum DisplayTest {
    public static let epsilon = 1e-6
    public static let areas: [Double] = [1, 2, 10, 25, 50, 100]
    public static let multiples: [Double] = [1, 1.5, 2, 3, 4]       // and Max
    public static let nitsSteps: [Double] = [203, 400, 600, 1000, 1600]  // after SDR white
    public static let route = "calayer"

    public static func fill(_ name: String, _ rect: CGRect, _ requested: Double, _ h: Headroom) -> Fill {
        Fill(name: name, rect: rect, requested: requested, shown: min(requested, h.max))
    }

    public static func multipleLabel(_ m: Double) -> String {
        var text = String(format: "%.2f", (m * 100).rounded() / 100)
        while text.hasSuffix("0") { text.removeLast() }
        if text.hasSuffix(".") { text.removeLast() }
        return text + "x"
    }

    public static func nitsLabel(_ nits: Double) -> String { String(Int(nits.rounded())) + " cd/m2" }

    /// The next area in `areas` up or down from `current`, staying at the ends.
    public static func area(after current: Double, up: Bool) -> Double {
        if up { return areas.first { $0 > current + epsilon } ?? areas.last! }
        return areas.last { $0 < current - epsilon } ?? areas.first!
    }

    /// A rectangle of `percent` of the canvas area with the canvas's aspect ratio, centred.
    public static func windowRect(_ percent: Double, _ c: Canvas) -> CGRect {
        let k = (min(100, max(0, percent)) / 100).squareRoot()
        let w = c.width * k, h = c.height * k
        return CGRect(x: (c.width - w) / 2, y: (c.height - h) / 2, width: w, height: h)
    }

    /// The about-1 % square of the corner-box test at `position` (`pointer`: centred on it).
    public static func bloomRect(_ position: BloomPosition, _ c: Canvas, pointer: CGPoint?) -> CGRect {
        let side = (0.01 * c.width * c.height).squareRoot(), margin = 0.05 * min(c.width, c.height)
        let x: Double, y: Double
        switch position {
        case .center: x = (c.width - side) / 2; y = (c.height - side) / 2
        case .topLeft: x = margin; y = c.height - margin - side
        case .topRight: x = c.width - margin - side; y = c.height - margin - side
        case .bottomLeft: x = margin; y = margin
        case .bottomRight: x = c.width - margin - side; y = margin
        case .pointer:
            let p = pointer ?? CGPoint(x: c.width / 2, y: c.height / 2)
            x = min(max(0, p.x - side / 2), c.width - side); y = min(max(0, p.y - side / 2), c.height - side)
        }
        return CGRect(x: x, y: y, width: side, height: side)
    }

    /// 48 dots of 1 to 4 pixels at fixed pseudo-random places.
    public static func stars(_ c: Canvas) -> [CGRect] {
        var seed: UInt64 = 0x694
        func next() -> Double {
            seed = seed &* 6364136223846793005 &+ 1442695040888963407
            return Double(seed >> 11) / Double(1 << 53)
        }
        return (0..<48).map { _ in
            let px = Double(1 + Int(next() * 4)) / c.scale
            return CGRect(x: next() * (c.width - px), y: next() * (c.height - px), width: px, height: px)
        }
    }

    // SMPTE ST 2084 (PQ): signal 0...1 for 0...10000 cd/m2 and back.
    static let m1 = 2610.0 / 16384, m2 = 2523.0 / 4096 * 128, c1 = 3424.0 / 4096, c2 = 2413.0 / 4096 * 32, c3 = 2392.0 / 4096 * 32
    public static func pq(nits: Double) -> Double {
        let y = pow(max(0, nits) / 10000, m1)
        return pow((c1 + c2 * y) / (1 + c3 * y), m2)
    }
    public static func nits(pq e: Double) -> Double {
        let p = pow(min(1, max(0, e)), 1 / m2)
        return 10000 * pow(max(0, p - c1) / (c2 - c3 * p), 1 / m1)
    }

    /// Black to `top` in linear light, `count` samples.
    public static func linearRamp(_ top: Double, count: Int) -> [Double] {
        (0..<count).map { top * Double($0) / Double(max(1, count - 1)) }
    }

    /// Black to `top` in equal PQ steps, with SDR white at `sdrNits` cd/m2.
    public static func perceptualRamp(_ top: Double, sdrNits: Double, count: Int) -> [Double] {
        let e = pq(nits: top * sdrNits)
        return (0..<count).map { nits(pq: e * Double($0) / Double(max(1, count - 1))) / sdrNits }
    }

    /// The clipping-steps rows: multiples (1x, 1.5x, 2x, 3x, 4x, Max) and, when
    /// SDR white's luminance is known, SDR white then 203 to 1600 cd/m2.
    public static func stepRows(_ h: Headroom, sdrNits: Double?) -> [[(name: String, requested: Double)]] {
        var rows = [multiples.map { (name: multipleLabel($0), requested: $0) } + [(name: "Max", requested: h.max)]]
        if let sdrNits {
            rows.append([(name: "SDR white", requested: 1.0)] + nitsSteps.map { (name: nitsLabel($0), requested: $0 / sdrNits) })
        }
        return rows
    }

    static func patchLabel(_ f: Fill, sdrNits: Double?) -> String {
        var text = f.name
        if f.name == "Max" { text += " " + multipleLabel(f.requested) }
        if f.name.hasSuffix("cd/m2") || f.name == "SDR white" { text += " = " + multipleLabel(f.requested) }
        else if let sdrNits { text += " = " + nitsLabel(f.requested * sdrNits) }
        if f.clipped { text += ", clips at " + multipleLabel(f.shown) }
        return text
    }

    public static func frame(_ o: DisplayTestOptions, _ h: Headroom, _ c: Canvas, pointer: CGPoint? = nil) -> PatternFrame {
        var f = PatternFrame()
        let sdrNits = h.sdrWhiteNits(o.sdrNits)
        switch o.pattern {
        case .window:
            f.fills = [fill("Max", windowRect(o.areaPercent, c), h.max, h)]
        case .steps:
            let rows = stepRows(h, sdrNits: sdrNits)
            let columns = 6.0, side = min(c.width / (columns * 1.6), c.height * 0.8 / (Double(rows.count) * 1.6))
            let gap = (c.width - columns * side) / (columns + 1), rowHeight = side * 1.6
            let top = (c.height + Double(rows.count) * rowHeight) / 2
            for (r, row) in rows.enumerated() {
                let y = top - Double(r + 1) * rowHeight + side * 0.6
                for (i, p) in row.enumerated() {
                    let patch = fill(p.name, CGRect(x: gap + Double(i) * (side + gap), y: y, width: side, height: side), p.requested, h)
                    f.fills.append(patch)
                    f.labels.append(PatternLabel(rect: CGRect(x: patch.rect.minX - gap / 2, y: y - side * 0.45, width: side + gap, height: side * 0.4),
                                          text: patchLabel(patch, sdrNits: sdrNits)))
                }
            }
        case .ramp:
            let height = c.height * 0.25, n = c.pixelWidth
            let linear = CGRect(x: 0, y: c.height * 0.58, width: c.width, height: height)
            let perceptual = CGRect(x: 0, y: c.height * 0.17, width: c.width, height: height)
            f.ramps = [Ramp(name: "linear", rect: linear, samples: linearRamp(h.max, count: n), requested: h.max, shown: h.max),
                       Ramp(name: "perceptual", rect: perceptual, samples: perceptualRamp(h.max, sdrNits: sdrNits ?? 100, count: n),
                            requested: h.max, shown: h.max)]
            let lh = c.height * 0.04
            f.labels = [PatternLabel(rect: CGRect(x: 0, y: linear.minY - lh * 1.2, width: c.width, height: lh),
                              text: "Linear light, black to " + multipleLabel(h.max)),
                        PatternLabel(rect: CGRect(x: 0, y: perceptual.minY - lh * 1.2, width: c.width, height: lh),
                              text: "Equal PQ steps, black to " + multipleLabel(h.max)
                                + (sdrNits == nil ? ", SDR white taken as 100 cd/m2" : ""))]
        case .blooming:
            if o.starfield { f.fills = stars(c).map { fill("star", $0, h.max, h) } }
            else { f.fills = [fill("Max", bloomRect(o.position, c, pointer: pointer), h.max, h)] }
        case .sidebyside:
            let gap = max(4, c.width * 0.01), half = (c.width - gap) / 2
            f.fills = [fill("SDR white", CGRect(x: 0, y: 0, width: half, height: c.height), 1, h),
                       fill("Max", CGRect(x: half + gap, y: 0, width: half, height: c.height), h.max, h)]
        case .fullfield:
            let v = o.level.value(h)
            if v > 0 { f.fills = [fill(o.level.rawValue, c.bounds, v, h)] }
        }
        return f
    }

    /// The bright zone: a black surround strip around a fill at the chosen multiple.
    public static func zoneFrame(_ m: ZoneMultiple, _ h: Headroom, side: Double) -> PatternFrame {
        let inset = side * 0.15
        return PatternFrame(fills: [fill(m.title, CGRect(x: inset, y: inset, width: side - 2 * inset, height: side - 2 * inset),
                                         m.requested ?? h.max, h)])
    }

    /// The parameters the state file records for `o`.
    public static func parameters(_ o: DisplayTestOptions) -> [String: Any] {
        switch o.kind {
        case .zone: return ["multiple": o.multiple.rawValue]
        case .fullscreen:
            switch o.pattern {
            case .window: return ["area_percent": o.areaPercent]
            case .blooming: return o.starfield ? ["starfield": true] : ["position": o.position.rawValue]
            case .fullfield: return ["level": o.level.rawValue]
            default: return [:]
            }
        }
    }

    public struct Screen: Equatable {
        public var name: String
        public var id: UInt32
        public var headroom: Headroom
        public init(name: String, id: UInt32, headroom: Headroom) { self.name = name; self.id = id; self.headroom = headroom }
    }

    /// The readout's note: whether EDR is engaged or why the steps clip.
    public static func note(_ h: Headroom) -> String {
        if !h.hasHeadroom { return "No EDR headroom on this display: every step above SDR white clips to it" }
        return h.current > 1.0 + epsilon ? "EDR engaged" : "EDR available, not engaged"
    }

    /// The state file (`~/Library/Application Support/BigSurf/Ace/display-test.json`).
    /// Times are seconds since 1970. `beforeOpen` is the screen's headroom just
    /// before the window opened, `afterClose` a reading taken after it closed.
    public static func state(_ o: DisplayTestOptions, screen: Screen, frame: PatternFrame, opened: Double, updated: Double,
                             closed: Double?, beforeOpen: Headroom?, afterClose: Headroom?) -> [String: Any] {
        func reading(_ h: Headroom) -> [String: Any] {
            ["current": h.current, "potential": h.potential, "reference": h.reference]
        }
        var patches: [[String: Any]] = [], seen = Set<String>()
        for f in frame.fills where seen.insert(f.name).inserted {
            patches.append(["name": f.name, "requested": f.requested, "shown": f.shown, "clipped": f.clipped])
        }
        for r in frame.ramps {
            patches.append(["name": "ramp " + r.name, "requested": r.requested, "shown": r.shown, "clipped": false])
        }
        let h = screen.headroom
        var object: [String: Any] = [
            "test": o.kind.rawValue, "state": closed == nil ? "open" : "closed", "route": route,
            "display": ["name": screen.name, "id": Int(screen.id)], "headroom": reading(h),
            "edr_engaged": h.current > 1.0 + epsilon, "no_headroom": !h.hasHeadroom,
            "parameters": parameters(o), "patches": patches, "opened": opened, "updated": updated,
        ]
        object["sdr_white_nits"] = h.sdrWhiteNits(o.sdrNits) ?? NSNull()
        if o.kind == .fullscreen { object["pattern"] = o.pattern.rawValue }
        if let closed { object["closed"] = closed }
        if let beforeOpen { object["headroom_before_open"] = reading(beforeOpen) }
        if let afterClose { object["headroom_after_close"] = reading(afterClose) }
        return object
    }
}
