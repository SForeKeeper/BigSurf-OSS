// SPDX-License-Identifier: BSD-3-Clause
// KeyboardPolicy: show only for a touch-caused focus in editable text with no
// hardware keyboard; hide only what it showed; a closed keyboard stays closed
// until the next tap.

import CoreGraphics
import Darwin

let ms: UInt64 = 1_000_000
let field = FocusedElement(role: "AXTextField", subrole: nil, valueSettable: true, enabled: true)
let password = FocusedElement(role: "AXTextField", subrole: "AXSecureTextField", valueSettable: true, enabled: nil)
let label = FocusedElement(role: "AXStaticText", subrole: nil, valueSettable: false, enabled: true)
let readOnly = FocusedElement(role: "AXTextArea", subrole: nil, valueSettable: false, enabled: true)
let disabled = FocusedElement(role: "AXTextField", subrole: nil, valueSettable: true, enabled: false)
let tablet = HardwareKeyboards(typeCover: false, bluetooth: 0)
let cover = HardwareKeyboards(typeCover: true, bluetooth: 0)
let bluetooth = HardwareKeyboards(typeCover: false, bluetooth: 1)
let noHub = HardwareKeyboards(typeCover: nil, bluetooth: 0)

var checks = 0
func expect(_ ok: Bool, _ what: String, line: Int = #line) {
    checks += 1
    if !ok { print("FAIL line \(line): \(what)"); exit(1) }
}

@main struct KeyboardPolicyTests {
    static func main() {
        expect(!directTouchFeaturesEnabled("trackpad"), "relative clicks never activate direct-touch keyboard or selection handles")
        for mode: String? in [nil, "direct-pointer+trackpad-gestures", "direct-pointer", "off"] {
            expect(directTouchFeaturesEnabled(mode), "other modes and older adapters keep their existing agent policy")
        }
        editableClassification()
        touchTapInTextFieldShows()
        noHardwareKeyboardOnly()
        focusWithoutRecentTapDoesNotShow()
        closedKeyboardStaysClosedUntilNextTap()
        hidesOnlyWhatItShowed()
        hardwareArrivalHides()
        switchedOff()
        bindingToggle()
        touchCauseFromCounters()
        tapPlacesCaretHandle()
        doubleTapAndHoldSelectWord()
        dragSelectionShowsRangeHandles()
        dragHandleExtendsRange()
        caretHandleMovesCaret()
        secondContactCancelsDrag()
        mouseKeyboardAndAppHide()
        extraContactCancelsHandleDrag()
        panEndReshowsHandles()
        controllerReshowsAtScrolledPosition()
        markerSourceInPageText()
        markerSourceInContentEditable()
        print("PASS keyboard policy: \(checks) checks")
    }

    static func editableClassification() {
        expect(field.editable && password.editable, "text and secure fields are editable")
        expect(!label.editable && !readOnly.editable && !disabled.editable, "static, read-only and disabled text are not")
        expect(FocusedElement(role: "AXComboBox", subrole: nil, valueSettable: true, enabled: nil).editable, "combo box")
        expect(!FocusedElement(role: nil, subrole: nil, valueSettable: true, enabled: nil).editable, "no role")
    }

    static func touchTapInTextFieldShows() {
        var p = KeyboardPolicy()
        expect(p.focusChanged(field, lastTapNs: 1000 * ms, nowNs: 1040 * ms, hardware: tablet, visible: false) == .show, "show")
        expect(p.shownByUs, "owned")
        // The caret notification that follows the same tap does nothing more.
        expect(p.focusChanged(field, lastTapNs: 1000 * ms, nowNs: 1060 * ms, hardware: tablet, visible: true) == .none, "once")
        // Tapping another field while it is up keeps it.
        expect(p.focusChanged(password, lastTapNs: 2000 * ms, nowNs: 2030 * ms, hardware: tablet, visible: true) == .none, "keep")
    }

    static func noHardwareKeyboardOnly() {
        for hw in [cover, bluetooth, noHub, HardwareKeyboards(typeCover: nil, bluetooth: 2)] {
            var p = KeyboardPolicy()
            expect(p.focusChanged(field, lastTapNs: 1000 * ms, nowNs: 1040 * ms, hardware: hw, visible: false) == .none,
                   "hardware \(hw) suppresses")
        }
        expect(HardwareKeyboards(typeCover: false, bluetooth: 0).state == .none, "tablet posture")
        expect(noHub.state == .unknown, "no hub reading")
    }

