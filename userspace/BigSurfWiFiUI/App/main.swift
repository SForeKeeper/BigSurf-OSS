// SPDX-License-Identifier: BSD-3-Clause
// BigSurf WiFi: menu-bar client for the BigSurf WiFi broker (org.bigsurf.wifi).
// Unprivileged; every change is authorized by the broker (console user only).
import AppKit

@MainActor
final class AppDelegate: NSObject, NSApplicationDelegate, NSMenuDelegate {
    private let controller = WiFiController(broker: ControlBroker.production(), scheduler: DispatchScheduler(),
                                            addressLookup: NetworkAddress.lookup,
                                            captiveProbe: { CaptiveProbe.run(interface: $0) })
    private var item: NSStatusItem!
    private let menu = NSMenu()
    private var menuOpen = false
    private var timer: Timer?
    private var shownNotice = 0
    private var lastScanRequest = Date.distantPast

    func applicationDidFinishLaunching(_ notification: Notification) {
        let others = NSRunningApplication.runningApplications(withBundleIdentifier: Bundle.main.bundleIdentifier ?? "")
            .filter { $0.processIdentifier != ProcessInfo.processInfo.processIdentifier }
        if !others.isEmpty { NSApp.terminate(nil); return }
        item = NSStatusBar.system.statusItem(withLength: NSStatusItem.squareLength)
        menu.delegate = self
        menu.autoenablesItems = false
        item.menu = menu
        controller.isConsoleSession = ConsoleSession.isCurrent
        controller.onChange = { [weak self] state in
            MainActor.assumeIsolated { self?.render(state) }
        }
        render(controller.state)
        controller.refresh()
        timer = Timer.scheduledTimer(withTimeInterval: 10, repeats: true) { [weak self] _ in
            MainActor.assumeIsolated {
                guard let self, !self.controller.state.busy else { return }
                self.controller.refresh(scanResults: true)
            }
        }
    }

    // MARK: rendering

    private func symbol(_ name: String, _ value: Double? = nil) -> NSImage? {
        let image = value.map { NSImage(systemSymbolName: name, variableValue: $0, accessibilityDescription: "WiFi") }
            ?? NSImage(systemSymbolName: name, accessibilityDescription: "WiFi")
        image?.isTemplate = true
        return image
    }

    private func render(_ state: WiFiState) {
        guard let button = item?.button else { return }
        var dim = false
        let image: NSImage?
        if state.reachable != true || state.status == nil || state.status?.service == .failed {
            image = symbol("wifi.exclamationmark")
        } else if state.radioControl == .available(on: false) {
            image = symbol("wifi.slash")
        } else if let s = state.status, s.connected {
            image = symbol("wifi", state.signal.map { Double(signalBars($0)) / 4 } ?? 1)
        } else {
            image = symbol("wifi")
            dim = true
        }
        button.image = image
        button.appearsDisabled = dim
        button.toolTip = statusLine(state)
        if menuOpen { build(state) }
        if let notice = state.notice, notice.serial != shownNotice {
            shownNotice = notice.serial
            if notice.isError { present(notice) }
        }
    }

    private func present(_ notice: Notice) {
        // Defer so the alert never runs inside a state callback or open menu.
        DispatchQueue.main.async { [self] in
            if let handle = notice.passwordHandle, let network = controller.state.saved.first(where: { $0.handle == handle }) {
                if Dialogs.show(title: "BigSurf WiFi", message: notice.message, error: true, action: "Enter Password…") {
                    changePassword(network, reason: notice.message, thenConnect: true)
                }
            } else {
                Dialogs.show(title: "BigSurf WiFi", message: notice.message, error: true)
            }
        }
    }

    private func statusLine(_ state: WiFiState) -> String {
        guard state.reachable == true, let s = state.status else {
            return state.readProblem ?? "Contacting the BigSurf WiFi service…"
        }
        if s.service != .ready { return Messages.service(s.service) }
        if s.connected, let name = state.linkName { return "Connected to “\(name)”" }
        if s.joining, let name = state.linkName { return "\(Messages.phase(s.phase, authorized: s.portAuthorized)): “\(name)”" }
        return Messages.phase(s.phase, authorized: s.portAuthorized)
    }

