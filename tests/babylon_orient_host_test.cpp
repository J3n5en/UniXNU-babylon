// SPDX-License-Identifier: BSD-2-Clause-Patent
// Mac-host ASan+UBSan unit test suite for package/BabylonSensorsProto.h:
//   1. OPDSNSR1 flat RO archive packing/lookup & corruption guards
//   2. Xiaomi MIX Fold 3 (babylon) DSP path mapping (vendor/odm/persist/soc0)
//   3. FastRPC buffer marshalling & SM8550 compute-cb@3 SID constants
//   4. QRTR v1 RESUME_TX flow-control packet format
//   5. QMI SNS_CLIENT_SVC (0x190) Nanopb codec (SUID, accel, hinge_angle, hall)
//   6. 4-way Auto-Rotation debounce state machine
//   7. Foldable hinge_angle hysteresis (25/45 deg, 300 ms dwell) & Hall fallback
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../package/BabylonSensorsProto.h"

using namespace babylon_sensors;

static int gFails = 0;

#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
        gFails++; \
    } \
} while (0)

static std::vector<uint8_t> makeSyntheticArchive(const std::vector<std::pair<std::string, std::string>> &items) {
    const uint32_t count = static_cast<uint32_t>(items.size());
    const uint32_t dataStart = kRegHeaderSize + count * kRegEntrySize;
    uint32_t cursor = (dataStart + 3u) & ~3u;
    std::vector<uint8_t> table(count * kRegEntrySize, 0u);
    std::vector<uint8_t> payload(cursor - dataStart, 0u);

    for (uint32_t i = 0; i < count; ++i) {
        const auto &kv = items[i];
        uint8_t *ent = table.data() + static_cast<size_t>(i) * kRegEntrySize;
        std::memcpy(ent, kv.first.data(), kv.first.size());
        wrLe32(ent + 96u, cursor);
        wrLe32(ent + 100u, static_cast<uint32_t>(kv.second.size()));
        payload.insert(payload.end(), kv.second.begin(), kv.second.end());
        cursor += static_cast<uint32_t>(kv.second.size());
        uint32_t pad = (4u - (cursor & 3u)) & 3u;
        payload.insert(payload.end(), pad, 0u);
        cursor += pad;
    }

    std::vector<uint8_t> out(kRegHeaderSize, 0u);
    std::memcpy(out.data(), "OPDSNSR1", 8u);
    wrLe32(out.data() + 8u, count);
    wrLe32(out.data() + 12u, cursor);
    out.insert(out.end(), table.begin(), table.end());
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

static void testPathMappingAndArchive() {
    char vpath[128];
    bool isDir = false;

    CHECK(!mapDspPathToVirtual(nullptr, "/mnt/vendor/persist/../etc/passwd", vpath, sizeof(vpath), &isDir),
          "path traversal must be rejected");
    CHECK(mapDspPathToVirtual(nullptr, "/vendor/etc/sensors/sns_reg_config", vpath, sizeof(vpath), &isDir),
          "sns_reg_config maps");
    CHECK(!isDir && std::strcmp(vpath, "sensors/sns_reg.conf") == 0, "sns_reg.conf exact");

    CHECK(mapDspPathToVirtual(nullptr, "/vendor/etc/sensors/config/babylon_hinge_angle_0.json",
                              vpath, sizeof(vpath), &isDir), "vendor config maps");
    CHECK(!isDir && std::strcmp(vpath, "sensors/config/babylon_hinge_angle_0.json") == 0, "vendor config exact");

    CHECK(mapDspPathToVirtual(nullptr, "/odm/etc/sensors/config/xiaomi_fold.json",
                              vpath, sizeof(vpath), &isDir), "odm/etc/sensors/config maps");
    CHECK(!isDir && std::strcmp(vpath, "odm/sensors/config/xiaomi_fold.json") == 0, "odm sensors config exact");

    CHECK(mapDspPathToVirtual(nullptr, "/odm/etc/sensor/config/json_list",
                              vpath, sizeof(vpath), &isDir), "odm/etc/sensor/config maps");
    CHECK(!isDir && std::strcmp(vpath, "odm/config/json_list") == 0, "odm sensor config exact");

    CHECK(mapDspPathToVirtual(nullptr, "/mnt/vendor/persist/sensors/registry/registry/lsm6dso_0_platform.orient",
                              vpath, sizeof(vpath), &isDir), "persist registry maps");
    CHECK(!isDir && std::strcmp(vpath, "sensors/registry/lsm6dso_0_platform.orient") == 0, "persist registry exact");

    CHECK(mapDspPathToVirtual(nullptr, "/persist/sensors/registry/sns_reg_version",
                              vpath, sizeof(vpath), &isDir), "legacy /persist regroot maps");
    CHECK(!isDir && std::strcmp(vpath, "sensors/regroot/sns_reg_version") == 0, "regroot exact");

    CHECK(mapDspPathToVirtual(nullptr, "/mnt/vendor/persist/sensors/sensors_list.txt",
                              vpath, sizeof(vpath), &isDir), "persist sensors_list.txt maps");
    CHECK(!isDir && std::strcmp(vpath, "sensors/persist/sensors_list.txt") == 0, "persist sensors_list exact");

    CHECK(mapDspPathToVirtual(nullptr, "/mnt/vendor/persist/sensors/lightSensorCali.json",
                              vpath, sizeof(vpath), &isDir), "persist lightSensorCali.json maps");
    CHECK(!isDir && std::strcmp(vpath, "sensors/persist/lightSensorCali.json") == 0, "persist cali exact");

    CHECK(mapDspPathToVirtual(nullptr, "/vendor/etc/sensors/hals.conf",
                              vpath, sizeof(vpath), &isDir), "vendor hals.conf maps");
    CHECK(!isDir && std::strcmp(vpath, "sensors/vendor/hals.conf") == 0, "vendor hals.conf exact");

    CHECK(mapDspPathToVirtual(nullptr, "/sys/devices/soc0/soc_id", vpath, sizeof(vpath), &isDir), "soc_id maps");
    CHECK(!isDir && std::strcmp(vpath, "socinfo/soc_id") == 0, "soc_id exact");

    CHECK(mapDspPathToVirtual(nullptr, "/odm/etc/sensors/config/", vpath, sizeof(vpath), &isDir), "odm dir maps");
    CHECK(isDir, "odm dir marked isDir");

    // Sorted lexicographically
    auto blob = makeSyntheticArchive({
        { "odm/sensors/config/xiaomi_fold.json", "{\"hinge\":true}" },
        { "sensors/registry/sns_hinge_angle_0.config", "angle_cfg" },
        { "sensors/sns_reg.conf", "version=1\n" },
        { "socinfo/soc_id", "519\n" },
    });
    const uint8_t *data = nullptr;
    uint32_t sz = 0;
    CHECK(lookupSensorRegFile(blob.data(), blob.size(), "socinfo/soc_id", &data, &sz) &&
          sz == 4u && std::memcmp(data, "519\n", 4) == 0, "lookup SM8550 soc_id=519");
    CHECK(lookupSensorRegFile(blob.data(), blob.size(), "odm/sensors/config/xiaomi_fold.json", &data, &sz) &&
          sz == 14u, "lookup odm xiaomi_fold.json");
    CHECK(lookupSensorRegFile(blob.data(), blob.size(), "sensors/registry/sns_hinge_angle_0.config", &data, &sz) &&
          sz == 9u, "lookup hinge config");
    CHECK(!lookupSensorRegFile(blob.data(), blob.size(), "sensors/registry/missing", &data, &sz),
          "missing entry returns false");

    // Bad magic guard
    blob[0] = 'X';
    CHECK(!lookupSensorRegFile(blob.data(), blob.size(), "socinfo/soc_id", &data, &sz), "bad magic rejected");
}

static void testFastRpcAndSids() {
    CHECK(kSm8550FastRpcSids[0] == 0x1003u && kSm8550FastRpcSids[1] == 0x1083u &&
          kSm8550FastRpcSids[2] == 0x1063u, "SM8550 compute-cb@3 SIDs match sm8550.dtsi");
    CHECK(kSm8550FastRpcAltSids[0] == 0x1005u && kSm8550FastRpcAltSids[1] == 0x1085u &&
          kSm8550FastRpcAltSids[2] == 0x1065u, "babylon compute-cb12 shared-cb SID=5 fallback");
    CHECK(kFrpcSessionSid == 3u && kFrpcAltSessionSid == 5u && kFrpcSidPos == 32u && kFrpcRmidAttachSns == 8u,
          "SM8550 FastRPC default_soc_data uses sid_pos=32");
    CHECK((0xd0020000ULL | (static_cast<uint64_t>(kFrpcSessionSid) << kFrpcSidPos)) == 0x00000003d0020000ULL,
          "SM8550 FastRPC DSP addr = 0x3_d0020000");

    uint32_t a = 0x12345678u;
    const char *s = "apps_std";
    const void *ptrs[3] = { &a, nullptr, s };
    uint32_t sizes[3]   = { 4u, 0u, 9u };
    uint8_t buf[128];
    uint32_t encLen = frpcEnc(buf, sizeof(buf), ptrs, sizes, 3u);
    CHECK(encLen > 20u, "frpcEnc non-zero");

    const uint8_t *outP[8] = {};
    uint32_t outS[8] = {};
    CHECK(frpcDec(buf, encLen, 3u, outP, outS) == 3u, "frpcDec got 3 buffers");
    CHECK(outS[0] == 4u && rdLe32(outP[0]) == 0x12345678u, "buf0 round-trip");
    CHECK(outS[1] == 0u, "buf1 zero-len round-trip");
    CHECK(outS[2] == 9u && std::strcmp(reinterpret_cast<const char *>(outP[2]), "apps_std") == 0, "buf2 round-trip");
}

static void testQrtrResumeTx() {
    uint8_t rtx[52];
    CHECK(buildQrtrResumeTx(1u, 5u, 0x1au, kSnsClientPort, rtx) == 52u, "RESUME_TX 52B");
    CHECK(rdLe32(rtx + 0)  == kQrtrVer1,        "version 1");
    CHECK(rdLe32(rtx + 4)  == kQrtrTypeResume,  "type RESUME_TX");
    CHECK(rdLe32(rtx + 8)  == 1u,               "hdr srcNode=local(1)");
    CHECK(rdLe32(rtx + 12) == kSnsClientPort,   "hdr srcPort=localPort");
    CHECK(rdLe32(rtx + 24) == 5u,               "hdr dstNode=adsp(5)");
    CHECK(rdLe32(rtx + 28) == 0x1au,            "hdr dstPort=remotePort");
    CHECK(rdLe32(rtx + 32) == kQrtrTypeResume,  "ctrl cmd RESUME_TX");
    CHECK(rdLe32(rtx + 36) == 1u,               "ctrl payload carries localNode(1)");
    CHECK(rdLe32(rtx + 40) == kSnsClientPort,   "ctrl payload carries localPort(0x4201)");
}

static uint32_t buildSyntheticInd(uint64_t suidLo, uint64_t suidHi, uint32_t evMsgId,
                                  const uint8_t *evPay, uint32_t evPayLen, uint8_t out[256]) {
    uint8_t evBuf[96];
    uint32_t ep = 0;
    evBuf[ep++] = 0x0du; wrLe32(evBuf + ep, evMsgId); ep += 4;
    evBuf[ep++] = 0x11u; wrLe64(evBuf + ep, 999999ULL); ep += 8;
    evBuf[ep++] = 0x1au; evBuf[ep++] = static_cast<uint8_t>(evPayLen);
    std::memcpy(evBuf + ep, evPay, evPayLen); ep += evPayLen;

    uint8_t pb[160];
    uint32_t pp = 0;
    pb[pp++] = 0x0au; pb[pp++] = 18u;
    pb[pp++] = 0x09u; wrLe64(pb + pp, suidLo); pp += 8;
    pb[pp++] = 0x11u; wrLe64(pb + pp, suidHi); pp += 8;
    pb[pp++] = 0x12u; pb[pp++] = static_cast<uint8_t>(ep);
    std::memcpy(pb + pp, evBuf, ep); pp += ep;

    uint32_t ip = 0;
    out[ip++] = kQmiFlagInd;
    wrLe16(out + ip, 1u); ip += 2;
    wrLe16(out + ip, kSnsMsgIndLarge); ip += 2;
    wrLe16(out + ip, static_cast<uint16_t>(11u + 5u + pp)); ip += 2;
    out[ip++] = 0x01u; wrLe16(out + ip, 8u); ip += 2; wrLe64(out + ip, 1ULL); ip += 8;
    out[ip++] = 0x02u; wrLe16(out + ip, static_cast<uint16_t>(2u + pp)); ip += 2;
    wrLe16(out + ip, static_cast<uint16_t>(pp)); ip += 2;
    std::memcpy(out + ip, pb, pp); ip += pp;
    return ip;
}

static void testSnsQmiCodec() {
    CHECK(floatBitsFromUint(10u) == 0x41200000u, "10.0f bits");
    CHECK(floatBitsToMilli(0x43340000u) == 180000, "180.0f -> 180000 mdeg");
    CHECK(floatBitsToMilli(0x41c80000u) == 25000,  "25.0f -> 25000 mdeg");
    CHECK(floatBitsToMilli(0x42340000u) == 45000,  "45.0f -> 45000 mdeg");
    CHECK(floatBitsToMilli(0x7fc00000u) == 0 && !floatBitsIsFinite(0x7fc00000u), "NaN non-finite");

    uint8_t qmi[200];
    CHECK(buildSnsSuidQuery(1u, "hinge_angle", qmi, sizeof(qmi)) > 45u, "hinge_angle SUID query valid");
    CHECK(buildSnsOnChangeReq(2u, 11u, 22u, qmi, sizeof(qmi)) > 35u, "OnChange req valid");
    CHECK(buildSnsStreamReq(3u, 11u, 22u, 10u, qmi, sizeof(qmi)) > 40u, "Stream req valid");
    CHECK(buildSnsDisableReq(4u, 11u, 22u, qmi, sizeof(qmi)) > 35u, "Disable req valid");

    // 1. Hinge angle measurement indication (178.5 deg = 0x43328000)
    uint8_t hPay[12];
    uint32_t hp = 0;
    hPay[hp++] = 0x0du; wrLe32(hPay + hp, 0x43328000u); hp += 4; // f1 fixed32 float 178.5f
    hPay[hp++] = 0x10u; hPay[hp++] = 3u;                         // f2 accuracy = 3
    uint8_t ind[256];
    uint32_t ilen = buildSyntheticInd(0x1111ULL, 0x2222ULL, kSnsEventMeasurement, hPay, hp, ind);
    uint64_t lo = 0, hi = 0;
    SnsIndEvent evs[4];
    CHECK(parseSnsQmiIndication(ind, ilen, &lo, &hi, evs, 4u) == 1u, "parsed hinge measurement");
    CHECK(lo == 0x1111ULL && hi == 0x2222ULL, "hinge SUID matched");
    CHECK(evs[0].isMeas && evs[0].meas.count == 1u && (evs[0].meas.finiteMask & 1u) != 0u, "hinge finite");
    CHECK(evs[0].meas.milli[0] == 178500, "178.5 deg -> 178500 mdeg");

    // 2. Hall event indication (msgId=770, NEAR=1)
    uint8_t hallPay[4] = { 0x08u, 0x01u };
    ilen = buildSyntheticInd(0x3333ULL, 0x4444ULL, kSnsEventHall, hallPay, 2u, ind);
    CHECK(parseSnsQmiIndication(ind, ilen, &lo, &hi, evs, 4u) == 1u, "parsed hall event");
    CHECK(evs[0].isHall && evs[0].hallEventType == 1u, "hall NEAR=1 decoded");

    // 3. Device orient event indication (msgId=776, enum state=1 -> swapLr=1, rotOffset=1 maps to 0/0 deg)
    uint8_t doPay1[2] = { 0x08u, 0x01u };
    ilen = buildSyntheticInd(0x7777ULL, 0x8888ULL, kSnsEventDevOrient, doPay1, 2u, ind);
    CHECK(parseSnsQmiIndication(ind, ilen, &lo, &hi, evs, 4u) == 1u, "parsed devOrient 776 state=1");
    CHECK(evs[0].isDevOrient && evs[0].devOrientState == 1, "devOrient state=1 decoded");
    CHECK(mapDeviceOrientMilli(evs[0].devOrientState * 1000, false, 1u, 1u) == 0, "devOrient 1 -> 0 deg (+X up)");

    // 4. Device orient event indication (msgId=776, state=-1 UNKNOWN encoded as 10-byte two's-complement varint)
    uint8_t doPayUnk[11] = {
        0x08u, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0x01u
    };
    ilen = buildSyntheticInd(0x7777ULL, 0x8888ULL, kSnsEventDevOrient, doPayUnk, sizeof(doPayUnk), ind);
    CHECK(parseSnsQmiIndication(ind, ilen, &lo, &hi, evs, 4u) == 1u, "parsed devOrient 776 state=-1");
    CHECK(evs[0].isDevOrient && evs[0].devOrientState == -1, "devOrient -1 maps to unknown (-1)");
    CHECK(mapDeviceOrientMilli(evs[0].devOrientState * 1000, false, 1u) == -1, "devOrient unknown ignored");
}

static void testOrientDebounce() {
    OrientFilterState st;
    orientFilterInit(st);

    for (uint64_t t = 0; t <= 1000; t += 100) {
        CHECK(!orientFilterUpdateAccel(st, 300, 100, 9800, t), "flat holds");
    }
    CHECK(st.currentOrient == -1 && st.rejectedFlat > 0, "flat deadzone works");

    // MIX Fold 3 inner panel native 0 deg: +X up (rotOffset=1)
    bool changed = false;
    for (uint64_t t = 1100; t <= 1600; t += 100) {
        if (orientFilterUpdateAccel(st, 9807, 0, 0, t)) changed = true;
    }
    CHECK(changed && st.currentOrient == 0, "+X up -> inner native 0 deg (rotOffset=1)");

    // 45-degree diagonal wiggle must not oscillate
    for (int i = 0; i < 16; ++i) {
        int32_t ax = (i & 1) ? 7500 : 6300;
        int32_t ay = (i & 1) ? 6300 : 7500;
        CHECK(!orientFilterUpdateAccel(st, ax, ay, 0, 2000 + static_cast<uint64_t>(i) * 100),
              "diagonal hysteresis blocks flip");
    }
    CHECK(st.currentOrient == 0, "still 0 deg after diagonal wiggle");

    // +Y up (90 deg CW, hinge vertical USB-C at bottom) -> orient 1 (90 deg)
    changed = false;
    for (uint64_t t = 5000; t <= 5600; t += 100) {
        if (orientFilterUpdateAccel(st, 0, 9807, 0, t)) changed = true;
    }
    CHECK(changed && st.currentOrient == 1, "+Y up -> macOS 90 deg (rotOffset=1)");

    // -X up (upside-down 180 deg) -> orient 2 (180 deg)
    changed = false;
    for (uint64_t t = 7000; t <= 7600; t += 100) {
        if (orientFilterUpdateAccel(st, -9807, 0, 0, t)) changed = true;
    }
    CHECK(changed && st.currentOrient == 2, "-X up -> macOS 180 deg (rotOffset=1)");

    // -Y up (90 deg CCW / 270 deg CW) -> orient 3 (270 deg)
    changed = false;
    for (uint64_t t = 9000; t <= 9600; t += 100) {
        if (orientFilterUpdateAccel(st, 0, -9807, 0, t)) changed = true;
    }
    CHECK(changed && st.currentOrient == 3, "-Y up -> macOS 270 deg (rotOffset=1)");

    // 4-way device_orient mapping matches accel with swapLr=1, rotOffset=1
    CHECK(mapDeviceOrientMilli(1000, false, 1, 1) == 0, "DO 1 (+X up) -> 0 deg");
    CHECK(mapDeviceOrientMilli(0,    false, 1, 1) == 1, "DO 0 (+Y up) -> 90 deg");
    CHECK(mapDeviceOrientMilli(3000, false, 1, 1) == 2, "DO 3 (-X up) -> 180 deg");
    CHECK(mapDeviceOrientMilli(2000, false, 1, 1) == 3, "DO 2 (-Y up) -> 270 deg");
    CHECK(mapDeviceOrientMilli(4000, false, 1, 1) == -1, "DO 4 (FLAT) -> -1");

    // Deadlock-breaker: subscribed device_orient with 0 valid samples MUST NOT block accel fallback
    CHECK(shouldAccelFallbackOrient(0u, 0u),  "auto mode + do_n==0 allows accel fallback");
    CHECK(!shouldAccelFallbackOrient(0u, 1u), "auto mode + do_n>0 defers to device_orient");
    CHECK(!shouldAccelFallbackOrient(1u, 0u), "device_orient-only mode blocks accel");
    CHECK(shouldAccelFallbackOrient(2u, 5u),  "accel-forced mode always allows accel");
}

static void testHingeHysteresis() {
    HingeFilterState st;
    hingeFilterInit(st, false); // booted unfolded (inner screen)

    // 1. Initial steady open at 178 deg -> no spurious action
    CHECK(hingeFilterUpdateAngle(st, 178000, true, 1000) == kHingeActionNone, "initial 178 deg quiet");
    CHECK(!st.closed && st.initialized && st.hasLiveAngle, "initialized open");

    // 2. Flex / tent mode wiggle across deadband (26 deg .. 44 deg) -> NEVER oscillates
    for (int i = 0; i < 20; ++i) {
        int32_t deg = (i & 1) ? 26000 : 44000;
        CHECK(hingeFilterUpdateAngle(st, deg, true, 1500 + static_cast<uint64_t>(i) * 100) == kHingeActionNone,
              "deadband 26..44 deg must hold open");
    }
    CHECK(!st.closed && st.rejectedDeadband == 20u, "deadband rejected all 20");

    // 3. Brief dip to 15 deg (< 120 ms) then back to 60 deg -> ignored
    CHECK(hingeFilterUpdateAngle(st, 15000, true, 4000) == kHingeActionNone, "start fold dwell");
    CHECK(hingeFilterUpdateAngle(st, 15000, true, 4080) == kHingeActionNone, "80ms < 120ms dwell");
    CHECK(hingeFilterUpdateAngle(st, 60000, true, 4110) == kHingeActionNone, "bounce back cancels fold");
    CHECK(!st.closed, "still open after brief dip");

    // 4. Sustained fold to 10 deg for >= 120 ms -> FOLD OUTER!
    CHECK(hingeFilterUpdateAngle(st, 10000, true, 5000) == kHingeActionNone, "t=5000 start fold");
    CHECK(hingeFilterUpdateAngle(st,  8000, true, 5080) == kHingeActionNone, "t=5080 still dwelling");
    CHECK(hingeFilterUpdateAngle(st,  5000, true, 5120) == kHingeActionFoldOuter, "t=5120 commits fold outer");
    CHECK(st.closed && st.foldCount == 1u && st.seq == 1u, "state is folded");

    // 5. Partial unfold to 40 deg (inside deadband < 45 deg) -> stays folded
    for (uint64_t t = 6000; t <= 6800; t += 100) {
        CHECK(hingeFilterUpdateAngle(st, 40000, true, t) == kHingeActionNone, "40 deg stays folded");
    }
    CHECK(st.closed, "40 deg preserved folded");

    // 6. Unfold to 55 deg for >= 120 ms -> UNFOLD INNER!
    CHECK(hingeFilterUpdateAngle(st, 55000, true, 7000) == kHingeActionNone, "t=7000 start unfold");
    CHECK(hingeFilterUpdateAngle(st, 80000, true, 7090) == kHingeActionNone, "t=7090 still dwelling");
    CHECK(hingeFilterUpdateAngle(st, 90000, true, 7120) == kHingeActionUnfoldInner, "t=7120 commits unfold inner");
    CHECK(!st.closed && st.unfoldCount == 1u && st.seq == 2u, "state is unfolded");

    // 7. Invalid / NaN / out-of-range samples rejected cleanly
    CHECK(hingeFilterUpdateAngle(st, -5000,  true,  8000) == kHingeActionNone, "negative angle rejected");
    CHECK(hingeFilterUpdateAngle(st, 250000, true,  8100) == kHingeActionNone, ">185 deg rejected");
    CHECK(hingeFilterUpdateAngle(st, 0,      false, 8200) == kHingeActionNone, "NaN rejected");
    CHECK(st.rejectedInvalid == 3u && !st.closed, "3 invalid rejected, state intact");

    // 8. Hall fallback ignored while live hinge_angle is active
    CHECK(hingeFilterUpdateHall(st, true, 9000) == kHingeActionNone, "hall ignored when live angle present");
    CHECK(!st.closed, "hall did not override live angle");

    // 9. Hall-only fallback (fresh state with no hinge_angle)
    HingeFilterState hs;
    hingeFilterInit(hs, false);
    CHECK(hingeFilterUpdateHall(hs, false, 1000) == kHingeActionNone, "hall init open quiet");
    CHECK(hingeFilterUpdateHall(hs, true,  1050) == kHingeActionNone, "hall 50ms < 150ms debounced");
    CHECK(hingeFilterUpdateHall(hs, true,  1200) == kHingeActionFoldOuter, "hall >=150ms folds outer");
    CHECK(hs.closed, "hall folded state");
    CHECK(hingeFilterUpdateHall(hs, false, 1400) == kHingeActionUnfoldInner, "hall >=150ms unfolds inner");
    CHECK(!hs.closed, "hall unfolded state");

    // 10. Runtime auto_fold switch gate
    CHECK(evalAutoFoldSwitch(false, kHingeActionFoldOuter)   == -1, "auto_fold=0 blocks fold switch");
    CHECK(evalAutoFoldSwitch(false, kHingeActionUnfoldInner) == -1, "auto_fold=0 blocks unfold switch");
    CHECK(evalAutoFoldSwitch(true,  kHingeActionNone)        == -1, "auto_fold=1 ignores none");
    CHECK(evalAutoFoldSwitch(true,  kHingeActionFoldOuter)   ==  1, "auto_fold=1 fold -> outer(1)");
    CHECK(evalAutoFoldSwitch(true,  kHingeActionUnfoldInner) ==  0, "auto_fold=1 unfold -> inner(0)");

    // 11. On-change single-sample stationary dwell confirmation via hingeFilterTick()
    HingeFilterState ts;
    hingeFilterInit(ts, true); // folded closed before sleep
    CHECK(hingeFilterUpdateAngle(ts, 1000, true, 1000) == kHingeActionNone, "folded 1 deg quiet");
    // Wake re-subscribe pushes ONE static 180 deg sample and stops emitting
    CHECK(hingeFilterUpdateAngle(ts, 180000, true, 2000) == kHingeActionNone, "single 180 deg starts dwell");
    CHECK(ts.candClosed == 0, "candClosed pending open");
    CHECK(hingeFilterTick(ts, 2080) == kHingeActionNone, "tick at +80ms < 120ms waits");
    CHECK(ts.closed, "still closed at +80ms");
    CHECK(hingeFilterTick(ts, 2120) == kHingeActionUnfoldInner, "tick at +120ms commits unfold inner");
    CHECK(!ts.closed && ts.candClosed == -1 && ts.unfoldCount == 1u, "unfolded via dwell tick");
    CHECK(hingeFilterTick(ts, 2500) == kHingeActionNone, "subsequent tick is idempotent");
    // Single stationary 2 deg sample commits fold outer via tick
    CHECK(hingeFilterUpdateAngle(ts, 2000, true, 3000) == kHingeActionNone, "single 2 deg starts fold dwell");
    CHECK(hingeFilterTick(ts, 3130) == kHingeActionFoldOuter, "tick at +130ms commits fold outer");
    CHECK(ts.closed && ts.foldCount == 1u, "folded via dwell tick");
    // Bounce back into deadband cancels candidate so later tick does nothing
    CHECK(hingeFilterUpdateAngle(ts, 120000, true, 4000) == kHingeActionNone, "open cand started");
    CHECK(hingeFilterUpdateAngle(ts, 35000,  true, 4050) == kHingeActionNone, "deadband cancels cand");
    CHECK(hingeFilterTick(ts, 4500) == kHingeActionNone, "cancelled cand never fires on tick");
    CHECK(ts.closed, "remained folded after deadband cancel");
}

static void testAlsDecodeAndFilter() {
    // 1. QMI 0x190 ambient_light / ambient_light_sec / digital_hall_switch SUID queries
    uint8_t qmi[200];
    CHECK(buildSnsSuidQuery(5u, "ambient_light", qmi, sizeof(qmi), false) > 45u, "ambient_light SUID query valid");
    CHECK(buildSnsSuidQuery(6u, "ambient_light_sec", qmi, sizeof(qmi), false) > 45u, "ambient_light_sec SUID query valid");
    CHECK(buildSnsSuidQuery(7u, "digital_hall_switch", qmi, sizeof(qmi), true) > 45u, "digital_hall_switch SUID query valid");

    uint8_t alsPay[12];
    uint32_t ap = 0;
    alsPay[ap++] = 0x0du; wrLe32(alsPay + ap, 0x43396666u); ap += 4; // 185.4f
    alsPay[ap++] = 0x10u; alsPay[ap++] = 3u;                         // accuracy=3
    uint8_t ind[256];
    uint32_t ilen = buildSyntheticInd(0x5555ULL, 0x6666ULL, kSnsEventMeasurement, alsPay, ap, ind);
    uint64_t lo = 0, hi = 0;
    SnsIndEvent evs[4];
    CHECK(parseSnsQmiIndication(ind, ilen, &lo, &hi, evs, 4u) == 1u, "parsed ALS measurement");
    CHECK(evs[0].isMeas && evs[0].meas.count == 1u && (evs[0].meas.finiteMask & 1u) != 0u, "ALS finite");
    CHECK(evs[0].meas.milli[0] >= 185390 && evs[0].meas.milli[0] <= 185410, "185.4f -> ~185400 mlux");

    // 2. ALS filter: init, valid sample, IIR smoothing, boundary & outlier rejection
    AlsFilterState st;
    alsFilterInit(st);
    CHECK(!st.valid && st.lux == 0u && st.samples == 0u, "ALS initially invalid");

    // Reject NaN / Inf / negative / >200000 lux before first valid sample
    CHECK(!alsFilterUpdate(st, 0,         false, 100), "NaN/Inf rejected");
    CHECK(!alsFilterUpdate(st, -1000,     true,  200), "negative lux rejected");
    CHECK(!alsFilterUpdate(st, 200001000, true,  300), ">200000 lux rejected");
    CHECK(!st.valid && st.rejectedInvalid == 3u && st.samples == 0u, "outliers keep ALS invalid");

    // First valid sample (185.40 lux) initializes filter directly
    CHECK(alsFilterUpdate(st, evs[0].meas.milli[0], true, 1000), "first valid ALS accepted");
    CHECK(st.valid && st.lux == 185u && st.rawX100 >= 18539u && st.rawX100 <= 18541u &&
          st.samples == 1u && st.lastSampleMs == 1000u, "first ALS exact");

    // Step to 500.00 lux -> IIR alpha=3/8 smoothly rises (~303 lux after 1 sample, approaches 500)
    CHECK(alsFilterUpdate(st, 500000, true, 1500), "step up accepted");
    CHECK(st.lux >= 295u && st.lux <= 310u && st.rawX100 == 50000u && st.samples == 2u, "IIR smoothed step");
    for (int i = 0; i < 20; ++i) {
        CHECK(alsFilterUpdate(st, 500000, true, 2000 + static_cast<uint64_t>(i) * 100), "steady 500 lux");
    }
    CHECK(st.lux == 500u, "IIR converges to 500 lux");

    // Boundary values: 0 lux and 200000 lux must be accepted without overflow
    AlsFilterState bnd;
    alsFilterInit(bnd);
    CHECK(alsFilterUpdate(bnd, 0, true, 100) && bnd.lux == 0u && bnd.rawX100 == 0u, "0 lux boundary valid");
    alsFilterInit(bnd);
    CHECK(alsFilterUpdate(bnd, 200000000, true, 200) && bnd.lux == 200000u && bnd.rawX100 == 20000000u,
          "200000 lux boundary valid");
}

static void testDirEnumAndTrace() {
    char pref[64];
    CHECK(!mapDspDirToVirtualPrefix("/mnt/vendor/persist/../etc", pref, sizeof(pref)), "dir traversal rejected");
    CHECK(!mapDspDirToVirtualPrefix("/data/vendor/sensors", pref, sizeof(pref)), "unmapped dir rejected");
    CHECK(mapDspDirToVirtualPrefix("/mnt/vendor/persist/sensors/registry/registry/", pref, sizeof(pref)) &&
          std::strcmp(pref, "sensors/registry/") == 0, "persist registry dir maps");
    CHECK(mapDspDirToVirtualPrefix("/persist/sensors/registry/registry", pref, sizeof(pref)) &&
          std::strcmp(pref, "sensors/registry/") == 0, "legacy persist registry dir maps");
    CHECK(mapDspDirToVirtualPrefix("/odm/etc/sensors/config", pref, sizeof(pref)) &&
          std::strcmp(pref, "odm/sensors/config/") == 0, "odm config dir maps");
    CHECK(mapDspDirToVirtualPrefix("/vendor/etc/sensors/config/", pref, sizeof(pref)) &&
          std::strcmp(pref, "sensors/config/") == 0, "vendor config dir maps");
    CHECK(mapDspDirToVirtualPrefix("/sys/devices/soc0", pref, sizeof(pref)) &&
          std::strcmp(pref, "socinfo/") == 0, "soc0 dir maps");

    auto blob = makeSyntheticArchive({
        { "odm/sensors/config/a.json", "{}" },
        { "odm/sensors/config/b.json", "{}" },
        { "odm/sensors/config/nested/skip.json", "{}" },
        { "sensors/registry/hinge_0", "h" },
        { "sensors/registry/lsm6dso_0", "l" },
        { "sensors/regroot/sns_reg_version", "version=14\n" },
        { "socinfo/soc_id", "519\n" },
    });

    uint32_t cur = 0u, ino = 0u;
    char name[255];
    std::vector<std::string> odmNames;
    while (iterSensorRegDir(blob.data(), blob.size(), "odm/sensors/config/", &cur, name, sizeof(name), &ino)) {
        CHECK(ino > 0u, "ino non-zero");
        odmNames.emplace_back(name);
    }
    CHECK(odmNames.size() == 2u && odmNames[0] == "a.json" && odmNames[1] == "b.json",
          "iterSensorRegDir enumerates immediate children and skips nested/");

    cur = 0u;
    std::vector<std::string> regNames;
    while (iterSensorRegDir(blob.data(), blob.size(), "sensors/registry/", &cur, name, sizeof(name), &ino)) {
        regNames.emplace_back(name);
    }
    CHECK(regNames.size() == 2u && regNames[0] == "hinge_0" && regNames[1] == "lsm6dso_0",
          "iterSensorRegDir enumerates sensors/registry/");

    // Bad magic guard
    blob[0] = 'Z';
    cur = 0u;
    CHECK(!iterSensorRegDir(blob.data(), blob.size(), "socinfo/", &cur, name, sizeof(name), &ino),
          "iterSensorRegDir rejects bad magic");

    // Trace ring truncation & abbreviation safety
    char tr[48];
    tr[0] = '\0';
    uint32_t trLen = 0u;
    appendFrpcTraceToken(tr, sizeof(tr), &trLen, 'O', "/vendor/etc/sensors/sns_reg_config");
    appendFrpcTraceToken(tr, sizeof(tr), &trLen, 'D', "sensors/registry/");
    appendFrpcTraceToken(tr, sizeof(tr), &trLen, 'X', "m31.34");
    appendFrpcTraceToken(tr, sizeof(tr), &trLen, 'M', "/mnt/vendor/persist/sensors/registry/registry/very_long_filename_that_exceeds_cap");
    CHECK(std::strstr(tr, "O:V/sns_reg_config") != nullptr, "trace abbreviates vendor path");
    CHECK(std::strstr(tr, "D:R/") != nullptr, "trace abbreviates registry dir");
    CHECK(std::strstr(tr, "X:m31.34") != nullptr, "trace records extended method");
    CHECK(trLen < sizeof(tr) && tr[trLen] == '\0', "trace bounded and NUL-terminated");

    // Optional live-packed archive verification when BABYLON_SNS_REG_BIN is set
    const char *envBin = std::getenv("BABYLON_SNS_REG_BIN");
    if (envBin && envBin[0] != '\0') {
        FILE *fp = std::fopen(envBin, "rb");
        CHECK(fp != nullptr, "open real sensors_registry.bin");
        if (fp) {
            std::fseek(fp, 0, SEEK_END);
            long sz = std::ftell(fp);
            std::fseek(fp, 0, SEEK_SET);
            std::vector<uint8_t> realBlob(static_cast<size_t>(sz));
            CHECK(std::fread(realBlob.data(), 1u, realBlob.size(), fp) == realBlob.size(), "read real archive");
            std::fclose(fp);

            auto countDir = [&](const char *vpref) -> uint32_t {
                uint32_t c = 0u, idx = 0u, inoOut = 0u;
                char nm[255];
                while (iterSensorRegDir(realBlob.data(), realBlob.size(), vpref, &idx, nm, sizeof(nm), &inoOut)) {
                    ++c;
                }
                return c;
            };
            CHECK(countDir("sensors/registry/")   == 435u, "real archive has 435 sensors/registry/* files");
            CHECK(countDir("odm/sensors/config/") == 68u,  "real archive has 68 odm/sensors/config/* files");
            CHECK(countDir("sensors/persist/")    == 14u,  "real archive has 14 sensors/persist/* files");
            CHECK(countDir("socinfo/")            == 6u,   "real archive has 6 socinfo/* files");
        }
    }
}

int main() {
    testPathMappingAndArchive();
    testFastRpcAndSids();
    testQrtrResumeTx();
    testSnsQmiCodec();
    testOrientDebounce();
    testHingeHysteresis();
    testAlsDecodeAndFilter();
    testDirEnumAndTrace();
    if (gFails == 0) {
        std::printf("babylon_orient_host_test: ALL 9 SUITES PASS\n");
        return 0;
    }
    std::fprintf(stderr, "babylon_orient_host_test: %d FAILURES\n", gFails);
    return 1;
}
