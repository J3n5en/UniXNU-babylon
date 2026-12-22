// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDLiquidGlassUI — Native macOS 27 Liquid Glass Host App,
// Floating Clear-Glass Capsule HUD, Slim Menu Bar Hardware Popover (OPDPopoverView),
// Standalone Control Center Window (OPDMainWindow), and ControlWidget Sync.

import AppKit
import Combine
import Foundation
import SwiftUI

let kCCBlue = Color(red: 0.04, green: 0.52, blue: 1.0)
// Matches macOS 27 ControlCenter.app dark crystal-clear Liquid Glass.
let kCCGlassTint = Color.black.opacity(0.24)

// -----------------------------------------------------------------------------
// Observable ViewModel backed by OPDTouchBridge (IOKit HID + macOS Trackpad Sync)
// -----------------------------------------------------------------------------
@MainActor
final class TouchControlStore: ObservableObject {
    let bridge = OPDTouchBridge()
    let unlockStore = OPDUnlockSettingsStore()
    let fingerprintStore = OPDFingerprintStore()

    @Published var mode: UInt32 = 1
    @Published var modeSeq: UInt32 = 0
    @Published var hidConnected: Bool = false
    @Published var hasExternalHardwareKeyboard: Bool = false

    @Published var trackingScale: Double = 0.875
    @Published var gainMultiplier: Double = 0.94
    @Published var scrollScale: Double = 0.45
    @Published var scrollStepPx: Int32 = 22

    @Published var naturalScroll: Bool = true
    @Published var tapToClick: Bool = true
    @Published var twoFingerRightClick: Bool = true
    @Published var tapDrag: Bool = true
    @Published var inertiaScroll: Bool = true
    @Published var threeFingerVert: Bool = true
    @Published var threeFingerHoriz: Bool = true
    @Published var fourFingerToggle: Bool = true
    @Published var edgeFilter: Bool = true
    @Published var threeFingerDrag: Bool = false
    @Published var threeFingerLookup: Bool = true
    @Published var twoFingerPinch: Bool = true
    @Published var dragLock: Bool = false
    @Published var cornerSecondaryClick: UInt8 = 0
    @Published var swipeNav: Bool = true
    @Published var fourFingerVert: Bool = true
    @Published var fourFingerHoriz: Bool = true
    @Published var rightEdgeNotif: Bool = true
    @Published var showDesktopPinch: Bool = true
    @Published var smartZoom: Bool = true
    @Published var fourFingerSingleTapToggle: Bool = false

    @Published var displayRotationDeg: Int32 = 0
    @Published var autoRotateEnable: Bool = true
    @Published var rotationLocked: Bool = false
    @Published var dynamicVolumeKeys: Bool = true
    @Published var rotationAnimation: Bool = true
    @Published var autoResizeWindowOnRotation: Bool = {
        let ud = UserDefaults.standard
        if ud.object(forKey: "AutoResizeWindowOnRotation") != nil {
            return ud.bool(forKey: "AutoResizeWindowOnRotation")
        }
        return true
    }() {
        didSet {
            onAutoResizeWindowChanged?(autoResizeWindowOnRotation)
        }
    }

    var onModeHUD: ((UInt32) -> Void)?
    var onOrientationHUD: ((Int32, Bool, Bool) -> Void)?
    var onRotationWillChange: ((Int32, @escaping () -> Void) -> Void)?
    var onAutoResizeWindowChanged: ((Bool) -> Void)?
    var onStatusBarUpdate: ((UInt32) -> Void)?
    var onTogglePanel: ((String?) -> Void)?
    var onToggleKeyboard: (() -> Void)?
    var onExternalKeyboardChanged: ((Bool) -> Void)?
    var onLockScreen: (() -> Void)?
    var onControlAction: ((String, String) -> Void)?
    var onBridgeStateSynced: (() -> Void)?

    func start() {
        bridge.onStateChanged = { [weak self] in
            Task { @MainActor in self?.syncFromBridge() }
        }
        bridge.onModeSwitched = { [weak self] newMode in
            Task { @MainActor in
                self?.syncFromBridge()
                self?.onModeHUD?(newMode)
            }
        }
        bridge.onTogglePanelRequested = { [weak self] in
            Task { @MainActor in self?.onTogglePanel?(nil) }
        }
        bridge.onToggleKeyboardRequested = { [weak self] in
            Task { @MainActor in self?.onToggleKeyboard?() }
        }
        bridge.onLockScreenRequested = { [weak self] in
            Task { @MainActor in self?.onLockScreen?() }
        }
        bridge.onExternalKeyboardChanged = { [weak self] connected in
            Task { @MainActor in
                self?.hasExternalHardwareKeyboard = connected
                self?.onExternalKeyboardChanged?(connected)
            }
        }
        bridge.onOrientationHUD = { [weak self] deg, locked, lockOnly in
            Task { @MainActor in
                self?.syncFromBridge()
                self?.onOrientationHUD?(deg, locked, lockOnly)
            }
        }
        bridge.onRotationWillChange = { [weak self] targetDeg, commit in
            Task { @MainActor in
                if let handler = self?.onRotationWillChange {
                    handler(targetDeg, commit)
                } else {
                    commit()
                }
            }
        }
        bridge.onControlAction = { [weak self] action, value in
            Task { @MainActor in
                self?.syncFromBridge()
                self?.onControlAction?(action, value)
            }
        }
        bridge.start()
        syncFromBridge()
    }

    func stop() {
        fingerprintStore.stop()
        bridge.stop()
    }

