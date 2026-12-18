// SPDX-License-Identifier: BSD-3-Clause
// #80: per-user agent that shows macOS's Accessibility Keyboard when a touch puts
// the focus in a text field and no hardware keyboard is attached, and hides it
// again (KeyboardPolicy.swift decides). Event driven: Accessibility focus and
// caret notifications of the frontmost app, Bluetooth keyboard match/terminate
// notifications; the registry is read only when one of those arrives.
// #612 the same agent shows Windows-style caret and selection handles after a touch
// (TouchSelectionAgent below) and therefore runs an AppKit event loop (.accessory).
//
// Needs the Accessibility grant (System Settings > Privacy & Security >
// Accessibility) for the AX notifications; nothing else. The keyboard itself is
// the input source com.apple.inputmethod.AssistiveControl, selected and
// deselected through Text Input Sources, which asks for no permission.
import AppKit
import ApplicationServices
import Carbon
import IOKit

final class Presenter {
    static let sourceID = "com.apple.inputmethod.AssistiveControl"
    private func source() -> TISInputSource? {
        let filter = [kTISPropertyInputSourceID as String: Presenter.sourceID] as CFDictionary
        guard let list = TISCreateInputSourceList(filter, true)?.takeRetainedValue() as? [TISInputSource] else { return nil }
        return list.first
    }
    private func flag(_ s: TISInputSource, _ key: CFString) -> Bool {
        guard let raw = TISGetInputSourceProperty(s, key) else { return false }
        return CFBooleanGetValue(Unmanaged<CFBoolean>.fromOpaque(raw).takeUnretainedValue())
    }
    var visible: Bool { source().map { flag($0, kTISPropertyInputSourceIsSelected) } ?? false }
    func show() {
        guard let s = source() else { log("no input source \(Presenter.sourceID)"); return }
        if !flag(s, kTISPropertyInputSourceIsEnabled) { _ = TISEnableInputSource(s) }
        let status = TISSelectInputSource(s)
        log("show status \(status)")
    }
    func hide() {
        guard let s = source() else { return }
        log("hide status \(TISDeselectInputSource(s))")
    }
}

func log(_ message: String) {
    FileHandle.standardError.write(("bigsurf-touch-keyboard: " + message + "\n").data(using: .utf8)!)
}

enum Registry {
    static func property(_ className: String, _ key: String) -> CFTypeRef? {
        let service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(className))
        guard service != IO_OBJECT_NULL else { return nil }
        defer { IOObjectRelease(service) }
        return IORegistryEntryCreateCFProperty(service, key as CFString, kCFAllocatorDefault, 0)?.takeRetainedValue()
    }
    static var directTouch: Bool {
        directTouchFeaturesEnabled(property("BigSurfTouchAdapter", "TouchMode") as? String)
    }
    static var lastTapNs: UInt64? {
        guard directTouch else { return nil }
        return (property("BigSurfTouchAdapter", "TouchLastTapNs") as? NSNumber)?.uint64Value
    }
    static var typeCover: Bool? {
        guard let v = property("SurfaceSerialHubDriver", "TypeCoverConnected"),
              CFGetTypeID(v) == CFBooleanGetTypeID() else { return nil }
        return CFBooleanGetValue((v as! CFBoolean))
    }
    static let bluetoothTransports = ["Bluetooth", "Bluetooth Low Energy"]
    static func keyboardMatching(_ transport: String) -> CFMutableDictionary {
        let match = IOServiceMatching("IOHIDDevice")! as NSMutableDictionary
        match[kIOPropertyMatchKey] = ["Transport": transport, "PrimaryUsagePage": 1, "PrimaryUsage": 6]
        return match as CFMutableDictionary
    }
    static var bluetoothKeyboards: Int {
        var count = 0
        for transport in bluetoothTransports {
            var iterator: io_iterator_t = 0
            guard IOServiceGetMatchingServices(kIOMainPortDefault, keyboardMatching(transport), &iterator) == KERN_SUCCESS else { continue }
            while case let s = IOIteratorNext(iterator), s != IO_OBJECT_NULL { count += 1; IOObjectRelease(s) }
            IOObjectRelease(iterator)
        }
        return count
    }
    static var hardware: HardwareKeyboards { HardwareKeyboards(typeCover: typeCover, bluetooth: bluetoothKeyboards) }
}

