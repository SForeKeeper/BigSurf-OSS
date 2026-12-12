// SPDX-License-Identifier: BSD-3-Clause
// Value decodes status sources for StatusCollector. Outcome and Reading carry
// failures through collection so Maker can report unavailable items individually.
import Foundation

/// A value or why there is none.
enum Outcome<T> {
    case ok(T), no(String)
}

enum Reading: Equatable {
    case number(Double), text(String), unavailable(String)
}

/// Watts drawn by the processor package (CPU cores and graphics) and by the whole system.
struct PowerDraw {
    var package: Outcome<Double>, system: Outcome<Double>
    init(package: Outcome<Double>, system: Outcome<Double>) { self.package = package; self.system = system }
    init(neither why: String) { package = .no(why); system = .no(why) }
}

struct Maker {
    let now: Double
    func item(_ id: String, _ group: StatusGroup, _ title: String, unit: String? = nil, _ source: String,
              _ reading: Reading) -> StatusItem {
        var item = StatusItem(id: id, group: group, title: title, unit: unit, source: source, sampled: now)
        switch reading {
        case .number(let n): item.number = n
        case .text(let t): item.text = t
        case .unavailable(let why): item.unavailable = why
        }
        return item
    }
}

enum Value {
    /// A CFNumber (not a CFBoolean, which also bridges to NSNumber).
    static func number(_ any: Any?) -> Double? {
        guard let any, CFGetTypeID(any as AnyObject) == CFNumberGetTypeID(), let n = any as? NSNumber else { return nil }
        return n.doubleValue
    }
    static func flag(_ any: Any?) -> Bool? {
        guard let any, CFGetTypeID(any as AnyObject) == CFBooleanGetTypeID(), let b = any as? Bool else { return nil }
        return b
    }
    /// IOPMPowerSource's setAmperage publishes a 32-bit OSNumber: read a value above Int32.max as its two's complement.
    static func signed(_ any: Any?) -> Double? {
        guard let n = number(any) else { return nil }
        return n > Double(Int32.max) && n <= Double(UInt32.max) ? n - 4_294_967_296 : n
    }

    static func parseUInt64(_ raw: String?) -> UInt64? {
        guard let raw, !raw.isEmpty else { return nil }
        if raw.hasPrefix("0x") || raw.hasPrefix("0X") {
            return UInt64(raw.dropFirst(2), radix: 16)
        }
        return UInt64(raw, radix: 10)
    }

    /// full-charge capacity over design capacity, in %, one decimal.
    static func health(full: Any?, design: Any?) -> Reading {
        guard let d = number(design), d > 0 else { return .unavailable("DesignCapacity unknown: the battery reports no design capacity") }
        guard let f = number(full), f > 0 else { return .unavailable("FullCapacity unknown") }
        return .number((f * 1000 / d).rounded() / 10)
    }

    /// the present power from Amperage (mA) and Voltage (mV).
    static func power(amperage: Any?, voltage: Any?) -> Reading {
        guard let a = signed(amperage), let v = number(voltage) else { return .unavailable("malformed Amperage or Voltage") }
        if a == 0 { return .text("none: no current flows") }
        guard v > 0 else { return .unavailable("Voltage unknown") }
        let watts = a * v / 1_000_000
        guard abs(watts) <= 200 else { return .unavailable("implausible: Amperage \(Int(a)) mA at Voltage \(Int(v)) mV") }
        return .text(String(format: "%.1f W ", abs(watts)) + (watts < 0 ? "from the battery" : "into the battery"))
    }

    /// Battery power in watts, positive into the battery; nil for the readings `power` refuses.
    static func batteryWatts(amperage: Any?, voltage: Any?) -> Double? {
        guard let a = signed(amperage), let v = number(voltage) else { return nil }
        if a == 0 { return 0 }
        let watts = a * v / 1_000_000
        return v > 0 && abs(watts) <= 200 ? watts : nil
    }

