// SPDX-License-Identifier: BSD-3-Clause
// Doubles for aced's IOKit side: a bus whose instances the test publishes and
// terminates (as IOKit matched and terminated notifications deliver
// them), a SAMTelemetry instance with the driver's setProperties contract,
// a console lookup and a scheduler whose retries the test runs by hand.
import Foundation

final class FakeService: DriverService {
    let registryID: UInt64
    private let lock = NSLock()
    private var props: [String: Any]
    private(set) var writes: [[String: Any]] = []
    private var inFlight = 0
    private(set) var overlaps = 0
    /// Answers a setProperties call; may change `props` through `store`.
    var respond: (_ request: [String: Any], _ store: (String, Any) -> Void) -> Int32 = { _, _ in IOReturnCode.unsupported }

    init(registryID: UInt64, properties: [String: Any] = [:]) { self.registryID = registryID; props = properties }

    func setProperties(_ properties: [String: Any]) -> Int32 {
        lock.lock(); inFlight += 1; if inFlight > 1 { overlaps += 1 }; writes.append(properties); lock.unlock()
        usleep(200)
        let r = respond(properties) { key, value in self.lock.lock(); self.props[key] = value; self.lock.unlock() }
        lock.lock(); inFlight -= 1; lock.unlock()
        return r
    }
    func property(_ key: String) -> Any? { lock.lock(); defer { lock.unlock() }; return props[key] }
    /// The driver's own setProperty/removeProperty (nil removes).
    func publish(_ key: String, _ value: Any?) { lock.lock(); props[key] = value; lock.unlock() }
    var writeCount: Int { lock.lock(); defer { lock.unlock() }; return writes.count }
    var profileWrites: [Int] { lock.lock(); defer { lock.unlock() }; return writes.compactMap { ($0["PlatformProfile"] as? NSNumber)?.intValue } }
}

/// SAMTelemetry::setProperties (drivers/SAMClients/SAMTelemetry.cpp:314-369):
/// exactly one numeric PlatformProfile 1..4, NotReady until the hub's Ready,
/// IOError when the firmware write or readback fails, then PlatformProfile and
/// PlatformProfileValid published.
final class FakeSAM {
    let service: FakeService
    var ready: Bool
    /// Firmware that refuses these profiles (the TMP readback does not match).
    var failing: Set<Int> = []
    /// SAM command 0x3a bit 4, as the driver reads it on its first sweep or first ChargeLimit write.
    var chargeLimitOffered = true
    /// The battery's charge-mode write (command 0x0a) is not acknowledged.
    var chargeWriteFails = false
    init(id: UInt64, ready: Bool = true, profile: Int = 1) {
        service = FakeService(registryID: id, properties: ["PlatformProfile": NSNumber(value: profile),
                                                          "PlatformProfileValid": true, "ChargeLimitValid": false])
        self.ready = ready
        service.respond = { [unowned self] request, store in
            // SAMTelemetry::setChargeLimit: ChargeLimit 50..100 alone; the policy is read first if unread.
            if let object = request["ChargeLimit"] {
                guard request.count == 1, let n = (object as? NSNumber)?.intValue, (50...100).contains(n)
                else { return IOReturnCode.badArgument }
                guard self.ready else { return IOReturnCode.notReady }
                store("ChargeLimitSupported", self.chargeLimitOffered)
                guard self.chargeLimitOffered else { return IOReturnCode.unsupported }
                if self.chargeWriteFails { return IOReturnCode.ioError }
                store("ChargeLimit", NSNumber(value: n)); store("ChargeLimitValid", true)
                return IOReturnCode.success
            }
            guard request.count == 1, let n = (request["PlatformProfile"] as? NSNumber)?.intValue, (1...4).contains(n)
            else { return IOReturnCode.badArgument }
            guard self.ready else { return IOReturnCode.notReady }
            if self.failing.contains(n) { store("PlatformProfileValid", false); return IOReturnCode.ioError }
            store("PlatformProfile", NSNumber(value: n)); store("PlatformProfileValid", true)
            return IOReturnCode.success
        }
    }
    var profile: Int? { (service.property("PlatformProfile") as? NSNumber)?.intValue }
    /// The driver's first sweep read SAM command 0x3a.
    func policyRead() { service.publish("ChargeLimitSupported", chargeLimitOffered) }
}