    func syncFromBridge() {
        mode = bridge.mode
        modeSeq = bridge.modeSeq
        hidConnected = bridge.hidConnected
        hasExternalHardwareKeyboard = bridge.hasExternalHardwareKeyboard
        trackingScale = bridge.trackingScale
        gainMultiplier = bridge.gainMultiplier
        scrollScale = bridge.scrollScale
        scrollStepPx = bridge.scrollStepPx
        naturalScroll = bridge.naturalScroll
        tapToClick = bridge.tapToClick
        twoFingerRightClick = bridge.twoFingerRightClick
        tapDrag = bridge.tapDrag
        inertiaScroll = bridge.inertiaScroll
        threeFingerVert = bridge.threeFingerVert
        threeFingerHoriz = bridge.threeFingerHoriz
        fourFingerToggle = bridge.fourFingerToggle
        edgeFilter = bridge.edgeFilter
        threeFingerDrag = bridge.threeFingerDrag
        threeFingerLookup = bridge.threeFingerLookup
        twoFingerPinch = bridge.twoFingerPinch
        dragLock = bridge.dragLock
        cornerSecondaryClick = bridge.cornerSecondaryClick
        swipeNav = bridge.swipeNav
        fourFingerVert = bridge.fourFingerVert
        fourFingerHoriz = bridge.fourFingerHoriz
        rightEdgeNotif = bridge.rightEdgeNotif
        showDesktopPinch = bridge.showDesktopPinch
        smartZoom = bridge.smartZoom
        fourFingerSingleTapToggle = bridge.fourFingerSingleTapToggle
        displayRotationDeg = bridge.displayRotationDeg
        autoRotateEnable = bridge.autoRotateEnable
        rotationLocked = bridge.rotationLocked
        dynamicVolumeKeys = bridge.dynamicVolumeKeys
        rotationAnimation = bridge.rotationAnimation
        onStatusBarUpdate?(mode)
        onBridgeStateSynced?()
    }

    func selectMode(_ m: UInt32) {
        withAnimation(.snappy(duration: 0.24)) { mode = m }
        bridge.setTouchMode(m)
    }

    func toggleMode() {
        bridge.toggleTouchTrackpadMode()
    }

    func openNativeTrackpadSettings() {
        if let url = URL(string: "x-apple.systempreferences:com.apple.Trackpad-Settings.extension") {
            NSWorkspace.shared.open(url)
        }
    }

    func openAccessibilitySettings() {
        if let url = URL(string: "x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility") {
            NSWorkspace.shared.open(url)
        }
    }

    func confirmAndRebootToAndroid(telemetry: OPDTelemetryStore) {
        let alert = NSAlert()
        alert.alertStyle = .warning
        alert.messageText = "重启回 HyperOS？"
        alert.informativeText = "将通过 kern.unixnu_babylon_reboot=hyperos 一次性切换至原厂 HyperOS（下次正常重启仍默认启动 macOS）。"
        alert.addButton(withTitle: "立即重启回 HyperOS")
        alert.addButton(withTitle: "取消")
        NSApp.activate(ignoringOtherApps: true)
        guard alert.runModal() == .alertFirstButtonReturn else { return }

        let bridge = telemetry.bridge
        DispatchQueue.global(qos: .userInitiated).async {
            var errMsg: NSString? = nil
            let ok = bridge.triggerRebootTarget("hyperos", errorMessage: &errMsg)
            if !ok {
                let detail = (errMsg as String?) ?? "写入 kern.unixnu_babylon_reboot 失败。"
                DispatchQueue.main.async {
                    let fail = NSAlert()
                    fail.alertStyle = .critical
                    fail.messageText = "无法触发重启回 HyperOS"
                    fail.informativeText = detail
                    fail.addButton(withTitle: "好")
                    fail.runModal()
                }
            }
        }
    }
}

// -----------------------------------------------------------------------------
// Floating Clear Liquid Glass Capsule HUD (ZERO Square Corner Lines!)
// -----------------------------------------------------------------------------
struct OPDHUDContent {
    let icon: String
    let title: String
    let subtitle: String
}

@available(macOS 26.0, *)
struct OPDGlassHUDView: View {
    let content: OPDHUDContent

    var body: some View {
        HStack(spacing: 12) {
            ZStack {
                Circle()
                    .fill(Color.white)
                    .frame(width: 40, height: 40)
                Image(systemName: content.icon)
                    .font(.system(size: 18, weight: .semibold))
                    .foregroundStyle(kCCBlue)
            }
            VStack(alignment: .leading, spacing: 2) {
                Text(content.title)
                    .font(.system(size: 15, weight: .semibold))
                    .foregroundStyle(.white)
                    .shadow(color: .black.opacity(0.28), radius: 2, y: 0.5)
                Text(content.subtitle)
                    .font(.system(size: 11, weight: .medium))
                    .foregroundStyle(.white.opacity(0.86))
                    .shadow(color: .black.opacity(0.24), radius: 2, y: 0.5)
                    .lineLimit(1)
            }
            Spacer(minLength: 4)
        }
        .padding(.leading, 12)
        .padding(.trailing, 20)
        .frame(width: 304, height: 64)
        .glassEffect(.clear.tint(kCCGlassTint), in: .capsule)
        .padding(8)
        .environment(\.colorScheme, .dark)
    }
}

@available(macOS 26.0, *)
@MainActor
final class OPDGlassHUDController {
    private let panel: NSPanel
    private let hosting: NSHostingView<OPDGlassHUDView>
    private var hideTimer: Timer?

    init() {
        let rect = NSRect(x: 0, y: 0, width: 320, height: 80)
        panel = NSPanel(
            contentRect: rect,
            styleMask: [.borderless, .nonactivatingPanel],
            backing: .buffered,
            defer: false
        )
        panel.isOpaque = false
        panel.backgroundColor = .clear
        panel.appearance = NSAppearance(named: .darkAqua)
        panel.hasShadow = false
        panel.ignoresMouseEvents = true
        panel.level = NSWindow.Level(rawValue: NSWindow.Level.statusBar.rawValue + 3)
        panel.collectionBehavior = [.canJoinAllSpaces, .transient, .fullScreenAuxiliary, .ignoresCycle]

        let initContent = OPDHUDContent(icon: "hand.point.up.left.fill", title: "直触模式", subtitle: "原生多点触控")
        hosting = NSHostingView(rootView: OPDGlassHUDView(content: initContent))
        hosting.sizingOptions = []
        hosting.frame = rect
        hosting.wantsLayer = true
        hosting.layer?.backgroundColor = NSColor.clear.cgColor
        panel.contentView = hosting
    }