    static let drawOID = "kern.bigsurf_power.energy"
    /// BigSurfPower samples once a second; a sample older than this means its tick has stopped
    /// (the engine went static or stopped) and the rate is no longer what the machine draws.
    static let drawAgeLimitMs = 5000.0

    /// kern.bigsurf_power.energy (BigSurfPower.cpp energySysctl) to watts.
    static func draw(_ text: String) -> PowerDraw {
        let f = fields(text)
        guard let age = f["age_ms"].flatMap({ Double($0) }), let unitOK = f["unit_ok"] else {
            return PowerDraw(neither: "malformed " + drawOID)
        }
        if age > drawAgeLimitMs {
            return PowerDraw(neither: "BigSurfPower's last energy sample is \(Int(age / 1000)) s old: its 1 s tick "
                             + "has stopped (kern.bigsurf_power.status state)")
        }
        func domain(_ key: String, _ counter: String) -> Outcome<Double> {
            switch f[key] {
            case "counting"?:
                guard let mw = f[key + "_mw"].flatMap({ Double($0) }) else { return .no("malformed \(key)_mw") }
                return .ok(mw / 1000)
            case "priming"?: return .no("measuring: BigSurfPower has one sample of \(counter) so far")
            case "zero"?: return .no("\(counter) reads 0: the counter is not implemented or not fed on this machine")
            case "stalled"?: return .no("\(counter) does not advance: the counter is not fed on this machine")
            case "fault"?:
                return .no(unitOK == "1" ? "\(counter) cannot be read (the MSR read faults)"
                                         : "MSR_RAPL_POWER_UNIT (0x606) cannot be read or has no energy unit")
            default: return .no("malformed \(key)")
            }
        }
        return PowerDraw(package: domain("pkg", "the package energy counter (MSR 0x611)"),
                         system: domain("psys", "the platform energy counter (MSR 0x64D)"))
    }

    /// Parses `kern.bigsurf_sched.energy` (`time_ns=... msr606=0x... msr611=0x... [msr639=0x...] [msr641=0x...] [msr64d=0x...]`).
    static func schedEnergy(_ text: String) -> Outcome<EnergyDeltaTracker.Sample> {
        let trimmed = text.trimmingCharacters(in: .whitespacesAndNewlines)
        if trimmed.hasSuffix(" fault") || trimmed == "fault" {
            return .no("kern.bigsurf_sched.energy MSR read faulted")
        }
        let f = fields(trimmed)
        guard let timeNs = parseUInt64(f["time_ns"]),
              let msr606 = parseUInt64(f["msr606"]),
              let msr611 = parseUInt64(f["msr611"]) else {
            return .no("malformed kern.bigsurf_sched.energy")
        }
        let esu = Int((msr606 >> 8) & 0x1f)
        guard esu > 0 else {
            return .no("MSR_RAPL_POWER_UNIT (0x606) reports zero energy unit")
        }
        func domain32(_ key: String) -> UInt32? {
            guard let raw = parseUInt64(f[key]) else { return nil }
            let low = UInt32(truncatingIfNeeded: raw)
            return low != 0 ? low : nil
        }
        return .ok(EnergyDeltaTracker.Sample(
            timeNs: timeNs,
            esu: esu,
            pkg: UInt32(truncatingIfNeeded: msr611),
            pp0: domain32("msr639"),
            pp1: domain32("msr641"),
            psys: domain32("msr64d")
        ))
    }

    struct StandbySummary {
        var durationS: Reading
        var pkgWatts: Reading
        var pc2Pct: Reading
        var pc6Pct: Reading
        var pc10Pct: Reading
    }

