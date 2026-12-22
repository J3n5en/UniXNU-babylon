// SPDX-License-Identifier: BSD-2-Clause-Patent
// Draggable Non-Activating Liquid Glass Floating Shortcut Buttons (Voice Input / Push-to-Talk / Custom Combos).
// Supports direct multi-touch + mouse fallback, tap, continuous hold (with HID watchdog heartbeat),
// double-tap synthesis, modifier-only shortcuts (e.g. Right Option), and Fn/Globe key injection.

import AppKit
import CoreGraphics
import Foundation
import QuartzCore
import SwiftUI

// MARK: - Data Model

enum OPDFloatingTriggerMode: Int, Codable, CaseIterable, Identifiable {
    case holdAndTap = 0   // Short tap -> single press; Long hold (>=200ms) -> hold down until release
    case tapOnly = 1      // Tap -> single press
    case doubleTap = 2    // Tap -> rapid double-press (e.g. macOS Dictation double-Fn / double-Opt)

    var id: Int { rawValue }

    var label: String {
        switch self {
        case .holdAndTap: return "点按 / 长按"
        case .tapOnly:    return "仅点按"
        case .doubleTap:  return "双击快捷键"
        }
    }

    var shortTag: String {
        switch self {
        case .holdAndTap: return "点按/长按"
        case .tapOnly:    return "点按"
        case .doubleTap:  return "双击"
        }
    }

    var detailHint: String {
        switch self {
        case .holdAndTap: return "轻点触发一次；按住不动持续保持按键按下，松手释放（适合按住说话）。"
        case .tapOnly:    return "轻点发送一次快捷键，适合点按开关式语音输入。"
        case .doubleTap:  return "轻点一次自动连续发送两次快捷键（适合双击 Fn / ⌥ 触发系统听写）。"
        }
    }
}

struct OPDFloatingShortcut: Codable, Equatable, Identifiable {
    var id: UUID
    var name: String
    var symbol: String
    var mods: UInt8         // USB HID modifier mask (0x01 LCtrl .. 0x80 RCmd)
    var usage: UInt8        // USB HID Usage Page 0x07 (0 = modifier-only)
    var isFnKey: Bool
    var triggerMode: OPDFloatingTriggerMode
    var enabled: Bool
    var posX: Double?
    var posY: Double?

    init(
        id: UUID = UUID(),
        name: String,
        symbol: String = "mic.fill",
        mods: UInt8 = 0,
        usage: UInt8 = 0,
        isFnKey: Bool = false,
        triggerMode: OPDFloatingTriggerMode = .holdAndTap,
        enabled: Bool = true,
        posX: Double? = nil,
        posY: Double? = nil
    ) {
        self.id = id
        self.name = name
        self.symbol = symbol
        self.mods = mods
        self.usage = usage
        self.isFnKey = isFnKey
        self.triggerMode = triggerMode
        self.enabled = enabled
        self.posX = posX
        self.posY = posY
    }

    var isValidShortcut: Bool {
        isFnKey || mods != 0 || usage != 0
    }

    var isVoiceStyleIcon: Bool {
        symbol == "mic.fill" || symbol == "mic" || symbol == "waveform" || symbol == "waveform.circle.fill"
    }

    var shortcutBadge: String {
        if isFnKey {
            let prefix = OPDFloatingKeyCatalog.formatMods(mods)
            return prefix.isEmpty ? "Fn" : "\(prefix)Fn"
        }
        let modStr = OPDFloatingKeyCatalog.formatMods(mods)
        let keyStr = usage != 0 ? OPDFloatingKeyCatalog.shortLabel(forUsage: usage) : ""
        if modStr.isEmpty && keyStr.isEmpty { return "未设置" }
        return modStr + keyStr
    }

    var shortcutDisplayText: String {
        let base = shortcutBadge
        if triggerMode == .doubleTap {
            return "双击 \(base)"
        }
        return base
    }

    static let defaultVoiceItem = OPDFloatingShortcut(
        name: "语音输入",
        symbol: "mic.fill",
        mods: OPDHidMod.opt,
        usage: OPDHidKey.space,
        isFnKey: false,
        triggerMode: .holdAndTap,
        enabled: true
    )

    static let defaultList: [OPDFloatingShortcut] = [defaultVoiceItem]
}

// MARK: - Key Catalog & Preset Library

struct OPDFloatingKeyOption: Identifiable, Hashable {
    let usage: UInt8
    let label: String
    let shortLabel: String
    var id: UInt8 { usage }
}

struct OPDFloatingVoicePreset: Identifiable {
    let id: String
    let title: String
    let subtitle: String
    let mods: UInt8
    let usage: UInt8
    let isFnKey: Bool
    let triggerMode: OPDFloatingTriggerMode
}

enum OPDFloatingHidMod {
    static let lCtrl:  UInt8 = 0x01
    static let lShift: UInt8 = 0x02
    static let lOpt:   UInt8 = 0x04
    static let lCmd:   UInt8 = 0x08
    static let rCtrl:  UInt8 = 0x10
    static let rShift: UInt8 = 0x20
    static let rOpt:   UInt8 = 0x40
    static let rCmd:   UInt8 = 0x80
}

enum OPDFloatingKeyCatalog {
    static let availableSymbols: [(symbol: String, title: String)] = [
        ("", "无图标"),
        ("mic.fill", "麦克风"),
        ("waveform", "声波"),
        ("sparkles", "AI"),
        ("command", "快捷键"),
        ("keyboard", "按键"),
        ("bolt.fill", "触发"),
        ("globe", "地球"),
        ("doc.on.clipboard", "粘贴"),
        ("camera.viewfinder", "截屏"),
    ]

