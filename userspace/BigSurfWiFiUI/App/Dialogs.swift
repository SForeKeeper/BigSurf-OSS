// SPDX-License-Identifier: BSD-3-Clause
// Modal dialogs. Passwords are read from NSSecureTextField straight into a
// byte array that the controller clears after the broker call; they are
// never logged, displayed or stored by the app.
import AppKit

struct JoinRequest {
    var ssid: SSID
    var mode: SecurityMode
    var hidden: Bool
    var secret: [UInt8]
    var enterprise: EnterpriseSettings? = nil
}

@MainActor
enum Dialogs {
    private static func activate() { NSApp.activate(ignoringOtherApps: true) }

    private static func label(_ text: String) -> NSTextField {
        let field = NSTextField(labelWithString: text)
        field.alignment = .right
        return field
    }

    private static func grid(_ rows: [[NSView]]) -> NSGridView {
        let grid = NSGridView(views: rows)
        grid.rowSpacing = 8
        grid.columnSpacing = 8
        grid.column(at: 0).xPlacement = .trailing
        grid.translatesAutoresizingMaskIntoConstraints = true
        grid.frame = NSRect(x: 0, y: 0, width: 360, height: CGFloat(rows.count) * 30)
        return grid
    }

    private static func secretBytes(_ field: NSSecureTextField) -> [UInt8] {
        let bytes = Array(field.stringValue.utf8)
        field.stringValue = ""
        return bytes
    }

    /// Join a scanned network (`ssid` known, mode proposed) or another one
    /// (`ssid` nil: name, security and hidden are entered).
    static func join(ssid: SSID?, proposed: SecurityMode, hiddenSupported: Bool, note: String?) -> JoinRequest? {
        activate()
        let alert = NSAlert()
        alert.messageText = ssid.map { "Join “\($0.display)”" } ?? "Join Other Network"
        var info = ssid == nil
            ? "Enter the network name and security. Names are UTF-8 text; for other byte sequences use `bigsurf-wifi save --hex`."
            : "The security type was chosen from the network's advertised key management."
        if let note { info += "\n\n" + note }
        alert.informativeText = info
        alert.addButton(withTitle: "Join")
        alert.addButton(withTitle: "Cancel")

        let name = NSTextField(string: "")
        name.placeholderString = "Network name"
        let popup = NSPopUpButton(frame: .zero, pullsDown: false)
        for mode in SecurityMode.personal {
            popup.addItem(withTitle: mode.title)
            popup.lastItem?.tag = Int(mode.rawValue)
        }
        popup.selectItem(withTag: Int(proposed.rawValue))
        let hidden = NSButton(checkboxWithTitle: "Hidden network (not broadcast)", target: nil, action: nil)
        hidden.isEnabled = hiddenSupported
        if !hiddenSupported { hidden.toolTip = "The WiFi driver does not report directed-scan support." }
        let password = NSSecureTextField(string: "")
        password.placeholderString = "Password"
        let update = PopupObserver(popup: popup, password: password)

        var rows: [[NSView]] = []
        if ssid == nil { rows.append([label("Network:"), name]) }
        rows.append([label("Security:"), popup])
        rows.append([label("Password:"), password])
        if ssid == nil { rows.append([NSView(), hidden]) }
        let view = grid(rows)
        for field in [name, password] as [NSView] { field.widthAnchor.constraint(equalToConstant: 260).isActive = true }
        alert.accessoryView = view
        alert.window.initialFirstResponder = ssid == nil ? name : password
        update.apply()
        let response = alert.runModal()
        let mode = SecurityMode(rawValue: UInt32(popup.selectedTag())) ?? proposed
        let secret = mode.needsSecret ? secretBytes(password) : { password.stringValue = ""; return [] }()
        withExtendedLifetime(update) {}
        guard response == .alertFirstButtonReturn else {
            var discard = secret; clearSecret(&discard)
            return nil
        }
        let chosen = ssid ?? SSID(name.stringValue)
        return JoinRequest(ssid: chosen, mode: mode, hidden: ssid == nil && hidden.state == .on, secret: secret)
    }