final class Agent {
    var policy = KeyboardPolicy()
    let presenter = Presenter()
    var observer: AXObserver?
    var observedApp: AXUIElement?
    var ports: [IONotificationPortRef] = []
    var selection: TouchSelectionAgent?

    func apply(_ action: KeyboardAction) {
        switch action {
        case .show: presenter.show()
        case .hide: presenter.hide()
        case .none: break
        }
    }

    /// #823 the keyboard-toggle binding.
    func toggleKeyboard() -> String {
        let action = policy.toggled(visible: presenter.visible)
        apply(action)
        return action == .show ? "shown" : "hidden"
    }

    func focusChanged() {
        guard let app = observedApp else { return }
        // The Ace daemon writes /Library/Preferences/org.bigsurf.touch-keyboard.plist as
        // root; CFPreferencesCopyAppValue searches the any-user domain of that file, and
        // the synchronize drops this process's cached copy so a change needs no restart.
        let domain = "org.bigsurf.touch-keyboard" as CFString
        CFPreferencesAppSynchronize(domain)
        let enabled = (CFPreferencesCopyAppValue("OnscreenKeyboard" as CFString, domain) as? Bool) ?? true
        if !enabled { log("OnscreenKeyboard is off: no keyboard shown") }
        apply(policy.focusChanged(focused(app), lastTapNs: Registry.lastTapNs,
                                  nowNs: clock_gettime_nsec_np(CLOCK_UPTIME_RAW),
                                  hardware: Registry.hardware, visible: presenter.visible,
                                  enabled: enabled))
    }

    func focused(_ app: AXUIElement) -> FocusedElement? {
        var value: CFTypeRef?
        guard AXUIElementCopyAttributeValue(app, kAXFocusedUIElementAttribute as CFString, &value) == .success,
              let v = value, CFGetTypeID(v) == AXUIElementGetTypeID() else { return nil }
        return describe(v as! AXUIElement)
    }

    func observe(_ pid: pid_t) {
        if let old = observer {
            CFRunLoopRemoveSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(old), .defaultMode)
        }
        observer = nil; observedApp = nil
        var created: AXObserver?
        let callback: AXObserverCallback = { _, _, _, refcon in
            let agent = Unmanaged<Agent>.fromOpaque(refcon!).takeUnretainedValue()
            agent.focusChanged()
            agent.selection?.selectionNotified() // #612
        }
        guard AXObserverCreate(pid, callback, &created) == .success, let obs = created else { return }
        let app = AXUIElementCreateApplication(pid)
        let me = Unmanaged.passUnretained(self).toOpaque()
        for n in [kAXFocusedUIElementChangedNotification, kAXSelectedTextChangedNotification] {
            _ = AXObserverAddNotification(obs, app, n as CFString, me)
        }
        CFRunLoopAddSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(obs), .defaultMode)
        observer = obs; observedApp = app
    }

    func watchBluetoothKeyboards() {
        let callback: IOServiceMatchingCallback = { refcon, iterator in
            while case let s = IOIteratorNext(iterator), s != IO_OBJECT_NULL { IOObjectRelease(s) }
            let agent = Unmanaged<Agent>.fromOpaque(refcon!).takeUnretainedValue()
            agent.apply(agent.policy.hardwareChanged(Registry.hardware, visible: agent.presenter.visible))
        }
        let me = Unmanaged.passUnretained(self).toOpaque()
        for transport in Registry.bluetoothTransports {
            for type in [kIOFirstMatchNotification, kIOTerminatedNotification] {
                guard let port = IONotificationPortCreate(kIOMainPortDefault) else { continue }
                CFRunLoopAddSource(CFRunLoopGetMain(), IONotificationPortGetRunLoopSource(port).takeUnretainedValue(), .defaultMode)
                var iterator: io_iterator_t = 0
                if IOServiceAddMatchingNotification(port, type, Registry.keyboardMatching(transport), callback, me, &iterator) == KERN_SUCCESS {
                    while case let s = IOIteratorNext(iterator), s != IO_OBJECT_NULL { IOObjectRelease(s) } // arm
                }
                ports.append(port)
            }
        }
    }

    func start() {
        let trusted = AXIsProcessTrustedWithOptions([kAXTrustedCheckOptionPrompt.takeUnretainedValue() as String: true] as CFDictionary)
        if !trusted { log("waiting for the Accessibility grant") }
        // Posted when the Accessibility list changes; retry then.
        DistributedNotificationCenter.default().addObserver(forName: NSNotification.Name("com.apple.accessibility.api"),
                                                            object: nil, queue: .main) { [weak self] _ in
            DispatchQueue.main.asyncAfter(deadline: .now() + 1) {
                if AXIsProcessTrusted(), let app = NSWorkspace.shared.frontmostApplication { self?.observe(app.processIdentifier) }
            }
        }
        NSWorkspace.shared.notificationCenter.addObserver(forName: NSWorkspace.didActivateApplicationNotification,
                                                          object: nil, queue: .main) { [weak self] note in
            guard let app = note.userInfo?[NSWorkspace.applicationUserInfoKey] as? NSRunningApplication else { return }
            self?.observe(app.processIdentifier)
        }
        if let app = NSWorkspace.shared.frontmostApplication { observe(app.processIdentifier) }
        watchBluetoothKeyboards()
    }
}

