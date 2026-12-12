// SPDX-License-Identifier: BSD-3-Clause
// aced's state: the stored values, the driver instances present, and what
// each setting last achieved on each instance. Everything runs on one serial
// queue (the IOKit notification port is dispatched on it too), so a set, a
// driver arrival and a retry never interleave, and the driver sees one write
// at a time.
//
// A stored value is applied to every instance present when it is set, and to
// each new instance when it is published (boot, kext reload, Type Cover
// reattach or swap: each is a new registry entry). A driver that is not ready
// is retried after 1, 2, 4, 8, 16 and 30 s. A set that a present driver
// refuses is not stored, and instances that took it get the previous value back.
// A value whose apply needs the session's layout (a handler's needsLayout) waits
// on an instance that appears before aced has any layout (none stored, no
// report this run) and is written at the first report.
import Foundation

public protocol Scheduler {
    /// Runs `block` on the engine queue after `seconds`.
    func after(seconds: Double, _ block: @escaping () -> Void)
}

public struct QueueScheduler: Scheduler {
    let queue: DispatchQueue
    public init(queue: DispatchQueue) { self.queue = queue }
    public func after(seconds: Double, _ block: @escaping () -> Void) {
        queue.asyncAfter(deadline: .now() + seconds, execute: block)
    }
}

public final class Engine {
    public static let retryDelays: [Double] = [1, 2, 4, 8, 16, 30]
    public static let awaitingLayoutDetail = "waiting for the session's layout (the touch agent reports it at login)"

    enum InstanceResult: Equatable {
        case ok
        case failed(Int32)
        case mismatch(SettingValue?)
        /// Not written: the value needs the session's layout and aced has none yet.
        case awaitingLayout
    }

    public let queue: DispatchQueue
    public let store: SettingsStore
    private let bus: DriverBus
    private let scheduler: Scheduler
    private let handlers: [String: SettingHandler]
    public let descriptors: [SettingDescriptor]
    private let log: (String) -> Void

    private var instances: [String: [UInt64: DriverService]] = [:]   // class -> registry ID -> service
    private var results: [String: [UInt64: InstanceResult]] = [:]   // setting -> registry ID -> result
    private var retryGeneration: [String: Int] = [:]
    private var retryAttempt: [String: Int] = [:]
    private var exhausted: Set<String> = []
    private var published: [String: SettingState] = [:]
    private var subscribers: [UInt64: (Event) -> Void] = [:]
    private var nextSubscriber: UInt64 = 1
    private var started = false
    private var posture = PostureTracker()
    private var postureGeneration = 0
    private var postureFollowing = false
    private var layout = SystemLayout.fallback
    /// Whether `layout` is one the session reported (this run, or stored from an earlier one).
    private var layoutKnown = false
    /// the mode Low Power or Mode on battery holds, by held setting id; wins over the stored value.
    private var holds: [String: SettingValue] = [:]
    private var holdReason: String?
    /// The last valid power source reading (true on battery); kept while a reading is invalid.
    private var onBattery: Bool?
    private let powerSignal: PowerSourceSignal?
    /// macOS's Low Power Mode (follows the system's switch); nil reads as off.
    private let lowPowerSignal: LowPowerModeSignal?
    private var lowPowerMode: Bool?

    public init(storePath: String = SettingsStore.defaultPath, bus: DriverBus, scheduler: Scheduler? = nil,
                handlers: [SettingHandler] = Handlers.installed, queue: DispatchQueue = DispatchQueue(label: "org.bigsurf.aced"),
                powerSignal: PowerSourceSignal? = nil, lowPowerSignal: LowPowerModeSignal? = nil,
                log: @escaping (String) -> Void = { _ in }) {
        self.queue = queue
        self.bus = bus
        self.powerSignal = powerSignal
        self.lowPowerSignal = lowPowerSignal
        self.scheduler = scheduler ?? QueueScheduler(queue: queue)
        self.log = log
        var byID: [String: SettingHandler] = [:]
        for h in handlers where Catalog.descriptor(h.settingID) != nil { byID[h.settingID] = h }
        self.handlers = byID
        descriptors = Catalog.all.map { d in
            var d = d
            if byID[d.id] != nil { d.unavailableReason = nil }
            return d
        }
        let known = Dictionary(uniqueKeysWithValues: descriptors.map { ($0.id, $0) })
        store = SettingsStore(path: storePath) { id, value in
            guard let d = known[id] else { return "unknown setting" }
            if byID[id]?.isDefault(value) == true { return "the Default choice is never stored" }
            return d.kind.validate(value)
        }
    }