    /// Join an 802.1X network. The CA certificate and the client identity are
    /// chosen with file panels after the sheet; the broker keeps their bytes
    /// in its root-only store. Turning validation off is a separate,
    /// explicit confirmation and is never offered as a fix for a failure.
    static func enterprise(ssid: SSID?, proposed: SecurityMode, hiddenSupported: Bool) -> JoinRequest? {
        activate()
        let alert = NSAlert()
        alert.messageText = ssid.map { "Join “\($0.display)” (Enterprise)" } ?? "Join Other Enterprise Network"
        alert.informativeText = "WPA2/WPA3 Enterprise (802.1X). Ask the network's administrator for the method, "
            + "the CA certificate and the authentication server's name."
        alert.addButton(withTitle: "Continue")
        alert.addButton(withTitle: "Cancel")
        let name = NSTextField(string: ""); name.placeholderString = "Network name"
        let security = NSPopUpButton(frame: .zero, pullsDown: false)
        for mode in SecurityMode.enterprise { security.addItem(withTitle: mode.title); security.lastItem?.tag = Int(mode.rawValue) }
        security.selectItem(withTag: Int((proposed.isEnterprise ? proposed : .eapWPA2).rawValue))
        let method = NSPopUpButton(frame: .zero, pullsDown: false)
        for (i, m) in EAPMethod.allCases.enumerated() { method.addItem(withTitle: m.title); method.lastItem?.tag = i }
        let identity = NSTextField(string: ""); identity.placeholderString = "user@example.org"
        let anonymous = NSTextField(string: ""); anonymous.placeholderString = "Optional, e.g. anonymous@example.org"
        let password = NSSecureTextField(string: ""); password.placeholderString = "Password, or the .p12 passphrase for TLS"
        let trust = NSPopUpButton(frame: .zero, pullsDown: false)
        for (title, value) in [("CA certificate file…", EAPTrust.file), ("System root certificates", .system),
                               ("Do not validate (insecure)", .none)] {
            trust.addItem(withTitle: title); trust.lastItem?.tag = Int(value.rawValue)
        }
        let server = NSTextField(string: ""); server.placeholderString = "radius.example.org"
        let hidden = NSButton(checkboxWithTitle: "Hidden network (not broadcast)", target: nil, action: nil)
        hidden.isEnabled = hiddenSupported
        var rows: [[NSView]] = []
        if ssid == nil { rows.append([label("Network:"), name]) }
        rows += [[label("Security:"), security], [label("Method:"), method], [label("Identity:"), identity],
                 [label("Anonymous identity:"), anonymous], [label("Password:"), password],
                 [label("Server certificate:"), trust], [label("Server name:"), server]]
        if ssid == nil { rows.append([NSView(), hidden]) }
        let view = grid(rows)
        for field in [name, identity, anonymous, password, server] as [NSView] {
            field.widthAnchor.constraint(equalToConstant: 260).isActive = true
        }
        alert.accessoryView = view
        alert.window.initialFirstResponder = ssid == nil ? name : identity
        let response = alert.runModal()
        var secret = secretBytes(password)
        guard response == .alertFirstButtonReturn else { clearSecret(&secret); return nil }
        let chosenMethod = EAPMethod.allCases[max(0, min(method.selectedTag(), EAPMethod.allCases.count - 1))]
        var settings = EnterpriseSettings(method: chosenMethod, trust: EAPTrust(rawValue: UInt32(trust.selectedTag())) ?? .file,
                                          identity: Array(identity.stringValue.utf8),
                                          anonymous: chosenMethod == .tls ? [] : Array(anonymous.stringValue.utf8),
                                          serverName: Array(server.stringValue.trimmingCharacters(in: .whitespaces).utf8))
        if settings.trust == .none {
            settings.serverName = []
            let confirm = NSAlert()
            confirm.alertStyle = .critical
            confirm.messageText = "Join without validating the server?"
            confirm.informativeText = "Any network using this name could then pose as the authentication server and "
                + "receive your identity and a hash of your password. Use this only for a network whose "
                + "administrator offers no CA certificate."
            confirm.addButton(withTitle: "Cancel")
            confirm.addButton(withTitle: "Join Without Validation")
            if confirm.runModal() != .alertSecondButtonReturn { clearSecret(&secret); return nil }
        }
        if settings.trust == .file {
            guard let ca = readFile(title: "Choose the CA certificate (.pem, .crt or .cer)") else { clearSecret(&secret); return nil }
            settings.ca = pem(fromCertificate: ca)
        }
        if chosenMethod == .tls {
            guard let p12 = readFile(title: "Choose the client certificate (.p12)") else { clearSecret(&secret); return nil }
            settings.client = p12
        }
        let chosen = ssid ?? SSID(name.stringValue)
        let mode = SecurityMode(rawValue: UInt32(security.selectedTag())) ?? .eapWPA2
        return JoinRequest(ssid: chosen, mode: mode, hidden: ssid == nil && hidden.state == .on, secret: secret,
                           enterprise: settings)
    }