    static let voicePresets: [OPDFloatingVoicePreset] = [
        .init(id: "ropt",     title: "右 ⌥",       subtitle: "按住说话",   mods: OPDFloatingHidMod.rOpt, usage: 0,               isFnKey: false, triggerMode: .holdAndTap),
        .init(id: "fn_hold",  title: "Fn / 🌐",    subtitle: "按住/点按",  mods: 0,                      usage: 0,               isFnKey: true,  triggerMode: .holdAndTap),
        .init(id: "fn_dbl",   title: "双击 Fn",    subtitle: "系统听写",   mods: 0,                      usage: 0,               isFnKey: true,  triggerMode: .doubleTap),
        .init(id: "opt_spc",  title: "⌥ Space",    subtitle: "常用语音",   mods: OPDFloatingHidMod.lOpt, usage: OPDHidKey.space, isFnKey: false, triggerMode: .holdAndTap),
        .init(id: "ctrl_spc", title: "⌃ Space",    subtitle: "语音/输入",  mods: OPDFloatingHidMod.lCtrl,usage: OPDHidKey.space, isFnKey: false, triggerMode: .holdAndTap),
        .init(id: "f5",       title: "F5",         subtitle: "听写键",     mods: 0,                      usage: 0x3E,            isFnKey: false, triggerMode: .holdAndTap),
        .init(id: "opt_v",    title: "⌥ V",        subtitle: "组合键",     mods: OPDFloatingHidMod.lOpt, usage: OPDHidKey.v,     isFnKey: false, triggerMode: .holdAndTap),
        .init(id: "rcmd",     title: "右 ⌘",       subtitle: "按住说话",   mods: OPDFloatingHidMod.rCmd, usage: 0,               isFnKey: false, triggerMode: .holdAndTap),
    ]

    static let keyOptions: [OPDFloatingKeyOption] = {
        var list: [OPDFloatingKeyOption] = [
            .init(usage: 0x00, label: "无（仅修饰键）", shortLabel: ""),
            .init(usage: 0x2C, label: "Space（空格）", shortLabel: "Space"),
            .init(usage: 0x28, label: "Return（回车）", shortLabel: "↩"),
            .init(usage: 0x2B, label: "Tab", shortLabel: "⇥"),
            .init(usage: 0x29, label: "Escape", shortLabel: "Esc"),
            .init(usage: 0x2A, label: "Backspace（删除）", shortLabel: "⌫"),
            .init(usage: 0x4C, label: "Delete（前向删）", shortLabel: "⌦"),
            .init(usage: 0x39, label: "Caps Lock", shortLabel: "⇪"),
        ]
        // F1 - F12 (0x3A .. 0x45)
        for i in 0..<12 {
            let u = UInt8(0x3A + i)
            let name = "F\(i + 1)"
            list.append(.init(usage: u, label: name, shortLabel: name))
        }
        // A - Z (0x04 .. 0x1D)
        let letters = "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
        for (idx, ch) in letters.enumerated() {
            let s = String(ch)
            list.append(.init(usage: UInt8(0x04 + idx), label: s, shortLabel: s))
        }
        // 1 - 9, 0 (0x1E .. 0x27)
        let digits = "1234567890"
        for (idx, ch) in digits.enumerated() {
            let s = String(ch)
            list.append(.init(usage: UInt8(0x1E + idx), label: s, shortLabel: s))
        }
        // Common punctuation & arrows
        list.append(contentsOf: [
            .init(usage: 0x35, label: "` (~)", shortLabel: "`"),
            .init(usage: 0x2D, label: "- (_)", shortLabel: "-"),
            .init(usage: 0x2E, label: "= (+)", shortLabel: "="),
            .init(usage: 0x2F, label: "[", shortLabel: "["),
            .init(usage: 0x30, label: "]", shortLabel: "]"),
            .init(usage: 0x31, label: "\\", shortLabel: "\\"),
            .init(usage: 0x33, label: ";", shortLabel: ";"),
            .init(usage: 0x34, label: "'", shortLabel: "'"),
            .init(usage: 0x36, label: ",", shortLabel: ","),
            .init(usage: 0x37, label: ".", shortLabel: "."),
            .init(usage: 0x38, label: "/", shortLabel: "/"),
            .init(usage: 0x52, label: "↑ 上方向键", shortLabel: "↑"),
            .init(usage: 0x51, label: "↓ 下方向键", shortLabel: "↓"),
            .init(usage: 0x50, label: "← 左方向键", shortLabel: "←"),
            .init(usage: 0x4F, label: "→ 右方向键", shortLabel: "→"),
        ])
        return list
    }()

    static func shortLabel(forUsage usage: UInt8) -> String {
        if let opt = keyOptions.first(where: { $0.usage == usage }) {
            return opt.shortLabel
        }
        return usage == 0 ? "" : String(format: "0x%02X", usage)
    }

    static func formatMods(_ mods: UInt8) -> String {
        var s = ""
        if (mods & OPDFloatingHidMod.lCtrl) != 0  { s += "⌃" }
        if (mods & OPDFloatingHidMod.rCtrl) != 0  { s += "右⌃" }
        if (mods & OPDFloatingHidMod.lOpt) != 0   { s += "⌥" }
        if (mods & OPDFloatingHidMod.rOpt) != 0   { s += "右⌥" }
        if (mods & OPDFloatingHidMod.lShift) != 0 { s += "⇧" }
        if (mods & OPDFloatingHidMod.rShift) != 0 { s += "右⇧" }
        if (mods & OPDFloatingHidMod.lCmd) != 0   { s += "⌘" }
        if (mods & OPDFloatingHidMod.rCmd) != 0   { s += "右⌘" }
        return s
    }

