// SPDX-License-Identifier: BSD-2-Clause-Patent
// BabylonUnlockMechanism.mm — macOS 27.3 AuthorizationPlugin for Xiaomi MIX Fold 3 (babylon).
//
// Runs inside SecurityAgentHelper-arm64 (mechanism: BabylonUnlockPlugin:pin, replacing loginwindow:login).
//   - Communicates with root LaunchDaemon babylon-unlockd over /var/run/org.unixnu.babylonunlock.sock
//   - Optionally acquires direct touch mode via babylon-unlockd (when 0x27c6:0x9969 is present)
//   - Renders fullscreen Liquid Glass NSWindow adapting dynamically to BOTH inner (1080x958@2x)
//     and outer (540x1260@2x) displays without mutating display modes, rotation, or displays.plist!
//   - Injects kAuthorizationEnvironmentUsername + kAuthorizationEnvironmentPassword into
//     AuthorizationContext and immediately wipes buffers with secureZero().

#import <Cocoa/Cocoa.h>
#import <CoreGraphics/CoreGraphics.h>
#import <OpenDirectory/OpenDirectory.h>
#import <Security/AuthorizationPlugin.h>
#import <Security/AuthorizationTags.h>
#import <os/log.h>

#include <errno.h>
#include <grp.h>
#include <membership.h>
#include <pwd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/un.h>
#include <unistd.h>
#include <atomic>
#include <string>
#include <vector>

#include "BabylonUnlockCore.h"
#include "BabylonUnlockBridge.h"

using namespace opd_unlock;

namespace {

static constexpr const char *kDaemonSockPath = "/var/run/org.unixnu.babylonunlock.sock";
static constexpr const char *kDefaultUser    = "babylon";

void pluginLog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void pluginLog(const char *fmt, ...) {
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    os_log(OS_LOG_DEFAULT, "[BabylonUnlockPlugin] %{public}s", msg);
}

bool daemonRpcWithTimeout(const std::string &reqJson, std::string &respJson, int timeoutSec) {
    respJson.clear();
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return false;

    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    struct timeval tv = { timeoutSec, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
    strlcpy(addr.sun_path, kDaemonSockPath, sizeof(addr.sun_path));
    if (connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
        close(fd);
        return false;
    }

    std::string line = reqJson + "\n";
    size_t off = 0;
    while (off < line.size()) {
        ssize_t w = write(fd, line.data() + off, line.size() - off);
        if (w <= 0) {
            secureZeroString(line);
            close(fd);
            return false;
        }
        off += static_cast<size_t>(w);
    }
    secureZeroString(line);

    char buf[4096];
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        respJson.append(buf, static_cast<size_t>(n));
        if (respJson.find('\n') != std::string::npos || respJson.size() > 16384) break;
    }
    secureZero(buf, sizeof(buf));
    close(fd);
    return !respJson.empty();
}

bool daemonRpc(const std::string &reqJson, std::string &respJson) {
    return daemonRpcWithTimeout(reqJson, respJson, 4);
}

NSRect currentActiveDisplayFrame(void) {
    NSScreen *scr = [NSScreen mainScreen] ?: [[NSScreen screens] firstObject];
    if (scr && scr.frame.size.width > 1.0 && scr.frame.size.height > 1.0) {
        return scr.frame;
    }
    CGDirectDisplayID d = CGMainDisplayID();
    CGRect b = CGDisplayBounds(d);
    if (b.size.width > 1.0 && b.size.height > 1.0) {
        return NSMakeRect(b.origin.x, b.origin.y, b.size.width, b.size.height);
    }
    return NSMakeRect(0, 0, 1080, 958);
}

bool localConsoleOwner(std::string &outUser) {
    outUser.clear();
    struct stat st = {};
    if (stat("/dev/console", &st) != 0) return false;
    if (st.st_uid < 500 || st.st_uid >= 65534) return false;
    struct passwd *pw = getpwuid(st.st_uid);
    if (!pw || !pw->pw_name || !*pw->pw_name) return false;
    outUser = pw->pw_name;
    return true;
}

bool localIsAdminUser(const std::string &username) {
    if (username.empty()) return false;
    struct passwd *pw = getpwnam(username.c_str());
    if (!pw) return false;
    gid_t adminGid = 80;
    if (struct group *gr = getgrnam("admin")) adminGid = gr->gr_gid;
    uuid_t u = {}, g = {};
    if (mbr_uid_to_uuid(pw->pw_uid, u) == 0 && mbr_gid_to_uuid(adminGid, g) == 0) {
        int isMember = 0;
        if (mbr_check_membership(u, g, &isMember) == 0) return isMember != 0;
    }
    int ngroups = 64;
    int groups[64] = {};
    if (getgrouplist(username.c_str(), static_cast<int>(pw->pw_gid), groups, &ngroups) == 0) {
        for (int i = 0; i < ngroups; ++i) {
            if (static_cast<gid_t>(groups[i]) == adminGid) return true;
        }
    }
    return false;
}

// Local OpenDirectory fallback if babylon-unlockd is unreachable during an admin dialog
// so the user is NEVER locked out of system authorization!
bool localVerifyAdminPasswordFallback(const std::string &username,
                                      const std::string &password,
                                      bool isSessionOwner,
                                      std::string &outErrCode) {
    outErrCode.clear();
    if (username.empty() || password.empty()) {
        outErrCode = "wrong_password";
        return false;
    }
    if (isSessionOwner) {
        std::string owner;
        if (!localConsoleOwner(owner) || owner != username) {
            outErrCode = "not_session_owner";
            return false;
        }
    } else if (!localIsAdminUser(username)) {
        outErrCode = "not_admin";
        return false;
    }
    @autoreleasepool {
        NSError *err = nil;
        ODSession *session = [ODSession defaultSession];
        ODNode *node = [ODNode nodeWithSession:session type:kODNodeTypeLocalNodes error:&err];
        if (!node) { outErrCode = "wrong_password"; return false; }
        NSString *u = [NSString stringWithUTF8String:username.c_str()];
        NSString *p = [NSString stringWithUTF8String:password.c_str()];
        if (!u || !p) { outErrCode = "wrong_password"; return false; }
        ODRecord *rec = [node recordWithRecordType:kODRecordTypeUsers name:u attributes:nil error:&err];
        if (!rec || ![rec verifyPassword:p error:&err]) {
            outErrCode = "wrong_password";
            return false;
        }
        return true;
    }
}

} // namespace

