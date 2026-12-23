// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDUnlockSettingsView — Integrated "触控解锁" Liquid Glass settings module inside BabylonTouchControl.app.
// Talks directly to root LaunchDaemon babylon-unlockd over /var/run/org.unixnu.babylonunlock.sock
// (zero sudo popups, zero plaintext storage, zero displays.plist I/O, 100% native SF Symbols).

import AppKit
import Combine
import Darwin
import Foundation
import QuartzCore
import SwiftUI

private let kUnlockBlue = Color(red: 0.04, green: 0.52, blue: 1.0)
private let kUnlockGlassTint = Color.black.opacity(0.42)

// MARK: - Unix Domain Socket Client to babylon-unlockd + Path 2B Lock Trigger

final class OPDUnlockDaemonClient {
    static let sockPath = "/var/run/org.unixnu.babylonunlock.sock"

    static func send(_ payload: [String: Any]) -> [String: Any]? {
        guard let jsonData = try? JSONSerialization.data(withJSONObject: payload),
              var jsonStr = String(data: jsonData, encoding: .utf8) else {
            return nil
        }
        jsonStr.append("\n")

        let fd = Darwin.socket(AF_UNIX, SOCK_STREAM, 0)
        if fd < 0 { return nil }
        defer { Darwin.close(fd) }

        var one: Int32 = 1
        Darwin.setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
        var tv = timeval(tv_sec: 4, tv_usec: 0)
        Darwin.setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))
        Darwin.setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))

        var addr = sockaddr_un()
        addr.sun_family = sa_family_t(AF_UNIX)
        let pathBytes = sockPath.utf8CString
        let maxLen = MemoryLayout.size(ofValue: addr.sun_path)
        if pathBytes.count > maxLen { return nil }
        withUnsafeMutablePointer(to: &addr.sun_path) { ptr in
            ptr.withMemoryRebound(to: CChar.self, capacity: maxLen) { dst in
                for i in 0..<pathBytes.count { dst[i] = pathBytes[i] }
            }
        }

        let connectRc = withUnsafePointer(to: &addr) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sa in
                Darwin.connect(fd, sa, socklen_t(MemoryLayout<sockaddr_un>.size))
            }
        }
        if connectRc != 0 { return nil }

        let sendBytes = Array(jsonStr.utf8)
        var off = 0
        while off < sendBytes.count {
            let w = sendBytes.withUnsafeBytes { raw in
                Darwin.write(fd, raw.baseAddress!.advanced(by: off), sendBytes.count - off)
            }
            if w <= 0 { return nil }
            off += w
        }

        var respData = Data()
        var buf = [UInt8](repeating: 0, count: 4096)
        while true {
            let n = Darwin.read(fd, &buf, buf.count)
            if n <= 0 { break }
            respData.append(buf, count: n)
            if buf[0..<n].contains(UInt8(ascii: "\n")) || respData.count > 16384 { break }
        }
        guard !respData.isEmpty,
              let obj = try? JSONSerialization.jsonObject(with: respData) as? [String: Any] else {
            return nil
        }
        if let enabled = obj["authdbEnabled"] as? Bool {
            setCachedAuthDBEnabled(enabled)
        }
        return obj
    }

    private static let cacheLock = NSLock()
    private static var cachedAuthDBEnabled: Bool?
    /// Latched `true` once per lock cycle so `SACSwitchToLoginWindow()` can NEVER be
    /// re-entered while a prior Fast User Switching transition is still in flight.
    /// Cleared only on `com.apple.screenIsUnlocked` or `sessionDidBecomeActiveNotification`.
    private static var switchedForCurrentLock: Bool = false
    /// Tracked via `NSWorkspace.screensDidSleepNotification` / `screensDidWakeNotification`
    /// and `willSleepNotification` / `didWakeNotification`.
    private static var displayAsleep: Bool = false
    /// Deferred when a lock event arrives while the display is asleep (or settling after wake);
    /// fired only after WindowServer retires session 257's fullscreen sleep veil
    /// (`layer >= 2147483645`, `>= 300x300`) plus a 200 ms settle margin (5 s safety cap).
    private static var pendingSwitchOnWake: Bool = false
    /// Monotonic token incremented on sleep / wake / unlock to cancel stale wake timers.
    private static var wakeGeneration: UInt64 = 0
    /// Minimum earliest fire time (`CACurrentMediaTime() + 0.35`) after wake during which
    /// automatic lock redirects wait for the active veil-clear poller instead of racing WindowServer.
    private static var wakeSettleDeadline: CFTimeInterval = 0
    /// Timestamp when the current wake cycle began (`CACurrentMediaTime()`).
    private static var wakeStartTime: CFTimeInterval = 0
    /// Timestamp when the sleep veil was first observed absent during the current wake cycle.
    private static var veilClearSince: CFTimeInterval = 0
    /// Whether the active veil-clear poller loop is currently scheduled for `wakeGeneration`.
    private static var wakePollScheduled: Bool = false
    /// Avoid spamming logs while polling an active sleep veil during a single wake cycle.
    private static var loggedVeilWaitForGen: UInt64 = 0
    /// Optional UI cleanup closure invoked right before switching to loginwindow after wake.
    private static var pendingBeforeSwitch: (@MainActor () -> Void)?

    typealias SACVoidFn = @convention(c) () -> Void
    private static let loginFrameworkHandle: UnsafeMutableRawPointer? =
        dlopen("/System/Library/PrivateFrameworks/login.framework/Versions/A/login", RTLD_LAZY)
    private static let sacSwitchToLoginWindowFn: SACVoidFn? = {
        guard let h = loginFrameworkHandle, let ptr = dlsym(h, "SACSwitchToLoginWindow") else { return nil }
        return unsafeBitCast(ptr, to: SACVoidFn.self)
    }()
    private static let sacLockScreenImmediateFn: SACVoidFn? = {
        guard let h = loginFrameworkHandle, let ptr = dlsym(h, "SACLockScreenImmediate") else { return nil }
        return unsafeBitCast(ptr, to: SACVoidFn.self)
    }()
    typealias MKBIntFn = @convention(c) () -> Int32
    private static let mkbFrameworkHandle: UnsafeMutableRawPointer? =
        dlopen("/System/Library/PrivateFrameworks/MobileKeyBag.framework/MobileKeyBag", RTLD_LAZY)
    private static let mkbScreenLockEnabledFn: MKBIntFn? = {
        guard let h = mkbFrameworkHandle, let ptr = dlsym(h, "MKBScreenLockEnabled") else { return nil }
        return unsafeBitCast(ptr, to: MKBIntFn.self)
    }()

    static func isMkbScreenLockEnabled() -> Bool {
        guard let fn = mkbScreenLockEnabledFn else { return true }
        return fn() != 0
    }

    static func setCachedAuthDBEnabled(_ enabled: Bool) {
        cacheLock.lock()
        cachedAuthDBEnabled = enabled
        cacheLock.unlock()
    }

    static func getCachedAuthDBEnabled() -> Bool? {
        cacheLock.lock()
        let v = cachedAuthDBEnabled
        cacheLock.unlock()
        return v
    }

    static func isSessionOnConsole() -> Bool {
        guard let dict = CGSessionCopyCurrentDictionary() as? [String: Any] else { return false }
        if let onConsole = dict[kCGSessionOnConsoleKey as String] as? Bool {
            return onConsole
        }
        if let onConsoleInt = dict[kCGSessionOnConsoleKey as String] as? Int {
            return onConsoleInt != 0
        }
        return false
    }

    static func isSessionScreenLocked() -> Bool {
        guard let dict = CGSessionCopyCurrentDictionary() as? [String: Any] else { return false }
        return (dict["CGSSessionScreenIsLocked"] as? Bool) == true
            || (dict["CGSSessionScreenIsLocked"] as? Int) == 1
    }

    static func isDisplayAsleepNow() -> Bool {
        cacheLock.lock()
        let asleepFlag = displayAsleep
        cacheLock.unlock()
        return asleepFlag || (CGDisplayIsAsleep(CGMainDisplayID()) != 0)
    }

    /// Returns true if `WindowServer` currently has a fullscreen sleep veil on screen
    /// (typically `layer = 2147483646`). Deliberately requires `layer >= 2147483645` and
    /// `width >= 300 && height >= 300` so the cursor window (`layer = 2147483630`, `28x40`)
    /// can never cause a false positive.
    static func hasActiveWindowServerSleepVeil() -> Bool {
        guard let list = CGWindowListCopyWindowInfo([.optionOnScreenOnly], kCGNullWindowID) as? [[String: Any]] else {
            return false
        }
        for info in list {
            guard let owner = info[kCGWindowOwnerName as String] as? String,
                  owner == "Window Server" || owner == "WindowServer" else { continue }
            guard let layer = info[kCGWindowLayer as String] as? Int,
                  layer >= 2_147_483_645 else { continue }
            if let bounds = info[kCGWindowBounds as String] as? [String: Any] {
                let w = (bounds["Width"] as? Double) ?? Double((bounds["Width"] as? Int) ?? 0)
                let h = (bounds["Height"] as? Double) ?? Double((bounds["Height"] as? Int) ?? 0)
                if w >= 300.0 && h >= 300.0 {
                    return true
                }
            }
        }
        return false
    }

    static func noteScreensDidSleep(source: String = "screens_did_sleep") {
        cacheLock.lock()
        displayAsleep = true
        wakeSettleDeadline = 0
        wakeStartTime = 0
        veilClearSince = 0
        wakePollScheduled = false
        wakeGeneration &+= 1
        cacheLock.unlock()
        print(String(format: "[%.3f] [kbd-lock] noteSleep src=%@", CACurrentMediaTime(), source))
        fflush(stdout)
    }

    static func noteScreensDidWake(source: String = "screens_did_wake", beforeSwitch: (@MainActor () -> Void)? = nil) {
        if !isMkbScreenLockEnabled() {
            resetLockSwitchLatch(source: "\(source)_screenlock_off")
            return
        }
        let lockedOnConsole = isSessionOnConsole() && isSessionScreenLocked()
        let now = CACurrentMediaTime()
        cacheLock.lock()
        let wasAsleep = displayAsleep
        // If `didWakeNotification` and `screensDidWakeNotification` arrive back-to-back within
        // the same wake cycle while a poller is already active, keep the existing generation & start
        // time instead of resetting the safety cap.
        let alreadySettling = !wasAsleep && wakePollScheduled && (now - wakeStartTime) < 5.0
        displayAsleep = false
        if let cb = beforeSwitch {
            pendingBeforeSwitch = cb
        }
        if alreadySettling {
            if lockedOnConsole {
                pendingSwitchOnWake = true
            }
            if source == "screens_did_wake" {
                wakeSettleDeadline = max(wakeSettleDeadline, now + 0.20)
            }
            cacheLock.unlock()
            return
        }
        wakeGeneration &+= 1
        let gen = wakeGeneration
        let hadPending = pendingSwitchOnWake
        let shouldSchedule = hadPending || lockedOnConsole
        if shouldSchedule {
            pendingSwitchOnWake = true
            wakePollScheduled = true
        } else {
            wakePollScheduled = false
        }
        wakeStartTime = now
        wakeSettleDeadline = now + 0.20
        veilClearSince = 0
        cacheLock.unlock()

        print(String(format: "[%.3f] [kbd-lock] noteWake src=%@ hadPending=%d locked=%d gen=%llu",
                     now, source, hadPending ? 1 : 0, lockedOnConsole ? 1 : 0, gen))
        fflush(stdout)

        guard shouldSchedule else { return }
        DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(30)) {
            performDeferredWakeSwitch(expectedGen: gen)
        }
    }

    private static let kWakeVeilPollIntervalMs = 30
    private static let kWakeVeilSettleMarginSec: CFTimeInterval = 0.15
    private static let kWakeVeilMaxWaitSec: CFTimeInterval = 5.0

    @MainActor
    private static func performDeferredWakeSwitch(expectedGen: UInt64) {
        let now = CACurrentMediaTime()
        cacheLock.lock()
        let genMatch = (wakeGeneration == expectedGen)
        let asleepFlag = displayAsleep
        let startTs = wakeStartTime > 0 ? wakeStartTime : now
        let minDeadline = wakeSettleDeadline
        cacheLock.unlock()
        guard genMatch else { return }
        if asleepFlag {
            cacheLock.lock()
            if wakeGeneration == expectedGen {
                wakePollScheduled = false
            }
            cacheLock.unlock()
            return
        }
        guard isSessionOnConsole() && isSessionScreenLocked() else {
            cacheLock.lock()
            if wakeGeneration == expectedGen {
                pendingSwitchOnWake = false
                wakeSettleDeadline = 0
                veilClearSince = 0
                wakePollScheduled = false
                pendingBeforeSwitch = nil
            }
            cacheLock.unlock()
            return
        }

        let elapsed = now - startTs
        let cgAsleep = (CGDisplayIsAsleep(CGMainDisplayID()) != 0)
        let veilActive = cgAsleep || hasActiveWindowServerSleepVeil()
        if veilActive && elapsed < kWakeVeilMaxWaitSec {
            var shouldLog = false
            cacheLock.lock()
            if wakeGeneration == expectedGen {
                veilClearSince = 0
                if loggedVeilWaitForGen != expectedGen {
                    loggedVeilWaitForGen = expectedGen
                    shouldLog = true
                }
            }
            cacheLock.unlock()
            if shouldLog {
                print(String(format: "[%.3f] [kbd-lock] waiting for display/veil clear gen=%llu cgAsleep=%d",
                             now, expectedGen, cgAsleep ? 1 : 0))
                fflush(stdout)
            }
            DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(kWakeVeilPollIntervalMs)) {
                performDeferredWakeSwitch(expectedGen: expectedGen)
            }
            return
        }
        if cgAsleep {
            cacheLock.lock()
            if wakeGeneration == expectedGen {
                wakePollScheduled = false
            }
            cacheLock.unlock()
            return
        }

        var clearSince: CFTimeInterval = 0
        cacheLock.lock()
        guard wakeGeneration == expectedGen else {
            cacheLock.unlock()
            return
        }
        if veilActive {
            // Hit 5s safety cap while veil still reported: proceed once so user is never stranded.
            clearSince = now - kWakeVeilSettleMarginSec
        } else {
            if veilClearSince == 0 {
                veilClearSince = now
            }
            clearSince = veilClearSince
        }
        cacheLock.unlock()

        let settleRemaining = max(minDeadline - now, (clearSince + kWakeVeilSettleMarginSec) - now)
        if !veilActive && settleRemaining > 0.005 {
            let delayMs = max(kWakeVeilPollIntervalMs, Int((settleRemaining * 1000.0).rounded(.up)))
            DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(delayMs)) {
                performDeferredWakeSwitch(expectedGen: expectedGen)
            }
            return
        }

        // Final re-verification right before switching sessions.
        if !isMkbScreenLockEnabled() || CGDisplayIsAsleep(CGMainDisplayID()) != 0 || !isSessionOnConsole() || !isSessionScreenLocked() {
            cacheLock.lock()
            if wakeGeneration == expectedGen {
                pendingSwitchOnWake = false
                wakePollScheduled = false
                pendingBeforeSwitch = nil
            }
            cacheLock.unlock()
            return
        }

        var beforeSwitch: (@MainActor () -> Void)?
        cacheLock.lock()
        guard wakeGeneration == expectedGen else {
            cacheLock.unlock()
            return
        }
        pendingSwitchOnWake = false
        wakeSettleDeadline = 0
        veilClearSince = 0
        wakePollScheduled = false
        beforeSwitch = pendingBeforeSwitch
        pendingBeforeSwitch = nil
        cacheLock.unlock()

        print(String(format: "[%.3f] [kbd-lock] wake veil clear (elapsed_ms=%.0f veil=%d) -> switching",
                     now, elapsed * 1000.0, veilActive ? 1 : 0))
        fflush(stdout)
        beforeSwitch?()
        switchToLoginWindowIfAuthDBEnabled(source: "wake_deferred")
    }

    static func resetLockSwitchLatch(source: String = "unlock") {
        cacheLock.lock()
        let was = switchedForCurrentLock
        let wasPending = pendingSwitchOnWake
        switchedForCurrentLock = false
        pendingSwitchOnWake = false
        displayAsleep = false
        wakeSettleDeadline = 0
        wakeStartTime = 0
        veilClearSince = 0
        wakePollScheduled = false
        pendingBeforeSwitch = nil
        wakeGeneration &+= 1
        cacheLock.unlock()
        if was || wasPending {
            print(String(format: "[%.3f] [kbd-lock] resetLockSwitchLatch src=%@ wasSwitched=%d wasPending=%d",
                         CACurrentMediaTime(), source, was ? 1 : 0, wasPending ? 1 : 0))
            fflush(stdout)
        }
    }

    private static func tryAcquireLockSwitchLatch() -> Bool {
        cacheLock.lock()
        defer { cacheLock.unlock() }
        if switchedForCurrentLock { return false }
        switchedForCurrentLock = true
        return true
    }

    /// Warms `authdbEnabled` cache and `login.framework` symbol off the main thread so
    /// subsequent `com.apple.screenIsLocked` / `Ctrl+Cmd+Q` lock triggers incur 0 ms I/O.
    static func primeCacheAsync() {
        let hasSac = (sacSwitchToLoginWindowFn != nil)
        DispatchQueue.global(qos: .utility).async {
            let resp = send(["cmd": "status"])
            let ok = (resp?["ok"] as? Bool) == true
            let enabled = (resp?["authdbEnabled"] as? Bool) ?? false
            print(String(format: "[%.3f] [kbd-lock] primeCacheAsync sock=%@ ok=%d authdbEnabled=%d sac=%d",
                         CACurrentMediaTime(), sockPath, ok ? 1 : 0, enabled ? 1 : 0, hasSac ? 1 : 0))
            fflush(stdout)
        }
    }

    // Invoked by Power key or "立即锁屏" button:
    //   - If BabylonUnlock AuthDB is active -> Path 2B SACSwitchToLoginWindow() (zero double-lock!)
    //   - Otherwise -> stock SACLockScreenImmediate()
    static func triggerLockScreen() {
        // Guard: NEVER call SACSwitchToLoginWindow() if session is already off-console (prevents stacked loginwindows)
        guard isSessionOnConsole() else { return }
        let useSwitch: Bool
        if let cached = getCachedAuthDBEnabled() {
            useSwitch = cached
        } else {
            let status = send(["cmd": "status"])
            useSwitch = (status?["authdbEnabled"] as? Bool) ?? false
        }
        if useSwitch {
            if isDisplayAsleepNow() {
                cacheLock.lock()
                pendingSwitchOnWake = true
                cacheLock.unlock()
                print(String(format: "[%.3f] [kbd-lock] deferred switchToLoginWindow until display wake src=triggerLockScreen",
                             CACurrentMediaTime()))
                fflush(stdout)
                return
            }
            guard tryAcquireLockSwitchLatch() else { return }
            print(String(format: "[%.3f] [kbd-lock] triggerLockScreen -> SACSwitchToLoginWindow", CACurrentMediaTime()))
            fflush(stdout)
            sacSwitchToLoginWindowFn?()
        } else {
            sacLockScreenImmediateFn?()
        }
    }

    // Invoked on `com.apple.screenIsLocked` (`.deliverImmediately`), `Ctrl+Cmd+Q`, or
    // `CGSSessionScreenIsLocked` rising edge:
    // macOS's native LockScreen shield blocks Aqua-session virtual keyboard windows.
    // Strictly latched ONCE per lock cycle (`tryAcquireLockSwitchLatch`) so we never
    // re-enter `SACSwitchToLoginWindow()` and cause SecurityAgent respawn storms.
    static func switchToLoginWindowIfAuthDBEnabled(source: String = "unknown") {
        guard isSessionOnConsole() else { return }
        if source != "ctrl_cmd_q" && !isMkbScreenLockEnabled() {
            resetLockSwitchLatch(source: "\(source)_screenlock_off")
            return
        }
        let wasCached = getCachedAuthDBEnabled() != nil
        let enabled: Bool
        if let cached = getCachedAuthDBEnabled() {
            enabled = cached
        } else {
            let status = send(["cmd": "status"])
            enabled = (status?["authdbEnabled"] as? Bool) ?? false
        }
        guard enabled else { return }
        if isDisplayAsleepNow() {
            cacheLock.lock()
            pendingSwitchOnWake = true
            cacheLock.unlock()
            print(String(format: "[%.3f] [kbd-lock] deferred switchToLoginWindow until display wake src=%@",
                         CACurrentMediaTime(), source))
            fflush(stdout)
            return
        }
        if source != "wake_deferred" && source != "ctrl_cmd_q" {
            let now = CACurrentMediaTime()
            let veilActive = hasActiveWindowServerSleepVeil()
            cacheLock.lock()
            let remaining = wakeSettleDeadline - now
            let shouldDefer = (remaining > 0) || veilActive
            let alreadyPolling = wakePollScheduled
            var scheduleGen: UInt64 = 0
            if shouldDefer {
                pendingSwitchOnWake = true
                if wakeStartTime == 0 {
                    wakeStartTime = now
                }
                if veilActive {
                    veilClearSince = 0
                }
                if !alreadyPolling {
                    wakePollScheduled = true
                    scheduleGen = wakeGeneration
                }
            }
            cacheLock.unlock()
            if shouldDefer {
                print(String(format: "[%.3f] [kbd-lock] deferred switchToLoginWindow until veil clear src=%@ settle_ms=%.0f veil=%d",
                             now, source, max(0.0, remaining) * 1000.0, veilActive ? 1 : 0))
                fflush(stdout)
                if !alreadyPolling {
                    let delayMs = veilActive ? kWakeVeilPollIntervalMs : max(kWakeVeilPollIntervalMs, Int((remaining * 1000.0).rounded(.up)))
                    DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(delayMs)) {
                        performDeferredWakeSwitch(expectedGen: scheduleGen)
                    }
                }
                return
            }
        }
        guard tryAcquireLockSwitchLatch() else { return }
        let now = CACurrentMediaTime()
        let wallMs = Int64(Date().timeIntervalSince1970 * 1000.0)
        print(String(format: "[%.3f] [kbd-lock] switchToLoginWindow src=%@ wall_ms=%lld cached=%d",
                     now, source, wallMs, wasCached ? 1 : 0))
        fflush(stdout)
        sacSwitchToLoginWindowFn?()
    }
}