    // MARK: public API (any queue but the engine's)

    public func start() {
        queue.sync {
            precondition(!started); started = true
            store.load()
            log("settings file " + store.path + ": " + store.status)
            // No report this run yet: the last-known layout, else the fallback.
            layout = store.layout ?? .fallback
            layoutKnown = store.layout != nil
            for h in handlers.values { h.followLayout?(layout) }
            for className in Set(handlers.values.map { $0.className }).sorted() {
                let ok = bus.watch(className: className, queue: queue,
                                   arrived: { [weak self] in self?.arrived(className, $0) },
                                   departed: { [weak self] in self?.departed(className, $0) })
                if !ok { log("cannot watch " + className) }
            }
            for d in descriptors { published[d.id] = state(d.id) }
            followPosture()
            powerSignal?.watch(queue: queue) { [weak self] in self?.followPower() }
            lowPowerSignal?.watch(queue: queue) { [weak self] in self?.followPower() }
            followPower()
        }
    }

    public func snapshot() -> Snapshot {
        queue.sync { Snapshot(file: store.status, settings: descriptors.map { state($0.id) }, layout: layout) }
    }

    /// The console user's layout (Ace S3d): validated, kept as the last-known
    /// layout, and the settings that follow it rewritten on each instance whose
    /// rows no longer match. An equal report changes nothing.
    public func reportLayout(_ report: SystemLayout, revalidate: () -> WireError?) -> WireError? {
        queue.sync { reportLayoutLocked(report, revalidate: revalidate) }
    }

    /// `revalidate` runs on the engine queue immediately before the commit.
    public func set(_ id: String, _ value: SettingValue, revalidate: () -> WireError?) -> Result<SettingState, WireError> {
        queue.sync { setLocked(id, value, revalidate: revalidate) }
    }

    public func subscribe(_ handler: @escaping (Event) -> Void) -> UInt64 {
        queue.sync {
            let token = nextSubscriber; nextSubscriber += 1
            subscribers[token] = handler
            return token
        }
    }

    public func unsubscribe(_ token: UInt64) { queue.async { self.subscribers[token] = nil } }

    // MARK: engine queue

    /// What the instances of `h` hold: a Battery pane hold, else the stored value, else the handler's fallback.
    private func effective(_ h: SettingHandler) -> SettingValue? {
        store.readOnly ? nil : holds[h.settingID] ?? store.values[h.settingID] ?? h.fallback?.value
    }

    private func reportLayoutLocked(_ report: SystemLayout, revalidate: () -> WireError?) -> WireError? {
        if let p = report.problem { return WireError(.invalidValue, p) }
        if store.readOnly { return WireError(.readOnly, store.status) }
        if let denied = revalidate() { return denied }
        // The first report always counts: instances may be waiting for a layout.
        guard report != layout || !layoutKnown else { return nil }
        if report != store.layout, let error = store.write(store.values, layout: report) {
            log("layout \(report.title): " + error)
            return WireError(.storeFailed, error)
        }
        layout = report
        layoutKnown = true
        log("layout: \(report.title), vocabulary \(report.vocabulary.map { "\($0.count) types" } ?? "none")")
        for h in handlers.values.sorted(by: { $0.settingID < $1.settingID }) where h.followLayout != nil {
            h.followLayout?(report)
            guard let value = effective(h) else { continue }
            var wrote = false
            for (rid, service) in serving(h).sorted(by: { $0.key < $1.key }) {
                let waited = results[h.settingID]?[rid] == .awaitingLayout
                if h.matches?(value, service) == true {
                    // an instance refused under the last layout that holds the value under this one is applied.
                    var refused = false
                    if case .failed? = results[h.settingID]?[rid] { refused = true }
                    if waited || refused { results[h.settingID]?[rid] = .ok }
                    continue
                }
                let r = apply(h, value, service)
                results[h.settingID, default: [:]][rid] = r
                log((waited ? "apply \(h.settingID) with the first layout" : "recompile \(h.settingID) for the layout")
                    + " on 0x\(String(rid, radix: 16)): \(r)")
                wrote = true
            }
            if wrote { resetRetry(h.settingID); scheduleRetryIfPending(h) }
            publish(h.settingID)
        }
        let event = Event(layout: report)
        for handler in subscribers.values { handler(event) }
        return nil
    }

