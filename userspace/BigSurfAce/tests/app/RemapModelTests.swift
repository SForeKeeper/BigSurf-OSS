// SPDX-License-Identifier: BSD-3-Clause
// the key remap editor's model against FakeDaemon.
import Foundation

let remapSettingID = "keyboard.key-remap"

func remapStates(_ pairs: [UsagePair]?) -> [SettingState] {
    catalogStates().map { s in
        guard s.descriptor.id == remapSettingID else { return s }
        var d = s.descriptor; d.unavailableReason = nil
        return SettingState(descriptor: d, value: pairs.map { .usageMap($0) }, stored: pairs != nil,
                            apply: pairs == nil ? ApplyStatus(.notStored) : ApplyStatus(.applied, instances: 1))
    }
}

func fnReport(_ text: String?, unavailable: String? = nil) -> StatusReport {
    var r = statusReport()
    r.items.append(StatusItem(id: StatusIDs.fnKey, group: .cover, title: "Fn key", text: text, unavailable: unavailable,
                              source: "SurfaceHIDDevice", sampled: 1000))
    return r
}

func testRemapEditor() {
    let h = Harness()
    h.model.connect()
    h.daemon.answer(.success(Reply(snapshot: Snapshot(file: "ok", settings: remapStates(nil)))))
    let m = h.model
    check(KeyNames.keys.allSatisfy { UsagePair(fromPage: $0.page, fromUsage: $0.usage, toPage: 0x07, toUsage: 0x04).problem == nil
                                     || ($0.page == 0x07 && $0.usage == 0x04) },
          "every named key is one the cover driver accepts as a source")
    check(KeyNames.keys.allSatisfy { UsagePair(fromPage: 0x07, fromUsage: 0x05, toPage: $0.page, toUsage: $0.usage).problem == nil
                                     || ($0.page == 0x07 && $0.usage == 0x05) },
          "every named key is one the cover can send")
    check(Set(KeyNames.keys.map { $0.tag }).count == KeyNames.keys.count, "key tags are unique")

    // Fn is not offered before the status report says the cover sent it.
    var row = h.row(remapSettingID)
    let fnKey = CoverKeyboard.keys.first { $0.refs == [KeyMap.fn] }!
    check(m.isEnabled(row) && m.remapPairs(row).isEmpty, "the remap table is editable and empty")
    check(!m.selectable(fnKey), "no status yet: Fn not offered")
    m.showStatus("remap-editor", true)
    check(h.daemon.requests.last == Request(op: .watchStatus), "the editor watches status")
    h.daemon.answer(.success(Reply(status: fnReport("not pressed yet"))))
    check(!m.selectable(fnKey) && m.fnRemapLine == "Press Fn once to remap it.",
          "Fn not pressed yet: not offered, says how")
    h.daemon.emit(fnReport(nil, unavailable: "the active cover declares no Fn input"))
    check(m.fnRemapLine?.contains("declares no Fn input") == true, "a cover without Fn says so")
    h.daemon.emit(fnReport("reported"))
    check(m.selectable(fnKey) && m.fnRemapLine == nil, "Fn offered once reported")

    // Fn to Left Control, then Caps Lock to Escape, as the key picker writes them (KeyMap.assign).
    let ctrl = KeyRef(0x07, 0xE0), caps = KeyRef(0x07, 0x39), esc = KeyRef(0x07, 0x29)
    m.apply(try! m.keyMap.assign(KeyMap.fn, to: ctrl).get())
    let fnPair = UsagePair(fromPage: 0x01, fromUsage: 0x97, toPage: 0x07, toUsage: 0xE0)
    check(h.daemon.requests.last == Request(op: .set, id: remapSettingID, value: .usageMap([fnPair])), "a remapping sends the table")
    var applied = h.row(remapSettingID); applied.value = .usageMap([fnPair]); applied.stored = true
    applied.apply = ApplyStatus(.applied, instances: 1)
    h.daemon.answer(.success(Reply(state: applied)))
    row = h.row(remapSettingID)
    check(m.remapPairs(row) == [fnPair] && m.keyMap.changes.map { $0.from + " → " + $0.to } == ["Fn → Left Control"], "the changed key is listed")
    m.apply(try! m.keyMap.assign(caps, to: esc).get())
    let capsPair = UsagePair(fromPage: 0x07, fromUsage: 0x39, toPage: 0x07, toUsage: 0x29)
    check(h.daemon.requests.last?.value == .usageMap([fnPair, capsPair]), "a second pair is appended")
    h.daemon.answer(.failure(WireError(.refused, "the driver refused the value: kIOReturnBadArgument")))
    row = h.row(remapSettingID)
    check(m.remapPairs(row) == [fnPair] && m.statusLine(row).contains("refused"), "a refused table rolls back")

    // Fn back to its own key.
    m.apply(m.keyMap.reset(KeyMap.fn))
    check(h.daemon.requests.last == Request(op: .set, id: remapSettingID, value: .usageMap([])), "a reset sends the rest")
    m.showStatus("remap-editor", false)
}

func runRemapModelTests() { testRemapEditor() }