// MARK: - Observable Store for Unlock Settings

@MainActor
final class OPDUnlockSettingsStore: ObservableObject {
    @Published var daemonReachable: Bool = false
    @Published var authdbEnabled: Bool = false
    @Published var autoLoginEnabled: Bool = false
    @Published var username: String = {
        let u = NSUserName()
        return u.isEmpty ? "babylon" : u
    }()
    @Published var pinEnabled: Bool = false
    @Published var pinLength: Int = 6
    @Published var patternEnabled: Bool = false
    @Published var defaultMode: String = "pattern" // "pin" | "pattern"
    @Published var handedness: String = "center"   // "left" | "center" | "right"
    @Published var hidePattern: Bool = false
    @Published var failCount: Int = 0
    @Published var cooldownRemaining: Int = 0
    @Published var forceNativePassword: Bool = false
    @Published var fingerprintEnabled: Bool = false
    @Published var fingerprintDbEnrolled: Bool = false
    @Published var fingerprintAvailable: Bool = false
    @Published var adminFpEnabled: Bool = false
    @Published var feedbackText: String = ""
    @Published var feedbackIsError: Bool = false
    @Published var busy: Bool = false

    func refresh() {
        Task.detached(priority: .userInitiated) {
            let resp = OPDUnlockDaemonClient.send(["cmd": "status"])
            await MainActor.run {
                self.apply(resp)
            }
        }
    }

