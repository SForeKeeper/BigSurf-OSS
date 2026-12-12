// SPDX-License-Identifier: BSD-3-Clause
// Ace S10: the frame meter's arithmetic, free of system calls so the host test runs it as is.
//
// Panel side. The display driver keeps the internal panel's newest committed flips
// (debug.bigsurfxe_display_flips, FlipDump in kexts/BigSurfXe/glue/xnu/display/bsxe_display_xnu.cpp: a 32-byte
// header with `recorded`, every flip written since the bridge started, then the samples oldest first, 32 bytes each
// with the flip's mach tick first) and the newest one alone (debug.bigsurfxe_display_flip_last, 40 bytes: `recorded`,
// then that sample). FlipTracker takes the samples new since its last reading: `recorded` says how many; more new
// flips than the dump holds are `lost`; `recorded` going down is a bridge restart, after which every sample is new.
// The 32-bit seq inside a sample is not used, so its wrap changes nothing.
//
// A window is the last second of flips. Its intervals are the gaps between consecutive flips whose later flip is in
// the window. A gap of 100 ms or more is a pause (an idle desktop), counted and left out of the distribution, as the
// plugin's frame ledger does. Each interval goes to the bucket of its length in panel periods (round(d / P), 1, 2, 3,
// 4+). The meter's own redraw makes a flip on an idle desktop: a flip within 3 periods after one of the meter's
// updates, whose previous flip is a pause before it, is the meter's, counted apart and left out with the interval
// that starts at it.
//
// App side. The plugin in the process the meter names publishes its frames every half second as four words
// (userspace/BigSurfMetal/plugin/nvmtl_live.h nvlv_pack); AppWindow reads them back.
import Foundation

public enum FrameMeterCore {
    public static let pauseNs: UInt64 = 100_000_000
    public static let windowNs: UInt64 = 1_000_000_000
    public static let dumpHeaderBytes = 32, sampleBytes = 32

    /// A FlipDump: `recorded` and the samples' ticks, oldest first. nil when malformed.
    public static func parseDump(_ d: [UInt8]) -> (recorded: UInt64, ticks: [UInt64])? {
        guard d.count >= dumpHeaderBytes, d[0] == 0x42, d[1] == 0x53, d[2] == 0x58, d[3] == 0x46 else { return nil }   // "BSXF"
        func u32(_ o: Int) -> UInt32 { (0..<4).reduce(0) { $0 | UInt32(d[o + $1]) << (8 * UInt32($1)) } }
        func u64(_ o: Int) -> UInt64 { (0..<8).reduce(0) { $0 | UInt64(d[o + $1]) << (8 * UInt64($1)) } }
        let header = Int(u32(8)), size = Int(u32(12)), count = Int(u32(16))
        guard header >= dumpHeaderBytes, size >= 8, d.count >= header + count * size else { return nil }
        return (u64(24), (0..<count).map { u64(header + $0 * size) })
    }
    /// A FlipLast reading: `recorded` and the newest flip's tick.
    public static func parseLast(_ d: [UInt8]) -> (recorded: UInt64, tick: UInt64)? {
        guard d.count >= 16 else { return nil }
        func u64(_ o: Int) -> UInt64 { (0..<8).reduce(0) { $0 | UInt64(d[o + $1]) << (8 * UInt64($1)) } }
        return (u64(0), u64(8))
    }
}

/// The flips the meter has seen, newest last, as nanoseconds; kept for a little more than one window.
public struct FlipTracker {
    public private(set) var lastRecorded: UInt64 = 0
    public private(set) var flips: [UInt64] = []
    public private(set) var lost: UInt64 = 0, restarts = 0
    public var keepNs: UInt64 = 12_000_000_000   // the record action takes 10 s from here
    public init() {}

    /// A reading of the dump (ticks already in ns). Returns the number of new flips taken.
    @discardableResult
    public mutating func ingest(recorded: UInt64, ticks: [UInt64]) -> Int {
        if recorded == lastRecorded { return 0 }
        var new: UInt64
        if recorded < lastRecorded { restarts += 1; flips.removeAll(); new = recorded }   // the bridge started again
        else { new = recorded - lastRecorded }
        if lastRecorded == 0 && restarts == 0 { new = UInt64(ticks.count) }                // the first reading
        lastRecorded = recorded
        if new > UInt64(ticks.count) { if !flips.isEmpty { lost += new - UInt64(ticks.count) }; new = UInt64(ticks.count) }
        let newest = flips.last
        let fresh = ticks.suffix(Int(new)).filter { tick in newest.map { tick > $0 } ?? true }
        flips.append(contentsOf: fresh)
        if let newest = flips.last, newest > keepNs { flips.removeAll { $0 < newest - keepNs } }
        return fresh.count
    }
}

