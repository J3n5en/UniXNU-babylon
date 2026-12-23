// SPDX-License-Identifier: BSD-2-Clause-Patent
// MIX Fold 3 (babylon) Clear Liquid Glass Menu Bar Popover & Telemetry Store
// Dual-screen switcher (inner 1080x958 / outer 540x1260 / dual), battery + 80% charge limit,
// 8-core SM8550 CPU + Wi-Fi sparkline, virtual keyboard quick toggle, and Android reboot.

import AppKit
import Combine
import Foundation
import SwiftUI

enum OPDHistoryWindow: Int, CaseIterable, Identifiable {
    case oneMin = 60
    case fiveMin = 300
    case fifteenMin = 900

    var id: Int { rawValue }
    var label: String {
        switch self {
        case .oneMin: return "60s"
        case .fiveMin: return "5m"
        case .fifteenMin: return "15m"
        }
    }
}

@MainActor
final class OPDLiveTelemetryFeed: ObservableObject {
    @Published var sample: OPDCoreTelemetrySample = OPDCoreTelemetrySample()
    @Published var history: [OPDTelemetryHistoryPoint] = []
    @Published var alsSupported: Bool = false
    @Published var alsValid: Bool = false
    @Published var alsLux: Int = -1
    @Published var hingeSupported: Bool = false
    @Published var hingeValid: Bool = false
    @Published var hingeAngleDeg: Int = -1
    @Published var hingeClosed: Bool = false
    @Published var orientSupported: Bool = false
    @Published var sensorOrient: Int = -1
    @Published var awdlActive: Bool = false
}

@MainActor
final class OPDTelemetryStore: ObservableObject {
    let bridge = OPDTelemetryBridge()
    let liveFeed = OPDLiveTelemetryFeed()

    private var latestRawSample: OPDCoreTelemetrySample = OPDCoreTelemetrySample()

    @Published var historyWindow: OPDHistoryWindow = .oneMin {
        didSet {
            guard historyWindow != oldValue else { return }
            reloadHistory()
        }
    }

    private static let prefKeyPowerMode       = "BabylonSavedPowerMode"
    private static let prefKeyChargeLimit     = "BabylonSavedChargeLimit"
    private static let prefKeyVsyncHz         = "BabylonSavedVsyncHz"
    private static let prefKeyAuto60HzLowPwr  = "BabylonAuto60HzInLowPower"
    private static let prefKeyAutoBrightness  = "BabylonAutoBrightnessEnabled"
    private static let prefKeyAutoFold        = "BabylonSavedAutoFold"
    private static let prefKeySavedBrightness = "BabylonSavedBrightness"
    private static let prefKeyAlsBias         = "BabylonAlsBrightnessBias"
    private static let defaultSafeBrightness: Float = 0.35

    @Published var displayMode: Int = 0       // 0=inner, 1=outer, 2=mirror, 3=dual
    @Published var switchingDisplay: Bool = false
    @Published var chargeLimitOn: Bool = false
    @Published var chargeLimitPct: Int = 80
    @Published var switchingChargeLimit: Bool = false
    @Published var micSource: Int = 1         // 1..5
    @Published var powerMode: Int = 0         // 0=balanced, 1=low_power, 2=high_power
    @Published var switchingPowerMode: Bool = false

    // Runtime 60Hz/120Hz VSync refresh rate & low-power linkage
    @Published var vsyncHz: Int = 0           // 0=unsupported by kernel, 60 or 120
    @Published var switchingVsyncHz: Bool = false
    @Published var auto60HzInLowPower: Bool {
        didSet {
            UserDefaults.standard.set(auto60HzInLowPower, forKey: Self.prefKeyAuto60HzLowPwr)
            if auto60HzInLowPower && vsyncSupported && powerMode == 1 && vsyncHz != 60 {
                setVsyncHz(60, persist: true)
            }
        }
    }
    var vsyncSupported: Bool { vsyncHz == 60 || vsyncHz == 120 }

    // Wave 2B Sensors: Native CoreBrightness auto-brightness & Foldable hinge auto-fold
    private var syncingNativeAutoBrightness: Bool = false
    @Published var autoBrightnessEnabled: Bool {
        didSet {
            guard !syncingNativeAutoBrightness else { return }
            _ = bridge.setNativeAutoBrightnessEnabled(autoBrightnessEnabled)
            reconcileAlsTimer()
        }
    }
    @Published var userBrightnessBias: Double = 0.0
    @Published var autoFoldSupported: Bool = false
    @Published var autoFoldEnabled: Bool = false
    @Published var switchingAutoFold: Bool = false
    @Published var airDropMode: Int = 0       // 0=Off, 1=Contacts Only, 2=Everyone
    @Published var switchingAirDrop: Bool = false
    @Published var micDenoiseSupported: Bool = false
    @Published var micDenoiseEnabled: Bool = false
    @Published var cameraKernelPresent: Bool = false
    @Published var cameraAppInstalled: Bool = false
    @Published var cameraHwLevel: Int = 0
    @Published var cameraDiagSummary: String = ""
    @Published var cameraFrontAutoFold: Bool = true
    @Published var cameraFrontSensor: Int = 0
    @Published var cameraRearSensor: Int = 3
    @Published var cameraTestPatternMode: Int = 0

    // RC6 USB-C OTG runtime status (kern.unixnu_babylon_otg, cold-boot OFF by default)
    @Published var usbOtgAvailable: Bool = false
    @Published var usbOtgMode: Int = 0               // 0=Off, 1=USB2+5V, 2=USB3+5V
    @Published var usbOtgHostActive: Bool = false
    @Published var usbOtgPeripheralConnected: Bool = false
    @Published var usbOtgDfpHostConnected: Bool = false
    @Published var usbOtgVbusMv: Int = -1
    @Published var usbOtgVbusMa: Int = -1
    @Published var usbOtgIdleSec: Int = -1
    @Published var usbOtgIdleTimeoutSec: Int = 600
    @Published var usbOtgFaultCode: Int = 0
    @Published var switchingUsbOtg: Bool = false

    // RC6 One-Click Reboot to HyperOS sysctl availability
    @Published var rebootTargetSupported: Bool = false

    // 5G Cellular (Snapdragon X70 MPSS -> en1)
    @Published var cellAvailable: Bool = false
    @Published var cellHelperPresent: Bool = false
    @Published var cellStage: Int = 0
    @Published var cellNasState: Int = -1
    @Published var cellRat: Int = 0
    @Published var cellMcc: Int = 0
    @Published var cellMnc: Int = 0
    @Published var cellRsrp: Int = -999
    @Published var cellSimReady: Bool = false
    @Published var cellImei: String = ""
    @Published var cellNicUp: Bool = false
    @Published var cellEn1Up: Bool = false
    @Published var cellDefaultRoute: Bool = false
    @Published var cellIp: String = ""
    @Published var cellGw: String = ""
    @Published var cellDns: String = ""
    @Published var cellMtu: Int = 0
    @Published var cellTxPkts: Int = 0
    @Published var cellRxPkts: Int = 0
    @Published var cellNote: String = ""
    @Published var cellBusy: Bool = false
    @Published var cellBusyLabel: String = ""
    @Published var displayBrightness: Double = 0.55
    private var draggingBrightness: Bool = false

    var cellConnected: Bool {
        cellNicUp && cellEn1Up && !cellIp.isEmpty
    }

    var cellCarrierName: String {
        guard cellMcc > 0 else { return "" }
        if cellMcc == 460 {
            switch cellMnc {
            case 0, 2, 4, 7, 8: return "中国移动"
            case 1, 6, 9:       return "中国联通"
            case 3, 5, 11:      return "中国电信"
            case 15:            return "中国广电"
            default:            return "460-\(String(format: "%02d", cellMnc))"
            }
        }
        return "\(cellMcc)-\(String(format: "%02d", cellMnc))"
    }

    var cellRatLabel: String {
        switch cellRat {
        case 12: return "5G"
        case 8:  return "4G"
        case 5, 9: return "3G"
        case 4:  return "2G"
        default: return cellStage >= 12 ? "蜂窝" : "5G"
        }
    }

    var cellSignalValid: Bool {
        cellRsrp > -150 && cellRsrp < -30
    }

    var cellStatusBadge: String {
        if cellBusy { return cellBusyLabel.isEmpty ? "处理中…" : cellBusyLabel }
        if !cellAvailable { return "未支持" }
        if cellConnected {
            let tag = cellDefaultRoute ? "主路由" : "已连接"
            if cellSignalValid { return "\(cellRatLabel) · \(cellRsrp)dBm · \(tag)" }
            return "\(cellRatLabel) · \(tag)"
        }
        if cellStage >= 12 {
            if cellNasState == 1 { return "\(cellRatLabel) 已注册" }
            if cellNasState == 2 { return "搜网中…" }
            if cellNasState == 3 { return "无服务" }
            return "基带就绪"
        }
        return "已关闭"
    }

