// SPDX-License-Identifier: BSD-3-Clause
// Floating non-activating Quick Panel and Full-Screen Hardware Cockpit window controller
// (`AceStatusBarController` menu-bar click and `ace-panel` gesture/hotkey action).
// Anchors `.compact` (2 cols) directly beneath the `NSStatusItem` or gesture edge, smoothly
// centres `.expanded` (4 cols), and fills `screen.visibleFrame` in `.fullScreen` (6 cols,
// `1760×1173` pt on Surface). Dynamically switches between a completely transparent, shadowless
// window (`materialStyle.usesLiquidGlass`) and a framed `NSVisualEffectView` backdrop (`.frosted`).
import AppKit
import Observation
import SwiftUI
import os

/// Why the floating panel went away; logged under subsystem `org.bigsurf.ace`, category `panel`.
enum PanelHide: String { case action, outside, escape, menu, screen, button }

/// Borderless non-activating panel that accepts key input (search and mark notes) over any Space.
final class QuickFloatingPanel: NSPanel {
    var onCancel: @MainActor () -> Void = {}
    override var canBecomeKey: Bool { true }
    override var canBecomeMain: Bool { false }
    override func cancelOperation(_ sender: Any?) { MainActor.assumeIsolated { onCancel() } }
}

/// Reactive root wrapper inside `QuickFloatingPanel` so switching between `.compact`, `.expanded`,
/// and `.fullScreen` or switching `materialStyle` updates viewport bounds and window chrome in lockstep.
private struct FloatingPanelHostView: View {
    let model: AppModel
    let viewport: QuickPanelViewport
    let visibility: PanelVisibilityModel
    let openSettings: @MainActor () -> Void
    let openDisplayTest: @MainActor () -> Void
    let openPane: @MainActor (AcePane) -> Void
    let close: @MainActor () -> Void
    let geometryChanged: @MainActor (QuickPanelGeometry) -> Void
    let materialChanged: @MainActor (PanelMaterialStyle) -> Void

    var body: some View {
        let mode = model.tileLayout.expansionMode
        let material = model.tileLayout.materialStyle
        let verticalInset: CGFloat = {
            if mode == .fullScreen { return 0 }
            if case .statusItem = QuickPanelController.shared.state.origin, mode == .compact {
                return PanelPlacement.margin + PanelPlacement.statusItemGap
            }
            return 2.0 * PanelPlacement.margin
        }()
        let horizontalInset = mode == .fullScreen ? 0.0 : (2.0 * PanelPlacement.margin)
        QuickPanelView(
            model: model,
            viewer: "panel",
            floating: true,
            isVisible: visibility.isVisible,
            maxHeight: max(240, viewport.visibleSize.height - verticalInset),
            maxWidth: max(320, viewport.visibleSize.width - horizontalInset),
            openSettings: openSettings,
            openDisplayTest: openDisplayTest,
            openPane: openPane,
            close: close,
            geometryChanged: geometryChanged
        )
        .onChange(of: material) { _, updated in
            materialChanged(updated)
        }
    }
}

@Observable
@MainActor
final class QuickPanelViewport {
    var visibleSize = CGSize(width: 1440, height: 900)
}

@Observable
@MainActor
final class PaneNavigationModel {
    var requestedPane: AcePane?
    var requestCount = 0

    func request(_ pane: AcePane) {
        requestedPane = pane
        requestCount += 1
    }
}

/// Tracks whether `QuickFloatingPanel` is actively shown so `QuickPanelView` cancels its status watch
/// and control polling immediately on `hide()` or `prepareQuietMark()` before any fade animation ends (#1041).
@Observable
@MainActor
final class PanelVisibilityModel {
    var isVisible = false
}

@MainActor
final class QuickPanelController: NSObject {
    static let shared = QuickPanelController()
    let state = QuickPanelState()
    let navigation = PaneNavigationModel()
    private let viewport = QuickPanelViewport()
    private let panelVisibility = PanelVisibilityModel()