    /// Map macOS CGKeyCode (NSEvent.keyCode) -> USB HID Usage Page 0x07 for live key recording.
    static func hidUsage(forCGKeyCode vk: UInt16) -> UInt8 {
        switch vk {
        case 0x00: return 0x04 // a
        case 0x0B: return 0x05 // b
        case 0x08: return 0x06 // c
        case 0x02: return 0x07 // d
        case 0x0E: return 0x08 // e
        case 0x03: return 0x09 // f
        case 0x05: return 0x0A // g
        case 0x04: return 0x0B // h
        case 0x22: return 0x0C // i
        case 0x26: return 0x0D // j
        case 0x28: return 0x0E // k
        case 0x25: return 0x0F // l
        case 0x2E: return 0x10 // m
        case 0x2D: return 0x11 // n
        case 0x1F: return 0x12 // o
        case 0x23: return 0x13 // p
        case 0x0C: return 0x14 // q
        case 0x0F: return 0x15 // r
        case 0x01: return 0x16 // s
        case 0x11: return 0x17 // t
        case 0x20: return 0x18 // u
        case 0x09: return 0x19 // v
        case 0x0D: return 0x1A // w
        case 0x07: return 0x1B // x
        case 0x10: return 0x1C // y
        case 0x06: return 0x1D // z
        case 0x12: return 0x1E // 1
        case 0x13: return 0x1F // 2
        case 0x14: return 0x20 // 3
        case 0x15: return 0x21 // 4
        case 0x17: return 0x22 // 5
        case 0x16: return 0x23 // 6
        case 0x1A: return 0x24 // 7
        case 0x1C: return 0x25 // 8
        case 0x19: return 0x26 // 9
        case 0x1D: return 0x27 // 0
        case 0x24: return 0x28 // Return
        case 0x35: return 0x29 // Escape
        case 0x33: return 0x2A // Backspace
        case 0x30: return 0x2B // Tab
        case 0x31: return 0x2C // Space
        case 0x1B: return 0x2D // -
        case 0x18: return 0x2E // =
        case 0x21: return 0x2F // [
        case 0x1E: return 0x30 // ]
        case 0x2A: return 0x31 // \
        case 0x29: return 0x33 // ;
        case 0x27: return 0x34 // '
        case 0x32: return 0x35 // `
        case 0x2B: return 0x36 // ,
        case 0x2F: return 0x37 // .
        case 0x2C: return 0x38 // /
        case 0x39: return 0x39 // CapsLock
        case 0x7A: return 0x3A // F1
        case 0x78: return 0x3B // F2
        case 0x63: return 0x3C // F3
        case 0x76: return 0x3D // F4
        case 0x60: return 0x3E // F5
        case 0x61: return 0x3F // F6
        case 0x62: return 0x40 // F7
        case 0x64: return 0x41 // F8
        case 0x65: return 0x42 // F9
        case 0x6D: return 0x43 // F10
        case 0x67: return 0x44 // F11
        case 0x6F: return 0x45 // F12
        case 0x73: return 0x4A // Home
        case 0x74: return 0x4B // PageUp
        case 0x75: return 0x4C // ForwardDelete
        case 0x77: return 0x4D // End
        case 0x79: return 0x4E // PageDown
        case 0x7C: return 0x4F // Right
        case 0x7B: return 0x50 // Left
        case 0x7D: return 0x51 // Down
        case 0x7E: return 0x52 // Up
        default:   return 0
        }
    }

    static func hidModifierBit(forModifierKeyCode vk: UInt16) -> UInt8 {
        switch vk {
        case 0x3B: return OPDFloatingHidMod.lCtrl
        case 0x3E: return OPDFloatingHidMod.rCtrl
        case 0x38: return OPDFloatingHidMod.lShift
        case 0x3C: return OPDFloatingHidMod.rShift
        case 0x3A: return OPDFloatingHidMod.lOpt
        case 0x3D: return OPDFloatingHidMod.rOpt
        case 0x37: return OPDFloatingHidMod.lCmd
        case 0x36: return OPDFloatingHidMod.rCmd
        default:   return 0
        }
    }
}

// MARK: - Floating Liquid Glass Pill View

@available(macOS 26.0, *)
private struct OPDFloatingShortcutPillView: View {
    let item: OPDFloatingShortcut
    let isDark: Bool
    let isPressed: Bool
    let isHolding: Bool
    let isDragging: Bool

    var body: some View {
        let activeColor: Color = item.isVoiceStyleIcon
            ? Color(red: 1.0, green: 0.27, blue: 0.23).opacity(0.88)
            : Color(red: 0.04, green: 0.52, blue: 1.0).opacity(0.88)
        let tint: Color = isDark ? Color.black.opacity(0.28) : Color.white.opacity(0.55)
        let fg: Color = (isHolding || isPressed)
            ? .white
            : (isDark ? .white.opacity(0.92) : Color(white: 0.12))
        let hasIcon = !item.symbol.isEmpty

        ZStack {
            Circle()
                .fill(isHolding ? activeColor : (isPressed ? activeColor.opacity(0.65) : Color.clear))
                .frame(width: 38, height: 38)
            if hasIcon {
                Image(systemName: item.symbol)
                    .font(.system(size: 16, weight: .semibold))
                    .foregroundStyle(fg)
            } else {
                Text(item.shortcutBadge)
                    .font(.system(size: 11.5, weight: .semibold, design: .rounded))
                    .foregroundStyle(fg)
                    .lineLimit(1)
                    .minimumScaleFactor(0.52)
                    .padding(.horizontal, 3)
                    .frame(width: 38, height: 38)
            }
        }
        .frame(width: 38, height: 38)
        .glassEffect(.clear.tint(tint).interactive(), in: .circle)
        .scaleEffect(isHolding ? 1.08 : (isDragging ? 0.94 : (isPressed ? 0.96 : 1.0)))
        .animation(.easeOut(duration: 0.12), value: isHolding)
        .animation(.easeOut(duration: 0.10), value: isPressed)
        .padding(5)
        .environment(\.colorScheme, isDark ? .dark : .light)
    }
}

