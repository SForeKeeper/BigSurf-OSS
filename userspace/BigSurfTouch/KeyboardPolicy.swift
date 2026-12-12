// SPDX-License-Identifier: BSD-3-Clause
// when the on-screen keyboard (macOS's Accessibility Keyboard) is shown and
// hidden. Pure logic; the agent (main.swift) supplies the readings.
//
// Shown only when no hardware keyboard is attached and a touch put the focus in a
// text field: a focus or caret change on an editable element within tapWindowNs
// of a one-finger tap the touch driver reported (BigSurfTouchAdapter
// TouchLastTapNs). Each tap shows the keyboard at most once, so a keyboard the
// user closed stays closed until the next tap. Hidden when focus leaves editable
// text or a hardware keyboard appears, and only if this policy showed it: a
// keyboard the user opened is the user's.

import CoreGraphics

/// Relative trackpad clicks are not direct touches at the focused panel point.
/// A missing mode retains compatibility with older adapters.
public func directTouchFeaturesEnabled(_ mode: String?) -> Bool { mode != "trackpad" }

/// Hardware keyboards as the agent reads them.
public struct HardwareKeyboards: Equatable {
    /// SurfaceSerialHubDriver `TypeCoverConnected`; nil when the hub or the
    /// property is missing.
    public var typeCover: Bool?
    /// Connected Bluetooth HID devices with a keyboard usage (page 1, usage 6).
    public var bluetooth: Int

    public init(typeCover: Bool?, bluetooth: Int) {
        self.typeCover = typeCover
        self.bluetooth = bluetooth
    }

    public enum State { case attached, none, unknown }
    public var state: State {
        if typeCover == true || bluetooth > 0 { return .attached }
        return typeCover == nil ? .unknown : .none
    }
}

public enum KeyboardAction: Equatable { case show, hide, none }

/// The focused element as the agent reads it through the Accessibility API.
public struct FocusedElement: Equatable {
    public var role: String?
    public var subrole: String?
    public var valueSettable: Bool
    public var enabled: Bool?

    public init(role: String?, subrole: String?, valueSettable: Bool, enabled: Bool?) {
        self.role = role
        self.subrole = subrole
        self.valueSettable = valueSettable
        self.enabled = enabled
    }

    static let textRoles: Set<String> = ["AXTextField", "AXTextArea", "AXComboBox", "AXSearchField"]

    /// Text the user can type into: a text role whose value can be set, not disabled.
    /// Secure fields are AXTextField with subrole AXSecureTextField and count.
    public var editable: Bool {
        guard let role = role, FocusedElement.textRoles.contains(role) else { return false }
        return valueSettable && enabled != false
    }
}

public struct KeyboardPolicy {
    /// A focus change this soon after a touch tap was caused by it.
    public var tapWindowNs: UInt64 = 750_000_000
    public private(set) var shownByUs = false
    private var consumedTapNs: UInt64 = 0

    public init() {}

    /// Focus or caret moved. `lastTapNs` is TouchLastTapNs (0 or nil: no tap yet),
    /// `nowNs` the same clock (CLOCK_UPTIME_RAW), `visible` the keyboard right now.
    public mutating func focusChanged(_ focus: FocusedElement?, lastTapNs: UInt64?, nowNs: UInt64,
                                      hardware: HardwareKeyboards, visible: Bool,
                                      enabled: Bool = true) -> KeyboardAction {
        if shownByUs && !visible { shownByUs = false } // the user closed it
        // Switched off (OnscreenKeyboard false): never show, hide only our own.
        if !enabled { return release(visible) }
        // Unknown counts as attached: with no hub reading the cover may be on.
        if hardware.state != .none { return release(visible) }
        guard let focus = focus, focus.editable else { return release(visible) }
        if visible { return .none }
        guard let tap = lastTapNs, tap != 0, tap > consumedTapNs, nowNs >= tap, nowNs - tap <= tapWindowNs else {
            return .none
        }
        consumedTapNs = tap
        shownByUs = true
        return .show
    }

    /// A Bluetooth keyboard connected or went away.
    public mutating func hardwareChanged(_ hardware: HardwareKeyboards, visible: Bool) -> KeyboardAction {
        if shownByUs && !visible { shownByUs = false }
        return hardware.state == .none ? .none : release(visible)
    }

    /// a keyboard-toggle binding: the user shows or hides the keyboard, so the
    /// result is the user's (a shown keyboard is not hidden by a focus change).
    public mutating func toggled(visible: Bool) -> KeyboardAction {
        shownByUs = false
        return visible ? .hide : .show
    }

