// SPDX-License-Identifier: BSD-3-Clause
// Pen mapping, ownership, session gating, cancellation and initial state.
import AppKit
import Darwin
import IOKit.hid

private let penReportSampleLimit = 8
private let penMappingKey = "PenTopButtonMapping"

struct PenButtonStoredMapping: Equatable {
    let product: String, vendor: Int, productID: Int
    let usagePage: UInt32, usage: UInt32
    init(product: String, vendor: Int, productID: Int, usagePage: UInt32, usage: UInt32) {
        self.product = product; self.vendor = vendor; self.productID = productID
        self.usagePage = usagePage; self.usage = usage
    }
    init?(_ value: Any?) {
        guard let d = value as? [String: Any], let product = d["Product"] as? String,
              let vendor = (d["VendorID"] as? NSNumber)?.intValue,
              let productID = (d["ProductID"] as? NSNumber)?.intValue,
              let page = (d["UsagePage"] as? NSNumber)?.uint32Value,
              let usage = (d["Usage"] as? NSNumber)?.uint32Value else { return nil }
        self.init(product: product, vendor: vendor, productID: productID, usagePage: page, usage: usage)
    }
    var propertyList: [String: Any] {
        ["Product": product, "VendorID": vendor, "ProductID": productID,
         "UsagePage": usagePage, "Usage": usage]
    }
    func matches(product: String, vendor: Int, productID: Int, element: PenButtonElement) -> Bool {
        self.product == product && self.vendor == vendor && self.productID == productID
            && element.momentaryButton && usagePage == element.usagePage && usage == element.usage
    }
}

struct PenButtonDeviceState: Equatable {
    let id: UInt64, product: String, vendor: Int, productID: Int
    let candidates: [PenButtonElement]
    var selected: PenButtonElement?
    var evidence = PenButtonEvidence()
    var mapped = false
    var passive: Bool { candidates.count != 1 && !mapped }
    mutating func observeEvidence(_ value: Int) -> Bool {
        guard !mapped, candidates.count == 1 else { return false }
        let before = evidence.proven
        _ = evidence.observe(value)
        if evidence.proven && !before { mapped = true; return true }
        return false
    }
}

func penShouldSampleReports(_ ownership: PenButtonOwnership, id: UInt64, total: Int) -> Bool {
    ownership.isPassive(id) && total < penReportSampleLimit
}

/// Recomputes ownership from the current device set. Two overlapping mapped
/// services intentionally suspend actions; removing either promotes the sole
/// survivor, independent of match/removal callback order.
struct PenButtonOwnership {
    private(set) var devices: [UInt64: PenButtonDeviceState] = [:]
    private(set) var activeID: UInt64?
    private(set) var observingID: UInt64?
    private(set) var currentAmbiguity = 0

    mutating func put(_ device: PenButtonDeviceState) { devices[device.id] = device; recompute() }
    @discardableResult mutating func remove(_ id: UInt64) -> PenButtonDeviceState? {
        let old = devices.removeValue(forKey: id); recompute(); return old
    }
    mutating func update(_ device: PenButtonDeviceState) { devices[device.id] = device; recompute() }
    func device(_ id: UInt64) -> PenButtonDeviceState? { devices[id] }
    func isPassive(_ id: UInt64) -> Bool {
        guard let device = devices[id], !device.mapped else { return false }
        if device.passive { return true }
        let mapped = devices.values.filter(\.mapped)
        return mapped.isEmpty && devices.values.filter { !$0.mapped }.count > 1
    }

    private mutating func recompute() {
        let mapped = devices.values.filter(\.mapped).map(\.id).sorted()
        activeID = mapped.count == 1 ? mapped[0] : nil
        let unmapped = devices.values.filter { !$0.mapped }
        let observing = unmapped.filter { $0.candidates.count == 1 }.map(\.id).sorted()
        observingID = mapped.isEmpty && unmapped.count == 1 && observing.count == 1 ? observing[0] : nil
        let descriptorAmbiguity = unmapped.filter { $0.candidates.count != 1 }.count
        if mapped.isEmpty && unmapped.count > 1 { currentAmbiguity = unmapped.count }
        else { currentAmbiguity = descriptorAmbiguity + (mapped.count > 1 ? mapped.count : 0) }
    }
}