/// VoodooI2CMultitouchHIDEventDriver::setProperties QuietTimeAfterTyping
/// (drivers/TypeCover/.../HIDEventDriver/VoodooI2CMultitouchHIDEventDriver.cpp):
/// alone in the dictionary, a number 0..2000, published back.
final class FakeTouchpad {
    let service: FakeService
    init(id: UInt64, quiet: Int = 400) {
        service = FakeService(registryID: id, properties: ["QuietTimeAfterTyping": NSNumber(value: quiet)])
        service.respond = { request, store in
            guard request.count == 1, let n = request["QuietTimeAfterTyping"] as? NSNumber, (0...2000).contains(n.intValue)
            else { return IOReturnCode.badArgument }
            store("QuietTimeAfterTyping", n)
            return IOReturnCode.success
        }
    }
    var quiet: Int? { (service.property("QuietTimeAfterTyping") as? NSNumber)?.intValue }
}

/// BigSurfTouchAdapter::setProperties (drivers/LPSS/HID/TouchAdapter.cpp:117-133
/// and BigSurfTouch::applySetting, TouchGestures.hpp:245): one OSString of
/// settingKeys alone in the dictionary with a value applySetting accepts,
/// NotReady before the command gate exists, then publishGestures
/// (TouchGestures.hpp:817) publishes every setting back as a string; the
/// edge-swipe counter is TouchEdgeSwipeCount. The personality starts the one-finger
/// mode at "pointer".
final class FakeTouchAdapter {
    static let accepted: [String: Set<String>] = [
        "TouchOneFingerDrag": ["pointer", "scroll"],
        "TouchMode": ["direct-pointer+trackpad-gestures", "direct-pointer", "trackpad", "off"],
        "TouchEdgeSwipes": ["trackpad", "none"],
        "TouchTrackpadGestures": ["all", "none", "zoom", "rotate", "multi", "zoom,rotate", "zoom,multi", "rotate,multi"],
        "TouchShellGestures": ["trackpad", "windows"],
        "TouchProfile": ["standard", "accessibility", "raw"],
        "TouchRotation": ["0", "90", "180", "270"],
    ]
    let service: FakeService
    var ready = true
    let virtual: Bool
    init(id: UInt64, mode: String = "pointer", virtual: Bool = false) {
        self.virtual = virtual
        var initial: [String: Any] = [
            "TouchOneFingerDrag": mode, "TouchMode": "direct-pointer+trackpad-gestures",
            "TouchEdgeSwipes": "trackpad", "TouchEdgeSwipeCount": NSNumber(value: UInt32(0)), "TouchTrackpadGestures": "all",
            "TouchShellGestures": "trackpad", "TouchProfile": "standard", "TouchRotation": "0"]
        if virtual { initial["VirtualTouchClientOpen"] = false }
        service = FakeService(registryID: id, properties: initial)
        service.respond = { [weak self] request, store in
            guard request.count == 1, let (key, any) = request.first, let values = FakeTouchAdapter.accepted[key],
                  let value = any as? String, values.contains(value) else { return IOReturnCode.badArgument }
            guard let self else { return IOReturnCode.error }
            if self.virtual, key == "TouchRotation", value != "0" { return IOReturnCode.badArgument }
            guard self.ready else { return IOReturnCode.notReady }
            store(key, value)
            return IOReturnCode.success
        }
    }
    var mode: String? { service.property("TouchOneFingerDrag") as? String }
    func string(_ key: String) -> String? { service.property(key) as? String }
}