// MARK: - Direct Touch + Mouse Tap / Hold / Drag Handler

@available(macOS 26.0, *)
@MainActor
private final class OPDFloatingPillDirectTouchGR: NSGestureRecognizer {
    weak var pillView: OPDFloatingShortcutInteractiveView?

    init(pillView: OPDFloatingShortcutInteractiveView) {
        self.pillView = pillView
        super.init(target: nil, action: nil)
        allowedTouchTypes = [.direct]
        delaysPrimaryMouseButtonEvents = false
    }

    required init?(coder: NSCoder) { fatalError("init(coder:) not used") }

    override func touchesBegan(with event: NSEvent) {
        guard let v = pillView, let t = event.touches(matching: .began, in: v).first else { return }
        v.handleDirectDown(localPt: t.location(in: v))
        if state == .possible { state = .began }
    }

    override func touchesMoved(with event: NSEvent) {
        guard let v = pillView, let t = event.touches(matching: .moved, in: v).first else { return }
        v.handleDirectMove(localPt: t.location(in: v))
        if state == .began || state == .changed { state = .changed }
    }

    override func touchesEnded(with event: NSEvent) {
        guard let v = pillView else { return }
        v.handleDirectUp(cancelled: false)
        state = .ended
    }

    override func touchesCancelled(with event: NSEvent) {
        guard let v = pillView else { return }
        v.handleDirectUp(cancelled: true)
        state = .cancelled
    }
}

@available(macOS 26.0, *)
@MainActor
final class OPDFloatingShortcutInteractiveView: NSView {
    var allowsHold: Bool = true
    var onTap: (() -> Void)?
    var onHoldBegan: (() -> Void)?
    var onHoldEnded: (() -> Void)?
    var onDragDelta: ((NSPoint, Bool) -> Void)?
    var onVisualStateChanged: ((_ pressed: Bool, _ holding: Bool, _ dragging: Bool) -> Void)?

    private var downScreenPt: NSPoint = .zero
    private var lastScreenPt: NSPoint = .zero
    private var isTouchActive: Bool = false
    private var isDragging: Bool = false
    private var isHolding: Bool = false
    private var holdTimer: DispatchSourceTimer?
    private var lastDirectTouchTime: CFTimeInterval = 0

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        allowedTouchTypes = [.direct]
        addGestureRecognizer(OPDFloatingPillDirectTouchGR(pillView: self))
    }

    required init?(coder: NSCoder) { fatalError("init(coder:) not used") }

    override func acceptsFirstMouse(for event: NSEvent?) -> Bool { true }

    private func screenPt(forLocal pt: NSPoint) -> NSPoint {
        guard let win = window else { return NSEvent.mouseLocation }
        return win.convertPoint(toScreen: convert(pt, to: nil))
    }

    private func cancelHoldTimer() {
        holdTimer?.cancel()
        holdTimer = nil
    }

    private func startHoldTimer() {
        cancelHoldTimer()
        guard allowsHold else { return }
        let t = DispatchSource.makeTimerSource(queue: .main)
        t.schedule(deadline: .now() + 0.20, leeway: .milliseconds(5))
        t.setEventHandler { [weak self] in
            Task { @MainActor [weak self] in
                guard let self, self.isTouchActive, !self.isDragging, !self.isHolding else { return }
                self.cancelHoldTimer()
                self.isHolding = true
                self.onVisualStateChanged?(true, true, false)
                self.onHoldBegan?()
            }
        }
        holdTimer = t
        t.resume()
    }

    private func beginAt(screenPt pt: NSPoint) {
        if isHolding {
            isHolding = false
            onHoldEnded?()
        }
        cancelHoldTimer()
        downScreenPt = pt
        lastScreenPt = pt
        isTouchActive = true
        isDragging = false
        isHolding = false
        onVisualStateChanged?(true, false, false)
        startHoldTimer()
    }

    private func moveAt(screenPt cur: NSPoint) {
        guard isTouchActive else { return }
        // Once actively holding push-to-talk, stay locked in hold state until finger lifts!
        if isHolding { return }
        if !isDragging && hypot(cur.x - downScreenPt.x, cur.y - downScreenPt.y) > 9.0 {
            isDragging = true
            cancelHoldTimer()
            onVisualStateChanged?(false, false, true)
        }
        if isDragging {
            onDragDelta?(NSPoint(x: cur.x - lastScreenPt.x, y: cur.y - lastScreenPt.y), false)
            lastScreenPt = cur
        }
    }

    private func finish(cancelled: Bool) {
        guard isTouchActive else { return }
        isTouchActive = false
        cancelHoldTimer()
        let wasHolding = isHolding
        let wasDragging = isDragging
        isHolding = false
        isDragging = false
        onVisualStateChanged?(false, false, false)

        if wasHolding {
            onHoldEnded?()
        } else if wasDragging {
            onDragDelta?(.zero, true)
        } else if !cancelled {
            onTap?()
        }
    }

    func forceCancel() {
        finish(cancelled: true)
    }

    func handleDirectDown(localPt: NSPoint) {
        lastDirectTouchTime = CACurrentMediaTime()
        beginAt(screenPt: screenPt(forLocal: localPt))
    }

    func handleDirectMove(localPt: NSPoint) {
        lastDirectTouchTime = CACurrentMediaTime()
        moveAt(screenPt: screenPt(forLocal: localPt))
    }

    func handleDirectUp(cancelled: Bool) {
        lastDirectTouchTime = CACurrentMediaTime()
        finish(cancelled: cancelled)
    }

    override func mouseDown(with event: NSEvent) {
        if (CACurrentMediaTime() - lastDirectTouchTime) < 0.12 { return }
        beginAt(screenPt: NSEvent.mouseLocation)
    }

    override func mouseDragged(with event: NSEvent) {
        if (CACurrentMediaTime() - lastDirectTouchTime) < 0.12 { return }
        moveAt(screenPt: NSEvent.mouseLocation)
    }

    override func mouseUp(with event: NSEvent) {
        if (CACurrentMediaTime() - lastDirectTouchTime) < 0.12 { return }
        finish(cancelled: false)
    }
}

