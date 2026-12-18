// SPDX-License-Identifier: BSD-3-Clause
// macOS behind the quick panel's system controls (#1049): LiveSystemControls is the
// SystemControlling the app gives AppModel (AceApp.swift). Each control goes through the
// interface macOS itself uses for the setting, in the login session, as the console user:
//  - brightness: DisplayServices (DisplayServicesGetBrightness / SetBrightness on the built-in
//    display), the level System Settings and the brightness keys show;
//  - display size: CoreGraphics' mode list of the built-in display and a permanent display
//    configuration, as picking a size in System Settings > Displays;
//  - Night Shift and True Tone: CoreBrightness's CBBlueLightClient and CBAdaptationClient;
//  - volume and mute: CoreAudio's default output device;
//  - Bluetooth: IOBluetooth's controller power preference in a short-lived `--bluetooth-power`
//    child process, behind macOS's Bluetooth permission, so the resident agent holds no bluetoothd XPC client;
//  - Stage Manager: com.apple.WindowManager GloballyEnabled;
//  - keyboard backlight: CoreBrightness's KeyboardBrightnessClient;
//  - Low Power Mode and dimming on battery: read from IOPMCopyPMPreferences. Only root may
//    write them, so the write is aced's (ActionCatalog.powerSetting), not this file's;
//  - the lock time: display sleep from IOPMCopyPMPreferences, the screen saver's ByHost
//    com.apple.screensaver idleTime, and the keybag's grace period from MobileKeyBag's
//    MKBDeviceGetGracePeriod, which answers the console user without a password. aced writes
//    all three (ActionCatalog.lockTime).
// The private interfaces have no headers in the SDK, so they are looked up at run time
// (dlopen, dlsym, the Objective-C runtime). One that is missing, or that says the Mac has no
// such feature, leaves its reading nil and the panel draws no control for it.
// Nothing here remembers a value or writes one on its own: a write happens only inside
// apply(), which the model calls for a change the user made.
import AppKit
import CoreAudio
import CoreBluetooth
import CoreGraphics
import Foundation

/// A C function of a private framework, or nil when this macOS has none of that name.
private func function<T>(_ handle: UnsafeMutableRawPointer?, _ name: String, as type: T.Type) -> T? {
    guard let handle, let address = dlsym(handle, name) else { return nil }
    return unsafeBitCast(address, to: type)
}

/// An Objective-C method's implementation as a C function, or nil when the class has no such method.
/// `type` must be the method's C signature (receiver, selector, arguments): nothing checks it.
private func method<T>(_ cls: AnyClass, _ name: String, ofClass: Bool = false, as type: T.Type) -> (call: T, selector: Selector)? {
    let selector = NSSelectorFromString(name)
    guard let m = ofClass ? class_getClassMethod(cls, selector) : class_getInstanceMethod(cls, selector) else { return nil }
    return (unsafeBitCast(method_getImplementation(m), to: type), selector)
}

private typealias Getter = @convention(c) (AnyObject, Selector) -> ObjCBool
private typealias Setter = @convention(c) (AnyObject, Selector, ObjCBool) -> ObjCBool

/// A class of CoreBrightness, or nil when this macOS has none of that name. The framework is loaded here,
/// before the name is looked up: the app links nothing that brings CoreBrightness in.
private func coreBrightnessClass(_ name: String) -> NSObject.Type? {
    guard dlopen("/System/Library/PrivateFrameworks/CoreBrightness.framework/CoreBrightness", RTLD_LAZY) != nil else { return nil }
    return NSClassFromString(name) as? NSObject.Type
}

