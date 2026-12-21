// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C++17 Under-Display OLED Auto-Brightness (ALS) Hysteresis & EMA Controller
// for Xiaomi MIX Fold 3 (babylon). Zero Apple-framework dependencies — host-tested under ASan+UBSan.

#pragma once

#include <cmath>
#include <cstdint>

namespace babylon_als {

struct AlsConfig {
    double oledLeakageAtFullLux = 320.0;   // MIX Fold 3 under-display OLED self-emission floor
    double luxKnee              = 25.0;
    double luxMax               = 15000.0;
    double minBrightness        = 0.08;
    double baseMin              = 0.12;
    double baseSpan             = 0.83;
    double maxBrightness        = 0.95;

    double emaAlpha             = 0.35;    // EMA smoothing factor on effective lux
    double luxHystPct           = 0.18;    // ±18% relative lux deadband around anchor
    double luxHystAbs           = 6.0;     // ±6 lux absolute deadband in dim rooms
    double brightnessDeadband   = 0.032;   // minimum delta before writing DisplayServices
    double maxStepUp            = 0.045;
    double maxStepDown          = 0.040;

    double manualDetectDelta    = 0.035;
    double manualGraceSec       = 90.0;
    double manualBreakRatioUp   = 2.5;
    double manualBreakRatioDown = 0.4;
    double manualBreakAbsLux    = 400.0;
    double biasMin              = -0.35;
    double biasMax              = 0.35;
};

struct AlsState {
    bool     hasLastApplied        = false;
    double   lastApplied           = 0.35;
    bool     hasEmaLux             = false;
    double   emaLux                = 0.0;
    bool     hasAnchorLux          = false;
    double   anchorLux             = 0.0;
    double   userBias              = 0.0;
    double   manualOverrideUntil   = 0.0;
    double   manualOverrideBaseLux = -1.0;
    double   startupGraceUntil     = 0.0;
    double   startupMaxBrightness  = 0.35;
    uint32_t lastDisplayId         = 0;
};

enum class AlsAction : uint8_t {
    HoldDeadband   = 0,
    HoldHysteresis = 1,
    HoldManual     = 2,
    ManualDetected = 3,
    ApplyStep      = 4,
};

struct AlsDecision {
    AlsAction action           = AlsAction::HoldDeadband;
    double    effectiveLux     = 0.0;
    double    smoothedLux      = 0.0;
    double    targetBrightness = 0.35;
    double    nextBrightness   = 0.35;
    bool      biasUpdated      = false;
    bool      displaySwitched  = false;
};

inline double clampDouble(double v, double lo, double hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

inline double computeEffectiveLux(double rawLux, double curBrightness, const AlsConfig &cfg) {
    const double clampedRaw = clampDouble(rawLux, 0.0, 100000.0);
    const double cur = clampDouble(curBrightness, 0.0, 1.0);
    const double leakage = cur * cur * cfg.oledLeakageAtFullLux;
    return (clampedRaw > leakage) ? (clampedRaw - leakage) : 0.0;
}

inline double computeBaseTarget(double effectiveLux, const AlsConfig &cfg) {
    const double eff = clampDouble(effectiveLux, 0.0, 100000.0);
    const double norm = std::log10(1.0 + eff / cfg.luxKnee) /
                        std::log10(1.0 + cfg.luxMax / cfg.luxKnee);
    return clampDouble(cfg.baseMin + cfg.baseSpan * norm, 0.10, cfg.maxBrightness);
}

// Call on inner <-> outer display switch so the new display's current brightness
// is NEVER misclassified as a manual user slider drag.
inline void onDisplayChanged(AlsState &st, uint32_t newDisplayId) {
    st.lastDisplayId = newDisplayId;
    st.hasLastApplied = false;
    st.hasAnchorLux = false;
}

inline void resetBias(AlsState &st) {
    st.userBias = 0.0;
    st.manualOverrideUntil = 0.0;
    st.manualOverrideBaseLux = -1.0;
    st.hasAnchorLux = false;
}

inline AlsDecision stepAls(AlsState &st,
                           const AlsConfig &cfg,
                           double rawLux,
                           double curBrightness,
                           uint32_t displayId,
                           double nowSec) {
    AlsDecision out;
    const double rawClamped = clampDouble(rawLux, 0.0, 100000.0);
    const double cur = clampDouble(curBrightness, 0.0, 1.0);
    out.nextBrightness = cur;

    if (displayId != 0u) {
        if (st.lastDisplayId != 0u && st.lastDisplayId != displayId) {
            onDisplayChanged(st, displayId);
            out.displaySwitched = true;
        } else {
            st.lastDisplayId = displayId;
        }
    }

    const double effLux = computeEffectiveLux(rawClamped, cur, cfg);
    out.effectiveLux = effLux;
    const double instantBase = computeBaseTarget(effLux, cfg);

    // 1. Detect user manual brightness adjustment (only when staying on same display)
    if (st.hasLastApplied && std::fabs(cur - st.lastApplied) > cfg.manualDetectDelta) {
        st.userBias = clampDouble(cur - instantBase, cfg.biasMin, cfg.biasMax);
        st.manualOverrideUntil = nowSec + cfg.manualGraceSec;
        st.manualOverrideBaseLux = rawClamped;
        st.lastApplied = cur;
        st.hasEmaLux = true;
        st.emaLux = effLux;
        st.hasAnchorLux = true;
        st.anchorLux = effLux;
        out.action = AlsAction::ManualDetected;
        out.smoothedLux = st.emaLux;
        out.targetBrightness = cur;
        out.biasUpdated = true;
        return out;
    }

    // 2. Respect manual override pause unless ambient lighting shifts dramatically
    if (nowSec < st.manualOverrideUntil) {
        const double refLux = (st.manualOverrideBaseLux > 1.0) ? st.manualOverrideBaseLux : 1.0;
        const double ratio = ((rawClamped > 1.0) ? rawClamped : 1.0) / refLux;
        const bool bigShift = (ratio >= cfg.manualBreakRatioUp) ||
                              (ratio <= cfg.manualBreakRatioDown) ||
                              (std::fabs(rawClamped - st.manualOverrideBaseLux) >= cfg.manualBreakAbsLux);
        if (!bigShift) {
            st.lastApplied = cur;
            st.hasLastApplied = true;
            out.action = AlsAction::HoldManual;
            out.smoothedLux = st.hasEmaLux ? st.emaLux : effLux;
            out.targetBrightness = cur;
            return out;
        }
        st.manualOverrideUntil = 0.0;
        st.hasEmaLux = false;
        st.hasAnchorLux = false;
    }

    // 3. EMA smoothing on effective lux to reject brief shadow / white-page flicker
    if (!st.hasEmaLux) {
        st.emaLux = effLux;
        st.hasEmaLux = true;
    } else {
        st.emaLux = st.emaLux + cfg.emaAlpha * (effLux - st.emaLux);
    }
    out.smoothedLux = st.emaLux;

    double target = clampDouble(computeBaseTarget(st.emaLux, cfg) + st.userBias,
                                cfg.minBrightness, cfg.maxBrightness);
    if (nowSec < st.startupGraceUntil && target > st.startupMaxBrightness) {
        target = clampDouble(st.startupMaxBrightness, cfg.minBrightness, cfg.maxBrightness);
    }
    out.targetBrightness = target;

    // 4. Lux hysteresis deadband around anchor lux (prevents oscillation near threshold)
    if (st.hasAnchorLux) {
        const double band = std::fmax(cfg.luxHystAbs, st.anchorLux * cfg.luxHystPct);
        if (std::fabs(st.emaLux - st.anchorLux) < band && std::fabs(target - cur) < 0.08) {
            st.lastApplied = cur;
            st.hasLastApplied = true;
            out.action = AlsAction::HoldHysteresis;
            return out;
        }
    }

    // 5. Brightness deadband + gentle slew-rate limiting
    const double delta = target - cur;
    if (std::fabs(delta) < cfg.brightnessDeadband) {
        st.anchorLux = st.emaLux;
        st.hasAnchorLux = true;
        st.lastApplied = cur;
        st.hasLastApplied = true;
        out.action = AlsAction::HoldDeadband;
        return out;
    }

    const double step = clampDouble(delta, -cfg.maxStepDown, cfg.maxStepUp);
    const double next = clampDouble(cur + step, cfg.minBrightness, cfg.maxBrightness);
    st.lastApplied = next;
    st.hasLastApplied = true;
    if (std::fabs(target - next) < cfg.brightnessDeadband) {
        st.anchorLux = st.emaLux;
        st.hasAnchorLux = true;
    }
    out.action = AlsAction::ApplyStep;
    out.nextBrightness = next;
    return out;
}

} // namespace babylon_als