    private mutating func release(_ visible: Bool) -> KeyboardAction {
        defer { shownByUs = false }
        return shownByUs && visible ? .hide : .none
    }
}

// MARK: - caret placement and word/range selection handles (T19-T21)
//
// The touch driver already turns a tap into a click at the finger (the control
// places the caret), a double tap into a double click on the first tap's point
// (the control selects the word), press-and-hold into a secondary click (Cocoa
// text selects the word under it and opens the context menu) and a moved finger
// into a drag. What macOS lacks is Windows' touch grippers: after a touch puts a
// caret in editable text, one handle under it; after a touch selects text, one
// handle at each end. Dragging a handle moves the caret or that end of the
// selection (the other end stays put), the dragged handle may cross the other
// one, and lifting keeps the result. As on Windows, read-only text gets no caret
// handle (T19), a selection by mouse, keyboard or the app itself hides the
// handles, and pan or zoom hides them until the gesture ends, when they come back
// at the selection's new position. A second contact while a handle is dragged
// cancels the drag and puts the selection back as it was: a pan or zoom event, or
// the adapter's TouchDragExtraContacts moving (the kernel keeps a one-finger
// pointer drag going and ignores the extra finger, so no gesture event comes).
//
// Pure logic: the agent (main.swift TouchSelectionAgent) feeds pointer presses,
// the Accessibility selection, handle drags and second contacts to
// SelectionController, which runs TouchSelection against a TextRangeSource:
// AXSelectedTextRange/AXBoundsForRange/AXRangeForPosition for AppKit text, or
// MarkerRangeSource over WebKit's text markers (Safari page text, contenteditable).

/// A text range in the element's characters (AXSelectedTextRange).
public struct TextRange: Equatable {
    public var location: Int
    public var length: Int
    public init(_ location: Int, _ length: Int) { self.location = location; self.length = length }
    public var end: Int { location + length }
}

/// BigSurfTouchAdapter's sequence counters (TouchTaps, TouchDrags, TouchHolds,
/// TouchChordTaps, TouchPressTaps), read at every pointer press.
public struct TouchCounters: Equatable {
    public var taps: UInt32, drags: UInt32, holds: UInt32, secondaryTaps: UInt32
    /// TouchDragExtraContacts: fingers that landed during a one-finger pointer drag.
    public var dragExtraContacts: UInt32
    public init(taps: UInt32, drags: UInt32, holds: UInt32, secondaryTaps: UInt32 = 0, dragExtraContacts: UInt32 = 0) {
        self.taps = taps; self.drags = drags; self.holds = holds; self.secondaryTaps = secondaryTaps
        self.dragExtraContacts = dragExtraContacts
    }
}

public enum TouchCause: String { case tap, hold, drag }

/// The touch sequence behind the pointer press just seen: the adapter counter that
/// moved since the previous press. Each touch press moves exactly one (the driver
/// publishes after the batch that clicked); a mouse or trackpad press moves none.
/// nil readings (no adapter) count as not touch.
public func touchCause(previous: TouchCounters?, current: TouchCounters?) -> TouchCause? {
    guard let p = previous, let c = current else { return nil }
    if c.holds != p.holds || c.secondaryTaps != p.secondaryTaps { return .hold }
    if c.drags != p.drags { return .drag }
    if c.taps != p.taps { return .tap }
    return nil
}

public enum SelectionHandle: String { case caret, start, end }

public enum HandleLayout: Equatable {
    case hidden, caret(TextRange), range(TextRange)
    public var name: String {
        switch self { case .hidden: return "hidden"; case .caret: return "caret"; case .range: return "range" }
    }
}

/// Where a handle goes: the insertion point before character `index`, or, with
/// `trailing`, after character index-1 (the end of a selection stays on its line).
public struct HandlePlacement: Equatable {
    public var handle: SelectionHandle
    public var index: Int
    public var trailing: Bool
    public init(_ handle: SelectionHandle, _ index: Int, trailing: Bool) {
        self.handle = handle; self.index = index; self.trailing = trailing
    }
}

/// What the agent does: write `select` as AXSelectedTextRange, then lay the
/// handles out as `layout` (nil: leave them).
public struct SelectionOutput: Equatable {
    public var select: TextRange?
    public var layout: HandleLayout?
    public init(select: TextRange? = nil, layout: HandleLayout? = nil) { self.select = select; self.layout = layout }
}

