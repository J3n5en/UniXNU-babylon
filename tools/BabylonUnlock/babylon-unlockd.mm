// SPDX-License-Identifier: BSD-2-Clause-Patent
// babylon-unlockd — Root LaunchDaemon for Xiaomi MIX Fold 3 (babylon) PIN & 3x3 Pattern Unlock.
// Owns 0600 root:wheel vault.json + lockout.json, optional root HID kDevControl (0x27c6:0x9969)
// trackpad<->touch lockscreen guard, and Unix domain socket IPC (/var/run/org.unixnu.babylonunlock.sock)
// with strict LOCAL_PEERPID / proc_pidpath / LOCAL_PEERCRED peer verification.
//
// SAFETY REDLINE: NEVER touches /Library/Preferences/com.apple.windowserver.displays.plist!

#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <ImageIO/ImageIO.h>
#import <os/log.h>
#include <fcntl.h>
#include <libproc.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/ucred.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <ctime>
#include <mutex>
#include <string>
#include <thread>

#include "BabylonUnlockCore.h"
#include "BabylonUnlockSystem.h"

using namespace opd_unlock;
using namespace babylon_unlock_sys;

namespace {

std::mutex gStateMutex;
std::mutex gFpMutex;
std::condition_variable gFpCv;
std::mutex gAuthDbCacheMutex;
bool gAuthDbCacheValid = false;
bool gCachedAuthDbEnabled = false;
bool gCachedAdminFpEnabled = false;
std::atomic<bool> gUnlockUiActive{false};
std::atomic<uint64_t> gUnlockUiSeq{0};
static constexpr const char *kBackdropCachePath = "/Library/Caches/org.unixnu.babylonunlock.backdrop.jpg";

void getAuthDbFlagsCached(bool &outAuthDb, bool &outAdminFp, bool forceRefresh = false) {
    {
        std::lock_guard<std::mutex> lk(gAuthDbCacheMutex);
        if (gAuthDbCacheValid && !forceRefresh) {
            outAuthDb = gCachedAuthDbEnabled;
            outAdminFp = gCachedAdminFpEnabled;
            return;
        }
    }
    const bool a = isAuthDbEnabled();
    const bool f = isAdminFpEnabled();
    {
        std::lock_guard<std::mutex> lk(gAuthDbCacheMutex);
        gCachedAuthDbEnabled = a;
        gCachedAdminFpEnabled = f;
        gAuthDbCacheValid = true;
    }
    outAuthDb = a;
    outAdminFp = f;
}

void invalidateAuthDbCache() {
    std::lock_guard<std::mutex> lk(gAuthDbCacheMutex);
    gAuthDbCacheValid = false;
}

void prewarmBackdropCacheAsync() {
    std::thread([] {
        @autoreleasepool {
            struct stat st = {};
            if (stat(kBackdropCachePath, &st) == 0 && st.st_size > 4096) {
                return;
            }
            NSArray<NSString *> *candidates = @[
                @"/System/Library/Desktop Pictures/.wallpapers/Sonoma Horizon/Sonoma Horizon.heic",
                @"/System/Library/Desktop Pictures/Sonoma.heic",
                @"/System/Library/Desktop Pictures/Sequoia.heic",
                @"/System/Library/Desktop Pictures/Mac Blue.heic",
                @"/System/Library/Desktop Pictures/Radial Sky Blue.heic",
            ];
            for (NSString *path in candidates) {
                NSURL *url = [NSURL fileURLWithPath:path];
                CGImageSourceRef src = CGImageSourceCreateWithURL((__bridge CFURLRef)url, NULL);
                if (!src) continue;
                NSDictionary *opts = @{
                    (__bridge NSString *)kCGImageSourceCreateThumbnailFromImageAlways: @YES,
                    (__bridge NSString *)kCGImageSourceCreateThumbnailWithTransform: @YES,
                    (__bridge NSString *)kCGImageSourceThumbnailMaxPixelSize: @1080,
                };
                CGImageRef cg = CGImageSourceCreateThumbnailAtIndex(src, 0, (__bridge CFDictionaryRef)opts);
                CFRelease(src);
                if (!cg) continue;
                NSString *tmpPath = [NSString stringWithFormat:@"%s.tmp.%d", kBackdropCachePath, getpid()];
                NSURL *tmpUrl = [NSURL fileURLWithPath:tmpPath];
                CGImageDestinationRef dst = CGImageDestinationCreateWithURL((__bridge CFURLRef)tmpUrl, CFSTR("public.jpeg"), 1, NULL);
                if (dst) {
                    NSDictionary *dstOpts = @{
                        (__bridge NSString *)kCGImageDestinationLossyCompressionQuality: @0.82
                    };
                    CGImageDestinationAddImage(dst, cg, (__bridge CFDictionaryRef)dstOpts);
                    bool ok = CGImageDestinationFinalize(dst);
                    CFRelease(dst);
                    if (ok) {
                        chmod(tmpPath.UTF8String, 0644);
                        rename(tmpPath.UTF8String, kBackdropCachePath);
                        os_log(OS_LOG_DEFAULT, "[babylon-unlockd] prewarmed 1080px backdrop cache at %{public}s", kBackdropCachePath);
                    } else {
                        unlink(tmpPath.UTF8String);
                    }
                }
                CGImageRelease(cg);
                break;
            }
        }
    }).detach();
}
struct ActiveFpState {
    pid_t pid       = -1;
    bool  cancelled = false;
};
ActiveFpState gActiveFp;
HidTouchModeGuard gHidGuard;
volatile sig_atomic_t gRunning = 1;

void onSignal(int) {
    gRunning = 0;
}

int64_t monotonicNowMs() {
    struct timespec ts = {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000LL + static_cast<int64_t>(ts.tv_nsec) / 1000000LL;
}

void cancelActiveFingerprint(bool waitReaped) {
    std::unique_lock<std::mutex> lk(gFpMutex);
    if (gActiveFp.pid > 0) {
        gActiveFp.cancelled = true;
        pid_t target = gActiveFp.pid;
        kill(target, SIGTERM);
        os_log(OS_LOG_DEFAULT, "[babylon-unlockd] cancelActiveFingerprint SIGTERM pid=%d", target);
        if (waitReaped) {
            gFpCv.wait_for(lk, std::chrono::milliseconds(700), [] { return gActiveFp.pid <= 0; });
            if (gActiveFp.pid == target && target > 0) {
                kill(target, SIGKILL);
                gFpCv.wait_for(lk, std::chrono::milliseconds(300), [] { return gActiveFp.pid <= 0; });
            }
        }
    }
}

struct PeerInfo {
    pid_t pid = -1;
    uid_t uid = 65534;
    std::string path;
    bool isRoot = false;
    bool isSecurityAgentHelper = false;
    bool isTrustedUi = false;
};

PeerInfo inspectPeer(int fd) {
    PeerInfo p;
    pid_t pid = -1;
    socklen_t plen = sizeof(pid);
    if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERPID, &pid, &plen) == 0) {
        p.pid = pid;
        char pathBuf[PROC_PIDPATHINFO_MAXSIZE] = {};
        if (proc_pidpath(pid, pathBuf, sizeof(pathBuf)) > 0) {
            p.path = pathBuf;
        }
    }
    struct xucred cred = {};
    socklen_t clen = sizeof(cred);
    if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERCRED, &cred, &clen) == 0 &&
        cred.cr_version == XUCRED_VERSION) {
        p.uid = cred.cr_uid;
    }
    p.isRoot = (p.uid == 0);
    if (p.path.find("/SecurityAgent.bundle/") != std::string::npos &&
        p.path.find("SecurityAgentHelper") != std::string::npos) {
        p.isSecurityAgentHelper = true;
    }
    if (p.isRoot || p.isSecurityAgentHelper ||
        p.path.find("/BabylonTouchControl.app/") != std::string::npos ||
        p.path.find("/babylon-unlock-ctl") != std::string::npos) {
        p.isTrustedUi = true;
    }
    return p;
}

