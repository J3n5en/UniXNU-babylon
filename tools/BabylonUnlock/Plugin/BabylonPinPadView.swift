// SPDX-License-Identifier: BSD-2-Clause-Patent
// BabylonPinPadView — Fullscreen Dark Clear Liquid Glass 3x3 Pattern, PIN & Native Password
// Unlock UI adapted for Xiaomi MIX Fold 3 dual screens:
//   - Inner screen: 1080x958 pt (2160x1916 @ 2x)
//   - Outer screen: 540x1260 pt (1080x2520 @ 2x)

import AppKit
import Combine
import ImageIO
import SwiftUI

enum BabylonUnlockMode: String {
    case pin
    case pattern
    case nativePassword
}

enum BabylonHandedness: String, CaseIterable {
    case left
    case center
    case right

    var symbolName: String {
        switch self {
        case .left:   return "arrow.left.to.line"
        case .center: return "align.horizontal.center.fill"
        case .right:  return "arrow.right.to.line"
        }
    }
}

struct BabylonUnlockStatusModel {
    var username: String = "babylon"
    var pinEnabled: Bool = true
    var pinLength: Int = 6
    var patternEnabled: Bool = true
    var fingerprintEnabled: Bool = false
    var fingerprintDbEnrolled: Bool = false
    var fingerprintAvailable: Bool = false
    var defaultMode: String = "pattern"
    var handedness: String = "center"
    var hidePattern: Bool = false
    var failCount: Int = 0
    var cooldownRemaining: Int = 0
    var triesUntilNextLock: Int = 5
    var forceNativePassword: Bool = false
    var vaultCorrupt: Bool = false

    static func parse(json: String) -> BabylonUnlockStatusModel {
        var m = BabylonUnlockStatusModel()
        guard let data = json.data(using: .utf8),
              let dict = try? JSONSerialization.jsonObject(with: data) as? [String: Any] else {
            m.forceNativePassword = true
            m.vaultCorrupt = true
            return m
        }
        if let u = dict["username"] as? String, !u.isEmpty { m.username = u }
        if let v = dict["pinEnabled"] as? Bool { m.pinEnabled = v }
        if let v = dict["pinLength"] as? Int, v >= 4 && v <= 8 { m.pinLength = v }
        if let v = dict["patternEnabled"] as? Bool { m.patternEnabled = v }
        if let v = dict["fingerprintEnabled"] as? Bool { m.fingerprintEnabled = v }
        if let v = dict["fingerprintDbEnrolled"] as? Bool { m.fingerprintDbEnrolled = v }
        if let v = dict["fingerprintAvailable"] as? Bool { m.fingerprintAvailable = v }
        if let v = dict["defaultMode"] as? String { m.defaultMode = v }
        if let v = dict["handedness"] as? String { m.handedness = v }
        if let v = dict["hidePattern"] as? Bool { m.hidePattern = v }
        if let v = dict["failCount"] as? Int { m.failCount = v }
        if let v = dict["cooldownRemaining"] as? Int { m.cooldownRemaining = v }
        if let v = dict["triesUntilNextLock"] as? Int { m.triesUntilNextLock = v }
        if let v = dict["forceNativePassword"] as? Bool { m.forceNativePassword = v }
        if let v = dict["vaultCorrupt"] as? Bool { m.vaultCorrupt = v }
        return m
    }
}

@MainActor
final class BabylonFpUiBridge: ObservableObject {
    @Published var state: String = "hidden" // hidden | listening | no_match | matched | locked_out | password_changed
    @Published var message: String = ""
    @Published var remainingAttempts: Int = 5
    @Published var shakeCounter: Int = 0
}

private func loadLockscreenBackdrop() -> NSImage? {
    let cachedPath = "/Library/Caches/org.unixnu.babylonunlock.backdrop.jpg"
    if let img = NSImage(contentsOfFile: cachedPath) {
        return img
    }
    let candidates = [
        "/System/Library/Desktop Pictures/.wallpapers/Sonoma Horizon/Sonoma Horizon.heic",
        "/System/Library/Desktop Pictures/Sonoma.heic",
        "/System/Library/Desktop Pictures/Sequoia.heic",
        "/System/Library/Desktop Pictures/Mac Blue.heic",
        "/System/Library/Desktop Pictures/Radial Sky Blue.heic",
    ]
    for path in candidates {
        let url = URL(fileURLWithPath: path)
        guard let src = CGImageSourceCreateWithURL(url as CFURL, nil) else { continue }
        let opts: [CFString: Any] = [
            kCGImageSourceCreateThumbnailFromImageAlways: true,
            kCGImageSourceCreateThumbnailWithTransform: true,
            kCGImageSourceThumbnailMaxPixelSize: 1080,
        ]
        if let cg = CGImageSourceCreateThumbnailAtIndex(src, 0, opts as CFDictionary) {
            return NSImage(cgImage: cg, size: NSSize(width: cg.width, height: cg.height))
        }
    }
    return nil
}

struct BabylonShakeEffect: GeometryEffect {
    var animatableData: CGFloat

    func effectValue(size: CGSize) -> ProjectionTransform {
        let dx = sin(animatableData * .pi * 6.0) * 14.0 * (1.0 - min(animatableData, 1.0) * 0.25)
        return ProjectionTransform(CGAffineTransform(translationX: dx, y: 0))
    }
}

