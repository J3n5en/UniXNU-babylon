// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C host ASan+UBSan unit test for tools/BabylonTouchControl/Headers/BabylonAlsCurve.h.

#include <cmath>
#include <cstdio>

#include "../tools/BabylonTouchControl/Headers/BabylonAlsCurve.h"

using namespace babylon_als;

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

static void testOledLeakageAndLogCurve() {
    AlsConfig cfg;
    // Full-white screen in dark room (raw=200 lux, cur=1.0 -> 320 lux leakage subtracted -> eff=0)
    CHECK(computeEffectiveLux(200.0, 1.0, cfg) == 0.0, "OLED leakage cancels night feedback loop");
    // Dim screen in indoor light (raw=120 lux, cur=0.33 -> ~34.8 lux subtracted -> ~85 lux)
    double eff = computeEffectiveLux(120.0, 0.33, cfg);
    CHECK(eff > 80.0 && eff < 90.0, "moderate indoor effective lux");
    double bDark = computeBaseTarget(0.0, cfg);
    double bIndoor = computeBaseTarget(120.0, cfg);
    double bOutdoor = computeBaseTarget(10000.0, cfg);
    CHECK(bDark >= 0.11 && bDark <= 0.13, "dark room target ~12%");
    CHECK(bIndoor > 0.30 && bIndoor < 0.45, "indoor target ~35%");
    CHECK(bOutdoor > 0.85 && bOutdoor <= 0.95, "outdoor target ~90%");
    ++gPassed;
}

static void testEmaSmoothingAndHysteresisDeadband() {
    AlsConfig cfg;
    AlsState st;
    double cur = 0.35;
    double t = 100.0;

    // Converge to steady indoor 150 lux
    for (int i = 0; i < 20; ++i) {
        auto d = stepAls(st, cfg, 150.0, cur, 1u, t);
        if (d.action == AlsAction::ApplyStep) cur = d.nextBrightness;
        t += 2.0;
    }
    CHECK(st.hasAnchorLux, "anchor locked after convergence");
    double settled = cur;

    // Small ±12% ambient flicker around 150 lux must NEVER jitter brightness
    const double flickers[] = { 165.0, 138.0, 160.0, 142.0, 155.0 };
    for (double lx : flickers) {
        auto d = stepAls(st, cfg, lx, cur, 1u, t);
        CHECK(d.action == AlsAction::HoldHysteresis || d.action == AlsAction::HoldDeadband,
              "small lux fluctuation suppressed by hysteresis");
        CHECK(std::fabs(d.nextBrightness - settled) < 1e-9, "brightness unchanged");
        t += 2.0;
    }

    // Large ambient jump to bright sunlight (4000 lux) ramps smoothly in bounded steps (<= maxStepUp)
    auto dJump = stepAls(st, cfg, 4000.0, cur, 1u, t);
    CHECK(dJump.action == AlsAction::ApplyStep, "large jump triggers smooth ramp");
    CHECK((dJump.nextBrightness - cur) <= cfg.maxStepUp + 1e-9 && dJump.nextBrightness > cur,
          "step rate-limited by maxStepUp");
    ++gPassed;
}

static void testManualOverridePauseBreakAndReset() {
    AlsConfig cfg;
    AlsState st;
    double cur = 0.35;
    double t = 200.0;

    auto d0 = stepAls(st, cfg, 120.0, cur, 1u, t);
    if (d0.action == AlsAction::ApplyStep) cur = d0.nextBrightness;
    t += 2.0;

    // Simulate user manually dragging brightness up to 0.72
    cur = 0.72;
    auto dMan = stepAls(st, cfg, 120.0, cur, 1u, t);
    CHECK(dMan.action == AlsAction::ManualDetected && dMan.biasUpdated, "manual slider drag detected");
    CHECK(st.userBias > 0.20 && st.userBias <= cfg.biasMax, "positive user bias recorded");
    t += 10.0;

    // Within 90s grace with similar light (140 lux), auto-brightness MUST stay paused
    auto dHold = stepAls(st, cfg, 140.0, cur, 1u, t);
    CHECK(dHold.action == AlsAction::HoldManual, "paused during 90s manual grace");
    t += 10.0;

    // Dramatic ambient jump (120 -> 2000 lux, > 2.5x) breaks pause early
    auto dBreak = stepAls(st, cfg, 2000.0, cur, 1u, t);
    CHECK(dBreak.action == AlsAction::ApplyStep && dBreak.nextBrightness > cur,
          "big ambient shift breaks manual pause");

    // Resetting bias clears userBias and grace
    resetBias(st);
    CHECK(st.userBias == 0.0 && st.manualOverrideUntil == 0.0 && !st.hasAnchorLux, "resetBias clears state");
    ++gPassed;
}

static void testDisplaySwitchNeverFalselyTriggersManualPause() {
    AlsConfig cfg;
    AlsState st;
    double t = 500.0;

    // Inner display (id=1) settled at 0.34
    auto d1 = stepAls(st, cfg, 120.0, 0.34, 1u, t);
    (void)d1;
    CHECK(st.lastDisplayId == 1u && st.hasLastApplied, "inner display tracked");
    t += 2.0;

    // Switch to outer display (id=2) whose brightness starts at 0.80:
    // MUST NOT misclassify the 0.34 -> 0.80 jump as manual user slider drag!
    auto d2 = stepAls(st, cfg, 120.0, 0.80, 2u, t);
    CHECK(d2.displaySwitched, "display switch detected");
    CHECK(d2.action != AlsAction::ManualDetected && st.userBias == 0.0 && st.manualOverrideUntil == 0.0,
          "display switch does not corrupt userBias or trigger manual pause");
    CHECK(d2.action == AlsAction::ApplyStep && d2.nextBrightness < 0.80,
          "outer display smoothly steps down toward ambient target");
    ++gPassed;
}

int main() {
    testOledLeakageAndLogCurve();
    testEmaSmoothingAndHysteresisDeadband();
    testManualOverridePauseBreakAndReset();
    testDisplaySwitchNeverFalselyTriggersManualPause();
    if (gFailed > 0) {
        std::fprintf(stderr, "BABYLON ALS HOST TEST FAILED: %d passed, %d failed\n", gPassed, gFailed);
        return 1;
    }
    std::printf("PASS: babylon_als_host_test (%d/4 suites, OLED leakage + EMA + Hysteresis + DisplaySwitch + ManualGrace + ASan/UBSan)\n", gPassed);
    return 0;
}