std::string jsonBool(bool b) { return b ? "true" : "false"; }

std::string buildStatusJson() {
    VaultEnvelope env;
    bool vaultExists = (access(kVaultPath, F_OK) == 0);
    bool vaultOk = vaultExists && loadVault(env);
    bool vaultCorrupt = vaultExists && !vaultOk;
    LockoutState lst = loadLockout();
    LockoutDecision dec = evaluateLockout(lst, static_cast<int64_t>(std::time(nullptr)));

    const std::string targetUser = vaultOk ? env.username : kDefaultUsername;
    const bool fpKeyOk = isFpKeyPresent();
    const bool fpEn = vaultOk && env.fingerprintEnabled && env.fingerprintSlot.enabled && fpKeyOk;
    const bool fpDbOk = isFpDbEnrolled() && fpOwnerMatchesUsername(targetUser) && verifySecureFpCli();
    const bool fpAvail = fpEn && fpDbOk && dec.allowed && !dec.forceNativePassword;

    bool authDbEn = false, adminFpEn = false;
    getAuthDbFlagsCached(authDbEn, adminFpEn, false);

    std::string resp = "{";
    resp += "\"ok\":true";
    resp += ",\"authdbEnabled\":" + jsonBool(authDbEn);
    resp += ",\"adminFpEnabled\":" + jsonBool(adminFpEn);
    resp += ",\"autoLoginEnabled\":" + jsonBool(isAutoLoginEnabled());
    resp += ",\"devAutoLoginBootArg\":" + jsonBool(isDevAutoLoginBootArgEnabled());
    resp += ",\"bootAutoLoginDone\":" + jsonBool(hasBootAutoLoginMarker());
    resp += ",\"vaultPresent\":" + jsonBool(vaultOk);
    resp += ",\"vaultCorrupt\":" + jsonBool(vaultCorrupt);
    resp += ",\"username\":\"" + json_detail::escape(targetUser) + "\"";
    resp += ",\"pinEnabled\":" + jsonBool(vaultOk && env.pinSlot.enabled);
    resp += ",\"pinLength\":" + std::to_string(vaultOk && env.pinSlot.enabled ? env.pinSlot.pinLength : 6u);
    resp += ",\"patternEnabled\":" + jsonBool(vaultOk && env.patternSlot.enabled);
    resp += ",\"fingerprintEnabled\":" + jsonBool(fpEn);
    resp += ",\"fingerprintDbEnrolled\":" + jsonBool(fpDbOk);
    resp += ",\"fingerprintAvailable\":" + jsonBool(fpAvail);
    resp += ",\"defaultMode\":\"" + json_detail::escape(vaultOk ? env.defaultMode : "pattern") + "\"";
    resp += ",\"handedness\":\"" + json_detail::escape(vaultOk ? env.handedness : "center") + "\"";
    resp += ",\"hidePattern\":" + jsonBool(vaultOk && env.hidePattern);
    resp += ",\"failCount\":" + std::to_string(dec.failCount);
    resp += ",\"cooldownRemaining\":" + std::to_string(dec.cooldownRemaining);
    resp += ",\"triesUntilNextLock\":" + std::to_string(dec.triesUntilNextLock);
    resp += ",\"forceNativePassword\":" + jsonBool(dec.forceNativePassword);
    resp += "}";
    return resp;
}

std::string errJson(const std::string &code, const std::string &detail = "") {
    std::string r = "{\"ok\":false,\"error\":\"" + json_detail::escape(code) + "\"";
    if (!detail.empty()) r += ",\"detail\":\"" + json_detail::escape(detail) + "\"";
    r += "}";
    return r;
}

