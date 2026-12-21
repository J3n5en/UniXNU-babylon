// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native AppKit macOS 27 Liquid Glass "MIX Fold 3 控制中心" Main Window
// Built on pure AppKit NSSplitViewController + .sourceList Liquid Glass sidebar +
// static NSToolbar + 6 lazily-mounted non-nested NSHostingController tabs switched
// via isHidden inside CATransaction.setDisableActions(true) (eliminates tab-switch
// lag, KVD/ToolbarBridge churn, and nested NSHostingView _MovableLock deadlocks).

import AppKit
import Combine
import SwiftUI

enum OPDControlCenterSection: String, CaseIterable, Identifiable {
    case overview
    case touch
    case keyboard
    case unlock
    case display
    case power

    var id: String { rawValue }
    var title: String {
        switch self {
        case .overview: return "硬件总览"
        case .touch:    return "触控与手势"
        case .keyboard: return "虚拟键盘"
        case .unlock:   return "触控与指纹解锁"
        case .display:  return "显示与传感"
        case .power:    return "电源与系统"
        }
    }
    var symbol: String {
        switch self {
        case .overview: return "gauge.with.dots.needle.67percent"
        case .touch:    return "hand.point.up.left.and.text"
        case .keyboard: return "keyboard"
        case .unlock:   return "lock.shield.fill"
        case .display:  return "display"
        case .power:    return "battery.75percent"
        }
    }
}

// MARK: - Native AppKit Liquid Glass Sidebar (Zero SwiftUI Diffing)

@available(macOS 26.0, *)
@MainActor
private final class OPDSidebarViewController: NSViewController, NSTableViewDataSource, NSTableViewDelegate {
    private let sections = OPDControlCenterSection.allCases
    private let tableView = NSTableView()
    private let scrollView = NSScrollView()
    private var isSyncingSelection = false
    var onSelect: ((OPDControlCenterSection) -> Void)?

    override func loadView() {
        let col = NSTableColumn(identifier: NSUserInterfaceItemIdentifier("section"))
        col.resizingMask = .autoresizingMask
        tableView.addTableColumn(col)
        tableView.headerView = nil
        tableView.style = .sourceList
        tableView.rowSizeStyle = .custom
        tableView.rowHeight = 32
        tableView.intercellSpacing = NSSize(width: 0, height: 2)
        tableView.allowsEmptySelection = false
        tableView.allowsMultipleSelection = false
        tableView.backgroundColor = .clear
        tableView.floatsGroupRows = false
        tableView.dataSource = self
        tableView.delegate = self

        scrollView.documentView = tableView
        scrollView.drawsBackground = false
        scrollView.hasVerticalScroller = false
        scrollView.hasHorizontalScroller = false
        scrollView.borderType = .noBorder
        scrollView.automaticallyAdjustsContentInsets = true
        self.view = scrollView
    }

    func selectSection(_ section: OPDControlCenterSection) {
        guard let idx = sections.firstIndex(of: section) else { return }
        if tableView.selectedRow == idx { return }
        isSyncingSelection = true
        tableView.selectRowIndexes(IndexSet(integer: idx), byExtendingSelection: false)
        isSyncingSelection = false
    }

    func numberOfRows(in tableView: NSTableView) -> Int {
        sections.count
    }

    func tableView(_ tableView: NSTableView, viewFor tableColumn: NSTableColumn?, row: Int) -> NSView? {
        guard row >= 0 && row < sections.count else { return nil }
        let sec = sections[row]
        let cellID = NSUserInterfaceItemIdentifier("OPDSidebarRowCell")
        let cell: NSTableCellView
        if let reused = tableView.makeView(withIdentifier: cellID, owner: self) as? NSTableCellView {
            cell = reused
        } else {
            cell = NSTableCellView()
            cell.identifier = cellID

            let iv = NSImageView()
            iv.translatesAutoresizingMaskIntoConstraints = false
            iv.imageScaling = .scaleProportionallyDown
            iv.contentTintColor = .controlAccentColor
            cell.addSubview(iv)
            cell.imageView = iv

            let tf = NSTextField(labelWithString: "")
            tf.translatesAutoresizingMaskIntoConstraints = false
            tf.font = NSFont.systemFont(ofSize: 13, weight: .regular)
            tf.lineBreakMode = .byTruncatingTail
            cell.addSubview(tf)
            cell.textField = tf

            NSLayoutConstraint.activate([
                iv.leadingAnchor.constraint(equalTo: cell.leadingAnchor, constant: 6),
                iv.centerYAnchor.constraint(equalTo: cell.centerYAnchor),
                iv.widthAnchor.constraint(equalToConstant: 20),
                iv.heightAnchor.constraint(equalToConstant: 20),
                tf.leadingAnchor.constraint(equalTo: iv.trailingAnchor, constant: 7),
                tf.trailingAnchor.constraint(equalTo: cell.trailingAnchor, constant: -6),
                tf.centerYAnchor.constraint(equalTo: cell.centerYAnchor),
            ])
        }
        cell.textField?.stringValue = sec.title
        cell.imageView?.image = NSImage(systemSymbolName: sec.symbol, accessibilityDescription: sec.title)
        return cell
    }

