// SPDX-License-Identifier: BSD-3-Clause
// Ace S8.2: the panel refresh plan (PanelRefresh.swift): the setting's values, the
// rates found at the current size, the mode chosen for a switch, and the unavailable case.

import Foundation

var checks = 0
func expect(_ ok: Bool, _ what: String, line: Int = #line) {
    checks += 1
    if !ok { print("FAIL line \(line): \(what)"); exit(1) }
}

/// The modes BigSurfFramebuffer lists on the KMS path with LRR on: 2880x1920 at 120 and at 60
/// (the 120 Hz timing, vtotal 4000: 60.00008 Hz), each also as the 1440x960 HiDPI mode.
func mode(_ w: Int, _ h: Int, _ hz: Double, scale: Int = 2, usable: Bool = true) -> PanelModeInfo {
    PanelModeInfo(width: w, height: h, pixelWidth: w * scale, pixelHeight: h * scale, hz: hz, usable: usable)
}
let hidpi120 = mode(1440, 960, 120), hidpi60 = mode(1440, 960, 60.00008)
let native120 = mode(2880, 1920, 120, scale: 1), native60 = mode(2880, 1920, 60.00008, scale: 1)
let lrrList = [native120, native60, hidpi120, hidpi60, mode(1680, 1120, 120)]
/// the 120 Hz modes' VRR twins (same size and nominal rate).
let twinNative120 = PanelModeInfo(width: 2880, height: 1920, pixelWidth: 2880, pixelHeight: 1920, hz: 120, twin: true)
let twinHidpi120 = PanelModeInfo(width: 1440, height: 960, pixelWidth: 2880, pixelHeight: 1920, hz: 120, twin: true)
let fixed120 = PanelRefreshTarget(hz: 120), fixed60 = PanelRefreshTarget(hz: 60)

/// Example panel modes with synthetic IDs. IOKit mode ID, points, pixels, rate. The first three are the
/// kext's listed modes (0x30000002 is the twin of 0x20000002); the others are CoreDisplay's scaled
/// modes, three per size in the order derived from 60 Hz, from fixed 120 Hz, from the twin.
let surfaceList: [(id: UInt32, width: Int, height: Int, pixelWidth: Int, pixelHeight: Int, hz: Double)] = [
    (0x20000001, 1440, 960, 2880, 1920, 60), (0x20000002, 1440, 960, 2880, 1920, 120), (0x30000002, 1440, 960, 2880, 1920, 120),
    (0x80004000, 1440, 960, 1440, 960, 60), (0x8000400d, 1440, 960, 1440, 960, 120), (0x8000401a, 1440, 960, 1440, 960, 120),
    (0x80004004, 1680, 1120, 3360, 2240, 60), (0x80004011, 1680, 1120, 3360, 2240, 120), (0x8000401e, 1680, 1120, 3360, 2240, 120),
    (0x80004005, 1760, 1173, 3520, 2346, 60), (0x80004012, 1760, 1173, 3520, 2346, 120), (0x8000401f, 1760, 1173, 3520, 2346, 120),
]
/// WindowServer's variable-refresh flag for that list as CoreDisplay's rule predicts it (scaled-mode flags not yet read on the Surface):
/// set for the twin and for the mode of each size derived from it (their timing has the twin's
/// verticalBlankingExtension), clear for the rest.
let surfaceVariable: [Int32: Bool] = Dictionary(uniqueKeysWithValues: surfaceList.map {
    (Int32(bitPattern: $0.id), [0x30000002, 0x8000401a, 0x8000401e, 0x8000401f].contains($0.id))
})
/// The list as the agent hands it to the plan, with (`variable`) or without (nil) WindowServer's flags.
func surfaceModes(_ variable: [Int32: Bool]?) -> [PanelModeInfo] {
    surfaceList.map {
        PanelModeInfo(width: $0.width, height: $0.height, pixelWidth: $0.pixelWidth, pixelHeight: $0.pixelHeight, hz: $0.hz,
                      twin: PanelModeInfo.isTwin(ioModeID: Int32(bitPattern: $0.id), variable: variable))
    }
}
func surfaceIndex(_ id: UInt32) -> Int { surfaceList.firstIndex { $0.id == id }! }