bool clientSocketDisconnected(int fd) {
    struct pollfd pfd = { fd, POLLIN | POLLHUP | POLLERR, 0 };
    if (poll(&pfd, 1, 0) > 0) {
        if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) return true;
        if (pfd.revents & POLLIN) {
            char tmp = 0;
            ssize_t r = recv(fd, &tmp, 1, MSG_PEEK | MSG_DONTWAIT);
            if (r == 0) return true;
        }
    }
    return false;
}

std::string handleFpIdentify(const std::string &req, const PeerInfo &peer, int clientFd) {
    if (!peer.isSecurityAgentHelper) {
        return errJson("unauthorized");
    }

    uint64_t timeoutMs = 6000;
    (void)json_detail::findJsonU64(req, "timeoutMs", timeoutMs);
    if (timeoutMs < 2000) timeoutMs = 2000;
    if (timeoutMs > 10000) timeoutMs = 10000;

    uint64_t sessionFails = 0;
    (void)json_detail::findJsonU64(req, "sessionFails", sessionFails);

    std::string scope = "lockscreen";
    (void)json_detail::findJsonString(req, "scope", scope);

    auto evaluateScopedPolicy = [&](const VaultEnvelope &env, bool vaultOk, const LockoutDecision &ldec) -> FingerprintPolicyDecision {
        FingerprintPolicyInput pin;
        pin.vaultFingerprintEnabled = vaultOk && env.fingerprintEnabled;
        pin.fpSlotPresent = vaultOk && env.fingerprintSlot.enabled;
        pin.fpKeyPresent = isFpKeyPresent();
        pin.fpDbEnrolled = isFpDbEnrolled() && verifySecureFpCli();
        pin.ownerUidMatches = vaultOk && fpOwnerMatchesUsername(env.username);
        pin.isSecurityAgentHelper = peer.isSecurityAgentHelper;
        pin.fpSessionFails = static_cast<uint32_t>(std::min<uint64_t>(sessionFails, 100));
        pin.lockout = ldec;

        if (scope == "admin" || scope == "session_owner") {
            AdminAuthPolicyInput ain;
            ain.scope = (scope == "session_owner") ? AdminAuthScope::SessionOwner : AdminAuthScope::AdminGroup;
            ain.isSecurityAgentHelper = peer.isSecurityAgentHelper;
            ain.isFingerprintPath = true;
            ain.userIsAdmin = vaultOk && isUserInAdminGroup(env.username);
            std::string consoleOwner;
            ain.userIsSessionOwner = vaultOk && getConsoleSessionOwner(consoleOwner) && (consoleOwner == env.username);
            ain.fpPolicy = pin;
            AdminAuthPolicyDecision ad = evaluateAdminAuthPolicy(ain);
            return { ad.allowed, ad.reason };
        }
        return evaluateFingerprintUnlockPolicy(pin);
    };

    // 1. Pre-flight policy check under gStateMutex (released immediately before spawning child!)
    {
        std::lock_guard<std::mutex> lock(gStateMutex);
        const int64_t now = static_cast<int64_t>(std::time(nullptr));
        VaultEnvelope env;
        bool vaultOk = loadVault(env);
        LockoutState lst = loadLockout();
        LockoutDecision ldec = evaluateLockout(lst, now);

        FingerprintPolicyDecision pdec = evaluateScopedPolicy(env, vaultOk, ldec);
        if (!pdec.allowed) {
            std::string r = "{\"ok\":false,\"status\":\"blocked\",\"reason\":\"";
            r += json_detail::escape(pdec.reason);
            r += "\",\"cooldownRemaining\":" + std::to_string(ldec.cooldownRemaining);
            r += ",\"forceNativePassword\":" + jsonBool(ldec.forceNativePassword) + "}";
            return r;
        }
    }

    // 2. Ensure no stale identify child is holding the hardware lock
    cancelActiveFingerprint(true);

    int pipefd[2] = { -1, -1 };
    if (pipe(pipefd) != 0) {
        return "{\"ok\":false,\"status\":\"error\",\"detail\":\"pipe_failed\"}";
    }
    int flags = fcntl(pipefd[0], F_GETFL, 0);
    if (flags >= 0) fcntl(pipefd[0], F_SETFL, flags | O_NONBLOCK);
    fcntl(pipefd[0], F_SETFD, FD_CLOEXEC);
    fcntl(pipefd[1], F_SETFD, FD_CLOEXEC);

    std::string timeoutArg = std::to_string(timeoutMs);
    char *argv[] = {
        const_cast<char *>(kFpCliPath),
        const_cast<char *>("identify"),
        const_cast<char *>(timeoutArg.c_str()),
        nullptr
    };
    char *envp[] = {
        const_cast<char *>("PATH=/usr/bin:/bin:/usr/sbin:/sbin"),
        nullptr
    };

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDERR_FILENO);
    posix_spawn_file_actions_addclose(&actions, pipefd[0]);
    posix_spawn_file_actions_addclose(&actions, pipefd[1]);

    pid_t pid = -1;
    int spawnRc = -1;
    {
        std::lock_guard<std::mutex> fpLock(gFpMutex);
        spawnRc = posix_spawn(&pid, kFpCliPath, &actions, nullptr, argv, envp);
        if (spawnRc == 0 && pid > 0) {
            gActiveFp.pid = pid;
            gActiveFp.cancelled = false;
        }
    }
    posix_spawn_file_actions_destroy(&actions);
    close(pipefd[1]);

    if (spawnRc != 0 || pid <= 0) {
        close(pipefd[0]);
        return "{\"ok\":false,\"status\":\"error\",\"detail\":\"spawn_failed\"}";
    }

    std::string output;
    auto drainPipe = [&]() {
        char buf[512];
        for (;;) {
            ssize_t n = read(pipefd[0], buf, sizeof(buf));
            if (n > 0) {
                if (output.size() < 4096) {
                    output.append(buf, static_cast<size_t>(n));
                }
            } else {
                break;
            }
        }
    };

    const int64_t startMs = monotonicNowMs();
    const int64_t deadlineMs = startMs + static_cast<int64_t>(timeoutMs) + 3000LL;
    bool sentTerm = false;
    bool sentKill = false;
    int64_t termSentMs = 0;
    int wstatus = 0;
    bool reaped = false;

    while (!reaped) {
        drainPipe();
        pid_t done = waitpid(pid, &wstatus, WNOHANG);
        if (done == pid) {
            reaped = true;
            break;
        }
        if (done < 0) {
            if (errno == EINTR) continue;
            reaped = true;
            break;
        }

        const int64_t nowMs = monotonicNowMs();
        bool wantCancel = !gRunning || (nowMs >= deadlineMs) || clientSocketDisconnected(clientFd);
        {
            std::lock_guard<std::mutex> fpLock(gFpMutex);
            if (gActiveFp.cancelled) wantCancel = true;
            else if (wantCancel) gActiveFp.cancelled = true;
        }

        if (wantCancel) {
            if (!sentTerm) {
                kill(pid, SIGTERM);
                sentTerm = true;
                termSentMs = nowMs;
            } else if (!sentKill && (nowMs - termSentMs) >= 250) {
                kill(pid, SIGKILL);
                sentKill = true;
            }
        }
        usleep(25000);
    }

    drainPipe();
    close(pipefd[0]);

    bool wasCancelled = false;
    {
        std::lock_guard<std::mutex> fpLock(gFpMutex);
        wasCancelled = gActiveFp.cancelled;
        if (gActiveFp.pid == pid) {
            gActiveFp.pid = -1;
            gActiveFp.cancelled = false;
        }
    }
    gFpCv.notify_all();

    if (wasCancelled) {
        return "{\"ok\":false,\"status\":\"cancelled\"}";
    }

    const bool matched = WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0 &&
                         output.find("MATCH!") != std::string::npos;
    if (matched) {
        std::lock_guard<std::mutex> lock(gStateMutex);
        const int64_t now = static_cast<int64_t>(std::time(nullptr));
        VaultEnvelope env;
        bool vaultOk = loadVault(env);
        LockoutState lst = loadLockout();
        LockoutDecision ldec = evaluateLockout(lst, now);

        FingerprintPolicyDecision pdec = evaluateScopedPolicy(env, vaultOk, ldec);
        if (!pdec.allowed) {
            return std::string("{\"ok\":false,\"status\":\"blocked\",\"reason\":\"") +
                   json_detail::escape(pdec.reason) + "\"}";
        }

        std::string hwUuid = getHardwareUuid();
        uint8_t fpKey[kKeyLen];
        if (hwUuid.empty() || !readFpKeyFile(fpKey)) {
            secureZero(fpKey, sizeof(fpKey));
            return "{\"ok\":false,\"status\":\"blocked\",\"reason\":\"slot_missing\"}";
        }
        std::string plainPass;
        bool decOk = decryptFingerprintSlot(env.fingerprintSlot, fpKey, env.username, hwUuid, env.version, plainPass);
        secureZero(fpKey, sizeof(fpKey));
        if (!decOk) {
            secureZeroString(plainPass);
            return "{\"ok\":false,\"status\":\"blocked\",\"reason\":\"slot_corrupt\"}";
        }
        if (!verifyMacOSPassword(env.username, plainPass)) {
            secureZeroString(plainPass);
            os_log(OS_LOG_DEFAULT, "[babylon-unlockd] Fingerprint matched but macOS password changed!");
            return "{\"ok\":false,\"status\":\"password_changed\",\"forceNativePassword\":true}";
        }
        recordSuccessfulAuth(lst, now);
        saveLockout(lst);
        os_log(OS_LOG_DEFAULT, "[babylon-unlockd] fp_identify MATCH OK for user=%{public}s", env.username.c_str());

        std::string resp = "{\"ok\":true,\"status\":\"matched\",\"username\":\"" +
                           json_detail::escape(env.username) +
                           "\",\"password\":\"" + json_detail::escape(plainPass) + "\"}";
        secureZeroString(plainPass);
        return resp;
    }

    if (output.find("NO MATCH") != std::string::npos) {
        os_log(OS_LOG_DEFAULT, "[babylon-unlockd] fp_identify NO MATCH");
        return "{\"ok\":false,\"status\":\"no_match\"}";
    }
    if (output.find("No finger captured") != std::string::npos) {
        return "{\"ok\":false,\"status\":\"timeout\"}";
    }
    if (output.find("busy") != std::string::npos || output.find("operation lock") != std::string::npos) {
        return "{\"ok\":false,\"status\":\"busy\"}";
    }
    return "{\"ok\":false,\"status\":\"error\"}";
}