    func show(mode: UInt32, singleTap4f: Bool) {
        let hint = singleTap4f ? "四指轻点" : "四指双击"
        let c: OPDHUDContent
        switch mode {
        case 4:
            c = OPDHUDContent(icon: "rectangle.and.hand.point.up.left.filled", title: "虚拟触控板", subtitle: "单指移动 · 双指滚动 · \(hint)切回")
        case 2:
            c = OPDHUDContent(icon: "cursorarrow", title: "绝对鼠标", subtitle: "兼容指针模式 · \(hint)切触控板")
        default:
            c = OPDHUDContent(icon: "hand.point.up.left.fill", title: "直触模式", subtitle: "原生多点触控 · \(hint)切触控板")
        }
        show(content: c)
    }

    func showOrientation(deg: Int32, locked: Bool, lockToggleOnly: Bool) {
        let label: String
        switch deg {
        case 90:  label = "横屏（90°）"
        case 180: label = "倒置竖屏（180°）"
        case 270: label = "反向横屏（270°）"
        default:  label = "竖屏（0°）"
        }
        let c: OPDHUDContent
        if lockToggleOnly {
            c = OPDHUDContent(
                icon: locked ? "lock.rotation" : "lock.open.rotation",
                title: locked ? "方向已锁定" : "方向锁定已关闭",
                subtitle: locked ? "保持当前 \(label)" : "已恢复随重力自动旋转"
            )
        } else {
            c = OPDHUDContent(
                icon: "rectangle.portrait.rotate",
                title: "已旋转至 \(label)",
                subtitle: locked ? "方向已锁定 · 音量键已同步" : "自动旋转开启 · 触控与音量已对齐"
            )
        }
        show(content: c)
    }

    func show(content: OPDHUDContent) {
        hideTimer?.invalidate()
        hideTimer = nil
        hosting.rootView = OPDGlassHUDView(content: content)
        if let scr = NSScreen.main ?? NSScreen.screens.first {
            let vf = scr.visibleFrame
            panel.setFrameOrigin(NSPoint(x: round(vf.midX - panel.frame.width * 0.5), y: round(vf.minY + 38)))
        }
        panel.alphaValue = 0
        panel.orderFrontRegardless()
        NSAnimationContext.runAnimationGroup { ctx in
            ctx.duration = 0.16
            ctx.timingFunction = CAMediaTimingFunction(name: .easeOut)
            panel.animator().alphaValue = 1.0
        }
        hideTimer = Timer.scheduledTimer(withTimeInterval: 1.45, repeats: false) { [weak self] _ in
            Task { @MainActor [weak self] in
                guard let self else { return }
                NSAnimationContext.runAnimationGroup({ ctx in
                    ctx.duration = 0.28
                    ctx.timingFunction = CAMediaTimingFunction(name: .easeIn)
                    self.panel.animator().alphaValue = 0.0
                }, completionHandler: { [weak self] in
                    Task { @MainActor [weak self] in
                        if let self, self.panel.alphaValue < 0.05 { self.panel.orderOut(nil) }
                    }
                })
            }
        }
    }
}

// -----------------------------------------------------------------------------
// Smooth Full-Screen Rotation Transition Overlay (~220 ms fade)
// -----------------------------------------------------------------------------
@available(macOS 26.0, *)
@MainActor
final class OPDRotationTransitionController {
    private var overlayWindow: NSWindow?

    func performTransition(commit: @escaping () -> Void) {
        guard let scr = NSScreen.main ?? NSScreen.screens.first else { commit(); return }
        let win = NSWindow(contentRect: scr.frame, styleMask: [.borderless], backing: .buffered, defer: false)
        win.isOpaque = false
        win.backgroundColor = NSColor.black.withAlphaComponent(0.01)
        win.hasShadow = false
        win.ignoresMouseEvents = true
        win.level = .screenSaver
        win.collectionBehavior = [.canJoinAllSpaces, .transient, .fullScreenAuxiliary, .ignoresCycle]

        let vev = NSVisualEffectView(frame: NSRect(origin: .zero, size: scr.frame.size))
        vev.material = .hudWindow
        vev.blendingMode = .behindWindow
        vev.state = .active
        vev.autoresizingMask = [.width, .height]
        win.contentView = vev
        win.alphaValue = 0.0
        win.orderFrontRegardless()
        overlayWindow = win

        NSAnimationContext.runAnimationGroup({ ctx in
            ctx.duration = 0.075
            ctx.timingFunction = CAMediaTimingFunction(name: .easeOut)
            win.animator().alphaValue = 0.72
        }, completionHandler: { [weak self] in
            Task { @MainActor [weak self] in
                commit()
                if let newScr = NSScreen.main ?? NSScreen.screens.first {
                    win.setFrame(newScr.frame, display: true)
                }
                DispatchQueue.main.asyncAfter(deadline: .now() + 0.03) {
                    NSAnimationContext.runAnimationGroup({ ctx in
                        ctx.duration = 0.145
                        ctx.timingFunction = CAMediaTimingFunction(name: .easeInEaseOut)
                        win.animator().alphaValue = 0.0
                    }, completionHandler: {
                        Task { @MainActor [weak self] in
                            win.orderOut(nil)
                            if self?.overlayWindow === win { self?.overlayWindow = nil }
                        }
                    })
                }
            }
        })
    }
}