    /// Opens the `"settings"` scene directly through SwiftUI's `EnvironmentValues().openWindow(id:)`
    /// so `Settings…`, `Display Test`, and launcher tiles work even before the settings window has ever been shown.
    var openSettings: @MainActor () -> Void = {
        EnvironmentValues().openWindow(id: "settings")
        NSApp.activate()
    }

    private var model: AppModel?
    private var panel: QuickFloatingPanel?
    private weak var groundView: NSVisualEffectView?
    private var monitors: [Any] = []
    private let log = Logger(subsystem: "org.bigsurf.ace", category: "panel")

    func start(_ model: AppModel) {
        self.model = model
        DistributedNotificationCenter.default().addObserver(
            self,
            selector: #selector(requested(_:)),
            name: Notification.Name(PanelRequest.notification),
            object: nil,
            suspensionBehavior: .deliverImmediately
        )
        NotificationCenter.default.addObserver(
            self,
            selector: #selector(screensChanged),
            name: NSApplication.didChangeScreenParametersNotification,
            object: nil
        )
    }

    @objc private func requested(_ n: Notification) {
        handle(PanelRequest(payload: n.object as? String))
    }

    @objc private func screensChanged() {
        guard let panel else { return }
        guard let id = screenID, let now = NSScreen.screens.first(where: { Self.displayID($0) == id }) else {
            return dismiss(.screen)
        }
        screen = now
        viewport.visibleSize = now.visibleFrame.size
        let target = state.beginPlacement(size: state.placedSize, visible: now.visibleFrame, mode: currentMode)
        applyFrame(target, to: panel, animated: false)
    }

    func handle(_ request: PanelRequest) {
        if state.toggle(request) {
            show(request)
        } else {
            hide(.action)
        }
    }

    /// Toggles `QuickFloatingPanel` when the user clicks the system menu-bar `NSStatusItem`,
    /// anchoring `.compact` mode beneath `anchorWindow`'s screen rect (`6 pt` below `visibleFrame.maxY`).
    func toggleFromStatusItem(anchorWindow: NSWindow?) {
        if state.shown, panel != nil {
            dismiss(.menu)
            return
        }
        let origin: PanelOrigin
        if let anchorWindow {
            origin = .statusItem(maxX: Double(anchorWindow.frame.maxX))
        } else {
            origin = .centre
        }
        let request = PanelRequest(via: "status-item", origin: origin)
        let preferred = anchorWindow?.screen
            ?? anchorWindow.flatMap { win in NSScreen.screens.first(where: { $0.frame.intersects(win.frame) }) }
        if state.toggle(request) {
            show(request, preferredScreen: preferred)
        }
    }