/// VoodooI2CPrecisionTouchpadHIDEventDriver::setProperties for the
/// settings (drivers/TypeCover/.../VoodooI2CPrecisionTouchpadHIDEventDriver.cpp:129-160):
/// OSNumbers for TouchpadHapticIntensity and TouchpadButtonPressThreshold within
/// the feature's range, Unsupported on an instance whose descriptor lacks the
/// feature (the Type Cover's), published back; the ranges published as
/// ...Min/...Max only where the feature exists.
final class FakeFlexTouchpad {
    let service: FakeService
    init(id: UInt64, haptics: ClosedRange<Int>? = 0...100, threshold: ClosedRange<Int>? = 1...3, force: ClosedRange<Int>? = nil) {
        var props: [String: Any] = ["QuietTimeAfterTyping": NSNumber(value: 400)]
        if let h = haptics { props["TouchpadHapticIntensityMin"] = NSNumber(value: h.lowerBound)
                             props["TouchpadHapticIntensityMax"] = NSNumber(value: h.upperBound) }
        if let t = threshold { props["TouchpadButtonPressThresholdMin"] = NSNumber(value: t.lowerBound)
                               props["TouchpadButtonPressThresholdMax"] = NSNumber(value: t.upperBound) }
        if let f = force { props["TouchpadForceClickThresholdMin"] = NSNumber(value: f.lowerBound)
                           props["TouchpadForceClickThresholdMax"] = NSNumber(value: f.upperBound)
                           props["TouchpadForceClickThreshold"] = NSNumber(value: 20) }
        service = FakeService(registryID: id, properties: props)
        let ranges = ["TouchpadHapticIntensity": haptics, "TouchpadButtonPressThreshold": threshold, "TouchpadForceClickThreshold": force]
        service.respond = { request, store in
            for (key, any) in request {
                guard let range = ranges[key] else { return IOReturnCode.badArgument }
                guard let n = any as? NSNumber else { return IOReturnCode.badArgument }
                guard let r = range else { return IOReturnCode.unsupported }
                guard r.contains(n.intValue) else { return IOReturnCode.badArgument }
            }
            for (key, any) in request { store(key, any) }
            return IOReturnCode.success
        }
    }
    /// The Type Cover's touchpad: same class, neither feature.
    static func typeCover(id: UInt64) -> FakeFlexTouchpad { FakeFlexTouchpad(id: id, haptics: nil, threshold: nil) }
    func number(_ key: String) -> Int? { (service.property(key) as? NSNumber)?.intValue }
}

/// AgentPreferences for bigsurf-touch-keyboard: any plist value per key,
/// synchronized; a failed CFPreferencesSynchronize (read-only
/// /Library/Preferences) is IOError.
final class FakeAgentPreferences {
    let service = FakeService(registryID: 1)
    var writable = true
    init() {
        service.respond = { [weak self] request, store in
            guard self?.writable == true else { return IOReturnCode.ioError }
            for (k, v) in request { store(k, v) }
            return IOReturnCode.success
        }
    }
    var onscreenKeyboard: Bool? { service.property(AgentPreferences.onscreenKeyboardKey) as? Bool }
}

/// SurfaceHIDDriver::setProperties KeyRemap (drivers/TypeCover/.../SurfaceHIDDriver.cpp
/// and KeyRemap.hpp RemapTable::assign): alone, at most 32 four-number pairs,
/// no self map, no repeated source, Fn only as a source; NotReady before the
/// input gate exists; the table published back as KeyRemap.
final class FakeHIDDriver {
    let service: FakeService
    var ready = true
    init(id: UInt64) {
        service = FakeService(registryID: id, properties: ["KeyRemap": [[String: Any]](), "KeyRemapCount": NSNumber(value: 0),
                                                           "KeyModifierSwap": false, "KeyFunctionRow": "special",
                                                           "KeyCopilotTarget": "as-sent"])
        service.respond = { [unowned self] request, store in
            // SurfaceHIDDriver::setKeyOption: one key alone, a Bool or one of two strings.
            if request.count == 1, let swap = request["KeyModifierSwap"] {
                guard let on = swap as? Bool else { return IOReturnCode.badArgument }
                guard self.ready else { return IOReturnCode.notReady }
                store("KeyModifierSwap", on); return IOReturnCode.success
            }
            if request.count == 1, let row = request["KeyFunctionRow"] {
                guard let r = row as? String, r == "special" || r == "standard" else { return IOReturnCode.badArgument }
                guard self.ready else { return IOReturnCode.notReady }
                store("KeyFunctionRow", r); return IOReturnCode.success
            }
            if request.count == 1, let target = request["KeyCopilotTarget"] {
                // KeyRemap.hpp kCopilotTargets.
                let names: Set<String> = ["as-sent", "none", "right-command", "right-option", "right-control",
                                          "context-menu", "f13", "f14", "f15", "f16", "f17", "f18", "f19", "action", "fn"]
                guard let t = target as? String, names.contains(t) else { return IOReturnCode.badArgument }
                guard self.ready else { return IOReturnCode.notReady }
                store("KeyCopilotTarget", t); return IOReturnCode.success
            }
            let names = ["FromPage", "FromUsage", "ToPage", "ToUsage"]
            guard request.count == 1, let list = request["KeyRemap"] as? [[String: Any]], list.count <= 32
            else { return IOReturnCode.badArgument }
            var seen = Set<[UInt32]>()
            for e in list {
                let n = names.compactMap { (e[$0] as? NSNumber)?.uint32Value }
                guard e.count == 4, n.count == 4, n.allSatisfy({ $0 <= 0xffff }), [n[0], n[1]] != [n[2], n[3]],
                      seen.insert([n[0], n[1]]).inserted,
                      UsagePair(fromPage: n[0], fromUsage: n[1], toPage: n[2], toUsage: n[3]).problem == nil
                else { return IOReturnCode.badArgument }
            }
            guard self.ready else { return IOReturnCode.notReady }
            store("KeyRemap", list); store("KeyRemapCount", NSNumber(value: list.count))
            return IOReturnCode.success
        }
    }
    var table: [[String: Any]]? { service.property("KeyRemap") as? [[String: Any]] }
}

