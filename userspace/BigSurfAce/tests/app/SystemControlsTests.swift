// SPDX-License-Identifier: BSD-3-Clause
// the quick panel's macOS controls (SystemControls.swift, QuickPanel.swift, AppModel's
// refreshSystem and systemApply) against FakeSystem, a double of macOS: which controls a
// reading gives and where they sit, the one change a tap, a drag or a step asks macOS for,
// that nothing is asked for unasked (the output volume above all), which reading wins when
// one arrives late, the aced action behind the battery settings, and the display mode a size
// means. No real display, sound device or Bluetooth controller is touched.
import Foundation

/// macOS as the model sees it: holds the readings, takes changes as the system would, and records them.
final class FakeSystem: SystemControlling {
    var onChange: (() -> Void)?
    var state = SystemState()
    var changes: [SystemChange] = []
    var reads = 0
    /// While set, readings wait in `held` (in the order asked) as they do on the live backend's queue.
    var hold = false
    var held: [() -> Void] = []

    func read(_ done: @escaping (SystemState) -> Void) {
        reads += 1
        finish(done)
    }

    func apply(_ change: SystemChange, _ done: @escaping (SystemState) -> Void) {
        changes.append(change)
        switch change {
        case .brightness(let v): state.brightness = v
        case .displaySize(let v): state.displaySize = v
        case .nightShift(let v): state.nightShift = v
        case .trueTone(let v): state.trueTone = v
        case .darkMode(let v): state.darkMode = v
        case .volume(let v): state.volume = v
        case .mute(let v): state.muted = v
        case .bluetooth(let v): state.bluetooth = v
        case .stageManager(let v): state.stageManager = v
        case .keyboardBacklight(let v): state.keyboardBacklight = v
        }
        finish(done)
    }

    /// The reading is taken now, so one that waits is as old as its request.
    private func finish(_ done: @escaping (SystemState) -> Void) {
        let reading = state
        if hold { held.append { done(reading) } } else { done(reading) }
    }

    func release() {
        let waiting = held
        held = []
        waiting.forEach { $0() }
    }

    /// What the Surface is expected to read: no True Tone (no ambient colour sensor) and no keyboard
    /// backlight macOS can see (the Type Cover's firmware runs it).
    static func surface() -> SystemState {
        var s = SystemState()
        s.brightness = 0.62
        s.displaySizes = [DisplaySize(1280, 853), DisplaySize(1440, 960), DisplaySize(1520, 1013), DisplaySize(1600, 1067),
                          DisplaySize(1680, 1120), DisplaySize(1760, 1173)]
        s.displaySize = DisplaySize(1440, 960)
        s.nightShift = false
        s.volume = 0.4; s.muted = false
        s.bluetooth = true
        s.stageManager = false
        s.lowPower = [.battery: true, .adapter: false]
        s.dimOnBattery = true
        return s
    }
}

func systemModel(_ state: SystemState = FakeSystem.surface()) -> (Harness, FakeSystem) {
    let system = FakeSystem()
    system.state = state
    let h = quickModel(system: system)
    h.model.refreshSystem()
    return (h, system)
}