@interface BabylonUnlockWindow : NSWindow
@end
@implementation BabylonUnlockWindow
- (BOOL)canBecomeKeyWindow { return YES; }
- (BOOL)canBecomeMainWindow { return YES; }
@end

// Ref-counted ObjC holder so delayed post-unlock teardown blocks can safely
// orderOut/close the window without ever referencing raw BabylonUnlockMechCtx*.
@interface BabylonWindowHolder : NSObject
@property (nonatomic, strong, nullable) BabylonUnlockWindow *window;
@property (nonatomic, strong, nullable) id screenObserver;
@property (nonatomic, strong, nullable) id sleepObserver;
@property (nonatomic, strong, nullable) id wakeObserver;
- (void)teardown;
@end

@implementation BabylonWindowHolder
- (void)teardown {
    BabylonUnlockWindow *win = nil;
    id obs = nil;
    id sleepObs = nil;
    id wakeObs = nil;
    @synchronized (self) {
        win = self.window;
        obs = self.screenObserver;
        sleepObs = self.sleepObserver;
        wakeObs = self.wakeObserver;
        self.window = nil;
        self.screenObserver = nil;
        self.sleepObserver = nil;
        self.wakeObserver = nil;
    }
    if (!win && !obs && !sleepObs && !wakeObs) return;

    void (^closeBlock)(void) = ^{
        if (obs) {
            [[NSNotificationCenter defaultCenter] removeObserver:obs];
        }
        NSNotificationCenter *wsCenter = [[NSWorkspace sharedWorkspace] notificationCenter];
        if (sleepObs) [wsCenter removeObserver:sleepObs];
        if (wakeObs) [wsCenter removeObserver:wakeObs];
        if (win) {
            win.contentView = nil;
            [win orderOut:nil];
            [win close];
        }
    };
    if ([NSThread isMainThread]) {
        closeBlock();
    } else {
        dispatch_async(dispatch_get_main_queue(), closeBlock);
    }
}
@end

@protocol BabylonUnlockProvider <NSObject>
@property (nonatomic, readonly) NSString *providerName;
- (void)startWithUnlockHandler:(void (^)(NSString *username, NSString *password))handler;
- (void)stop;
@end

struct BabylonUnlockPluginCtx {
    const AuthorizationCallbacks *callbacks;
};

struct BabylonUnlockMechCtx {
    BabylonUnlockPluginCtx *plugin;
    AuthorizationEngineRef engine;
    char mechId[64];
    BabylonWindowHolder * __strong windowHolder;
    dispatch_queue_t __strong fpQueue;
    dispatch_queue_t __strong finishQueue;
    BabylonUnlockFpStateCallback __strong fpStateObserver;
    std::atomic<bool> completed{false};
    std::atomic<bool> fpWanted{false};
    std::atomic<uint64_t> fpGen{0};
    std::atomic<uint32_t> fpSessionFails{0};
    std::string fpScope{"lockscreen"};
    bool isAdminDialog{false};
    bool fpConfiguredAvailable{false};
    bool touchAcquired{false};
    std::vector<id<BabylonUnlockProvider>> extraProviders;
};

static void notifyFpUi(BabylonUnlockMechCtx *m, NSString *state, NSString * _Nullable msg, uint32_t rem) {
    if (!m) return;
    BabylonUnlockFpStateCallback obs = m->fpStateObserver;
    if (!obs) return;
    if ([NSThread isMainThread]) {
        obs(state, msg, rem);
    } else {
        dispatch_async(dispatch_get_main_queue(), ^{
            obs(state, msg, rem);
        });
    }
}

static void stopFingerprintLoop(BabylonUnlockMechCtx *m, bool syncCancel) {
    if (!m) return;
    const bool wasWanted = m->fpWanted.exchange(false);
    m->fpGen.fetch_add(1);
    if (!wasWanted && !syncCancel) return;
    if (syncCancel) {
        std::string resp;
        (void)daemonRpcWithTimeout("{\"cmd\":\"fp_cancel\"}", resp, 2);
        if (m->fpQueue) {
            dispatch_sync(m->fpQueue, ^{});
        }
    } else {
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            std::string resp;
            (void)daemonRpcWithTimeout("{\"cmd\":\"fp_cancel\"}", resp, 2);
        });
    }
}

static void completeUnlock(BabylonUnlockMechCtx *m,
                           const std::string &username,
                           std::string &password,
                           const char *providerTag);

