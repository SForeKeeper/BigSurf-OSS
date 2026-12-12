// SPDX-License-Identifier: BSD-3-Clause
// Runs the production top-button identity, descriptor/evidence and gesture
// policies through false positives, timing edges, malformed values and detach.
import Foundation

private var checks = 0
private func expect(_ value: @autoclosure () -> Bool, _ what: String) {
    checks += 1
    if !value() { fputs("FAIL: \(what)\n", stderr); exit(1) }
}
private let timing = PenButtonTiming(debounceMs: 20, doubleClickMs: 300, holdMs: 500)

private func identityAndDescriptor() {
    expect(penProductMatches("Surface Slim Pen 2"), "exact documented identity")
    expect(!penProductMatches("Surface Slim Pen"), "older/prefix identity refused")
    expect(!penProductMatches("Surface Slim Pen 2 Extra"), "suffix false positive refused")
    expect(!penProductMatches("Surface Pen Stash"), "digitizer identity refused")
    let button = PenButtonElement(cookie: 9, usagePage: 0x09, usage: 1)
    let digitizer = PenButtonElement(cookie: 10, usagePage: 0x0d, usage: 0x5a)
    let axis = PenButtonElement(cookie: 11, usagePage: 0x09, usage: 2, type: .other)
    let ranged = PenButtonElement(cookie: 12, usagePage: 0x09, usage: 3, logicalMaximum: 255)
    expect(selectPenTopButtonElement([button, digitizer, axis, ranged]) == button, "only Button-page Input(Button) 0...1")
    expect(selectPenTopButtonElement([digitizer]) == nil, "non-Button Boolean refused")
    expect(selectPenTopButtonElement([axis]) == nil, "Button-page axis refused")
    expect(selectPenTopButtonElement([button, PenButtonElement(cookie: 13, usagePage: 0x09, usage: 2)]) == nil,
           "multiple Button candidates stay passive")
}

private func evidence() {
    var e = PenButtonEvidence()
    expect(!e.observe(0) && !e.proven, "idle zero is not proof")
    expect(!e.observe(1) && e.sawPress, "press alone is not proof")
    expect(e.observe(0) && e.proven, "press then release proves mapping")
    expect(e.observe(1), "proven mapping remains proven")
    var malformed = PenButtonEvidence()
    expect(!malformed.observe(2) && !malformed.sawPress, "non-Boolean evidence refused")
}

private func clickDoubleHold() {
    var click = PenButtonRecognizer(timing: timing); click.attach()
    _ = click.input(value: 1, atMs: 100); _ = click.input(value: 0, atMs: 160)
    expect(click.advance(toMs: 460).isEmpty, "inclusive double window keeps click pending")
    expect(click.advance(toMs: 461) == [.click], "click fires after inclusive window")

    var double = PenButtonRecognizer(timing: timing); double.attach()
    _ = double.input(value: 1, atMs: 100); _ = double.input(value: 0, atMs: 150)
    let boundary = double.update(value: 1, atMs: 450)
    expect(boundary.gestures.isEmpty && boundary.acceptedDown, "down at exact boundary claims double")
    expect(double.input(value: 0, atMs: 500) == [.doubleClick], "equality produces one double-click")
    expect(double.advance(toMs: 900).isEmpty && double.stats.clicks == 0 && double.stats.doubleClicks == 1,
           "double boundary emits no singles")

    var hold = PenButtonRecognizer(timing: timing); hold.attach()
    _ = hold.input(value: 1, atMs: 100)
    expect(hold.advance(toMs: 600) == [.hold], "hold at deadline")
    expect(hold.input(value: 0, atMs: 700).isEmpty && hold.stats.clicks == 0, "hold release has no click")
}

private func malformedAndLifecycle() {
    var r = PenButtonRecognizer(timing: timing)
    expect(r.input(value: 1, atMs: 1).isEmpty && r.stats.malformed == 1, "input while detached")
    r.attach()
    expect(r.input(value: 2, atMs: 90).isEmpty && r.stats.malformed == 2, "non-Boolean value")
    _ = r.input(value: 1, atMs: 100)
    _ = r.input(value: 1, atMs: 110)
    _ = r.input(value: 0, atMs: 115)
    expect(r.stats.duplicates == 2, "duplicate and debounce counted")
    _ = r.input(value: 0, atMs: 150)
    _ = r.input(value: 1, atMs: 140)
    expect(r.stats.malformed == 3, "out-of-order counted")
    r.detach()
    expect(r.advance(toMs: 1000).isEmpty, "detach cancels pending click")
    r.attach()
    _ = r.input(value: 1, atMs: 1100); _ = r.input(value: 0, atMs: 1150)
    expect(r.advance(toMs: 1451) == [.click], "reconnect starts clean")
    expect(r.stats.attaches == 2 && r.stats.detaches == 1 && r.stats.reconnects == 1, "lifecycle counters")
}

@main struct PenButtonPolicyTests {
    static func main() {
        identityAndDescriptor(); evidence(); clickDoubleHold(); malformedAndLifecycle()
        print("PenButtonPolicyTests: \(checks) checks passed")
    }
}