struct PenButtonSessionGate {
    private(set) var eligible: Bool?

    mutating func route(_ update: PenButtonRecognition, current: () -> Bool) -> [(PenButtonGesture, Bool)] {
        if update.acceptedDown && update.clusterEnded {
            let routed = update.gestures.map { ($0, eligible ?? false) }
            eligible = current()
            return routed
        }
        if update.acceptedDown && eligible == nil { eligible = current() }
        let routed = update.gestures.map { ($0, eligible ?? false) }
        if update.clusterEnded { eligible = nil }
        return routed
    }

    mutating func routeTimer(_ gestures: [PenButtonGesture]) -> [(PenButtonGesture, Bool)] {
        let routed = gestures.map { ($0, eligible ?? false) }
        if !gestures.isEmpty { eligible = nil }
        return routed
    }

    mutating func reset() { eligible = nil }
}

/// The cancellation order required before an IOHID callback context or report
/// buffer enters deferred release. Unregister and close are synchronous; two
/// following main-run-loop turns cover callbacks already queued before them.
struct PenHIDCancellation {
    private(set) var cancelled = false
    mutating func cancel(unregisterValue: () -> Void, unregisterReport: () -> Void,
                         unschedule: () -> Void, close: () -> Void) {
        guard !cancelled else { return }
        unregisterValue(); unregisterReport(); unschedule(); close(); cancelled = true
    }
}

private final class PenHIDRecord {
    weak var owner: PenButtonAgent?
    let id: UInt64, device: IOHIDDevice, product: String, vendor: Int, productID: Int
    let buffer = UnsafeMutablePointer<UInt8>.allocate(capacity: 256)
    var samples: Set<String> = []
    var cancellation = PenHIDCancellation()
    init(owner: PenButtonAgent, id: UInt64, device: IOHIDDevice, product: String, vendor: Int, productID: Int) {
        self.owner = owner; self.id = id; self.device = device; self.product = product
        self.vendor = vendor; self.productID = productID
    }
    deinit { buffer.deallocate() }
}

final class PenHIDRetirement {
    typealias Scheduler = (@escaping () -> Void) -> Void
    static let shared = PenHIDRetirement()
    private let schedule: Scheduler
    private var waiting: [AnyObject] = []
    private var protected: [AnyObject] = []
    private var armed = false

    init(schedule: @escaping Scheduler = { block in
        CFRunLoopPerformBlock(CFRunLoopGetMain(), CFRunLoopMode.defaultMode.rawValue, block)
        CFRunLoopWakeUp(CFRunLoopGetMain())
    }) { self.schedule = schedule }

    var pendingCount: Int { waiting.count + protected.count }

    func retain(_ object: AnyObject) {
        waiting.append(object)
        arm()
    }

    private func arm() {
        guard !armed else { return }
        armed = true
        schedule { [weak self] in self?.protectOneTurn() }
    }

    private func protectOneTurn() {
        protected.append(contentsOf: waiting)
        waiting.removeAll()
        schedule { [weak self] in self?.releaseGeneration() }
    }

    private func releaseGeneration() {
        protected.removeAll()
        armed = false
        if !waiting.isEmpty { arm() }
    }
}

final class PenButtonAgent {
    var recognizer: PenButtonRecognizer
    var fired: (PenButtonGesture, Bool) -> Void = { _, _ in }
    var sessionEligible: () -> Bool = { false }
    var changed: () -> Void = {}
    var logger: (String) -> Void
    var loadMapping: () -> PenButtonStoredMapping?
    var saveMapping: (PenButtonStoredMapping) -> Void
    private var manager: IOHIDManager?
    private var records: [UInt64: PenHIDRecord] = [:]
    private(set) var ownership = PenButtonOwnership()
    private var timer: DispatchSourceTimer?
    private var sessionGate = PenButtonSessionGate()
    private(set) var reports = 0, reportSamples = 0, ambiguityEvents = 0
    private let evidencePath: String