    var cellDetailedSummary: String {
        if !cellAvailable {
            return "当前内核未导出 kern.unixnu_babylon_modem。"
        }
        if !cellHelperPresent {
            return "缺少 /usr/local/bin/babylon-5g 控制脚本，请重新安装辅助组件。"
        }
        if cellBusy {
            return cellBusyLabel.isEmpty ? "正在执行 5G 基带操作…" : cellBusyLabel
        }
        if cellConnected {
            var parts: [String] = []
            if !cellCarrierName.isEmpty { parts.append("\(cellCarrierName) \(cellRatLabel)") }
            if cellSignalValid { parts.append("RSRP \(cellRsrp) dBm") }
            parts.append("en1 \(cellIp)")
            if !cellDns.isEmpty { parts.append("DNS \(cellDns)") }
            parts.append(cellDefaultRoute ? "系统默认走 5G" : "保留 Wi-Fi 默认路由")
            return parts.joined(separator: " · ")
        }
        if cellStage >= 12 {
            var parts: [String] = ["MPSS 运行中"]
            if cellSimReady { parts.append("SIM 就绪") }
            if !cellCarrierName.isEmpty { parts.append(cellCarrierName) }
            if cellSignalValid { parts.append("\(cellRsrp) dBm") }
            parts.append("尚未拨号")
            return parts.joined(separator: " · ")
        }
        return "基带冷启默认关闭（零待机功耗 · 严格只读 UFS 不写入任何分区）。"
    }

    var usbOtgStatusSummary: String {
        guard usbOtgAvailable else {
            return "当前内核未导出 kern.unixnu_babylon_otg（升级至 RC6 内核后自动解锁）。"
        }
        if usbOtgFaultCode != 0 {
            return "OTG 保护熔断（fault=\(usbOtgFaultCode)），已自动关闭 5V 供电。"
        }
        if usbOtgDfpHostConnected && usbOtgMode == 0 {
            return "已连接电脑（DFP 模式 · 保持 USB-C 网卡与串口优先）。"
        }
        if usbOtgMode == 0 {
            return "已关闭（冷启默认关闭，保持 USB-C 网卡/串口与正常快充）。"
        }
        let speedTag = (usbOtgMode == 2) ? "USB 3.x 实验模式" : "USB 2.0 + 5V"
        var parts: [String] = [speedTag]
        if usbOtgPeripheralConnected {
            parts.append("已连接外设")
        } else if usbOtgHostActive {
            if usbOtgIdleSec >= 0 && usbOtgIdleTimeoutSec > 0 {
                let rem = max(0, usbOtgIdleTimeoutSec - usbOtgIdleSec)
                parts.append("等待外设（约 \(rem / 60)m\(rem % 60)s 无外设自动关闭）")
            } else {
                parts.append("等待外设（10 分钟无外设自动关闭）")
            }
        }
        if usbOtgVbusMv > 0 {
            let vStr = String(format: "%.2fV", Double(usbOtgVbusMv) / 1000.0)
            if usbOtgVbusMa >= 0 {
                parts.append("\(vStr) / \(usbOtgVbusMa)mA")
            } else {
                parts.append(vStr)
            }
        }
        return parts.joined(separator: " · ")
    }

    var cameraFrontModeSelection: Int {
        cameraFrontAutoFold ? -1 : cameraFrontSensor
    }

    @Published var showMenuBarMetrics: Bool {
        didSet {
            UserDefaults.standard.set(showMenuBarMetrics, forKey: "BabylonShowMenuBarMetrics")
            reconcilePolling()
            onMenuBarMetricsChanged?(self)
        }
    }

    var onMenuBarMetricsChanged: ((OPDTelemetryStore) -> Void)?
    var onControlSwitchesChanged: (() -> Void)?

    private var popoverVisible = false
    private var mainWindowInterval: TimeInterval = 0 // 0=hidden/occluded/non-telemetry tab, 1.0=overview, 2.0=display/power
    private var currentPollInterval: TimeInterval = 0
    private var isAnyUIVisible: Bool { popoverVisible || mainWindowInterval > 0 }

    // Smooth ALS auto-brightness & brightness persistence runtime state (zero SwiftUI churn)
    private var alsTimer: Timer?
    private var brightnessSaveTimer: Timer?
    private var screenAsleep: Bool = false
    private var lastPersistedBrightness: Float = 0.35
    private var sleepObservers: [NSObjectProtocol] = []

    init() {
        let ud = UserDefaults.standard
        self.showMenuBarMetrics = ud.bool(forKey: "BabylonShowMenuBarMetrics")
        if ud.object(forKey: Self.prefKeyAuto60HzLowPwr) != nil {
            self.auto60HzInLowPower = ud.bool(forKey: Self.prefKeyAuto60HzLowPwr)
        } else {
            self.auto60HzInLowPower = true
        }
        var nativeAlsOn: ObjCBool = false
        if bridge.readNativeAutoBrightnessEnabled(&nativeAlsOn) {
            self.autoBrightnessEnabled = nativeAlsOn.boolValue
        } else {
            self.autoBrightnessEnabled = false
        }
        if ud.object(forKey: Self.prefKeyAlsBias) != nil {
            self.userBrightnessBias = min(max(ud.double(forKey: Self.prefKeyAlsBias), -0.35), 0.35)
        }
        if ud.object(forKey: Self.prefKeySavedBrightness) != nil {
            let saved = Float(ud.double(forKey: Self.prefKeySavedBrightness))
            self.lastPersistedBrightness = min(max(saved, 0.08), 1.00)
        } else {
            self.lastPersistedBrightness = Self.defaultSafeBrightness
        }

        bridge.onSampleUpdated = { [weak self] s in
            Task { @MainActor [weak self] in
                guard let self else { return }
                self.latestRawSample = s
                let newDM = Int(s.displayMode)
                let newChgOn = s.chgLimitOn
                let newChgPct = s.chgLimitPct > 0 ? Int(s.chgLimitPct) : 80
                let newMic = Int(s.micSource)
                let newPm = Int(s.powerMode)
                let newHz = Int(s.vsyncHz)

                let changed = (self.displayMode != newDM) ||
                              (!self.switchingChargeLimit && self.chargeLimitOn != newChgOn) ||
                              (newMic >= 1 && newMic <= 5 && self.micSource != newMic) ||
                              (!self.switchingPowerMode && newPm >= 0 && newPm <= 2 && self.powerMode != newPm)

                if self.displayMode != newDM { self.displayMode = newDM }
                if !self.switchingChargeLimit {
                    if self.chargeLimitOn != newChgOn { self.chargeLimitOn = newChgOn }
                    if self.chargeLimitPct != newChgPct { self.chargeLimitPct = newChgPct }
                }
                if newMic >= 1 && newMic <= 5 && self.micSource != newMic {
                    self.micSource = newMic
                }
                if !self.switchingPowerMode && newPm >= 0 && newPm <= 2 && self.powerMode != newPm {
                    self.powerMode = newPm
                }
                if !self.switchingVsyncHz && self.vsyncHz != newHz {
                    self.vsyncHz = newHz
                }
                if self.autoFoldSupported != s.autoFoldSupported {
                    self.autoFoldSupported = s.autoFoldSupported
                }
                if !self.switchingAutoFold && s.autoFoldSupported && self.autoFoldEnabled != s.autoFoldEnabled {
                    self.autoFoldEnabled = s.autoFoldEnabled
                }

                // Zero SwiftUI @Published churn when popover & main window are hidden/occluded!
                if self.isAnyUIVisible {
                    self.liveFeed.sample = s
                    self.reloadHistory()
                    if self.liveFeed.alsSupported != s.alsSupported { self.liveFeed.alsSupported = s.alsSupported }
                    if self.liveFeed.alsValid != s.alsValid { self.liveFeed.alsValid = s.alsValid }
                    if self.liveFeed.alsLux != Int(s.alsLux) { self.liveFeed.alsLux = Int(s.alsLux) }
                    if self.liveFeed.hingeSupported != s.hingeSupported { self.liveFeed.hingeSupported = s.hingeSupported }
                    if self.liveFeed.hingeValid != s.hingeValid { self.liveFeed.hingeValid = s.hingeValid }
                    if self.liveFeed.hingeAngleDeg != Int(s.hingeAngleDeg) { self.liveFeed.hingeAngleDeg = Int(s.hingeAngleDeg) }
                    if self.liveFeed.hingeClosed != s.hingeClosed { self.liveFeed.hingeClosed = s.hingeClosed }
                    if self.liveFeed.orientSupported != s.orientSupported { self.liveFeed.orientSupported = s.orientSupported }
                    if self.liveFeed.sensorOrient != Int(s.sensorOrient) { self.liveFeed.sensorOrient = Int(s.sensorOrient) }
                    if self.liveFeed.awdlActive != s.awdlActive { self.liveFeed.awdlActive = s.awdlActive }
                    self.refreshCellularStatus()
                }

                if changed {
                    self.onControlSwitchesChanged?()
                }
                if self.showMenuBarMetrics {
                    self.onMenuBarMetricsChanged?(self)
                }
            }
        }
        bridge.onDisplayModeChanged = { [weak self] newMode in
            Task { @MainActor [weak self] in
                guard let self else { return }
                let m = Int(newMode)
                self.bridge.notifyAlsDisplayChanged()
                if self.displayMode != m {
                    self.displayMode = m
                    self.onControlSwitchesChanged?()
                }
            }
        }
        bridge.onCameraFrontSensorChanged = { [weak self] sensorId, autoFold in
            Task { @MainActor [weak self] in
                guard let self else { return }
                let s = Int(sensorId)
                let af = autoFold
                if self.cameraFrontAutoFold != af { self.cameraFrontAutoFold = af }
                if self.cameraFrontSensor != s { self.cameraFrontSensor = s }
            }
        }
        setupSleepObservers()
        refreshSwitchesFromKernel()
        restorePersistedChargeLimitIfNeeded()
        restorePersistedPowerModeIfNeeded()
        restorePersistedVsyncHzIfNeeded()
        restorePersistedAutoFoldIfNeeded()
        restorePersistedBrightnessOnLaunch()
        reconcileAlsTimer()
    }

