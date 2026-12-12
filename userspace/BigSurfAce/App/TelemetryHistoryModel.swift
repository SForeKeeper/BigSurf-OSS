// SPDX-License-Identifier: BSD-3-Clause
// Fixed-capacity in-memory telemetry ring buffers and screen-sleep gate for
// BigSurf Ace's live graphs, menu-bar pills, and Desktop Widget snapshots.
// Pure Foundation + Observation with no AppKit or SwiftUI imports so it compiles
// and runs natively in host unit tests under AddressSanitizer.
import Foundation
import Observation

/// Fixed-capacity ring buffer of `Double` samples with O(1) zero-allocation writes after initialization.
public struct TelemetryRingBuffer: Equatable, Sendable {
    public static let defaultCapacity = 120

    public let capacity: Int
    private var storage: [Double]
    private var head: Int = 0
    public private(set) var count: Int = 0

    public init(capacity: Int = TelemetryRingBuffer.defaultCapacity) {
        let cap = max(1, capacity)
        self.capacity = cap
        self.storage = [Double](repeating: 0, count: cap)
    }

    public var isEmpty: Bool { count == 0 }

    /// Newest sample in the ring, or nil when empty.
    public var latest: Double? {
        guard count > 0 else { return nil }
        return storage[(head + capacity - 1) % capacity]
    }

    /// Appends `value`, overwriting the oldest sample once `count == capacity`.
    /// Non-finite numbers are ignored so NaN/Inf never poison graph scaling or JSON encoding.
    public mutating func append(_ value: Double) {
        guard value.isFinite else { return }
        storage[head] = value
        head = (head + 1) % capacity
        if count < capacity {
            count += 1
        }
    }

    /// Samples in chronological order (oldest first, newest last), length `0...capacity`.
    public var values: [Double] {
        guard count > 0 else { return [] }
        if count < capacity {
            return Array(storage[0..<count])
        }
        if head == 0 {
            return storage
        }
        var ordered: [Double] = []
        ordered.reserveCapacity(capacity)
        ordered.append(contentsOf: storage[head..<capacity])
        ordered.append(contentsOf: storage[0..<head])
        return ordered
    }

    /// Up to the newest `maxPoints` samples in chronological order (`<= 60` for `WidgetSnapshot`).
    public func recent(_ maxPoints: Int) -> [Double] {
        guard maxPoints > 0, count > 0 else { return [] }
        let take = min(maxPoints, count)
        if count < capacity {
            return Array(storage[(count - take)..<count])
        }
        var out: [Double] = []
        out.reserveCapacity(take)
        let start = (head + capacity - take) % capacity
        if start + take <= capacity {
            out.append(contentsOf: storage[start..<(start + take)])
        } else {
            out.append(contentsOf: storage[start..<capacity])
            out.append(contentsOf: storage[0..<(start + take - capacity)])
        }
        return out
    }

    public mutating func clear() {
        head = 0
        count = 0
    }

    public static func == (lhs: TelemetryRingBuffer, rhs: TelemetryRingBuffer) -> Bool {
        lhs.capacity == rhs.capacity && lhs.values == rhs.values
    }
}

/// Observable 120-sample telemetry history across power domains, CPU clusters, Xe2 GPU/Media,
/// VRR display flips, thermals, and Wi-Fi 7 throughput, gated on display wake state.
@Observable
public final class TelemetryHistoryModel {
    public static let defaultCapacity = TelemetryRingBuffer.defaultCapacity

    public let capacity: Int

    public private(set) var boardWatts: TelemetryRingBuffer
    public private(set) var pkgWatts: TelemetryRingBuffer
    public private(set) var pp0Watts: TelemetryRingBuffer
    public private(set) var pp1Watts: TelemetryRingBuffer
    public private(set) var socRestWatts: TelemetryRingBuffer
    public private(set) var pCoreLoad: TelemetryRingBuffer
    public private(set) var eCoreLoad: TelemetryRingBuffer
    public private(set) var gpuUsage: TelemetryRingBuffer
    public private(set) var mediaRc6Active: TelemetryRingBuffer
    public private(set) var liveFps: TelemetryRingBuffer
    public private(set) var pkgTempC: TelemetryRingBuffer
    public private(set) var skinMaxTempC: TelemetryRingBuffer
    public private(set) var wifiTempC: TelemetryRingBuffer
    public private(set) var wifiTxMbps: TelemetryRingBuffer

    public private(set) var lastRecordedAt: Double?

    /// True between `NSWorkspace.screensDidSleepNotification` and `screensDidWakeNotification`.
    /// Setting `screenAsleep = true` pauses sample recording and notifies `AppModel` to unwatch
    /// `aced` status timers immediately so zero polling occurs during dark standby.
    public var screenAsleep: Bool = false {
        didSet {
            guard screenAsleep != oldValue else { return }
            onScreenSleepChanged?(screenAsleep)
        }
    }

    @ObservationIgnored public var onScreenSleepChanged: ((Bool) -> Void)?