/// The built-in display: its brightness, its sizes and the mode it runs.
private struct BuiltInDisplay {
    // DisplayServices (macOS 26 SDK DisplayServices.tbd exports all three). Get and Set return 0 on success;
    // the level is 0 to 1 of the range the display's driver publishes (on the Surface BigSurfBacklight's
    // IODisplay brightness parameter, drivers/Display/BacklightParameters.cpp).
    private typealias Get = @convention(c) (CGDirectDisplayID, UnsafeMutablePointer<Float>) -> Int32
    private typealias Set = @convention(c) (CGDirectDisplayID, Float) -> Int32
    private typealias Can = @convention(c) (CGDirectDisplayID) -> UInt8
    private let get: Get?, set: Set?, can: Can?
    // SkyLight's mode list of a display (the macOS 26 SDK's SkyLight.tbd exports all three; each but
    // isVRR returns a CGError, 0 on success). A mode number is an index in WindowServer's list.
    //   SLSGetNumberOfDisplayModes(display, &count)
    //   SLSGetDisplayModeDescriptionOfLength(display, mode number, &record, length): the mode's
    //     CGSDisplayModeDescription, 0xd4 bytes, whose UInt32 at 0xc4 is the IOKit mode ID that
    //     CGDisplayModeGetIODisplayModeID returns (SkyLight 25G241 CGSCreateModeDictFromDescription).
    //   SLSIsDisplayModeVRR(display, mode number): WindowServer's variable-refresh flag of the mode.
    // The touch agent reads the same three (userspace/BigSurfTouch/PanelRefresh.swift, which says
    // where CoreDisplay takes the flag from).
    private typealias ModeCount = @convention(c) (CGDirectDisplayID, UnsafeMutablePointer<Int32>) -> Int32
    private typealias ModeDescription = @convention(c) (CGDirectDisplayID, Int32, UnsafeMutableRawPointer, Int32) -> Int32
    private typealias ModeIsVRR = @convention(c) (CGDirectDisplayID, Int32) -> Bool
    private static let descriptionLength = 0xd4, descriptionModeID = 0xc4
    private let modeCount: ModeCount?, modeDescription: ModeDescription?, modeIsVRR: ModeIsVRR?

    init() {
        let services = dlopen("/System/Library/PrivateFrameworks/DisplayServices.framework/DisplayServices", RTLD_LAZY)
        get = function(services, "DisplayServicesGetBrightness", as: Get.self)
        set = function(services, "DisplayServicesSetBrightness", as: Set.self)
        can = function(services, "DisplayServicesCanChangeBrightness", as: Can.self)
        let skyLight = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY)
        modeCount = function(skyLight, "SLSGetNumberOfDisplayModes", as: ModeCount.self)
        modeDescription = function(skyLight, "SLSGetDisplayModeDescriptionOfLength", as: ModeDescription.self)
        modeIsVRR = function(skyLight, "SLSIsDisplayModeVRR", as: ModeIsVRR.self)
    }

    static func id() -> CGDirectDisplayID? {
        var ids = [CGDirectDisplayID](repeating: 0, count: 16), n: UInt32 = 0
        guard CGGetOnlineDisplayList(16, &ids, &n) == .success else { return nil }
        return ids.prefix(Int(n)).first { CGDisplayIsBuiltin($0) != 0 }
    }

    var brightness: Double? {
        guard let id = Self.id(), let get, set != nil, let can, can(id) != 0 else { return nil }
        var level: Float = 0
        guard get(id, &level) == 0, level.isFinite else { return nil }
        return Double(min(1, max(0, level)))
    }

    func setBrightness(_ part: Double) {
        guard let id = Self.id(), let set else { return }
        _ = set(id, Float(min(1, max(0, part))))
    }

    /// WindowServer's variable-refresh flag of every mode of display `id`, by IOKit mode ID; nil when
    /// this macOS lacks one of the calls or the list cannot be counted. Mode numbers that share an
    /// IOKit mode (its depths and densities) share its flag.
    func variableModes(_ id: CGDirectDisplayID) -> [Int32: Bool]? {
        guard let modeCount, let modeDescription, let modeIsVRR else { return nil }
        var count: Int32 = 0
        guard modeCount(id, &count) == 0, count > 0 else { return nil }
        var flags: [Int32: Bool] = [:]
        var record = [UInt8](repeating: 0, count: Self.descriptionLength)
        for number in 0..<count {
            guard modeDescription(id, number, &record, Int32(Self.descriptionLength)) == 0 else { continue }
            let modeID = record.withUnsafeBytes { $0.loadUnaligned(fromByteOffset: Self.descriptionModeID, as: Int32.self) }
            flags[modeID] = modeIsVRR(id, number)
        }
        // A list rebuilt mid-loop could pair one list's mode ID with another's flag (PanelRefresh.swift).
        var after: Int32 = 0
        guard modeCount(id, &after) == 0, after == count else { return nil }
        return flags
    }

    static func mode(_ m: CGDisplayMode, _ variable: [Int32: Bool]?) -> PanelMode {
        PanelMode(width: m.width, height: m.height, pixelWidth: m.pixelWidth, pixelHeight: m.pixelHeight, hz: m.refreshRate,
                  usable: m.isUsableForDesktopGUI(), twin: PanelMode.isTwin(ioModeID: m.ioDisplayModeID, variable: variable))
    }

    /// The mode the display runs and every mode it lists, HiDPI ones included (the option adds the modes
    /// CoreGraphics otherwise folds into their 1x namesakes), as the touch agent's PanelRefresh reads them.
    static func modes(_ id: CGDirectDisplayID) -> (current: CGDisplayMode, all: [CGDisplayMode])? {
        guard let current = CGDisplayCopyDisplayMode(id) else { return nil }
        let options = [kCGDisplayShowDuplicateLowResolutionModes: kCFBooleanTrue] as CFDictionary
        return (current, (CGDisplayCopyAllDisplayModes(id, options) as? [CGDisplayMode]) ?? [])
    }

    var sizes: (all: [DisplaySize], current: DisplaySize?) {
        guard let id = Self.id(), let m = Self.modes(id) else { return ([], nil) }
        // Sizes do not depend on which modes are twins, so the flags are not read here.
        let all = DisplaySizePlan.sizes(m.all.map { Self.mode($0, nil) }), now = Self.mode(m.current, nil).size
        return (all, all.contains(now) ? now : nil)
    }

    /// Configures the mode DisplaySizePlan picks for `size`. Permanently, as System Settings does, so the
    /// size is macOS's stored one for the display (it outlives the login, and CoreDisplay hands the
    /// framebuffer the startup mode); a session configuration would leave System Settings holding another size.
    /// The stored mode is therefore the one the panel starts every later login in, so on ProMotion it has to
    /// be the new size's twin-derived mode: variableModes tells it from the fixed 120 Hz mode of that size.
    func setSize(_ size: DisplaySize) {
        guard let id = Self.id(), let m = Self.modes(id) else { return }
        let variable = variableModes(id)
        guard let index = DisplaySizePlan.mode(for: size, current: Self.mode(m.current, variable),
                                               modes: m.all.map { Self.mode($0, variable) }) else { return }
        var config: CGDisplayConfigRef?
        guard CGBeginDisplayConfiguration(&config) == .success, let config else { return }
        guard CGConfigureDisplayWithDisplayMode(config, id, m.all[index], nil) == .success else {
            CGCancelDisplayConfiguration(config)
            return
        }
        CGCompleteDisplayConfiguration(config, .permanently)
    }
}