/// The Accessibility description KeyboardPolicy and TouchSelection judge.
func describe(_ element: AXUIElement) -> FocusedElement {
    func string(_ key: String) -> String? {
        var out: CFTypeRef?
        return AXUIElementCopyAttributeValue(element, key as CFString, &out) == .success ? out as? String : nil
    }
    var settable = DarwinBoolean(false)
    let settableOK = AXUIElementIsAttributeSettable(element, kAXValueAttribute as CFString, &settable) == .success
    var enabled: CFTypeRef?
    let enabledOK = AXUIElementCopyAttributeValue(element, kAXEnabledAttribute as CFString, &enabled) == .success
    return FocusedElement(role: string(kAXRoleAttribute), subrole: string(kAXSubroleAttribute),
                          valueSettable: settableOK && settable.boolValue,
                          enabled: enabledOK ? (enabled as? Bool) : nil)
}

// #612 (T19-T21) touch selection handles; KeyboardPolicy.swift TouchSelection decides
// and SelectionController runs it. A pointer press in another app is a touch when
// one of BigSurfTouchAdapter's sequence counters moved since the previous press.
// After a touch press the focused element's selection gets a caret handle
// (editable text, empty selection) or two range handles. AppKit text is read as
// AXSelectedTextRange (AXRangeSource); WebKit content (Safari page text and
// contenteditable) as text markers (AXMarkerSpace through MarkerRangeSource). A
// handle is a borderless non-activating panel: the touch on it is a pointer press
// delivered to this agent, so the app keeps key focus, and its drag writes the
// selection at the insertion point under the finger. Scroll, magnify, rotate and
// swipe events (the trackpad bridge's second contact) hide the handles or cancel a
// drag; 250 ms after the last one the handles come back at the text's new place.
// While a handle is dragged the adapter's TouchDragExtraContacts is read every
// 30 ms: the kernel keeps a one-finger drag going when another finger lands, so
// only that counter shows it. Readout: <DARWIN_USER_TEMP_DIR>bigsurf-touch-keyboard.state.plist.
final class HandlePanel: NSPanel {
    override var canBecomeKey: Bool { false }
    override var canBecomeMain: Bool { false }
}

