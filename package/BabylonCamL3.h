// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8550 Spectra 680/780 Bare-Metal L3 Capture Pipeline:
//   - CSIPHY Gen2 v2.1.2 (2-phase D-PHY 4-lane, camss-csiphy-3ph-1-0.c lane_regs_sm8550)
//   - CSID-lite0 Gen3 (0x0acca000, camss-csid-gen3.c, RDI0 MIPI RAW10 DT=0x2b)
//   - IFE-lite0 Gen3 / VFE 780 (0x0accb000, camss-vfe-gen3.c, BUS_REG_BASE=0x200, WM0, >>8 addr)
//   - Pure-integer 3-slot ping-pong buffer manager & OV13B10 AE/AWB loop
//
// Zero IOKit, zero floating-point, zero heap allocation so the identical code
// runs inside XNU (BabylonCamera.cpp) and under Gate C Mac host ASan+UBSan tests.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace babylon_cam {

// ---------------------------------------------------------------------------
// SM8550 L3 Physical Bases (verified against Linux mainline sm8550.dtsi)
// ---------------------------------------------------------------------------
constexpr uint64_t kCsiphyRegionBytes   = 0x2000ull;
constexpr uint64_t kCsidLite0BasePa     = 0x0acca000ull;
constexpr uint64_t kCsidLiteRegionBytes = 0x1000ull;
constexpr uint64_t kVfeLite0BasePa      = 0x0accb000ull;
constexpr uint64_t kVfeLiteRegionBytes  = 0x2000ull;

// ---------------------------------------------------------------------------
// CSIPHY Gen2 v2.1.2 (camss-csiphy-3ph-1-0.c, SM8550 offset = 0x1000)
// ---------------------------------------------------------------------------
constexpr uint32_t kCsiphyCmnOff = 0x1000u;
constexpr uint32_t csiphyCmnCtrl(unsigned n) { return kCsiphyCmnOff + 4u * n; }

constexpr uint8_t kCsiphyParamDefault    = 0u;
constexpr uint8_t kCsiphyParamSettleLow  = 2u;
constexpr uint8_t kCsiphyParamSettleHigh = 3u;

struct CsiphyRegEntry {
    uint16_t reg;
    uint8_t  val;
    uint8_t  delayUs;
    uint8_t  type;
};

#ifdef KERNEL
#define BCAM_L3_DC __attribute__((section("__DATA_CONST,__const")))
#else
#define BCAM_L3_DC
#endif

