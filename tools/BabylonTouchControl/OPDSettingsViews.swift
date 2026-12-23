// SPDX-License-Identifier: BSD-2-Clause-Patent
// MIX Fold 3 (babylon) Native macOS 27 Grouped Form Settings Pages:
//   1. OPDTouchSettingsView
//   2. OPDKeyboardSettingsView
//   3. OPDDisplaySensorsSettingsView (Dual-Screen Switcher + Mic Source + Dynamic HiDPI)
//   4. OPDPowerSystemSettingsView (80% Charge Limit + Menu Bar Metrics + Android Reboot)

import AppKit
import CoreGraphics
import SwiftUI

// MARK: - 1. Touch & Gestures

@available(macOS 26.0, *)
struct OPDTouchSettingsView: View {
    @ObservedObject var store: TouchControlStore
    @ObservedObject var kbd: OPDKeyboardController

    var body: some View {
        Form {
            Section("交互模式") {
                if !store.hidConnected {
                    Label("当前为纯用户态模式（直触 + 虚拟键盘 CGEvent 通道就绪；待内核 HID 控制口启用后自动解锁虚拟触控板手势）。",
                          systemImage: "info.circle")
                        .font(.caption)
                        .foregroundStyle(.secondary)
                }
                Picker("当前模式", selection: Binding(
                    get: { store.mode },
                    set: { store.selectMode($0) }
                )) {
                    Text("直触模式（原生多点）").tag(UInt32(1))
                    Text("虚拟触控板（多指指针）").tag(UInt32(4))
                    Text("绝对鼠标（兼容模式）").tag(UInt32(2))
                }
                .pickerStyle(.segmented)
            }

            Section("直触增强") {
                Toggle("直触长按右键精点辅助（520ms）", isOn: $kbd.precisionLongPressRightClick)
                Toggle("左右边缘防误触", isOn: Binding(get: { store.edgeFilter }, set: { store.bridge.setEdgeFilterValue($0) }))
                Toggle("四指手势切换 直触 / 触控板", isOn: Binding(get: { store.fourFingerToggle }, set: { store.bridge.setFourFingerToggleValue($0) }))
            }

            Section("虚拟触控板参数（与系统设置同步）") {
                HStack {
                    Text("跟踪速度")
                    Slider(value: $store.trackingScale, in: 0.0...3.0) { _ in
                        store.bridge.setTrackingScaleValue(store.trackingScale)
                    }
                    .onChange(of: store.trackingScale) { _, v in store.bridge.setTrackingScaleValue(v) }
                    Text(String(format: "%.2fx", store.gainMultiplier)).monospacedDigit().foregroundStyle(.secondary).frame(width: 48, alignment: .trailing)
                }
                Toggle("自然滚动", isOn: Binding(get: { store.naturalScroll }, set: { store.bridge.setNaturalScrollValue($0) }))
                Toggle("轻点点按", isOn: Binding(get: { store.tapToClick }, set: { store.bridge.setTapToClickValue($0) }))
                Toggle("双指右键", isOn: Binding(get: { store.twoFingerRightClick }, set: { store.bridge.setTwoFingerRightClickValue($0) }))
                Toggle("三指拖移", isOn: Binding(get: { store.threeFingerDrag }, set: { store.bridge.setThreeFingerDragValue($0) }))
                Toggle("双指捏合缩放", isOn: Binding(get: { store.twoFingerPinch }, set: { store.bridge.setTwoFingerPinchValue($0) }))
                Toggle("双指惯性滚动", isOn: Binding(get: { store.inertiaScroll }, set: { store.bridge.setInertiaScrollValue($0) }))
            }

            Section {
                HStack {
                    Button("打开系统触控板设置…") { store.openNativeTrackpadSettings() }
                    Spacer()
                    Button("恢复默认设置", role: .destructive) { store.bridge.resetDefaults() }
                }
            }
        }
        .formStyle(.grouped)
    }
}

// MARK: - 2. Virtual Keyboard

@available(macOS 26.0, *)
struct OPDKeyboardSettingsView: View {
    @ObservedObject var store: TouchControlStore
    @ObservedObject var kbd: OPDKeyboardController

    @State private var editingShortcut: OPDFloatingShortcut?
    @State private var isCreatingShortcut: Bool = false