// -----------------------------------------------------------------------------
// AppKit Completely Transparent Floating Popover Panel (ZERO Outer Box!)
// -----------------------------------------------------------------------------
@available(macOS 26.0, *)
final class KeyableGlassPanel: NSPanel {
    override var canBecomeKey: Bool { true }
    override var canBecomeMain: Bool { false }
}

@available(macOS 26.0, *)
@MainActor
final class OPDGlassPanelController {
    private let panel: KeyableGlassPanel
    private let store: TouchControlStore
    private let kbd: OPDKeyboardController
    private let telemetry: OPDTelemetryStore
    private let onOpenMainWindow: (OPDControlCenterSection) -> Void
    private let onToggleKeyboard: () -> Void
    private let onDismiss: () -> Void
    private var hosting: NSHostingView<OPDPopoverView>?
    private var globalMonitor: Any?
    private var localMonitor: Any?
    private weak var anchorButton: NSStatusBarButton?
    private var measuredHeight: CGFloat = 282
    private let onVisibilityChanged: (Bool) -> Void

    var isVisible: Bool { panel.isVisible }

    init(store: TouchControlStore,
         kbd: OPDKeyboardController,
         telemetry: OPDTelemetryStore,
         onOpenMainWindow: @escaping (OPDControlCenterSection) -> Void,
         onToggleKeyboard: @escaping () -> Void,
         onDismiss: @escaping () -> Void,
         onVisibilityChanged: @escaping (Bool) -> Void) {
        self.store = store
        self.kbd = kbd
        self.telemetry = telemetry
        self.onOpenMainWindow = onOpenMainWindow
        self.onToggleKeyboard = onToggleKeyboard
        self.onDismiss = onDismiss
        self.onVisibilityChanged = onVisibilityChanged
        let initRect = NSRect(x: 0, y: 0, width: 348, height: 316)
        panel = KeyableGlassPanel(
            contentRect: initRect,
            styleMask: [.borderless, .nonactivatingPanel],
            backing: .buffered,
            defer: false
        )
        panel.isOpaque = false
        panel.backgroundColor = .clear
        panel.appearance = NSAppearance(named: .darkAqua)
        panel.hasShadow = false
        panel.level = NSWindow.Level(rawValue: Int(CGWindowLevelForKey(.assistiveTechHighWindow)) + 1)
        panel.collectionBehavior = [.canJoinAllSpaces, .transient, .fullScreenAuxiliary, .ignoresCycle]
    }

    private func mountHostingIfNeeded() {
        guard hosting == nil else { return }
        let root = OPDPopoverView(
            store: store,
            kbd: kbd,
            telemetry: telemetry,
            live: telemetry.liveFeed,
            onDismiss: onDismiss,
            onOpenMainWindow: onOpenMainWindow,
            onToggleKeyboard: onToggleKeyboard,
            onHeightChange: { [weak self] newH in
                Task { @MainActor [weak self] in
                    guard let self, self.panel.isVisible, newH > 120 else { return }
                    let targetH = ceil(newH)
                    if abs(targetH - self.measuredHeight) >= 1 {
                        self.measuredHeight = targetH
                        self.relayout()
                    }
                }
            }
        )
        let hv = NSHostingView(rootView: root)
        hv.sizingOptions = []
        hv.wantsLayer = true
        hv.layer?.backgroundColor = NSColor.clear.cgColor
        panel.contentView = hv
        hosting = hv
    }

    private func unmountHosting() {
        panel.contentView = nil
        hosting = nil
    }

    func show(relativeTo button: NSStatusBarButton?) {
        anchorButton = button
        mountHostingIfNeeded()
        relayout()
        panel.alphaValue = 0
        panel.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)
        onVisibilityChanged(true)
        NSAnimationContext.runAnimationGroup { ctx in
            ctx.duration = 0.16
            ctx.timingFunction = CAMediaTimingFunction(name: .easeOut)
            panel.animator().alphaValue = 1.0
        }
        installDismissMonitors()
    }

    func hide() {
        removeDismissMonitors()
        onVisibilityChanged(false)
        guard panel.isVisible else {
            unmountHosting()
            return
        }
        NSAnimationContext.runAnimationGroup({ ctx in
            ctx.duration = 0.12
            panel.animator().alphaValue = 0.0
        }, completionHandler: { [weak self] in
            Task { @MainActor [weak self] in
                guard let self else { return }
                if self.panel.alphaValue < 0.05 {
                    self.panel.orderOut(nil)
                    self.anchorButton?.highlight(false)
                    // Release SwiftUI NSHostingView while hidden so AG::Graph has 0 background nodes!
                    self.unmountHosting()
                }
            }
        })
    }

    private func relayout() {
        let w: CGFloat = 348
        let scr = anchorButton?.window?.screen ?? NSScreen.main ?? NSScreen.screens.first
        let maxH: CGFloat = scr.map { $0.visibleFrame.height - 16 } ?? 640
        let h: CGFloat = min(max(measuredHeight, 220), maxH)

        var x: CGFloat = 200
        var y: CGFloat = 300
        if let scr {
            let vf = scr.visibleFrame
            x = min(max(vf.maxX - w - 6, vf.minX + 6), vf.maxX - w - 6)
            y = max(vf.maxY - h - 4, vf.minY + 10)
        }
        panel.setFrame(NSRect(x: round(x), y: round(y), width: w, height: h), display: true)
        hosting?.frame = NSRect(x: 0, y: 0, width: w, height: h)
    }

    private func installDismissMonitors() {
        removeDismissMonitors()
        globalMonitor = NSEvent.addGlobalMonitorForEvents(matching: [.leftMouseDown, .rightMouseDown]) { [weak self] _ in
            Task { @MainActor [weak self] in self?.hide() }
        }
        localMonitor = NSEvent.addLocalMonitorForEvents(matching: [.keyDown]) { [weak self] ev in
            if ev.keyCode == 53 { self?.hide(); return nil }
            return ev
        }
    }

    private func removeDismissMonitors() {
        if let m = globalMonitor { NSEvent.removeMonitor(m); globalMonitor = nil }
        if let m = localMonitor  { NSEvent.removeMonitor(m); localMonitor = nil }
    }
}

