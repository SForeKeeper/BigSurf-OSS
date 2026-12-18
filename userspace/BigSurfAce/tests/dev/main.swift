// SPDX-License-Identifier: BSD-3-Clause
// aced-dev: the real aced (Engine, store, handlers, XPC server, console check)
// with the SAMTelemetry double instead of IOKit, run by a launchd agent in the
// developer's own domain, for running the app on a Mac without the Surface.
//   aced-dev --service NAME --dir DIR [--refuse CHOICE]
// The SAMTelemetry double appears 0.5 s after start; SIGUSR1 terminates it and
// publishes a new instance at its default (balanced) a second later, as a
// driver reload or a Type Cover reattach does. Every write is logged.
// The status pane's drivers (StatusFixture) appear with it, and its sysctls,
// NVRAM variables and ESP record come from FakeSystem. The field recorder is a double
// that takes every mark and note (Ace S12), so "Mark a problem" works in the app.
import Foundation

var args = Array(CommandLine.arguments.dropFirst())[...]
var service: String?, dir: String?, refuse: Set<Int> = []
while let a = args.popFirst() {
    switch a {
    case "--service": service = args.popFirst()
    case "--dir": dir = args.popFirst()
    case "--refuse": if let c = args.popFirst(), let n = Handlers.platformProfiles[c] { refuse.insert(n) }
    default: break
    }
}
guard let service, let dir, dir.hasPrefix("/") else {
    FileHandle.standardError.write(Data("usage: aced-dev --service NAME --dir ABSOLUTE_DIR [--refuse CHOICE]\n".utf8))
    exit(2)
}

/// Answers a mark with a run named after the minute, and anything else with ok.
final class DevFieldRecorder: FieldRecorder {
    func unavailableReason() -> String? { nil }
    func request(_ line: String) -> Result<String, Errno> {
        aceLog("field recorder double: \(line)")
        let run = "field-dev-\(Int(Date().timeIntervalSince1970) / 60)"
        return .success("ok run=\(run) snap_ms=1 dir=/tmp/\(run)")
    }
}

let bus = FakeBus()
var nextID: UInt64 = 0x1000
var current: FakeSAM?

func publishSAM() {
    let sam = FakeSAM(id: nextID, profile: 1)
    nextID += 1
    sam.service.publish("Telemetry", StatusFixture.telemetry())
    let respond = sam.service.respond
    let rid = sam.service.registryID
    sam.service.respond = { request, store in
        let refused = (request["PlatformProfile"] as? NSNumber).map { refuse.contains($0.intValue) } ?? false
        let r = refused ? IOReturnCode.badArgument : respond(request, store)
        aceLog("SAMTelemetry 0x\(String(rid, radix: 16)) setProperties \(request) -> \(IOReturnCode.name(r))")
        return r
    }
    current = sam
    aceLog("publish SAMTelemetry 0x\(String(rid, radix: 16)) (profile 1)")
    bus.publish("SAMTelemetry", sam.service)
}

let devHID = FakeHIDDriver(id: 0x2010)
let devPad = FakeFlexTouchpad(id: 0x2011, force: 1...100)
let devTouch = FakeTouchAdapter(id: 0x2012)
// The adapter also takes a gesture table (TouchBindings with its generation), as the kernel since Touch A12 does,
// and the edges whose zones may overlap beside it (TouchBindingsOverlap, #972; none when the key is absent).
devTouch.service.publish("TouchBindings", [[String: Any]]())
devTouch.service.publish("TouchBindingsGeneration", NSNumber(value: 0))
let devTouchRespond = devTouch.service.respond
devTouch.service.respond = { request, store in
    guard request["TouchBindings"] != nil else { return devTouchRespond(request, store) }
    for (key, value) in request { store(key, value) }
    if request["TouchBindingsOverlap"] == nil { store("TouchBindingsOverlap", NSNumber(value: 0)) }
    return IOReturnCode.success
}
let devTouchAgent = FakeAgentPreferences()
let devPenAgent = FakeAgentPreferences()
signal(SIGUSR1, SIG_IGN)
let reload = DispatchSource.makeSignalSource(signal: SIGUSR1, queue: .main)
reload.setEventHandler {
    guard let old = current else { return }
    aceLog("terminate SAMTelemetry 0x\(String(old.service.registryID, radix: 16))")
    bus.terminate("SAMTelemetry", old.service.registryID)
    current = nil
    DispatchQueue.main.asyncAfter(deadline: .now() + 1, execute: publishSAM)
}
reload.resume()
DispatchQueue.main.asyncAfter(deadline: .now() + 0.5) {
    publishSAM()
    bus.publish("SAMPowerSource", StatusFixture.powerSource(id: 0x2000))
    bus.publish("SurfaceSerialHubDriver", StatusFixture.hub(id: 0x2001))
    bus.publish("SurfaceHIDNub", StatusFixture.nub(id: 0x2002))
    bus.publish("SurfaceHIDDevice", StatusFixture.keyboard(id: 0x2003))
    bus.publish("BigSurfIntelFramebuffer", StatusFixture.panel(id: 0x2004))
    // #935 the devices the panes control, so the development app shows every pane working.
    bus.publish(KeyboardBus.coverClass, devHID.service)
    bus.publish("VoodooI2CPrecisionTouchpadHIDEventDriver", devPad.service)
    bus.publish("BigSurfTouchAdapter", devTouch.service)
    bus.publish(AgentPreferences.touchKeyboardClass, devTouchAgent.service)
    bus.publish(AgentPreferences.penSessionClass, devPenAgent.service)
}

runDaemon(bus: bus, storePath: dir + "/org.bigsurf.ace.plist", listener: AceServer.machListener(service),
          console: SCConsoleLookup(), system: { let s = StatusFixture.system(); s.liveClock = true; return s }(), field: DevFieldRecorder(),
          // No pmset, keybag or loginwindow writes on the developer's Mac: its battery settings, lock time and
          // login are not the development daemon's to change.
          power: nil, lockTime: nil, loginCookie: false)