    init(doubleClickMs: UInt64 = UInt64((NSEvent.doubleClickInterval * 1000).rounded()),
         logger: @escaping (String) -> Void = { _ in },
         loadMapping: (() -> PenButtonStoredMapping?)? = nil,
         saveMapping: ((PenButtonStoredMapping) -> Void)? = nil) {
        recognizer = PenButtonRecognizer(timing: PenButtonTiming(doubleClickMs: max(200, doubleClickMs)))
        self.logger = logger
        let domain = "org.bigsurf.touch-keyboard" as CFString
        self.loadMapping = loadMapping ?? {
            CFPreferencesAppSynchronize(domain)
            return PenButtonStoredMapping(CFPreferencesCopyAppValue(penMappingKey as CFString, domain))
        }
        self.saveMapping = saveMapping ?? { mapping in
            CFPreferencesSetAppValue(penMappingKey as CFString, mapping.propertyList as CFPropertyList, domain)
            CFPreferencesAppSynchronize(domain)
        }
        evidencePath = NSTemporaryDirectory() + "bigsurf-pen-top-button-evidence.log"
    }

    deinit { stop() }

    var state: [String: Any] {
        let s = recognizer.stats
        return ["PenTopButtonDevices": ownership.devices.count, "PenTopButtonActive": ownership.activeID != nil,
                "PenTopButtonObserving": ownership.observingID != nil,
                "PenTopButtonReports": reports, "PenTopButtonReportSamples": reportSamples,
                "PenTopButtonAmbiguous": ownership.currentAmbiguity, "PenTopButtonAmbiguityEvents": ambiguityEvents,
                "PenTopButtonEvidencePath": evidencePath, "PenTopButtonPresses": s.presses,
                "PenTopButtonClicks": s.clicks, "PenTopButtonDoubleClicks": s.doubleClicks,
                "PenTopButtonHolds": s.holds, "PenTopButtonDuplicates": s.duplicates,
                "PenTopButtonMalformed": s.malformed, "PenTopButtonAttaches": s.attaches,
                "PenTopButtonDetaches": s.detaches, "PenTopButtonReconnects": s.reconnects]
    }

    func stop() {
        timer?.cancel(); timer = nil
        for id in Array(records.keys) { retire(id) }
        if let m = manager {
            IOHIDManagerUnscheduleFromRunLoop(m, CFRunLoopGetMain(), CFRunLoopMode.defaultMode.rawValue)
            IOHIDManagerClose(m, IOOptionBits(kIOHIDOptionsTypeNone))
        }
        manager = nil; ownership = PenButtonOwnership(); recognizer.detach(); sessionGate.reset()
    }

    private func retire(_ id: UInt64) {
        guard let record = records.removeValue(forKey: id) else { return }
        record.cancellation.cancel(
            unregisterValue: { IOHIDDeviceRegisterInputValueCallback(record.device, nil, nil) },
            unregisterReport: { IOHIDDeviceRegisterInputReportCallback(record.device, record.buffer, 0, nil, nil) },
            unschedule: { IOHIDDeviceUnscheduleFromRunLoop(record.device, CFRunLoopGetMain(), CFRunLoopMode.defaultMode.rawValue) },
            close: { IOHIDDeviceClose(record.device, IOOptionBits(kIOHIDOptionsTypeNone)) })
        let oldActive = ownership.activeID
        _ = ownership.remove(id); reconcileActive(from: oldActive)
        PenHIDRetirement.shared.retain(record)
        logger("pen top button: detached \(record.product)")
        changed()
    }

    private func reconcileActive(from old: UInt64?) {
        let new = ownership.activeID
        guard old != new else { return }
        timer?.cancel(); timer = nil; sessionGate.reset()
        if old != nil { recognizer.detach() }
        if new != nil { recognizer.attach() }
    }
}