    private func setupSleepObservers() {
        let wc = NSWorkspace.shared.notificationCenter
        let onSleep: (Notification) -> Void = { [weak self] _ in
            Task { @MainActor [weak self] in
                guard let self else { return }
                self.snapshotCurrentBrightnessIfChanged()
                self.screenAsleep = true
                self.reconcileAlsTimer()
            }
        }
        let onWake: (Notification) -> Void = { [weak self] _ in
            Task { @MainActor [weak self] in
                guard let self else { return }
                self.screenAsleep = false
                self.reconcileAlsTimer()
            }
        }
        sleepObservers.append(wc.addObserver(forName: NSWorkspace.screensDidSleepNotification, object: nil, queue: .main, using: onSleep))
        sleepObservers.append(wc.addObserver(forName: NSWorkspace.sessionDidResignActiveNotification, object: nil, queue: .main, using: onSleep))
        sleepObservers.append(wc.addObserver(forName: NSWorkspace.screensDidWakeNotification, object: nil, queue: .main, using: onWake))
        sleepObservers.append(wc.addObserver(forName: NSWorkspace.sessionDidBecomeActiveNotification, object: nil, queue: .main, using: onWake))
    }

    func refreshSwitchesFromKernel() {
        let dm = Int(bridge.readDisplayMode())
        if displayMode != dm { displayMode = dm }
        let cl = Int(bridge.readChargeLimit())
        if !switchingChargeLimit {
            let clOn = (cl >= 60 && cl <= 95)
            let clPct = clOn ? cl : 80
            if chargeLimitOn != clOn { chargeLimitOn = clOn }
            if chargeLimitPct != clPct { chargeLimitPct = clPct }
        }
        let mic = Int(bridge.readMicSource())
        if mic >= 1 && mic <= 5 && micSource != mic { micSource = mic }
        let pm = Int(bridge.readPowerMode())
        if !switchingPowerMode && pm >= 0 && pm <= 2 && powerMode != pm { powerMode = pm }
        let hz = Int(bridge.readVsyncHz())
        if !switchingVsyncHz && vsyncHz != hz { vsyncHz = hz }

        var alsV: ObjCBool = false
        var luxVal: Int32 = -1
        let alsSup = bridge.readAlsValid(&alsV, lux: &luxVal)
        if liveFeed.alsSupported != alsSup { liveFeed.alsSupported = alsSup }
        if liveFeed.alsValid != alsV.boolValue { liveFeed.alsValid = alsV.boolValue }
        if liveFeed.alsLux != Int(luxVal) { liveFeed.alsLux = Int(luxVal) }

        var nativeAlsOn: ObjCBool = false
        if bridge.readNativeAutoBrightnessEnabled(&nativeAlsOn) && autoBrightnessEnabled != nativeAlsOn.boolValue {
            syncingNativeAutoBrightness = true
            autoBrightnessEnabled = nativeAlsOn.boolValue
            syncingNativeAutoBrightness = false
        }

        var hV: ObjCBool = false
        var hDeg: Int32 = -1
        var hCl: ObjCBool = false
        let hSup = bridge.readHingeValid(&hV, angleDeg: &hDeg, closed: &hCl)
        if liveFeed.hingeSupported != hSup { liveFeed.hingeSupported = hSup }
        if liveFeed.hingeValid != hV.boolValue { liveFeed.hingeValid = hV.boolValue }
        if liveFeed.hingeAngleDeg != Int(hDeg) { liveFeed.hingeAngleDeg = Int(hDeg) }
        if liveFeed.hingeClosed != hCl.boolValue { liveFeed.hingeClosed = hCl.boolValue }

        let af = Int(bridge.readAutoFold())
        let afSup = (af >= 0)
        if autoFoldSupported != afSup { autoFoldSupported = afSup }
        if !switchingAutoFold && afSup {
            let afOn = (af == 1)
            if autoFoldEnabled != afOn { autoFoldEnabled = afOn }
        }
        let ad = Int(bridge.readAirDropMode())
        if !switchingAirDrop && ad >= 0 && ad <= 2 && airDropMode != ad {
            airDropMode = ad
        }
        if !draggingBrightness {
            var curB: Float = 0.55
            if bridge.readDisplayBrightness(&curB) {
                let clamped = Double(min(max(curB, 0.05), 1.0))
                if abs(displayBrightness - clamped) > 0.015 {
                    displayBrightness = clamped
                }
            }
        }
        let awdl = bridge.readAwdlActive()
        if liveFeed.awdlActive != awdl { liveFeed.awdlActive = awdl }
        let md = Int(bridge.readMicDenoise())
        let mdSup = (md >= 0)
        if micDenoiseSupported != mdSup { micDenoiseSupported = mdSup }
        if mdSup {
            let mdOn = (md == 1)
            if micDenoiseEnabled != mdOn { micDenoiseEnabled = mdOn }
        }
        refreshCameraStatus()
        refreshUsbOtgStatus()
        refreshCellularStatus()
        let rSup = bridge.readRebootTargetSupported()
        if rebootTargetSupported != rSup { rebootTargetSupported = rSup }
    }

    func refreshCellularStatus() {
        let st = bridge.readCellularStatus()
        let avail = (st["available"] as? Bool) ?? false
        let helper = (st["helperPresent"] as? Bool) ?? false
        let stage = (st["stage"] as? Int) ?? 0
        let nas = (st["nasState"] as? Int) ?? -1
        let rat = (st["rat"] as? Int) ?? 0
        let mcc = (st["mcc"] as? Int) ?? 0
        let mnc = (st["mnc"] as? Int) ?? 0
        let rsrp = (st["rsrp"] as? Int) ?? -999
        let sim = (st["simReady"] as? Bool) ?? false
        let imei = (st["imei"] as? String) ?? ""
        let nicUp = (st["nicUp"] as? Bool) ?? false
        let en1Up = (st["en1Up"] as? Bool) ?? false
        let defRt = (st["defaultRoute"] as? Bool) ?? false
        let ip = (st["ip"] as? String) ?? ""
        let gw = (st["gw"] as? String) ?? ""
        let dns = (st["dns"] as? String) ?? ""
        let mtu = (st["mtu"] as? Int) ?? 0
        let tx = (st["txPkts"] as? Int) ?? 0
        let rx = (st["rxPkts"] as? Int) ?? 0
        let note = (st["note"] as? String) ?? ""
        if cellAvailable != avail { cellAvailable = avail }
        if cellHelperPresent != helper { cellHelperPresent = helper }
        if cellStage != stage { cellStage = stage }
        if cellNasState != nas { cellNasState = nas }
        if cellRat != rat { cellRat = rat }
        if cellMcc != mcc { cellMcc = mcc }
        if cellMnc != mnc { cellMnc = mnc }
        if cellRsrp != rsrp { cellRsrp = rsrp }
        if cellSimReady != sim { cellSimReady = sim }
        if cellImei != imei { cellImei = imei }
        if cellNicUp != nicUp { cellNicUp = nicUp }
        if cellEn1Up != en1Up { cellEn1Up = en1Up }
        if cellDefaultRoute != defRt { cellDefaultRoute = defRt }
        if cellIp != ip { cellIp = ip }
        if cellGw != gw { cellGw = gw }
        if cellDns != dns { cellDns = dns }
        if cellMtu != mtu { cellMtu = mtu }
        if cellTxPkts != tx { cellTxPkts = tx }
        if cellRxPkts != rx { cellRxPkts = rx }
        if cellNote != note { cellNote = note }
    }

