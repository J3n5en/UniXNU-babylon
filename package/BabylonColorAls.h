// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi MIX Fold 3 (babylon): pure-integer Color-ALS / True Tone core.
//   - Zero floating-point / NEON instructions (kernel -mgeneral-regs-only safe)
//   - Zero heap allocation, zero IOKit headers (directly unit-testable on host)
//   - 17-point Planckian (<4500K) + CIE Daylight (>=5000K) CCT -> CIE 1931 xy LUT
//   - Exact pure-integer IEEE-754 binary64 bit packer (milli -> double bits, 0 ULP)
//   - Fold-aware source priority (dual_cct -> cct_front/cct_front_sec -> cct_back)
//   - Low-light (<5 lux) chromaticity freeze + EMA smoothing + hysteresis deadband
#pragma once

#include <stddef.h>
#include <stdint.h>

#if defined(KERNEL) && defined(__APPLE__)
#define BABYLON_COLOR_ALS_CONST __attribute__((section("__DATA_CONST,__const")))
#else
#define BABYLON_COLOR_ALS_CONST
#endif

namespace babylon_color_als {

static constexpr uint32_t kCctMinK          = 2000u;
static constexpr uint32_t kCctMaxK          = 10000u;
static constexpr uint32_t kCctStepK         = 500u;
static constexpr uint32_t kCctLutLen        = 17u;
static constexpr uint32_t kCctValidMinK     = 1500u;
static constexpr uint32_t kCctValidMaxK     = 15000u;
static constexpr uint32_t kDefaultCctK      = 6500u;   // D65 neutral white
static constexpr uint32_t kDefaultLuxMilli  = 150000u; // 150 lux indoor default before ADSP
static constexpr uint32_t kLowLightFreezeMilli = 5000u; // < 5.0 lux freezes chromaticity
static constexpr uint64_t kSourceStaleMs    = 15000ULL;
static constexpr uint64_t kHeartbeatMs      = 2000ULL;

enum ColorAlsSource : uint8_t {
    kColorSrcNone     = 0,
    kColorSrcDualCct  = 1,
    kColorSrcFront    = 2,
    kColorSrcFrontSec = 3,
    kColorSrcBack     = 4,
    kColorSrcFallback = 5,
};

struct CieXyPoint {
    uint16_t xTenK; // CIE 1931 x * 10000
    uint16_t yTenK; // CIE 1931 y * 10000
};

// 2000K..10000K (step 500K):
//   2000K..4000K: Kang (2002) Planckian locus
//   4500K: smooth 50/50 bridge
//   5000K..10000K: CIE D-series daylight locus (D65 = 0.3128, 0.3292 -> neutral True Tone)
static const CieXyPoint kCctXyLut[kCctLutLen] BABYLON_COLOR_ALS_CONST = {
    { 5269u, 4133u }, // 2000K
    { 4765u, 4137u }, // 2500K
    { 4366u, 4042u }, // 3000K
    { 4053u, 3909u }, // 3500K
    { 3805u, 3767u }, // 4000K
    { 3614u, 3672u }, // 4500K
    { 3457u, 3587u }, // 5000K
    { 3325u, 3476u }, // 5500K
    { 3217u, 3378u }, // 6000K
    { 3128u, 3292u }, // 6500K (D65)
    { 3054u, 3216u }, // 7000K
    { 2991u, 3150u }, // 7500K
    { 2938u, 3092u }, // 8000K
    { 2892u, 3041u }, // 8500K
    { 2853u, 2996u }, // 9000K
    { 2818u, 2956u }, // 9500K
    { 2788u, 2920u }, // 10000K
};

// Linearly interpolate CCT [2000..10000] K -> CIE 1931 (x, y) in 1/10000 units.
static inline void cctToCieXyTenK(uint32_t cctK, uint32_t &outXTenK, uint32_t &outYTenK) {
    if (cctK <= kCctMinK) {
        outXTenK = kCctXyLut[0].xTenK;
        outYTenK = kCctXyLut[0].yTenK;
        return;
    }
    if (cctK >= kCctMaxK) {
        outXTenK = kCctXyLut[kCctLutLen - 1u].xTenK;
        outYTenK = kCctXyLut[kCctLutLen - 1u].yTenK;
        return;
    }
    const uint32_t off  = cctK - kCctMinK;
    const uint32_t idx  = off / kCctStepK;
    const uint32_t frac = off % kCctStepK;
    const uint32_t x0   = kCctXyLut[idx].xTenK;
    const uint32_t y0   = kCctXyLut[idx].yTenK;
    const uint32_t x1   = kCctXyLut[idx + 1u].xTenK;
    const uint32_t y1   = kCctXyLut[idx + 1u].yTenK;
    const int32_t dx    = static_cast<int32_t>(x1) - static_cast<int32_t>(x0);
    const int32_t dy    = static_cast<int32_t>(y1) - static_cast<int32_t>(y0);
    const int32_t ix    = static_cast<int32_t>(x0) +
                          (dx * static_cast<int32_t>(frac) + (dx >= 0 ? 250 : -250)) /
                              static_cast<int32_t>(kCctStepK);
    const int32_t iy    = static_cast<int32_t>(y0) +
                          (dy * static_cast<int32_t>(frac) + (dy >= 0 ? 250 : -250)) /
                              static_cast<int32_t>(kCctStepK);
    outXTenK = static_cast<uint32_t>(ix > 1 ? ix : 1);
    outYTenK = static_cast<uint32_t>(iy > 1 ? iy : 1);
}

// Convert (CCT Kelvin, luxMilli) -> CIE 1931 XYZ in milli-units (Y == luxMilli).
// CoreBrightness CBALSEvent divides X,Y,Z by pi internally, so passing Y = lux preserves
// exact luminance lux/pi and chromaticity x = X/(X+Y+Z), y = Y/(X+Y+Z).
static inline void cctLuxToXyzMilli(uint32_t cctK, uint32_t luxMilli,
                                    uint64_t &outXMilli, uint64_t &outYMilli, uint64_t &outZMilli,
                                    uint32_t *outXTenK = nullptr, uint32_t *outYTenK = nullptr) {
    uint32_t xTenK = 0u, yTenK = 0u;
    cctToCieXyTenK(cctK, xTenK, yTenK);
    if (outXTenK) *outXTenK = xTenK;
    if (outYTenK) *outYTenK = yTenK;

    const uint64_t ySafe = yTenK ? static_cast<uint64_t>(yTenK) : 3292ULL;
    const uint64_t zTenK = (xTenK + yTenK < 10000u) ? (10000ULL - xTenK - yTenK) : 0ULL;
    const uint64_t lum   = static_cast<uint64_t>(luxMilli);
    outYMilli = lum;
    outXMilli = (lum * static_cast<uint64_t>(xTenK) + (ySafe / 2ULL)) / ySafe;
    outZMilli = (lum * zTenK + (ySafe / 2ULL)) / ySafe;
}

// Pure-integer conversion of rational (milli / 1000.0) into an exact IEEE-754 binary64 bit pattern
// using round-to-nearest-even. Zero FP/NEON instructions, zero 128-bit division helpers.
static inline uint64_t packMilliToIeee754Double(int64_t milli) {
    if (milli == 0) return 0ULL;

    const uint64_t sign = (milli < 0) ? (1ULL << 63) : 0ULL;
    const uint64_t num  = (milli < 0)
                              ? (static_cast<uint64_t>(-(milli + 1)) + 1ULL)
                              : static_cast<uint64_t>(milli);
    static constexpr uint64_t kDen = 1000ULL;

    const uint64_t qInt = num / kDen;
    uint64_t rem        = num % kDen;
    int32_t exp         = 0;
    uint64_t sig        = 0ULL;
    bool roundBit       = false;
    bool sticky         = false;

    if (qInt > 0ULL) {
        const int32_t msb = 63 - __builtin_clzll(qInt);
        exp = msb;
        if (msb > 52) {
            const uint32_t sh = static_cast<uint32_t>(msb - 52);
            sig      = qInt >> sh;
            roundBit = ((qInt >> (sh - 1u)) & 1ULL) != 0ULL;
            sticky   = ((qInt & ((1ULL << (sh - 1u)) - 1ULL)) != 0ULL) || (rem != 0ULL);
        } else {
            sig = qInt;
            const int32_t need = 52 - msb;
            for (int32_t i = 0; i < need; ++i) {
                rem <<= 1;
                sig <<= 1;
                if (rem >= kDen) {
                    rem -= kDen;
                    sig |= 1ULL;
                }
            }
            rem <<= 1;
            if (rem >= kDen) {
                rem -= kDen;
                roundBit = true;
            }
            sticky = (rem != 0ULL);
        }
    } else {
        // 0 < rem < 1000: shift left until rem >= 1000 to locate leading 1-bit.
        while (rem < kDen) {
            rem <<= 1;
            --exp;
        }
        rem -= kDen;
        sig = 1ULL;
        for (int32_t i = 0; i < 52; ++i) {
            rem <<= 1;
            sig <<= 1;
            if (rem >= kDen) {
                rem -= kDen;
                sig |= 1ULL;
            }
        }
        rem <<= 1;
        if (rem >= kDen) {
            rem -= kDen;
            roundBit = true;
        }
        sticky = (rem != 0ULL);
    }

    // IEEE-754 round-to-nearest, ties-to-even.
    if (roundBit && (sticky || ((sig & 1ULL) != 0ULL))) {
        ++sig;
        if (sig == (1ULL << 53)) {
            sig >>= 1;
            ++exp;
        }
    }

    const uint64_t biased = static_cast<uint64_t>(exp + 1023);
    return sign | (biased << 52) | (sig & ((1ULL << 52) - 1ULL));
}

// Extract a plausible CCT (Kelvin) from a Qualcomm SEE / Xiaomi AMS sensor measurement.
// Prefer channel 0 when in [1500..15000] K (standard cct/dual_cct payload); otherwise scan
// channels 1..3 for layouts where channel 0 is lux or CIE xy.
static inline bool extractCctKelvin(const int32_t vals[4], uint32_t count,
                                    uint8_t finiteMask, uint32_t &outCctK) {
    const uint32_t n = count < 4u ? count : 4u;
    for (uint32_t i = 0u; i < n; ++i) {
        if ((finiteMask & (1u << i)) == 0u) continue;
        const int32_t mv = vals[i];
        if (mv >= static_cast<int32_t>(kCctValidMinK * 1000u) &&
            mv <= static_cast<int32_t>(kCctValidMaxK * 1000u)) {
            outCctK = static_cast<uint32_t>((mv + 500) / 1000);
            return true;
        }
    }
    return false;
}

struct CctChannelSample {
    bool     valid;
    uint32_t samples;
    uint32_t cctK;
    uint32_t valCount;
    int32_t  rawVals[4];
    uint64_t lastMs;
};

struct ColorAlsFilterState {
    CctChannelSample ch[4]; // 0=dual_cct, 1=cct_front, 2=cct_front_sec, 3=cct_back
    bool     hasLux;
    bool     hasColor;
    bool     lowLightFrozen;
    uint32_t luxMilli;
    uint32_t smoothCctK;
    uint32_t pubLuxMilli;
    uint32_t pubCctK;
    uint32_t pubXTenK;
    uint32_t pubYTenK;
    uint32_t pubSeq;
    uint8_t  pubSrc;
    uint64_t lastPublishMs;
};

static inline void colorAlsFilterInit(ColorAlsFilterState &st) {
    for (uint32_t i = 0u; i < 4u; ++i) {
        st.ch[i].valid    = false;
        st.ch[i].samples  = 0u;
        st.ch[i].cctK     = 0u;
        st.ch[i].valCount = 0u;
        st.ch[i].lastMs   = 0ULL;
        for (uint32_t j = 0u; j < 4u; ++j) st.ch[i].rawVals[j] = 0;
    }
    st.hasLux         = false;
    st.hasColor       = false;
    st.lowLightFrozen = false;
    st.luxMilli       = kDefaultLuxMilli;
    st.smoothCctK     = kDefaultCctK;
    st.pubLuxMilli    = kDefaultLuxMilli;
    st.pubCctK        = kDefaultCctK;
    cctToCieXyTenK(kDefaultCctK, st.pubXTenK, st.pubYTenK);
    st.pubSeq         = 0u;
    st.pubSrc         = kColorSrcFallback;
    st.lastPublishMs  = 0ULL;
}

static inline bool colorAlsChannelFresh(const CctChannelSample &c, uint64_t nowMs) {
    if (!c.valid || c.cctK < kCctValidMinK || c.cctK > kCctValidMaxK) return false;
    if (nowMs == 0ULL || c.lastMs == 0ULL) return true;
    return (nowMs >= c.lastMs) && ((nowMs - c.lastMs) <= kSourceStaleMs);
}

static inline uint32_t clampCctK(uint32_t k) {
    if (k < kCctMinK) return kCctMinK;
    if (k > kCctMaxK) return kCctMaxK;
    return k;
}

// Recompute filtered (luxMilli, cctK, xy) and decide whether a new HID event should be emitted.
static inline bool colorAlsRecompute(ColorAlsFilterState &st, bool folded, uint64_t nowMs,
                                     bool forcePublish = false) {
    // 1. Fold-aware source selection:
    //    dual_cct (fused inner+back/outer) -> folded: cct_front_sec / unfolded: cct_front -> cct_back
    static const uint32_t kOrderUnfolded[4] BABYLON_COLOR_ALS_CONST = { 0u, 1u, 2u, 3u };
    static const uint32_t kOrderFolded[4] BABYLON_COLOR_ALS_CONST   = { 0u, 2u, 1u, 3u };
    const uint32_t *const order = folded ? kOrderFolded : kOrderUnfolded;
    static const uint8_t kIdxToSrc[4] BABYLON_COLOR_ALS_CONST = {
        kColorSrcDualCct, kColorSrcFront, kColorSrcFrontSec, kColorSrcBack,
    };

    uint32_t rawCctK = st.smoothCctK;
    uint8_t  src     = kColorSrcFallback;
    bool     gotCct  = false;
    for (uint32_t i = 0u; i < 4u; ++i) {
        const uint32_t idx = order[i];
        if (colorAlsChannelFresh(st.ch[idx], nowMs)) {
            rawCctK = clampCctK(st.ch[idx].cctK);
            src     = kIdxToSrc[idx];
            gotCct  = true;
            break;
        }
    }

    // 2. Low-light (< 5 lux) chromaticity freeze: hold last trusted CCT so dark-room sensor
    //    noise never swings display white point to purple/green.
    const bool lowLight = st.hasLux && (st.luxMilli < kLowLightFreezeMilli);
    st.lowLightFrozen = lowLight;

    if (gotCct && !lowLight) {
        if (!st.hasColor) {
            st.smoothCctK = rawCctK;
            st.hasColor   = true;
        } else {
            // EMA alpha = 1/4: smooth = (3 * smooth + raw + 2) / 4
            st.smoothCctK = (st.smoothCctK * 3u + rawCctK + 2u) / 4u;
        }
    } else if (gotCct && !st.hasColor) {
        // First sample arrived in low light: keep safe D65 default until >= 5 lux.
        st.smoothCctK = kDefaultCctK;
    }

    // 3. Deadband / hysteresis check (>= 25K CCT or >= 5% lux or >= 2s heartbeat or source change).
    const uint32_t cctDiff = (st.smoothCctK > st.pubCctK) ? (st.smoothCctK - st.pubCctK)
                                                          : (st.pubCctK - st.smoothCctK);
    const uint32_t luxDiff = (st.luxMilli > st.pubLuxMilli) ? (st.luxMilli - st.pubLuxMilli)
                                                            : (st.pubLuxMilli - st.luxMilli);
    const uint32_t luxThresh = (st.pubLuxMilli / 20u) > 500u ? (st.pubLuxMilli / 20u) : 500u; // max(5%, 0.5 lux)
    const bool heartbeat = (st.lastPublishMs == 0ULL) ||
                           (nowMs >= st.lastPublishMs && (nowMs - st.lastPublishMs) >= kHeartbeatMs);

    const bool changed = forcePublish || st.pubSeq == 0u ||
                         (cctDiff >= 25u) || (luxDiff >= luxThresh) ||
                         (src != st.pubSrc && gotCct) || heartbeat;
    if (changed) {
        st.pubLuxMilli   = st.luxMilli;
        st.pubCctK       = st.smoothCctK;
        cctToCieXyTenK(st.pubCctK, st.pubXTenK, st.pubYTenK);
        st.pubSrc        = gotCct ? src : (st.hasColor ? st.pubSrc : kColorSrcFallback);
        st.lastPublishMs = nowMs;
        st.pubSeq++;
    }
    return changed;
}

static inline bool colorAlsUpdateLux(ColorAlsFilterState &st, uint32_t luxMilli,
                                     bool folded, uint64_t nowMs) {
    if (luxMilli > 200000000u) luxMilli = 200000000u; // clamp 200,000 lux
    st.luxMilli = luxMilli;
    st.hasLux   = true;
    return colorAlsRecompute(st, folded, nowMs, false);
}

// chIdx: 0=dual_cct, 1=cct_front, 2=cct_front_sec, 3=cct_back
static inline bool colorAlsUpdateCct(ColorAlsFilterState &st, uint32_t chIdx,
                                     const int32_t vals[4], uint32_t count,
                                     uint8_t finiteMask, bool folded, uint64_t nowMs) {
    if (chIdx >= 4u) return false;
    CctChannelSample &c = st.ch[chIdx];
    c.samples++;
    c.valCount = count < 4u ? count : 4u;
    for (uint32_t i = 0u; i < 4u; ++i) c.rawVals[i] = (i < c.valCount) ? vals[i] : 0;

    uint32_t cctK = 0u;
    if (!extractCctKelvin(vals, count, finiteMask, cctK)) {
        return false;
    }
    // Discard dark-room (< 5 lux) CCT readings so sensor noise never poisons
    // the channel cache when ambient light rises again.
    if (st.hasLux && st.luxMilli < kLowLightFreezeMilli) {
        st.lowLightFrozen = true;
        return false;
    }
    c.valid  = true;
    c.cctK   = cctK;
    c.lastMs = nowMs;
    return colorAlsRecompute(st, folded, nowMs, false);
}

static inline const char *colorAlsSrcName(uint8_t src) {
    switch (src) {
        case kColorSrcDualCct:  return "dual_cct";
        case kColorSrcFront:    return "cct_front";
        case kColorSrcFrontSec: return "cct_front_sec";
        case kColorSrcBack:     return "cct_back";
        case kColorSrcFallback: return "fallback";
        default:                return "none";
    }
}

} // namespace babylon_color_als