    static func focusWithoutRecentTapDoesNotShow() {
        var p = KeyboardPolicy()
        // Focus moved by a key, a click from the cover's touchpad or the app: no tap.
        expect(p.focusChanged(field, lastTapNs: nil, nowNs: 5000 * ms, hardware: tablet, visible: false) == .none, "no tap")
        expect(p.focusChanged(field, lastTapNs: 0, nowNs: 5000 * ms, hardware: tablet, visible: false) == .none, "zero")
        expect(p.focusChanged(field, lastTapNs: 1000 * ms, nowNs: 1000 * ms + p.tapWindowNs + 1, hardware: tablet,
                              visible: false) == .none, "stale tap")
        // A tap later than now (clock skew between readings) is ignored.
        expect(p.focusChanged(field, lastTapNs: 6000 * ms, nowNs: 5000 * ms, hardware: tablet, visible: false) == .none, "future")
        // A tap on a non-editable element.
        expect(p.focusChanged(label, lastTapNs: 7000 * ms, nowNs: 7010 * ms, hardware: tablet, visible: false) == .none, "label")
    }

    static func closedKeyboardStaysClosedUntilNextTap() {
        var p = KeyboardPolicy()
        _ = p.focusChanged(field, lastTapNs: 1000 * ms, nowNs: 1040 * ms, hardware: tablet, visible: false)
        // The user closed it; a caret change from the same tap does not reopen it.
        expect(p.focusChanged(field, lastTapNs: 1000 * ms, nowNs: 1300 * ms, hardware: tablet, visible: false) == .none, "closed")
        expect(!p.shownByUs, "user owns it now")
        // A new tap on the field does.
        expect(p.focusChanged(field, lastTapNs: 3000 * ms, nowNs: 3020 * ms, hardware: tablet, visible: false) == .show, "next tap")
    }

    /// the keyboard-toggle binding: it hides a keyboard the policy showed, and a
    /// keyboard it shows is the user's, so leaving the text field does not hide it.
    static func bindingToggle() {
        var p = KeyboardPolicy()
        expect(p.focusChanged(field, lastTapNs: 1000 * ms, nowNs: 1040 * ms, hardware: tablet, visible: false) == .show, "policy shows")
        expect(p.toggled(visible: true) == .hide && !p.shownByUs, "toggle hides it")
        expect(p.focusChanged(label, lastTapNs: 1000 * ms, nowNs: 1500 * ms, hardware: tablet, visible: false) == .none, "nothing more to hide")
        expect(p.toggled(visible: false) == .show && !p.shownByUs, "toggle shows it")
        expect(p.focusChanged(label, lastTapNs: 1000 * ms, nowNs: 2000 * ms, hardware: tablet, visible: true) == .none, "the user's keyboard stays")
        expect(p.hardwareChanged(cover, visible: true) == .none, "a cover does not hide the user's keyboard")
        // The tap that showed it stays consumed: a later focus change in a field shows nothing new.
        expect(p.focusChanged(field, lastTapNs: 1000 * ms, nowNs: 2100 * ms, hardware: tablet, visible: false) == .none, "tap consumed")
    }

    static func hidesOnlyWhatItShowed() {
        var p = KeyboardPolicy()
        _ = p.focusChanged(field, lastTapNs: 1000 * ms, nowNs: 1040 * ms, hardware: tablet, visible: false)
        expect(p.focusChanged(label, lastTapNs: 2000 * ms, nowNs: 2040 * ms, hardware: tablet, visible: true) == .hide, "leave text")
        expect(p.focusChanged(nil, lastTapNs: 2000 * ms, nowNs: 2100 * ms, hardware: tablet, visible: false) == .none, "gone")
        // A keyboard the user opened is left alone.
        var q = KeyboardPolicy()
        expect(q.focusChanged(label, lastTapNs: 2000 * ms, nowNs: 2040 * ms, hardware: tablet, visible: true) == .none, "user's")
        // Closed by the user, then reopened by the user: not ours to hide.
        var r = KeyboardPolicy()
        _ = r.focusChanged(field, lastTapNs: 1000 * ms, nowNs: 1040 * ms, hardware: tablet, visible: false)
        _ = r.focusChanged(field, lastTapNs: 1000 * ms, nowNs: 1500 * ms, hardware: tablet, visible: false)
        expect(r.focusChanged(label, lastTapNs: 1000 * ms, nowNs: 4000 * ms, hardware: tablet, visible: true) == .none, "reopened")
    }