// -----------------------------------------------------------------------------
// AppDelegate + Entry Point
// -----------------------------------------------------------------------------
@available(macOS 26.0, *)
@MainActor
final class OPDTouchAppDelegate: NSObject, NSApplicationDelegate {
    private let store = TouchControlStore()
    private let telemetry = OPDTelemetryStore()
    private var kbdController: OPDKeyboardController?
    private var focusMonitor: OPDFocusMonitor?
    private var statusItem: NSStatusItem?
    private var keyboardStatusItem: NSStatusItem?
    private var hudController: OPDGlassHUDController?
    private var panelController: OPDGlassPanelController?
    private var mainWindowController: OPDMainWindowController?
    private var transitionController: OPDRotationTransitionController?
    private var windowAdapter: OPDRotationWindowAdapter?
    private var lockKeyMonitor: Any?
    private var sessionActiveObserver: NSObjectProtocol?
    private var screensDidSleepObserver: NSObjectProtocol?
    private var screensDidWakeObserver: NSObjectProtocol?
    private var willSleepObserver: NSObjectProtocol?
    private var didWakeObserver: NSObjectProtocol?
    private var loginWindowKbdStarted = false

    private static var isLoginWindowSession: Bool {
        geteuid() < 500
    }

    func applicationDidFinishLaunching(_ notification: Notification) {
        // Single-instance guard
        if let bid = Bundle.main.bundleIdentifier {
            let myPid = ProcessInfo.processInfo.processIdentifier
            for app in NSRunningApplication.runningApplications(withBundleIdentifier: bid) where app.processIdentifier != myPid {
                app.terminate()
            }
        }

        let kbd = OPDKeyboardController(bridge: store.bridge)
        let focus = OPDFocusMonitor(keyboard: kbd, bridge: store.bridge)
        kbd.focusMonitor = focus
        kbdController = kbd
        focusMonitor = focus
        kbd.onManualDismiss = { [weak focus] in focus?.noteManualDismiss() }
        kbd.onAutoPopupSettingChanged = { [weak focus] _ in focus?.refreshSettingAndTrust() }

        // Warm babylon-unlockd authdbEnabled cache & login.framework off main thread
        OPDUnlockDaemonClient.primeCacheAsync()
        focus.onScreenLockedDetected = { [weak self] in
            self?.redirectNativeLockToOPDUnlock(source: "secure_watch")
        }

        kbd.onVisibilityChanged = { [weak self] _ in
            Task { @MainActor [weak self] in
                self?.syncControlWidgets()
                self?.updateKeyboardStatusItem()
            }
        }

        hudController = OPDGlassHUDController()
        transitionController = OPDRotationTransitionController()
        let adapter = OPDRotationWindowAdapter()
        adapter.isEnabled = store.autoResizeWindowOnRotation
        windowAdapter = adapter
        mainWindowController = OPDMainWindowController(
            store: store,
            kbd: kbd,
            telemetry: telemetry,
            onWindowOpenChanged: { [weak self] isOpen in
                self?.updateActivationPolicy(windowVisible: isOpen)
            },
            onTelemetryDemandChanged: { [weak self] needTelemetry, interval in
                self?.telemetry.setMainWindowVisible(needTelemetry, telemetryInterval: interval)
            }
        )
        adapter.localMainWindowProvider = { [weak self] in self?.mainWindowController?.currentWindow }
        store.onAutoResizeWindowChanged = { [weak adapter] enabled in
            adapter?.isEnabled = enabled
        }
        store.bridge.onBeforeDisplayRotation = { [weak adapter] _ in
            if Thread.isMainThread {
                MainActor.assumeIsolated { adapter?.capturePreRotationSnapshot() }
            } else {
                Task { @MainActor [weak adapter] in adapter?.capturePreRotationSnapshot() }
            }
        }
        panelController = OPDGlassPanelController(
            store: store,
            kbd: kbd,
            telemetry: telemetry,
            onOpenMainWindow: { [weak self] sec in self?.mainWindowController?.show(section: sec) },
            onToggleKeyboard: { [weak self] in self?.kbdController?.toggle() },
            onDismiss: { [weak self] in self?.panelController?.hide() },
            onVisibilityChanged: { [weak self] vis in self?.telemetry.setPopoverVisible(vis) }
        )
        setupStatusItem()
        setupKeyboardStatusItem()

        telemetry.onMenuBarMetricsChanged = { [weak self] _ in
            guard let self else { return }
            self.updateStatusIcon(mode: self.store.mode)
        }
        telemetry.onControlSwitchesChanged = { [weak self] in
            self?.syncControlWidgets()
        }

        store.onModeHUD = { [weak self] mode in
            guard let self else { return }
            self.hudController?.show(mode: mode, singleTap4f: self.store.fourFingerSingleTapToggle)
        }
        store.onOrientationHUD = { [weak self] deg, locked, lockOnly in
            guard let self else { return }
            self.hudController?.showOrientation(deg: deg, locked: locked, lockToggleOnly: lockOnly)
        }
        store.onRotationWillChange = { [weak self] _, commit in
            guard let self, let tc = self.transitionController else { commit(); return }
            self.panelController?.hide()
            tc.performTransition(commit: commit)
        }
        store.onStatusBarUpdate = { [weak self] mode in
            self?.updateStatusIcon(mode: mode)
        }
        store.onBridgeStateSynced = { [weak self] in
            self?.syncControlWidgets()
        }
        store.onTogglePanel = { [weak self] _ in self?.togglePanel() }
        store.onToggleKeyboard = { [weak self] in self?.kbdController?.toggle() }
        store.onLockScreen = { [weak self] in
            self?.panelController?.hide()
            self?.kbdController?.hide(animated: false, manual: false)
            OPDUnlockDaemonClient.triggerLockScreen()
        }
        store.onExternalKeyboardChanged = { [weak self] connected in
            guard let self, let kbd = self.kbdController else { return }
            kbd.notifyExternalKeyboardChanged(connected)
            self.updateKeyboardStatusItem()
            if connected && kbd.silenceOnExternalKeyboard && kbd.isVisible {
                kbd.hide(animated: true, manual: false)
            }
        }
        store.onControlAction = { [weak self] action, value in
            guard let self else { return }
            switch action {
            case "keyboard":
                let want = (value == "1")
                if want != (self.kbdController?.isVisible ?? false) {
                    self.kbdController?.toggle()
                }
            case "display_mode":
                self.telemetry.switchDisplay(value)
            case "charge_limit":
                self.telemetry.setChargeLimit(enabled: value == "1")
            case "power_mode":
                if let m = Int(value), m >= 0 && m <= 2 {
                    self.telemetry.setPowerMode(m)
                }
            case "vsync_hz":
                if let hz = Int(value), hz == 60 || hz == 120 {
                    self.telemetry.setVsyncHz(hz)
                }
            case "auto_fold":
                self.telemetry.setAutoFold(value == "1")
            case "auto_brightness":
                self.telemetry.autoBrightnessEnabled = (value == "1")
            default:
                break
            }
            self.syncControlWidgets()
        }

        let dnc = DistributedNotificationCenter.default()
        dnc.addObserver(forName: Notification.Name("org.unixnu.opdtouch.OpenWindow"), object: nil, queue: .main) { [weak self] note in
            let raw = (note.object as? String) ?? "overview"
            let sec = OPDControlCenterSection(rawValue: raw) ?? .overview
            Task { @MainActor [weak self] in
                self?.panelController?.hide()
                self?.mainWindowController?.show(section: sec)
            }
        }
        dnc.addObserver(forName: Notification.Name("org.unixnu.opdtouch.HidePanel"), object: nil, queue: .main) { [weak self] _ in
            Task { @MainActor [weak self] in
                self?.panelController?.hide()
                self?.statusItem?.button?.highlight(false)
            }
        }
        dnc.addObserver(forName: Notification.Name("org.unixnu.opdtouch.SetAutoResizeWindow"), object: nil, queue: .main) { [weak self] note in
            let obj = (note.object as? String) ?? "1"
            let on = (obj == "1" || obj.lowercased() == "true" || obj.lowercased() == "on")
            Task { @MainActor [weak self] in
                self?.store.autoResizeWindowOnRotation = on
            }
        }

        // Triple lock-screen interception (Path 2B):
        // Use .deliverImmediately (NOT default .coalesce) so distnoted never holds
        // com.apple.screenIsLocked until the user wakes/taps the native lock screen!
        dnc.addObserver(
            self,
            selector: #selector(handleScreenIsLockedNotification(_:)),
            name: Notification.Name("com.apple.screenIsLocked"),
            object: nil,
            suspensionBehavior: .deliverImmediately
        )
        dnc.addObserver(
            self,
            selector: #selector(handleScreenIsUnlockedNotification(_:)),
            name: Notification.Name("com.apple.screenIsUnlocked"),
            object: nil,
            suspensionBehavior: .deliverImmediately
        )
        let wsCenter = NSWorkspace.shared.notificationCenter
        sessionActiveObserver = wsCenter.addObserver(
            forName: NSWorkspace.sessionDidBecomeActiveNotification,
            object: nil,
            queue: .main
        ) { _ in
            OPDUnlockDaemonClient.resetLockSwitchLatch(source: "session_active")
        }
        screensDidSleepObserver = wsCenter.addObserver(
            forName: NSWorkspace.screensDidSleepNotification,
            object: nil,
            queue: .main
        ) { _ in
            OPDUnlockDaemonClient.noteScreensDidSleep(source: "screens_did_sleep")
        }
        willSleepObserver = wsCenter.addObserver(
            forName: NSWorkspace.willSleepNotification,
            object: nil,
            queue: .main
        ) { _ in
            OPDUnlockDaemonClient.noteScreensDidSleep(source: "will_sleep")
        }
        screensDidWakeObserver = wsCenter.addObserver(
            forName: NSWorkspace.screensDidWakeNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            OPDUnlockDaemonClient.noteScreensDidWake(source: "screens_did_wake") { [weak self] in
                self?.panelController?.hide()
                if self?.kbdController?.isVisible == true {
                    self?.kbdController?.hide(animated: false, manual: false)
                }
            }
        }
        didWakeObserver = wsCenter.addObserver(
            forName: NSWorkspace.didWakeNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            OPDUnlockDaemonClient.noteScreensDidWake(source: "did_wake") { [weak self] in
                self?.panelController?.hide()
                if self?.kbdController?.isVisible == true {
                    self?.kbdController?.hide(animated: false, manual: false)
                }
            }
        }
        // Best-effort instant intercept of Ctrl+Cmd+Q before macOS renders native LockScreen
        lockKeyMonitor = NSEvent.addGlobalMonitorForEvents(matching: [.keyDown]) { [weak self] ev in
            let flags = ev.modifierFlags.intersection(.deviceIndependentFlagsMask)
            if ev.keyCode == 12 && flags == [.control, .command] {
                Task { @MainActor [weak self] in
                    self?.redirectNativeLockToOPDUnlock(source: "ctrl_cmd_q")
                }
            }
        }
        opdKbdPerfLog("[kbd-lock] lock interceptors armed (screenIsLocked + Ctrl+Cmd+Q + CGSSessionScreenIsLocked)")

        store.start()
        adapter.start()
        kbd.start()
        focus.start()
        telemetry.reconcilePolling()
        syncControlWidgets()
        updateKeyboardStatusItem()
    }