    /// Parses `kern.bigsurf_power.standby_report` (`report=none` before the first dark interval, else key=value tokens).
    /// On Lunar Lake (`turbostat.c` `lnl_features.enable_tsc_tweak`, `format_counters`), package C-state residency
    /// MSRs (`0x60d`, `0x3f9`, `0x632`) count at `base_ratio * 100 MHz`; when `base_ratio_valid=1`, the full-interval
    /// denominator is `duration_ns * base_ratio * 0.1`, falling back to `pkg_tsc_delta` when `base_ratio` is absent.
    static func standbyReport(_ text: String) -> StandbySummary {
        let trimmed = text.trimmingCharacters(in: .whitespacesAndNewlines)
        let f = fields(trimmed)
        if f["report"] == "none" {
            let none = Reading.unavailable("no standby interval has completed this boot (report=none)")
            return StandbySummary(durationS: none, pkgWatts: none, pc2Pct: none, pc6Pct: none, pc10Pct: none)
        }
        guard let durationNs = parseUInt64(f["duration_ns"]), durationNs > 0 else {
            let bad = Reading.unavailable("malformed kern.bigsurf_power.standby_report")
            return StandbySummary(durationS: bad, pkgWatts: bad, pc2Pct: bad, pc6Pct: bad, pc10Pct: bad)
        }
        let durationS = Reading.number(((Double(durationNs) / 1e9) * 10).rounded() / 10)
        let pkgWatts: Reading
        if f["rapl_valid"] == "1", let uj = parseUInt64(f["rapl_delta_uj"]) {
            let w = (Double(uj) * 1000.0) / Double(durationNs)
            pkgWatts = .number((w * 1000).rounded() / 1000)
        } else if f["rapl_valid"] == "0" {
            pkgWatts = .unavailable("RAPL energy delta was invalid in the last standby report")
        } else {
            pkgWatts = .unavailable("malformed rapl_delta_uj")
        }

        let residencyDenom: Double?
        if f["base_ratio_valid"] == "1", let ratio = parseUInt64(f["base_ratio"]), ratio > 0 {
            residencyDenom = Double(durationNs) * Double(ratio) * 0.1
        } else if let pkgTsc = parseUInt64(f["pkg_tsc_delta"]), pkgTsc > 0 {
            residencyDenom = Double(pkgTsc)
        } else {
            residencyDenom = nil
        }

        func pkgResidency(_ name: String) -> Reading {
            guard f["pkg_\(name)_valid"] == "1" else {
                return f["pkg_\(name)_valid"] == "0"
                    ? .unavailable("pkg_\(name) counter invalid in last standby report")
                    : .unavailable("malformed pkg_\(name)_valid")
            }
            guard let delta = parseUInt64(f["pkg_\(name)_delta"]) else {
                return .unavailable("malformed pkg_\(name)_delta")
            }
            guard let denom = residencyDenom, denom > 0 else {
                return .unavailable("missing base_ratio and pkg_tsc_delta in standby report")
            }
            let pct = min(100.0, max(0.0, Double(delta) * 100.0 / denom))
            return .number((pct * 10).rounded() / 10)
        }

        return StandbySummary(
            durationS: durationS,
            pkgWatts: pkgWatts,
            pc2Pct: pkgResidency("c2"),
            pc6Pct: pkgResidency("c6"),
            pc10Pct: pkgResidency("c10")
        )
    }

    struct CpuCoreSample: Equatable {
        var loadPct: Double
        var mhz: Double
    }

    static let cpuSampleAgeLimitMs: UInt64 = 10_000

