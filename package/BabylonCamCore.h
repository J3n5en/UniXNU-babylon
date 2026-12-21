// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi MIX Fold 3 (babylon, SM8550 Spectra 680) Pure-Integer Camera Core.
//
// Zero floating-point, zero heap allocation, zero IOKit dependencies so the
// identical implementation runs inside XNU (BabylonCamera.cpp) and under Mac
// host ASan+UBSan Gate C tests (tests/babylon_camera_host_test.cpp).
//
// Covers:
//   - SM8550 Spectra 680 physical map & MIX Fold 3 6-sensor table (live_os3_fdt.dts)
//   - L1: NoC-safe read-only hardware survey (GCC/CAMCC/titan_top/CCI/CSID/SMMU)
//   - L2: Single-sensor power/MCLK/reset + CCI Chip ID probe state machine
//   - L3: CSIPHY -> CSID-lite -> IFE-lite RDI0 -> SMMU DMA ring geometry validator
//   - L4: Pure-integer RAW10 -> BLC -> AWB -> Demosaic -> Gamma 2.2 -> NV12/BGRA ISP
//         and animated diagnostic test-pattern frame generator
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "BabylonCameraAbi.h"
#include "BabylonCamCci.h"
#include "BabylonCamSensors.h"

namespace babylon_cam {

// ---------------------------------------------------------------------------
// SM8550 Spectra 680 physical hardware map (verified against live_os3_fdt.dts
// and Linux mainline drivers/clk/qcom/{camcc,gcc}-sm8550.c)
// ---------------------------------------------------------------------------
constexpr uint64_t kGccBasePa            = 0x00100000ull;
constexpr uint32_t kGccCameraHfAxiCbcr   = 0x26010u;
constexpr uint32_t kGccCameraSfAxiCbcr   = 0x2601cu;

constexpr uint64_t kCamCcBasePa          = 0x0ade0000ull;
constexpr uint32_t kCamCcRegionBytes     = 0x20000u;
constexpr uint32_t kCamCcIfe0Gdscr       = 0x11004u; // 0x10004 is cam_cc_bps_gdsc
constexpr uint32_t kCamCcIfe1Gdscr       = 0x12004u;
constexpr uint32_t kCamCcIfe2Gdscr       = 0x12294u;
constexpr uint32_t kCamCcIfeLiteCsidCbcr = 0x13268u;
constexpr uint32_t kCamCcIfeLiteAhbCbcr  = 0x13278u;
constexpr uint32_t kCamCcCci0Cbcr        = 0x13a2cu;
constexpr uint32_t kCamCcCci1Cbcr        = 0x13b5cu;
constexpr uint32_t kCamCcCci2Cbcr        = 0x13c8cu;
constexpr uint32_t kCamCcTitanTopGdscr   = 0x14058u; // PA 0x0adf4058
constexpr uint32_t kCamCcMclkCbcr[6]     = {0x1512cu, 0x1525cu, 0x1538cu, 0x154bcu, 0x155ecu, 0x1571cu};

constexpr uint32_t kGdscrPwrOnBit        = 1u << 31;
constexpr uint32_t kCbcrClkOffBit        = 1u << 31;

constexpr uint64_t kCsiphyBasePa(unsigned idx) { return 0x0ace4000ull + 0x2000ull * idx; }
constexpr uint64_t kCsidLiteBasePa[2]    = {0x0acca000ull, 0x0acce000ull};
constexpr uint32_t kCsidLiteHwVersionOff = 0x000u;

constexpr uint64_t kTlmmBasePa           = 0x0f100000ull;
constexpr uint32_t kTlmmGpioStride       = 0x1000u;
constexpr uint32_t kTlmmGpioInOutOff     = 0x004u;

constexpr uint64_t kAppsSmmuBasePa       = 0x15000000ull;
constexpr uint32_t kSmmuIdr0Off          = 0x020u;
constexpr uint32_t kSmmuSmrBaseOff       = 0x800u;
constexpr uint16_t kCamSmmuSid           = 0x0800u; // live_os3_fdt.dts: iommus = <&apps_smmu 0x800 0x20>
constexpr uint16_t kCamSmmuSidMask       = 0x0020u;
constexpr uint64_t kCamSmmuIovaBase      = 0x20000000ull;
constexpr uint64_t kCamSmmuIovaWindow    = 0x20000000ull; // 512 MiB window
constexpr uint32_t kCamDmaGuardBytes     = 256u * 1024u;

// ---------------------------------------------------------------------------
// MIX Fold 3 physical sensor descriptors (from live_os3_fdt.dts + HyperOS
// /odm/lib64/camera/com.qti.sensormodule.babylon_*.bin exact metadata)
// ---------------------------------------------------------------------------
struct SensorHwSpec {
    uint8_t  sensorId;     // BabylonCamSensorId
    uint8_t  dtCellIndex;  // qcom,cam-sensor<N>
    uint8_t  cciIndex;     // 0..2
    uint8_t  cciMaster;    // 0 or 1
    uint8_t  csiphyIndex;  // 0..7
    uint8_t  mclkIndex;    // 0..5
    uint8_t  mclkGpio;     // TLMM GPIO
    uint8_t  resetGpio;    // TLMM GPIO
    uint8_t  sharedFront;  // 1 if sharing CSIPHY4 via camera_v_swio_front
    uint8_t  i2cAddr7;     // 7-bit I2C slave address (HyperOS slaveAddr8 >> 1)
    uint16_t idReg;        // 16-bit Chip ID register
    uint16_t expectedId;   // Expected 16-bit Chip ID (after applying idMask)
    uint16_t idMask;       // Bitmask applied before comparing against expectedId (0xffff = exact, 0x00ff = low byte)
    uint8_t  resetDelayMs; // Post-reset release stabilization delay (ms)
    uint8_t  lanes;        // CSI D-PHY lanes or C-PHY trios
    uint8_t  isCphy;       // 0 = D-PHY, 1 = C-PHY
    uint32_t mclkHz;       // 19,200,000 Hz (0x124f800)
    const char *name;
    const char *model;
};

constexpr SensorHwSpec kBabylonSensors[kBabylonCamSensorCount] = {
    // Front Inner (qcom,cam-sensor1): OV20B 20MP, CCI0 M1, CSIPHY4 (D-PHY 4-lane), MCLK5 (GPIO105), RST5 (GPIO42)
    {kBabylonCamSensorFrontInner, 1u, 0u, 1u, 4u, 5u, 105u,  42u, 1u, 0x10u, 0x300bu, 0x2042u, 0xffffu, 15u, 4u, 0u, 19200000u, "front_inner", "OV20B"},
    // Front Outer (qcom,cam-sensor2): OV20B 20MP, CCI1 M1 (AON), CSIPHY4 (D-PHY 4-lane), MCLK4 (GPIO104), RST4 (GPIO120)
    {kBabylonCamSensorFrontOuter, 2u, 1u, 1u, 4u, 4u, 104u, 120u, 1u, 0x10u, 0x300bu, 0x2042u, 0xffffu, 15u, 4u, 0u, 19200000u, "front_outer", "OV20B"},
    // Rear Main 50MP (qcom,cam-sensor0): IMX800, CCI1 M0, independent CSIPHY2 (C-PHY 3-trio), MCLK2 (GPIO102), RST2 (GPIO118)
    // Sony IMX800 register 0x0016 returns 0x08 in high byte (0x08xx big-endian; HyperOS mask 0xff00).
    {kBabylonCamSensorRearMain,   0u, 1u, 0u, 2u, 2u, 102u, 118u, 0u, 0x10u, 0x0016u, 0x0800u, 0xff00u, 20u, 3u, 1u, 19200000u, "rear_main",   "IMX800"},
    // Rear Ultrawide 13MP (qcom,cam-sensor3): OV13B10, CCI0 M1, independent CSIPHY1 (D-PHY 4-lane), MCLK1 (GPIO101), RST1 (GPIO117)
    {kBabylonCamSensorRearUW,     3u, 0u, 1u, 1u, 1u, 101u, 117u, 0u, 0x36u, 0x300bu, 0x0d42u, 0xffffu,  5u, 4u, 0u, 19200000u, "rear_uw",     "OV13B10"},
    // Rear 3.2x Tele 10MP (qcom,cam-sensor4): S5K3K1, CCI2 M0, independent CSIPHY0 (D-PHY 4-lane), MCLK3 (GPIO103), RST3 (GPIO119)
    {kBabylonCamSensorRearTele32, 4u, 2u, 0u, 0u, 3u, 103u, 119u, 0u, 0x2du, 0x0000u, 0x30b1u, 0xffffu,  5u, 4u, 0u, 19200000u, "rear_tele32", "S5K3K1"},
    // Rear 5x Periscope 10MP (qcom,cam-sensor5): S5K3K1, CCI0 M0, independent CSIPHY3 (D-PHY 2-lane), MCLK0 (GPIO100), RST0 (GPIO48)
    {kBabylonCamSensorRearTele5x, 5u, 0u, 0u, 3u, 0u, 100u,  48u, 0u, 0x2du, 0x0000u, 0x30b1u, 0xffffu,  5u, 2u, 0u, 19200000u, "rear_tele5x", "S5K3K1"},
};

// ---------------------------------------------------------------------------
// L1: NoC-Safe Read-Only Hardware Survey
// ---------------------------------------------------------------------------
struct L1SurveyReport {
    uint32_t gccHfAxi;
    uint32_t gccSfAxi;
    uint32_t titanTopGdscr;
    uint32_t ifeGdscr[3];
    uint32_t cciCbcr[3];
    uint32_t ifeLiteAhbCbcr;
    uint32_t ifeLiteCsidCbcr;
    uint32_t mclkCbcr[6];
    uint32_t cciHwVersion[3];     // 0 if clock-gated (not touched!)
    uint32_t csidLiteVersion[2];  // 0 if clock-gated (not touched!)
    uint8_t  cciClockedMask;      // bit i = CCI i safe to read
    uint8_t  csidClockedMask;     // bit i = CSID-lite i safe to read
    uint8_t  titanTopOn;          // 1 if PWR_ON set
    uint8_t  smmuCamSmrCount;     // number of apps_smmu SMR entries matching SID 0x800
    uint16_t smmuNumSmr;
    uint16_t smmuFirstSmrIdx;
    uint32_t smmuFirstSmrVal;
};

struct L1SurveyIo {
    void *ctx;
    uint32_t (*rdGcc)(void *ctx, uint32_t off);
    uint32_t (*rdCamCc)(void *ctx, uint32_t off);
    uint32_t (*rdCci)(void *ctx, unsigned cciIdx, uint32_t off);
    uint32_t (*rdCsidLite)(void *ctx, unsigned idx, uint32_t off);
    uint32_t (*rdSmmu)(void *ctx, uint32_t off);
};

inline bool smrMatchesCamSid(uint32_t smrVal) {
    if ((smrVal & (1u << 31)) == 0u) return false; // VALID bit
    const uint16_t id = uint16_t(smrVal & 0x7fffu);
    const uint16_t mask = uint16_t((smrVal >> 16) & 0x7fffu);
    return ((id ^ kCamSmmuSid) & ~mask & ~kCamSmmuSidMask) == 0u;
}

inline void runL1Survey(const L1SurveyIo &io, L1SurveyReport &rep) {
    rep = {};
    if (io.rdGcc) {
        rep.gccHfAxi = io.rdGcc(io.ctx, kGccCameraHfAxiCbcr);
        rep.gccSfAxi = io.rdGcc(io.ctx, kGccCameraSfAxiCbcr);
    }
    if (io.rdCamCc) {
        rep.titanTopGdscr = io.rdCamCc(io.ctx, kCamCcTitanTopGdscr);
        rep.titanTopOn = ((rep.titanTopGdscr & kGdscrPwrOnBit) != 0u) ? 1u : 0u;
        rep.ifeGdscr[0] = io.rdCamCc(io.ctx, kCamCcIfe0Gdscr);
        rep.ifeGdscr[1] = io.rdCamCc(io.ctx, kCamCcIfe1Gdscr);
        rep.ifeGdscr[2] = io.rdCamCc(io.ctx, kCamCcIfe2Gdscr);
        rep.cciCbcr[0] = io.rdCamCc(io.ctx, kCamCcCci0Cbcr);
        rep.cciCbcr[1] = io.rdCamCc(io.ctx, kCamCcCci1Cbcr);
        rep.cciCbcr[2] = io.rdCamCc(io.ctx, kCamCcCci2Cbcr);
        rep.ifeLiteAhbCbcr = io.rdCamCc(io.ctx, kCamCcIfeLiteAhbCbcr);
        rep.ifeLiteCsidCbcr = io.rdCamCc(io.ctx, kCamCcIfeLiteCsidCbcr);
        for (unsigned i = 0u; i < 6u; ++i) {
            rep.mclkCbcr[i] = io.rdCamCc(io.ctx, kCamCcMclkCbcr[i]);
        }
    }
    // Strictly guard CAMSS MMIO reads behind titan_top PWR_ON + CBCR CLK_OFF==0
    // so unclocked camera registers are NEVER read (avoids SM8550 NoC bus stall).
    if (rep.titanTopOn) {
        if (io.rdCci) {
            for (unsigned i = 0u; i < 3u; ++i) {
                if ((rep.cciCbcr[i] & kCbcrClkOffBit) == 0u) {
                    rep.cciClockedMask |= uint8_t(1u << i);
                    rep.cciHwVersion[i] = io.rdCci(io.ctx, i, kCciHwVersion);
                }
            }
        }
        const bool csidOn = (rep.ifeLiteAhbCbcr & kCbcrClkOffBit) == 0u &&
                            (rep.ifeLiteCsidCbcr & kCbcrClkOffBit) == 0u;
        if (io.rdCsidLite && csidOn) {
            rep.csidClockedMask = 0x3u;
            rep.csidLiteVersion[0] = io.rdCsidLite(io.ctx, 0u, kCsidLiteHwVersionOff);
            rep.csidLiteVersion[1] = io.rdCsidLite(io.ctx, 1u, kCsidLiteHwVersionOff);
        }
    }
    if (io.rdSmmu) {
        const uint32_t idr0 = io.rdSmmu(io.ctx, kSmmuIdr0Off);
        const uint16_t numSmr = uint16_t(idr0 & 0xffu);
        rep.smmuNumSmr = numSmr;
        const unsigned limit = numSmr > 128u ? 128u : numSmr;
        for (unsigned i = 0u; i < limit; ++i) {
            const uint32_t smr = io.rdSmmu(io.ctx, kSmmuSmrBaseOff + i * 4u);
            if (smrMatchesCamSid(smr)) {
                if (rep.smmuCamSmrCount == 0u) {
                    rep.smmuFirstSmrIdx = uint16_t(i);
                    rep.smmuFirstSmrVal = smr;
                }
                ++rep.smmuCamSmrCount;
            }
        }
    }
}

// ---------------------------------------------------------------------------
// L2: Sensor Power/MCLK/Reset + CCI Chip ID Probe State Machine
// ---------------------------------------------------------------------------
struct L2PowerHooks {
    void *ctx;
    bool (*railsOn)(void *ctx, const SensorHwSpec &spec);
    void (*railsOff)(void *ctx, const SensorHwSpec &spec);
    bool (*mclkOn)(void *ctx, const SensorHwSpec &spec);
    void (*mclkOff)(void *ctx, const SensorHwSpec &spec);
    void (*setReset)(void *ctx, const SensorHwSpec &spec, bool high);
    void (*udelay)(void *ctx, uint32_t us);
};

struct L2ProbeResult {
    CciStatus cciStatus;
    uint16_t  chipId;
    uint8_t   probedAddr7;
    uint8_t   stepFailed; // 0=ok, 1=rails, 2=mclk, 3=cci_init, 4=no_addr, 5=cci_read, 6=id_mismatch
};

inline L2ProbeResult probeSensorIdL2(const SensorHwSpec &spec,
                                     uint8_t overrideAddr7,
                                     uint16_t overrideIdReg,
                                     const L2PowerHooks &pwr,
                                     CciController &cci,
                                     const CciTiming &timing = kBabylonCciTcxo100k) {
    L2ProbeResult res{};
    res.cciStatus = CciStatus::Ok;
    const uint8_t addr = overrideAddr7 ? overrideAddr7 : spec.i2cAddr7;
    const uint16_t reg = overrideIdReg ? overrideIdReg : spec.idReg;
    res.probedAddr7 = addr;
    if (addr == 0u || addr > 0x7fu) {
        res.stepFailed = 4u;
        res.cciStatus = CciStatus::InvalidArg;
        return res;
    }

    bool railsUp = false, mclkUp = false;
    auto teardown = [&]() {
        if (pwr.setReset) pwr.setReset(pwr.ctx, spec, false); // assert reset low
        if (pwr.udelay) pwr.udelay(pwr.ctx, 1000u);
        if (mclkUp && pwr.mclkOff) pwr.mclkOff(pwr.ctx, spec);
        if (railsUp && pwr.railsOff) pwr.railsOff(pwr.ctx, spec);
    };

    if (pwr.setReset) pwr.setReset(pwr.ctx, spec, false);
    if (pwr.railsOn) {
        if (!pwr.railsOn(pwr.ctx, spec)) {
            res.stepFailed = 1u;
            teardown();
            return res;
        }
        railsUp = true;
    }
    if (pwr.udelay) pwr.udelay(pwr.ctx, 5000u);
    if (pwr.mclkOn) {
        if (!pwr.mclkOn(pwr.ctx, spec)) {
            res.stepFailed = 2u;
            teardown();
            return res;
        }
        mclkUp = true;
    }
    if (pwr.udelay) pwr.udelay(pwr.ctx, 2000u);
    if (pwr.setReset) pwr.setReset(pwr.ctx, spec, true); // release reset high
    const uint32_t settleUs = (spec.resetDelayMs >= 5u ? uint32_t(spec.resetDelayMs) : 5u) * 1000u;
    if (pwr.udelay) pwr.udelay(pwr.ctx, settleUs);

    res.cciStatus = cci.init(timing);
    if (res.cciStatus != CciStatus::Ok) {
        res.stepFailed = 3u;
        teardown();
        return res;
    }
    uint16_t id = 0u;
    res.cciStatus = cci.readReg16BE(addr, reg, &id);
    if (res.cciStatus != CciStatus::Ok) {
        res.stepFailed = 5u;
        teardown();
        return res;
    }
    res.chipId = id;
    const uint16_t mask = spec.idMask ? spec.idMask : 0xffffu;
    if (id == 0u || id == 0xffffu ||
        (spec.expectedId != 0u && (id & mask) != (spec.expectedId & mask))) {
        res.stepFailed = 6u;
    }
    teardown();
    return res;
}

// ---------------------------------------------------------------------------
// L3: CSIPHY -> CSID-lite -> IFE-lite RDI0 -> SMMU DMA Ring Geometry Plan
// ---------------------------------------------------------------------------
struct DmaRingPlan {
    uint32_t rawWidth;
    uint32_t rawHeight;
    uint32_t rawStride;
    uint32_t payloadBytes;
    uint32_t slotAllocBytes;  // padded with >= 256 KiB guard, 2 MiB aligned
    uint32_t slotCount;
    uint64_t iovaBase;
    uint64_t iovaTotalBytes;
};

inline bool planRaw10DmaRing(uint32_t rawWidth, uint32_t rawHeight, uint32_t slots, DmaRingPlan &out) {
    out = {};
    if (rawWidth < 64u || rawHeight < 64u || (rawWidth & 3u) != 0u || (rawHeight & 1u) != 0u) return false;
    if (slots == 0u || slots > 8u) return false;
    const uint32_t packedLine = (rawWidth / 4u) * 5u;
    const uint32_t stride = (packedLine + 15u) & ~15u; // 16-byte IFE-lite RDI0 write-master alignment
    const uint64_t payload = uint64_t(stride) * uint64_t(rawHeight);
    const uint64_t guarded = payload + kCamDmaGuardBytes;
    const uint64_t align2M = 2ull * 1024ull * 1024ull;
    const uint64_t slotAlloc = (guarded + align2M - 1ull) & ~(align2M - 1ull);
    const uint64_t total = slotAlloc * uint64_t(slots);
    if (slotAlloc > 64ull * 1024ull * 1024ull || total > kCamSmmuIovaWindow) return false;
    out.rawWidth = rawWidth;
    out.rawHeight = rawHeight;
    out.rawStride = stride;
    out.payloadBytes = uint32_t(payload);
    out.slotAllocBytes = uint32_t(slotAlloc);
    out.slotCount = slots;
    out.iovaBase = kCamSmmuIovaBase;
    out.iovaTotalBytes = total;
    return true;
}

inline CciStatus writeSensorRegTable(CciController &cci,
                                     uint8_t slaveAddr7,
                                     const SensorRegWrite *table,
                                     size_t count,
                                     void (*udelay)(void *, uint32_t),
                                     void *ctx) {
    if (!table || count == 0u || slaveAddr7 == 0u || slaveAddr7 > 0x7fu) return CciStatus::InvalidArg;
    for (size_t i = 0u; i < count; ++i) {
        const uint8_t pkt[3] = {
            uint8_t(table[i].reg >> 8),
            uint8_t(table[i].reg & 0xffu),
            table[i].val,
        };
        const CciStatus st = cci.writeBytes(slaveAddr7, pkt, 3u);
        if (st != CciStatus::Ok) return st;
        if (table[i].delayMs && udelay) {
            udelay(ctx, uint32_t(table[i].delayMs) * 1000u);
        }
    }
    return CciStatus::Ok;
}

struct L3ReceiverPlan {
    uint8_t     sensorId;
    uint8_t     csiphyIndex;
    uint8_t     csidLiteIndex; // 0 for rear/primary, 1 for secondary
    uint8_t     lanes;
    uint8_t     isCphy;
    uint8_t     bayerOrder;
    uint8_t     reserved[2];
    uint64_t    csiphyPa;
    uint64_t    csidLitePa;
    DmaRingPlan dma;
};

inline bool planL3ReceiverPipeline(uint32_t sensorId, uint32_t ringSlots, L3ReceiverPlan &out) {
    out = {};
    if (sensorId >= kBabylonCamSensorCount) return false;
    const SensorModeProfile *prof = defaultModeProfileForSensor(sensorId);
    if (!prof) return false;
    const SensorHwSpec &spec = kBabylonSensors[sensorId];
    DmaRingPlan dma{};
    if (!planRaw10DmaRing(prof->rawWidth, prof->rawHeight, ringSlots, dma)) return false;
    out.sensorId = uint8_t(sensorId);
    out.csiphyIndex = spec.csiphyIndex;
    out.csidLiteIndex = (sensorId <= kBabylonCamSensorFrontOuter) ? 1u : 0u;
    out.lanes = prof->lanes;
    out.isCphy = prof->isCphy;
    out.bayerOrder = prof->bayerOrder;
    out.csiphyPa = kCsiphyBasePa(spec.csiphyIndex);
    out.csidLitePa = kCsidLiteBasePa[out.csidLiteIndex];
    out.dma = dma;
    return true;
}

// ---------------------------------------------------------------------------
// L4: Pure-Integer Software ISP (RAW10 -> BLC -> AWB -> Demosaic -> Gamma 2.2
//     -> BT.709 video-range NV12 / 32-bit BGRA)
// ---------------------------------------------------------------------------
enum class BayerOrder : uint8_t { RGGB = 0, GRBG = 1, GBRG = 2, BGGR = 3 };

// 33-point exact integer sRGB Gamma 2.2 LUT mapping 10-bit linear [0..1023] -> 8-bit [0..255].
constexpr uint8_t kIspGamma22Lut[33] = {
      0,  53,  72,  87,  99, 110, 119, 128,
    136, 143, 150, 157, 163, 169, 175, 181,
    186, 191, 196, 201, 206, 211, 215, 219,
    224, 228, 232, 236, 240, 244, 248, 251,
    255
};

inline uint8_t ispGamma10To8(uint32_t lin10) {
    if (lin10 >= 1023u) return 255u;
    const uint32_t idx = lin10 >> 5;   // 0..31
    const uint32_t frac = lin10 & 31u; // 0..31
    const uint32_t a = kIspGamma22Lut[idx];
    const uint32_t b = kIspGamma22Lut[idx + 1u];
    return uint8_t(a + (((b - a) * frac + 16u) >> 5));
}

// Unpack one MIPI CSI-2 RAW10 pixel at column x from a packed row.
inline uint16_t unpackRaw10Pixel(const uint8_t *row, uint32_t x) {
    const uint32_t grp = (x >> 2) * 5u;
    const uint32_t sub = x & 3u;
    const uint16_t hi = row[grp + sub];
    const uint16_t lo = uint16_t((row[grp + 4u] >> (sub * 2u)) & 3u);
    return uint16_t((hi << 2) | lo);
}

struct IspParams {
    BayerOrder bayer;
    uint16_t   blackLevel; // 10-bit pedestal (e.g. 64)
    uint16_t   rGainQ10;   // 1024 = 1.0x
    uint16_t   gGainQ10;   // 1024 = 1.0x
    uint16_t   bGainQ10;   // 1024 = 1.0x
};

// Pure-integer BT.709 video-range RGB888 -> YCbCr (Y in [16..235], Cb/Cr in [16..240]).
inline uint8_t rgb8ToBt709Y(uint8_t r, uint8_t g, uint8_t b) {
    const int32_t y = ((47 * r + 157 * g + 16 * b + 128) >> 8) + 16;
    return uint8_t(y < 16 ? 16 : (y > 235 ? 235 : y));
}

inline void rgb8ToBt709Video(uint8_t r, uint8_t g, uint8_t b, uint8_t &yOut, uint8_t &cbOut, uint8_t &crOut) {
    const int32_t y  = (( 47 * r + 157 * g +  16 * b + 128) >> 8) + 16;
    const int32_t cb = ((-26 * r -  87 * g + 112 * b + 128) >> 8) + 128;
    const int32_t cr = ((112 * r - 102 * g -  10 * b + 128) >> 8) + 128;
    yOut  = uint8_t(y  < 16 ? 16 : (y  > 235 ? 235 : y));
    cbOut = uint8_t(cb < 16 ? 16 : (cb > 240 ? 240 : cb));
    crOut = uint8_t(cr < 16 ? 16 : (cr > 240 ? 240 : cr));
}

// Convert MIPI RAW10 Bayer frame (rawW x rawH) into 2x2-downsampled RGB/NV12 or BGRA
// (outW = rawW/2, outH = rawH/2) with BLC + Q10 AWB + Gamma 2.2 in pure integer math.
// Also computes average output luma [0..255] for AE feedback.
inline bool ispRaw10HalfToOutput(const uint8_t *rawIn,
                                 size_t rawBytes,
                                 uint32_t rawW,
                                 uint32_t rawH,
                                 uint32_t rawStride,
                                 const IspParams &p,
                                 uint32_t outPixFmt,
                                 uint8_t *outBuf,
                                 size_t outCap,
                                 uint32_t *outLumaMean) {
    if (!rawIn || !outBuf || (rawW & 3u) != 0u || (rawH & 3u) != 0u) return false;
    const uint32_t minRawStride = (rawW / 4u) * 5u;
    if (rawStride < minRawStride || size_t(rawStride) * rawH > rawBytes) return false;

    const uint32_t outW = rawW / 2u;
    const uint32_t outH = rawH / 2u;
    uint32_t stride = 0u, uvOff = 0u, uvStride = 0u, needBytes = 0u;
    if (outPixFmt == kBabylonCamPixFmtNV12) {
        stride = babylon_cam_align64(outW);
        uvStride = stride;
        uvOff = stride * outH;
        needBytes = uvOff + uvStride * (outH / 2u);
    } else if (outPixFmt == kBabylonCamPixFmtBGRA) {
        stride = babylon_cam_align64(outW * 4u);
        needBytes = stride * outH;
    } else {
        return false;
    }
    if (needBytes > outCap) return false;

    auto applyGain = [&](uint16_t rawVal, uint16_t gainQ10) -> uint8_t {
        const uint32_t sub = rawVal > p.blackLevel ? uint32_t(rawVal - p.blackLevel) : 0u;
        const uint32_t scaled = (sub * uint32_t(gainQ10) + 512u) >> 10;
        return ispGamma10To8(scaled);
    };

    uint64_t lumaSum = 0u;
    for (uint32_t oy = 0u; oy < outH; ++oy) {
        const uint8_t *row0 = rawIn + size_t(oy * 2u) * rawStride;
        const uint8_t *row1 = rawIn + size_t(oy * 2u + 1u) * rawStride;
        uint8_t *dstY = outBuf + size_t(oy) * stride;
        uint8_t *dstUv = (outPixFmt == kBabylonCamPixFmtNV12) ? (outBuf + uvOff + size_t(oy / 2u) * uvStride) : nullptr;
        for (uint32_t ox = 0u; ox < outW; ++ox) {
            const uint32_t rx = ox * 2u;
            const uint16_t p00 = unpackRaw10Pixel(row0, rx);
            const uint16_t p01 = unpackRaw10Pixel(row0, rx + 1u);
            const uint16_t p10 = unpackRaw10Pixel(row1, rx);
            const uint16_t p11 = unpackRaw10Pixel(row1, rx + 1u);
            uint16_t rRaw = 0u, gRaw = 0u, bRaw = 0u;
            switch (p.bayer) {
                case BayerOrder::RGGB: rRaw = p00; gRaw = uint16_t((p01 + p10) >> 1); bRaw = p11; break;
                case BayerOrder::GRBG: rRaw = p01; gRaw = uint16_t((p00 + p11) >> 1); bRaw = p10; break;
                case BayerOrder::GBRG: rRaw = p10; gRaw = uint16_t((p00 + p11) >> 1); bRaw = p01; break;
                case BayerOrder::BGGR: rRaw = p11; gRaw = uint16_t((p01 + p10) >> 1); bRaw = p00; break;
            }
            const uint8_t r8 = applyGain(rRaw, p.rGainQ10);
            const uint8_t g8 = applyGain(gRaw, p.gGainQ10);
            const uint8_t b8 = applyGain(bRaw, p.bGainQ10);
            uint8_t y = 0u, cb = 128u, cr = 128u;
            rgb8ToBt709Video(r8, g8, b8, y, cb, cr);
            lumaSum += y;
            if (outPixFmt == kBabylonCamPixFmtNV12) {
                dstY[ox] = y;
                if ((oy & 1u) == 0u && (ox & 1u) == 0u) {
                    dstUv[ox] = cb;
                    dstUv[ox + 1u] = cr;
                }
            } else {
                uint8_t *px = dstY + size_t(ox) * 4u;
                px[0] = b8; px[1] = g8; px[2] = r8; px[3] = 255u;
            }
        }
    }
    if (outLumaMean) {
        *outLumaMean = uint32_t(lumaSum / (uint64_t(outW) * uint64_t(outH)));
    }
    return true;
}

// Precomputed per-frame 10-bit -> 8-bit BLC + AWB + DigitalGain + Gamma 2.2 LUT (3 KiB, keep in static BSS!).
struct IspLutRgb {
    uint8_t r[1024];
    uint8_t g[1024];
    uint8_t b[1024];
};

inline void buildIspLutRgb(const IspParams &p, uint16_t digGainQ8, IspLutRgb &lut) {
    const uint32_t bl = p.blackLevel;
    const uint32_t dg = digGainQ8 ? uint32_t(digGainQ8) : 256u;
    const uint32_t rEff = (uint32_t(p.rGainQ10) * dg + 128u) >> 8;
    const uint32_t gEff = (uint32_t(p.gGainQ10) * dg + 128u) >> 8;
    const uint32_t bEff = (uint32_t(p.bGainQ10) * dg + 128u) >> 8;
    for (uint32_t v = 0u; v < 1024u; ++v) {
        const uint32_t sub = v > bl ? (v - bl) : 0u;
        lut.r[v] = ispGamma10To8((sub * rEff + 512u) >> 10);
        lut.g[v] = ispGamma10To8((sub * gEff + 512u) >> 10);
        lut.b[v] = ispGamma10To8((sub * bEff + 512u) >> 10);
    }
}

// 4 KiB reusable line-buffer scratch for NV12/YUY2 chroma denoise & luma coring/sharpen.
// Always allocate in static BSS (never on kernel stack!).
struct IspPostScratch {
    uint8_t row0[2048];
    uint8_t row1[2048];
};

constexpr uint32_t kIspMaxSlices = 4u;
constexpr uint32_t kIspMaxDim    = 2048u;

// Per-slice AWB/AE reduction sums (summed across slices after Stage 1 barrier for bit-exact means).
struct IspSliceStats {
    uint64_t lumaSum;
    uint64_t rSum;
    uint64_t gSum;
    uint64_t bSum;
    uint32_t sampleCount;
};

// 24 KiB boundary halo snapshot for bit-exact 4-slice Stage 2 in-place post-filtering (static BSS only!).
struct IspPostHalo {
    uint8_t yAbove[kIspMaxSlices - 1u][kIspMaxDim];
    uint8_t yBelow[kIspMaxSlices - 1u][kIspMaxDim];
    uint8_t uvAbove[kIspMaxSlices - 1u][kIspMaxDim];
    uint8_t uvBelow[kIspMaxSlices - 1u][kIspMaxDim];
};

// Precomputed per-frame coordinate LUTs & immutable slice job parameters (static BSS only!).
struct IspFrameJob {
    const uint8_t   *rawIn;
    uint8_t         *outBuf;
    const IspLutRgb *lut;
    uint32_t         rawW;
    uint32_t         rawH;
    uint32_t         rawStride;
    uint32_t         outPixFmt;
    uint32_t         outW;
    uint32_t         outH;
    uint32_t         stride;
    uint32_t         uvOff;
    uint32_t         uvStride;
    uint32_t         blackLevel;
    uint32_t         rGainQ10;
    uint32_t         gGainQ10;
    uint32_t         bGainQ10;
    uint32_t         bayerMask;
    uint8_t          swapped;
    uint8_t          doPost;
    uint16_t         mapX[kIspMaxDim]; // !swapped: rx(ox), swapped: ry(ox)
    uint16_t         mapY[kIspMaxDim]; // !swapped: ry(oy), swapped: rx(oy)
};

// Partition [0, outH) into sliceCount (1..4) even-aligned bands so NV12 UV rows never straddle slices.
inline void computeIspSliceRange(uint32_t outH, uint32_t sliceIdx, uint32_t sliceCount,
                                 uint32_t &yBegin, uint32_t &yEnd) {
    if (sliceCount <= 1u) {
        yBegin = 0u;
        yEnd = outH;
        return;
    }
    const uint32_t halfH = outH >> 1;
    yBegin = ((halfH * sliceIdx) / sliceCount) << 1;
    yEnd   = (sliceIdx + 1u == sliceCount) ? outH : (((halfH * (sliceIdx + 1u)) / sliceCount) << 1);
}

// Fast 3-pixel horizontal MIPI RAW10 unpack for (rx-1, rx, rx+1) where 1 <= rx <= rawW - 2.
static inline void unpackRaw10Triplet(const uint8_t *row, uint32_t rx,
                                      uint16_t &pL, uint16_t &pC, uint16_t &pR) {
    const uint32_t grp = (rx >> 2) * 5u;
    const uint32_t sub = rx & 3u;
    const uint8_t lsb = row[grp + 4u];
    if (sub == 1u) {
        pL = uint16_t((uint16_t(row[grp + 0u]) << 2) | (lsb & 3u));
        pC = uint16_t((uint16_t(row[grp + 1u]) << 2) | ((lsb >> 2) & 3u));
        pR = uint16_t((uint16_t(row[grp + 2u]) << 2) | ((lsb >> 4) & 3u));
    } else if (sub == 2u) {
        pL = uint16_t((uint16_t(row[grp + 1u]) << 2) | ((lsb >> 2) & 3u));
        pC = uint16_t((uint16_t(row[grp + 2u]) << 2) | ((lsb >> 4) & 3u));
        pR = uint16_t((uint16_t(row[grp + 3u]) << 2) | ((lsb >> 6) & 3u));
    } else if (sub == 0u) {
        const uint8_t lsbPrev = row[grp - 1u];
        pL = uint16_t((uint16_t(row[grp - 2u]) << 2) | ((lsbPrev >> 6) & 3u));
        pC = uint16_t((uint16_t(row[grp + 0u]) << 2) | (lsb & 3u));
        pR = uint16_t((uint16_t(row[grp + 1u]) << 2) | ((lsb >> 2) & 3u));
    } else { // sub == 3u
        const uint8_t lsbNext = row[grp + 9u];
        pL = uint16_t((uint16_t(row[grp + 2u]) << 2) | ((lsb >> 4) & 3u));
        pC = uint16_t((uint16_t(row[grp + 3u]) << 2) | ((lsb >> 6) & 3u));
        pR = uint16_t((uint16_t(row[grp + 5u]) << 2) | (lsbNext & 3u));
    }
}

// 1-pass separable 3x3 [1, 2, 1] binomial chroma denoise on NV12 UV plane over [uvYBegin, uvYEnd).
// topHalo/botHalo carry original snapshots of row[uvYBegin-1] / row[uvYEnd] when sliced in parallel,
// guaranteeing 100% bit-exact output vs single-pass filtering.
__attribute__((noinline)) inline void ispNv12ChromaDenoise3x3Range(uint8_t *uvBase, uint32_t outW, uint32_t outH,
                                                                   uint32_t uvStride, uint32_t uvYBegin, uint32_t uvYEnd,
                                                                   const uint8_t *topHalo, const uint8_t *botHalo,
                                                                   IspPostScratch &scratch) {
    const uint32_t uvW = outW >> 1;
    const uint32_t uvH = outH >> 1;
    if (!uvBase || uvW < 2u || uvH < 2u || uvYBegin >= uvYEnd || uvYEnd > uvH || outW > sizeof(scratch.row0)) return;

    auto horizRow = [uvW](const uint8_t *src, uint8_t *dst) {
        dst[0] = uint8_t((uint32_t(src[0]) * 3u + uint32_t(src[2]) + 2u) >> 2);
        dst[1] = uint8_t((uint32_t(src[1]) * 3u + uint32_t(src[3]) + 2u) >> 2);
        for (uint32_t x = 1u; x + 1u < uvW; ++x) {
            const uint32_t o = x * 2u;
            dst[o]      = uint8_t((uint32_t(src[o - 2u]) + uint32_t(src[o]) * 2u + uint32_t(src[o + 2u]) + 2u) >> 2);
            dst[o + 1u] = uint8_t((uint32_t(src[o - 1u]) + uint32_t(src[o + 1u]) * 2u + uint32_t(src[o + 3u]) + 2u) >> 2);
        }
        const uint32_t last = (uvW - 1u) * 2u;
        dst[last]      = uint8_t((uint32_t(src[last - 2u]) + uint32_t(src[last]) * 3u + 2u) >> 2);
        dst[last + 1u] = uint8_t((uint32_t(src[last - 1u]) + uint32_t(src[last + 1u]) * 3u + 2u) >> 2);
    };

    uint8_t *prevH = scratch.row0;
    uint8_t *curH  = scratch.row1;
    horizRow(uvBase + size_t(uvYBegin) * uvStride, curH);
    if (uvYBegin > 0u && topHalo) {
        horizRow(topHalo, prevH);
    } else {
        for (uint32_t i = 0u; i < uvW * 2u; ++i) prevH[i] = curH[i];
    }

    for (uint32_t y = uvYBegin; y < uvYEnd; ++y) {
        uint8_t *dst = uvBase + size_t(y) * uvStride;
        const uint8_t *nextSrc = nullptr;
        if (y + 1u < uvYEnd) {
            nextSrc = uvBase + size_t(y + 1u) * uvStride;
        } else if (y + 1u < uvH && botHalo) {
            nextSrc = botHalo;
        }
        for (uint32_t x = 0u; x < uvW; ++x) {
            const uint32_t o = x * 2u;
            uint32_t nCb = curH[o];
            uint32_t nCr = curH[o + 1u];
            if (nextSrc) {
                const uint32_t om = (x > 0u) ? (o - 2u) : 0u;
                const uint32_t op = (x + 1u < uvW) ? (o + 2u) : o;
                nCb = (uint32_t(nextSrc[om]) + uint32_t(nextSrc[o]) * 2u + uint32_t(nextSrc[op]) + 2u) >> 2;
                nCr = (uint32_t(nextSrc[om + 1u]) + uint32_t(nextSrc[o + 1u]) * 2u + uint32_t(nextSrc[op + 1u]) + 2u) >> 2;
            }
            dst[o]      = uint8_t((uint32_t(prevH[o]) + uint32_t(curH[o]) * 2u + nCb + 2u) >> 2);
            dst[o + 1u] = uint8_t((uint32_t(prevH[o + 1u]) + uint32_t(curH[o + 1u]) * 2u + nCr + 2u) >> 2);
            prevH[o]      = curH[o];
            prevH[o + 1u] = curH[o + 1u];
            curH[o]       = uint8_t(nCb);
            curH[o + 1u]  = uint8_t(nCr);
        }
    }
}

__attribute__((noinline)) inline void ispNv12ChromaDenoise3x3(uint8_t *uvBase, uint32_t outW, uint32_t outH,
                                                              uint32_t uvStride, IspPostScratch &scratch) {
    ispNv12ChromaDenoise3x3Range(uvBase, outW, outH, uvStride, 0u, outH >> 1, nullptr, nullptr, scratch);
}

// 1-pass 4-neighbor luma coring denoise (|diff| <= 7) + edge-preserving mild unsharp mask (|diff| > 7)
// over [yBegin, yEnd). Bit-exact across parallel slices when topHalo/botHalo hold original seam rows.
__attribute__((noinline)) inline void ispNv12LumaCoreSharpenRange(uint8_t *yBase, uint32_t outW, uint32_t outH,
                                                                  uint32_t stride, uint32_t yBegin, uint32_t yEnd,
                                                                  const uint8_t *topHalo, const uint8_t *botHalo,
                                                                  IspPostScratch &scratch) {
    if (!yBase || outW < 2u || outH < 2u || yBegin >= yEnd || yEnd > outH || outW > sizeof(scratch.row0)) return;

    uint8_t *prevRow = scratch.row0;
    uint8_t *curRow  = scratch.row1;
    const uint8_t *firstRow = yBase + size_t(yBegin) * stride;
    for (uint32_t x = 0u; x < outW; ++x) {
        curRow[x] = firstRow[x];
        prevRow[x] = (yBegin > 0u && topHalo) ? topHalo[x] : firstRow[x];
    }

    for (uint32_t y = yBegin; y < yEnd; ++y) {
        uint8_t *dst = yBase + size_t(y) * stride;
        const uint8_t *nextRow = curRow;
        if (y + 1u < yEnd) {
            nextRow = yBase + size_t(y + 1u) * stride;
        } else if (y + 1u < outH && botHalo) {
            nextRow = botHalo;
        }
        for (uint32_t x = 0u; x < outW; ++x) {
            const uint32_t xm = (x > 0u) ? (x - 1u) : 0u;
            const uint32_t xp = (x + 1u < outW) ? (x + 1u) : (outW - 1u);
            const int32_t c   = curRow[x];
            const int32_t avg = (int32_t(prevRow[x]) + int32_t(nextRow[x]) +
                                 int32_t(curRow[xm]) + int32_t(curRow[xp]) + 2) >> 2;
            const int32_t diff = c - avg;
            int32_t out;
            if (diff >= -7 && diff <= 7) {
                out = (c + avg + 1) >> 1;
            } else {
                int32_t boost = (diff * 3) / 8;
                if (boost > 20)  boost = 20;
                if (boost < -20) boost = -20;
                out = c + boost;
                if (out < 16)  out = 16;
                if (out > 235) out = 235;
            }
            dst[x] = uint8_t(out);
        }
        if (y + 1u < yEnd) {
            uint8_t *tmp = prevRow;
            prevRow = curRow;
            curRow  = tmp;
            for (uint32_t x = 0u; x < outW; ++x) curRow[x] = nextRow[x];
        }
    }
}

__attribute__((noinline)) inline void ispNv12LumaCoreSharpen(uint8_t *yBase, uint32_t outW, uint32_t outH,
                                                             uint32_t stride, IspPostScratch &scratch) {
    ispNv12LumaCoreSharpenRange(yBase, outW, outH, stride, 0u, outH, nullptr, nullptr, scratch);
}

// 1-pass 4-neighbor luma coring + edge-preserving sharpen directly on packed YUY2 (Y0 Cb Y1 Cr),
// modifying only Y bytes (stride 2) and leaving Cb/Cr untouched. Bit-exact across parallel slices.
__attribute__((noinline)) inline void ispYuy2LumaCoreSharpenRange(uint8_t *yuy2Base, uint32_t outW, uint32_t outH,
                                                                  uint32_t stride, uint32_t yBegin, uint32_t yEnd,
                                                                  const uint8_t *topHaloY, const uint8_t *botHaloY,
                                                                  IspPostScratch &scratch) {
    if (!yuy2Base || outW < 2u || outH < 2u || yBegin >= yEnd || yEnd > outH || outW > sizeof(scratch.row0)) return;

    uint8_t *prevRow = scratch.row0;
    uint8_t *curRow  = scratch.row1;
    const uint8_t *firstRow = yuy2Base + size_t(yBegin) * stride;
    for (uint32_t x = 0u; x < outW; ++x) {
        const uint8_t yv = firstRow[size_t(x) * 2u];
        curRow[x] = yv;
        prevRow[x] = (yBegin > 0u && topHaloY) ? topHaloY[x] : yv;
    }

    for (uint32_t y = yBegin; y < yEnd; ++y) {
        uint8_t *dst = yuy2Base + size_t(y) * stride;
        const uint8_t *nextPtr = curRow;
        uint32_t nextStep = 1u;
        if (y + 1u < yEnd) {
            nextPtr = yuy2Base + size_t(y + 1u) * stride;
            nextStep = 2u;
        } else if (y + 1u < outH && botHaloY) {
            nextPtr = botHaloY;
            nextStep = 1u;
        }
        for (uint32_t x = 0u; x < outW; ++x) {
            const uint32_t xm = (x > 0u) ? (x - 1u) : 0u;
            const uint32_t xp = (x + 1u < outW) ? (x + 1u) : (outW - 1u);
            const int32_t c   = curRow[x];
            const int32_t avg = (int32_t(prevRow[x]) + int32_t(nextPtr[size_t(x) * nextStep]) +
                                 int32_t(curRow[xm]) + int32_t(curRow[xp]) + 2) >> 2;
            const int32_t diff = c - avg;
            int32_t out;
            if (diff >= -7 && diff <= 7) {
                out = (c + avg + 1) >> 1;
            } else {
                int32_t boost = (diff * 3) / 8;
                if (boost > 20)  boost = 20;
                if (boost < -20) boost = -20;
                out = c + boost;
                if (out < 16)  out = 16;
                if (out > 235) out = 235;
            }
            dst[size_t(x) * 2u] = uint8_t(out);
        }
        if (y + 1u < yEnd) {
            uint8_t *tmp = prevRow;
            prevRow = curRow;
            curRow  = tmp;
            for (uint32_t x = 0u; x < outW; ++x) curRow[x] = nextPtr[size_t(x) * 2u];
        }
    }
}

__attribute__((noinline)) inline void ispYuy2LumaCoreSharpen(uint8_t *yuy2Base, uint32_t outW, uint32_t outH,
                                                             uint32_t stride, IspPostScratch &scratch) {
    ispYuy2LumaCoreSharpenRange(yuy2Base, outW, outH, stride, 0u, outH, nullptr, nullptr, scratch);
}

// Prepare immutable per-frame ISP job and precomputed mapX/mapY coordinate LUTs (zero heap/stack arrays).
inline bool ispPrepareFrameJob(IspFrameJob &job,
                               const uint8_t *rawIn,
                               size_t rawBytes,
                               uint32_t rawW,
                               uint32_t rawH,
                               uint32_t rawStride,
                               const IspParams &p,
                               uint32_t outPixFmt,
                               uint32_t outW,
                               uint32_t outH,
                               uint8_t *outBuf,
                               size_t outCap,
                               uint8_t rot90,
                               bool mirrorX,
                               const IspLutRgb *lut,
                               bool doPost) {
    if (!rawIn || !outBuf || rawW < 8u || rawH < 8u || (rawW & 3u) != 0u || (rawH & 3u) != 0u ||
        outW < 16u || outH < 16u || (outW & 1u) != 0u || (outH & 1u) != 0u ||
        outW > kIspMaxDim || outH > kIspMaxDim) return false;
    const uint32_t minRawStride = (rawW / 4u) * 5u;
    if (rawStride < minRawStride || size_t(rawStride) * rawH > rawBytes) return false;

    uint32_t stride = 0u, uvOff = 0u, uvStride = 0u, needBytes = 0u;
    if (!babylon_cam_compute_layout(outPixFmt, outW, outH, &stride, &uvOff, &uvStride, &needBytes)) return false;
    if (needBytes > outCap ||
        (outPixFmt != kBabylonCamPixFmtNV12 && outPixFmt != kBabylonCamPixFmtBGRA && outPixFmt != kBabylonCamPixFmtYUY2)) {
        return false;
    }

    const uint8_t rot = rot90 & 3u;
    const bool swapped = (rot == 1u || rot == 3u);
    const uint32_t logW = swapped ? rawH : rawW;
    const uint32_t logH = swapped ? rawW : rawH;
    uint32_t cropW = logW;
    uint32_t cropH = logH;
    if (uint64_t(logW) * outH > uint64_t(logH) * outW) {
        cropW = uint32_t((uint64_t(logH) * outW) / outH);
        if (cropW < 4u) cropW = 4u;
        if (cropW > logW) cropW = logW;
    } else if (uint64_t(logH) * outW > uint64_t(logW) * outH) {
        cropH = uint32_t((uint64_t(logW) * outH) / outW);
        if (cropH < 4u) cropH = 4u;
        if (cropH > logH) cropH = logH;
    }
    const uint32_t cropX0 = (logW - cropW) / 2u;
    const uint32_t cropY0 = (logH - cropH) / 2u;
    const uint64_t stepX  = (uint64_t(cropW) << 16) / outW;
    const uint64_t stepY  = (uint64_t(cropH) << 16) / outH;
    const uint32_t maxRx  = rawW - 2u;
    const uint32_t maxRy  = rawH - 2u;

    job.rawIn      = rawIn;
    job.outBuf     = outBuf;
    job.lut        = lut;
    job.rawW       = rawW;
    job.rawH       = rawH;
    job.rawStride  = rawStride;
    job.outPixFmt  = outPixFmt;
    job.outW       = outW;
    job.outH       = outH;
    job.stride     = stride;
    job.uvOff      = uvOff;
    job.uvStride   = uvStride;
    job.blackLevel = p.blackLevel;
    job.rGainQ10   = p.rGainQ10;
    job.gGainQ10   = p.gGainQ10;
    job.bGainQ10   = p.bGainQ10;
    job.bayerMask  = uint32_t(p.bayer) & 3u;
    job.swapped    = swapped ? 1u : 0u;
    job.doPost     = doPost ? 1u : 0u;

    if (!swapped) {
        for (uint32_t ox = 0u; ox < outW; ++ox) {
            uint32_t lx = cropX0 + uint32_t((uint64_t(ox) * stepX) >> 16);
            if (mirrorX) lx = (logW - 1u) - lx;
            uint32_t rx = (rot == 0u) ? lx : ((rawW - 1u) - lx);
            if (rx < 1u) rx = 1u; else if (rx > maxRx) rx = maxRx;
            job.mapX[ox] = uint16_t(rx);
        }
        for (uint32_t oy = 0u; oy < outH; ++oy) {
            uint32_t ly = cropY0 + uint32_t((uint64_t(oy) * stepY) >> 16);
            uint32_t ry = (rot == 0u) ? ly : ((rawH - 1u) - ly);
            if (ry < 1u) ry = 1u; else if (ry > maxRy) ry = maxRy;
            job.mapY[oy] = uint16_t(ry);
        }
    } else {
        for (uint32_t ox = 0u; ox < outW; ++ox) {
            uint32_t lx = cropX0 + uint32_t((uint64_t(ox) * stepX) >> 16);
            if (mirrorX) lx = (logW - 1u) - lx;
            uint32_t ry = (rot == 1u) ? ((rawH - 1u) - lx) : lx;
            if (ry < 1u) ry = 1u; else if (ry > maxRy) ry = maxRy;
            job.mapX[ox] = uint16_t(ry);
        }
        for (uint32_t oy = 0u; oy < outH; ++oy) {
            uint32_t ly = cropY0 + uint32_t((uint64_t(oy) * stepY) >> 16);
            uint32_t rx = (rot == 1u) ? ly : ((rawW - 1u) - ly);
            if (rx < 1u) rx = 1u; else if (rx > maxRx) rx = maxRx;
            job.mapY[oy] = uint16_t(rx);
        }
    }
    return true;
}

// Execute Stage 1 (full-res 3x3 bilinear Bayer demosaic + rot/mirror + Gamma 2.2 LUT + NV12/BGRA/YUY2)
// for slice [sliceIdx / sliceCount] into its disjoint even-aligned row band [yBegin, yEnd).
__attribute__((noinline)) inline void ispRunStage1Slice(const IspFrameJob &job,
                                                        uint32_t sliceIdx,
                                                        uint32_t sliceCount,
                                                        IspSliceStats &statsOut) {
    statsOut = {};
    uint32_t yBegin = 0u, yEnd = 0u;
    computeIspSliceRange(job.outH, sliceIdx, sliceCount, yBegin, yEnd);
    if (yBegin >= yEnd) return;

    const uint8_t *rawIn      = job.rawIn;
    uint8_t *outBuf           = job.outBuf;
    const IspLutRgb *lut      = job.lut;
    const uint32_t rawStride  = job.rawStride;
    const uint32_t outW       = job.outW;
    const uint32_t stride     = job.stride;
    const uint32_t uvOff      = job.uvOff;
    const uint32_t uvStride   = job.uvStride;
    const uint32_t blackLevel = job.blackLevel;
    const uint32_t rGainQ10   = job.rGainQ10;
    const uint32_t gGainQ10   = job.gGainQ10;
    const uint32_t bGainQ10   = job.bGainQ10;
    const uint32_t bayerMask  = job.bayerMask;
    const uint32_t outPixFmt  = job.outPixFmt;

    auto applyGain = [blackLevel](uint16_t rawVal, uint32_t gainQ10) -> uint8_t {
        const uint32_t sub = rawVal > blackLevel ? uint32_t(rawVal - blackLevel) : 0u;
        const uint32_t scaled = (sub * gainQ10 + 512u) >> 10;
        return ispGamma10To8(scaled);
    };

    uint64_t lumaSum = 0u, rSum = 0u, gSum = 0u, bSum = 0u;
    uint32_t sampleCount = 0u;

    auto emitPixel = [&](uint32_t ox, uint32_t oy,
                         const uint8_t *rowM, const uint8_t *rowC, const uint8_t *rowP,
                         uint32_t rx, uint32_t ry) {
        uint16_t nL = 0u, nC = 0u, nR = 0u;
        uint16_t cL = 0u, cC = 0u, cR = 0u;
        uint16_t sL = 0u, sC = 0u, sR = 0u;
        unpackRaw10Triplet(rowM, rx, nL, nC, nR);
        unpackRaw10Triplet(rowC, rx, cL, cC, cR);
        unpackRaw10Triplet(rowP, rx, sL, sC, sR);

        const uint32_t cellType = ((((ry & 1u) << 1) | (rx & 1u)) ^ bayerMask);
        uint16_t rRaw = 0u, gRaw = 0u, bRaw = 0u;
        if (cellType == 0u) {        // R pixel
            rRaw = cC;
            gRaw = uint16_t((uint32_t(nC) + sC + cL + cR + 2u) >> 2);
            bRaw = uint16_t((uint32_t(nL) + nR + sL + sR + 2u) >> 2);
        } else if (cellType == 1u) { // Gr pixel (R row)
            gRaw = cC;
            rRaw = uint16_t((uint32_t(cL) + cR + 1u) >> 1);
            bRaw = uint16_t((uint32_t(nC) + sC + 1u) >> 1);
        } else if (cellType == 2u) { // Gb pixel (B row)
            gRaw = cC;
            bRaw = uint16_t((uint32_t(cL) + cR + 1u) >> 1);
            rRaw = uint16_t((uint32_t(nC) + sC + 1u) >> 1);
        } else {                     // B pixel
            bRaw = cC;
            gRaw = uint16_t((uint32_t(nC) + sC + cL + cR + 2u) >> 2);
            rRaw = uint16_t((uint32_t(nL) + nR + sL + sR + 2u) >> 2);
        }

        if (((oy & 7u) == 0u) && ((ox & 7u) == 0u)) {
            rSum += rRaw > blackLevel ? uint32_t(rRaw - blackLevel) : 0u;
            gSum += gRaw > blackLevel ? uint32_t(gRaw - blackLevel) : 0u;
            bSum += bRaw > blackLevel ? uint32_t(bRaw - blackLevel) : 0u;
            ++sampleCount;
        }
        const uint8_t r8 = lut ? lut->r[rRaw & 1023u] : applyGain(rRaw, rGainQ10);
        const uint8_t g8 = lut ? lut->g[gRaw & 1023u] : applyGain(gRaw, gGainQ10);
        const uint8_t b8 = lut ? lut->b[bRaw & 1023u] : applyGain(bRaw, bGainQ10);

        uint8_t *dstY = outBuf + size_t(oy) * stride;
        if (outPixFmt == kBabylonCamPixFmtNV12) {
            if (((oy & 1u) == 0u) && ((ox & 1u) == 0u)) {
                uint8_t y = 0u, cb = 128u, cr = 128u;
                rgb8ToBt709Video(r8, g8, b8, y, cb, cr);
                lumaSum += y;
                dstY[ox] = y;
                uint8_t *dstUv = outBuf + uvOff + size_t(oy >> 1) * uvStride;
                dstUv[ox] = cb;
                dstUv[ox + 1u] = cr;
            } else {
                const uint8_t y = rgb8ToBt709Y(r8, g8, b8);
                lumaSum += y;
                dstY[ox] = y;
            }
        } else if (outPixFmt == kBabylonCamPixFmtYUY2) {
            if ((ox & 1u) == 0u) {
                uint8_t y = 0u, cb = 128u, cr = 128u;
                rgb8ToBt709Video(r8, g8, b8, y, cb, cr);
                lumaSum += y;
                uint8_t *px = dstY + size_t(ox) * 2u;
                px[0] = y;
                px[1] = cb;
                px[3] = cr;
            } else {
                const uint8_t y = rgb8ToBt709Y(r8, g8, b8);
                lumaSum += y;
                dstY[size_t(ox) * 2u] = y;
            }
        } else {
            lumaSum += rgb8ToBt709Y(r8, g8, b8);
            uint8_t *px = dstY + size_t(ox) * 4u;
            px[0] = b8; px[1] = g8; px[2] = r8; px[3] = 255u;
        }
    };

    if (!job.swapped) {
        for (uint32_t oy = yBegin; oy < yEnd; ++oy) {
            const uint32_t ry = job.mapY[oy];
            const uint8_t *rowM = rawIn + size_t(ry - 1u) * rawStride;
            const uint8_t *rowC = rowM + rawStride;
            const uint8_t *rowP = rowC + rawStride;
            for (uint32_t ox = 0u; ox < outW; ++ox) {
                emitPixel(ox, oy, rowM, rowC, rowP, job.mapX[ox], ry);
            }
        }
    } else {
        constexpr uint32_t kTile = 32u;
        for (uint32_t tx = 0u; tx < outW; tx += kTile) {
            const uint32_t txEnd = (tx + kTile < outW) ? (tx + kTile) : outW;
            for (uint32_t ty = yBegin; ty < yEnd; ty += kTile) {
                const uint32_t tyEnd = (ty + kTile < yEnd) ? (ty + kTile) : yEnd;
                for (uint32_t ox = tx; ox < txEnd; ++ox) {
                    const uint32_t ry = job.mapX[ox];
                    const uint8_t *rowM = rawIn + size_t(ry - 1u) * rawStride;
                    const uint8_t *rowC = rowM + rawStride;
                    const uint8_t *rowP = rowC + rawStride;
                    for (uint32_t oy = ty; oy < tyEnd; ++oy) {
                        emitPixel(ox, oy, rowM, rowC, rowP, job.mapY[oy], ry);
                    }
                }
            }
        }
    }

    statsOut.lumaSum     = lumaSum;
    statsOut.rSum        = rSum;
    statsOut.gSum        = gSum;
    statsOut.bSum        = bSum;
    statsOut.sampleCount = sampleCount;
}

// Snapshot interior boundary seam rows BEFORE Stage 2 dispatch so parallel in-place post-filtering
// is 100% bit-exact with single-threaded post-filtering.
__attribute__((noinline)) inline void ispSnapshotPostHalo(const IspFrameJob &job,
                                                          uint32_t sliceCount,
                                                          IspPostHalo &halo) {
    if (!job.doPost || sliceCount <= 1u || job.outW > kIspMaxDim) return;
    if (sliceCount > kIspMaxSlices) sliceCount = kIspMaxSlices;

    if (job.outPixFmt == kBabylonCamPixFmtNV12) {
        uint8_t *yBase  = job.outBuf;
        uint8_t *uvBase = job.outBuf + job.uvOff;
        for (uint32_t s = 0u; s + 1u < sliceCount; ++s) {
            uint32_t yBegin = 0u, seamY = 0u;
            computeIspSliceRange(job.outH, s, sliceCount, yBegin, seamY);
            if (seamY == 0u || seamY >= job.outH) continue;
            memcpy(halo.yAbove[s], yBase + size_t(seamY - 1u) * job.stride, job.outW);
            memcpy(halo.yBelow[s], yBase + size_t(seamY) * job.stride, job.outW);
            const uint32_t seamUv = seamY >> 1;
            if (seamUv > 0u && seamUv < (job.outH >> 1)) {
                memcpy(halo.uvAbove[s], uvBase + size_t(seamUv - 1u) * job.uvStride, job.outW);
                memcpy(halo.uvBelow[s], uvBase + size_t(seamUv) * job.uvStride, job.outW);
            }
        }
    } else if (job.outPixFmt == kBabylonCamPixFmtYUY2) {
        const uint8_t *base = job.outBuf;
        for (uint32_t s = 0u; s + 1u < sliceCount; ++s) {
            uint32_t yBegin = 0u, seamY = 0u;
            computeIspSliceRange(job.outH, s, sliceCount, yBegin, seamY);
            if (seamY == 0u || seamY >= job.outH) continue;
            const uint8_t *rowA = base + size_t(seamY - 1u) * job.stride;
            const uint8_t *rowB = base + size_t(seamY) * job.stride;
            for (uint32_t x = 0u; x < job.outW; ++x) {
                halo.yAbove[s][x] = rowA[size_t(x) * 2u];
                halo.yBelow[s][x] = rowB[size_t(x) * 2u];
            }
        }
    }
}

// Execute Stage 2 (in-place NV12 chroma denoise + Y coring/sharpen, or YUY2 Y coring/sharpen)
// for slice [sliceIdx / sliceCount] using the pre-captured halo seam rows.
__attribute__((noinline)) inline void ispRunStage2Slice(const IspFrameJob &job,
                                                        uint32_t sliceIdx,
                                                        uint32_t sliceCount,
                                                        const IspPostHalo &halo,
                                                        IspPostScratch &scratch) {
    if (!job.doPost || job.outW > sizeof(scratch.row0)) return;
    if (sliceCount > kIspMaxSlices) sliceCount = kIspMaxSlices;

    uint32_t yBegin = 0u, yEnd = 0u;
    computeIspSliceRange(job.outH, sliceIdx, sliceCount, yBegin, yEnd);
    if (yBegin >= yEnd) return;

    const uint8_t *topY  = (sliceIdx > 0u) ? halo.yAbove[sliceIdx - 1u] : nullptr;
    const uint8_t *botY  = (sliceIdx + 1u < sliceCount) ? halo.yBelow[sliceIdx] : nullptr;
    const uint8_t *topUv = (sliceIdx > 0u) ? halo.uvAbove[sliceIdx - 1u] : nullptr;
    const uint8_t *botUv = (sliceIdx + 1u < sliceCount) ? halo.uvBelow[sliceIdx] : nullptr;

    if (job.outPixFmt == kBabylonCamPixFmtNV12) {
        ispNv12ChromaDenoise3x3Range(job.outBuf + job.uvOff, job.outW, job.outH, job.uvStride,
                                     yBegin >> 1, yEnd >> 1, topUv, botUv, scratch);
        ispNv12LumaCoreSharpenRange(job.outBuf, job.outW, job.outH, job.stride,
                                    yBegin, yEnd, topY, botY, scratch);
    } else if (job.outPixFmt == kBabylonCamPixFmtYUY2) {
        ispYuy2LumaCoreSharpenRange(job.outBuf, job.outW, job.outH, job.stride,
                                    yBegin, yEnd, topY, botY, scratch);
    }
}

inline void ispReduceSliceStats(const IspSliceStats *slices,
                                uint32_t sliceCount,
                                uint32_t outW,
                                uint32_t outH,
                                uint32_t *outLumaMean,
                                uint32_t *outRMean,
                                uint32_t *outGMean,
                                uint32_t *outBMean) {
    uint64_t lumaSum = 0u, rSum = 0u, gSum = 0u, bSum = 0u;
    uint32_t sampleCount = 0u;
    for (uint32_t i = 0u; i < sliceCount; ++i) {
        lumaSum     += slices[i].lumaSum;
        rSum        += slices[i].rSum;
        gSum        += slices[i].gSum;
        bSum        += slices[i].bSum;
        sampleCount += slices[i].sampleCount;
    }
    if (outLumaMean && outW && outH) {
        *outLumaMean = uint32_t(lumaSum / (uint64_t(outW) * uint64_t(outH)));
    }
    if (sampleCount) {
        if (outRMean) *outRMean = uint32_t(rSum / sampleCount);
        if (outGMean) *outGMean = uint32_t(gSum / sampleCount);
        if (outBMean) *outBMean = uint32_t(bSum / sampleCount);
    }
}

// Convert MIPI RAW10 Bayer frame (rawW x rawH) into arbitrary requested output size (outW x outH)
// NV12, BGRA, or YUY2 using FULL-RESOLUTION per-pixel 3x3 bilinear Bayer demosaic, cache-friendly tiled
// 0/90/180/270 deg rotation + optional horizontal mirror, aspect-preserving center crop,
// BLC + Q10 AWB + DigitalGain + Gamma 2.2 (3 KiB LUT), and optional zero-heap NV12/YUY2 post-filtering.
// Zero FP, zero heap, zero large stack arrays.
inline bool ispRaw10ScaledToOutput(const uint8_t *rawIn,
                                   size_t rawBytes,
                                   uint32_t rawW,
                                   uint32_t rawH,
                                   uint32_t rawStride,
                                   const IspParams &p,
                                   uint32_t outPixFmt,
                                   uint32_t outW,
                                   uint32_t outH,
                                   uint8_t *outBuf,
                                   size_t outCap,
                                   uint32_t *outLumaMean,
                                   uint32_t *outRMean = nullptr,
                                   uint32_t *outGMean = nullptr,
                                   uint32_t *outBMean = nullptr,
                                   uint8_t rot90 = 0u,
                                   bool mirrorX = false,
                                   const IspLutRgb *lut = nullptr,
                                   IspPostScratch *postScratch = nullptr) {
    if (!rawIn || !outBuf || rawW < 8u || rawH < 8u || (rawW & 3u) != 0u || (rawH & 3u) != 0u ||
        outW < 16u || outH < 16u || (outW & 1u) != 0u || (outH & 1u) != 0u) return false;
    const uint32_t minRawStride = (rawW / 4u) * 5u;
    if (rawStride < minRawStride || size_t(rawStride) * rawH > rawBytes) return false;

    uint32_t stride = 0u, uvOff = 0u, uvStride = 0u, needBytes = 0u;
    if (!babylon_cam_compute_layout(outPixFmt, outW, outH, &stride, &uvOff, &uvStride, &needBytes)) return false;
    if (needBytes > outCap ||
        (outPixFmt != kBabylonCamPixFmtNV12 && outPixFmt != kBabylonCamPixFmtBGRA && outPixFmt != kBabylonCamPixFmtYUY2)) {
        return false;
    }

    const uint8_t rot = rot90 & 3u;
    const bool swapped = (rot == 1u || rot == 3u);
    const uint32_t logW = swapped ? rawH : rawW;
    const uint32_t logH = swapped ? rawW : rawH;
    uint32_t cropW = logW;
    uint32_t cropH = logH;
    if (uint64_t(logW) * outH > uint64_t(logH) * outW) {
        cropW = uint32_t((uint64_t(logH) * outW) / outH);
        if (cropW < 4u) cropW = 4u;
        if (cropW > logW) cropW = logW;
    } else if (uint64_t(logH) * outW > uint64_t(logW) * outH) {
        cropH = uint32_t((uint64_t(logW) * outH) / outW);
        if (cropH < 4u) cropH = 4u;
        if (cropH > logH) cropH = logH;
    }
    const uint32_t cropX0 = (logW - cropW) / 2u;
    const uint32_t cropY0 = (logH - cropH) / 2u;

    const uint32_t blackLevel = p.blackLevel;
    const uint32_t rGainQ10   = p.rGainQ10;
    const uint32_t gGainQ10   = p.gGainQ10;
    const uint32_t bGainQ10   = p.bGainQ10;
    const uint32_t bayerMask  = uint32_t(p.bayer) & 3u;
    const uint64_t stepX      = (uint64_t(cropW) << 16) / outW;
    const uint64_t stepY      = (uint64_t(cropH) << 16) / outH;
    const uint32_t maxRx      = rawW - 2u;
    const uint32_t maxRy      = rawH - 2u;

    auto applyGain = [blackLevel](uint16_t rawVal, uint32_t gainQ10) -> uint8_t {
        const uint32_t sub = rawVal > blackLevel ? uint32_t(rawVal - blackLevel) : 0u;
        const uint32_t scaled = (sub * gainQ10 + 512u) >> 10;
        return ispGamma10To8(scaled);
    };

    uint64_t lumaSum = 0u, rSum = 0u, gSum = 0u, bSum = 0u;
    uint32_t sampleCount = 0u;

    auto emitPixel = [&](uint32_t ox, uint32_t oy,
                         const uint8_t *rowM, const uint8_t *rowC, const uint8_t *rowP,
                         uint32_t rx, uint32_t ry) {
        uint16_t nL = 0u, nC = 0u, nR = 0u;
        uint16_t cL = 0u, cC = 0u, cR = 0u;
        uint16_t sL = 0u, sC = 0u, sR = 0u;
        unpackRaw10Triplet(rowM, rx, nL, nC, nR);
        unpackRaw10Triplet(rowC, rx, cL, cC, cR);
        unpackRaw10Triplet(rowP, rx, sL, sC, sR);

        const uint32_t cellType = ((((ry & 1u) << 1) | (rx & 1u)) ^ bayerMask);
        uint16_t rRaw = 0u, gRaw = 0u, bRaw = 0u;
        if (cellType == 0u) {
            rRaw = cC;
            gRaw = uint16_t((uint32_t(nC) + sC + cL + cR + 2u) >> 2);
            bRaw = uint16_t((uint32_t(nL) + nR + sL + sR + 2u) >> 2);
        } else if (cellType == 1u) {
            gRaw = cC;
            rRaw = uint16_t((uint32_t(cL) + cR + 1u) >> 1);
            bRaw = uint16_t((uint32_t(nC) + sC + 1u) >> 1);
        } else if (cellType == 2u) {
            gRaw = cC;
            bRaw = uint16_t((uint32_t(cL) + cR + 1u) >> 1);
            rRaw = uint16_t((uint32_t(nC) + sC + 1u) >> 1);
        } else {
            bRaw = cC;
            gRaw = uint16_t((uint32_t(nC) + sC + cL + cR + 2u) >> 2);
            rRaw = uint16_t((uint32_t(nL) + nR + sL + sR + 2u) >> 2);
        }

        if (((oy & 7u) == 0u) && ((ox & 7u) == 0u)) {
            rSum += rRaw > blackLevel ? uint32_t(rRaw - blackLevel) : 0u;
            gSum += gRaw > blackLevel ? uint32_t(gRaw - blackLevel) : 0u;
            bSum += bRaw > blackLevel ? uint32_t(bRaw - blackLevel) : 0u;
            ++sampleCount;
        }
        const uint8_t r8 = lut ? lut->r[rRaw & 1023u] : applyGain(rRaw, rGainQ10);
        const uint8_t g8 = lut ? lut->g[gRaw & 1023u] : applyGain(gRaw, gGainQ10);
        const uint8_t b8 = lut ? lut->b[bRaw & 1023u] : applyGain(bRaw, bGainQ10);

        uint8_t *dstY = outBuf + size_t(oy) * stride;
        if (outPixFmt == kBabylonCamPixFmtNV12) {
            if (((oy & 1u) == 0u) && ((ox & 1u) == 0u)) {
                uint8_t y = 0u, cb = 128u, cr = 128u;
                rgb8ToBt709Video(r8, g8, b8, y, cb, cr);
                lumaSum += y;
                dstY[ox] = y;
                uint8_t *dstUv = outBuf + uvOff + size_t(oy >> 1) * uvStride;
                dstUv[ox] = cb;
                dstUv[ox + 1u] = cr;
            } else {
                const uint8_t y = rgb8ToBt709Y(r8, g8, b8);
                lumaSum += y;
                dstY[ox] = y;
            }
        } else if (outPixFmt == kBabylonCamPixFmtYUY2) {
            if ((ox & 1u) == 0u) {
                uint8_t y = 0u, cb = 128u, cr = 128u;
                rgb8ToBt709Video(r8, g8, b8, y, cb, cr);
                lumaSum += y;
                uint8_t *px = dstY + size_t(ox) * 2u;
                px[0] = y;
                px[1] = cb;
                px[3] = cr;
            } else {
                const uint8_t y = rgb8ToBt709Y(r8, g8, b8);
                lumaSum += y;
                dstY[size_t(ox) * 2u] = y;
            }
        } else {
            lumaSum += rgb8ToBt709Y(r8, g8, b8);
            uint8_t *px = dstY + size_t(ox) * 4u;
            px[0] = b8; px[1] = g8; px[2] = r8; px[3] = 255u;
        }
    };

    if (!swapped) {
        uint64_t accY = 0u;
        for (uint32_t oy = 0u; oy < outH; ++oy, accY += stepY) {
            const uint32_t ly = cropY0 + uint32_t(accY >> 16);
            uint32_t ry = (rot == 0u) ? ly : ((rawH - 1u) - ly);
            if (ry < 1u) ry = 1u; else if (ry > maxRy) ry = maxRy;
            const uint8_t *rowM = rawIn + size_t(ry - 1u) * rawStride;
            const uint8_t *rowC = rowM + rawStride;
            const uint8_t *rowP = rowC + rawStride;

            uint64_t accX = 0u;
            for (uint32_t ox = 0u; ox < outW; ++ox, accX += stepX) {
                uint32_t lx = cropX0 + uint32_t(accX >> 16);
                if (mirrorX) lx = (logW - 1u) - lx;
                uint32_t rx = (rot == 0u) ? lx : ((rawW - 1u) - lx);
                if (rx < 1u) rx = 1u; else if (rx > maxRx) rx = maxRx;
                emitPixel(ox, oy, rowM, rowC, rowP, rx, ry);
            }
        }
    } else {
        constexpr uint32_t kTile = 32u;
        for (uint32_t tx = 0u; tx < outW; tx += kTile) {
            const uint32_t txEnd = (tx + kTile < outW) ? (tx + kTile) : outW;
            for (uint32_t ty = 0u; ty < outH; ty += kTile) {
                const uint32_t tyEnd = (ty + kTile < outH) ? (ty + kTile) : outH;
                uint64_t accX = uint64_t(tx) * stepX;
                for (uint32_t ox = tx; ox < txEnd; ++ox, accX += stepX) {
                    uint32_t lx = cropX0 + uint32_t(accX >> 16);
                    if (mirrorX) lx = (logW - 1u) - lx;
                    uint32_t ry = (rot == 1u) ? ((rawH - 1u) - lx) : lx;
                    if (ry < 1u) ry = 1u; else if (ry > maxRy) ry = maxRy;
                    const uint8_t *rowM = rawIn + size_t(ry - 1u) * rawStride;
                    const uint8_t *rowC = rowM + rawStride;
                    const uint8_t *rowP = rowC + rawStride;

                    uint64_t accY = uint64_t(ty) * stepY;
                    for (uint32_t oy = ty; oy < tyEnd; ++oy, accY += stepY) {
                        const uint32_t ly = cropY0 + uint32_t(accY >> 16);
                        uint32_t rx = (rot == 1u) ? ly : ((rawW - 1u) - ly);
                        if (rx < 1u) rx = 1u; else if (rx > maxRx) rx = maxRx;
                        emitPixel(ox, oy, rowM, rowC, rowP, rx, ry);
                    }
                }
            }
        }
    }

    if (postScratch && outW <= sizeof(postScratch->row0)) {
        if (outPixFmt == kBabylonCamPixFmtNV12) {
            ispNv12ChromaDenoise3x3(outBuf + uvOff, outW, outH, uvStride, *postScratch);
            ispNv12LumaCoreSharpen(outBuf, outW, outH, stride, *postScratch);
        } else if (outPixFmt == kBabylonCamPixFmtYUY2) {
            ispYuy2LumaCoreSharpen(outBuf, outW, outH, stride, *postScratch);
        }
    }

    if (outLumaMean) *outLumaMean = uint32_t(lumaSum / (uint64_t(outW) * uint64_t(outH)));
    if (sampleCount) {
        if (outRMean) *outRMean = uint32_t(rSum / sampleCount);
        if (outGMean) *outGMean = uint32_t(gSum / sampleCount);
        if (outBMean) *outBMean = uint32_t(bSum / sampleCount);
    }
    return true;
}

// Render an animated SMPTE color-bar + moving scanline test frame into NV12 or BGRA
// for end-to-end CoreMediaIO verification before L3/L4 live sensor frames arrive.
inline bool renderTestPatternFrame(uint32_t pixFmt,
                                   uint32_t width,
                                   uint32_t height,
                                   uint32_t sensorId,
                                   uint64_t seq,
                                   uint8_t *outBuf,
                                   size_t outCap) {
    uint32_t stride = 0u, uvOff = 0u, uvStride = 0u, need = 0u;
    if (!babylon_cam_compute_layout(pixFmt, width, height, &stride, &uvOff, &uvStride, &need)) return false;
    if (!outBuf || need > outCap) return false;
    if (pixFmt != kBabylonCamPixFmtNV12 && pixFmt != kBabylonCamPixFmtBGRA) return false;

    static constexpr uint8_t kBars[8][3] = {
        {235, 235, 235}, {235, 235,  16}, { 16, 235, 235}, { 16, 235,  16},
        {235,  16, 235}, {235,  16,  16}, { 16,  16, 235}, { 28,  28,  32},
    };
    const uint32_t barW = width / 8u ? width / 8u : 1u;
    const uint32_t sweepX = uint32_t((seq * 12u + sensorId * 96u) % width);
    const uint32_t bandTop = (height * 3u) / 4u;

    for (uint32_t y = 0u; y < height; ++y) {
        uint8_t *dstRow = outBuf + size_t(y) * stride;
        uint8_t *dstUv = (pixFmt == kBabylonCamPixFmtNV12) ? (outBuf + uvOff + size_t(y / 2u) * uvStride) : nullptr;
        for (uint32_t x = 0u; x < width; ++x) {
            uint8_t r, g, b;
            if (y >= bandTop && x >= sweepX && x < sweepX + 24u) {
                r = 255u; g = 255u; b = 255u;
            } else {
                const uint32_t bi = ((x / barW) + sensorId) & 7u;
                r = kBars[bi][0]; g = kBars[bi][1]; b = kBars[bi][2];
            }
            if (pixFmt == kBabylonCamPixFmtNV12) {
                uint8_t yv, cb, cr;
                rgb8ToBt709Video(r, g, b, yv, cb, cr);
                dstRow[x] = yv;
                if ((y & 1u) == 0u && (x & 1u) == 0u) {
                    dstUv[x] = cb;
                    dstUv[x + 1u] = cr;
                }
            } else {
                uint8_t *px = dstRow + size_t(x) * 4u;
                px[0] = b; px[1] = g; px[2] = r; px[3] = 255u;
            }
        }
    }
    return true;
}

} // namespace babylon_cam