std::string handleRequest(const std::string &req, const PeerInfo &peer) {
    std::string cmd;
    if (!json_detail::findJsonString(req, "cmd", cmd)) {
        return errJson("bad_request", "missing cmd");
    }

    std::lock_guard<std::mutex> lock(gStateMutex);
    const int64_t now = static_cast<int64_t>(std::time(nullptr));

    if (cmd == "status") {
        return buildStatusJson();
    }

    if (cmd == "try_boot_autologin") {
        if (!peer.isSecurityAgentHelper) {
            return errJson("unauthorized");
        }
        const bool bootArgOn = isDevAutoLoginBootArgEnabled();
        const bool autoLoginOn = isAutoLoginEnabled();
        const bool markerDone = hasBootAutoLoginMarker();
        if (!shouldAllowColdBootAutoLogin(bootArgOn, autoLoginOn, markerDone, peer.isSecurityAgentHelper)) {
            const char *why = !bootArgOn ? "boot_arg_disabled"
                            : !autoLoginOn ? "autologin_disabled"
                            : "already_used_this_boot";
            os_log(OS_LOG_DEFAULT, "[babylon-unlockd] try_boot_autologin skipped: %{public}s", why);
            return errJson(why);
        }
        std::string user;
        if (!getAutoLoginUser(user)) {
            return errJson("autologin_user_missing");
        }
        std::string plainPass;
        if (!readKcPasswordFile(plainPass)) {
            return errJson("kcpassword_missing");
        }
        if (!verifyMacOSPassword(user, plainPass)) {
            secureZeroString(plainPass);
            return errJson("kcpassword_mismatch");
        }
        (void)markBootAutoLoginDone();
        LockoutState lst = loadLockout();
        recordSuccessfulAuth(lst, now);
        saveLockout(lst);
        os_log(OS_LOG_DEFAULT, "[babylon-unlockd] try_boot_autologin OK for user=%{public}s", user.c_str());

        std::string resp = "{\"ok\":true,\"username\":\"" + json_detail::escape(user) +
                           "\",\"password\":\"" + json_detail::escape(plainPass) + "\"}";
        secureZeroString(plainPass);
        return resp;
    }

    if (cmd == "touch_acquire") {
        if (!peer.isSecurityAgentHelper && !peer.isRoot) {
            return errJson("unauthorized");
        }
        gUnlockUiActive.store(false);
        uint32_t prev = gHidGuard.acquireDirectTouch();
        os_log(OS_LOG_DEFAULT, "[babylon-unlockd] touch_acquire prevMode=%u (pid=%d)", prev, peer.pid);
        return "{\"ok\":true,\"prevMode\":" + std::to_string(prev) + "}";
    }

    if (cmd == "touch_release") {
        if (!peer.isSecurityAgentHelper && !peer.isRoot) {
            return errJson("unauthorized");
        }
        gUnlockUiActive.store(false);
        cancelActiveFingerprint(true);
        uint32_t restored = gHidGuard.releaseDirectTouch();
        os_log(OS_LOG_DEFAULT, "[babylon-unlockd] touch_release restoredMode=%u (pid=%d)", restored, peer.pid);
        return "{\"ok\":true,\"restoredMode\":" + std::to_string(restored) + "}";
    }

    if (cmd == "ui_shown") {
        if (!peer.isSecurityAgentHelper && !peer.isRoot) {
            return errJson("unauthorized");
        }
        gUnlockUiActive.store(true);
        uint64_t seq = gUnlockUiSeq.fetch_add(1) + 1;
        return "{\"ok\":true,\"uiSeq\":" + std::to_string(seq) + "}";
    }

    if (cmd == "ui_state") {
        return "{\"ok\":true,\"uiActive\":" + jsonBool(gUnlockUiActive.load()) +
               ",\"uiSeq\":" + std::to_string(gUnlockUiSeq.load()) + "}";
    }

    if (cmd == "verify_pin" || cmd == "verify_pattern") {
        std::string rawSecret;
        if (!json_detail::findJsonString(req, "secret", rawSecret)) {
            return errJson("bad_request", "missing secret");
        }
        LockoutState lst = loadLockout();
        LockoutDecision pre = evaluateLockout(lst, now);
        if (!pre.allowed) {
            secureZeroString(rawSecret);
            std::string r = "{\"ok\":false,\"error\":\"locked_out\"";
            r += ",\"failCount\":" + std::to_string(pre.failCount);
            r += ",\"cooldownRemaining\":" + std::to_string(pre.cooldownRemaining);
            r += ",\"triesUntilNextLock\":" + std::to_string(pre.triesUntilNextLock);
            r += ",\"forceNativePassword\":" + jsonBool(pre.forceNativePassword) + "}";
            return r;
        }

        VaultEnvelope env;
        if (!loadVault(env)) {
            secureZeroString(rawSecret);
            return "{\"ok\":false,\"error\":\"vault_corrupt\",\"forceNativePassword\":true}";
        }
        std::string hwUuid = getHardwareUuid();
        if (hwUuid.empty()) {
            secureZeroString(rawSecret);
            return "{\"ok\":false,\"error\":\"hw_uuid_missing\",\"forceNativePassword\":true}";
        }

        std::string canonical;
        const VaultSlot *slot = nullptr;
        const char *slotName = nullptr;
        if (cmd == "verify_pin") {
            if (!normalizePin(rawSecret, canonical)) {
                secureZeroString(rawSecret);
                return errJson("invalid_pin_format");
            }
            slot = &env.pinSlot;
            slotName = "pin";
        } else {
            std::vector<uint8_t> rawNodes, normNodes;
            if (!parsePatternString(rawSecret, rawNodes) || !normalizePattern(rawNodes, normNodes)) {
                secureZeroString(rawSecret);
                return errJson("invalid_pattern_format");
            }
            canonical = patternToCanonicalString(normNodes);
            slot = &env.patternSlot;
            slotName = "pattern";
        }
        secureZeroString(rawSecret);

        std::string plainPass;
        bool decOk = decryptSlot(*slot, canonical, env.username, hwUuid, env.version, slotName, plainPass);
        secureZeroString(canonical);

        if (!decOk) {
            LockoutDecision after = recordFailedAttempt(lst, now);
            saveLockout(lst);
            os_log(OS_LOG_DEFAULT, "[babylon-unlockd] %{public}s failed (failCount=%u cooldown=%us forceNative=%d)",
                   cmd.c_str(), after.failCount, after.cooldownRemaining, (int)after.forceNativePassword);
            std::string r = "{\"ok\":false,\"error\":\"wrong_secret\"";
            r += ",\"failCount\":" + std::to_string(after.failCount);
            r += ",\"cooldownRemaining\":" + std::to_string(after.cooldownRemaining);
            r += ",\"triesUntilNextLock\":" + std::to_string(after.triesUntilNextLock);
            r += ",\"forceNativePassword\":" + jsonBool(after.forceNativePassword) + "}";
            return r;
        }

        if (!verifyMacOSPassword(env.username, plainPass)) {
            secureZeroString(plainPass);
            os_log(OS_LOG_DEFAULT, "[babylon-unlockd] Vault decrypted OK but macOS password has changed!");
            return "{\"ok\":false,\"error\":\"system_password_changed\",\"forceNativePassword\":true}";
        }

        std::string scope;
        if (json_detail::findJsonString(req, "scope", scope)) {
            if (scope == "admin" && !isUserInAdminGroup(env.username)) {
                secureZeroString(plainPass);
                return errJson("not_admin");
            }
            if (scope == "session_owner") {
                std::string owner;
                if (!getConsoleSessionOwner(owner) || owner != env.username) {
                    secureZeroString(plainPass);
                    return errJson("not_session_owner");
                }
            }
        }

        cancelActiveFingerprint(true);
        recordSuccessfulAuth(lst, now);
        saveLockout(lst);
        os_log(OS_LOG_DEFAULT, "[babylon-unlockd] %{public}s OK for user=%{public}s (peer=%{public}s)",
               cmd.c_str(), env.username.c_str(), peer.isSecurityAgentHelper ? "SecurityAgentHelper" : (peer.isRoot ? "root" : "user"));

        std::string resp = "{\"ok\":true,\"username\":\"" + json_detail::escape(env.username) + "\"";
        // ONLY release decrypted password to verified SecurityAgentHelper-arm64
        if (peer.isSecurityAgentHelper) {
            resp += ",\"password\":\"" + json_detail::escape(plainPass) + "\"";
        }
        resp += "}";
        secureZeroString(plainPass);
        return resp;
    }

    if (cmd == "verify_native") {
        std::string user, pass;
        if (!json_detail::findJsonString(req, "username", user) ||
            !json_detail::findJsonString(req, "password", pass)) {
            secureZeroString(pass);
            return errJson("bad_request");
        }
        bool ok = verifyMacOSPassword(user, pass);
        secureZeroString(pass);
        if (ok) {
            cancelActiveFingerprint(true);
            LockoutState lst = loadLockout();
            recordSuccessfulAuth(lst, now);
            saveLockout(lst);
            os_log(OS_LOG_DEFAULT, "[babylon-unlockd] verify_native OK for user=%{public}s; lockout cleared", user.c_str());
            return "{\"ok\":true}";
        }
        return errJson("wrong_password");
    }

    if (cmd == "verify_admin_password") {
        if (!peer.isSecurityAgentHelper && !peer.isRoot) {
            return errJson("unauthorized");
        }
        std::string user, pass, scope = "admin";
        if (!json_detail::findJsonString(req, "username", user) ||
            !json_detail::findJsonString(req, "password", pass) ||
            user.empty() || pass.empty()) {
            secureZeroString(pass);
            return errJson("bad_request");
        }
        (void)json_detail::findJsonString(req, "scope", scope);

        if (scope == "session_owner") {
            std::string owner;
            if (!getConsoleSessionOwner(owner) || owner != user) {
                secureZeroString(pass);
                return errJson("not_session_owner");
            }
        } else {
            if (!isUserInAdminGroup(user)) {
                secureZeroString(pass);
                return errJson("not_admin");
            }
        }

        bool ok = verifyMacOSPassword(user, pass);
        secureZeroString(pass);
        if (!ok) {
            return errJson("wrong_password");
        }
        cancelActiveFingerprint(true);
        VaultEnvelope env;
        if (loadVault(env) && env.username == user) {
            LockoutState lst = loadLockout();
            recordSuccessfulAuth(lst, now);
            saveLockout(lst);
        }
        os_log(OS_LOG_DEFAULT, "[babylon-unlockd] verify_admin_password OK user=%{public}s scope=%{public}s",
               user.c_str(), scope.c_str());
        return "{\"ok\":true,\"username\":\"" + json_detail::escape(user) + "\"}";
    }

    if (cmd == "setup_pin" || cmd == "setup_pattern") {
        std::string user, pass, secret;
        if (!json_detail::findJsonString(req, "username", user) ||
            !json_detail::findJsonString(req, "password", pass) ||
            !json_detail::findJsonString(req, "secret", secret)) {
            secureZeroString(pass);
            secureZeroString(secret);
            return errJson("bad_request");
        }
        if (!verifyMacOSPassword(user, pass)) {
            secureZeroString(pass);
            secureZeroString(secret);
            return errJson("invalid_macos_password");
        }
        std::string hwUuid = getHardwareUuid();
        if (hwUuid.empty()) {
            secureZeroString(pass);
            secureZeroString(secret);
            return errJson("hw_uuid_missing");
        }

        VaultEnvelope env;
        if (!loadVault(env)) {
            env = VaultEnvelope{};
        }
        env.username = user;

        uint8_t salt[kSaltLen], iv[kIvLen];
        if (!randomBytes(salt, sizeof(salt)) || !randomBytes(iv, sizeof(iv))) {
            secureZeroString(pass);
            secureZeroString(secret);
            return errJson("rng_failed");
        }

        bool encOk = false;
        if (cmd == "setup_pin") {
            std::string normPin;
            if (!normalizePin(secret, normPin)) {
                secureZeroString(pass);
                secureZeroString(secret);
                return errJson("invalid_pin_format");
            }
            encOk = encryptSlot(normPin, pass, user, hwUuid, "pin", salt, iv, kDefaultPbkdf2Iters, env.pinSlot);
            env.pinSlot.pinLength = static_cast<uint32_t>(normPin.size());
            if (!env.patternSlot.enabled) env.defaultMode = "pin";
            secureZeroString(normPin);
        } else {
            std::vector<uint8_t> rawNodes, normNodes;
            if (!parsePatternString(secret, rawNodes) || !normalizePattern(rawNodes, normNodes)) {
                secureZeroString(pass);
                secureZeroString(secret);
                return errJson("invalid_pattern_format");
            }
            std::string canonical = patternToCanonicalString(normNodes);
            encOk = encryptSlot(canonical, pass, user, hwUuid, "pattern", salt, iv, kDefaultPbkdf2Iters, env.patternSlot);
            if (!env.pinSlot.enabled) env.defaultMode = "pattern";
            secureZeroString(canonical);
        }
        // Keep fingerprint unlock slot in sync if already enabled (e.g. after macOS password sync)
        if (encOk && env.fingerprintEnabled) {
            if (!sealFingerprintSlotWithNewKey(env, pass, hwUuid)) {
                clearFingerprintSlot(env);
                wipeAndRemoveFpKeyFile();
                if (isAdminFpEnabled()) {
                    std::string adminErr;
                    (void)disableAdminFpAuthDb(adminErr);
                    invalidateAuthDbCache();
                }
            }
        }
        secureZeroString(pass);
        secureZeroString(secret);

        if (!encOk || !saveVault(env)) {
            return errJson("vault_save_failed");
        }
        LockoutState lst = loadLockout();
        recordSuccessfulAuth(lst, now);
        saveLockout(lst);
        os_log(OS_LOG_DEFAULT, "[babylon-unlockd] %{public}s saved for user=%{public}s", cmd.c_str(), user.c_str());
        return buildStatusJson();
    }

    if (cmd == "set_prefs") {
        VaultEnvelope env;
        if (!loadVault(env)) {
            return errJson("vault_missing");
        }
        std::string dm, hand;
        bool hp = false;
        if (json_detail::findJsonString(req, "defaultMode", dm)) {
            if ((dm == "pin" && env.pinSlot.enabled) || (dm == "pattern" && env.patternSlot.enabled)) {
                env.defaultMode = dm;
            }
        }
        if (json_detail::findJsonString(req, "handedness", hand)) {
            if (hand == "center" || hand == "left" || hand == "right") {
                env.handedness = hand;
            }
        }
        if (json_detail::findJsonBool(req, "hidePattern", hp)) {
            env.hidePattern = hp;
        }
        if (!saveVault(env)) return errJson("vault_save_failed");
        return buildStatusJson();
    }

    if (cmd == "enable_authdb") {
        if (!peer.isRoot) {
            std::string user, pass;
            if (!json_detail::findJsonString(req, "username", user) ||
                !json_detail::findJsonString(req, "password", pass) ||
                !verifyMacOSPassword(user, pass)) {
                secureZeroString(pass);
                return errJson("invalid_macos_password");
            }
            secureZeroString(pass);
        }
        std::string err;
        if (!enableAuthDb(err)) return errJson("enable_authdb_failed", err);
        invalidateAuthDbCache();
        os_log(OS_LOG_DEFAULT, "[babylon-unlockd] enable_authdb OK");
        return buildStatusJson();
    }

    if (cmd == "disable_authdb") {
        bool reAuto = false;
        (void)json_detail::findJsonBool(req, "reenableAutoLogin", reAuto);
        if (!peer.isRoot && !peer.isTrustedUi) {
            return errJson("unauthorized");
        }
        std::string err;
        if (!disableAuthDb(reAuto, err)) return errJson("disable_authdb_failed", err);
        invalidateAuthDbCache();
        os_log(OS_LOG_DEFAULT, "[babylon-unlockd] disable_authdb OK (autoLogin=%d)", (int)reAuto);
        return buildStatusJson();
    }

    if (cmd == "reset_lockout") {
        if (!peer.isRoot) {
            std::string user, pass;
            if (!json_detail::findJsonString(req, "username", user) ||
                !json_detail::findJsonString(req, "password", pass) ||
                !verifyMacOSPassword(user, pass)) {
                secureZeroString(pass);
                return errJson("invalid_macos_password");
            }
            secureZeroString(pass);
        }
        LockoutState lst;
        recordSuccessfulAuth(lst, now);
        saveLockout(lst);
        return buildStatusJson();
    }

    if (cmd == "enable_fingerprint") {
        if (!peer.isRoot && !peer.isTrustedUi) {
            return errJson("unauthorized");
        }
        VaultEnvelope env;
        if (!loadVault(env) || (!env.pinSlot.enabled && !env.patternSlot.enabled)) {
            return errJson("vault_missing", "Configure PIN or pattern first");
        }
        std::string user = env.username.empty() ? kDefaultUsername : env.username;
        std::string reqUser;
        if (json_detail::findJsonString(req, "username", reqUser) && !reqUser.empty()) {
            user = reqUser;
        }
        if (!isFpDbEnrolled() || !verifySecureFpCli()) {
            return errJson("fp_not_enrolled", "Enroll at least one fingerprint first");
        }
        if (!fpOwnerMatchesUsername(user)) {
            return errJson("fp_owner_mismatch", "Fingerprint database owner does not match account");
        }
        std::string hwUuid = getHardwareUuid();
        if (hwUuid.empty()) {
            return errJson("hw_uuid_missing");
        }

        // Authenticate caller via either macOS password, PIN, or pattern to seal fingerprint slot
        std::string plainPass, authPass, authPin, authPat;
        bool authOk = false;
        if (json_detail::findJsonString(req, "password", authPass) && !authPass.empty()) {
            if (verifyMacOSPassword(user, authPass)) {
                plainPass = std::move(authPass);
                authOk = true;
            }
            secureZeroString(authPass);
        } else if (json_detail::findJsonString(req, "pin", authPin) && !authPin.empty()) {
            std::string norm;
            if (normalizePin(authPin, norm) &&
                decryptSlot(env.pinSlot, norm, env.username, hwUuid, env.version, "pin", plainPass) &&
                verifyMacOSPassword(user, plainPass)) {
                authOk = true;
            }
            secureZeroString(norm);
            secureZeroString(authPin);
        } else if (json_detail::findJsonString(req, "pattern", authPat) && !authPat.empty()) {
            std::vector<uint8_t> rawNodes, normNodes;
            if (parsePatternString(authPat, rawNodes) && normalizePattern(rawNodes, normNodes)) {
                std::string canon = patternToCanonicalString(normNodes);
                if (decryptSlot(env.patternSlot, canon, env.username, hwUuid, env.version, "pattern", plainPass) &&
                    verifyMacOSPassword(user, plainPass)) {
                    authOk = true;
                }
                secureZeroString(canon);
            }
            secureZeroString(authPat);
        }

        if (!authOk || plainPass.empty()) {
            secureZeroString(plainPass);
            return errJson("invalid_macos_password");
        }

        env.username = user;
        bool sealed = sealFingerprintSlotWithNewKey(env, plainPass, hwUuid);
        secureZeroString(plainPass);
        if (!sealed || !saveVault(env)) {
            clearFingerprintSlot(env);
            wipeAndRemoveFpKeyFile();
            return errJson("fp_seal_failed");
        }
        os_log(OS_LOG_DEFAULT, "[babylon-unlockd] enable_fingerprint OK for user=%{public}s", user.c_str());
        return buildStatusJson();
    }

    if (cmd == "disable_fingerprint") {
        if (!peer.isRoot && !peer.isTrustedUi) {
            return errJson("unauthorized");
        }
        cancelActiveFingerprint(true);
        if (isAdminFpEnabled()) {
            std::string adminErr;
            (void)disableAdminFpAuthDb(adminErr);
        }
        VaultEnvelope env;
        if (loadVault(env)) {
            clearFingerprintSlot(env);
            (void)saveVault(env);
        }
        wipeAndRemoveFpKeyFile();
        os_log(OS_LOG_DEFAULT, "[babylon-unlockd] disable_fingerprint OK (slot & fp_key wiped)");
        return buildStatusJson();
    }

    if (cmd == "enable_admin_fp") {
        if (!peer.isRoot && !peer.isTrustedUi) {
            return errJson("unauthorized");
        }
        if (!peer.isRoot) {
            std::string user, pass;
            if (!json_detail::findJsonString(req, "username", user) ||
                !json_detail::findJsonString(req, "password", pass) ||
                !verifyMacOSPassword(user, pass)) {
                secureZeroString(pass);
                return errJson("invalid_macos_password");
            }
            secureZeroString(pass);
            if (!isUserInAdminGroup(user)) {
                return errJson("not_admin");
            }
        }
        std::string err;
        if (!enableAdminFpAuthDb(err)) {
            return errJson("enable_admin_fp_failed", err);
        }
        invalidateAuthDbCache();
        os_log(OS_LOG_DEFAULT, "[babylon-unlockd] enable_admin_fp OK (23 admin AuthorizationDB rights + 2 custom rules enabled)");
        return buildStatusJson();
    }

    if (cmd == "disable_admin_fp") {
        if (!peer.isRoot && !peer.isTrustedUi) {
            return errJson("unauthorized");
        }
        cancelActiveFingerprint(true);
        std::string err;
        if (!disableAdminFpAuthDb(err)) {
            return errJson("disable_admin_fp_failed", err);
        }
        invalidateAuthDbCache();
        os_log(OS_LOG_DEFAULT, "[babylon-unlockd] disable_admin_fp OK (23 admin AuthorizationDB rights restored + custom rules removed)");
        return buildStatusJson();
    }

    return errJson("unknown_cmd", cmd);
}