    private func apply(_ resp: [String: Any]?) {
        guard let resp, (resp["ok"] as? Bool) == true else {
            daemonReachable = false
            return
        }
        daemonReachable = true
        authdbEnabled = (resp["authdbEnabled"] as? Bool) ?? false
        autoLoginEnabled = (resp["autoLoginEnabled"] as? Bool) ?? false
        if let u = resp["username"] as? String, !u.isEmpty { username = u }
        pinEnabled = (resp["pinEnabled"] as? Bool) ?? false
        pinLength = (resp["pinLength"] as? Int) ?? 6
        patternEnabled = (resp["patternEnabled"] as? Bool) ?? false
        defaultMode = (resp["defaultMode"] as? String) ?? "pattern"
        handedness = (resp["handedness"] as? String) ?? "center"
        hidePattern = (resp["hidePattern"] as? Bool) ?? false
        failCount = (resp["failCount"] as? Int) ?? 0
        cooldownRemaining = (resp["cooldownRemaining"] as? Int) ?? 0
        forceNativePassword = (resp["forceNativePassword"] as? Bool) ?? false
        fingerprintEnabled = (resp["fingerprintEnabled"] as? Bool) ?? false
        fingerprintDbEnrolled = (resp["fingerprintDbEnrolled"] as? Bool) ?? false
        fingerprintAvailable = (resp["fingerprintAvailable"] as? Bool) ?? false
        adminFpEnabled = (resp["adminFpEnabled"] as? Bool) ?? false
    }

    func updatePrefs(defaultMode: String? = nil, handedness: String? = nil, hidePattern: Bool? = nil) {
        var req: [String: Any] = ["cmd": "set_prefs"]
        if let dm = defaultMode { req["defaultMode"] = dm; self.defaultMode = dm }
        if let h = handedness { req["handedness"] = h; self.handedness = h }
        if let hp = hidePattern { req["hidePattern"] = hp; self.hidePattern = hp }
        Task.detached(priority: .userInitiated) {
            let resp = OPDUnlockDaemonClient.send(req)
            await MainActor.run { self.apply(resp) }
        }
    }

    func disableUnlock(reenableAutoLogin: Bool = false) {
        busy = true
        Task.detached(priority: .userInitiated) {
            let resp = OPDUnlockDaemonClient.send([
                "cmd": "disable_authdb",
                "reenableAutoLogin": reenableAutoLogin,
            ])
            await MainActor.run {
                self.busy = false
                if (resp?["ok"] as? Bool) == true {
                    self.apply(resp)
                    self.feedbackIsError = false
                    self.feedbackText = "已安全还原原生登录界面"
                } else {
                    self.feedbackIsError = true
                    self.feedbackText = "停用失败：\((resp?["error"] as? String) ?? "服务未响应")"
                }
            }
        }
    }

    func enableUnlock(password: String, completion: @escaping (Bool, String) -> Void) {
        let user = username.isEmpty ? "babylon" : username
        busy = true
        Task.detached(priority: .userInitiated) {
            let resp = OPDUnlockDaemonClient.send([
                "cmd": "enable_authdb",
                "username": user,
                "password": password,
            ])
            await MainActor.run {
                self.busy = false
                if (resp?["ok"] as? Bool) == true {
                    self.apply(resp)
                    self.feedbackIsError = false
                    self.feedbackText = "已启用触控 PIN / 九宫格手势锁屏"
                    completion(true, self.feedbackText)
                } else {
                    let err = (resp?["error"] as? String) ?? "daemon_unreachable"
                    let msg = (err == "invalid_macos_password") ? "系统登录密码不正确" : "启用失败：\(err)"
                    self.feedbackIsError = true
                    self.feedbackText = msg
                    completion(false, msg)
                }
            }
        }
    }

