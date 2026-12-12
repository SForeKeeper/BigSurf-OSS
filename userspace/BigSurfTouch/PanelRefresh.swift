// SPDX-License-Identifier: BSD-3-Clause
// Ace S8.2: the built-in panel's refresh rate, a manual 120 Hz / 60 Hz choice.
//
// Setting: PanelRefreshRate (Int 120 or 60, or the String "promotion"; absent: the agent changes nothing) in the
// agent domain org.bigsurf.touch-keyboard, written by aced (display.panel-refresh,
// AgentPreferences) with the Darwin notification org.bigsurf.touch-keyboard.settings.
// The agent applies it at start (each login: that is how the choice outlives a reboot)
// and on that notification, as one CoreGraphics configuration of the built-in display:
// the mode of the current size (points and pixels) at the other rate, completed with
// kCGConfigureForSession. A session configuration is not a permanent one, so CoreDisplay
// does not record a startup mode (, BigSurfFramebuffer startupAction) and the boot's
// rate stays the claim's (bigsurf-xe-display-hz); boot arguments are never touched.
//
// What the display stack publishes: on the KMS path the framebuffer lists the bridge's
// modes (BigSurfFramebuffer getDisplayModes -> kms_.modes). With LRR on (B1,
// bigsurf-xe-display-lrr absent or 1) the panel's 60 Hz is its 120 Hz timing with vtotal
// 4000 at the native size, and a change between them is a fastset (B2: 9.6-18.3 ms,
// the plane kept). The agent reports the rates it finds at the current size to aced as
// vocabulary entries panel-refresh-<Hz>, beside panel-refresh (it performs the switch);
// aced refuses a rate the panel does not publish.
//
// Written is not applied (run-1121b: aced said applied while the panel ran 120.00 Hz). The
// agent reads the current mode back after each configuration and counts a switch only when
// the panel runs the wanted rate; it reports the rate the panel runs (panel-refresh-runs-<Hz>)
// and a switch that did not take (panel-refresh-failed-<Hz>), and aced calls the stored rate
// applied only while the panel runs it. In a session that is not active (the lock screen after
// an auto-login with autoLoginUserScreenLocked, or fast user switching) the agent waits and
// applies at the unlock; a display reconfiguration shortly after the agent starts or the session
// unlocks that leaves the panel at the other rate (CoreDisplay restoring the user's saved mode)
// is answered with the stored rate again, a bounded number of times.
//
// ProMotion: PanelRefreshRate may also be the String "promotion", the panel's variable-refresh
// mode. The Display kext lists a mode's VRR twin as a second mode of the same size and nominal rate
// whose IOKit ID is the fixed ID | idTwin (, drivers/Display/KmsHead.hpp: every listed ID is in
// idBase 0x20000000-0x3fffffff, idTwin 0x10000000); on the panel 120 Hz has a twin, 60 Hz none.
// The plan matches (size, rate, fixed or twin), so 120 is the fixed 120 Hz mode and promotion its
// twin. The agent reports panel-refresh-promotion while the twin is listed at the current size,
// panel-refresh-runs-promotion while the panel runs it and panel-refresh-failed-promotion.
//
// Which mode is a twin. The kext's ID bit answers only for the modes the kext lists: the panel's
// 2880x1920 timings, at 1x or as 1440x960 HiDPI. Every other size of System Settings > Displays is
// a scaled mode (a head buffer of that size, stretched by the plane scaler) that CoreDisplay derives
// from each listed timing and numbers itself, 0x80003000 and up (IOFBBuildModeList, 25G241).
// At such a size the 60 Hz, the 120 Hz and the twin-derived mode have IDs without the kext's bits,
// and the two 120 Hz ones agree in size, rate and IOKit flags (0x800003 on the Surface, 25G241).
// What tells them apart is WindowServer's own variable-refresh flag of a mode: CoreDisplay sets it
// for an IOKit mode whose detailed timing has a verticalBlankingExtension (build_mode_list_if_needed,
// 25G241), which is the field the kext gives its twin timing and recognises a twin-derived scaled
// timing by (KmsHead::scaledTiming). So the agent reads that flag for every mode
// (PanelRefreshAgent.variableModes, SkyLight) and uses the kext's ID bit only for a mode SkyLight
// does not answer for. Without SkyLight's calls ProMotion is offered at the native size alone.
import AppKit
import CoreGraphics
import Foundation