void handleClient(int cfd) {
    int one = 1;
    setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    struct timeval tv = { 5, 0 };
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    PeerInfo peer = inspectPeer(cfd);
    std::string req;
    char buf[4096];
    ssize_t n;
    while ((n = read(cfd, buf, sizeof(buf))) > 0) {
        req.append(buf, static_cast<size_t>(n));
        if (req.find('\n') != std::string::npos || req.size() > 16384) break;
    }
    secureZero(buf, sizeof(buf));

    std::string cmd;
    std::string resp;
    if (json_detail::findJsonString(req, "cmd", cmd) && cmd == "fp_identify") {
        struct timeval longTv = { 15, 0 };
        setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &longTv, sizeof(longTv));
        resp = handleFpIdentify(req, peer, cfd);
    } else if (cmd == "fp_cancel") {
        if (!peer.isSecurityAgentHelper && !peer.isRoot) {
            resp = errJson("unauthorized");
        } else {
            cancelActiveFingerprint(true);
            resp = "{\"ok\":true}";
        }
    } else {
        resp = handleRequest(req, peer);
    }
    secureZeroString(req);
    resp.push_back('\n');

    size_t off = 0;
    while (off < resp.size()) {
        ssize_t w = write(cfd, resp.data() + off, resp.size() - off);
        if (w <= 0) break;
        off += static_cast<size_t>(w);
    }
    secureZeroString(resp);
    close(cfd);
}

} // namespace