// Exact Linux mainline lane_regs_sm8550[] (GEN2 2.1.2 2PH D-PHY 4-lane mode)
constexpr CsiphyRegEntry kSm8550CsiphyLaneRegs[] BCAM_L3_DC = {
    {0x0E90u, 0x0Fu, 0u, kCsiphyParamDefault},
    {0x0E98u, 0x08u, 0u, kCsiphyParamDefault},
    {0x0E94u, 0x07u, 1u, kCsiphyParamDefault},
    {0x00A0u, 0x00u, 0u, kCsiphyParamDefault},
    {0x0090u, 0x0Fu, 0u, kCsiphyParamDefault},
    {0x0098u, 0x08u, 0u, kCsiphyParamDefault},
    {0x0094u, 0x07u, 1u, kCsiphyParamDefault},
    {0x0494u, 0x00u, 0u, kCsiphyParamDefault},
    {0x04A0u, 0x00u, 0u, kCsiphyParamDefault},
    {0x0490u, 0x0Fu, 0u, kCsiphyParamDefault},
    {0x0498u, 0x08u, 0u, kCsiphyParamDefault},
    {0x0494u, 0x07u, 1u, kCsiphyParamDefault},
    {0x0894u, 0x00u, 0u, kCsiphyParamDefault},
    {0x08A0u, 0x00u, 0u, kCsiphyParamDefault},
    {0x0890u, 0x0Fu, 0u, kCsiphyParamDefault},
    {0x0898u, 0x08u, 0u, kCsiphyParamDefault},
    {0x0894u, 0x07u, 1u, kCsiphyParamDefault},
    {0x0C94u, 0x00u, 0u, kCsiphyParamDefault},
    {0x0CA0u, 0x00u, 0u, kCsiphyParamDefault},
    {0x0C90u, 0x0Fu, 0u, kCsiphyParamDefault},
    {0x0C98u, 0x08u, 0u, kCsiphyParamDefault},
    {0x0C94u, 0x07u, 1u, kCsiphyParamDefault},
    {0x0E30u, 0x00u, 0u, kCsiphyParamDefault},
    {0x0E28u, 0x04u, 0u, kCsiphyParamDefault},
    {0x0E00u, 0x80u, 0u, kCsiphyParamDefault},
    {0x0E0Cu, 0xFFu, 0u, kCsiphyParamDefault},
    {0x0E38u, 0x1Fu, 0u, kCsiphyParamDefault},
    {0x0E2Cu, 0x01u, 0u, kCsiphyParamDefault},
    {0x0E34u, 0x0Fu, 0u, kCsiphyParamDefault},
    {0x0E1Cu, 0x0Au, 0u, kCsiphyParamDefault},
    {0x0E14u, 0x60u, 0u, kCsiphyParamDefault},
    {0x0E3Cu, 0xB8u, 0u, kCsiphyParamDefault},
    {0x0E04u, 0x0Cu, 0u, kCsiphyParamDefault},
    {0x0E20u, 0x00u, 0u, kCsiphyParamDefault},
    {0x0E08u, 0x10u, 0u, kCsiphyParamSettleLow},
    {0x0E10u, 0x52u, 0u, kCsiphyParamDefault},
    {0x0030u, 0x00u, 0u, kCsiphyParamDefault},
    {0x0000u, 0x8Eu, 0u, kCsiphyParamDefault},
    {0x0038u, 0xFEu, 0u, kCsiphyParamDefault},
    {0x002Cu, 0x01u, 0u, kCsiphyParamDefault},
    {0x0034u, 0x0Fu, 0u, kCsiphyParamDefault},
    {0x001Cu, 0x0Au, 0u, kCsiphyParamDefault},
    {0x0014u, 0x60u, 0u, kCsiphyParamDefault},
    {0x003Cu, 0xB8u, 0u, kCsiphyParamDefault},
    {0x0004u, 0x0Cu, 0u, kCsiphyParamDefault},
    {0x0020u, 0x00u, 0u, kCsiphyParamDefault},
    {0x0008u, 0x10u, 0u, kCsiphyParamSettleLow},
    {0x0010u, 0x52u, 0u, kCsiphyParamDefault},
    {0x0430u, 0x00u, 0u, kCsiphyParamDefault},
    {0x0400u, 0x8Eu, 0u, kCsiphyParamDefault},
    {0x0438u, 0xFEu, 0u, kCsiphyParamDefault},
    {0x042Cu, 0x01u, 0u, kCsiphyParamDefault},
    {0x0434u, 0x0Fu, 0u, kCsiphyParamDefault},
    {0x041Cu, 0x0Au, 0u, kCsiphyParamDefault},
    {0x0414u, 0x60u, 0u, kCsiphyParamDefault},
    {0x043Cu, 0xB8u, 0u, kCsiphyParamDefault},
    {0x0404u, 0x0Cu, 0u, kCsiphyParamDefault},
    {0x0420u, 0x00u, 0u, kCsiphyParamDefault},
    {0x0408u, 0x10u, 0u, kCsiphyParamSettleLow},
    {0x0410u, 0x52u, 0u, kCsiphyParamDefault},
    {0x0830u, 0x00u, 0u, kCsiphyParamDefault},
    {0x0800u, 0x8Eu, 0u, kCsiphyParamDefault},
    {0x0838u, 0xFEu, 0u, kCsiphyParamDefault},
    {0x082Cu, 0x01u, 0u, kCsiphyParamDefault},
    {0x0834u, 0x0Fu, 0u, kCsiphyParamDefault},
    {0x081Cu, 0x0Au, 0u, kCsiphyParamDefault},
    {0x0814u, 0x60u, 0u, kCsiphyParamDefault},
    {0x083Cu, 0xB8u, 0u, kCsiphyParamDefault},
    {0x0804u, 0x0Cu, 0u, kCsiphyParamDefault},
    {0x0820u, 0x00u, 0u, kCsiphyParamDefault},
    {0x0808u, 0x10u, 0u, kCsiphyParamSettleLow},
    {0x0810u, 0x52u, 0u, kCsiphyParamDefault},
    {0x0C30u, 0x00u, 0u, kCsiphyParamDefault},
    {0x0C00u, 0x8Eu, 0u, kCsiphyParamDefault},
    {0x0C38u, 0xFEu, 0u, kCsiphyParamDefault},
    {0x0C2Cu, 0x01u, 0u, kCsiphyParamDefault},
    {0x0C34u, 0x0Fu, 0u, kCsiphyParamDefault},
    {0x0C1Cu, 0x0Au, 0u, kCsiphyParamDefault},
    {0x0C14u, 0x60u, 0u, kCsiphyParamDefault},
    {0x0C3Cu, 0xB8u, 0u, kCsiphyParamDefault},
    {0x0C04u, 0x0Cu, 0u, kCsiphyParamDefault},
    {0x0C20u, 0x00u, 0u, kCsiphyParamDefault},
    {0x0C08u, 0x10u, 0u, kCsiphyParamSettleLow},
    {0x0C10u, 0x52u, 0u, kCsiphyParamDefault},
    {0x0094u, 0xD7u, 0u, kCsiphyParamDefault},
    {0x005Cu, 0x04u, 0u, kCsiphyParamDefault},
    {0x0060u, 0xBDu, 0u, kCsiphyParamDefault},
    {0x0064u, 0x7Fu, 0u, kCsiphyParamDefault},
    {0x0494u, 0xD7u, 0u, kCsiphyParamDefault},
    {0x045Cu, 0x04u, 0u, kCsiphyParamDefault},
    {0x0460u, 0xBDu, 0u, kCsiphyParamDefault},
    {0x0464u, 0x7Fu, 0u, kCsiphyParamDefault},
    {0x0894u, 0xD7u, 0u, kCsiphyParamDefault},
    {0x085Cu, 0x04u, 0u, kCsiphyParamDefault},
    {0x0860u, 0xBDu, 0u, kCsiphyParamDefault},
    {0x0864u, 0x7Fu, 0u, kCsiphyParamDefault},
    {0x0C94u, 0xD7u, 0u, kCsiphyParamDefault},
    {0x0C5Cu, 0x04u, 0u, kCsiphyParamDefault},
    {0x0C60u, 0xBDu, 0u, kCsiphyParamDefault},
    {0x0C64u, 0x7Fu, 0u, kCsiphyParamDefault},
};

// Exact Qualcomm SM8550 qcom,csiphy-v2.1.2 (cam_csiphy_2_1_2_hwreg.h) 3-Phase C-PHY 3-trio tables.
// 1) datarate_212_3p0Gsps (for IMX800 1920x1440: outputPixelClock=1.988 GHz -> 6.627 Gbps/trio = 2.90 GSpS).
//    Configures per-trio AFE/CDR equalizer (0x0268/0x0294=0x01/0x0278=0x17/0x0270=0x01/0x0274=0x00) + settle_cnt.
constexpr CsiphyRegEntry kSm8550Csiphy212Cphy3GspsDataRateRegs[36] BCAM_L3_DC = {
    // Trio 0 AFE + CDR (0x02xx)
    {0x0268u, 0xF1u,  0u, kCsiphyParamDefault},
    {0x0294u, 0x01u,  0u, kCsiphyParamDefault},
    {0x0288u, 0x20u,  0u, kCsiphyParamDefault},
    {0x0278u, 0x17u,  0u, kCsiphyParamDefault},
    {0x026Cu, 0x3Du,  0u, kCsiphyParamDefault},
    {0x028Cu, 0x30u,  0u, kCsiphyParamDefault},
    {0x0270u, 0x01u,  0u, kCsiphyParamDefault},
    {0x0274u, 0x00u,  0u, kCsiphyParamDefault},
    // Trio 1 AFE + CDR (0x06xx)
    {0x0668u, 0xF1u,  0u, kCsiphyParamDefault},
    {0x0694u, 0x01u,  0u, kCsiphyParamDefault},
    {0x0688u, 0x20u,  0u, kCsiphyParamDefault},
    {0x0678u, 0x17u,  0u, kCsiphyParamDefault},
    {0x066Cu, 0x3Du,  0u, kCsiphyParamDefault},
    {0x068Cu, 0x30u,  0u, kCsiphyParamDefault},
    {0x0670u, 0x01u,  0u, kCsiphyParamDefault},
    {0x0674u, 0x00u,  0u, kCsiphyParamDefault},
    // Trio 2 AFE + CDR (0x0Axx)
    {0x0A68u, 0xF1u,  0u, kCsiphyParamDefault},
    {0x0A94u, 0x01u,  0u, kCsiphyParamDefault},
    {0x0A88u, 0x20u,  0u, kCsiphyParamDefault},
    {0x0A78u, 0x17u,  0u, kCsiphyParamDefault},
    {0x0A6Cu, 0x3Du,  0u, kCsiphyParamDefault},
    {0x0A8Cu, 0x30u,  0u, kCsiphyParamDefault},
    {0x0A70u, 0x01u,  0u, kCsiphyParamDefault},
    {0x0A74u, 0x00u, 10u, kCsiphyParamDefault},
    // Datarate-sensitive settle_cnt (Trio 0/1/2)
    {0x020Cu, 0x20u,  0u, kCsiphyParamSettleLow},
    {0x0208u, 0x00u,  0u, kCsiphyParamSettleHigh},
    {0x0210u, 0x00u,  0u, kCsiphyParamDefault},
    {0x0214u, 0x00u,  0u, kCsiphyParamDefault},
    {0x060Cu, 0x20u,  0u, kCsiphyParamSettleLow},
    {0x0608u, 0x00u,  0u, kCsiphyParamSettleHigh},
    {0x0610u, 0x00u,  0u, kCsiphyParamDefault},
    {0x0614u, 0x00u,  0u, kCsiphyParamDefault},
    {0x0A0Cu, 0x20u,  0u, kCsiphyParamSettleLow},
    {0x0A08u, 0x00u,  0u, kCsiphyParamSettleHigh},
    {0x0A10u, 0x00u,  0u, kCsiphyParamDefault},
    {0x0A14u, 0x00u,  0u, kCsiphyParamDefault},
};