    private func setLocked(_ id: String, _ value: SettingValue, revalidate: () -> WireError?) -> Result<SettingState, WireError> {
        guard let descriptor = descriptors.first(where: { $0.id == id }) else {
            return .failure(WireError(.unknownSetting, id))
        }
        guard let handler = handlers[id] else {
            return .failure(WireError(.unavailable, descriptor.unavailableReason ?? "no handler"))
        }
        let clearing = handler.isDefault(value)
        if !clearing, let reason = absent(handler) { return .failure(WireError(.unavailable, reason)) }
        if let reason = kind(descriptor, handler).validate(value) { return .failure(WireError(.invalidValue, reason)) }
        if case .postureRules(let rules) = value, let rule = rules.first(where: { handlers[$0.setting] == nil }) {
            return .failure(WireError(.invalidValue, "this aced cannot set " + rule.setting))
        }
        if store.readOnly { return .failure(WireError(.readOnly, store.status)) }
        if let denied = revalidate() { return .failure(denied) }

        let previous = store.values[id]
        if clearing {
            // Default: forget the stored value and write nothing; the driver keeps what it has.
            if let previous {
                var updated = store.values; updated[id] = nil
                if let error = store.write(updated) {
                    log("set \(id)=\(value): " + error)
                    return .failure(WireError(.storeFailed, error))
                }
                log("set \(id)=\(value): stored \(previous) cleared; nothing written to \(handler.className)")
            } else {
                log("set \(id)=\(value): nothing stored; nothing written to \(handler.className)")
            }
            results[id] = nil
            resetRetry(id)
            publish(id)
            return .success(state(id))
        }
        let present = serving(handler)
        // While the Battery pane holds this setting the held mode stays on the driver; the value is stored for later.
        let written = holds[id] ?? value
        var outcome: [UInt64: InstanceResult] = [:]
        for (rid, service) in present.sorted(by: { $0.key < $1.key }) { outcome[rid] = apply(handler, written, service) }
        let refusal = outcome.sorted(by: { $0.key < $1.key }).first { _, r in
            switch r {
            case .ok, .awaitingLayout: return false
            case .failed(let c): return !handler.retryable.contains(c)
            case .mismatch: return true
            }
        }
        func restore(_ reason: String) -> Result<SettingState, WireError> {
            // Instances that took the new value get the stored one (or the
            // fallback) back; the refusing instance kept what it had.
            if holds[id] == nil, let previous = previous ?? handler.fallback?.value {
                for (rid, r) in outcome where r == .ok {
                    results[id, default: [:]][rid] = apply(handler, previous, present[rid]!)
                }
            }
            publish(id)
            return .failure(WireError(reason.hasPrefix("writing") ? .storeFailed : .refused, reason))
        }
        if let (rid, r) = refusal {
            let what: String
            switch r {
            case .failed(let c): what = handler.refusal(c)
            case .mismatch(let v): what = "reads back " + (v?.description ?? "nothing")
            case .ok, .awaitingLayout: what = "ok"
            }
            log("set \(id)=\(value): \(handler.className) 0x\(String(rid, radix: 16)) refused: \(what)")
            return restore(handler.className + " refused " + value.description + ": " + what)
        }
        var updated = store.values; updated[id] = value
        if let error = store.write(updated) {
            log("set \(id)=\(value): " + error)
            return restore(error)
        }
        results[id] = outcome
        resetRetry(id)
        scheduleRetryIfPending(handler)
        log("set \(id)=\(value) on \(present.count) instance(s)")
        publish(id)
        if id == PostureRules.settingID { followPosture() }
        if id == BatteryPolicy.batteryModeID { followPower() }
        return .success(state(id))
    }

    private func apply(_ handler: SettingHandler, _ value: SettingValue, _ service: DriverService) -> InstanceResult {
        handler.followInstances?(Array(serving(handler).values))
        let code = handler.apply(value, service)
        guard code == IOReturnCode.success else { return .failed(code) }
        if let holds = handler.matches { return holds(value, service) ? .ok : .mismatch(handler.readback(service)) }
        let back = handler.readback(service)
        return back == nil || back == value ? .ok : .mismatch(back)
    }