final class HandleView: NSView {
    weak var owner: TouchSelectionAgent?
    var handle: SelectionHandle = .caret
    override func acceptsFirstMouse(for event: NSEvent?) -> Bool { true }
    override func draw(_ dirtyRect: NSRect) {
        let r = bounds, d: CGFloat = 16
        NSColor.controlAccentColor.setFill()
        NSBezierPath(rect: NSRect(x: r.midX - 1, y: r.maxY - 6, width: 2, height: 6)).fill() // stem up to the text
        let circle = NSBezierPath(ovalIn: NSRect(x: r.midX - d / 2, y: r.maxY - 6 - d, width: d, height: d))
        circle.fill()
        NSColor.white.setStroke(); circle.lineWidth = 2; circle.stroke()
    }
    override func mouseDown(with event: NSEvent) { owner?.handleDown(handle) }
    override func mouseDragged(with event: NSEvent) { owner?.handleDragged() }
    override func mouseUp(with event: NSEvent) { owner?.handleUp() }
}

func axCopy(_ el: AXUIElement, _ attribute: String) -> CFTypeRef? {
    var value: CFTypeRef?
    return AXUIElementCopyAttributeValue(el, attribute as CFString, &value) == .success ? value : nil
}

func axCopy(_ el: AXUIElement, _ attribute: String, _ parameter: CFTypeRef) -> CFTypeRef? {
    var value: CFTypeRef?
    return AXUIElementCopyParameterizedAttributeValue(el, attribute as CFString, parameter, &value) == .success ? value : nil
}

func axRect(_ v: CFTypeRef?) -> CGRect? {
    guard let v = v, CFGetTypeID(v) == AXValueGetTypeID() else { return nil }
    var r = CGRect.zero
    return AXValueGetValue(v as! AXValue, .cgRect, &r) ? r : nil
}

/// AppKit text: AXSelectedTextRange, AXBoundsForRange, AXRangeForPosition.
final class AXRangeSource: TextRangeSource {
    let el: AXUIElement
    let element: FocusedElement
    init(_ el: AXUIElement, _ element: FocusedElement) { self.el = el; self.element = element }
    var kind: String { "range" }
    func selectedRange() -> TextRange? {
        guard let v = axCopy(el, kAXSelectedTextRangeAttribute), CFGetTypeID(v) == AXValueGetTypeID() else { return nil }
        var r = CFRange()
        return AXValueGetValue(v as! AXValue, .cfRange, &r) ? TextRange(r.location, r.length) : nil
    }
    func select(_ range: TextRange) -> Bool {
        var cf = CFRange(location: range.location, length: range.length)
        guard let v = AXValueCreate(.cfRange, &cf) else { return false }
        return AXUIElementSetAttributeValue(el, kAXSelectedTextRangeAttribute as CFString, v) == .success
    }
    func characterBounds(_ range: TextRange) -> CGRect? {
        var cf = CFRange(location: range.location, length: range.length)
        guard let arg = AXValueCreate(.cfRange, &cf), let r = axRect(axCopy(el, kAXBoundsForRangeParameterizedAttribute, arg)),
              r.height > 0 else { return nil }
        return r
    }
    var characterCount: Int? { axCopy(el, kAXNumberOfCharactersAttribute) as? Int }
    func insertionIndex(at point: CGPoint) -> Int? {
        var p = point
        guard let arg = AXValueCreate(.cgPoint, &p), let v = axCopy(el, kAXRangeForPositionParameterizedAttribute, arg),
              CFGetTypeID(v) == AXValueGetTypeID() else { return nil }
        var r = CFRange()
        guard AXValueGetValue(v as! AXValue, .cfRange, &r), r.location >= 0 else { return nil }
        return nearestInsertion(character: r.location, point: point, bounds: characterBounds(TextRange(r.location, 1)))
    }
}

/// WebKit content: the selection and positions as AXTextMarkers.
struct AXMarkerSpace: TextMarkerSpace {
    static let required = [kAXTextMarkerForPositionParameterizedAttribute, kAXBoundsForTextMarkerRangeParameterizedAttribute,
                           kAXIndexForTextMarkerParameterizedAttribute, kAXTextMarkerForIndexParameterizedAttribute]
    let el: AXUIElement
    let element: FocusedElement

    /// WebKit elements list the marker parameterized attributes; AppKit text does not.
    static func supported(_ el: AXUIElement) -> Bool {
        var names: CFArray?
        guard AXUIElementCopyParameterizedAttributeNames(el, &names) == .success,
              let list = names as? [String] else { return false }
        return required.allSatisfy { list.contains($0) }
    }