    private static func readFile(title: String) -> [UInt8]? {
        let panel = NSOpenPanel()
        panel.title = title
        panel.message = title
        panel.canChooseFiles = true; panel.canChooseDirectories = false; panel.allowsMultipleSelection = false
        guard panel.runModal() == .OK, let url = panel.url,
              let data = try? Data(contentsOf: url), data.count <= maxEAPFileBytes * 2 else { return nil }
        return [UInt8](data)
    }

    /// PEM as given; a DER certificate (.cer from Keychain Access) is wrapped
    /// as PEM, which the broker requires for trust anchors.
    static func pem(fromCertificate bytes: [UInt8]) -> [UInt8] {
        let begin = Array("-----BEGIN CERTIFICATE-----".utf8)
        let trimmed = bytes.drop(while: { $0 == 0x20 || $0 == 0x0a || $0 == 0x0d || $0 == 0x09 })
        if trimmed.starts(with: begin) || bytes.first != 0x30 { return bytes }
        let body = Data(bytes).base64EncodedString(options: [.lineLength64Characters, .endLineWithLineFeed])
        return Array("-----BEGIN CERTIFICATE-----\n\(body)\n-----END CERTIFICATE-----\n".utf8)
    }

    static func password(for network: SavedNetwork, reason: String?) -> [UInt8]? {
        activate()
        let alert = NSAlert()
        alert.messageText = "Password for “\(network.ssid.display)”"
        alert.informativeText = (reason.map { $0 + "\n\n" } ?? "") + "Enter the new password (\(network.mode.title))."
        alert.addButton(withTitle: "Save")
        alert.addButton(withTitle: "Cancel")
        let password = NSSecureTextField(frame: NSRect(x: 0, y: 0, width: 260, height: 24))
        password.placeholderString = "Password"
        alert.accessoryView = password
        alert.window.initialFirstResponder = password
        let response = alert.runModal()
        var secret = secretBytes(password)
        guard response == .alertFirstButtonReturn else { clearSecret(&secret); return nil }
        return secret
    }

    static func priority(for network: SavedNetwork) -> Int? {
        activate()
        let alert = NSAlert()
        alert.messageText = "Priority for “\(network.ssid.display)”"
        alert.informativeText = "When several saved networks are in range, the highest priority is joined first (-999 to 999)."
        alert.addButton(withTitle: "Set")
        alert.addButton(withTitle: "Cancel")
        let field = NSTextField(string: String(network.priority))
        field.frame = NSRect(x: 0, y: 0, width: 100, height: 24)
        alert.accessoryView = field
        alert.window.initialFirstResponder = field
        guard alert.runModal() == .alertFirstButtonReturn else { return nil }
        guard let value = Int(field.stringValue.trimmingCharacters(in: .whitespaces)), (-999...999).contains(value) else {
            show(title: "Invalid priority", message: "Priority must be a whole number between -999 and 999.", error: true)
            return nil
        }
        return value
    }

    static func confirmForget(_ network: SavedNetwork) -> Bool {
        activate()
        let alert = NSAlert()
        alert.messageText = "Forget “\(network.ssid.display)”?"
        alert.informativeText = "The saved network and its password are deleted. BigSurf WiFi will not join it automatically again."
        alert.addButton(withTitle: "Forget")
        alert.addButton(withTitle: "Cancel")
        alert.buttons.first?.hasDestructiveAction = true
        return alert.runModal() == .alertFirstButtonReturn
    }

    /// Returns true when the user picked the second button (if any).
    @discardableResult
    static func show(title: String, message: String, error: Bool, action: String? = nil) -> Bool {
        activate()
        let alert = NSAlert()
        alert.alertStyle = error ? .warning : .informational
        alert.messageText = title
        alert.informativeText = message
        alert.addButton(withTitle: "OK")
        if let action { alert.addButton(withTitle: action) }
        return alert.runModal() == .alertSecondButtonReturn
    }
}

/// Disables the password field for open networks.
@MainActor
private final class PopupObserver: NSObject {
    let popup: NSPopUpButton, password: NSSecureTextField
    init(popup: NSPopUpButton, password: NSSecureTextField) {
        self.popup = popup
        self.password = password
        super.init()
        popup.target = self
        popup.action = #selector(changed)
    }
    @objc func changed() { apply() }
    func apply() {
        let open = popup.selectedTag() == Int(SecurityMode.open.rawValue)
        password.isEnabled = !open
        if open { password.stringValue = "" }
    }
}
