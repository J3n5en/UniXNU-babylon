// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native macOS 27 Control Center Widgets for Xiaomi MIX Fold 3 (babylon)
// 6 ControlWidget tiles: Outer Screen Toggle, Dual-Screen Extend, Virtual Keyboard,
// Touch/Trackpad Mode, 80% Charge Limit, and Rotation Lock.

import AppIntents
import Foundation
import SwiftUI
import WidgetKit

private let kControlStateFile = "/tmp/babylon_control_state.json"
private let kLegacyModeFile = "/tmp/babylon_touch_mode.txt"
private let kNotifControlAction = Notification.Name("org.unixnu.opdtouch.ControlAction")

private struct BabylonControlStateSnapshot: Codable {
    var touchMode: String = "touch"
    var keyboardVisible: Bool = false
    var rotationLocked: Bool = false
    var rotationDeg: Int = 0
    var autoRotate: Bool = true
    var displayMode: Int = 0 // 0=inner, 1=outer, 2=mirror, 3=dual
    var chargeLimitOn: Bool = false
    var chargeLimitPct: Int = 80
    var powerMode: Int = 0 // 0=balanced, 1=low_power, 2=high_power
}

private func readControlState() -> BabylonControlStateSnapshot {
    if let data = FileManager.default.contents(atPath: kControlStateFile),
       let decoded = try? JSONDecoder().decode(BabylonControlStateSnapshot.self, from: data) {
        return decoded
    }
    return BabylonControlStateSnapshot()
}

private func writeControlStateAndPost(
    mutate: (inout BabylonControlStateSnapshot) -> Void,
    action: String,
    value: String
) {
    var st = readControlState()
    mutate(&st)
    if let data = try? JSONEncoder().encode(st) {
        try? data.write(to: URL(fileURLWithPath: kControlStateFile), options: .atomic)
    }
    if action == "touch_mode" {
        try? value.write(toFile: kLegacyModeFile, atomically: true, encoding: .utf8)
    }
    DistributedNotificationCenter.default().postNotificationName(
        kNotifControlAction,
        object: "\(action)=\(value)",
        userInfo: nil,
        deliverImmediately: true
    )
}

// MARK: - 1. Outer Screen Toggle (Inner 1080x958 <-> Outer 540x1260)

@available(macOS 26.0, *)
struct ToggleBabylonOuterScreenIntent: SetValueIntent {
    static var title: LocalizedStringResource = "切换内外屏"
    static var description = IntentDescription("在 MIX Fold 3 内屏与外屏之间一键切换。")

    @Parameter(title: "外屏模式")
    var value: Bool

    func perform() async throws -> some IntentResult {
        let arg = value ? "outer" : "inner"
        writeControlStateAndPost(mutate: { $0.displayMode = value ? 1 : 0 }, action: "display_mode", value: arg)
        return .result()
    }
}

@available(macOS 26.0, *)
struct BabylonOuterScreenProvider: ControlValueProvider {
    var previewValue: Bool { false }
    func currentValue() async throws -> Bool { readControlState().displayMode == 1 }
}

@available(macOS 26.0, *)
struct BabylonOuterScreenControlWidget: ControlWidget {
    static let kind: String = "org.unixnu.BabylonTouchControl.OuterScreen"

    var body: some ControlWidgetConfiguration {
        StaticControlConfiguration(kind: Self.kind, provider: BabylonOuterScreenProvider()) { isOuter in
            ControlWidgetToggle("内外屏切换", isOn: isOuter, action: ToggleBabylonOuterScreenIntent()) { isOn in
                Label(isOn ? "仅外屏" : "仅内屏", systemImage: isOn ? "iphone" : "ipad.landscape")
            }
        }
        .displayName("MIX Fold 3 外屏切换")
        .description("一键切换内屏与外屏显示")
    }
}

// MARK: - 2. Dual-Screen Extended Mode

@available(macOS 26.0, *)
struct ToggleBabylonDualScreenIntent: SetValueIntent {
    static var title: LocalizedStringResource = "切换双屏扩展"
    static var description = IntentDescription("开启或关闭 MIX Fold 3 内外双屏同时独立点亮。")

    @Parameter(title: "双屏扩展")
    var value: Bool

    func perform() async throws -> some IntentResult {
        let arg = value ? "dual" : "inner"
        writeControlStateAndPost(mutate: { $0.displayMode = value ? 3 : 0 }, action: "display_mode", value: arg)
        return .result()
    }
}

@available(macOS 26.0, *)
struct BabylonDualScreenProvider: ControlValueProvider {
    var previewValue: Bool { false }
    func currentValue() async throws -> Bool { readControlState().displayMode == 3 }
}

