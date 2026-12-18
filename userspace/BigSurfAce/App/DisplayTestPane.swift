// SPDX-License-Identifier: BSD-3-Clause
// The Display test pane (#694): each screen's EDR headroom, a bright zone and
// full-screen HDR patterns on a chosen screen, and the state file the operator
// reads over ssh. DisplayTestModel.swift decides what is shown; this file puts
// it on screen.
//
// EDR route: plain CALayers. Each patch is a layer whose backgroundColor is a
// CGColor in extended linear sRGB tagged with its content headroom
// (CGColor(headroom:)), each ramp a 32-bit float CGImage in the same space
// tagged with CGImageCreateCopyWithContentHeadroom, and every such layer has
// preferredDynamicRange = .high. WindowServer's Core Animation composites them
// and CoreDisplay raises the screen's headroom; the app itself creates no
// MTLDevice, compiles no shader and allocates no drawable, so the only GPU
// code involved is the compositor's, which already runs every frame.
import AppKit
import SwiftUI

extension NSScreen {
    var displayID: UInt32 { (deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber)?.uint32Value ?? 0 }
    var headroom: Headroom {
        Headroom(current: Double(maximumExtendedDynamicRangeColorComponentValue),
                 potential: Double(maximumPotentialExtendedDynamicRangeColorComponentValue),
                 reference: Double(maximumReferenceExtendedDynamicRangeColorComponentValue))
    }
    var testScreen: DisplayTest.Screen { DisplayTest.Screen(name: localizedName, id: displayID, headroom: headroom) }
    var canvas: Canvas { Canvas(width: Double(frame.width), height: Double(frame.height), scale: Double(backingScaleFactor)) }
}

/// Builds the layers of a PatternFrame.
enum EDRLayers {
    static let linear = CGColorSpace(name: CGColorSpace.extendedLinearSRGB)!

    static func color(_ v: Double) -> CGColor {
        let c = CGFloat(v)
        if v > 1, let tagged = CGColor(headroom: Float(v), colorSpace: linear, red: c, green: c, blue: c, alpha: 1) { return tagged }
        return CGColor(colorSpace: linear, components: [c, c, c, 1]) ?? CGColor(gray: min(1, c), alpha: 1)
    }

    static func image(_ samples: [Double], headroom: Double) -> CGImage? {
        var pixels = [Float]()
        pixels.reserveCapacity(samples.count * 4)
        for s in samples { let f = Float(s); pixels += [f, f, f, 1] }
        let data = pixels.withUnsafeBytes { Data($0) } as CFData
        let info = CGBitmapInfo(rawValue: CGImageAlphaInfo.premultipliedLast.rawValue | CGBitmapInfo.floatComponents.rawValue
                                    | CGBitmapInfo.byteOrder32Little.rawValue)
        guard let provider = CGDataProvider(data: data),
              let image = CGImage(width: samples.count, height: 1, bitsPerComponent: 32, bitsPerPixel: 128, bytesPerRow: samples.count * 16,
                                  space: linear, bitmapInfo: info, provider: provider, decode: nil, shouldInterpolate: false,
                                  intent: .defaultIntent)
        else { return nil }
        return headroom > 1 ? (CGImageCreateCopyWithContentHeadroom(Float(headroom), image) ?? image) : image
    }

    static func text(_ string: String, _ rect: CGRect, size: CGFloat, grey: CGFloat, scale: CGFloat) -> CATextLayer {
        let t = CATextLayer()
        t.string = string
        t.font = NSFont.systemFont(ofSize: size)
        t.fontSize = size
        t.foregroundColor = CGColor(gray: grey, alpha: 1)
        t.alignmentMode = .center
        t.isWrapped = true
        t.contentsScale = scale
        t.frame = rect
        return t
    }

    static func layers(_ f: PatternFrame, scale: CGFloat, labelSize: CGFloat) -> [CALayer] {
        var out: [CALayer] = []
        for fill in f.fills {
            let l = CALayer()
            l.frame = fill.rect
            l.backgroundColor = color(fill.shown)
            l.preferredDynamicRange = .high
            out.append(l)
        }
        for ramp in f.ramps {
            let l = CALayer()
            l.frame = ramp.rect
            l.contents = image(ramp.samples, headroom: ramp.shown)
            l.contentsGravity = .resize
            l.magnificationFilter = .nearest
            l.preferredDynamicRange = .high
            out.append(l)
        }
        for label in f.labels { out.append(text(label.text, label.rect, size: labelSize, grey: 0.35, scale: scale)) }
        return out
    }
}