    /// Parses `BigSurfPowerSample<n>` (`BigSurfPower.cpp` `report()`).
    /// `IA32_MPERF` counts at `base_mhz` (`CPUID.16H`), so when `interval_ns` and `base_mhz` are present
    /// active residency is `delta_mperf / (interval_ns * base_mhz / 1000)` (`turbostat.c` `enable_tsc_tweak`),
    /// falling back to `delta_mperf / delta_tsc`.
    static func cpuSample(_ text: String) -> Outcome<CpuCoreSample> {
        let f = fields(text)
        guard let rawValid = f["raw_valid"], let intervalValid = f["interval_valid"] else {
            return .no("malformed BigSurfPowerSample")
        }
        guard rawValid == "1" else { return .no("CPU sample raw_valid=0") }
        guard intervalValid == "1" else { return .no("priming: CPU sample interval_valid=0") }
        if let age = parseUInt64(f["age_ms"]), age > cpuSampleAgeLimitMs {
            return .no("CPU sample is \(age / 1000) s old: telemetry sampling is paused or stopped")
        }
        guard let dMperf = parseUInt64(f["delta_mperf"]), dMperf > 0,
              let baseMHz = parseUInt64(f["base_mhz"]), baseMHz > 0 else {
            return .no("malformed delta_mperf or base_mhz")
        }
        let loadDenom: Double
        if let intervalNs = parseUInt64(f["interval_ns"]), intervalNs > 0 {
            loadDenom = Double(intervalNs) * Double(baseMHz) / 1000.0
        } else if let dTsc = parseUInt64(f["delta_tsc"]), dTsc > 0 {
            loadDenom = Double(dTsc)
        } else {
            return .no("malformed interval_ns and delta_tsc")
        }
        let loadPct = min(100.0, max(0.0, Double(dMperf) * 100.0 / loadDenom))
        let mhz: Double
        if f["estimate_valid"] == "1", let est = parseUInt64(f["linux_turbostat_busy_mhz_estimate"]) {
            mhz = Double(est)
        } else if let dAperf = parseUInt64(f["delta_aperf"]) {
            mhz = (Double(baseMHz) * Double(dAperf) / Double(dMperf)).rounded()
        } else {
            return .no("malformed delta_aperf")
        }
        return .ok(CpuCoreSample(loadPct: (loadPct * 10).rounded() / 10, mhz: mhz))
    }

    static func coreThermalCelsius(_ text: String) -> Outcome<Double> {
        let f = fields(text)
        guard let valid = f["valid"], let c = f["celsius"].flatMap(Double.init) else {
            return .no("malformed BigSurfPowerThermal")
        }
        return valid == "1" ? .ok(c) : .no("core thermal read invalid (valid=0)")
    }

    struct GtSample: Equatable {
        var gt: Int
        var media: Bool
        var actMHz: Int
        var residency: UInt32
    }

    /// Parses `debug.bigsurfxe_gpu_power` (`level=...` header line followed by `gt=0 ...` and `gt=1 ...`).
    static func gpuPower(_ text: String) -> Outcome<[Int: Outcome<GtSample>]> {
        let lines = text.split(whereSeparator: \.isNewline)
        guard let header = lines.first, header.hasPrefix("level=") else {
            return .no("malformed debug.bigsurfxe_gpu_power")
        }
        let hf = fields(String(header))
        if let gts = hf["gts"] {
            return .no("GPU power unavailable (\(gts))")
        }
        var out: [Int: Outcome<GtSample>] = [:]
        for line in lines.dropFirst() {
            let s = String(line)
            guard s.hasPrefix("gt=") else { continue }
            let f = fields(s)
            guard let gt = f["gt"].flatMap(Int.init) else { continue }
            if let err = f["err"] {
                out[gt] = .no("gt=\(gt) read failed (err=\(err))")
                continue
            }
            let media = f["media"] == "1"
            guard let act = f["act"].flatMap(Int.init),
                  let resRaw = parseUInt64(f[media ? "mc6" : "rc6"]) else {
                out[gt] = .no("malformed gt=\(gt) line in debug.bigsurfxe_gpu_power")
                continue
            }
            out[gt] = .ok(GtSample(gt: gt, media: media, actMHz: act, residency: UInt32(truncatingIfNeeded: resRaw)))
        }
        return out.isEmpty ? .no("no GT lines in debug.bigsurfxe_gpu_power") : .ok(out)
    }

    /// Slot 0's 32-bit committed flip count from the 64-byte `FlipHeads` struct (`debug.bigsurfxe_display_flip_heads`).
    static func flipHeadSlot0Count(_ data: Data) -> UInt32? {
        guard data.count >= 64 else { return nil }
        let b0 = UInt32(data[data.startIndex])
        let b1 = UInt32(data[data.startIndex + 1]) << 8
        let b2 = UInt32(data[data.startIndex + 2]) << 16
        let b3 = UInt32(data[data.startIndex + 3]) << 24
        return b0 | b1 | b2 | b3
    }