    func tableViewSelectionDidChange(_ notification: Notification) {
        guard !isSyncingSelection else { return }
        let row = tableView.selectedRow
        guard row >= 0 && row < sections.count else { return }
        onSelect?(sections[row])
    }
}

// MARK: - Lazily-Mounted Non-Nested Tab Detail Container

@available(macOS 26.0, *)
@MainActor
private final class OPDPersistentDetailRootView: NSView {
    weak var activeChildView: NSView?

    override func layout() {
        super.layout()
        if let active = activeChildView, active.frame != bounds {
            active.frame = bounds
        }
    }
}

@available(macOS 26.0, *)
@MainActor
private final class OPDPersistentTabDetailViewController: NSViewController {
    private let store: TouchControlStore
    private let kbd: OPDKeyboardController
    private let telemetry: OPDTelemetryStore
    private let rootContainer = OPDPersistentDetailRootView()
    private var controllers: [OPDControlCenterSection: NSViewController] = [:]
    private(set) var activeSection: OPDControlCenterSection?

    init(store: TouchControlStore, kbd: OPDKeyboardController, telemetry: OPDTelemetryStore) {
        self.store = store
        self.kbd = kbd
        self.telemetry = telemetry
        super.init(nibName: nil, bundle: nil)
    }

    @available(*, unavailable)
    required init?(coder: NSCoder) { fatalError() }

    override func loadView() {
        rootContainer.autoresizingMask = [.width, .height]
        self.view = rootContainer
    }

    func select(_ section: OPDControlCenterSection) {
        let changed = (activeSection != section)
        activeSection = section

        let targetVC: NSViewController
        if let existing = controllers[section] {
            targetVC = existing
        } else {
            let hosting = makeHostingController(for: section)
            hosting.sizingOptions = []
            addChild(hosting)
            let v = hosting.view
            v.translatesAutoresizingMaskIntoConstraints = true
            v.autoresizingMask = [.width, .height]
            v.frame = rootContainer.bounds
            rootContainer.addSubview(v)
            controllers[section] = hosting
            targetVC = hosting
        }

        if targetVC.view.frame != rootContainer.bounds {
            targetVC.view.frame = rootContainer.bounds
        }
        rootContainer.activeChildView = targetVC.view

        CATransaction.begin()
        CATransaction.setDisableActions(true)
        for (sec, vc) in controllers {
            let wantHidden = (sec != section)
            if vc.view.isHidden != wantHidden {
                vc.view.isHidden = wantHidden
            }
        }
        CATransaction.commit()

        if changed {
            if let win = view.window, win.title != section.title {
                win.title = section.title
            }
            if section == .unlock {
                store.unlockStore.refresh()
            } else if section == .display || section == .power || section == .overview {
                telemetry.refreshSwitchesFromKernel()
            }
        }
    }

    private func makeHostingController(for section: OPDControlCenterSection) -> NSHostingController<AnyView> {
        switch section {
        case .overview:
            return NSHostingController(rootView: AnyView(OPDHardwareMonitorView(telemetry: telemetry, live: telemetry.liveFeed)))
        case .touch:
            return NSHostingController(rootView: AnyView(OPDTouchSettingsView(store: store, kbd: kbd)))
        case .keyboard:
            return NSHostingController(rootView: AnyView(OPDKeyboardSettingsView(store: store, kbd: kbd)))
        case .unlock:
            return NSHostingController(rootView: AnyView(OPDUnlockSettingsPageView(unlockStore: store.unlockStore, fpStore: store.fingerprintStore)))
        case .display:
            return NSHostingController(rootView: AnyView(OPDDisplaySensorsSettingsView(store: store, telemetry: telemetry)))
        case .power:
            return NSHostingController(rootView: AnyView(OPDPowerSystemSettingsView(store: store, telemetry: telemetry)))
        }
    }
}