    func applicationShouldHandleReopen(_ sender: NSApplication, hasVisibleWindows flag: Bool) -> Bool {
        if !flag {
            mainWindowController?.show(section: .overview)
        }
        return true
    }

    @objc private func handleScreenIsLockedNotification(_ note: Notification) {
        Task { @MainActor [weak self] in
            self?.redirectNativeLockToOPDUnlock(source: "dist_screenIsLocked")
        }
    }

    @objc private func handleScreenIsUnlockedNotification(_ note: Notification) {
        Task { @MainActor in
            if let dict = CGSessionCopyCurrentDictionary() as? [String: Any],
               let onConsole = dict[kCGSessionOnConsoleKey as String] as? Bool,
               !onConsole {
                return
            }
            OPDUnlockDaemonClient.resetLockSwitchLatch(source: "dist_screenIsUnlocked")
        }
    }

    private func redirectNativeLockToOPDUnlock(source: String) {
        panelController?.hide()
        kbdController?.hide(animated: false, manual: false)
        OPDUnlockDaemonClient.switchToLoginWindowIfAuthDBEnabled(source: source)
    }

    func applicationWillTerminate(_ notification: Notification) {
        DistributedNotificationCenter.default().removeObserver(self)
        let wsCenter = NSWorkspace.shared.notificationCenter
        if let obs = sessionActiveObserver {
            wsCenter.removeObserver(obs)
            sessionActiveObserver = nil
        }
        if let obs = screensDidSleepObserver {
            wsCenter.removeObserver(obs)
            screensDidSleepObserver = nil
        }
        if let obs = willSleepObserver {
            wsCenter.removeObserver(obs)
            willSleepObserver = nil
        }
        if let obs = screensDidWakeObserver {
            wsCenter.removeObserver(obs)
            screensDidWakeObserver = nil
        }
        if let obs = didWakeObserver {
            wsCenter.removeObserver(obs)
            didWakeObserver = nil
        }
        if let m = lockKeyMonitor {
            NSEvent.removeMonitor(m)
            lockKeyMonitor = nil
        }
        if let item = keyboardStatusItem {
            NSStatusBar.system.removeStatusItem(item)
            keyboardStatusItem = nil
        }
        telemetry.stop()
        focusMonitor?.stop()
        kbdController?.stop()
        windowAdapter?.stop()
        store.stop()
    }