/// Night Shift: CBBlueLightClient (CoreBrightness, macOS 26 SDK CoreBrightness.tbd; tools/nightshift
/// drives the same class on the Surface).
private struct NightShift {
    private let client: NSObject

    init?() {
        guard let cls = coreBrightnessClass("CBBlueLightClient"),
              let supports = method(cls, "supportsBlueLightReduction", ofClass: true, as: Getter.self),
              supports.call(cls as AnyObject, supports.selector).boolValue else { return nil }
        client = cls.init()
    }

    /// The switch (`enabled`), not whether the display is warm right now (`active`, which a schedule moves).
    var enabled: Bool? {
        // getBlueLightStatus: fills a record that starts BOOL active, BOOL enabled (type encoding
        // {?=BBBi{?={?=ii}{?=ii}}QB}, 40 bytes on macOS 26 and 27). The buffer is larger and zeroed, so a
        // longer record of another macOS is harmless.
        typealias Status = @convention(c) (AnyObject, Selector, UnsafeMutableRawPointer) -> ObjCBool
        guard let status = method(type(of: client), "getBlueLightStatus:", as: Status.self) else { return nil }
        let record = UnsafeMutableRawPointer.allocate(byteCount: 128, alignment: 8)
        defer { record.deallocate() }
        record.initializeMemory(as: UInt8.self, repeating: 0, count: 128)
        guard status.call(client, status.selector, record).boolValue else { return nil }
        return record.load(fromByteOffset: 1, as: UInt8.self) != 0
    }

    func set(_ on: Bool) {
        guard let set = method(type(of: client), "setEnabled:", as: Setter.self) else { return }
        _ = set.call(client, set.selector, ObjCBool(on))
    }
}

/// True Tone: CBAdaptationClient (CoreBrightness). Present only where corebrightnessd says the display and
/// its ambient colour sensor support it.
private struct TrueTone {
    private let client: NSObject

    init?() {
        guard let cls = coreBrightnessClass("CBAdaptationClient") else { return nil }
        client = cls.init()
        guard flag("supported") == true, flag("available") == true else { return nil }
    }