final class FakeBus: DriverBus {
    struct Watch { let queue: DispatchQueue; let arrived: (DriverService) -> Void; let departed: (UInt64) -> Void }
    private var watches: [String: [Watch]] = [:]
    private var present: [String: [FakeService]] = [:]
    var refuseWatch = false

    func watch(className: String, queue: DispatchQueue, arrived: @escaping (DriverService) -> Void,
               departed: @escaping (UInt64) -> Void) -> Bool {
        if refuseWatch { return false }
        let w = Watch(queue: queue, arrived: arrived, departed: departed)
        watches[className, default: []].append(w)
        let now = present[className] ?? []
        queue.async { now.forEach(arrived) }
        return true
    }

    /// The driver's registerService (including re-publication), delivered asynchronously as IOKit does.
    func publish(_ className: String, _ service: FakeService) {
        present[className]?.removeAll { $0.registryID == service.registryID }
        present[className, default: []].append(service)
        for w in watches[className] ?? [] { w.queue.async { w.arrived(service) } }
    }

    func terminate(_ className: String, _ registryID: UInt64) {
        present[className]?.removeAll { $0.registryID == registryID }
        for w in watches[className] ?? [] { w.queue.async { w.departed(registryID) } }
    }
}

final class FakeConsole: ConsoleLookup {
    private let lock = NSLock()
    private var uid: uid_t?
    init(_ uid: uid_t?) { self.uid = uid }
    func set(_ uid: uid_t?) { lock.lock(); self.uid = uid; lock.unlock() }
    func consoleUser() -> uid_t? { lock.lock(); defer { lock.unlock() }; return uid }
}

final class FakeScheduler: Scheduler {
    private let lock = NSLock()
    private var pending: [(Double, () -> Void)] = []
    func after(seconds: Double, _ block: @escaping () -> Void) { lock.lock(); pending.append((seconds, block)); lock.unlock() }
    var delays: [Double] { lock.lock(); defer { lock.unlock() }; return pending.map { $0.0 } }
    /// Runs the retries due so far on the engine queue, as asyncAfter would.
    func runDue(on queue: DispatchQueue) {
        lock.lock(); let due = pending; pending = []; lock.unlock()
        for (_, block) in due { queue.sync(execute: block) }
    }
}