static void startFingerprintLoop(BabylonUnlockMechCtx *m) {
    if (!m || !m->fpConfiguredAvailable || m->completed.load()) return;
    if (m->fpSessionFails.load() >= kMaxFingerprintSessionFails) {
        notifyFpUi(m, @"locked_out", @"指纹失败次数过多，请使用手势 / PIN", 0);
        return;
    }
    if (m->fpWanted.exchange(true)) {
        return; // already listening
    }
    const uint64_t myGen = m->fpGen.fetch_add(1) + 1;
    const uint32_t rem0 = kMaxFingerprintSessionFails - m->fpSessionFails.load();
    notifyFpUi(m, @"listening", nil, rem0);

    dispatch_async(m->fpQueue, ^{
        int consecutiveErrors = 0;
        while (m->fpWanted.load() && m->fpGen.load() == myGen && !m->completed.load()) {
            const uint32_t curFails = m->fpSessionFails.load();
            std::string req = "{\"cmd\":\"fp_identify\",\"timeoutMs\":6000,\"sessionFails\":" +
                              std::to_string(curFails) + ",\"scope\":\"" +
                              json_detail::escape(m->fpScope) + "\"}";
            std::string resp;
            bool rpcOk = daemonRpcWithTimeout(req, resp, 15);
            if (!m->fpWanted.load() || m->fpGen.load() != myGen || m->completed.load()) {
                secureZeroString(resp);
                break;
            }
            if (!rpcOk) {
                if (++consecutiveErrors >= 3) {
                    m->fpWanted.store(false);
                    notifyFpUi(m, @"hidden", nil, 0);
                    break;
                }
                usleep(800000);
                continue;
            }
            consecutiveErrors = 0;

            bool ok = false;
            std::string status, reason, user, pass;
            (void)json_detail::findJsonBool(resp, "ok", ok);
            (void)json_detail::findJsonString(resp, "status", status);
            (void)json_detail::findJsonString(resp, "reason", reason);
            (void)json_detail::findJsonString(resp, "username", user);
            (void)json_detail::findJsonString(resp, "password", pass);
            secureZeroString(resp);

            if (ok && status == "matched" && !user.empty() && !pass.empty()) {
                m->fpWanted.store(false);
                notifyFpUi(m, @"matched", @"指纹已验证", kMaxFingerprintSessionFails);
                usleep(180000);
                std::string passMove = std::move(pass);
                dispatch_async(dispatch_get_main_queue(), ^{
                    std::string pLocal = passMove;
                    completeUnlock(m, user, pLocal, "fingerprint");
                });
                secureZeroString(passMove);
                break;
            }
            secureZeroString(pass);

            if (status == "cancelled") {
                break;
            }
            if (status == "timeout") {
                continue;
            }
            if (status == "no_match") {
                uint32_t fails = m->fpSessionFails.fetch_add(1) + 1;
                if (fails >= kMaxFingerprintSessionFails) {
                    m->fpWanted.store(false);
                    notifyFpUi(m, @"locked_out", @"指纹重试过多，请使用手势 / PIN 解锁", 0);
                    break;
                }
                uint32_t rem = kMaxFingerprintSessionFails - fails;
                NSString *msg = [NSString stringWithFormat:@"指纹不匹配，请重试（剩余 %u 次）", rem];
                notifyFpUi(m, @"no_match", msg, rem);
                usleep(400000);
                if (m->fpWanted.load() && m->fpGen.load() == myGen && !m->completed.load()) {
                    notifyFpUi(m, @"listening", nil, rem);
                }
                continue;
            }
            if (status == "password_changed") {
                m->fpWanted.store(false);
                notifyFpUi(m, @"password_changed", @"系统密码已更新，请使用系统密码登录", 0);
                break;
            }
            if (status == "blocked") {
                m->fpWanted.store(false);
                if (reason == "fp_max_fails") {
                    notifyFpUi(m, @"locked_out", @"指纹重试过多，请使用手势 / PIN 解锁", 0);
                } else {
                    notifyFpUi(m, @"hidden", nil, 0);
                }
                break;
            }
            if (status == "busy") {
                usleep(500000);
                continue;
            }
            usleep(1000000);
        }
    });
}

static void releaseTouchAsync(BabylonUnlockMechCtx *m) {
    if (!m || !m->touchAcquired) return;
    m->touchAcquired = false;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        std::string resp;
        daemonRpc("{\"cmd\":\"touch_release\"}", resp);
    });
}

static void teardownUnlockWindow(BabylonUnlockMechCtx *m) {
    if (!m) return;
    BabylonWindowHolder *holder = m->windowHolder;
    m->windowHolder = nil;
    if (holder) {
        [holder teardown];
    }
}

static void completeUnlock(BabylonUnlockMechCtx *m,
                           const std::string &username,
                           std::string &password,
                           const char *providerTag) {
    if (!m || m->completed.exchange(true)) {
        secureZeroString(password);
        return;
    }
    if (m->isAdminDialog) {
        std::string userCopy = username;
        std::string passCopy = std::move(password);
        secureZeroString(password);
        teardownUnlockWindow(m);
        dispatch_async(m->finishQueue, ^{
            stopFingerprintLoop(m, true);
            std::string pLocal = passCopy;
            AuthorizationValue uv = { userCopy.size() + 1, const_cast<char *>(userCopy.c_str()) };
            AuthorizationValue pv = { pLocal.size() + 1, const_cast<char *>(pLocal.c_str()) };
            OSStatus rcU = m->plugin->callbacks->SetContextValue(
                m->engine, kAuthorizationEnvironmentUsername, kAuthorizationContextFlagExtractable, &uv);
            OSStatus rcP = m->plugin->callbacks->SetContextValue(
                m->engine, kAuthorizationEnvironmentPassword, kAuthorizationContextFlagExtractable, &pv);
            secureZeroString(pLocal);
            pluginLog("AdminAuth ALLOWED via provider=%s user=%s setUserRc=%d setPassRc=%d",
                      providerTag, userCopy.c_str(), (int)rcU, (int)rcP);
            m->plugin->callbacks->SetResult(m->engine, kAuthorizationResultAllow);
        });
        secureZeroString(passCopy);
        return;
    }

    stopFingerprintLoop(m, false);

    for (auto &prov : m->extraProviders) {
        [prov stop];
    }
    m->extraProviders.clear();

    releaseTouchAsync(m);

    AuthorizationValue uv = { username.size() + 1, const_cast<char *>(username.c_str()) };
    AuthorizationValue pv = { password.size() + 1, const_cast<char *>(password.c_str()) };
    OSStatus rcU = m->plugin->callbacks->SetContextValue(
        m->engine, kAuthorizationEnvironmentUsername, kAuthorizationContextFlagExtractable, &uv);
    OSStatus rcP = m->plugin->callbacks->SetContextValue(
        m->engine, kAuthorizationEnvironmentPassword, kAuthorizationContextFlagExtractable, &pv);

    secureZeroString(password);

    // Retain ONLY the ObjC windowHolder (never raw `m`) and force teardown after a brief
    // 250ms handoff window so a lingering SecurityAgent process can NEVER leave an opaque
    // NSScreenSaverWindowLevel+10 black window covering the unlocked desktop.
    BabylonWindowHolder *holder = m->windowHolder;

    pluginLog("Unlock completed via provider=%s user=%s setUserRc=%d setPassRc=%d",
              providerTag, username.c_str(), (int)rcU, (int)rcP);
    m->plugin->callbacks->SetResult(m->engine, kAuthorizationResultAllow);

    if (holder) {
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(250 * NSEC_PER_MSEC)),
                       dispatch_get_main_queue(), ^{
            pluginLog("Post-unlock delayed teardown firing");
            [holder teardown];
        });
    }
}