@available(macOS 26.0, *)
struct BabylonDualScreenControlWidget: ControlWidget {
    static let kind: String = "org.unixnu.BabylonTouchControl.DualScreen"

    var body: some ControlWidgetConfiguration {
        StaticControlConfiguration(kind: Self.kind, provider: BabylonDualScreenProvider()) { isDual in
            ControlWidgetToggle("双屏扩展", isOn: isDual, action: ToggleBabylonDualScreenIntent()) { isOn in
                Label(isOn ? "双屏开启" : "双屏扩展", systemImage: "display.2")
            }
        }
        .displayName("MIX Fold 3 双屏扩展")
        .description("同时独立点亮内屏与外屏")
    }
}

// MARK: - 3. Virtual Keyboard

@available(macOS 26.0, *)
struct ToggleBabylonKeyboardIntent: SetValueIntent {
    static var title: LocalizedStringResource = "呼出或收起虚拟键盘"
    static var description = IntentDescription("切换 MIX Fold 3 屏幕液态玻璃虚拟键盘。")

    @Parameter(title: "虚拟键盘")
    var value: Bool

    func perform() async throws -> some IntentResult {
        writeControlStateAndPost(mutate: { $0.keyboardVisible = value }, action: "keyboard", value: value ? "1" : "0")
        return .result()
    }
}

@available(macOS 26.0, *)
struct BabylonKeyboardProvider: ControlValueProvider {
    var previewValue: Bool { false }
    func currentValue() async throws -> Bool { readControlState().keyboardVisible }
}

@available(macOS 26.0, *)
struct BabylonKeyboardControlWidget: ControlWidget {
    static let kind: String = "org.unixnu.BabylonTouchControl.KeyboardToggle"

    var body: some ControlWidgetConfiguration {
        StaticControlConfiguration(kind: Self.kind, provider: BabylonKeyboardProvider()) { visible in
            ControlWidgetToggle("虚拟键盘", isOn: visible, action: ToggleBabylonKeyboardIntent()) { isOn in
                Label(isOn ? "收起键盘" : "虚拟键盘", systemImage: isOn ? "keyboard.chevron.compact.down.fill" : "keyboard.fill")
            }
        }
        .displayName("MIX Fold 3 虚拟键盘")
        .description("快速呼出或收起屏幕液态玻璃虚拟键盘")
    }
}

// MARK: - 4. Touch Mode (Direct Touch <-> Virtual Trackpad)

@available(macOS 26.0, *)
struct ToggleBabylonTrackpadIntent: SetValueIntent {
    static var title: LocalizedStringResource = "切换触控模式"
    static var description = IntentDescription("切换直触模式与虚拟触控板模式。")

    @Parameter(title: "虚拟触控板")
    var value: Bool

    func perform() async throws -> some IntentResult {
        let mode = value ? "trackpad" : "touch"
        writeControlStateAndPost(mutate: { $0.touchMode = mode }, action: "touch_mode", value: mode)
        return .result()
    }
}

@available(macOS 26.0, *)
struct BabylonTouchModeProvider: ControlValueProvider {
    var previewValue: Bool { false }
    func currentValue() async throws -> Bool { readControlState().touchMode == "trackpad" }
}

@available(macOS 26.0, *)
struct BabylonTouchModeControlWidget: ControlWidget {
    static let kind: String = "org.unixnu.BabylonTouchControl.ModeToggle"

    var body: some ControlWidgetConfiguration {
        StaticControlConfiguration(kind: Self.kind, provider: BabylonTouchModeProvider()) { isTrackpad in
            ControlWidgetToggle("触控模式", isOn: isTrackpad, action: ToggleBabylonTrackpadIntent()) { isOn in
                Label(isOn ? "触控板" : "直触", systemImage: isOn ? "rectangle.and.hand.point.up.left.filled" : "hand.point.up.left.fill")
            }
        }
        .displayName("MIX Fold 3 触控模式")
        .description("一键切换原生直触与虚拟触控板")
    }
}

// MARK: - 5. 80% Charge Limit

@available(macOS 26.0, *)
struct ToggleBabylonChargeLimitIntent: SetValueIntent {
    static var title: LocalizedStringResource = "切换 80% 护电池"
    static var description = IntentDescription("开启或关闭 80% 电池充电上限保护。")

    @Parameter(title: "护电池限充")
    var value: Bool

    func perform() async throws -> some IntentResult {
        writeControlStateAndPost(mutate: { $0.chargeLimitOn = value }, action: "charge_limit", value: value ? "1" : "0")
        return .result()
    }
}