final class TestWindow: NSWindow {
    override var canBecomeKey: Bool { true }
    override var canBecomeMain: Bool { true }
    override func constrainFrameRect(_ frameRect: NSRect, to screen: NSScreen?) -> NSRect { frameRect }

    convenience init(frame: NSRect, level: NSWindow.Level) {
        self.init(contentRect: frame, styleMask: .borderless, backing: .buffered, defer: false)
        self.level = level
        collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary, .stationary, .ignoresCycle]
        isOpaque = true
        backgroundColor = .black
        hasShadow = false
        hidesOnDeactivate = false
        isReleasedWhenClosed = false
        acceptsMouseMovedEvents = true
    }
}

/// The full-screen patterns: covers the whole screen, menu bar and Dock included.
final class PatternView: NSView {
    weak var controller: DisplayTestController?
    let content = CALayer()
    let caption = CATextLayer()
    var pointer: CGPoint?
    private var cursorTimer: Timer?

    override init(frame: NSRect) {
        super.init(frame: frame)
        wantsLayer = true
        layer?.backgroundColor = CGColor(gray: 0, alpha: 1)
        content.frame = bounds
        layer?.addSublayer(content)
        layer?.addSublayer(caption)
    }
    required init?(coder: NSCoder) { nil }

    override var acceptsFirstResponder: Bool { true }

    func render(_ f: PatternFrame, caption text: String, captionShown: Bool, scale: CGFloat) {
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        content.frame = bounds
        content.sublayers = EDRLayers.layers(f, scale: scale, labelSize: max(12, bounds.height / 70))
        caption.string = text
        caption.font = NSFont.systemFont(ofSize: 11)
        caption.fontSize = 11
        caption.foregroundColor = CGColor(gray: 0.3, alpha: 1)
        caption.alignmentMode = .center
        caption.contentsScale = scale
        caption.frame = CGRect(x: 0, y: 2, width: bounds.width, height: 16)
        caption.isHidden = !captionShown
        CATransaction.commit()
    }

    func scheduleCursorHide() {
        cursorTimer?.invalidate()
        cursorTimer = Timer.scheduledTimer(withTimeInterval: 2, repeats: false) { _ in
            MainActor.assumeIsolated { NSCursor.setHiddenUntilMouseMoves(true) }
        }
    }
    func stopCursorTimer() { cursorTimer?.invalidate(); cursorTimer = nil }

    override func mouseMoved(with event: NSEvent) {
        scheduleCursorHide()
        pointer = convert(event.locationInWindow, from: nil)
        controller?.pointerMoved()
    }
    override func mouseDown(with event: NSEvent) { controller?.closeFullscreen() }

    override func keyDown(with event: NSEvent) {
        guard let controller else { return }
        switch event.keyCode {
        case 53: controller.closeFullscreen()
        case 123: controller.stepPattern(-1)
        case 124: controller.stepPattern(1)
        case 125: controller.stepArea(up: false)
        case 126: controller.stepArea(up: true)
        case 49: controller.space()
        default:
            switch event.charactersIgnoringModifiers?.lowercased() {
            case "h": controller.toggleCaption()
            case "s": controller.toggleStarfield()
            case let c? where Int(c).map({ (1...DisplayPattern.allCases.count).contains($0) }) == true:
                controller.selectPattern(DisplayPattern.allCases[Int(c)! - 1])
            default: super.keyDown(with: event)
            }
        }
    }
}

/// The bright zone: drag it to move it; a click without a drag or Esc closes it.
final class ZoneView: NSView {
    weak var controller: DisplayTestController?
    private var start: NSPoint?
    private var dragged = false

    override init(frame: NSRect) {
        super.init(frame: frame)
        wantsLayer = true
        layer?.backgroundColor = CGColor(gray: 0, alpha: 1)
    }
    required init?(coder: NSCoder) { nil }

    override var acceptsFirstResponder: Bool { true }
    override func acceptsFirstMouse(for event: NSEvent?) -> Bool { true }

    func render(_ f: PatternFrame, scale: CGFloat) {
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        layer?.sublayers = EDRLayers.layers(f, scale: scale, labelSize: 12)
        CATransaction.commit()
    }

