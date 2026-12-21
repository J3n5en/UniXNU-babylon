// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C Mac host ASan+UBSan unit test for Wave 4 True Tone Color-ALS (BabylonColorAls.h):
//   - Bit-exact pure-integer IEEE-754 binary64 packer (packMilliToIeee754Double, 0 ULP)
//   - Planckian/Daylight CCT -> CIE 1931 xy -> XYZ (Y == lux, chromaticity fidelity)
//   - ADSP CCT channel extraction + NaN/Inf/out-of-range rejection
//   - Low-light (< 5 lux) chromaticity freeze, fold-aware source priority, EMA + hysteresis
#include "../package/BabylonColorAls.h"

#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

using namespace babylon_color_als;

namespace {

static uint64_t doubleToBits(double d) {
    uint64_t bits = 0ULL;
    std::memcpy(&bits, &d, sizeof(bits));
    return bits;
}

static double bitsToDouble(uint64_t bits) {
    double d = 0.0;
    std::memcpy(&d, &bits, sizeof(d));
    return d;
}

void testIeee754BitExactPacker() {
    const int64_t edgeCases[] = {
        0LL, 1LL, -1LL, 2LL, 5LL, 10LL, 125LL, 250LL, 312LL, 333LL, 500LL, 999LL,
        1000LL, -1000LL, 1001LL, 1500LL, 4999LL, 5000LL, 150000LL, 312700LL,
        2000000LL, 6500000LL, 10000000LL, 123456789LL, -987654321LL,
        200000000LL, 1000000000000LL, 9007199254740991LL,
    };
    for (int64_t m : edgeCases) {
        const uint64_t got = packMilliToIeee754Double(m);
        const double ref   = static_cast<double>(m) / 1000.0;
        const uint64_t exp = doubleToBits(ref);
        assert(got == exp);
    }

    // Sweep 1..10000 milli (0.001..10.000) and large lux/CCT magnitudes: 0 ULP exact!
    for (int64_t m = 1; m <= 10000; ++m) {
        assert(packMilliToIeee754Double(m) == doubleToBits(static_cast<double>(m) / 1000.0));
    }
    for (int64_t k = 2000; k <= 10000; k += 37) {
        assert(packMilliToIeee754Double(k * 1000LL) == doubleToBits(static_cast<double>(k)));
    }
}

void testCctToXyAndXyzAccuracy() {
    struct RefPoint { uint32_t cctK; double x; double y; };
    const RefPoint refs[] = {
        { 2500u, 0.4765, 0.4137 },
        { 3200u, 0.4241, 0.3989 },
        { 5000u, 0.3457, 0.3587 },
        { 6500u, 0.3128, 0.3292 }, // D65 neutral
        { 8000u, 0.2938, 0.3092 },
    };
    for (const auto &r : refs) {
        uint64_t xM = 0ULL, yM = 0ULL, zM = 0ULL;
        uint32_t xTenK = 0u, yTenK = 0u;
        const uint32_t luxMilli = 250500u; // 250.5 lux
        cctLuxToXyzMilli(r.cctK, luxMilli, xM, yM, zM, &xTenK, &yTenK);
        assert(yM == luxMilli);
        const double x = static_cast<double>(xTenK) / 10000.0;
        const double y = static_cast<double>(yTenK) / 10000.0;
        assert(std::fabs(x - r.x) < 0.002);
        assert(std::fabs(y - r.y) < 0.002);

        // Verify reconstructed CIE xy from packed IEEE-754 X, Y, Z doubles!
        const double X = bitsToDouble(packMilliToIeee754Double(static_cast<int64_t>(xM)));
        const double Y = bitsToDouble(packMilliToIeee754Double(static_cast<int64_t>(yM)));
        const double Z = bitsToDouble(packMilliToIeee754Double(static_cast<int64_t>(zM)));
        assert(std::fabs(Y - 250.5) < 1e-9);
        const double sum = X + Y + Z;
        assert(std::fabs(X / sum - x) < 0.0005);
        assert(std::fabs(Y / sum - y) < 0.0005);
    }

    // Clamping at <2000K and >10000K
    uint32_t xLo = 0u, yLo = 0u, xHi = 0u, yHi = 0u;
    cctToCieXyTenK(1200u, xLo, yLo);
    assert(xLo == kCctXyLut[0].xTenK && yLo == kCctXyLut[0].yTenK);
    cctToCieXyTenK(14000u, xHi, yHi);
    assert(xHi == kCctXyLut[kCctLutLen - 1u].xTenK && yHi == kCctXyLut[kCctLutLen - 1u].yTenK);
}

void testExtractCctAndRejection() {
    uint32_t cct = 0u;
    const int32_t stdLayout[4] = { 4200000, 150000, 0, 0 };
    assert(extractCctKelvin(stdLayout, 2u, 0x3u, cct) && cct == 4200u);

    const int32_t luxFirst[4] = { 250000, 3100000, 0, 0 };
    assert(extractCctKelvin(luxFirst, 2u, 0x3u, cct) && cct == 3100u);

    const int32_t xyFirst[4] = { 313, 329, 6504000, 100000 };
    assert(extractCctKelvin(xyFirst, 4u, 0xfu, cct) && cct == 6504u);

    // Reject non-finite (NaN/Inf -> finiteMask bit 0 clear) and out-of-range values
    assert(!extractCctKelvin(stdLayout, 2u, 0x0u, cct));
    const int32_t tooLow[4] = { 800000, 0, 0, 0 };
    assert(!extractCctKelvin(tooLow, 1u, 0x1u, cct));
    const int32_t tooHigh[4] = { 25000000, 0, 0, 0 };
    assert(!extractCctKelvin(tooHigh, 1u, 0x1u, cct));
}

void testLowLightFreezeFoldPriorityAndHysteresis() {
    ColorAlsFilterState st{};
    colorAlsFilterInit(st);
    assert(st.pubCctK == 6500u && st.pubSrc == kColorSrcFallback);

    // 1. First sample in low light (2.0 lux): chromaticity stays frozen at D65 6500K!
    colorAlsUpdateLux(st, 2000u, false, 1000ULL);
    const int32_t warm3000[4] = { 3000000, 0, 0, 0 };
    colorAlsUpdateCct(st, 0u, warm3000, 1u, 0x1u, false, 1100ULL);
    assert(st.lowLightFrozen && st.pubCctK == 6500u);

    // 2. Room brightens to 200 lux: dark-room sample was discarded (stays D65), then valid 3000K accepted immediately.
    colorAlsUpdateLux(st, 200000u, false, 1500ULL);
    assert(!st.lowLightFrozen && st.pubCctK == 6500u);
    assert(colorAlsUpdateCct(st, 0u, warm3000, 1u, 0x1u, false, 1600ULL));
    assert(!st.lowLightFrozen && st.pubCctK == 3000u && st.pubSrc == kColorSrcDualCct);

    // 3. Drop back to 1.5 lux with noisy 9500K reading: MUST freeze at 3000K!
    colorAlsUpdateLux(st, 1500u, false, 2000ULL);
    const int32_t noisy9500[4] = { 9500000, 0, 0, 0 };
    colorAlsUpdateCct(st, 0u, noisy9500, 1u, 0x1u, false, 2100ULL);
    assert(st.lowLightFrozen && st.pubCctK == 3000u);

    // 4. Restore 200 lux + feed 5000K on dual_cct: EMA alpha=1/4 -> (3*3000 + 5000 + 2)/4 = 3500K
    colorAlsUpdateLux(st, 200000u, false, 2500ULL);
    const int32_t cool5000[4] = { 5000000, 0, 0, 0 };
    assert(colorAlsUpdateCct(st, 0u, cool5000, 1u, 0x1u, false, 2600ULL));
    assert(st.smoothCctK == 3500u && st.pubCctK == 3500u);

    // 5. Tiny 10K perturbation within <2s suppressed by 25K deadband!
    const int32_t tinyMove[4] = { 3510000, 0, 0, 0 };
    const uint32_t seqBefore = st.pubSeq;
    assert(!colorAlsUpdateCct(st, 0u, tinyMove, 1u, 0x1u, false, 2800ULL));
    assert(st.pubSeq == seqBefore);
    // Heartbeat after >= 2000 ms publishes even without big change
    assert(colorAlsUpdateCct(st, 0u, tinyMove, 1u, 0x1u, false, 5000ULL));
    assert(st.pubSeq == seqBefore + 1u);

    // 6. Fold-aware source priority when dual_cct becomes stale (> 15s old):
    //    unfolded selects cct_front (ch 1), folded selects cct_front_sec (ch 2), fallback cct_back (ch 3).
    const int32_t front4000[4] = { 4000000, 0, 0, 0 };
    const int32_t sec6000[4]   = { 6000000, 0, 0, 0 };
    const int32_t back7500[4]  = { 7500000, 0, 0, 0 };
    colorAlsUpdateCct(st, 1u, front4000, 1u, 0x1u, false, 25000ULL);
    colorAlsUpdateCct(st, 2u, sec6000,   1u, 0x1u, false, 25000ULL);
    colorAlsUpdateCct(st, 3u, back7500,  1u, 0x1u, false, 25000ULL);
    colorAlsRecompute(st, false, 25100ULL, true);
    assert(st.pubSrc == kColorSrcFront);
    colorAlsRecompute(st, true, 25200ULL, true);
    assert(st.pubSrc == kColorSrcFrontSec);

    // When both front & sec are stale, back is selected cleanly.
    colorAlsUpdateCct(st, 3u, back7500, 1u, 0x1u, true, 50000ULL);
    assert(st.pubSrc == kColorSrcBack);
}

} // namespace

int main() {
    testIeee754BitExactPacker();
    testCctToXyAndXyzAccuracy();
    testExtractCctAndRejection();
    testLowLightFreezeFoldPriorityAndHysteresis();
    std::printf("PASS: babylon_color_als_host_test (4/4 suites: 0-ULP IEEE-754 double packer, CCT->CIE xy->XYZ fidelity, ADSP CCT extraction+rejection, <5lux freeze + fold priority + EMA/deadband)\n");
    return 0;
}