    func performCellularAction(_ action: String, label: String) {
        guard cellAvailable, cellHelperPresent, !cellBusy else { return }
        cellBusy = true
        cellBusyLabel = label
        let b = bridge
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            _ = b.runCellularAction(action)
            DispatchQueue.main.async {
                guard let self else { return }
                self.cellBusy = false
                self.cellBusyLabel = ""
                self.refreshCellularStatus()
            }
        }
    }

    func toggleCellularConnection() {
        if cellConnected {
            performCellularAction("down", label: "正在断开 5G…")
        } else {
            performCellularAction("up", label: "正在启动基带并拨号…")
        }
    }

    func setCellularDefaultRoute(_ enabled: Bool) {
        guard cellConnected else { return }
        if enabled {
            performCellularAction("route-5g", label: "切换 5G 主路由…")
        } else {
            performCellularAction("route-wifi", label: "恢复 Wi-Fi 路由…")
        }
    }

    func refreshUsbOtgStatus() {
        let st = bridge.readUsbOtgStatus()
        let avail = (st["available"] as? Bool) ?? false
        let mode = (st["mode"] as? Int) ?? 0
        let host = (st["hostActive"] as? Bool) ?? false
        let conn = (st["peripheralConnected"] as? Bool) ?? false
        let dfp = (st["dfpHostConnected"] as? Bool) ?? false
        let mv = (st["vbusMv"] as? Int) ?? -1
        let ma = (st["vbusMa"] as? Int) ?? -1
        let idle = (st["idleSec"] as? Int) ?? -1
        let to = (st["idleTimeoutSec"] as? Int) ?? 600
        let flt = (st["faultCode"] as? Int) ?? 0
        if usbOtgAvailable != avail { usbOtgAvailable = avail }
        if !switchingUsbOtg && usbOtgMode != mode { usbOtgMode = mode }
        if usbOtgHostActive != host { usbOtgHostActive = host }
        if usbOtgPeripheralConnected != conn { usbOtgPeripheralConnected = conn }
        if usbOtgDfpHostConnected != dfp { usbOtgDfpHostConnected = dfp }
        if usbOtgVbusMv != mv { usbOtgVbusMv = mv }
        if usbOtgVbusMa != ma { usbOtgVbusMa = ma }
        if usbOtgIdleSec != idle { usbOtgIdleSec = idle }
        if usbOtgIdleTimeoutSec != to { usbOtgIdleTimeoutSec = to }
        if usbOtgFaultCode != flt { usbOtgFaultCode = flt }
    }

    func setUsbOtgMode(_ mode: Int) {
        guard usbOtgAvailable, mode >= 0 && mode <= 2, !switchingUsbOtg else { return }
        usbOtgMode = mode
        switchingUsbOtg = true
        let b = bridge
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            _ = b.setUsbOtgMode(Int32(mode))
            usleep(200000)
            DispatchQueue.main.async {
                guard let self else { return }
                self.switchingUsbOtg = false
                self.refreshUsbOtgStatus()
            }
        }
    }

    func refreshCameraStatus() {
        let st = bridge.readCameraStatus()
        let kp = (st["kernelPresent"] as? Bool) ?? false
        let app = (st["appInstalled"] as? Bool) ?? false
        let lvl = (st["hwLevel"] as? Int) ?? 0
        let diag = (st["diagSummary"] as? String) ?? ""
        let af = (st["frontAutoFold"] as? Bool) ?? true
        let fs = (st["frontSensor"] as? Int) ?? 0
        let rs = (st["rearSensor"] as? Int) ?? 3
        let pm = (st["testPatternMode"] as? Int) ?? 0
        if cameraKernelPresent != kp { cameraKernelPresent = kp }
        if cameraAppInstalled != app { cameraAppInstalled = app }
        if cameraHwLevel != lvl { cameraHwLevel = lvl }
        if cameraDiagSummary != diag { cameraDiagSummary = diag }
        if cameraFrontAutoFold != af { cameraFrontAutoFold = af }
        if cameraFrontSensor != fs { cameraFrontSensor = fs }
        if cameraRearSensor != rs { cameraRearSensor = rs }
        if cameraTestPatternMode != pm { cameraTestPatternMode = pm }
    }

    private func restorePersistedChargeLimitIfNeeded() {
        let ud = UserDefaults.standard
        guard ud.object(forKey: Self.prefKeyChargeLimit) != nil else { return }
        let saved = ud.bool(forKey: Self.prefKeyChargeLimit)
        if saved != chargeLimitOn {
            setChargeLimit(enabled: saved, persist: false)
        }
    }

    private func restorePersistedPowerModeIfNeeded() {
        let ud = UserDefaults.standard
        guard ud.object(forKey: Self.prefKeyPowerMode) != nil else { return }
        let saved = ud.integer(forKey: Self.prefKeyPowerMode)
        guard saved >= 0 && saved <= 2 else { return }
        if saved != powerMode {
            setPowerMode(saved, persist: false)
        }
    }

    private func restorePersistedVsyncHzIfNeeded() {
        guard vsyncSupported else { return }
        let ud = UserDefaults.standard
        if ud.object(forKey: Self.prefKeyVsyncHz) != nil {
            let saved = ud.integer(forKey: Self.prefKeyVsyncHz)
            if (saved == 60 || saved == 120) && saved != vsyncHz {
                setVsyncHz(saved, persist: false)
            }
        } else if auto60HzInLowPower && powerMode == 1 && vsyncHz != 60 {
            setVsyncHz(60, persist: false)
        }
    }

    private func restorePersistedAutoFoldIfNeeded() {
        guard autoFoldSupported else { return }
        let ud = UserDefaults.standard
        guard ud.object(forKey: Self.prefKeyAutoFold) != nil else { return }
        let saved = ud.bool(forKey: Self.prefKeyAutoFold)
        if saved != autoFoldEnabled {
            setAutoFold(saved, persist: false)
        }
    }

    func setPowerMode(_ mode: Int, persist: Bool = true) {
        guard mode >= 0 && mode <= 2 else { return }
        if persist {
            UserDefaults.standard.set(mode, forKey: Self.prefKeyPowerMode)
        }
        powerMode = mode
        switchingPowerMode = true
        onControlSwitchesChanged?()
        if persist && auto60HzInLowPower && vsyncSupported {
            let targetHz = (mode == 1) ? 60 : 120
            if vsyncHz != targetHz {
                setVsyncHz(targetHz, persist: true)
            }
        }
        let b = bridge
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            let ok = b.setPowerMode(Int32(mode))
            let actual = Int(b.readPowerMode())
            DispatchQueue.main.async {
                guard let self else { return }
                self.switchingPowerMode = false
                self.powerMode = ok ? mode : actual
                b.sampleNow()
                self.onControlSwitchesChanged?()
            }
        }
    }

    func setVsyncHz(_ hz: Int, persist: Bool = true) {
        guard hz == 60 || hz == 120 else { return }
        guard vsyncSupported || bridge.readVsyncHz() > 0 else { return }
        if persist {
            UserDefaults.standard.set(hz, forKey: Self.prefKeyVsyncHz)
        }
        vsyncHz = hz
        switchingVsyncHz = true
        onControlSwitchesChanged?()
        let b = bridge
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            let ok = b.setVsyncHz(Int32(hz))
            let actual = Int(b.readVsyncHz())
            DispatchQueue.main.async {
                guard let self else { return }
                self.switchingVsyncHz = false
                self.vsyncHz = ok ? hz : actual
                b.sampleNow()
                self.onControlSwitchesChanged?()
            }
        }
    }

    func setAutoFold(_ enabled: Bool, persist: Bool = true) {
        guard autoFoldSupported || bridge.readAutoFold() >= 0 else { return }
        if persist {
            UserDefaults.standard.set(enabled, forKey: Self.prefKeyAutoFold)
        }
        autoFoldEnabled = enabled
        switchingAutoFold = true
        let b = bridge
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            let ok = b.setAutoFold(enabled)
            let actual = Int(b.readAutoFold())
            DispatchQueue.main.async {
                guard let self else { return }
                self.switchingAutoFold = false
                self.autoFoldSupported = (actual >= 0)
                self.autoFoldEnabled = ok ? enabled : (actual == 1)
                b.sampleNow()
            }
        }
    }

    func switchDisplay(_ arg: String) {
        guard !switchingDisplay else { return }
        switchingDisplay = true
        bridge.runBabylonScreenArg(arg) { [weak self] _, newMode in
            Task { @MainActor [weak self] in
                guard let self else { return }
                self.switchingDisplay = false
                self.displayMode = Int(newMode)
                self.onControlSwitchesChanged?()
            }
        }
    }

    func setChargeLimit(enabled: Bool, persist: Bool = true) {
        if persist {
            UserDefaults.standard.set(enabled, forKey: Self.prefKeyChargeLimit)
        }
        chargeLimitOn = enabled
        chargeLimitPct = 80
        switchingChargeLimit = true
        onControlSwitchesChanged?()
        let val: Int32 = enabled ? 80 : 0
        let b = bridge
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            let ok = b.setChargeLimit(val)
            let actual = Int(b.readChargeLimit())
            DispatchQueue.main.async {
                guard let self else { return }
                self.switchingChargeLimit = false
                self.chargeLimitOn = ok ? enabled : (actual >= 60 && actual <= 95)
                self.chargeLimitPct = 80
                b.sampleNow()
                self.onControlSwitchesChanged?()
            }
        }
    }

    func setMicSource(_ src: Int) {
        guard src >= 1 && src <= 5 else { return }
        if bridge.setMicSource(Int32(src)) {
            micSource = src
            onControlSwitchesChanged?()
        }
    }

    func setMicDenoise(_ enabled: Bool) {
        guard micDenoiseSupported else { return }
        if bridge.setMicDenoise(enabled) {
            micDenoiseEnabled = enabled
            onControlSwitchesChanged?()
        }
    }

    func setAirDropMode(_ mode: Int) {
        guard mode >= 0 && mode <= 2, !switchingAirDrop else { return }
        airDropMode = mode
        switchingAirDrop = true
        let b = bridge
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            _ = b.setAirDropMode(Int32(mode))
            usleep(350000)
            let actual = Int(b.readAirDropMode())
            let awdl = b.readAwdlActive()
            DispatchQueue.main.async {
                guard let self else { return }
                self.switchingAirDrop = false
                if actual >= 0 && actual <= 2 { self.airDropMode = actual }
                if self.liveFeed.awdlActive != awdl { self.liveFeed.awdlActive = awdl }
            }
        }
    }

    func setCameraFrontMode(_ mode: Int) {
        if mode < 0 {
            cameraFrontAutoFold = true
            _ = bridge.setCameraFrontAutoFold(true)
            let resolved = Int(bridge.syncCameraFront(forCurrentFoldState: false))
            if cameraFrontSensor != resolved { cameraFrontSensor = resolved }
        } else if mode == 0 || mode == 1 {
            cameraFrontAutoFold = false
            cameraFrontSensor = mode
            _ = bridge.setCameraFrontSensor(Int32(mode))
        }
    }

    func setCameraFrontSensor(_ sensorId: Int) {
        setCameraFrontMode(sensorId)
    }

    func setCameraRearSensor(_ sensorId: Int) {
        guard sensorId >= 2 && sensorId <= 5 else { return }
        cameraRearSensor = sensorId
        _ = bridge.setCameraRearSensor(Int32(sensorId))
    }

    func setCameraTestPatternMode(_ mode: Int) {
        guard mode >= 0 && mode <= 2 else { return }
        cameraTestPatternMode = mode
        _ = bridge.setCameraTestPatternMode(Int32(mode))
    }

    func setDisplayBrightness(_ value: Double, editing: Bool) {
        let clamped = min(max(value, 0.05), 1.0)
        draggingBrightness = editing
        displayBrightness = clamped
        if bridge.setDisplayBrightness(Float(clamped)) {
            persistBrightnessValue(Float(clamped))
        }
    }

    func resetAlsBias() {
        bridge.resetAlsBias()
        userBrightnessBias = 0.0
        UserDefaults.standard.set(0.0, forKey: Self.prefKeyAlsBias)
        if autoBrightnessEnabled {
            pollAlsAndAdjustBrightness()
        }
    }

    // MARK: - Brightness Persistence & Smooth Under-Display OLED ALS Loop (Zero SwiftUI churn)

    private func persistBrightnessValue(_ value: Float) {
        let clamped = min(max(value, 0.08), 1.00)
        guard abs(clamped - lastPersistedBrightness) > 0.02 ||
              UserDefaults.standard.object(forKey: Self.prefKeySavedBrightness) == nil else { return }
        lastPersistedBrightness = clamped
        UserDefaults.standard.set(Double(clamped), forKey: Self.prefKeySavedBrightness)
    }

    private func snapshotCurrentBrightnessIfChanged() {
        var cur: Float = 0.35
        guard bridge.readDisplayBrightness(&cur), cur >= 0.05 else { return }
        persistBrightnessValue(cur)
    }

    private func restorePersistedBrightnessOnLaunch() {
        // When macOS native CoreBrightness auto-brightness is active, let corebrightnessd own display brightness.
        guard !autoBrightnessEnabled else { return }
        let target = lastPersistedBrightness
        _ = bridge.setDisplayBrightness(target)
    }

    private func reconcileAlsTimer() {
        alsTimer?.invalidate()
        alsTimer = nil
        brightnessSaveTimer?.invalidate()
        brightnessSaveTimer = nil
        guard !screenAsleep else { return }

        // Native CoreBrightness handles auto-brightness via BabylonAlsService; never run a competing software loop.
        if !autoBrightnessEnabled {
            // Ultra-light 15s passive saver (no @Published writes, ~0.00% CPU) so manual brightness survives abrupt reboot
            brightnessSaveTimer = Timer.scheduledTimer(withTimeInterval: 15.0, repeats: true) { [weak self] _ in
                Task { @MainActor [weak self] in
                    self?.snapshotCurrentBrightnessIfChanged()
                }
            }
            brightnessSaveTimer?.tolerance = 5.0
        }
    }

    private func pollAlsAndAdjustBrightness() {
        guard autoBrightnessEnabled && !screenAsleep else { return }
        var v: ObjCBool = false
        var lux: Int32 = -1
        let sup = bridge.readAlsValid(&v, lux: &lux)
        // Zero SwiftUI invalidations when UI is hidden!
        if isAnyUIVisible {
            if liveFeed.alsSupported != sup { liveFeed.alsSupported = sup }
            if liveFeed.alsValid != v.boolValue { liveFeed.alsValid = v.boolValue }
            if liveFeed.alsLux != Int(lux) { liveFeed.alsLux = Int(lux) }
        }
        guard sup, v.boolValue, lux >= 0 else { return }
        applyAutoBrightnessTick(lux: Int(lux))
    }

    private func applyAutoBrightnessTick(lux: Int) {
        var applied: Float = 0.35
        var biasChanged: ObjCBool = false
        let action = bridge.stepAutoBrightness(withRawLux: Int32(max(0, min(lux, 100000))),
                                               outAppliedBrightness: &applied,
                                               outBiasChanged: &biasChanged)
        if biasChanged.boolValue {
            let b = bridge.currentAlsBias()
            if abs(b - userBrightnessBias) > 0.005 {
                userBrightnessBias = b
            }
            UserDefaults.standard.set(b, forKey: Self.prefKeyAlsBias)
            persistBrightnessValue(applied)
        } else if action == 4 { // AlsAction::ApplyStep
            persistBrightnessValue(applied)
        }
    }

    func setPopoverVisible(_ visible: Bool) {
        let wasVisible = isAnyUIVisible
        popoverVisible = visible
        if !wasVisible && isAnyUIVisible {
            liveFeed.sample = latestRawSample
            reloadHistory()
        }
        reconcilePolling()
    }

    func setMainWindowVisible(_ visible: Bool, telemetryInterval: TimeInterval = 1.0) {
        let wasVisible = isAnyUIVisible
        mainWindowInterval = visible ? max(telemetryInterval, 0) : 0
        if !wasVisible && isAnyUIVisible {
            liveFeed.sample = latestRawSample
            reloadHistory()
        }
        reconcilePolling()
    }

    func reconcilePolling() {
        let desired: TimeInterval
        if popoverVisible {
            desired = 1.0
        } else if mainWindowInterval > 0 {
            desired = mainWindowInterval
        } else if showMenuBarMetrics {
            desired = 3.0
        } else {
            desired = 0
        }

        guard abs(desired - currentPollInterval) > 0.01 else { return }
        currentPollInterval = desired
        if desired > 0 {
            bridge.startPolling(withInterval: desired)
        } else {
            bridge.stopPolling()
        }
    }

    func stop() {
        snapshotCurrentBrightnessIfChanged()
        mainWindowInterval = 0
        popoverVisible = false
        currentPollInterval = 0
        alsTimer?.invalidate()
        alsTimer = nil
        brightnessSaveTimer?.invalidate()
        brightnessSaveTimer = nil
        for obs in sleepObservers {
            NSWorkspace.shared.notificationCenter.removeObserver(obs)
        }
        sleepObservers.removeAll()
        bridge.stopPolling()
    }

    func reloadHistory() {
        guard isAnyUIVisible else { return }
        liveFeed.history = bridge.history(forWindowSeconds: historyWindow.rawValue)
    }

    var menuBarMetricsTitle: String {
        guard showMenuBarMetrics else { return "" }
        let s = latestRawSample
        let cpu = s.cpuTotalUsage * 100.0
        if s.batValid {
            return String(format: "%u%% · %.0f%%", s.socPct, cpu)
        }
        return String(format: "CPU %.0f%%", cpu)
    }
}