func testSystemControlsByReading() {
    var (h, system) = systemModel()
    var m = h.model
    check(m.quickModules.map { $0.id } == ["display", "sound", "controls", "touch", "pen", "power", "problems"],
          "the display, sound and the switches first, then the Surface's devices, power and the mark")
    check(m.quickModules[0].controls.map { $0.id } == ["system.brightness", "system.display-size", "system.night-shift",
                                                       FrameMeterSetting.settingID, PanelRefreshSetting.settingID]
          && m.quickModules[1].controls.map { $0.id } == ["system.volume", "system.mute"]
          && m.quickModules[2].controls.map { $0.id } == ["system.bluetooth", "system.stage-manager"]
          && m.quickModules[5].controls.map { $0.id } == ["system.low-power", "system.dim-on-battery", "performance.charge-limit",
                                                          QuickPanel.adapterModeID, BatteryPolicy.batteryModeID, profileID],
          "macOS's controls lead their module; True Tone and the keyboard backlight, which this Mac does not offer, have none")
    check(m.quickModules[0].rows.map { $0.map { $0.id } } == [["system.brightness"], ["system.display-size"],
                                                              ["system.night-shift", FrameMeterSetting.settingID], [PanelRefreshSetting.settingID]],
          "the sliders have a row each; Night Shift shares one with the frame meter")
    let brightness = m.quickControl("system.brightness"), size = m.quickControl("system.display-size")
    check(brightness?.form == .level(SystemControl.percent, value: 62) && brightness?.value == "62%" && brightness?.live == true
          && brightness?.setting == nil && brightness?.enabled == true, "brightness is a live level in percent, and no aced setting")
    if case .level(let scale, let now)? = size?.form {
        check(scale.lo == 0 && scale.hi == 5 && now == 1 && size?.value == "1440 × 960" && scale.label(5) == "1760 × 1173" && size?.live == false
              && size?.confirmed == true && brightness?.confirmed == false,
              "the display size is a level over the sizes, chosen and then confirmed; brightness is not")
    } else { check(false, "the display size is a level") }
    if case .segments(let segments, let chosen)? = m.quickControl("system.low-power")?.form {
        check(segments.map { $0.title } == ["Never", "On Battery", "On Adapter", "Always"] && chosen == SystemControl.onBattery,
              "Low Power Mode is System Settings' four choices; on battery only is On Battery")
    } else { check(false, "Low Power Mode is a capsule") }
    check(m.quickControl("system.volume")?.value == "40%" && m.quickControl("system.mute")?.form == .toggle(on: false)
          && m.quickControl("system.bluetooth")?.value == "On" && m.quickControl("system.dim-on-battery")?.form == .toggle(on: true),
          "each control shows macOS's value")

    // aced away: macOS's controls stay usable, except the two battery settings only aced can write.
    h.daemon.close()
    check(m.quickControl("system.brightness")?.enabled == true && m.quickControl("system.volume")?.enabled == true
          && m.quickControl("system.low-power")?.enabled == false && m.quickControl("system.dim-on-battery")?.enabled == false,
          "without aced the battery settings are off; the rest do not need it")

    // A Mac that offers none of it, or one size only: no control, and no empty module.
    var bare = SystemState()
    bare.displaySizes = [DisplaySize(1440, 960)]; bare.displaySize = DisplaySize(1440, 960)
    bare.lowPower = [.battery: false]
    (h, system) = systemModel(bare)
    m = h.model
    check(m.quickModules.map { $0.id } == ["display", "touch", "pen", "power", "problems"]
          && SystemControl.allCases.allSatisfy { m.quickControl($0.rawValue) == nil },
          "a reading with nothing to offer adds nothing: one display size is no choice, Low Power Mode on one source is not the four choices")

    // True Tone and a keyboard backlight, where macOS has them.
    var mac = FakeSystem.surface()
    mac.trueTone = true; mac.keyboardBacklight = 0.5
    (h, system) = systemModel(mac)
    m = h.model
    check(m.quickModules[0].rows[2].map { $0.id } == ["system.night-shift", "system.true-tone"]
          && m.quickModules[2].controls.map { $0.id } == ["system.bluetooth", "system.stage-manager", "system.keyboard-backlight"]
          && m.quickControl("system.keyboard-backlight")?.form == .level(SystemControl.percent, value: 50), "they take their places")

    // No Bluetooth reading (no controller, or macOS gives the app no access): no switch, and nothing to tap.
    var silent = FakeSystem.surface()
    silent.bluetooth = nil
    (h, system) = systemModel(silent)
    m = h.model
    m.quickSetOn("system.bluetooth", true)
    check(m.quickControl("system.bluetooth") == nil && m.quickModules[2].controls.map { $0.id } == ["system.stage-manager"]
          && m.quickModules[2].notes.isEmpty && system.changes.isEmpty, "no Bluetooth reading: no switch, no note, no change")

    // The panel runs a mode that is none of the listed sizes.
    var odd = FakeSystem.surface()
    odd.displaySize = nil
    (h, system) = systemModel(odd)
    m = h.model
    m.quickStep("system.display-size", by: 1)
    check(m.quickControl("system.display-size")?.value == "Another size" && system.changes.isEmpty, "a step button switches nothing")
    m.quickSetLevel("system.display-size", 0)
    check(system.changes == [.displaySize(DisplaySize(1280, 853))], "a size chosen and confirmed is still taken")
}

