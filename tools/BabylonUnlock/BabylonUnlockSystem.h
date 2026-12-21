// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared macOS system utilities for babylon-unlock-ctl and babylon-unlockd (Xiaomi MIX Fold 3).
//   - OpenDirectory ODRecordVerifyPassword (real macOS password verification)
//   - IOPlatformUUID hardware binding AAD
//   - CSPRNG salt/IV generation (SecRandomCopyBytes)
//   - Atomic 0600 root:wheel Vault & Lockout persistence
//   - AuthorizationDB backup/enable/disable
//   - Optional root IOKit HID kDevControl (0x27c6:0x9969) touch mode save/restore
//
// SAFETY REDLINE (MIX Fold 3 dual-screen outer touch protection):
//   NEVER read or write /Library/Preferences/com.apple.windowserver.displays.plist!
//   Outer display touch relies on DisplayUUIDMappings_v3 staying untouched.

#pragma once

#import <Foundation/Foundation.h>
#import <OpenDirectory/OpenDirectory.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/hid/IOHIDManager.h>
#import <Security/Security.h>

#include <fcntl.h>
#include <grp.h>
#include <membership.h>
#include <pwd.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <string>
#include <vector>

#include "BabylonUnlockCore.h"
#include "Headers/Opd2515TouchGesture.h"

namespace babylon_unlock_sys {

static constexpr const char *kDefaultUsername     = "babylon";
static constexpr const char *kBaseDir             = "/Library/Application Support/org.unixnu.BabylonUnlock";
static constexpr const char *kBackupDir           = "/Library/Application Support/org.unixnu.BabylonUnlock/backup";
static constexpr const char *kVaultPath           = "/Library/Application Support/org.unixnu.BabylonUnlock/vault.json";
static constexpr const char *kLockoutPath         = "/Library/Application Support/org.unixnu.BabylonUnlock/lockout.json";
static constexpr const char *kFpKeyPath           = "/Library/Application Support/org.unixnu.BabylonUnlock/fp_key.bin";
static constexpr const char *kFpCliPath           = "/Library/PrivilegedHelperTools/org.unixnu.sheng-fingerprint/sheng-fp-cli";
static constexpr const char *kFpDbPath            = "/var/db/sheng-fp/db.bin";
static constexpr const char *kFpOwnerPath         = "/var/db/sheng-fp/owner_uid";
static constexpr const char *kSockPath            = "/var/run/org.unixnu.babylonunlock.sock";
static constexpr const char *kBootAutoLoginMarker = "/var/run/org.unixnu.babylonunlock.boot_autologin_done";
static constexpr const char *kKcPasswordPath      = "/etc/kcpassword";
static constexpr const char *kPluginBundle        = "/Library/Security/SecurityAgentPlugins/BabylonUnlockPlugin.bundle";
static constexpr const char *kPluginMechanism     = "BabylonUnlockPlugin:pin";

inline std::string getHardwareUuid() {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault,
                                                   IOServiceMatching("IOPlatformExpertDevice"));
    if (!svc) return "";
    CFTypeRef prop = IORegistryEntryCreateCFProperty(svc, CFSTR("IOPlatformUUID"), kCFAllocatorDefault, 0);
    IOObjectRelease(svc);
    if (!prop) return "";
    std::string out;
    if (CFGetTypeID(prop) == CFStringGetTypeID()) {
        const char *cstr = [(__bridge NSString *)prop UTF8String];
        if (cstr) out = cstr;
    }
    CFRelease(prop);
    return out;
}

inline bool randomBytes(uint8_t *buf, size_t len) {
    return SecRandomCopyBytes(kSecRandomDefault, len, buf) == errSecSuccess;
}

inline bool verifyMacOSPassword(const std::string &username, const std::string &password) {
    if (username.empty() || password.empty()) return false;
    @autoreleasepool {
        NSError *err = nil;
        ODSession *session = [ODSession defaultSession];
        ODNode *node = [ODNode nodeWithSession:session type:kODNodeTypeLocalNodes error:&err];
        if (!node) return false;
        NSString *u = [NSString stringWithUTF8String:username.c_str()];
        NSString *p = [NSString stringWithUTF8String:password.c_str()];
        if (!u || !p) return false;
        ODRecord *rec = [node recordWithRecordType:kODRecordTypeUsers name:u attributes:nil error:&err];
        if (!rec) return false;
        BOOL ok = [rec verifyPassword:p error:&err];
        return ok == YES;
    }
}

inline bool ensureBaseDir() {
    struct stat st = {};
    if (stat(kBaseDir, &st) != 0) {
        if (mkdir(kBaseDir, 0700) != 0) return false;
    }
    chmod(kBaseDir, 0700);
    chown(kBaseDir, 0, 0);
    return true;
}

inline bool ensureBackupDir() {
    if (!ensureBaseDir()) return false;
    struct stat st = {};
    if (stat(kBackupDir, &st) != 0) {
        if (mkdir(kBackupDir, 0700) != 0) return false;
    }
    chmod(kBackupDir, 0700);
    chown(kBackupDir, 0, 0);
    return true;
}

