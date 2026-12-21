// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8550 Spectra 680 Bare-Metal CCI (Camera Control Interface) I2C Master Engine.
//
// Supports CCI0 (0xac15000), CCI1 (0xac16000), and CCI2 (0xac17000), both master 0
// and master 1, with polled command queues and automatic halt+reset error recovery.
// Zero IOKit / OS dependencies so the identical implementation runs in XNU (via
// single-base ISV=1 MMIO callbacks) and under ASan+UBSan Mac host tests.
//
// Hardware register map verified against Linux drivers/i2c/busses/i2c-qcom-cci.c
// and MIX Fold 3 live_os3_fdt.dts (37.5 MHz cci-clk-src, 400 kHz fast-mode timing).
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace babylon_cam {

// ---------------------------------------------------------------------------
// SM8550 CCI register offsets (per CCI instance: CCI0/1/2)
// ---------------------------------------------------------------------------
constexpr uint64_t kCciBasePa[3]     = {0x0ac15000ull, 0x0ac16000ull, 0x0ac17000ull};
constexpr uint32_t kCciRegionBytes   = 0x1000u;

constexpr uint32_t kCciHwVersion     = 0x000u;
constexpr uint32_t kCciResetCmd      = 0x004u;
constexpr uint32_t kCciQueueStart    = 0x008u;
constexpr uint32_t kCciHaltReq       = 0x034u;

constexpr uint32_t kCciResetAll      = 0x0f73f3f7u;
constexpr uint32_t kCciResetM0       = 0x000003f1u;
constexpr uint32_t kCciResetM1       = 0x0003f001u;

constexpr uint32_t cciSclCtl(unsigned m)    { return 0x100u + 0x100u * m; }
constexpr uint32_t cciSdaCtl0(unsigned m)   { return 0x104u + 0x100u * m; }
constexpr uint32_t cciSdaCtl1(unsigned m)   { return 0x108u + 0x100u * m; }
constexpr uint32_t cciSdaCtl2(unsigned m)   { return 0x10cu + 0x100u * m; }
constexpr uint32_t cciMiscCtl(unsigned m)   { return 0x110u + 0x100u * m; }
constexpr uint32_t cciReadData(unsigned m)  { return 0x118u + 0x100u * m; }
constexpr uint32_t cciReadLevel(unsigned m) { return 0x11cu + 0x100u * m; }

constexpr uint32_t cciExecCount(unsigned m, unsigned q) { return 0x300u + 0x200u * m + 0x100u * q; }
constexpr uint32_t cciCurCount(unsigned m, unsigned q)  { return 0x304u + 0x200u * m + 0x100u * q; }
constexpr uint32_t cciCurCmd(unsigned m, unsigned q)    { return 0x308u + 0x200u * m + 0x100u * q; }
constexpr uint32_t cciLoad(unsigned m, unsigned q)      { return 0x310u + 0x200u * m + 0x100u * q; }

constexpr uint32_t kCciIrqGlobalClear = 0xc00u;
constexpr uint32_t kCciIrqMask        = 0xc04u;
constexpr uint32_t kCciIrqClear       = 0xc08u;
constexpr uint32_t kCciIrqStatus      = 0xc0cu;

constexpr uint32_t cciRdDone(unsigned m)             { return 1u << (12u * m); }
constexpr uint32_t cciQReport(unsigned m, unsigned q){ return 1u << (12u * m + 4u + 4u * q); }
constexpr uint32_t cciHaltAck(unsigned m)            { return 1u << (25u + m); }
constexpr uint32_t cciNack(unsigned m, unsigned q)   { return 1u << (27u + 2u * m + q); }
constexpr uint32_t cciErrors(unsigned m)             { return m ? 0x60ee6000u : 0x18000ee6u; }
constexpr uint32_t kCciRstDone                       = 1u << 24;

// Queue command opcodes (low nibble of word)
constexpr uint32_t kCciCmdSetParam = 1u;
constexpr uint32_t kCciCmdReport   = 8u;
constexpr uint32_t kCciCmdWrite    = 9u;
constexpr uint32_t kCciCmdRead     = 10u;
constexpr uint32_t kCciReportIrq   = 1u << 8;

constexpr unsigned kCciMaxWriteBytes = 11u;
constexpr unsigned kCciMaxReadBytes  = 12u;
constexpr unsigned kCciMaxQueueWords = 6u;
constexpr unsigned kCciPollStepUs    = 50u;
constexpr unsigned kCciPollMaxSteps  = 2000u; // 100 ms bounded wait

struct CciTiming {
    uint16_t thigh, tlow;
    uint16_t tsuSto, tsuSta;
    uint16_t thdDat, thdSta;
    uint16_t tbuf;
    uint8_t  stretch;
    uint16_t trdhld, tsp;
};

// Exact Xiaomi MIX Fold 3 (SM8550) 400 kHz fast-mode timing from live_os3_fdt.dts
// (cci-clk-src = 0x23c3460 = 37.5 MHz).
constexpr CciTiming kBabylonCciFast400k = {
    0x26u, 0x38u, // thigh, tlow
    0x28u, 0x28u, // tsu_sto, tsu_sta
    0x16u, 0x23u, // thd_dat, thd_sta
    0x3eu,        // tbuf
    0x00u,        // scl_stretch_en
    0x06u, 0x03u  // trdhld, tsp
};

// Exact Xiaomi MIX Fold 3 (SM8550) 100 kHz standard-mode timing from live_os3_fdt.dts
// (i2c_freq_100Khz_cci0, cci-clk-src = 37.5 MHz).
constexpr CciTiming kBabylonCciStd100k = {
    0xc9u, 0xaeu, // thigh, tlow
    0xccu, 0xe7u, // tsu_sto, tsu_sta
    0x16u, 0xa2u, // thd_dat, thd_sta
    0xe3u,        // tbuf
    0x00u,        // scl_stretch_en
    0x06u, 0x03u  // trdhld, tsp
};

// PLL-free 100 kHz standard-mode timing for cci-clk-src = BI_TCXO (19.2 MHz, 52.08 ns/tick):
// thigh=84 (~4.38 us) + tlow=108 (~5.63 us) = 192 ticks (~10.0 us = 100 kHz).
constexpr CciTiming kBabylonCciTcxo100k = {
    0x54u, 0x6cu, // thigh, tlow
    0x54u, 0x60u, // tsu_sto, tsu_sta
    0x0cu, 0x54u, // thd_dat, thd_sta
    0x60u,        // tbuf
    0x00u,        // scl_stretch_en
    0x06u, 0x03u  // trdhld, tsp
};

enum class CciStatus : uint8_t {
    Ok = 0,
    InvalidArg,
    NotReady,
    QueueBusy,
    ResetTimeout,
    Timeout,
    Nack,
    BusError,
    ReadMismatch,
};

struct CciIo {
    void *ctx;
    uint32_t (*rd32)(void *ctx, uint32_t off);
    void (*wr32)(void *ctx, uint32_t off, uint32_t val);
    void (*udelay)(void *ctx, uint32_t us);
};

// Encode a CCI WRITE command sequence into 32-bit queue words:
//   word[0]: SET_PARAM (7-bit slaveAddr << 4) | 1
//   word[1..k]: WRITE (count << 4) | 9, followed by payload bytes packed little-endian
//   word[last]: REPORT | kCciReportIrq
// Returns total word count (0 on invalid arguments).
inline unsigned encodeCciWriteWords(uint8_t slaveAddr7,
                                    const uint8_t *bytes,
                                    unsigned count,
                                    uint32_t outWords[kCciMaxQueueWords]) {
    if (!bytes || count == 0u || count > kCciMaxWriteBytes || slaveAddr7 > 0x7fu || !outWords) {
        return 0u;
    }
    unsigned idx = 0u;
    outWords[idx++] = (uint32_t(slaveAddr7) << 4) | kCciCmdSetParam;

    // Pack command byte ((count << 4) | kCciCmdWrite) followed by `count` payload bytes
    // into little-endian 32-bit words (4 bytes per word).
    const unsigned totalBytes = 1u + count;
    const unsigned writeWords = (totalBytes + 3u) / 4u;
    for (unsigned w = 0u; w < writeWords; ++w) {
        uint32_t word = 0u;
        for (unsigned b = 0u; b < 4u; ++b) {
            const unsigned pos = w * 4u + b;
            uint8_t byteVal = 0u;
            if (pos == 0u) {
                byteVal = uint8_t((count << 4) | kCciCmdWrite);
            } else if (pos - 1u < count) {
                byteVal = bytes[pos - 1u];
            }
            word |= uint32_t(byteVal) << (b * 8u);
        }
        outWords[idx++] = word;
    }
    outWords[idx++] = kCciCmdReport | kCciReportIrq;
    return idx;
}

// Encode a CCI READ command sequence (queue 1):
//   word[0]: SET_PARAM (7-bit slaveAddr << 4) | 1
//   word[1]: READ (count << 4) | 10
inline unsigned encodeCciReadWords(uint8_t slaveAddr7,
                                   unsigned count,
                                   uint32_t outWords[2]) {
    if (count == 0u || count > kCciMaxReadBytes || slaveAddr7 > 0x7fu || !outWords) return 0u;
    outWords[0] = (uint32_t(slaveAddr7) << 4) | kCciCmdSetParam;
    outWords[1] = (uint32_t(count) << 4) | kCciCmdRead;
    return 2u;
}

// Unpack CCI read FIFO words into caller's byte buffer.
// Note: Qualcomm CCI prepends 1 address byte before the `count` data bytes inside the FIFO.
inline bool unpackCciReadFifo(const uint32_t *fifoWords,
                              unsigned fifoWordCount,
                              uint8_t *outBytes,
                              unsigned count) {
    if (!fifoWords || !outBytes || count == 0u || count > kCciMaxReadBytes) return false;
    const unsigned needWords = (count + 1u + 3u) / 4u; // 1 leading addr byte + count data bytes
    if (fifoWordCount < needWords) return false;
    for (unsigned i = 0u; i < count; ++i) {
        const unsigned bytePos = i + 1u; // skip leading address byte at pos 0
        outBytes[i] = uint8_t((fifoWords[bytePos / 4u] >> ((bytePos & 3u) * 8u)) & 0xffu);
    }
    return true;
}

struct CciController {
    CciIo    io;
    unsigned master;       // 0 or 1
    uint32_t hwVersion;
    uint32_t lastIrqStatus;
    uint32_t transfers;
    uint32_t errors;
    uint32_t resets;
    bool     ready;

    void resetState(const CciIo &ioOps, unsigned masterIdx) {
        io = ioOps;
        master = masterIdx & 1u;
        hwVersion = 0u;
        lastIrqStatus = 0u;
        transfers = 0u;
        errors = 0u;
        resets = 0u;
        ready = false;
    }

    void clearIrq(uint32_t bits) {
        io.wr32(io.ctx, kCciIrqClear, bits);
        io.wr32(io.ctx, kCciIrqGlobalClear, 1u);
    }

    bool waitIrqBits(uint32_t mask, uint32_t *outStatus) {
        for (unsigned step = 0u; step < kCciPollMaxSteps; ++step) {
            const uint32_t st = io.rd32(io.ctx, kCciIrqStatus);
            lastIrqStatus = st;
            if ((st & mask) != 0u) {
                if (outStatus) *outStatus = st;
                return true;
            }
            if (io.udelay) io.udelay(io.ctx, kCciPollStepUs);
        }
        if (outStatus) *outStatus = lastIrqStatus;
        return false;
    }

    bool queuesIdle() const {
        return io.rd32(io.ctx, cciCurCount(master, 0u)) == 0u &&
               io.rd32(io.ctx, cciCurCount(master, 1u)) == 0u;
    }

    void recoverMaster() {
        ++resets;
        io.wr32(io.ctx, kCciHaltReq, 1u << master);
        uint32_t st = 0u;
        (void)waitIrqBits(cciHaltAck(master), &st);
        clearIrq(0xffffffffu);
        io.wr32(io.ctx, kCciResetCmd, master ? kCciResetM1 : kCciResetM0);
        (void)waitIrqBits(kCciRstDone, &st);
        clearIrq(0xffffffffu);
    }

    CciStatus init(const CciTiming &t) {
        if (!io.rd32 || !io.wr32) return CciStatus::InvalidArg;
        hwVersion = io.rd32(io.ctx, kCciHwVersion);
        const uint32_t mask = cciRdDone(master) | cciQReport(master, 0u) | cciQReport(master, 1u) |
                              kCciRstDone | cciHaltAck(master) | cciErrors(master);
        io.wr32(io.ctx, kCciIrqMask, mask);
        clearIrq(0xffffffffu);
        io.wr32(io.ctx, kCciResetCmd, kCciResetAll);
        uint32_t st = 0u;
        if (!waitIrqBits(kCciRstDone, &st)) {
            ++errors;
            return CciStatus::ResetTimeout;
        }
        clearIrq(st);
        io.wr32(io.ctx, cciSclCtl(master), (uint32_t(t.thigh) << 16) | t.tlow);
        io.wr32(io.ctx, cciSdaCtl0(master), (uint32_t(t.tsuSto) << 16) | t.tsuSta);
        io.wr32(io.ctx, cciSdaCtl1(master), (uint32_t(t.thdDat) << 16) | t.thdSta);
        io.wr32(io.ctx, cciSdaCtl2(master), t.tbuf);
        io.wr32(io.ctx, cciMiscCtl(master), (uint32_t(t.stretch) << 8) | (uint32_t(t.trdhld) << 4) | t.tsp);
        ready = true;
        return CciStatus::Ok;
    }

    CciStatus writeBytes(uint8_t slaveAddr7, const uint8_t *bytes, unsigned count) {
        if (!ready) return CciStatus::NotReady;
        uint32_t words[kCciMaxQueueWords]{};
        const unsigned nWords = encodeCciWriteWords(slaveAddr7, bytes, count, words);
        if (nWords == 0u) return CciStatus::InvalidArg;
        if (!queuesIdle()) {
            ++errors;
            recoverMaster();
            return CciStatus::QueueBusy;
        }
        clearIrq(0xffffffffu);
        ++transfers;
        for (unsigned i = 0u; i < nWords; ++i) {
            io.wr32(io.ctx, cciLoad(master, 0u), words[i]);
        }
        io.wr32(io.ctx, cciExecCount(master, 0u), nWords);
        io.wr32(io.ctx, kCciQueueStart, 1u << (2u * master + 0u));

        uint32_t st = 0u;
        const uint32_t waitMask = cciQReport(master, 0u) | cciErrors(master);
        if (!waitIrqBits(waitMask, &st)) {
            ++errors;
            recoverMaster();
            return CciStatus::Timeout;
        }
        clearIrq(st);
        if ((st & cciErrors(master)) != 0u) {
            ++errors;
            const bool isNack = (st & (cciNack(master, 0u) | cciNack(master, 1u))) != 0u;
            recoverMaster();
            return isNack ? CciStatus::Nack : CciStatus::BusError;
        }
        return CciStatus::Ok;
    }

    CciStatus readReg(uint8_t slaveAddr7, uint16_t regAddr, unsigned regBytes, uint8_t *outBytes, unsigned count) {
        if (!ready) return CciStatus::NotReady;
        if ((regBytes != 1u && regBytes != 2u) || !outBytes || count == 0u || count > kCciMaxReadBytes) {
            return CciStatus::InvalidArg;
        }
        uint8_t addrBuf[2];
        if (regBytes == 2u) {
            addrBuf[0] = uint8_t(regAddr >> 8);
            addrBuf[1] = uint8_t(regAddr & 0xffu);
        } else {
            addrBuf[0] = uint8_t(regAddr & 0xffu);
        }
        const CciStatus wrSt = writeBytes(slaveAddr7, addrBuf, regBytes);
        if (wrSt != CciStatus::Ok) return wrSt;

        uint32_t rWords[2]{};
        const unsigned nWords = encodeCciReadWords(slaveAddr7, count, rWords);
        if (nWords == 0u) return CciStatus::InvalidArg;
        clearIrq(0xffffffffu);
        ++transfers;
        for (unsigned i = 0u; i < nWords; ++i) {
            io.wr32(io.ctx, cciLoad(master, 1u), rWords[i]);
        }
        io.wr32(io.ctx, cciExecCount(master, 1u), nWords);
        io.wr32(io.ctx, kCciQueueStart, 1u << (2u * master + 1u));

        uint32_t st = 0u;
        const uint32_t waitMask = cciRdDone(master) | cciErrors(master);
        if (!waitIrqBits(waitMask, &st)) {
            ++errors;
            recoverMaster();
            return CciStatus::Timeout;
        }
        clearIrq(st);
        if ((st & cciErrors(master)) != 0u) {
            ++errors;
            const bool isNack = (st & (cciNack(master, 0u) | cciNack(master, 1u))) != 0u;
            recoverMaster();
            return isNack ? CciStatus::Nack : CciStatus::BusError;
        }

        const unsigned needWords = (count + 1u + 3u) / 4u;
        const uint32_t level = io.rd32(io.ctx, cciReadLevel(master));
        if (level < needWords || level > 4u) {
            ++errors;
            return CciStatus::ReadMismatch;
        }
        uint32_t fifo[4]{};
        for (unsigned i = 0u; i < level; ++i) {
            fifo[i] = io.rd32(io.ctx, cciReadData(master));
        }
        if (!unpackCciReadFifo(fifo, level, outBytes, count)) {
            ++errors;
            return CciStatus::ReadMismatch;
        }
        return CciStatus::Ok;
    }

    CciStatus readReg16BE(uint8_t slaveAddr7, uint16_t regAddr, uint16_t *outVal) {
        if (!outVal) return CciStatus::InvalidArg;
        uint8_t b[2] = {};
        const CciStatus st = readReg(slaveAddr7, regAddr, 2u, b, 2u);
        if (st != CciStatus::Ok) return st;
        *outVal = uint16_t((uint16_t(b[0]) << 8) | b[1]);
        return CciStatus::Ok;
    }
};

} // namespace babylon_cam
