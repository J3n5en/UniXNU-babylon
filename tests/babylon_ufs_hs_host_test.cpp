// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C Mac host ASan+UBSan unit test for SM8550 UFSHC v5.0 HS PMC (HsPowerMode.h, zero 0x01d80000 PHY MMIO):
//   - ufsHsIsHsPowerMode classification (FAST/FASTAUTO vs SLOW/SLOWAUTO/mixed)
//   - ufsHsPlanTarget: UFSHC PARAM0 + DME PA_MAXRXHSGEAR / PA_CONNECTED / PA_HSSERIES matrix:
//     * ufs-hs=3 -> HS-G3 2-lane PA_NO_ADAPT
//     * ufs-hs=1 -> safe auto <= HS-G4 2-lane PA_INITIAL_ADAPT
//     * ufs-hs=5 on Rate-A -> HS-G5; on Rate-B or unknown series (defaults Rate-B) -> clamped to HS-G4
//     * PARAM0 gear clamp, 1-lane clamp, ufs-hs=0 disable, already-HS skip
//   - ufsHsExecuteUpgrade:
//     * ufs-hs=0 escape hatch -> zero writes, kUfsHsStateDisabled
//     * Already HS -> zero writes, kUfsHsStateAlreadyHs
//     * Busy queue -> zero writes, kUfsHsStateSkipped
//     * PWM-G1 1-lane (0x55) -> HS-G3 2-lane (ufs-hs=3, PA_NO_ADAPT) & HS-G4 2-lane (ufs-hs=1, PA_INITIAL_ADAPT)
//     * Automatic HS-G3 fallback when HS-G4 returns PWR_ERROR_CAP (0x4)
//     * Total PMC failure (both G4 and G3 fail) -> kUfsHsStateError, NOP not invoked, no crash
//     * Post-PMC NOP failure -> kUfsHsStateError (lastErr=32)
#include "HsPowerMode.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <map>
#include <utility>
#include <vector>