public struct SelectionCounters: Equatable {
    /// Caret handle shown after a touch (T19).
    public var carets: UInt32 = 0
    /// Range handles shown after a touch tap, double tap or hold (T20 word).
    public var words: UInt32 = 0
    /// Range handles shown after a touch drag selection (T20 range).
    public var ranges: UInt32 = 0
    /// Handle drags started, selection writes made while dragging, drags that ended
    /// with a different selection (T21), drags cancelled by a second contact.
    public var handleDrags: UInt32 = 0, handleMoves: UInt32 = 0, handleCommits: UInt32 = 0, cancels: UInt32 = 0
    /// Of the cancels, those from the adapter's TouchDragExtraContacts.
    public var contactCancels: UInt32 = 0
    /// Handles shown again after the pan or zoom that hid them ended.
    public var reshows: UInt32 = 0
    /// Handles hidden (mouse, keyboard or app selection, pan or zoom, app switch).
    public var hides: UInt32 = 0
    public init() {}
}

public struct TouchSelection {
    /// A selection change this soon after a touch press is lifted came from it.
    public var touchWindowNs: UInt64 = 1_000_000_000
    /// Notifications for this agent's own writes arrive after the lift; changes this
    /// soon after a handle drag ends are taken as those.
    public var ownWriteWindowNs: UInt64 = 300_000_000
    public private(set) var layout: HandleLayout = .hidden
    public private(set) var counters = SelectionCounters()
    public private(set) var dragging: SelectionHandle?
    private var cause: TouchCause?
    private var pressNs: UInt64 = 0
    private var held = false
    private var quietUntilNs: UInt64 = 0
    private var counted: String?      // layout kind already counted for this press
    private var anchor = 0
    private var moving = 0
    private var original = TextRange(0, 0)
    private var current = TextRange(0, 0)
    private var dragExtra: UInt32?          // TouchDragExtraContacts when the handle drag began
    private var reshow: HandleLayout?       // what a pan or zoom hid

    public init() {}

    /// A pan or zoom hid the handles; gestureEnded may show them again.
    public var reshowPending: Bool { reshow != nil }

    /// A pointer press in another app; `cause` from touchCause, nil for a mouse.
    public mutating func pointerDown(_ cause: TouchCause?, nowNs: UInt64) -> SelectionOutput {
        guard dragging == nil else { return SelectionOutput() }
        self.cause = cause; pressNs = nowNs; held = cause != nil; counted = nil; reshow = nil
        return cause == nil ? hide() : SelectionOutput()
    }

    public mutating func pointerUp(nowNs: UInt64) {
        if held { held = false; pressNs = nowNs }
    }

    /// The focused element's selection, read after an Accessibility selection or
    /// focus notification or just after a touch press lifted.
    public mutating func selectionChanged(_ element: FocusedElement?, range: TextRange?, nowNs: UInt64) -> SelectionOutput {
        guard dragging == nil else { return SelectionOutput() } // our own writes
        if let w = reshow, range != Self.range(of: w) { reshow = nil } // something else moved it during the pan
        if let r = range, r == shownRange { return SelectionOutput() } // nothing moved (focus or repeat notification)
        if cause == nil && nowNs < quietUntilNs { return SelectionOutput() }
        guard let cause = cause, held || (nowNs >= pressNs && nowNs - pressNs <= touchWindowNs) else {
            self.cause = nil
            return hide()
        }
        guard let e = element, let r = range, r.location >= 0, r.length >= 0 else { return hide() }
        let want: HandleLayout
        if r.length == 0 {
            guard e.editable else { return hide() } // T19: no caret handle in read-only text
            want = .caret(r)
        } else {
            want = .range(r)
        }
        if counted != want.name {
            counted = want.name
            switch (want, cause) {
            case (.caret, .drag): break // a drag selection starts as a caret
            case (.caret, _): counters.carets += 1
            case (_, .drag): counters.ranges += 1
            default: counters.words += 1
            }
        }
        guard want != layout else { return SelectionOutput() }
        layout = want
        return SelectionOutput(layout: want)
    }

    private var shownRange: TextRange? { Self.range(of: layout) }

    private static func range(of layout: HandleLayout) -> TextRange? {
        switch layout { case .hidden: return nil; case .caret(let r), .range(let r): return r }
    }

