// SPDX-License-Identifier: BSD-3-Clause
// buttons.power-key and buttons.volume-chord on PlatformButtons
// (drivers/LPSS/Buttons/PlatformButtons.cpp setProperties): served only by a
// kext that publishes VolumeChordAction with ButtonInputEnabled; an older kext
// (PlatformButtons-044 publishes PowerKeyAction only) leaves both unavailable
// with their catalog reasons, as in Ace 012.
import Foundation

let powerKeyID = "buttons.power-key"
let volumeChordID = "buttons.volume-chord"
let buttonsClass = "PlatformButtons"

/// PlatformButtons::setProperties: one OSString PowerKeyAction or
/// VolumeChordAction alone in the dictionary, BadArgument for another value,
/// NotReady without EnableButtonInput, published back.
final class FakePlatformButtons {
    static let accepted: [String: Set<String>] = ["PowerKeyAction": ["lock-screen", "native-power", "count-only"],
                                                  "VolumeChordAction": ["none", "screenshot"]]
    let service: FakeService
    init(id: UInt64, settable: Bool = true, input: Bool = true) {
        var props: [String: Any] = ["PowerKeyAction": input ? "lock-screen" : "count-only", "ButtonInputEnabled": input]
        if settable { props["VolumeChordAction"] = "none"; props["VolumeChordCount"] = NSNumber(value: UInt32(0)) }
        service = FakeService(registryID: id, properties: props)
        service.respond = { request, store in
            guard settable else { return IOReturnCode.unsupported }
            guard request.count == 1, let (key, any) = request.first, let values = FakePlatformButtons.accepted[key],
                  let value = any as? String, values.contains(value) else { return IOReturnCode.badArgument }
            guard input else { return IOReturnCode.notReady }
            store(key, value)
            return IOReturnCode.success
        }
    }
    func string(_ key: String) -> String? { service.property(key) as? String }
}

func testButtonSettings(_ root: String) {
    // No kext, then the 044 kext: unavailable with the catalog reasons, nothing written.
    let old = makeRig(root, file: storedSettings([powerKeyID: ["type": "choice", "value": "native-power"]]))
    for id in [powerKeyID, volumeChordID] {
        check(old.state(id).apply.state == .unavailable && !old.state(id).descriptor.available
              && old.state(id).descriptor.unavailableReason == Catalog.descriptor(id)!.unavailableReason,
              "\(id): unavailable with its catalog reason while no PlatformButtons is present")
    }
    let k044 = FakePlatformButtons(id: 0x700, settable: false)
    old.bus.publish(buttonsClass, k044.service); old.flush()
    check(k044.service.writeCount == 0 && old.state(powerKeyID).apply.state == .unavailable
          && old.state(volumeChordID).descriptor.unavailableReason!.contains("no chord action to set"),
          "a kext without VolumeChordAction is not served: still unavailable, the stored value is not written")
    if case .failure(let e) = old.engine.set(volumeChordID, .choice("screenshot"), revalidate: { nil }) {
        check(e.code == .unavailable && e.message.contains("no chord action"), "a set on the old kext is unavailable")
    } else { check(false, "volume chord set on a kext without the setter") }
    let noInput = FakePlatformButtons(id: 0x701, input: false)
    old.bus.publish(buttonsClass, noInput.service); old.flush()
    check(noInput.service.writeCount == 0 && old.state(powerKeyID).apply.state == .unavailable,
          "a counter-only kext (no EnableButtonInput) is not served")

    // The new kext: both available, the read-back value shown, nothing written unset.
    let r = makeRig(root)
    let kext = FakePlatformButtons(id: 0x710)
    r.bus.publish(buttonsClass, kext.service); r.flush()
    check(r.state(powerKeyID).descriptor.available && r.state(powerKeyID).value == .choice("lock-screen")
          && r.state(volumeChordID).value == .choice("none") && kext.service.writeCount == 0,
          "available, showing the kext's lock-screen and none, nothing written")
    guard case .success(let s) = r.engine.set(volumeChordID, .choice("screenshot"), revalidate: { nil }) else {
        return check(false, "set volume chord")
    }
    check(s.apply == ApplyStatus(.applied, instances: 1) && kext.string("VolumeChordAction") == "screenshot"
          && kext.service.writes.last?.count == 1, "the chord action is written alone and read back")
    guard case .success = r.engine.set(powerKeyID, .choice("count-only"), revalidate: { nil }) else {
        return check(false, "set power key")
    }
    check(kext.string("PowerKeyAction") == "count-only", "the power key action is written")
    if case .failure(let e) = r.engine.set(powerKeyID, .choice("display-off"), revalidate: { nil }) {
        check(e.code == .invalidValue && kext.service.writeCount == 2, "a value outside the catalog is refused unwritten")
    } else { check(false, "display-off accepted") }

    // a restarted driver (new instance, start values) gets both stored values back.
    r.bus.terminate(buttonsClass, 0x710); r.flush()
    check(r.state(powerKeyID).apply.state == .unavailable, "no driver: unavailable again with the catalog reason")
    let again = FakePlatformButtons(id: 0x711)
    r.bus.publish(buttonsClass, again.service); r.flush()
    check(again.string("PowerKeyAction") == "count-only" && again.string("VolumeChordAction") == "screenshot"
          && again.service.writes.count == 2 && again.service.writes.allSatisfy { $0.count == 1 },
          "both stored values reach the restarted driver, each alone")
    check(r.state(powerKeyID).apply == ApplyStatus(.applied, instances: 1)
          && r.state(volumeChordID).apply == ApplyStatus(.applied, instances: 1), "both applied after the restart")
}
