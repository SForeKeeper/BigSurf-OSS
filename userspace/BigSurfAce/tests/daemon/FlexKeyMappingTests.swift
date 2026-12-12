// SPDX-License-Identifier: BSD-3-Clause
// Wired and Bluetooth keyboard drivers share the same three setting contracts.
import Foundation

func runFlexKeyMappingTests(root: String) {
    let dir = root + "/flex-bt"
    try! FileManager.default.createDirectory(atPath: dir, withIntermediateDirectories: true)
    let path = dir + "/org.bigsurf.ace.plist"
    let remap = UsagePair(fromPage: 7, fromUsage: 0xe3, toPage: 7, toUsage: 0x39)
    FileManager.default.createFile(atPath: path, contents: storedSettings([
        swapID: ["type": "bool", "value": true], functionKeysID: ["type": "choice", "value": "standard"],
        copilotID: ["type": "choice", "value": "right-option"],
        remapID: ["type": "usage-map", "value": [["fromPage": 7, "fromUsage": 0xe3, "toPage": 7, "toUsage": 0x39]]]]))
    let bus = FakeBus(), scheduler = FakeScheduler()
    let engine = Engine(storePath: path, bus: KeyboardBus(inner: bus), scheduler: scheduler)
    engine.start()
    let r = Rig(engine: engine, bus: bus, scheduler: scheduler, path: path)
    r.flush()
    let flex = FakeHIDDriver(id: 0x500)
    bus.publish(KeyboardBus.flexClass, flex.service); r.flush()
    check(flex.service.property("KeyModifierSwap") as? Bool == true &&
          flex.service.property("KeyFunctionRow") as? String == "standard", "stored settings reach Bluetooth driver")
    check(r.state(swapID).apply == ApplyStatus(.applied, instances: 1), "Bluetooth setting reads back")
    check(flex.service.property("KeyCopilotTarget") as? String == "right-option"
          && r.state(copilotID).apply == ApplyStatus(.applied, instances: 1), "stored Copilot target reaches Bluetooth driver")
    check((flex.table?.first?["FromUsage"] as? NSNumber)?.uint32Value == 0xe3, "stored remap reaches Bluetooth driver")
    guard case .success = engine.set(remapID, .usageMap([remap]), revalidate: { nil }) else { return check(false, "set remap") }
    let wired = FakeHIDDriver(id: 0x410)
    bus.publish(KeyboardBus.coverClass, wired.service); r.flush()
    check(wired.service.property("KeyModifierSwap") as? Bool == true && r.state(swapID).apply.instances == 2,
          "wired and Bluetooth receive the same stored setting")
    bus.terminate(KeyboardBus.flexClass, 0x500); r.flush()
    let count = flex.service.writeCount
    let fresh = FakeHIDDriver(id: 0x501)
    bus.publish(KeyboardBus.flexClass, fresh.service); r.flush()
    check(fresh.service.property("KeyModifierSwap") as? Bool == true &&
          fresh.service.property("KeyFunctionRow") as? String == "standard" &&
          fresh.service.property("KeyCopilotTarget") as? String == "right-option" &&
          (fresh.table?.first?["FromUsage"] as? NSNumber)?.uint32Value == 0xe3 && flex.service.writeCount == count,
          "reconnected Bluetooth driver receives persisted values; departed instance is untouched")
    guard case .success = engine.set(swapID, .bool(false), revalidate: { nil }) else { return check(false, "swap off") }
    check(fresh.service.property("KeyModifierSwap") as? Bool == false && wired.service.property("KeyModifierSwap") as? Bool == false,
          "changes reach both drivers")
    guard case .success = engine.set(copilotID, .choice("f18"), revalidate: { nil }) else { return check(false, "copilot f18") }
    check(fresh.service.property("KeyCopilotTarget") as? String == "f18" && wired.service.property("KeyCopilotTarget") as? String == "f18",
          "the Copilot target reaches both drivers")
}