// MARK: - Main Window Controller (Pure AppKit NSSplitViewController + Static NSToolbar)

@available(macOS 26.0, *)
@MainActor
final class OPDMainWindowController: NSObject, NSWindowDelegate, NSToolbarDelegate {
    private static let toolbarID = NSToolbar.Identifier("org.unixnu.babylon.MainWindowToolbar")
    private static let exportItemID = NSToolbarItem.Identifier("org.unixnu.babylon.export")

    private var window: NSWindow?
    var currentWindow: NSWindow? { window }
    private var splitVC: NSSplitViewController?
    private var sidebarVC: OPDSidebarViewController?
    private var detailVC: OPDPersistentTabDetailViewController?

    private let store: TouchControlStore
    private let kbd: OPDKeyboardController
    private let telemetry: OPDTelemetryStore
    private var currentSection: OPDControlCenterSection = .overview
    private var appHideObservers: [NSObjectProtocol] = []
    private let onWindowOpenChanged: (Bool) -> Void
    private let onTelemetryDemandChanged: (Bool, TimeInterval) -> Void

    init(store: TouchControlStore,
         kbd: OPDKeyboardController,
         telemetry: OPDTelemetryStore,
         onWindowOpenChanged: @escaping (Bool) -> Void,
         onTelemetryDemandChanged: @escaping (Bool, TimeInterval) -> Void) {
        self.store = store
        self.kbd = kbd
        self.telemetry = telemetry
        self.onWindowOpenChanged = onWindowOpenChanged
        self.onTelemetryDemandChanged = onTelemetryDemandChanged
        super.init()

        let nc = NotificationCenter.default
        appHideObservers.append(nc.addObserver(forName: NSApplication.didHideNotification, object: nil, queue: .main) { [weak self] _ in
            Task { @MainActor [weak self] in self?.reconcileTelemetryDemand() }
        })
        appHideObservers.append(nc.addObserver(forName: NSApplication.didUnhideNotification, object: nil, queue: .main) { [weak self] _ in
            Task { @MainActor [weak self] in self?.reconcileTelemetryDemand() }
        })
    }

    private func telemetryInterval(for section: OPDControlCenterSection) -> TimeInterval {
        switch section {
        case .overview: return 1.0
        case .display, .power: return 2.0
        case .touch, .keyboard, .unlock: return 0.0
        }
    }

    private func reconcileTelemetryDemand() {
        guard let win = window,
              win.isVisible,
              !win.isMiniaturized,
              !NSApp.isHidden,
              win.occlusionState.contains(.visible) else {
            onTelemetryDemandChanged(false, 0)
            return
        }
        let interval = telemetryInterval(for: currentSection)
        onTelemetryDemandChanged(interval > 0, interval)
    }

    private func selectSection(_ section: OPDControlCenterSection) {
        currentSection = section
        sidebarVC?.selectSection(section)
        detailVC?.select(section)
        if let win = window, win.title != section.title {
            win.title = section.title
        }
        reconcileTelemetryDemand()
    }