    func savePin(pin: String, password: String, autoEnable: Bool, completion: @escaping (Bool, String) -> Void) {
        let user = username.isEmpty ? "babylon" : username
        busy = true
        Task.detached(priority: .userInitiated) {
            let resp = OPDUnlockDaemonClient.send([
                "cmd": "setup_pin",
                "username": user,
                "password": password,
                "secret": pin,
            ])
            if (resp?["ok"] as? Bool) == true && autoEnable {
                let enResp = OPDUnlockDaemonClient.send([
                    "cmd": "enable_authdb",
                    "username": user,
                    "password": password,
                ])
                await MainActor.run {
                    self.busy = false
                    self.apply(enResp ?? resp)
                    self.feedbackIsError = false
                    self.feedbackText = "已保存 \(pin.count) 位 PIN 并启用触控解锁"
                    completion(true, self.feedbackText)
                }
                return
            }
            await MainActor.run {
                self.busy = false
                if (resp?["ok"] as? Bool) == true {
                    self.apply(resp)
                    self.feedbackIsError = false
                    self.feedbackText = "已更新 \(pin.count) 位 PIN 密码"
                    completion(true, self.feedbackText)
                } else {
                    let err = (resp?["error"] as? String) ?? "daemon_unreachable"
                    let msg = (err == "invalid_macos_password") ? "系统登录密码错误" : "保存失败：\(err)"
                    self.feedbackIsError = true
                    self.feedbackText = msg
                    completion(false, msg)
                }
            }
        }
    }

    func savePattern(nodes: [Int], password: String, autoEnable: Bool, completion: @escaping (Bool, String) -> Void) {
        let user = username.isEmpty ? "babylon" : username
        let patStr = nodes.map(String.init).joined(separator: "-")
        busy = true
        Task.detached(priority: .userInitiated) {
            let resp = OPDUnlockDaemonClient.send([
                "cmd": "setup_pattern",
                "username": user,
                "password": password,
                "secret": patStr,
            ])
            if (resp?["ok"] as? Bool) == true && autoEnable {
                let enResp = OPDUnlockDaemonClient.send([
                    "cmd": "enable_authdb",
                    "username": user,
                    "password": password,
                ])
                await MainActor.run {
                    self.busy = false
                    self.apply(enResp ?? resp)
                    self.feedbackIsError = false
                    self.feedbackText = "已保存手势并启用触控解锁"
                    completion(true, self.feedbackText)
                }
                return
            }
            await MainActor.run {
                self.busy = false
                if (resp?["ok"] as? Bool) == true {
                    self.apply(resp)
                    self.feedbackIsError = false
                    self.feedbackText = "已更新 3×3 九宫格手势"
                    completion(true, self.feedbackText)
                } else {
                    let err = (resp?["error"] as? String) ?? "daemon_unreachable"
                    let msg = (err == "invalid_macos_password") ? "系统登录密码错误" : "保存失败：\(err)"
                    self.feedbackIsError = true
                    self.feedbackText = msg
                    completion(false, msg)
                }
            }
        }
    }

    func resetLockout(password: String, completion: @escaping (Bool, String) -> Void) {
        let user = username.isEmpty ? "babylon" : username
        busy = true
        Task.detached(priority: .userInitiated) {
            let resp = OPDUnlockDaemonClient.send([
                "cmd": "reset_lockout",
                "username": user,
                "password": password,
            ])
            await MainActor.run {
                self.busy = false
                if (resp?["ok"] as? Bool) == true {
                    self.apply(resp)
                    self.feedbackIsError = false
                    self.feedbackText = "已重置错误计数"
                    completion(true, self.feedbackText)
                } else {
                    let err = (resp?["error"] as? String) ?? "failed"
                    self.feedbackIsError = true
                    self.feedbackText = (err == "invalid_macos_password") ? "系统登录密码错误" : "重置失败"
                    completion(false, self.feedbackText)
                }
            }
        }
    }

    func enableFingerprintUnlock(password: String, completion: @escaping (Bool, String) -> Void) {
        let user = username.isEmpty ? "babylon" : username
        busy = true
        Task.detached(priority: .userInitiated) {
            let resp = OPDUnlockDaemonClient.send([
                "cmd": "enable_fingerprint",
                "username": user,
                "password": password,
            ])
            await MainActor.run {
                self.busy = false
                if (resp?["ok"] as? Bool) == true {
                    self.apply(resp)
                    self.feedbackIsError = false
                    self.feedbackText = "已开启九宫格 / PIN 锁屏侧边指纹解锁"
                    completion(true, self.feedbackText)
                } else {
                    let err = (resp?["error"] as? String) ?? "daemon_unreachable"
                    let msg: String
                    switch err {
                    case "invalid_macos_password": msg = "系统登录密码不正确"
                    case "fp_not_enrolled":        msg = "尚未录入侧边指纹，请先录入至少一枚指纹"
                    case "fp_owner_mismatch":      msg = "指纹库归属账号与当前锁定账号不一致"
                    case "fp_cli_missing":                     msg = "未检测到指纹底层工具（sheng-fp-cli）"
                    case "vault_missing", "vault_uninitialized": msg = "请先配置九宫格手势或 PIN 密码"
                    default:                                     msg = "开启失败：\(err)"
                    }
                    self.feedbackIsError = true
                    self.feedbackText = msg
                    completion(false, msg)
                }
            }
        }
    }

    func disableFingerprintUnlock(completion: ((Bool, String) -> Void)? = nil) {
        busy = true
        Task.detached(priority: .userInitiated) {
            let resp = OPDUnlockDaemonClient.send(["cmd": "disable_fingerprint"])
            await MainActor.run {
                self.busy = false
                if (resp?["ok"] as? Bool) == true {
                    self.apply(resp)
                    self.feedbackIsError = false
                    self.feedbackText = "已关闭锁屏侧边指纹解锁并擦除指纹解锁槽"
                    completion?(true, self.feedbackText)
                } else {
                    let err = (resp?["error"] as? String) ?? "daemon_unreachable"
                    let msg = "关闭失败：\(err)"
                    self.feedbackIsError = true
                    self.feedbackText = msg
                    completion?(false, msg)
                }
            }
        }
    }

    func enableAdminFingerprintAuth(password: String, completion: @escaping (Bool, String) -> Void) {
        let user = username.isEmpty ? "babylon" : username
        busy = true
        Task.detached(priority: .userInitiated) {
            let resp = OPDUnlockDaemonClient.send([
                "cmd": "enable_admin_fp",
                "username": user,
                "password": password,
            ])
            await MainActor.run {
                self.busy = false
                if (resp?["ok"] as? Bool) == true {
                    self.apply(resp)
                    self.feedbackIsError = false
                    self.feedbackText = "已开启系统管理员弹窗侧边指纹授权（已备份原厂 23 条 AuthDB 规则）"
                    completion(true, self.feedbackText)
                } else {
                    let err = (resp?["error"] as? String) ?? "daemon_unreachable"
                    let detail = (resp?["detail"] as? String) ?? ""
                    let msg: String
                    switch err {
                    case "invalid_macos_password": msg = "系统登录密码不正确"
                    case "not_admin":              msg = "当前账号不是系统管理员"
                    case "enable_admin_fp_failed": msg = detail.isEmpty ? "开启失败：无法更新授权规则" : "开启失败：\(detail)"
                    default:                       msg = "开启失败：\(err)"
                    }
                    self.feedbackIsError = true
                    self.feedbackText = msg
                    completion(false, msg)
                }
            }
        }
    }

    func disableAdminFingerprintAuth(completion: ((Bool, String) -> Void)? = nil) {
        busy = true
        Task.detached(priority: .userInitiated) {
            let resp = OPDUnlockDaemonClient.send(["cmd": "disable_admin_fp"])
            await MainActor.run {
                self.busy = false
                if (resp?["ok"] as? Bool) == true {
                    self.apply(resp)
                    self.feedbackIsError = false
                    self.feedbackText = "已关闭管理员弹窗指纹授权并还原原厂 23 条 AuthDB 规则"
                    completion?(true, self.feedbackText)
                } else {
                    let err = (resp?["error"] as? String) ?? "daemon_unreachable"
                    let detail = (resp?["detail"] as? String) ?? ""
                    let msg = detail.isEmpty ? "关闭失败：\(err)" : "关闭失败：\(detail)"
                    self.feedbackIsError = true
                    self.feedbackText = msg
                    completion?(false, msg)
                }
            }
        }
    }
}

// MARK: - Interactive 3x3 Pattern Recorder (for BabylonTouchControl Settings)

@available(macOS 26.0, *)
struct OPDMiniPatternRecorder: View {
    @Binding var recordedNodes: [Int]
    @State private var currentPoint: CGPoint? = nil
    @State private var dragging = false

    private let size: CGFloat = 192
    private var spacing: CGFloat { size / 3.0 }

    private func center(for i: Int) -> CGPoint {
        CGPoint(x: spacing * (CGFloat(i % 3) + 0.5), y: spacing * (CGFloat(i / 3) + 0.5))
    }

    private func midpoint(_ a: Int, _ b: Int) -> Int? {
        let ar = a / 3, ac = a % 3, br = b / 3, bc = b % 3
        let dr = ar - br, dc = ac - bc
        if (dr == 0 && abs(dc) == 2) || (dc == 0 && abs(dr) == 2) || (abs(dr) == 2 && abs(dc) == 2) {
            return ((ar + br) / 2) * 3 + ((ac + bc) / 2)
        }
        return nil
    }

    private func hit(_ pt: CGPoint) -> Int? {
        for i in 0..<9 {
            let c = center(for: i)
            let dx = pt.x - c.x, dy = pt.y - c.y
            if dx * dx + dy * dy <= 24 * 24 { return i }
        }
        return nil
    }

