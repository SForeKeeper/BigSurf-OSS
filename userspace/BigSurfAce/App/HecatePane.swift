// SPDX-License-Identifier: BSD-3-Clause
// Settings window pane for Hecate iPad Display: manages the org.bigsurf.hecate host,
// inline 4-digit PIN pairing, paired iPads (Extend/Unpair), encoder and USB settings,
// and macOS Screen Recording / Accessibility permissions without using the WebUI.
import SwiftUI

struct HecateSections: View {
    let model: AppModel
    @State private var pin = ""
    @State private var deviceName = "iPad"
    @State private var pairFeedback: String?

    var body: some View {
        let h = model.hecate
        Group {
            Section("Service & Connection") {
                if !h.installed {
                    Label("Hecate host is not installed under /opt/bigsurf-hecate.", systemImage: "info.circle")
                        .foregroundStyle(.secondary)
                } else {
                    Toggle("Hecate Host Running", isOn: Binding(
                        get: { h.running },
                        set: { model.hecateApply(.setRunning($0)) }
                    ))
                    LabeledContent("USB Transport") {
                        Text(usbLabel(h))
                            .foregroundStyle(h.usbConnected ? .green : .secondary)
                    }
                    if !h.usbMessage.isEmpty {
                        Text(h.usbMessage).font(.caption).foregroundStyle(.secondary)
                    }
                    if let session = h.activeSession {
                        LabeledContent("Active Stream") {
                            Text("\(session.width)×\(session.height) · \(session.fps) Hz (\(session.codec.uppercased()))")
                                .monospacedDigit()
                        }
                    }
                    HStack(spacing: 10) {
                        if h.isStreaming {
                            Button("Disconnect Stream", role: .destructive) {
                                model.hecateApply(.disconnect(uuid: nil))
                            }
                        } else if let ready = h.readyClient {
                            Button("Extend to \(ready.name)") {
                                model.hecateApply(.connectDisplay(uuid: ready.id, instance: ready.displayInstance))
                            }
                            .buttonStyle(.borderedProminent)
                        }
                        if h.running {
                            Button("Restart Host") { model.hecateApply(.restart) }
                        }
                    }
                    if let err = model.hecateError {
                        Label(err, systemImage: "exclamationmark.triangle.fill")
                            .foregroundStyle(.red)
                            .font(.caption)
                    }
                }
            }

            if h.installed {
                Section("Pair an iPad") {
                    if h.pairingPending {
                        Label("An iPad is waiting for its 4-digit PIN.", systemImage: "link.badge.plus")
                            .foregroundStyle(Color.accentColor)
                            .font(.subheadline.weight(.semibold))
                    }
                    HStack(spacing: 10) {
                        TextField("4-digit PIN", text: $pin)
                            .textFieldStyle(.roundedBorder)
                            .frame(width: 110)
                            .onChange(of: pin) { _, updated in
                                let filtered = String(updated.filter(\.isNumber).prefix(4))
                                if filtered != updated { pin = filtered }
                            }
                        TextField("Device name", text: $deviceName)
                            .textFieldStyle(.roundedBorder)
                            .frame(maxWidth: 180)
                        Button("Pair") {
                            pairFeedback = nil
                            let entered = pin
                            let label = deviceName
                            model.hecateApply(.pair(pin: entered, name: label)) { result in
                                switch result {
                                case .success:
                                    pin = ""
                                    pairFeedback = "Paired \(label.isEmpty ? "iPad" : label)."
                                case .failure(let error):
                                    pairFeedback = error.message
                                }
                            }
                        }
                        .buttonStyle(.borderedProminent)
                        .disabled(!h.running || pin.count != 4)
                    }
                    if let pairFeedback {
                        Text(pairFeedback).font(.caption).foregroundStyle(.secondary)
                    }
                }

                Section("Paired iPads") {
                    if h.clients.isEmpty {
                        Text("No paired iPads yet. Plug in your iPad over USB-C and tap Pair Computer in Hecate.")
                            .font(.caption)
                            .foregroundStyle(.secondary)
                    } else {
                        ForEach(h.clients) { client in
                            HStack(spacing: 12) {
                                VStack(alignment: .leading, spacing: 2) {
                                    Text(client.name).font(.body.weight(.medium))
                                    Text(clientStatus(client, usb: h.usbConnected))
                                        .font(.caption)
                                        .foregroundStyle(client.connected || client.displayReady ? .green : .secondary)
                                }
                                Spacer()
                                if client.connected {
                                    Button("Disconnect") {
                                        model.hecateApply(.disconnect(uuid: client.id))
                                    }
                                } else if client.displayReady && client.displayAvailable && !client.displayInstance.isEmpty {
                                    Button("Extend") {
                                        model.hecateApply(.connectDisplay(uuid: client.id, instance: client.displayInstance))
                                    }
                                    .buttonStyle(.borderedProminent)
                                }
                                Button("Unpair", role: .destructive) {
                                    model.hecateApply(.unpair(uuid: client.id))
                                }
                            }
                        }
                    }
                }

                Section("Encoder & Transport") {
                    Picker("Video Encoder", selection: Binding(
                        get: { h.encoder == "software" ? "software" : "vaapi" },
                        set: { model.hecateApply(.setEncoder($0)) }
                    )) {
                        Text("Hardware (VA-API)").tag("vaapi")
                        Text("Software").tag("software")
                    }
                    .pickerStyle(.segmented)

                    Toggle("Direct USB Transport (usbmuxd)", isOn: Binding(
                        get: { h.usbEnabled },
                        set: { model.hecateApply(.setUSBEnabled($0)) }
                    ))

                    if h.restartRequired {
                        Label("Restart Hecate to apply configuration changes.", systemImage: "arrow.clockwise")
                            .font(.caption)
                            .foregroundStyle(.orange)
                    }
                }

                if h.running, h.screenRecording != nil || h.accessibility != nil {
                    Section("macOS Permissions") {
                        if let screen = h.screenRecording {
                            permissionRow(title: "Screen Recording", granted: screen, pane: .screenRecording)
                        }
                        if let access = h.accessibility {
                            permissionRow(title: "Accessibility", granted: access, pane: .accessibility)
                        }
                    }
                }
            }
        }
        // Polls live Hecate state only while the iPad Display pane is visible and the display is awake (#1041).
        .task(id: model.screenAsleep) {
            guard !model.screenAsleep else { return }
            while !Task.isCancelled && !model.screenAsleep {
                model.refreshHecate()
                try? await Task.sleep(for: .seconds(QuickStyle.systemPoll))
            }
        }
    }

    private func permissionRow(title: String, granted: Bool, pane: HecatePrivacyPane) -> some View {
        HStack {
            Label(title, systemImage: granted ? "checkmark.circle.fill" : "exclamationmark.triangle.fill")
                .foregroundStyle(granted ? .green : .orange)
            Spacer()
            if !granted {
                Button("Open Privacy Settings") {
                    model.hecateApply(.openPrivacy(pane))
                }
            } else {
                Text("Allowed").foregroundStyle(.secondary)
            }
        }
    }

    private func usbLabel(_ h: HecateState) -> String {
        switch h.usbState {
        case "ready": return "Connected (USB-C)"
        case "connecting": return "Connecting…"
        case "waiting_app": return "Open Hecate on iPad"
        case "waiting_device": return "Waiting for iPad"
        case "prerequisite": return "usbmuxd unavailable"
        default: return h.running ? "Idle" : "Stopped"
        }
    }

    private func clientStatus(_ client: HecateClientInfo, usb: Bool) -> String {
        if client.connected { return "Streaming" }
        if client.displayReady { return usb ? "Ready over USB" : "Ready on local network" }
        return "Offline"
    }
}