// 2) Exact SM8550 csiphy_3ph_v2_1_2_reg[69] (programmed AFTER datarate_212_3p0Gsps, BEFORE 0x1000=0x0E reset exit).
constexpr CsiphyRegEntry kSm8550CsiphyCphy3TrioRegs[69] BCAM_L3_DC = {
    // Trio 0/1/2 analog power/bias init
    {0x02F4u, 0x00u,  0u, kCsiphyParamDefault},
    {0x02F8u, 0x00u,  0u, kCsiphyParamDefault},
    {0x02FCu, 0x00u,  0u, kCsiphyParamDefault},
    {0x02F0u, 0xEFu,  3u, kCsiphyParamDefault},
    {0x06F4u, 0x00u,  0u, kCsiphyParamDefault},
    {0x06F8u, 0x00u,  0u, kCsiphyParamDefault},
    {0x06FCu, 0x00u,  0u, kCsiphyParamDefault},
    {0x06F0u, 0xEFu,  3u, kCsiphyParamDefault},
    {0x0AF4u, 0x00u,  0u, kCsiphyParamDefault},
    {0x0AF8u, 0x00u,  0u, kCsiphyParamDefault},
    {0x0AFCu, 0x00u,  0u, kCsiphyParamDefault},
    {0x0AF0u, 0xEFu,  3u, kCsiphyParamDefault},
    // Trio 0 core (0x02xx)
    {0x0204u, 0x00u,  0u, kCsiphyParamDefault},
    {0x02E4u, 0x00u,  0u, kCsiphyParamDefault},
    {0x02E8u, 0x7Fu,  0u, kCsiphyParamDefault},
    {0x02ECu, 0x7Fu,  0u, kCsiphyParamDefault},
    {0x0218u, 0x3Eu,  0u, kCsiphyParamDefault},
    {0x021Cu, 0x41u,  0u, kCsiphyParamDefault},
    {0x0220u, 0x41u,  0u, kCsiphyParamDefault},
    {0x0224u, 0x7Fu,  0u, kCsiphyParamDefault},
    {0x0228u, 0x00u,  0u, kCsiphyParamDefault},
    {0x022Cu, 0x00u,  0u, kCsiphyParamDefault},
    {0x0264u, 0x01u,  0u, kCsiphyParamDefault},
    {0x0244u, 0xB2u,  0u, kCsiphyParamDefault},
    {0x0310u, 0x35u,  0u, kCsiphyParamDefault},
    {0x02BCu, 0xD0u,  0u, kCsiphyParamDefault},
    {0x0254u, 0x00u,  0u, kCsiphyParamDefault},
    {0x0240u, 0x00u,  0u, kCsiphyParamDefault},
    {0x0260u, 0xA8u,  0u, kCsiphyParamDefault},
    {0x0284u, 0x00u,  0u, kCsiphyParamDefault},
    {0x0290u, 0x02u,  0u, kCsiphyParamDefault},
    // Trio 1 core (0x06xx)
    {0x0604u, 0x00u,  0u, kCsiphyParamDefault},
    {0x06E4u, 0x00u,  0u, kCsiphyParamDefault},
    {0x06E8u, 0x7Fu,  0u, kCsiphyParamDefault},
    {0x06ECu, 0x7Fu,  0u, kCsiphyParamDefault},
    {0x0618u, 0x3Eu,  0u, kCsiphyParamDefault},
    {0x061Cu, 0x41u,  0u, kCsiphyParamDefault},
    {0x0620u, 0x41u,  0u, kCsiphyParamDefault},
    {0x0624u, 0x7Fu,  0u, kCsiphyParamDefault},
    {0x0628u, 0x00u,  0u, kCsiphyParamDefault},
    {0x062Cu, 0x00u,  0u, kCsiphyParamDefault},
    {0x0664u, 0x01u,  0u, kCsiphyParamDefault},
    {0x0644u, 0xB2u,  0u, kCsiphyParamDefault},
    {0x0710u, 0x35u,  0u, kCsiphyParamDefault},
    {0x06BCu, 0xD0u,  0u, kCsiphyParamDefault},
    {0x0654u, 0x00u,  0u, kCsiphyParamDefault},
    {0x0640u, 0x00u,  0u, kCsiphyParamDefault},
    {0x0660u, 0xA8u,  0u, kCsiphyParamDefault},
    {0x0684u, 0x00u,  0u, kCsiphyParamDefault},
    {0x0690u, 0x02u,  0u, kCsiphyParamDefault},
    // Trio 2 core (0x0Axx)
    {0x0A04u, 0x00u,  0u, kCsiphyParamDefault},
    {0x0AE4u, 0x00u,  0u, kCsiphyParamDefault},
    {0x0AE8u, 0x7Fu,  0u, kCsiphyParamDefault},
    {0x0AECu, 0x7Fu,  0u, kCsiphyParamDefault},
    {0x0A18u, 0x3Eu,  0u, kCsiphyParamDefault},
    {0x0A1Cu, 0x41u,  0u, kCsiphyParamDefault},
    {0x0A20u, 0x41u,  0u, kCsiphyParamDefault},
    {0x0A24u, 0x7Fu,  0u, kCsiphyParamDefault},
    {0x0A28u, 0x00u,  0u, kCsiphyParamDefault},
    {0x0A2Cu, 0x00u,  0u, kCsiphyParamDefault},
    {0x0A64u, 0x01u,  0u, kCsiphyParamDefault},
    {0x0A44u, 0xB2u,  0u, kCsiphyParamDefault},
    {0x0B10u, 0x35u,  0u, kCsiphyParamDefault},
    {0x0ABCu, 0xD0u,  0u, kCsiphyParamDefault},
    {0x0A54u, 0x00u,  0u, kCsiphyParamDefault},
    {0x0A40u, 0x00u,  0u, kCsiphyParamDefault},
    {0x0A60u, 0xA8u,  0u, kCsiphyParamDefault},
    {0x0A84u, 0x00u,  0u, kCsiphyParamDefault},
    {0x0A90u, 0x02u,  0u, kCsiphyParamDefault},
};