    private func updateActivationPolicy(windowVisible: Bool) {
        NSApp.setActivationPolicy(windowVisible ? .regular : .accessory)
        if windowVisible {
            NSApp.activate(ignoringOtherApps: true)
        }
    }

    private func syncControlWidgets() {
        store.bridge.syncControlWidgetState(
            withKeyboardVisible: kbdController?.isVisible ?? false,
            displayMode: Int32(telemetry.displayMode),
            chargeLimitOn: telemetry.chargeLimitOn,
            chargeLimitPct: Int32(telemetry.chargeLimitPct),
            powerMode: Int32(telemetry.powerMode)
        )
    }

    private func setupStatusItem() {
        let item = NSStatusBar.system.statusItem(withLength: NSStatusItem.variableLength)
        if let btn = item.button {
            btn.target = self
            btn.action = #selector(onStatusBarClicked(_:))
            btn.sendAction(on: [.leftMouseUp, .rightMouseUp])
        }
        statusItem = item
        updateStatusIcon(mode: store.mode)
    }

    private func setupKeyboardStatusItem() {
        let item = NSStatusBar.system.statusItem(withLength: NSStatusItem.squareLength)
        item.autosaveName = "OPDVirtualKeyboardStatusItem"
        item.isVisible = false // Revealed by updateKeyboardStatusItem() after store.start() to avoid flash when external keyboard is attached
        if let btn = item.button {
            btn.target = self
            btn.action = #selector(onKeyboardStatusBarClicked(_:))
            btn.sendAction(on: [.leftMouseUp])
            btn.imagePosition = .imageOnly
        }
        keyboardStatusItem = item
    }

    private func updateKeyboardStatusItem() {
        guard let item = keyboardStatusItem else { return }
        let hasExt = store.bridge.hasExternalHardwareKeyboard
        item.isVisible = !hasExt
        guard !hasExt, let btn = item.button else { return }
        let visible = kbdController?.isVisible ?? false
        let sym = visible ? "keyboard.chevron.compact.down" : "keyboard"
        let desc = visible ? "收起虚拟键盘" : "呼出虚拟键盘"
        let cfg = NSImage.SymbolConfiguration(pointSize: 14.5, weight: .medium)
        if let img = NSImage(systemSymbolName: sym, accessibilityDescription: desc)?.withSymbolConfiguration(cfg) {
            img.isTemplate = true
            btn.image = img
        }
        btn.toolTip = visible ? "点击收起虚拟键盘" : "点击呼出虚拟键盘"
    }

    @objc private func onKeyboardStatusBarClicked(_ sender: Any?) {
        guard !store.bridge.hasExternalHardwareKeyboard else {
            updateKeyboardStatusItem()
            return
        }
        panelController?.hide()
        kbdController?.toggle()
    }

    private func updateStatusIcon(mode: UInt32) {
        guard let btn = statusItem?.button else { return }
        let sym: String
        let desc: String
        switch mode {
        case 4:  sym = "rectangle.and.hand.point.up.left.filled"; desc = "虚拟触控板"
        case 2:  sym = "cursorarrow"; desc = "绝对鼠标"
        default: sym = "hand.point.up.left.fill"; desc = "直触模式"
        }
        let cfg = NSImage.SymbolConfiguration(pointSize: 14.0, weight: .medium)
        if let img = NSImage(systemSymbolName: sym, accessibilityDescription: desc)?.withSymbolConfiguration(cfg) {
            img.isTemplate = true
            btn.image = img
        }
        let metrics = telemetry.menuBarMetricsTitle
        if !metrics.isEmpty {
            btn.imagePosition = .imageLeading
            btn.title = " " + metrics
            btn.font = NSFont.monospacedDigitSystemFont(ofSize: 11.5, weight: .medium)
        } else {
            btn.imagePosition = .imageOnly
            btn.title = ""
        }
        btn.toolTip = "MIX Fold 3 控制中心（当前：\(desc) · 左键速览 · 右键切换模式）"
    }