struct BabylonPinDigitKey: View {
    let digit: String
    let letters: String
    let diameter: CGFloat
    let disabled: Bool
    let onTouchDown: () -> Void

    @State private var isPressed = false

    var body: some View {
        VStack(spacing: 1) {
            Text(digit)
                .font(.system(size: diameter * 0.40, weight: .regular, design: .rounded))
                .foregroundStyle(.white)
                .shadow(color: .black.opacity(0.45), radius: 2, y: 1)
            if !letters.isEmpty {
                Text(letters)
                    .font(.system(size: max(9, diameter * 0.125), weight: .semibold, design: .rounded))
                    .tracking(1.2)
                    .foregroundStyle(.white.opacity(0.68))
            }
        }
        .frame(width: diameter, height: diameter)
        .background(
            Circle().fill(isPressed ? Color.white.opacity(0.28) : Color.clear)
        )
        .contentShape(Circle())
        .glassEffect(.clear.tint(.black.opacity(0.18)).interactive(), in: Circle())
        .overlay(
            Circle()
                .strokeBorder(
                    Color.white.opacity(isPressed ? 0.65 : 0.22),
                    lineWidth: isPressed ? 1.5 : 0.75
                )
        )
        .scaleEffect(isPressed ? 0.94 : 1.0)
        .animation(.easeOut(duration: 0.08), value: isPressed)
        .gesture(
            DragGesture(minimumDistance: 0)
                .onChanged { _ in
                    guard !disabled, !isPressed else { return }
                    isPressed = true
                    onTouchDown()
                }
                .onEnded { _ in
                    isPressed = false
                }
        )
    }
}

struct BabylonLockTouchKeyboard: View {
    @Binding var text: String
    let compactWidth: Bool
    let onSubmit: () -> Void

    @State private var shifted = false
    @State private var symbols = false
    @State private var moreSymbols = false

    private let rowsLower = [
        ["q","w","e","r","t","y","u","i","o","p"],
        ["a","s","d","f","g","h","j","k","l"],
        ["z","x","c","v","b","n","m"],
    ]
    private let rowsSymbols = [
        ["1","2","3","4","5","6","7","8","9","0"],
        ["-","/",":",";","(",")","$","&","@","\""],
        [".",",","?","!","'","_","#","%","*","+"],
    ]
    private let rowsMoreSymbols = [
        ["[","]","{","}","#","%","^","*","+","="],
        ["_","\\","|","~","<",">","`","€","£","¥"],
        [".",",","?","!","'","\"","@","$","&","/"],
    ]

    var body: some View {
        let hGap: CGFloat = compactWidth ? 4 : 6
        let sideKeyW: CGFloat = compactWidth ? 42 : 54
        let keyH: CGFloat = compactWidth ? 40 : 44

        VStack(spacing: compactWidth ? 6 : 8) {
            let activeRows = symbols ? (moreSymbols ? rowsMoreSymbols : rowsSymbols) : rowsLower
            ForEach(0..<activeRows.count, id: \.self) { r in
                HStack(spacing: hGap) {
                    if r == 2 && !symbols {
                        keyButton(symbol: shifted ? "shift.fill" : "shift", width: sideKeyW, height: keyH, active: shifted) {
                            shifted.toggle()
                        }
                    } else if r == 2 && symbols {
                        keyButton(label: moreSymbols ? "123" : "#+=", width: sideKeyW, height: keyH, active: moreSymbols) {
                            moreSymbols.toggle()
                        }
                    }
                    ForEach(Array(activeRows[r].enumerated()), id: \.offset) { _, ch in
                        let display = (!symbols && shifted) ? ch.uppercased() : ch
                        keyButton(label: display, width: nil, height: keyH, active: false) {
                            text.append(display)
                            if shifted { shifted = false }
                        }
                    }
                    if r == 2 {
                        keyButton(symbol: "delete.left", width: sideKeyW, height: keyH, active: false) {
                            if !text.isEmpty { text.removeLast() }
                        }
                    }
                }
            }
            HStack(spacing: compactWidth ? 6 : 8) {
                keyButton(label: symbols ? "ABC" : "123", width: compactWidth ? 64 : 76, height: keyH, active: symbols) {
                    symbols.toggle()
                    if !symbols { moreSymbols = false }
                }
                keyButton(label: "空格", width: nil, height: keyH, active: false) {
                    text.append(" ")
                }
                keyButton(symbol: "return", width: compactWidth ? 74 : 92, height: keyH, active: true) {
                    onSubmit()
                }
            }
        }
        .padding(compactWidth ? 8 : 12)
        .glassEffect(.clear.tint(.black.opacity(0.22)), in: RoundedRectangle(cornerRadius: compactWidth ? 18 : 22, style: .continuous))
    }

    @ViewBuilder
    private func keyButton(label: String? = nil,
                           symbol: String? = nil,
                           width: CGFloat?,
                           height: CGFloat,
                           active: Bool,
                           action: @escaping () -> Void) -> some View {
        Button(action: action) {
            Group {
                if let sym = symbol {
                    Image(systemName: sym)
                        .font(.system(size: compactWidth ? 14 : 16, weight: .semibold))
                } else if let lbl = label {
                    Text(lbl)
                        .font(.system(size: compactWidth ? 15 : 17, weight: .medium, design: .rounded))
                }
            }
            .foregroundStyle(.white)
            .frame(maxWidth: width == nil ? .infinity : width, minHeight: height, maxHeight: height)
            .background(
                RoundedRectangle(cornerRadius: 10, style: .continuous)
                    .fill(active ? Color.accentColor.opacity(0.55) : Color.white.opacity(0.14))
            )
            .contentShape(RoundedRectangle(cornerRadius: 10, style: .continuous))
        }
        .buttonStyle(.plain)
        .focusEffectDisabled()
    }
}