struct MmIo32 {
    void *ctx;
    uint32_t (*rd32)(void *ctx, uint32_t off);
    void (*wr32)(void *ctx, uint32_t off, uint32_t v);
    void (*udelay)(void *ctx, uint32_t us);
};

// Sensor-specific CSIPHY settle_cnt for 400 MHz CSIPHY timer (2500 ps/tick, camss-csiphy-3ph-1-0.c):
//   - OV20B (FrontInner/FrontOuter, 0x4837=0x0b, ~1450 Mbps/lane): t_hs_prepare_max ~ 89 ns -> 0x1c (28)
//   - IMX800 (RearMain, C-PHY 3-trio, 2.90 GSpS/trio): datarate_212_3p0Gsps characterized default -> 0x20 (32)
//   - OV13B10 (RearUW, 0x4837=0x1d, ~550 Mbps/lane): t_hs_prepare_max ~ 96 ns -> 0x24 (36)
constexpr uint8_t kSm8550DefaultSettleCnt    = 0x24u;
constexpr uint8_t kSm8550Ov20bSettleCnt      = 0x1cu;
constexpr uint8_t kSm8550Imx800CphySettleCnt = 0x20u;

constexpr uint8_t sm8550SettleCntForSensor(uint8_t sensorId) {
    return (sensorId <= 1u) ? kSm8550Ov20bSettleCnt
                            : ((sensorId == 2u) ? kSm8550Imx800CphySettleCnt : kSm8550DefaultSettleCnt);
}

inline void csiphyEnableDphy4Lane(const MmIo32 &io, uint8_t settleCnt = kSm8550DefaultSettleCnt) {
    if (!io.wr32) return;
    // Reset pulse (5 ms)
    io.wr32(io.ctx, csiphyCmnCtrl(0u), 0x01u);
    if (io.udelay) io.udelay(io.ctx, 5000u);
    io.wr32(io.ctx, csiphyCmnCtrl(0u), 0x00u);

    // Enable clock lane (bit 7) + 4 data lanes (bits 0, 2, 4, 6) = 0xD5
    io.wr32(io.ctx, csiphyCmnCtrl(5u), 0xD5u);
    io.wr32(io.ctx, csiphyCmnCtrl(6u), 0x01u); // COMMON_PWRDN_B
    io.wr32(io.ctx, csiphyCmnCtrl(7u), 0x02u);
    io.wr32(io.ctx, csiphyCmnCtrl(0u), 0x00u);

    for (size_t i = 0u; i < (sizeof(kSm8550CsiphyLaneRegs) / sizeof(kSm8550CsiphyLaneRegs[0])); ++i) {
        const CsiphyRegEntry &e = kSm8550CsiphyLaneRegs[i];
        const uint32_t val = (e.type == kCsiphyParamSettleLow) ? uint32_t(settleCnt) : uint32_t(e.val);
        io.wr32(io.ctx, e.reg, val);
        if (e.delayUs && io.udelay) io.udelay(io.ctx, e.delayUs);
    }
    // Disable CSIPHY IRQ masks (CTRL11..21)
    for (unsigned n = 11u; n < 22u; ++n) {
        io.wr32(io.ctx, csiphyCmnCtrl(n), 0u);
    }
}

inline void csiphyEnableCphy3Trio(const MmIo32 &io, uint8_t settleCnt = kSm8550Imx800CphySettleCnt) {
    if (!io.wr32) return;
    // Exact SM8550 qcom,csiphy-v2.1.2 sequence (cam_csiphy_core.c + cam_csiphy_2_1_2_hwreg.h):
    // 1. Reset enter (csiphy_reset_enter_reg_2_1_2)
    io.wr32(io.ctx, csiphyCmnCtrl(0u), 0x01u);
    if (io.udelay) io.udelay(io.ctx, 10u);

    // 2. Lane enable (csiphy_lane_en_reg_2_1_2: CPHY_LANE_0|1|2 = BIT(1)|BIT(3)|BIT(5) = 0x2A)
    io.wr32(io.ctx, csiphyCmnCtrl(5u), 0x2Au);

    // 3. Common registers (csiphy_common_reg_2_1_2: 0x1084=0, 0x108C=0 [1us], 0x101C=0x7A, 0x1018=0x01)
    io.wr32(io.ctx, kCsiphyCmnOff + 0x84u, 0x00u);
    io.wr32(io.ctx, kCsiphyCmnOff + 0x8Cu, 0x00u);
    if (io.udelay) io.udelay(io.ctx, 1u);
    io.wr32(io.ctx, csiphyCmnCtrl(7u), 0x7Au);
    io.wr32(io.ctx, csiphyCmnCtrl(6u), 0x01u); // COMMON_PWRDN_B

    // 4. C-PHY data-rate AFE + CDR + settle_cnt (datarate_212_3p0Gsps for IMX800 2.90 GSpS)
    for (size_t i = 0u; i < (sizeof(kSm8550Csiphy212Cphy3GspsDataRateRegs) / sizeof(kSm8550Csiphy212Cphy3GspsDataRateRegs[0])); ++i) {
        const CsiphyRegEntry &e = kSm8550Csiphy212Cphy3GspsDataRateRegs[i];
        uint32_t val = e.val;
        if (e.type == kCsiphyParamSettleLow) val = uint32_t(settleCnt);
        else if (e.type == kCsiphyParamSettleHigh) val = 0u;
        io.wr32(io.ctx, e.reg, val);
        if (e.delayUs && io.udelay) io.udelay(io.ctx, e.delayUs);
    }

    // 5. 3-Phase lane core registers (csiphy_3ph_v2_1_2_reg)
    for (size_t i = 0u; i < (sizeof(kSm8550CsiphyCphy3TrioRegs) / sizeof(kSm8550CsiphyCphy3TrioRegs[0])); ++i) {
        const CsiphyRegEntry &e = kSm8550CsiphyCphy3TrioRegs[i];
        io.wr32(io.ctx, e.reg, uint32_t(e.val));
        if (e.delayUs && io.udelay) io.udelay(io.ctx, e.delayUs);
    }

    // 6. Disable CSIPHY IRQ masks (CTRL11..21)
    for (unsigned n = 11u; n < 22u; ++n) {
        io.wr32(io.ctx, csiphyCmnCtrl(n), 0u);
    }

    // 7. Release from reset LAST (cam_csiphy_release_from_reset_state: 0x1000 = 0x0E, 0xBE8 us)
    //    Latches all C-PHY trio AFE/CDR registers and starts embedded clock recovery.
    io.wr32(io.ctx, csiphyCmnCtrl(0u), 0x0Eu);
    if (io.udelay) io.udelay(io.ctx, 0xBE8u);
}