    @objc private func onStatusBarClicked(_ sender: Any?) {
        if let ev = NSApp.currentEvent,
           ev.type == .rightMouseUp || ev.modifierFlags.contains(.option) {
            panelController?.hide()
            store.toggleMode()
            return
        }
        togglePanel()
    }

    private func togglePanel() {
        guard let panelController else { return }
        if panelController.isVisible {
            panelController.hide()
            statusItem?.button?.highlight(false)
        } else {
            store.bridge.refreshNow()
            statusItem?.button?.highlight(true)
            panelController.show(relativeTo: statusItem?.button)
        }
    }
}

@main
struct OPDTouchControlMain {
    static func main() {
        let args = CommandLine.arguments
        if args.count >= 3 && args[1] == "--set-mode" {
            OPDTouchBridge.postRemoteCommand("org.unixnu.opdtouch.SetMode", object: args[2]); return
        }
        if args.count >= 2 && args[1] == "--toggle-panel" {
            OPDTouchBridge.postRemoteCommand("org.unixnu.opdtouch.TogglePanel", object: nil); return
        }
        if args.count >= 2 && args[1] == "--hide-panel" {
            OPDTouchBridge.postRemoteCommand("org.unixnu.opdtouch.HidePanel", object: nil); return
        }
        if args.count >= 2 && args[1] == "--open-window" {
            let sec = args.count >= 3 ? args[2] : "overview"
            OPDTouchBridge.postRemoteCommand("org.unixnu.opdtouch.OpenWindow", object: sec); return
        }
        if args.count >= 3 && args[1] == "--set-rotation" {
            OPDTouchBridge.postRemoteCommand("org.unixnu.opdtouch.SetRotation", object: args[2]); return
        }
        if args.count >= 2 && args[1] == "--toggle-rotation-lock" {
            OPDTouchBridge.postRemoteCommand("org.unixnu.opdtouch.ToggleRotationLock", object: args.count >= 3 ? args[2] : nil); return
        }
        if args.count >= 3 && args[1] == "--set-auto-rotate" {
            OPDTouchBridge.postRemoteCommand("org.unixnu.opdtouch.SetAutoRotate", object: args[2]); return
        }
        if args.count >= 3 && args[1] == "--set-auto-resize-window" {
            OPDTouchBridge.postRemoteCommand("org.unixnu.opdtouch.SetAutoResizeWindow", object: args[2]); return
        }
        if args.count >= 3 && args[1] == "--control-action" {
            OPDTouchBridge.postRemoteCommand("org.unixnu.opdtouch.ControlAction", object: args[2]); return
        }
        if args.count >= 3 && args[1] == "--set-power-mode" {
            OPDTouchBridge.postRemoteCommand("org.unixnu.opdtouch.ControlAction", object: "power_mode=\(args[2])"); return
        }
        if args.count >= 2 && args[1] == "--show-keyboard" {
            OPDTouchBridge.postRemoteCommand("org.unixnu.opdkbd.Command", object: "show"); return
        }
        if args.count >= 2 && args[1] == "--hide-keyboard" {
            OPDTouchBridge.postRemoteCommand("org.unixnu.opdkbd.Command", object: "hide"); return
        }
        if args.count >= 2 && args[1] == "--toggle-keyboard" {
            OPDTouchBridge.postRemoteCommand("org.unixnu.opdkbd.Command", object: "toggle"); return
        }
        if args.count >= 3 && args[1] == "--kbd-cmd" {
            OPDTouchBridge.postRemoteCommand("org.unixnu.opdkbd.Command", object: args[2]); return
        }
        if #available(macOS 26.0, *) {
            redirectLogsIfNeeded()
            MainActor.assumeIsolated {
                let app = NSApplication.shared
                app.setActivationPolicy(.accessory)
                let delegate = OPDTouchAppDelegate()
                app.delegate = delegate
                withExtendedLifetime(delegate) { app.run() }
            }
        }
    }

    /// Redirects stdout/stderr to /tmp/opd-touch-ui.log when launched without a tty or regular
    /// file redirection (e.g. via launchd). Done in-process instead of LaunchAgent StandardOutPath
    /// so a root-owned 0644 file created during LoginWindow never causes launchd to loop with
    /// EX_CONFIG (78) for the Aqua user session (uid 501).
    private static func redirectLogsIfNeeded() {
        let primary = "/tmp/babylon-touch-ui.log"
        if geteuid() < 500 {
            _ = chmod(primary, mode_t(0o666))
        }
        if isatty(STDOUT_FILENO) != 0 { return }
        var st = stat()
        if fstat(STDOUT_FILENO, &st) == 0 && (st.st_mode & S_IFMT) == S_IFREG {
            return
        }
        let flags = O_WRONLY | O_CREAT | O_APPEND
        var fd = open(primary, flags, mode_t(0o666))
        if fd >= 0 && geteuid() < 500 {
            _ = fchmod(fd, mode_t(0o666))
        }
        if fd < 0 {
            let fallback = "/tmp/opd-touch-ui-\(geteuid()).log"
            fd = open(fallback, flags, mode_t(0o644))
        }
        if fd >= 0 {
            _ = dup2(fd, STDOUT_FILENO)
            _ = dup2(fd, STDERR_FILENO)
            if fd > STDERR_FILENO {
                close(fd)
            }
        }
    }
}
