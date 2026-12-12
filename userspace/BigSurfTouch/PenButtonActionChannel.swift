// SPDX-License-Identifier: BSD-3-Clause
// Resolves one recognized Slim Pen top-button gesture into the action channel
// ShellAgent executes. Eligibility is captured at the gesture cluster's first
// accepted down transition by PenButtonAgent and is not re-read after the
// click/double-click or hold delay.
import Foundation

public enum PenButtonActionResolution: Equatable {
    case locked(String)
    case noOp(String)
    case failed(String)
    case perform(BindingAction)
}

public func resolvePenButtonAction(_ gesture: PenButtonGesture, eligibleAtFirstDown: Bool,
                                   load: (String) -> Any?) -> PenButtonActionResolution {
    guard eligibleAtFirstDown else {
        return .locked("\(gesture.rawValue) not performed: session was ineligible at first down")
    }
    guard let key = penTopButtonActionKeys[gesture] else { return .failed("unknown gesture") }
    guard let stored = load(key) else { return .noOp("nothing (the action is not set)") }
    guard let action = copilotAction(stored) else { return .failed("stored action is malformed") }
    if case .kernel = action { return .noOp("nothing (the action is none)") }
    return .perform(action)
}