public struct FlipWindow: Equatable {
    public var flips = 0, own = 0, pauses = 0
    public var intervals: [UInt64] = []   // ns, oldest first
    public var buckets = [0, 0, 0, 0]     // 1P, 2P, 3P, 4P+
    public var medianMs: Double { intervals.isEmpty ? 0 : Double(intervals.sorted()[intervals.count / 2]) / 1e6 }
    public var worstMs: Double { Double(intervals.max() ?? 0) / 1e6 }
}

extension FrameMeterCore {
    /// The window (now - 1 s, now] of `flips` (ns, ascending), `periodNs` the panel period, `updates` the meter's own
    /// redraw times (ns).
    public static func window(_ flips: [UInt64], now: UInt64, periodNs: UInt64, updates: [UInt64]) -> FlipWindow {
        var w = FlipWindow()
        let start = now > windowNs ? now - windowNs : 0
        guard let first = flips.firstIndex(where: { $0 > start && $0 <= now }) else { return w }
        let P = max(periodNs, 1)
        func own(_ i: Int) -> Bool {
            let f = flips[i]
            let pausedBefore = i == 0 || f - flips[i - 1] >= pauseNs
            return pausedBefore && updates.contains { $0 <= f && f - $0 <= 3 * P }
        }
        var i = first
        while i < flips.count && flips[i] <= now {
            if own(i) { w.own += 1; i += 1; continue }
            w.flips += 1
            if i > 0 && !own(i - 1) {
                let d = flips[i] - flips[i - 1]
                if d >= pauseNs { w.pauses += 1 }
                else {
                    w.intervals.append(d)
                    let n = Int((d + P / 2) / P)
                    w.buckets[min(max(n, 1), 4) - 1] += 1
                }
            }
            i += 1
        }
        return w
    }

    /// The panel's two lines. A window without a single interval reads exactly as an empty one: nothing moved, only
    /// isolated flips came, each after a pause (the meter's own redraw, whether or not it was recognised as its own,
    /// or a stray compositor frame). So an idle desktop's text never changes and the meter never redraws it: a stray
    /// flip would otherwise change the text twice (entering and leaving the second), and each of those redraws makes
    /// a flip of its own that can start the next change (, Surface 2026-11-21: 3 redraws per 10 s on an idle
    /// desktop, isolated flips 357-1301 ms apart).
    public static func panelLines(_ w: FlipWindow, hz: Double, lost: UInt64) -> [String] {
        let moving = !w.intervals.isEmpty
        let b = moving ? w.buckets : [0, 0, 0, 0]
        return [String(format: "panel %3d fps  %.0f Hz  med %.1f  worst %.1f ms", moving ? w.flips : 0, hz,
                       moving ? w.medianMs : 0, moving ? w.worstMs : 0),
                "periods 1:\(b[0]) 2:\(b[1]) 3:\(b[2]) 4+:\(b[3])  pauses \(moving ? w.pauses : 0)" + (lost > 0 ? "  lost \(lost)" : "")]
    }
}

/// The named app's side of the readout: the newest window its plugin published, and when it last published one.
/// The plugin publishes from its commits only, so an app that stopped drawing leaves its last window in the notify
/// state; a window whose seq has not moved for `staleNs` is old and reads as 0 fps. What the app's last window with
/// any work in it showed stays known while it is idle: an app that commits and presents no drawable (OpenGL through
/// Metal, Chess) keeps reading `no drawable presents` between its redraws.
public struct AppTracker {
    public static let staleNs: UInt64 = 1_250_000_000   // two publish periods (NVLV_PUBLISH_NS) and a quarter
    public private(set) var window: AppWindow?
    public private(set) var answeredAt: UInt64 = 0
    public private(set) var commitsOnly = false
    public init() {}

    /// Two readings of the words, one after the other. Unequal readings mean the plugin wrote in between (it writes
    /// w3..w0) and are dropped; all-zero words mean it has published nothing. True the first time the process answers.
    @discardableResult
    public mutating func read(_ a: [UInt64], _ b: [UInt64], now: UInt64) -> Bool {
        guard b.count >= 4, a == b, b[0] != 0 else { return false }
        let w = AppWindow(words: b)
        let first = window == nil
        if first || w.seq != window?.seq {
            answeredAt = now
            if w.frames + w.commits + w.presents > 0 { commitsOnly = w.frames + w.presents == 0 }
        }
        window = w
        return first
    }