    func selectedMarkers() -> (start: AXTextMarker, end: AXTextMarker)? {
        guard let v = axCopy(el, kAXSelectedTextMarkerRangeAttribute), CFGetTypeID(v) == AXTextMarkerRangeGetTypeID() else { return nil }
        let range = v as! AXTextMarkerRange
        return (AXTextMarkerRangeCopyStartMarker(range), AXTextMarkerRangeCopyEndMarker(range))
    }
    func setSelectedMarkers(_ start: AXTextMarker, _ end: AXTextMarker) -> Bool {
        let range = AXTextMarkerRangeCreate(kCFAllocatorDefault, start, end)
        return AXUIElementSetAttributeValue(el, kAXSelectedTextMarkerRangeAttribute as CFString, range) == .success
    }
    /// WebKit counts from the start of the document for every element, both ways,
    /// and answers NSNotFound for a marker it no longer knows.
    func index(of marker: AXTextMarker) -> Int? {
        guard let i = (axCopy(el, kAXIndexForTextMarkerParameterizedAttribute, marker) as? NSNumber)?.intValue,
              i >= 0, i != NSNotFound else { return nil }
        return i
    }
    func marker(forIndex index: Int) -> AXTextMarker? {
        guard let v = axCopy(el, kAXTextMarkerForIndexParameterizedAttribute, index as CFNumber),
              CFGetTypeID(v) == AXTextMarkerGetTypeID() else { return nil }
        return (v as! AXTextMarker)
    }
    func marker(at point: CGPoint) -> AXTextMarker? {
        var p = point
        guard let arg = AXValueCreate(.cgPoint, &p), let v = axCopy(el, kAXTextMarkerForPositionParameterizedAttribute, arg),
              CFGetTypeID(v) == AXTextMarkerGetTypeID() else { return nil }
        return (v as! AXTextMarker)
    }
    func bounds(_ start: AXTextMarker, _ end: AXTextMarker) -> CGRect? {
        axRect(axCopy(el, kAXBoundsForTextMarkerRangeParameterizedAttribute, AXTextMarkerRangeCreate(kCFAllocatorDefault, start, end)))
    }
}

final class TouchSelectionAgent {
    let controller: SelectionController
    var panels: [SelectionHandle: HandlePanel] = [:]
    var lastApp = "", lastRole = ""
    var monitors: [Any] = []
    var adapterPoll: Timer?
    var settle: DispatchWorkItem?
    let statePath: String
    /// #823 the binding keys (ShellAgent.bindingState), written with the selection's.
    var extraState: () -> [String: Any] = { [:] }
    static let size: CGFloat = 36 // ~7 mm on the Surface panel, Windows' gripper target
    static let settleSeconds = 0.25 // no gesture event this long: the pan or zoom ended

    init() {
        statePath = stateFilePath()
        controller = SelectionController(adapter: Self.readCounters())
        controller.redraw = { [weak self] in self?.layoutHandles() }
        controller.changed = { [weak self] in self?.writeState() }
        controller.visible = { line in
            let height = NSScreen.screens.first?.frame.height ?? 0
            let p = NSPoint(x: line.minX, y: height - line.midY)
            return NSScreen.screens.contains { NSPointInRect(p, $0.frame) }
        }
    }

    static var nowNs: UInt64 { clock_gettime_nsec_np(CLOCK_UPTIME_RAW) }
    /// AX coordinates have their origin at the primary screen's top left.
    static func axPoint(_ p: NSPoint) -> CGPoint { CGPoint(x: p.x, y: (NSScreen.screens.first?.frame.height ?? 0) - p.y) }

