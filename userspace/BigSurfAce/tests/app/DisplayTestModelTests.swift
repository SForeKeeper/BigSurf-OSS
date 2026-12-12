// SPDX-License-Identifier: BSD-3-Clause
// S7 display-test model: patch values and clipping for a screen's
// headroom, nits mapping, pattern geometry, ramps, launch arguments and the
// state file's readings.
import Foundation

private let xdr = Headroom(current: 1, potential: 5, reference: 0)
private let sdrOnly = Headroom(current: 1, potential: 1, reference: 0)
private let canvas = Canvas(width: 1440, height: 960, scale: 2)   // the 2880x1920 panel

private func near(_ a: Double, _ b: Double) -> Bool { abs(a - b) < 1e-6 }

private func fills(_ o: DisplayTestOptions, _ h: Headroom) -> [Fill] { DisplayTest.frame(o, h, canvas).fills }

private func options(_ p: DisplayPattern) -> DisplayTestOptions { var o = DisplayTestOptions(); o.pattern = p; return o }

func testClippingSteps() {
    let steps = fills(options(.steps), xdr)
    check(steps.map { $0.requested } == [1, 1.5, 2, 3, 4, 5], "without reference white only the multiples row, Max at the potential")
    check(steps.allSatisfy { !$0.clipped && $0.shown == $0.requested }, "nothing clips within a potential of 5")

    let flat = fills(options(.steps), sdrOnly)
    check(flat.allSatisfy { $0.shown == 1 }, "a display without headroom shows every step at SDR white")
    check(flat.filter { $0.clipped }.map { $0.requested } == [1.5, 2, 3, 4], "the steps above 1x are marked clipped, Max is 1x there")
    check(!sdrOnly.hasHeadroom && DisplayTest.note(sdrOnly).hasPrefix("No EDR headroom"), "the readout says the display has no headroom")

    let reference = Headroom(current: 1, potential: 5, reference: 5)
    check(reference.sdrWhiteNits(nil) == 100, "a reference preset gives 100 cd/m2 SDR white")
    let nits = Array(fills(options(.steps), reference).dropFirst(6))
    check(nits.map { $0.name } == ["SDR white", "203 cd/m2", "400 cd/m2", "600 cd/m2", "1000 cd/m2", "1600 cd/m2"], "the nits row")
    check(zip(nits.map { $0.requested }, [1, 2.03, 4, 6, 10, 16]).allSatisfy(near), "cd/m2 over SDR white's cd/m2")
    check(nits.map { $0.clipped } == [false, false, false, true, true, true], "600 cd/m2 and up clip at a potential of 5")
    check(nits.filter { $0.clipped }.allSatisfy { $0.shown == 5 }, "clipped steps show the potential")

    var o = options(.steps)
    o.sdrNits = 200
    check(xdr.sdrWhiteNits(o.sdrNits) == 200, "--sdr-nits sets SDR white without a reference preset")
    check(near(fills(o, xdr).last!.requested, 8), "1600 cd/m2 is 8x SDR white of 200 cd/m2")
    check(DisplayTest.multipleLabel(1.5) == "1.5x" && DisplayTest.multipleLabel(2.03) == "2.03x" && DisplayTest.multipleLabel(16) == "16x",
          "multiples keep up to two decimals")
}