// MARK: - Compact Sparkline & Bar Primitives

struct OPDSparklineView: View {
    let values: [Double]
    let color: Color
    let minVal: Double?
    let maxVal: Double?
    var fillOpacity: Double = 0.24

    var body: some View {
        Canvas { ctx, size in
            guard values.count >= 2, size.width > 2, size.height > 2 else { return }
            let lo = minVal ?? (values.min() ?? 0)
            let rawHi = maxVal ?? (values.max() ?? 1)
            let hi = max(rawHi, lo + 0.001)
            let stepX = size.width / CGFloat(values.count - 1)

            var line = Path()
            for (i, v) in values.enumerated() {
                let x = CGFloat(i) * stepX
                let frac = min(max((v - lo) / (hi - lo), 0), 1)
                let y = size.height - frac * (size.height - 2) - 1
                if i == 0 { line.move(to: CGPoint(x: x, y: y)) }
                else { line.addLine(to: CGPoint(x: x, y: y)) }
            }
            var area = line
            area.addLine(to: CGPoint(x: size.width, y: size.height))
            area.addLine(to: CGPoint(x: 0, y: size.height))
            area.closeSubpath()

            ctx.fill(area, with: .linearGradient(
                Gradient(colors: [color.opacity(fillOpacity), color.opacity(0.02)]),
                startPoint: CGPoint(x: 0, y: 0),
                endPoint: CGPoint(x: 0, y: size.height)
            ))
            ctx.stroke(line, with: .color(color), lineWidth: 1.5)
        }
    }
}

struct OPDDualSparklineView: View {
    let rx: [Double]
    let tx: [Double]

    var body: some View {
        let peak = max((rx.max() ?? 0), (tx.max() ?? 0), 10.0)
        ZStack {
            OPDSparklineView(values: rx, color: .blue, minVal: 0, maxVal: peak, fillOpacity: 0.25)
            OPDSparklineView(values: tx, color: .purple, minVal: 0, maxVal: peak, fillOpacity: 0.16)
        }
    }
}

struct OPDBatteryLimitBar: View {
    let socPct: Int
    let limitOn: Bool
    let limitPct: Int
    let charging: Bool

    var body: some View {
        GeometryReader { geo in
            let w = max(geo.size.width, 10)
            let socFrac = CGFloat(min(max(socPct, 0), 100)) / 100.0
            let limFrac = CGFloat(min(max(limitPct, 60), 95)) / 100.0
            let fillColor: Color = socPct <= 15 ? .red : (charging ? .green : .white)

            ZStack(alignment: .leading) {
                Capsule().fill(Color.white.opacity(0.22)).frame(height: 5)
                Capsule().fill(fillColor.opacity(0.95)).frame(width: max(w * socFrac, 4), height: 5)
                if limitOn {
                    Rectangle()
                        .fill(Color.yellow)
                        .frame(width: 2, height: 9)
                        .offset(x: max(0, min(w - 2, w * limFrac - 1)))
                }
            }
            .frame(height: 9)
        }
        .frame(height: 9)
    }
}

// MARK: - Main Slim Menu Bar Popover (Fits Both 540pt Outer & 1080pt Inner Screens)

@available(macOS 26.0, *)
struct OPDPopoverView: View {
    @ObservedObject var store: TouchControlStore
    @ObservedObject var kbd: OPDKeyboardController
    @ObservedObject var telemetry: OPDTelemetryStore
    @ObservedObject var live: OPDLiveTelemetryFeed
    let onDismiss: () -> Void
    let onOpenMainWindow: (OPDControlCenterSection) -> Void
    let onToggleKeyboard: () -> Void
    let onHeightChange: (CGFloat) -> Void

    private var s: OPDCoreTelemetrySample { live.sample }
    private var recent40: [OPDTelemetryHistoryPoint] { Array(live.history.suffix(40)) }

