// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8550 Spectra 680 CAMSS Power/Clock/Pinmux & MIX Fold 3 Sensor Rail Sequencer.
//
// Zero IOKit, zero floating-point, zero heap allocation so the identical state
// machine runs inside XNU (BabylonCamera.cpp) and under Mac host ASan+UBSan
// Gate C tests (tests/babylon_camera_host_test.cpp).
//
// Register map verified against:
//   - Linux mainline drivers/clk/qcom/{gcc,camcc}-sm8550.c
//   - Linux mainline drivers/pinctrl/qcom/pinctrl-sm8550.c
//   - Xiaomi MIX Fold 3 live_os3_fdt.dts + HyperOS sensor powerSetting metadata
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "BabylonCamCore.h"

namespace babylon_cam {

// ---------------------------------------------------------------------------
// SM8550 GCC camera branch registers (base 0x00100000, gcc-sm8550.c)
// ---------------------------------------------------------------------------
constexpr uint32_t kGccCameraAhbCbcr       = 0x26004u; // critical
constexpr uint32_t kGccQmipCamNrtAhbCbcr   = 0x26008u; // hwcg_bit=1
constexpr uint32_t kGccQmipCamRtAhbCbcr    = 0x2600cu; // hwcg_bit=1
constexpr uint32_t kGccCameraXoCbcr        = 0x26028u; // critical

// ---------------------------------------------------------------------------
// SM8550 CAM_CC registers (base 0x0ade0000, camcc-sm8550.c)
// ---------------------------------------------------------------------------
constexpr uint32_t kCamCcGdscClkCbcr       = 0x1419cu; // critical (required for titan_top_gdsc)
constexpr uint32_t kCamCcSleepClkCbcr      = 0x142ccu; // critical
constexpr uint32_t kCamCcFastAhbRcg        = 0x10018u;
constexpr uint32_t kCamCcSlowAhbRcg        = 0x10148u;
constexpr uint32_t kCamCcCamnocAxiRcg      = 0x13de0u;
constexpr uint32_t kCamCcCoreAhbCbcr       = 0x1406cu; // BRANCH_HALT_DELAY
constexpr uint32_t kCamCcCpasAhbCbcr       = 0x13c90u; // BRANCH_HALT
constexpr uint32_t kCamCcCpasFastAhbCbcr   = 0x13c9cu; // BRANCH_HALT
constexpr uint32_t kCamCcCamnocAxiCbcr     = 0x13f0cu; // BRANCH_HALT

constexpr uint32_t kCamCcCciRcg[3]         = {0x13900u, 0x13a30u, 0x13b60u};
constexpr uint32_t kCamCcCciCbcr[3]        = {kCamCcCci0Cbcr, kCamCcCci1Cbcr, kCamCcCci2Cbcr};
constexpr uint32_t kCamCcMclkRcg[6]        = {0x15000u, 0x15130u, 0x15260u, 0x15390u, 0x154c0u, 0x155f0u};

// SM8550 CAM_CC_PLL0 (Lucid OLE at 0x0000, camcc-sm8550.c: 1200 MHz main / 600 MHz even / 400 MHz odd)
constexpr uint32_t kCamCcPll0Base          = 0x0000u;
constexpr uint32_t kPllModeOff             = 0x00u;
constexpr uint32_t kPllOpmodeOff           = 0x04u;
constexpr uint32_t kPllLValOff             = 0x10u;
constexpr uint32_t kPllAlphaOff            = 0x14u;
constexpr uint32_t kPllUserCtlOff          = 0x18u;
constexpr uint32_t kPllUserCtlUOff         = 0x1cu;
constexpr uint32_t kPllCfgCtlOff           = 0x20u;
constexpr uint32_t kPllCfgCtlUOff          = 0x24u;
constexpr uint32_t kPllCfgCtlU1Off         = 0x28u;
constexpr uint32_t kPllTestCtlOff          = 0x2cu;
constexpr uint32_t kPllTestCtlUOff         = 0x30u;
constexpr uint32_t kPllTestCtlU1Off        = 0x34u;
constexpr uint32_t kPllTestCtlU2Off        = 0x38u;
constexpr uint32_t kPllOutCtrlBit          = 1u << 0;
constexpr uint32_t kPllResetNBit           = 1u << 2;
constexpr uint32_t kPllLockDetBit          = 1u << 31;
constexpr uint32_t kPllEnableVoteRunBit    = 1u << 25;

// SM8550 L3 CSIPHY / CSID-lite / IFE-lite RCGs & CBCRs (camcc-sm8550.c)
constexpr uint32_t kCamCcCphyRxRcg         = 0x11290u; // PLL0_MAIN / 3 = 400 MHz (src=1, hid=5)
constexpr uint32_t kCamCcIfeLiteRcg        = 0x13000u; // PLL0_MAIN / 3 = 400 MHz (src=1, hid=5)
constexpr uint32_t kCamCcIfeLiteCbcr       = 0x1312cu;
constexpr uint32_t kCamCcCpasIfeLiteCbcr   = 0x13138u;
constexpr uint32_t kCamCcIfeLiteCsidRcg    = 0x1313cu; // PLL0_MAIN / 3 = 400 MHz (src=1, hid=5)
constexpr uint32_t kCamCcIfeLiteCphyRxCbcr = 0x13274u;
constexpr uint32_t kCamCcCsi1TimerRcg      = 0x15ab8u; // PLL0_EVEN / 1.5 = 400 MHz (src=2, hid=2)
constexpr uint32_t kCamCcCsi1TimerCbcr     = 0x15be4u;
constexpr uint32_t kCamCcCsiphy1Cbcr       = 0x15be8u;
constexpr uint32_t kCamCcCsi2TimerRcg      = 0x15becu; // PLL0_EVEN / 1.5 = 400 MHz (src=2, hid=2, camcc-sm8550.c)
constexpr uint32_t kCamCcCsi2TimerCbcr     = 0x15d18u;
constexpr uint32_t kCamCcCsiphy2Cbcr       = 0x15d1cu;
constexpr uint32_t kCamCcCsi4TimerRcg      = 0x15e54u; // PLL0_ODD / 1 = 400 MHz (src=3, hid=1)
constexpr uint32_t kCamCcCsi4TimerCbcr     = 0x15f80u;
constexpr uint32_t kCamCcCsiphy4Cbcr       = 0x15f84u;

constexpr uint32_t rcgCfgEncode(uint32_t src, uint32_t hid) {
    return ((src & 7u) << 8) | (hid & 0x1fu);
}

// RCG2 / CBCR / GDSC bit masks (matching Sm8550VideoCc.c proven SM8550 conventions)
constexpr uint32_t kRcgCmdUpdate           = 1u << 0;
constexpr uint32_t kRcgCmdRootEn           = 1u << 1;
constexpr uint32_t kRcgCmdRootOff          = 1u << 31;
constexpr uint32_t kRcgCfgOff              = 0x04u;
constexpr uint32_t kRcgCfgMask             = 0x1fu | (7u << 8) | (3u << 12) | (1u << 20);
// src=0 (BI_TCXO 19.2 MHz), pre_div=1 (hid=2*1-1=1), mode=0 (MND off), hw_clk_ctrl=0
constexpr uint32_t kRcgCfgBiTcxo19p2       = 0x01u;

constexpr uint32_t kCbcrEnableBit          = 1u << 0;
constexpr uint32_t kCbcrHwcgBit            = 1u << 1;

constexpr uint32_t kGdscSwCollapse         = 1u << 0;
constexpr uint32_t kGdscHwControl          = 1u << 1;
constexpr uint32_t kGdscSwOverride         = 1u << 2;
constexpr uint32_t kGdscRetainFfEnable     = 1u << 11;
constexpr uint32_t kGdscWaitMask           = (0xfu << 20) | (0xfu << 16) | (0xfu << 12);
// cam_cc_titan_top_gdsc: en_rest_wait_val=2, en_few_wait_val=2, clk_dis_wait_val=0xf
constexpr uint32_t kGdscTitanWaitVals      = (0xfu << 20) | (2u << 16) | (2u << 12);
constexpr uint32_t kGdscCfgOff             = 0x04u;
constexpr uint32_t kGdscPowerUpComplete    = 1u << 16;
constexpr uint32_t kGdscPowerDownComplete  = 1u << 15;
constexpr uint32_t kGdscPollUs             = 2000u;

// TLMM pin configuration helpers (pinctrl-sm8550.c / TouchBoard.h)
constexpr uint32_t kTlmmPullNone           = 0u;
constexpr uint32_t kTlmmPullDown           = 1u;
constexpr uint32_t kTlmmPullUp             = 3u;
constexpr uint32_t kTlmmOeBit              = 1u << 9;
constexpr uint32_t kTlmmEgpioPresentBit    = 1u << 11; // pinctrl-sm8550.c: .egpio_present = 11 (RO)
constexpr uint32_t kTlmmEgpioEnableBit     = 1u << 12; // pinctrl-sm8550.c: .egpio_enable = 12 (1 = APPS TLMM owns pin)
constexpr uint32_t kTlmmOutHigh            = 1u << 1;

constexpr uint32_t tlmmPinCfg(uint32_t func, uint32_t driveMa, uint32_t pull, bool oe = false) {
    const uint32_t drvCode = (driveMa >= 2u && driveMa <= 16u) ? ((driveMa / 2u) - 1u) : 0u;
    return (pull & 3u) | ((func & 0xfu) << 2) | ((drvCode & 7u) << 6) | (oe ? kTlmmOeBit : 0u);
}

// Mirror Linux pinctrl-msm.c msm_pinmux_set_mux(): for island-shared eGPIO pins
// (e.g. MIX Fold 3 FrontInner CAM_RESET5 GPIO42 with `qcom,apps`), setting
// EGPIO_ENABLE (bit 12) routes pin control from the island domain to APPS TLMM.
constexpr uint32_t tlmmApplyEgpioEnable(uint32_t curCtl, uint32_t cfg) {
    return (curCtl & kTlmmEgpioPresentBit) ? (cfg | kTlmmEgpioEnableBit) : cfg;
}

// ---------------------------------------------------------------------------
// SM8550 CCI TLMM pin table (verified against live_os3_fdt.dts & pinctrl-sm8550.c)
// ---------------------------------------------------------------------------
struct CciPinPair {
    uint8_t sdaGpio;
    uint8_t sclGpio;
    uint8_t func;
    uint8_t supported; // 0 for AON CCI (gpio208/209) not in standard TLMM
};

inline CciPinPair getCciPins(uint8_t cciIndex, uint8_t cciMaster) {
    if (cciIndex == 0u && cciMaster == 0u) return {110u, 111u, 1u, 1u};
    if (cciIndex == 0u && cciMaster == 1u) return {112u, 113u, 1u, 1u};
    if (cciIndex == 1u && cciMaster == 0u) return {114u, 115u, 1u, 1u};
    // CCI1 M1 (AON CCI, gpio208/209) has `qcom,apps` in live_os3_fdt.dts -> standard TLMM eGPIO (bit 11/12)!
    if (cciIndex == 1u && cciMaster == 1u) return {208u, 209u, 1u, 1u};
    if (cciIndex == 2u && cciMaster == 0u) return { 74u,  75u, 1u, 1u};
    return {0xffu, 0xffu, 0u, 0u};
}

// ---------------------------------------------------------------------------
// SM8550 CAM_CC + GCC pure-integer controller
// ---------------------------------------------------------------------------
enum CamCcStep : uint8_t {
    kCamCcStepOk          = 0u,
    kCamCcStepBadArg      = 1u,
    kCamCcStepGccAhb      = 2u,
    kCamCcStepGdscClk     = 3u,
    kCamCcStepTitanGdsc   = 4u,
    kCamCcStepSlowAhbRcg  = 5u,
    kCamCcStepCoreAhb     = 6u,
    kCamCcStepCpasAhb     = 7u,
    kCamCcStepFastAhbRcg  = 8u,
    kCamCcStepCpasFastAhb = 9u,
    kCamCcStepCamnocRcg   = 10u,
    kCamCcStepCamnocAxi   = 11u,
    kCamCcStepCciRcg      = 12u,
    kCamCcStepCciCbcr     = 13u,
    kCamCcStepMclkRcg     = 14u,
    kCamCcStepMclkCbcr    = 15u,
    kCamCcStepPll0Lock    = 16u,
    kCamCcStepL3Rcg       = 17u,
    kCamCcStepL3Cbcr      = 18u,
};

struct CamCcIo {
    void *ctx;
    uint32_t (*rdGcc)(void *ctx, uint32_t off);
    void (*wrGcc)(void *ctx, uint32_t off, uint32_t v);
    uint32_t (*rdCamCc)(void *ctx, uint32_t off);
    void (*wrCamCc)(void *ctx, uint32_t off, uint32_t v);
    void (*udelay)(void *ctx, uint32_t us);
};

struct CamCcState {
    uint8_t gccEnabled;
    uint8_t titanTopOn;
    uint8_t ahbEnabled;
    uint8_t pll0Enabled;
    uint8_t l3ClocksEnabled;
    uint8_t l3CsiphyIdx;
    uint8_t cciEnabledMask;   // bit i = CCI i clock enabled
    uint8_t mclkEnabledMask;  // bit i = MCLK i clock enabled
    uint8_t failedStep;       // CamCcStep
    uint32_t failedRegVal;
};

inline void camCcUpdateGcc(const CamCcIo &io, uint32_t off, uint32_t mask, uint32_t val) {
    io.wrGcc(io.ctx, off, (io.rdGcc(io.ctx, off) & ~mask) | (val & mask));
}

inline void camCcUpdate(const CamCcIo &io, uint32_t off, uint32_t mask, uint32_t val) {
    io.wrCamCc(io.ctx, off, (io.rdCamCc(io.ctx, off) & ~mask) | (val & mask));
}

inline bool camCcRcgWait(const CamCcIo &io, uint32_t rcg, uint32_t mask, uint32_t expected) {
    for (unsigned i = 0u; i < 500u; ++i) {
        if ((io.rdCamCc(io.ctx, rcg) & mask) == expected) return true;
        if (io.udelay) io.udelay(io.ctx, 1u);
    }
    return (io.rdCamCc(io.ctx, rcg) & mask) == expected;
}

inline bool camCcRcgSetCfg(const CamCcIo &io, uint32_t rcg, uint32_t cfgVal) {
    camCcUpdate(io, rcg, kRcgCmdRootEn, kRcgCmdRootEn);
    bool ok = camCcRcgWait(io, rcg, kRcgCmdRootOff, 0u);
    if (ok) {
        camCcUpdate(io, rcg + kRcgCfgOff, kRcgCfgMask, cfgVal);
        camCcUpdate(io, rcg, kRcgCmdUpdate, kRcgCmdUpdate);
        ok = camCcRcgWait(io, rcg, kRcgCmdUpdate, 0u);
    }
    camCcUpdate(io, rcg, kRcgCmdRootEn, 0u);
    return ok;
}

inline bool camCcRcgSetBiTcxo(const CamCcIo &io, uint32_t rcg) {
    return camCcRcgSetCfg(io, rcg, kRcgCfgBiTcxo19p2);
}

// Configure and lock SM8550 CAM_CC_PLL0 (Lucid OLE, camcc-sm8550.c: 1200/600/400 MHz).
inline bool camCcEnablePll0(const CamCcIo &io, CamCcState &st) {
    if (st.pll0Enabled) return true;
    if ((io.rdCamCc(io.ctx, kCamCcPll0Base + kPllUserCtlOff) & kPllEnableVoteRunBit) != 0u) {
        st.failedStep = kCamCcStepPll0Lock;
        st.failedRegVal = io.rdCamCc(io.ctx, kCamCcPll0Base + kPllUserCtlOff);
        return false;
    }
    const bool alreadyOn = ((io.rdCamCc(io.ctx, kCamCcPll0Base + kPllOpmodeOff) & 1u) != 0u) &&
                           ((io.rdCamCc(io.ctx, kCamCcPll0Base + kPllModeOff) & kPllOutCtrlBit) != 0u);
    if (!alreadyOn) {
        const uint32_t lval = 0x3eu | (0x44u << 16) | (0x44u << 24);
        io.wrCamCc(io.ctx, kCamCcPll0Base + kPllLValOff, lval);
        io.wrCamCc(io.ctx, kCamCcPll0Base + kPllAlphaOff, 0x8000u);
        io.wrCamCc(io.ctx, kCamCcPll0Base + kPllCfgCtlOff, 0x20485699u);
        io.wrCamCc(io.ctx, kCamCcPll0Base + kPllCfgCtlUOff, 0x00182261u);
        io.wrCamCc(io.ctx, kCamCcPll0Base + kPllCfgCtlU1Off, 0x82aa299cu);
        io.wrCamCc(io.ctx, kCamCcPll0Base + kPllUserCtlOff, 0x00008400u);
        io.wrCamCc(io.ctx, kCamCcPll0Base + kPllUserCtlUOff, 0x00000005u);
        io.wrCamCc(io.ctx, kCamCcPll0Base + kPllTestCtlOff, 0x00000000u);
        io.wrCamCc(io.ctx, kCamCcPll0Base + kPllTestCtlUOff, 0x00000003u);
        io.wrCamCc(io.ctx, kCamCcPll0Base + kPllTestCtlU1Off, 0x00009000u);
        io.wrCamCc(io.ctx, kCamCcPll0Base + kPllTestCtlU2Off, 0x00000034u);
        camCcUpdate(io, kCamCcPll0Base + kPllModeOff, kPllOutCtrlBit, 0u);
        io.wrCamCc(io.ctx, kCamCcPll0Base + kPllOpmodeOff, 0u);
        camCcUpdate(io, kCamCcPll0Base + kPllModeOff, kPllResetNBit, kPllResetNBit);
        io.wrCamCc(io.ctx, kCamCcPll0Base + kPllOpmodeOff, 1u);
        bool locked = false;
        for (unsigned i = 0u; i < 1500u; ++i) {
            if (io.rdCamCc(io.ctx, kCamCcPll0Base + kPllModeOff) & kPllLockDetBit) {
                locked = true;
                break;
            }
            if (io.udelay) io.udelay(io.ctx, 1u);
        }
        if (!locked) {
            st.failedStep = kCamCcStepPll0Lock;
            st.failedRegVal = io.rdCamCc(io.ctx, kCamCcPll0Base + kPllModeOff);
            io.wrCamCc(io.ctx, kCamCcPll0Base + kPllOpmodeOff, 0u);
            return false;
        }
        camCcUpdate(io, kCamCcPll0Base + kPllUserCtlOff, 0x7u, 0x7u);
        camCcUpdate(io, kCamCcPll0Base + kPllModeOff, kPllOutCtrlBit, kPllOutCtrlBit);
    }
    st.pll0Enabled = 1u;
    return true;
}

inline void camCcDisablePll0(const CamCcIo &io, CamCcState &st) {
    if (!st.pll0Enabled) return;
    if ((io.rdCamCc(io.ctx, kCamCcPll0Base + kPllUserCtlOff) & kPllEnableVoteRunBit) == 0u) {
        camCcUpdate(io, kCamCcPll0Base + kPllModeOff, kPllOutCtrlBit, 0u);
        if (io.udelay) io.udelay(io.ctx, 1u);
        camCcUpdate(io, kCamCcPll0Base + kPllUserCtlOff, 0x7u, 0u);
        io.wrCamCc(io.ctx, kCamCcPll0Base + kPllOpmodeOff, 0u);
    }
    st.pll0Enabled = 0u;
}

inline bool camCcBranch(const CamCcIo &io, uint32_t cbcr, bool on, bool skipHalt, bool checkHwcg) {
    camCcUpdate(io, cbcr, kCbcrEnableBit, on ? kCbcrEnableBit : 0u);
    if (skipHalt || (checkHwcg && (io.rdCamCc(io.ctx, cbcr) & kCbcrHwcgBit))) {
        if (io.udelay) io.udelay(io.ctx, 10u);
        return true;
    }
    for (unsigned i = 0u; i < 500u; ++i) {
        const bool isOff = (io.rdCamCc(io.ctx, cbcr) & kCbcrClkOffBit) != 0u;
        if (isOff != on) return true;
        if (io.udelay) io.udelay(io.ctx, 1u);
    }
    return ((io.rdCamCc(io.ctx, cbcr) & kCbcrClkOffBit) != 0u) != on;
}

inline bool camCcGdscPoll(const CamCcIo &io, uint32_t gdscr, bool on) {
    const uint32_t bit = on ? kGdscPowerUpComplete : kGdscPowerDownComplete;
    for (unsigned i = 0u; i < kGdscPollUs; ++i) {
        if (io.rdCamCc(io.ctx, gdscr + kGdscCfgOff) & bit) return true;
        if (io.udelay) io.udelay(io.ctx, 1u);
    }
    return (io.rdCamCc(io.ctx, gdscr + kGdscCfgOff) & bit) != 0u;
}

inline void camCcDisableTitanTop(const CamCcIo &io, CamCcState &st);

inline bool camCcEnableTitanTop(const CamCcIo &io, CamCcState &st) {
    st = {};
    if (!io.rdGcc || !io.wrGcc || !io.rdCamCc || !io.wrCamCc) {
        st.failedStep = kCamCcStepBadArg;
        return false;
    }

    // 1. Enable GCC camera AHB/XO/AXI clocks (gcc-sm8550.c critical + AXI branches)
    camCcUpdateGcc(io, kGccCameraAhbCbcr, kCbcrEnableBit, kCbcrEnableBit);
    camCcUpdateGcc(io, kGccCameraXoCbcr, kCbcrEnableBit, kCbcrEnableBit);
    camCcUpdateGcc(io, kGccQmipCamNrtAhbCbcr, kCbcrEnableBit, kCbcrEnableBit);
    camCcUpdateGcc(io, kGccQmipCamRtAhbCbcr, kCbcrEnableBit, kCbcrEnableBit);
    camCcUpdateGcc(io, kGccCameraHfAxiCbcr, kCbcrEnableBit, kCbcrEnableBit);
    camCcUpdateGcc(io, kGccCameraSfAxiCbcr, kCbcrEnableBit, kCbcrEnableBit);
    if (io.udelay) io.udelay(io.ctx, 20u);
    // Verify GCC_CAMERA_AHB_CLK (critical) un-halted (unless hwcg active)
    uint32_t gccAhb = 0u;
    for (unsigned i = 0u; i < 500u; ++i) {
        gccAhb = io.rdGcc(io.ctx, kGccCameraAhbCbcr);
        if ((gccAhb & kCbcrHwcgBit) != 0u || (gccAhb & kCbcrClkOffBit) == 0u) break;
        if (io.udelay) io.udelay(io.ctx, 1u);
    }
    if ((gccAhb & kCbcrHwcgBit) == 0u && (gccAhb & kCbcrClkOffBit) != 0u) {
        st.failedStep = kCamCcStepGccAhb;
        st.failedRegVal = gccAhb;
        return false;
    }
    st.gccEnabled = 1u;

    // 2. Enable CAM_CC critical GDSC & sleep clocks (cam_cc_sm8550_critical_cbcrs)
    camCcUpdate(io, kCamCcGdscClkCbcr, kCbcrEnableBit, kCbcrEnableBit);
    camCcUpdate(io, kCamCcSleepClkCbcr, kCbcrEnableBit, kCbcrEnableBit);
    if (io.udelay) io.udelay(io.ctx, 20u);

    // 3. Configure and power up cam_cc_titan_top_gdsc (0x14058, POLL_CFG_GDSCR)
    camCcUpdate(io, kCamCcTitanTopGdscr,
                kGdscHwControl | kGdscSwOverride | kGdscWaitMask,
                kGdscTitanWaitVals);
    camCcUpdate(io, kCamCcTitanTopGdscr, kGdscSwCollapse, 0u);
    if (!camCcGdscPoll(io, kCamCcTitanTopGdscr, true)) {
        st.failedStep = kCamCcStepTitanGdsc;
        st.failedRegVal = io.rdCamCc(io.ctx, kCamCcTitanTopGdscr + kGdscCfgOff);
        // Re-assert collapse on timeout
        camCcUpdate(io, kCamCcTitanTopGdscr, kGdscSwCollapse, kGdscSwCollapse);
        return false;
    }
    if (io.udelay) io.udelay(io.ctx, 5u);
    camCcUpdate(io, kCamCcTitanTopGdscr, kGdscRetainFfEnable, kGdscRetainFfEnable);
    st.titanTopOn = 1u;

    // 4. Enable CAMSS AHB & CAMNOC AXI clocks on BI_TCXO (19.2 MHz, PLL-free)
    if (!camCcRcgSetBiTcxo(io, kCamCcSlowAhbRcg)) {
        st.failedStep = kCamCcStepSlowAhbRcg;
        st.failedRegVal = io.rdCamCc(io.ctx, kCamCcSlowAhbRcg);
        camCcDisableTitanTop(io, st);
        return false;
    }
    if (!camCcBranch(io, kCamCcCoreAhbCbcr, true, true, false)) {
        st.failedStep = kCamCcStepCoreAhb;
        st.failedRegVal = io.rdCamCc(io.ctx, kCamCcCoreAhbCbcr);
        camCcDisableTitanTop(io, st);
        return false;
    }
    if (!camCcBranch(io, kCamCcCpasAhbCbcr, true, false, false)) {
        st.failedStep = kCamCcStepCpasAhb;
        st.failedRegVal = io.rdCamCc(io.ctx, kCamCcCpasAhbCbcr);
        camCcDisableTitanTop(io, st);
        return false;
    }
    if (!camCcRcgSetBiTcxo(io, kCamCcFastAhbRcg)) {
        st.failedStep = kCamCcStepFastAhbRcg;
        st.failedRegVal = io.rdCamCc(io.ctx, kCamCcFastAhbRcg);
        camCcDisableTitanTop(io, st);
        return false;
    }
    if (!camCcBranch(io, kCamCcCpasFastAhbCbcr, true, false, false)) {
        st.failedStep = kCamCcStepCpasFastAhb;
        st.failedRegVal = io.rdCamCc(io.ctx, kCamCcCpasFastAhbCbcr);
        camCcDisableTitanTop(io, st);
        return false;
    }
    if (!camCcRcgSetBiTcxo(io, kCamCcCamnocAxiRcg)) {
        st.failedStep = kCamCcStepCamnocRcg;
        st.failedRegVal = io.rdCamCc(io.ctx, kCamCcCamnocAxiRcg);
        camCcDisableTitanTop(io, st);
        return false;
    }
    if (!camCcBranch(io, kCamCcCamnocAxiCbcr, true, false, false)) {
        st.failedStep = kCamCcStepCamnocAxi;
        st.failedRegVal = io.rdCamCc(io.ctx, kCamCcCamnocAxiCbcr);
        camCcDisableTitanTop(io, st);
        return false;
    }
    st.ahbEnabled = 1u;
    return true;
}

inline bool camCcEnableCci(const CamCcIo &io, CamCcState &st, uint8_t cciIdx) {
    if (!st.titanTopOn || !st.ahbEnabled || cciIdx >= 3u) {
        st.failedStep = kCamCcStepBadArg;
        return false;
    }
    if (st.cciEnabledMask & (1u << cciIdx)) return true;
    if (!camCcRcgSetBiTcxo(io, kCamCcCciRcg[cciIdx])) {
        st.failedStep = kCamCcStepCciRcg;
        st.failedRegVal = io.rdCamCc(io.ctx, kCamCcCciRcg[cciIdx]);
        return false;
    }
    if (!camCcBranch(io, kCamCcCciCbcr[cciIdx], true, false, false)) {
        st.failedStep = kCamCcStepCciCbcr;
        st.failedRegVal = io.rdCamCc(io.ctx, kCamCcCciCbcr[cciIdx]);
        return false;
    }
    st.cciEnabledMask |= uint8_t(1u << cciIdx);
    return true;
}

inline void camCcDisableCci(const CamCcIo &io, CamCcState &st, uint8_t cciIdx) {
    if (cciIdx >= 3u || (st.cciEnabledMask & (1u << cciIdx)) == 0u) return;
    camCcBranch(io, kCamCcCciCbcr[cciIdx], false, false, false);
    st.cciEnabledMask &= uint8_t(~(1u << cciIdx));
}

inline bool camCcEnableMclk(const CamCcIo &io, CamCcState &st, uint8_t mclkIdx) {
    if (!st.titanTopOn || mclkIdx >= 6u) {
        st.failedStep = kCamCcStepBadArg;
        return false;
    }
    if (st.mclkEnabledMask & (1u << mclkIdx)) return true;
    if (!camCcRcgSetBiTcxo(io, kCamCcMclkRcg[mclkIdx])) {
        st.failedStep = kCamCcStepMclkRcg;
        st.failedRegVal = io.rdCamCc(io.ctx, kCamCcMclkRcg[mclkIdx]);
        return false;
    }
    if (!camCcBranch(io, kCamCcMclkCbcr[mclkIdx], true, false, false)) {
        st.failedStep = kCamCcStepMclkCbcr;
        st.failedRegVal = io.rdCamCc(io.ctx, kCamCcMclkCbcr[mclkIdx]);
        return false;
    }
    st.mclkEnabledMask |= uint8_t(1u << mclkIdx);
    return true;
}

inline void camCcDisableMclk(const CamCcIo &io, CamCcState &st, uint8_t mclkIdx) {
    if (mclkIdx >= 6u || (st.mclkEnabledMask & (1u << mclkIdx)) == 0u) return;
    camCcBranch(io, kCamCcMclkCbcr[mclkIdx], false, false, false);
    st.mclkEnabledMask &= uint8_t(~(1u << mclkIdx));
}

inline void camCcDisableL3CaptureClocks(const CamCcIo &io, CamCcState &st) {
    if (!st.l3ClocksEnabled) return;
    if (st.l3CsiphyIdx == 1u) {
        camCcBranch(io, kCamCcCsiphy1Cbcr, false, true, false);
        camCcBranch(io, kCamCcCsi1TimerCbcr, false, true, false);
        camCcRcgSetBiTcxo(io, kCamCcCsi1TimerRcg);
    } else if (st.l3CsiphyIdx == 2u) {
        camCcBranch(io, kCamCcCsiphy2Cbcr, false, true, false);
        camCcBranch(io, kCamCcCsi2TimerCbcr, false, true, false);
        camCcRcgSetBiTcxo(io, kCamCcCsi2TimerRcg);
    } else if (st.l3CsiphyIdx == 4u) {
        camCcBranch(io, kCamCcCsiphy4Cbcr, false, true, false);
        camCcBranch(io, kCamCcCsi4TimerCbcr, false, true, false);
        camCcRcgSetBiTcxo(io, kCamCcCsi4TimerRcg);
    }
    camCcBranch(io, kCamCcIfeLiteCphyRxCbcr, false, true, false);
    camCcBranch(io, kCamCcIfeLiteCsidCbcr, false, true, false);
    camCcBranch(io, kCamCcIfeLiteCbcr, false, true, false);
    camCcBranch(io, kCamCcCpasIfeLiteCbcr, false, true, false);
    camCcBranch(io, kCamCcIfeLiteAhbCbcr, false, true, false);
    camCcRcgSetBiTcxo(io, kCamCcCphyRxRcg);
    camCcRcgSetBiTcxo(io, kCamCcIfeLiteCsidRcg);
    camCcRcgSetBiTcxo(io, kCamCcIfeLiteRcg);
    camCcRcgSetBiTcxo(io, kCamCcCamnocAxiRcg);
    st.l3ClocksEnabled = 0u;
    camCcDisablePll0(io, st);
}

// Enable SM8550 L3 capture clocks (PLL0 1200/600/400 MHz + CAMNOC 400 MHz +
// IFE-lite0 + CSID-lite0 + CSIPHY{1|2|4} 400 MHz) for D-PHY 4-lane / C-PHY 3-trio capture.
inline bool camCcEnableL3CaptureClocks(const CamCcIo &io, CamCcState &st, uint8_t csiphyIdx) {
    if (!st.titanTopOn || !st.ahbEnabled || (csiphyIdx != 1u && csiphyIdx != 2u && csiphyIdx != 4u)) {
        st.failedStep = kCamCcStepBadArg;
        return false;
    }
    if (!camCcEnablePll0(io, st)) return false;

    const uint32_t cfgPll0MainDiv3 = rcgCfgEncode(1u, 5u); // 1200 / 3 = 400 MHz
    const uint32_t cfgPll0OddDiv1  = rcgCfgEncode(3u, 1u); // 400 / 1  = 400 MHz
    const uint32_t cfgPll0Even1p5  = rcgCfgEncode(2u, 2u); // 600 / 1.5 = 400 MHz

    if (!camCcRcgSetCfg(io, kCamCcCamnocAxiRcg, cfgPll0OddDiv1) ||
        !camCcRcgSetCfg(io, kCamCcCphyRxRcg, cfgPll0MainDiv3) ||
        !camCcRcgSetCfg(io, kCamCcIfeLiteRcg, cfgPll0MainDiv3) ||
        !camCcRcgSetCfg(io, kCamCcIfeLiteCsidRcg, cfgPll0MainDiv3)) {
        st.failedStep = kCamCcStepL3Rcg;
        camCcDisablePll0(io, st);
        return false;
    }
    uint32_t timerRcg = kCamCcCsi4TimerRcg;
    uint32_t timerCfg = cfgPll0OddDiv1;
    uint32_t timerCbcr = kCamCcCsi4TimerCbcr;
    uint32_t phyCbcr = kCamCcCsiphy4Cbcr;
    if (csiphyIdx == 1u) {
        timerRcg  = kCamCcCsi1TimerRcg;
        timerCfg  = cfgPll0Even1p5;
        timerCbcr = kCamCcCsi1TimerCbcr;
        phyCbcr   = kCamCcCsiphy1Cbcr;
    } else if (csiphyIdx == 2u) {
        timerRcg  = kCamCcCsi2TimerRcg;
        timerCfg  = cfgPll0Even1p5;
        timerCbcr = kCamCcCsi2TimerCbcr;
        phyCbcr   = kCamCcCsiphy2Cbcr;
    }
    if (!camCcRcgSetCfg(io, timerRcg, timerCfg)) {
        st.failedStep = kCamCcStepL3Rcg;
        camCcDisablePll0(io, st);
        return false;
    }

    st.l3CsiphyIdx = csiphyIdx;
    st.l3ClocksEnabled = 1u;
    if (!camCcBranch(io, kCamCcIfeLiteAhbCbcr, true, false, false) ||
        !camCcBranch(io, kCamCcCpasIfeLiteCbcr, true, false, false) ||
        !camCcBranch(io, kCamCcIfeLiteCbcr, true, false, false) ||
        !camCcBranch(io, kCamCcIfeLiteCsidCbcr, true, false, false) ||
        !camCcBranch(io, kCamCcIfeLiteCphyRxCbcr, true, false, false) ||
        !camCcBranch(io, timerCbcr, true, false, false) ||
        !camCcBranch(io, phyCbcr, true, false, false)) {
        st.failedStep = kCamCcStepL3Cbcr;
        camCcDisableL3CaptureClocks(io, st);
        return false;
    }
    return true;
}

inline void camCcDisableTitanTop(const CamCcIo &io, CamCcState &st) {
    camCcDisableL3CaptureClocks(io, st);
    for (uint8_t i = 0u; i < 6u; ++i) camCcDisableMclk(io, st, i);
    for (uint8_t i = 0u; i < 3u; ++i) camCcDisableCci(io, st, i);
    if (st.ahbEnabled) {
        camCcBranch(io, kCamCcCamnocAxiCbcr, false, true, false);
        camCcBranch(io, kCamCcCpasFastAhbCbcr, false, true, false);
        camCcBranch(io, kCamCcCpasAhbCbcr, false, true, false);
        camCcBranch(io, kCamCcCoreAhbCbcr, false, true, false);
        st.ahbEnabled = 0u;
    }
    if (st.titanTopOn) {
        camCcUpdate(io, kCamCcTitanTopGdscr, kGdscSwCollapse, kGdscSwCollapse);
        (void)camCcGdscPoll(io, kCamCcTitanTopGdscr, false);
        st.titanTopOn = 0u;
    }
}

// ---------------------------------------------------------------------------
// MIX Fold 3 per-sensor power rail plans (live_os3_fdt.dts + HyperOS blobs)
//
// CRITICAL: `smpg4` (pm_v6g_s4) is shared with UFS (ufshc@1d84000) and Wi-Fi/BT!
// It is marked `shared=1` and is NEVER disabled during camera teardown.
// ---------------------------------------------------------------------------
constexpr unsigned kMaxSensorVrmRails  = 5u;
constexpr unsigned kMaxSensorGpioRails = 4u;

struct SensorVrmRail {
    char     name[8];    // cmd-db 8-byte resource ID (e.g. "bobb2", "ldon1", "ldon5")
    uint16_t mv;         // target voltage in mV
    uint8_t  vrmMode;    // 7 = PMIC5_LDO HPM; 0 = do not write mode register (BOB/SMPS)
    uint8_t  shared;     // 1 = shared with non-camera subsystems (NEVER disable!)
    uint8_t  delayMs;    // post-enable settle delay (ms)
};

struct SensorGpioRail {
    uint8_t gpio;        // TLMM GPIO number
    uint8_t delayMs;     // post-enable settle delay (ms)
    uint8_t level;       // 1 = drive HIGH (active-high LDO / FrontInner MIPI sel), 0 = drive LOW (FrontOuter MIPI sel)
};

struct SensorPowerPlan {
    uint8_t sensorId;
    uint8_t mclkDriveMa;
    uint8_t vrmCount;
    uint8_t gpioCount;
    SensorVrmRail  vrm[kMaxSensorVrmRails];
    SensorGpioRail gpio[kMaxSensorGpioRails];
};

inline bool getSensorPowerPlan(uint8_t sensorId, SensorPowerPlan &plan) {
    plan = {};
    plan.sensorId = sensorId;
    switch (sensorId) {
        case kBabylonCamSensorRearUW: // qcom,cam-sensor3 (OV13B10, CCI0 M1, MCLK1 GPIO101, RST GPIO117)
            plan.mclkDriveMa = 6u;
            plan.vrmCount = 4u;
            plan.vrm[0] = {{'b','o','b','b','1',0,0,0}, 3300u, 0u, 1u, 1u}; // cam_bob1 (SHARED w/ wcd938x mic bias - NEVER OFF!)
            plan.vrm[1] = {{'b','o','b','b','2',0,0,0}, 3296u, 0u, 0u, 2u}; // cam_bob2 (pmic5-bob)
            plan.vrm[2] = {{'l','d','o','n','1',0,0,0}, 1200u, 7u, 0u, 0u}; // cam_vdig (pm8010n_l1)
            plan.vrm[3] = {{'l','d','o','n','5',0,0,0}, 1800u, 7u, 0u, 0u}; // cam_vio  (pm8010n_l5)
            plan.gpioCount = 1u;
            plan.gpio[0] = {66u, 1u, 1u}; // 0x42 camera_ultra_avdd_ldo (2.8V)
            return true;

        case kBabylonCamSensorFrontInner: // qcom,cam-sensor1 (OV20B, CCI0 M1, MCLK5 GPIO105, RST GPIO42)
            plan.mclkDriveMa = 4u;
            plan.vrmCount = 3u;
            plan.vrm[0] = {{'b','o','b','b','1',0,0,0}, 3300u, 0u, 1u, 1u}; // cam_bob1 (SHARED w/ wcd938x mic bias - NEVER OFF!)
            plan.vrm[1] = {{'s','m','p','g','4',0,0,0}, 1360u, 0u, 1u, 0u}; // cam_v_custom1 (SHARED w/ UFS/WiFi - NEVER OFF!)
            plan.vrm[2] = {{'l','d','o','n','5',0,0,0}, 1800u, 7u, 0u, 0u}; // cam_vio  (pm8010n_l5)
            plan.gpioCount = 3u;
            plan.gpio[0] = {180u, 2u, 1u}; // 0xb4 camera_front1_avdd_ldo (2.8V)
            plan.gpio[1] = { 97u, 2u, 1u}; // 0x61 camera_front1_dvdd_ldo (1.2V)
            plan.gpio[2] = { 91u, 2u, 1u}; // 0x5b camera_v_swio_front_regulator HIGH -> FrontInner on CSIPHY4
            return true;

        case kBabylonCamSensorFrontOuter: // qcom,cam-sensor2 (OV20B, CCI1 M1 GPIO208/209, MCLK4 GPIO104, RST GPIO120)
            plan.mclkDriveMa = 4u;
            plan.vrmCount = 5u;
            plan.vrm[0] = {{'b','o','b','b','1',0,0,0}, 3300u, 0u, 1u, 1u}; // cam_bob1 (SHARED w/ wcd938x mic bias - NEVER OFF!)
            plan.vrm[1] = {{'s','m','p','g','4',0,0,0}, 1360u, 0u, 1u, 0u}; // cam_v_custom1 (SHARED w/ UFS/WiFi - NEVER OFF!)
            plan.vrm[2] = {{'l','d','o','n','5',0,0,0}, 1800u, 7u, 0u, 0u}; // cam_vio  (pm8010n_l5)
            plan.vrm[3] = {{'l','d','o','m','3',0,0,0}, 2800u, 7u, 0u, 2u}; // cam_vana (pm8010m_l3, camera-only)
            plan.vrm[4] = {{'l','d','o','m','1',0,0,0}, 1200u, 7u, 0u, 2u}; // cam_vdig (pm8010m_l1, camera-only)
            plan.gpioCount = 1u;
            plan.gpio[0] = { 91u, 2u, 0u}; // 0x5b camera_v_swio_front_regulator LOW -> FrontOuter on CSIPHY4
            return true;

        case kBabylonCamSensorRearMain: // qcom,cam-sensor0 (IMX800, CCI1 M0, MCLK2 GPIO102, RST GPIO118)
            plan.mclkDriveMa = 4u;
            plan.vrmCount = 5u;
            plan.vrm[0] = {{'b','o','b','b','2',0,0,0}, 3296u, 0u, 0u,  2u}; // cam_bob2 (pmic5-bob)
            plan.vrm[1] = {{'l','d','o','m','4',0,0,0}, 3104u, 7u, 0u, 10u}; // cam_vaf  (pm8010m_l4)
            plan.vrm[2] = {{'l','d','o','m','2',0,0,0}, 1150u, 7u, 0u,  0u}; // cam_vdig (pm8010m_l2)
            plan.vrm[3] = {{'l','d','o','n','5',0,0,0}, 1800u, 7u, 0u,  1u}; // cam_vio  (pm8010n_l5)
            plan.vrm[4] = {{'l','d','o','m','7',0,0,0}, 3104u, 7u, 0u,  1u}; // cam_v_custom2 (pm8010m_l7)
            plan.gpioCount = 2u;
            plan.gpio[0] = { 88u, 0u, 1u}; // 0x58 camera_wide_avdd1_ldo (2.8V)
            plan.gpio[1] = {181u, 1u, 1u}; // 0xb5 camera_wide_avdd2_ldo (1.8V)
            return true;

        default:
            return false;
    }
}

struct SensorRailIo {
    void *ctx;
    bool (*vrmSet)(void *ctx, const char *name, uint16_t mv, uint8_t vrmMode, bool enable);
    uint32_t (*rdTlmm)(void *ctx, uint32_t off);
    void (*wrTlmm)(void *ctx, uint32_t off, uint32_t v);
    void (*udelay)(void *ctx, uint32_t us);
};

struct SensorRailState {
    SensorPowerPlan plan;
    uint32_t savedGpioCtl[kMaxSensorGpioRails];
    uint32_t savedResetCtl;
    uint32_t savedMclkCtl;
    uint32_t savedSdaCtl;
    uint32_t savedSclCtl;
    uint8_t  vrmOnMask;     // bit i = plan.vrm[i] enabled
    uint8_t  gpioOnMask;    // bit i = plan.gpio[i] driven high
    uint8_t  resetSaved;
    uint8_t  mclkPinSaved;
    uint8_t  cciPinSaved;
    uint8_t  resetGpio;
    uint8_t  mclkGpio;
    CciPinPair cciPins;
};

inline void tlmmDriveGpioOut(const SensorRailIo &io, uint8_t gpio, bool high) {
    if (!io.rdTlmm || !io.wrTlmm || gpio >= 210u) return;
    const uint32_t ctlOff = uint32_t(gpio) * kTlmmGpioStride;
    const uint32_t ioOff  = ctlOff + kTlmmGpioInOutOff;
    const uint32_t curCtl = io.rdTlmm(io.ctx, ctlOff);
    io.wrTlmm(io.ctx, ioOff, high ? kTlmmOutHigh : 0u);
    io.wrTlmm(io.ctx, ctlOff, tlmmApplyEgpioEnable(curCtl, tlmmPinCfg(0u, 2u, kTlmmPullNone, true)));
    io.wrTlmm(io.ctx, ioOff, high ? kTlmmOutHigh : 0u);
}

inline void configureCciPins(const SensorRailIo &io, SensorRailState &st, const SensorHwSpec &spec) {
    st.cciPins = getCciPins(spec.cciIndex, spec.cciMaster);
    if (!st.cciPins.supported || !io.rdTlmm || !io.wrTlmm) return;
    const uint32_t sdaOff = uint32_t(st.cciPins.sdaGpio) * kTlmmGpioStride;
    const uint32_t sclOff = uint32_t(st.cciPins.sclGpio) * kTlmmGpioStride;
    if (!st.cciPinSaved) {
        st.savedSdaCtl = io.rdTlmm(io.ctx, sdaOff);
        st.savedSclCtl = io.rdTlmm(io.ctx, sclOff);
        st.cciPinSaved = 1u;
    }
    const uint32_t cfg = tlmmPinCfg(st.cciPins.func, 2u, kTlmmPullUp, false);
    io.wrTlmm(io.ctx, sdaOff, tlmmApplyEgpioEnable(st.savedSdaCtl, cfg));
    io.wrTlmm(io.ctx, sclOff, tlmmApplyEgpioEnable(st.savedSclCtl, cfg));
}

inline void restoreCciPins(const SensorRailIo &io, SensorRailState &st) {
    if (!st.cciPinSaved || !st.cciPins.supported || !io.wrTlmm) return;
    io.wrTlmm(io.ctx, uint32_t(st.cciPins.sdaGpio) * kTlmmGpioStride, st.savedSdaCtl);
    io.wrTlmm(io.ctx, uint32_t(st.cciPins.sclGpio) * kTlmmGpioStride, st.savedSclCtl);
    st.cciPinSaved = 0u;
}

inline void configureMclkPin(const SensorRailIo &io, SensorRailState &st, const SensorHwSpec &spec, bool enable) {
    if (!io.rdTlmm || !io.wrTlmm || spec.mclkGpio >= 210u) return;
    const uint32_t off = uint32_t(spec.mclkGpio) * kTlmmGpioStride;
    if (enable) {
        if (!st.mclkPinSaved) {
            st.savedMclkCtl = io.rdTlmm(io.ctx, off);
            st.mclkGpio = spec.mclkGpio;
            st.mclkPinSaved = 1u;
        }
        const uint32_t drv = st.plan.mclkDriveMa ? st.plan.mclkDriveMa : 4u;
        io.wrTlmm(io.ctx, off, tlmmApplyEgpioEnable(st.savedMclkCtl, tlmmPinCfg(1u, drv, kTlmmPullNone, false)));
    } else if (st.mclkPinSaved) {
        io.wrTlmm(io.ctx, off, st.savedMclkCtl);
        st.mclkPinSaved = 0u;
    }
}

inline void setSensorResetPin(const SensorRailIo &io, SensorRailState &st, const SensorHwSpec &spec, bool high) {
    if (!io.rdTlmm || !io.wrTlmm || spec.resetGpio >= 210u) return;
    const uint32_t ctlOff = uint32_t(spec.resetGpio) * kTlmmGpioStride;
    if (!st.resetSaved) {
        st.savedResetCtl = io.rdTlmm(io.ctx, ctlOff);
        st.resetGpio = spec.resetGpio;
        st.resetSaved = 1u;
    }
    tlmmDriveGpioOut(io, spec.resetGpio, high);
}

inline void powerDownSensorRails(const SensorRailIo &io, SensorRailState &st) {
    // 1. Reverse-disable GPIO LDOs and restore CTL registers
    for (int i = int(st.plan.gpioCount) - 1; i >= 0; --i) {
        if (st.gpioOnMask & (1u << i)) {
            const uint8_t gpio = st.plan.gpio[i].gpio;
            tlmmDriveGpioOut(io, gpio, false);
            if (io.wrTlmm && gpio < 210u) {
                io.wrTlmm(io.ctx, uint32_t(gpio) * kTlmmGpioStride, st.savedGpioCtl[i]);
            }
            st.gpioOnMask &= uint8_t(~(1u << i));
        }
    }
    // 2. Reverse-disable non-shared RPMh VRM rails (NEVER disable shared rails like smpg4!)
    for (int i = int(st.plan.vrmCount) - 1; i >= 0; --i) {
        if ((st.vrmOnMask & (1u << i)) != 0u) {
            if (!st.plan.vrm[i].shared && io.vrmSet) {
                (void)io.vrmSet(io.ctx, st.plan.vrm[i].name, 0u, 0u, false);
            }
            st.vrmOnMask &= uint8_t(~(1u << i));
        }
    }
    // 3. Restore reset pin CTL if saved
    if (st.resetSaved && io.wrTlmm && st.resetGpio < 210u) {
        io.wrTlmm(io.ctx, uint32_t(st.resetGpio) * kTlmmGpioStride + kTlmmGpioInOutOff, 0u);
        io.wrTlmm(io.ctx, uint32_t(st.resetGpio) * kTlmmGpioStride, st.savedResetCtl);
        st.resetSaved = 0u;
    }
}

inline bool powerUpSensorRails(const SensorRailIo &io, SensorRailState &st, const SensorHwSpec &spec) {
    if (!getSensorPowerPlan(spec.sensorId, st.plan)) return false;
    st.vrmOnMask = 0u;
    st.gpioOnMask = 0u;

    // 1. Enable RPMh VRM rails in sequence
    for (uint8_t i = 0u; i < st.plan.vrmCount; ++i) {
        const SensorVrmRail &r = st.plan.vrm[i];
        if (!io.vrmSet || !io.vrmSet(io.ctx, r.name, r.mv, r.vrmMode, true)) {
            powerDownSensorRails(io, st);
            return false;
        }
        st.vrmOnMask |= uint8_t(1u << i);
        if (r.delayMs && io.udelay) io.udelay(io.ctx, uint32_t(r.delayMs) * 1000u);
    }

    // 2. Enable active-high GPIO LDO regulators (save CTL before driving output)
    for (uint8_t i = 0u; i < st.plan.gpioCount; ++i) {
        const uint8_t gpio = st.plan.gpio[i].gpio;
        if (!io.rdTlmm || !io.wrTlmm || gpio >= 210u) {
            powerDownSensorRails(io, st);
            return false;
        }
        st.savedGpioCtl[i] = io.rdTlmm(io.ctx, uint32_t(gpio) * kTlmmGpioStride);
        tlmmDriveGpioOut(io, gpio, st.plan.gpio[i].level != 0u);
        st.gpioOnMask |= uint8_t(1u << i);
        if (st.plan.gpio[i].delayMs && io.udelay) {
            io.udelay(io.ctx, uint32_t(st.plan.gpio[i].delayMs) * 1000u);
        }
    }
    return true;
}

} // namespace babylon_cam
