// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C Mac host ASan+UBSan unit test for SM8550 DPU 9.0 Dual-Screen DSPP PCC v4.0
// (UniXNU/drivers/GopFramebuffer/NativeDpuPcc.h).
#include "../../UniXNU/drivers/GopFramebuffer/NativeDpuPcc.h"

#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <unordered_map>

using namespace native_dpu_pcc;

namespace {

struct MockDpuMmio {
    std::unordered_map<uint32_t, uint32_t> regs;
    uint32_t barriers = 0;
    uint32_t waitUsTotal = 0;
    bool corruptReadback = false;
    bool stallFlush = false;
    unsigned clearFlushAfterPolls = 1;
    unsigned flushPolls = 0;

    uint32_t rd32(uint32_t off) {
        if (off == kCtl0Base + kCtlFlushOff || off == kCtl1Base + kCtlFlushOff) {
            if (stallFlush) return regs[off];
            if ((regs[off] & kCtlFlushDsppBit) != 0u) {
                ++flushPolls;
                if (flushPolls >= clearFlushAfterPolls) {
                    regs[off] &= ~kCtlFlushDsppBit;
                }
            }
            return regs[off];
        }
        auto it = regs.find(off);
        uint32_t val = (it != regs.end()) ? it->second : 0u;
        if (corruptReadback && (off & 0xfffu) == (kDsppPccOff & 0xfffu)) {
            return val ^ 1u;
        }
        return val;
    }

