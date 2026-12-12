// SPDX-License-Identifier: BSD-3-Clause
// Runs the production ShellAgent resolution helper for absent/default actions
// and session eligibility captured before delayed click/hold emission.
import Foundation

private var checks = 0
private func expect(_ value: @autoclosure () -> Bool, _ what: String) {
    checks += 1
    if !value() { fputs("FAIL: \(what)\n", stderr); exit(1) }
}

@main struct PenButtonActionChannelTests {
    static func main() {
        expect(resolvePenButtonAction(.click, eligibleAtFirstDown: true, load: { _ in nil })
               == .noOp("nothing (the action is not set)"), "absent preference is successful Nothing")
        expect(resolvePenButtonAction(.doubleClick, eligibleAtFirstDown: true,
                                      load: { _ in ["Type": "none"] })
               == .noOp("nothing (the action is none)"), "explicit none is successful Nothing")
        expect(resolvePenButtonAction(.hold, eligibleAtFirstDown: false,
                                      load: { _ in ["Type": "mission-control"] })
               == .locked("hold not performed: session was ineligible at first down"),
               "locked first down stays locked after a later session transition")
        expect(resolvePenButtonAction(.click, eligibleAtFirstDown: true,
                                      load: { _ in ["Type": "mission-control"] })
               == .perform(.shell(.missionControl)),
               "eligible first down remains eligible through delayed click")
        expect(resolvePenButtonAction(.click, eligibleAtFirstDown: true, load: { _ in ["Usage": 4] })
               == .failed("stored action is malformed"), "malformed stored action fails")
        for gesture in PenButtonGesture.allCases {
            var asked: String?
            _ = resolvePenButtonAction(gesture, eligibleAtFirstDown: true) { asked = $0; return nil }
            expect(asked == penTopButtonActionKeys[gesture], "\(gesture.rawValue) selects its own preference")
        }
        print("PenButtonActionChannelTests: \(checks) checks passed")
    }
}