    private func flag(_ name: String) -> Bool? {
        method(type(of: client), name, as: Getter.self).map { $0.call(client, $0.selector).boolValue }
    }

    var enabled: Bool? { flag("getEnabled") }

    func set(_ on: Bool) {
        guard let set = method(type(of: client), "setEnabled:", as: Setter.self) else { return }
        _ = set.call(client, set.selector, ObjCBool(on))
    }
}

/// The keyboard backlight: KeyboardBrightnessClient (CoreBrightness), which lists the keyboards whose HID
/// service publishes a backlight. With none listed there is no reading.
private struct KeyboardBacklight {
    private let client: NSObject
    private typealias Level = @convention(c) (AnyObject, Selector, UInt64) -> Float
    private typealias SetLevel = @convention(c) (AnyObject, Selector, Float, UInt64) -> ObjCBool
    private typealias BuiltIn = @convention(c) (AnyObject, Selector, UInt64) -> ObjCBool

    init?() {
        guard let cls = coreBrightnessClass("KeyboardBrightnessClient") else { return nil }
        client = cls.init()
    }

    /// The built-in backlit keyboard, else the first one.
    private var keyboard: UInt64? {
        let list = NSSelectorFromString("copyKeyboardBacklightIDs")
        guard client.responds(to: list), let ids = client.perform(list)?.takeRetainedValue() as? [NSNumber], !ids.isEmpty else { return nil }
        let builtIn = method(type(of: client), "isKeyboardBuiltIn:", as: BuiltIn.self)
        let own = ids.first { id in builtIn.map { $0.call(client, $0.selector, id.uint64Value).boolValue } ?? false }
        return (own ?? ids[0]).uint64Value
    }

    var level: Double? {
        guard let keyboard, let get = method(type(of: client), "brightnessForKeyboard:", as: Level.self),
              method(type(of: client), "setBrightness:forKeyboard:", as: SetLevel.self) != nil else { return nil }
        let level = get.call(client, get.selector, keyboard)
        return level.isFinite ? Double(min(1, max(0, level))) : nil
    }

    func set(_ part: Double) {
        guard let keyboard, let set = method(type(of: client), "setBrightness:forKeyboard:", as: SetLevel.self) else { return }
        _ = set.call(client, set.selector, Float(min(1, max(0, part))), keyboard)
    }
}

/// The default output device's volume and mute, and a call when either, or the device, changes.
/// Speaker safety: the only writes are setVolume and setMuted, each for a change the user made on the
/// panel. There is no default level and nothing is written at launch, on a new device or on a reading.
/// The driver's own ceiling and gain (BigSurfAudio) are not reachable from here and are left alone.
private final class OutputSound {
    /// kAudioHardwareServiceDeviceProperty_VirtualMainVolume ('vmvc', AudioToolbox AudioHardwareService.h):
    /// the one volume the system's slider and volume keys move, whether the device has a main control or
    /// one per channel. The HAL serves it through AudioObjectGetPropertyData.
    private static let virtualMainVolume: AudioObjectPropertySelector = 0x766D_7663
    private static func address(_ selector: AudioObjectPropertySelector, _ scope: AudioObjectPropertyScope) -> AudioObjectPropertyAddress {
        AudioObjectPropertyAddress(mSelector: selector, mScope: scope, mElement: kAudioObjectPropertyElementMain)
    }
    private static let defaultDevice = address(kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal)
    private static let volume = address(virtualMainVolume, kAudioObjectPropertyScopeOutput)
    private static let mute = address(kAudioDevicePropertyMute, kAudioObjectPropertyScopeOutput)

    private let queue: DispatchQueue
    private let changed: () -> Void
    /// The device whose volume and mute are listened to; only touched on `queue`.
    private var watched = AudioObjectID(kAudioObjectUnknown)
    private var listener: AudioObjectPropertyListenerBlock?

    /// `changed` is called on `queue`, where every other method of this class must run too.
    init(queue: DispatchQueue, changed: @escaping () -> Void) {
        self.queue = queue; self.changed = changed
    }

    private var device: AudioObjectID? {
        var id = AudioObjectID(kAudioObjectUnknown), size = UInt32(MemoryLayout<AudioObjectID>.size), address = Self.defaultDevice
        guard AudioObjectGetPropertyData(AudioObjectID(kAudioObjectSystemObject), &address, 0, nil, &size, &id) == noErr,
              id != kAudioObjectUnknown else { return nil }
        return id
    }