    private func info(_ text: String, indent: Int = 0, color: NSColor? = nil) -> NSMenuItem {
        let item = NSMenuItem(title: text, action: nil, keyEquivalent: "")
        item.isEnabled = false
        item.indentationLevel = indent
        if let color {
            item.attributedTitle = NSAttributedString(string: text, attributes: [
                .foregroundColor: color, .font: NSFont.menuFont(ofSize: 0)])
        }
        return item
    }

    private func action(_ title: String, _ selector: Selector, enabled: Bool = true, object: Any? = nil) -> NSMenuItem {
        let item = NSMenuItem(title: title, action: selector, keyEquivalent: "")
        item.target = self
        item.isEnabled = enabled
        item.representedObject = object
        return item
    }

    private func header(_ text: String) -> NSMenuItem {
        if #available(macOS 14.0, *) { return NSMenuItem.sectionHeader(title: text) }
        return info(text)
    }

    private func build(_ state: WiFiState) {
        menu.removeAllItems()
        let status = state.status
        let title = NSMenuItem(title: "BigSurf WiFi", action: nil, keyEquivalent: "")
        title.attributedTitle = NSAttributedString(string: "BigSurf WiFi", attributes: [.font: NSFont.boldSystemFont(ofSize: 0)])
        title.isEnabled = false
        menu.addItem(title)
        menu.addItem(info(statusLine(state), indent: 1))
        if let s = status, state.reachable == true {
            if (s.connected || s.joining), s.frequencyMHz != 0 || state.signal != nil {
                var parts: [String] = []
                if let rssi = state.signal { parts.append("\(rssi) dBm") }
                if s.frequencyMHz != 0 { parts.append("\(s.frequencyMHz) MHz") }
                menu.addItem(info(parts.joined(separator: " · "), indent: 1))
            }
            if s.connected {
                if let address = state.address, !address.ipv4.isEmpty {
                    menu.addItem(info("IP " + address.ipv4.joined(separator: ", ") + " (\(address.interface))", indent: 1))
                    if let router = address.router { menu.addItem(info("Router \(router)", indent: 1)) }
                    if case .captive(let portal) = state.captive {
                        menu.addItem(info("This network requires signing in", indent: 1, color: .systemOrange))
                        menu.addItem(action("Sign In to Network…", #selector(openPortal(_:)), enabled: true, object: portal))
                        menu.addItem(action("Check Again", #selector(recheckCaptive), enabled: true))
                    }
                } else {
                    menu.addItem(info("No IPv4 address yet", indent: 1))
                }
            }
            if !s.supplicantFresh || !s.kernelFresh {
                menu.addItem(info("Observation incomplete: supplicant \(s.supplicantFresh ? "fresh" : "unavailable"), driver \(s.kernelFresh ? "fresh" : "unavailable")", indent: 1))
            }
            if let error = Messages.linkError(s.lastError), !s.connected {
                menu.addItem(info("Last error: " + error, indent: 1, color: .systemRed))
            }
        }
        if let activity = state.activity { menu.addItem(info(activity, indent: 1)) }
        if state.scanning { menu.addItem(info("Scanning…", indent: 1)) }
        if let notice = state.notice {
            menu.addItem(info(notice.message, indent: 1, color: notice.isError ? .systemRed : nil))
        }

        menu.addItem(.separator())
        switch state.radioControl {
        case .available(let on):
            menu.addItem(action(on ? "Turn WiFi Off" : "Turn WiFi On", #selector(toggleRadio(_:)),
                                enabled: !state.busy, object: !on))
        case .unsupported:
            menu.addItem(info(Messages.radio(.unsupported)))
        case .unknown:
            if state.reachable == true { menu.addItem(info(Messages.radio(.unknown))) }
        }
        let linked = status.map { $0.phase.rawValue > LinkPhase.disconnected.rawValue || $0.targetHandle != 0 } ?? false
        menu.addItem(action("Disconnect", #selector(disconnect), enabled: linked && !state.busy))

        menu.addItem(.separator())
        menu.addItem(header("Networks"))
        let busy = state.busy
        if state.networks.isEmpty {
            menu.addItem(info(state.scan == nil ? "No scan results" : "No networks found", indent: 1))
        }
        for network in state.networks {
            let saved = state.saved(ssid: network.ssid)
            let current = saved != nil && saved?.handle == status?.currentHandle && status?.connected == true
            let item = NSMenuItem(title: network.ssid.display, action: #selector(chooseNetwork(_:)), keyEquivalent: "")
            item.target = self
            item.representedObject = network.ssid.bytes
            item.state = current ? .on : .off
            item.image = symbol("wifi", Double(signalBars(network.rssi)) / 4)
            let detail = "\(securityLabel(network.security))\(saved != nil ? " · saved" : "") · \(network.rssi) dBm"
            item.attributedTitle = attributed(network.ssid.display, detail: detail)
            if case .unsupported(let reason) = network.choice, saved == nil {
                item.isEnabled = false
                item.toolTip = reason
            } else {
                item.isEnabled = !busy && !current
            }
            menu.addItem(item)
        }
        if let scan = state.scan {
            var note = "Updated \(scan.ageMs / 1000) s ago"
            if scan.state == .running { note += " · scanning" }
            if scan.state == .failed { note += " · last scan failed" }
            if scan.truncated { note += " · list truncated" }
            menu.addItem(info(note, indent: 1))
        }
        menu.addItem(action("Scan for Networks", #selector(scan), enabled: !busy && !state.scanning && state.reachable == true))
        menu.addItem(action("Join Other Network…", #selector(joinOther), enabled: !busy && state.reachable == true))
        menu.addItem(action("Join Other Enterprise Network…", #selector(joinOtherEnterprise),
                            enabled: !busy && state.reachable == true))

        menu.addItem(.separator())
        let savedItem = NSMenuItem(title: "Saved Networks", action: nil, keyEquivalent: "")
        let savedMenu = NSMenu()
        savedMenu.autoenablesItems = false
        if state.saved.isEmpty { savedMenu.addItem(info("No saved networks")) }
        for network in state.saved.sorted(by: { $0.priority != $1.priority ? $0.priority > $1.priority : $0.ssid.display < $1.ssid.display }) {
            let entry = NSMenuItem(title: network.ssid.display, action: nil, keyEquivalent: "")
            entry.attributedTitle = attributed(network.ssid.display,
                detail: "\(network.mode.shortTitle)\(network.hidden ? " · hidden" : "") · priority \(network.priority)")
            entry.state = network.handle == status?.currentHandle && status?.connected == true ? .on : .off
            let sub = NSMenu()
            sub.autoenablesItems = false
            sub.addItem(action("Connect", #selector(connectSaved(_:)), enabled: !busy, object: network.handle))
            sub.addItem(action("Set Priority…", #selector(setPriority(_:)), enabled: !busy, object: network.handle))
            sub.addItem(action("Change Password…", #selector(changePasswordItem(_:)),
                               enabled: !busy && network.mode.needsSecret, object: network.handle))
            sub.addItem(.separator())
            sub.addItem(action("Forget…", #selector(forget(_:)), enabled: !busy, object: network.handle))
            entry.submenu = sub
            savedMenu.addItem(entry)
        }
        savedItem.submenu = savedMenu
        menu.addItem(savedItem)
        menu.addItem(.separator())
        menu.addItem(action("Refresh", #selector(refresh)))
        menu.addItem(action("Quit BigSurf WiFi", #selector(quit)))
    }

    private func attributed(_ name: String, detail: String) -> NSAttributedString {
        let text = NSMutableAttributedString(string: name, attributes: [.font: NSFont.menuFont(ofSize: 0)])
        text.append(NSAttributedString(string: "   " + detail, attributes: [
            .font: NSFont.menuFont(ofSize: NSFont.smallSystemFontSize), .foregroundColor: NSColor.secondaryLabelColor]))
        return text
    }

    // MARK: NSMenuDelegate

    func menuNeedsUpdate(_ menu: NSMenu) { build(controller.state) }
    func menuWillOpen(_ menu: NSMenu) {
        menuOpen = true
        controller.refresh()
        if !controller.state.busy, !controller.state.scanning, controller.state.reachable == true,
           Date().timeIntervalSince(lastScanRequest) > 20 {
            lastScanRequest = Date()
            controller.scan()
        }
    }
    func menuDidClose(_ menu: NSMenu) { menuOpen = false }

    // MARK: actions

    private func savedNetwork(_ sender: NSMenuItem) -> SavedNetwork? {
        guard let handle = sender.representedObject as? UInt64 else { return nil }
        return controller.state.saved.first { $0.handle == handle }
    }

    @objc private func refresh() { controller.refresh() }
    @objc private func scan() { lastScanRequest = Date(); controller.scan() }
    @objc private func disconnect() { controller.disconnect() }
    @objc private func quit() { NSApp.terminate(nil) }
    @objc private func toggleRadio(_ sender: NSMenuItem) {
        guard let on = sender.representedObject as? Bool else { return }
        controller.setRadio(on: on)
    }
    @objc private func connectSaved(_ sender: NSMenuItem) {
        if let network = savedNetwork(sender) { controller.connect(handle: network.handle) }
    }
    @objc private func setPriority(_ sender: NSMenuItem) {
        guard let network = savedNetwork(sender), let value = Dialogs.priority(for: network) else { return }
        controller.setPriority(handle: network.handle, priority: value)
    }
    @objc private func changePasswordItem(_ sender: NSMenuItem) {
        if let network = savedNetwork(sender) { changePassword(network, reason: nil, thenConnect: false) }
    }
    private func changePassword(_ network: SavedNetwork, reason: String?, thenConnect: Bool) {
        guard var secret = Dialogs.password(for: network, reason: reason) else { return }
        controller.replaceSecret(handle: network.handle, secret: &secret, thenConnect: thenConnect)
    }
    @objc private func forget(_ sender: NSMenuItem) {
        guard let network = savedNetwork(sender), Dialogs.confirmForget(network) else { return }
        controller.forget(handle: network.handle)
    }
    @objc private func chooseNetwork(_ sender: NSMenuItem) {
        guard let bytes = sender.representedObject as? [UInt8] else { return }
        let ssid = SSID(bytes)
        let state = controller.state
        if let saved = state.saved(ssid: ssid) { controller.connect(handle: saved.handle); return }
        guard let network = state.networks.first(where: { $0.ssid == ssid }) else { return }
        guard case .mode(let mode) = network.choice else { return }
        if mode.isEnterprise {
            guard var request = Dialogs.enterprise(ssid: ssid, proposed: mode, hiddenSupported: false) else { return }
            controller.join(ssid: request.ssid, mode: request.mode, hidden: false, secret: &request.secret,
                            enterprise: request.enterprise)
            return
        }
        if mode == .open {
            var none: [UInt8] = []
            controller.join(ssid: ssid, mode: .open, hidden: false, secret: &none)
            return
        }
        guard var request = Dialogs.join(ssid: ssid, proposed: mode,
                                         hiddenSupported: state.status?.hiddenSupported ?? false, note: nil) else { return }
        controller.join(ssid: request.ssid, mode: request.mode, hidden: request.hidden, secret: &request.secret)
    }
    @objc private func joinOther() {
        let state = controller.state
        guard var request = Dialogs.join(ssid: nil, proposed: .wpa2,
                                         hiddenSupported: state.status?.hiddenSupported ?? false, note: nil) else { return }
        controller.join(ssid: request.ssid, mode: request.mode, hidden: request.hidden, secret: &request.secret)
    }
    @objc private func openPortal(_ sender: NSMenuItem) {
        guard let portal = sender.representedObject as? String, let url = URL(string: portal),
              url.scheme == "http" || url.scheme == "https" else { return }
        NSWorkspace.shared.open(url)
    }
    @objc private func recheckCaptive() { controller.recheckCaptive() }
    @objc private func joinOtherEnterprise() {
        let state = controller.state
        guard var request = Dialogs.enterprise(ssid: nil, proposed: .eapWPA2,
                                               hiddenSupported: state.status?.hiddenSupported ?? false) else { return }
        controller.join(ssid: request.ssid, mode: request.mode, hidden: request.hidden, secret: &request.secret,
                        enterprise: request.enterprise)
    }
}

setvbuf(stdout, nil, _IOLBF, 0)
// Passwords pass through this process: never write them to a core file.
var cores = rlimit(rlim_cur: 0, rlim_max: 0)
if setrlimit(RLIMIT_CORE, &cores) != 0 { exit(1) }
let application = NSApplication.shared
let appDelegate = MainActor.assumeIsolated { AppDelegate() }
application.delegate = appDelegate
application.setActivationPolicy(.accessory)
application.run()
