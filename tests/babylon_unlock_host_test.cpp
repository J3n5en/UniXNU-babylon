// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C real-source Mac host unit tests for BabylonUnlockCore.h (ASan + UBSan).
// Auto-discovered by scripts/preflight_audit.py!

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../tools/BabylonUnlock/BabylonUnlockCore.h"

using namespace opd_unlock;

static int gPassed = 0;
static int gFailed = 0;

#define CHECK(cond, msg)                                                         \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, msg); \
            ++gFailed;                                                           \
            return;                                                              \
        }                                                                        \
    } while (0)

static std::vector<uint8_t> hexBytes(const char *hex) {
    std::vector<uint8_t> out;
    if (!fromHex(hex, out)) std::abort();
    return out;
}

static void testCryptoHashAndPbkdf2() {
    uint8_t d[32];
    sha256(reinterpret_cast<const uint8_t *>("abc"), 3, d);
    CHECK(toHex(d, 32) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "SHA-256('abc')");
    sha256(nullptr, 0, d);
    CHECK(toHex(d, 32) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", "SHA-256('')");
    const char *k2 = "Jefe";
    const char *m2 = "what do ya want for nothing?";
    hmacSha256(reinterpret_cast<const uint8_t *>(k2), std::strlen(k2),
               reinterpret_cast<const uint8_t *>(m2), std::strlen(m2), d);
    CHECK(toHex(d, 32) == "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843", "HMAC-SHA256 RFC4231");
    uint8_t dk[32];
    pbkdf2HmacSha256(reinterpret_cast<const uint8_t *>("password"), 8,
                     reinterpret_cast<const uint8_t *>("salt"), 4, 4096, dk, 32);
    CHECK(toHex(dk, 32) == "c5e478d59288c841aa530db6845c4c8d962893a001ce4e11a4963873aa98134a", "PBKDF2 c=4096");
    ++gPassed;
}

static void testAes256GcmVectors() {
    auto key = hexBytes("feffe9928665731c6d6a8f9467308308feffe9928665731c6d6a8f9467308308");
    auto iv  = hexBytes("cafebabefacedbaddecaf888");
    auto aad = hexBytes("feedfacedeadbeeffeedfacedeadbeefabaddad2");
    auto pt  = hexBytes("d9313225f88406e5a55909c5aff5269a86a7a9531534f7da2e4c303d8a318a72"
                        "1c3c0c95956809532fcf0e2449a6b525b16aedf5aa0de657ba637b39");
    std::vector<uint8_t> ct, dec;
    uint8_t tag[16];
    CHECK(aes256GcmEncrypt(key.data(), iv.data(), aad.data(), aad.size(), pt.data(), pt.size(), ct, tag), "GCM enc");
    CHECK(toHex(tag, 16) == "76fc6ece0f4e1768cddf8853bb2d551b", "GCM tag");
    CHECK(aes256GcmDecrypt(key.data(), iv.data(), aad.data(), aad.size(), ct.data(), ct.size(), tag, dec), "GCM dec");
    CHECK(dec == pt, "GCM pt");
    ct[7] ^= 0x01u;
    CHECK(!aes256GcmDecrypt(key.data(), iv.data(), aad.data(), aad.size(), ct.data(), ct.size(), tag, dec), "tamper CT");
    ++gPassed;
}

static void testPinAndPatternNormalization() {
    std::string out;
    CHECK(normalizePin("1234", out) && out == "1234", "4-digit PIN");
    CHECK(normalizePin("123456", out) && out == "123456", "6-digit PIN");
    CHECK(!normalizePin("123", out) && !normalizePin("12a4", out), "invalid PIN rejected");

    struct Pair { uint8_t a, b, mid; };
    static constexpr Pair kAll8[8] = {
        {0, 2, 1}, {3, 5, 4}, {6, 8, 7},
        {0, 6, 3}, {1, 7, 4}, {2, 8, 5},
        {0, 8, 4}, {2, 6, 4},
    };
    for (const auto &p : kAll8) {
        CHECK(patternMidpoint(p.a, p.b) == p.mid && patternMidpoint(p.b, p.a) == p.mid, "midpoint");
    }
    std::vector<uint8_t> raw, norm;
    CHECK(parsePatternString("0-3-6-7-8", raw) && normalizePattern(raw, norm), "L pattern");
    CHECK(patternToCanonicalString(norm) == "0-3-6-7-8", "canonical L");
    CHECK(parsePatternString("0-2-8-6", raw) && normalizePattern(raw, norm), "jump chain");
    CHECK(patternToCanonicalString(norm) == "0-1-2-5-8-7-6", "midpoint auto-insert");
    CHECK(!normalizePattern({0, 1, 2}, norm), "<4 nodes rejected");
    ++gPassed;
}

static void testVaultAndLockoutForBabylon() {
    const std::string user = "babylon";
    const std::string uuid = "47C209D2-944C-496B-8FDA-26E47912A431";
    const std::string realPass = "123456";
    const uint8_t salt1[kSaltLen] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
    const uint8_t iv1[kIvLen]     = {10,11,12,13,14,15,16,17,18,19,20,21};
    const uint8_t salt2[kSaltLen] = {21,22,23,24,25,26,27,28,29,30,31,32,33,34,35,36};
    const uint8_t iv2[kIvLen]     = {31,32,33,34,35,36,37,38,39,40,41,42};

    VaultEnvelope env;
    env.username = user;
    env.defaultMode = "pattern";
    env.handedness = "center";
    CHECK(encryptSlot("123456", realPass, user, uuid, "pin", salt1, iv1, kMinPbkdf2Iters, env.pinSlot), "enc pin");
    env.pinSlot.pinLength = 6u;
    CHECK(encryptSlot("0-3-6-7-8", realPass, user, uuid, "pattern", salt2, iv2, kMinPbkdf2Iters, env.patternSlot), "enc pattern");

    std::string js = serializeVaultJson(env);
    CHECK(js.find("0-3-6-7-8") == std::string::npos, "no plaintext pattern");
    VaultEnvelope parsed;
    CHECK(parseVaultJson(js, parsed) && parsed.username == "babylon" && parsed.defaultMode == "pattern", "vault parse");

    std::string dec;
    CHECK(decryptSlot(parsed.pinSlot, "123456", user, uuid, parsed.version, "pin", dec) && dec == realPass, "dec pin");
    CHECK(decryptSlot(parsed.patternSlot, "0-3-6-7-8", user, uuid, parsed.version, "pattern", dec) && dec == realPass, "dec pattern");
    CHECK(!decryptSlot(parsed.patternSlot, "0-1-2-5", user, uuid, parsed.version, "pattern", dec) && dec.empty(), "wrong pattern");
    CHECK(!decryptSlot(parsed.pinSlot, "123456", user, uuid, parsed.version, "pattern", dec), "cross-slot replay blocked");

    LockoutState st;
    int64_t t = 1797336000;
    for (uint32_t i = 1; i <= 4; ++i) {
        auto d = recordFailedAttempt(st, t + static_cast<int64_t>(i));
        CHECK(d.allowed && d.cooldownRemaining == 0u, "fails 1..4 allowed");
    }
    auto d5 = recordFailedAttempt(st, t + 10);
    CHECK(!d5.allowed && d5.cooldownRemaining == 30u, "5th fail 30s lockout");
    auto rb = evaluateLockout(st, t - 3600);
    CHECK(!rb.allowed && rb.cooldownRemaining == 30u, "clock rollback guard");
    recordSuccessfulAuth(st, t + 100);
    CHECK(evaluateLockout(st, t + 101).allowed, "success resets lockout");
    ++gPassed;
}

static void testFingerprintSlotAndPolicyForBabylon() {
    const std::string user = "babylon";
    const std::string uuid = "47C209D2-944C-496B-8FDA-26E47912A431";
    const std::string wrongUuid = "00000000-1111-2222-3333-444444444444";
    const std::string realPass = "Babylon!Pass#2026";
    const uint8_t fpKey[kKeyLen] = {
        0x10,0x21,0x32,0x43,0x54,0x65,0x76,0x87,0x98,0xa9,0xba,0xcb,0xdc,0xed,0xfe,0x0f,
        0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88,0x99,0xaa,0xbb,0xcc,0xdd,0xee,0xff,0x01
    };
    uint8_t wrongKey[kKeyLen];
    std::memcpy(wrongKey, fpKey, kKeyLen);
    wrongKey[15] ^= 0x01u;
    const uint8_t salt[kSaltLen] = {9,8,7,6,5,4,3,2,1,0,11,12,13,14,15,16};
    const uint8_t iv[kIvLen]     = {1,3,5,7,9,11,13,15,17,19,21,23};

    // 1. Encrypt & decrypt fingerprint slot + tamper/binding/cross-slot checks
    VaultEnvelope env;
    env.username = user;
    env.defaultMode = "pattern";
    env.handedness = "center";
    env.fingerprintEnabled = true;
    CHECK(encryptFingerprintSlot(fpKey, realPass, user, uuid, salt, iv, env.fingerprintSlot), "enc fp slot");
    CHECK(env.fingerprintSlot.enabled && !env.fingerprintSlot.ciphertext.empty(), "fp slot populated");

    std::string dec;
    CHECK(decryptFingerprintSlot(env.fingerprintSlot, fpKey, user, uuid, env.version, dec) && dec == realPass, "dec fp slot");
    CHECK(!decryptFingerprintSlot(env.fingerprintSlot, wrongKey, user, uuid, env.version, dec) && dec.empty(), "wrong fpKey rejected");
    CHECK(!decryptFingerprintSlot(env.fingerprintSlot, fpKey, user, wrongUuid, env.version, dec) && dec.empty(), "wrong hwUuid rejected");
    CHECK(!decryptFingerprintSlot(env.fingerprintSlot, fpKey, "otheruser", uuid, env.version, dec) && dec.empty(), "wrong user rejected");

    VaultSlot tampered = env.fingerprintSlot;
    tampered.ciphertext[0] ^= 0x80u;
    CHECK(!decryptFingerprintSlot(tampered, fpKey, user, uuid, env.version, dec) && dec.empty(), "tampered fp CT rejected");

    // 2. JSON round-trip with fingerprintSlot + no plaintext password leak
    std::string js = serializeVaultJson(env);
    CHECK(js.find(realPass) == std::string::npos, "no plaintext password in vault JSON");
    CHECK(js.find("\"fingerprintEnabled\": true") != std::string::npos, "fingerprintEnabled serialized");
    CHECK(js.find("\"fingerprintSlot\"") != std::string::npos, "fingerprintSlot serialized");

    VaultEnvelope parsed;
    CHECK(parseVaultJson(js, parsed), "parse vault JSON with fp slot");
    CHECK(parsed.fingerprintEnabled && parsed.fingerprintSlot.enabled, "parsed fp enabled");
    CHECK(decryptFingerprintSlot(parsed.fingerprintSlot, fpKey, user, uuid, parsed.version, dec) && dec == realPass, "dec parsed fp slot");

    // 3. Backward compatibility with legacy vault JSON lacking fingerprint fields
    VaultEnvelope legacyEnv;
    legacyEnv.username = user;
    legacyEnv.defaultMode = "pin";
    legacyEnv.handedness = "center";
    CHECK(encryptSlot("123456", realPass, user, uuid, "pin", salt, iv, kMinPbkdf2Iters, legacyEnv.pinSlot), "legacy pin");
    legacyEnv.pinSlot.pinLength = 6u;
    std::string legacyJs = serializeVaultJson(legacyEnv);
    // Strip fingerprintEnabled and fingerprintSlot to simulate pre-fingerprint vault.json on disk
    size_t fpEnPos = legacyJs.find("  \"fingerprintEnabled\"");
    if (fpEnPos != std::string::npos) {
        size_t nl = legacyJs.find('\n', fpEnPos);
        if (nl != std::string::npos) legacyJs.erase(fpEnPos, nl - fpEnPos + 1);
    }
    size_t fpSlotPos = legacyJs.find(",\n  \"fingerprintSlot\"");
    if (fpSlotPos != std::string::npos) {
        size_t endBrace = legacyJs.rfind('}');
        if (endBrace != std::string::npos && endBrace > fpSlotPos) {
            legacyJs.erase(fpSlotPos, endBrace - fpSlotPos);
            legacyJs.insert(fpSlotPos, "\n");
        }
    }
    CHECK(legacyJs.find("fingerprintSlot") == std::string::npos && legacyJs.find("fingerprintEnabled") == std::string::npos, "true legacy JSON stripped");
    VaultEnvelope parsedLegacy;
    CHECK(parseVaultJson(legacyJs, parsedLegacy), "parse legacy vault");
    CHECK(!parsedLegacy.fingerprintEnabled && !parsedLegacy.fingerprintSlot.enabled, "legacy fp defaults false");
    CHECK(parsedLegacy.pinSlot.enabled && decryptSlot(parsedLegacy.pinSlot, "123456", user, uuid, parsedLegacy.version, "pin", dec) && dec == realPass, "legacy pin intact");

    // 4. clearFingerprintSlot wipes ciphertext and disables flag
    clearFingerprintSlot(parsed);
    CHECK(!parsed.fingerprintEnabled && !parsed.fingerprintSlot.enabled && parsed.fingerprintSlot.ciphertext.empty(), "clear fp slot wipes");

    // 5. Pure deterministic policy gate (strict lockout + owner + helper + session fail limit)
    FingerprintPolicyInput okIn;
    okIn.vaultFingerprintEnabled = true;
    okIn.fpSlotPresent           = true;
    okIn.fpKeyPresent            = true;
    okIn.fpDbEnrolled            = true;
    okIn.ownerUidMatches         = true;
    okIn.isSecurityAgentHelper   = true;
    okIn.fpSessionFails          = 0u;
    okIn.lockout.allowed         = true;
    okIn.lockout.cooldownRemaining = 0u;
    okIn.lockout.forceNativePassword = false;

    auto dOk = evaluateFingerprintUnlockPolicy(okIn);
    CHECK(dOk.allowed && std::strcmp(dOk.reason, "ok") == 0, "policy ok");

    {
        auto in = okIn; in.isSecurityAgentHelper = false;
        auto d = evaluateFingerprintUnlockPolicy(in);
        CHECK(!d.allowed && std::strcmp(d.reason, "unauthorized") == 0, "policy rejects non-helper");
    }
    {
        auto in = okIn; in.lockout.forceNativePassword = true;
        auto d = evaluateFingerprintUnlockPolicy(in);
        CHECK(!d.allowed && std::strcmp(d.reason, "force_native") == 0, "policy NEVER bypasses forceNativePassword");
    }
    {
        auto in = okIn; in.lockout.allowed = false; in.lockout.cooldownRemaining = 30u;
        auto d = evaluateFingerprintUnlockPolicy(in);
        CHECK(!d.allowed && std::strcmp(d.reason, "cooldown") == 0, "policy NEVER bypasses cooldown");
    }
    {
        auto in = okIn; in.vaultFingerprintEnabled = false;
        auto d = evaluateFingerprintUnlockPolicy(in);
        CHECK(!d.allowed && std::strcmp(d.reason, "disabled") == 0, "policy rejects disabled");
    }
    {
        auto in = okIn; in.fpKeyPresent = false;
        auto d = evaluateFingerprintUnlockPolicy(in);
        CHECK(!d.allowed && std::strcmp(d.reason, "slot_missing") == 0, "policy rejects missing fp_key");
    }
    {
        auto in = okIn; in.fpDbEnrolled = false;
        auto d = evaluateFingerprintUnlockPolicy(in);
        CHECK(!d.allowed && std::strcmp(d.reason, "not_enrolled") == 0, "policy rejects empty fp db");
    }
    {
        auto in = okIn; in.ownerUidMatches = false;
        auto d = evaluateFingerprintUnlockPolicy(in);
        CHECK(!d.allowed && std::strcmp(d.reason, "owner_mismatch") == 0, "policy rejects owner mismatch");
    }
    {
        auto in = okIn; in.fpSessionFails = kMaxFingerprintSessionFails - 1u;
        CHECK(evaluateFingerprintUnlockPolicy(in).allowed, "4 fails still allowed");
        in.fpSessionFails = kMaxFingerprintSessionFails;
        auto d = evaluateFingerprintUnlockPolicy(in);
        CHECK(!d.allowed && std::strcmp(d.reason, "fp_max_fails") == 0, "5th fail pauses fp without blocking PIN/pattern");
    }
    ++gPassed;
}

static void testAdminAuthRulesAndPolicyForBabylon() {
    // 1. Mechanism ID classification (lockscreen untouched vs admin/session-owner dialogs)
    CHECK(classifyMechanismId("pin") == MechanismKind::LockScreen, "pin -> LockScreen");
    CHECK(classifyMechanismId("") == MechanismKind::LockScreen, "empty -> LockScreen");
    CHECK(classifyMechanismId("admin-auth") == MechanismKind::AdminAuth, "admin-auth -> AdminAuth");
    CHECK(classifyMechanismId("session-owner-auth") == MechanismKind::SessionOwnerAuth, "session-owner-auth -> SessionOwnerAuth");

    // 2. 2 custom mechanism rules (chained with builtin:authenticate,privileged) + 23 writable macOS 27.3 concrete rights
    CHECK(kAdminFpCustomRuleCount == 2u, "2 custom rules");
    CHECK(std::strcmp(kAdminFpCustomRuleSpecs[0].ruleName, kCustomAdminRuleShared) == 0 &&
          kAdminFpCustomRuleSpecs[0].shared && kAdminFpCustomRuleSpecs[0].timeout == 300 &&
          std::strcmp(kAdminFpCustomRuleSpecs[0].mechanism, kAdminAuthMechanism) == 0 &&
          std::strcmp(kAdminFpCustomRuleSpecs[0].postMechanism, kBuiltinAuthPrivileged) == 0,
          "shared custom rule spec chains builtin:authenticate,privileged");
    CHECK(std::strcmp(kAdminFpCustomRuleSpecs[1].ruleName, kCustomAdminRuleNonShared) == 0 &&
          !kAdminFpCustomRuleSpecs[1].shared && kAdminFpCustomRuleSpecs[1].timeout == 30 &&
          std::strcmp(kAdminFpCustomRuleSpecs[1].mechanism, kAdminAuthMechanism) == 0 &&
          std::strcmp(kAdminFpCustomRuleSpecs[1].postMechanism, kBuiltinAuthPrivileged) == 0,
          "nonshared custom rule spec chains builtin:authenticate,privileged");

    AdminAuthRuleSpec spec;
    CHECK(findAdminAuthRuleSpec("system.privilege.admin", spec) &&
          !spec.defaultShared && spec.defaultTimeout == 300 && spec.defaultAllowRoot &&
          std::strcmp(spec.delegateTarget, kCustomAdminRuleNonShared) == 0,
          "system.privilege.admin -> nonshared custom rule");
    CHECK(findAdminAuthRuleSpec("system.preferences", spec) &&
          spec.defaultShared && spec.defaultTimeout == 2147483647 &&
          std::strcmp(spec.delegateTarget, kCustomAdminRuleShared) == 0,
          "system.preferences -> shared custom rule");
    CHECK(findAdminAuthRuleSpec("system.preferences.security", spec) &&
          std::strcmp(spec.delegateTarget, kCustomAdminRuleShared) == 0,
          "system.preferences.security -> shared custom rule");
    CHECK(findAdminAuthRuleSpec("system.preferences.accounts", spec) &&
          std::strcmp(spec.delegateTarget, kCustomAdminRuleShared) == 0,
          "system.preferences.accounts -> shared custom rule");
    CHECK(findAdminAuthRuleSpec("system.preferences.network", spec) &&
          std::strcmp(spec.delegateTarget, kCustomAdminRuleShared) == 0,
          "system.preferences.network -> shared custom rule");
    CHECK(findAdminAuthRuleSpec("system.install.software", spec) &&
          !spec.defaultShared && spec.defaultTimeout == 900 &&
          std::strcmp(spec.delegateTarget, kCustomAdminRuleNonShared) == 0,
          "system.install.software -> nonshared custom rule");
    CHECK(findAdminAuthRuleSpec("com.apple.ServiceManagement.blesshelper", spec) &&
          !spec.defaultShared && spec.defaultTimeout == 30 &&
          std::strcmp(spec.delegateTarget, kCustomAdminRuleNonShared) == 0,
          "blesshelper -> nonshared custom rule");
    CHECK(findAdminAuthRuleSpec("com.apple.ServiceManagement.daemons.modify", spec) &&
          !spec.defaultShared && spec.defaultTimeout == 30 &&
          std::strcmp(spec.delegateTarget, kCustomAdminRuleNonShared) == 0,
          "daemons.modify -> nonshared custom rule");

    // Verify all 23 concrete writable macOS 27.3 rights (including 15 newly added rules)
    CHECK(kAdminFpRuleCount == 23u, "23 total concrete admin rights");
    static constexpr const char *kAddedShared[9] = {
        "system.preferences.accessibility",
        "system.preferences.datetime",
        "system.preferences.energysaver",
        "system.preferences.location",
        "system.preferences.printing",
        "system.preferences.softwareupdate",
        "system.preferences.startupdisk",
        "system.preferences.timemachine",
        "com.apple.SoftwareUpdate.modify-settings",
    };
    for (const char *r : kAddedShared) {
        CHECK(findAdminAuthRuleSpec(r, spec) &&
              spec.defaultShared &&
              std::strcmp(spec.delegateTarget, kCustomAdminRuleShared) == 0,
              "added shared rule -> org.unixnu.babylon.admin-auth");
    }
    static constexpr const char *kAddedNonShared[6] = {
        "system.preferences.sharing",
        "system.services.networkextension.filtering",
        "system.services.networkextension.vpn",
        "system.services.systemconfiguration.network",
        "system.install.apple-software",
        "system.install.app-store-software",
    };
    for (const char *r : kAddedNonShared) {
        CHECK(findAdminAuthRuleSpec(r, spec) &&
              !spec.defaultShared &&
              std::strcmp(spec.delegateTarget, kCustomAdminRuleNonShared) == 0,
              "added non-shared rule -> org.unixnu.babylon.admin-auth-nonshared");
    }
    CHECK(!findAdminAuthRuleSpec("authenticate-admin", spec), "dotless read-only template NOT modified");
    CHECK(!findAdminAuthRuleSpec("system.login.console", spec), "system.login.console NOT in admin rules");

    // 2b. stockRuleAllowsRoot preserves allow-root=true/false and class="rule" is-root / root-or-*
    CHECK(stockRuleAllowsRoot(true, true, {}, false), "explicit allow-root=true");
    CHECK(!stockRuleAllowsRoot(true, false, {}, true), "explicit allow-root=false");
    CHECK(stockRuleAllowsRoot(false, false, {"is-root", "entitled-admin-or-authenticate-admin-nonshared"}, false),
          "class=rule with is-root preserves root bypass");
    CHECK(stockRuleAllowsRoot(false, false, {"root-or-entitled-admin-or-app-specific-admin"}, false),
          "class=rule with root-or-* preserves root bypass");

    // 3. Modified-rule detector (prevents overwriting clean stock backups!)
    CHECK(!isAdminAuthPlistAlreadyModified("system.privilege.admin", "user", {}, {}), "stock system.privilege.admin clean");
    CHECK(!isAdminAuthPlistAlreadyModified("com.apple.ServiceManagement.daemons.modify", "rule", {},
                                           {"is-root", "entitled-admin-or-authenticate-admin-nonshared"}),
          "stock daemons.modify rule clean");
    CHECK(isAdminAuthPlistAlreadyModified("system.privilege.admin", "rule", {}, {"is-root", kCustomAdminRuleNonShared}),
          "modified system.privilege.admin detected");
    CHECK(isAdminAuthPlistAlreadyModified("system.preferences", "rule", {}, {"is-root", kCustomAdminRuleShared}),
          "modified system.preferences detected");
    CHECK(isAdminAuthPlistAlreadyModified("org.unixnu.babylon.admin-auth", "evaluate-mechanisms", {kAdminAuthMechanism}, {}),
          "custom mechanism rule detected");

    // 4. Admin & Session-Owner Policy Gate (group/owner + lockout strictness)
    AdminAuthPolicyInput base;
    base.scope = AdminAuthScope::AdminGroup;
    base.isSecurityAgentHelper = true;
    base.isFingerprintPath = true;
    base.userIsAdmin = true;
    base.userIsSessionOwner = false;
    base.fpPolicy.vaultFingerprintEnabled = true;
    base.fpPolicy.fpSlotPresent = true;
    base.fpPolicy.fpKeyPresent = true;
    base.fpPolicy.fpDbEnrolled = true;
    base.fpPolicy.ownerUidMatches = true;
    base.fpPolicy.isSecurityAgentHelper = true;
    base.fpPolicy.fpSessionFails = 0u;
    base.fpPolicy.lockout.allowed = true;
    base.fpPolicy.lockout.cooldownRemaining = 0u;
    base.fpPolicy.lockout.forceNativePassword = false;

    CHECK(evaluateAdminAuthPolicy(base).allowed, "admin fp allowed when all preconditions hold");
    {
        auto in = base; in.isSecurityAgentHelper = false;
        auto d = evaluateAdminAuthPolicy(in);
        CHECK(!d.allowed && std::strcmp(d.reason, "unauthorized") == 0, "rejects non-SecurityAgentHelper");
    }
    {
        auto in = base; in.userIsAdmin = false;
        auto d = evaluateAdminAuthPolicy(in);
        CHECK(!d.allowed && std::strcmp(d.reason, "not_admin") == 0, "rejects non-admin user");
    }
    {
        auto in = base; in.scope = AdminAuthScope::SessionOwner; in.userIsSessionOwner = false;
        auto d = evaluateAdminAuthPolicy(in);
        CHECK(!d.allowed && std::strcmp(d.reason, "not_session_owner") == 0, "rejects non-session-owner");
        in.userIsSessionOwner = true;
        CHECK(evaluateAdminAuthPolicy(in).allowed, "session-owner fp allowed when owner matches");
    }
    {
        auto in = base; in.fpPolicy.lockout.forceNativePassword = true;
        auto d = evaluateAdminAuthPolicy(in);
        CHECK(!d.allowed && std::strcmp(d.reason, "force_native") == 0, "admin fp NEVER bypasses forceNativePassword");
    }
    {
        auto in = base; in.fpPolicy.lockout.allowed = false; in.fpPolicy.lockout.cooldownRemaining = 30u;
        auto d = evaluateAdminAuthPolicy(in);
        CHECK(!d.allowed && std::strcmp(d.reason, "cooldown") == 0, "admin fp NEVER bypasses cooldown");
    }
    {
        auto in = base; in.isFingerprintPath = false; in.fpPolicy.fpSessionFails = kMaxFingerprintSessionFails;
        in.fpPolicy.lockout.forceNativePassword = true;
        CHECK(evaluateAdminAuthPolicy(in).allowed, "manual admin password still allowed when fp locked out");
        in.userIsAdmin = false;
        CHECK(!evaluateAdminAuthPolicy(in).allowed, "manual admin password still enforces admin group");
    }

    // 5. Prompt subtitle formatting
    CHECK(formatAdminPromptSubtitle("安装 Homebrew", "system.privilege.admin", "", false) == "安装 Homebrew", "explicit prompt preserved");
    CHECK(formatAdminPromptSubtitle("", "system.preferences", "", false).find("系统设置") != std::string::npos, "preferences subtitle");
    CHECK(formatAdminPromptSubtitle("", "authenticate-session-owner", "", true).find("会话") != std::string::npos, "session-owner subtitle");
    ++gPassed;
}

int main() {
    testCryptoHashAndPbkdf2();
    testAes256GcmVectors();
    testPinAndPatternNormalization();
    testVaultAndLockoutForBabylon();
    testFingerprintSlotAndPolicyForBabylon();
    testAdminAuthRulesAndPolicyForBabylon();
    if (gFailed > 0) {
        std::fprintf(stderr, "BABYLON UNLOCK HOST TEST FAILED: %d passed, %d failed\n", gPassed, gFailed);
        return 1;
    }
    std::printf("PASS: babylon_unlock_host_test (%d/6 suites, RFC/FIPS/NIST + 3x3 Pattern + PIN Vault + Fingerprint + AdminAuth Rules/Policy + Lockout + ASan/UBSan)\n", gPassed);
    return 0;
}