    private func settable(_ device: AudioObjectID, _ address: AudioObjectPropertyAddress) -> Bool {
        var address = address, can: DarwinBoolean = false
        return AudioObjectHasProperty(device, &address) && AudioObjectIsPropertySettable(device, &address, &can) == noErr && can.boolValue
    }

    var volume: Double? {
        guard let device, settable(device, Self.volume) else { return nil }
        var level: Float32 = 0, size = UInt32(MemoryLayout<Float32>.size), address = Self.volume
        guard AudioObjectGetPropertyData(device, &address, 0, nil, &size, &level) == noErr, level.isFinite else { return nil }
        return Double(min(1, max(0, level)))
    }

    var muted: Bool? {
        guard let device, settable(device, Self.mute) else { return nil }
        var on: UInt32 = 0, size = UInt32(MemoryLayout<UInt32>.size), address = Self.mute
        guard AudioObjectGetPropertyData(device, &address, 0, nil, &size, &on) == noErr else { return nil }
        return on != 0
    }

    func setVolume(_ part: Double) {
        guard let device, settable(device, Self.volume) else { return }
        var level = Float32(min(1, max(0, part))), address = Self.volume
        AudioObjectSetPropertyData(device, &address, 0, nil, UInt32(MemoryLayout<Float32>.size), &level)
    }

    func setMuted(_ on: Bool) {
        guard let device, settable(device, Self.mute) else { return }
        var value: UInt32 = on ? 1 : 0, address = Self.mute
        AudioObjectSetPropertyData(device, &address, 0, nil, UInt32(MemoryLayout<UInt32>.size), &value)
    }

    /// Listens for a new default device (once) and for the current device's volume and mute, moving the
    /// latter two when the device changed. Called at each reading, so a device that came later is covered.
    func watch() {
        if listener == nil {
            let block: AudioObjectPropertyListenerBlock = { [weak self] _, _ in self?.watch(); self?.changed() }
            listener = block
            var address = Self.defaultDevice
            AudioObjectAddPropertyListenerBlock(AudioObjectID(kAudioObjectSystemObject), &address, queue, block)
        }
        let now = device ?? AudioObjectID(kAudioObjectUnknown)
        guard now != watched, let listener else { return }
        for var address in [Self.volume, Self.mute] {
            if watched != kAudioObjectUnknown { AudioObjectRemovePropertyListenerBlock(watched, &address, queue, listener) }
            if now != kAudioObjectUnknown { AudioObjectAddPropertyListenerBlock(now, &address, queue, listener) }
        }
        watched = now
    }
}

/// Short-lived `--bluetooth-power get|on|off` helper entry point run from `AceApp.init()`.
/// Querying `CBCentralManager.authorization` and `IOBluetoothPreferenceGetControllerPowerState` inside
/// a long-lived process registers an `IOBluetoothCoreBluetoothCoordinator` XPC client with `bluetoothd`
/// that wakes the process on BLE peer events during dark standby (#1041). Running the check inside a
/// short-lived child of the same signed app bundle (`org.bigsurf.ace`, satisfying `kTCCServiceBluetoothAlways`
/// in `tools/provision.py` `ace_script`) tears down that XPC session immediately on exit.
enum BluetoothPowerHelper {
    private typealias Get = @convention(c) () -> Int32
    private typealias Set = @convention(c) (Int32) -> Void

    static func run(mode: String) -> String {
        guard mode == "get" || mode == "on" || mode == "off" else { return "unavailable" }
        guard CBCentralManager.authorization == .allowedAlways else { return "unavailable" }
        let framework = dlopen("/System/Library/Frameworks/IOBluetooth.framework/IOBluetooth", RTLD_LAZY)
        let get = function(framework, "IOBluetoothPreferenceGetControllerPowerState", as: Get.self)
        let set = function(framework, "IOBluetoothPreferenceSetControllerPowerState", as: Set.self)
        let available = function(framework, "IOBluetoothPreferencesAvailable", as: Get.self)
        guard let get, let set, available?() != 0 else { return "unavailable" }
        if mode == "on" || mode == "off" {
            let target = (mode == "on")
            set(target ? 1 : 0)
            // bluetoothd applies controller power asynchronously; poll up to 1.5 s so readback matches.
            for _ in 0..<30 {
                if (get() != 0) == target { break }
                usleep(50_000)
            }
        }
        return get() != 0 ? "1" : "0"
    }
}