    var body: some View {
        Form {
            Section("状态") {
                HStack {
                    Label(kbd.isVisible ? "虚拟键盘当前已显示" : "虚拟键盘已收起",
                          systemImage: kbd.isVisible ? "keyboard.fill" : "keyboard")
                    Spacer()
                    Button(kbd.isVisible ? "收起键盘" : "呼出键盘") { kbd.toggle() }
                }
                if store.hasExternalHardwareKeyboard {
                    Label("检测到外接物理键盘在线", systemImage: "keyboard.badge.ellipsis").foregroundStyle(.secondary)
                }
                Label(store.hidConnected ? "按键通道：内核 HID Report 7（零权限 · 支持密码框）" : "按键通道：CGEvent 用户态注入（需开启辅助功能权限）",
                      systemImage: store.hidConnected ? "bolt.shield.fill" : "keyboard.badge.eye")
                    .font(.caption)
                    .foregroundStyle(.secondary)
            }

            Section("外观与形态") {
                Picker("键盘外观", selection: $kbd.themeMode) {
                    ForEach(OPDKeyboardThemeMode.allCases, id: \.rawValue) { tm in
                        Label(tm.label, systemImage: tm.symbol).tag(tm)
                    }
                }
                .pickerStyle(.segmented)

                Picker("键盘形态", selection: $kbd.presentationMode) {
                    ForEach(OPDKeyboardPresentationMode.allCases, id: \.rawValue) { pm in
                        Label(pm.label, systemImage: pm.symbol).tag(pm)
                    }
                }
                .pickerStyle(.segmented)

                Picker("横屏布局", selection: $kbd.landscapeLayoutStyle) {
                    ForEach(OPDLandscapeLayoutStyle.allCases, id: \.rawValue) { ls in
                        Text(ls.label).tag(ls)
                    }
                }
                .pickerStyle(.segmented)

                VStack(alignment: .leading, spacing: 8) {
                    HStack {
                        Text("键盘尺寸")
                        Spacer()
                        Text(String(format: "%.0f%%", kbd.keyboardScale * 100))
                            .font(.body.monospacedDigit())
                            .foregroundStyle(.secondary)
                    }
                    HStack(spacing: 8) {
                        Button {
                            kbd.stepKeyboardScale(by: -0.05)
                        } label: {
                            Image(systemName: "minus")
                                .frame(width: 24, height: 22)
                        }
                        .buttonStyle(.bordered)
                        .disabled(kbd.keyboardScale <= OPDKeyboardController.minKeyboardScale + 0.001)

                        Slider(
                            value: $kbd.keyboardScale,
                            in: OPDKeyboardController.minKeyboardScale...OPDKeyboardController.maxKeyboardScale,
                            step: 0.05
                        )

                        Button {
                            kbd.stepKeyboardScale(by: 0.05)
                        } label: {
                            Image(systemName: "plus")
                                .frame(width: 24, height: 22)
                        }
                        .buttonStyle(.bordered)
                        .disabled(kbd.keyboardScale >= OPDKeyboardController.maxKeyboardScale - 0.001)
                    }
                    HStack(spacing: 8) {
                        sizePresetButton(title: "小 85%", target: 0.85)
                        sizePresetButton(title: "标准 100%", target: 1.00)
                        sizePresetButton(title: "大 115%", target: 1.15)
                    }
                }

                HStack {
                    VStack(alignment: .leading, spacing: 2) {
                        Text("键盘位置")
                        Text(kbd.hasCustomPosition ? "已拖至自定义位置 · 双击键盘顶部握把可快速归位" : "默认位置 · 按住键盘顶部握把可在所有模式下自由拖动")
                            .font(.caption)
                            .foregroundStyle(.secondary)
                    }
                    Spacer()
                    Button("位置归位") {
                        kbd.resetPanelPosition(animated: true)
                    }
                    .disabled(!kbd.hasCustomPosition)
                }
            }

            Section("输入与弹出行为") {
                Toggle("长按按键持续触发（删除 / 方向键 / 字符）", isOn: $kbd.keyRepeatEnabled)
                Toggle("按键敲击音效", isOn: $kbd.keySoundEnabled)
                Toggle("QuickType 候选预测栏（英文）", isOn: $kbd.quickTypeEnabled)
                Toggle("屏幕边缘呼出胶囊", isOn: $kbd.showEdgeCapsule)
                Toggle("输入框自动弹出（辅助功能权限）", isOn: $kbd.autoPopupEnabled)
                Toggle("双击已聚焦输入框呼出键盘", isOn: $kbd.doubleTapToShowEnabled)
                Toggle("外接物理键盘时自动静默", isOn: $kbd.silenceOnExternalKeyboard)

                let trusted = AXIsProcessTrusted()
                HStack {
                    Label(trusted ? "辅助功能已授权 · 虚拟键盘与自动弹出就绪" : "请授予「辅助功能」权限以启用按键注入与自动弹出",
                          systemImage: trusted ? "checkmark.shield.fill" : "exclamationmark.shield")
                        .foregroundStyle(trusted ? .green : .orange)
                    Spacer()
                    if !trusted {
                        Button("去授权…") { store.openAccessibilitySettings() }
                    }
                }
            }

            Section("悬浮快捷键（语音输入 / 自定义按键）") {
                Toggle("开启悬浮快捷键", isOn: $kbd.floatingShortcutsEnabled)

                Text("悬浮球可任意拖动位置，不抢占输入框焦点；支持轻点触发、按住持续按下（松手释放）或模拟双击快捷键。")
                    .font(.caption)
                    .foregroundStyle(.secondary)

                ForEach(kbd.floatingShortcuts) { item in
                    HStack(spacing: 10) {
                        Toggle("", isOn: Binding(
                            get: { item.enabled },
                            set: { val in
                                if let idx = kbd.floatingShortcuts.firstIndex(where: { $0.id == item.id }) {
                                    kbd.floatingShortcuts[idx].enabled = val
                                }
                            }
                        ))
                        .labelsHidden()
                        .toggleStyle(.switch)
                        .controlSize(.small)

                        if item.symbol.isEmpty {
                            Text("Aa")
                                .font(.system(size: 12, weight: .bold, design: .rounded))
                                .foregroundStyle(item.enabled ? Color.accentColor : Color.secondary)
                                .frame(width: 22)
                        } else {
                            Image(systemName: item.symbol)
                                .font(.system(size: 14, weight: .semibold))
                                .foregroundStyle(item.enabled ? Color.accentColor : Color.secondary)
                                .frame(width: 22)
                        }

                        VStack(alignment: .leading, spacing: 2) {
                            Text(item.name)
                                .font(.body)
                                .foregroundStyle(item.enabled ? .primary : .secondary)
                            HStack(spacing: 6) {
                                Text(item.shortcutDisplayText)
                                    .font(.system(size: 11, weight: .semibold, design: .rounded))
                                    .padding(.horizontal, 6)
                                    .padding(.vertical, 1)
                                    .background(Color.accentColor.opacity(0.14), in: Capsule())
                                    .foregroundStyle(Color.accentColor)
                                Text(item.triggerMode.shortTag)
                                    .font(.caption2)
                                    .foregroundStyle(.secondary)
                            }
                        }

                        Spacer()

                        Button("设置") {
                            isCreatingShortcut = false
                            editingShortcut = item
                        }
                        .controlSize(.small)

                        Button(role: .destructive) {
                            kbd.floatingShortcuts.removeAll { $0.id == item.id }
                        } label: {
                            Image(systemName: "trash")
                        }
                        .buttonStyle(.borderless)
                        .controlSize(.small)
                    }
                    .padding(.vertical, 2)
                }

                HStack {
                    Button {
                        isCreatingShortcut = true
                        editingShortcut = OPDFloatingShortcut(
                            name: "语音输入",
                            symbol: "mic.fill",
                            mods: OPDFloatingHidMod.rOpt,
                            usage: 0,
                            isFnKey: false,
                            triggerMode: .holdAndTap,
                            enabled: true
                        )
                    } label: {
                        Label("添加悬浮快捷键", systemImage: "plus.circle.fill")
                    }

                    Spacer()

                    if kbd.floatingShortcuts.contains(where: { $0.posX != nil || $0.posY != nil }) {
                        Button("重置全部位置") {
                            kbd.resetAllFloatingShortcutPositions()
                        }
                    }
                }
            }
        }
        .formStyle(.grouped)
        .sheet(item: $editingShortcut) { item in
            OPDFloatingShortcutEditorSheet(
                isNew: isCreatingShortcut,
                item: item,
                onSave: { updated in
                    if let idx = kbd.floatingShortcuts.firstIndex(where: { $0.id == updated.id }) {
                        kbd.floatingShortcuts[idx] = updated
                    } else {
                        kbd.floatingShortcuts.append(updated)
                        if !kbd.floatingShortcutsEnabled {
                            kbd.floatingShortcutsEnabled = true
                        }
                    }
                    editingShortcut = nil
                },
                onCancel: {
                    editingShortcut = nil
                }
            )
        }
    }