    override func mouseDown(with event: NSEvent) { start = NSEvent.mouseLocation; dragged = false }
    override func mouseDragged(with event: NSEvent) {
        guard let start, let window else { return }
        let now = NSEvent.mouseLocation
        if abs(now.x - start.x) + abs(now.y - start.y) > 2 { dragged = true }
        window.setFrameOrigin(NSPoint(x: window.frame.origin.x + now.x - start.x, y: window.frame.origin.y + now.y - start.y))
        self.start = now
    }
    override func mouseUp(with event: NSEvent) { if !dragged { controller?.setZone(false) } }
    override func keyDown(with event: NSEvent) {
        if event.keyCode == 53 { controller?.setZone(false) } else { super.keyDown(with: event) }
    }
}

@MainActor @Observable
final class DisplayTestController {
    static let shared = DisplayTestController()

    var screens: [DisplayTest.Screen] = []
    var selectedID: UInt32 = 0
    var zoneMultiple: ZoneMultiple = .four
    var pattern: DisplayPattern = .window
    var zoneVisible = false
    var fullscreenVisible = false
    var stateError: String?
    var paneRequests = 0

    static var stateURL: URL {
        FileManager.default.homeDirectoryForCurrentUser
            .appendingPathComponent("Library/Application Support/BigSurf/Ace/display-test.json")
    }

    private struct Session {
        var options: DisplayTestOptions
        var screenID: UInt32
        var opened: Double
        var beforeOpen: Headroom
        var frame = PatternFrame()
        var peak = 0.0
    }

    @ObservationIgnored private var sessions: [DisplayTestKind: Session] = [:]
    @ObservationIgnored private var fullWindow: TestWindow?
    @ObservationIgnored private var fullView: PatternView?
    @ObservationIgnored private var zoneWindow: TestWindow?
    @ObservationIgnored private var zoneView: ZoneView?
    @ObservationIgnored private var captionShown = true
    @ObservationIgnored private var viewers = Set<String>()
    @ObservationIgnored private var timer: Timer?
    @ObservationIgnored private var screenObserver: NSObjectProtocol?
    @ObservationIgnored private var keyMonitor: Any?
    @ObservationIgnored private var closeTimers: [DisplayTestKind: Timer] = [:]
    @ObservationIgnored private var lastClosed: Session?
    @ObservationIgnored private var lastClosedKind: DisplayTestKind?
    @ObservationIgnored private var lastClosedAt: Double = 0
    @ObservationIgnored private var exitWhenClosed = false

    private init() {
        screenObserver = NotificationCenter.default.addObserver(forName: NSApplication.didChangeScreenParametersNotification,
                                                                object: nil, queue: .main) { _ in
            MainActor.assumeIsolated { DisplayTestController.shared.refresh() }
        }
    }

    static func readout(_ h: Headroom) -> String {
        String(format: "current %.2fx, potential %.2fx, reference ", h.current, h.potential)
            + (h.reference > 0 ? String(format: "%.2fx", h.reference) : "none")
    }

    private var now: Double { Date().timeIntervalSince1970 }
    private func nsScreen(_ id: UInt32) -> NSScreen? { NSScreen.screens.first { $0.displayID == id } }

    /// The pane (or another viewer) is visible: read every second while one is.
    func watch(_ viewer: String, _ visible: Bool, defaultScreen: NSScreen? = nil) {
        if visible { viewers.insert(viewer) } else { viewers.remove(viewer) }
        if visible, selectedID == 0 || nsScreen(selectedID) == nil { selectedID = (defaultScreen ?? NSScreen.main)?.displayID ?? 0 }
        refresh()
        updateTimer()
    }

    private func updateTimer() {
        let needed = !viewers.isEmpty || !sessions.isEmpty
        if needed && timer == nil {
            timer = Timer.scheduledTimer(withTimeInterval: 1, repeats: true) { _ in
                MainActor.assumeIsolated { DisplayTestController.shared.refresh() }
            }
        } else if !needed {
            timer?.invalidate(); timer = nil
        }
    }

    func refresh() {
        screens = NSScreen.screens.map { $0.testScreen }
        if nsScreen(selectedID) == nil { selectedID = NSScreen.main?.displayID ?? 0 }
        if sessions[.fullscreen] != nil { renderFullscreen() }
        if sessions[.zone] != nil { renderZone() }
        writeState()
    }

    // MARK: bright zone

    func setZoneMultiple(_ m: ZoneMultiple) {
        zoneMultiple = m
        sessions[.zone]?.options.multiple = m
        refresh()
    }