    static func readCounters() -> TouchCounters? {
        let service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("BigSurfTouchAdapter"))
        guard service != IO_OBJECT_NULL else { return nil }
        defer { IOObjectRelease(service) }
        func n(_ key: String) -> UInt32 {
            (IORegistryEntryCreateCFProperty(service, key as CFString, kCFAllocatorDefault, 0)?
                .takeRetainedValue() as? NSNumber)?.uint32Value ?? 0
        }
        return TouchCounters(taps: n("TouchTaps"), drags: n("TouchDrags"), holds: n("TouchHolds"),
                             secondaryTaps: n("TouchChordTaps") &+ n("TouchPressTaps"),
                             dragExtraContacts: n("TouchDragExtraContacts"))
    }

    /// The focused element's text, as markers where WebKit offers them.
    func focusedSource() -> TextRangeSource? {
        guard let v = axCopy(AXUIElementCreateSystemWide(), kAXFocusedUIElementAttribute),
              CFGetTypeID(v) == AXUIElementGetTypeID() else { return nil }
        let el = v as! AXUIElement
        let info = describe(el)
        if controller.policy.dragging == nil {
            lastRole = info.role ?? ""; lastApp = NSWorkspace.shared.frontmostApplication?.bundleIdentifier ?? ""
        }
        if AXMarkerSpace.supported(el) { return MarkerRangeSource(AXMarkerSpace(el: el, element: info)) }
        return AXRangeSource(el, info)
    }

    func pressed() {
        guard Registry.directTouch else { controller.appChanged(); return }
        controller.pressed(Self.readCounters(), nowNs: Self.nowNs)
    }

    func released() {
        guard Registry.directTouch else { controller.appChanged(); return }
        guard controller.released(nowNs: Self.nowNs) else { return }
        // A tap where the caret already was posts no notification, and a tap that
        // activates its app can land before this agent observes that app: read once.
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.15) { [weak self] in self?.selectionNotified() }
    }

    func selectionNotified() {
        guard Registry.directTouch else { controller.appChanged(); return }
        controller.selectionRead(focusedSource(), nowNs: Self.nowNs)
    }

    func gestured() {
        guard Registry.directTouch else { controller.appChanged(); return }
        controller.gesture()
        settle?.cancel(); settle = nil
        guard controller.policy.reshowPending else { return }
        let work = DispatchWorkItem { [weak self] in
            guard let self = self else { return }
            self.settle = nil
            guard Registry.directTouch else { self.controller.appChanged(); return }
            self.controller.gestureEnded(self.focusedSource())
        }
        settle = work
        DispatchQueue.main.asyncAfter(deadline: .now() + Self.settleSeconds, execute: work)
    }

    func makePanel(_ handle: SelectionHandle) -> HandlePanel {
        let s = TouchSelectionAgent.size
        let panel = HandlePanel(contentRect: NSRect(x: 0, y: 0, width: s, height: s),
                                styleMask: [.borderless, .nonactivatingPanel], backing: .buffered, defer: false)
        panel.isOpaque = false; panel.backgroundColor = .clear; panel.hasShadow = false
        panel.level = .statusBar; panel.hidesOnDeactivate = false; panel.becomesKeyOnlyIfNeeded = true
        panel.collectionBehavior = [.canJoinAllSpaces, .transient, .ignoresCycle, .fullScreenAuxiliary]
        let view = HandleView(frame: NSRect(x: 0, y: 0, width: s, height: s))
        view.owner = self; view.handle = handle
        panel.contentView = view
        panels[handle] = panel
        return panel
    }

    func layoutHandles() {
        let frames = controller.frames
        for (h, panel) in panels where !frames.contains(where: { $0.handle == h }) { panel.orderOut(nil) }
        let height = NSScreen.screens.first?.frame.height ?? 0, s = TouchSelectionAgent.size
        for f in frames {
            let panel = panels[f.handle] ?? makePanel(f.handle)
            panel.setFrame(NSRect(x: f.line.minX - s / 2, y: height - f.line.maxY - s, width: s, height: s), display: true)
            panel.orderFrontRegardless()
        }
    }

    func handleDown(_ handle: SelectionHandle) {
        guard Registry.directTouch else { controller.appChanged(); return }
        controller.handleDown(handle, finger: Self.axPoint(NSEvent.mouseLocation), counters: Self.readCounters())
        guard controller.pollsAdapter, adapterPoll == nil else { return }
        // Only while a handle is dragged; the timer stops itself when the drag ends.
        let timer = Timer(timeInterval: 0.03, repeats: true) { [weak self] t in
            guard let self = self, self.controller.pollsAdapter else { t.invalidate(); self?.adapterPoll = nil; return }
            guard Registry.directTouch else { self.controller.appChanged(); t.invalidate(); self.adapterPoll = nil; return }
            self.controller.adapterRead(Self.readCounters())
        }
        RunLoop.main.add(timer, forMode: .common)
        adapterPoll = timer
    }

    func handleDragged() {
        guard Registry.directTouch else { controller.appChanged(); return }
        controller.handleDragged(finger: Self.axPoint(NSEvent.mouseLocation))
    }

    func handleUp() {
        if Registry.directTouch { controller.handleUp(nowNs: Self.nowNs) }
        else { controller.appChanged() }
        adapterPoll?.invalidate(); adapterPoll = nil
    }

    func writeState() {
        let c = controller.policy.counters
        let state: [String: Any] = [
            "TouchSelectionLayout": controller.policy.layout.name, "TouchSelectionHandlesShown": controller.frames.count,
            "TouchSelectionCarets": c.carets, "TouchSelectionWords": c.words, "TouchSelectionRanges": c.ranges,
            "TouchSelectionHandleDrags": c.handleDrags, "TouchSelectionHandleMoves": c.handleMoves,
            "TouchSelectionHandleCommits": c.handleCommits, "TouchSelectionCancels": c.cancels,
            "TouchSelectionContactCancels": c.contactCancels, "TouchSelectionReshows": c.reshows,
            "TouchSelectionHides": c.hides, "TouchSelectionTouchPresses": controller.touchPresses,
            "TouchSelectionMousePresses": controller.mousePresses, "TouchSelectionWrites": controller.writes,
            "TouchSelectionAXFailures": controller.axFailures, "TouchSelectionLocation": controller.lastRange.location,
            "TouchSelectionLength": controller.lastRange.length, "TouchSelectionApp": lastApp, "TouchSelectionRole": lastRole,
            "TouchSelectionSource": controller.source?.kind ?? "none",
            "TouchSelectionDragExtraContacts": controller.adapter?.dragExtraContacts ?? 0,
            "TouchSelectionUpdatedNs": Self.nowNs,
        ].merging(extraState()) { $1 }
        guard let data = try? PropertyListSerialization.data(fromPropertyList: state, format: .xml, options: 0) else { return }
        try? data.write(to: URL(fileURLWithPath: statePath), options: .atomic)
    }

    func start() {
        let presses: NSEvent.EventTypeMask = [.leftMouseDown, .rightMouseDown, .otherMouseDown]
        let releases: NSEvent.EventTypeMask = [.leftMouseUp, .rightMouseUp, .otherMouseUp]
        let gestures: NSEvent.EventTypeMask = [.scrollWheel, .magnify, .rotate, .swipe, .smartMagnify]
        if let m = NSEvent.addGlobalMonitorForEvents(matching: presses, handler: { [weak self] _ in self?.pressed() }) { monitors.append(m) }
        if let m = NSEvent.addGlobalMonitorForEvents(matching: releases, handler: { [weak self] _ in self?.released() }) { monitors.append(m) }
        if let m = NSEvent.addGlobalMonitorForEvents(matching: gestures, handler: { [weak self] _ in self?.gestured() }) { monitors.append(m) }
        // While a handle is dragged the pointer is over its panel, so gestures arrive here.
        if let m = NSEvent.addLocalMonitorForEvents(matching: gestures, handler: { [weak self] e in
            self?.gestured()
            return e
        }) { monitors.append(m) }
        NSWorkspace.shared.notificationCenter.addObserver(forName: NSWorkspace.didActivateApplicationNotification,
                                                          object: nil, queue: .main) { [weak self] _ in
            self?.controller.appChanged()
        }
        writeState()
    }
}