    private func arrived(_ className: String, _ service: DriverService) {
        // A matched notification can be the same service publishing again
        // after losing firmware state (SAM Quiesce -> Ready). Reapply through
        // the usual read-only/boot-hold guards, but retain just one instance.
        instances[className, default: [:]][service.registryID] = service
        log("\(className) 0x\(String(service.registryID, radix: 16)) appeared")
        for h in handlers.values.sorted(by: { $0.settingID < $1.settingID }) where h.className == className {
            guard h.serves(service) else { continue }
            if let value = effective(h), let hold = h.bootHold() {
                log("keep \(h.settingID) on 0x\(String(service.registryID, radix: 16)): kern.bootargs carries \(hold); "
                    + "stored \(value) not reapplied this boot")
            } else if let value = effective(h), !layoutKnown, h.needsLayout?(value) == true {
                results[h.settingID, default: [:]][service.registryID] = .awaitingLayout
                log("wait \(h.settingID)=\(value) on 0x\(String(service.registryID, radix: 16)): no layout stored or reported yet; "
                    + "written at the session's first layout report")
            } else if let value = effective(h) {
                let r = apply(h, value, service)
                results[h.settingID, default: [:]][service.registryID] = r
                log("reapply \(h.settingID)=\(value) to 0x\(String(service.registryID, radix: 16)): \(r)")
                resetRetry(h.settingID)
                scheduleRetryIfPending(h)
            }
            publish(h.settingID)
        }
        if className == PostureRules.className { followPosture() }
        if className == PowerSource.className { followPower() }
    }

    private func departed(_ className: String, _ registryID: UInt64) {
        guard instances[className]?.removeValue(forKey: registryID) != nil else { return }
        log("\(className) 0x\(String(registryID, radix: 16)) terminated")
        for h in handlers.values where h.className == className {
            results[h.settingID]?[registryID] = nil
            publish(h.settingID)
        }
        if className == PostureRules.className { followPosture() }
        if className == PowerSource.className { followPower() }
    }

    // MARK: power source (, Shared/BatteryPolicy.swift, PowerSourceWatch.swift)

    /// Reads the power source and the two Battery settings and moves the hold:
    /// a held setting's instances get the held mode; when the hold lifts they get
    /// the stored value back, or with nothing stored the engine's boot mode or
    /// the daemon's automatic mode. A setting a boot argument sets is not held.
    private func followPower() {
        if let source = instances[PowerSource.className]?.min(by: { $0.key < $1.key })?.value,
           let reading = PowerSource.onBattery(source) {
            if reading != onBattery { log("power source: " + (reading ? "battery" : "power adapter")) }
            onBattery = reading
        }
        let lowPower = lowPowerSignal?.enabled ?? false
        if lowPower != lowPowerMode { log("Low Power Mode: " + (lowPower ? "on" : "off")) }
        lowPowerMode = lowPower
        var batteryMode: String? = nil
        if !store.readOnly {
            if handlers[BatteryPolicy.batteryModeID] != nil, case .choice(let m)? = store.values[BatteryPolicy.batteryModeID] {
                batteryMode = m
            }
        }
        let decision = BatteryPolicy.decide(lowPower: lowPower, onBattery: onBattery, batteryMode: batteryMode)
        var next: [String: SettingValue] = [:]
        if let decision {
            for (id, _) in BatteryPolicy.held where handlers[id].map({ $0.bootHold() == nil }) == true {
                next[id] = .choice(decision.mode)
            }
        }
        let before = holds
        holds = next
        holdReason = decision?.reason
        for (id, restore) in BatteryPolicy.held {
            guard let h = handlers[id] else { continue }
            if before[id] != next[id] {
                let value = effective(h) ?? (before[id] != nil ? .choice(restore) : nil)
                if let value {
                    for (rid, service) in serving(h).sorted(by: { $0.key < $1.key }) {
                        let r = apply(h, value, service)
                        results[id, default: [:]][rid] = r
                        log("\(next[id] != nil ? "hold" : "release") \(id)=\(value) on 0x\(String(rid, radix: 16)) ("
                            + (decision?.reason ?? "the Performance choice applies") + "): \(r)")
                    }
                }
                resetRetry(id)
                if next[id] == nil && store.values[id] == nil && h.fallback == nil { results[id] = nil }
                scheduleRetryIfPending(h)
            }
            publish(id)
        }
    }

    // MARK: posture rules (, PostureRules.swift)