static void cancelAdminAuth(BabylonUnlockMechCtx *m) {
    if (!m || m->completed.exchange(true)) return;
    teardownUnlockWindow(m);
    dispatch_async(m->finishQueue, ^{
        stopFingerprintLoop(m, true);
        pluginLog("AdminAuth CANCELED mech=%s", m->mechId);
        m->plugin->callbacks->SetResult(m->engine, kAuthorizationResultUserCanceled);
    });
}

static std::string readAuthStringValue(BabylonUnlockMechCtx *m, const char *key, bool isHint) {
    if (!m || !m->plugin || !m->plugin->callbacks || !key) return "";
    const AuthorizationValue *val = nullptr;
    AuthorizationContextFlags flags = 0;
    OSStatus st = isHint
        ? m->plugin->callbacks->GetHintValue(m->engine, key, &val)
        : m->plugin->callbacks->GetContextValue(m->engine, key, &flags, &val);
    if (st != errAuthorizationSuccess || !val || !val->data || val->length == 0) return "";
    size_t len = val->length;
    const char *bytes = static_cast<const char *>(val->data);
    while (len > 0 && bytes[len - 1] == '\0') --len;
    return std::string(bytes, len);
}

static NSString *adminErrorMessageForCode(const std::string &code) {
    if (code == "not_admin") return @"该账号不是系统管理员";
    if (code == "not_session_owner") return @"需要当前会话所有者账号验证";
    if (code == "locked_out") return @"错误次数过多，请改用系统密码授权";
    if (code == "system_password_changed") return @"系统密码已变更，请输入最新系统密码";
    if (code == "wrong_secret") return @"PIN 密码不正确";
    return @"用户名或密码不正确";
}