    private func sizePresetButton(title: String, target: Double) -> some View {
        let active = abs(kbd.keyboardScale - target) < 0.015
        return Button(title) {
            kbd.keyboardScale = target
        }
        .buttonStyle(.borderedProminent)
        .tint(active ? .blue : .secondary)
        .controlSize(.small)
    }
}

// MARK: - Isolated Live Sensor / Thermal Readout Leaves (Zero full-Form rebuilds!)

@available(macOS 26.0, *)
private struct OPDHingeLiveValueView: View {
    @ObservedObject var live: OPDLiveTelemetryFeed

    var body: some View {
        if live.hingeValid && live.hingeAngleDeg >= 0 {
            Text("\(live.hingeAngleDeg)° · \(live.hingeClosed ? "已合盖" : "已展开")")
                .font(.callout.monospacedDigit())
                .foregroundStyle(live.hingeClosed ? .orange : .green)
        } else {
            Text(live.hingeSupported ? "等待传感器数据" : "待刷入 Wave 2B 内核")
                .font(.caption)
                .foregroundStyle(.secondary)
        }
    }
}

@available(macOS 26.0, *)
private struct OPDAlsLiveValueView: View {
    @ObservedObject var live: OPDLiveTelemetryFeed

    var body: some View {
        if live.alsValid && live.alsLux >= 0 {
            Text("\(live.alsLux) lux")
                .font(.caption.monospacedDigit())
                .foregroundStyle(.primary)
        } else {
            Text(live.alsSupported ? "等待传感器数据（零空转）" : "等待传感器数据（待刷入 Wave 2B 内核）")
                .font(.caption)
                .foregroundStyle(.secondary)
        }
    }
}