    var body: some View {
        ZStack {
            Canvas { ctx, _ in
                guard !recordedNodes.isEmpty else { return }
                var p = Path()
                p.move(to: center(for: recordedNodes[0]))
                for n in recordedNodes.dropFirst() { p.addLine(to: center(for: n)) }
                if dragging, let cp = currentPoint { p.addLine(to: cp) }
                ctx.stroke(p, with: .color(kUnlockBlue.opacity(0.9)),
                           style: StrokeStyle(lineWidth: 3.5, lineCap: .round, lineJoin: .round))
            }
            ForEach(0..<9, id: \.self) { i in
                let on = recordedNodes.contains(i)
                Circle()
                    .fill(on ? Color.white : Color.white.opacity(0.18))
                    .frame(width: 34, height: 34)
                    .overlay(
                        Circle()
                            .fill(on ? kUnlockBlue : Color.white.opacity(0.75))
                            .frame(width: on ? 12 : 8, height: on ? 12 : 8)
                    )
                    .position(center(for: i))
            }
        }
        .frame(width: size, height: size)
        .background(Color.white.opacity(0.08), in: RoundedRectangle(cornerRadius: 18, style: .continuous))
        .contentShape(Rectangle())
        .gesture(
            DragGesture(minimumDistance: 0)
                .onChanged { v in
                    if !dragging {
                        dragging = true
                        recordedNodes = []
                    }
                    currentPoint = v.location
                    if let h = hit(v.location), !recordedNodes.contains(h) {
                        if let prev = recordedNodes.last, let m = midpoint(prev, h), !recordedNodes.contains(m) {
                            recordedNodes.append(m)
                        }
                        recordedNodes.append(h)
                    }
                }
                .onEnded { _ in
                    dragging = false
                    currentPoint = nil
                }
        )
    }
}

// MARK: - Inline Liquid Glass "触控解锁" Card & Standalone Main Window Settings Page

enum OPDUnlockEditorMode {
    case none
    case pin
    case pattern
    case enableAuth
    case syncPassword
}

@available(macOS 26.0, *)
struct OPDUnlockSettingsPageView: View {
    @ObservedObject var unlockStore: OPDUnlockSettingsStore
    @ObservedObject var fpStore: OPDFingerprintStore
    @State private var expanded: Bool = true

    var body: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 14) {
                OPDFingerprintControlCard(
                    fpStore: fpStore,
                    unlockStore: unlockStore
                )

                OPDUnlockControlCard(
                    unlockStore: unlockStore,
                    expanded: $expanded,
                    onDismissPanel: {}
                )

                VStack(alignment: .leading, spacing: 6) {
                    Label("侧边指纹 + 苹果菜单「锁定屏幕」/ Ctrl+Cmd+Q 自动联动", systemImage: "checkmark.shield.fill")
                        .font(.subheadline.weight(.semibold))
                        .foregroundStyle(.primary)
                    Text("侧边 FPC1020 指纹统一在此管理，支持终端 sudo 验证与 3×3 九宫格 / PIN 锁屏快速解锁（独立使用 root 0600 密钥加密，不绕过系统密码强制锁定与冷却保护）。")
                        .font(.caption)
                        .foregroundStyle(.secondary)
                    Text("当前绑定账号：\(unlockStore.username) · 锁屏守护：/var/run/org.unixnu.babylonunlock.sock · 指纹守护：/var/run/org.unixnu.sheng-fingerprint.sock")
                        .font(.caption2)
                        .foregroundStyle(.tertiary)
                }
                .padding(.horizontal, 4)
            }
            .padding(18)
        }
        .onAppear {
            unlockStore.refresh()
            fpStore.refresh()
        }
        .onDisappear {
            fpStore.stop()
        }
    }
}

@available(macOS 26.0, *)
struct OPDFingerprintControlCard: View {
    @ObservedObject var fpStore: OPDFingerprintStore
    @ObservedObject var unlockStore: OPDUnlockSettingsStore

    private enum FpAuthDrawerMode {
        case none
        case enableLockFp
    }

    @State private var fpDrawerMode: FpAuthDrawerMode = .none
    @State private var lockFpPassword: String = ""
    @State private var renamingId: String? = nil
    @State private var renameDraft: String = ""
    @State private var pendingDeleteId: String? = nil
    @State private var localMsg: String = ""
    @State private var localErr: Bool = false

    private var headerActive: Bool {
        fpStore.daemonReachable && fpStore.hasEnrolledFingerprints &&
            (fpStore.sudoEnabled || unlockStore.fingerprintEnabled)
    }

    private var subtitleText: String {
        if !fpStore.daemonReachable { return "指纹系统服务未连接" }
        let countStr = "已录入 \(fpStore.fingerprints.count)/\(OPDFingerprintStore.maxFingerprints) 枚"
        var modes: [String] = []
        if fpStore.sudoEnabled { modes.append("sudo") }
        if unlockStore.fingerprintEnabled { modes.append("锁屏解锁") }
        if modes.isEmpty { return "\(countStr) · 未开启验证" }
        return "\(countStr) · 已开启 \(modes.joined(separator: " / "))"
    }