struct BabylonUnlockRootView: View {
    let initialStatus: BabylonUnlockStatusModel
    let onVerifyPin: (String, @escaping (Bool, String?, UInt32, UInt32, UInt32, Bool) -> Void) -> Void
    let onVerifyPattern: (String, @escaping (Bool, String?, UInt32, UInt32, UInt32, Bool) -> Void) -> Void
    let onVerifyNative: (String, String, @escaping (Bool, String?, UInt32, UInt32, UInt32, Bool) -> Void) -> Void
    let onUpdatePrefs: (String, String, Bool) -> Void
    let onFetchStatus: (@escaping (String) -> Void) -> Void
    let onSetFpListening: (Bool) -> Void
    @ObservedObject var fpBridge: BabylonFpUiBridge

    @State private var backdrop: NSImage? = nil
    @State private var now: Date = Date()
    @State private var status: BabylonUnlockStatusModel
    @State private var mode: BabylonUnlockMode
    @State private var handedness: BabylonHandedness
    @State private var hidePattern: Bool

    @State private var enteredPin: String = ""
    @State private var nativePassword: String = ""
    @State private var isVerifying: Bool = false
    @State private var isUnlocked: Bool = false
    @State private var isErrorState: Bool = false
    @State private var shakeTrigger: CGFloat = 0
    @State private var fpShakeTrigger: CGFloat = 0
    @State private var bannerMessage: String = ""
    @State private var cooldownSec: Int = 0
    @State private var forceNative: Bool = false

    private let clockTimer = Timer.publish(every: 1.0, on: .main, in: .common).autoconnect()

    init(initialStatus: BabylonUnlockStatusModel,
         fpBridge: BabylonFpUiBridge,
         onVerifyPin: @escaping (String, @escaping (Bool, String?, UInt32, UInt32, UInt32, Bool) -> Void) -> Void,
         onVerifyPattern: @escaping (String, @escaping (Bool, String?, UInt32, UInt32, UInt32, Bool) -> Void) -> Void,
         onVerifyNative: @escaping (String, String, @escaping (Bool, String?, UInt32, UInt32, UInt32, Bool) -> Void) -> Void,
         onUpdatePrefs: @escaping (String, String, Bool) -> Void,
         onFetchStatus: @escaping (@escaping (String) -> Void) -> Void,
         onSetFpListening: @escaping (Bool) -> Void) {
        self.initialStatus = initialStatus
        self.fpBridge = fpBridge
        self.onVerifyPin = onVerifyPin
        self.onVerifyPattern = onVerifyPattern
        self.onVerifyNative = onVerifyNative
        self.onUpdatePrefs = onUpdatePrefs
        self.onFetchStatus = onFetchStatus
        self.onSetFpListening = onSetFpListening

        _status = State(initialValue: initialStatus)
        _handedness = State(initialValue: BabylonHandedness(rawValue: initialStatus.handedness) ?? .center)
        _hidePattern = State(initialValue: initialStatus.hidePattern)
        _cooldownSec = State(initialValue: initialStatus.cooldownRemaining)
        _forceNative = State(initialValue: initialStatus.forceNativePassword)

        let initMode: BabylonUnlockMode
        var initBanner = ""
        if initialStatus.forceNativePassword || initialStatus.vaultCorrupt || (!initialStatus.pinEnabled && !initialStatus.patternEnabled) {
            initMode = .nativePassword
            if initialStatus.vaultCorrupt {
                initBanner = "保险库不可用，请使用系统密码登录"
            } else if initialStatus.forceNativePassword {
                initBanner = "错误次数过多，请使用系统密码登录以重置"
            }
        } else if initialStatus.defaultMode == "pattern" && initialStatus.patternEnabled {
            initMode = .pattern
        } else if initialStatus.pinEnabled {
            initMode = .pin
        } else {
            initMode = .pattern
        }
        _mode = State(initialValue: initMode)
        _bannerMessage = State(initialValue: initBanner)
    }

    // Dynamic sizing tailored to MIX Fold 3 inner (1080x958) & narrow outer (540x1260) screens.
    private func keyDiameter(for size: CGSize) -> CGFloat {
        let isLandscape = size.width > size.height
        if isLandscape {
            let byHeight = (size.height - 250.0) / 4.8
            let byWidth  = (size.width * 0.52 - 64.0) / 3.4
            return max(66.0, min(88.0, min(byHeight, byWidth)))
        } else {
            let byWidth  = (size.width - 108.0) / 3.6
            let byHeight = (size.height - 340.0) / 4.8
            return max(66.0, min(88.0, min(byWidth, byHeight)))
        }
    }

    private func patternGridSize(for size: CGSize) -> CGFloat {
        let isLandscape = size.width > size.height
        if isLandscape {
            return max(260.0, min(360.0, min(size.height - 240.0, size.width * 0.48)))
        } else {
            return max(260.0, min(340.0, min(size.width - 72.0, size.height - 360.0)))
        }
    }

    private var dateFormatter: DateFormatter {
        let f = DateFormatter()
        f.locale = Locale(identifier: "zh_CN")
        f.dateFormat = "M月d日 EEEE"
        return f
    }