inline bool readTextFile(const char *path, std::string &out) {
    out.clear();
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    char buf[4096];
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        out.append(buf, static_cast<size_t>(n));
        if (out.size() > 1024 * 1024) { close(fd); out.clear(); return false; }
    }
    close(fd);
    return n == 0;
}

inline bool writeTextFileAtomic(const char *path, const std::string &content, mode_t mode) {
    if (!ensureBaseDir()) return false;
    std::string tmpPath = std::string(path) + ".tmp." + std::to_string(getpid());
    int fd = open(tmpPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0) return false;
    fchmod(fd, mode);
    fchown(fd, 0, 0);
    size_t off = 0;
    while (off < content.size()) {
        ssize_t w = write(fd, content.data() + off, content.size() - off);
        if (w <= 0) { close(fd); unlink(tmpPath.c_str()); return false; }
        off += static_cast<size_t>(w);
    }
    fsync(fd);
    close(fd);
    if (rename(tmpPath.c_str(), path) != 0) {
        unlink(tmpPath.c_str());
        return false;
    }
    chmod(path, mode);
    chown(path, 0, 0);
    return true;
}

inline bool loadVault(opd_unlock::VaultEnvelope &out) {
    std::string json;
    if (!readTextFile(kVaultPath, json)) return false;
    return opd_unlock::parseVaultJson(json, out);
}

inline bool saveVault(const opd_unlock::VaultEnvelope &v) {
    return writeTextFileAtomic(kVaultPath, opd_unlock::serializeVaultJson(v), 0600);
}

inline opd_unlock::LockoutState loadLockout() {
    opd_unlock::LockoutState st;
    std::string json;
    if (readTextFile(kLockoutPath, json)) {
        opd_unlock::LockoutState parsed;
        if (opd_unlock::parseLockoutJson(json, parsed)) st = parsed;
    }
    return st;
}

inline bool saveLockout(const opd_unlock::LockoutState &st) {
    return writeTextFileAtomic(kLockoutPath, opd_unlock::serializeLockoutJson(st), 0600);
}

// -----------------------------------------------------------------------------
// Root-only 0600 Fingerprint Key Storage & Sheng-FP Security Verification
// -----------------------------------------------------------------------------
inline bool isFpKeyPresent() {
    struct stat st = {};
    if (lstat(kFpKeyPath, &st) != 0) return false;
    return S_ISREG(st.st_mode) && st.st_uid == 0 && !(st.st_mode & 0077) &&
           st.st_nlink == 1 && st.st_size == static_cast<off_t>(opd_unlock::kKeyLen);
}

inline bool readFpKeyFile(uint8_t outKey[opd_unlock::kKeyLen]) {
    opd_unlock::secureZero(outKey, opd_unlock::kKeyLen);
    int fd = open(kFpKeyPath, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat st = {};
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != 0 ||
        (st.st_mode & 0077) != 0 || st.st_nlink != 1 ||
        st.st_size != static_cast<off_t>(opd_unlock::kKeyLen)) {
        close(fd);
        return false;
    }
    ssize_t n = read(fd, outKey, opd_unlock::kKeyLen);
    close(fd);
    if (n != static_cast<ssize_t>(opd_unlock::kKeyLen)) {
        opd_unlock::secureZero(outKey, opd_unlock::kKeyLen);
        return false;
    }
    return true;
}

inline bool writeFpKeyFileAtomic(const uint8_t key[opd_unlock::kKeyLen]) {
    if (!ensureBaseDir()) return false;
    std::string tmpPath = std::string(kFpKeyPath) + ".tmp." + std::to_string(getpid());
    int fd = open(tmpPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    fchmod(fd, 0600);
    fchown(fd, 0, 0);
    size_t off = 0;
    while (off < opd_unlock::kKeyLen) {
        ssize_t w = write(fd, key + off, opd_unlock::kKeyLen - off);
        if (w <= 0) { close(fd); unlink(tmpPath.c_str()); return false; }
        off += static_cast<size_t>(w);
    }
    fsync(fd);
    close(fd);
    if (rename(tmpPath.c_str(), kFpKeyPath) != 0) {
        unlink(tmpPath.c_str());
        return false;
    }
    chmod(kFpKeyPath, 0600);
    chown(kFpKeyPath, 0, 0);
    return true;
}

inline void wipeAndRemoveFpKeyFile() {
    int fd = open(kFpKeyPath, O_WRONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd >= 0) {
        uint8_t zeros[opd_unlock::kKeyLen] = {};
        (void)pwrite(fd, zeros, sizeof(zeros), 0);
        (void)fsync(fd);
        close(fd);
    }
    (void)unlink(kFpKeyPath);
}

inline bool verifySecureFpCli() {
    struct stat st = {};
    if (lstat(kFpCliPath, &st) != 0) return false;
    return S_ISREG(st.st_mode) && st.st_uid == 0 && (st.st_mode & 0022) == 0 && st.st_nlink == 1;
}

inline bool isFpDbEnrolled() {
    struct stat st = {};
    if (lstat(kFpDbPath, &st) != 0) return false;
    return S_ISREG(st.st_mode) && st.st_uid == 0 && (st.st_mode & 0077) == 0 &&
           st.st_nlink == 1 && st.st_size > 0;
}

inline bool readFpOwnerUid(uid_t &outUid) {
    outUid = 0;
    int fd = open(kFpOwnerPath, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat st = {};
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != 0 ||
        (st.st_mode & 0077) != 0 || st.st_nlink != 1) {
        close(fd);
        return false;
    }
    char buf[32] = {};
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0 || buf[0] < '0' || buf[0] > '9') return false;
    buf[n] = '\0';
    errno = 0;
    char *end = nullptr;
    unsigned long v = strtoul(buf, &end, 10);
    if (*end == '\n') ++end;
    if (errno != 0 || *end != '\0' || v < 500 || v >= 65534UL) return false;
    outUid = static_cast<uid_t>(v);
    return true;
}