inline void csiphyDisable(const MmIo32 &io) {
    if (!io.wr32) return;
    io.wr32(io.ctx, csiphyCmnCtrl(5u), 0u);
    io.wr32(io.ctx, csiphyCmnCtrl(6u), 0u);
}

// ---------------------------------------------------------------------------
// CSID-lite0 Gen3 (0x0acca000, camss-csid-gen3.c, SM8550 is_lite=true)
// ---------------------------------------------------------------------------
constexpr uint32_t kCsidHwVersion         = 0x000u;
constexpr uint32_t kCsidRstCfg            = 0x00cu;
constexpr uint32_t kCsidRstCmd            = 0x010u;
constexpr uint32_t kCsidIrqCmd            = 0x014u;
constexpr uint32_t kCsidRupAupCmd         = 0x018u;
constexpr uint32_t kCsidTopIrqStatus      = 0x07cu;
constexpr uint32_t kCsidTopIrqMask        = 0x080u;
constexpr uint32_t kCsidTopIrqClear       = 0x084u;
constexpr uint32_t kCsidBufDoneIrqStatus  = 0x08cu;
constexpr uint32_t kCsidBufDoneIrqMask    = 0x090u;
constexpr uint32_t kCsidBufDoneIrqClear   = 0x094u;
constexpr uint32_t kCsidRxIrqStatus       = 0x09cu;
constexpr uint32_t kCsidRxIrqMask         = 0x0a0u;
constexpr uint32_t kCsidRxIrqClear        = 0x0a4u;
constexpr uint32_t kCsidRdi0IrqStatus     = 0x0ecu;
constexpr uint32_t kCsidRdi0IrqMask       = 0x0f0u;
constexpr uint32_t kCsidRdi0IrqClear      = 0x0f4u;
constexpr uint32_t kCsidRxCfg0            = 0x200u;
constexpr uint32_t kCsidRxCfg1            = 0x204u;
constexpr uint32_t kCsidRxTotalPkts       = 0x240u;
constexpr uint32_t kCsidRdi0Cfg0          = 0x500u;
constexpr uint32_t kCsidRdi0Ctrl          = 0x504u;
constexpr uint32_t kCsidRdi0Cfg1          = 0x510u;
constexpr uint32_t kCsidRdi0IrqSubPat     = 0x548u;
constexpr uint32_t kCsidRdi0IrqSubPer     = 0x54cu;

// SM8550 CSID-lite0 bit constants (camss-csid-gen3.c: BUF_DONE_IRQ_STATUS_RDI_OFFSET = 1)
constexpr uint32_t kCsidBufDoneRdi0Bit    = 1u << 1;
constexpr uint32_t kCsidRupAupRdi0Bits    = (1u << 4) | (1u << 20);
constexpr uint32_t kCsidDecodePayloadOnly = 0x0fu;
constexpr uint32_t kMipiDtRaw10           = 0x2bu;
constexpr uint32_t kCsidRdi0SofBit        = 1u << 12;
constexpr uint32_t kCsidRdi0RupDoneBit    = 1u << 23;

inline bool csidLiteReset(const MmIo32 &io) {
    if (!io.rd32 || !io.wr32) return false;
    io.wr32(io.ctx, kCsidTopIrqClear, 1u);
    io.wr32(io.ctx, kCsidIrqCmd, 1u);
    io.wr32(io.ctx, kCsidTopIrqMask, 1u);

    io.wr32(io.ctx, kCsidBufDoneIrqClear, kCsidBufDoneRdi0Bit);
    io.wr32(io.ctx, kCsidIrqCmd, 1u);
    io.wr32(io.ctx, kCsidBufDoneIrqMask, kCsidBufDoneRdi0Bit);

    io.wr32(io.ctx, kCsidRstCfg, (1u << 4) | 1u); // RST_LOCATION | RST_MODE
    io.wr32(io.ctx, kCsidRstCmd, (1u << 2) | 1u); // SELECT_IRQ_RST | SELECT_HW_RST

    bool done = false;
    for (unsigned i = 0u; i < 1000u; ++i) {
        if (io.rd32(io.ctx, kCsidTopIrqStatus) & 1u) {
            done = true;
            break;
        }
        if (io.udelay) io.udelay(io.ctx, 50u);
    }
    io.wr32(io.ctx, kCsidTopIrqClear, 1u);
    io.wr32(io.ctx, kCsidIrqCmd, 1u);
    return done;
}