@available(macOS 26.0, *)
private struct OPDOrientLiveValueView: View {
    @ObservedObject var live: OPDLiveTelemetryFeed
    let currentDeg: Int32

    var body: some View {
        if !live.orientSupported {
            Text("传感器未连接")
                .font(.caption)
                .foregroundStyle(.secondary)
        } else if live.sensorOrient >= 0 && live.sensorOrient <= 3 {
            let deg = live.sensorOrient * 90
            let name = (deg == 0) ? "竖屏 0°" : (deg == 90 ? "横屏 90°" : (deg == 180 ? "倒置 180°" : "反向横屏 270°"))
            Text("当前感应：\(name)")
                .font(.caption.monospacedDigit())
                .foregroundStyle(.green)
        } else {
            Text("平放桌面 · 保持当前 \(currentDeg)°")
                .font(.caption.monospacedDigit())
                .foregroundStyle(.secondary)
        }
    }
}

@available(macOS 26.0, *)
private struct OPDAwdlLiveValueView: View {
    @ObservedObject var live: OPDLiveTelemetryFeed

    var body: some View {
        HStack(spacing: 5) {
            Circle()
                .fill(live.awdlActive ? Color.green : Color.secondary.opacity(0.5))
                .frame(width: 7, height: 7)
            Text(live.awdlActive ? "awdl0 活跃" : "awdl0 待机")
                .font(.caption)
                .foregroundStyle(live.awdlActive ? .green : .secondary)
        }
    }
}

@available(macOS 26.0, *)
private struct OPDPowerLiveThermalRow: View {
    @ObservedObject var live: OPDLiveTelemetryFeed

    var body: some View {
        let s = live.sample
        if s.thermalValid || s.batTempC > 1 {
            HStack(spacing: 12) {
                if s.thermalValid {
                    Label(String(format: "CPU %.1f°C", s.cpuPeakTempC), systemImage: "thermometer.medium")
                        .foregroundStyle(s.cpuPeakTempC >= 82 ? .red : (s.cpuPeakTempC >= 65 ? .orange : .green))
                    Text(String(format: "GPU %.1f°C", s.gpuTempC)).foregroundStyle(.secondary)
                    Text("温控 L\(s.thermalLevel)").foregroundStyle(.secondary)
                }
                if s.cpuPClockMhz > 0 {
                    Text(String(format: "X3 %.2f GHz", Double(s.cpuPClockMhz) / 1000.0)).foregroundStyle(.secondary)
                }
            }
            .font(.caption.monospacedDigit())
        }
    }
}

// MARK: - 3. Display, Dual-Screen & Audio

@available(macOS 26.0, *)
struct OPDDisplaySensorsSettingsView: View {
    @ObservedObject var store: TouchControlStore
    @ObservedObject var telemetry: OPDTelemetryStore
    @State private var screenSummary: String = ""