    static func hardwareArrivalHides() {
        var p = KeyboardPolicy()
        _ = p.focusChanged(field, lastTapNs: 1000 * ms, nowNs: 1040 * ms, hardware: tablet, visible: false)
        expect(p.hardwareChanged(tablet, visible: true) == .none, "nothing changed")
        expect(p.hardwareChanged(bluetooth, visible: true) == .hide, "bluetooth keyboard connected")
        expect(p.hardwareChanged(tablet, visible: false) == .none, "disconnected again")
        // Cover attached: noticed at the next focus or caret change.
        var q = KeyboardPolicy()
        _ = q.focusChanged(field, lastTapNs: 1000 * ms, nowNs: 1040 * ms, hardware: tablet, visible: false)
        expect(q.focusChanged(field, lastTapNs: 1000 * ms, nowNs: 1500 * ms, hardware: cover, visible: true) == .hide, "cover")
    }

    static func switchedOff() {
        var p = KeyboardPolicy()
        expect(p.focusChanged(field, lastTapNs: 1000 * ms, nowNs: 1040 * ms, hardware: tablet, visible: false, enabled: false) == .none, "off: no show")
        // The suppressed tap is not consumed: switching on shows for the same tap.
        expect(p.focusChanged(field, lastTapNs: 1000 * ms, nowNs: 1100 * ms, hardware: tablet, visible: false, enabled: true) == .show, "on again")
        expect(p.focusChanged(field, lastTapNs: 1000 * ms, nowNs: 1200 * ms, hardware: tablet, visible: true, enabled: false) == .hide, "off hides our keyboard")
        expect(!p.shownByUs, "ownership released")
        var q = KeyboardPolicy()
        expect(q.focusChanged(field, lastTapNs: 1 * ms, nowNs: 2 * ms, hardware: tablet, visible: true, enabled: false) == .none, "off leaves the user's keyboard")
        expect(q.focusChanged(field, lastTapNs: 1000 * ms, nowNs: 1040 * ms, hardware: tablet, visible: false) == .show, "default enabled shows")
    }

    // selection handles (T19-T21).
    static func touchCauseFromCounters() {
        let c0 = TouchCounters(taps: 5, drags: 2, holds: 1)
        expect(touchCause(previous: c0, current: c0) == nil, "mouse press moves no counter")
        expect(touchCause(previous: c0, current: TouchCounters(taps: 6, drags: 2, holds: 1)) == .tap, "tap")
        expect(touchCause(previous: c0, current: TouchCounters(taps: 5, drags: 3, holds: 1)) == .drag, "drag")
        expect(touchCause(previous: c0, current: TouchCounters(taps: 5, drags: 2, holds: 2)) == .hold, "hold")
        expect(touchCause(previous: c0, current: TouchCounters(taps: 5, drags: 2, holds: 1, secondaryTaps: 1)) == .hold,
               "two-finger or press tap is a touch secondary click")
        expect(touchCause(previous: nil, current: c0) == nil && touchCause(previous: c0, current: nil) == nil, "no adapter")
    }

    static func tapPlacesCaretHandle() {
        var s = TouchSelection()
        expect(s.pointerDown(.tap, nowNs: 100 * ms) == SelectionOutput(), "press alone does nothing")
        s.pointerUp(nowNs: 110 * ms)
        expect(s.selectionChanged(field, range: TextRange(4, 0), nowNs: 150 * ms) == SelectionOutput(layout: .caret(TextRange(4, 0))),
               "tap in editable text: caret handle")
        expect(s.placements == [HandlePlacement(.caret, 4, trailing: false)], "caret handle at the insertion point")
        expect(s.selectionChanged(field, range: TextRange(4, 0), nowNs: 180 * ms) == SelectionOutput(), "repeat read changes nothing")
        expect(s.counters.carets == 1, "one caret per tap")
        // T19: read-only text gets no caret handle.
        var r = TouchSelection()
        _ = r.pointerDown(.tap, nowNs: 100 * ms); r.pointerUp(nowNs: 110 * ms)
        expect(r.selectionChanged(readOnly, range: TextRange(2, 0), nowNs: 150 * ms) == SelectionOutput(), "read-only: nothing")
        expect(r.layout == .hidden && r.counters.carets == 0, "no caret in read-only text")
        expect(r.selectionChanged(label, range: nil, nowNs: 150 * ms) == SelectionOutput(), "no selection attribute")
    }