inline void csidLiteStartRdi0(const MmIo32 &io,
                              uint8_t csiphyIdx,
                              uint8_t lanes = 4u,
                              uint8_t dataType = kMipiDtRaw10,
                              bool isCphy = false,
                              uint16_t laneAssign = 0x3210u) {
    if (!io.rd32 || !io.wr32 || lanes == 0u || lanes > 4u) return;
    // RDI0 CFG0: TIMESTAMP_EN(6) | TIMESTAMP_STB_SEL(8) | DECODE_FORMAT_PAYLOAD_ONLY(0xf<<12) | DT<<16 | VC=0 | DT_ID=0
    uint32_t cfg0 = (1u << 6) | (1u << 8) | (kCsidDecodePayloadOnly << 12) | (uint32_t(dataType) << 16);
    io.wr32(io.ctx, kCsidRdi0Cfg0, cfg0);

    // RDI0 CFG1: PACKING_MIPI(15) | PIX_STORE(10) | CROP_V(8) | CROP_H(7) | DROP_V(6) | DROP_H(5)
    const uint32_t cfg1 = (1u << 15) | (1u << 10) | (1u << 8) | (1u << 7) | (1u << 6) | (1u << 5);
    io.wr32(io.ctx, kCsidRdi0Cfg1, cfg1);

    io.wr32(io.ctx, kCsidRdi0IrqSubPer, 0u);
    io.wr32(io.ctx, kCsidRdi0IrqSubPat, 1u);
    io.wr32(io.ctx, kCsidRdi0Ctrl, 0u);
    io.wr32(io.ctx, kCsidRdi0Cfg0, cfg0 | (1u << 31)); // RDI_CFG0_EN

    // CSI2 RX CFG0 (cam_ife_csid_lite780.h):
    //   bits[2:0]   = lanes - 1
    //   bits[19:4]  = lane_cfg (0x3210 D-PHY 4-lane; 0x0210 C-PHY 3-trio on babylon IMX800)
    //   bits[23:20] = phy_num_sel (csiphyIdx + 1)
    //   bit[24]     = phy_type_sel (0 = D-PHY, 1 = C-PHY)
    const uint32_t rx0 = uint32_t(lanes - 1u) | (uint32_t(laneAssign) << 4) |
                         (uint32_t(csiphyIdx + 1u) << 20) | (isCphy ? (1u << 24) : 0u);
    io.wr32(io.ctx, kCsidRxCfg0, rx0);
    io.wr32(io.ctx, kCsidRxCfg1, 1u); // ECC_CORRECTION_EN

    // Clear and enable polled status bits (BUF_DONE RDI0 + SOF + RUP_DONE)
    io.wr32(io.ctx, kCsidBufDoneIrqClear, 0xffffffffu);
    io.wr32(io.ctx, kCsidRdi0IrqClear, 0xffffffffu);
    io.wr32(io.ctx, kCsidRxIrqClear, 0xffffffffu);
    io.wr32(io.ctx, kCsidIrqCmd, 1u);
    io.wr32(io.ctx, kCsidBufDoneIrqMask, kCsidBufDoneRdi0Bit);
    io.wr32(io.ctx, kCsidRdi0IrqMask, kCsidRdi0SofBit | kCsidRdi0RupDoneBit);

    // Start RDI0
    io.wr32(io.ctx, kCsidRdi0Ctrl, 1u);
}

inline void csidLiteRegUpdateRdi0(const MmIo32 &io) {
    if (!io.wr32) return;
    io.wr32(io.ctx, kCsidRupAupCmd, kCsidRupAupRdi0Bits);
}

struct CsidPollEvent {
    bool     bufDone;
    bool     sof;
    uint32_t rxPkts;
    uint32_t bufDoneRaw;
    uint32_t rdi0Raw;
    uint32_t rxRaw;
};

inline CsidPollEvent csidLitePollEvents(const MmIo32 &io) {
    CsidPollEvent ev{};
    if (!io.rd32 || !io.wr32) return ev;
    const uint32_t bd = io.rd32(io.ctx, kCsidBufDoneIrqStatus);
    const uint32_t r0 = io.rd32(io.ctx, kCsidRdi0IrqStatus);
    const uint32_t rx = io.rd32(io.ctx, kCsidRxIrqStatus);
    ev.bufDoneRaw = bd;
    ev.rdi0Raw = r0;
    ev.rxRaw = rx;
    ev.bufDone = (bd & kCsidBufDoneRdi0Bit) != 0u;
    ev.sof = (r0 & kCsidRdi0SofBit) != 0u;
    ev.rxPkts = io.rd32(io.ctx, kCsidRxTotalPkts);
    if (bd || r0 || rx) {
        if (bd) io.wr32(io.ctx, kCsidBufDoneIrqClear, bd);
        if (r0) io.wr32(io.ctx, kCsidRdi0IrqClear, r0);
        if (rx) io.wr32(io.ctx, kCsidRxIrqClear, rx);
        io.wr32(io.ctx, kCsidIrqCmd, 1u);
    }
    return ev;
}

inline void csidLiteStopRdi0(const MmIo32 &io) {
    if (!io.rd32 || !io.wr32) return;
    io.wr32(io.ctx, kCsidRdi0Ctrl, 0u);
    io.wr32(io.ctx, kCsidRdi0Cfg0, io.rd32(io.ctx, kCsidRdi0Cfg0) & ~(1u << 31));
    io.wr32(io.ctx, kCsidBufDoneIrqMask, 0u);
    io.wr32(io.ctx, kCsidRdi0IrqMask, 0u);
    io.wr32(io.ctx, kCsidTopIrqMask, 0u);
}

// ---------------------------------------------------------------------------
// IFE-lite0 Gen3 / VFE 780 (0x0accb000, camss-vfe-gen3.c, BUS_REG_BASE = 0x200)
// ---------------------------------------------------------------------------
constexpr uint32_t kVfeLiteBusCgcOverride      = 0x208u;
constexpr uint32_t kVfeLiteBusTestBusCtrl      = 0x2dcu;
constexpr uint32_t kVfeLiteWm0Cfg              = 0x400u;
constexpr uint32_t kVfeLiteWm0ImageAddr        = 0x404u;
constexpr uint32_t kVfeLiteWm0FrameIncr        = 0x408u;
constexpr uint32_t kVfeLiteWm0ImageCfg0        = 0x40cu;
constexpr uint32_t kVfeLiteWm0ImageCfg2        = 0x414u;
constexpr uint32_t kVfeLiteWm0PackerCfg        = 0x418u;
constexpr uint32_t kVfeLiteWm0IrqSubPer        = 0x430u;
constexpr uint32_t kVfeLiteWm0IrqSubPat        = 0x434u;
constexpr uint32_t kVfeLiteWm0FrmDropPer       = 0x438u;
constexpr uint32_t kVfeLiteWm0FrmDropPat       = 0x43cu;
constexpr uint32_t kVfeLiteWm0MmuPrefetchCfg   = 0x460u;
constexpr uint32_t kVfeLiteWm0MmuPrefetchMax   = 0x464u;

constexpr uint32_t kVfeWmCfgEn                 = 1u << 0;
constexpr uint32_t kVfeWmCfgMode               = 1u << 16;

