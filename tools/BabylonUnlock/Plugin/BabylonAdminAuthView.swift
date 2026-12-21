// SPDX-License-Identifier: BSD-2-Clause-Patent
// BabylonAdminAuthView — Centered Liquid Glass macOS Admin Authorization Dialog
// for Xiaomi MIX Fold 3 (BabylonUnlockPlugin:admin-auth & session-owner-auth).
//
// Features:
//   - Non-fullscreen floating Liquid Glass panel (~384x340 pt)
//   - Concurrent FPC1020 side fingerprint verification (instant unlock on touch,
//     shake + red flash on mismatch, NEVER blocks manual password/PIN typing)
//   - Manual username + macOS password fallback (and optional PIN shortcut)
//   - Return submits, Esc immediately cancels (kAuthorizationResultUserCanceled)

import AppKit
import Combine
import SwiftUI

private let kAdminBlue = Color(red: 0.04, green: 0.52, blue: 1.0)

@MainActor
private final class BabylonAdminFpObserver: ObservableObject {
    @Published var state: String
    @Published var message: String
    @Published var remaining: Int = 5
    @Published var shakeTrigger: Int = 0

    init(available: Bool) {
        self.state = available ? "listening" : "hidden"
        self.message = available ? "轻触右侧电源键侧边指纹即可授权" : ""
    }

    func update(state: String, message: String?, remaining: UInt32) {
        self.state = state
        self.remaining = Int(remaining)
        switch state {
        case "listening":
            self.message = (message?.isEmpty == false) ? message! : "轻触右侧电源键侧边指纹即可授权"
        case "no_match":
            self.message = (message?.isEmpty == false) ? message! : "指纹不匹配，请重试（剩余 \(remaining) 次）"
            self.shakeTrigger += 1
        case "matched":
            self.message = (message?.isEmpty == false) ? message! : "指纹验证通过"
        case "locked_out":
            self.message = (message?.isEmpty == false) ? message! : "指纹重试过多，请输入密码授权"
        case "password_changed":
            self.message = (message?.isEmpty == false) ? message! : "系统密码已变更，请输入系统密码授权"
        default:
            self.message = message ?? ""
        }
    }
}

@available(macOS 26.0, *)
private struct BabylonAdminAuthView: View {
    let title: String
    let subtitle: String
    let isSessionOwner: Bool
    let pinEnabled: Bool
    let pinLength: Int
    @ObservedObject var fp: BabylonAdminFpObserver

    let onVerifyPassword: (String, String, @escaping (Bool, String?) -> Void) -> Void
    let onVerifyPin: (String, @escaping (Bool, String?) -> Void) -> Void
    let onCancel: () -> Void

    @State private var usePinMode: Bool = false
    @State private var username: String
    @State private var password: String = ""
    @State private var pinCode: String = ""
    @State private var verifying: Bool = false
    @State private var errorMsg: String = ""
    @State private var pulse: Bool = false
    @State private var fpShakeOffset: CGFloat = 0
    @State private var formShakeOffset: CGFloat = 0
    @FocusState private var passwordFocused: Bool
    @FocusState private var pinFocused: Bool

    init(title: String,
         subtitle: String,
         defaultUsername: String,
         isSessionOwner: Bool,
         pinEnabled: Bool,
         pinLength: Int,
         fp: BabylonAdminFpObserver,
         onVerifyPassword: @escaping (String, String, @escaping (Bool, String?) -> Void) -> Void,
         onVerifyPin: @escaping (String, @escaping (Bool, String?) -> Void) -> Void,
         onCancel: @escaping () -> Void) {
        self.title = title
        self.subtitle = subtitle
        self.isSessionOwner = isSessionOwner
        self.pinEnabled = pinEnabled
        self.pinLength = pinLength
        self.fp = fp
        self.onVerifyPassword = onVerifyPassword
        self.onVerifyPin = onVerifyPin
        self.onCancel = onCancel
        _username = State(initialValue: defaultUsername)
    }