    func setZone(_ on: Bool) {
        if !on { return close(.zone) }
        guard sessions[.zone] == nil, let screen = nsScreen(selectedID) ?? NSScreen.main else { return }
        var o = DisplayTestOptions()
        o.kind = .zone
        o.multiple = zoneMultiple
        let side = min(screen.frame.width, screen.frame.height) / 4
        let frame = NSRect(x: screen.frame.midX - side / 2, y: screen.frame.midY - side / 2, width: side, height: side)
        let window = TestWindow(frame: frame, level: .floating)
        let view = ZoneView(frame: NSRect(origin: .zero, size: frame.size))
        view.controller = self
        window.contentView = view
        zoneWindow = window; zoneView = view
        open(.zone, o, screen)
        window.makeKeyAndOrderFront(nil)
        zoneVisible = true
    }

    private func renderZone() {
        guard var s = sessions[.zone], let view = zoneView, let window = zoneWindow else { return }
        let screen = window.screen ?? nsScreen(s.screenID) ?? NSScreen.main
        s.screenID = screen?.displayID ?? s.screenID
        let f = DisplayTest.zoneFrame(s.options.multiple, screen?.headroom ?? s.beforeOpen, side: Double(view.bounds.width))
        if f != s.frame { view.render(f, scale: screen?.backingScaleFactor ?? 2) }
        s.frame = f
        sessions[.zone] = s
    }

    // MARK: full-screen patterns

    func openFullscreen(_ options: DisplayTestOptions? = nil) {
        var o = options ?? DisplayTestOptions()
        o.kind = .fullscreen
        if options == nil { o.pattern = pattern } else { pattern = o.pattern }
        if sessions[.fullscreen] != nil { close(.fullscreen, quiet: true) }
        guard let screen = nsScreen(selectedID) ?? NSScreen.main else { return }
        let window = TestWindow(frame: screen.frame, level: .screenSaver)
        let view = PatternView(frame: NSRect(origin: .zero, size: screen.frame.size))
        view.controller = self
        window.contentView = view
        window.setFrame(screen.frame, display: false)
        fullWindow = window; fullView = view
        captionShown = true
        open(.fullscreen, o, screen)
        NSApp.activate()
        window.makeKeyAndOrderFront(nil)
        window.makeFirstResponder(view)
        view.scheduleCursorHide()
        fullscreenVisible = true
    }

    private func renderFullscreen() {
        guard var s = sessions[.fullscreen], let view = fullView, let screen = nsScreen(s.screenID) else { return }
        let h = screen.headroom
        if let window = fullWindow, window.frame != screen.frame { window.setFrame(screen.frame, display: true) }
        let f = DisplayTest.frame(s.options, h, screen.canvas, pointer: view.pointer)
        let o = s.options
        var params = ""
        switch o.pattern {
        case .window: params = " \(DisplayTest.multipleLabel(o.areaPercent).dropLast()) %"
        case .blooming: params = o.starfield ? " starfield" : " " + o.position.rawValue
        case .fullfield: params = " " + o.level.rawValue
        default: break
        }
        let caption = "\(o.pattern.number)/\(DisplayPattern.allCases.count) \(o.pattern.title)\(params)  ·  \(screen.localizedName): "
            + DisplayTestController.readout(h) + ", " + DisplayTest.note(h)
            + "  ·  ←→ 1-6 pattern, ↑↓ area, Space step, S stars, H caption, Esc close"
        view.render(f, caption: caption, captionShown: captionShown, scale: screen.backingScaleFactor)
        s.frame = f
        sessions[.fullscreen] = s
    }

    private func change(_ edit: (inout DisplayTestOptions) -> Void) {
        guard var s = sessions[.fullscreen] else { return }
        edit(&s.options)
        sessions[.fullscreen] = s
        pattern = s.options.pattern
        renderFullscreen()
        writeState()
    }

    func stepPattern(_ by: Int) { change { $0.pattern = $0.pattern.step(by) } }
    func selectPattern(_ p: DisplayPattern) { change { $0.pattern = p } }
    func stepArea(up: Bool) { change { if $0.pattern == .window { $0.areaPercent = DisplayTest.area(after: $0.areaPercent, up: up) } } }
    func toggleStarfield() { change { if $0.pattern == .blooming { $0.starfield.toggle() } } }
    func space() {
        change { o in
            switch o.pattern {
            case .blooming: o.position = o.position.next
            case .fullfield: o.level = o.level.next
            default: break
            }
        }
    }
    func toggleCaption() { captionShown.toggle(); renderFullscreen() }
    func pointerMoved() {
        if let o = sessions[.fullscreen]?.options, o.pattern == .blooming, o.position == .pointer, !o.starfield { renderFullscreen() }
    }