func testGeometry() {
    var o = options(.window)
    for percent in DisplayTest.areas {
        o.areaPercent = percent
        let r = fills(o, xdr)[0].rect
        check(near(Double(r.width * r.height), canvas.width * canvas.height * percent / 100), "window \(percent) % covers that share")
        check(near(Double(r.midX), canvas.width / 2) && near(Double(r.midY), canvas.height / 2), "window \(percent) % is centred")
    }
    check(fills(o, xdr)[0].requested == 5, "the window is at Max")
    check(DisplayTest.area(after: 10, up: true) == 25 && DisplayTest.area(after: 10, up: false) == 2, "up and down step the areas")
    check(DisplayTest.area(after: 100, up: true) == 100 && DisplayTest.area(after: 1, up: false) == 1, "the areas stop at the ends")
    check(DisplayTest.area(after: 7, up: true) == 10 && DisplayTest.area(after: 7, up: false) == 2, "an area between steps goes to the next")

    let bounds = canvas.bounds
    for p in BloomPosition.allCases {
        let r = DisplayTest.bloomRect(p, canvas, pointer: CGPoint(x: 2000, y: -50))
        check(bounds.contains(r), "the blooming square at \(p.rawValue) stays on the screen")
        check(near(Double(r.width * r.height), canvas.width * canvas.height * 0.01), "the blooming square is 1 % of the area")
    }
    o = options(.blooming)
    o.starfield = true
    let stars = fills(o, xdr)
    check(stars.count == 48 && stars.allSatisfy { bounds.contains($0.rect) && $0.rect.width <= 2 && $0.requested == 5 }, "48 small Max dots")

    let side = fills(options(.sidebyside), xdr)
    check(side.map { $0.requested } == [1, 5] && side[1].rect.minX > side[0].rect.maxX, "SDR left, Max right, a gap between")

    o = options(.fullfield)
    check(fills(o, xdr).isEmpty, "full field starts on black")
    o.level = o.level.next
    check(fills(o, xdr).map { $0.requested } == [1] && fills(o, xdr)[0].rect == bounds, "Space goes to SDR white over the whole screen")
    o.level = o.level.next
    check(fills(o, xdr).map { $0.requested } == [5] && o.level.next == .black, "then Max, then back to black")

    check(DisplayPattern.window.step(-1) == .fullfield && DisplayPattern.fullfield.step(1) == .window, "the arrows wrap around")
}

func testRamps() {
    let ramps = DisplayTest.frame(options(.ramp), xdr, canvas).ramps
    check(ramps.count == 2 && ramps.allSatisfy { $0.samples.count == 2880 }, "one sample per pixel column of the panel")
    let linear = ramps[0].samples, perceptual = ramps[1].samples
    check(linear.first == 0 && near(linear.last!, 5) && near(linear[1440] - linear[1439], linear[1] - linear[0]), "linear: even steps to Max")
    check(perceptual.first == 0 && abs(perceptual.last! - 5) < 1e-4, "perceptual: black to Max")
    check(zip(perceptual, perceptual.dropFirst()).allSatisfy { $0 < $1 }, "perceptual rises monotonically")
    check(perceptual[1440] < linear[1440] / 4, "perceptual spends half the width far below half of Max")
    check(abs(DisplayTest.nits(pq: DisplayTest.pq(nits: 1000)) - 1000) < 1e-6 && abs(DisplayTest.pq(nits: 10000) - 1) < 1e-9,
          "PQ round trip and its 10000 cd/m2 end")
}

func testZone() {
    let side = 240.0
    check(DisplayTest.zoneFrame(.max, xdr, side: side).fills[0].requested == 5, "Max is the potential")
    let four = DisplayTest.zoneFrame(.four, sdrOnly, side: side).fills[0]
    check(four.clipped && four.shown == 1, "4x clips to SDR white without headroom")
    let r = DisplayTest.zoneFrame(.two, xdr, side: side).fills[0].rect
    check(r.minX > 0 && r.maxX < side && r.minY > 0 && r.maxY < side, "a black strip surrounds the zone")
}