static OSStatus invokeAdminAuth(BabylonUnlockMechCtx *m, bool isSessionOwner) {
    m->isAdminDialog = true;
    m->fpScope = isSessionOwner ? "session_owner" : "admin";

    std::string prompt = readAuthStringValue(m, kAuthorizationEnvironmentPrompt, false);
    if (prompt.empty()) prompt = readAuthStringValue(m, kAuthorizationEnvironmentPrompt, true);
    std::string rightName = readAuthStringValue(m, "authorize-right", true);
    std::string clientName = readAuthStringValue(m, "client-name", true);
    std::string prefillUser = readAuthStringValue(m, kAuthorizationEnvironmentUsername, false);
    if (prefillUser.empty()) prefillUser = readAuthStringValue(m, kAuthorizationEnvironmentUsername, true);

    std::string statusResp;
    bool daemonOk = daemonRpcWithTimeout("{\"cmd\":\"status\"}", statusResp, 2);
    std::string vaultUser = kDefaultUser;
    bool pinEnabled = false;
    uint64_t pinLength = 6;
    bool fpAvail = false;
    bool forceNative = false;
    uint64_t cooldownRem = 0;
    if (daemonOk) {
        (void)json_detail::findJsonString(statusResp, "username", vaultUser);
        (void)json_detail::findJsonBool(statusResp, "pinEnabled", pinEnabled);
        (void)json_detail::findJsonU64(statusResp, "pinLength", pinLength);
        (void)json_detail::findJsonBool(statusResp, "fingerprintAvailable", fpAvail);
        (void)json_detail::findJsonBool(statusResp, "forceNativePassword", forceNative);
        (void)json_detail::findJsonU64(statusResp, "cooldownRemaining", cooldownRem);
    }

    std::string consoleUser;
    (void)localConsoleOwner(consoleUser);
    std::string defaultUser;
    if (isSessionOwner) {
        defaultUser = !consoleUser.empty() ? consoleUser : vaultUser;
    } else {
        defaultUser = !prefillUser.empty() ? prefillUser : (!vaultUser.empty() ? vaultUser : consoleUser);
        if (defaultUser.empty()) defaultUser = kDefaultUser;
    }

    // For fingerprint auto-listen: vault user must also satisfy scope requirement
    bool scopeEligibleForFp = false;
    if (fpAvail && !forceNative && cooldownRem == 0) {
        if (isSessionOwner) {
            scopeEligibleForFp = (!consoleUser.empty() && consoleUser == vaultUser);
        } else {
            scopeEligibleForFp = localIsAdminUser(vaultUser);
        }
    }
    m->fpConfiguredAvailable = scopeEligibleForFp;
    bool allowPinShortcut = daemonOk && pinEnabled && !forceNative && cooldownRem == 0 &&
                            (isSessionOwner ? (!consoleUser.empty() && consoleUser == vaultUser)
                                            : localIsAdminUser(vaultUser));

    std::string subtitleStr = formatAdminPromptSubtitle(prompt, rightName, clientName, isSessionOwner);
    NSString *nsTitle = isSessionOwner ? @"需要验证会话身份" : @"需要管理员授权";
    NSString *nsSubtitle = [NSString stringWithUTF8String:subtitleStr.c_str()] ?: @"请使用侧边指纹或管理员密码确认";
    NSString *nsDefaultUser = [NSString stringWithUTF8String:defaultUser.c_str()] ?: @"babylon";

    dispatch_async(dispatch_get_main_queue(), ^{
        auto onVerifyPassword = ^(NSString *username, NSString *password, BabylonAdminVerifyCallback done) {
            std::string uStr = (username && username.length > 0) ? [username UTF8String] : defaultUser;
            std::string pStr = password ? [password UTF8String] : "";
            std::string scopeStr = m->fpScope;
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                std::string req = "{\"cmd\":\"verify_admin_password\",\"username\":\"" +
                                  json_detail::escape(uStr) + "\",\"password\":\"" +
                                  json_detail::escape(pStr) + "\",\"scope\":\"" +
                                  json_detail::escape(scopeStr) + "\"}";
                std::string resp;
                bool rpcOk = daemonRpc(req, resp);
                secureZeroString(req);

                bool ok = false;
                std::string errCode = "wrong_password";
                if (rpcOk) {
                    (void)json_detail::findJsonBool(resp, "ok", ok);
                    (void)json_detail::findJsonString(resp, "error", errCode);
                } else {
                    // Failsafe: if babylon-unlockd is unreachable, verify directly via OpenDirectory
                    ok = localVerifyAdminPasswordFallback(uStr, pStr, isSessionOwner, errCode);
                }
                secureZeroString(resp);

                if (ok) {
                    std::string pCopy = pStr;
                    dispatch_async(dispatch_get_main_queue(), ^{
                        if (done) done(YES, nil);
                        std::string pPass = pCopy;
                        completeUnlock(m, uStr, pPass, rpcOk ? "admin_password" : "admin_password_fallback");
                    });
                    secureZeroString(pCopy);
                } else {
                    NSString *msg = adminErrorMessageForCode(errCode);
                    dispatch_async(dispatch_get_main_queue(), ^{
                        if (done) done(NO, msg);
                    });
                }
            });
        };

        auto onVerifyPin = ^(NSString *pin, BabylonAdminVerifyCallback done) {
            std::string pinStr = pin ? [pin UTF8String] : "";
            std::string scopeStr = m->fpScope;
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                std::string req = "{\"cmd\":\"verify_pin\",\"secret\":\"" +
                                  json_detail::escape(pinStr) + "\",\"scope\":\"" +
                                  json_detail::escape(scopeStr) + "\"}";
                std::string resp;
                bool rpcOk = daemonRpc(req, resp);
                secureZeroString(req);

                bool ok = false;
                std::string errCode = "wrong_secret";
                std::string user = vaultUser;
                std::string pass;
                if (rpcOk) {
                    (void)json_detail::findJsonBool(resp, "ok", ok);
                    (void)json_detail::findJsonString(resp, "error", errCode);
                    (void)json_detail::findJsonString(resp, "username", user);
                    (void)json_detail::findJsonString(resp, "password", pass);
                }
                secureZeroString(resp);

                if (ok && !pass.empty()) {
                    std::string pCopy = std::move(pass);
                    dispatch_async(dispatch_get_main_queue(), ^{
                        if (done) done(YES, nil);
                        std::string pPass = pCopy;
                        completeUnlock(m, user, pPass, "admin_pin");
                    });
                    secureZeroString(pCopy);
                } else {
                    secureZeroString(pass);
                    NSString *msg = adminErrorMessageForCode(errCode);
                    dispatch_async(dispatch_get_main_queue(), ^{
                        if (done) done(NO, msg);
                    });
                }
            });
        };

        auto onCancel = ^{
            cancelAdminAuth(m);
        };

        auto onRegisterFpObserver = ^(BabylonUnlockFpStateCallback observer) {
            m->fpStateObserver = [observer copy];
        };

        NSView *rootView = BabylonCreateAdminAuthRootView(
            nsTitle, nsSubtitle, nsDefaultUser, isSessionOwner ? YES : NO,
            allowPinShortcut ? YES : NO, static_cast<uint32_t>(pinLength),
            m->fpConfiguredAvailable ? YES : NO,
            onVerifyPassword, onVerifyPin, onCancel, onRegisterFpObserver);

        NSSize fit = rootView.fittingSize;
        CGFloat winW = MAX(384.0, fit.width);
        CGFloat winH = MAX(260.0, fit.height);
        NSRect scrFrame = currentActiveDisplayFrame();
        NSRect winRect = NSMakeRect(
            scrFrame.origin.x + (scrFrame.size.width - winW) * 0.5,
            scrFrame.origin.y + (scrFrame.size.height - winH) * 0.52,
            winW, winH);

        BabylonUnlockWindow *win = [[BabylonUnlockWindow alloc]
            initWithContentRect:winRect
                      styleMask:NSWindowStyleMaskBorderless
                        backing:NSBackingStoreBuffered
                          defer:NO];
        win.backgroundColor = [NSColor clearColor];
        win.opaque = NO;
        win.hasShadow = YES;
        win.releasedWhenClosed = NO;
        win.level = NSFloatingWindowLevel + 1;
        win.canBecomeVisibleWithoutLogin = NO;
        win.hidesOnDeactivate = NO;
        win.collectionBehavior = NSWindowCollectionBehaviorMoveToActiveSpace |
                                 NSWindowCollectionBehaviorTransient;

        rootView.frame = NSMakeRect(0, 0, winW, winH);
        rootView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        win.contentView = rootView;
        BabylonWindowHolder *holder = [[BabylonWindowHolder alloc] init];
        holder.window = win;

        __weak BabylonUnlockWindow *weakWin = win;
        holder.screenObserver = [[NSNotificationCenter defaultCenter]
            addObserverForName:NSApplicationDidChangeScreenParametersNotification
                        object:nil
                         queue:[NSOperationQueue mainQueue]
                    usingBlock:^(NSNotification * _Nonnull note) {
            (void)note;
            BabylonUnlockWindow *w = weakWin;
            if (!w) return;
            NSRect sf = currentActiveDisplayFrame();
            NSSize cur = w.frame.size;
            NSRect nr = NSMakeRect(
                sf.origin.x + (sf.size.width - cur.width) * 0.5,
                sf.origin.y + (sf.size.height - cur.height) * 0.52,
                cur.width, cur.height);
            [w setFrame:nr display:YES];
        }];
        m->windowHolder = holder;

        [NSApp activateIgnoringOtherApps:YES];
        [win makeKeyAndOrderFront:nil];
        [win orderFrontRegardless];

        if (m->fpConfiguredAvailable) {
            startFingerprintLoop(m);
        }

        pluginLog("AdminAuth UI SHOWN mech=%s scope=%s fpAvail=%d right=%s",
                  m->mechId, m->fpScope.c_str(), (int)m->fpConfiguredAvailable, rightName.c_str());
    });

    return errAuthorizationSuccess;
}