    var body: some View {
        VStack(spacing: 0) {
            // Header
            HStack(spacing: 8) {
                ZStack {
                    Circle()
                        .fill(headerActive ? Color.white : Color.white.opacity(0.18))
                        .frame(width: 32, height: 32)
                    Image(systemName: "touchid")
                        .font(.system(size: 15, weight: .semibold))
                        .foregroundStyle(headerActive ? kUnlockBlue : Color.white.opacity(0.92))
                }
                VStack(alignment: .leading, spacing: 1) {
                    Text("侧边指纹（FPC1020）")
                        .font(.system(size: 12.5, weight: .semibold))
                        .foregroundStyle(.white)
                        .shadow(color: .black.opacity(0.28), radius: 2, y: 0.5)
                    Text(subtitleText)
                        .font(.system(size: 10.5, weight: .medium))
                        .foregroundStyle(.white.opacity(headerActive ? 0.92 : 0.72))
                        .lineLimit(1)
                }
                Spacer(minLength: 0)

                Button {
                    localMsg = ""
                    localErr = false
                    fpStore.enroll {
                        unlockStore.refresh()
                    }
                } label: {
                    HStack(spacing: 4) {
                        Image(systemName: fpStore.isEnrolling ? "waveform.circle.fill" : "plus.circle.fill")
                            .font(.system(size: 11, weight: .semibold))
                        Text(fpStore.isEnrolling ? "录入中…" : "录入指纹")
                            .font(.system(size: 10.5, weight: .semibold))
                    }
                    .foregroundStyle(.white)
                    .padding(.horizontal, 10)
                    .frame(height: 28)
                    .background(
                        (fpStore.isBusy || fpStore.fingerprints.count >= OPDFingerprintStore.maxFingerprints || !fpStore.daemonReachable)
                            ? Color.white.opacity(0.16)
                            : kUnlockBlue.opacity(0.88),
                        in: Capsule()
                    )
                }
                .buttonStyle(.plain)
                .disabled(fpStore.isBusy || fpStore.fingerprints.count >= OPDFingerprintStore.maxFingerprints || !fpStore.daemonReachable)
                .help("录入新的侧边指纹（最多 5 枚）")

                Button {
                    localMsg = ""
                    localErr = false
                    fpStore.refresh()
                    unlockStore.refresh()
                } label: {
                    Image(systemName: "arrow.clockwise")
                        .font(.system(size: 11, weight: .semibold))
                        .foregroundStyle(.white.opacity(fpStore.isBusy ? 0.40 : 0.86))
                        .frame(width: 28, height: 28)
                        .background(Color.white.opacity(0.14), in: Circle())
                }
                .buttonStyle(.plain)
                .disabled(fpStore.isBusy)
                .help("刷新指纹列表与状态")
            }
            .padding(.horizontal, 12)
            .padding(.vertical, 10)

            Rectangle()
                .fill(Color.white.opacity(0.18))
                .frame(height: 0.75)
                .padding(.horizontal, 12)

            VStack(alignment: .leading, spacing: 10) {
                // Live enrollment ring (strictly visible ONLY while actively enrolling)
                if fpStore.isEnrolling {
                    HStack(spacing: 12) {
                        ZStack {
                            Circle()
                                .stroke(Color.white.opacity(0.16), lineWidth: 4.5)
                                .frame(width: 44, height: 44)
                            Circle()
                                .trim(from: 0, to: CGFloat(max(0.05, fpStore.enrollProgress)))
                                .stroke(kUnlockBlue, style: StrokeStyle(lineWidth: 4.5, lineCap: .round))
                                .rotationEffect(.degrees(-90))
                                .frame(width: 44, height: 44)
                                .animation(.easeOut(duration: 0.18), value: fpStore.enrollProgress)
                            Text("\(Int(round(fpStore.enrollProgress * 100)))%")
                                .font(.system(size: 11, weight: .bold).monospacedDigit())
                                .foregroundStyle(.white)
                        }
                        VStack(alignment: .leading, spacing: 3) {
                            Text("正在录入侧边指纹")
                                .font(.system(size: 12, weight: .semibold))
                                .foregroundStyle(.white)
                            Text(fpStore.statusText)
                                .font(.system(size: 11, weight: .medium))
                                .foregroundStyle(.white.opacity(0.84))
                                .fixedSize(horizontal: false, vertical: true)
                        }
                        Spacer(minLength: 0)
                    }
                    .padding(10)
                    .background(kUnlockBlue.opacity(0.18), in: RoundedRectangle(cornerRadius: 14, style: .continuous))
                    .overlay(
                        RoundedRectangle(cornerRadius: 14, style: .continuous)
                            .stroke(kUnlockBlue.opacity(0.45), lineWidth: 1)
                    )
                }

                // Switch 1: sudo terminal fingerprint auth
                HStack(alignment: .center, spacing: 10) {
                    VStack(alignment: .leading, spacing: 2) {
                        Text("sudo 终端指纹验证")
                            .font(.system(size: 12, weight: .medium))
                            .foregroundStyle(.white.opacity(0.95))
                        Text("终端执行 sudo 时轻触右侧电源键指纹即可通过授权")
                            .font(.system(size: 10, weight: .regular))
                            .foregroundStyle(.white.opacity(0.65))
                    }
                    Spacer()
                    Toggle("", isOn: Binding(
                        get: { fpStore.sudoEnabled },
                        set: { wantOn in
                            localMsg = ""
                            localErr = false
                            fpStore.setSudoEnabled(wantOn)
                        }
                    ))
                    .labelsHidden()
                    .toggleStyle(.switch)
                    .controlSize(.mini)
                    .disabled(fpStore.isBusy || !fpStore.daemonReachable)
                }

                // Switch 2: Pattern / PIN lock screen fingerprint unlock
                HStack(alignment: .center, spacing: 10) {
                    VStack(alignment: .leading, spacing: 2) {
                        Text("九宫格 / PIN 锁屏指纹解锁")
                            .font(.system(size: 12, weight: .medium))
                            .foregroundStyle(.white.opacity(0.95))
                        Text(unlockStore.fingerprintEnabled && !unlockStore.authdbEnabled
                             ? "已加密指纹解锁槽（请同时开启下方「启用大按钮 PIN / 九宫格手势锁屏」）"
                             : "在九宫格或 PIN 锁屏界面轻触电源键侧边指纹直接解锁")
                            .font(.system(size: 10, weight: .regular))
                            .foregroundStyle(
                                (unlockStore.fingerprintEnabled && !unlockStore.authdbEnabled)
                                    ? Color.orange.opacity(0.95)
                                    : Color.white.opacity(0.65)
                            )
                    }
                    Spacer()
                    Toggle("", isOn: Binding(
                        get: { unlockStore.fingerprintEnabled },
                        set: { wantOn in
                            localMsg = ""
                            localErr = false
                            if !wantOn {
                                fpDrawerMode = .none
                                lockFpPassword = ""
                                unlockStore.disableFingerprintUnlock()
                            } else if !fpStore.hasEnrolledFingerprints {
                                localErr = true
                                localMsg = "请先点击右上角「录入指纹」录入至少一枚侧边指纹"
                            } else if !unlockStore.daemonReachable {
                                localErr = true
                                localMsg = "触控解锁守护服务未连接（babylon-unlockd）"
                            } else if !unlockStore.pinEnabled && !unlockStore.patternEnabled {
                                localErr = true
                                localMsg = "请先在下方设置九宫格手势或 PIN 密码，再开启锁屏指纹解锁"
                            } else {
                                lockFpPassword = ""
                                fpDrawerMode = .enableLockFp
                            }
                        }
                    ))
                    .labelsHidden()
                    .toggleStyle(.switch)
                    .controlSize(.mini)
                    .disabled(unlockStore.busy || fpStore.isEnrolling)
                }

                // Inline macOS password verification drawer (for Lock FP)
                if fpDrawerMode != .none {
                    VStack(alignment: .leading, spacing: 8) {
                        Text("校验系统登录密码以开启锁屏侧边指纹解锁")
                            .font(.system(size: 11.5, weight: .semibold))
                            .foregroundStyle(.white.opacity(0.92))
                        SecureField("输入 \(unlockStore.username) 系统登录密码", text: $lockFpPassword)
                            .textFieldStyle(.plain)
                            .font(.system(size: 12))
                            .foregroundStyle(.white)
                            .padding(.horizontal, 10)
                            .padding(.vertical, 6)
                            .background(Color.white.opacity(0.14), in: RoundedRectangle(cornerRadius: 8))
                        HStack(spacing: 8) {
                            Button("取消") {
                                fpDrawerMode = .none
                                lockFpPassword = ""
                                localMsg = ""
                            }
                            .buttonStyle(.plain)
                            .font(.system(size: 11, weight: .medium))
                            .foregroundStyle(.white.opacity(0.82))
                            .padding(.horizontal, 10)
                            .padding(.vertical, 5)
                            .background(Color.white.opacity(0.14), in: Capsule())

                            Spacer()

                            Button(unlockStore.busy ? "校验中…" : "确认开启") {
                                guard !lockFpPassword.isEmpty else {
                                    localErr = true
                                    localMsg = "请先输入当前系统登录密码"
                                    return
                                }
                                let pw = lockFpPassword
                                let done: (Bool, String) -> Void = { ok, msg in
                                    if ok {
                                        fpDrawerMode = .none
                                        lockFpPassword = ""
                                        localErr = false
                                        localMsg = msg
                                    } else {
                                        localErr = true
                                        localMsg = msg
                                    }
                                }
                                unlockStore.enableFingerprintUnlock(password: pw, completion: done)
                            }
                            .buttonStyle(.plain)
                            .disabled(unlockStore.busy)
                            .font(.system(size: 11, weight: .semibold))
                            .foregroundStyle(kUnlockBlue)
                            .padding(.horizontal, 12)
                            .padding(.vertical, 5)
                            .background(Color.white, in: Capsule())
                        }
                    }
                    .padding(10)
                    .background(Color.black.opacity(0.28), in: RoundedRectangle(cornerRadius: 14, style: .continuous))
                }

                // Enrolled Fingerprints List
                VStack(alignment: .leading, spacing: 6) {
                    HStack {
                        Text("已录入指纹（\(fpStore.fingerprints.count)/\(OPDFingerprintStore.maxFingerprints)）")
                            .font(.system(size: 11, weight: .semibold))
                            .foregroundStyle(.white.opacity(0.80))
                        Spacer()
                    }

                    if fpStore.fingerprints.isEmpty {
                        Text(fpStore.daemonReachable
                             ? "暂未录入指纹，点击右上角「录入指纹」开始（最多 5 枚）"
                             : "未检测到指纹守护进程（org.unixnu.sheng-fingerprint）")
                            .font(.system(size: 11))
                            .foregroundStyle(.white.opacity(0.62))
                            .padding(.vertical, 6)
                            .padding(.horizontal, 10)
                            .frame(maxWidth: .infinity, alignment: .leading)
                            .background(Color.white.opacity(0.06), in: RoundedRectangle(cornerRadius: 10, style: .continuous))
                    } else {
                        ForEach(fpStore.fingerprints) { fp in
                            fingerprintRow(fp)
                        }
                    }
                }

                // Status feedback line
                let bannerText = !localMsg.isEmpty ? localMsg : (fpStore.isEnrolling ? "" : fpStore.statusText)
                let bannerIsErr = !localMsg.isEmpty ? localErr : fpStore.statusIsError
                if !bannerText.isEmpty {
                    HStack(spacing: 5) {
                        Image(systemName: bannerIsErr ? "exclamationmark.triangle.fill" : "checkmark.circle.fill")
                            .font(.system(size: 11))
                            .foregroundStyle(bannerIsErr ? .orange : .green)
                        Text(bannerText)
                            .font(.system(size: 11, weight: .medium))
                            .foregroundStyle(.white.opacity(0.88))
                            .fixedSize(horizontal: false, vertical: true)
                    }
                }
            }
            .padding(.horizontal, 12)
            .padding(.vertical, 10)
        }
        .background(Color(white: 0.14, opacity: 0.88), in: RoundedRectangle(cornerRadius: 20, style: .continuous))
        .glassEffect(.clear.tint(kUnlockGlassTint), in: RoundedRectangle(cornerRadius: 20, style: .continuous))
        .environment(\.colorScheme, .dark)
    }