/// Out-of-process Bluetooth power client used by `LiveSystemControls` on `LiveSystemControls.queue`
/// so the resident `BigSurfAce` process never loads `IOBluetooth` or opens a `CoreBluetooth` XPC session.
private final class BluetoothPower {
    private static let helperTimeout: TimeInterval = 3.0

    var on: Bool? {
        switch Self.runHelper("get") {
        case "1": return true
        case "0": return false
        default: return nil
        }
    }

    func set(_ on: Bool) {
        _ = Self.runHelper(on ? "on" : "off")
    }

    private static func runHelper(_ mode: String) -> String? {
        guard let executable = Bundle.main.executableURL else { return nil }
        let process = Process()
        process.executableURL = executable
        process.arguments = ["--bluetooth-power", mode]
        let stdoutPipe = Pipe()
        process.standardOutput = stdoutPipe
        process.standardError = FileHandle.nullDevice
        process.standardInput = FileHandle.nullDevice

        let done = DispatchSemaphore(value: 0)
        process.terminationHandler = { _ in done.signal() }
        do {
            try process.run()
        } catch {
            return nil
        }
        if done.wait(timeout: .now() + helperTimeout) == .timedOut {
            process.terminate()
            _ = done.wait(timeout: .now() + 0.5)
            return nil
        }
        guard process.terminationStatus == 0 else { return nil }
        let data = stdoutPipe.fileHandleForReading.readDataToEndOfFile()
        return String(decoding: data, as: UTF8.self).trimmingCharacters(in: .whitespacesAndNewlines)
    }
}

final class LiveSystemControls: SystemControlling {
    /// Set once by AppModel.init, before the first read.
    var onChange: (() -> Void)?

    /// Every reading and change runs here, in order, off the UI thread: several of the calls wait on a
    /// system daemon (corebrightnessd, bluetoothd, WindowServer).
    private let queue = DispatchQueue(label: "org.bigsurf.ace.system-controls", qos: .userInitiated)
    private let lock = NSLock()
    /// Changes asked for and not made yet; guarded by `lock`.
    private var waiting = 0