/// <DARWIN_USER_TEMP_DIR>bigsurf-touch-keyboard.state.plist, the agent's readout.
func stateFilePath() -> String {
    var buffer = [CChar](repeating: 0, count: Int(PATH_MAX))
    _ = confstr(_CS_DARWIN_USER_TEMP_DIR, &buffer, buffer.count)
    return String(cString: buffer) + "bigsurf-touch-keyboard.state.plist"
}

/// #823 `--perform-row N`: ask the running agent of this user's session to perform row
/// N of the stored TouchBindingActions table, wait up to 5 s for its state plist to
/// report it, and print the result. Exit 0 performed, 1 failed, 2 no answer.
func performRowClient(_ argument: String?) -> Int32 {
    guard let text = argument, let row = Int(text), (1...lastBindingRow).contains(row) else {
        print("usage: bigsurf-touch-keyboard --perform-row N (1...\(lastBindingRow))"); return 2
    }
    let path = stateFilePath()
    func read() -> [String: Any]? {
        guard let data = FileManager.default.contents(atPath: path) else { return nil }
        return (try? PropertyListSerialization.propertyList(from: data, format: nil)) as? [String: Any]
    }
    let before = (read()?["TouchBindingUpdatedNs"] as? NSNumber)?.uint64Value
    DistributedNotificationCenter.default().postNotificationName(ShellAgent.performRowNotification, object: String(row),
                                                                 userInfo: nil, deliverImmediately: true)
    for _ in 0..<100 {
        usleep(50_000)
        guard let s = read(), let at = (s["TouchBindingUpdatedNs"] as? NSNumber)?.uint64Value, at != before,
              (s["TouchBindingLastRow"] as? NSNumber)?.intValue == row else { continue }
        let result = s["TouchBindingLastResult"] as? String ?? "?"
        let performed = s["TouchBindingPerformed"] ?? "?", failed = s["TouchBindingFailed"] ?? "?"
        print("row \(row): \(result) (TouchBindingPerformed \(performed), TouchBindingFailed \(failed), TouchBindingLocked \(s["TouchBindingLocked"] ?? "?"), TouchBindingPostAccess \(s["TouchBindingPostAccess"] ?? "?"))")
        return s["TouchBindingLastOk"] as? Bool == true ? 0 : 1
    }
    print("row \(row): no answer from the agent in 5 s (not running in this session?)")
    return 2
}