    private var timeFormatter: DateFormatter {
        let f = DateFormatter()
        f.dateFormat = "HH:mm"
        return f
    }

    private func triggerErrorShake(_ msg: String) {
        bannerMessage = msg
        isErrorState = true
        withAnimation(.linear(duration: 0.38)) {
            shakeTrigger += 1.0
        }
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.55) {
            isErrorState = false
        }
    }

    private func handleDigit(_ d: String) {
        guard !isVerifying, !isUnlocked, cooldownSec <= 0, !forceNative else { return }
        guard enteredPin.count < status.pinLength else { return }
        enteredPin.append(d)
        if enteredPin.count == status.pinLength {
            submitPin(enteredPin)
        }
    }

    private func submitPin(_ pin: String) {
        isVerifying = true
        onVerifyPin(pin) { ok, errCode, failCnt, cdRem, triesLeft, forceNat in
            isVerifying = false
            if ok {
                isUnlocked = true
                bannerMessage = ""
                return
            }
            enteredPin = ""
            handleAuthFailure(errCode: errCode, failCnt: Int(failCnt), cdRem: Int(cdRem),
                              triesLeft: Int(triesLeft), forceNat: forceNat)
        }
    }

    private func submitPattern(_ nodes: [Int]) {
        guard !isVerifying, !isUnlocked, cooldownSec <= 0, !forceNative else { return }
        if nodes.count < 4 {
            triggerErrorShake("至少连接 4 个点")
            return
        }
        let patStr = nodes.map(String.init).joined(separator: "-")
        isVerifying = true
        onVerifyPattern(patStr) { ok, errCode, failCnt, cdRem, triesLeft, forceNat in
            isVerifying = false
            if ok {
                isUnlocked = true
                bannerMessage = ""
                return
            }
            handleAuthFailure(errCode: errCode, failCnt: Int(failCnt), cdRem: Int(cdRem),
                              triesLeft: Int(triesLeft), forceNat: forceNat)
        }
    }

    private func submitNativePassword() {
        guard !isVerifying, !nativePassword.isEmpty else { return }
        isVerifying = true
        let pw = nativePassword
        onVerifyNative(status.username, pw) { ok, _, _, _, _, _ in
            isVerifying = false
            if ok {
                isUnlocked = true
                nativePassword = ""
                bannerMessage = ""
            } else {
                nativePassword = ""
                triggerErrorShake("系统密码错误，请重试")
            }
        }
    }

    private func handleAuthFailure(errCode: String?, failCnt: Int, cdRem: Int, triesLeft: Int, forceNat: Bool) {
        status.failCount = failCnt
        status.triesUntilNextLock = triesLeft
        if errCode == "system_password_changed" {
            forceNative = true
            mode = .nativePassword
            onSetFpListening(false)
            triggerErrorShake("系统密码已更新，请用系统密码登录后运行 babylon-unlock-ctl 重新同步")
            return
        }
        if errCode == "vault_corrupt" || errCode == "daemon_unreachable" {
            forceNative = true
            mode = .nativePassword
            onSetFpListening(false)
            triggerErrorShake("保险库异常，已自动切换至系统密码")
            return
        }
        if forceNat {
            forceNative = true
            mode = .nativePassword
            onSetFpListening(false)
            triggerErrorShake("错误次数过多，已强制切换至系统密码")
            return
        }
        if cdRem > 0 {
            cooldownSec = cdRem
            onSetFpListening(false)
            triggerErrorShake("已锁定，请 \(cdRem) 秒后重试")
            return
        }
        if triesLeft > 0 {
            triggerErrorShake("验证失败，还剩 \(triesLeft) 次机会")
        } else {
            triggerErrorShake("验证失败，请重试")
        }
    }

    var body: some View {
        GeometryReader { geo in
            let isLandscape = geo.size.width > geo.size.height
            let isNarrowOuter = geo.size.width < 620.0
            let btnDia = keyDiameter(for: geo.size)
            let keyGap: CGFloat = isNarrowOuter ? 16 : (isLandscape ? 16 : 20)

            ZStack {
                if let img = backdrop {
                    Image(nsImage: img)
                        .resizable()
                        .aspectRatio(contentMode: .fill)
                        .frame(width: geo.size.width, height: geo.size.height)
                        .clipped()
                        .blur(radius: 14)
                        .overlay(Color.black.opacity(0.34))
                } else {
                    LinearGradient(
                        colors: [Color(red: 0.06, green: 0.09, blue: 0.16), Color(red: 0.02, green: 0.03, blue: 0.07)],
                        startPoint: .topLeading,
                        endPoint: .bottomTrailing
                    )
                }

                if isLandscape {
                    landscapeLayout(geo: geo, btnDia: btnDia, keyGap: keyGap, isNarrow: isNarrowOuter)
                } else {
                    portraitLayout(geo: geo, btnDia: btnDia, keyGap: keyGap, isNarrow: isNarrowOuter)
                }
            }
            .frame(width: geo.size.width, height: geo.size.height)
        }
        .ignoresSafeArea()
        .onAppear {
            if backdrop == nil {
                DispatchQueue.global(qos: .userInitiated).async {
                    let img = loadLockscreenBackdrop()
                    if let img {
                        DispatchQueue.main.async {
                            backdrop = img
                        }
                    }
                }
            }
        }
        .onReceive(clockTimer) { t in
            now = t
            if cooldownSec > 0 {
                cooldownSec -= 1
                if cooldownSec > 0 {
                    bannerMessage = "已锁定，请 \(cooldownSec) 秒后重试"
                } else {
                    bannerMessage = ""
                    if status.fingerprintAvailable && !forceNative && mode != .nativePassword && !isUnlocked {
                        onSetFpListening(true)
                    }
                }
            }
        }
        .onChange(of: fpBridge.shakeCounter) { _, _ in
            withAnimation(.linear(duration: 0.36)) {
                fpShakeTrigger += 1.0
            }
        }
        .onChange(of: fpBridge.state) { _, newState in
            if newState == "matched" {
                isUnlocked = true
                bannerMessage = ""
            } else if newState == "password_changed" {
                forceNative = true
                mode = .nativePassword
                triggerErrorShake("系统密码已更新，请使用系统密码登录并重新同步")
            }
        }
        .onChange(of: mode) { _, newMode in
            if newMode == .nativePassword {
                onSetFpListening(false)
            } else if status.fingerprintAvailable && !forceNative && cooldownSec == 0 && !isUnlocked {
                onSetFpListening(true)
            }
        }
    }

    @ViewBuilder
    private func portraitLayout(geo: GeometryProxy, btnDia: CGFloat, keyGap: CGFloat, isNarrow: Bool) -> some View {
        VStack(spacing: 0) {
            clockHeader(compact: isNarrow)
                .padding(.top, max(36, geo.size.height * 0.05))

            Spacer(minLength: 14)

            HStack(spacing: 0) {
                if !isNarrow && handedness == .right { Spacer(minLength: 0) }
                if isNarrow || handedness == .center { Spacer(minLength: 0) }

                unlockCluster(geo: geo, btnDia: btnDia, keyGap: keyGap, isNarrow: isNarrow)

                if isNarrow || handedness == .center { Spacer(minLength: 0) }
                if !isNarrow && handedness == .left { Spacer(minLength: 0) }
            }
            .padding(.horizontal, isNarrow ? 16 : (handedness == .center ? 24 : 30))

            Spacer(minLength: 18)

            bottomActionBar(isNarrow: isNarrow)
                .padding(.bottom, max(24, geo.size.height * 0.035))
        }
    }

    @ViewBuilder
    private func landscapeLayout(geo: GeometryProxy, btnDia: CGFloat, keyGap: CGFloat, isNarrow: Bool) -> some View {
        VStack(spacing: 0) {
            Spacer(minLength: 16)
            HStack(alignment: .center, spacing: 24) {
                if handedness == .right {
                    clockHeader(compact: true)
                        .frame(maxWidth: geo.size.width * 0.38)
                    Spacer(minLength: 10)
                    unlockCluster(geo: geo, btnDia: btnDia, keyGap: keyGap, isNarrow: isNarrow)
                        .padding(.trailing, 24)
                } else if handedness == .left {
                    unlockCluster(geo: geo, btnDia: btnDia, keyGap: keyGap, isNarrow: isNarrow)
                        .padding(.leading, 24)
                    Spacer(minLength: 10)
                    clockHeader(compact: true)
                        .frame(maxWidth: geo.size.width * 0.38)
                } else {
                    clockHeader(compact: true)
                        .frame(maxWidth: geo.size.width * 0.36)
                    unlockCluster(geo: geo, btnDia: btnDia, keyGap: keyGap, isNarrow: isNarrow)
                }
            }
            .padding(.horizontal, 24)
            Spacer(minLength: 12)
            bottomActionBar(isNarrow: isNarrow)
                .padding(.bottom, 22)
        }
    }

    @ViewBuilder
    private func clockHeader(compact: Bool) -> some View {
        VStack(spacing: compact ? 6 : 8) {
            Text(dateFormatter.string(from: now))
                .font(.system(size: compact ? 17 : 20, weight: .semibold, design: .rounded))
                .foregroundStyle(.white.opacity(0.92))
                .shadow(color: .black.opacity(0.4), radius: 4, y: 1)

            Text(timeFormatter.string(from: now))
                .font(.system(size: compact ? 64 : 80, weight: .bold, design: .rounded))
                .monospacedDigit()
                .foregroundStyle(.white)
                .shadow(color: .black.opacity(0.42), radius: 8, y: 2)

            HStack(spacing: 8) {
                Image(systemName: isUnlocked ? "lock.open.fill" : "lock.fill")
                    .font(.system(size: 13, weight: .semibold))
                Text(status.username)
                    .font(.system(size: 15, weight: .semibold, design: .rounded))
            }
            .foregroundStyle(.white.opacity(0.92))
            .padding(.horizontal, 14)
            .padding(.vertical, 6)
            .glassEffect(.clear.tint(.black.opacity(0.18)), in: Capsule())
        }
    }

    @ViewBuilder
    private func unlockCluster(geo: GeometryProxy, btnDia: CGFloat, keyGap: CGFloat, isNarrow: Bool) -> some View {
        VStack(spacing: 16) {
            if !bannerMessage.isEmpty || cooldownSec > 0 {
                HStack(spacing: 7) {
                    Image(systemName: cooldownSec > 0 ? "clock.badge.exclamationmark" : "exclamationmark.triangle.fill")
                        .font(.system(size: 13, weight: .semibold))
                    Text(cooldownSec > 0 ? "已锁定，请 \(cooldownSec) 秒后重试" : bannerMessage)
                        .font(.system(size: 14, weight: .medium, design: .rounded))
                        .lineLimit(2)
                        .multilineTextAlignment(.center)
                }
                .foregroundStyle(.white)
                .padding(.horizontal, 16)
                .padding(.vertical, 8)
                .glassEffect(.clear.tint(Color.red.opacity(0.32)), in: Capsule())
                .transition(.opacity)
            }

            if isUnlocked {
                VStack(spacing: 14) {
                    Image(systemName: fpBridge.state == "matched" ? "checkmark.circle.fill" : "lock.open.fill")
                        .font(.system(size: 38, weight: .semibold))
                        .foregroundStyle(fpBridge.state == "matched" ? Color.green : Color.white)
                    ProgressView()
                        .controlSize(.regular)
                        .tint(.white)
                    Text(fpBridge.state == "matched" ? "指纹已验证，正在进入桌面..." : "已解锁，正在进入桌面...")
                        .font(.system(size: 15, weight: .medium, design: .rounded))
                        .foregroundStyle(.white.opacity(0.92))
                }
                .padding(.horizontal, 28)
                .padding(.vertical, 24)
                .glassEffect(.clear.tint(.black.opacity(0.18)), in: RoundedRectangle(cornerRadius: 24, style: .continuous))
                .transition(.opacity.combined(with: .scale(scale: 0.96)))
            } else if mode == .pin {
                VStack(spacing: 12) {
                    pinPadContent(btnDia: btnDia, keyGap: keyGap)
                    fingerprintBadgeView(isPatternMode: false, isNarrow: isNarrow)
                }
            } else if mode == .pattern {
                VStack(spacing: 12) {
                    patternContent(geo: geo)
                    fingerprintBadgeView(isPatternMode: true, isNarrow: isNarrow)
                }
            } else {
                nativePasswordContent(geo: geo, isNarrow: isNarrow)
            }
        }
        .modifier(BabylonShakeEffect(animatableData: shakeTrigger))
    }

    @ViewBuilder
    private func fingerprintBadgeView(isPatternMode: Bool, isNarrow: Bool) -> some View {
        let showFp = status.fingerprintAvailable && !forceNative && cooldownSec == 0 && fpBridge.state != "hidden"
        if showFp {
            let isErr = (fpBridge.state == "no_match")
            let isMatched = (fpBridge.state == "matched")
            let isLocked = (fpBridge.state == "locked_out")
            let iconName: String = isMatched ? "checkmark.circle.fill"
                                 : (isLocked ? "exclamationmark.shield.fill" : "touchid")
            let tintColor: Color = isMatched ? .green
                                 : (isErr ? .red : (isLocked ? .orange : Color(red: 0.35, green: 0.72, blue: 1.0)))
            let text: String = {
                if isMatched { return "指纹已验证" }
                if isErr { return fpBridge.message.isEmpty ? "指纹不匹配，请重试" : fpBridge.message }
                if isLocked { return fpBridge.message.isEmpty ? "指纹已暂停，请使用手势 / PIN" : fpBridge.message }
                return isPatternMode ? "轻触侧边指纹或绘制手势" : "轻触侧边指纹或输入 PIN"
            }()

            HStack(spacing: 7) {
                Image(systemName: iconName)
                    .font(.system(size: isNarrow ? 15 : 16, weight: .semibold))
                    .foregroundStyle(tintColor)
                Text(text)
                    .font(.system(size: isNarrow ? 12.5 : 13.5, weight: .medium, design: .rounded))
                    .foregroundStyle(.white.opacity(0.92))
                    .lineLimit(1)
            }
            .padding(.horizontal, 14)
            .padding(.vertical, 7)
            .glassEffect(.clear.tint(isErr ? Color.red.opacity(0.28) : Color.black.opacity(0.20)), in: Capsule())
            .overlay(
                Capsule().strokeBorder(
                    isErr ? Color.red.opacity(0.55) : (isMatched ? Color.green.opacity(0.6) : Color.white.opacity(0.18)),
                    lineWidth: 0.85
                )
            )
            .modifier(BabylonShakeEffect(animatableData: fpShakeTrigger))
            .animation(.easeInOut(duration: 0.18), value: fpBridge.state)
        }
    }

    @ViewBuilder
    private func pinPadContent(btnDia: CGFloat, keyGap: CGFloat) -> some View {
        VStack(spacing: 18) {
            HStack(spacing: status.pinLength > 6 ? 12 : 16) {
                ForEach(0..<status.pinLength, id: \.self) { i in
                    let filled = i < enteredPin.count
                    Circle()
                        .fill(
                            filled
                                ? (isErrorState ? Color.red : Color.white)
                                : Color.clear
                        )
                        .frame(width: 15, height: 15)
                        .overlay(
                            Circle().strokeBorder(
                                isErrorState ? Color.red.opacity(0.95) : Color.white.opacity(0.85),
                                lineWidth: 1.8
                            )
                        )
                        .scaleEffect(filled ? 1.15 : 1.0)
                        .animation(.spring(response: 0.14, dampingFraction: 0.7), value: filled)
                }
            }
            .padding(.bottom, 4)

            let rows: [[(String, String)]] = [
                [("1", ""), ("2", "ABC"), ("3", "DEF")],
                [("4", "GHI"), ("5", "JKL"), ("6", "MNO")],
                [("7", "PQRS"), ("8", "TUV"), ("9", "WXYZ")],
            ]

            VStack(spacing: keyGap) {
                ForEach(0..<3, id: \.self) { r in
                    HStack(spacing: keyGap) {
                        ForEach(0..<3, id: \.self) { c in
                            let item = rows[r][c]
                            BabylonPinDigitKey(
                                digit: item.0,
                                letters: item.1,
                                diameter: btnDia,
                                disabled: isVerifying || cooldownSec > 0 || forceNative
                            ) {
                                handleDigit(item.0)
                            }
                        }
                    }
                }
                HStack(spacing: keyGap) {
                    if status.patternEnabled {
                        iconCircleKey(symbol: "point.3.connected.trianglepath.dotted", diameter: btnDia) {
                            enteredPin = ""
                            mode = .pattern
                        }
                    } else {
                        Color.clear.frame(width: btnDia, height: btnDia)
                    }

                    BabylonPinDigitKey(
                        digit: "0",
                        letters: "",
                        diameter: btnDia,
                        disabled: isVerifying || cooldownSec > 0 || forceNative
                    ) {
                        handleDigit("0")
                    }

                    iconCircleKey(symbol: "delete.left", diameter: btnDia) {
                        if !enteredPin.isEmpty { enteredPin.removeLast() }
                    }
                    .opacity(enteredPin.isEmpty ? 0.45 : 1.0)
                }
            }
        }
    }

    @ViewBuilder
    private func iconCircleKey(symbol: String, diameter: CGFloat, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            Image(systemName: symbol)
                .font(.system(size: diameter * 0.28, weight: .semibold))
                .foregroundStyle(.white)
                .frame(width: diameter, height: diameter)
                .contentShape(Circle())
                .glassEffect(.clear.tint(.black.opacity(0.18)).interactive(), in: Circle())
                .overlay(Circle().strokeBorder(Color.white.opacity(0.18), lineWidth: 0.75))
        }
        .buttonStyle(.plain)
        .focusEffectDisabled()
    }

    @ViewBuilder
    private func patternContent(geo: GeometryProxy) -> some View {
        let gridSz = patternGridSize(for: geo.size)

        VStack(spacing: 14) {
            Text(hidePattern ? "绘制手势（隐私模式）" : "绘制 3×3 手势解锁")
                .font(.system(size: 16, weight: .medium, design: .rounded))
                .foregroundStyle(.white.opacity(0.88))

            BabylonPatternGridView(
                gridSize: gridSz,
                hideTrail: hidePattern,
                isDisabled: isVerifying || cooldownSec > 0 || forceNative,
                isError: isErrorState
            ) { nodes in
                submitPattern(nodes)
            }
            .padding(14)
            .glassEffect(.clear.tint(.black.opacity(0.18)), in: RoundedRectangle(cornerRadius: 32, style: .continuous))
        }
    }

    @ViewBuilder
    private func nativePasswordContent(geo: GeometryProxy, isNarrow: Bool) -> some View {
        let cardW = min(geo.size.width - (isNarrow ? 24 : 48), 520.0)
        VStack(spacing: 14) {
            HStack(spacing: 10) {
                Image(systemName: "key.fill")
                    .font(.system(size: 16, weight: .semibold))
                    .foregroundStyle(.white.opacity(0.85))
                SecureField("输入 macOS 登录密码", text: $nativePassword)
                    .textFieldStyle(.plain)
                    .font(.system(size: 18, weight: .medium))
                    .foregroundStyle(.white)
                    .onSubmit { submitNativePassword() }
                Button(action: submitNativePassword) {
                    Image(systemName: "arrow.right.circle.fill")
                        .font(.system(size: 26, weight: .semibold))
                        .foregroundStyle(.white)
                }
                .buttonStyle(.plain)
                .focusEffectDisabled()
                .disabled(nativePassword.isEmpty || isVerifying)
            }
            .padding(.horizontal, 18)
            .padding(.vertical, 14)
            .frame(width: min(cardW, 380))
            .glassEffect(.clear.tint(.black.opacity(0.22)), in: Capsule())
            .overlay(Capsule().strokeBorder(Color.white.opacity(0.28), lineWidth: 1.0))

            BabylonLockTouchKeyboard(text: $nativePassword, compactWidth: isNarrow) {
                submitNativePassword()
            }
            .frame(width: cardW)
        }
    }

    @ViewBuilder
    private func bottomActionBar(isNarrow: Bool) -> some View {
        HStack(spacing: isNarrow ? 8 : 12) {
            if !forceNative && mode != .nativePassword {
                if mode == .pin && status.patternEnabled {
                    pillButton(symbol: "point.3.connected.trianglepath.dotted", title: "手势解锁", compact: isNarrow) {
                        enteredPin = ""
                        mode = .pattern
                    }
                } else if mode == .pattern && status.pinEnabled {
                    pillButton(symbol: "circle.grid.3x3.fill", title: "PIN 解锁", compact: isNarrow) {
                        mode = .pin
                    }
                }
            }

            if !isNarrow && mode != .nativePassword {
                HStack(spacing: 2) {
                    ForEach(BabylonHandedness.allCases, id: \.self) { h in
                        Button(action: {
                            withAnimation(.spring(response: 0.28, dampingFraction: 0.82)) {
                                handedness = h
                            }
                            onUpdatePrefs(mode == .pattern ? "pattern" : "pin", h.rawValue, hidePattern)
                        }) {
                            Image(systemName: h.symbolName)
                                .font(.system(size: 14, weight: .semibold))
                                .foregroundStyle(handedness == h ? .black : .white.opacity(0.88))
                                .frame(width: 36, height: 32)
                                .background(
                                    Capsule().fill(handedness == h ? Color.white.opacity(0.92) : Color.clear)
                                )
                                .contentShape(Capsule())
                        }
                        .buttonStyle(.plain)
                        .focusEffectDisabled()
                    }
                }
                .padding(4)
                .glassEffect(.clear.tint(.black.opacity(0.18)), in: Capsule())
            }

            if mode == .nativePassword {
                if !forceNative && (status.pinEnabled || status.patternEnabled) {
                    pillButton(symbol: status.patternEnabled ? "point.3.connected.trianglepath.dotted" : "circle.grid.3x3.fill",
                               title: status.patternEnabled ? "返回手势" : "返回 PIN",
                               compact: isNarrow) {
                        nativePassword = ""
                        mode = status.patternEnabled ? .pattern : .pin
                    }
                }
            } else {
                pillButton(symbol: "keyboard", title: isNarrow ? "系统密码" : "使用系统密码", compact: isNarrow) {
                    enteredPin = ""
                    mode = .nativePassword
                }
            }
        }
        .padding(.horizontal, 12)
    }

    @ViewBuilder
    private func pillButton(symbol: String, title: String, compact: Bool, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            HStack(spacing: compact ? 5 : 7) {
                Image(systemName: symbol)
                    .font(.system(size: compact ? 13 : 14, weight: .semibold))
                Text(title)
                    .font(.system(size: compact ? 13 : 14, weight: .medium, design: .rounded))
            }
            .foregroundStyle(.white)
            .padding(.horizontal, compact ? 12 : 16)
            .padding(.vertical, compact ? 9 : 10)
            .contentShape(Capsule())
            .glassEffect(.clear.tint(.black.opacity(0.18)).interactive(), in: Capsule())
            .overlay(Capsule().strokeBorder(Color.white.opacity(0.22), lineWidth: 0.75))
        }
        .buttonStyle(.plain)
        .focusEffectDisabled()
    }
}