inline bool fpOwnerMatchesUsername(const std::string &username) {
    if (username.empty()) return false;
    uid_t ownerUid = 0;
    if (!readFpOwnerUid(ownerUid)) return false;
    struct passwd *pw = getpwnam(username.c_str());
    return pw != nullptr && pw->pw_uid == ownerUid;
}

inline bool isUserInAdminGroup(const std::string &username) {
    if (username.empty()) return false;
    struct passwd *pw = getpwnam(username.c_str());
    if (!pw) return false;
    gid_t adminGid = 80;
    if (struct group *gr = getgrnam("admin")) {
        adminGid = gr->gr_gid;
    }
    uuid_t userUuid = {}, groupUuid = {};
    if (mbr_uid_to_uuid(pw->pw_uid, userUuid) == 0 &&
        mbr_gid_to_uuid(adminGid, groupUuid) == 0) {
        int isMember = 0;
        if (mbr_check_membership(userUuid, groupUuid, &isMember) == 0) {
            return isMember != 0;
        }
    }
    // Fallback to getgrouplist if DirectoryService membership check fails
    int ngroups = 64;
    int groups[64] = {};
    if (getgrouplist(username.c_str(), static_cast<int>(pw->pw_gid), groups, &ngroups) == 0) {
        for (int i = 0; i < ngroups; ++i) {
            if (static_cast<gid_t>(groups[i]) == adminGid) return true;
        }
    }
    return false;
}

inline bool getConsoleSessionOwner(std::string &outUsername) {
    outUsername.clear();
    struct stat st = {};
    if (stat("/dev/console", &st) != 0) return false;
    if (st.st_uid < 500 || st.st_uid >= 65534) return false;
    struct passwd *pw = getpwuid(st.st_uid);
    if (!pw || !pw->pw_name || !*pw->pw_name) return false;
    outUsername = pw->pw_name;
    return true;
}

inline bool sealFingerprintSlotWithNewKey(opd_unlock::VaultEnvelope &env,
                                          const std::string &password,
                                          const std::string &hwUuid) {
    uint8_t fpKey[opd_unlock::kKeyLen], salt[opd_unlock::kSaltLen], iv[opd_unlock::kIvLen];
    if (!randomBytes(fpKey, sizeof(fpKey)) ||
        !randomBytes(salt, sizeof(salt)) ||
        !randomBytes(iv, sizeof(iv))) {
        opd_unlock::secureZero(fpKey, sizeof(fpKey));
        return false;
    }
    opd_unlock::VaultSlot newSlot;
    bool encOk = opd_unlock::encryptFingerprintSlot(fpKey, password, env.username, hwUuid, salt, iv, newSlot);
    bool keyOk = encOk && writeFpKeyFileAtomic(fpKey);
    opd_unlock::secureZero(fpKey, sizeof(fpKey));
    if (!encOk || !keyOk) {
        wipeAndRemoveFpKeyFile();
        return false;
    }
    env.fingerprintSlot = std::move(newSlot);
    env.fingerprintEnabled = true;
    return true;
}

inline bool runTask(NSString *launchPath, NSArray<NSString *> *args, NSData *stdinData, std::string *outStdout) {
    @autoreleasepool {
        NSTask *task = [[NSTask alloc] init];
        task.executableURL = [NSURL fileURLWithPath:launchPath];
        task.arguments = args;
        NSPipe *outPipe = [NSPipe pipe];
        NSPipe *errPipe = [NSPipe pipe];
        task.standardOutput = outPipe;
        task.standardError = errPipe;
        NSPipe *inPipe = nil;
        if (stdinData) {
            inPipe = [NSPipe pipe];
            task.standardInput = inPipe;
        }
        NSError *err = nil;
        if (![task launchAndReturnError:&err]) return false;
        if (inPipe && stdinData) {
            [[inPipe fileHandleForWriting] writeData:stdinData];
            [[inPipe fileHandleForWriting] closeFile];
        }
        NSData *out = [[outPipe fileHandleForReading] readDataToEndOfFile];
        (void)[[errPipe fileHandleForReading] readDataToEndOfFile];
        [task waitUntilExit];
        if (outStdout) {
            if (out && out.length > 0) {
                outStdout->assign(static_cast<const char *>(out.bytes), out.length);
            } else {
                outStdout->clear();
            }
        }
        return task.terminationStatus == 0;
    }
}

