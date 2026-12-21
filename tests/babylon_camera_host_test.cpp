// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C Mac host ASan+UBSan unit test for SM8550 Spectra 680 Camera Kernel Layer:
//   - package/BabylonCameraAbi.h (shared memory layout, SPSC lock-free ring, stream validation)
//   - package/BabylonCamCci.h    (CCI0/1/2 queue encoding, FIFO unpack, init/read/write, NACK/timeout recovery)
//   - package/BabylonCamCore.h   (L1 NoC-safe read-only survey, L2 power/reset/ID probe, L3 DMA plan, L4 integer ISP)
#include "../package/BabylonCameraAbi.h"
#include "../package/BabylonCamCci.h"
#include "../package/BabylonCamCore.h"
#include "../package/BabylonCamL3.h"
#include "../package/BabylonCamPower.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace babylon_cam;

namespace {

// ---------------------------------------------------------------------------
// Mock SM8550 CCI hardware model (supports both master 0 and master 1)
// ---------------------------------------------------------------------------
struct MockCciHw {
    unsigned master = 0u;
    uint32_t version = 0x10080000u;
    uint32_t irqStatus = 0u;
    uint32_t irqMask = 0u;
    uint32_t sclCtl = 0u, sdaCtl0 = 0u, sdaCtl1 = 0u, sdaCtl2 = 0u, miscCtl = 0u;
    uint32_t resets = 0u, halts = 0u;
    bool forceNack = false;
    bool forceTimeout = false;

    std::vector<uint32_t> q0Words;
    std::vector<uint32_t> q1Words;
    std::vector<uint32_t> readFifo;
    size_t readFifoPos = 0u;

    uint8_t slaveAddr7 = 0x10u;
    uint16_t lastRegAddr = 0u;
    std::unordered_map<uint16_t, uint8_t> sensorRegs;

    uint32_t rd32(uint32_t off) {
        if (off == kCciHwVersion) return version;
        if (off == kCciIrqStatus) return irqStatus;
        if (off == cciCurCount(master, 0u) || off == cciCurCount(master, 1u)) return 0u;
        if (off == cciReadLevel(master)) return uint32_t(readFifo.size() - readFifoPos);
        if (off == cciReadData(master)) {
            assert(readFifoPos < readFifo.size());
            return readFifo[readFifoPos++];
        }
        return 0u;
    }

    void wr32(uint32_t off, uint32_t val) {
        if (off == kCciIrqMask) { irqMask = val; return; }
        if (off == kCciIrqClear) { irqStatus &= ~val; return; }
        if (off == kCciIrqGlobalClear) { return; }
        if (off == kCciHaltReq) {
            ++halts;
            irqStatus |= cciHaltAck(master);
            return;
        }
        if (off == kCciResetCmd) {
            ++resets;
            q0Words.clear();
            q1Words.clear();
            readFifo.clear();
            readFifoPos = 0u;
            irqStatus |= kCciRstDone;
            return;
        }
        if (off == cciSclCtl(master)) { sclCtl = val; return; }
        if (off == cciSdaCtl0(master)) { sdaCtl0 = val; return; }
        if (off == cciSdaCtl1(master)) { sdaCtl1 = val; return; }
        if (off == cciSdaCtl2(master)) { sdaCtl2 = val; return; }
        if (off == cciMiscCtl(master)) { miscCtl = val; return; }
        if (off == cciLoad(master, 0u)) { q0Words.push_back(val); return; }
        if (off == cciLoad(master, 1u)) { q1Words.push_back(val); return; }
        if (off == kCciQueueStart) {
            if (forceTimeout) {
                q0Words.clear();
                q1Words.clear();
                return;
            }
            if ((val & (1u << (2u * master + 0u))) != 0u) {
                execQ0();
            } else if ((val & (1u << (2u * master + 1u))) != 0u) {
                execQ1();
            }
        }
    }

    void execQ0() {
        assert(q0Words.size() >= 3u);
        const uint8_t addr = uint8_t((q0Words[0] >> 4) & 0x7fu);
        const uint8_t cmdByte = uint8_t(q0Words[1] & 0xffu);
        assert((cmdByte & 0xfu) == kCciCmdWrite);
        const unsigned count = cmdByte >> 4;
        if (forceNack || addr != slaveAddr7) {
            irqStatus |= cciNack(master, 0u);
            q0Words.clear();
            return;
        }
        uint8_t buf[kCciMaxWriteBytes]{};
        for (unsigned i = 0u; i < count; ++i) {
            const unsigned pos = 1u + i;
            buf[i] = uint8_t((q0Words[1u + pos / 4u] >> ((pos & 3u) * 8u)) & 0xffu);
        }
        if (count >= 2u) {
            lastRegAddr = uint16_t((uint16_t(buf[0]) << 8) | buf[1]);
            for (unsigned i = 2u; i < count; ++i) {
                sensorRegs[uint16_t(lastRegAddr + i - 2u)] = buf[i];
            }
        }
        irqStatus |= cciQReport(master, 0u);
        q0Words.clear();
    }