    static func vrrActiveText(_ dict: [String: Any]) -> String {
        let enabled = number(dict["vrr-enable"])
            ?? number(dict["vrr-linux-enable"])
            ?? number(dict["vrr-enabled-uapi"])
        guard let enabled, enabled != 0 else { return "off" }
        if let floor = number(dict["vrr-floor-hz"]), floor > 0 {
            return "on (\(Int(floor))–120 Hz)"
        }
        return "on"
    }

    /// The IOPS estimate for the direction, in minutes; nil while powerd has none (-1: still calculating).
    static func iopsMinutes(_ source: [String: Any]?, charging: Bool) -> Double? {
        guard let source, let m = number(source[charging ? "Time to Full Charge" : "Time to Empty"]),
              m > 0, m <= minutesLimit else { return nil }
        return m
    }

    /// Two days: a longer estimate comes from a rate too small to mean anything.
    static let minutesLimit = 48.0 * 60

    /// aced's estimate in minutes from capacities in mAh and a rate in mA in the direction of the flow.
    static func minutes(remaining: Double, full: Double, charging: Bool, rate: Double?) -> Outcome<Double> {
        guard let rate, rate > 0 else { return .no("no estimate: the battery reports no current in that direction yet") }
        let amount = charging ? Swift.max(full - remaining, 0) : remaining
        let m = (amount / rate * 60).rounded()
        guard m <= minutesLimit else { return .no("no estimate: the current is too small") }
        return .ok(m)
    }

    static func duration(_ minutes: Double) -> String {
        let m = Int(minutes.rounded())
        return m < 60 ? "\(m) min" : "\(m / 60) h \(m % 60) min"
    }

    /// kern.bigsurf_sched.status as one line: "enable off, daemon none, builtin policy balanced".
    static func scheduler(_ text: String) -> String? {
        let words = text.split(separator: " ")
        func first(_ key: String, from start: Int = 0) -> String? {
            words[start...].first { $0.hasPrefix(key + "=") }.map { String($0.dropFirst(key.count + 1)) }
        }
        guard let enable = first("enable"), let at = words.firstIndex(where: { $0.hasPrefix("policy=") }),
              let daemon = first("daemon", from: at) else { return nil }
        let policy = String(words[at].dropFirst("policy=".count))
        var line = (schedulerGuard(words).map { $0 + "; " } ?? "") + "enable \(enable), daemon \(daemon)"
        if policy != "none" {
            guard let mode = first("mode", from: at) else { return nil }
            line += ", \(policy) policy \(mode)"
        }
        return line
    }

    /// Extracts `route=...` (including any parenthetical target detail before `enable=`) from `kern.bigsurf_sched.status`.
    static func schedulerRoute(_ text: String) -> String? {
        guard let range = text.range(of: "route=") else { return nil }
        let tail = text[range.upperBound...]
        let end = tail.range(of: " enable=")?.lowerBound ?? tail.endIndex
        let route = tail[..<end].trimmingCharacters(in: .whitespacesAndNewlines)
        return route.isEmpty ? nil : route
    }

    /// Extracts `binds=<u64>` from `kern.bigsurf_sched.status` when `bigsurf-sched-bind=1` is active.
    static func schedulerBinds(_ text: String) -> Outcome<UInt64> {
        let f = fields(text)
        guard f["enable"] != nil || text.contains("route=") else {
            return .no("malformed kern.bigsurf_sched.status")
        }
        guard let raw = f["binds"] else {
            return .no("thread binding is off (bigsurf-sched-bind=1 is not set)")
        }
        guard let n = UInt64(raw) else { return .no("malformed binds") }
        return .ok(n)
    }

