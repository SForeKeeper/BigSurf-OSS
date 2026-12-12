// SPDX-License-Identifier: BSD-3-Clause
// StatusCollector keeps these counters and battery samples across collections
// on the engine queue. Each tracker derives readings from successive samples.
import Foundation

// MARK: delta trackers

/// Wrap-safe 32-bit RAPL energy counter delta tracker for `kern.bigsurf_sched.energy`.
/// Linux `drivers/powercap/intel_rapl_common.c`: `MSR_PKG_ENERGY_STATUS` (0x611), `MSR_PP0_ENERGY_STATUS` (0x639),
/// `MSR_PP1_ENERGY_STATUS` (0x641), and `MSR_PLATFORM_ENERGY_STATUS` (0x64d) are 32-bit counters in units of `1/2^ESU` J.
struct EnergyDeltaTracker {
    static let maxWindowNs: UInt64 = 300_000_000_000

    struct Sample: Equatable {
        var timeNs: UInt64
        var esu: Int
        var pkg: UInt32
        var pp0: UInt32?
        var pp1: UInt32?
        var psys: UInt32?
    }

    struct Rates: Equatable {
        var atTimeNs: UInt64
        var pkg: Double
        var pp0: Double?
        var pp1: Double?
        var psys: Double?
    }

    private var previous: Sample?
    private var latest: Rates?

    mutating func reset() {
        previous = nil
        latest = nil
    }

    mutating func step(_ sample: Sample) -> Rates? {
        if let prev = previous, sample == prev, let latest, latest.atTimeNs == sample.timeNs {
            return latest
        }
        guard let prev = previous, sample.esu == prev.esu, sample.timeNs >= prev.timeNs else {
            previous = sample
            latest = nil
            return nil
        }
        if sample.timeNs == prev.timeNs {
            return latest?.atTimeNs == sample.timeNs ? latest : nil
        }
        let dtNs = sample.timeNs - prev.timeNs
        guard dtNs <= Self.maxWindowNs else {
            previous = sample
            latest = nil
            return nil
        }
        let scale = Double(UInt64(1) << sample.esu) * (Double(dtNs) / 1e9)
        func watts(_ prevRaw: UInt32?, _ curRaw: UInt32?) -> Double? {
            guard let p = prevRaw, let c = curRaw else { return nil }
            let delta = c &- p
            return Double(delta) / scale
        }
        let computed = Rates(
            atTimeNs: sample.timeNs,
            pkg: Double(sample.pkg &- prev.pkg) / scale,
            pp0: watts(prev.pp0, sample.pp0),
            pp1: watts(prev.pp1, sample.pp1),
            psys: watts(prev.psys, sample.psys)
        )
        previous = sample
        latest = computed
        return computed
    }
}

/// Wrap-safe 32-bit RC6/MC6 residency tracker for `debug.bigsurfxe_gpu_power`.
/// Linux `drivers/gpu/drm/xe/xe_gt_idle.c` (`xe_gt_idle_residency_msec`): hardware residency registers
/// (`GT_GFX_RC6`, `MTL_MEDIA_MC6`) tick in `1.28 us` units (`1280 ns`) and wrap at 32 bits (~5497 s).
struct GtResidencyTracker {
    static let maxWindowNs: UInt64 = 300_000_000_000

    private var previousUptimeNs: UInt64?
    private var previousCounters: [Int: UInt32] = [:]
    private var latestAtUptimeNs: UInt64?
    private var latestReadings: [Int: Reading] = [:]

    mutating func reset() {
        previousUptimeNs = nil
        previousCounters = [:]
        latestAtUptimeNs = nil
        latestReadings = [:]
    }

    mutating func step(gts: [Int: Outcome<Value.GtSample>], uptimeNs: UInt64) -> [Int: Reading] {
        var currentCounters: [Int: UInt32] = [:]
        for (gt, outcome) in gts {
            if case .ok(let s) = outcome { currentCounters[gt] = s.residency }
        }
        if let prevUp = previousUptimeNs, uptimeNs == prevUp, currentCounters == previousCounters {
            return latestAtUptimeNs == uptimeNs ? latestReadings : [:]
        }
        guard let prevUp = previousUptimeNs, uptimeNs > prevUp, uptimeNs - prevUp <= Self.maxWindowNs else {
            previousUptimeNs = uptimeNs
            previousCounters = currentCounters
            latestAtUptimeNs = nil
            latestReadings = [:]
            return [:]
        }
        let dtUs = Double(uptimeNs - prevUp) / 1000.0
        var out: [Int: Reading] = [:]
        for (gt, cur) in currentCounters {
            if let prev = previousCounters[gt] {
                let ticks = cur &- prev
                let rc6Us = Double(ticks) * 1.28
                let pct = min(100.0, max(0.0, rc6Us * 100.0 / dtUs))
                out[gt] = .number((pct * 10).rounded() / 10)
            }
        }
        previousUptimeNs = uptimeNs
        previousCounters = currentCounters
        latestAtUptimeNs = uptimeNs
        latestReadings = out
        return out
    }
}