    var body: some View {
        VStack(spacing: 14) {
            // Header: Icon + Title + Caller Subtitle
            HStack(spacing: 12) {
                ZStack {
                    Circle()
                        .fill(
                            LinearGradient(
                                colors: [kAdminBlue.opacity(0.92), Color.cyan.opacity(0.75)],
                                startPoint: .topLeading,
                                endPoint: .bottomTrailing
                            )
                        )
                        .frame(width: 42, height: 42)
                    Image(systemName: fp.state == "matched" ? "checkmark.shield.fill" : "lock.shield.fill")
                        .font(.system(size: 19, weight: .semibold))
                        .foregroundStyle(.white)
                }

                VStack(alignment: .leading, spacing: 2) {
                    Text(title)
                        .font(.system(size: 15, weight: .semibold))
                        .foregroundStyle(.white)
                    Text(subtitle)
                        .font(.system(size: 11.5, weight: .regular))
                        .foregroundStyle(.white.opacity(0.78))
                        .lineLimit(2)
                        .fixedSize(horizontal: false, vertical: true)
                }
                Spacer(minLength: 0)
            }

            // Side Fingerprint Interactive Banner (always concurrent with typing below)
            if fp.state != "hidden" {
                fingerprintBanner
                    .offset(x: fpShakeOffset)
            }

            // Credential Input Section (Password or optional PIN)
            VStack(spacing: 8) {
                if pinEnabled {
                    HStack {
                        Spacer()
                        HStack(spacing: 4) {
                            modePill("密码", active: !usePinMode) {
                                usePinMode = false
                                errorMsg = ""
                                passwordFocused = true
                            }
                            modePill("PIN", active: usePinMode) {
                                usePinMode = true
                                errorMsg = ""
                                pinFocused = true
                            }
                        }
                    }
                }

                if usePinMode && pinEnabled {
                    HStack(spacing: 8) {
                        Image(systemName: "circle.grid.3x3.fill")
                            .font(.system(size: 12))
                            .foregroundStyle(.white.opacity(0.65))
                            .frame(width: 18)
                        SecureField("输入 \(pinLength) 位解锁 PIN", text: $pinCode)
                            .textFieldStyle(.plain)
                            .font(.system(size: 13))
                            .foregroundStyle(.white)
                            .focused($pinFocused)
                            .onSubmit { submit() }
                    }
                    .padding(.horizontal, 12)
                    .padding(.vertical, 8)
                    .background(Color.white.opacity(0.12), in: RoundedRectangle(cornerRadius: 10, style: .continuous))
                    .overlay(
                        RoundedRectangle(cornerRadius: 10, style: .continuous)
                            .stroke(Color.white.opacity(0.18), lineWidth: 0.75)
                    )
                } else {
                    HStack(spacing: 8) {
                        Image(systemName: "person.fill")
                            .font(.system(size: 12))
                            .foregroundStyle(.white.opacity(0.65))
                            .frame(width: 18)
                        TextField("管理员用户名", text: $username)
                            .textFieldStyle(.plain)
                            .font(.system(size: 13))
                            .foregroundStyle(.white.opacity(isSessionOwner ? 0.75 : 1.0))
                            .disabled(isSessionOwner || verifying)
                            .onSubmit { passwordFocused = true }
                    }
                    .padding(.horizontal, 12)
                    .padding(.vertical, 7.5)
                    .background(Color.white.opacity(0.10), in: RoundedRectangle(cornerRadius: 10, style: .continuous))
                    .overlay(
                        RoundedRectangle(cornerRadius: 10, style: .continuous)
                            .stroke(Color.white.opacity(0.16), lineWidth: 0.75)
                    )

                    HStack(spacing: 8) {
                        Image(systemName: "key.fill")
                            .font(.system(size: 12))
                            .foregroundStyle(.white.opacity(0.65))
                            .frame(width: 18)
                        SecureField("输入系统登录密码", text: $password)
                            .textFieldStyle(.plain)
                            .font(.system(size: 13))
                            .foregroundStyle(.white)
                            .disabled(verifying)
                            .focused($passwordFocused)
                            .onSubmit { submit() }
                    }
                    .padding(.horizontal, 12)
                    .padding(.vertical, 7.5)
                    .background(Color.white.opacity(0.12), in: RoundedRectangle(cornerRadius: 10, style: .continuous))
                    .overlay(
                        RoundedRectangle(cornerRadius: 10, style: .continuous)
                            .stroke(Color.white.opacity(0.20), lineWidth: 0.75)
                    )
                }

                if !errorMsg.isEmpty {
                    HStack(spacing: 5) {
                        Image(systemName: "exclamationmark.triangle.fill")
                            .font(.system(size: 11))
                            .foregroundStyle(.orange)
                        Text(errorMsg)
                            .font(.system(size: 11, weight: .medium))
                            .foregroundStyle(Color.orange.opacity(0.95))
                        Spacer()
                    }
                    .padding(.horizontal, 2)
                }
            }
            .offset(x: formShakeOffset)

            // Bottom Action Row: Cancel (Esc) / Authorize (Return)
            HStack(spacing: 10) {
                Button(action: onCancel) {
                    Text("取消")
                        .font(.system(size: 12.5, weight: .medium))
                        .foregroundStyle(.white.opacity(0.88))
                        .frame(maxWidth: .infinity)
                        .frame(height: 34)
                        .background(Color.white.opacity(0.14), in: Capsule())
                }
                .buttonStyle(.plain)
                .keyboardShortcut(.cancelAction)

                Button(action: submit) {
                    HStack(spacing: 5) {
                        if verifying {
                            ProgressView()
                                .controlSize(.small)
                                .tint(.white)
                        }
                        Text(verifying ? "验证中…" : "授权")
                            .font(.system(size: 12.5, weight: .semibold))
                    }
                    .foregroundStyle(.white)
                    .frame(maxWidth: .infinity)
                    .frame(height: 34)
                    .background(
                        canSubmit ? kAdminBlue.opacity(0.92) : Color.white.opacity(0.16),
                        in: Capsule()
                    )
                }
                .buttonStyle(.plain)
                .disabled(!canSubmit || verifying)
                .keyboardShortcut(.defaultAction)
            }
        }
        .padding(20)
        .frame(width: 384)
        .background(Color(white: 0.11, opacity: 0.88), in: RoundedRectangle(cornerRadius: 22, style: .continuous))
        .glassEffect(.regular.tint(Color.black.opacity(0.36)), in: RoundedRectangle(cornerRadius: 22, style: .continuous))
        .overlay(
            RoundedRectangle(cornerRadius: 22, style: .continuous)
                .stroke(Color.white.opacity(0.22), lineWidth: 1)
        )
        .environment(\.colorScheme, .dark)
        .onAppear {
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.08) {
                passwordFocused = true
            }
            withAnimation(.easeInOut(duration: 1.35).repeatForever(autoreverses: true)) {
                pulse = true
            }
        }
        .onChange(of: fp.shakeTrigger) { _, _ in
            triggerShake($fpShakeOffset)
        }
    }

    private var canSubmit: Bool {
        if usePinMode && pinEnabled {
            return pinCode.count >= 4
        }
        return !username.trimmingCharacters(in: .whitespaces).isEmpty && !password.isEmpty
    }

    @ViewBuilder
    private var fingerprintBanner: some View {
        let accent: Color = {
            switch fp.state {
            case "matched":  return .green
            case "no_match": return .red
            case "locked_out", "password_changed": return .orange
            default:         return kAdminBlue
            }
        }()
        let iconName: String = {
            switch fp.state {
            case "matched":  return "checkmark.circle.fill"
            case "no_match": return "xmark.circle.fill"
            case "locked_out", "password_changed": return "exclamationmark.triangle.fill"
            default:         return "touchid"
            }
        }()

        HStack(spacing: 10) {
            ZStack {
                Circle()
                    .fill(accent.opacity(fp.state == "listening" ? (pulse ? 0.28 : 0.14) : 0.22))
                    .frame(width: 34, height: 34)
                Image(systemName: iconName)
                    .font(.system(size: 17, weight: .semibold))
                    .foregroundStyle(accent)
            }

            VStack(alignment: .leading, spacing: 1) {
                Text(fp.state == "matched" ? "侧边指纹已通过" : "侧边指纹授权")
                    .font(.system(size: 12, weight: .semibold))
                    .foregroundStyle(.white)
                Text(fp.message)
                    .font(.system(size: 10.5, weight: .medium))
                    .foregroundStyle(.white.opacity(0.80))
                    .lineLimit(2)
            }
            Spacer(minLength: 0)
        }
        .padding(.horizontal, 12)
        .padding(.vertical, 9)
        .background(accent.opacity(0.14), in: RoundedRectangle(cornerRadius: 14, style: .continuous))
        .overlay(
            RoundedRectangle(cornerRadius: 14, style: .continuous)
                .stroke(accent.opacity(0.38), lineWidth: 0.9)
        )
    }

    @ViewBuilder
    private func modePill(_ label: String, active: Bool, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            Text(label)
                .font(.system(size: 10, weight: .semibold))
                .foregroundStyle(active ? kAdminBlue : .white.opacity(0.76))
                .padding(.horizontal, 8)
                .padding(.vertical, 3)
                .background(active ? Color.white : Color.white.opacity(0.14), in: Capsule())
        }
        .buttonStyle(.plain)
    }

    private func triggerShake(_ binding: Binding<CGFloat>) {
        withAnimation(.easeInOut(duration: 0.06)) { binding.wrappedValue = -7 }
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.06) {
            withAnimation(.easeInOut(duration: 0.06)) { binding.wrappedValue = 7 }
        }
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.12) {
            withAnimation(.easeInOut(duration: 0.06)) { binding.wrappedValue = -4 }
        }
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.18) {
            withAnimation(.easeInOut(duration: 0.06)) { binding.wrappedValue = 0 }
        }
    }

    private func submit() {
        guard !verifying, canSubmit else { return }
        verifying = true
        errorMsg = ""
        if usePinMode && pinEnabled {
            let p = pinCode
            onVerifyPin(p) { ok, err in
                verifying = false
                if !ok {
                    pinCode = ""
                    errorMsg = err ?? "PIN 不正确"
                    triggerShake($formShakeOffset)
                    pinFocused = true
                }
            }
        } else {
            let u = username.trimmingCharacters(in: .whitespaces)
            let p = password
            onVerifyPassword(u, p) { ok, err in
                verifying = false
                if !ok {
                    password = ""
                    errorMsg = err ?? "密码不正确或无管理员权限"
                    triggerShake($formShakeOffset)
                    passwordFocused = true
                }
            }
        }
    }
}