/// The sysctls, NVRAM variables, registry-root properties and files the
/// status collector reads, as LiveSystem returns them.
final class FakeSystem: SystemReader {
    private let lock = NSLock()
    var sysctls: [String: SysctlRead] = [:]
    var sysctlBinaries: [String: SysctlBytes] = [:]
    var variables: [String: String] = [:]
    var root: [String: Any] = [:]
    var files: [String: Data] = [:]
    var clock = 1_800_000_000.0
    /// aced-dev: report the wall clock instead of `clock`.
    var liveClock = false
    private(set) var sysctlReads = 0
    private var perOidReads: [String: Int] = [:]
    func sysctlText(_ name: String) -> SysctlRead {
        lock.lock(); defer { lock.unlock() }
        sysctlReads += 1
        perOidReads[name, default: 0] += 1
        return sysctls[name] ?? .missing
    }
    func sysctlData(_ name: String) -> SysctlBytes {
        lock.lock(); defer { lock.unlock() }
        sysctlReads += 1
        perOidReads[name, default: 0] += 1
        return sysctlBinaries[name] ?? .missing
    }
    func sysctlCount(_ name: String) -> Int {
        lock.lock(); defer { lock.unlock() }
        return perOidReads[name, default: 0]
    }
    func resetSysctlCounts() {
        lock.lock(); defer { lock.unlock() }
        perOidReads = [:]
    }
    func nvram(_ name: String) -> String? { lock.lock(); defer { lock.unlock() }; return variables[name] }
    func registryRootProperty(_ key: String) -> Any? { lock.lock(); defer { lock.unlock() }; return root[key] }
    func file(_ path: String, limit: Int) -> Data? {
        lock.lock(); defer { lock.unlock() }
        guard let d = files[path], d.count <= limit else { return nil }
        return d
    }
    func now() -> Double { lock.lock(); defer { lock.unlock() }; return liveClock ? Date().timeIntervalSince1970 : clock }
    var uptime: UInt64 = 3_600_000_000_000
    var sources: [[String: Any]] = []
    var cpuTicks: [CpuCoreTicks]?
    func uptimeNs() -> UInt64 { lock.lock(); defer { lock.unlock() }; return uptime }
    func powerSources() -> [[String: Any]] { lock.lock(); defer { lock.unlock() }; return sources }
    func cpuCoreTicks() -> [CpuCoreTicks]? {
        lock.lock(); defer { lock.unlock() }
        if let cpuTicks { return cpuTicks }
        return liveClock ? LiveSystem().cpuCoreTicks() : nil
    }
    func set(_ name: String, _ value: SysctlRead) { lock.lock(); sysctls[name] = value; lock.unlock() }
    func setBinary(_ name: String, _ value: SysctlBytes) { lock.lock(); sysctlBinaries[name] = value; lock.unlock() }
}