    /// Synchronously orders out any visible floating panel with zero window animation,
    /// then waits `45 ms` (~5 frames at 120 Hz) before running `fire` so WindowServer settles
    /// on the un-occluded desktop before `bigsurf-field` records `inc.tick` (#882).
    func prepareQuietMark(_ fire: @escaping @MainActor () -> Void) {
        var hidVisibleWindow = false
        panelVisibility.isVisible = false

        if let p = panel {
            hidVisibleWindow = true
            monitors.forEach { NSEvent.removeMonitor($0) }
            monitors = []
            groundView = nil
            panel = nil
            state.dismiss()
            p.animationBehavior = .none
            p.orderOut(nil)
            p.contentView = nil
            model?.showStatus("panel", false)
            log.notice("panel hidden: quiet-mark")
        }

        guard hidVisibleWindow else {
            fire()
            return
        }
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.045) {
            MainActor.assumeIsolated {
                fire()
            }
        }
    }

    func dismiss(_ why: PanelHide = .button) {
        guard state.shown else { return }
        state.dismiss()
        hide(why)
    }

    private var screen: NSScreen?
    private var screenID: CGDirectDisplayID?

    private static func displayID(_ s: NSScreen) -> CGDirectDisplayID? {
        (s.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber)?.uint32Value
    }

    private func chooseScreen() -> NSScreen? {
        let screens = NSScreen.screens
        let builtIn = screens.firstIndex { s in Self.displayID(s).map { CGDisplayIsBuiltin($0) != 0 } ?? false }
        return PanelPlacement.screen(
            state.display,
            frames: screens.map(\.frame),
            builtIn: builtIn,
            pointer: NSEvent.mouseLocation
        ).map { screens[$0] } ?? NSScreen.main
    }

    private var currentMode: PanelExpansionMode {
        model?.tileLayout.expansionMode ?? .compact
    }

    private var currentMaterial: PanelMaterialStyle {
        model?.tileLayout.materialStyle ?? .liquidGlass
    }

    /// Updates the outer `NSVisualEffectView` sibling and `NSPanel` shadow for `mode` and `materialStyle`.
    /// When `materialStyle.usesLiquidGlass` is true, `groundView` is deactivated and hidden while `panel.hasShadow`
    /// is disabled over `backgroundColor = .clear` so zero rectangular backdrop or box shadow appears around tiles (#1054).
    private func applyWindowChrome(mode: PanelExpansionMode, materialStyle: PanelMaterialStyle) {
        guard let panel else { return }
        panel.isOpaque = false
        panel.backgroundColor = .clear
        if materialStyle.usesLiquidGlass {
            if let ground = groundView {
                ground.state = .inactive
                ground.isHidden = true
            }
            panel.hasShadow = false
            panel.invalidateShadow()
        } else {
            if let ground = groundView {
                ground.material = mode == .fullScreen ? .hudWindow : .popover
                ground.maskImage = Self.mask(radius: mode == .fullScreen ? 16 : 24)
                ground.state = .active
                ground.isHidden = false
            }
            panel.hasShadow = true
            panel.invalidateShadow()
        }
    }

    private func applyFrame(_ target: CGRect, to panel: NSPanel, animated: Bool) {
        if animated {
            NSAnimationContext.runAnimationGroup { ctx in
                ctx.duration = 0.22
                ctx.timingFunction = CAMediaTimingFunction(name: .easeInEaseOut)
                panel.animator().setFrame(target, display: true)
            }
        } else {
            panel.setFrame(target, display: true, animate: false)
        }
    }

    private func geometryChanged(_ geo: QuickPanelGeometry) {
        guard let panel, let visible = screen?.visibleFrame else { return }
        guard let update = state.updateGeometry(geo, visible: visible) else { return }
        if update.modeChanged {
            applyWindowChrome(mode: geo.mode, materialStyle: currentMaterial)
        }
        applyFrame(update.frame, to: panel, animated: update.animated)
    }

    private func materialChanged(_ style: PanelMaterialStyle) {
        applyWindowChrome(mode: state.placedMode, materialStyle: style)
    }

    private func show(_ request: PanelRequest, preferredScreen: NSScreen? = nil) {
        screen = preferredScreen ?? chooseScreen()
        screenID = screen.flatMap(Self.displayID)
        guard let model, panel == nil, let visible = screen?.visibleFrame else {
            state.abortShowIfUnopened(hasWindow: panel != nil)
            log.notice("panel not shown via=\(request.via, privacy: .public): no display or already there")
            return
        }
        viewport.visibleSize = visible.size
        let mode = model.tileLayout.expansionMode
        let material = model.tileLayout.materialStyle
        let seedSize = CGSize(width: QuickStyle.width, height: 600)

        let p = QuickFloatingPanel(
            contentRect: NSRect(origin: .zero, size: seedSize),
            styleMask: [.borderless, .nonactivatingPanel],
            backing: .buffered,
            defer: false
        )
        p.isFloatingPanel = true
        p.level = .popUpMenu
        p.collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary, .transient, .ignoresCycle]
        p.hidesOnDeactivate = false
        p.isOpaque = false
        p.backgroundColor = .clear
        p.hasShadow = !material.usesLiquidGlass
        p.isReleasedWhenClosed = false
        p.onCancel = { [weak self] in self?.dismiss(.escape) }

        let container = NSView(frame: NSRect(origin: .zero, size: seedSize))
        container.autoresizesSubviews = true

        let ground = NSVisualEffectView(frame: container.bounds)
        ground.autoresizingMask = [.width, .height]
        ground.blendingMode = .behindWindow
        container.addSubview(ground)
        groundView = ground

        let root = FloatingPanelHostView(
            model: model,
            viewport: viewport,
            visibility: panelVisibility,
            openSettings: { [weak self] in self?.dismiss(); self?.openSettings() },
            openDisplayTest: { [weak self] in
                self?.dismiss()
                self?.openSettings()
                DisplayTestController.shared.paneRequests += 1
            },
            openPane: { [weak self] pane in
                self?.dismiss()
                self?.navigation.request(pane)
                self?.openSettings()
            },
            close: { [weak self] in self?.dismiss() },
            geometryChanged: { [weak self] geo in self?.geometryChanged(geo) },
            materialChanged: { [weak self] updated in
                self?.materialChanged(updated)
            }
        )
        let host = NSHostingView(rootView: root)
        host.frame = container.bounds
        host.autoresizingMask = [.width, .height]
        // Keep `host` as an independent sibling above `ground` (never a subview of `ground`) so hiding
        // `ground` in Liquid Glass / Clear Glass modes leaves `FloatingPanelHostView` onscreen over clear glass.
        container.addSubview(host, positioned: .above, relativeTo: ground)
        p.contentView = container

        panelVisibility.isVisible = true
        panel = p
        applyWindowChrome(mode: mode, materialStyle: material)
        let initialFrame = state.beginPlacement(size: host.fittingSize, visible: visible, mode: mode)
        applyFrame(initialFrame, to: p, animated: false)
        p.alphaValue = 0
        p.orderFrontRegardless()
        p.makeKey()
        NSAnimationContext.runAnimationGroup { context in
            context.duration = 0.16
            p.animator().alphaValue = 1
        }
        if let global = NSEvent.addGlobalMonitorForEvents(
            matching: [.leftMouseDown, .rightMouseDown, .otherMouseDown],
            handler: { [weak self] _ in
                MainActor.assumeIsolated {
                    if let statusFrame = AceStatusBarController.shared.statusItemScreenFrame,
                       statusFrame.insetBy(dx: -2, dy: -2).contains(NSEvent.mouseLocation) {
                        return
                    }
                    self?.dismiss(.outside)
                }
            }
        ) {
            monitors.append(global)
        }
        if let local = NSEvent.addLocalMonitorForEvents(
            matching: [.leftMouseDown, .rightMouseDown, .otherMouseDown],
            handler: { [weak self] event in
                MainActor.assumeIsolated {
                    guard let self, let panel = self.panel else { return }
                    if let statusWindow = AceStatusBarController.shared.statusItemWindow,
                       event.window === statusWindow {
                        return
                    }
                    if event.window !== panel && event.window?.sheetParent !== panel {
                        self.dismiss(.outside)
                    }
                }
                return event
            }
        ) {
            monitors.append(local)
        }
        log.notice("panel shown via=\(request.via, privacy: .public) mode=\(mode.rawValue, privacy: .public) material=\(material.rawValue, privacy: .public) display=\(self.screenID ?? 0, privacy: .public) window=\(p.windowNumber, privacy: .public)")
    }

    private static func mask(radius: CGFloat) -> NSImage {
        let side = radius * 2 + 1
        let image = NSImage(size: NSSize(width: side, height: side), flipped: false) { rect in
            NSColor.black.setFill()
            NSBezierPath(roundedRect: rect, xRadius: radius, yRadius: radius).fill()
            return true
        }
        image.capInsets = NSEdgeInsets(top: radius, left: radius, bottom: radius, right: radius)
        image.resizingMode = .stretch
        return image
    }

    private func hide(_ why: PanelHide) {
        panelVisibility.isVisible = false
        model?.showStatus("panel", false)
        monitors.forEach { NSEvent.removeMonitor($0) }
        monitors = []
        groundView = nil
        guard let p = panel else { return }
        panel = nil
        log.notice("panel hidden: \(why.rawValue, privacy: .public)")
        NSAnimationContext.runAnimationGroup({ context in
            context.duration = 0.12
            p.animator().alphaValue = 0
        }, completionHandler: { p.orderOut(nil); p.contentView = nil })
    }

    var windowNumber: Int? { panel?.windowNumber }
}
