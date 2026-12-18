// Drive the production session policy with key, corner, Dock gesture and AX events.
import Foundation
import CoreGraphics

var policy = ActionPolicy()
let control = CGEventFlags.maskControl.rawValue
policy.configureKeys(["32": ["enabled": false], "79": ["enabled": true,
    "value": ["type": "standard", "parameters": [65535, 33, 0]]]])
assert(policy.keyDown(126, flags: control, repeating: false) == nil)
assert(policy.keyDown(123, flags: control, repeating: false) == nil)
assert(policy.keyDown(33, flags: 0, repeating: false) == .space)
assert(policy.keyDown(124, flags: control | 0xa00000, repeating: false) == .space)
assert(policy.keyDown(124, flags: control, repeating: true) == nil)
assert(policy.keyDown(53, flags: 0, repeating: false) == nil)
assert(policy.keyDown(160, flags: 0, repeating: false) == .open)
policy.sent(.open, now: 100)
assert(policy.dockVisibility(true, now: 120) == nil)
assert(policy.keyDown(53, flags: 0, repeating: false) == .close)
assert(policy.dockVisibility(false, now: 140) == .close)
assert(policy.dockVisibility(false, now: 160) == nil)
assert(policy.dockSwipe(hid: 23, motion: 1, phase: 1, direction: 0) == .space)
assert(policy.dockSwipe(hid: 23, motion: 1, phase: 2, direction: 0) == nil)
assert(policy.dockSwipe(hid: 23, motion: 2, phase: 1, direction: 0) == nil)
assert(policy.dockSwipe(hid: 23, motion: 2, phase: 1, direction: 1) == .open)
assert(policy.dockSwipe(hid: 23, motion: 2, phase: 1, direction: 2) == nil)
policy.corners = [(CGRect(x: 0, y: 0, width: 1, height: 1), control)]
assert(policy.move(.zero, flags: control, buttonDown: true) == nil)
assert(policy.move(.zero, flags: 0, buttonDown: false) == nil)
assert(policy.move(.zero, flags: control, buttonDown: false) == .open)
assert(policy.move(.zero, flags: control, buttonDown: false) == nil)
print("Action policy checks passed")