// MARK: - Floating Shortcut Overlay Manager

@available(macOS 26.0, *)
@MainActor
final class OPDFloatingShortcutManager {
    private final class SlotWindow {
        var item: OPDFloatingShortcut
        let panel: OPDNonActivatingPanel
        let host: NSHostingView<OPDFloatingShortcutPillView>
        let dragView: OPDFloatingShortcutInteractiveView
        var isPressed: Bool = false
        var isHolding: Bool = false
        var isDragging: Bool = false

        init(
            item: OPDFloatingShortcut,
            panel: OPDNonActivatingPanel,
            host: NSHostingView<OPDFloatingShortcutPillView>,
            dragView: OPDFloatingShortcutInteractiveView
        ) {
            self.item = item
            self.panel = panel
            self.host = host
            self.dragView = dragView
        }
    }

    weak var bridge: OPDTouchBridge?
    var onPositionSaved: ((UUID, NSPoint) -> Void)?

    private var slots: [UUID: SlotWindow] = [:]
    private var isMasterEnabled: Bool = false
    private var isDark: Bool = true
    private var activeHeldItemID: UUID?
    private var activeHeldItem: OPDFloatingShortcut?
    private var holdHeartbeat: DispatchSourceTimer?

    private static let pillSize = NSSize(width: 48, height: 48)

    init(bridge: OPDTouchBridge?) {
        self.bridge = bridge
    }

    func sync(enabled: Bool, items: [OPDFloatingShortcut], isDark: Bool) {
        self.isMasterEnabled = enabled
        self.isDark = isDark

        let activeItems = enabled ? items.filter { $0.enabled && $0.isValidShortcut } : []
        let activeIDs = Set(activeItems.map(\.id))

        // Remove stale/disabled floating panels
        for (id, slot) in slots where !activeIDs.contains(id) {
            if activeHeldItemID == id {
                releaseActiveHold()
            }
            slot.dragView.forceCancel()
            slot.panel.orderOut(nil)
            slots.removeValue(forKey: id)
        }

        // Create or update active floating panels
        for (idx, item) in activeItems.enumerated() {
            if let existing = slots[item.id] {
                existing.item = item
                existing.dragView.allowsHold = (item.triggerMode == .holdAndTap)
                updateSlotVisual(existing)
                if let px = item.posX, let py = item.posY {
                    let clamped = clampOrigin(NSPoint(x: px, y: py))
                    if abs(existing.panel.frame.origin.x - clamped.x) > 1.0 || abs(existing.panel.frame.origin.y - clamped.y) > 1.0 {
                        existing.panel.setFrameOrigin(clamped)
                    }
                }
                if !existing.panel.isVisible {
                    existing.panel.orderFrontRegardless()
                }
            } else {
                let slot = makeSlotWindow(item: item, defaultIndex: idx)
                slots[item.id] = slot
                slot.panel.orderFrontRegardless()
            }
        }
    }

    func repositionAllForScreenChange() {
        for (idx, slot) in slots.values.enumerated() {
            let origin: NSPoint
            if let px = slot.item.posX, let py = slot.item.posY {
                origin = clampOrigin(NSPoint(x: px, y: py))
            } else {
                origin = defaultOrigin(index: idx)
            }
            slot.panel.setFrameOrigin(origin)
        }
    }

    func containsScreenPoint(_ pt: NSPoint) -> Bool {
        for slot in slots.values where slot.panel.isVisible {
            if slot.panel.frame.contains(pt) { return true }
        }
        return false
    }

    func stopAll() {
        releaseActiveHold()
        for slot in slots.values {
            slot.dragView.forceCancel()
            slot.panel.orderOut(nil)
        }
        slots.removeAll()
    }

    // MARK: - Panel Construction

    private func defaultOrigin(index: Int) -> NSPoint {
        let vf = (NSScreen.main ?? NSScreen.screens.first)?.visibleFrame ?? NSRect(x: 0, y: 0, width: 1080, height: 958)
        let x = vf.maxX - Self.pillSize.width - 12
        let y = vf.minY + 170 + CGFloat(index) * (Self.pillSize.height + 10)
        return clampOrigin(NSPoint(x: x, y: y))
    }

    private func clampOrigin(_ raw: NSPoint) -> NSPoint {
        let vf = (NSScreen.main ?? NSScreen.screens.first)?.visibleFrame ?? NSRect(x: 0, y: 0, width: 1080, height: 958)
        let x = min(max(raw.x, vf.minX + 4), max(vf.minX + 4, vf.maxX - Self.pillSize.width - 4))
        let y = min(max(raw.y, vf.minY + 4), max(vf.minY + 4, vf.maxY - Self.pillSize.height - 4))
        return NSPoint(x: round(x), y: round(y))
    }

    private func makeSlotWindow(item: OPDFloatingShortcut, defaultIndex: Int) -> SlotWindow {
        let rect = NSRect(origin: .zero, size: Self.pillSize)
        let p = OPDNonActivatingPanel(
            contentRect: rect,
            styleMask: [.borderless, .nonactivatingPanel],
            backing: .buffered,
            defer: false
        )
        p.isOpaque = false
        p.backgroundColor = .clear
        p.hasShadow = false
        p.isFloatingPanel = true
        p.hidesOnDeactivate = false
        p.canBecomeVisibleWithoutLogin = true
        p.level = NSWindow.Level(rawValue: Int(CGWindowLevelForKey(.assistiveTechHighWindow)) + 2)
        p.collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary, .ignoresCycle]
        p.appearance = NSAppearance(named: isDark ? .darkAqua : .aqua)
        p.alphaValue = 0.72