@_cdecl("BabylonCreateUnlockRootView")
public func BabylonCreateUnlockRootView(
    _ initialStatusJson: NSString,
    _ onVerifyPin: @escaping @convention(block) (NSString, @escaping @convention(block) (ObjCBool, NSString?, UInt32, UInt32, UInt32, ObjCBool) -> Void) -> Void,
    _ onVerifyPattern: @escaping @convention(block) (NSString, @escaping @convention(block) (ObjCBool, NSString?, UInt32, UInt32, UInt32, ObjCBool) -> Void) -> Void,
    _ onVerifyNative: @escaping @convention(block) (NSString, NSString, @escaping @convention(block) (ObjCBool, NSString?, UInt32, UInt32, UInt32, ObjCBool) -> Void) -> Void,
    _ onUpdatePrefs: @escaping @convention(block) (NSString, NSString, ObjCBool) -> Void,
    _ onFetchStatus: @escaping @convention(block) (@escaping @convention(block) (NSString) -> Void) -> Void,
    _ onSetFpListening: @escaping @convention(block) (ObjCBool) -> Void,
    _ onRegisterFpObserver: @escaping @convention(block) (@escaping @convention(block) (NSString, NSString?, UInt32) -> Void) -> Void
) -> Unmanaged<NSView> {
    let model = BabylonUnlockStatusModel.parse(json: initialStatusJson as String)
    let fpBridge = MainActor.assumeIsolated { () -> BabylonFpUiBridge in
        let b = BabylonFpUiBridge()
        b.state = model.fingerprintAvailable ? "listening" : "hidden"
        return b
    }
    onRegisterFpObserver { stateStr, msgStr, rem in
        let st = stateStr as String
        let msg = (msgStr as String?) ?? ""
        Task { @MainActor in
            fpBridge.state = st
            fpBridge.message = msg
            fpBridge.remainingAttempts = Int(rem)
            if st == "no_match" {
                fpBridge.shakeCounter += 1
            }
        }
    }
    let root = BabylonUnlockRootView(
        initialStatus: model,
        fpBridge: fpBridge,
        onVerifyPin: { pin, cb in
            onVerifyPin(pin as NSString) { ok, err, fc, cd, tl, fn in
                cb(ok.boolValue, err as String?, fc, cd, tl, fn.boolValue)
            }
        },
        onVerifyPattern: { pat, cb in
            onVerifyPattern(pat as NSString) { ok, err, fc, cd, tl, fn in
                cb(ok.boolValue, err as String?, fc, cd, tl, fn.boolValue)
            }
        },
        onVerifyNative: { user, pw, cb in
            onVerifyNative(user as NSString, pw as NSString) { ok, err, fc, cd, tl, fn in
                cb(ok.boolValue, err as String?, fc, cd, tl, fn.boolValue)
            }
        },
        onUpdatePrefs: { dm, hand, hp in
            onUpdatePrefs(dm as NSString, hand as NSString, ObjCBool(hp))
        },
        onFetchStatus: { cb in
            onFetchStatus { json in
                cb(json as String)
            }
        },
        onSetFpListening: { active in
            onSetFpListening(ObjCBool(active))
        }
    )
    let hv = NSHostingView(rootView: root)
    hv.appearance = NSAppearance(named: .darkAqua)
    return Unmanaged.passRetained(hv)
}