    /// Starts or stops reading the posture: it is read while rules are stored
    /// and SAMTelemetry is present. Emptying the rules forgets the posture, so
    /// the next rule set starts from the posture it first reads; a departing
    /// SAMTelemetry keeps it, so its successor's same reading is not a change.
    private func followPosture() {
        let rules: [PostureRule]
        if !store.readOnly, case .postureRules(let r)? = store.values[PostureRules.settingID] { rules = r } else { rules = [] }
        let source = handlers[PostureRules.settingID].flatMap { serving($0).min(by: { $0.key < $1.key })?.value }
        if rules.isEmpty { posture.reset() }
        let follow = !rules.isEmpty && source != nil
        guard follow != postureFollowing else { return }
        postureFollowing = follow
        postureGeneration += 1
        if follow { readPosture(postureGeneration) }
    }

    private func readPosture(_ generation: Int) {
        guard generation == postureGeneration, case .postureRules(let rules)? = store.values[PostureRules.settingID],
              let h = handlers[PostureRules.settingID],
              let source = serving(h).min(by: { $0.key < $1.key })?.value else { return }
        if let entered = posture.observe(PostureRules.posture(source)) {
            let sets = PostureRules.assignments(rules, entering: entered)
            log("posture \(entered): \(sets.count) rule(s)")
            for (id, value) in sets {
                if case .failure(let e) = setLocked(id, value, revalidate: { nil }) {
                    log("posture \(entered): \(id)=\(value): \(e)")
                }
            }
        }
        scheduler.after(seconds: PostureRules.pollSeconds) { [weak self] in self?.readPosture(generation) }
    }

    private func resetRetry(_ id: String) {
        retryGeneration[id, default: 0] += 1
        retryAttempt[id] = 0
        exhausted.remove(id)
    }

    private func pendingInstances(_ h: SettingHandler) -> [UInt64] {
        (results[h.settingID] ?? [:]).compactMap { rid, r in
            if case .failed(let c) = r, h.retryable.contains(c) { return rid }
            return nil
        }.sorted()
    }

    private func scheduleRetryIfPending(_ h: SettingHandler) {
        let id = h.settingID
        guard !pendingInstances(h).isEmpty else { return }
        let attempt = retryAttempt[id] ?? 0
        guard attempt < Self.retryDelays.count else {
            exhausted.insert(id)
            log("\(id): driver still not ready after \(attempt) retries")
            publish(id)
            return
        }
        let generation = retryGeneration[id] ?? 0
        scheduler.after(seconds: Self.retryDelays[attempt]) { [weak self] in
            guard let self, self.retryGeneration[id] == generation else { return }
            self.retryAttempt[id] = attempt + 1
            guard let value = self.effective(h) else { return }
            for rid in self.pendingInstances(h) {
                guard let service = self.serving(h)[rid] else { continue }
                self.results[id, default: [:]][rid] = self.apply(h, value, service)
            }
            self.scheduleRetryIfPending(h)
            self.publish(id)
        }
    }

    /// The instances of the handler's class that have its setting.
    private func serving(_ h: SettingHandler) -> [UInt64: DriverService] {
        (instances[h.className] ?? [:]).filter { h.serves($0.value) }
    }

    /// The catalog kind, narrowed by the lowest-ID serving instance when the handler reads a live range.
    private func kind(_ d: SettingDescriptor, _ h: SettingHandler) -> SettingKind {
        guard let live = h.liveKind, let service = serving(h).min(by: { $0.key < $1.key })?.value else { return d.kind }
        return live(d.kind, service)
    }

    /// The reason a handler's setting is unavailable now: it needs an instance and none is present.
    private func absent(_ h: SettingHandler) -> String? {
        guard let reason = h.absentReason, serving(h).isEmpty else { return nil }
        return reason
    }