static OSStatus babylonMechInvoke(AuthorizationMechanismRef inMechanism) {
    BabylonUnlockMechCtx *m = static_cast<BabylonUnlockMechCtx *>(inMechanism);
    pluginLog("INVOKE mech=%s pid=%d uid=%u", m->mechId, getpid(), getuid());

    const MechanismKind kind = classifyMechanismId(m->mechId);
    if (kind == MechanismKind::AdminAuth || kind == MechanismKind::SessionOwnerAuth) {
        return invokeAdminAuth(m, kind == MechanismKind::SessionOwnerAuth);
    }

    // 0. Optional dev cold-boot auto-login fast path (only when boot-arg autologin=1 is present)
    {
        bool devAutoLoginArg = false;
        char bootArgs[2048] = {};
        size_t blen = sizeof(bootArgs) - 1;
        if (sysctlbyname("kern.bootargs", bootArgs, &blen, nullptr, 0) == 0) {
            const char *p = strstr(bootArgs, "autologin=1");
            if (p && (p == bootArgs || p[-1] == ' ' || p[-1] == '\t') &&
                (p[11] == '\0' || p[11] == ' ' || p[11] == '\t')) {
                devAutoLoginArg = true;
            }
        }
        if (devAutoLoginArg) {
            std::string autoResp;
            bool rpcOk = false;
            for (int attempt = 0; attempt < 40; ++attempt) {
                if (access(kDaemonSockPath, F_OK) == 0 &&
                    daemonRpc("{\"cmd\":\"try_boot_autologin\"}", autoResp)) {
                    rpcOk = true;
                    break;
                }
                usleep(100000);
            }
            if (rpcOk) {
                bool ok = false;
                std::string user, pass;
                (void)json_detail::findJsonBool(autoResp, "ok", ok);
                (void)json_detail::findJsonString(autoResp, "username", user);
                (void)json_detail::findJsonString(autoResp, "password", pass);
                secureZeroString(autoResp);
                if (ok && !user.empty() && !pass.empty()) {
                    completeUnlock(m, user, pass, "boot_autologin");
                    return noErr;
                }
                secureZeroString(pass);
            }
        }
    }

    // 1. Optional direct touch acquire (no-op if 0x27c6:0x9969 not present yet)
    std::string acqResp;
    if (daemonRpc("{\"cmd\":\"touch_acquire\"}", acqResp)) {
        m->touchAcquired = true;
        pluginLog("touch_acquire OK: %s", acqResp.c_str());
    }

    // 2. Fetch initial status JSON (safe native password fallback if daemon unreachable)
    std::string statusResp;
    if (!daemonRpc("{\"cmd\":\"status\"}", statusResp)) {
        statusResp = "{\"ok\":false,\"vaultPresent\":false,\"vaultCorrupt\":true,\"username\":\"babylon\",\"pinEnabled\":false,\"pinLength\":6,\"patternEnabled\":false,\"fingerprintEnabled\":false,\"fingerprintDbEnrolled\":false,\"fingerprintAvailable\":false,\"defaultMode\":\"pattern\",\"handedness\":\"center\",\"hidePattern\":false,\"failCount\":0,\"cooldownRemaining\":0,\"triesUntilNextLock\":0,\"forceNativePassword\":true}";
        pluginLog("daemon status unreachable -> forcing native password fallback");
    }
    {
        bool fpAvail = false;
        (void)json_detail::findJsonBool(statusResp, "fingerprintAvailable", fpAvail);
        m->fpConfiguredAvailable = fpAvail;
    }

    NSString *initialJson = [NSString stringWithUTF8String:statusResp.c_str()] ?: @"{}";

    dispatch_async(dispatch_get_main_queue(), ^{
        NSRect scrFrame = currentActiveDisplayFrame();

        BabylonUnlockWindow *win = [[BabylonUnlockWindow alloc]
            initWithContentRect:scrFrame
                      styleMask:NSWindowStyleMaskBorderless
                        backing:NSBackingStoreBuffered
                          defer:NO];
        win.backgroundColor = [NSColor blackColor];
        win.opaque = YES;
        win.hasShadow = NO;
        win.releasedWhenClosed = NO;
        win.level = NSScreenSaverWindowLevel + 10;
        win.canBecomeVisibleWithoutLogin = YES;
        win.hidesOnDeactivate = NO;
        win.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces |
                                 NSWindowCollectionBehaviorStationary |
                                 NSWindowCollectionBehaviorFullScreenAuxiliary;

        auto makeVerifyBlock = ^(const char *rpcCmd, const char *providerTag) {
            return ^(NSString *secret, BabylonUnlockVerifyCallback done) {
                std::string secStr = secret ? [secret UTF8String] : "";
                dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                    std::string req = std::string("{\"cmd\":\"") + rpcCmd +
                                      "\",\"secret\":\"" + json_detail::escape(secStr) + "\"}";
                    std::string sCopy = secStr;
                    secureZeroString(sCopy);

                    std::string resp;
                    bool rpcOk = daemonRpc(req, resp);
                    secureZeroString(req);

                    bool ok = false;
                    std::string errCode = "daemon_unreachable";
                    std::string user = kDefaultUser;
                    std::string pass;
                    uint64_t failCnt = 0, cdRem = 0, triesLeft = 0;
                    bool forceNative = !rpcOk;

                    if (rpcOk) {
                        (void)json_detail::findJsonBool(resp, "ok", ok);
                        (void)json_detail::findJsonString(resp, "error", errCode);
                        (void)json_detail::findJsonString(resp, "username", user);
                        (void)json_detail::findJsonString(resp, "password", pass);
                        (void)json_detail::findJsonU64(resp, "failCount", failCnt);
                        (void)json_detail::findJsonU64(resp, "cooldownRemaining", cdRem);
                        (void)json_detail::findJsonU64(resp, "triesUntilNextLock", triesLeft);
                        (void)json_detail::findJsonBool(resp, "forceNativePassword", forceNative);
                    }
                    secureZeroString(resp);

                    if (ok && !pass.empty()) {
                        std::string passMove = std::move(pass);
                        dispatch_async(dispatch_get_main_queue(), ^{
                            if (done) done(YES, nil, 0, 0, 5, NO);
                            std::string pLocal = passMove;
                            completeUnlock(m, user, pLocal, providerTag);
                        });
                        secureZeroString(passMove);
                    } else {
                        secureZeroString(pass);
                        NSString *nsErr = [NSString stringWithUTF8String:errCode.c_str()];
                        dispatch_async(dispatch_get_main_queue(), ^{
                            if (done) {
                                done(NO, nsErr,
                                     static_cast<uint32_t>(failCnt),
                                     static_cast<uint32_t>(cdRem),
                                     static_cast<uint32_t>(triesLeft),
                                     forceNative ? YES : NO);
                            }
                        });
                    }
                });
            };
        };

        auto onVerifyPin = makeVerifyBlock("verify_pin", "pin");
        auto onVerifyPattern = makeVerifyBlock("verify_pattern", "pattern");

        auto onVerifyNative = ^(NSString *username, NSString *password, BabylonUnlockVerifyCallback done) {
            std::string uStr = (username && username.length > 0) ? [username UTF8String] : kDefaultUser;
            std::string pStr = password ? [password UTF8String] : "";
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                std::string req = "{\"cmd\":\"verify_native\",\"username\":\"" +
                                  json_detail::escape(uStr) + "\",\"password\":\"" +
                                  json_detail::escape(pStr) + "\"}";
                std::string resp;
                bool rpcOk = daemonRpc(req, resp);
                secureZeroString(req);

                bool ok = false;
                if (rpcOk) {
                    (void)json_detail::findJsonBool(resp, "ok", ok);
                }
                secureZeroString(resp);

                // Even if babylon-unlockd is dead, allow direct credential handoff to builtin:authenticate
                if (ok || !rpcOk) {
                    std::string pLocal = pStr;
                    dispatch_async(dispatch_get_main_queue(), ^{
                        if (done) done(YES, nil, 0, 0, 5, NO);
                        std::string pPass = pLocal;
                        completeUnlock(m, uStr, pPass, rpcOk ? "native_password" : "native_direct_fallback");
                    });
                    secureZeroString(pLocal);
                } else {
                    dispatch_async(dispatch_get_main_queue(), ^{
                        if (done) done(NO, @"wrong_password", 0, 0, 0, YES);
                    });
                }
            });
        };

        auto onUpdatePrefs = ^(NSString *defaultMode, NSString *handedness, BOOL hidePattern) {
            std::string dm = defaultMode ? [defaultMode UTF8String] : "pattern";
            std::string hd = handedness ? [handedness UTF8String] : "center";
            bool hp = hidePattern ? true : false;
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                std::string req = "{\"cmd\":\"set_prefs\",\"defaultMode\":\"" +
                                  json_detail::escape(dm) + "\",\"handedness\":\"" +
                                  json_detail::escape(hd) + "\",\"hidePattern\":" +
                                  (hp ? "true" : "false") + "}";
                std::string resp;
                daemonRpc(req, resp);
            });
        };

        auto onFetchStatus = ^(BabylonUnlockStatusCallback done) {
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                std::string resp;
                if (!daemonRpc("{\"cmd\":\"status\"}", resp)) resp = "{}";
                NSString *ns = [NSString stringWithUTF8String:resp.c_str()] ?: @"{}";
                dispatch_async(dispatch_get_main_queue(), ^{
                    if (done) done(ns);
                });
            });
        };

        auto onSetFpListening = ^(BOOL active) {
            if (active) {
                startFingerprintLoop(m);
            } else {
                stopFingerprintLoop(m, false);
            }
        };

        auto onRegisterFpObserver = ^(BabylonUnlockFpStateCallback observer) {
            m->fpStateObserver = [observer copy];
        };

        NSView *rootView = BabylonCreateUnlockRootView(
            initialJson, onVerifyPin, onVerifyPattern, onVerifyNative, onUpdatePrefs, onFetchStatus,
            onSetFpListening, onRegisterFpObserver);
        rootView.frame = NSMakeRect(0, 0, scrFrame.size.width, scrFrame.size.height);
        rootView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        win.contentView = rootView;
        BabylonWindowHolder *holder = [[BabylonWindowHolder alloc] init];
        holder.window = win;

        // Dynamically resize window on inner <-> outer display switch until teardown (ZERO display config mutations!)
        __weak BabylonUnlockWindow *weakWin = win;
        holder.screenObserver = [[NSNotificationCenter defaultCenter]
            addObserverForName:NSApplicationDidChangeScreenParametersNotification
                        object:nil
                         queue:[NSOperationQueue mainQueue]
                    usingBlock:^(NSNotification * _Nonnull note) {
            (void)note;
            BabylonUnlockWindow *w = weakWin;
            if (!w) return;
            NSRect f = currentActiveDisplayFrame();
            [w setFrame:f display:YES];
            w.contentView.frame = NSMakeRect(0, 0, f.size.width, f.size.height);
        }];
        NSNotificationCenter *wsCenter = [[NSWorkspace sharedWorkspace] notificationCenter];
        holder.sleepObserver = [wsCenter addObserverForName:NSWorkspaceScreensDidSleepNotification
                                                     object:nil
                                                      queue:[NSOperationQueue mainQueue]
                                                 usingBlock:^(NSNotification * _Nonnull note) {
            (void)note;
            if (!m->completed.load()) {
                stopFingerprintLoop(m, false);
            }
        }];
        holder.wakeObserver = [wsCenter addObserverForName:NSWorkspaceScreensDidWakeNotification
                                                    object:nil
                                                     queue:[NSOperationQueue mainQueue]
                                                usingBlock:^(NSNotification * _Nonnull note) {
            (void)note;
            if (!m->completed.load() && m->fpConfiguredAvailable) {
                startFingerprintLoop(m);
            }
        }];
        m->windowHolder = holder;

        [NSApp activateIgnoringOtherApps:YES];
        [win makeKeyAndOrderFront:nil];
        [win orderFrontRegardless];

        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            std::string resp;
            (void)daemonRpcWithTimeout("{\"cmd\":\"ui_shown\"}", resp, 2);
        });

        if (m->fpConfiguredAvailable && CGDisplayIsAsleep(CGMainDisplayID()) == 0) {
            startFingerprintLoop(m);
        }

        pluginLog("UI SHOWN scr=%s fpAvail=%d", [NSStringFromRect(scrFrame) UTF8String], (int)m->fpConfiguredAvailable);
    });

    return errAuthorizationSuccess;
}