    static func doubleTapAndHoldSelectWord() {
        var s = TouchSelection()
        _ = s.pointerDown(.tap, nowNs: 100 * ms); s.pointerUp(nowNs: 110 * ms)
        _ = s.selectionChanged(field, range: TextRange(7, 0), nowNs: 120 * ms)
        // The second tap of a double tap: the control selects the word.
        _ = s.pointerDown(.tap, nowNs: 300 * ms); s.pointerUp(nowNs: 310 * ms)
        expect(s.selectionChanged(field, range: TextRange(4, 5), nowNs: 320 * ms) == SelectionOutput(layout: .range(TextRange(4, 5))),
               "double tap: range handles")
        expect(s.placements == [HandlePlacement(.start, 4, trailing: false), HandlePlacement(.end, 9, trailing: true)],
               "handles at both ends, the end one after the last character")
        expect(s.counters.carets == 1 && s.counters.words == 1, "caret then word")
        // Press-and-hold: Cocoa selects the word under the secondary click; read-only text too.
        var h = TouchSelection()
        _ = h.pointerDown(.hold, nowNs: 1000 * ms)
        expect(h.selectionChanged(readOnly, range: TextRange(0, 3), nowNs: 1010 * ms) == SelectionOutput(layout: .range(TextRange(0, 3))),
               "hold selects a word in read-only text")
        expect(h.counters.words == 1, "hold counts as word")
    }

    static func dragSelectionShowsRangeHandles() {
        var s = TouchSelection()
        _ = s.pointerDown(.drag, nowNs: 100 * ms)
        expect(s.selectionChanged(field, range: TextRange(2, 0), nowNs: 120 * ms) == SelectionOutput(layout: .caret(TextRange(2, 0))),
               "drag starts at a caret")
        // Still held after the touch window: changes keep coming from the drag.
        _ = s.selectionChanged(field, range: TextRange(2, 6), nowNs: 2500 * ms)
        expect(s.layout == .range(TextRange(2, 6)), "held drag keeps updating")
        s.pointerUp(nowNs: 2600 * ms)
        expect(s.counters.ranges == 1 && s.counters.carets == 0 && s.counters.words == 0, "one range, the caret start not counted")
        // Typing later: not from touch, handles go.
        expect(s.selectionChanged(field, range: TextRange(3, 0), nowNs: 5000 * ms) == SelectionOutput(layout: .hidden), "typing hides")
        expect(s.counters.hides == 1, "hide counted")
    }

    static func shownRange(_ r: TextRange) -> TouchSelection {
        var s = TouchSelection()
        _ = s.pointerDown(.tap, nowNs: 100 * ms); s.pointerUp(nowNs: 110 * ms)
        _ = s.selectionChanged(field, range: r, nowNs: 120 * ms)
        return s
    }

    static func dragHandleExtendsRange() {
        var s = shownRange(TextRange(10, 5))
        expect(s.handleDown(.caret) == SelectionOutput() && s.dragging == nil, "no caret handle on a range")
        _ = s.handleDown(.end)
        expect(s.dragging == .end && s.counters.handleDrags == 1, "end handle grabbed")
        expect(s.handleMoved(to: 20) == SelectionOutput(select: TextRange(10, 10), layout: .range(TextRange(10, 10))), "end extends")
        expect(s.selectionChanged(field, range: TextRange(10, 10), nowNs: 200 * ms) == SelectionOutput(), "own write ignored")
        expect(s.handleMoved(to: 20) == SelectionOutput(), "same index: no write")
        expect(s.handleMoved(to: nil) == SelectionOutput(), "outside the text: no write")
        expect(s.handleMoved(to: 10) == SelectionOutput(), "a range keeps one character")
        // Crossing the start handle: the selection flips, the start stays put.
        expect(s.handleMoved(to: 4) == SelectionOutput(select: TextRange(4, 6), layout: .range(TextRange(4, 6))), "crossed")
        expect(s.placements == [HandlePlacement(.start, 10, trailing: true), HandlePlacement(.end, 4, trailing: false)],
               "dragged handle follows the moving end")
        expect(s.handleUp(nowNs: 400 * ms) == SelectionOutput(layout: .range(TextRange(4, 6))), "lift keeps it")
        expect(s.placements == [HandlePlacement(.start, 4, trailing: false), HandlePlacement(.end, 10, trailing: true)],
               "handles renamed by position after lift")
        expect(s.counters.handleMoves == 2 && s.counters.handleCommits == 1, "two writes, one commit")
        // Late notifications of the drag's own writes do not hide; a later keyboard change does.
        expect(s.selectionChanged(field, range: TextRange(10, 10), nowNs: 450 * ms) == SelectionOutput(), "late own write")
        expect(s.selectionChanged(field, range: TextRange(4, 6), nowNs: 2000 * ms) == SelectionOutput(), "same range: no change")
        _ = s.handleDown(.start)
        expect(s.handleMoved(to: 2) == SelectionOutput(select: TextRange(2, 8), layout: .range(TextRange(2, 8))), "start extends")
        _ = s.handleUp(nowNs: 400 * ms)
        expect(s.counters.handleCommits == 2, "second commit")
        var t = shownRange(TextRange(10, 5))
        _ = t.handleDown(.start); _ = t.handleUp(nowNs: 400 * ms)
        expect(t.counters.handleCommits == 0, "a drag without a change is no commit")
    }