    var body: some View {
        Form {
            Section("MIX Fold 3 双屏切换（babylon-screen）") {
                HStack(spacing: 10) {
                    Button("仅内屏 (1080×958)") { telemetry.switchDisplay("inner") }
                        .buttonStyle(.borderedProminent)
                        .tint(telemetry.displayMode == 0 ? .blue : .secondary)
                    Button("仅外屏 (540×1260)") { telemetry.switchDisplay("outer") }
                        .buttonStyle(.borderedProminent)
                        .tint(telemetry.displayMode == 1 ? .blue : .secondary)
                    Button("双屏扩展") { telemetry.switchDisplay("dual") }
                        .buttonStyle(.borderedProminent)
                        .tint(telemetry.displayMode == 3 ? .blue : .secondary)
                }
                .disabled(telemetry.switchingDisplay)

                if !screenSummary.isEmpty {
                    Text(screenSummary).font(.caption).foregroundStyle(.secondary)
                }
            }

            Section("窗口与屏幕旋转（kern.unixnu_babylon_orient）") {
                HStack {
                    Label("加速度计姿态", systemImage: "gyroscope")
                    Spacer()
                    OPDOrientLiveValueView(live: telemetry.liveFeed, currentDeg: store.displayRotationDeg)
                }
                Toggle("陀螺仪 4 向自动旋屏（仅内屏，保留外屏触控映射）", isOn: Binding(
                    get: { store.autoRotateEnable },
                    set: { store.bridge.setAutoRotateEnableValue($0) }
                ))
                Toggle("方向锁定", isOn: Binding(get: { store.rotationLocked }, set: { store.bridge.setRotationLockedValue($0) }))
                Toggle("切屏 / 旋屏后自动适应前台窗口大小", isOn: $store.autoResizeWindowOnRotation)
                Toggle("动态音量键（随屏幕旋转交换 +/-）", isOn: Binding(
                    get: { store.dynamicVolumeKeys },
                    set: { store.bridge.setDynamicVolumeKeysValue($0) }
                ))
                Toggle("旋屏过渡动画", isOn: Binding(
                    get: { store.rotationAnimation },
                    set: { store.bridge.setRotationAnimationValue($0) }
                ))
                Picker("手动旋转主屏角度", selection: Binding(
                    get: { store.displayRotationDeg },
                    set: { store.bridge.setDisplayRotationDeg($0, fromUser: true) }
                )) {
                    Text("0° 默认").tag(Int32(0))
                    Text("90°").tag(Int32(90))
                    Text("180°").tag(Int32(180))
                    Text("270°").tag(Int32(270))
                }
                .pickerStyle(.segmented)
            }

            Section("折叠铰链与屏下环境光传感器") {
                HStack {
                    Label("铰链开合状态", systemImage: "iphone.gen3.radiowaves.left.and.right")
                    Spacer()
                    OPDHingeLiveValueView(live: telemetry.liveFeed)
                }

                Toggle("合盖自动切换外屏（kern.unixnu_babylon_auto_fold）", isOn: Binding(
                    get: { telemetry.autoFoldEnabled },
                    set: { telemetry.setAutoFold($0) }
                ))
                .disabled(!telemetry.autoFoldSupported || telemetry.switchingAutoFold)
                if !telemetry.autoFoldSupported {
                    Text("当前内核未导出 kern.unixnu_babylon_auto_fold，刷入 Wave 2B 内核后自动解锁。")
                        .font(.caption)
                        .foregroundStyle(.secondary)
                }

                VStack(alignment: .leading, spacing: 6) {
                    HStack {
                        Label(telemetry.displayMode == 1 ? "外屏亮度（直控 OLED）" : "屏幕亮度（内/外屏通用）",
                              systemImage: "sun.max.fill")
                        Spacer()
                        Text("\(Int(round(telemetry.displayBrightness * 100)))%")
                            .font(.body.monospacedDigit())
                            .foregroundStyle(.secondary)
                    }
                    HStack(spacing: 8) {
                        Image(systemName: "sun.min")
                            .foregroundStyle(.secondary)
                        Slider(
                            value: Binding(
                                get: { telemetry.displayBrightness },
                                set: { telemetry.setDisplayBrightness($0, editing: true) }
                            ),
                            in: 0.05...1.0,
                            onEditingChanged: { editing in
                                telemetry.setDisplayBrightness(telemetry.displayBrightness, editing: editing)
                            }
                        )
                        Image(systemName: "sun.max")
                            .foregroundStyle(.secondary)
                    }
                    Text("内屏联动系统原生 CoreBrightness；合盖切外屏时自动通过 kern.unixnu_babylon_brightness 直接调节外屏 OLED 硬件亮度。")
                        .font(.caption)
                        .foregroundStyle(.secondary)
                }

                Toggle("自动调节亮度（联动系统原生 CoreBrightness）", isOn: $telemetry.autoBrightnessEnabled)
                HStack {
                    Text("当前环境光照度")
                        .font(.caption)
                        .foregroundStyle(.secondary)
                    Spacer()
                    OPDAlsLiveValueView(live: telemetry.liveFeed)
                }
            }

            Section("隔空投送（AirDrop / AWDL）") {
                Picker("隔空投送接收模式", selection: Binding(
                    get: { telemetry.airDropMode },
                    set: { telemetry.setAirDropMode($0) }
                )) {
                    Text("接收关闭").tag(0)
                    Text("仅限联系人").tag(1)
                    Text("所有人").tag(2)
                }
                .pickerStyle(.segmented)
                .disabled(telemetry.switchingAirDrop)

                HStack {
                    Text("WCN7850 软件 AWDL 状态")
                        .font(.caption)
                        .foregroundStyle(.secondary)
                    Spacer()
                    OPDAwdlLiveValueView(live: telemetry.liveFeed)
                }
            }

            Section("内置麦克风源与 RNNoise 降噪") {
                Picker("当前麦克风通道", selection: Binding(
                    get: { telemetry.micSource },
                    set: { telemetry.setMicSource($0) }
                )) {
                    Text("AMIC1（底部主麦 · 推荐）").tag(1)
                    Text("AMIC2").tag(2)
                    Text("AMIC3").tag(3)
                    Text("AMIC4").tag(4)
                    Text("AMIC5").tag(5)
                }

                Toggle("麦克风 RNNoise 实时 AI 降噪（48 kHz 零重采样）", isOn: Binding(
                    get: { telemetry.micDenoiseEnabled },
                    set: { telemetry.setMicDenoise($0) }
                ))
                .disabled(!telemetry.micDenoiseSupported)

                Text(telemetry.micDenoiseSupported
                     ? "在 CoreAudio HAL 采集线程实时运行 BSD RNNoise（0 堆分配、0 锁），关闭时 100% 原始直通且不占 CPU。"
                     : "未检测到支持降噪属性 ('mcdn') 的 ShengAudio.driver，部署新版音频插件并重启 coreaudiod 后自动解锁。")
                    .font(.caption)
                    .foregroundStyle(.secondary)
            }

            Section("MIX Fold 3 摄像头（CoreMediaIO / Spectra 680）") {
                HStack {
                    Text("驱动与扩展状态")
                    Spacer()
                    let hwText = telemetry.cameraKernelPresent
                        ? "内核已就绪 (L\(telemetry.cameraHwLevel))"
                        : "未检测到内核驱动（自动测试彩条回退）"
                    let appText = telemetry.cameraAppInstalled ? "扩展已安装" : "待安装 BabylonCamera.app"
                    Text("\(hwText) · \(appText)")
                        .font(.system(size: 12, design: .monospaced))
                        .foregroundStyle(telemetry.cameraKernelPresent && telemetry.cameraHwLevel >= 3 ? .green : .secondary)
                }

                if !telemetry.cameraDiagSummary.isEmpty {
                    Text(telemetry.cameraDiagSummary)
                        .font(.system(size: 11, design: .monospaced))
                        .foregroundStyle(.secondary)
                }

                Picker("前置镜头源", selection: Binding(
                    get: { telemetry.cameraFrontModeSelection },
                    set: { telemetry.setCameraFrontMode($0) }
                )) {
                    Text("自动跟随开合").tag(-1)
                    Text("固定内屏前置").tag(0)
                    Text("固定外屏前置").tag(1)
                }
                .pickerStyle(.segmented)

                Text(telemetry.cameraFrontAutoFold
                     ? "当前已启用跟随开合自动切换（展开→内屏前置，合盖→外屏前置），当前激活：\(telemetry.cameraFrontSensor == 1 ? "外屏前置 (cam-sensor2)" : "内屏前置 (cam-sensor1)")。"
                     : "已手动锁定：\(telemetry.cameraFrontSensor == 1 ? "外屏前置 (cam-sensor2)" : "内屏前置 (cam-sensor1)")。")
                    .font(.caption)
                    .foregroundStyle(.secondary)

                Picker("后置镜头源", selection: Binding(
                    get: { telemetry.cameraRearSensor },
                    set: { telemetry.setCameraRearSensor($0) }
                )) {
                    Text("主摄").tag(2)
                    Text("超广角").tag(3)
                    Text("3.2× 长焦").tag(4)
                    Text("5× 潜望").tag(5)
                }
                .pickerStyle(.segmented)

                Picker("帧输出模式", selection: Binding(
                    get: { telemetry.cameraTestPatternMode },
                    set: { telemetry.setCameraTestPatternMode($0) }
                )) {
                    Text("自动（硬件优先/无流回退彩条）").tag(0)
                    Text("强制测试彩条").tag(1)
                    Text("仅硬件帧").tag(2)
                }

                HStack(spacing: 10) {
                    if telemetry.cameraAppInstalled {
                        Button("打开 BabylonCamera 扩展管理") {
                            NSWorkspace.shared.openApplication(
                                at: URL(fileURLWithPath: "/Applications/BabylonCamera.app"),
                                configuration: NSWorkspace.OpenConfiguration(),
                                completionHandler: nil
                            )
                        }
                    }
                    Button("打开 Photo Booth 测试") {
                        NSWorkspace.shared.openApplication(
                            at: URL(fileURLWithPath: "/System/Applications/Photo Booth.app"),
                            configuration: NSWorkspace.OpenConfiguration(),
                            completionHandler: nil
                        )
                    }
                    Button("刷新状态") {
                        telemetry.refreshCameraStatus()
                    }
                }
            }
        }
        .formStyle(.grouped)
        .onAppear {
            telemetry.refreshSwitchesFromKernel()
            refreshScreenSummary()
        }
    }