static OSStatus babylonMechDeactivate(AuthorizationMechanismRef inMechanism) {
    BabylonUnlockMechCtx *m = static_cast<BabylonUnlockMechCtx *>(inMechanism);
    pluginLog("DEACTIVATE mech=%s", m->mechId);
    m->completed.store(true);
    stopFingerprintLoop(m, true);
    dispatch_async(dispatch_get_main_queue(), ^{
        releaseTouchAsync(m);
        teardownUnlockWindow(m);
        m->plugin->callbacks->DidDeactivate(m->engine);
    });
    return errAuthorizationSuccess;
}

static OSStatus babylonMechDestroy(AuthorizationMechanismRef inMechanism) {
    BabylonUnlockMechCtx *m = static_cast<BabylonUnlockMechCtx *>(inMechanism);
    pluginLog("DESTROY mech=%s", m->mechId);
    m->completed.store(true);
    stopFingerprintLoop(m, true);
    if (m->finishQueue) {
        dispatch_sync(m->finishQueue, ^{});
    }
    releaseTouchAsync(m);
    teardownUnlockWindow(m);
    m->fpStateObserver = nil;
    delete m;
    return errAuthorizationSuccess;
}

static OSStatus babylonMechCreate(AuthorizationPluginRef inPlugin,
                                  AuthorizationEngineRef inEngine,
                                  AuthorizationMechanismId mechanismId,
                                  AuthorizationMechanismRef *outMechanism) {
    BabylonUnlockMechCtx *m = new BabylonUnlockMechCtx();
    m->plugin = static_cast<BabylonUnlockPluginCtx *>(inPlugin);
    m->engine = inEngine;
    m->fpQueue = dispatch_queue_create("org.unixnu.babylonunlock.fp", DISPATCH_QUEUE_SERIAL);
    m->finishQueue = dispatch_queue_create("org.unixnu.babylonunlock.finish", DISPATCH_QUEUE_SERIAL);
    m->completed.store(false);
    m->fpWanted.store(false);
    m->fpGen.store(0);
    m->fpSessionFails.store(0);
    m->fpConfiguredAvailable = false;
    m->touchAcquired = false;
    strlcpy(m->mechId, mechanismId ? mechanismId : "", sizeof(m->mechId));
    *outMechanism = m;
    return errAuthorizationSuccess;
}

static OSStatus babylonPluginDestroy(AuthorizationPluginRef inPlugin) {
    delete static_cast<BabylonUnlockPluginCtx *>(inPlugin);
    return errAuthorizationSuccess;
}

static AuthorizationPluginInterface gBabylonPluginInterface = {
    kAuthorizationPluginInterfaceVersion,
    babylonPluginDestroy,
    babylonMechCreate,
    babylonMechInvoke,
    babylonMechDeactivate,
    babylonMechDestroy,
};

extern "C" OSStatus AuthorizationPluginCreate(
    const AuthorizationCallbacks *callbacks,
    AuthorizationPluginRef *outPlugin,
    const AuthorizationPluginInterface **outPluginInterface)
{
    BabylonUnlockPluginCtx *p = new BabylonUnlockPluginCtx();
    p->callbacks = callbacks;
    *outPlugin = p;
    *outPluginInterface = &gBabylonPluginInterface;
    pluginLog("AuthorizationPluginCreate OK callbacksVer=%u", (unsigned)callbacks->version);
    return errAuthorizationSuccess;
}