/// A choice the agent applies: a fixed rate, or the variable-refresh twin of a rate (ProMotion).
public struct PanelRefreshTarget: Equatable {
    public var hz: Int, variable: Bool
    public init(hz: Int, variable: Bool = false) { self.hz = hz; self.variable = variable }
    public static let promotion = PanelRefreshTarget(hz: 120, variable: true)
    /// aced's choice id and the vocabulary suffix: "120", "60" or "promotion".
    public var id: String { self == .promotion ? "promotion" : variable ? "vrr-\(hz)" : String(hz) }
    public var title: String { self == .promotion ? "ProMotion" : variable ? "\(hz) Hz variable" : "\(hz) Hz" }
}

/// One CGDisplayMode as the plan reads it.
public struct PanelModeInfo: Equatable {
    public var width: Int, height: Int, pixelWidth: Int, pixelHeight: Int
    public var hz: Double
    public var usable: Bool
    /// The mode runs the panel's variable-refresh timing: the Display kext's twin of a fixed mode
    ///, or a scaled mode CoreDisplay derived from that twin. Set by isTwin(ioModeID:variable:).
    public var twin: Bool
    public init(width: Int, height: Int, pixelWidth: Int, pixelHeight: Int, hz: Double, usable: Bool = true, twin: Bool = false) {
        self.width = width; self.height = height; self.pixelWidth = pixelWidth; self.pixelHeight = pixelHeight
        self.hz = hz; self.usable = usable; self.twin = twin
    }
    /// The rate in whole Hz (60.00008 is 60); 0 when the mode states none.
    public var rate: Int { hz > 0 ? Int(hz.rounded()) : 0 }
    public var target: PanelRefreshTarget { PanelRefreshTarget(hz: rate, variable: twin) }
    /// Whether IOKit mode ID `id` is a BigSurf Display twin: in idBase's range (0x20000000-0x3fffffff)
    /// with idTwin (0x10000000) set (drivers/Display/KmsHead.hpp).
    public static func isTwin(ioModeID id: Int32) -> Bool {
        let u = UInt32(bitPattern: id)
        return u & 0xe0000000 == 0x20000000 && u & 0x10000000 != 0
    }
    /// Whether the mode with IOKit ID `id` is variable refresh. `variable` is WindowServer's flag by
    /// IOKit mode ID (PanelRefreshAgent.variableModes), which also covers the scaled modes. The kext's
    /// ID bits answer first for its own listed modes, so a missing or contrary flag never hides the twin.
    public static func isTwin(ioModeID id: Int32, variable: [Int32: Bool]?) -> Bool {
        isTwin(ioModeID: id) || variable?[id] == true
    }
    func sameSize(_ o: PanelModeInfo) -> Bool {
        width == o.width && height == o.height && pixelWidth == o.pixelWidth && pixelHeight == o.pixelHeight
    }
}

public enum PanelRefreshPlan: Equatable {
    /// The current mode already runs the rate.
    case keep
    /// Configure the mode at this index of the list.
    case switchTo(Int)
    case unavailable(String)
}

public enum PanelRefresh {
    public static let key = "PanelRefreshRate"
    public static let rates = [120, 60]
    /// Everything the agent applies: the fixed rates and ProMotion.
    public static let targets = rates.map { PanelRefreshTarget(hz: $0) } + [.promotion]
    /// The vocabulary entry that says the agent performs the switch at all.
    public static let capability = "panel-refresh"
    public static func entry(_ t: PanelRefreshTarget) -> String { "panel-refresh-\(t.id)" }