    private func status(_ id: String) -> ApplyStatus {
        guard let h = handlers[id] else { return ApplyStatus(.unavailable) }
        if absent(h) != nil { return ApplyStatus(.unavailable) }
        let count = serving(h).count
        if let hold = h.bootHold(), count > 0, (results[id] ?? [:]).isEmpty {
            return ApplyStatus(.bootArgument, instances: count, detail: hold + " in kern.bootargs sets it for this boot")
        }
        if store.readOnly { return ApplyStatus(.notStored, instances: count, detail: store.status) }
        if case .choice(let mode)? = holds[id], count > 0 {
            let why = BatteryPolicy.title(mode) + " while " + (holdReason ?? "the Battery pane holds it")
            for r in (results[id] ?? [:]).sorted(by: { $0.key < $1.key }).map({ $0.value }) {
                switch r {
                case .mismatch(let v):
                    return ApplyStatus(.refused, instances: count, detail: why + "; reads back " + (v?.description ?? "nothing"))
                case .failed(let c) where !h.retryable.contains(c):
                    return ApplyStatus(.refused, instances: count, detail: why + "; " + h.className + " refused: " + IOReturnCode.name(c))
                case .failed(let c):
                    return ApplyStatus(.pending, instances: count, detail: why + "; " + h.className + " " + IOReturnCode.name(c) + "; retrying")
                case .awaitingLayout:
                    return ApplyStatus(.pending, instances: count, detail: why + "; " + Self.awaitingLayoutDetail)
                case .ok: continue
                }
            }
            return ApplyStatus(.held, instances: count, detail: why)
        }
        let stored = store.values[id] != nil
        guard stored || h.fallback != nil else {
            guard let live = h.defaultLive else { return ApplyStatus(.notStored, instances: count) }
            let service = serving(h).sorted(by: { $0.key < $1.key }).first?.value
            return ApplyStatus(.engineDefault, instances: count, detail: service.flatMap(live))
        }
        guard count > 0 else {
            return stored ? ApplyStatus(.noDriver, detail: h.className + " is not present") : ApplyStatus(.notStored)
        }
        if !stored && (results[id] ?? [:]).isEmpty { return ApplyStatus(.notStored, instances: count) }
        let fallbackNote = stored ? nil : "nothing stored: " + (h.fallback?.title ?? "the fallback")
        let rs = (results[id] ?? [:]).sorted(by: { $0.key < $1.key }).map { $0.value }
        for r in rs {
            switch r {
            case .mismatch(let v):
                return ApplyStatus(.refused, instances: count, detail: "reads back " + (v?.description ?? "nothing"))
            case .failed(let c) where !h.retryable.contains(c):
                return ApplyStatus(.refused, instances: count,
                                   detail: (fallbackNote.map { $0 + "; " } ?? "") + h.className + " refused: " + h.refusal(c))
            default: continue
            }
        }
        if rs.contains(.awaitingLayout) {
            return ApplyStatus(.pending, instances: count, detail: (fallbackNote.map { $0 + "; " } ?? "") + Self.awaitingLayoutDetail)
        }
        if let c = rs.compactMap({ r -> Int32? in if case .failed(let c) = r { return c }; return nil }).first {
            return exhausted.contains(id)
                ? ApplyStatus(.refused, instances: count, detail: "still \(IOReturnCode.name(c)) after retries")
                : ApplyStatus(.pending, instances: count, detail: h.className + " " + IOReturnCode.name(c) + "; retrying")
        }
        if stored, let value = store.values[id], let c = h.confirm?(value) {   // written, not yet in effect
            return ApplyStatus(c.refused ? .refused : .pending, instances: count, detail: c.detail)
        }
        return ApplyStatus(.applied, instances: count, detail: fallbackNote)
    }

    private func state(_ id: String) -> SettingState {
        var d = descriptors.first { $0.id == id }!
        if let h = handlers[id] {
            if let reason = absent(h) {
                d.unavailableReason = h.bootHold().map { reason + " kern.bootargs carries " + $0 + "." } ?? reason
            }
            d.kind = kind(d, h)
        }
        var value = store.readOnly ? nil : store.values[id] ?? handlers[id]?.fallback?.value
        // A boot argument sets the value until the owner sets one this boot: show the live one.
        let apply = status(id)
        if apply.state == .bootArgument { value = nil }
        // Nothing stored and a Default choice: Default is the value, the live one is the detail.
        if apply.state == .engineDefault { value = .choice(SettingHandler.defaultChoice) }
        // Held by the Battery pane: show the owner's choice, which returns when the hold lifts.
        if holds[id] != nil, let h = handlers[id] {
            value = store.values[id] ?? (h.defaultLive != nil ? .choice(SettingHandler.defaultChoice)
                                         : BatteryPolicy.held.first { $0.id == id }.map { .choice($0.restore) })
        }
        if value == nil, let h = handlers[id],
           let service = serving(h).sorted(by: { $0.key < $1.key }).first?.value {
            value = h.readback(service)
        }
        return SettingState(descriptor: d, value: value, stored: !store.readOnly && store.values[id] != nil,
                            apply: apply)
    }

    private func publish(_ id: String) {
        let s = state(id)
        guard published[id] != s else { return }
        published[id] = s
        let event = Event(changed: [s])
        for handler in subscribers.values { handler(event) }
    }
}