    // Made at the first reading, on `queue`, and used only there: creating a CoreBrightness client connects
    // to corebrightnessd and waits for it, which the UI thread must not do during launch.
    private lazy var display = BuiltInDisplay()
    private lazy var nightShift = NightShift()
    private lazy var trueTone = TrueTone()
    private lazy var keyboard = KeyboardBacklight()
    private let bluetooth = BluetoothPower()
    private lazy var sound = OutputSound(queue: queue) { [weak self] in self?.onChange?() }
    /// IOPMCopyPMPreferences (IOKit, macOS 26 SDK IOKit.tbd): the power preferences on file, per source.
    private let powerPreferences = function(dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY),
                                            "IOPMCopyPMPreferences", as: (@convention(c) () -> Unmanaged<CFDictionary>?).self)
    /// MKBDeviceGetGracePeriod(NULL) -> {GracePeriod: seconds}, as sysadminctl -screenLock status calls it (25G241).
    private let gracePeriod = function(dlopen("/System/Library/PrivateFrameworks/MobileKeyBag.framework/MobileKeyBag", RTLD_LAZY),
                                       "MKBDeviceGetGracePeriod", as: (@convention(c) (CFDictionary?) -> Unmanaged<CFDictionary>?).self)
    // SkyLight appearance theme entry points (macOS 26 SDK SkyLight.tbd SLSGetAppearanceThemeLegacy /
    // SLSSetAppearanceThemeNotifying) used by Control Center and System Settings > Appearance.
    private let getDarkTheme = function(dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY),
                                        "SLSGetAppearanceThemeLegacy", as: (@convention(c) () -> Bool).self)
    private let setDarkTheme = function(dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY),
                                        "SLSSetAppearanceThemeNotifying", as: (@convention(c) (Bool, Bool) -> Void).self)

    /// On the main thread, once: the object lives as long as the app, which the display callback relies on.
    init() {
        CGDisplayRegisterReconfigurationCallback({ _, flags, me in
            guard !flags.contains(.beginConfigurationFlag), let me else { return }
            Unmanaged<LiveSystemControls>.fromOpaque(me).takeUnretainedValue().onChange?()
        }, Unmanaged.passUnretained(self).toOpaque())
    }

    func read(_ done: @escaping (SystemState) -> Void) {
        queue.async { done(self.reading()) }
    }

    func apply(_ change: SystemChange, _ done: @escaping (SystemState) -> Void) {
        lock.lock(); waiting += 1; lock.unlock()
        queue.async {
            self.make(change)
            self.lock.lock(); self.waiting -= 1; let last = self.waiting == 0; self.lock.unlock()
            // A drag sends a change per step; only the reading after the last one is of use.
            if last { done(self.reading()) }
        }
    }

    /// On `queue`.
    private func make(_ change: SystemChange) {
        switch change {
        case .brightness(let part): display.setBrightness(part)
        case .displaySize(let size): display.setSize(size)
        case .nightShift(let on): nightShift?.set(on)
        case .trueTone(let on): trueTone?.set(on)
        case .darkMode(let on): setDarkTheme?(on, true)
        case .volume(let part): sound.setVolume(part)
        case .mute(let on): sound.setMuted(on)
        case .bluetooth(let on): bluetooth.set(on)
        case .stageManager(let on):
            // The preference WindowManager follows. The touch agent's Stage Manager action
            // (BigSurfTouch/BindingActions.swift toggleStageManager) writes this key only when the user has
            // no shortcut for macOS's own toggle to press.
            let domain = "com.apple.WindowManager" as CFString
            CFPreferencesSetAppValue("GloballyEnabled" as CFString, (on ? kCFBooleanTrue : kCFBooleanFalse) as CFPropertyList, domain)
            CFPreferencesAppSynchronize(domain)
        case .keyboardBacklight(let part): keyboard?.set(part)
        }
    }

    /// On `queue`. Reads only.
    private func reading() -> SystemState {
        var s = SystemState()
        s.brightness = display.brightness
        (s.displaySizes, s.displaySize) = display.sizes
        s.nightShift = nightShift?.enabled
        s.trueTone = trueTone?.enabled
        if setDarkTheme != nil, let getDarkTheme { s.darkMode = getDarkTheme() }
        sound.watch()
        s.volume = sound.volume
        s.muted = sound.muted
        s.bluetooth = bluetooth.on
        let windows = "com.apple.WindowManager" as CFString
        CFPreferencesAppSynchronize(windows)
        s.stageManager = CFPreferencesGetAppBooleanValue("GloballyEnabled" as CFString, windows, nil)
        s.keyboardBacklight = keyboard?.level
        if let preferences = powerPreferences?()?.takeRetainedValue() as? [String: Any] {
            // 0 and 1 are off and on. Any other value is not this switch (a Mac with High Power Mode keeps 2
            // under LowPowerMode, read on macOS 27.0.1), and then there is no reading and no control.
            func value(_ setting: SystemPower.Setting, _ source: SystemPower.Source) -> Bool? {
                let number = (preferences[source.preferenceKey] as? [String: Any])?[setting.preferenceKey] as? NSNumber
                return number.flatMap { $0.intValue == 0 || $0.intValue == 1 ? $0.intValue == 1 : nil }
            }
            for source in SystemPower.Source.allCases { s.lowPower[source] = value(.lowPower, source) }
            s.dimOnBattery = value(.dimOnBattery, .battery)
            var sleep: [SystemPower.Source: Int] = [:]
            for source in SystemPower.Source.allCases {
                // refs/powermanagement pmset/pmset.m parseArgs (ARG_DISPLAYSLEEP) and
                // pmconfigd/PMSettings.m getAggressivenessFactorsFromProfile (kIOPMDisplaySleepKey = "Display Sleep Timer"), in minutes.
                let n = (preferences[source.preferenceKey] as? [String: Any])?["Display Sleep Timer"] as? NSNumber
                sleep[source] = n?.intValue
            }
            // aced writes the screen saver through the user's cfprefsd; the synchronize drops this process's cached copy.
            let saver = "com.apple.screensaver" as CFString
            CFPreferencesSynchronize(saver, kCFPreferencesCurrentUser, kCFPreferencesCurrentHost)
            let idle = CFPreferencesCopyValue("idleTime" as CFString, saver, kCFPreferencesCurrentUser, kCFPreferencesCurrentHost) as? NSNumber
            let grace = (gracePeriod?(nil)?.takeRetainedValue() as? [String: Any])?["GracePeriod"] as? NSNumber
            s.lockTime = LockTime.Reading(displaySleep: sleep, gracePeriod: grace?.intValue, screenSaverIdle: idle?.intValue)
        }
        return s
    }
}