    func closeFullscreen() { close(.fullscreen) }

    // MARK: sessions and the state file

    private func open(_ kind: DisplayTestKind, _ o: DisplayTestOptions, _ screen: NSScreen) {
        sessions[kind] = Session(options: o, screenID: screen.displayID, opened: now, beforeOpen: screen.headroom)
        if keyMonitor == nil {
            keyMonitor = NSEvent.addLocalMonitorForEvents(matching: .keyDown) { event in
                guard event.keyCode == 53 else { return event }
                let handled = MainActor.assumeIsolated { () -> Bool in
                    let c = DisplayTestController.shared
                    if c.sessions[.fullscreen] != nil { c.close(.fullscreen); return true }
                    if c.sessions[.zone] != nil { c.close(.zone); return true }
                    return false
                }
                return handled ? nil : event
            }
        }
        if let seconds = o.seconds {
            closeTimers[kind] = Timer.scheduledTimer(withTimeInterval: seconds, repeats: false) { _ in
                MainActor.assumeIsolated { DisplayTestController.shared.close(kind) }
            }
        }
        updateTimer()
        refresh()
    }

    private func close(_ kind: DisplayTestKind, quiet: Bool = false) {
        closeTimers.removeValue(forKey: kind)?.invalidate()
        guard let s = sessions.removeValue(forKey: kind) else { return }
        switch kind {
        case .fullscreen:
            fullView?.stopCursorTimer()
            NSCursor.setHiddenUntilMouseMoves(false)
            // Headroom stays engaged while the EDR layers exist, even in a window
            // ordered out: drop them and close the window.
            fullView?.content.sublayers = nil
            fullWindow?.close(); fullWindow = nil; fullView = nil
            fullscreenVisible = false
        case .zone:
            zoneView?.layer?.sublayers = nil
            zoneWindow?.close(); zoneWindow = nil; zoneView = nil
            zoneVisible = false
        }
        if sessions.isEmpty, let monitor = keyMonitor { NSEvent.removeMonitor(monitor); keyMonitor = nil }
        updateTimer()
        if quiet { return }
        lastClosed = s; lastClosedKind = kind; lastClosedAt = now
        lastClosed?.peak = max(s.peak, nsScreen(s.screenID)?.headroom.current ?? 0)
        if sessions.isEmpty { write(kind, s, screen: nsScreen(s.screenID)?.testScreen, closed: lastClosedAt, afterClose: nil) }
        else { writeState() }
        afterClose(waited: 0)
    }

    /// macOS keeps the headroom up for about 15 s after the EDR content goes,
    /// then lowers it over about 2 s (measured on an M-series panel): read it
    /// every second until it is back at its level before the test (or 1.0), at
    /// most 30 s, and record that reading and how long it took.
    private func afterClose(waited: Int) {
        guard sessions.isEmpty, let s = lastClosed, let kind = lastClosedKind else { return }
        let screen = nsScreen(s.screenID)
        let h = screen?.headroom
        let settled = h.map { $0.current <= max(1.0, s.beforeOpen.current) + 0.01 } ?? true
        if !settled && waited < 30 {
            Timer.scheduledTimer(withTimeInterval: 1, repeats: false) { _ in
                MainActor.assumeIsolated { DisplayTestController.shared.afterClose(waited: waited + 1) }
            }
            return
        }
        write(kind, s, screen: screen?.testScreen, closed: lastClosedAt, afterClose: h, afterCloseSeconds: waited)
        if exitWhenClosed { NSApp.terminate(nil) }
    }

    private func writeState() {
        let kind: DisplayTestKind? = sessions[.fullscreen] != nil ? .fullscreen : (sessions[.zone] != nil ? .zone : nil)
        guard let kind, let s = sessions[kind] else { return }
        write(kind, s, screen: nsScreen(s.screenID)?.testScreen, closed: nil, afterClose: nil)
    }

