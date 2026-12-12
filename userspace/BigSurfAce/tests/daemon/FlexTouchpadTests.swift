// SPDX-License-Identifier: BSD-3-Clause
// the Flex touchpad's TouchpadHapticIntensity and
// TouchpadButtonPressThreshold (92f7b73): only the instance that publishes
// the feature's range is written; the Type Cover's touchpad, the same class,
// is left alone and not counted.
import Foundation

let hapticID = "keyboard.flex-haptic-strength"
let pressureID = "keyboard.flex-click-pressure"

func testFlexTouchpadSettings(_ root: String) {
    let r = makeRig(root, file: storedSettings([hapticID: ["type": "integer", "value": 60]]))
    let typeCover = FakeFlexTouchpad.typeCover(id: 0x600)
    r.bus.publish(touchpadClass, typeCover.service); r.flush()
    check(typeCover.service.writeCount == 0 && r.state(hapticID).apply == ApplyStatus(.noDriver, detail: touchpadClass + " is not present")
          && r.state(hapticID).descriptor.available, "Type Cover only: nothing written, the stored strength waits for a Flex")
    if case .failure(let e) = r.engine.set(pressureID, .integer(4), revalidate: { nil }) {
        check(e.code == .invalidValue, "the catalog range applies with no Flex present")
    } else { check(false, "pressure 4 accepted") }

    // The Flex attaches: the stored strength is written to it alone.
    let flex = FakeFlexTouchpad(id: 0x610, haptics: 0...80)
    r.bus.publish(touchpadClass, flex.service); r.flush()
    check(flex.number("TouchpadHapticIntensity") == 60 && flex.service.writes.count == 1 && flex.service.writes[0].count == 1
          && typeCover.service.writeCount == 0, "the stored strength reaches the Flex only, alone in its dictionary")
    check(r.state(hapticID).apply == ApplyStatus(.applied, instances: 1), "one instance counted: the Flex")
    check(r.state(hapticID).descriptor.kind.maximum == 80 && r.state(pressureID).descriptor.kind.minimum == 1,
          "the range shown is the one the Flex publishes")
    if case .failure(let e) = r.engine.set(hapticID, .integer(90), revalidate: { nil }) {
        check(e.code == .invalidValue && flex.service.writes.count == 1, "a strength above the Flex's maximum is refused unwritten")
    } else { check(false, "strength 90 accepted over a maximum of 80") }
    guard case .success(let p) = r.engine.set(pressureID, .integer(3), revalidate: { nil }) else { return check(false, "set pressure") }
    check(p.apply.state == .applied && flex.number("TouchpadButtonPressThreshold") == 3
          && flex.service.writes.last?.count == 1, "the click pressure is written alone and read back")

    // Detach and reattach: a new instance gets both stored values.
    r.bus.terminate(touchpadClass, 0x610); r.flush()
    check(r.state(hapticID).apply.state == .noDriver, "detached: stored, waiting")
    let again = FakeFlexTouchpad(id: 0x611)
    r.bus.publish(touchpadClass, again.service); r.flush()
    check(again.number("TouchpadHapticIntensity") == 60 && again.number("TouchpadButtonPressThreshold") == 3
          && again.service.writes.count == 2 && again.service.writes.allSatisfy { $0.count == 1 },
          "both stored values reach the reattached Flex, each alone")

    // Nothing stored: the firmware's value is unknown (no feature GET), so nothing is shown.
    let u = makeRig(root)
    let own = FakeFlexTouchpad(id: 0x620)
    u.bus.publish(touchpadClass, own.service); u.flush()
    check(own.service.writeCount == 0 && u.state(hapticID).value == nil && u.state(hapticID).apply.state == .notStored,
          "unset: nothing written and no value until one is set")
}

func testForceClickThreshold(_ root: String) {
    let id = "touchpad.force-click-threshold"
    let r = makeRig(root)
    let old = FakeFlexTouchpad(id: 0x630)
    r.bus.publish(touchpadClass, old.service); r.flush()
    guard case .success = r.engine.set(id, .integer(70), revalidate: { nil }) else { return check(false, "store force threshold") }
    check(old.service.writeCount == 0 && r.state(id).apply.state == .noDriver, "older driver is not written")
    let current = FakeFlexTouchpad(id: 0x631, force: 1...100)
    r.bus.publish(touchpadClass, current.service); r.flush()
    check(current.number("TouchpadForceClickThreshold") == 70 && r.state(id).apply.state == .applied, "stored force threshold applied on arrival")
    if case .failure(let e) = r.engine.set(id, .integer(0), revalidate: { nil }) {
        check(e.code == .invalidValue, "force threshold below one rejected")
    } else { check(false, "force threshold zero accepted") }
    if case .failure(let e) = r.engine.set(id, .integer(101), revalidate: { nil }) {
        check(e.code == .invalidValue, "force threshold above 100 rejected")
    } else { check(false, "force threshold 101 accepted") }
    let restarted = Engine(storePath: r.path, bus: FakeBus())
    restarted.start()
    check(restarted.snapshot().settings.first { $0.descriptor.id == id }?.value == .integer(70), "force threshold survives daemon restart")
}