    @ViewBuilder
    private func fingerprintRow(_ fp: OPDFingerprintItem) -> some View {
        VStack(spacing: 6) {
            HStack(spacing: 8) {
                Image(systemName: "touchid")
                    .font(.system(size: 13, weight: .semibold))
                    .foregroundStyle(kUnlockBlue)
                    .frame(width: 24, height: 24)
                    .background(Color.white.opacity(0.12), in: Circle())

                if renamingId == fp.id {
                    TextField("输入指纹名称", text: $renameDraft)
                        .textFieldStyle(.plain)
                        .font(.system(size: 12))
                        .foregroundStyle(.white)
                        .padding(.horizontal, 8)
                        .padding(.vertical, 4)
                        .background(Color.white.opacity(0.14), in: RoundedRectangle(cornerRadius: 7))

                    Button("保存") {
                        let draft = renameDraft
                        renamingId = nil
                        localMsg = ""
                        fpStore.rename(fid: fp.id, name: draft)
                    }
                    .buttonStyle(.plain)
                    .font(.system(size: 10.5, weight: .semibold))
                    .foregroundStyle(kUnlockBlue)
                    .padding(.horizontal, 8)
                    .padding(.vertical, 4)
                    .background(Color.white, in: Capsule())

                    Button("取消") {
                        renamingId = nil
                    }
                    .buttonStyle(.plain)
                    .font(.system(size: 10.5, weight: .medium))
                    .foregroundStyle(.white.opacity(0.78))
                } else {
                    VStack(alignment: .leading, spacing: 1) {
                        Text(fp.name)
                            .font(.system(size: 12, weight: .medium))
                            .foregroundStyle(.white.opacity(0.95))
                            .lineLimit(1)
                        Text("ID #\(fp.id)")
                            .font(.system(size: 9.5, weight: .regular).monospacedDigit())
                            .foregroundStyle(.white.opacity(0.55))
                    }
                    Spacer()

                    if pendingDeleteId == fp.id {
                        Button("确认删除") {
                            pendingDeleteId = nil
                            localMsg = ""
                            fpStore.delete(fid: fp.id) {
                                if !fpStore.hasEnrolledFingerprints && unlockStore.fingerprintEnabled {
                                    unlockStore.disableFingerprintUnlock()
                                } else {
                                    unlockStore.refresh()
                                }
                            }
                        }
                        .buttonStyle(.plain)
                        .font(.system(size: 10.5, weight: .semibold))
                        .foregroundStyle(.white)
                        .padding(.horizontal, 8)
                        .padding(.vertical, 4)
                        .background(Color.red.opacity(0.85), in: Capsule())

                        Button("取消") {
                            pendingDeleteId = nil
                        }
                        .buttonStyle(.plain)
                        .font(.system(size: 10.5, weight: .medium))
                        .foregroundStyle(.white.opacity(0.78))
                    } else {
                        Button {
                            pendingDeleteId = nil
                            renamingId = fp.id
                            renameDraft = fp.name
                        } label: {
                            Image(systemName: "pencil")
                                .font(.system(size: 11, weight: .medium))
                                .foregroundStyle(.white.opacity(0.80))
                                .frame(width: 26, height: 24)
                                .background(Color.white.opacity(0.10), in: RoundedRectangle(cornerRadius: 7))
                        }
                        .buttonStyle(.plain)
                        .disabled(fpStore.isBusy)
                        .help("重命名指纹")

                        Button {
                            renamingId = nil
                            pendingDeleteId = fp.id
                        } label: {
                            Image(systemName: "trash")
                                .font(.system(size: 11, weight: .medium))
                                .foregroundStyle(Color.red.opacity(0.88))
                                .frame(width: 26, height: 24)
                                .background(Color.red.opacity(0.14), in: RoundedRectangle(cornerRadius: 7))
                        }
                        .buttonStyle(.plain)
                        .disabled(fpStore.isBusy)
                        .help("删除指纹")
                    }
                }
            }
        }
        .padding(.horizontal, 10)
        .padding(.vertical, 7)
        .background(Color.white.opacity(0.08), in: RoundedRectangle(cornerRadius: 12, style: .continuous))
    }
}

@available(macOS 26.0, *)
struct OPDUnlockControlCard: View {
    @ObservedObject var unlockStore: OPDUnlockSettingsStore
    @Binding var expanded: Bool
    let onDismissPanel: () -> Void

    @State private var editor: OPDUnlockEditorMode = .none
    @State private var macosPassword: String = ""
    @State private var newPin: String = ""
    @State private var recordedPattern: [Int] = []
    @State private var localMsg: String = ""
    @State private var localErr: Bool = false

    private var subtitleText: String {
        if !unlockStore.daemonReachable { return "后台服务未连接" }
        if !unlockStore.authdbEnabled {
            if unlockStore.pinEnabled || unlockStore.patternEnabled { return "已配置 · 未启用" }
            return "未配置"
        }
        let modeName = unlockStore.defaultMode == "pattern" ? "九宫格手势" : "\(unlockStore.pinLength) 位 PIN"
        return "已启用 · \(modeName)"
    }

    var body: some View {
        VStack(spacing: 0) {
            HStack(spacing: 8) {
                Button {
                    withAnimation(.snappy(duration: 0.22)) {
                        expanded.toggle()
                        if expanded { unlockStore.refresh() }
                    }
                } label: {
                    HStack(spacing: 10) {
                        ZStack {
                            Circle()
                                .fill(unlockStore.authdbEnabled ? Color.white : Color.white.opacity(0.18))
                                .frame(width: 32, height: 32)
                            Image(systemName: unlockStore.authdbEnabled ? "lock.shield.fill" : "lock.fill")
                                .font(.system(size: 14.5, weight: .semibold))
                                .foregroundStyle(unlockStore.authdbEnabled ? kUnlockBlue : Color.white.opacity(0.92))
                        }
                        VStack(alignment: .leading, spacing: 1) {
                            Text("触控解锁（3×3 九宫格 / PIN）")
                                .font(.system(size: 12.5, weight: .semibold))
                                .foregroundStyle(.white)
                                .shadow(color: .black.opacity(0.28), radius: 2, y: 0.5)
                            Text(subtitleText)
                                .font(.system(size: 10.5, weight: .medium))
                                .foregroundStyle(.white.opacity(unlockStore.authdbEnabled ? 0.92 : 0.72))
                                .lineLimit(1)
                        }
                        Spacer(minLength: 0)
                    }
                    .contentShape(Rectangle())
                }
                .buttonStyle(.plain)

                // Quick Lock Screen button
                Button {
                    onDismissPanel()
                    DispatchQueue.main.asyncAfter(deadline: .now() + 0.15) {
                        OPDUnlockDaemonClient.triggerLockScreen()
                    }
                } label: {
                    HStack(spacing: 4) {
                        Image(systemName: "lock.fill")
                            .font(.system(size: 11, weight: .semibold))
                        Text("立即锁屏")
                            .font(.system(size: 10.5, weight: .semibold))
                    }
                    .foregroundStyle(.white)
                    .padding(.horizontal, 10)
                    .frame(height: 28)
                    .background(kUnlockBlue.opacity(0.85), in: Capsule())
                }
                .buttonStyle(.plain)
                .help("立即锁屏并进入九宫格 / PIN 解锁界面")

                Button {
                    withAnimation(.snappy(duration: 0.22)) {
                        expanded.toggle()
                        if expanded { unlockStore.refresh() }
                    }
                } label: {
                    Image(systemName: "chevron.right")
                        .font(.system(size: 10.5, weight: .semibold))
                        .foregroundStyle(.white.opacity(0.82))
                        .rotationEffect(.degrees(expanded ? 90 : 0))
                        .frame(width: 24, height: 28)
                        .contentShape(Rectangle())
                }
                .buttonStyle(.plain)
            }
            .padding(.horizontal, 12)
            .padding(.vertical, 10)

            if expanded {
                Rectangle()
                    .fill(Color.white.opacity(0.18))
                    .frame(height: 0.75)
                    .padding(.horizontal, 12)

                VStack(alignment: .leading, spacing: 10) {
                    // Master Enable / Disable switch
                    HStack {
                        Text("启用大按钮 PIN / 九宫格手势锁屏")
                            .font(.system(size: 12, weight: .medium))
                            .foregroundStyle(.white.opacity(0.95))
                        Spacer()
                        Toggle("", isOn: Binding(
                            get: { unlockStore.authdbEnabled },
                            set: { wantOn in
                                if !wantOn {
                                    unlockStore.disableUnlock(reenableAutoLogin: false)
                                } else if unlockStore.pinEnabled || unlockStore.patternEnabled {
                                    editor = .enableAuth
                                    macosPassword = ""
                                    localMsg = ""
                                } else {
                                    editor = .pattern
                                    macosPassword = ""
                                    recordedPattern = []
                                    localMsg = ""
                                }
                            }
                        ))
                        .labelsHidden()
                        .toggleStyle(.switch)
                        .controlSize(.mini)
                    }

                    // Default Unlock Method picker
                    HStack {
                        Text("默认解锁方式")
                            .font(.system(size: 12, weight: .medium))
                            .foregroundStyle(.white.opacity(0.92))
                        Spacer()
                        HStack(spacing: 5) {
                            modeChoiceChip("九宫格手势", icon: "point.3.connected.trianglepath.dotted",
                                           active: unlockStore.defaultMode == "pattern",
                                           enabled: unlockStore.patternEnabled) {
                                unlockStore.updatePrefs(defaultMode: "pattern")
                            }
                            modeChoiceChip("PIN 密码", icon: "circle.grid.3x3.fill",
                                           active: unlockStore.defaultMode == "pin",
                                           enabled: unlockStore.pinEnabled) {
                                unlockStore.updatePrefs(defaultMode: "pin")
                            }
                        }
                    }

                    // One-handed bias picker (inner screen)
                    HStack {
                        Text("内屏单手偏置")
                            .font(.system(size: 12, weight: .medium))
                            .foregroundStyle(.white.opacity(0.92))
                        Spacer()
                        HStack(spacing: 4) {
                            handChoiceChip("偏左", icon: "arrow.left.to.line", key: "left")
                            handChoiceChip("居中", icon: "align.horizontal.center.fill", key: "center")
                            handChoiceChip("偏右", icon: "arrow.right.to.line", key: "right")
                        }
                    }

                    // Hide pattern trail toggle
                    HStack {
                        Text("手势隐私模式（隐藏连线轨迹）")
                            .font(.system(size: 12, weight: .medium))
                            .foregroundStyle(.white.opacity(0.92))
                        Spacer()
                        Toggle("", isOn: Binding(
                            get: { unlockStore.hidePattern },
                            set: { unlockStore.updatePrefs(hidePattern: $0) }
                        ))
                        .labelsHidden()
                        .toggleStyle(.switch)
                        .controlSize(.mini)
                    }

                    // Lockout status indicator if non-zero
                    if unlockStore.failCount > 0 || unlockStore.forceNativePassword {
                        HStack(spacing: 6) {
                            Image(systemName: "exclamationmark.triangle.fill")
                                .font(.system(size: 11))
                                .foregroundStyle(.orange)
                            Text(unlockStore.forceNativePassword
                                 ? "已锁定：需使用系统密码解锁"
                                 : "累计错误 \(unlockStore.failCount) 次")
                                .font(.system(size: 11, weight: .medium))
                                .foregroundStyle(.white.opacity(0.88))
                            Spacer()
                        }
                    }

                    // Action buttons: Record Pattern / Set PIN / Sync Password
                    HStack(spacing: 6) {
                        actionPill(icon: "point.3.connected.trianglepath.dotted",
                                   label: unlockStore.patternEnabled ? "修改手势" : "录制手势") {
                            editor = (editor == .pattern) ? .none : .pattern
                            macosPassword = ""
                            recordedPattern = []
                            localMsg = ""
                        }
                        actionPill(icon: "circle.grid.3x3.fill",
                                   label: unlockStore.pinEnabled ? "修改 PIN" : "设置 PIN") {
                            editor = (editor == .pin) ? .none : .pin
                            macosPassword = ""
                            newPin = ""
                            localMsg = ""
                        }
                        actionPill(icon: "arrow.triangle.2.circlepath", label: "同步密码") {
                            editor = (editor == .syncPassword) ? .none : .syncPassword
                            macosPassword = ""
                            newPin = ""
                            localMsg = ""
                        }
                    }

                    // Inline editor drawer
                    if editor != .none {
                        editorDrawer
                    }

                    if !unlockStore.feedbackText.isEmpty && editor == .none {
                        HStack(spacing: 5) {
                            Image(systemName: unlockStore.feedbackIsError ? "xmark.circle.fill" : "checkmark.circle.fill")
                                .font(.system(size: 11))
                                .foregroundStyle(unlockStore.feedbackIsError ? .red : .green)
                            Text(unlockStore.feedbackText)
                                .font(.system(size: 11, weight: .medium))
                                .foregroundStyle(.white.opacity(0.90))
                        }
                    }
                }
                .padding(.horizontal, 12)
                .padding(.vertical, 10)
            }
        }
        .background(Color(white: 0.14, opacity: 0.88), in: RoundedRectangle(cornerRadius: 20, style: .continuous))
        .glassEffect(.clear.tint(kUnlockGlassTint), in: RoundedRectangle(cornerRadius: 20, style: .continuous))
        .environment(\.colorScheme, .dark)
        .onAppear {
            unlockStore.refresh()
        }
    }