    var body: some View {
        GlassEffectContainer(spacing: 7) {
            VStack(spacing: 7) {
                // 1. MIX Fold 3 Dual-Screen Switcher
                displaySwitchCard
                // 1b. Quick Ecosystem & Sensor Chips (ALS | Auto-Rotate | AirDrop | Mic RNNoise)
                quickSensorRow
                // 1c. Front Camera Auto Follow-Fold Switcher (Auto | Inner | Outer)
                frontCameraQuickRow
                // 1d. 5G Cellular (Snapdragon X70 -> en1)
                if telemetry.cellAvailable {
                    cellularQuickRow
                }
                // 2. Battery & 80% Charge Limit
                powerCard
                // 3. SM8550 8-Core CPU & Wi-Fi Throughput
                cpuAndWifiCard
                // 4. Virtual Keyboard Toggle & Live Size Control
                keyboardQuickRow
                // 5. Window Entry
                entryRow
                // 6. Reboot to Android
                rebootRow
            }
        }
        .padding(8)
        .frame(width: 348)
        .fixedSize(horizontal: true, vertical: true)
        .onGeometryChange(for: CGFloat.self) { $0.size.height } action: { h in
            onHeightChange(h)
        }
        .environment(\.colorScheme, .dark)
    }

    private var displaySwitchCard: some View {
        VStack(spacing: 6) {
            HStack {
                Label("MIX Fold 3 屏幕切换", systemImage: "rectangle.split.2x1")
                    .font(.system(size: 10.5, weight: .semibold))
                    .foregroundStyle(.white.opacity(0.90))
                Spacer()
                Text(displayModeBadge)
                    .font(.system(size: 9.5, weight: .semibold))
                    .foregroundStyle(kCCBlue)
                    .padding(.horizontal, 6)
                    .padding(.vertical, 1.5)
                    .background(Color.black.opacity(0.28), in: Capsule())
            }
            HStack(spacing: 6) {
                screenPill(title: "仅内屏", icon: "ipad.landscape", active: telemetry.displayMode == 0) {
                    telemetry.switchDisplay("inner")
                }
                screenPill(title: "仅外屏", icon: "iphone", active: telemetry.displayMode == 1) {
                    telemetry.switchDisplay("outer")
                }
                screenPill(title: "双屏扩展", icon: "display.2", active: telemetry.displayMode == 3) {
                    telemetry.switchDisplay("dual")
                }
            }
            .disabled(telemetry.switchingDisplay)
            .opacity(telemetry.switchingDisplay ? 0.6 : 1.0)
        }
        .padding(.horizontal, 12)
        .padding(.vertical, 8)
        .glassEffect(.clear.tint(kCCGlassTint), in: RoundedRectangle(cornerRadius: 18, style: .continuous))
    }

    private var displayModeBadge: String {
        let base: String
        switch telemetry.displayMode {
        case 1: base = "外屏 540×1260"
        case 2: base = "双屏镜像"
        case 3: base = "双屏独立"
        default: base = "内屏 1080×958"
        }
        if live.hingeValid && live.hingeAngleDeg >= 0 {
            return "\(live.hingeAngleDeg)° · \(base)"
        }
        return base
    }

    private var quickSensorRow: some View {
        let airDropLabel: String = {
            switch telemetry.airDropMode {
            case 2: return "所有人"
            case 1: return "联系人"
            default: return "隔空投送"
            }
        }()
        return HStack(spacing: 5) {
            quickChip(
                title: "自动亮度",
                icon: telemetry.autoBrightnessEnabled ? "sun.max.fill" : "sun.min",
                active: telemetry.autoBrightnessEnabled,
                tint: .yellow
            ) {
                telemetry.autoBrightnessEnabled.toggle()
            }
            quickChip(
                title: "自动旋屏",
                icon: store.autoRotateEnable ? "rectangle.landscape.rotate" : "lock.rotation",
                active: store.autoRotateEnable && !store.rotationLocked,
                tint: kCCBlue
            ) {
                store.bridge.setAutoRotateEnableValue(!store.autoRotateEnable)
            }
            quickChip(
                title: airDropLabel,
                icon: "airplayaudio.circle.fill",
                active: telemetry.airDropMode > 0,
                tint: live.awdlActive ? .green : kCCBlue
            ) {
                telemetry.setAirDropMode((telemetry.airDropMode + 1) % 3)
            }
            .disabled(telemetry.switchingAirDrop)
            quickChip(
                title: "麦降噪",
                icon: telemetry.micDenoiseEnabled ? "waveform.badge.mic" : "mic",
                active: telemetry.micDenoiseSupported && telemetry.micDenoiseEnabled,
                tint: .purple
            ) {
                telemetry.setMicDenoise(!telemetry.micDenoiseEnabled)
            }
            .disabled(!telemetry.micDenoiseSupported)
            .opacity(telemetry.micDenoiseSupported ? 1.0 : 0.45)
            quickChip(
                title: telemetry.usbOtgMode == 2 ? "OTG 3.x" : (telemetry.usbOtgMode == 1 ? "OTG 开" : "OTG"),
                icon: telemetry.usbOtgMode > 0 ? "cable.connector.horizontal" : "cable.connector",
                active: telemetry.usbOtgAvailable && telemetry.usbOtgMode > 0,
                tint: telemetry.usbOtgPeripheralConnected ? .green : .orange
            ) {
                telemetry.setUsbOtgMode(telemetry.usbOtgMode > 0 ? 0 : 1)
            }
            .disabled(!telemetry.usbOtgAvailable || telemetry.switchingUsbOtg)
            .opacity(telemetry.usbOtgAvailable ? 1.0 : 0.45)
        }
        .padding(.horizontal, 8)
        .padding(.vertical, 6)
        .glassEffect(.clear.tint(kCCGlassTint), in: RoundedRectangle(cornerRadius: 16, style: .continuous))
    }

    private var frontCameraQuickRow: some View {
        let activeLens = telemetry.cameraFrontSensor == 1 ? "外屏" : "内屏"
        let badge = telemetry.cameraFrontAutoFold ? "自动·\(activeLens)" : "固定·\(activeLens)"
        return HStack(spacing: 6) {
            HStack(spacing: 4) {
                Image(systemName: "camera.aperture")
                    .font(.system(size: 10.5, weight: .semibold))
                    .foregroundStyle(.white.opacity(0.88))
                Text("前置")
                    .font(.system(size: 10.5, weight: .semibold))
                    .foregroundStyle(.white.opacity(0.90))
                Text(badge)
                    .font(.system(size: 9.0, weight: .semibold))
                    .foregroundStyle(telemetry.cameraFrontAutoFold ? .green : kCCBlue)
                    .padding(.horizontal, 5)
                    .padding(.vertical, 1)
                    .background(Color.black.opacity(0.28), in: Capsule())
            }
            Spacer(minLength: 2)
            HStack(spacing: 4) {
                frontCamPill(title: "自动", active: telemetry.cameraFrontAutoFold) {
                    telemetry.setCameraFrontMode(-1)
                }
                frontCamPill(title: "内屏", active: !telemetry.cameraFrontAutoFold && telemetry.cameraFrontSensor == 0) {
                    telemetry.setCameraFrontMode(0)
                }
                frontCamPill(title: "外屏", active: !telemetry.cameraFrontAutoFold && telemetry.cameraFrontSensor == 1) {
                    telemetry.setCameraFrontMode(1)
                }
            }
        }
        .padding(.horizontal, 10)
        .padding(.vertical, 6)
        .glassEffect(.clear.tint(kCCGlassTint), in: RoundedRectangle(cornerRadius: 16, style: .continuous))
    }

    private var cellularQuickRow: some View {
        let titleText: String = {
            if !telemetry.cellCarrierName.isEmpty && telemetry.cellStage >= 12 {
                return "\(telemetry.cellCarrierName)"
            }
            return "5G 蜂窝"
        }()
        let badgeColor: Color = {
            if telemetry.cellBusy { return .orange }
            if telemetry.cellConnected { return telemetry.cellDefaultRoute ? .green : kCCBlue }
            if telemetry.cellStage >= 12 && telemetry.cellNasState == 1 { return .teal }
            return .white.opacity(0.65)
        }()
        return HStack(spacing: 6) {
            HStack(spacing: 4) {
                Image(systemName: telemetry.cellConnected ? "antenna.radiowaves.left.and.right" : "antenna.radiowaves.left.and.right.slash")
                    .font(.system(size: 10.5, weight: .semibold))
                    .foregroundStyle(telemetry.cellConnected ? .green : .white.opacity(0.72))
                Text(titleText)
                    .font(.system(size: 10.5, weight: .semibold))
                    .foregroundStyle(.white.opacity(0.92))
                    .lineLimit(1)
                Text(telemetry.cellStatusBadge)
                    .font(.system(size: 9.0, weight: .semibold).monospacedDigit())
                    .foregroundStyle(badgeColor)
                    .padding(.horizontal, 5)
                    .padding(.vertical, 1)
                    .background(Color.black.opacity(0.28), in: Capsule())
                    .lineLimit(1)
            }
            Spacer(minLength: 2)
            HStack(spacing: 4) {
                if telemetry.cellConnected {
                    frontCamPill(
                        title: telemetry.cellDefaultRoute ? "主路由" : "副网口",
                        active: telemetry.cellDefaultRoute
                    ) {
                        telemetry.setCellularDefaultRoute(!telemetry.cellDefaultRoute)
                    }
                    .disabled(telemetry.cellBusy || !telemetry.cellHelperPresent)
                }
                Button {
                    telemetry.toggleCellularConnection()
                } label: {
                    Text(telemetry.cellBusy ? "…" : (telemetry.cellConnected ? "断开" : "连接"))
                        .font(.system(size: 10, weight: .semibold))
                        .foregroundStyle(.white)
                        .padding(.horizontal, 9)
                        .padding(.vertical, 3.5)
                        .background(
                            (telemetry.cellConnected ? Color.red.opacity(0.75) : Color.green.opacity(0.78)),
                            in: Capsule()
                        )
                }
                .buttonStyle(.plain)
                .disabled(telemetry.cellBusy || !telemetry.cellHelperPresent)
                .opacity((telemetry.cellBusy || !telemetry.cellHelperPresent) ? 0.55 : 1.0)
            }
        }
        .padding(.horizontal, 10)
        .padding(.vertical, 6)
        .glassEffect(.clear.tint(kCCGlassTint), in: RoundedRectangle(cornerRadius: 16, style: .continuous))
    }