func testSystemWrites() {
    let (h, system) = systemModel()
    let m = h.model
    func performs() -> [Request] { h.daemon.requests.filter { $0.op == .perform } }

    m.quickSetOn("system.night-shift", true)
    check(system.changes == [.nightShift(true)] && m.quickControl("system.night-shift")?.form == .toggle(on: true), "a switch asks macOS once")
    m.quickSetOn("system.night-shift", true)
    check(system.changes.count == 1, "the value macOS already holds is not written again")
    m.quickSetOn("system.mute", true); m.quickSetOn("system.stage-manager", true); m.quickSetOn("system.bluetooth", false)
    check(system.changes.suffix(3) == [.mute(true), .stageManager(true), .bluetooth(false)], "mute, Stage Manager and Bluetooth each ask for their own change")

    system.changes = []
    m.quickSetLevel("system.brightness", 80)
    m.quickStep("system.brightness", by: -1)
    check(system.changes == [.brightness(0.8), .brightness(0.74)] && m.quickControl("system.brightness")?.value == "74%",
          "a drag writes the level it reached; a step button moves it a sixteenth, as the keys do")
    m.quickSetLevel("system.brightness", 250); m.quickStep("system.brightness", by: 1)
    check(system.changes.suffix(1) == [.brightness(1)] && system.changes.count == 3, "past the end is the end, and a step at the end writes nothing")

    // The display size changes only by the confirming tap: its step buttons choose in the panel and write nothing.
    system.changes = []
    m.quickStep("system.display-size", by: 1); m.quickStep("system.display-size", by: -1)
    check(m.quickControl("system.display-size")?.confirmed == true && system.changes.isEmpty
          && m.quickControl("system.display-size")?.value == "1440 × 960", "a press of a display-size step button switches no mode")
    m.quickSetLevel("system.display-size", 4)
    check(system.changes == [.displaySize(DisplaySize(1680, 1120))] && m.quickControl("system.display-size")?.value == "1680 × 1120",
          "the confirmed size is asked for once")

    // The battery settings go to aced, as one action with only the sources that change.
    system.changes = []
    m.quickSelect("system.low-power", SystemControl.always)
    check(performs() == [Request(op: .perform, id: ActionCatalog.powerSetting, arguments: ["setting": "low-power", "adapter": "1"])]
          && m.quickControl("system.low-power")?.value == "Always", "Always from On Battery writes the adapter's value alone, and shows at once")
    system.state.lowPower = [.battery: true, .adapter: true]        // pmset did it
    h.daemon.answer(.success(Reply()))
    check(m.quickControl("system.low-power")?.value == "Always" && m.quickControl("system.low-power")?.note == nil, "aced did it: macOS reads Always")
    m.quickSelect("system.low-power", SystemControl.never)
    check(performs().last == Request(op: .perform, id: ActionCatalog.powerSetting, arguments: ["setting": "low-power", "battery": "0", "adapter": "0"]),
          "Never from Always writes both sources")
    h.daemon.answer(.failure(WireError(.refused, "pmset -b lowpowermode 0 failed (exit 1): no message")))
    let refused = m.quickControl("system.low-power")
    check(refused?.value == "Always" && refused?.problem == true && refused?.note?.contains("pmset -b lowpowermode 0 failed") == true,
          "aced could not: the control is back at what macOS holds, with aced's reason")
    m.quickSetOn("system.dim-on-battery", false)
    check(performs().last == Request(op: .perform, id: ActionCatalog.powerSetting, arguments: ["setting": "dim-on-battery", "battery": "0"]),
          "dim on battery is the same action")
    check(system.changes.isEmpty, "none of the battery settings is written by the app itself")
    let before = performs().count
    m.quickSelect("system.low-power", "sometimes"); m.quickSelect("system.low-power", SystemControl.always)
    check(performs().count == before, "an unknown choice, and the choice in force, send nothing")
    h.daemon.close()
    m.quickSelect("system.low-power", SystemControl.never); m.quickSetOn("system.dim-on-battery", true)
    check(h.daemon.requests.filter { $0.op == .perform }.count == before, "without aced the battery settings send nothing")
}