        let host = NSHostingView(rootView: OPDFloatingShortcutPillView(
            item: item, isDark: isDark, isPressed: false, isHolding: false, isDragging: false
        ))
        host.sizingOptions = []
        host.frame = rect

        let drag = OPDFloatingShortcutInteractiveView(frame: rect)
        drag.allowsHold = (item.triggerMode == .holdAndTap)
        drag.addSubview(host)
        p.contentView = drag

        let slot = SlotWindow(item: item, panel: p, host: host, dragView: drag)
        let startOrigin: NSPoint
        if let px = item.posX, let py = item.posY {
            startOrigin = clampOrigin(NSPoint(x: px, y: py))
        } else {
            startOrigin = defaultOrigin(index: defaultIndex)
        }
        p.setFrameOrigin(startOrigin)

        let itemID = item.id
        drag.onVisualStateChanged = { [weak self] pressed, holding, dragging in
            guard let self, let s = self.slots[itemID] else { return }
            s.isPressed = pressed
            s.isHolding = holding
            s.isDragging = dragging
            self.updateSlotVisual(s)
        }
        drag.onTap = { [weak self] in
            guard let self, let s = self.slots[itemID] else { return }
            self.fireTap(for: s.item)
        }
        drag.onHoldBegan = { [weak self] in
            guard let self, let s = self.slots[itemID] else { return }
            self.beginHold(for: s.item)
        }
        drag.onHoldEnded = { [weak self] in
            guard let self else { return }
            if self.activeHeldItemID == itemID {
                self.releaseActiveHold()
            }
        }
        drag.onDragDelta = { [weak self] delta, ended in
            guard let self, let s = self.slots[itemID] else { return }
            let next = self.clampOrigin(NSPoint(x: s.panel.frame.origin.x + delta.x, y: s.panel.frame.origin.y + delta.y))
            s.panel.setFrameOrigin(next)
            if ended {
                s.item.posX = Double(next.x)
                s.item.posY = Double(next.y)
                self.onPositionSaved?(itemID, next)
            }
        }

        return slot
    }

    private func updateSlotVisual(_ slot: SlotWindow) {
        slot.panel.appearance = NSAppearance(named: isDark ? .darkAqua : .aqua)
        slot.panel.alphaValue = (slot.isHolding || slot.isPressed) ? 1.0 : 0.72
        slot.host.rootView = OPDFloatingShortcutPillView(
            item: slot.item,
            isDark: isDark,
            isPressed: slot.isPressed,
            isHolding: slot.isHolding,
            isDragging: slot.isDragging
        )
    }

    // MARK: - Key Injection (Tap, Double-Tap, Continuous Hold + Watchdog Heartbeat)

    private func sendPressDown(_ item: OPDFloatingShortcut) {
        guard let bridge else { return }
        if item.isFnKey {
            if item.mods != 0 {
                _ = bridge.sendKeyStateMods(item.mods, keys: nil, count: 0)
            }
            _ = bridge.sendFnKeyDown(true)
        } else if item.usage != 0 {
            var u = item.usage
            _ = bridge.sendKeyStateMods(item.mods, keys: &u, count: 1)
        } else if item.mods != 0 {
            _ = bridge.sendKeyStateMods(item.mods, keys: nil, count: 0)
        }
    }

    private func sendReleaseUp(_ item: OPDFloatingShortcut) {
        guard let bridge else { return }
        if item.isFnKey {
            _ = bridge.sendFnKeyDown(false)
            if item.mods != 0 {
                _ = bridge.sendKeyStateMods(0, keys: nil, count: 0)
            }
        } else {
            _ = bridge.sendKeyStateMods(0, keys: nil, count: 0)
        }
    }

    private func fireSinglePulse(_ item: OPDFloatingShortcut, completion: (() -> Void)? = nil) {
        sendPressDown(item)
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.036) { [weak self] in
            self?.sendReleaseUp(item)
            completion?()
        }
    }

    private func fireTap(for item: OPDFloatingShortcut) {
        guard item.isValidShortcut else { return }
        if item.triggerMode == .doubleTap {
            fireSinglePulse(item) { [weak self] in
                DispatchQueue.main.asyncAfter(deadline: .now() + 0.065) { [weak self] in
                    self?.fireSinglePulse(item)
                }
            }
        } else {
            fireSinglePulse(item)
        }
    }

    private func beginHold(for item: OPDFloatingShortcut) {
        guard item.isValidShortcut else { return }
        if activeHeldItemID != nil {
            releaseActiveHold()
        }
        activeHeldItemID = item.id
        activeHeldItem = item
        sendPressDown(item)

        // Keep kernel HID Report 7 3-second watchdog alive during long voice dictations
        let hb = DispatchSource.makeTimerSource(queue: .main)
        hb.schedule(deadline: .now() + 1.2, repeating: 1.2, leeway: .milliseconds(50))
        hb.setEventHandler { [weak self] in
            Task { @MainActor [weak self] in
                guard let self, let held = self.activeHeldItem, self.bridge?.hidConnected == true else { return }
                if !held.isFnKey {
                    self.sendPressDown(held)
                }
            }
        }
        holdHeartbeat = hb
        hb.resume()
    }

    private func releaseActiveHold() {
        holdHeartbeat?.cancel()
        holdHeartbeat = nil
        if let held = activeHeldItem {
            activeHeldItemID = nil
            activeHeldItem = nil
            sendReleaseUp(held)
        }
    }
}