@available(macOS 26.0, *)
struct BabylonChargeLimitProvider: ControlValueProvider {
    var previewValue: Bool { false }
    func currentValue() async throws -> Bool { readControlState().chargeLimitOn }
}

@available(macOS 26.0, *)
struct BabylonChargeLimitControlWidget: ControlWidget {
    static let kind: String = "org.unixnu.BabylonTouchControl.ChargeLimit"

    var body: some ControlWidgetConfiguration {
        StaticControlConfiguration(kind: Self.kind, provider: BabylonChargeLimitProvider()) { enabled in
            ControlWidgetToggle("80% 护电池", isOn: enabled, action: ToggleBabylonChargeLimitIntent()) { isOn in
                Label(isOn ? "限充 80%" : "80% 护电池", systemImage: isOn ? "battery.75percent" : "battery.100percent.bolt")
            }
        }
        .displayName("MIX Fold 3 80% 护电池")
        .description("开启或关闭电池 80% 充电上限")
    }
}

// MARK: - 6. Rotation Lock

@available(macOS 26.0, *)
struct ToggleBabylonRotationLockIntent: SetValueIntent {
    static var title: LocalizedStringResource = "切换方向锁定"
    static var description = IntentDescription("锁定或解锁屏幕旋转方向。")

    @Parameter(title: "方向锁定")
    var value: Bool

    func perform() async throws -> some IntentResult {
        writeControlStateAndPost(mutate: { $0.rotationLocked = value }, action: "rotation_lock", value: value ? "1" : "0")
        return .result()
    }
}

@available(macOS 26.0, *)
struct BabylonRotationLockProvider: ControlValueProvider {
    var previewValue: Bool { false }
    func currentValue() async throws -> Bool { readControlState().rotationLocked }
}

@available(macOS 26.0, *)
struct BabylonRotationLockControlWidget: ControlWidget {
    static let kind: String = "org.unixnu.BabylonTouchControl.RotationLock"

    var body: some ControlWidgetConfiguration {
        StaticControlConfiguration(kind: Self.kind, provider: BabylonRotationLockProvider()) { locked in
            ControlWidgetToggle("方向锁定", isOn: locked, action: ToggleBabylonRotationLockIntent()) { isOn in
                Label(isOn ? "已锁方向" : "方向锁定", systemImage: isOn ? "lock.rotation" : "lock.open.rotation")
            }
        }
        .displayName("MIX Fold 3 方向锁定")
        .description("锁定当前屏幕方向")
    }
}

// MARK: - 7. Low Power Mode (kern.unixnu_power_mode = 1 / 0)

@available(macOS 26.0, *)
struct ToggleBabylonLowPowerIntent: SetValueIntent {
    static var title: LocalizedStringResource = "切换节能模式"
    static var description = IntentDescription("一键开启或关闭 MIX Fold 3 节能降温模式（kern.unixnu_power_mode）。")

    @Parameter(title: "节能模式")
    var value: Bool

    func perform() async throws -> some IntentResult {
        let mode = value ? 1 : 0
        writeControlStateAndPost(mutate: { $0.powerMode = mode }, action: "power_mode", value: "\(mode)")
        return .result()
    }
}

@available(macOS 26.0, *)
struct BabylonLowPowerProvider: ControlValueProvider {
    var previewValue: Bool { false }
    func currentValue() async throws -> Bool { readControlState().powerMode == 1 }
}

@available(macOS 26.0, *)
struct BabylonLowPowerControlWidget: ControlWidget {
    static let kind: String = "org.unixnu.BabylonTouchControl.LowPowerMode"

    var body: some ControlWidgetConfiguration {
        StaticControlConfiguration(kind: Self.kind, provider: BabylonLowPowerProvider()) { isLowPower in
            ControlWidgetToggle("节能模式", isOn: isLowPower, action: ToggleBabylonLowPowerIntent()) { isOn in
                Label(isOn ? "节能降温开" : "节能模式", systemImage: isOn ? "leaf.fill" : "leaf")
            }
        }
        .displayName("MIX Fold 3 节能模式")
        .description("一键切换低功耗降温与均衡模式")
    }
}

// MARK: - Widget Bundle

@available(macOS 26.0, *)
@main
struct BabylonTouchControlWidgetBundle: WidgetBundle {
    var body: some Widget {
        BabylonOuterScreenControlWidget()
        BabylonDualScreenControlWidget()
        BabylonKeyboardControlWidget()
        BabylonTouchModeControlWidget()
        BabylonChargeLimitControlWidget()
        BabylonRotationLockControlWidget()
        BabylonLowPowerControlWidget()
    }
}