inline bool isAuthDbEnabled() {
    @autoreleasepool {
        std::string xml;
        if (!runTask(@"/usr/bin/security", @[@"authorizationdb", @"read", @"system.login.console"], nil, &xml) || xml.empty()) {
            return false;
        }
        NSData *data = [NSData dataWithBytes:xml.data() length:xml.size()];
        NSDictionary *plist = [NSPropertyListSerialization propertyListWithData:data options:0 format:nil error:nil];
        if (![plist isKindOfClass:[NSDictionary class]]) return false;
        NSArray *mechs = plist[@"mechanisms"];
        if (![mechs isKindOfClass:[NSArray class]]) return false;
        return [mechs containsObject:@(kPluginMechanism)];
    }
}

inline bool backupAuthDbIfNeeded(std::string &errMsg) {
    @autoreleasepool {
        if (!ensureBackupDir()) {
            errMsg = "Failed to create backup directory";
            return false;
        }
        std::string consolePath = std::string(kBackupDir) + "/system.login.console.plist";
        std::string ssPath = std::string(kBackupDir) + "/system.login.screensaver.plist";
        if (access(consolePath.c_str(), R_OK) != 0) {
            if (isAuthDbEnabled()) {
                errMsg = "Refusing to back up already-modified system.login.console";
                return false;
            }
            std::string xml;
            if (!runTask(@"/usr/bin/security", @[@"authorizationdb", @"read", @"system.login.console"], nil, &xml) || xml.empty()) {
                errMsg = "Failed to read stock system.login.console";
                return false;
            }
            if (!writeTextFileAtomic(consolePath.c_str(), xml, 0600)) {
                errMsg = "Failed to save system.login.console backup";
                return false;
            }
        }
        if (access(ssPath.c_str(), R_OK) != 0) {
            std::string xml;
            if (!runTask(@"/usr/bin/security", @[@"authorizationdb", @"read", @"system.login.screensaver"], nil, &xml) || xml.empty()) {
                errMsg = "Failed to read stock system.login.screensaver";
                return false;
            }
            if (!writeTextFileAtomic(ssPath.c_str(), xml, 0600)) {
                errMsg = "Failed to save system.login.screensaver backup";
                return false;
            }
        }
        return true;
    }
}

inline bool getAutoLoginUser(std::string &outUser) {
    outUser.clear();
    @autoreleasepool {
        NSDictionary *d = [NSDictionary dictionaryWithContentsOfFile:@"/Library/Preferences/com.apple.loginwindow.plist"];
        NSString *u = d[@"autoLoginUser"];
        if (![u isKindOfClass:[NSString class]] || u.length == 0) return false;
        const char *cs = [u UTF8String];
        if (!cs || !*cs) return false;
        outUser = cs;
        return true;
    }
}

inline bool isAutoLoginEnabled() {
    std::string u;
    return getAutoLoginUser(u);
}

inline std::string readBootArgs() {
    char buf[2048] = {};
    size_t len = sizeof(buf) - 1;
    if (sysctlbyname("kern.bootargs", buf, &len, nullptr, 0) != 0) {
        return "";
    }
    buf[len] = '\0';
    return std::string(buf);
}

inline bool isDevAutoLoginBootArgEnabled() {
    return opd_unlock::bootArgsHasFlag(readBootArgs(), "autologin", "1");
}

inline bool hasBootAutoLoginMarker() {
    return access(kBootAutoLoginMarker, F_OK) == 0;
}