/// Speaker safety and the panel's first rule: macOS is asked for a change only by the user's own tap,
/// drag or step. A launch, the readings, the redraws and macOS's own change reports ask for none, and a level
/// macOS gives no reading for cannot be stepped into one.
func testSystemWritesNothingUnasked() {
    let (h, system) = systemModel()
    let m = h.model
    func draw() {
        for module in m.quickModules {
            _ = module.rows; _ = module.notes
            for c in module.controls { _ = m.quickControl(c.id) }
        }
    }
    draw()
    for _ in 0..<3 { m.refreshSystem(); draw() }
    system.state.volume = 0.9; system.state.muted = true; system.state.brightness = 0.1      // the keys, or Control Center
    system.onChange?()
    draw()
    NotificationCenter.default.post(name: Notification.Name.NSProcessInfoPowerStateDidChange, object: nil)
    check(m.quickControl("system.volume")?.value == "90%" && m.quickControl("system.mute")?.form == .toggle(on: true)
          && m.quickControl("system.brightness")?.value == "10%", "the panel follows what macOS reports")
    check(system.changes.isEmpty && system.reads >= 5 && !h.daemon.requests.contains { $0.op == .perform || $0.op == .set },
          "the readings, the redraws and macOS's reports write nothing: no volume, no mute, no brightness")

    // A slider touched and released where it stands, and a switch tapped to the state it has.
    m.quickSetLevel("system.volume", 90); m.quickSetOn("system.mute", true)
    check(system.changes.isEmpty, "a level released where it stands and a switch already there write nothing")

    // A device with no volume to set: no control, and nothing to step.
    system.state.volume = nil; system.state.muted = nil
    m.refreshSystem()
    m.quickStep("system.volume", by: 1); m.quickSetLevel("system.volume", 100); m.quickSetOn("system.mute", false)
    check(m.quickControl("system.volume") == nil && m.quickModules.first { $0.id == "sound" } == nil && system.changes.isEmpty,
          "no reading: no volume control, and no way to write one")

    // The user's own move is the one write.
    system.state.volume = 0.3; system.state.muted = false
    m.refreshSystem()
    m.quickStep("system.volume", by: 1)
    check(system.changes == [.volume(0.36)], "one step writes one volume")

    // A model with no macOS behind it has no system control and reads nothing.
    let plain = quickModel()
    plain.model.refreshSystem()
    plain.model.quickSetLevel("system.volume", 50)
    check(plain.model.quickControl("system.volume") == nil, "no backend: no system controls")
}

/// A reading asked for before the user's latest change must not draw the control back when it arrives after it.
func testSystemLateReadings() {
    let (h, system) = systemModel()
    let m = h.model
    system.hold = true
    m.refreshSystem()                                   // waits: the reading from before the drag, 62%
    m.quickSetLevel("system.brightness", 70)            // waits: the reading after the drag's first step
    m.quickSetLevel("system.brightness", 80)            // waits: the reading after its last step
    check(m.quickControl("system.brightness")?.value == "80%", "the drag shows at once")
    let arrivals = [system.held[2], system.held[0], system.held[1]]     // the older two arrive last
    system.held = []
    arrivals.forEach { $0() }
    check(m.quickControl("system.brightness")?.value == "80%", "readings asked for before the last change are dropped, in any order")
    system.hold = false
    m.refreshSystem()
    check(m.quickControl("system.brightness")?.value == "80%" && system.changes.count == 2, "and the next reading agrees: macOS holds 80%")
    // macOS changed it afterwards (the brightness keys): that reading is newer than any change here.
    system.state.brightness = 0.25
    system.onChange?()
    check(m.quickControl("system.brightness")?.value == "25%", "a later change made elsewhere is followed")
}