    public init(capacity: Int = TelemetryHistoryModel.defaultCapacity) {
        let cap = max(1, capacity)
        self.capacity = cap
        self.boardWatts = TelemetryRingBuffer(capacity: cap)
        self.pkgWatts = TelemetryRingBuffer(capacity: cap)
        self.pp0Watts = TelemetryRingBuffer(capacity: cap)
        self.pp1Watts = TelemetryRingBuffer(capacity: cap)
        self.socRestWatts = TelemetryRingBuffer(capacity: cap)
        self.pCoreLoad = TelemetryRingBuffer(capacity: cap)
        self.eCoreLoad = TelemetryRingBuffer(capacity: cap)
        self.gpuUsage = TelemetryRingBuffer(capacity: cap)
        self.mediaRc6Active = TelemetryRingBuffer(capacity: cap)
        self.liveFps = TelemetryRingBuffer(capacity: cap)
        self.pkgTempC = TelemetryRingBuffer(capacity: cap)
        self.skinMaxTempC = TelemetryRingBuffer(capacity: cap)
        self.wifiTempC = TelemetryRingBuffer(capacity: cap)
        self.wifiTxMbps = TelemetryRingBuffer(capacity: cap)
    }

    /// Appends available numeric readings from `report` while `screenAsleep == false`.
    /// Unavailable items are skipped rather than recorded as 0 so transient priming ticks do not spike graphs to zero.
    public func record(_ report: StatusReport) {
        guard !screenAsleep else { return }

        func availableNumber(_ id: String) -> Double? {
            guard let item = report.item(id), item.available else { return nil }
            return item.number
        }

        if let v = report.boardPowerWatts { boardWatts.append(v) }
        if let v = availableNumber(StatusIDs.powerPkgW) ?? availableNumber(StatusIDs.batteryPackagePower) {
            pkgWatts.append(v)
        }
        if let v = availableNumber(StatusIDs.powerPp0W) { pp0Watts.append(v) }
        if let v = availableNumber(StatusIDs.powerPp1W) { pp1Watts.append(v) }
        if let v = availableNumber(StatusIDs.powerSocRestW) { socRestWatts.append(v) }
        if let v = availableNumber(StatusIDs.cpuPLoadPct) { pCoreLoad.append(v) }
        if let v = availableNumber(StatusIDs.cpuELoadPct) { eCoreLoad.append(v) }
        if let v = availableNumber(StatusIDs.gpuUsage) { gpuUsage.append(v) }

        if let videoBusy = availableNumber(StatusIDs.gpuVideoUsage) {
            mediaRc6Active.append(min(100, max(0, videoBusy)))
        } else if let mc6 = availableNumber(StatusIDs.gpuGt1Rc6Pct) {
            mediaRc6Active.append(((min(100, max(0, 100.0 - mc6))) * 10).rounded() / 10)
        }

        if let v = availableNumber(StatusIDs.displayLiveFps) { liveFps.append(v) }
        if let v = availableNumber(StatusIDs.temperatureCpuPackage) { pkgTempC.append(v) }
        if let v = report.skinMaxTemperatureC { skinMaxTempC.append(v) }
        if let v = availableNumber(StatusIDs.temperatureWifi) { wifiTempC.append(v) }
        if let v = availableNumber(StatusIDs.networkWifiTxMbps) { wifiTxMbps.append(v) }

        lastRecordedAt = report.collected
    }

    /// Exports compact `<= 60`-point sparklines for `WidgetSnapshot`.
    public func sparklines(maxPoints: Int = WidgetSnapshot.maxSparklinePoints) -> WidgetSparklines {
        WidgetSparklines(
            boardWatts: boardWatts.recent(maxPoints),
            pkgWatts: pkgWatts.recent(maxPoints),
            pp0Watts: pp0Watts.recent(maxPoints),
            pp1Watts: pp1Watts.recent(maxPoints),
            socRestWatts: socRestWatts.recent(maxPoints),
            pCoreLoad: pCoreLoad.recent(maxPoints),
            eCoreLoad: eCoreLoad.recent(maxPoints),
            gpuUsage: gpuUsage.recent(maxPoints),
            mediaRc6Active: mediaRc6Active.recent(maxPoints),
            liveFps: liveFps.recent(maxPoints),
            pkgTempC: pkgTempC.recent(maxPoints),
            skinMaxTempC: skinMaxTempC.recent(maxPoints),
            wifiTempC: wifiTempC.recent(maxPoints),
            wifiTxMbps: wifiTxMbps.recent(maxPoints)
        )
    }

    public func clearAll() {
        boardWatts.clear()
        pkgWatts.clear()
        pp0Watts.clear()
        pp1Watts.clear()
        socRestWatts.clear()
        pCoreLoad.clear()
        eCoreLoad.clear()
        gpuUsage.clear()
        mediaRc6Active.clear()
        liveFps.clear()
        pkgTempC.clear()
        skinMaxTempC.clear()
        wifiTempC.clear()
        wifiTxMbps.clear()
        lastRecordedAt = nil
    }
}