inline bool markBootAutoLoginDone() {
    int fd = open(kBootAutoLoginMarker, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return false;
    fchmod(fd, 0600);
    fchown(fd, 0, 0);
    const char msg[] = "1\n";
    (void)write(fd, msg, sizeof(msg) - 1);
    close(fd);
    return true;
}

inline bool readKcPasswordFile(std::string &outPass) {
    outPass.clear();
    int fd = open(kKcPasswordPath, O_RDONLY);
    if (fd < 0) return false;
    uint8_t buf[512] = {};
    ssize_t n = read(fd, buf, sizeof(buf));
    close(fd);
    if (n <= 0) {
        opd_unlock::secureZero(buf, sizeof(buf));
        return false;
    }
    bool ok = opd_unlock::decodeKcPassword(buf, static_cast<size_t>(n), outPass);
    opd_unlock::secureZero(buf, sizeof(buf));
    return ok;
}

inline bool setAutoLogin(bool enable, const std::string &username = kDefaultUsername) {
    @autoreleasepool {
        if (enable) {
            return runTask(@"/usr/bin/defaults",
                           @[@"write", @"/Library/Preferences/com.apple.loginwindow",
                             @"autoLoginUser", @"-string", @(username.c_str())],
                           nil, nil);
        } else {
            (void)runTask(@"/usr/bin/defaults",
                          @[@"delete", @"/Library/Preferences/com.apple.loginwindow", @"autoLoginUser"],
                          nil, nil);
            return !isAutoLoginEnabled();
        }
    }
}

inline bool enableAuthDb(std::string &errMsg) {
    @autoreleasepool {
        if (access(kPluginBundle, R_OK) != 0) {
            errMsg = "BabylonUnlockPlugin.bundle is not installed in /Library/Security/SecurityAgentPlugins/";
            return false;
        }
        if (!backupAuthDbIfNeeded(errMsg)) {
            return false;
        }
        NSString *bakPath = [NSString stringWithFormat:@"%s/system.login.console.plist", kBackupDir];
        NSData *bakData = [NSData dataWithContentsOfFile:bakPath];
        if (!bakData) {
            errMsg = "Missing backup system.login.console.plist";
            return false;
        }
        opd_unlock::VaultEnvelope env;
        if (!loadVault(env) || (!env.pinSlot.enabled && !env.patternSlot.enabled)) {
            errMsg = "No PIN or pattern configured in vault";
            return false;
        }

        NSError *err = nil;
        NSMutableDictionary *plist = [NSPropertyListSerialization
            propertyListWithData:bakData
                         options:NSPropertyListMutableContainersAndLeaves
                          format:nil
                           error:&err];
        if (![plist isKindOfClass:[NSMutableDictionary class]]) {
            errMsg = "Failed to parse backup system.login.console.plist";
            return false;
        }
        NSMutableArray *mechs = plist[@"mechanisms"];
        if (![mechs isKindOfClass:[NSMutableArray class]]) {
            errMsg = "Invalid mechanisms array in backup";
            return false;
        }

        NSUInteger idx = [mechs indexOfObject:@"loginwindow:login"];
        if (idx == NSNotFound) {
            errMsg = "loginwindow:login not found in backup mechanisms";
            return false;
        }
        [mechs replaceObjectAtIndex:idx withObject:@(kPluginMechanism)];

        NSData *xml = [NSPropertyListSerialization dataWithPropertyList:plist
                                                                 format:NSPropertyListXMLFormat_v1_0
                                                                options:0
                                                                  error:&err];
        if (!xml) {
            errMsg = "Failed to serialize modified system.login.console plist";
            return false;
        }
        if (!runTask(@"/usr/bin/security", @[@"authorizationdb", @"write", @"system.login.console"], xml, nil)) {
            errMsg = "security authorizationdb write system.login.console failed";
            return false;
        }
        // Disable AutoLogin so cold boot lands on our PIN/Pattern screen
        setAutoLogin(false);
        return isAuthDbEnabled();
    }
}

inline bool disableAuthDb(bool reenableAutoLogin, std::string &errMsg) {
    @autoreleasepool {
        NSString *bakConsole = [NSString stringWithFormat:@"%s/system.login.console.plist", kBackupDir];
        NSString *bakSS = [NSString stringWithFormat:@"%s/system.login.screensaver.plist", kBackupDir];
        NSData *cData = [NSData dataWithContentsOfFile:bakConsole];
        NSData *sData = [NSData dataWithContentsOfFile:bakSS];
        if (!cData || !sData) {
            errMsg = "Missing AuthDB backup plists";
            return false;
        }
        if (!runTask(@"/usr/bin/security", @[@"authorizationdb", @"write", @"system.login.console"], cData, nil)) {
            errMsg = "Failed to restore system.login.console";
            return false;
        }
        if (!runTask(@"/usr/bin/security", @[@"authorizationdb", @"write", @"system.login.screensaver"], sData, nil)) {
            errMsg = "Failed to restore system.login.screensaver";
            return false;
        }
        if (reenableAutoLogin) {
            opd_unlock::VaultEnvelope env;
            std::string user = (loadVault(env) && !env.username.empty()) ? env.username : kDefaultUsername;
            setAutoLogin(true, user);
        }
        return !isAuthDbEnabled();
    }
}

// -----------------------------------------------------------------------------
// macOS System Admin Authorization Dialog (5 Target Rules + Clean Backup/Restore)
// -----------------------------------------------------------------------------
inline bool isAdminFpPlistDictModified(const char *ruleName, NSDictionary *plist) {
    if (![plist isKindOfClass:[NSDictionary class]]) return false;
    std::string cls;
    if ([plist[@"class"] isKindOfClass:[NSString class]]) {
        const char *cs = [(NSString *)plist[@"class"] UTF8String];
        if (cs) cls = cs;
    }
    std::vector<std::string> mechs, rules;
    if ([plist[@"mechanisms"] isKindOfClass:[NSArray class]]) {
        for (id obj in (NSArray *)plist[@"mechanisms"]) {
            if ([obj isKindOfClass:[NSString class]]) {
                const char *cs = [(NSString *)obj UTF8String];
                if (cs) mechs.emplace_back(cs);
            }
        }
    }
    if ([plist[@"rule"] isKindOfClass:[NSArray class]]) {
        for (id obj in (NSArray *)plist[@"rule"]) {
            if ([obj isKindOfClass:[NSString class]]) {
                const char *cs = [(NSString *)obj UTF8String];
                if (cs) rules.emplace_back(cs);
            }
        }
    }
    return opd_unlock::isAdminAuthPlistAlreadyModified(ruleName ? ruleName : "", cls, mechs, rules);
}

inline bool isAdminFpRuleModifiedLive(const char *ruleName) {
    @autoreleasepool {
        std::string xml;
        if (!runTask(@"/usr/bin/security", @[@"authorizationdb", @"read", @(ruleName)], nil, &xml) || xml.empty()) {
            return false;
        }
        NSData *data = [NSData dataWithBytes:xml.data() length:xml.size()];
        NSDictionary *plist = [NSPropertyListSerialization propertyListWithData:data options:0 format:nil error:nil];
        return isAdminFpPlistDictModified(ruleName, plist);
    }
}

inline bool isAdminFpEnabled() {
    return isAdminFpRuleModifiedLive("system.privilege.admin");
}

inline void removeCustomAdminAuthRules() {
    @autoreleasepool {
        for (size_t i = 0; i < opd_unlock::kAdminFpCustomRuleCount; ++i) {
            const char *cr = opd_unlock::kAdminFpCustomRuleSpecs[i].ruleName;
            (void)runTask(@"/usr/bin/security", @[@"authorizationdb", @"remove", @(cr)], nil, nil);
        }
    }
}

inline bool writeCustomAdminAuthRules(std::string &errMsg) {
    @autoreleasepool {
        for (size_t i = 0; i < opd_unlock::kAdminFpCustomRuleCount; ++i) {
            const auto &cs = opd_unlock::kAdminFpCustomRuleSpecs[i];
            NSMutableArray<NSString *> *mechs = [NSMutableArray arrayWithObject:@(cs.mechanism)];
            if (cs.postMechanism && *cs.postMechanism) {
                [mechs addObject:@(cs.postMechanism)];
            }
            NSDictionary *dict = @{
                @"class": @"evaluate-mechanisms",
                @"comment": @"BabylonUnlock side fingerprint admin authorization rule.",
                @"mechanisms": mechs,
                @"shared": @(cs.shared),
                @"timeout": @(cs.timeout),
                @"tries": @(cs.tries),
                @"version": @(1),
            };
            NSError *err = nil;
            NSData *xml = [NSPropertyListSerialization dataWithPropertyList:dict
                                                                     format:NSPropertyListXMLFormat_v1_0
                                                                    options:0
                                                                      error:&err];
            if (!xml) {
                errMsg = std::string("Failed to serialize custom rule ") + cs.ruleName;
                removeCustomAdminAuthRules();
                return false;
            }
            if (!runTask(@"/usr/bin/security", @[@"authorizationdb", @"write", @(cs.ruleName)], xml, nil)) {
                errMsg = std::string("security authorizationdb write failed for custom rule ") + cs.ruleName;
                removeCustomAdminAuthRules();
                return false;
            }
        }
        return true;
    }
}

inline bool backupAdminAuthDbIfNeeded(std::string &errMsg) {
    @autoreleasepool {
        if (!ensureBackupDir()) {
            errMsg = "Failed to create backup directory";
            return false;
        }
        for (size_t i = 0; i < opd_unlock::kAdminFpRuleCount; ++i) {
            const char *ruleName = opd_unlock::kAdminFpRuleSpecs[i].ruleName;
            std::string bakPath = std::string(kBackupDir) + "/" + ruleName + ".plist";
            if (access(bakPath.c_str(), R_OK) == 0) {
                // Existing backup found: verify it is valid & clean stock (NEVER overwrite!)
                NSData *existing = [NSData dataWithContentsOfFile:@(bakPath.c_str())];
                NSDictionary *plist = existing
                    ? [NSPropertyListSerialization propertyListWithData:existing options:0 format:nil error:nil]
                    : nil;
                if (![plist isKindOfClass:[NSDictionary class]] || isAdminFpPlistDictModified(ruleName, plist)) {
                    errMsg = std::string("Existing backup is invalid or modified for ") + ruleName;
                    return false;
                }
                continue;
            }
            std::string xml;
            if (!runTask(@"/usr/bin/security", @[@"authorizationdb", @"read", @(ruleName)], nil, &xml) || xml.empty()) {
                errMsg = std::string("Failed to read stock AuthorizationDB rule ") + ruleName;
                return false;
            }
            NSData *data = [NSData dataWithBytes:xml.data() length:xml.size()];
            NSDictionary *plist = [NSPropertyListSerialization propertyListWithData:data options:0 format:nil error:nil];
            if (![plist isKindOfClass:[NSDictionary class]]) {
                errMsg = std::string("Failed to parse stock rule ") + ruleName;
                return false;
            }
            if (isAdminFpPlistDictModified(ruleName, plist)) {
                errMsg = std::string("Refusing to back up already-modified rule ") + ruleName;
                return false;
            }
            if (!writeTextFileAtomic(bakPath.c_str(), xml, 0600)) {
                errMsg = std::string("Failed to write backup plist for ") + ruleName;
                return false;
            }
        }
        return true;
    }
}

inline bool disableAdminFpAuthDb(std::string &errMsg) {
    @autoreleasepool {
        for (size_t i = 0; i < opd_unlock::kAdminFpRuleCount; ++i) {
            const char *ruleName = opd_unlock::kAdminFpRuleSpecs[i].ruleName;
            std::string bakPath = std::string(kBackupDir) + "/" + ruleName + ".plist";
            NSData *bakData = [NSData dataWithContentsOfFile:@(bakPath.c_str())];
            if (!bakData) {
                if (isAdminFpRuleModifiedLive(ruleName)) {
                    errMsg = std::string("Missing backup plist for modified rule ") + ruleName;
                    return false;
                }
                continue;
            }
            if (!runTask(@"/usr/bin/security", @[@"authorizationdb", @"write", @(ruleName)], bakData, nil)) {
                errMsg = std::string("Failed to restore AuthorizationDB rule ") + ruleName;
                return false;
            }
        }
        removeCustomAdminAuthRules();
        return !isAdminFpEnabled();
    }
}

inline bool enableAdminFpAuthDb(std::string &errMsg) {
    @autoreleasepool {
        if (access(kPluginBundle, R_OK) != 0) {
            errMsg = "BabylonUnlockPlugin.bundle is not installed";
            return false;
        }
        opd_unlock::VaultEnvelope env;
        if (!loadVault(env) || !env.fingerprintEnabled || !env.fingerprintSlot.enabled || !isFpKeyPresent()) {
            errMsg = "Enable lockscreen side fingerprint vault first";
            return false;
        }
        if (!isFpDbEnrolled() || !verifySecureFpCli() || !fpOwnerMatchesUsername(env.username)) {
            errMsg = "Fingerprint database not enrolled or owner mismatch";
            return false;
        }
        if (!isUserInAdminGroup(env.username)) {
            errMsg = "Vault user is not a member of admin group";
            return false;
        }
        if (!backupAdminAuthDbIfNeeded(errMsg)) {
            return false;
        }
        if (!writeCustomAdminAuthRules(errMsg)) {
            return false;
        }

        std::vector<std::string> appliedRules;
        for (size_t i = 0; i < opd_unlock::kAdminFpRuleCount; ++i) {
            const auto &spec = opd_unlock::kAdminFpRuleSpecs[i];
            std::string bakPath = std::string(kBackupDir) + "/" + spec.ruleName + ".plist";
            NSData *bakData = [NSData dataWithContentsOfFile:@(bakPath.c_str())];
            if (!bakData) {
                errMsg = std::string("Missing backup plist for ") + spec.ruleName;
                goto rollback;
            }
            NSError *err = nil;
            NSMutableDictionary *plist = [NSPropertyListSerialization
                propertyListWithData:bakData
                             options:NSPropertyListMutableContainersAndLeaves
                              format:nil
                               error:&err];
            if (![plist isKindOfClass:[NSMutableDictionary class]]) {
                errMsg = std::string("Failed to parse backup plist for ") + spec.ruleName;
                goto rollback;
            }

            // Detect stock allow-root / is-root semantics BEFORE stripping class="user" keys
            bool hasAllowRootKey = (plist[@"allow-root"] != nil);
            bool allowRootVal = [plist[@"allow-root"] isKindOfClass:[NSNumber class]] &&
                                [(NSNumber *)plist[@"allow-root"] boolValue];
            std::vector<std::string> stockSubRules;
            if ([plist[@"rule"] isKindOfClass:[NSArray class]]) {
                for (id obj in (NSArray *)plist[@"rule"]) {
                    if ([obj isKindOfClass:[NSString class]]) {
                        const char *cs = [(NSString *)obj UTF8String];
                        if (cs) stockSubRules.emplace_back(cs);
                    }
                }
            }
            bool allowRoot = opd_unlock::stockRuleAllowsRoot(
                hasAllowRootKey, allowRootVal, stockSubRules, spec.defaultAllowRoot);

            // Preserve shared, timeout, tries, version, comment from stock backup;
            // strip class="user"-specific keys before writing class="rule".
            [plist removeObjectForKey:@"allow-root"];
            [plist removeObjectForKey:@"authenticate-user"];
            [plist removeObjectForKey:@"group"];
            [plist removeObjectForKey:@"session-owner"];
            [plist removeObjectForKey:@"entitled-group"];
            [plist removeObjectForKey:@"vpn-entitled-group"];
            [plist removeObjectForKey:@"mechanisms"];
            [plist removeObjectForKey:@"rule"];
            [plist removeObjectForKey:@"k-of-n"];

            if (!plist[@"shared"]) plist[@"shared"] = @(spec.defaultShared);
            if (!plist[@"timeout"]) plist[@"timeout"] = @(spec.defaultTimeout);
            if (!plist[@"tries"]) plist[@"tries"] = @(10000);

            plist[@"class"] = @"rule";
            plist[@"k-of-n"] = @(1);
            if (allowRoot) {
                // Preserves allow-root=true without GUI blocking: root passes is-root immediately!
                plist[@"rule"] = @[@"is-root", @(spec.delegateTarget)];
            } else {
                plist[@"rule"] = @[@(spec.delegateTarget)];
            }

            NSData *xml = [NSPropertyListSerialization dataWithPropertyList:plist
                                                                     format:NSPropertyListXMLFormat_v1_0
                                                                    options:0
                                                                      error:&err];
            if (!xml) {
                errMsg = std::string("Failed to serialize modified plist for ") + spec.ruleName;
                goto rollback;
            }
            if (!runTask(@"/usr/bin/security", @[@"authorizationdb", @"write", @(spec.ruleName)], xml, nil)) {
                errMsg = std::string("security authorizationdb write failed for ") + spec.ruleName;
                goto rollback;
            }
            appliedRules.emplace_back(spec.ruleName);
        }
        return isAdminFpEnabled();

    rollback:
        for (const auto &r : appliedRules) {
            std::string bp = std::string(kBackupDir) + "/" + r + ".plist";
            NSData *bd = [NSData dataWithContentsOfFile:@(bp.c_str())];
            if (bd) {
                (void)runTask(@"/usr/bin/security", @[@"authorizationdb", @"write", @(r.c_str())], bd, nil);
            }
        }
        removeCustomAdminAuthRules();
        return false;
    }
}

// -----------------------------------------------------------------------------
// Optional Root IOKit HID kDevControl (0x27c6:0x9969) Touch Mode Guard
// Gracefully no-ops when the kernel does not expose 0x27c6:0x9969 yet.
// -----------------------------------------------------------------------------
class HidTouchModeGuard {
public:
    bool readMode(uint32_t &outMode, opd2515_touch::GestureConfig *outCfg = nullptr) {
        IOHIDManagerRef mgr = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
        if (!mgr) return false;
        NSDictionary *match = @{ @(kIOHIDVendorIDKey): @(0x27c6), @(kIOHIDProductIDKey): @(0x9969) };
        IOHIDManagerSetDeviceMatching(mgr, (__bridge CFDictionaryRef)match);
        bool ok = false;
        if (IOHIDManagerOpen(mgr, kIOHIDOptionsTypeNone) == kIOReturnSuccess) {
            CFSetRef devs = IOHIDManagerCopyDevices(mgr);
            if (devs && CFSetGetCount(devs) > 0) {
                IOHIDDeviceRef arr[4] = {};
                CFSetGetValues(devs, (const void **)arr);
                if (IOHIDDeviceOpen(arr[0], kIOHIDOptionsTypeNone) == kIOReturnSuccess) {
                    uint8_t buf[opd2515_touch::kTouchCtrlReportLen] = {};
                    CFIndex len = sizeof(buf);
                    if (IOHIDDeviceGetReport(arr[0], kIOHIDReportTypeFeature,
                                             opd2515_touch::kTouchCtrlReportId, buf, &len) == kIOReturnSuccess &&
                        len == (CFIndex)sizeof(buf)) {
                        opd2515_touch::TouchControlDecoded dec = {};
                        if (opd2515_touch::decodeTouchControlReport(buf, opd2515_touch::defaultGestureConfig(), dec)) {
                            outMode = dec.mode;
                            if (outCfg) *outCfg = dec.cfg;
                            ok = true;
                        }
                    }
                    IOHIDDeviceClose(arr[0], kIOHIDOptionsTypeNone);
                }
            }
            if (devs) CFRelease(devs);
            IOHIDManagerClose(mgr, kIOHIDOptionsTypeNone);
        }
        CFRelease(mgr);
        return ok;
    }

    bool writeMode(uint32_t newMode) {
        IOHIDManagerRef mgr = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
        if (!mgr) return false;
        NSDictionary *match = @{ @(kIOHIDVendorIDKey): @(0x27c6), @(kIOHIDProductIDKey): @(0x9969) };
        IOHIDManagerSetDeviceMatching(mgr, (__bridge CFDictionaryRef)match);
        bool ok = false;
        if (IOHIDManagerOpen(mgr, kIOHIDOptionsTypeNone) == kIOReturnSuccess) {
            CFSetRef devs = IOHIDManagerCopyDevices(mgr);
            if (devs && CFSetGetCount(devs) > 0) {
                IOHIDDeviceRef arr[4] = {};
                CFSetGetValues(devs, (const void **)arr);
                if (IOHIDDeviceOpen(arr[0], kIOHIDOptionsTypeNone) == kIOReturnSuccess) {
                    uint8_t buf[opd2515_touch::kTouchCtrlReportLen] = {};
                    opd2515_touch::encodeTouchControlReport(
                        newMode, 0u, opd2515_touch::defaultGestureConfig(),
                        opd2515_touch::kCtrlApplyMode, buf);
                    ok = (IOHIDDeviceSetReport(arr[0], kIOHIDReportTypeFeature,
                                               opd2515_touch::kTouchCtrlReportId,
                                               buf, sizeof(buf)) == kIOReturnSuccess);
                    IOHIDDeviceClose(arr[0], kIOHIDOptionsTypeNone);
                }
            }
            if (devs) CFRelease(devs);
            IOHIDManagerClose(mgr, kIOHIDOptionsTypeNone);
        }
        CFRelease(mgr);
        return ok;
    }

    uint32_t acquireDirectTouch() {
        uint32_t cur = opd2515_touch::kModeTouch;
        if (!readMode(cur)) return 0u;
        if (cur == opd2515_touch::kModeTrackpad) {
            savedMode_ = cur;
            hasSaved_ = true;
            writeMode(opd2515_touch::kModeTouch);
        }
        return cur;
    }

    uint32_t releaseDirectTouch() {
        if (!hasSaved_) return 0u;
        uint32_t target = savedMode_;
        hasSaved_ = false;
        savedMode_ = 0u;
        writeMode(target);
        return target;
    }

private:
    bool     hasSaved_  = false;
    uint32_t savedMode_ = 0u;
};

} // namespace babylon_unlock_sys