namespace {

static UfsHsProbe makeSm8550PwmProbe(uint32_t hsSeriesCur = kUfsHsRateA) {
  UfsHsProbe p{};
  p.pwrMode       = 0x55U; // SLOWAUTO_MODE TX+RX (MIX Fold 3 ABL handoff)
  p.txGear        = 1U;
  p.rxGear        = 1U;
  p.activeTxLanes = 1U;
  p.activeRxLanes = 1U;
  p.connTxLanes   = 2U;
  p.connRxLanes   = 2U;
  p.maxRxHsGear   = 5U;
  p.hsSeriesCur   = hsSeriesCur;
  p.hwVerMajor    = 5U;
  p.param0MaxGear = 5U;
  p.cfg1Before    = 0x00000000U;
  p.gccSym1Before = 0x80000000U;
  p.sys1Clk1Us    = 0x1eU;
  return p;
}

void testPowerModeClassifier() {
  assert(ufsHsIsHsPowerMode(0x11U)); // FAST / FAST
  assert(ufsHsIsHsPowerMode(0x44U)); // FASTAUTO / FASTAUTO
  assert(ufsHsIsHsPowerMode(0x14U)); // FAST / FASTAUTO
  assert(ufsHsIsHsPowerMode(0x41U)); // FASTAUTO / FAST
  assert(!ufsHsIsHsPowerMode(0x55U)); // SLOWAUTO / SLOWAUTO (ABL PWM-G1)
  assert(!ufsHsIsHsPowerMode(0x22U)); // SLOW / SLOW
  assert(!ufsHsIsHsPowerMode(0x12U)); // mixed FAST / SLOW
  assert(!ufsHsIsHsPowerMode(0x21U)); // mixed SLOW / FAST
  assert(!ufsHsIsHsPowerMode(0x00U)); // UNCHANGED
}

void testPlanTargetMatrix() {
  // 1. DME PA_HSSERIES = Rate-A (1): ufs-hs=1 -> HS-G4 2-lane PA_INITIAL_ADAPT; ufs-hs=5 -> HS-G5; ufs-hs=3 -> HS-G3 PA_NO_ADAPT
  UfsHsProbe pA = makeSm8550PwmProbe(kUfsHsRateA);
  UfsHsTarget t{};
  assert(ufsHsPlanTarget(pA, 1U, &t));
  assert(t.gear == 4U && t.lanes == 2U && t.hsSeries == kUfsHsRateA);
  assert(t.adaptType == kUfsPaInitialAdapt && t.maxSafeGear == 5U);

  assert(ufsHsPlanTarget(pA, 5U, &t));
  assert(t.gear == 5U && t.lanes == 2U && t.hsSeries == kUfsHsRateA && t.adaptType == kUfsPaInitialAdapt);

  assert(ufsHsPlanTarget(pA, 3U, &t));
  assert(t.gear == 3U && t.lanes == 2U && t.hsSeries == kUfsHsRateA && t.adaptType == kUfsPaNoAdapt);

  // 2. Upgrading from PWM (0x55 or 0x22) ALWAYS defaults to Rate-A (1, MIX Fold 3 XBL calibration),
  //    even if PA_HSSERIES reads 0 or 2 while in PWM mode!
  UfsHsProbe pPwm2 = makeSm8550PwmProbe(kUfsHsRateB);
  assert(ufsHsPlanTarget(pPwm2, 1U, &t));
  assert(t.gear == 4U && t.lanes == 2U && t.hsSeries == kUfsHsRateA && t.maxSafeGear == 5U);
  assert(ufsHsPlanTarget(pPwm2, 5U, &t));
  assert(t.gear == 5U && t.lanes == 2U && t.hsSeries == kUfsHsRateA);

  pPwm2.pwrMode = 0x22U; // SLOW_MODE
  assert(ufsHsPlanTarget(pPwm2, 1U, &t));
  assert(t.gear == 4U && t.hsSeries == kUfsHsRateA);

  // 3. Unset PA_HSSERIES (0) defaults to Rate-A (1), supporting HS-G4/G5
  UfsHsProbe pUnk = makeSm8550PwmProbe(0U);
  assert(ufsHsPlanTarget(pUnk, 5U, &t));
  assert(t.gear == 5U && t.hsSeries == kUfsHsRateA && t.maxSafeGear == 5U);
  assert(ufsHsPlanTarget(pUnk, 3U, &t));
  assert(t.gear == 3U && t.hsSeries == kUfsHsRateA && t.adaptType == kUfsPaNoAdapt);

  // 3b. Non-PWM (mixed mode 0x12) with explicit Rate-B (2) still respects SM8550 HW v5 Rate-B <= HS-G4 clamp
  UfsHsProbe pRateB = makeSm8550PwmProbe(kUfsHsRateB);
  pRateB.pwrMode = 0x12U;
  assert(ufsHsPlanTarget(pRateB, 5U, &t));
  assert(t.gear == 4U && t.hsSeries == kUfsHsRateB && t.maxSafeGear == 4U);

  // 4. UFSHC PARAM0 gear clamp respected
  UfsHsProbe pClamp = pA;
  pClamp.param0MaxGear = 3U;
  assert(ufsHsPlanTarget(pClamp, 1U, &t));
  assert(t.gear == 3U && t.adaptType == kUfsPaNoAdapt && t.maxSafeGear == 3U);

  // 5. 1-lane connected -> 1-lane target
  UfsHsProbe oneLane = pA;
  oneLane.connRxLanes = 1U;
  assert(ufsHsPlanTarget(oneLane, 3U, &t));
  assert(t.lanes == 1U && t.gear == 3U);

  // 6. ufs-hs=0 disabled & already HS skipped
  assert(!ufsHsPlanTarget(pA, 0U, &t));
  UfsHsProbe alreadyHs = pA;
  alreadyHs.pwrMode = 0x11U;
  assert(!ufsHsPlanTarget(alreadyHs, 1U, &t));
  alreadyHs.pwrMode = 0x44U;
  assert(!ufsHsPlanTarget(alreadyHs, 3U, &t));
}

void testExecuteNoOpAndGuardPaths() {
  const UfsHsProbe pwm = makeSm8550PwmProbe();

  // Case A: ufs-hs=0 -> zero DME writes, zero clock calls, zero PMC calls
  {
    int writes = 0, clks = 0, pmcs = 0, nops = 0;
    UfsHsReport rep{};
    ufsHsExecuteUpgrade(
        rep, pwm, 0U,
        [](uint32_t, uint32_t *) { return true; },
        [&](uint32_t, uint32_t) { ++writes; return true; },
        [&](uint32_t, uint32_t *) { ++pmcs; return true; },
        [&](uint32_t, uint32_t *, uint32_t *) { ++clks; },
        []() { return true; },
        [&]() { ++nops; return true; });
    assert(rep.state == kUfsHsStateDisabled);
    assert(writes == 0 && clks == 0 && pmcs == 0 && nops == 0);
  }

  // Case B: already HS (0x11) -> zero writes, kUfsHsStateAlreadyHs
  {
    UfsHsProbe hs = pwm;
    hs.pwrMode = 0x11U;
    hs.txGear = 4U;
    hs.activeTxLanes = 2U;
    int writes = 0, clks = 0, pmcs = 0, nops = 0;
    UfsHsReport rep{};
    ufsHsExecuteUpgrade(
        rep, hs, 3U,
        [](uint32_t, uint32_t *) { return true; },
        [&](uint32_t, uint32_t) { ++writes; return true; },
        [&](uint32_t, uint32_t *) { ++pmcs; return true; },
        [&](uint32_t, uint32_t *, uint32_t *) { ++clks; },
        []() { return true; },
        [&]() { ++nops; return true; });
    assert(rep.state == kUfsHsStateAlreadyHs);
    assert(rep.pwrBefore == 0x11U && rep.pwrAfter == 0x11U && rep.finalGear == 4U);
    assert(writes == 0 && clks == 0 && pmcs == 0 && nops == 0);
  }

  // Case C: controller busy (checkIdleAndReady == false) -> zero writes, kUfsHsStateSkipped
  {
    int writes = 0, clks = 0, pmcs = 0;
    UfsHsReport rep{};
    ufsHsExecuteUpgrade(
        rep, pwm, 3U,
        [](uint32_t, uint32_t *) { return true; },
        [&](uint32_t, uint32_t) { ++writes; return true; },
        [&](uint32_t, uint32_t *) { ++pmcs; return true; },
        [&](uint32_t, uint32_t *, uint32_t *) { ++clks; },
        []() { return false; },
        []() { return true; });
    assert(rep.state == kUfsHsStateSkipped && rep.lastErr == 1U);
    assert(writes == 0 && clks == 0 && pmcs == 0);
  }
}

void testExecuteHappyPathHsG3AndG4() {
  // 1. Explicit ufs-hs=3 from PWM (0x55) -> HS-G3 Rate-A 2-lane PA_NO_ADAPT
  {
    const UfsHsProbe pwm = makeSm8550PwmProbe(0U);
    std::map<uint32_t, uint32_t> mib = {
        {kPaPwrMode, 0x55U}, {kPaTxGear, 1U}, {kPaRxGear, 1U},
        {kPaActiveTxDataLanes, 1U}, {kPaActiveRxDataLanes, 1U},
    };
    std::vector<std::pair<uint32_t, uint32_t>> setLog;
    bool clksEnabled = false;
    UfsHsReport rep{};
    ufsHsExecuteUpgrade(
        rep, pwm, 3U,
        [&](uint32_t attr, uint32_t *val) { *val = mib[attr]; return true; },
        [&](uint32_t attr, uint32_t val) {
          assert(clksEnabled);
          setLog.emplace_back(attr, val);
          mib[attr] = val;
          return true;
        },
        [&](uint32_t pwrModeVal, uint32_t *upmcrsOut) {
          assert(pwrModeVal == kUfsPwrModeFastTxRx);
          mib[kPaPwrMode] = pwrModeVal;
          *upmcrsOut = kUfsUpmcrsPwrLocal;
          return true;
        },
        [&](uint32_t lanes, uint32_t *cfg1Out, uint32_t *gccSym1Out) {
          assert(lanes == 2U);
          clksEnabled = true;
          *cfg1Out = kUfsCfg1DevRefClkBit;
          *gccSym1Out = 0x80000001U;
        },
        []() { return true; },
        []() { return true; });
    assert(rep.state == kUfsHsStateUpgraded);
    assert(rep.targetGear == 3U && rep.finalGear == 3U && rep.finalLanes == 2U);
    assert(rep.targetSeries == kUfsHsRateA && rep.pwrAfter == 0x11U && rep.fallbackUsed == 0U);
    assert(setLog.size() == 17U);
    assert(setLog[0] == std::make_pair(kPaTxHsAdaptType, kUfsPaNoAdapt));
    assert(setLog[1] == std::make_pair(kPaRxGear, 3U));
    assert(setLog[4] == std::make_pair(kPaTxGear, 3U));
    assert(setLog[7] == std::make_pair(kPaHsSeries, kUfsHsRateA));
  }

  // 2. Auto ufs-hs=1 -> HS-G4 2-lane PA_INITIAL_ADAPT
  {
    const UfsHsProbe pwm = makeSm8550PwmProbe(kUfsHsRateA);
    std::map<uint32_t, uint32_t> mib = {
        {kPaPwrMode, 0x55U}, {kPaTxGear, 1U}, {kPaRxGear, 1U},
        {kPaActiveTxDataLanes, 1U}, {kPaActiveRxDataLanes, 1U},
    };
    std::vector<std::pair<uint32_t, uint32_t>> setLog;
    bool clksEnabled = false;
    UfsHsReport rep{};
    ufsHsExecuteUpgrade(
        rep, pwm, 1U,
        [&](uint32_t attr, uint32_t *val) { *val = mib[attr]; return true; },
        [&](uint32_t attr, uint32_t val) {
          assert(clksEnabled);
          setLog.emplace_back(attr, val);
          mib[attr] = val;
          return true;
        },
        [&](uint32_t pwrModeVal, uint32_t *upmcrsOut) {
          mib[kPaPwrMode] = pwrModeVal;
          *upmcrsOut = kUfsUpmcrsPwrLocal;
          return true;
        },
        [&](uint32_t, uint32_t *cfg1Out, uint32_t *gccSym1Out) {
          clksEnabled = true;
          *cfg1Out = kUfsCfg1DevRefClkBit;
          *gccSym1Out = 0x80000001U;
        },
        []() { return true; },
        []() { return true; });
    assert(rep.state == kUfsHsStateUpgraded);
    assert(rep.targetGear == 4U && rep.finalGear == 4U && rep.finalLanes == 2U);
    assert(rep.targetSeries == kUfsHsRateA && rep.pwrAfter == 0x11U);
    assert(setLog.size() == 17U);
    assert(setLog[0] == std::make_pair(kPaTxHsAdaptType, kUfsPaInitialAdapt));
    assert(setLog[14] == std::make_pair(kDmeLocalFc0Timeout, kUfsDlFc0TimeoutDefault));
    assert(setLog[15] == std::make_pair(kDmeLocalTc0Timeout, kUfsDlTc0TimeoutDefault));
    assert(setLog[16] == std::make_pair(kDmeLocalAfc0Timeout, kUfsDlAfc0TimeoutDefault));
  }
}

void testExecuteAutomaticHsG3FallbackAndFailures() {
  const UfsHsProbe pwm = makeSm8550PwmProbe(kUfsHsRateA);

  // Case A: HS-G4 returns PWR_ERROR_CAP (0x4), link stays idle -> auto-fallback to HS-G3 (PA_NO_ADAPT) succeeds!
  {
    std::map<uint32_t, uint32_t> mib = {
        {kPaPwrMode, 0x55U}, {kPaTxGear, 1U}, {kPaRxGear, 1U},
        {kPaActiveTxDataLanes, 1U}, {kPaActiveRxDataLanes, 1U},
    };
    int pmcCalls = 0, nopCalls = 0;

    UfsHsReport rep{};
    ufsHsExecuteUpgrade(
        rep, pwm, 1U,
        [&](uint32_t attr, uint32_t *val) { *val = mib[attr]; return true; },
        [&](uint32_t attr, uint32_t val) { mib[attr] = val; return true; },
        [&](uint32_t pwrModeVal, uint32_t *upmcrsOut) {
          ++pmcCalls;
          if (pmcCalls == 1) {
            assert(mib[kPaTxGear] == 4U && mib[kPaTxHsAdaptType] == kUfsPaInitialAdapt);
            *upmcrsOut = kUfsUpmcrsPwrErrCap;
            return false;
          }
          assert(mib[kPaTxGear] == 3U && mib[kPaRxGear] == 3U && mib[kPaTxHsAdaptType] == kUfsPaNoAdapt);
          mib[kPaPwrMode] = pwrModeVal;
          *upmcrsOut = kUfsUpmcrsPwrLocal;
          return true;
        },
        [](uint32_t, uint32_t *, uint32_t *) {},
        []() { return true; },
        [&]() { ++nopCalls; return true; });

    assert(pmcCalls == 2 && nopCalls == 1);
    assert(rep.state == kUfsHsStateFallback);
    assert(rep.fallbackUsed == 1U && rep.targetGear == 4U && rep.finalGear == 3U);
    assert(rep.pwrAfter == 0x11U && rep.upmcrs == kUfsUpmcrsPwrLocal && rep.lastErr == 0U);
  }

  // Case B: Both HS-G4 and HS-G3 fail -> kUfsHsStateError, verifyLinkNop NOT invoked (never poison host!)
  {
    int pmcCalls = 0, nopCalls = 0;
    UfsHsReport rep{};
    ufsHsExecuteUpgrade(
        rep, pwm, 1U,
        [](uint32_t attr, uint32_t *val) {
          *val = (attr == kPaPwrMode) ? 0x55U : 1U;
          return true;
        },
        [](uint32_t, uint32_t) { return true; },
        [&](uint32_t, uint32_t *upmcrsOut) {
          ++pmcCalls;
          *upmcrsOut = kUfsUpmcrsPwrBusy;
          return false;
        },
        [](uint32_t, uint32_t *, uint32_t *) {},
        []() { return true; },
        [&]() { ++nopCalls; return true; });

    assert(pmcCalls == 2 && nopCalls == 0);
    assert(rep.state == kUfsHsStateError);
    assert(rep.fallbackUsed == 1U && rep.upmcrs == kUfsUpmcrsPwrBusy && rep.lastErr == 30U);
    assert(rep.pwrAfter == 0x55U);
  }

  // Case C: PMC succeeds but post-PMC verifyLinkNop fails -> kUfsHsStateError (lastErr=32)
  {
    std::map<uint32_t, uint32_t> mib = {
        {kPaPwrMode, 0x55U}, {kPaTxGear, 1U}, {kPaRxGear, 1U},
        {kPaActiveTxDataLanes, 1U}, {kPaActiveRxDataLanes, 1U},
    };
    UfsHsReport rep{};
    ufsHsExecuteUpgrade(
        rep, pwm, 3U,
        [&](uint32_t attr, uint32_t *val) { *val = mib[attr]; return true; },
        [&](uint32_t attr, uint32_t val) { mib[attr] = val; return true; },
        [&](uint32_t pwrModeVal, uint32_t *upmcrsOut) {
          mib[kPaPwrMode] = pwrModeVal;
          *upmcrsOut = kUfsUpmcrsPwrLocal;
          return true;
        },
        [](uint32_t, uint32_t *, uint32_t *) {},
        []() { return true; },
        []() { return false; });
    assert(rep.state == kUfsHsStateError && rep.lastErr == 32U);
  }
}

} // namespace

int main() {
  testPowerModeClassifier();
  testPlanTargetMatrix();
  testExecuteNoOpAndGuardPaths();
  testExecuteHappyPathHsG3AndG4();
  testExecuteAutomaticHsG3FallbackAndFailures();
  std::printf("babylon_ufs_hs_host_test: ALL 5 suites PASS\n");
  return 0;
}