inline void vfeLiteStartRdi0(const MmIo32 &io, uint64_t iova, uint32_t strideBytes, uint32_t height) {
    if (!io.wr32) return;
    const uint32_t alignedStride = (strideBytes + 15u) & ~15u;
    const uint32_t frameBytes = alignedStride * height;
    io.wr32(io.ctx, kVfeLiteBusCgcOverride, 0x07ffffffu);
    io.wr32(io.ctx, kVfeLiteBusTestBusCtrl, 0u);
    // VFE_780 (SM8550) shifts IMAGE_ADDR and FRAME_INCR right by 8 bits (256 B units)!
    io.wr32(io.ctx, kVfeLiteWm0FrameIncr, frameBytes >> 8);
    io.wr32(io.ctx, kVfeLiteWm0ImageCfg0, 0xffffu);
    io.wr32(io.ctx, kVfeLiteWm0ImageCfg2, 0xffffu);
    io.wr32(io.ctx, kVfeLiteWm0PackerCfg, 0u);
    io.wr32(io.ctx, kVfeLiteWm0FrmDropPer, 0u);
    io.wr32(io.ctx, kVfeLiteWm0FrmDropPat, 1u);
    io.wr32(io.ctx, kVfeLiteWm0IrqSubPer, 0u);
    io.wr32(io.ctx, kVfeLiteWm0IrqSubPat, 1u);
    io.wr32(io.ctx, kVfeLiteWm0MmuPrefetchCfg, 1u);
    io.wr32(io.ctx, kVfeLiteWm0MmuPrefetchMax, 0xffffffffu);
    io.wr32(io.ctx, kVfeLiteWm0ImageAddr, uint32_t(iova >> 8));
    io.wr32(io.ctx, kVfeLiteWm0Cfg, kVfeWmCfgEn | kVfeWmCfgMode);
}

inline void vfeLiteUpdateAddrRdi0(const MmIo32 &io, uint64_t iova) {
    if (!io.wr32) return;
    io.wr32(io.ctx, kVfeLiteWm0ImageAddr, uint32_t(iova >> 8));
}

inline void vfeLiteStopRdi0(const MmIo32 &io) {
    if (!io.wr32) return;
    io.wr32(io.ctx, kVfeLiteWm0Cfg, 0u);
}

// ---------------------------------------------------------------------------
// Pure-Integer 3-Slot Ping-Pong Buffer Manager
// ---------------------------------------------------------------------------
constexpr unsigned kL3PingPongSlots   = 3u;
constexpr uint64_t kL3SlotStrideBytes = 8u * 1024u * 1024u; // 8 MiB IOVA spacing (1 MiB unmapped SMMU guard)
constexpr uint32_t kL3SlotAllocBytes  = 7u * 1024u * 1024u; // 7 MiB scatter-gather (>= OV20B 2592*1944 RAW10 6.02 MiB + 256 KiB guard)
constexpr size_t   kL3SmmuTablePages  = 24u;                // 1 L1 + 1 L2 + 12 L3 (3 * 4x2MiB) = 14 pages <= 24
constexpr uint32_t kL3SmmuLeafBudget  = 8192u;              // 3 * 7 MiB / 4 KiB = 5376 4K leaves <= 8192
constexpr size_t   kL3MaxSmmuRanges   = 2048u;              // >= 3 * 7 MiB / 16 KiB XNU page = 1344 worst-case segments

// Collect sorted disjoint 4K-aligned SMMU ranges for one contiguous IOVA slot
// [iovaBase, iovaBase + slotBytes) backed by scattered physical segments.
// Merges physically adjacent runs and enforces outputLimit reach + capacity.
template <typename RangeT>
inline bool l3CollectSlotScatterRanges(uint64_t iovaBase,
                                       uint64_t slotBytes,
                                       uint64_t outputLimit,
                                       void *ctx,
                                       uint64_t (*nextSeg)(void *ctx, uint64_t offset, uint64_t *lenOut),
                                       RangeT *outRanges,
                                       size_t maxRanges,
                                       size_t &ioCount) {
    if (!nextSeg || !outRanges || slotBytes == 0u || (iovaBase & 4095u) != 0u || (slotBytes & 4095u) != 0u) {
        return false;
    }
    uint64_t off = 0u;
    while (off < slotBytes) {
        uint64_t segLen = 0u;
        const uint64_t pa = nextSeg(ctx, off, &segLen);
        if (pa == 0u || segLen == 0u || (pa & 4095u) != 0u) return false;
        uint64_t take = slotBytes - off;
        if (segLen < take) take = segLen;
        if ((take & 4095u) != 0u) return false;
        if (outputLimit != 0u && (pa >= outputLimit || take > outputLimit - pa)) return false;

        const uint64_t curIova = iovaBase + off;
        if (ioCount > 0u) {
            RangeT &prev = outRanges[ioCount - 1u];
            if (prev.iova + prev.bytes == curIova && prev.physical + prev.bytes == pa) {
                prev.bytes += take;
                off += take;
                continue;
            }
        }
        if (ioCount >= maxRanges) return false;
        outRanges[ioCount] = {};
        outRanges[ioCount].iova = curIova;
        outRanges[ioCount].physical = pa;
        outRanges[ioCount].bytes = take;
        ++ioCount;
        off += take;
    }
    return true;
}

struct L3PingPongState {
    uint64_t iova[kL3PingPongSlots];
    uint32_t activeSlot;
    uint32_t nextSlot;
    uint32_t completedFrames;
    uint8_t  staged;

    void init(uint64_t baseIova) {
        for (unsigned i = 0u; i < kL3PingPongSlots; ++i) {
            iova[i] = baseIova + uint64_t(i) * kL3SlotStrideBytes;
        }
        activeSlot = 0u;
        nextSlot = 0u;
        completedFrames = 0u;
        staged = 0u;
    }

    // Called on SOF: pre-stage next slot into shadow IMAGE_ADDR + RUP_AUP so
    // the subsequent frame never overwrites the finishing slot across short VBLANK.
    bool onSof(uint64_t *nextIovaOut) {
        if (staged) return false;
        nextSlot = (activeSlot + 1u) % kL3PingPongSlots;
        staged = 1u;
        if (nextIovaOut) *nextIovaOut = iova[nextSlot];
        return true;
    }

    // Called on BUF_DONE: returns the slot index that just finished DMA.
    // If onSof() already staged the next buffer, *nextIovaOut is set to 0;
    // otherwise falls back to advancing and returning the next IOVA to program.
    uint32_t onBufDone(uint64_t *nextIovaOut) {
        const uint32_t doneSlot = activeSlot;
        ++completedFrames;
        if (staged) {
            activeSlot = nextSlot;
            staged = 0u;
            if (nextIovaOut) *nextIovaOut = 0u;
        } else {
            activeSlot = (activeSlot + 1u) % kL3PingPongSlots;
            nextSlot = activeSlot;
            if (nextIovaOut) *nextIovaOut = iova[activeSlot];
        }
        return doneSlot;
    }
};