    public var placements: [HandlePlacement] {
        switch layout {
        case .hidden: return []
        case .caret(let r): return [HandlePlacement(.caret, r.location, trailing: false)]
        case .range(let r):
            if let h = dragging, h != .caret {
                let other: SelectionHandle = h == .start ? .end : .start
                return [HandlePlacement(other, anchor, trailing: anchor > moving),
                        HandlePlacement(h, moving, trailing: moving > anchor)]
            }
            return [HandlePlacement(.start, r.location, trailing: false), HandlePlacement(.end, r.end, trailing: true)]
        }
    }

    /// A finger landed on a handle; `extraContacts` is the adapter's
    /// TouchDragExtraContacts read at that press (nil: no adapter).
    public mutating func handleDown(_ handle: SelectionHandle, extraContacts: UInt32? = nil) -> SelectionOutput {
        guard dragging == nil else { return SelectionOutput() }
        switch (layout, handle) {
        case (.caret(let r), .caret): original = r; anchor = r.location; moving = r.location
        case (.range(let r), .start): original = r; anchor = r.end; moving = r.location
        case (.range(let r), .end): original = r; anchor = r.location; moving = r.end
        default: return SelectionOutput()
        }
        current = original; dragging = handle; cause = nil; dragExtra = extraContacts
        counters.handleDrags += 1
        return SelectionOutput()
    }

    /// The dragged handle is over character index `index` (AXRangeForPosition;
    /// nil when the point is outside the text).
    public mutating func handleMoved(to index: Int?) -> SelectionOutput {
        guard let h = dragging, let i = index, i >= 0 else { return SelectionOutput() }
        let r: TextRange
        if h == .caret { r = TextRange(i, 0) }
        else if i == anchor { return SelectionOutput() } // a range keeps at least one character, as Windows' grippers do
        else { r = TextRange(min(i, anchor), abs(i - anchor)) }
        moving = i
        guard r != current else { return SelectionOutput() }
        current = r; counters.handleMoves += 1
        layout = h == .caret ? .caret(r) : .range(r)
        return SelectionOutput(select: r, layout: layout)
    }

    public mutating func handleUp(nowNs: UInt64) -> SelectionOutput {
        guard dragging != nil else { return SelectionOutput() }
        dragging = nil; quietUntilNs = nowNs + ownWriteWindowNs
        if current != original { counters.handleCommits += 1 }
        return SelectionOutput(layout: layout)
    }

    /// A second contact (pan, zoom or any trackpad-bridge gesture). During a handle
    /// drag it cancels the drag and restores the selection; otherwise it hides the
    /// handles, which no longer sit on the moved text, until gestureEnded.
    public mutating func secondContact() -> SelectionOutput {
        cause = nil
        guard dragging != nil else {
            if layout != .hidden { reshow = layout }
            return hide()
        }
        dragging = nil; reshow = nil; counters.cancels += 1
        let restore = current != original ? original : nil
        var out = hide()
        out.select = restore
        return out
    }

    /// Adapter counters read while a handle is dragged: a finger that landed since
    /// the drag began (TouchDragExtraContacts moved) is a second contact.
    public mutating func touchCountersRead(_ c: TouchCounters?) -> SelectionOutput {
        guard dragging != nil, let base = dragExtra, let n = c?.dragExtraContacts, n != base else { return SelectionOutput() }
        counters.contactCancels += 1
        return secondContact()
    }

    /// The pan or zoom that hid the handles ended (no gesture event for a while);
    /// `range` is the focused element's selection read now. The handles come back,
    /// laid out again at the text's new position, when the selection is the one
    /// they showed (as Windows' grippers do after a manipulation).
    public mutating func gestureEnded(_ element: FocusedElement?, range: TextRange?) -> SelectionOutput {
        guard let was = reshow, dragging == nil, layout == .hidden else { return SelectionOutput() }
        reshow = nil
        guard element != nil, let r = range, r == Self.range(of: was) else { return SelectionOutput() }
        layout = was; counters.reshows += 1
        return SelectionOutput(layout: was)
    }

    /// The frontmost app changed; a touch press that is still pending stays valid
    /// (a tap may activate the app it lands in).
    public mutating func appChanged() -> SelectionOutput {
        dragging = nil; reshow = nil
        return hide()
    }

    private mutating func hide() -> SelectionOutput {
        guard layout != .hidden else { return SelectionOutput() }
        layout = .hidden; counters.hides += 1
        return SelectionOutput(layout: .hidden)
    }
}

// MARK: - Range sources and the controller the agent drives