/// Wrap-safe 32-bit panel flip counter rate tracker for slot 0 of `debug.bigsurfxe_display_flip_heads`.
struct FlipRateTracker {
    static let maxWindowNs: UInt64 = 300_000_000_000

    private var previous: (count: UInt32, uptimeNs: UInt64)?
    private var latest: (uptimeNs: UInt64, fps: Double)?

    mutating func reset() {
        previous = nil
        latest = nil
    }

    mutating func step(count: UInt32, uptimeNs: UInt64) -> Reading {
        if let prev = previous, prev.count == count, prev.uptimeNs == uptimeNs {
            if let latest, latest.uptimeNs == uptimeNs { return .number(latest.fps) }
            return .unavailable("priming: waiting for the second flip-head sample")
        }
        guard let prev = previous, uptimeNs > prev.uptimeNs, uptimeNs - prev.uptimeNs <= Self.maxWindowNs else {
            previous = (count, uptimeNs)
            latest = nil
            return .unavailable("priming: waiting for the second flip-head sample")
        }
        let flips = count &- prev.count
        let dtSec = Double(uptimeNs - prev.uptimeNs) / 1e9
        let fps = (Double(flips) / dtSec * 10).rounded() / 10
        previous = (count, uptimeNs)
        latest = (uptimeNs, fps)
        return .number(fps)
    }
}

/// Wrap-safe 32-bit per-CPU XNU statclock tick delta tracker (`host_processor_info(PROCESSOR_CPU_LOAD_INFO)`).
struct CpuTickDeltaTracker {
    static let maxWindowNs: UInt64 = 300_000_000_000

    private var previous: [Int: (ticks: CpuCoreTicks, uptimeNs: UInt64)] = [:]
    private var latest: [Int: (uptimeNs: UInt64, pct: Double)] = [:]

    mutating func reset() {
        previous = [:]
        latest = [:]
    }

    mutating func step(ticks: [CpuCoreTicks]?, uptimeNs: UInt64) -> [Int: Reading] {
        guard let ticks, !ticks.isEmpty else {
            reset()
            return [:]
        }
        var out: [Int: Reading] = [:]
        for (core, cur) in ticks.enumerated() {
            guard let prev = previous[core], uptimeNs >= prev.uptimeNs, uptimeNs - prev.uptimeNs <= Self.maxWindowNs else {
                previous[core] = (cur, uptimeNs)
                latest[core] = nil
                out[core] = .unavailable("priming: waiting for the second PROCESSOR_CPU_LOAD_INFO sample")
                continue
            }
            let dUser = UInt64(cur.user &- prev.ticks.user)
            let dSys = UInt64(cur.system &- prev.ticks.system)
            let dNice = UInt64(cur.nice &- prev.ticks.nice)
            let dIdle = UInt64(cur.idle &- prev.ticks.idle)
            let busy = dUser + dSys + dNice
            let total = busy + dIdle
            guard total > 0 else {
                // Keep `previous[core]` until at least one statclock tick advances on this core.
                if let cached = latest[core], uptimeNs >= cached.uptimeNs, uptimeNs - cached.uptimeNs <= Self.maxWindowNs {
                    out[core] = .number(cached.pct)
                } else {
                    out[core] = .unavailable("priming: waiting for the second PROCESSOR_CPU_LOAD_INFO sample")
                }
                continue
            }
            let pct = min(100.0, max(0.0, (Double(busy) * 100.0 / Double(total) * 10.0).rounded() / 10.0))
            previous[core] = (cur, uptimeNs)
            latest[core] = (uptimeNs, pct)
            out[core] = .number(pct)
        }
        return out
    }
}

// MARK: helpers

/// Present rate samples for aced's battery time estimate: one per collection,
/// the last `window` seconds, in one direction. SAM refreshes the rate every
/// 30 s and on its events, so the window holds about four distinct readings.
struct RateWindow {
    static let window = 120.0
    /// mA in the expected direction; zero, the wrong sign and more than a
    /// Surface battery can carry are not samples.
    static let plausible = 1.0...20_000.0
    private(set) var samples: [(at: Double, mA: Double)] = []
    private var charging: Bool?

    /// `mA` as Amperage reports it: positive into the battery, negative out of it.
    mutating func add(at: Double, mA: Double, charging: Bool) {
        if self.charging != charging { samples = []; self.charging = charging }
        samples.removeAll { $0.at < at - Self.window || $0.at > at }
        let magnitude = charging ? mA : -mA
        if Self.plausible.contains(magnitude) { samples.append((at, magnitude)) }
    }
    mutating func reset() { samples = []; charging = nil }
    var mean: Double? { samples.isEmpty ? nil : samples.reduce(0) { $0 + $1.mA } / Double(samples.count) }
    func span(now: Double) -> Int { Int((now - (samples.first?.at ?? now)).rounded()) }
}