// ---------------------------------------------------------------------------
// Pure-Integer Auto-Exposure (OV13B10 + OV20B 0x3500..0x3502, 0x3508..0x3509,
// Group Hold 0x3208) + ISP Digital Gain + Gray-World AWB
// ---------------------------------------------------------------------------
struct SensorAeState {
    uint16_t exposureLines;    // coarse lines [16 .. maxExposureLines]
    uint16_t maxExposureLines; // OV13B10 30fps: 3150; OV20B 30fps: 3300
    uint16_t gainReg;          // OmniVision analog gain [0x0100 (1.0x) .. 0x0f80 (15.5x)]
    uint16_t maxGainReg;
    uint16_t digGainQ8;        // ISP digital gain [256 (1.0x) .. 1024 (4.0x)]
    uint16_t rGainQ10;
    uint16_t bGainQ10;

    void reset(uint16_t initExp  = 0x0b00u,
               uint16_t maxExp   = 3150u,
               uint16_t initGain = 0x0500u,
               uint16_t maxGain  = 0x0f80u) {
        maxExposureLines = maxExp >= 64u ? maxExp : 3150u;
        exposureLines = initExp <= maxExposureLines ? initExp : maxExposureLines;
        maxGainReg = maxGain >= 0x0100u ? maxGain : 0x0f80u;
        gainReg = (initGain >= 0x0100u && initGain <= maxGainReg) ? initGain : 0x0500u;
        digGainQ8 = 256u; // 1.0x initial ISP digital gain
        rGainQ10 = 1480u;
        bGainQ10 = 1620u;
    }

    // Ramp order (dark): Exposure -> Analog Gain -> ISP Digital Gain.
    // Drop order (bright): ISP Digital Gain -> Analog Gain -> Exposure.
    // Returns true if sensor CCI registers (exposureLines / gainReg) changed.
    bool stepAe(uint32_t meanLuma) {
        constexpr uint32_t kTarget   = 128u;
        constexpr uint32_t kDeadband = 14u;
        if (meanLuma + kDeadband >= kTarget && meanLuma <= kTarget + kDeadband) return false;

        const uint16_t prevExp  = exposureLines;
        const uint16_t prevGain = gainReg;
        if (meanLuma < kTarget - kDeadband) {
            if (exposureLines < maxExposureLines) {
                uint32_t next = (uint32_t(exposureLines) * 5u) / 4u + 16u;
                exposureLines = uint16_t(next > maxExposureLines ? maxExposureLines : next);
            } else if (gainReg < maxGainReg) {
                uint32_t next = (uint32_t(gainReg) * 5u) / 4u + 32u;
                gainReg = uint16_t(next > maxGainReg ? maxGainReg : next);
            } else if (digGainQ8 < 1024u) {
                uint32_t next = (uint32_t(digGainQ8) * 5u) / 4u + 16u;
                digGainQ8 = uint16_t(next > 1024u ? 1024u : next);
            }
        } else {
            if (digGainQ8 > 256u) {
                uint32_t next = (uint32_t(digGainQ8) * 4u) / 5u;
                digGainQ8 = uint16_t(next < 256u ? 256u : next);
            } else if (gainReg > 0x0100u) {
                uint32_t next = (uint32_t(gainReg) * 4u) / 5u;
                gainReg = uint16_t(next < 0x0100u ? 0x0100u : next);
            } else if (exposureLines > 16u) {
                uint32_t next = (uint32_t(exposureLines) * 4u) / 5u;
                exposureLines = uint16_t(next < 16u ? 16u : next);
            }
        }
        return (exposureLines != prevExp) || (gainReg != prevGain);
    }

    // Smooth gray-world AWB update in Q10 [768 .. 2560].
    void stepAwb(uint32_t rMean, uint32_t gMean, uint32_t bMean) {
        if (gMean < 16u || rMean < 8u || bMean < 8u) return;
        uint32_t tgtR = (gMean * 1024u) / rMean;
        uint32_t tgtB = (gMean * 1024u) / bMean;
        if (tgtR < 768u)  tgtR = 768u;
        if (tgtR > 2560u) tgtR = 2560u;
        if (tgtB < 768u)  tgtB = 768u;
        if (tgtB > 2560u) tgtB = 2560u;
        rGainQ10 = uint16_t((uint32_t(rGainQ10) * 3u + tgtR) >> 2);
        bGainQ10 = uint16_t((uint32_t(bGainQ10) * 3u + tgtB) >> 2);
    }
};

// Pure-integer Sony IMX800 14-bit analog gain formula (verified from com.qti.sensor.babylon_sunny_imx800_wide.so):
//   ANA_GAIN_GLOBAL = 16384 - round(16384 / real_gain), clamped to [0x0000 (1.0x) .. 0x3c00 (16.0x)].
// Input gainQ8 is linear Q8 gain (256 = 1.0x .. 4096 = 16.0x).
constexpr uint16_t imx800LinearQ8ToAnalogGainReg(uint16_t gainQ8) {
    if (gainQ8 <= 0x0100u) return 0u;
    const uint32_t denom = uint32_t(gainQ8);
    const uint32_t term = (16384u * 256u + (denom >> 1)) / denom;
    if (term >= 16384u) return 0u;
    const uint32_t reg = 16384u - term;
    return uint16_t(reg > 0x3c00u ? 0x3c00u : reg);
}

// Mid-stream 1.0s stall detector & bounded fast CSID/VFE-lite0 auto-recovery tracker.
struct L3StallRecoveryState {
    uint64_t lastFrameNs;
    uint32_t totalRecoveries;
    uint32_t consecutiveRecoveries;
    static constexpr uint64_t kStallThresholdNs = 1000000000ull; // 1.0 s
    static constexpr uint32_t kMaxConsecutive   = 8u;

    void reset(uint64_t nowNs) {
        lastFrameNs = nowNs;
        totalRecoveries = 0u;
        consecutiveRecoveries = 0u;
    }

    void onFrame(uint64_t nowNs) {
        lastFrameNs = nowNs;
        consecutiveRecoveries = 0u;
    }

    // Returns: 0 = healthy, 1 = trigger fast CSID/VFE recovery now, 2 = exhausted (abort stream).
    uint8_t check(uint64_t nowNs, uint32_t bufDoneCount) {
        if (bufDoneCount == 0u || nowNs <= lastFrameNs) return 0u;
        if ((nowNs - lastFrameNs) < kStallThresholdNs) return 0u;
        if (consecutiveRecoveries >= kMaxConsecutive) return 2u;
        ++consecutiveRecoveries;
        ++totalRecoveries;
        lastFrameNs = nowNs;
        return 1u;
    }
};

} // namespace babylon_cam