    /// Boot guard verdict when it keeps the route off this boot.
    static func schedulerGuard<S: StringProtocol>(_ words: [S]) -> String? {
        guard let g = words.first(where: { $0.hasPrefix("guard=") }) else { return nil }
        switch g.dropFirst("guard=".count) {
        case "absent":
            return "off: its boot guard is not armed (no record; python3 -I tools/bigsurf.py install sched, then reboot)"
        case "held":
            return "off: its boot guard is held after two boots that did not end cleanly "
                + "(sudo bigsurf-sched guard reset after a clean boot, then reboot)"
        case "stock-this-boot":
            return "off this boot: its boot guard caught a boot that did not end cleanly; the next boot routes"
        default: return nil
        }
    }

    static func fields(_ text: String) -> [String: String] {
        var out: [String: String] = [:]
        var rest = Substring(text)
        while true {
            rest = rest.drop { $0 == " " }
            guard let eq = rest.firstIndex(of: "=") else { break }
            let key = String(rest[..<eq])
            rest = rest[rest.index(after: eq)...]
            let value: Substring
            if rest.first == "\"" {
                let body = rest.dropFirst()
                let end = body.firstIndex(of: "\"") ?? body.endIndex
                value = body[..<end]
                rest = end < body.endIndex ? body[body.index(after: end)...] : body[end...]
            } else {
                let end = rest.firstIndex(of: " ") ?? rest.endIndex
                value = rest[..<end]
                rest = rest[end...]
            }
            if !key.isEmpty, !key.contains(" ") { out[key] = String(value) }
        }
        return out
    }

    struct Timing: Equatable { let width: Int, height: Int, hz: Double }

    /// BigSurfPanelTiming: PixelClockHz, HActive, HTotal, HSyncStart, HSyncEnd,
    /// VActive, VTotal (the longest frame), VSyncStart, VSyncEnd, SyncFlags.
    static func timing(_ any: Any?) -> Outcome<Timing> {
        guard let any else { return .no("no current KMS mode (BigSurfPanelTiming absent)") }
        guard let list = any as? [Any] else { return .no("malformed BigSurfPanelTiming") }
        let n = list.compactMap { number($0) }
        guard list.count == 10, n.count == 10 else { return .no("malformed BigSurfPanelTiming") }
        let clock = n[0], h = n[1], hTotal = n[2], v = n[5], vTotal = n[6]
        guard clock > 0, h > 0, v > 0, hTotal >= h, vTotal >= v else { return .no("malformed BigSurfPanelTiming") }
        return .ok(Timing(width: Int(h), height: Int(v), hz: (clock / (hTotal * vTotal) * 100).rounded() / 100))
    }

    struct Record: Equatable { let written: String, installed: String; let fallbacks: [Int: String] }

    /// Schema 1 keeps slots 1–4 readable for older records even when
    /// `tools/surface.py` manages fewer fallback slots.
    /// {"schema": 1, "written": ISO-8601, "installed": {"kit": NAME, "record": DEPLOY-RECORD},
    ///  "fallbacks": [{"slot": 1..4, "label": LABEL, "kit": NAME}, ...]}
    static func record(_ data: Data?) -> Outcome<Record> {
        guard let data else {
            return .no("no ESP record available at " + StatusCollector.recordPath)
        }
        guard let o = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any] else { return .no("malformed ESP record") }
        guard (o["schema"] as? Int) == 1 else { return .no("ESP record schema is not 1") }
        guard let written = o["written"] as? String, let inst = o["installed"] as? [String: Any], let kit = inst["kit"] as? String,
              let list = o["fallbacks"] as? [[String: Any]]
        else { return .no("malformed ESP record") }
        var fallbacks: [Int: String] = [:]
        for e in list {
            guard let slot = e["slot"] as? Int, (1...4).contains(slot), let label = e["label"] as? String else {
                return .no("malformed ESP record fallback entry")
            }
            fallbacks[slot] = label
        }
        let installed = kit + ((inst["record"] as? String).map { ", " + $0 } ?? "")
        return .ok(Record(written: written, installed: installed, fallbacks: fallbacks))
    }
}