@main
struct PanelRefreshTests {
    static func main() {
        // The stored value: 120 or 60 only; anything else is no choice (the agent changes nothing).
        expect(PanelRefresh.wanted(NSNumber(value: 60)) == fixed60 && PanelRefresh.wanted(NSNumber(value: 120)) == fixed120,
               "60 and 120 (already on disk) still parse as the fixed rates")
        expect(PanelRefresh.wanted("promotion") == .promotion, "the String promotion")
        expect(PanelRefresh.wanted(nil) == nil && PanelRefresh.wanted(NSNumber(value: 90)) == nil
               && PanelRefresh.wanted("60") == nil && PanelRefresh.wanted(kCFBooleanTrue) == nil, "absent, 90, a string, a bool: nothing")

        // Rates at the current size: points and pixels both match; 60.00008 is 60.
        expect(PanelRefresh.rates(current: hidpi120, modes: lrrList) == [120, 60], "HiDPI 1440x960: 120 and 60")
        expect(PanelRefresh.rates(current: mode(1680, 1120, 120), modes: lrrList) == [120], "a scaled size with one rate")
        expect(PanelRefresh.rates(current: native120, modes: [native120, mode(2880, 1920, 60, usable: false)]) == [120],
               "a mode not usable for the desktop does not count")

        // The plan.
        expect(PanelRefresh.plan(want: fixed60, current: hidpi120, modes: lrrList) == .switchTo(3), "120 -> 60 at 1440x960: the HiDPI 60")
        expect(PanelRefresh.plan(want: fixed120, current: hidpi60, modes: lrrList) == .switchTo(2), "60 -> 120: the HiDPI 120")
        expect(PanelRefresh.plan(want: fixed60, current: native120, modes: lrrList) == .switchTo(1), "native: the native 60, not a HiDPI one")
        expect(PanelRefresh.plan(want: fixed120, current: hidpi120, modes: lrrList) == .keep, "already 120: nothing configured")
        // A mode list without 60 Hz at the current size: the plan says why instead of configuring anything.
        let only120 = [native120, hidpi120]
        guard case .unavailable(let why) = PanelRefresh.plan(want: fixed60, current: hidpi120, modes: only120) else {
            return expect(false, "no 60 Hz mode: unavailable")
        }
        expect(why == "unavailable: the panel publishes no 60 Hz mode at 1440x960 (2880x1920 pixels)", "the reason names the size: \(why)")

        // the kext's twins (fixed ID | idTwin, in 0x20000000-0x3fffffff), identified by ID.
        expect(PanelModeInfo.isTwin(ioModeID: Int32(bitPattern: 0x3da90b9e)) && !PanelModeInfo.isTwin(ioModeID: 0x2da90b9e),
               "a twin ID and its fixed ID")
        expect(!PanelModeInfo.isTwin(ioModeID: 0x10000000) && !PanelModeInfo.isTwin(ioModeID: Int32(bitPattern: 0x50000000))
               && !PanelModeInfo.isTwin(ioModeID: Int32(bitPattern: 0x90000000)) && !PanelModeInfo.isTwin(ioModeID: 0x1001),
               "the twin bit outside BigSurf's range, and an old position ID: not twins")
        // The list with the panel's twins (the 120 Hz modes listed again), the twins first.
        let vrrList = [twinNative120, twinHidpi120] + lrrList
        expect(PanelRefresh.plan(want: .promotion, current: hidpi120, modes: vrrList) == .switchTo(1), "120 -> ProMotion: the HiDPI twin")
        expect(PanelRefresh.plan(want: .promotion, current: hidpi60, modes: vrrList) == .switchTo(1), "60 -> ProMotion: the HiDPI twin")
        expect(PanelRefresh.plan(want: fixed120, current: twinHidpi120, modes: vrrList) == .switchTo(4),
               "ProMotion -> 120 is a switch to the fixed mode, not keep")
        expect(PanelRefresh.plan(want: fixed120, current: hidpi60, modes: vrrList) == .switchTo(4), "60 -> 120: the fixed one, not its twin")
        expect(PanelRefresh.plan(want: .promotion, current: twinHidpi120, modes: vrrList) == .keep, "already ProMotion: keep")
        expect(PanelRefresh.plan(want: fixed60, current: twinNative120, modes: vrrList) == .switchTo(3), "ProMotion -> 60: the native 60")
        guard case .unavailable(let noTwin) = PanelRefresh.plan(want: .promotion, current: hidpi120, modes: lrrList) else {
            return expect(false, "no twin: unavailable")
        }
        expect(noTwin == "unavailable: the panel publishes no ProMotion (variable refresh) mode at 1440x960 (2880x1920 pixels)",
               "no twin listed: unavailable, nothing configured (\(noTwin))")
        expect(PanelRefresh.offered(current: hidpi120, modes: vrrList) == [fixed120, fixed60, .promotion], "both rates and ProMotion")
        expect(PanelRefresh.offered(current: twinHidpi120, modes: vrrList) == [fixed120, fixed60, .promotion], "the same while at the twin")
        expect(PanelRefresh.offered(current: hidpi120, modes: lrrList) == [fixed120, fixed60], "no twin: no ProMotion")
        expect(PanelRefresh.offered(current: mode(1680, 1120, 120), modes: vrrList) == [fixed120], "a twin of another size does not count")
        expect(PanelRefresh.rates(current: twinHidpi120, modes: [twinHidpi120, hidpi60]) == [60], "a twin is not a fixed rate")

        // Scaled sizes: the IDs are CoreDisplay's, so the twin-derived mode is known by WindowServer's flag alone.
        let scaledTwin = Int32(bitPattern: 0x8000401f), scaledFixed = Int32(bitPattern: 0x80004012)
        expect(PanelModeInfo.isTwin(ioModeID: scaledTwin, variable: surfaceVariable)
               && !PanelModeInfo.isTwin(ioModeID: scaledFixed, variable: surfaceVariable)
               && PanelModeInfo.isTwin(ioModeID: 0x30000002, variable: surfaceVariable)
               && !PanelModeInfo.isTwin(ioModeID: 0x20000002, variable: surfaceVariable), "the flag decides, scaled or listed")
        expect(PanelModeInfo.isTwin(ioModeID: 0x30000002, variable: [:]) && !PanelModeInfo.isTwin(ioModeID: scaledTwin, variable: nil)
               && PanelModeInfo.isTwin(ioModeID: 0x30000002, variable: nil), "no flag for the ID, or no reading: the kext's ID bits")
        let surface = surfaceModes(surfaceVariable)
        let at1760 = surface[surfaceIndex(0x8000401f)], fixed1760 = surface[surfaceIndex(0x80004012)]
        expect(at1760.target == .promotion && fixed1760.target == fixed120,
               "1760x1173 on 0x8000401f runs ProMotion; its namesake 0x80004012 is fixed 120")
        for id: UInt32 in [0x8000401f, 0x8000401e, 0x8000401a, 0x30000002, 0x80004012, 0x80004004] {
            let current = surface[surfaceIndex(id)]
            expect(PanelRefresh.offered(current: current, modes: surface) == [fixed120, fixed60, .promotion],
                   "\(current.width)x\(current.height) at \(current.pixelWidth) pixels: both rates and ProMotion")
        }
        expect(PanelRefresh.plan(want: .promotion, current: fixed1760, modes: surface) == .switchTo(surfaceIndex(0x8000401f)),
               "1760 fixed 120 -> ProMotion: the twin-derived mode of 1760")
        expect(PanelRefresh.plan(want: .promotion, current: surface[surfaceIndex(0x80004004)], modes: surface)
               == .switchTo(surfaceIndex(0x8000401e)), "1680 60 -> ProMotion: the twin-derived mode of 1680")
        expect(PanelRefresh.plan(want: .promotion, current: surface[surfaceIndex(0x8000400d)], modes: surface)
               == .switchTo(surfaceIndex(0x8000401a)), "1440x960 at 1x: its own twin-derived mode, not the HiDPI twin")
        expect(PanelRefresh.plan(want: .promotion, current: surface[surfaceIndex(0x20000001)], modes: surface)
               == .switchTo(surfaceIndex(0x30000002)), "native HiDPI: the kext's twin")
        expect(PanelRefresh.plan(want: .promotion, current: at1760, modes: surface) == .keep, "1760 on the twin-derived mode: keep")
        expect(PanelRefresh.plan(want: fixed120, current: at1760, modes: surface) == .switchTo(surfaceIndex(0x80004012)),
               "1760 ProMotion -> 120: the fixed-derived mode")
        expect(PanelRefresh.plan(want: fixed60, current: at1760, modes: surface) == .switchTo(surfaceIndex(0x80004005)), "1760 ProMotion -> 60")
        expect(PanelRefresh.verify(want: .promotion, now: at1760, complete: 0) == nil
               && PanelRefresh.verify(want: .promotion, now: fixed1760, complete: 0) != nil, "the readback tells the two 120 Hz modes of 1760 apart")
        // Without WindowServer's flags only the kext's listed twin is known: ProMotion at the native size alone.
        let unflagged = surfaceModes(nil)
        expect(PanelRefresh.offered(current: unflagged[surfaceIndex(0x8000401f)], modes: unflagged) == [fixed120, fixed60]
               && PanelRefresh.offered(current: unflagged[surfaceIndex(0x20000002)], modes: unflagged) == [fixed120, fixed60, .promotion],
               "no flags: no ProMotion at a scaled size, still at the native one")

        // The vocabulary aced reads.
        expect(PanelRefresh.vocabulary([fixed120, fixed60]) == ["panel-refresh", "panel-refresh-120", "panel-refresh-60"], "both rates")
        expect(PanelRefresh.vocabulary([fixed120]) == ["panel-refresh", "panel-refresh-120"], "120 only")
        expect(PanelRefresh.vocabulary([PanelRefreshTarget(hz: 144), fixed120]) == ["panel-refresh", "panel-refresh-120"],
               "a rate Ace does not offer is not reported")
        expect(PanelRefresh.vocabulary(nil).isEmpty, "no built-in display: no entries")
        expect(PanelRefresh.vocabulary([fixed120, fixed60], runs: fixed120, failed: fixed60)
               == ["panel-refresh", "panel-refresh-120", "panel-refresh-60", "panel-refresh-runs-120", "panel-refresh-failed-60"],
               "the rate the panel runs and the switch that did not take")
        expect(PanelRefresh.vocabulary([fixed120, fixed60, .promotion], runs: .promotion, failed: .promotion)
               == ["panel-refresh", "panel-refresh-120", "panel-refresh-60", "panel-refresh-promotion",
                   "panel-refresh-runs-promotion", "panel-refresh-failed-promotion"], "ProMotion offered, running, failed")
        expect(PanelRefresh.vocabulary(nil, runs: fixed120).isEmpty, "no built-in display: no readback either")

        // The readback after a configuration (run-1121b: completed, the panel stayed at 120.00 Hz).
        expect(PanelRefresh.verify(want: fixed60, now: hidpi60, complete: 0) == nil, "the panel runs 60: switched")
        expect(PanelRefresh.verify(want: fixed60, now: hidpi120, complete: 0)
               == "not switched: the panel runs 120.00 Hz after the configuration", "completed at 120: not switched")
        expect(PanelRefresh.verify(want: fixed60, now: hidpi60, complete: 1000) == "complete: CGError 1000", "an error is reported")
        expect(PanelRefresh.verify(want: fixed120, now: nil, complete: 0)?.hasPrefix("not switched") == true, "no current mode")
        expect(PanelRefresh.verify(want: .promotion, now: twinHidpi120, complete: 0) == nil, "the panel runs the twin: switched")
        expect(PanelRefresh.verify(want: .promotion, now: hidpi120, complete: 0)
               == "not switched: the panel runs 120.00 Hz after the configuration", "left at fixed 120: not ProMotion")
        expect(PanelRefresh.verify(want: fixed120, now: twinHidpi120, complete: 0)
               == "not switched: the panel runs 120.00 Hz (variable refresh) after the configuration", "left at the twin: not fixed 120")

        // Reapply on a reconfiguration only inside the window after start or unlock, with budget, at the other rate.
        expect(PanelRefresh.reapplies(want: fixed60, runs: fixed120, sinceArm: 3, left: 2), "a login restore to 120: reapplied")
        expect(!PanelRefresh.reapplies(want: fixed60, runs: fixed60, sinceArm: 3, left: 2), "already at 60: nothing")
        expect(!PanelRefresh.reapplies(want: fixed60, runs: fixed120, sinceArm: 3, left: 0), "budget spent: not fought")
        expect(!PanelRefresh.reapplies(want: fixed60, runs: fixed120, sinceArm: 61, left: 2), "after the window (System Settings): not fought")
        expect(!PanelRefresh.reapplies(want: nil, runs: fixed120, sinceArm: 3, left: 2), "nothing stored: nothing")
        expect(PanelRefresh.reapplies(want: .promotion, runs: fixed120, sinceArm: 3, left: 2), "a login restore to fixed 120 under ProMotion")
        print("PASS panel refresh: \(checks) checks")
    }
}
