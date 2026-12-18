// SPDX-License-Identifier: BSD-3-Clause
// Field F2b (#882): the mark-a-problem shortcut, registered with Carbon
// RegisterEventHotKey on the application event target. A registered hot key
// needs no Accessibility or Input Monitoring grant (unlike an event tap); macOS
// refuses a chord another process holds (eventHotKeyExistsErr), which is logged
// and leaves the menu-bar row as the trigger. The chord follows the
// `field.mark-hotkey` setting (AppModel.markHotKey) and is re-registered when it
// changes.
import Carbon
import Foundation
import Observation

@MainActor
final class FieldHotKeyRegistrar {
    static let shared = FieldHotKeyRegistrar()
    private var model: AppModel?
    private var ref: EventHotKeyRef?
    private var registered: FieldHotKey?
    private var handler: EventHandlerRef?
    /// 'BSfm'
    private static let signature: OSType = 0x4253_666D

    func start(_ model: AppModel) {
        self.model = model
        var spec = EventTypeSpec(eventClass: OSType(kEventClassKeyboard), eventKind: UInt32(kEventHotKeyPressed))
        InstallEventHandler(GetApplicationEventTarget(), { _, event, _ in
            var id = EventHotKeyID()
            GetEventParameter(event, EventParamName(kEventParamDirectObject), EventParamType(typeEventHotKeyID), nil,
                              MemoryLayout<EventHotKeyID>.size, nil, &id)
            guard id.signature == FieldHotKeyRegistrar.signature else { return OSStatus(eventNotHandledErr) }
            DispatchQueue.main.async { MainActor.assumeIsolated { FieldHotKeyRegistrar.shared.pressed() } }
            return noErr
        }, 1, &spec, nil, &handler)
        follow()
    }

    private func pressed() { model?.field.mark(via: "hotkey") }

    /// Registers the chord now and again whenever the setting changes.
    private func follow() {
        guard let model else { return }
        let chord = withObservationTracking {
            model.markHotKey(preference: Self.preference())
        } onChange: {
            DispatchQueue.main.async { MainActor.assumeIsolated { FieldHotKeyRegistrar.shared.follow() } }
        }
        apply(chord)
    }

    private func apply(_ chord: FieldHotKey?) {
        guard chord != registered else { return }
        if let ref { UnregisterEventHotKey(ref); self.ref = nil }
        registered = nil
        guard let chord else { return }
        var newRef: EventHotKeyRef?
        let status = RegisterEventHotKey(chord.keyCode, chord.modifiers, EventHotKeyID(signature: Self.signature, id: 1),
                                         GetApplicationEventTarget(), 0, &newRef)
        if status == noErr {
            ref = newRef; registered = chord
        } else {
            FileHandle.standardError.write(Data("BigSurf Ace: shortcut \(chord.text) not registered (OSStatus \(status))\n".utf8))
        }
    }

    private static func preference() -> String? {
        CFPreferencesCopyValue(FieldHotKey.preferenceKey as CFString, FieldHotKey.preferenceDomain as CFString,
                               kCFPreferencesAnyUser, kCFPreferencesAnyHost) as? String
    }
}