    static func caretHandleMovesCaret() {
        var s = TouchSelection()
        _ = s.pointerDown(.tap, nowNs: 100 * ms); s.pointerUp(nowNs: 110 * ms)
        _ = s.selectionChanged(field, range: TextRange(4, 0), nowNs: 150 * ms)
        expect(s.handleDown(.start) == SelectionOutput() && s.dragging == nil, "no range handle on a caret")
        _ = s.handleDown(.caret)
        expect(s.handleMoved(to: 9) == SelectionOutput(select: TextRange(9, 0), layout: .caret(TextRange(9, 0))), "caret moves")
        expect(s.placements == [HandlePlacement(.caret, 9, trailing: false)], "caret handle follows")
        _ = s.handleUp(nowNs: 400 * ms)
        expect(s.layout == .caret(TextRange(9, 0)) && s.counters.handleCommits == 1, "caret kept")
        expect(s.selectionChanged(field, range: TextRange(10, 0), nowNs: 900 * ms) == SelectionOutput(layout: .hidden),
               "typing after the quiet window hides")
    }

    static func secondContactCancelsDrag() {
        var s = shownRange(TextRange(10, 5))
        _ = s.handleDown(.end); _ = s.handleMoved(to: 30)
        expect(s.secondContact() == SelectionOutput(select: TextRange(10, 5), layout: .hidden), "restore and hide")
        expect(s.dragging == nil && s.counters.cancels == 1, "cancel counted")
        expect(s.handleMoved(to: 40) == SelectionOutput() && s.handleUp(nowNs: 400 * ms) == SelectionOutput(), "later drag events ignored")
        var u = shownRange(TextRange(10, 5))
        _ = u.handleDown(.end)
        expect(u.secondContact() == SelectionOutput(layout: .hidden), "nothing moved: nothing restored")
        // Pan or zoom with handles shown and no drag: hide only.
        var p = shownRange(TextRange(1, 2))
        expect(p.secondContact() == SelectionOutput(layout: .hidden) && p.counters.cancels == 0, "pan hides")
        expect(p.selectionChanged(field, range: TextRange(1, 2), nowNs: 130 * ms) == SelectionOutput(), "the pan's touch shows nothing")
    }

    static func mouseKeyboardAndAppHide() {
        var s = shownRange(TextRange(1, 2))
        expect(s.pointerDown(nil, nowNs: 500 * ms) == SelectionOutput(layout: .hidden), "mouse press hides")
        expect(s.selectionChanged(field, range: TextRange(1, 0), nowNs: 520 * ms) == SelectionOutput(), "mouse caret: no handle")
        var a = shownRange(TextRange(1, 2))
        _ = a.pointerDown(.tap, nowNs: 600 * ms)
        expect(a.appChanged() == SelectionOutput(layout: .hidden), "app switch hides")
        a.pointerUp(nowNs: 610 * ms)
        expect(a.selectionChanged(field, range: TextRange(0, 0), nowNs: 650 * ms) == SelectionOutput(layout: .caret(TextRange(0, 0))),
               "a tap that activated the app still places its handle")
        var late = TouchSelection()
        _ = late.pointerDown(.tap, nowNs: 100 * ms); late.pointerUp(nowNs: 110 * ms)
        expect(late.selectionChanged(field, range: TextRange(3, 0), nowNs: 1200 * ms) == SelectionOutput(), "after the window: not touch")
    }