/// A finger on a level: only a touch on the thumb moves it, and by the distance travelled.
func testLevelDrag() {
    // Volume at 40% on a 200-point track with a 30-point thumb: the thumb's centre is at 83 points.
    let scale = SystemControl.percent
    func grabs(_ x: Double) -> Bool { scale.grabs(at: x, value: 40, width: 200, thumb: 30, reach: 22) }
    check(grabs(83) && grabs(62) && grabs(104), "a touch on the thumb, or within a finger's reach of it, holds it")
    check(!grabs(190) && !grabs(10) && !grabs(130), "a touch elsewhere on the capsule holds nothing: the level stays where it is")
    check(scale.dragged(from: 40, moved: 0, width: 200, thumb: 30) == 40, "a held thumb that has not moved is the same level")
    check(scale.dragged(from: 40, moved: 17, width: 200, thumb: 30) == 50 && scale.dragged(from: 40, moved: -34, width: 200, thumb: 30) == 20,
          "the level follows the distance the finger travelled, not where it is")
    check(scale.dragged(from: 40, moved: 900, width: 200, thumb: 30) == 100 && scale.dragged(from: 40, moved: -900, width: 200, thumb: 30) == 0,
          "past an end is the end")
}

func testDisplaySizePlan() {
    // A panel's list as the plan reads it: each HiDPI size at 60 Hz, 120 Hz and the 120 Hz variable-refresh twin;
    // 1760 points without a twin; the native size at 1x; a mode macOS does not offer for the desktop.
    func hi(_ w: Int, _ h: Int, _ hz: Double, twin: Bool = false, usable: Bool = true) -> PanelMode {
        PanelMode(width: w, height: h, pixelWidth: 2 * w, pixelHeight: 2 * h, hz: hz, usable: usable, twin: twin)
    }
    var modes: [PanelMode] = []
    for (w, h) in [(1680, 1120), (1280, 853), (1440, 960)] {
        modes += [hi(w, h, 60), hi(w, h, 120), hi(w, h, 120, twin: true)]
    }
    modes += [hi(1760, 1173, 59.98), hi(1760, 1173, 120),
              PanelMode(width: 2880, height: 1920, pixelWidth: 2880, pixelHeight: 1920, hz: 120),
              hi(2048, 1366, 120, usable: false), hi(1600, 1067, 60)]
    let sizes = DisplaySizePlan.sizes(modes)
    check(sizes == [DisplaySize(1280, 853), DisplaySize(1440, 960), DisplaySize(1600, 1067), DisplaySize(1680, 1120), DisplaySize(1760, 1173)],
          "the HiDPI sizes, each once, smallest first; no 1x mode and no unusable one")
    func pick(_ w: Int, _ h: Int, from current: PanelMode) -> PanelMode? {
        DisplaySizePlan.mode(for: DisplaySize(w, h), current: current, modes: modes).map { modes[$0] }
    }
    let promotion = hi(1440, 960, 120, twin: true), fixed120 = hi(1440, 960, 120), fixed60 = hi(1440, 960, 60)
    check(pick(1680, 1120, from: promotion) == hi(1680, 1120, 120, twin: true), "ProMotion stays ProMotion at the new size")
    check(pick(1680, 1120, from: fixed120) == hi(1680, 1120, 120) && pick(1280, 853, from: fixed60) == hi(1280, 853, 60),
          "a fixed rate stays that fixed rate")
    check(pick(1760, 1173, from: promotion) == hi(1760, 1173, 120), "a size with no twin gets its fixed mode at the same rate")
    check(pick(1760, 1173, from: fixed60) == hi(1760, 1173, 59.98), "59.98 Hz is the 60 Hz mode")
    check(pick(1600, 1067, from: promotion) == hi(1600, 1067, 60), "a size without the rate gets its fastest mode")
    check(pick(2048, 1366, from: promotion) == nil && pick(2880, 1920, from: promotion) == nil && pick(1024, 768, from: promotion) == nil,
          "an unusable size, a 1x size and a size no mode has are not configured")

    // A panel with no HiDPI mode offers its plain sizes.
    let plain = [PanelMode(width: 1920, height: 1080, pixelWidth: 1920, pixelHeight: 1080, hz: 60),
                 PanelMode(width: 1280, height: 720, pixelWidth: 1280, pixelHeight: 720, hz: 60)]
    check(DisplaySizePlan.sizes(plain) == [DisplaySize(1280, 720), DisplaySize(1920, 1080)]
          && DisplaySizePlan.mode(for: DisplaySize(1280, 720), current: plain[0], modes: plain) == 1, "without HiDPI modes the 1x sizes are the sizes")
    check(PanelMode.isTwin(ioModeID: 0x3000_0001) && !PanelMode.isTwin(ioModeID: 0x2000_0001) && !PanelMode.isTwin(ioModeID: 0x1000_0001),
          "the twin bit counts only inside the kext's ID range")

    // Example panel modes with synthetic IDs. IOKit
    // mode ID, points, rate (all HiDPI). The first three are the kext's listed modes (0x30000002 the twin of
    // 0x20000002); the scaled sizes carry CoreDisplay's IDs, three each: from 60 Hz, from fixed 120 Hz, from the twin.
    let listed: [(id: UInt32, width: Int, height: Int, hz: Double)] = [
        (0x20000001, 1440, 960, 60), (0x20000002, 1440, 960, 120), (0x30000002, 1440, 960, 120),
        (0x80004004, 1680, 1120, 60), (0x80004011, 1680, 1120, 120), (0x8000401e, 1680, 1120, 120),
        (0x80004005, 1760, 1173, 60), (0x80004012, 1760, 1173, 120), (0x8000401f, 1760, 1173, 120),
    ]
    // WindowServer's variable-refresh flag by ID, as BuiltInDisplay.variableModes returns it: the twin and the modes derived from it.
    let variable = Dictionary(uniqueKeysWithValues: listed.map {
        (Int32(bitPattern: $0.id), [0x30000002, 0x8000401e, 0x8000401f].contains($0.id))
    })
    func surface(_ flags: [Int32: Bool]?) -> [PanelMode] {
        listed.map { PanelMode(width: $0.width, height: $0.height, pixelWidth: 2 * $0.width, pixelHeight: 2 * $0.height, hz: $0.hz,
                               twin: PanelMode.isTwin(ioModeID: Int32(bitPattern: $0.id), variable: flags)) }
    }
    func index(_ id: UInt32) -> Int { listed.firstIndex { $0.id == id }! }
    func configured(_ w: Int, _ h: Int, from id: UInt32, _ flags: [Int32: Bool]?) -> Int? {
        let all = surface(flags)
        return DisplaySizePlan.mode(for: DisplaySize(w, h), current: all[index(id)], modes: all)
    }
    check(configured(1680, 1120, from: 0x8000401f, variable) == index(0x8000401e)
          && configured(1760, 1173, from: 0x30000002, variable) == index(0x8000401f)
          && configured(1440, 960, from: 0x8000401e, variable) == index(0x30000002),
          "on ProMotion the stored mode of the new size is its twin-derived one, between scaled sizes and to and from the native size")
    check(configured(1680, 1120, from: 0x80004012, variable) == index(0x80004011)
          && configured(1760, 1173, from: 0x20000002, variable) == index(0x80004012)
          && configured(1760, 1173, from: 0x80004004, variable) == index(0x80004005),
          "fixed 120 Hz and 60 Hz keep their fixed-derived modes")
    check(!PanelMode.isTwin(ioModeID: Int32(bitPattern: 0x8000401f), variable: nil) && PanelMode.isTwin(ioModeID: 0x30000002, variable: [:])
          && configured(1760, 1173, from: 0x30000002, nil) == index(0x80004012),
          "without the flags only the kext's twin is known: a scaled size gets its first 120 Hz mode, the fixed one")
}