    void execQ1() {
        assert(q1Words.size() == 2u);
        const uint8_t addr = uint8_t((q1Words[0] >> 4) & 0x7fu);
        const uint8_t cmdByte = uint8_t(q1Words[1] & 0xffu);
        assert((cmdByte & 0xfu) == kCciCmdRead);
        const unsigned count = cmdByte >> 4;
        if (forceNack || addr != slaveAddr7) {
            irqStatus |= cciNack(master, 1u);
            q1Words.clear();
            return;
        }
        // Pack leading address byte + `count` sensor bytes into 32-bit FIFO words.
        readFifo.clear();
        readFifoPos = 0u;
        const unsigned totalBytes = 1u + count;
        const unsigned nWords = (totalBytes + 3u) / 4u;
        readFifo.assign(nWords, 0u);
        for (unsigned pos = 0u; pos < totalBytes; ++pos) {
            uint8_t b = (pos == 0u) ? uint8_t((addr << 1) | 1u) : sensorRegs[uint16_t(lastRegAddr + pos - 1u)];
            readFifo[pos / 4u] |= uint32_t(b) << ((pos & 3u) * 8u);
        }
        irqStatus |= cciRdDone(master);
        q1Words.clear();
    }
};

void testHardwareMapAndCciCodec() {
    static_assert(kCamCcBasePa + kCamCcTitanTopGdscr == 0x0adf4058ull, "SM8550 titan_top PA mismatch");
    static_assert(kCamCcIfe0Gdscr == 0x11004u && kCamCcIfe1Gdscr == 0x12004u && kCamCcIfe2Gdscr == 0x12294u,
                  "SM8550 IFE0/1/2 GDSCR mismatch");
    static_assert(kCciBasePa[0] == 0x0ac15000ull && kCciBasePa[1] == 0x0ac16000ull && kCciBasePa[2] == 0x0ac17000ull,
                  "SM8550 CCI0/1/2 base mismatch");
    static_assert(kCsiphyBasePa(2) == 0x0ace8000ull && kCsiphyBasePa(4) == 0x0acec000ull,
                  "SM8550 CSIPHY2/4 base mismatch");
    static_assert(kCsidLiteBasePa[0] == 0x0acca000ull && kCsidLiteBasePa[1] == 0x0acce000ull,
                  "SM8550 CSID-lite0/1 base mismatch");
    static_assert(kBabylonSensors[kBabylonCamSensorFrontInner].cciIndex == 0u &&
                  kBabylonSensors[kBabylonCamSensorFrontOuter].cciIndex == 1u &&
                  kBabylonSensors[kBabylonCamSensorRearMain].cciIndex == 1u &&
                  kBabylonSensors[kBabylonCamSensorRearUW].cciIndex == 0u &&
                  kBabylonSensors[kBabylonCamSensorRearTele32].cciIndex == 2u &&
                  kBabylonSensors[kBabylonCamSensorRearTele5x].cciIndex == 0u,
                  "MIX Fold 3 live_os3_fdt.dts CCI topology mismatch");
    static_assert(kBabylonSensors[kBabylonCamSensorRearMain].csiphyIndex == 2u, "Rear main uses CSIPHY2");
    static_assert(kBabylonSensors[kBabylonCamSensorFrontInner].csiphyIndex == 4u &&
                  kBabylonSensors[kBabylonCamSensorFrontOuter].csiphyIndex == 4u, "Front sensors share CSIPHY4");
    // Pin real HyperOS sensor I2C addresses, Chip ID registers, expected Chip IDs, and PHY modes:
    static_assert(kBabylonSensors[kBabylonCamSensorFrontInner].i2cAddr7 == 0x10u &&
                  kBabylonSensors[kBabylonCamSensorFrontInner].idReg == 0x300bu &&
                  kBabylonSensors[kBabylonCamSensorFrontInner].expectedId == 0x2042u &&
                  kBabylonSensors[kBabylonCamSensorFrontInner].lanes == 4u &&
                  kBabylonSensors[kBabylonCamSensorFrontInner].isCphy == 0u, "FrontInner OV20B metadata mismatch");
    static_assert(kBabylonSensors[kBabylonCamSensorFrontOuter].i2cAddr7 == 0x10u &&
                  kBabylonSensors[kBabylonCamSensorFrontOuter].idReg == 0x300bu &&
                  kBabylonSensors[kBabylonCamSensorFrontOuter].expectedId == 0x2042u, "FrontOuter OV20B metadata mismatch");
    static_assert(kBabylonSensors[kBabylonCamSensorRearMain].i2cAddr7 == 0x10u &&
                  kBabylonSensors[kBabylonCamSensorRearMain].idReg == 0x0016u &&
                  kBabylonSensors[kBabylonCamSensorRearMain].expectedId == 0x0800u &&
                  kBabylonSensors[kBabylonCamSensorRearMain].lanes == 3u &&
                  kBabylonSensors[kBabylonCamSensorRearMain].isCphy == 1u, "RearMain IMX800 metadata mismatch");
    static_assert(kBabylonSensors[kBabylonCamSensorRearUW].i2cAddr7 == 0x36u &&
                  kBabylonSensors[kBabylonCamSensorRearUW].idReg == 0x300bu &&
                  kBabylonSensors[kBabylonCamSensorRearUW].expectedId == 0x0d42u &&
                  kBabylonSensors[kBabylonCamSensorRearUW].lanes == 4u &&
                  kBabylonSensors[kBabylonCamSensorRearUW].isCphy == 0u, "RearUW OV13B10 metadata mismatch");
    static_assert(kBabylonSensors[kBabylonCamSensorRearTele32].i2cAddr7 == 0x2du &&
                  kBabylonSensors[kBabylonCamSensorRearTele32].idReg == 0x0000u &&
                  kBabylonSensors[kBabylonCamSensorRearTele32].expectedId == 0x30b1u, "RearTele32 S5K3K1 metadata mismatch");
    static_assert(kBabylonSensors[kBabylonCamSensorRearTele5x].i2cAddr7 == 0x2du &&
                  kBabylonSensors[kBabylonCamSensorRearTele5x].idReg == 0x0000u &&
                  kBabylonSensors[kBabylonCamSensorRearTele5x].expectedId == 0x30b1u &&
                  kBabylonSensors[kBabylonCamSensorRearTele5x].lanes == 2u, "RearTele5x S5K3K1 metadata mismatch");

    // Verify CCI write encoding & read FIFO unpacking.
    uint32_t words[kCciMaxQueueWords]{};
    const uint8_t payload[4] = {0x30u, 0x0au, 0x12u, 0x34u};
    const unsigned nw = encodeCciWriteWords(0x10u, payload, 4u, words);
    assert(nw == 4u);
    assert(words[0] == ((0x10u << 4) | kCciCmdSetParam));
    assert((words[1] & 0xffu) == ((4u << 4) | kCciCmdWrite));
    assert(((words[1] >> 8) & 0xffu) == 0x30u);
    assert(((words[1] >> 16) & 0xffu) == 0x0au);
    assert(((words[1] >> 24) & 0xffu) == 0x12u);
    assert((words[2] & 0xffu) == 0x34u);
    assert(words[3] == (kCciCmdReport | kCciReportIrq));

    // Leading address byte 0x21 skipped, bytes [0x56, 0x32] unpacked.
    const uint32_t fifo[1] = {0x00325621u};
    uint8_t out[2]{};
    assert(unpackCciReadFifo(fifo, 1u, out, 2u));
    assert(out[0] == 0x56u && out[1] == 0x32u);
}

void testCciMasterTransactionsAndRecovery() {
    for (unsigned m = 0u; m < 2u; ++m) {
        MockCciHw hw;
        hw.master = m;
        hw.slaveAddr7 = 0x1au;
        hw.sensorRegs[0x0016u] = 0x08u; // e.g. IMX800 ID hi
        hw.sensorRegs[0x0017u] = 0x00u; // ID lo

        CciIo io = {
            &hw,
            [](void *c, uint32_t o) { return static_cast<MockCciHw *>(c)->rd32(o); },
            [](void *c, uint32_t o, uint32_t v) { static_cast<MockCciHw *>(c)->wr32(o, v); },
            [](void *, uint32_t) {},
        };
        CciController cci{};
        cci.resetState(io, m);
        assert(cci.init(kBabylonCciFast400k) == CciStatus::Ok);
        assert(cci.ready && cci.hwVersion == 0x10080000u);
        assert(hw.sclCtl == ((0x26u << 16) | 0x38u));
        assert(hw.sdaCtl2 == 0x3eu);

        // Read 16-bit big-endian Chip ID.
        uint16_t chipId = 0u;
        assert(cci.readReg16BE(0x1au, 0x0016u, &chipId) == CciStatus::Ok);
        assert(chipId == 0x0800u);

        // Write register + read back.
        const uint8_t wrSeq[3] = {0x01u, 0x00u, 0x01u};
        assert(cci.writeBytes(0x1au, wrSeq, 3u) == CciStatus::Ok);
        uint8_t rb = 0u;
        assert(cci.readReg(0x1au, 0x0100u, 2u, &rb, 1u) == CciStatus::Ok && rb == 0x01u);

        // NACK triggers halt + master reset recovery cleanly.
        const uint32_t resetsBefore = hw.resets;
        assert(cci.readReg16BE(0x36u, 0x0016u, &chipId) == CciStatus::Nack);
        assert(hw.halts >= 1u && hw.resets == resetsBefore + 1u && cci.errors == 1u);

        // Timeout also triggers recovery and returns CciStatus::Timeout.
        hw.forceTimeout = true;
        assert(cci.readReg16BE(0x1au, 0x0016u, &chipId) == CciStatus::Timeout);
        assert(cci.resets == 2u && cci.errors == 2u);
        hw.forceTimeout = false;

        // Bus remains usable after recovery.
        assert(cci.readReg16BE(0x1au, 0x0016u, &chipId) == CciStatus::Ok && chipId == 0x0800u);
    }
}

void testL1SurveyNoCGatingSafety() {
    struct MockL1 {
        bool titanOn = false;
        uint32_t cciCbcr[3] = {kCbcrClkOffBit, kCbcrClkOffBit, kCbcrClkOffBit};
        uint32_t ifeAhb = kCbcrClkOffBit;
        uint32_t ifeCsid = kCbcrClkOffBit;
        uint32_t cciReads = 0u;
        uint32_t csidReads = 0u;
    } m;

    L1SurveyIo io = {
        &m,
        [](void *, uint32_t) { return 0x80000000u; },
        [](void *c, uint32_t off) -> uint32_t {
            auto *s = static_cast<MockL1 *>(c);
            if (off == kCamCcTitanTopGdscr) return s->titanOn ? kGdscrPwrOnBit : 0u;
            if (off == kCamCcCci0Cbcr) return s->cciCbcr[0];
            if (off == kCamCcCci1Cbcr) return s->cciCbcr[1];
            if (off == kCamCcCci2Cbcr) return s->cciCbcr[2];
            if (off == kCamCcIfeLiteAhbCbcr) return s->ifeAhb;
            if (off == kCamCcIfeLiteCsidCbcr) return s->ifeCsid;
            return kCbcrClkOffBit;
        },
        [](void *c, unsigned idx, uint32_t) -> uint32_t {
            ++static_cast<MockL1 *>(c)->cciReads;
            return 0x10080000u + idx;
        },
        [](void *c, unsigned idx, uint32_t) -> uint32_t {
            ++static_cast<MockL1 *>(c)->csidReads;
            return 0x68000000u + idx;
        },
        [](void *, uint32_t off) -> uint32_t {
            if (off == kSmmuIdr0Off) return 64u;
            if (off == kSmmuSmrBaseOff + 7u * 4u) return (1u << 31) | (uint32_t(kCamSmmuSidMask) << 16) | kCamSmmuSid;
            return 0u;
        },
    };

    // 1. When titan_top is OFF, L1 MUST NOT touch CCI or CSID-lite MMIO (prevents SM8550 NoC hang).
    L1SurveyReport rep{};
    runL1Survey(io, rep);
    assert(rep.titanTopOn == 0u && rep.cciClockedMask == 0u && rep.csidClockedMask == 0u);
    assert(m.cciReads == 0u && m.csidReads == 0u);
    assert(rep.smmuCamSmrCount == 1u && rep.smmuFirstSmrIdx == 7u);

    // 2. When titan_top is ON and only CCI0 + CCI2 + IFE-lite are un-gated, CCI1 is still skipped.
    m.titanOn = true;
    m.cciCbcr[0] = 0x1u;
    m.cciCbcr[1] = kCbcrClkOffBit;
    m.cciCbcr[2] = 0x1u;
    m.ifeAhb = 0x1u;
    m.ifeCsid = 0x1u;
    runL1Survey(io, rep);
    assert(rep.titanTopOn == 1u && rep.cciClockedMask == 0x5u && rep.csidClockedMask == 0x3u);
    assert(m.cciReads == 2u && m.csidReads == 2u);
    assert(rep.cciHwVersion[0] == 0x10080000u && rep.cciHwVersion[1] == 0u && rep.cciHwVersion[2] == 0x10080002u);
    assert(rep.csidLiteVersion[0] == 0x68000000u && rep.csidLiteVersion[1] == 0x68000001u);
}

void testL2ProbeLifecycleAndTeardown() {
    struct PwrTrace {
        int railsOn = 0, railsOff = 0, mclkOn = 0, mclkOff = 0;
        bool resetState = true;
    } tr;

    MockCciHw hw;
    hw.master = 0u;
    hw.slaveAddr7 = 0x10u; // Real RearMain IMX800 7-bit addr
    hw.sensorRegs[0x0016u] = 0x08u;
    hw.sensorRegs[0x0017u] = 0x00u; // Real IMX800 Chip ID = 0x08xx (high byte 0x08)

    CciIo cciIo = {
        &hw,
        [](void *c, uint32_t o) { return static_cast<MockCciHw *>(c)->rd32(o); },
        [](void *c, uint32_t o, uint32_t v) { static_cast<MockCciHw *>(c)->wr32(o, v); },
        [](void *, uint32_t) {},
    };
    L2PowerHooks pwr = {
        &tr,
        [](void *c, const SensorHwSpec &) { ++static_cast<PwrTrace *>(c)->railsOn; return true; },
        [](void *c, const SensorHwSpec &) { ++static_cast<PwrTrace *>(c)->railsOff; },
        [](void *c, const SensorHwSpec &) { ++static_cast<PwrTrace *>(c)->mclkOn; return true; },
        [](void *c, const SensorHwSpec &) { ++static_cast<PwrTrace *>(c)->mclkOff; },
        [](void *c, const SensorHwSpec &, bool high) { static_cast<PwrTrace *>(c)->resetState = high; },
        [](void *, uint32_t) {},
    };

    CciController cci{};
    cci.resetState(cciIo, 0u);
    const SensorHwSpec &rear = kBabylonSensors[kBabylonCamSensorRearMain];

    // Default HyperOS metadata (no manual override) reads IMX800 Chip ID 0x0800 and guarantees symmetric power-down!
    auto r1 = probeSensorIdL2(rear, 0u, 0u, pwr, cci);
    assert(r1.stepFailed == 0u && r1.chipId == 0x0800u && r1.probedAddr7 == 0x10u);
    assert(tr.railsOn == 1 && tr.railsOff == 1 && tr.mclkOn == 1 && tr.mclkOff == 1 && !tr.resetState);

    // Chip ID mismatch is caught at step 6 and still tears down cleanly.
    hw.sensorRegs[0x0016u] = 0x99u;
    auto rBadId = probeSensorIdL2(rear, 0u, 0u, pwr, cci);
    assert(rBadId.stepFailed == 6u && rBadId.chipId == 0x9900u);
    assert(tr.railsOn == 2 && tr.railsOff == 2 && tr.mclkOn == 2 && tr.mclkOff == 2 && !tr.resetState);
    hw.sensorRegs[0x0016u] = 0x08u;

    // NACK still tears down cleanly.
    auto r2 = probeSensorIdL2(rear, 0x20u, 0x0016u, pwr, cci);
    assert(r2.stepFailed == 5u && r2.cciStatus == CciStatus::Nack);
    assert(tr.railsOn == 3 && tr.railsOff == 3 && tr.mclkOn == 3 && tr.mclkOff == 3 && !tr.resetState);

    // Program real OV20B (FrontInner + FrontOuter) / IMX800 / OV13B10 init + mode + streamOn/Off register tables through MockCciHw!
    for (uint32_t sId : {uint32_t(kBabylonCamSensorFrontInner), uint32_t(kBabylonCamSensorFrontOuter), uint32_t(kBabylonCamSensorRearMain), uint32_t(kBabylonCamSensorRearUW)}) {
        const SensorHwSpec &sp = kBabylonSensors[sId];
        const SensorModeProfile *prof = defaultModeProfileForSensor(sId);
        assert(prof != nullptr && prof->initCount >= 100u && prof->modeCount >= 50u);
        L3ReceiverPlan l3{};
        assert(planL3ReceiverPipeline(sId, 3u, l3));
        assert(l3.csiphyIndex == sp.csiphyIndex && l3.lanes == sp.lanes && l3.isCphy == sp.isCphy);

        MockCciHw shw;
        shw.master = sp.cciMaster;
        shw.slaveAddr7 = sp.i2cAddr7;
        CciIo sio = {
            &shw,
            [](void *c, uint32_t o) { return static_cast<MockCciHw *>(c)->rd32(o); },
            [](void *c, uint32_t o, uint32_t v) { static_cast<MockCciHw *>(c)->wr32(o, v); },
            [](void *, uint32_t) {},
        };
        CciController scci{};
        scci.resetState(sio, sp.cciMaster);
        assert(scci.init(kBabylonCciFast400k) == CciStatus::Ok);
        assert(writeSensorRegTable(scci, sp.i2cAddr7, prof->initSeq, prof->initCount, nullptr, nullptr) == CciStatus::Ok);
        assert(writeSensorRegTable(scci, sp.i2cAddr7, prof->modeSeq, prof->modeCount, nullptr, nullptr) == CciStatus::Ok);
        assert(writeSensorRegTable(scci, sp.i2cAddr7, prof->streamOnSeq, prof->streamOnCount, nullptr, nullptr) == CciStatus::Ok);
        assert(shw.sensorRegs[0x0100u] == 0x01u);
        assert(writeSensorRegTable(scci, sp.i2cAddr7, prof->streamOffSeq, prof->streamOffCount, nullptr, nullptr) == CciStatus::Ok);
        assert(shw.sensorRegs[0x0100u] == 0x00u);
    }
}

void testL3DmaPlanAndL4PureIntegerIsp() {
    // 1. L3 DMA plan for 4080x3072 RAW10 (3 slots, 16-byte stride, >=256 KiB guard, 2 MiB aligned).
    DmaRingPlan plan{};
    assert(planRaw10DmaRing(4080u, 3072u, 3u, plan));
    assert(plan.rawStride == 5104u && plan.slotAllocBytes == 16u * 1024u * 1024u);
    assert(plan.iovaBase == kCamSmmuIovaBase && plan.iovaTotalBytes == 48u * 1024u * 1024u);
    assert(!planRaw10DmaRing(4081u, 3072u, 3u, plan)); // non-multiple of 4 rejected

    // 2. Pack synthetic 16x16 RGGB RAW10 frame (R=700, G=500, B=300 above blackLevel=64).
    const uint32_t rawW = 16u, rawH = 16u, rawStride = 20u;
    std::vector<uint8_t> raw(rawStride * rawH, 0u);
    auto setRaw10 = [&](uint32_t x, uint32_t y, uint16_t v) {
        uint8_t *row = raw.data() + y * rawStride;
        const uint32_t grp = (x >> 2) * 5u;
        const uint32_t sub = x & 3u;
        row[grp + sub] = uint8_t(v >> 2);
        row[grp + 4u] = uint8_t((row[grp + 4u] & ~(3u << (sub * 2u))) | ((v & 3u) << (sub * 2u)));
    };
    for (uint32_t y = 0u; y < rawH; ++y) {
        for (uint32_t x = 0u; x < rawW; ++x) {
            const uint16_t val = ((y & 1u) == 0u) ? (((x & 1u) == 0u) ? 764u : 564u)
                                                  : (((x & 1u) == 0u) ? 564u : 364u);
            setRaw10(x, y, val);
        }
    }
    assert(unpackRaw10Pixel(raw.data(), 0u) == 764u);
    assert(unpackRaw10Pixel(raw.data(), 1u) == 564u);

    const IspParams p = {BayerOrder::RGGB, 64u, 1024u, 1024u, 1024u};
    std::vector<uint8_t> bgra(64u * 8u, 0u);
    uint32_t lumaBgra = 0u;
    assert(ispRaw10HalfToOutput(raw.data(), raw.size(), rawW, rawH, rawStride, p,
                                kBabylonCamPixFmtBGRA, bgra.data(), bgra.size(), &lumaBgra));
    // Expect R > G > B and alpha == 255 in BGRA output.
    assert(bgra[2] > bgra[1] && bgra[1] > bgra[0] && bgra[3] == 255u);
    assert(lumaBgra > 100u && lumaBgra < 230u);

    std::vector<uint8_t> nv12(64u * 12u, 0u);
    uint32_t lumaNv12 = 0u;
    assert(ispRaw10HalfToOutput(raw.data(), raw.size(), rawW, rawH, rawStride, p,
                                kBabylonCamPixFmtNV12, nv12.data(), nv12.size(), &lumaNv12));
    assert(lumaNv12 == lumaBgra);
    assert(nv12[0] >= 16u && nv12[0] <= 235u);
    // Warm reddish scene -> Cr > 128 > Cb in BT.709 UV plane.
    const uint8_t cb = nv12[64u * 8u + 0u];
    const uint8_t cr = nv12[64u * 8u + 1u];
    assert(cr > 128u && cb < 128u);

    // Reject truncated input before writing output.
    assert(!ispRaw10HalfToOutput(raw.data(), raw.size() - 1u, rawW, rawH, rawStride, p,
                                 kBabylonCamPixFmtNV12, nv12.data(), nv12.size(), nullptr));
}

void testSharedRingSpscAndTestPattern() {
    // Validate stream config bounds.
    BabylonCamStreamConfig cfg{};
    cfg.version = BABYLON_CAM_ABI_VERSION;
    cfg.sensorId = kBabylonCamSensorFrontInner;
    cfg.pixelFormat = kBabylonCamPixFmtNV12;
    cfg.width = 1280u;
    cfg.height = 720u;
    cfg.fps = 30u;
    cfg.flags = kBabylonCamStreamFlagAllowTestPattern;
    assert(babylon_cam_validate_stream_config(&cfg) == 1);

    BabylonCamStreamConfig bad = cfg;
    bad.width = 1281u; // odd width rejected
    assert(babylon_cam_validate_stream_config(&bad) == 0);
    bad = cfg;
    bad.fps = 10u; // < 15 fps rejected
    assert(babylon_cam_validate_stream_config(&bad) == 0);

    // Allocate compact in-memory ring header + 3 test-frame slots (using small 640x480 test frame in real ABI header).
    BabylonCamRingHeader hdr{};
    babylon_cam_ring_init(&hdr, kBabylonCamLevelOff);
    assert(hdr.magic == BABYLON_CAM_RING_MAGIC && hdr.slotCount == BABYLON_CAM_RING_SLOTS);

    uint32_t slotIdx = 99u;
    BabylonCamSlotMeta meta{};
    assert(babylon_cam_ring_peek_latest(&hdr, 0u, &slotIdx, &meta) == 0); // empty ring

    // Produce 1 frame (640x480 NV12 test pattern) and verify lock-free SPSC consumer round-trip.
    uint32_t stride = 0u, uvOff = 0u, uvStride = 0u, payBytes = 0u;
    assert(babylon_cam_compute_layout(kBabylonCamPixFmtNV12, 640u, 480u, &stride, &uvOff, &uvStride, &payBytes) == 1);
    std::vector<uint8_t> frameBuf(payBytes, 0u);
    assert(renderTestPatternFrame(kBabylonCamPixFmtNV12, 640u, 480u, kBabylonCamSensorFrontInner, 1u,
                                  frameBuf.data(), frameBuf.size()));

    uint64_t seq = 0u;
    const uint32_t wSlot = babylon_cam_ring_begin_write(&hdr, &seq);
    assert(seq == 1u && wSlot == 0u);
    hdr.slots[wSlot].sequence = seq;
    hdr.slots[wSlot].timestampNs = 123456789ull;
    hdr.slots[wSlot].sensorId = kBabylonCamSensorFrontInner;
    hdr.slots[wSlot].pixelFormat = kBabylonCamPixFmtNV12;
    hdr.slots[wSlot].width = 640u;
    hdr.slots[wSlot].height = 480u;
    hdr.slots[wSlot].stride = stride;
    hdr.slots[wSlot].uvOffset = uvOff;
    hdr.slots[wSlot].uvStride = uvStride;
    hdr.slots[wSlot].payloadBytes = payBytes;
    hdr.slots[wSlot].flags = kBabylonCamFrameFlagValid | kBabylonCamFrameFlagTestPattern;
    babylon_cam_ring_commit_write(&hdr, seq);

    assert(babylon_cam_ring_peek_latest(&hdr, 0u, &slotIdx, &meta) == 1);
    assert(slotIdx == 0u && meta.sequence == 1u && meta.payloadBytes == payBytes);
    assert(babylon_cam_ring_verify_and_ack(&hdr, meta.sequence) == 1);
    assert(hdr.readSeq == 1u);
    assert(babylon_cam_ring_peek_latest(&hdr, 1u, &slotIdx, &meta) == 0); // already consumed

    // Simulate producer lapping consumer by 4 frames -> verify_and_ack detects overwrite cleanly!
    uint64_t staleSeq = 2u;
    for (int i = 0; i < 4; ++i) {
        uint64_t s = 0u;
        const uint32_t ws = babylon_cam_ring_begin_write(&hdr, &s);
        hdr.slots[ws].sequence = s;
        hdr.slots[ws].payloadBytes = payBytes;
        hdr.slots[ws].flags = kBabylonCamFrameFlagValid;
        babylon_cam_ring_commit_write(&hdr, s);
    }
    assert(hdr.droppedFrames >= 1u);
    assert(babylon_cam_ring_verify_and_ack(&hdr, staleSeq) == 0); // lapped (writeSeq=5 >= 2+3)
    assert(hdr.consumerDrops == 1u);
    assert(babylon_cam_ring_peek_latest(&hdr, 1u, &slotIdx, &meta) == 1 && meta.sequence == 5u);
    assert(babylon_cam_ring_verify_and_ack(&hdr, meta.sequence) == 1 && hdr.readSeq == 5u);
}

void testSm8550CamCcEnableTeardownAndTimeout() {
    struct MockCcHw {
        std::map<uint32_t, uint32_t> gcc;
        std::map<uint32_t, uint32_t> cc;
        bool failTitanGdsc = false;
        bool failCciCbcr = false;

        uint32_t rdGcc(uint32_t off) {
            auto it = gcc.find(off);
            return it != gcc.end() ? it->second : kCbcrClkOffBit;
        }
        void wrGcc(uint32_t off, uint32_t v) {
            if (v & kCbcrEnableBit) v &= ~kCbcrClkOffBit;
            else                    v |= kCbcrClkOffBit;
            gcc[off] = v;
        }
        uint32_t rdCc(uint32_t off) {
            if (off == kCamCcTitanTopGdscr + kGdscCfgOff) {
                if (failTitanGdsc) return 0u;
                const bool collapsed = (cc[kCamCcTitanTopGdscr] & kGdscSwCollapse) != 0u;
                return collapsed ? kGdscPowerDownComplete : kGdscPowerUpComplete;
            }
            auto it = cc.find(off);
            return it != cc.end() ? it->second : kCbcrClkOffBit;
        }
        void wrCc(uint32_t off, uint32_t v) {
            if (off == kCamCcSlowAhbRcg || off == kCamCcFastAhbRcg || off == kCamCcCamnocAxiRcg ||
                off == kCamCcCciRcg[0] || off == kCamCcCciRcg[1] || off == kCamCcCciRcg[2] ||
                off == kCamCcMclkRcg[0] || off == kCamCcMclkRcg[1] || off == kCamCcMclkRcg[2] ||
                off == kCamCcMclkRcg[3] || off == kCamCcMclkRcg[4] || off == kCamCcMclkRcg[5]) {
                v &= ~kRcgCmdUpdate;
                if (v & kRcgCmdRootEn) v &= ~kRcgCmdRootOff;
                else                   v |= kRcgCmdRootOff;
                cc[off] = v;
                return;
            }
            if (off == kCamCcTitanTopGdscr) {
                cc[off] = v;
                return;
            }
            if (failCciCbcr && (off == kCamCcCciCbcr[0] || off == kCamCcCciCbcr[1] || off == kCamCcCciCbcr[2])) {
                cc[off] = v | kCbcrClkOffBit;
                return;
            }
            if (v & kCbcrEnableBit) v &= ~kCbcrClkOffBit;
            else                    v |= kCbcrClkOffBit;
            cc[off] = v;
        }
    } hw;
    hw.cc[kCamCcTitanTopGdscr] = kGdscSwCollapse;

    CamCcIo io = {
        &hw,
        [](void *c, uint32_t o) { return static_cast<MockCcHw *>(c)->rdGcc(o); },
        [](void *c, uint32_t o, uint32_t v) { static_cast<MockCcHw *>(c)->wrGcc(o, v); },
        [](void *c, uint32_t o) { return static_cast<MockCcHw *>(c)->rdCc(o); },
        [](void *c, uint32_t o, uint32_t v) { static_cast<MockCcHw *>(c)->wrCc(o, v); },
        [](void *, uint32_t) {},
    };

    // 1. GDSC timeout must abort cleanly and re-assert SW_COLLAPSE before touching CCI!
    hw.failTitanGdsc = true;
    CamCcState st{};
    assert(!camCcEnableTitanTop(io, st));
    assert(st.failedStep == kCamCcStepTitanGdsc && st.titanTopOn == 0u);
    assert((hw.cc[kCamCcTitanTopGdscr] & kGdscSwCollapse) != 0u);
    assert(!camCcEnableCci(io, st, 0u));
    hw.failTitanGdsc = false;

    // 2. Full clean power-up -> CCI0 + MCLK1 -> symmetric teardown.
    assert(camCcEnableTitanTop(io, st));
    assert(st.gccEnabled == 1u && st.titanTopOn == 1u && st.ahbEnabled == 1u && st.failedStep == kCamCcStepOk);
    assert((hw.gcc[kGccCameraAhbCbcr] & kCbcrEnableBit) != 0u);
    assert((hw.gcc[kGccCameraXoCbcr] & kCbcrEnableBit) != 0u);
    assert((hw.cc[kCamCcGdscClkCbcr] & kCbcrEnableBit) != 0u);
    assert((hw.cc[kCamCcSleepClkCbcr] & kCbcrEnableBit) != 0u);
    assert((hw.cc[kCamCcTitanTopGdscr] & kGdscRetainFfEnable) != 0u);
    assert((hw.cc[kCamCcTitanTopGdscr] & kGdscSwCollapse) == 0u);

    assert(camCcEnableCci(io, st, 0u) && (st.cciEnabledMask == 0x1u));
    assert((hw.cc[kCamCcCciRcg[0] + kRcgCfgOff] & kRcgCfgMask) == kRcgCfgBiTcxo19p2);
    assert(camCcEnableMclk(io, st, 1u) && (st.mclkEnabledMask == (1u << 1)));
    assert((hw.cc[kCamCcMclkRcg[1] + kRcgCfgOff] & kRcgCfgMask) == kRcgCfgBiTcxo19p2);

    camCcDisableTitanTop(io, st);
    assert(st.mclkEnabledMask == 0u && st.cciEnabledMask == 0u && st.ahbEnabled == 0u && st.titanTopOn == 0u);
    assert((hw.cc[kCamCcTitanTopGdscr] & kGdscSwCollapse) != 0u);
    assert((hw.cc[kCamCcCciCbcr[0]] & kCbcrEnableBit) == 0u);
    assert((hw.cc[kCamCcMclkCbcr[1]] & kCbcrEnableBit) == 0u);
}

void testSensorPowerPlansSharedRailSafetyAndTlmm() {
    struct MockRailHw {
        struct VrmEvent { std::string name; uint16_t mv; uint8_t mode; bool enable; };
        std::vector<VrmEvent> events;
        std::map<uint32_t, uint32_t> tlmm;
        std::string failVrmOn;

        bool vrmSet(const char *name, uint16_t mv, uint8_t mode, bool enable) {
            if (enable && !failVrmOn.empty() && failVrmOn == name) return false;
            events.push_back({name, mv, mode, enable});
            return true;
        }
        uint32_t rdTlmm(uint32_t off) {
            auto it = tlmm.find(off);
            return it != tlmm.end() ? it->second : 0x55u;
        }
        void wrTlmm(uint32_t off, uint32_t v) { tlmm[off] = v; }
    } hw;

    SensorRailIo io = {
        &hw,
        [](void *c, const char *n, uint16_t mv, uint8_t m, bool en) {
            return static_cast<MockRailHw *>(c)->vrmSet(n, mv, m, en);
        },
        [](void *c, uint32_t o) { return static_cast<MockRailHw *>(c)->rdTlmm(o); },
        [](void *c, uint32_t o, uint32_t v) { static_cast<MockRailHw *>(c)->wrTlmm(o, v); },
        [](void *, uint32_t) {},
    };

    // 1. FrontInner (OV20B): smpg4 MUST be voted ON with mode=0 and NEVER disabled on teardown!
    {
        hw.events.clear();
        hw.tlmm.clear();
        SensorRailState st{};
        // Simulate SM8550 hardware RO EGPIO_PRESENT (bit 11) on FrontInner CAM_RESET5 GPIO42 (`qcom,apps`)
        hw.tlmm[42u * kTlmmGpioStride] = 0x55u | kTlmmEgpioPresentBit;
        const SensorHwSpec &fi = kBabylonSensors[kBabylonCamSensorFrontInner];
        configureCciPins(io, st, fi);
        assert(hw.tlmm[112u * kTlmmGpioStride] == tlmmPinCfg(1u, 2u, kTlmmPullUp, false));
        assert(hw.tlmm[113u * kTlmmGpioStride] == tlmmPinCfg(1u, 2u, kTlmmPullUp, false));
        setSensorResetPin(io, st, fi, false);
        assert((hw.tlmm[42u * kTlmmGpioStride] & kTlmmEgpioEnableBit) != 0u); // EGPIO_ENABLE routed to APPS TLMM!
        assert((hw.tlmm[42u * kTlmmGpioStride] & kTlmmOeBit) != 0u);
        assert(hw.tlmm[42u * kTlmmGpioStride + kTlmmGpioInOutOff] == 0u);
        // Keep RO bit 11 set in mock (as real silicon does) and verify reset-high also asserts EGPIO_ENABLE
        hw.tlmm[42u * kTlmmGpioStride] |= kTlmmEgpioPresentBit;
        setSensorResetPin(io, st, fi, true);
        assert((hw.tlmm[42u * kTlmmGpioStride] & kTlmmEgpioEnableBit) != 0u);
        assert(hw.tlmm[42u * kTlmmGpioStride + kTlmmGpioInOutOff] == kTlmmOutHigh);
        assert(powerUpSensorRails(io, st, fi));
        assert(hw.events.size() == 3u);
        assert(hw.events[0].name == "bobb1" && hw.events[0].mv == 3300u && hw.events[0].mode == 0u && hw.events[0].enable);
        assert(hw.events[1].name == "smpg4" && hw.events[1].mv == 1360u && hw.events[1].mode == 0u && hw.events[1].enable);
        assert(hw.events[2].name == "ldon5" && hw.events[2].mv == 1800u && hw.events[2].mode == 7u && hw.events[2].enable);
        for (uint8_t g : {uint8_t(180u), uint8_t(97u), uint8_t(91u)}) {
            assert((hw.tlmm[uint32_t(g) * kTlmmGpioStride] & kTlmmOeBit) != 0u);
            assert((hw.tlmm[uint32_t(g) * kTlmmGpioStride] & kTlmmEgpioEnableBit) == 0u); // non-eGPIO pin untouched
            assert(hw.tlmm[uint32_t(g) * kTlmmGpioStride + kTlmmGpioInOutOff] == kTlmmOutHigh);
        }
        configureMclkPin(io, st, fi, true);
        assert(hw.tlmm[105u * kTlmmGpioStride] == tlmmPinCfg(1u, 4u, kTlmmPullNone, false));

        configureMclkPin(io, st, fi, false);
        powerDownSensorRails(io, st);
        restoreCciPins(io, st);
        // CRITICAL: neither smpg4 (UFS/Wi-Fi) nor bobb1 (wcd938x mic bias) may EVER be disabled!
        assert(hw.events.size() == 4u);
        assert(hw.events[3].name == "ldon5" && !hw.events[3].enable);
        for (const auto &ev : hw.events) {
            if (ev.name == "smpg4" || ev.name == "bobb1") assert(ev.enable);
        }
        assert(hw.tlmm[112u * kTlmmGpioStride] == 0x55u);
        assert(hw.tlmm[105u * kTlmmGpioStride] == 0x55u);
        assert(hw.tlmm[180u * kTlmmGpioStride] == 0x55u);
        assert(hw.tlmm[42u * kTlmmGpioStride] == (0x55u | kTlmmEgpioPresentBit));
    }

    // 2. RearUW (OV13B10): includes bobb1 (shared) + bobb2 + ldon1 + ldon5; mid-sequence failure rolls back only non-shared rails!
    {
        hw.events.clear();
        hw.failVrmOn = "ldon5";
        SensorRailState st{};
        const SensorHwSpec &uw = kBabylonSensors[kBabylonCamSensorRearUW];
        assert(!powerUpSensorRails(io, st, uw));
        assert(hw.events.size() == 5u);
        assert(hw.events[0].name == "bobb1" && hw.events[0].mv == 3300u && hw.events[0].mode == 0u && hw.events[0].enable);
        assert(hw.events[1].name == "bobb2" && hw.events[1].mv == 3296u && hw.events[1].mode == 0u && hw.events[1].enable);
        assert(hw.events[2].name == "ldon1" && hw.events[2].enable);
        assert(hw.events[3].name == "ldon1" && !hw.events[3].enable);
        assert(hw.events[4].name == "bobb2" && !hw.events[4].enable);
        for (const auto &ev : hw.events) {
            if (ev.name == "bobb1") assert(ev.enable); // NEVER disable shared bobb1!
        }
        assert(st.vrmOnMask == 0u && st.gpioOnMask == 0u);
        hw.failVrmOn.clear();
    }

    // 3. FrontOuter (OV20B, CCI1 M1 = AON eGPIO 208/209, RST4=eGPIO 120, MCLK4=GPIO 104, GPIO 91=LOW, ldom3=2800mV, ldom1=1200mV).
    assert(getCciPins(1u, 1u).supported == 1u && getCciPins(1u, 1u).sdaGpio == 208u &&
           getCciPins(1u, 1u).sclGpio == 209u && getCciPins(1u, 1u).func == 1u);
    assert(getCciPins(0u, 1u).supported == 1u && getCciPins(0u, 1u).sdaGpio == 112u && getCciPins(0u, 1u).sclGpio == 113u);
    assert(getCciPins(1u, 0u).supported == 1u && getCciPins(1u, 0u).sdaGpio == 114u && getCciPins(1u, 0u).sclGpio == 115u);
    {
        hw.events.clear();
        hw.tlmm.clear();
        SensorRailState st{};
        // Simulate hardware RO EGPIO_PRESENT (bit 11) on AON CCI1 M1 (208/209) and RST4 (120)
        hw.tlmm[208u * kTlmmGpioStride] = 0x55u | kTlmmEgpioPresentBit;
        hw.tlmm[209u * kTlmmGpioStride] = 0x55u | kTlmmEgpioPresentBit;
        hw.tlmm[120u * kTlmmGpioStride] = 0x55u | kTlmmEgpioPresentBit;
        const SensorHwSpec &fo = kBabylonSensors[kBabylonCamSensorFrontOuter];
        configureCciPins(io, st, fo);
        assert((hw.tlmm[208u * kTlmmGpioStride] & kTlmmEgpioEnableBit) != 0u);
        assert((hw.tlmm[209u * kTlmmGpioStride] & kTlmmEgpioEnableBit) != 0u);
        setSensorResetPin(io, st, fo, true);
        assert((hw.tlmm[120u * kTlmmGpioStride] & kTlmmEgpioEnableBit) != 0u);
        assert(hw.tlmm[120u * kTlmmGpioStride + kTlmmGpioInOutOff] == kTlmmOutHigh);
        assert(powerUpSensorRails(io, st, fo));
        assert(hw.events.size() == 5u);
        assert(hw.events[0].name == "bobb1" && hw.events[0].enable);
        assert(hw.events[1].name == "smpg4" && hw.events[1].enable);
        assert(hw.events[2].name == "ldon5" && hw.events[2].mv == 1800u && hw.events[2].enable);
        assert(hw.events[3].name == "ldom3" && hw.events[3].mv == 2800u && hw.events[3].enable);
        assert(hw.events[4].name == "ldom1" && hw.events[4].mv == 1200u && hw.events[4].enable);
        // MIPI switch GPIO 91 MUST be driven LOW for FrontOuter!
        assert((hw.tlmm[91u * kTlmmGpioStride] & kTlmmOeBit) != 0u);
        assert(hw.tlmm[91u * kTlmmGpioStride + kTlmmGpioInOutOff] == 0u);
        configureMclkPin(io, st, fo, true);
        assert(hw.tlmm[104u * kTlmmGpioStride] == tlmmPinCfg(1u, 4u, kTlmmPullNone, false));

        configureMclkPin(io, st, fo, false);
        powerDownSensorRails(io, st);
        restoreCciPins(io, st);
        // Teardown turns off ONLY ldom1, ldom3, ldon5 — NEVER shared bobb1 or smpg4!
        assert(hw.events.size() == 8u);
        assert(hw.events[5].name == "ldom1" && !hw.events[5].enable);
        assert(hw.events[6].name == "ldom3" && !hw.events[6].enable);
        assert(hw.events[7].name == "ldon5" && !hw.events[7].enable);
        for (const auto &ev : hw.events) {
            if (ev.name == "smpg4" || ev.name == "bobb1") assert(ev.enable);
        }
    }
}

void testIdMaskAndTcxo100kTiming() {
    MockCciHw hw;
    hw.master = 0u;
    hw.slaveAddr7 = 0x10u; // IMX800
    CciIo cciIo = {
        &hw,
        [](void *c, uint32_t o) { return static_cast<MockCciHw *>(c)->rd32(o); },
        [](void *c, uint32_t o, uint32_t v) { static_cast<MockCciHw *>(c)->wr32(o, v); },
        [](void *, uint32_t) {},
    };
    L2PowerHooks pwr = {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
    CciController cci{};
    cci.resetState(cciIo, 0u);
    const SensorHwSpec &imx = kBabylonSensors[kBabylonCamSensorRearMain];
    assert(imx.idMask == 0xff00u && imx.expectedId == 0x0800u && imx.resetDelayMs == 20u);

    hw.sensorRegs[0x0016u] = 0x08u;
    hw.sensorRegs[0x0017u] = 0x42u;
    auto r1 = probeSensorIdL2(imx, 0u, 0u, pwr, cci, kBabylonCciTcxo100k);
    assert(r1.stepFailed == 0u && r1.chipId == 0x0842u);
    assert(hw.sclCtl == ((uint32_t(kBabylonCciTcxo100k.thigh) << 16) | kBabylonCciTcxo100k.tlow));

    hw.sensorRegs[0x0016u] = 0x09u;
    auto r2 = probeSensorIdL2(imx, 0u, 0u, pwr, cci, kBabylonCciTcxo100k);
    assert(r2.stepFailed == 6u && r2.chipId == 0x0942u);

    hw.master = 1u;
    hw.slaveAddr7 = 0x36u;
    hw.sensorRegs[0x300bu] = 0x0du;
    hw.sensorRegs[0x300cu] = 0x42u;
    cci.resetState(cciIo, 1u);
    const SensorHwSpec &uw = kBabylonSensors[kBabylonCamSensorRearUW];
    assert(probeSensorIdL2(uw, 0u, 0u, pwr, cci, kBabylonCciTcxo100k).stepFailed == 0u);
    hw.sensorRegs[0x300bu] = 0x1du;
    assert(probeSensorIdL2(uw, 0u, 0u, pwr, cci, kBabylonCciTcxo100k).stepFailed == 6u);
}

void testPll0AndL3CaptureClocks() {
    struct MockL3Cc {
        std::map<uint32_t, uint32_t> gcc;
        std::map<uint32_t, uint32_t> cc;
        bool failPllLock = false;

        uint32_t rdGcc(uint32_t off) {
            auto it = gcc.find(off);
            return it != gcc.end() ? it->second : kCbcrClkOffBit;
        }
        void wrGcc(uint32_t off, uint32_t v) {
            gcc[off] = (v & kCbcrEnableBit) ? (v & ~kCbcrClkOffBit) : (v | kCbcrClkOffBit);
        }
        uint32_t rdCc(uint32_t off) {
            if (off == kCamCcTitanTopGdscr + kGdscCfgOff) {
                return (cc[kCamCcTitanTopGdscr] & kGdscSwCollapse) ? kGdscPowerDownComplete : kGdscPowerUpComplete;
            }
            if (off == kCamCcPll0Base + kPllModeOff) {
                uint32_t v = cc[off];
                if (!failPllLock && (cc[kCamCcPll0Base + kPllOpmodeOff] & 1u)) v |= kPllLockDetBit;
                return v;
            }
            if (off == kCamCcPll0Base + kPllUserCtlOff || off == kCamCcPll0Base + kPllOpmodeOff) {
                return cc[off];
            }
            auto it = cc.find(off);
            return it != cc.end() ? it->second : kCbcrClkOffBit;
        }
        void wrCc(uint32_t off, uint32_t v) {
            if (off == kCamCcSlowAhbRcg || off == kCamCcFastAhbRcg || off == kCamCcCamnocAxiRcg ||
                off == kCamCcCphyRxRcg || off == kCamCcIfeLiteRcg || off == kCamCcIfeLiteCsidRcg ||
                off == kCamCcCsi1TimerRcg || off == kCamCcCsi4TimerRcg) {
                v &= ~kRcgCmdUpdate;
                v = (v & kRcgCmdRootEn) ? (v & ~kRcgCmdRootOff) : (v | kRcgCmdRootOff);
                cc[off] = v;
                return;
            }
            if (off < 0x100u || off == kCamCcTitanTopGdscr ||
                off == kCamCcCamnocAxiRcg + 4u || off == kCamCcCphyRxRcg + 4u ||
                off == kCamCcIfeLiteRcg + 4u || off == kCamCcIfeLiteCsidRcg + 4u ||
                off == kCamCcCsi1TimerRcg + 4u || off == kCamCcCsi4TimerRcg + 4u ||
                off == kCamCcSlowAhbRcg + 4u || off == kCamCcFastAhbRcg + 4u) {
                cc[off] = v;
                return;
            }
            cc[off] = (v & kCbcrEnableBit) ? (v & ~kCbcrClkOffBit) : (v | kCbcrClkOffBit);
        }
    } hw;
    hw.cc[kCamCcTitanTopGdscr] = kGdscSwCollapse;

    CamCcIo io = {
        &hw,
        [](void *c, uint32_t o) { return static_cast<MockL3Cc *>(c)->rdGcc(o); },
        [](void *c, uint32_t o, uint32_t v) { static_cast<MockL3Cc *>(c)->wrGcc(o, v); },
        [](void *c, uint32_t o) { return static_cast<MockL3Cc *>(c)->rdCc(o); },
        [](void *c, uint32_t o, uint32_t v) { static_cast<MockL3Cc *>(c)->wrCc(o, v); },
        [](void *, uint32_t) {},
    };

    CamCcState st{};
    assert(camCcEnableTitanTop(io, st));

    // PLL0 lock failure aborts cleanly without leaving PLL0 running.
    hw.failPllLock = true;
    assert(!camCcEnableL3CaptureClocks(io, st, 1u));
    assert(st.failedStep == kCamCcStepPll0Lock && st.pll0Enabled == 0u && st.l3ClocksEnabled == 0u);
    assert(hw.cc[kCamCcPll0Base + kPllOpmodeOff] == 0u);
    hw.failPllLock = false;

    // CSIPHY1 + IFE-lite0 + CSID-lite0 full 400 MHz clock enable & teardown.
    hw.cc[kCamCcPll0Base + kPllTestCtlOff] = 0xdeadbeefu;
    assert(camCcEnableL3CaptureClocks(io, st, 1u));
    assert(st.pll0Enabled == 1u && st.l3ClocksEnabled == 1u && st.l3CsiphyIdx == 1u);
    assert(hw.cc[kCamCcPll0Base + kPllTestCtlOff] == 0u);
    assert((hw.cc[kCamCcPll0Base + kPllModeOff] & kPllOutCtrlBit) != 0u);
    assert((hw.cc[kCamCcCsiphy1Cbcr] & kCbcrEnableBit) != 0u);
    assert((hw.cc[kCamCcCsi1TimerCbcr] & kCbcrEnableBit) != 0u);
    assert((hw.cc[kCamCcIfeLiteCbcr] & kCbcrEnableBit) != 0u);
    assert((hw.cc[kCamCcIfeLiteCsidCbcr] & kCbcrEnableBit) != 0u);
    assert((hw.cc[kCamCcCpasIfeLiteCbcr] & kCbcrEnableBit) != 0u);

    camCcDisableTitanTop(io, st);
    assert(st.l3ClocksEnabled == 0u && st.pll0Enabled == 0u && st.titanTopOn == 0u);
    assert((hw.cc[kCamCcCsiphy1Cbcr] & kCbcrEnableBit) == 0u);
    assert(hw.cc[kCamCcPll0Base + kPllOpmodeOff] == 0u);
}

void testCsiphyCsidVfeGen3Registers() {
    // 1. CSIPHY v2.1.2 4-lane D-PHY programming & settle_cnt injection
    std::map<uint32_t, uint32_t> phyRegs;
    MmIo32 phyIo = {
        &phyRegs,
        [](void *c, uint32_t o) { auto &m = *static_cast<std::map<uint32_t, uint32_t> *>(c); return m.count(o) ? m[o] : 0u; },
        [](void *c, uint32_t o, uint32_t v) { (*static_cast<std::map<uint32_t, uint32_t> *>(c))[o] = v; },
        [](void *, uint32_t) {},
    };
    csiphyEnableDphy4Lane(phyIo, 0x24u);
    assert(phyRegs[csiphyCmnCtrl(5u)] == 0xD5u);
    assert(phyRegs[csiphyCmnCtrl(6u)] == 0x01u);
    for (uint32_t r : {0x0E08u, 0x0008u, 0x0408u, 0x0808u, 0x0C08u}) {
        assert(phyRegs[r] == 0x24u); // settle_cnt injected into clock + 4 data lanes
    }
    csiphyDisable(phyIo);
    assert(phyRegs[csiphyCmnCtrl(5u)] == 0u && phyRegs[csiphyCmnCtrl(6u)] == 0u);

    // 2. CSID-lite0 Gen3 reset + RDI0 DT=0x2b + BUF_DONE poll/clear
    struct MockCsid {
        std::map<uint32_t, uint32_t> regs;
        uint32_t rd(uint32_t o) { return regs.count(o) ? regs[o] : 0u; }
        void wr(uint32_t o, uint32_t v) {
            regs[o] = v;
            if (o == kCsidRstCmd && (v & 1u)) regs[kCsidTopIrqStatus] |= 1u;
            if (o == kCsidTopIrqClear) regs[kCsidTopIrqStatus] &= ~v;
            if (o == kCsidBufDoneIrqClear) regs[kCsidBufDoneIrqStatus] &= ~v;
            if (o == kCsidRdi0IrqClear) regs[kCsidRdi0IrqStatus] &= ~v;
        }
    } csidHw;
    MmIo32 csidIo = {
        &csidHw,
        [](void *c, uint32_t o) { return static_cast<MockCsid *>(c)->rd(o); },
        [](void *c, uint32_t o, uint32_t v) { static_cast<MockCsid *>(c)->wr(o, v); },
        [](void *, uint32_t) {},
    };
    assert(csidLiteReset(csidIo));
    csidLiteStartRdi0(csidIo, 1u, 4u, kMipiDtRaw10);
    assert(((csidHw.regs[kCsidRxCfg0] >> 20) & 0xfu) == 2u); // csiphyIdx(1) + 1
    assert(((csidHw.regs[kCsidRdi0Cfg0] >> 16) & 0x3fu) == 0x2bu);
    assert(((csidHw.regs[kCsidRdi0Cfg0] >> 12) & 0xfu) == 0x0fu); // PAYLOAD_ONLY
    assert((csidHw.regs[kCsidRdi0Cfg0] & (1u << 31)) != 0u);
    assert(csidHw.regs[kCsidRdi0Ctrl] == 1u);
    csidLiteRegUpdateRdi0(csidIo);
    assert(csidHw.regs[kCsidRupAupCmd] == kCsidRupAupRdi0Bits);

    // Simulate SOF + BUF_DONE + 1500 RX packets
    csidHw.regs[kCsidBufDoneIrqStatus] = kCsidBufDoneRdi0Bit;
    csidHw.regs[kCsidRdi0IrqStatus] = kCsidRdi0SofBit;
    csidHw.regs[kCsidRxTotalPkts] = 1500u;
    const CsidPollEvent ev = csidLitePollEvents(csidIo);
    assert(ev.bufDone && ev.sof && ev.rxPkts == 1500u);
    assert(csidHw.regs[kCsidBufDoneIrqStatus] == 0u && csidHw.regs[kCsidRdi0IrqStatus] == 0u);
    csidLiteStopRdi0(csidIo);
    assert((csidHw.regs[kCsidRdi0Cfg0] & (1u << 31)) == 0u && csidHw.regs[kCsidRdi0Ctrl] == 0u);

    // 3. IFE-lite0 Gen3 / VFE_780 Write Master 0 (>> 8 address & increment shift!)
    std::map<uint32_t, uint32_t> vfeRegs;
    MmIo32 vfeIo = {
        &vfeRegs,
        [](void *c, uint32_t o) { auto &m = *static_cast<std::map<uint32_t, uint32_t> *>(c); return m.count(o) ? m[o] : 0u; },
        [](void *c, uint32_t o, uint32_t v) { (*static_cast<std::map<uint32_t, uint32_t> *>(c))[o] = v; },
        [](void *, uint32_t) {},
    };
    vfeLiteStartRdi0(vfeIo, 0x20000000ull, 2512u, 1500u);
    assert(vfeRegs[kVfeLiteWm0ImageAddr] == (0x20000000u >> 8));
    assert(vfeRegs[kVfeLiteWm0FrameIncr] == ((2512u * 1500u) >> 8));
    assert(vfeRegs[kVfeLiteWm0Cfg] == (kVfeWmCfgEn | kVfeWmCfgMode));
    vfeLiteUpdateAddrRdi0(vfeIo, 0x20800000ull);
    assert(vfeRegs[kVfeLiteWm0ImageAddr] == (0x20800000u >> 8));
    vfeLiteStopRdi0(vfeIo);
    assert(vfeRegs[kVfeLiteWm0Cfg] == 0u);
}

void testPingPongAeAwbAndScaledIsp() {
    // 1. 3-slot ping-pong rotation (BUF_DONE fallback + SOF prefetch + coalesced BUF_DONE+SOF)
    L3PingPongState pp{};
    pp.init(0x20000000ull);
    uint64_t nextIova = 0u;
    assert(pp.onBufDone(&nextIova) == 0u && nextIova == 0x20800000ull);
    assert(pp.onBufDone(&nextIova) == 1u && nextIova == 0x21000000ull);
    assert(pp.onBufDone(&nextIova) == 2u && nextIova == 0x20000000ull);
    assert(pp.completedFrames == 3u);

    // SOF prefetch mode: SOF stages next slot; BUF_DONE commits done slot with nextIova==0 (already staged)
    pp.init(0x20000000ull);
    assert(pp.onSof(&nextIova) && nextIova == 0x20800000ull);
    assert(!pp.onSof(&nextIova)); // duplicate SOF before BUF_DONE is a no-op
    assert(pp.onBufDone(&nextIova) == 0u && nextIova == 0u);
    assert(pp.onSof(&nextIova) && nextIova == 0x21000000ull);
    assert(pp.onBufDone(&nextIova) == 1u && nextIova == 0u);
    assert(pp.onSof(&nextIova) && nextIova == 0x20000000ull);
    assert(pp.onBufDone(&nextIova) == 2u && nextIova == 0u);

    // Multi-segment non-contiguous scatter-gather SMMU range collection (3 x 7 MiB fragmented 16 KiB pages + merge)
    struct MockSmmuRange { uint64_t iova, physical, bytes; };
    struct MockScatter {
        uint32_t slotIdx;
        bool badAlign = false;
        bool overLimit = false;
    };
    auto mockNextSeg = [](void *c, uint64_t off, uint64_t *lenOut) -> uint64_t {
        const auto *m = static_cast<const MockScatter *>(c);
        const uint64_t pageIdx = off >> 14; // 16 KiB XNU pages
        if (m->badAlign) { *lenOut = 16384u; return 0x80000100ull; }
        if (m->overLimit) { *lenOut = 16384u; return (1ull << 40) - 4096ull; }
        // Make even/odd pairs physically adjacent (tests merge), separated by 64 KiB gaps across pairs
        const uint64_t pair = pageIdx >> 1;
        const uint64_t sub = pageIdx & 1u;
        *lenOut = 16384u;
        return 0x100000000ull + uint64_t(m->slotIdx) * 0x4000000ull + pair * 65536ull + sub * 16384ull;
    };
    std::vector<MockSmmuRange> sgRanges(kL3MaxSmmuRanges);
    size_t sgCount = 0u;
    const uint64_t outLim40 = 1ull << 40;
    for (uint32_t s = 0u; s < kL3PingPongSlots; ++s) {
        MockScatter ms{s};
        assert(l3CollectSlotScatterRanges(pp.iova[s], kL3SlotAllocBytes, outLim40,
                                          &ms, mockNextSeg, sgRanges.data(), sgRanges.size(), sgCount));
    }
    // 3 * 7 MiB / 16 KiB = 1344 pages; adjacent pairs merge 2->1 => 672 ranges, strictly sorted & disjoint
    assert(sgCount == (3u * (kL3SlotAllocBytes / 32768u)));
    uint64_t totalMapped = 0u;
    for (size_t i = 0u; i < sgCount; ++i) {
        assert(sgRanges[i].bytes == 32768u);
        if (i > 0u) assert(sgRanges[i].iova >= sgRanges[i - 1u].iova + sgRanges[i - 1u].bytes);
        totalMapped += sgRanges[i].bytes;
    }
    assert(totalMapped == uint64_t(kL3PingPongSlots) * kL3SlotAllocBytes);
    // Reject unaligned PA, out-of-reach PA, and tiny capacity overflow
    {
        size_t tmp = 0u;
        MockScatter badA{0u, true, false};
        assert(!l3CollectSlotScatterRanges(pp.iova[0], kL3SlotAllocBytes, outLim40, &badA, mockNextSeg, sgRanges.data(), sgRanges.size(), tmp));
        MockScatter badL{0u, false, true};
        assert(!l3CollectSlotScatterRanges(pp.iova[0], kL3SlotAllocBytes, outLim40, &badL, mockNextSeg, sgRanges.data(), sgRanges.size(), tmp));
        MockScatter okS{0u};
        assert(!l3CollectSlotScatterRanges(pp.iova[0], kL3SlotAllocBytes, outLim40, &okS, mockNextSeg, sgRanges.data(), 4u, tmp));
    }

    static_assert(kL3SlotAllocBytes + (1024u * 1024u) <= kL3SlotStrideBytes, "preserve >=1 MiB unmapped SMMU guard");
    static_assert(uint64_t(kL3PingPongSlots) * (kL3SlotAllocBytes / 4096u) <= kL3SmmuLeafBudget, "SMMU leaf budget sufficient");
    static_assert(2u + kL3PingPongSlots * ((kL3SlotAllocBytes + (2u << 20) - 1u) / (2u << 20)) <= kL3SmmuTablePages, "SMMU table pool sufficient");
    static_assert(uint64_t(kL3PingPongSlots) * (kL3SlotAllocBytes / 16384u) <= kL3MaxSmmuRanges, "SMMU scatter range cap >= 16K worst case");
    for (uint32_t sId : {uint32_t(kBabylonCamSensorRearUW), uint32_t(kBabylonCamSensorFrontInner), uint32_t(kBabylonCamSensorFrontOuter)}) {
        const SensorModeProfile *prof = defaultModeProfileForSensor(sId);
        assert(prof != nullptr && !prof->isCphy && (prof->rawWidth & 3u) == 0u);
        const uint32_t stride = ((prof->rawWidth / 4u) * 5u + 15u) & ~15u;
        const size_t dmaBytes = size_t(stride) * prof->rawHeight;
        assert(dmaBytes > 0u && dmaBytes + kCamDmaGuardBytes <= kL3SlotAllocBytes);
    }

    // 2. Integer AE convergence (dark raises exp -> analog gain -> digital gain; bright lowers back; deadband holds steady)
    SensorAeState ae{};
    ae.reset();
    assert(!ae.stepAe(128u)); // inside deadband [114..142]
    const uint16_t initGain = ae.gainReg;
    assert(ae.stepAe(20u));   // dark -> increases exposure or gain
    assert(ae.exposureLines > 0x0b00u || ae.gainReg > initGain);
    for (int i = 0; i < 30; ++i) ae.stepAe(12u); // very dark -> ramps to maxExp, maxGain (0x0f80), and digGainQ8 > 256
    assert(ae.exposureLines == ae.maxExposureLines && ae.gainReg == ae.maxGainReg && ae.digGainQ8 > 256u && ae.digGainQ8 <= 1024u);
    for (int i = 0; i < 40; ++i) ae.stepAe(240u); // bright -> converges down to digGainQ8=256, gain=0x0100, low exp
    assert(ae.digGainQ8 == 256u && ae.gainReg == 0x0100u && ae.exposureLines >= 16u && ae.exposureLines < 0x0b00u);
    ae.stepAwb(100u, 200u, 100u);
    assert(ae.rGainQ10 > 1480u && ae.bGainQ10 > 1620u);

    // 3. Scaled RAW10 (640x480 -> 640x360 NV12) aspect-preserving 4:3->16:9 crop + luma & RGB averages
    const uint32_t rawW = 640u, rawH = 480u, rawStride = 800u;
    std::vector<uint8_t> raw(rawStride * rawH, 0x80u); // uniform mid-gray RAW10 (~512)
    std::vector<uint8_t> out(640u * 360u * 2u, 0u);
    IspParams isp{};
    isp.bayer = BayerOrder::RGGB;
    isp.blackLevel = 64u;
    isp.rGainQ10 = 1024u;
    isp.gGainQ10 = 1024u;
    isp.bGainQ10 = 1024u;
    uint32_t luma = 0u, rm = 0u, gm = 0u, bm = 0u;
    assert(ispRaw10ScaledToOutput(raw.data(), raw.size(), rawW, rawH, rawStride,
                                  isp, kBabylonCamPixFmtNV12, 640u, 360u,
                                  out.data(), out.size(), &luma, &rm, &gm, &bm));
    assert(luma > 100u && luma < 230u && gm > 300u);

    // 4. Full OV13B10 2000x1500 -> 1920x1080 NV12 & BGRA DDA + paired-unpack bounds check
    const uint32_t uwStride = 2512u;
    std::vector<uint8_t> uwRaw(size_t(uwStride) * 1500u, 0x80u);
    std::vector<uint8_t> out1080Nv12(1920u * 1080u * 3u / 2u + 4096u, 0u);
    std::vector<uint8_t> out1080Bgra(1920u * 1080u * 4u, 0u);
    uint32_t luma1080 = 0u;
    assert(ispRaw10ScaledToOutput(uwRaw.data(), uwRaw.size(), 2000u, 1500u, uwStride,
                                  isp, kBabylonCamPixFmtNV12, 1920u, 1080u,
                                  out1080Nv12.data(), out1080Nv12.size(), &luma1080, &rm, &gm, &bm));
    assert(luma1080 > 100u && luma1080 < 230u);
    assert(ispRaw10ScaledToOutput(uwRaw.data(), uwRaw.size(), 2000u, 1500u, uwStride,
                                  isp, kBabylonCamPixFmtBGRA, 1920u, 1080u,
                                  out1080Bgra.data(), out1080Bgra.size(), &luma1080));
    assert(luma1080 > 100u && luma1080 < 230u);
}

void testWave35LutRotationSettleAndStallRecovery() {
    // 1. Per-sensor CSIPHY settle_cnt: OV20B (FrontInner/FrontOuter)=0x1c, OV13B10 (RearUW)=0x24.
    assert(sm8550SettleCntForSensor(kBabylonCamSensorFrontInner) == 0x1cu);
    assert(sm8550SettleCntForSensor(kBabylonCamSensorFrontOuter) == 0x1cu);
    assert(sm8550SettleCntForSensor(kBabylonCamSensorRearUW) == 0x24u);

    // 2. Build synthetic 320x320 RAW10 (160x160 Bayer cells) with bright top-left quadrant (x<160, y<160 = 900) and dark rest (120).
    const uint32_t rawW = 320u, rawH = 320u, rawStride = 400u;
    std::vector<uint8_t> raw(rawStride * rawH, 0u);
    auto setRaw10 = [&](uint32_t x, uint32_t y, uint16_t v) {
        uint8_t *row = raw.data() + y * rawStride;
        const uint32_t grp = (x >> 2) * 5u;
        const uint32_t sub = x & 3u;
        row[grp + sub] = uint8_t(v >> 2);
        row[grp + 4u] = uint8_t((row[grp + 4u] & ~(3u << (sub * 2u))) | ((v & 3u) << (sub * 2u)));
    };
    for (uint32_t y = 0u; y < rawH; ++y) {
        for (uint32_t x = 0u; x < rawW; ++x) {
            setRaw10(x, y, (x < 160u && y < 160u) ? 900u : 120u);
        }
    }

    IspParams isp = {BayerOrder::RGGB, 64u, 1100u, 1024u, 1200u};
    IspLutRgb lut1x{}, lut2x{};
    buildIspLutRgb(isp, 256u, lut1x);
    buildIspLutRgb(isp, 512u, lut2x);

    // Verify 1x LUT output matches inline ISP output bit-for-bit, and 2x digital gain brightens dark pixels.
    std::vector<uint8_t> outRef(320u * 320u * 3u / 2u, 0u);
    std::vector<uint8_t> outLut(320u * 320u * 3u / 2u, 0u);
    std::vector<uint8_t> out2x(320u * 320u * 3u / 2u, 0u);
    uint32_t lRef = 0u, lLut = 0u, l2x = 0u;
    assert(ispRaw10ScaledToOutput(raw.data(), raw.size(), rawW, rawH, rawStride,
                                  isp, kBabylonCamPixFmtNV12, 320u, 320u,
                                  outRef.data(), outRef.size(), &lRef, nullptr, nullptr, nullptr, 0u, false, nullptr));
    assert(ispRaw10ScaledToOutput(raw.data(), raw.size(), rawW, rawH, rawStride,
                                  isp, kBabylonCamPixFmtNV12, 320u, 320u,
                                  outLut.data(), outLut.size(), &lLut, nullptr, nullptr, nullptr, 0u, false, &lut1x));
    assert(outRef == outLut && lRef == lLut);
    assert(ispRaw10ScaledToOutput(raw.data(), raw.size(), rawW, rawH, rawStride,
                                  isp, kBabylonCamPixFmtNV12, 320u, 320u,
                                  out2x.data(), out2x.size(), &l2x, nullptr, nullptr, nullptr, 0u, false, &lut2x));
    assert(l2x > lLut);

    // Verify rot90 = 0, 1 (90° CW -> TR), 2 (180° -> BR), 3 (270° CW -> BL), plus mirrorX (TL -> TR).
    auto sampleQuad = [&](uint32_t rot, bool mirror) {
        std::vector<uint8_t> nv(320u * 320u * 3u / 2u, 0u);
        assert(ispRaw10ScaledToOutput(raw.data(), raw.size(), rawW, rawH, rawStride,
                                      isp, kBabylonCamPixFmtNV12, 320u, 320u,
                                      nv.data(), nv.size(), nullptr, nullptr, nullptr, nullptr, rot, mirror, &lut1x));
        const uint8_t tl = nv[40u * 320u + 40u];
        const uint8_t tr = nv[40u * 320u + 280u];
        const uint8_t bl = nv[280u * 320u + 40u];
        const uint8_t br = nv[280u * 320u + 280u];
        return std::vector<uint8_t>{tl, tr, bl, br};
    };
    const auto q0 = sampleQuad(0u, false); // TL bright
    assert(q0[0] > 180u && q0[1] < 100u && q0[2] < 100u && q0[3] < 100u);
    const auto q1 = sampleQuad(1u, false); // 90° CW -> TR bright
    assert(q1[1] > 180u && q1[0] < 100u && q1[2] < 100u && q1[3] < 100u);
    const auto q2 = sampleQuad(2u, false); // 180° -> BR bright
    assert(q2[3] > 180u && q2[0] < 100u && q2[1] < 100u && q2[2] < 100u);
    const auto q3 = sampleQuad(3u, false); // 270° CW -> BL bright
    assert(q3[2] > 180u && q3[0] < 100u && q3[1] < 100u && q3[3] < 100u);
    const auto qm = sampleQuad(0u, true);  // mirrorX -> TR bright
    assert(qm[1] > 180u && qm[0] < 100u && qm[2] < 100u && qm[3] < 100u);

    // Verify 90°/270° BGRA non-square (1280x720) rotation bounds under ASan.
    const uint32_t bigStride = 3240u; // OV20B 2592x1944
    std::vector<uint8_t> ov20Raw(size_t(bigStride) * 1944u, 0x80u);
    std::vector<uint8_t> out720(1280u * 720u * 4u, 0u);
    for (uint32_t r : {1u, 3u}) {
        assert(ispRaw10ScaledToOutput(ov20Raw.data(), ov20Raw.size(), 2592u, 1944u, bigStride,
                                      isp, kBabylonCamPixFmtBGRA, 1280u, 720u,
                                      out720.data(), out720.size(), nullptr, nullptr, nullptr, nullptr, r, false, &lut1x));
    }

    // 3. Mid-stream stall recovery state machine (triggers at >=1.0s, resets on frame, caps at 8).
    L3StallRecoveryState sr{};
    const uint64_t nsSec = L3StallRecoveryState::kStallThresholdNs;
    sr.reset(1000ull);
    assert(sr.check(1000ull + nsSec, 0u) == 0u);          // no recovery before first frame
    assert(sr.check(1000ull + nsSec - 1ull, 1u) == 0u);   // < 1.0s healthy
    assert(sr.check(1000ull + nsSec, 1u) == 1u);          // >= 1.0s -> trigger recovery #1
    assert(sr.consecutiveRecoveries == 1u && sr.totalRecoveries == 1u);
    assert(sr.check(1000ull + nsSec + nsSec / 2u, 1u) == 0u);
    sr.onFrame(1000ull + 2u * nsSec);
    assert(sr.consecutiveRecoveries == 0u);
    uint64_t t = 1000ull + 2u * nsSec;
    for (uint32_t k = 0u; k < L3StallRecoveryState::kMaxConsecutive; ++k) {
        t += nsSec;
        assert(sr.check(t, 5u) == 1u);
    }
    assert(sr.check(t + nsSec, 5u) == 2u); // exhausted after 8 consecutive stalls
}

void testWave36FullResDemosaicAndPostFilter() {
    auto setRaw10 = [](std::vector<uint8_t> &raw, uint32_t stride, uint32_t x, uint32_t y, uint16_t v) {
        uint8_t *row = raw.data() + size_t(y) * stride;
        const uint32_t grp = (x >> 2) * 5u;
        const uint32_t sub = x & 3u;
        row[grp + sub] = uint8_t(v >> 2);
        row[grp + 4u] = uint8_t((row[grp + 4u] & ~(3u << (sub * 2u))) | ((v & 3u) << (sub * 2u)));
    };

    // 1. All 4 Bayer orders (RGGB, GRBG, GBRG, BGGR) reconstruct identical R>G>B on uniform color scene.
    const uint32_t w = 320u, h = 320u, rStride = 400u;
    std::vector<uint8_t> raw(size_t(rStride) * h, 0u);
    std::vector<uint8_t> out(size_t(w) * h * 4u, 0u);
    for (uint32_t bOrd = 0u; bOrd < 4u; ++bOrd) {
        for (uint32_t y = 0u; y < h; ++y) {
            for (uint32_t x = 0u; x < w; ++x) {
                const uint32_t ct = ((((y & 1u) << 1) | (x & 1u)) ^ bOrd);
                const uint16_t val = (ct == 0u) ? 820u : (ct == 3u ? 320u : 560u); // R=820, G=560, B=320
                setRaw10(raw, rStride, x, y, val);
            }
        }
        IspParams isp = {static_cast<BayerOrder>(bOrd), 64u, 1024u, 1024u, 1024u};
        IspLutRgb lut{};
        buildIspLutRgb(isp, 256u, lut);
        assert(ispRaw10ScaledToOutput(raw.data(), raw.size(), w, h, rStride,
                                      isp, kBabylonCamPixFmtBGRA, w, h,
                                      out.data(), out.size(), nullptr, nullptr, nullptr, nullptr, 0u, false, &lut, nullptr));
        const uint8_t *px = out.data() + (160u * w + 160u) * 4u;
        // R > G > B and identical across all 4 Bayer orders!
        assert(px[2] > px[1] && px[1] > px[0] && px[3] == 255u);
        assert(px[2] == lut.r[820] && px[1] == lut.g[560] && px[0] == lut.b[320]);
    }

    // 2. Full-resolution 1:1 3x3 demosaic resolves odd-aligned 2-pixel stripes (which 2x2 superpixel blurs to 0!)
    //    in BOTH 0 deg and 90 deg 32x32 tiled paths!
    for (uint32_t y = 0u; y < h; ++y) {
        for (uint32_t x = 0u; x < w; ++x) {
            setRaw10(raw, rStride, x, y, (((x + 1u) & 2u) == 0u) ? 900u : 120u);
        }
    }
    IspParams ispGray = {BayerOrder::RGGB, 64u, 1024u, 1024u, 1024u};
    IspLutRgb lutGray{};
    buildIspLutRgb(ispGray, 256u, lutGray);
    std::vector<uint8_t> nv(size_t(w) * h * 3u / 2u, 0u);
    assert(ispRaw10ScaledToOutput(raw.data(), raw.size(), w, h, rStride,
                                  ispGray, kBabylonCamPixFmtNV12, w, h,
                                  nv.data(), nv.size(), nullptr, nullptr, nullptr, nullptr, 0u, false, &lutGray, nullptr));
    // x=100 is bright (900), x=102 is dark (120) -> strong contrast (>55 luma delta)
    assert(int(nv[160u * w + 100u]) - int(nv[160u * w + 102u]) > 55);

    // Same pattern rotated 90 deg CW -> horizontal stripes along y (y=100 vs y=102)
    assert(ispRaw10ScaledToOutput(raw.data(), raw.size(), w, h, rStride,
                                  ispGray, kBabylonCamPixFmtNV12, w, h,
                                  nv.data(), nv.size(), nullptr, nullptr, nullptr, nullptr, 1u, false, &lutGray, nullptr));
    assert(int(nv[100u * w + 160u]) - int(nv[102u * w + 160u]) > 55);

    // 3. UV 3x3 [1,2,1] binomial chroma denoise: uniform unchanged, alternating speckle eliminated!
    IspPostScratch scratch{};
    const uint32_t uvW = 160u, uvH = 160u, uvStride = 320u;
    std::vector<uint8_t> uvUniform(size_t(uvStride) * uvH, 0u);
    for (uint32_t y = 0u; y < uvH; ++y) {
        for (uint32_t x = 0u; x < uvW; ++x) {
            uvUniform[y * uvStride + x * 2u]      = 96u;
            uvUniform[y * uvStride + x * 2u + 1u] = 164u;
        }
    }
    const auto uvCopy = uvUniform;
    ispNv12ChromaDenoise3x3(uvUniform.data(), 320u, 320u, uvStride, scratch);
    assert(uvUniform == uvCopy);

    std::vector<uint8_t> uvNoisy(size_t(uvStride) * uvH, 0u);
    for (uint32_t y = 0u; y < uvH; ++y) {
        for (uint32_t x = 0u; x < uvW; ++x) {
            const bool odd = (((x + y) & 1u) != 0u);
            uvNoisy[y * uvStride + x * 2u]      = odd ? 158u : 98u;
            uvNoisy[y * uvStride + x * 2u + 1u] = odd ? 98u : 158u;
        }
    }
    ispNv12ChromaDenoise3x3(uvNoisy.data(), 320u, 320u, uvStride, scratch);
    for (uint32_t y = 2u; y + 2u < uvH; ++y) {
        for (uint32_t x = 2u; x + 2u < uvW; ++x) {
            const int cb = uvNoisy[y * uvStride + x * 2u];
            const int cr = uvNoisy[y * uvStride + x * 2u + 1u];
            assert(cb >= 127 && cb <= 129 && cr >= 127 && cr <= 129);
        }
    }

    // 4. Y 4-neighbor luma coring (|diff| <= 7) smooths flat grain AND unsharp (|diff| > 7) sharpens real edges!
    std::vector<uint8_t> yPlane(size_t(w) * h, 120u);
    // Single flat-area noise spike +6 at (40, 40) -> |diff| = 6 <= 7 -> smoothed down to 123
    yPlane[40u * w + 40u] = 126u;
    // Sharp vertical step edge at x >= 160 (left=80, right=160 -> |diff|=20 > 7)
    for (uint32_t y = 100u; y < 220u; ++y) {
        for (uint32_t x = 100u; x < 220u; ++x) {
            yPlane[y * w + x] = (x < 160u) ? 80u : 160u;
        }
    }
    ispNv12LumaCoreSharpen(yPlane.data(), w, h, w, scratch);
    assert(yPlane[40u * w + 40u] == 123u); // small flat noise attenuated
    assert(yPlane[160u * w + 159u] < 80u); // dark side of real edge sharpened downward
    assert(yPlane[160u * w + 160u] > 160u); // bright side of real edge sharpened upward

    // 5. End-to-end 1280x720 NV12 with rot90=1+mirrorX (Rear) & rot90=3 (Front) + full post-filter under ASan!
    const uint32_t bigW = 2000u, bigH = 1500u, bigStride = 2512u;
    std::vector<uint8_t> uwRaw(size_t(bigStride) * bigH, 0x80u);
    std::vector<uint8_t> out720(1280u * 720u * 3u / 2u, 0u);
    uint32_t lum = 0u;
    assert(ispRaw10ScaledToOutput(uwRaw.data(), uwRaw.size(), bigW, bigH, bigStride,
                                  ispGray, kBabylonCamPixFmtNV12, 1280u, 720u,
                                  out720.data(), out720.size(), &lum, nullptr, nullptr, nullptr, 1u, true, &lutGray, &scratch));
    assert(lum > 100u && lum < 230u);
    assert(ispRaw10ScaledToOutput(uwRaw.data(), uwRaw.size(), bigW, bigH, bigStride,
                                  ispGray, kBabylonCamPixFmtNV12, 1280u, 720u,
                                  out720.data(), out720.size(), &lum, nullptr, nullptr, nullptr, 3u, false, &lutGray, &scratch));
    assert(lum > 100u && lum < 230u);
}

void testImx800Cphy3TrioAndDw9800v() {
    // 1. Rear Main IMX800 profile: 1920x1440 30fps 3-trio C-PHY RAW10 fits inside existing 7 MiB SMMU slot!
    const SensorModeProfile *prof = defaultModeProfileForSensor(kBabylonCamSensorRearMain);
    assert(prof != nullptr);
    assert(prof->rawWidth == 1920u && prof->rawHeight == 1440u && prof->fps == 30u);
    assert(prof->lanes == 3u && prof->isCphy == 1u && prof->bayerOrder == 0u);
    assert(prof->initCount == 167u && prof->modeCount == 136u);
    const uint32_t rawStride = ((prof->rawWidth / 4u) * 5u + 15u) & ~15u;
    assert(rawStride == 2400u);
    const size_t dmaBytes = size_t(rawStride) * prof->rawHeight;
    assert(dmaBytes == 3456000u && dmaBytes + kCamDmaGuardBytes <= kL3SlotAllocBytes);

    // 2. CAM_CC CSIPHY2 400 MHz L3 capture clocks (0x15bec / 0x15d18 / 0x15d1c) enable & clean teardown
    struct MockCc2 {
        std::map<uint32_t, uint32_t> gcc, cc;
        uint32_t rdGcc(uint32_t o) { return gcc.count(o) ? gcc[o] : kCbcrClkOffBit; }
        void wrGcc(uint32_t o, uint32_t v) { gcc[o] = (v & kCbcrEnableBit) ? (v & ~kCbcrClkOffBit) : (v | kCbcrClkOffBit); }
        uint32_t rdCc(uint32_t o) {
            if (o == kCamCcTitanTopGdscr + kGdscCfgOff) return (cc[kCamCcTitanTopGdscr] & kGdscSwCollapse) ? kGdscPowerDownComplete : kGdscPowerUpComplete;
            if (o == kCamCcPll0Base + kPllModeOff) return cc[o] | ((cc[kCamCcPll0Base + kPllOpmodeOff] & 1u) ? kPllLockDetBit : 0u);
            if (o == kCamCcPll0Base + kPllUserCtlOff || o == kCamCcPll0Base + kPllOpmodeOff) return cc[o];
            return cc.count(o) ? cc[o] : kCbcrClkOffBit;
        }
        void wrCc(uint32_t o, uint32_t v) {
            if (o == kCamCcSlowAhbRcg || o == kCamCcFastAhbRcg || o == kCamCcCamnocAxiRcg ||
                o == kCamCcCphyRxRcg || o == kCamCcIfeLiteRcg || o == kCamCcIfeLiteCsidRcg ||
                o == kCamCcCsi2TimerRcg) {
                v &= ~kRcgCmdUpdate;
                cc[o] = (v & kRcgCmdRootEn) ? (v & ~kRcgCmdRootOff) : (v | kRcgCmdRootOff);
                return;
            }
            if (o < 0x100u || o == kCamCcTitanTopGdscr || ((o & 3u) == 0u && (o == kCamCcSlowAhbRcg + 4u ||
                o == kCamCcFastAhbRcg + 4u || o == kCamCcCamnocAxiRcg + 4u || o == kCamCcCphyRxRcg + 4u ||
                o == kCamCcIfeLiteRcg + 4u || o == kCamCcIfeLiteCsidRcg + 4u || o == kCamCcCsi2TimerRcg + 4u))) {
                cc[o] = v;
                return;
            }
            cc[o] = (v & kCbcrEnableBit) ? (v & ~kCbcrClkOffBit) : (v | kCbcrClkOffBit);
        }
    } cc2;
    cc2.cc[kCamCcTitanTopGdscr] = kGdscSwCollapse;
    CamCcIo ccIo = {
        &cc2,
        [](void *c, uint32_t o) { return static_cast<MockCc2 *>(c)->rdGcc(o); },
        [](void *c, uint32_t o, uint32_t v) { static_cast<MockCc2 *>(c)->wrGcc(o, v); },
        [](void *c, uint32_t o) { return static_cast<MockCc2 *>(c)->rdCc(o); },
        [](void *c, uint32_t o, uint32_t v) { static_cast<MockCc2 *>(c)->wrCc(o, v); },
        [](void *, uint32_t) {},
    };
    CamCcState ccSt{};
    assert(camCcEnableTitanTop(ccIo, ccSt));
    assert(camCcEnableL3CaptureClocks(ccIo, ccSt, 2u));
    assert(ccSt.l3CsiphyIdx == 2u && ccSt.l3ClocksEnabled == 1u);
    assert((cc2.cc[kCamCcCsi2TimerCbcr] & kCbcrEnableBit) != 0u);
    assert((cc2.cc[kCamCcCsiphy2Cbcr] & kCbcrEnableBit) != 0u);
    assert((cc2.cc[kCamCcCsi2TimerRcg + 4u] & kRcgCfgMask) == rcgCfgEncode(2u, 2u));
    camCcDisableTitanTop(ccIo, ccSt);
    assert((cc2.cc[kCamCcCsiphy2Cbcr] & kCbcrEnableBit) == 0u);
    assert((cc2.cc[kCamCcCsi2TimerCbcr] & kCbcrEnableBit) == 0u);

    // 3. CSIPHY Gen2 v2.1.2 3-Phase C-PHY 3-trio programming (datarate_212_3p0Gsps + csiphy_3ph_v2_1_2_reg + reset exit LAST!)
    struct PhyWriteLog {
        std::map<uint32_t, uint32_t> regs;
        std::vector<std::pair<uint32_t, uint32_t>> seq;
    } phyLog;
    MmIo32 phyIo = {
        &phyLog,
        [](void *c, uint32_t o) { auto &m = static_cast<PhyWriteLog *>(c)->regs; return m.count(o) ? m[o] : 0u; },
        [](void *c, uint32_t o, uint32_t v) { auto *l = static_cast<PhyWriteLog *>(c); l->regs[o] = v; l->seq.push_back({o, v}); },
        [](void *, uint32_t) {},
    };
    const uint8_t imxSettle = sm8550SettleCntForSensor(kBabylonCamSensorRearMain);
    assert(imxSettle == kSm8550Imx800CphySettleCnt && imxSettle == 0x20u);
    csiphyEnableCphy3Trio(phyIo, imxSettle);
    auto &phyRegs = phyLog.regs;
    assert(phyRegs[csiphyCmnCtrl(0u)] == 0x0Eu); // 3PH C-PHY reset exit
    assert(phyRegs[csiphyCmnCtrl(5u)] == 0x2Au); // CPHY_LANE_0 | CPHY_LANE_1 | CPHY_LANE_2
    assert(phyRegs[kCsiphyCmnOff + 0x8Cu] == 0x00u); // v2.1.2 common reg 0x108C
    assert(phyRegs[csiphyCmnCtrl(6u)] == 0x01u); // COMMON_PWRDN_B
    assert(phyRegs[csiphyCmnCtrl(7u)] == 0x7Au);
    // Verify datarate_212_3p0Gsps AFE + CDR + settle_cnt written across all 3 trios
    for (uint32_t r : {0x0294u, 0x0694u, 0x0A94u}) assert(phyRegs[r] == 0x01u);
    for (uint32_t r : {0x0278u, 0x0678u, 0x0A78u}) assert(phyRegs[r] == 0x17u);
    for (uint32_t r : {0x0270u, 0x0670u, 0x0A70u}) assert(phyRegs[r] == 0x01u);
    for (uint32_t r : {0x0274u, 0x0674u, 0x0A74u}) assert(phyRegs[r] == 0x00u);
    for (uint32_t r : {0x020Cu, 0x060Cu, 0x0A0Cu}) assert(phyRegs[r] == imxSettle);
    for (uint32_t r : {0x0208u, 0x0608u, 0x0A08u}) assert(phyRegs[r] == 0u);
    for (uint32_t r : {0x0260u, 0x0660u, 0x0A60u}) assert(phyRegs[r] == 0xA8u);
    // CRITICAL ORDER CHECK: reset enter (0x1000=0x01) MUST be FIRST and reset exit (0x1000=0x0E) MUST be LAST!
    assert(!phyLog.seq.empty());
    assert(phyLog.seq.front().first == csiphyCmnCtrl(0u) && phyLog.seq.front().second == 0x01u);
    assert(phyLog.seq.back().first == csiphyCmnCtrl(0u) && phyLog.seq.back().second == 0x0Eu);

    // 4. CSID-lite0 Gen3 C-PHY mode bit (BIT(24)), 3 trios (lanes-1=2), laneAssign=0x0210, phy_num=3 (CSIPHY2)
    std::map<uint32_t, uint32_t> csidRegs;
    MmIo32 csidIo = {
        &csidRegs,
        [](void *c, uint32_t o) { auto &m = *static_cast<std::map<uint32_t, uint32_t> *>(c); return m.count(o) ? m[o] : 0u; },
        [](void *c, uint32_t o, uint32_t v) { (*static_cast<std::map<uint32_t, uint32_t> *>(c))[o] = v; },
        [](void *, uint32_t) {},
    };
    csidLiteStartRdi0(csidIo, 2u, 3u, kMipiDtRaw10, true, 0x0210u);
    assert(csidRegs[kCsidRxCfg0] == 0x01302102u);
    // D-PHY default call remains bit-identical (BIT(24) == 0, laneAssign == 0x3210)
    csidLiteStartRdi0(csidIo, 1u, 4u, kMipiDtRaw10);
    assert(csidRegs[kCsidRxCfg0] == 0x00232103u);

    // 5. Sony IMX800 14-bit analog gain conversion (16384 - 16384/gain) & DW9800V hyperfocal table
    assert(imx800LinearQ8ToAnalogGainReg(0x0080u) == 0x0000u); // below 1.0x clamped
    assert(imx800LinearQ8ToAnalogGainReg(0x0100u) == 0x0000u); // 1.0x
    assert(imx800LinearQ8ToAnalogGainReg(0x0200u) == 0x2000u); // 2.0x = 8192
    assert(imx800LinearQ8ToAnalogGainReg(0x0400u) == 0x3000u); // 4.0x = 12288
    assert(imx800LinearQ8ToAnalogGainReg(0x1000u) == 0x3c00u); // 16.0x = 15360
    assert(imx800LinearQ8ToAnalogGainReg(0x2000u) == 0x3c00u); // >16.0x clamped
    assert(kDw9800vI2cAddr7 == 0x0Cu);
    assert(kDw9800vInitSeq[4].reg == 0x03u && kDw9800vInitSeq[4].val == 0x0168u && kDw9800vInitSeq[4].valBytes == 2u);
}

void testRc7FourSliceParallelIspBitExactness() {
    // Rich non-uniform RAW10 scene with high-contrast edges, colored gradients, and grain across all seams.
    auto makeRichRaw10 = [](uint32_t rawW, uint32_t rawH, uint32_t rawStride) {
        std::vector<uint8_t> raw(size_t(rawStride) * rawH, 0u);
        for (uint32_t y = 0u; y < rawH; ++y) {
            uint8_t *row = raw.data() + size_t(y) * rawStride;
            for (uint32_t x = 0u; x < rawW; ++x) {
                // Mix low-frequency color gradient + sharp checkerboard edge + deterministic speckle
                uint32_t v = 120u + ((x * 5u + y * 3u) & 255u);
                if (((x / 17u) ^ (y / 13u)) & 1u) v += 240u;
                if ((x % 23u) == 0u || (y % 19u) == 0u) v += 300u;
                // Add slight color bias per Bayer phase so R/G/B and Cb/Cr are non-trivial
                if ((y & 1u) == 0u && (x & 1u) == 0u) v += 90u; // R
                if ((y & 1u) == 1u && (x & 1u) == 1u) v = (v > 60u) ? (v - 60u) : 64u; // B
                // Deterministic pseudo-random grain across slice seams
                v += ((x * 2654435761u ^ y * 2246822519u) >> 26) & 63u;
                if (v > 1023u) v = 1023u;
                const uint32_t grp = (x >> 2) * 5u;
                const uint32_t sub = x & 3u;
                row[grp + sub] = uint8_t(v >> 2);
                row[grp + 4u] = uint8_t((row[grp + 4u] & ~(3u << (sub * 2u))) | ((v & 3u) << (sub * 2u)));
            }
        }
        return raw;
    };

    const uint32_t rawW = 480u, rawH = 360u, rawStride = 608u;
    const auto raw = makeRichRaw10(rawW, rawH, rawStride);
    const IspParams isp = {BayerOrder::RGGB, 64u, 1180u, 1024u, 940u};
    IspLutRgb lut{};
    buildIspLutRgb(isp, 320u, lut);

    auto job = std::make_unique<IspFrameJob>();
    auto halo = std::make_unique<IspPostHalo>();
    std::vector<IspPostScratch> scratches(kIspMaxSlices);
    IspPostScratch refScratch{};

    auto verifyFormat = [&](uint32_t fmt, uint32_t outW, uint32_t outH, uint8_t rot, bool mirror, bool doPost) {
        uint32_t stride = 0u, uvOff = 0u, uvStride = 0u, needBytes = 0u;
        assert(babylon_cam_compute_layout(fmt, outW, outH, &stride, &uvOff, &uvStride, &needBytes));

        std::vector<uint8_t> refBuf(needBytes, 0xA5u);
        std::vector<uint8_t> parBuf(needBytes, 0x5Au);
        uint32_t refL = 0u, refR = 0u, refG = 0u, refB = 0u;
        uint32_t parL = 0u, parR = 0u, parG = 0u, parB = 0u;

        assert(ispRaw10ScaledToOutput(raw.data(), raw.size(), rawW, rawH, rawStride,
                                      isp, fmt, outW, outH, refBuf.data(), refBuf.size(),
                                      &refL, &refR, &refG, &refB, rot, mirror, &lut,
                                      doPost ? &refScratch : nullptr));

        assert(ispPrepareFrameJob(*job, raw.data(), raw.size(), rawW, rawH, rawStride,
                                  isp, fmt, outW, outH, parBuf.data(), parBuf.size(),
                                  rot, mirror, &lut, doPost));

        IspSliceStats stats[kIspMaxSlices]{};
        {
            std::thread workers[kIspMaxSlices - 1u];
            for (uint32_t s = 1u; s < kIspMaxSlices; ++s) {
                workers[s - 1u] = std::thread([&, s]() {
                    ispRunStage1Slice(*job, s, kIspMaxSlices, stats[s]);
                });
            }
            ispRunStage1Slice(*job, 0u, kIspMaxSlices, stats[0]);
            for (auto &t : workers) t.join();
        }
        ispReduceSliceStats(stats, kIspMaxSlices, outW, outH, &parL, &parR, &parG, &parB);

        if (doPost && (fmt == kBabylonCamPixFmtNV12 || fmt == kBabylonCamPixFmtYUY2)) {
            ispSnapshotPostHalo(*job, kIspMaxSlices, *halo);
            std::thread workers[kIspMaxSlices - 1u];
            for (uint32_t s = 1u; s < kIspMaxSlices; ++s) {
                workers[s - 1u] = std::thread([&, s]() {
                    ispRunStage2Slice(*job, s, kIspMaxSlices, *halo, scratches[s]);
                });
            }
            ispRunStage2Slice(*job, 0u, kIspMaxSlices, *halo, scratches[0]);
            for (auto &t : workers) t.join();
        }

        assert(parL == refL && parR == refR && parG == refG && parB == refB);
        assert(parBuf == refBuf);
    };

    // Exhaustive matrix: 3 formats x 4 rotations x 2 mirror x 2 post-filter = 48 bit-exact checks!
    for (uint32_t fmt : {uint32_t(kBabylonCamPixFmtNV12), uint32_t(kBabylonCamPixFmtBGRA), uint32_t(kBabylonCamPixFmtYUY2)}) {
        for (uint8_t rot = 0u; rot < 4u; ++rot) {
            for (bool mirror : {false, true}) {
                for (bool doPost : {false, true}) {
                    verifyFormat(fmt, 320u, 240u, rot, mirror, doPost);
                }
            }
        }
    }

    // Non-8-divisible even height (320x242) verifies even-aligned slice seam partitioning & halo exactness.
    verifyFormat(kBabylonCamPixFmtNV12, 320u, 242u, 1u, true, true);
    verifyFormat(kBabylonCamPixFmtYUY2, 320u, 242u, 3u, false, true);

    // Production Virtual UVC resolution (1280x720 YUY2 & NV12) bit-exactness with live Rear/Front rotations!
    verifyFormat(kBabylonCamPixFmtYUY2, 1280u, 720u, 1u, true, true);  // RearMain/RearUW live default
    verifyFormat(kBabylonCamPixFmtYUY2, 1280u, 720u, 3u, false, true); // FrontInner/FrontOuter live default
    verifyFormat(kBabylonCamPixFmtNV12, 1280u, 720u, 1u, true, true);
}

} // namespace

int main() {
    testHardwareMapAndCciCodec();
    testCciMasterTransactionsAndRecovery();
    testL1SurveyNoCGatingSafety();
    testL2ProbeLifecycleAndTeardown();
    testL3DmaPlanAndL4PureIntegerIsp();
    testSharedRingSpscAndTestPattern();
    testSm8550CamCcEnableTeardownAndTimeout();
    testSensorPowerPlansSharedRailSafetyAndTlmm();
    testIdMaskAndTcxo100kTiming();
    testPll0AndL3CaptureClocks();
    testCsiphyCsidVfeGen3Registers();
    testPingPongAeAwbAndScaledIsp();
    testWave35LutRotationSettleAndStallRecovery();
    testWave36FullResDemosaicAndPostFilter();
    testImx800Cphy3TrioAndDw9800v();
    testRc7FourSliceParallelIspBitExactness();
    std::printf("PASS: babylon_camera_host_test (16/16 suites: SM8550 map, CCI0/1/2 codec+M0/M1+NACK/timeout, L1 NoC-safe survey, L2 power/reset/ID teardown, L3 DMA+L4 ISP, lock-free SPSC ring, CAM_CC+PLL0+L3 clocks, MIX Fold 3 VRM/GPIO/bobb1+smpg4+FrontOuter safety, idMask+TCXO, CSIPHY2.1.2/2.1.3 D-PHY+C-PHY+CSID-gen3+VFE780, ping-pong+AE/AWB+scaled ISP, Wave3.5 LUT/rot90/settle/stall-recovery, Wave3.6 full-res 3x3 demosaic+UV denoise+Y core/sharpen, RC6 IMX800 1920x1440 C-PHY 3-trio + CSIPHY2 + DW9800V, RC7 4-slice parallel NV12/BGRA/YUY2 bit-exact ISP)\n");
    return 0;
}