    private func write(_ kind: DisplayTestKind, _ s: Session, screen: DisplayTest.Screen?, closed: Double?, afterClose: Headroom?,
                       afterCloseSeconds: Int? = nil) {
        let screen = screen ?? DisplayTest.Screen(name: "gone", id: s.screenID, headroom: s.beforeOpen)
        var s = s
        if closed == nil {
            s.peak = max(s.peak, screen.headroom.current)
            sessions[kind]?.peak = s.peak
        }
        var object = DisplayTest.state(s.options, screen: screen, frame: s.frame, opened: s.opened, updated: now, closed: closed,
                                       beforeOpen: s.beforeOpen, afterClose: afterClose)
        if let afterCloseSeconds { object["after_close_seconds"] = afterCloseSeconds }
        object["peak_current_headroom"] = s.peak
        do {
            let url = DisplayTestController.stateURL
            try FileManager.default.createDirectory(at: url.deletingLastPathComponent(), withIntermediateDirectories: true)
            try JSONSerialization.data(withJSONObject: object, options: [.prettyPrinted, .sortedKeys]).write(to: url, options: .atomic)
            stateError = nil
        } catch {
            stateError = "State file: \(error.localizedDescription)"
        }
    }

    // MARK: launch arguments

    /// `--display-test ...` (DisplayTestOptions.parse): show one test, then quit
    /// when it closes (after --seconds, Esc or a click) and the after-close
    /// reading is written.
    func runFromLaunch(_ o: DisplayTestOptions) {
        let all = NSScreen.screens
        let fallback = all.firstIndex { $0 == NSScreen.main } ?? 0
        guard let i = DisplayTestOptions.resolve(o.display, names: all.map { $0.localizedName }, fallback: fallback) else {
            FileHandle.standardError.write(Data("BigSurf Ace: no display matches \(o.display ?? "-"); screens: \(all.map { $0.localizedName })\n".utf8))
            exit(2)
        }
        exitWhenClosed = true
        selectedID = all[i].displayID
        switch o.kind {
        case .fullscreen: openFullscreen(o)
        case .zone:
            zoneMultiple = o.multiple
            setZone(true)
            if let seconds = o.seconds {
                sessions[.zone]?.options.seconds = seconds
                closeTimers[.zone] = Timer.scheduledTimer(withTimeInterval: seconds, repeats: false) { _ in
                    MainActor.assumeIsolated { DisplayTestController.shared.close(.zone) }
                }
            }
            NSApp.activate()
        }
    }
}

struct DisplayTestSections: View {
    @State private var test = DisplayTestController.shared

    var body: some View {
        Group {
            Section("Displays") {
                Picker("Display", selection: $test.selectedID) {
                    ForEach(test.screens, id: \.id) { Text($0.name).tag($0.id) }
                }
                ForEach(test.screens, id: \.id) { s in
                    VStack(alignment: .leading, spacing: 3) {
                        LabeledContent(s.name, value: DisplayTestController.readout(s.headroom))
                        Text(DisplayTest.note(s.headroom)).font(.caption).foregroundStyle(.secondary)
                    }
                }
            }
            Section("Bright zone") {
                Toggle("Bright zone", isOn: Binding(get: { test.zoneVisible }, set: { test.setZone($0) }))
                Picker("White", selection: Binding(get: { test.zoneMultiple }, set: { test.setZoneMultiple($0) })) {
                    ForEach(ZoneMultiple.allCases, id: \.self) { Text($0.title).tag($0) }
                }
                .pickerStyle(.segmented)
            }
            Section {
                Picker("Pattern", selection: $test.pattern) {
                    ForEach(DisplayPattern.allCases, id: \.self) { Text("\($0.number). \($0.title)").tag($0) }
                }
                LabeledContent("Covers the chosen display") {
                    Button("Full-screen test") { test.openFullscreen() }
                }
            } header: {
                Text("Full-screen test")
            } footer: {
                VStack(alignment: .leading, spacing: 3) {
                    Text("Left and right arrows or 1 to 6 switch patterns, up and down change the window size, Space steps the "
                         + "blooming square or the full-field level, S shows the starfield, H hides the caption, Esc or a click closes.")
                    Text("While a test is up its readings go to " + DisplayTestController.stateURL.path)
                    if let error = test.stateError { Text(error).foregroundStyle(.red) }
                }
                .font(.caption)
            }
        }
        .onAppear { test.watch("pane", true, defaultScreen: NSApp.keyWindow?.screen) }
        .onDisappear { test.watch("pane", false) }
    }
}