// MARK: - SwiftUI Settings Editor Sheet (Touch-Friendly + Physical Key Recorder)

@available(macOS 26.0, *)
struct OPDFloatingShortcutEditorSheet: View {
    let isNew: Bool
    let initialItem: OPDFloatingShortcut
    let onSave: (OPDFloatingShortcut) -> Void
    let onCancel: () -> Void

    @State private var draft: OPDFloatingShortcut
    @State private var isRecording: Bool = false
    @State private var keyMonitor: Any?

    init(isNew: Bool, item: OPDFloatingShortcut, onSave: @escaping (OPDFloatingShortcut) -> Void, onCancel: @escaping () -> Void) {
        self.isNew = isNew
        self.initialItem = item
        self.onSave = onSave
        self.onCancel = onCancel
        _draft = State(initialValue: item)
    }

    var body: some View {
        VStack(spacing: 0) {
            HStack {
                Text(isNew ? "添加悬浮快捷键" : "编辑悬浮快捷键")
                    .font(.headline)
                Spacer()
                Text(draft.shortcutDisplayText)
                    .font(.system(size: 13, weight: .semibold, design: .rounded))
                    .padding(.horizontal, 10)
                    .padding(.vertical, 4)
                    .background(Color.accentColor.opacity(0.16), in: Capsule())
                    .foregroundStyle(Color.accentColor)
            }
            .padding(.horizontal, 18)
            .padding(.top, 16)
            .padding(.bottom, 10)

            Divider()

            Form {
                Section("基本信息") {
                    TextField("名称（如：语音输入）", text: $draft.name)
                    VStack(alignment: .leading, spacing: 6) {
                        Text("图标（选「无图标」则悬浮显示快捷键文字）").font(.caption).foregroundStyle(.secondary)
                        LazyVGrid(columns: Array(repeating: GridItem(.flexible(), spacing: 6), count: 5), spacing: 6) {
                            ForEach(OPDFloatingKeyCatalog.availableSymbols, id: \.symbol) { entry in
                                let selected = (draft.symbol == entry.symbol)
                                Button {
                                    draft.symbol = entry.symbol
                                } label: {
                                    VStack(spacing: 3) {
                                        if entry.symbol.isEmpty {
                                            Text("Aa")
                                                .font(.system(size: 13, weight: .bold, design: .rounded))
                                                .frame(height: 17)
                                        } else {
                                            Image(systemName: entry.symbol)
                                                .font(.system(size: 14, weight: .semibold))
                                                .frame(height: 17)
                                        }
                                        Text(entry.title)
                                            .font(.system(size: 9.5))
                                            .lineLimit(1)
                                    }
                                    .frame(maxWidth: .infinity)
                                    .padding(.vertical, 6)
                                    .background(
                                        selected ? Color.accentColor.opacity(0.22) : Color.secondary.opacity(0.10),
                                        in: RoundedRectangle(cornerRadius: 8, style: .continuous)
                                    )
                                    .overlay(
                                        RoundedRectangle(cornerRadius: 8, style: .continuous)
                                            .strokeBorder(selected ? Color.accentColor : Color.clear, lineWidth: 1.2)
                                    )
                                }
                                .buttonStyle(.plain)
                            }
                        }
                    }
                }

                Section("触发方式") {
                    Picker("交互模式", selection: $draft.triggerMode) {
                        ForEach(OPDFloatingTriggerMode.allCases) { m in
                            Text(m.label).tag(m)
                        }
                    }
                    .pickerStyle(.segmented)
                    Text(draft.triggerMode.detailHint)
                        .font(.caption)
                        .foregroundStyle(.secondary)
                }

                Section("常用语音输入快捷键（一键套用）") {
                    LazyVGrid(columns: Array(repeating: GridItem(.flexible(), spacing: 6), count: 4), spacing: 6) {
                        ForEach(OPDFloatingKeyCatalog.voicePresets) { preset in
                            Button {
                                stopRecording()
                                draft.mods = preset.mods
                                draft.usage = preset.usage
                                draft.isFnKey = preset.isFnKey
                                draft.triggerMode = preset.triggerMode
                            } label: {
                                VStack(spacing: 2) {
                                    Text(preset.title)
                                        .font(.system(size: 11.5, weight: .semibold, design: .rounded))
                                        .lineLimit(1)
                                    Text(preset.subtitle)
                                        .font(.system(size: 9.5))
                                        .foregroundStyle(.secondary)
                                        .lineLimit(1)
                                }
                                .frame(maxWidth: .infinity)
                                .padding(.vertical, 6)
                                .padding(.horizontal, 4)
                                .background(Color.secondary.opacity(0.12), in: RoundedRectangle(cornerRadius: 8, style: .continuous))
                            }
                            .buttonStyle(.plain)
                        }
                    }
                }

                Section("自定义按键组合") {
                    HStack {
                        Text("实时按键录制（外接键盘）")
                        Spacer()
                        Button(isRecording ? "请按键…（点此取消）" : "点击录制快捷键") {
                            if isRecording { stopRecording() } else { startRecording() }
                        }
                        .buttonStyle(.borderedProminent)
                        .tint(isRecording ? .red : .accentColor)
                        .controlSize(.small)
                    }

                    VStack(alignment: .leading, spacing: 6) {
                        Text("修饰键（可多选，支持仅修饰键按住）")
                            .font(.caption)
                            .foregroundStyle(.secondary)
                        HStack(spacing: 6) {
                            modToggleChip("⌃ Ctrl", bit: OPDFloatingHidMod.lCtrl)
                            modToggleChip("⌥ Opt",  bit: OPDFloatingHidMod.lOpt)
                            modToggleChip("⇧ Shift",bit: OPDFloatingHidMod.lShift)
                            modToggleChip("⌘ Cmd",  bit: OPDFloatingHidMod.lCmd)
                        }
                        HStack(spacing: 6) {
                            modToggleChip("右 ⌥", bit: OPDFloatingHidMod.rOpt)
                            modToggleChip("右 ⌘", bit: OPDFloatingHidMod.rCmd)
                            modToggleChip("右 ⌃", bit: OPDFloatingHidMod.rCtrl)
                            Button {
                                stopRecording()
                                draft.isFnKey.toggle()
                                if draft.isFnKey { draft.usage = 0 }
                            } label: {
                                Text("Fn / 🌐")
                                    .font(.system(size: 11.5, weight: .semibold, design: .rounded))
                                    .frame(maxWidth: .infinity)
                                    .padding(.vertical, 6)
                                    .background(
                                        draft.isFnKey ? Color.accentColor : Color.secondary.opacity(0.14),
                                        in: RoundedRectangle(cornerRadius: 8, style: .continuous)
                                    )
                                    .foregroundStyle(draft.isFnKey ? Color.white : Color.primary)
                            }
                            .buttonStyle(.plain)
                        }
                    }

                    Picker("主键", selection: Binding(
                        get: { draft.isFnKey ? UInt8(0) : draft.usage },
                        set: { newVal in
                            stopRecording()
                            draft.usage = newVal
                            if newVal != 0 { draft.isFnKey = false }
                        }
                    )) {
                        ForEach(OPDFloatingKeyCatalog.keyOptions) { opt in
                            Text(opt.label).tag(opt.usage)
                        }
                    }
                    .disabled(draft.isFnKey)
                }
            }
            .formStyle(.grouped)

            Divider()

            HStack {
                if draft.posX != nil || draft.posY != nil {
                    Button("重置悬浮位置") {
                        draft.posX = nil
                        draft.posY = nil
                    }
                }
                Spacer()
                Button("取消") {
                    stopRecording()
                    onCancel()
                }
                .keyboardShortcut(.cancelAction)

                Button("保存") {
                    stopRecording()
                    var final = draft
                    let trimmed = final.name.trimmingCharacters(in: .whitespacesAndNewlines)
                    final.name = trimmed.isEmpty ? final.shortcutBadge : trimmed
                    onSave(final)
                }
                .buttonStyle(.borderedProminent)
                .disabled(!draft.isValidShortcut)
                .keyboardShortcut(.defaultAction)
            }
            .padding(.horizontal, 18)
            .padding(.vertical, 12)
        }
        .frame(width: 460, height: 590)
        .onDisappear { stopRecording() }
    }