func testLaunchArguments() {
    do {
        let none = try DisplayTestOptions.parse(["--service", "x"])
        check(none == nil, "no display test without --display-test")
        let o = try DisplayTestOptions.parse(["--display-test", "fullscreen", "--display", "XDR", "--pattern", "window",
                                              "--area", "10", "--seconds", "5"])!
        check(o.kind == .fullscreen && o.display == "XDR" && o.pattern == .window && o.areaPercent == 10 && o.seconds == 5,
              "the full-screen window test for 5 seconds")
        let z = try DisplayTestOptions.parse(["--display-test", "zone", "--multiple", "4"])!
        check(z.kind == .zone && z.multiple == .four && z.seconds == nil, "the zone at 4x until closed")
        let f = try DisplayTestOptions.parse(["--display-test", "fullscreen", "--pattern", "fullfield", "--level", "max",
                                              "--sdr-nits", "100", "--starfield", "--position", "top-left"])!
        check(f.level == .max && f.sdrNits == 100 && f.starfield && f.position == .topLeft, "every pattern parameter")
    } catch { check(false, "valid arguments parse: \(error)") }
    for bad in [["--display-test", "window"], ["--display-test", "fullscreen", "--pattern", "zebra"],
                ["--display-test", "zone", "--seconds", "0"], ["--display-test", "fullscreen", "--area", "101"],
                ["--display-test", "fullscreen", "--seconds"]] {
        check((try? DisplayTestOptions.parse(bad)) == nil, "refused: \(bad.joined(separator: " "))")
    }
    let names = ["Built-in Retina Display", "Studio Display XDR"]
    check(DisplayTestOptions.resolve("1", names: names, fallback: 0) == 1, "an index")
    check(DisplayTestOptions.resolve("xdr", names: names, fallback: 0) == 1, "a part of the name, any case")
    check(DisplayTestOptions.resolve(nil, names: names, fallback: 0) == 0, "the main screen without --display")
    check(DisplayTestOptions.resolve("2", names: names, fallback: 0) == nil && DisplayTestOptions.resolve("LG", names: names, fallback: 0) == nil,
          "nothing for an unknown display")
}

func testStateFile() {
    var o = DisplayTestOptions()
    o.pattern = .steps
    let h = Headroom(current: 4.2, potential: 5, reference: 0)
    let screen = DisplayTest.Screen(name: "Studio Display XDR", id: 3, headroom: h)
    let frame = DisplayTest.frame(o, h, canvas)
    let open = DisplayTest.state(o, screen: screen, frame: frame, opened: 10, updated: 11, closed: nil, beforeOpen: sdrOnly, afterClose: nil)
    check(open["state"] as? String == "open" && open["pattern"] as? String == "steps" && open["route"] as? String == "calayer", "an open steps test")
    check((open["headroom"] as? [String: Double]) == ["current": 4.2, "potential": 5, "reference": 0], "the three headroom values")
    check(open["edr_engaged"] as? Bool == true && open["no_headroom"] as? Bool == false && open["sdr_white_nits"] is NSNull, "engaged, nits unknown")
    let patches = open["patches"] as? [[String: Any]] ?? []
    check(patches.compactMap { $0["requested"] as? Double } == [1, 1.5, 2, 3, 4, 5], "each patch's requested value")
    check((open["display"] as? [String: Any])?["id"] as? Int == 3, "the display id")

    o.pattern = .window
    o.areaPercent = 25
    let flat = Headroom(current: 1, potential: 1, reference: 0)
    let closed = DisplayTest.state(o, screen: DisplayTest.Screen(name: "LG", id: 4, headroom: flat), frame: DisplayTest.frame(o, flat, canvas),
                                   opened: 10, updated: 20, closed: 19, beforeOpen: flat, afterClose: flat)
    check(closed["state"] as? String == "closed" && closed["closed"] as? Double == 19, "a closed test")
    check((closed["parameters"] as? [String: Double]) == ["area_percent": 25], "the window area")
    check(closed["no_headroom"] as? Bool == true && closed["headroom_after_close"] != nil, "no headroom, and the reading after closing")

    var z = DisplayTestOptions()
    z.kind = .zone
    z.multiple = .max
    let zone = DisplayTest.state(z, screen: screen, frame: DisplayTest.zoneFrame(.max, h, side: 200), opened: 1, updated: 2, closed: nil,
                                 beforeOpen: nil, afterClose: nil)
    check(zone["pattern"] == nil && (zone["parameters"] as? [String: String]) == ["multiple": "max"], "the zone records its multiple")
    check(((zone["patches"] as? [[String: Any]])?.first?["shown"] as? Double) == 5, "Max shown at the potential")
}

func runDisplayTestModelTests() {
    testClippingSteps()
    testGeometry()
    testRamps()
    testZone()
    testLaunchArguments()
    testStateFile()
}