    void wr32(uint32_t off, uint32_t val) {
        regs[off] = val;
        if (off == kCtl0Base + kCtlFlushOff || off == kCtl1Base + kCtlFlushOff) {
            flushPolls = 0;
        }
    }
};

constexpr uint64_t s3132FromDouble(double v) {
    if (v >= 0.0) {
        return uint64_t(v * double(1ull << 32) + 0.5);
    }
    const uint64_t mag = uint64_t((-v) * double(1ull << 32) + 0.5);
    return (~mag) + 1ull; // two's complement
}

uint64_t s3132FromQ16(int32_t q16) {
    return uint64_t(int64_t(q16)) << 16;
}

void matrixToRawS3132(const Matrix &m, uint64_t raw[9]) {
    for (unsigned o = 0; o < 3u; ++o)
        for (unsigned i = 0; i < 3u; ++i)
            raw[o * 3u + i] = s3132FromQ16(m.m[o][i]);
}

// Construct Q16.16 Matrix from 9 SDE input-grouped 18-bit S3.15 words:
//   rIn = {R<-R, G<-R, B<-R}, gIn = {R<-G, G<-G, B<-G}, bIn = {R<-B, G<-B, B<-B}.
Matrix matrixFromSdeGolden(const uint32_t rIn[3], const uint32_t gIn[3], const uint32_t bIn[3]) {
    Matrix m{};
    for (unsigned o = 0; o < 3u; ++o) {
        m.m[o][0] = s315ToQ16(rIn[o]);
        m.m[o][1] = s315ToQ16(gIn[o]);
        m.m[o][2] = s315ToQ16(bIn[o]);
    }
    return m;
}

void testRegisterMapConstants() {
    // Verified against Linux mainline dpu_9_0_sm8550.h (base 0x54000, stride 0x2000).
    static_assert(dsppBase(0) == 0x54000u, "DSPP0 base mismatch");
    static_assert(dsppBase(1) == 0x56000u, "DSPP1 base mismatch");
    static_assert(dsppBase(2) == 0x58000u, "DSPP2 base mismatch");
    static_assert(dsppBase(3) == 0x5a000u, "DSPP3 base mismatch");

    static_assert(dsppPccBase(0) == 0x55700u, "DSPP0 PCC base mismatch");
    static_assert(dsppPccBase(1) == 0x57700u, "DSPP1 PCC base mismatch");
    static_assert(dsppPccBase(2) == 0x59700u, "DSPP2 PCC base mismatch");

    // Qualcomm SDE PCC v4.0 input-grouped offsets:
    static_assert(kPccCoeffOff[0][0] == 0x10u && kPccCoeffOff[1][0] == 0x14u && kPccCoeffOff[2][0] == 0x18u, "R-input offsets mismatch");
    static_assert(kPccCoeffOff[0][1] == 0x1cu && kPccCoeffOff[1][1] == 0x20u && kPccCoeffOff[2][1] == 0x24u, "G-input offsets mismatch");
    static_assert(kPccCoeffOff[0][2] == 0x28u && kPccCoeffOff[1][2] == 0x2cu && kPccCoeffOff[2][2] == 0x30u, "B-input offsets mismatch");

    static_assert(ctlDsppFlushOff(kCtl0Base, 0) == 0x1513cu, "CTL0 DSPP0 flush offset mismatch");
    static_assert(ctlDsppFlushOff(kCtl0Base, 1) == 0x15140u, "CTL0 DSPP1 flush offset mismatch");
    static_assert(ctlDsppFlushOff(kCtl1Base, 2) == 0x16144u, "CTL1 DSPP2 flush offset mismatch");
    static_assert(kCtlDsppPccFlushBit == 0x10u, "CTL_DSPP_n_FLUSH PCC bit must be bit 4");
    static_assert(kCtlFlushDsppBit == 0x20000000u, "CTL_FLUSH DSPP bit must be bit 29");
}

void testSdeGoldenVectorsAndTwoComplement() {
    // Golden regression vectors from dpu-m4-pcc-colour.md (input-grouped R | G | B):
    //   Vec 1 (warm):      074a0 3ff8a 3ff14 | 009af 06c84 3fca7 | 001b2 00039 05ba9
    //   Vec 2 (deep warm): 05349 3fe15 3fdb0 | 027d9 030d5 3f8c3 | 004de 00067 01125
    const uint32_t v1R[3] = {0x074a0u, 0x3ff8au, 0x3ff14u};
    const uint32_t v1G[3] = {0x009afu, 0x06c84u, 0x3fca7u};
    const uint32_t v1B[3] = {0x001b2u, 0x00039u, 0x05ba9u};

    const uint32_t v2R[3] = {0x05349u, 0x3fe15u, 0x3fdb0u};
    const uint32_t v2G[3] = {0x027d9u, 0x030d5u, 0x3f8c3u};
    const uint32_t v2B[3] = {0x004deu, 0x00067u, 0x01125u};

    auto verifyVector = [](const uint32_t rIn[3], const uint32_t gIn[3], const uint32_t bIn[3],
                           int32_t expR, int32_t expG, int32_t expB) {
        const Matrix m = matrixFromSdeGolden(rIn, gIn, bIn);
        assert(isValidMatrix(m));
        uint64_t raw[9]{};
        matrixToRawS3132(m, raw);
        Matrix decoded{};
        assert(decodeS3132(raw, decoded));
        assert(sameMatrix(decoded, m));

        // Verify unit gray response satisfies warm Night Shift R >= G >= B.
        int32_t gray[3]{};
        grayResponseMilli(decoded, gray);
        assert(gray[0] >= gray[1] && gray[1] >= gray[2]);
        assert(std::abs(gray[0] - expR) <= 2);
        assert(std::abs(gray[1] - expG) <= 2);
        assert(std::abs(gray[2] - expB) <= 2);

        // Program to mock SM8550 DSPP0+DSPP1 and verify every single 18-bit two's-complement register word!
        MockDpuMmio mmio;
        auto rd = [&](uint32_t o) { return mmio.rd32(o); };
        auto wr = [&](uint32_t o, uint32_t v) { mmio.wr32(o, v); };
        auto bar = [&]() { ++mmio.barriers; };
        auto wait = [&](uint32_t us) { mmio.waitUsTotal += us; };

        DisplayPccState st{};
        st.init(true);
        assert(st.setSlot(0u, raw));
        assert(applyToHardware(st, rd, wr, bar, wait, kInnerDsppMask, kCtl0Base, false));
        assert(st.lastOpMode == 1u);
        assert(st.lastGrayMilli[0] >= st.lastGrayMilli[1] && st.lastGrayMilli[1] >= st.lastGrayMilli[2]);

        for (unsigned d = 0; d < 2u; ++d) {
            const uint32_t base = dsppPccBase(d);
            assert(mmio.regs[base + kPccOpModeOff] == 1u);
            assert(mmio.regs[base + 0x10u] == rIn[0]); // R<-R
            assert(mmio.regs[base + 0x14u] == rIn[1]); // G<-R (negative 18-bit two's complement!)
            assert(mmio.regs[base + 0x18u] == rIn[2]); // B<-R (negative 18-bit two's complement!)
            assert(mmio.regs[base + 0x1cu] == gIn[0]); // R<-G
            assert(mmio.regs[base + 0x20u] == gIn[1]); // G<-G
            assert(mmio.regs[base + 0x24u] == gIn[2]); // B<-G (negative 18-bit two's complement!)
            assert(mmio.regs[base + 0x28u] == bIn[0]); // R<-B
            assert(mmio.regs[base + 0x2cu] == bIn[1]); // G<-B
            assert(mmio.regs[base + 0x30u] == bIn[2]); // B<-B
        }
    };

    verifyVector(v1R, v1G, v1B, 1000, 846, 683);
    verifyVector(v2R, v2G, v2B, 1000, 370, 59);
}

void testRejectAllZeroAndSingularMatrices() {
    DisplayPccState st{};
    st.init(true);

    // Seed a known good matrix first.
    const uint64_t goodRaw[9] = {
        s3132FromDouble(1.0), 0, 0,
        0, s3132FromDouble(0.9), 0,
        0, 0, s3132FromDouble(0.75),
    };
    assert(st.setSlot(0u, goodRaw));
    const Matrix before = st.effectiveMatrix();

    // 1. All-zero matrix (the real-hardware bug from swapSetColorMatrix) MUST be rejected and preserve prior state!
    const uint64_t zeroRaw[9] = {};
    assert(!st.setSlot(0u, zeroRaw));
    assert(!st.setLocation9Matrix(zeroRaw));
    assert(st.rejectedCalls == 2u);
    assert(sameMatrix(st.effectiveMatrix(), before));

    // 2. Singular matrix (rank-2: row 2 == 0, det == 0) MUST be rejected.
    const uint64_t rank2Raw[9] = {
        s3132FromDouble(1.0), 0, 0,
        0, s3132FromDouble(1.0), 0,
        0, 0, 0,
    };
    assert(!st.setSlot(1u, rank2Raw));
    assert(!st.setLocation9Matrix(rank2Raw));
    assert(sameMatrix(st.effectiveMatrix(), before));

    // 3. Near-singular matrix (|det| = 0.2^3 = 0.008 < 1/64 = 0.015625) MUST be rejected.
    const uint64_t tinyDetRaw[9] = {
        s3132FromDouble(0.2), 0, 0,
        0, s3132FromDouble(0.2), 0,
        0, 0, s3132FromDouble(0.2),
    };
    assert(!st.setSlot(2u, tinyDetRaw));
    assert(!st.setLocation9Matrix(tinyDetRaw));
    assert(sameMatrix(st.effectiveMatrix(), before));

    // 4. Out-of-range (> 4.0) rejected.
    const uint64_t hugeRaw[9] = {5ull << 32, 0, 0, 0, 1ull << 32, 0, 0, 0, 1ull << 32};
    assert(!st.setLocation9Matrix(hugeRaw));
    assert(sameMatrix(st.effectiveMatrix(), before));
}

void testBootWarmNightShiftThenOffNoBlueInversion() {
    // Regression test for real-hardware bug (#343):
    // If macOS boots with Night Shift ALREADY enabled, the very first location-9 matrix
    // is warm (e.g. Golden Vector 1: gray ~ [1000, 846, 683]).
    // When Night Shift is subsequently turned OFF (Identity or near-neutral within 1.0 +- 0.015),
    // PCC MUST return cleanly to opMode=0, gray=[1000, 1000, 1000] and NEVER invert to B > 1000!
    const uint32_t v1R[3] = {0x074a0u, 0x3ff8au, 0x3ff14u};
    const uint32_t v1G[3] = {0x009afu, 0x06c84u, 0x3fca7u};
    const uint32_t v1B[3] = {0x001b2u, 0x00039u, 0x05ba9u};
    const Matrix warm1 = matrixFromSdeGolden(v1R, v1G, v1B);
    uint64_t rawWarm1[9]{};
    matrixToRawS3132(warm1, rawWarm1);

    const uint32_t v2R[3] = {0x05349u, 0x3fe15u, 0x3fdb0u};
    const uint32_t v2G[3] = {0x027d9u, 0x030d5u, 0x3f8c3u};
    const uint32_t v2B[3] = {0x004deu, 0x00067u, 0x01125u};
    const Matrix warm2 = matrixFromSdeGolden(v2R, v2G, v2B);
    uint64_t rawWarm2[9]{};
    matrixToRawS3132(warm2, rawWarm2);

    uint64_t rawId[9]{};
    matrixToRawS3132(identity(), rawId);

    MockDpuMmio mmio;
    auto rd = [&](uint32_t o) { return mmio.rd32(o); };
    auto wr = [&](uint32_t o, uint32_t v) { mmio.wr32(o, v); };
    auto bar = [&]() { ++mmio.barriers; };
    auto wait = [&](uint32_t us) { mmio.waitUsTotal += us; };

    DisplayPccState st{};
    st.init(true);

    // 1. Boot with Night Shift already ON (first loc9 frame = warm1): Gamma-2.2 compensated (683 -> ~841)!
    assert(st.setLocation9Matrix(rawWarm1));
    assert(st.loc9Active && st.loc9Calls == 1u);
    assert(applyToHardware(st, rd, wr, bar, wait, kInnerDsppMask, kCtl0Base, false));
    assert(st.lastOpMode == 1u);
    assert(st.lastGrayMilli[0] >= st.lastGrayMilli[1] && st.lastGrayMilli[1] >= st.lastGrayMilli[2]);
    assert(std::abs(st.lastGrayMilli[0] - 1000) <= 2 && std::abs(st.lastGrayMilli[2] - 841) <= 2);

    // 2. Scrub warmer (warm2): Gamma-2.2 compensated gray response moves smoothly (59 -> ~276).
    assert(st.setLocation9Matrix(rawWarm2));
    assert(applyToHardware(st, rd, wr, bar, wait, kInnerDsppMask, kCtl0Base, false));
    assert(st.lastOpMode == 1u && st.lastGrayMilli[0] >= st.lastGrayMilli[1] && st.lastGrayMilli[1] >= st.lastGrayMilli[2]);
    assert(std::abs(st.lastGrayMilli[2] - 276) <= 2);

    // 3. Turn Night Shift OFF -> Identity: MUST bypass opMode=0, gray=[1000,1000,1000], NEVER B > 1000!
    assert(st.setLocation9Matrix(rawId));
    assert(!st.loc9Active);
    assert(applyToHardware(st, rd, wr, bar, wait, kInnerDsppMask, kCtl0Base, false));
    assert(st.lastOpMode == 0u);
    assert(mmio.regs[dsppPccBase(0) + kPccOpModeOff] == 0u);
    assert(mmio.regs[dsppPccBase(1) + kPccOpModeOff] == 0u);
    assert(st.lastGrayMilli[0] == 1000 && st.lastGrayMilli[1] == 1000 && st.lastGrayMilli[2] == 1000);
    assert(st.lastGrayMilli[2] <= 1000);

    // 4. Near-neutral diagonal within 1.0 +- 0.015 (e.g. [1000, 996, 990]) also cleanly bypasses to opMode=0!
    const Matrix nearNeutral = diagonal(fromMilli(1000), fromMilli(996), fromMilli(990));
    uint64_t rawNear[9]{};
    matrixToRawS3132(nearNeutral, rawNear);
    assert(st.setLocation9Matrix(rawNear));
    assert(!st.loc9Active);
    assert(applyToHardware(st, rd, wr, bar, wait, kInnerDsppMask, kCtl0Base, false));
    assert(st.lastOpMode == 0u && st.lastGrayMilli[2] == 1000);

    // 5. Re-enable Night Shift (warm1): activates cleanly again.
    assert(st.setLocation9Matrix(rawWarm1));
    assert(st.loc9Active);
    assert(applyToHardware(st, rd, wr, bar, wait, kInnerDsppMask, kCtl0Base, false));
    assert(st.lastOpMode == 1u && st.lastGrayMilli[0] >= st.lastGrayMilli[1] && st.lastGrayMilli[1] >= st.lastGrayMilli[2]);
}

void testGammaTableFallback() {
    uint32_t table[3 * 257]{};
    const uint32_t endGain[3] = {65536u, 58982u, 45875u}; // 1.0, 0.9, 0.7
    for (unsigned c = 0; c < 3u; ++c) {
        for (unsigned i = 0; i <= 256u; ++i) {
            table[c * 257u + i] = (endGain[c] * i + 128u) / 256u;
        }
    }
    DisplayPccState st{};
    st.init(true);
    assert(st.setGammaFallback(table, 3u * 257u));
    assert(st.gammaActive);
    Matrix eff = st.effectiveMatrix();
    assert(toMilli(eff.m[0][0]) == 1000 && toMilli(eff.m[1][1]) == 900 && toMilli(eff.m[2][2]) == 700);

    // Zero-channel gamma table must be rejected.
    uint32_t zeroTable[3 * 257]{};
    Matrix dummy{};
    assert(!decodeGammaTable(zeroTable, 3u * 257u, dummy));

    // Once location-9 or slot is active, primary matrix takes precedence over gamma fallback.
    const uint64_t slotRaw[9] = {
        s3132FromDouble(1.0), 0, 0,
        0, s3132FromDouble(0.8), 0,
        0, 0, s3132FromDouble(0.6),
    };
    assert(st.setSlot(1u, slotRaw));
    eff = st.effectiveMatrix();
    assert(toMilli(eff.m[1][1]) == 800 && toMilli(eff.m[2][2]) == 600);
}

void testDualScreenHardwareProgrammingAndBreaker() {
    MockDpuMmio mmio;
    auto rd = [&](uint32_t o) { return mmio.rd32(o); };
    auto wr = [&](uint32_t o, uint32_t v) { mmio.wr32(o, v); };
    auto bar = [&]() { ++mmio.barriers; };
    auto wait = [&](uint32_t us) { mmio.waitUsTotal += us; };

    // Inner display: CTL0 (0x15000) + DSPP0 (0x54000) + DSPP1 (0x56000), async hot-path (pollFlush=false).
    DisplayPccState inner{};
    inner.init(true);
    inner.setTestDiagonalMilli(1000, 900, 700);
    assert(applyToHardware(inner, rd, wr, bar, wait, kInnerDsppMask, kCtl0Base, false));
    assert(inner.applies == 1u && inner.lastOpMode == 1u && !inner.dirty && !inner.tripped);
    assert(mmio.waitUsTotal == 0u); // async flush must not spin-wait!
    assert(mmio.regs[dsppPccBase(0) + kPccOpModeOff] == 1u);
    assert(mmio.regs[dsppPccBase(1) + kPccOpModeOff] == 1u);
    assert(mmio.regs[ctlDsppFlushOff(kCtl0Base, 0)] == kCtlDsppPccFlushBit);
    assert(mmio.regs[ctlDsppFlushOff(kCtl0Base, 1)] == kCtlDsppPccFlushBit);
    assert(mmio.regs.find(dsppPccBase(2) + kPccOpModeOff) == mmio.regs.end());

    // Outer display: CTL1 (0x16000) + DSPP2 (0x58000), sync flush (pollFlush=true).
    DisplayPccState outer{};
    outer.init(true);
    const uint64_t slot0[9] = {s3132FromDouble(1.0), 0, 0, 0, s3132FromDouble(0.9), 0, 0, 0, s3132FromDouble(0.8)};
    const uint64_t slot3[9] = {s3132FromDouble(1.0), 0, 0, 0, s3132FromDouble(0.9), 0, 0, 0, s3132FromDouble(0.75)};
    assert(outer.setSlot(0u, slot0));
    assert(outer.setSlot(3u, slot3));
    assert(applyToHardware(outer, rd, wr, bar, wait, kOuterDsppMask, kCtl1Base, true));
    assert(outer.applies == 1u && outer.lastGrayMilli[1] == 810 && outer.lastGrayMilli[2] == 600);
    assert(mmio.regs[dsppPccBase(2) + kPccOpModeOff] == 1u);
    assert(mmio.regs[ctlDsppFlushOff(kCtl1Base, 2)] == kCtlDsppPccFlushBit);

    // 3-strike readback failure circuit breaker forces PCC_OP_MODE=0.
    mmio.corruptReadback = true;
    inner.setTestDiagonalMilli(1000, 850, 650);
    assert(!applyToHardware(inner, rd, wr, bar, wait, kInnerDsppMask, kCtl0Base, true));
    assert(!applyToHardware(inner, rd, wr, bar, wait, kInnerDsppMask, kCtl0Base, true));
    assert(!applyToHardware(inner, rd, wr, bar, wait, kInnerDsppMask, kCtl0Base, true));
    assert(inner.tripped && inner.consecFailures == 3u && inner.readbackFails == 3u);
    assert(mmio.regs[dsppPccBase(0) + kPccOpModeOff] == 0u);
    assert(mmio.regs[dsppPccBase(1) + kPccOpModeOff] == 0u);
    mmio.corruptReadback = false;

    // 3-strike flush timeout circuit breaker forces DSPP2 PCC_OP_MODE=0.
    mmio.stallFlush = true;
    outer.setTestDiagonalMilli(1000, 800, 600);
    assert(!applyToHardware(outer, rd, wr, bar, wait, kOuterDsppMask, kCtl1Base, true));
    assert(!applyToHardware(outer, rd, wr, bar, wait, kOuterDsppMask, kCtl1Base, true));
    assert(!applyToHardware(outer, rd, wr, bar, wait, kOuterDsppMask, kCtl1Base, true));
    assert(outer.tripped && outer.flushTimeouts == 3u);
    assert(mmio.regs[dsppPccBase(2) + kPccOpModeOff] == 0u);
    mmio.stallFlush = false;
}

void testControlParser() {
    assert(parseControlCmd("off\n").kind == CmdKind::Disable);
    assert(parseControlCmd("0").kind == CmdKind::Disable);
    assert(parseControlCmd("  on ").kind == CmdKind::Enable);
    assert(parseControlCmd("1").kind == CmdKind::Enable);
    auto p = parseControlCmd("test");
    assert(p.kind == CmdKind::SetTestDiag && p.r == 1000 && p.g == 900 && p.b == 700);
    assert(parseControlCmd("clear").kind == CmdKind::ClearTest);
    assert(parseControlCmd("reset").kind == CmdKind::ClearTest);
    p = parseControlCmd("1000,880,620\n");
    assert(p.kind == CmdKind::SetTestDiag && p.r == 1000 && p.g == 880 && p.b == 620);
    assert(parseControlCmd("50,900,700").kind == CmdKind::Invalid);
    assert(parseControlCmd("1000,1600,700").kind == CmdKind::Invalid);
    assert(parseControlCmd("1000,900").kind == CmdKind::Invalid);
    assert(parseControlCmd("garbage").kind == CmdKind::Invalid);
    assert(parseControlCmd("").kind == CmdKind::Invalid);
    assert(parseControlCmd(nullptr).kind == CmdKind::Invalid);
}

void testGamma22CompensationForCoreBrightness() {
    // 1. Exact Q16.16 linear-to-gamma-2.2 LUT verification (x^(1/2.2))
    assert(linearToGamma22Q16(0) == 0);
    assert(linearToGamma22Q16(-100) == 0);
    assert(linearToGamma22Q16(kOne) == kOne);
    assert(toMilli(linearToGamma22Q16(fromMilli(1000))) == 1000);
    assert(toMilli(linearToGamma22Q16(fromMilli(890))) == 948);
    assert(toMilli(linearToGamma22Q16(fromMilli(761))) == 883);
    assert(toMilli(linearToGamma22Q16(fromMilli(702))) == 851);
    assert(toMilli(linearToGamma22Q16(fromMilli(400))) == 659);
    assert(toMilli(linearToGamma22Q16(fromMilli(1100))) > 1000);

    // Strict monotonicity across [0 .. 1.25]
    int32_t prev = -1;
    for (int32_t m = 0; m <= 1250; m += 5) {
        const int32_t g = linearToGamma22Q16(fromMilli(m));
        assert(g >= prev);
        prev = g;
    }

    // 2. Identity stays exact identity (opMode=0 bypass)
    assert(isIdentity(applyGamma22Compensation(identity())));
    assert(encodeHwWords(applyGamma22Compensation(identity())).opMode == 0u);

    // 3. End-to-end CoreBrightness location=9 True Tone (4859K: 1000,890,761 -> 1000,948,883)
    //    and warm Night Shift (1000,702,400 -> 1000,851,659) through DisplayPccState!
    auto checkLoc9 = [](double r, double g, double b, int32_t expR, int32_t expG, int32_t expB) {
        const uint64_t raw[9] = {
            s3132FromDouble(r), 0, 0,
            0, s3132FromDouble(g), 0,
            0, 0, s3132FromDouble(b),
        };
        DisplayPccState st{};
        st.init(true);
        assert(st.setLocation9Matrix(raw));
        MockDpuMmio mmio;
        auto rd = [&](uint32_t o) { return mmio.rd32(o); };
        auto wr = [&](uint32_t o, uint32_t v) { mmio.wr32(o, v); };
        auto bar = [&]() { ++mmio.barriers; };
        auto wait = [&](uint32_t us) { mmio.waitUsTotal += us; };
        assert(applyToHardware(st, rd, wr, bar, wait, kInnerDsppMask, kCtl0Base, false));
        assert(st.lastOpMode == 1u);
        assert(std::abs(st.lastGrayMilli[0] - expR) <= 1);
        assert(std::abs(st.lastGrayMilli[1] - expG) <= 1);
        assert(std::abs(st.lastGrayMilli[2] - expB) <= 1);
    };
    checkLoc9(1.0, 0.890, 0.761, 1000, 948, 883);
    checkLoc9(1.0, 0.702, 0.400, 1000, 851, 659);
}

} // namespace

int main() {
    testRegisterMapConstants();
    testSdeGoldenVectorsAndTwoComplement();
    testRejectAllZeroAndSingularMatrices();
    testBootWarmNightShiftThenOffNoBlueInversion();
    testGammaTableFallback();
    testDualScreenHardwareProgrammingAndBreaker();
    testControlParser();
    testGamma22CompensationForCoreBrightness();
    std::printf("PASS: babylon_dpu_pcc_host_test (8/8 suites: SM8550 DSPP0/1/2 SDE layout, 2x golden 18-bit 2s-comp vectors R>=G>=B, zero/singular reject, warm-boot->off no-blue-inversion + neutral bypass, gamma fallback, async+sync CTL0/1+3-strike breaker, sysctl parser, Gamma-2.2 linear-light compensation)\n");
    return 0;
}