    // gap 1: the kernel keeps a one-finger drag going when another finger
    // lands; the adapter's TouchDragExtraContacts is the only sign of it.
    static func extraContactCancelsHandleDrag() {
        var s = shownRange(TextRange(10, 5))
        _ = s.handleDown(.end, extraContacts: 3); _ = s.handleMoved(to: 30)
        expect(s.touchCountersRead(TouchCounters(taps: 1, drags: 2, holds: 0, dragExtraContacts: 3)) == SelectionOutput(),
               "counter unchanged: drag goes on")
        expect(s.touchCountersRead(nil) == SelectionOutput(), "no adapter reading: drag goes on")
        expect(s.touchCountersRead(TouchCounters(taps: 1, drags: 2, holds: 0, dragExtraContacts: 4)) ==
               SelectionOutput(select: TextRange(10, 5), layout: .hidden), "extra finger: restore and hide")
        expect(s.dragging == nil && s.counters.cancels == 1 && s.counters.contactCancels == 1, "cancel counted")
        expect(!s.reshowPending, "a cancelled drag does not come back after a gesture")
        var n = shownRange(TextRange(10, 5))
        _ = n.handleDown(.end) // no adapter at the press
        expect(n.touchCountersRead(TouchCounters(taps: 0, drags: 0, holds: 0, dragExtraContacts: 9)) == SelectionOutput(),
               "no base reading: nothing to compare")
        // The production path: SelectionController polled with the adapter readings.
        let text = FakeRangeText("The quick brown fox", editable: true)
        let c = SelectionController(adapter: TouchCounters(taps: 0, drags: 0, holds: 0))
        c.pressed(TouchCounters(taps: 0, drags: 1, holds: 0), nowNs: 100 * ms)
        text.selection = TextRange(4, 5)
        c.selectionRead(text, nowNs: 120 * ms)
        expect(c.frames.map { $0.handle } == [.start, .end] && c.frames[1].line.minX == text.x(9), "range handles laid out")
        c.handleDown(.end, finger: CGPoint(x: text.x(9) + 3, y: text.y + 30),
                     counters: TouchCounters(taps: 0, drags: 2, holds: 0, dragExtraContacts: 7))
        expect(c.pollsAdapter, "the agent polls the adapter while a handle is dragged")
        c.handleDragged(finger: CGPoint(x: text.x(15) + 3, y: text.y + 30))
        expect(text.selection == TextRange(4, 11) && c.writes == 1, "drag wrote the new end")
        c.adapterRead(TouchCounters(taps: 0, drags: 2, holds: 0, dragExtraContacts: 7))
        expect(text.selection == TextRange(4, 11) && c.pollsAdapter, "same reading: still dragging")
        c.adapterRead(TouchCounters(taps: 0, drags: 2, holds: 0, dragExtraContacts: 8))
        expect(text.selection == TextRange(4, 5) && c.writes == 2, "second finger: selection put back")
        expect(c.frames.isEmpty && c.policy.layout == .hidden && !c.pollsAdapter, "handles hidden, polling stops")
        c.handleDragged(finger: CGPoint(x: text.x(18), y: text.y + 30)); c.handleUp(nowNs: 300 * ms)
        expect(text.selection == TextRange(4, 5) && c.policy.counters.contactCancels == 1, "the lifting finger changes nothing")
    }

    // gap 3: pan or zoom hides the handles; when it ends they come back.
    static func panEndReshowsHandles() {
        var s = shownRange(TextRange(1, 2))
        expect(s.secondContact() == SelectionOutput(layout: .hidden) && s.reshowPending, "pan hides, reshow pending")
        expect(s.secondContact() == SelectionOutput(), "more pan events: nothing")
        expect(s.selectionChanged(field, range: TextRange(1, 2), nowNs: 2000 * ms) == SelectionOutput() && s.reshowPending,
               "a notification of the same selection keeps it pending")
        expect(s.gestureEnded(field, range: TextRange(1, 2)) == SelectionOutput(layout: .range(TextRange(1, 2))),
               "pan ended: range handles back")
        expect(s.counters.reshows == 1 && !s.reshowPending, "reshow counted once")
        expect(s.gestureEnded(field, range: TextRange(1, 2)) == SelectionOutput(), "a second end does nothing")
        var caret = TouchSelection()
        _ = caret.pointerDown(.tap, nowNs: 100 * ms); caret.pointerUp(nowNs: 110 * ms)
        _ = caret.selectionChanged(field, range: TextRange(4, 0), nowNs: 150 * ms)
        _ = caret.secondContact()
        expect(caret.gestureEnded(field, range: TextRange(4, 0)) == SelectionOutput(layout: .caret(TextRange(4, 0))), "caret back")
        var moved = shownRange(TextRange(1, 2))
        _ = moved.secondContact()
        _ = moved.selectionChanged(field, range: TextRange(7, 0), nowNs: 3000 * ms) // keyboard during the pan
        expect(!moved.reshowPending && moved.gestureEnded(field, range: TextRange(7, 0)) == SelectionOutput(), "moved by keys: stays hidden")
        var other = shownRange(TextRange(1, 2))
        _ = other.secondContact()
        expect(other.gestureEnded(field, range: TextRange(3, 2)) == SelectionOutput() && other.layout == .hidden,
               "a different selection at the end: stays hidden")
        expect(other.gestureEnded(nil, range: nil) == SelectionOutput(), "no focus: nothing")
        var mouse = shownRange(TextRange(1, 2))
        _ = mouse.secondContact(); _ = mouse.pointerDown(nil, nowNs: 3000 * ms)
        expect(!mouse.reshowPending, "a press during the pan drops the reshow")
        var app = shownRange(TextRange(1, 2))
        _ = app.secondContact(); _ = app.appChanged()
        expect(!app.reshowPending, "app switch drops the reshow")
        var none = TouchSelection()
        _ = none.secondContact()
        expect(!none.reshowPending, "nothing shown: nothing to bring back")
    }