    public func lines(name: String, now: UInt64) -> [String] {
        let n = String(name.prefix(14))
        guard let a = window else { return ["\(n): no Metal frames"] }   // the plugin has not answered since naming
        if now - answeredAt > Self.staleNs || a.frames + a.commits + a.presents == 0 {
            return [commitsOnly ? "\(n)  no drawable presents  0 commits/s" : "\(n): 0 fps"]
        }
        // Commits with no drawable present: OpenGL through Metal, or rendering that another process shows. The
        // presents are counted from the moment the process is named, so the first window says this too.
        if a.frames + a.presents == 0 { return ["\(n)  no drawable presents  \(a.rate(a.commits)) commits/s"] }
        if a.warmingUp { return ["\(n): Metal numbers warming up"] }
        // Presents QuartzCore has not answered (a layer that is not on a display): there is no frame count.
        if a.frames + a.dropped == 0 { return ["\(n)  \(a.rate(a.presents)) presents/s, no shown times  \(a.rate(a.commits)) commits/s"] }
        return [String(format: "%@  %d fps  %d commits/s", n, a.rate(a.frames), a.rate(a.commits))
                    + (a.dropped > 0 ? "  \(a.rate(a.dropped)) not shown" : ""),
                String(format: "  enc %.2f  gpu %.2f ms/frame  max gpu %.1f", a.encMsPerFrame, a.gpuMsPerFrame, Double(a.gpuMaxUs) / 1000),
                "  late(\(a.periodMultiple)P+) \(a.late): gpu \(a.lateGpu) wait \(a.lateWait) enc \(a.lateEnc) sum \(a.lateSum) other \(a.lateNone)"]
    }
}

/// One window of the named app's frames (nvmtl_live.h nvlv_pack). A frame is a drawable QuartzCore reported shown
/// later than the one before it, which is what Apple's Metal HUD counts; `presents` are the app's presents of that
/// layer and `dropped` those reported with no time or with the time of a drawable already counted. The plugin closes
/// a window at its first commit half a second after it opened, so the window is `windowUs` long, a little over half
/// a second, and `rate` is a count over that length. A plugin that publishes four words leaves the three 0.
public struct AppWindow: Equatable {
    public var frames = 0, commits = 0, late = 0, seq = 0, presents = 0, dropped = 0, windowUs = 0
    public var encUs = 0, gpuUs = 0, encMaxUs = 0, gpuMaxUs = 0, waitUs = 0
    public var lateGpu = 0, lateWait = 0, lateEnc = 0, lateSum = 0, lateNone = 0, periodMultiple = 1

    public init(words w: [UInt64]) {
        func f(_ v: UInt64, _ shift: UInt64, _ bits: UInt64) -> Int { Int((v >> shift) & ((1 << bits) - 1)) }
        guard w.count >= 4 else { return }
        frames = f(w[0], 48, 16); commits = f(w[0], 32, 16); late = f(w[0], 16, 16); seq = f(w[0], 0, 16)
        encUs = f(w[1], 32, 32); gpuUs = f(w[1], 0, 32)
        encMaxUs = f(w[2], 48, 16); gpuMaxUs = f(w[2], 32, 16); waitUs = f(w[2], 0, 32)
        lateGpu = f(w[3], 52, 12); lateWait = f(w[3], 40, 12); lateEnc = f(w[3], 28, 12); lateSum = f(w[3], 16, 12)
        lateNone = f(w[3], 4, 12); periodMultiple = max(f(w[3], 0, 4), 1)
        if w.count >= 5 { presents = f(w[4], 48, 16); dropped = f(w[4], 32, 16); windowUs = f(w[4], 0, 32) }
    }
    /// Per second: the count over the window's own length (twice the count for a plugin that does not publish it).
    public func rate(_ count: Int) -> Int {
        windowUs > 0 ? Int((Double(count) * 1e6 / Double(windowUs)).rounded()) : count * 2
    }
    /// The first window after the meter named the process is classified against the panel period, not the app's.
    public var warmingUp: Bool { seq <= 1 }
    public var encMsPerFrame: Double { frames > 0 ? Double(encUs) / 1000 / Double(frames) : 0 }
    public var gpuMsPerFrame: Double { frames > 0 ? Double(gpuUs) / 1000 / Double(frames) : 0 }
}

/// Decides when the meter's counters go to the agent's state plist while it runs: at most once per `minIntervalNs`,
/// and only when a value differs from the last written one (an idle desktop changes nothing, so writes nothing).
public struct StateWriteGate {
    public static let minIntervalNs: UInt64 = 1_000_000_000
    private var lastWrite: UInt64 = 0, written: [Int] = [], wrote = false
    public init() {}
    /// `values`: the counters in a fixed order. True when the caller should write now (the gate then counts them as written).
    public mutating func shouldWrite(now: UInt64, values: [Int]) -> Bool {
        if wrote && (values == written || now - lastWrite < Self.minIntervalNs) { return false }
        wrote = true; lastWrite = now; written = values
        return true
    }
}