    @ViewBuilder
    private var editorDrawer: some View {
        VStack(alignment: .leading, spacing: 8) {
            Text(editorTitle)
                .font(.system(size: 11.5, weight: .semibold))
                .foregroundStyle(.white.opacity(0.92))

            SecureField("输入 \(unlockStore.username) 系统登录密码校验", text: $macosPassword)
                .textFieldStyle(.plain)
                .font(.system(size: 12))
                .foregroundStyle(.white)
                .padding(.horizontal, 10)
                .padding(.vertical, 6)
                .background(Color.white.opacity(0.14), in: RoundedRectangle(cornerRadius: 8))

            if editor == .pin || editor == .syncPassword {
                SecureField("输入 4–8 位数字 PIN", text: $newPin)
                    .textFieldStyle(.plain)
                    .font(.system(size: 12))
                    .foregroundStyle(.white)
                    .padding(.horizontal, 10)
                    .padding(.vertical, 6)
                    .background(Color.white.opacity(0.14), in: RoundedRectangle(cornerRadius: 8))
            }

            if editor == .pattern {
                HStack {
                    Spacer()
                    OPDMiniPatternRecorder(recordedNodes: $recordedPattern)
                    Spacer()
                }
                Text(recordedPattern.count >= 4 ? "已录制 \(recordedPattern.count) 个节点：\(recordedPattern.map(String.init).joined(separator: "-"))" : "请在上方九宫格拖动连接至少 4 个节点")
                    .font(.system(size: 10.5))
                    .foregroundStyle(.white.opacity(0.78))
            }

            if !localMsg.isEmpty {
                Text(localMsg)
                    .font(.system(size: 10.5, weight: .medium))
                    .foregroundStyle(localErr ? Color.red.opacity(0.95) : Color.green)
            }

            HStack(spacing: 8) {
                Button("取消") {
                    editor = .none
                    macosPassword = ""
                    newPin = ""
                    recordedPattern = []
                }
                .buttonStyle(.plain)
                .font(.system(size: 11, weight: .medium))
                .foregroundStyle(.white.opacity(0.82))
                .padding(.horizontal, 10)
                .padding(.vertical, 5)
                .background(Color.white.opacity(0.14), in: Capsule())

                Spacer()

                Button(unlockStore.busy ? "校验中..." : "确认保存") {
                    commitEditor()
                }
                .buttonStyle(.plain)
                .disabled(unlockStore.busy)
                .font(.system(size: 11, weight: .semibold))
                .foregroundStyle(kUnlockBlue)
                .padding(.horizontal, 12)
                .padding(.vertical, 5)
                .background(Color.white, in: Capsule())
            }
        }
        .padding(10)
        .background(Color.black.opacity(0.28), in: RoundedRectangle(cornerRadius: 14, style: .continuous))
    }

    private var editorTitle: String {
        switch editor {
        case .pin:          return "设置 / 修改数字 PIN（4–8 位）"
        case .pattern:      return "录制 3×3 九宫格解锁手势"
        case .enableAuth:   return "校验系统密码以启用触控锁屏"
        case .syncPassword: return "系统改密后重新加密同步 Vault"
        case .none:         return ""
        }
    }

    private func commitEditor() {
        localMsg = ""
        localErr = false
        guard !macosPassword.isEmpty else {
            localErr = true; localMsg = "请先输入当前系统登录密码"; return
        }
        let pw = macosPassword
        switch editor {
        case .pin, .syncPassword:
            let digits = newPin.filter(\.isNumber)
            guard digits.count >= 4 && digits.count <= 8 && digits == newPin else {
                localErr = true; localMsg = "PIN 需为 4–8 位纯数字"; return
            }
            unlockStore.savePin(pin: digits, password: pw, autoEnable: !unlockStore.authdbEnabled) { ok, msg in
                if ok { editor = .none; macosPassword = ""; newPin = "" }
                else { localErr = true; localMsg = msg }
            }
        case .pattern:
            guard recordedPattern.count >= 4 else {
                localErr = true; localMsg = "手势至少需连接 4 个节点"; return
            }
            unlockStore.savePattern(nodes: recordedPattern, password: pw, autoEnable: !unlockStore.authdbEnabled) { ok, msg in
                if ok { editor = .none; macosPassword = ""; recordedPattern = [] }
                else { localErr = true; localMsg = msg }
            }
        case .enableAuth:
            unlockStore.enableUnlock(password: pw) { ok, msg in
                if ok { editor = .none; macosPassword = "" }
                else { localErr = true; localMsg = msg }
            }
        case .none:
            break
        }
    }

    @ViewBuilder
    private func modeChoiceChip(_ title: String, icon: String, active: Bool, enabled: Bool, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            HStack(spacing: 3) {
                Image(systemName: icon).font(.system(size: 9.5, weight: .semibold))
                Text(title).font(.system(size: 10.5, weight: .semibold))
            }
            .foregroundStyle(active ? kUnlockBlue : .white.opacity(enabled ? 0.90 : 0.40))
            .padding(.horizontal, 8)
            .padding(.vertical, 4)
            .background(active ? Color.white : Color.white.opacity(0.16), in: Capsule())
        }
        .buttonStyle(.plain)
        .disabled(!enabled)
    }

    @ViewBuilder
    private func handChoiceChip(_ title: String, icon: String, key: String) -> some View {
        let on = (unlockStore.handedness == key)
        Button {
            unlockStore.updatePrefs(handedness: key)
        } label: {
            HStack(spacing: 3) {
                Image(systemName: icon).font(.system(size: 9, weight: .semibold))
                Text(title).font(.system(size: 10.5, weight: .semibold))
            }
            .foregroundStyle(on ? kUnlockBlue : .white.opacity(0.88))
            .padding(.horizontal, 8)
            .padding(.vertical, 4)
            .background(on ? Color.white : Color.white.opacity(0.16), in: Capsule())
        }
        .buttonStyle(.plain)
    }

    @ViewBuilder
    private func actionPill(icon: String, label: String, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            HStack(spacing: 4) {
                Image(systemName: icon).font(.system(size: 10.5, weight: .semibold))
                Text(label).font(.system(size: 11, weight: .semibold))
            }
            .foregroundStyle(.white)
            .padding(.horizontal, 8)
            .padding(.vertical, 6)
            .frame(maxWidth: .infinity)
            .background(Color.white.opacity(0.16), in: Capsule())
        }
        .buttonStyle(.plain)
    }
}