    static func controllerReshowsAtScrolledPosition() {
        let text = FakeRangeText("one two three", editable: true)
        let c = SelectionController(adapter: TouchCounters(taps: 0, drags: 0, holds: 0))
        var redraws = 0
        c.redraw = { redraws += 1 }
        c.pressed(TouchCounters(taps: 1, drags: 0, holds: 0), nowNs: 100 * ms)
        _ = c.released(nowNs: 110 * ms)
        text.selection = TextRange(4, 3)
        c.selectionRead(text, nowNs: 150 * ms)
        let before = c.frames
        expect(before.count == 2 && before[0].line.minY == text.y, "handles on the line")
        c.gesture(); c.gesture()
        expect(c.frames.isEmpty && c.policy.reshowPending, "pan hid them")
        text.y -= 120 // the content scrolled up
        c.gestureEnded(text)
        expect(c.frames.count == 2 && c.frames[0].line.minY == before[0].line.minY - 120 &&
               c.frames[1].line.minX == before[1].line.minX, "back at the scrolled position")
        c.gesture()
        c.visible = { $0.minY >= 0 }
        text.y = -500 // scrolled off the screen
        c.gestureEnded(text)
        expect(c.policy.layout == .range(TextRange(4, 3)) && c.frames.isEmpty, "off screen: kept but not drawn")
        expect(redraws == 5 && c.axFailures == 0, "one redraw per layout change (show, hide, show, hide, show)")
    }

    // gap 2: WebKit text markers through MarkerRangeSource.
    static func markerSourceInPageText() {
        let web = FakeMarkerText("Hello brave new world", element: webArea)
        let source = MarkerRangeSource(web)
        let c = SelectionController(adapter: TouchCounters(taps: 0, drags: 0, holds: 0))
        // A tap in page text: a caret the page cannot edit gets no handle.
        c.pressed(TouchCounters(taps: 1, drags: 0, holds: 0), nowNs: 100 * ms)
        _ = c.released(nowNs: 110 * ms)
        web.selection = (3, 3)
        c.selectionRead(source, nowNs: 150 * ms)
        expect(c.policy.layout == .hidden && c.frames.isEmpty, "read-only page caret: no handle")
        // Press and hold selects a word (WebKit may report the range end first).
        c.pressed(TouchCounters(taps: 1, drags: 0, holds: 1), nowNs: 1000 * ms)
        web.selection = (11, 6)
        c.selectionRead(source, nowNs: 1010 * ms)
        expect(c.policy.layout == .range(TextRange(6, 5)) && c.source?.kind == "marker", "word range from markers")
        expect(c.frames == [HandleFrame(.start, CGRect(x: web.x(6), y: web.y, width: 0, height: 18)),
                            HandleFrame(.end, CGRect(x: web.x(11), y: web.y, width: 0, height: 18))], "handles at the word's edges")
        c.pressed(TouchCounters(taps: 1, drags: 1, holds: 1), nowNs: 1500 * ms) // the drag onto the handle panel
        c.handleDown(.end, finger: CGPoint(x: web.x(11) + 4, y: web.y + 30), counters: TouchCounters(taps: 1, drags: 1, holds: 1))
        c.handleDragged(finger: CGPoint(x: web.x(15) + 2, y: web.y + 30))
        expect(web.selection! == (6, 15) && web.writes == 1, "end moved through AXSelectedTextMarkerRange")
        c.handleDragged(finger: CGPoint(x: web.x(40), y: web.y + 30))
        expect(web.selection! == (6, 21), "past the end: clamped to the last position")
        c.handleDragged(finger: CGPoint(x: web.x(2) + 4, y: web.y + 30))
        expect(web.selection! == (2, 6) && c.policy.placements.last == HandlePlacement(.end, 2, trailing: false), "crossed the start")
        c.handleUp(nowNs: 1700 * ms)
        expect(c.policy.counters.handleCommits == 1 && c.frames.map { $0.handle } == [.start, .end], "lift keeps it")
        c.selectionRead(source, nowNs: 1750 * ms)
        expect(c.policy.layout == .range(TextRange(2, 4)), "own write notification ignored")
    }