    private func frontCamPill(title: String, active: Bool, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            Text(title)
                .font(.system(size: 10, weight: .semibold))
                .foregroundStyle(active ? .white : .white.opacity(0.76))
                .padding(.horizontal, 8)
                .padding(.vertical, 3.5)
                .background(active ? kCCBlue.opacity(0.88) : Color.white.opacity(0.10), in: Capsule())
        }
        .buttonStyle(.plain)
    }

    private func quickChip(title: String, icon: String, active: Bool, tint: Color, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            VStack(spacing: 2) {
                Image(systemName: icon)
                    .font(.system(size: 11.5, weight: .semibold))
                Text(title)
                    .font(.system(size: 9.5, weight: .semibold))
                    .lineLimit(1)
            }
            .foregroundStyle(active ? .white : .white.opacity(0.76))
            .frame(maxWidth: .infinity)
            .padding(.vertical, 5)
            .background(active ? tint.opacity(0.68) : Color.white.opacity(0.10), in: RoundedRectangle(cornerRadius: 11, style: .continuous))
            .contentShape(RoundedRectangle(cornerRadius: 11, style: .continuous))
        }
        .buttonStyle(.plain)
    }

    private func screenPill(title: String, icon: String, active: Bool, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            HStack(spacing: 4) {
                Image(systemName: icon)
                    .font(.system(size: 10.5, weight: .semibold))
                Text(title)
                    .font(.system(size: 11, weight: .semibold))
                    .lineLimit(1)
            }
            .foregroundStyle(active ? .white : .white.opacity(0.82))
            .frame(maxWidth: .infinity, minHeight: 28)
            .background(
                active ? kCCBlue.opacity(0.88) : Color.white.opacity(0.12),
                in: Capsule()
            )
            .contentShape(Capsule())
        }
        .buttonStyle(.plain)
    }

    private var powerCard: some View {
        let powerW = abs(Double(s.powerMw)) / 1000.0
        let charging = s.usbOnline && !s.dischg
        let bypassCooling = s.usbOnline && telemetry.chargeLimitOn && Int(s.socPct) >= telemetry.chargeLimitPct
        let statusLine: String = {
            if bypassCooling {
                return "旁路降温中 · 80% 护电池"
            } else if charging {
                return "正在充电 · \(telemetry.chargeLimitOn ? "80% 护电池开" : "未限充")"
            } else {
                return "电池供电 · \(telemetry.chargeLimitOn ? "80% 护电池开" : "120Hz")"
            }
        }()
        let cpuTempColor: Color = s.cpuPeakTempC >= 82 ? .red : (s.cpuPeakTempC >= 65 ? .orange : .green)

        return VStack(spacing: 6) {
            HStack(alignment: .center, spacing: 8) {
                VStack(alignment: .leading, spacing: 1) {
                    HStack(spacing: 4) {
                        Image(systemName: bypassCooling ? "snowflake" : (charging ? "bolt.batteryblock.fill" : "battery.75percent"))
                            .font(.system(size: 10.5, weight: .semibold))
                            .foregroundStyle(bypassCooling ? .cyan : (charging ? .green : .white.opacity(0.85)))
                        Text(s.batValid ? "\(s.socPct)%" : "--%")
                            .font(.system(size: 16, weight: .bold, design: .rounded).monospacedDigit())
                            .foregroundStyle(.white)
                        if powerW > 0.05 {
                            Text(String(format: "· %.1fW", powerW))
                                .font(.system(size: 11, weight: .semibold, design: .rounded).monospacedDigit())
                                .foregroundStyle(.white.opacity(0.82))
                        }
                    }
                    Text(statusLine)
                        .font(.system(size: 10, weight: .medium))
                        .foregroundStyle(bypassCooling ? .cyan : .white.opacity(0.78))
                        .lineLimit(1)
                }
                Spacer(minLength: 4)
                Button {
                    telemetry.setChargeLimit(enabled: !telemetry.chargeLimitOn)
                } label: {
                    Label(telemetry.chargeLimitOn ? "限充 80%" : "护电池", systemImage: telemetry.chargeLimitOn ? "battery.75percent" : "battery.100percent.bolt")
                        .font(.system(size: 10, weight: .semibold))
                        .foregroundStyle(telemetry.chargeLimitOn ? .yellow : .white.opacity(0.86))
                        .padding(.horizontal, 8)
                        .frame(height: 24)
                        .background(Color.white.opacity(telemetry.chargeLimitOn ? 0.22 : 0.12), in: Capsule())
                }
                .buttonStyle(.plain)
            }

            OPDBatteryLimitBar(
                socPct: Int(s.socPct),
                limitOn: telemetry.chargeLimitOn,
                limitPct: telemetry.chargeLimitPct,
                charging: charging
            )

            // Live Thermal & Power Mode Selector (节能 | 均衡 | 性能)
            if s.thermalValid || s.batTempC > 1 {
                HStack(spacing: 6) {
                    if s.thermalValid {
                        HStack(spacing: 3) {
                            Image(systemName: "thermometer.medium")
                                .font(.system(size: 9.5, weight: .semibold))
                                .foregroundStyle(cpuTempColor)
                            Text(String(format: "CPU %.0f°C", s.cpuPeakTempC))
                                .font(.system(size: 10, weight: .semibold, design: .rounded).monospacedDigit())
                                .foregroundStyle(cpuTempColor)
                        }
                        Text(String(format: "GPU %.0f°C", s.gpuTempC))
                            .font(.system(size: 10, weight: .medium, design: .rounded).monospacedDigit())
                            .foregroundStyle(.white.opacity(0.78))
                    }
                    if s.batTempC > 1 {
                        Text(String(format: "电池 %.1f°C", s.batTempC))
                            .font(.system(size: 10, weight: .medium, design: .rounded).monospacedDigit())
                            .foregroundStyle(.white.opacity(0.78))
                    }
                    Spacer(minLength: 2)
                    if s.cpuPClockMhz > 0 {
                        Text(String(format: "X3 %.1fG", Double(s.cpuPClockMhz) / 1000.0))
                            .font(.system(size: 9.5, weight: .medium, design: .rounded).monospacedDigit())
                            .foregroundStyle(.white.opacity(0.68))
                    }
                }
            }

            HStack(spacing: 5) {
                powerModePill(title: "节能", icon: "leaf.fill", active: telemetry.powerMode == 1, tint: .green) {
                    telemetry.setPowerMode(1)
                }
                powerModePill(title: "均衡", icon: "gauge.medium", active: telemetry.powerMode == 0, tint: kCCBlue) {
                    telemetry.setPowerMode(0)
                }
                powerModePill(title: "性能", icon: "flame.fill", active: telemetry.powerMode == 2, tint: .orange) {
                    telemetry.setPowerMode(2)
                }
            }
            .disabled(telemetry.switchingPowerMode)
            .opacity(telemetry.switchingPowerMode ? 0.65 : 1.0)

            // Direct Brightness Slider (works on both inner OLED and folded outer OLED via kernel fallback)
            HStack(spacing: 6) {
                Image(systemName: "sun.min.fill")
                    .font(.system(size: 10, weight: .semibold))
                    .foregroundStyle(.white.opacity(0.65))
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
                .controlSize(.mini)
                .tint(.white)
                Image(systemName: "sun.max.fill")
                    .font(.system(size: 10.5, weight: .semibold))
                    .foregroundStyle(.white.opacity(0.85))
                Text("\(Int(round(telemetry.displayBrightness * 100)))%")
                    .font(.system(size: 9.5, weight: .semibold, design: .rounded).monospacedDigit())
                    .foregroundStyle(.white.opacity(0.75))
                    .frame(width: 28, alignment: .trailing)
            }
            .padding(.horizontal, 6)
            .padding(.vertical, 3)
            .background(Color.white.opacity(0.08), in: Capsule())

            // Refresh Rate (60Hz | 120Hz) & Auto-Brightness quick controls
            HStack(spacing: 5) {
                if telemetry.vsyncSupported {
                    powerModePill(title: "60Hz", icon: "tortoise.fill", active: telemetry.vsyncHz == 60, tint: .teal) {
                        telemetry.setVsyncHz(60)
                    }
                    .disabled(telemetry.switchingVsyncHz)
                    powerModePill(title: "120Hz", icon: "bolt.fill", active: telemetry.vsyncHz == 120, tint: kCCBlue) {
                        telemetry.setVsyncHz(120)
                    }
                    .disabled(telemetry.switchingVsyncHz)
                } else {
                    HStack(spacing: 4) {
                        Image(systemName: "display")
                            .font(.system(size: 9.5, weight: .semibold))
                        Text("120Hz · 待新内核")
                            .font(.system(size: 10, weight: .medium))
                            .lineLimit(1)
                    }
                    .foregroundStyle(.white.opacity(0.55))
                    .frame(maxWidth: .infinity, minHeight: 24)
                    .background(Color.white.opacity(0.08), in: Capsule())
                }

                let alsTitle: String = {
                    if telemetry.autoBrightnessEnabled && live.alsValid {
                        return "光感 \(live.alsLux)lx"
                    }
                    return telemetry.autoBrightnessEnabled ? "自动亮度开" : "自动亮度"
                }()
                powerModePill(
                    title: alsTitle,
                    icon: telemetry.autoBrightnessEnabled ? "sun.max.fill" : "sun.max",
                    active: telemetry.autoBrightnessEnabled,
                    tint: .yellow
                ) {
                    telemetry.autoBrightnessEnabled.toggle()
                }
            }
        }
        .padding(.horizontal, 12)
        .padding(.vertical, 8)
        .glassEffect(.clear.tint(kCCGlassTint), in: RoundedRectangle(cornerRadius: 18, style: .continuous))
    }

    private func powerModePill(title: String, icon: String, active: Bool, tint: Color, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            HStack(spacing: 4) {
                Image(systemName: icon)
                    .font(.system(size: 10, weight: .semibold))
                Text(title)
                    .font(.system(size: 10.5, weight: .semibold))
                    .lineLimit(1)
            }
            .foregroundStyle(active ? .white : .white.opacity(0.80))
            .frame(maxWidth: .infinity, minHeight: 24)
            .background(active ? tint.opacity(0.88) : Color.white.opacity(0.11), in: Capsule())
            .contentShape(Capsule())
        }
        .buttonStyle(.plain)
    }

    private var cpuAndWifiCard: some View {
        let rxKB = s.wifiRxBps / 1024.0
        let txKB = s.wifiTxBps / 1024.0
        return HStack(spacing: 10) {
            VStack(alignment: .leading, spacing: 3) {
                HStack {
                    Text("SM8550")
                        .font(.system(size: 10, weight: .semibold))
                        .foregroundStyle(.white.opacity(0.9))
                    Spacer()
                    Text(String(format: "%.0f%%", s.cpuTotalUsage * 100.0))
                        .font(.system(size: 9.5, weight: .semibold, design: .rounded).monospacedDigit())
                        .foregroundStyle(.white.opacity(0.85))
                }
                OPDSparklineView(values: recent40.map(\.cpuUsagePct), color: .cyan, minVal: 0, maxVal: 100)
                    .frame(height: 20)
            }
            .frame(maxWidth: .infinity)

            Rectangle().fill(Color.white.opacity(0.18)).frame(width: 0.75, height: 32)

            VStack(alignment: .leading, spacing: 3) {
                HStack {
                    Text("Wi-Fi")
                        .font(.system(size: 10, weight: .semibold))
                        .foregroundStyle(.white.opacity(0.9))
                    Spacer()
                    Text("↓\(fmtRate(rxKB)) ↑\(fmtRate(txKB))")
                        .font(.system(size: 9, weight: .medium, design: .rounded).monospacedDigit())
                        .foregroundStyle(.white.opacity(0.8))
                        .lineLimit(1)
                }
                OPDDualSparklineView(rx: recent40.map(\.wifiRxKBps), tx: recent40.map(\.wifiTxKBps))
                    .frame(height: 20)
            }
            .frame(maxWidth: .infinity)
        }
        .padding(.horizontal, 12)
        .padding(.vertical, 7)
        .glassEffect(.clear.tint(kCCGlassTint), in: RoundedRectangle(cornerRadius: 18, style: .continuous))
    }

    private var keyboardQuickRow: some View {
        HStack(spacing: 8) {
            Button {
                onDismiss()
                onToggleKeyboard()
            } label: {
                Label(kbd.isVisible ? "收起键盘" : "虚拟键盘", systemImage: kbd.isVisible ? "keyboard.chevron.compact.down" : "keyboard.fill")
                    .font(.system(size: 10.5, weight: .semibold))
                    .lineLimit(1)
                    .foregroundStyle(.white)
                    .padding(.horizontal, 10)
                    .frame(height: 24)
                    .background(kbd.isVisible ? kCCBlue.opacity(0.88) : Color.white.opacity(0.14), in: Capsule())
                    .contentShape(Capsule())
            }
            .buttonStyle(.plain)

            if kbd.hasCustomPosition {
                Button {
                    kbd.resetPanelPosition(animated: true)
                } label: {
                    Label("归位", systemImage: "arrow.uturn.backward")
                        .font(.system(size: 9.5, weight: .semibold))
                        .lineLimit(1)
                        .foregroundStyle(.white)
                        .padding(.horizontal, 7)
                        .frame(height: 22)
                        .background(Color.white.opacity(0.16), in: Capsule())
                        .contentShape(Capsule())
                }
                .buttonStyle(.plain)
                .help("恢复键盘默认底部位置")
            }

            Spacer(minLength: 4)

            Text("尺寸")
                .font(.system(size: 10, weight: .medium))
                .foregroundStyle(.white.opacity(0.75))

            HStack(spacing: 4) {
                Button {
                    kbd.stepKeyboardScale(by: -0.05)
                } label: {
                    Image(systemName: "minus")
                        .font(.system(size: 10, weight: .bold))
                        .foregroundStyle(.white)
                        .frame(width: 24, height: 22)
                        .background(Color.white.opacity(0.14), in: Capsule())
                }
                .buttonStyle(.plain)
                .disabled(kbd.keyboardScale <= OPDKeyboardController.minKeyboardScale + 0.001)
                .opacity(kbd.keyboardScale <= OPDKeyboardController.minKeyboardScale + 0.001 ? 0.45 : 1.0)

                Button {
                    kbd.keyboardScale = 1.0
                } label: {
                    Text(String(format: "%.0f%%", kbd.keyboardScale * 100))
                        .font(.system(size: 10.5, weight: .semibold, design: .rounded).monospacedDigit())
                        .foregroundStyle(.white)
                        .frame(width: 40, height: 22)
                        .contentShape(Rectangle())
                }
                .buttonStyle(.plain)
                .help("点击恢复 100% 默认尺寸")

                Button {
                    kbd.stepKeyboardScale(by: 0.05)
                } label: {
                    Image(systemName: "plus")
                        .font(.system(size: 10, weight: .bold))
                        .foregroundStyle(.white)
                        .frame(width: 24, height: 22)
                        .background(Color.white.opacity(0.14), in: Capsule())
                }
                .buttonStyle(.plain)
                .disabled(kbd.keyboardScale >= OPDKeyboardController.maxKeyboardScale - 0.001)
                .opacity(kbd.keyboardScale >= OPDKeyboardController.maxKeyboardScale - 0.001 ? 0.45 : 1.0)
            }
        }
        .padding(.horizontal, 10)
        .padding(.vertical, 5)
        .glassEffect(.clear.tint(kCCGlassTint), in: Capsule())
    }

    private var entryRow: some View {
        HStack(spacing: 6) {
            Button {
                onDismiss()
                onOpenMainWindow(.overview)
            } label: {
                Label("完整面板…", systemImage: "gauge.with.dots.needle.67percent")
                    .font(.system(size: 10.5, weight: .semibold))
                    .lineLimit(1)
                    .foregroundStyle(.white)
                    .frame(maxWidth: .infinity, minHeight: 28)
                    .contentShape(Capsule())
            }
            .buttonStyle(.plain)
            .glassEffect(.clear.tint(kCCGlassTint).interactive(), in: .capsule)

            Button {
                onDismiss()
                onOpenMainWindow(.keyboard)
            } label: {
                Label("键盘与设置…", systemImage: "gearshape.fill")
                    .font(.system(size: 10.5, weight: .semibold))
                    .lineLimit(1)
                    .foregroundStyle(.white)
                    .frame(maxWidth: .infinity, minHeight: 28)
                    .contentShape(Capsule())
            }
            .buttonStyle(.plain)
            .glassEffect(.clear.tint(kCCGlassTint).interactive(), in: .capsule)
        }
    }

    private var rebootRow: some View {
        HStack(spacing: 6) {
            Button {
                onDismiss()
                DispatchQueue.main.asyncAfter(deadline: .now() + 0.15) {
                    OPDUnlockDaemonClient.triggerLockScreen()
                }
            } label: {
                HStack(spacing: 5) {
                    Image(systemName: "lock.fill")
                        .font(.system(size: 10.5, weight: .semibold))
                    Text("立即锁屏")
                        .font(.system(size: 11, weight: .semibold))
                }
                .foregroundStyle(.white)
                .frame(maxWidth: .infinity, minHeight: 27)
                .contentShape(Capsule())
            }
            .buttonStyle(.plain)
            .glassEffect(.clear.tint(kCCGlassTint).interactive(), in: .capsule)

            Button {
                onDismiss()
                store.confirmAndRebootToAndroid(telemetry: telemetry)
            } label: {
                HStack(spacing: 5) {
                    Image(systemName: "arrow.triangle.2.circlepath")
                        .font(.system(size: 10.5, weight: .semibold))
                    Text("重启回 HyperOS")
                        .font(.system(size: 11, weight: .semibold))
                }
                .foregroundStyle(.white)
                .frame(maxWidth: .infinity, minHeight: 27)
                .contentShape(Capsule())
            }
            .buttonStyle(.plain)
            .glassEffect(.clear.tint(kCCGlassTint).interactive(), in: .capsule)
        }
    }

    private func fmtRate(_ kbps: Double) -> String {
        if kbps >= 1024 { return String(format: "%.1fM", kbps / 1024.0) }
        return String(format: "%.0fK", kbps)
    }
}