if let i = CommandLine.arguments.firstIndex(of: "--perform-row") {
    let next = CommandLine.arguments.index(after: i)
    exit(performRowClient(next < CommandLine.arguments.count ? CommandLine.arguments[next] : nil))
}

// Handle windows need an AppKit event loop; .accessory keeps the agent out of the
// Dock and the app switcher.
NSApplication.shared.setActivationPolicy(.accessory)
let agent = Agent()
agent.start()
// #79/#81 shell actions and the VoiceOver touch profile (ShellAgent.swift).
let shell = ShellAgent()
let selection = TouchSelectionAgent()
// #823 binding actions: the keyboard toggle and the state plist's binding keys.
shell.toggleKeyboard = { agent.toggleKeyboard() }
shell.stateChanged = { selection.writeState() }
// #853 scroll direction per device kind (ScrollDirection.swift): its counters join the state plist.
let scroll = ScrollAgent()
scroll.log = { log($0) }
scroll.stateChanged = { selection.writeState() }
// #906 the panel refresh rate (PanelRefresh.swift): its readout joins the state plist too.
let panelRefresh = PanelRefreshAgent()
panelRefresh.log = { log($0) }
panelRefresh.stateChanged = { selection.writeState() }
// The readback (the rate the panel runs, a switch that did not take) goes to aced in the layout report.
panelRefresh.sessionActive = { shell.currentSession() == .active }
panelRefresh.report = { shell.reportLayout("panel refresh") }
shell.panelVocabulary = { panelRefresh.vocabulary() }
// Ace S10 the frame meter (FrameMeter.swift): off unless display.frame-meter is on; its counters join the state plist.
let frameMeter = FrameMeterAgent()
frameMeter.log = { log($0) }
frameMeter.stateChanged = { selection.writeState() }
selection.extraState = { shell.bindingState.merging(scroll.state) { $1 }.merging(panelRefresh.state) { $1 }
    .merging(frameMeter.state) { $1 } }
shell.start()
agent.selection = selection
selection.start()
scroll.start()
panelRefresh.start()
frameMeter.start()
NSApplication.shared.run()