    private func refreshScreenSummary() {
        var ids = [CGDirectDisplayID](repeating: 0, count: 8)
        var cnt: UInt32 = 0
        CGGetOnlineDisplayList(8, &ids, &cnt)
        var parts: [String] = []
        for i in 0..<Int(cnt) {
            let d = ids[i]
            if let m = CGDisplayCopyDisplayMode(d) {
                let tag = CGDisplayIsBuiltin(d) != 0 ? "内屏" : "外屏"
                parts.append(String(format: "%@ %zux%zu pt (%zux%zu px @ %.0fHz)", tag, m.width, m.height, m.pixelWidth, m.pixelHeight, m.refreshRate))
            }
        }
        screenSummary = parts.joined(separator: "  |  ")
    }
}

// MARK: - 4. Power & System

@available(macOS 26.0, *)
struct OPDPowerSystemSettingsView: View {
    @ObservedObject var store: TouchControlStore
    @ObservedObject var telemetry: OPDTelemetryStore

    var body: some View {
        let powerDesc: String = {
            switch telemetry.powerMode {
            case 1: return "节能模式（LOW_POWER）：限制大核与 GPU 峰值频点并优先调度小核，显著降低整机发热与待机功耗。"
            case 2: return "性能模式（HIGH_POWER）：放开 SM8550 X3 大核与 Adreno GPU 升频上限，适合编译或重度渲染（发热较高）。"
            default: return "均衡模式（AUTO）：按负载与温控动态调度三丛集频率，兼顾流畅度与发热控制。"
            }
        }()
        return Form {
            Section("功耗与性能模式（kern.unixnu_power_mode）") {
                Picker("当前功耗档位", selection: Binding(
                    get: { telemetry.powerMode },
                    set: { telemetry.setPowerMode($0) }
                )) {
                    Label("节能", systemImage: "leaf.fill").tag(1)
                    Label("均衡", systemImage: "gauge.medium").tag(0)
                    Label("性能", systemImage: "flame.fill").tag(2)
                }
                .pickerStyle(.segmented)
                .disabled(telemetry.switchingPowerMode)

                Text(powerDesc)
                    .font(.caption)
                    .foregroundStyle(.secondary)

                OPDPowerLiveThermalRow(live: telemetry.liveFeed)
            }

            Section("屏幕刷新率与联动（kern.unixnu_vsync_hz）") {
                Picker("刷新率档位", selection: Binding(
                    get: { telemetry.vsyncSupported ? telemetry.vsyncHz : 120 },
                    set: { telemetry.setVsyncHz($0) }
                )) {
                    Label("60 Hz 省电", systemImage: "tortoise.fill").tag(60)
                    Label("120 Hz 流畅", systemImage: "bolt.fill").tag(120)
                }
                .pickerStyle(.segmented)
                .disabled(!telemetry.vsyncSupported || telemetry.switchingVsyncHz)

                Toggle("节能模式自动切换 60Hz（切回均衡/性能恢复 120Hz）", isOn: $telemetry.auto60HzInLowPower)

                Text(telemetry.vsyncSupported
                     ? "通过内核 IOMFB VSync 节拍实时切换 60Hz/120Hz（无黑屏、无面板重初始化），开机自动记忆恢复。"
                     : "当前内核未导出 kern.unixnu_vsync_hz（维持 120Hz），刷入 Wave 2B 内核后自动解锁。")
                    .font(.caption)
                    .foregroundStyle(.secondary)
            }

            Section("电池健康与限充（kern.unixnu_charge_limit）") {
                Toggle("启用 80% 护电池充电上限（开机自动记忆）", isOn: Binding(
                    get: { telemetry.chargeLimitOn },
                    set: { telemetry.setChargeLimit(enabled: $0) }
                ))
                .disabled(telemetry.switchingChargeLimit)
                Text("通过内核 sysctl kern.unixnu_charge_limit=80/0 实时生效并自动持久化；插电且电量 ≥80% 时进入旁路供电降温。")
                    .font(.caption)
                    .foregroundStyle(.secondary)
            }

            Section("5G 蜂窝网络（Snapdragon X70 · en1）") {
                HStack(spacing: 8) {
                    Label(
                        telemetry.cellConnected
                            ? "\(telemetry.cellCarrierName.isEmpty ? "5G 蜂窝" : telemetry.cellCarrierName) · \(telemetry.cellRatLabel) 已连接"
                            : (telemetry.cellStage >= 12 ? "基带运行中（未拨号）" : "5G 基带未启动"),
                        systemImage: telemetry.cellConnected ? "antenna.radiowaves.left.and.right" : "antenna.radiowaves.left.and.right.slash"
                    )
                    .foregroundStyle(telemetry.cellConnected ? .green : .primary)
                    Spacer()
                    if telemetry.cellBusy {
                        ProgressView().controlSize(.small)
                    }
                    Button(telemetry.cellConnected ? "断开数据" : "启动并连接 5G") {
                        telemetry.toggleCellularConnection()
                    }
                    .buttonStyle(.borderedProminent)
                    .tint(telemetry.cellConnected ? .red : .green)
                    .disabled(!telemetry.cellAvailable || !telemetry.cellHelperPresent || telemetry.cellBusy)
                }

                Toggle("将 5G 虚拟网卡（en1）设为系统默认网络路由", isOn: Binding(
                    get: { telemetry.cellDefaultRoute },
                    set: { telemetry.setCellularDefaultRoute($0) }
                ))
                .disabled(!telemetry.cellConnected || telemetry.cellBusy)

                Text(telemetry.cellDetailedSummary)
                    .font(.caption)
                    .foregroundStyle(telemetry.cellConnected ? .green : .secondary)

                if telemetry.cellStage >= 12 {
                    HStack(spacing: 12) {
                        if !telemetry.cellIp.isEmpty {
                            Text("IP \(telemetry.cellIp)").monospacedDigit()
                        }
                        if telemetry.cellMtu > 0 {
                            Text("MTU \(telemetry.cellMtu)").monospacedDigit()
                        }
                        Text("收 \(telemetry.cellRxPkts) / 发 \(telemetry.cellTxPkts) 包").monospacedDigit()
                        Spacer()
                        if !telemetry.cellImei.isEmpty {
                            Text("IMEI \(telemetry.cellImei)").monospacedDigit()
                        }
                    }
                    .font(.caption)
                    .foregroundStyle(.secondary)

                    HStack(spacing: 8) {
                        Button("刷新信号状态") {
                            telemetry.performCellularAction("query", label: "刷新信号中…")
                        }
                        .disabled(telemetry.cellBusy || !telemetry.cellHelperPresent)

                        Button("关闭基带省电", role: .destructive) {
                            telemetry.performCellularAction("stop", label: "正在关闭基带…")
                        }
                        .disabled(telemetry.cellBusy || !telemetry.cellHelperPresent)
                    }
                }
            }

            Section("USB-C OTG 外设连接（kern.unixnu_babylon_otg）") {
                Picker("USB-C 运行模式", selection: Binding(
                    get: { telemetry.usbOtgMode },
                    set: { telemetry.setUsbOtgMode($0) }
                )) {
                    Text("关闭（网卡/串口）").tag(0)
                    Text("OTG USB 2.0 + 5V").tag(1)
                    Text("实验 USB 3.x + 5V").tag(2)
                }
                .pickerStyle(.segmented)
                .disabled(!telemetry.usbOtgAvailable || telemetry.switchingUsbOtg)

                Text(telemetry.usbOtgStatusSummary)
                    .font(.caption)
                    .foregroundStyle(telemetry.usbOtgFaultCode != 0 ? .red : (telemetry.usbOtgPeripheralConnected ? .green : .secondary))

                Text("冷启默认关闭（0 写入，优先保持 USB-C 网卡/串口与 USB-PD 快充）；开启后无外设闲置 10 分钟自动关闭，与快充互斥防倒灌。")
                    .font(.caption)
                    .foregroundStyle(.secondary)
            }

            Section("菜单栏状态指示") {
                Toggle("菜单栏显示电量与 CPU 负载", isOn: $telemetry.showMenuBarMetrics)
                Text("默认关闭以保持 0 Hz 后台轮询；开启后每 3 秒低频刷新并在息屏时暂停。")
                    .font(.caption)
                    .foregroundStyle(.secondary)
            }

            Section("双系统切换") {
                Button {
                    store.confirmAndRebootToAndroid(telemetry: telemetry)
                } label: {
                    Label("一键重启回 HyperOS（一次性）", systemImage: "arrow.triangle.2.circlepath")
                }
                Text(telemetry.rebootTargetSupported
                     ? "通过内核 kern.unixnu_babylon_reboot=hyperos 写入一次性启动标志并平滑重启至原厂 HyperOS；下次正常开机仍默认启动 macOS。"
                     : "当前内核未导出 kern.unixnu_babylon_reboot，升级至 RC6 双系统内核后自动解锁。")
                    .font(.caption)
                    .foregroundStyle(.secondary)
            }
        }
        .formStyle(.grouped)
        .onAppear {
            telemetry.refreshSwitchesFromKernel()
        }
    }
}