/// The focused element's text as character indices, whatever the app exposes.
/// Rects and points are Accessibility coordinates (origin at the primary
/// screen's top left).
public protocol TextRangeSource: AnyObject {
    /// "range" (AXSelectedTextRange) or "marker" (WebKit text markers): the readout.
    var kind: String { get }
    var element: FocusedElement { get }
    func selectedRange() -> TextRange?
    func select(_ range: TextRange) -> Bool
    /// Bounds of the characters in `range` (one character, or an empty range at a caret).
    func characterBounds(_ range: TextRange) -> CGRect?
    /// Number of characters, when the source knows it.
    var characterCount: Int? { get }
    /// The insertion point nearest `point` (nil: outside the text).
    func insertionIndex(at point: CGPoint) -> Int?
}

extension TextRangeSource {
    /// Zero-width line rect of the insertion point HandlePlacement names: the leading
    /// edge of the character at index, or with `trailing` the trailing edge of the
    /// one before it (the end of a selection stays on its line).
    public func insertionRect(_ p: HandlePlacement) -> CGRect? {
        if !p.trailing, p.index < (characterCount ?? Int.max), let r = characterBounds(TextRange(p.index, 1)) {
            return CGRect(x: r.minX, y: r.minY, width: 0, height: r.height)
        }
        if p.index > 0, let r = characterBounds(TextRange(p.index - 1, 1)) {
            return CGRect(x: r.maxX, y: r.minY, width: 0, height: r.height)
        }
        if let r = characterBounds(TextRange(p.index, 0)) { return CGRect(x: r.minX, y: r.minY, width: 0, height: r.height) }
        return nil
    }
}

/// AXRangeForPosition names the character under a point; the insertion point is
/// after it when the point is past the character's middle on its line.
public func nearestInsertion(character: Int, point: CGPoint, bounds: CGRect?) -> Int {
    if let b = bounds, point.x > b.midX, point.y >= b.minY, point.y <= b.maxY { return character + 1 }
    return character
}

/// WebKit's text markers (AXSelectedTextMarkerRange, AXTextMarkerForPosition,
/// AXBoundsForTextMarkerRange, AXIndexForTextMarker, AXTextMarkerForIndex).
public protocol TextMarkerSpace {
    associatedtype Marker
    var element: FocusedElement { get }
    func selectedMarkers() -> (start: Marker, end: Marker)?
    func setSelectedMarkers(_ start: Marker, _ end: Marker) -> Bool
    /// Character offset of a marker (WebKit: from the start of the document, the
    /// same for every element, as AXTextMarkerForIndex takes it).
    func index(of marker: Marker) -> Int?
    func marker(forIndex index: Int) -> Marker?
    /// The caret position nearest a point.
    func marker(at point: CGPoint) -> Marker?
    func bounds(_ start: Marker, _ end: Marker) -> CGRect?
}

/// Text markers seen as character indices, so TouchSelection runs unchanged.
public final class MarkerRangeSource<Space: TextMarkerSpace>: TextRangeSource {
    public let space: Space
    public init(_ space: Space) { self.space = space }
    public var kind: String { "marker" }
    public var element: FocusedElement { space.element }
    public var characterCount: Int? { nil }
    public func selectedRange() -> TextRange? {
        guard let (a, b) = space.selectedMarkers(), let i = space.index(of: a), let j = space.index(of: b),
              i >= 0, j >= 0 else { return nil }
        return TextRange(min(i, j), abs(j - i))
    }
    public func select(_ range: TextRange) -> Bool {
        guard let a = space.marker(forIndex: range.location), let b = space.marker(forIndex: range.end) else { return false }
        return space.setSelectedMarkers(a, b)
    }
    public func characterBounds(_ range: TextRange) -> CGRect? {
        guard range.location >= 0, let a = space.marker(forIndex: range.location),
              let b = space.marker(forIndex: range.end), let r = space.bounds(a, b), r.height > 0 else { return nil }
        // Past the end WebKit gives no marker or the last position: a range that
        // should hold a character but comes back empty is outside the text.
        if range.length > 0, r.width <= 0 { return nil }
        return r
    }
    public func insertionIndex(at point: CGPoint) -> Int? {
        guard let m = space.marker(at: point), let i = space.index(of: m), i >= 0 else { return nil }
        return i // a marker is already an insertion point
    }
}

/// A handle to draw: the zero-width text line (AX coordinates) it hangs under.
public struct HandleFrame: Equatable {
    public var handle: SelectionHandle
    public var line: CGRect
    public init(_ handle: SelectionHandle, _ line: CGRect) { self.handle = handle; self.line = line }
}