    private func modToggleChip(_ title: String, bit: UInt8) -> some View {
        let on = (draft.mods & bit) != 0
        return Button {
            stopRecording()
            if on { draft.mods &= ~bit } else { draft.mods |= bit }
        } label: {
            Text(title)
                .font(.system(size: 11.5, weight: .semibold, design: .rounded))
                .frame(maxWidth: .infinity)
                .padding(.vertical, 6)
                .background(
                    on ? Color.accentColor : Color.secondary.opacity(0.14),
                    in: RoundedRectangle(cornerRadius: 8, style: .continuous)
                )
                .foregroundStyle(on ? Color.white : Color.primary)
        }
        .buttonStyle(.plain)
    }

    private func startRecording() {
        stopRecording()
        isRecording = true
        keyMonitor = NSEvent.addLocalMonitorForEvents(matching: [.keyDown, .flagsChanged]) { event in
            if event.type == .keyDown {
                let usage = OPDFloatingKeyCatalog.hidUsage(forCGKeyCode: event.keyCode)
                guard usage != 0 else { return nil }
                var mods: UInt8 = 0
                let f = event.modifierFlags
                if f.contains(.control) { mods |= OPDFloatingHidMod.lCtrl }
                if f.contains(.shift)   { mods |= OPDFloatingHidMod.lShift }
                if f.contains(.option)  { mods |= OPDFloatingHidMod.lOpt }
                if f.contains(.command) { mods |= OPDFloatingHidMod.lCmd }
                draft.mods = mods
                draft.usage = usage
                draft.isFnKey = false
                stopRecording()
                return nil
            } else if event.type == .flagsChanged {
                if event.keyCode == 0x3F && event.modifierFlags.contains(.function) {
                    draft.mods = 0
                    draft.usage = 0
                    draft.isFnKey = true
                    stopRecording()
                    return nil
                }
                let modBit = OPDFloatingKeyCatalog.hidModifierBit(forModifierKeyCode: event.keyCode)
                if modBit != 0 {
                    // Only capture single modifier on key-down edge (when corresponding flag becomes active)
                    let f = event.modifierFlags
                    let active =
                        ((modBit & (OPDFloatingHidMod.lCtrl | OPDFloatingHidMod.rCtrl)) != 0 && f.contains(.control)) ||
                        ((modBit & (OPDFloatingHidMod.lShift | OPDFloatingHidMod.rShift)) != 0 && f.contains(.shift)) ||
                        ((modBit & (OPDFloatingHidMod.lOpt | OPDFloatingHidMod.rOpt)) != 0 && f.contains(.option)) ||
                        ((modBit & (OPDFloatingHidMod.lCmd | OPDFloatingHidMod.rCmd)) != 0 && f.contains(.command))
                    if active {
                        draft.mods = modBit
                        draft.usage = 0
                        draft.isFnKey = false
                        stopRecording()
                    }
                    return nil
                }
            }
            return event
        }
    }

    private func stopRecording() {
        isRecording = false
        if let m = keyMonitor {
            NSEvent.removeMonitor(m)
            keyMonitor = nil
        }
    }
}