func runSystemControlsTests() {
    testSystemControlsByReading()
    testSystemWrites()
    testLockTimeControl()
    testSystemWritesNothingUnasked()
    testSystemLateReadings()
    testLevelDrag()
    testDisplaySizePlan()
}

/// the Lock Screen control: its place, the preset macOS's values amount to, the one aced action a tap sends, and
/// what a refusal leaves.
func testLockTimeControl() {
    var mac = FakeSystem.surface()
    // Example profile: display off after 5 min on battery and 10 on the adapter,
    // no password after display sleep, no screen saver time set.
    mac.lockTime = LockTime.Reading(displaySleep: [.battery: 5, .adapter: 10], gracePeriod: LockTime.passwordOff, screenSaverIdle: nil)
    let (h, system) = systemModel(mac)
    let m = h.model
    func performs() -> [Request] { h.daemon.requests.filter { $0.op == .perform } }
    let power = m.quickModules.first { $0.id == "power" }
    check(power?.controls.map { $0.id }.prefix(3) == ["system.low-power", "system.dim-on-battery", "system.lock-time"],
          "the Lock Screen control sits with the other power settings macOS keeps")
    if case .segments(let segments, let chosen)? = m.quickControl("system.lock-time")?.form {
        check(segments.map { $0.title } == ["2 min", "5 min", "15 min", "Never"] && chosen == "0"
              && m.quickControl("system.lock-time")?.value == "Never locks",
              "the four presets; with no password the Mac never locks, and Never is what it shows")
    } else { check(false, "the Lock Screen control is a capsule") }

    m.quickSelect("system.lock-time", "5")
    check(performs() == [Request(op: .perform, id: ActionCatalog.lockTime, arguments: ["minutes": "5"])]
          && m.quickControl("system.lock-time")?.value == "Locks after 5 min", "5 min is one aced action, shown at once")
    system.state.lockTime = LockTime.Reading(displaySleep: [.battery: 5, .adapter: 5], gracePeriod: 0, screenSaverIdle: 0)
    h.daemon.answer(.success(Reply()))
    if case .segments(_, let chosen)? = m.quickControl("system.lock-time")?.form {
        check(chosen == "5" && m.quickControl("system.lock-time")?.note == nil, "aced did it: macOS reads 5 min")
    } else { check(false, "the Lock Screen control is a capsule") }

    m.quickSelect("system.lock-time", "15")
    h.daemon.answer(.failure(WireError(.refused, "pmset -a displaysleep 15 failed (exit 1): no message")))
    let refused = m.quickControl("system.lock-time")
    check(refused?.value == "Locks after 5 min" && refused?.problem == true && refused?.note?.contains("displaysleep 15") == true,
          "aced could not: the control is back at what macOS holds, with aced's reason")
    let before = performs().count
    m.quickSelect("system.lock-time", "10"); m.quickSelect("system.lock-time", "never")
    check(performs().count == before && system.changes.isEmpty, "no preset, no request; the app itself writes none of it")

    // Missing adapter reading or unknown power source does not claim Never locks while battery sleep is finite.
    system.state.lockTime = LockTime.Reading(displaySleep: [.battery: 5], gracePeriod: 0, screenSaverIdle: 0)
    m.refreshSystem()
    check(m.quickControl("system.lock-time")?.value == "Lock time unknown",
          "missing adapter display-sleep reading with unknown battery status reports Lock time unknown")
    h.daemon.emit(StatusReport(collected: 100, interval: 2, items: [
        StatusItem(id: StatusIDs.batteryState, group: .battery, title: "State", text: "charging", source: "SAM", sampled: 100),
    ]))
    check(m.quickControl("system.lock-time")?.value == "Lock time unknown",
          "on adapter with missing adapter display-sleep reading still reports Lock time unknown instead of Never locks")
    h.daemon.emit(StatusReport(collected: 102, interval: 2, items: [
        StatusItem(id: StatusIDs.batteryState, group: .battery, title: "State", text: "on battery", source: "SAM", sampled: 102),
    ]))
    check(m.quickControl("system.lock-time")?.value == "Locks after 5 min",
          "on battery with battery display-sleep present reports finite lock time")

    h.daemon.close()
    check(m.quickControl("system.lock-time")?.enabled == false, "without aced the control is off")
}