    func show(section: OPDControlCenterSection) {
        currentSection = section
        if window == nil {
            createWindow()
        }
        guard let win = window else { return }
        selectSection(section)
        if win.isMiniaturized { win.deminiaturize(nil) }
        win.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)
        store.unlockStore.refresh()
        onWindowOpenChanged(true)
        reconcileTelemetryDemand()
    }

    func hide() {
        teardownWindow()
    }

    private func teardownWindow() {
        store.fingerprintStore.stop()
        if let win = window {
            win.delegate = nil
            win.toolbar = nil
            win.orderOut(nil)
            win.contentViewController = nil
            window = nil
        }
        splitVC = nil
        sidebarVC = nil
        detailVC = nil
        onWindowOpenChanged(false)
        onTelemetryDemandChanged(false, 0)
    }

    private func createWindow() {
        let scr = NSScreen.screens.first(where: { $0.frame.contains(NSEvent.mouseLocation) })
            ?? NSScreen.main ?? NSScreen.screens.first
        let vf = scr?.visibleFrame ?? NSRect(x: 0, y: 0, width: 1080, height: 958)
        let w = min(max(vf.width * 0.92, 480), min(vf.width - 12, 920))
        let h = min(max(vf.height * 0.86, 440), min(vf.height - 20, 680))
        let rect = NSRect(x: vf.midX - w * 0.5, y: vf.midY - h * 0.5, width: w, height: h)

        let sidebar = OPDSidebarViewController()
        sidebar.onSelect = { [weak self] sec in
            self?.selectSection(sec)
        }
        let detail = OPDPersistentTabDetailViewController(store: store, kbd: kbd, telemetry: telemetry)

        let split = NSSplitViewController()
        let sidebarItem = NSSplitViewItem(sidebarWithViewController: sidebar)
        sidebarItem.minimumThickness = 172
        sidebarItem.maximumThickness = 228
        sidebarItem.canCollapse = true
        let detailItem = NSSplitViewItem(viewController: detail)
        detailItem.minimumThickness = 320
        split.addSplitViewItem(sidebarItem)
        split.addSplitViewItem(detailItem)

        let win = NSWindow(
            contentRect: rect,
            styleMask: [.titled, .closable, .miniaturizable, .resizable, .fullSizeContentView],
            backing: .buffered,
            defer: false
        )
        win.title = currentSection.title
        win.titlebarAppearsTransparent = true
        win.toolbarStyle = .unified
        win.isReleasedWhenClosed = false
        win.minSize = NSSize(width: 480, height: 420)
        win.delegate = self
        win.contentViewController = split

        let toolbar = NSToolbar(identifier: Self.toolbarID)
        toolbar.delegate = self
        toolbar.displayMode = .iconOnly
        toolbar.allowsUserCustomization = false
        win.toolbar = toolbar

        win.setFrame(rect, display: false)
        self.sidebarVC = sidebar
        self.detailVC = detail
        self.splitVC = split
        self.window = win
    }

    // MARK: - Static NSToolbarDelegate (Zero per-tab toolbar rebuilds)

    func toolbarDefaultItemIdentifiers(_ toolbar: NSToolbar) -> [NSToolbarItem.Identifier] {
        [.toggleSidebar, .flexibleSpace, Self.exportItemID]
    }

    func toolbarAllowedItemIdentifiers(_ toolbar: NSToolbar) -> [NSToolbarItem.Identifier] {
        [.toggleSidebar, .flexibleSpace, Self.exportItemID]
    }

    func toolbar(_ toolbar: NSToolbar, itemForItemIdentifier itemIdentifier: NSToolbarItem.Identifier, willBeInsertedIntoToolbar flag: Bool) -> NSToolbarItem? {
        guard itemIdentifier == Self.exportItemID else { return nil }
        let item = NSToolbarItem(itemIdentifier: itemIdentifier)
        item.label = "导出报告"
        item.paletteLabel = "导出报告"
        item.toolTip = "在桌面生成脱敏硬件体检报告 (.json + .md)"
        item.image = NSImage(systemSymbolName: "square.and.arrow.up", accessibilityDescription: "导出报告")
        item.target = self
        item.action = #selector(exportReportAction(_:))
        return item
    }

    @objc private func exportReportAction(_ sender: Any?) {
        let alert = NSAlert()
        do {
            let base = try telemetry.bridge.exportSanitizedReport()
            alert.alertStyle = .informational
            alert.messageText = "体检报告已导出"
            alert.informativeText = "已保存至桌面（已脱敏）：\n\(URL(fileURLWithPath: base).lastPathComponent).json\n\(URL(fileURLWithPath: base).lastPathComponent).md"
        } catch {
            alert.alertStyle = .warning
            alert.messageText = "导出失败"
            alert.informativeText = error.localizedDescription
        }
        alert.addButton(withTitle: "好")
        if let win = window {
            alert.beginSheetModal(for: win, completionHandler: nil)
        } else {
            alert.runModal()
        }
    }

    // MARK: - NSWindowDelegate

    func windowWillClose(_ notification: Notification) {
        let closingWin = window
        onWindowOpenChanged(false)
        onTelemetryDemandChanged(false, 0)
        // Defer teardown one runloop turn so AppKit completes close cleanly before nil-ing contentViewController
        DispatchQueue.main.async { [weak self] in
            guard let self, self.window === closingWin else { return }
            self.teardownWindow()
        }
    }

    func windowDidMiniaturize(_ notification: Notification) {
        reconcileTelemetryDemand()
    }

    func windowDidDeminiaturize(_ notification: Notification) {
        reconcileTelemetryDemand()
    }

    func windowDidChangeOcclusionState(_ notification: Notification) {
        reconcileTelemetryDemand()
    }
}