    /// The stored choice: the Int 120 or 60, or the String "promotion"; nil otherwise (the agent changes nothing).
    public static func wanted(_ value: Any?) -> PanelRefreshTarget? {
        if let s = value as? String { return s == PanelRefreshTarget.promotion.id ? .promotion : nil }
        guard let n = value as? NSNumber, CFGetTypeID(n) == CFNumberGetTypeID(), rates.contains(n.intValue) else { return nil }
        return PanelRefreshTarget(hz: n.intValue)
    }

    /// The fixed rates published at the current mode's size, highest first.
    public static func rates(current: PanelModeInfo, modes: [PanelModeInfo]) -> [Int] {
        let found = Set((modes + [current]).filter { $0.usable && !$0.twin && $0.sameSize(current) && $0.rate > 0 }.map { $0.rate })
        return found.sorted(by: >)
    }

    /// The choices published at the current mode's size: the fixed rates, then ProMotion when its twin is listed.
    public static func offered(current: PanelModeInfo, modes: [PanelModeInfo]) -> [PanelRefreshTarget] {
        let twin = (modes + [current]).contains { $0.usable && $0.sameSize(current) && $0.target == .promotion }
        return rates(current: current, modes: modes).map { PanelRefreshTarget(hz: $0) } + (twin ? [.promotion] : [])
    }

    public static func plan(want: PanelRefreshTarget, current: PanelModeInfo, modes: [PanelModeInfo]) -> PanelRefreshPlan {
        if current.target == want { return .keep }
        if let i = modes.firstIndex(where: { $0.usable && $0.sameSize(current) && $0.target == want }) { return .switchTo(i) }
        return .unavailable("unavailable: the panel publishes no "
                            + (want.variable ? "\(want.title) (variable refresh)" : want.title) + " mode at \(current.width)x\(current.height)"
                            + (current.pixelWidth != current.width ? " (\(current.pixelWidth)x\(current.pixelHeight) pixels)" : ""))
    }

    public static func runsEntry(_ t: PanelRefreshTarget) -> String { "panel-refresh-runs-\(t.id)" }
    public static func failedEntry(_ t: PanelRefreshTarget) -> String { "panel-refresh-failed-\(t.id)" }

    /// The vocabulary entries for the choices found, the mode the panel runs and a choice whose
    /// switch did not take; none without a built-in display.
    public static func vocabulary(_ offered: [PanelRefreshTarget]?, runs: PanelRefreshTarget? = nil,
                                  failed: PanelRefreshTarget? = nil) -> [String] {
        guard let offered else { return [] }
        return [capability] + offered.filter { targets.contains($0) }.map(entry)
            + (runs.map { $0.hz > 0 && $0.hz < 1000 ? [runsEntry($0)] : [] } ?? []) + (failed.map { [failedEntry($0)] } ?? [])
    }

    /// The readback after a configuration: nil when the panel runs `want`, else why the switch did not take.
    public static func verify(want: PanelRefreshTarget, now: PanelModeInfo?, complete: Int32) -> String? {
        guard complete == 0 else { return "complete: CGError \(complete)" }
        guard let now else { return "not switched: no current mode after the configuration" }
        return now.target == want ? nil
            : String(format: "not switched: the panel runs %.2f Hz%@ after the configuration", now.hz, now.twin ? " (variable refresh)" : "")
    }

    /// Whether a display reconfiguration reapplies the stored rate: within `window` seconds of the
    /// agent's start or the session's unlock, while reapplies are left and the panel runs another rate.
    public static let reapplyWindow: Double = 60, reapplyBudget = 2
    public static func reapplies(want: PanelRefreshTarget?, runs: PanelRefreshTarget?, sinceArm: Double, left: Int) -> Bool {
        guard let want, left > 0, sinceArm >= 0, sinceArm <= reapplyWindow else { return false }
        return runs != want
    }
}