int main() {
    if (getuid() != 0) {
        fprintf(stderr, "babylon-unlockd must run as root\n");
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, onSignal);
    signal(SIGINT, onSignal);

    ensureBaseDir();

    unlink(kSockPath);
    int sfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sfd < 0) {
        perror("socket");
        return 1;
    }
    struct sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
    strlcpy(addr.sun_path, kSockPath, sizeof(addr.sun_path));
    if (bind(sfd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
        perror("bind");
        close(sfd);
        return 1;
    }
    chmod(kSockPath, 0666);
    if (listen(sfd, 16) != 0) {
        perror("listen");
        close(sfd);
        return 1;
    }

    os_log(OS_LOG_DEFAULT, "[babylon-unlockd] Listening on %{public}s (pid=%d)", kSockPath, getpid());

    // Warm AuthDB cache and 1080px JPEG backdrop cache in background so lockscreen UI has 0 ms stall.
    std::thread([] {
        bool a = false, f = false;
        getAuthDbFlagsCached(a, f, true);
    }).detach();
    prewarmBackdropCacheAsync();

    while (gRunning) {
        int cfd = accept(sfd, nullptr, nullptr);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        std::thread(handleClient, cfd).detach();
    }

    cancelActiveFingerprint(true);
    close(sfd);
    unlink(kSockPath);
    return 0;
}