/// The status sources of a Surface with every BigSurf driver loaded, with the
/// keys and value types each driver publishes (see StatusCollector.swift and StatusValues.swift).
enum StatusFixture {
    static func telemetry(milliCelsius: [String] = ["41250", "38000"]) -> [String: Any] {
        ["Generation": NSNumber(value: 7), "PresenceValid": true, "InformationValid": true, "StatusValid": true,
         "ACValid": true, "SensorsValid": true, "CapacityUnit": "mWh", "DesignCapacity": NSNumber(value: 53000),
         "FullCapacity": NSNumber(value: 47700), "CycleCount": NSNumber(value: 112), "StateBits": NSNumber(value: 9),
         "AvailableThermalSensors": NSNumber(value: 0x3), "ValidThermalSensors": NSNumber(value: 0x3),
         "Temperatures": milliCelsius.enumerated().map { i, m -> [String: Any] in
             ["Instance": NSNumber(value: i + 1), "MilliCelsius": m] },
         "PostureValid": true, "PostureSource": NSNumber(value: 1), "PostureState": NSNumber(value: 3)]
    }
    static func powerSource(id: UInt64) -> FakeService {
        FakeService(registryID: id, properties: [
            "SampleValid": true, "ExternalConnected": true, "IsCharging": false, "FullyCharged": false,
            "CurrentCapacity": NSNumber(value: 4040), "MaxCapacity": NSNumber(value: 5000), "CycleCount": NSNumber(value: 112)])
    }
    static func hub(id: UInt64) -> FakeService { FakeService(registryID: id, properties: ["TypeCoverConnected": true]) }
    static func nub(id: UInt64, product: Int = 0x09ae) -> FakeService {
        FakeService(registryID: id, properties: ["HIDIdentityKeyboardProduct": NSNumber(value: product),
                                                 "HIDIdentityParked": NSNumber(value: 0)])
    }
    static func keyboard(id: UInt64, fnLock: Bool? = false) -> FakeService {
        var p: [String: Any] = ["KeyboardFnDeclared": true, "KeyboardFnLockDeclared": true, "TypeCoverParked": false,
                                "KeyboardFnPresses": NSNumber(value: 0)]
        if let fnLock { p["KeyboardFnLock"] = fnLock }
        return FakeService(registryID: id, properties: p)
    }
    /// 2880x1920 at 120 Hz: 3040 by 1970 lines at 718.656 MHz.
    static func panel(id: UInt64) -> FakeService {
        let t: [UInt64] = [718_656_000, 2880, 3040, 2928, 2960, 1920, 1970, 1923, 1933, 0]
        return FakeService(registryID: id, properties: [
            "BigSurfPanelTiming": t.map { NSNumber(value: $0) }, "BigSurfFramebufferModes": NSNumber(value: 3),
            "BigSurfFramebufferCurrentMode": NSNumber(value: 1), "BigSurfHeadFormat": "format=XR24 switches=0 failed=0",
            "BigSurfKmsHead": "bound"])
    }
    static func wrangler(id: UInt64, powerState: Int = 4) -> FakeService {
        FakeService(registryID: id, properties: ["IOPowerManagement": ["CurrentPowerState": NSNumber(value: powerState)]])
    }
    static func flipHeads(count0: UInt32, failed0: UInt32 = 0, lastTick0: UInt64 = 1_000_000) -> Data {
        var bytes = [UInt8](repeating: 0, count: 64)
        for i in 0..<4 { bytes[i] = UInt8((count0 >> (8 * i)) & 0xff) }
        for i in 0..<4 { bytes[4 + i] = UInt8((failed0 >> (8 * i)) & 0xff) }
        for i in 0..<8 { bytes[8 + i] = UInt8((lastTick0 >> (8 * i)) & 0xff) }
        return Data(bytes)
    }
    static let powerStatus = "state=dynamic mode=balanced requested=balanced capped=0 cap_trip_c=95 cap_release_c=90 "
        + "temp_c=52 temp_valid=1 prochot=0 power_limit=0 trips=2 losses=0 last_trip_s=10 last_trip_c=96 "
        + "last_trip_prochot=0 last_release_s=12 commits=40 statics=0 foreign_cpu=-1 foreign_value=0 fault_cpu=-1 ticks=900"
    static let schedStatus = "mode=hook route=installed (H1 H2 H3) enable=off guard=may-arm "
        + "policy=builtin mode=balanced daemon=none"
    static let watchdogStatus = "mode=armed timeout=60s beats=12 age=3s phase=idle(3s) failures=1 last-failure=net/60(400s) "
        + "test=0 probe=3s late-max=20ms nmi=yes reason-first=yes shutdown-check=no power-notify=yes status=\"armed; ok\""
    static let record = Data("""
        {"schema": 1, "written": "2026-11-14T08:00:00Z",
         "installed": {"kit": "display-fb-kit-257", "record": "20261114T080000-display-fb-kit-257"},
         "fallbacks": [{"slot": 1, "label": "2026-11-13 21:00 display-fb-kit-256", "kit": "display-fb-kit-256"},
                       {"slot": 2, "label": "2026-11-12 10:00 accel-kit-41", "kit": "accel-kit-41"}]}
        """.utf8)
    static func system() -> FakeSystem {
        let s = FakeSystem()
        s.sysctls = ["kern.bigsurf_power.status": .text(powerStatus), "kern.bigsurf_watchdog.status": .text(watchdogStatus),
                     "kern.bigsurf_sched.status": .text(schedStatus),
                     "kern.bigsurf_watchdog.disk": .text("disk0 ops still 0s (r 10 w 4 retries 0 errors 0) walk 3 - -; sampled 1s ago (40 samples)")]
        s.variables = ["4D1FDA02-38C7-4A6A-9CC6-4BCCA8B30102:opencore-version": "REL-110-2026-10-01", "boot-args": "-v keepsyms=1"]
        s.files = [StatusCollector.recordPath: record]
        return s
    }
}