/// What TouchSelectionAgent does with each input, minus AppKit: the agent reads
/// the adapter and the focused element's TextRangeSource, calls these, and draws
/// `frames` when `redraw` is called.
public final class SelectionController {
    public private(set) var policy = TouchSelection()
    public private(set) var source: TextRangeSource?
    public private(set) var adapter: TouchCounters?
    public private(set) var frames: [HandleFrame] = []
    public private(set) var touchPresses = 0, mousePresses = 0, writes = 0, axFailures = 0
    public private(set) var lastRange = TextRange(-1, 0)
    private var lastPressTouch = false
    private var textPoint: [SelectionHandle: CGPoint] = [:] // the text line point each handle stands for
    private var grabOffset = CGPoint.zero
    /// The handles' layout changed: draw `frames`.
    public var redraw: () -> Void = {}
    /// Something the readout shows changed.
    public var changed: () -> Void = {}
    /// Whether a line rect is on a screen (an off-screen handle is not drawn).
    public var visible: (CGRect) -> Bool = { _ in true }

    public init(adapter: TouchCounters?) { self.adapter = adapter }

    /// A pointer press in another app, with the adapter counters read at it.
    public func pressed(_ current: TouchCounters?, nowNs: UInt64) {
        let cause = touchCause(previous: adapter, current: current)
        adapter = current; lastPressTouch = cause != nil
        if lastPressTouch { touchPresses += 1 } else { mousePresses += 1 }
        apply(policy.pointerDown(cause, nowNs: nowNs))
        changed()
    }

    /// The press lifted; true when the agent should read the selection once
    /// shortly after (a tap where the caret already was posts no notification).
    public func released(nowNs: UInt64) -> Bool {
        policy.pointerUp(nowNs: nowNs)
        return lastPressTouch
    }

    /// The focused element's text after an Accessibility notification or that read.
    public func selectionRead(_ source: TextRangeSource?, nowNs: UInt64) {
        let range = source?.selectedRange()
        if policy.dragging == nil {
            self.source = source
            if let r = range { lastRange = r }
        }
        apply(policy.selectionChanged(source?.element, range: range, nowNs: nowNs))
    }

    /// A finger landed on a handle at `finger`; `counters` read at that press.
    public func handleDown(_ handle: SelectionHandle, finger: CGPoint, counters: TouchCounters?) {
        adapter = counters // this press went to the handle panel, not to the global monitor
        guard let anchor = textPoint[handle] else { return }
        grabOffset = CGPoint(x: anchor.x - finger.x, y: anchor.y - finger.y)
        apply(policy.handleDown(handle, extraContacts: counters?.dragExtraContacts))
        changed()
    }

    public func handleDragged(finger: CGPoint) {
        guard policy.dragging != nil, let s = source else { return }
        apply(policy.handleMoved(to: s.insertionIndex(at: CGPoint(x: finger.x + grabOffset.x, y: finger.y + grabOffset.y))))
    }

    public func handleUp(nowNs: UInt64) { apply(policy.handleUp(nowNs: nowNs)) }

    /// While true the agent reads the adapter counters and calls adapterRead.
    public var pollsAdapter: Bool { policy.dragging != nil }

    public func adapterRead(_ counters: TouchCounters?) {
        if let c = counters, policy.dragging != nil { adapter = c }
        apply(policy.touchCountersRead(counters))
    }

    /// A scroll, magnify, rotate or swipe event.
    public func gesture() { apply(policy.secondContact()) }

    /// No gesture event for a while; `source` is the focused element's text now.
    public func gestureEnded(_ source: TextRangeSource?) {
        guard policy.reshowPending, policy.dragging == nil else { return }
        let range = source?.selectedRange()
        if let s = source, range != nil { self.source = s }
        apply(policy.gestureEnded(source?.element, range: range))
    }

    public func appChanged() { apply(policy.appChanged()) }

    private func apply(_ out: SelectionOutput) {
        if let r = out.select {
            if let s = source, s.select(r) { writes += 1; lastRange = r } else { axFailures += 1 }
        }
        if out.layout != nil { layout() }
        if out != SelectionOutput() { changed() }
    }

    /// Lay the handles out at the text's current position.
    public func layout() {
        var placed: [HandleFrame] = []
        if let s = source {
            for p in policy.placements {
                guard let line = s.insertionRect(p) else { axFailures += 1; continue }
                guard visible(line) else { continue }
                textPoint[p.handle] = CGPoint(x: line.minX, y: line.midY)
                placed.append(HandleFrame(p.handle, line))
            }
        }
        frames = placed
        redraw()
    }
}