@_cdecl("BabylonCreateAdminAuthRootView")
@MainActor
public func BabylonCreateAdminAuthRootView(
    title: NSString,
    subtitle: NSString,
    defaultUsername: NSString,
    isSessionOwner: Bool,
    pinEnabled: Bool,
    pinLength: UInt32,
    fpInitiallyAvailable: Bool,
    onVerifyPassword: @escaping (NSString, NSString, @escaping (Bool, NSString?) -> Void) -> Void,
    onVerifyPin: @escaping (NSString, @escaping (Bool, NSString?) -> Void) -> Void,
    onCancel: @escaping () -> Void,
    onRegisterFpObserver: @escaping (@escaping (NSString, NSString?, UInt32) -> Void) -> Void
) -> NSView {
    let fpObs = BabylonAdminFpObserver(available: fpInitiallyAvailable)
    onRegisterFpObserver { state, msg, rem in
        Task { @MainActor in
            fpObs.update(state: state as String, message: msg as String?, remaining: rem)
        }
    }

    if #available(macOS 26.0, *) {
        let root = BabylonAdminAuthView(
            title: title as String,
            subtitle: subtitle as String,
            defaultUsername: defaultUsername as String,
            isSessionOwner: isSessionOwner,
            pinEnabled: pinEnabled,
            pinLength: max(4, Int(pinLength)),
            fp: fpObs,
            onVerifyPassword: { u, p, done in
                onVerifyPassword(u as NSString, p as NSString) { ok, err in
                    done(ok, err as String?)
                }
            },
            onVerifyPin: { pin, done in
                onVerifyPin(pin as NSString) { ok, err in
                    done(ok, err as String?)
                }
            },
            onCancel: onCancel
        )
        let host = NSHostingView(rootView: root)
        host.wantsLayer = true
        host.layer?.backgroundColor = NSColor.clear.cgColor
        return host
    }
    return NSView()
}