    static func markerSourceInContentEditable() {
        let web = FakeMarkerText("edit me", element: FocusedElement(role: "AXTextArea", subrole: nil, valueSettable: true, enabled: true))
        let source = MarkerRangeSource(web)
        let c = SelectionController(adapter: TouchCounters(taps: 0, drags: 0, holds: 0))
        c.pressed(TouchCounters(taps: 1, drags: 0, holds: 0), nowNs: 100 * ms)
        _ = c.released(nowNs: 110 * ms)
        web.selection = (7, 7) // tap after the last character
        c.selectionRead(source, nowNs: 150 * ms)
        expect(c.policy.layout == .caret(TextRange(7, 0)), "caret handle in contenteditable")
        expect(c.frames == [HandleFrame(.caret, CGRect(x: web.x(7), y: web.y, width: 0, height: 18))],
               "caret at the end stands after the last character")
        c.handleDown(.caret, finger: CGPoint(x: web.x(7), y: web.y + 30), counters: TouchCounters(taps: 1, drags: 1, holds: 0))
        c.handleDragged(finger: CGPoint(x: web.x(2) + 3, y: web.y + 30))
        expect(web.selection! == (2, 2) && c.frames == [HandleFrame(.caret, CGRect(x: web.x(2), y: web.y, width: 0, height: 18))],
               "caret moved, handle follows")
        c.handleUp(nowNs: 400 * ms)
        expect(c.policy.counters.handleCommits == 1 && c.axFailures == 0, "committed")
    }
}

let webArea = FocusedElement(role: "AXWebArea", subrole: nil, valueSettable: false, enabled: true)

/// One line of monospaced text at (x0 + 10 i, y), 18 high: AppKit range semantics.
final class FakeRangeText: TextRangeSource {
    let text: [Character]
    let element: FocusedElement
    var selection = TextRange(0, 0)
    var x0: CGFloat = 100, y: CGFloat = 200
    init(_ text: String, editable: Bool) {
        self.text = Array(text); element = editable ? field : readOnly
    }
    func x(_ i: Int) -> CGFloat { x0 + CGFloat(10 * i) }
    var kind: String { "range" }
    func selectedRange() -> TextRange? { selection }
    func select(_ range: TextRange) -> Bool { selection = range; return true }
    var characterCount: Int? { text.count }
    func characterBounds(_ range: TextRange) -> CGRect? {
        guard range.location >= 0, range.end <= text.count else { return nil }
        return CGRect(x: x(range.location), y: y, width: CGFloat(10 * range.length), height: 18)
    }
    func insertionIndex(at point: CGPoint) -> Int? {
        guard point.y >= y, point.y <= y + 18 else { return nil }
        let i = max(0, min(text.count - 1, Int((point.x - x0) / 10)))
        return nearestInsertion(character: i, point: point, bounds: characterBounds(TextRange(i, 1)))
    }
}

/// WebKit-like markers over one line: an index past the end clamps to the last
/// position, the selection may come back end first, and positions map to the
/// nearest caret position.
final class FakeMarkerText: TextMarkerSpace {
    struct Marker { var i: Int }
    let count: Int
    let element: FocusedElement
    var selection: (Int, Int)?
    var writes = 0
    let x0: CGFloat = 50, y: CGFloat = 300
    init(_ text: String, element: FocusedElement) { count = text.count; self.element = element }
    func x(_ i: Int) -> CGFloat { x0 + CGFloat(10 * i) }
    func selectedMarkers() -> (start: Marker, end: Marker)? { selection.map { (Marker(i: $0.0), Marker(i: $0.1)) } }
    func setSelectedMarkers(_ start: Marker, _ end: Marker) -> Bool { selection = (start.i, end.i); writes += 1; return true }
    func index(of marker: Marker) -> Int? { marker.i }
    func marker(forIndex index: Int) -> Marker? { index < 0 ? nil : Marker(i: min(index, count)) }
    func marker(at point: CGPoint) -> Marker? {
        guard point.y >= y, point.y <= y + 18 else { return nil }
        return Marker(i: max(0, min(count, Int(((point.x - x0) / 10).rounded()))))
    }
    func bounds(_ start: Marker, _ end: Marker) -> CGRect? {
        let a = min(start.i, end.i), b = max(start.i, end.i)
        return CGRect(x: x(a), y: y, width: CGFloat(10 * (b - a)), height: 18)
    }
}
