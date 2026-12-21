// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi MIX Fold 3 (babylon, SM8550 Spectra 680) Bare-Metal Camera Driver.
//
// Boot-arg gate: `babylon-camera=0|1|2|3|4` (DEFAULT 0 = ZERO hardware MMIO).
//   0: Safe off (registers BabylonCamera IOService with lazy ring; zero MMIO)
//   1: L1 read-only hardware survey (GCC/CAMCC/titan_top/CCI/CSID/SMMU SID 0x800)
//   2: L2 single-sensor power/MCLK/reset + CCI Chip ID probe (plus L1 survey)
//   3/4: Reserved for L3 CSIPHY/CSID-lite/IFE-lite SMMU DMA & L4 live ISP
//
// Strictly adheres to Gate A Babylon* rules:
//   - Zero weak external imports
//   - Zero ___chkstk_darwin
//   - Every function stack frame <= 512 B (all large structs static/member-owned)
//   - Single-base ISV=1 MMIO helpers only
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

#include "BabylonCameraAbi.h"
#include "BabylonCamCci.h"
#include "BabylonCamCore.h"
#include "BabylonCamL3.h"
#include "BabylonCamPower.h"
#include "BabylonCamUvcBridge.h"
extern "C" {
#include "ArmSmmu4KProgram.h"
#include "QcomRpmh.h"
#include "Sm8550AppsSmmu.h"
bool sm8550_apps_smmu_lock(void);
void sm8550_apps_smmu_unlock(void);
extern volatile uint32_t babylon_fold_closed;
}

#define BCAM_DC __attribute__((section("__DATA_CONST,__const")))

extern kmod_info_t g_kernel_kmod_info;
extern "C" void babylon_camera_static_init(void) __asm__("__GLOBAL__sub_I_BabylonCamera.cpp");

namespace {

using namespace babylon_cam;

static __attribute__((noinline)) uint32_t camRd32(volatile uint32_t *base, uint32_t off) {
    uint32_t v = 0u;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(base) + off;
    __asm__ volatile("ldr %w0, [%1]\n\tdsb ld" : "=r"(v) : "r"(addr) : "memory");
    return v;
}

static __attribute__((noinline)) void camWr32(volatile uint32_t *base, uint32_t off, uint32_t v) {
    const uintptr_t addr = reinterpret_cast<uintptr_t>(base) + off;
    __asm__ volatile("dsb st\n\tstr %w0, [%1]\n\tdsb sy" :: "r"(v), "r"(addr) : "memory");
}

static __attribute__((noinline)) uint64_t camRd64(volatile uint32_t *base, uint32_t off) {
    uint64_t v = 0u;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(base) + off;
    __asm__ volatile("ldr %0, [%1]\n\tdsb ld" : "=r"(v) : "r"(addr) : "memory");
    return v;
}

static __attribute__((noinline)) void camWr64(volatile uint32_t *base, uint32_t off, uint64_t v) {
    const uintptr_t addr = reinterpret_cast<uintptr_t>(base) + off;
    __asm__ volatile("dsb st\n\tstr %0, [%1]\n\tdsb sy" :: "r"(v), "r"(addr) : "memory");
}

static void camCleanInvToPoc(const void *start, size_t length) {
    uint64_t ctr = 0u;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = static_cast<uintptr_t>(4u) << ((ctr >> 16) & 15u);
    const uintptr_t begin = reinterpret_cast<uintptr_t>(start) & ~(line - 1u);
    const uintptr_t end = reinterpret_cast<uintptr_t>(start) + length;
    for (uintptr_t a = begin; a < end; a += line) {
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static uint64_t camNowNs() {
    uint64_t ns = 0u;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

struct MmRegion {
    IODeviceMemory *mem;
    IOMemoryMap    *map;
    volatile uint32_t *va;

    bool open(uint64_t pa, uint64_t len) {
        mem = IODeviceMemory::withRange(pa, len);
        if (!mem) return false;
        map = mem->map(kIOMapInhibitCache);
        if (!map) {
            mem->release();
            mem = nullptr;
            return false;
        }
        va = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
        return va != nullptr;
    }

    void close() {
        if (map) { map->release(); map = nullptr; }
        if (mem) { mem->release(); mem = nullptr; }
        va = nullptr;
    }
};

struct SurveyMaps {
    MmRegion gcc;
    MmRegion camcc;
    MmRegion smmu;
    MmRegion cci[3];
    MmRegion csid[2];
};

static uint32_t l1RdGcc(void *ctx, uint32_t off) {
    auto *m = static_cast<SurveyMaps *>(ctx);
    return m->gcc.va ? camRd32(m->gcc.va, off) : 0u;
}
static uint32_t l1RdCamCc(void *ctx, uint32_t off) {
    auto *m = static_cast<SurveyMaps *>(ctx);
    return m->camcc.va ? camRd32(m->camcc.va, off) : 0u;
}
static uint32_t l1RdCci(void *ctx, unsigned idx, uint32_t off) {
    auto *m = static_cast<SurveyMaps *>(ctx);
    if (idx >= 3u) return 0u;
    if (!m->cci[idx].va && !m->cci[idx].open(kCciBasePa[idx], kCciRegionBytes)) return 0u;
    return camRd32(m->cci[idx].va, off);
}
static uint32_t l1RdCsid(void *ctx, unsigned idx, uint32_t off) {
    auto *m = static_cast<SurveyMaps *>(ctx);
    if (idx >= 2u) return 0u;
    if (!m->csid[idx].va && !m->csid[idx].open(kCsidLiteBasePa[idx], 0x4000u)) return 0u;
    return camRd32(m->csid[idx].va, off);
}
static uint32_t l1RdSmmu(void *ctx, uint32_t off) {
    auto *m = static_cast<SurveyMaps *>(ctx);
    return m->smmu.va ? camRd32(m->smmu.va, off) : 0u;
}

static uint32_t cciMmRd(void *ctx, uint32_t off) {
    return camRd32(static_cast<volatile uint32_t *>(ctx), off);
}
static void cciMmWr(void *ctx, uint32_t off, uint32_t v) {
    camWr32(static_cast<volatile uint32_t *>(ctx), off, v);
}
static void camUdelay(void *, uint32_t us) {
    if (us >= 1000u) IOSleep(us / 1000u);
    if (us % 1000u)  IODelay(us % 1000u);
}

// SM8550 RPMh RSC & AOP cmd-db constants (matching VideoProbe.cpp / TouchProbe.cpp)
constexpr uint64_t kCamRscBasePa   = 0x17a20000ull;
constexpr uint64_t kCamRscBytes    = 0x10000ull;
constexpr uint64_t kCamCmdDbBasePa = 0x81c60000ull;
constexpr uint32_t kCamCmdDbBytes  = 0x20000u;
constexpr uint32_t kCamRscTcsOff   = 0xd00u;
constexpr unsigned kCamOwnedTcs    = 2u;
constexpr uint32_t kCamLevelNom    = 256u; // RPMH_REGULATOR_LEVEL_NOM

struct L2HwCtx {
    MmRegion tlmm;
    MmRegion rsc;
    uint8_t *cmdDb;
    QcomRscLayout rscLayout;
    QcomRpmhWrite rpmhWrites[32];
    CamCcState ccState;
    SensorRailState railState;
    uint8_t rpmhMask;
    uint8_t ldoMask;
    uint8_t mclkOk;
    bool rscReady;
};

static SurveyMaps gSurveyMaps;
static L2HwCtx gL2;

static uint32_t l2RdGcc(void *ctx, uint32_t off) {
    auto *m = static_cast<SurveyMaps *>(ctx);
    return m->gcc.va ? camRd32(m->gcc.va, off) : 0u;
}
static void l2WrGcc(void *ctx, uint32_t off, uint32_t v) {
    auto *m = static_cast<SurveyMaps *>(ctx);
    if (m->gcc.va) camWr32(m->gcc.va, off, v);
}
static uint32_t l2RdCamCc(void *ctx, uint32_t off) {
    auto *m = static_cast<SurveyMaps *>(ctx);
    return m->camcc.va ? camRd32(m->camcc.va, off) : 0u;
}
static void l2WrCamCc(void *ctx, uint32_t off, uint32_t v) {
    auto *m = static_cast<SurveyMaps *>(ctx);
    if (m->camcc.va) camWr32(m->camcc.va, off, v);
}
static uint32_t l2RdTlmm(void *ctx, uint32_t off) {
    auto *t = static_cast<L2HwCtx *>(ctx);
    return t->tlmm.va ? camRd32(t->tlmm.va, off) : 0u;
}
static void l2WrTlmm(void *ctx, uint32_t off, uint32_t v) {
    auto *t = static_cast<L2HwCtx *>(ctx);
    if (t->tlmm.va) camWr32(t->tlmm.va, off, v);
}

static __attribute__((noinline)) bool l2RpmhSend(const uint32_t *addrs, const uint32_t *vals, unsigned count) {
    if (!gL2.rscReady || !gL2.rsc.va || count == 0u || count > 4u) return false;
    if (!sm8550_apps_smmu_lock()) return false;
    const uint32_t bit = 1u << kCamOwnedTcs;
    const uint32_t stOff = kCamRscTcsOff + gL2.rscLayout.tcs_stride * kCamOwnedTcs + gL2.rscLayout.status;
    for (unsigned i = 0u; i < 200u; ++i) {
        if (camRd32(gL2.rsc.va, stOff) & 1u) break;
        IODelay(10u);
    }
    const uint32_t irqEn = camRd32(gL2.rsc.va, kCamRscTcsOff);
    camWr32(gL2.rsc.va, kCamRscTcsOff, irqEn | bit);
    const unsigned n = qcom_rpmh_active_request(&gL2.rscLayout, kCamOwnedTcs, addrs, vals, count,
                                                gL2.rpmhWrites, 32u);
    if (n == 0u) {
        sm8550_apps_smmu_unlock();
        return false;
    }
    for (unsigned i = 0u; i < n; ++i) {
        camWr32(gL2.rsc.va, kCamRscTcsOff + gL2.rpmhWrites[i].offset, gL2.rpmhWrites[i].value);
    }
    bool done = false;
    for (unsigned i = 0u; i < 1000u; ++i) {
        if (camRd32(gL2.rsc.va, kCamRscTcsOff + gL2.rscLayout.irq_status) & bit) {
            done = true;
            break;
        }
        IODelay(10u);
    }
    const unsigned m = qcom_rpmh_finish(&gL2.rscLayout, kCamOwnedTcs, gL2.rpmhWrites, 32u);
    for (unsigned i = 0u; i < m; ++i) {
        camWr32(gL2.rsc.va, kCamRscTcsOff + gL2.rpmhWrites[i].offset, gL2.rpmhWrites[i].value);
    }
    sm8550_apps_smmu_unlock();
    return done;
}

static __attribute__((noinline)) bool l2RpmhVoteCamss() {
    gL2.rpmhMask = 0u;
    gL2.rscReady = false;
    gL2.cmdDb = static_cast<uint8_t *>(IOMallocData(kCamCmdDbBytes));
    if (!gL2.cmdDb) return false;

    MmRegion dbw = {};
    if (!dbw.open(kCamCmdDbBasePa, kCamCmdDbBytes) || !gL2.rsc.open(kCamRscBasePa, kCamRscBytes)) {
        dbw.close();
        return false;
    }
    for (uint32_t i = 0u; i < kCamCmdDbBytes; i += 4u) {
        const uint32_t w = camRd32(dbw.va, i);
        memcpy(gL2.cmdDb + i, &w, 4u);
    }
    dbw.close();
    gL2.rscLayout = qcom_rsc_layout(camRd32(gL2.rsc.va, 0u));
    gL2.rscReady = true;

    static const char kMxc[]  BCAM_DC = "mxc.lvl";
    static const char kMmcx[] BCAM_DC = "mmcx.lvl";
    static const char kMx[]   BCAM_DC = "mx.lvl";
    static const char kMm1[]  BCAM_DC = "MM1";
    static const char kLde1[] BCAM_DC = "ldoe1";
    static const char kLde3[] BCAM_DC = "ldoe3";

    QcomRpmhResource res = {};
    uint32_t lvl = 0u;
    if (!qcom_cmd_db_find(gL2.cmdDb, kCamCmdDbBytes, kMxc, &res) &&
        !qcom_rpmh_level_index(&res, kCamLevelNom, &lvl) &&
        l2RpmhSend(&res.address, &lvl, 1u)) {
        gL2.rpmhMask |= 1u;
    }
    if (!qcom_cmd_db_find(gL2.cmdDb, kCamCmdDbBytes, kMmcx, &res) &&
        !qcom_rpmh_level_index(&res, kCamLevelNom, &lvl) &&
        l2RpmhSend(&res.address, &lvl, 1u)) {
        gL2.rpmhMask |= 2u;
    }
    if (!qcom_cmd_db_find(gL2.cmdDb, kCamCmdDbBytes, kMx, &res) &&
        !qcom_rpmh_level_index(&res, kCamLevelNom, &lvl) &&
        l2RpmhSend(&res.address, &lvl, 1u)) {
        gL2.rpmhMask |= 4u;
    }
    if (!qcom_cmd_db_find(gL2.cmdDb, kCamCmdDbBytes, kMm1, &res)) {
        const uint32_t mm1Vote = (1u << 30) | (1u << 29) | 1u;
        if (l2RpmhSend(&res.address, &mm1Vote, 1u)) gL2.rpmhMask |= 8u;
    }
    // Shared MIPI CSIPHY analog rails (ldoe1 0.88V, ldoe3 1.2V) - vote ON, NEVER disable!
    if (!qcom_cmd_db_find(gL2.cmdDb, kCamCmdDbBytes, kLde1, &res)) {
        const uint32_t a[3] = {res.address, res.address + 4u, res.address + 8u};
        const uint32_t v[3] = {880u, 1u, 7u};
        (void)l2RpmhSend(a, v, 3u);
    }
    if (!qcom_cmd_db_find(gL2.cmdDb, kCamCmdDbBytes, kLde3, &res)) {
        const uint32_t a[3] = {res.address, res.address + 4u, res.address + 8u};
        const uint32_t v[3] = {1200u, 1u, 7u};
        (void)l2RpmhSend(a, v, 3u);
    }
    IOSleep(2u);
    return (gL2.rpmhMask & 3u) == 3u;
}

static bool l2VrmSet(void *, const char *name, uint16_t mv, uint8_t vrmMode, bool enable) {
    if (!gL2.cmdDb || !gL2.rscReady || !name) return false;
    QcomRpmhResource res = {};
    if (qcom_cmd_db_find(gL2.cmdDb, kCamCmdDbBytes, name, &res) != QcomRpmhOk) return false;
    if (!enable) {
        const uint32_t addr = res.address + 4u;
        const uint32_t val = 0u;
        return l2RpmhSend(&addr, &val, 1u);
    }
    uint32_t addrs[3] = {res.address, res.address + 4u, res.address + 8u};
    uint32_t vals[3]  = {uint32_t(mv), 1u, uint32_t(vrmMode)};
    const unsigned cnt = vrmMode ? 3u : 2u;
    return l2RpmhSend(addrs, vals, cnt);
}

static bool l2HookRailsOn(void *ctx, const SensorHwSpec &spec) {
    auto *l2 = static_cast<L2HwCtx *>(ctx);
    SensorRailIo io = {l2, l2VrmSet, l2RdTlmm, l2WrTlmm, camUdelay};
    const bool ok = powerUpSensorRails(io, l2->railState, spec);
    l2->ldoMask = uint8_t((l2->railState.vrmOnMask & 0x1fu) | ((l2->railState.gpioOnMask & 0x7u) << 5));
    return ok;
}
static void l2HookRailsOff(void *ctx, const SensorHwSpec &) {
    auto *l2 = static_cast<L2HwCtx *>(ctx);
    SensorRailIo io = {l2, l2VrmSet, l2RdTlmm, l2WrTlmm, camUdelay};
    powerDownSensorRails(io, l2->railState);
}
static bool l2HookMclkOn(void *ctx, const SensorHwSpec &spec) {
    auto *l2 = static_cast<L2HwCtx *>(ctx);
    SensorRailIo rio = {l2, l2VrmSet, l2RdTlmm, l2WrTlmm, camUdelay};
    configureMclkPin(rio, l2->railState, spec, true);
    CamCcIo ccIo = {&gSurveyMaps, l2RdGcc, l2WrGcc, l2RdCamCc, l2WrCamCc, camUdelay};
    const bool ok = camCcEnableMclk(ccIo, l2->ccState, spec.mclkIndex);
    if (!ok) configureMclkPin(rio, l2->railState, spec, false);
    else l2->mclkOk = 1u;
    return ok;
}
static void l2HookMclkOff(void *ctx, const SensorHwSpec &spec) {
    auto *l2 = static_cast<L2HwCtx *>(ctx);
    CamCcIo ccIo = {&gSurveyMaps, l2RdGcc, l2WrGcc, l2RdCamCc, l2WrCamCc, camUdelay};
    camCcDisableMclk(ccIo, l2->ccState, spec.mclkIndex);
    SensorRailIo rio = {l2, l2VrmSet, l2RdTlmm, l2WrTlmm, camUdelay};
    configureMclkPin(rio, l2->railState, spec, false);
}
static void l2HookSetReset(void *ctx, const SensorHwSpec &spec, bool high) {
    auto *l2 = static_cast<L2HwCtx *>(ctx);
    SensorRailIo rio = {l2, l2VrmSet, l2RdTlmm, l2WrTlmm, camUdelay};
    setSensorResetPin(rio, l2->railState, spec, high);
}

// Single global driver state (kept static so no function ever puts large structs on stack).
struct DriverState {
    IOLock *lock;
    uint32_t hwLevel;
    uint32_t activeSensor;
    uint32_t streamState;
    uint32_t lastError;
    uint32_t l2SensorIdx;
    uint32_t l2AddrOverride;
    uint32_t l2RegOverride;
    uint32_t probedChipIds[kBabylonCamSensorCount];
    uint16_t l2RawIds[kBabylonCamSensorCount];
    uint32_t l2CciRev;
    uint8_t  l2SensorExplicit;
    uint8_t  l2RpmhMask;
    uint8_t  l2GccOk;
    uint8_t  l2TitanOk;
    uint8_t  l2CciClkOk;
    uint8_t  l2LdoMask;
    uint8_t  l2MclkOk;
    uint8_t  l2Err;
    // Phase 3.4B / 3.5 L3+L4 live capture telemetry & runtime orientation
    uint8_t  l3State;      // 0=idle, 1=starting, 2=streaming, 3=error
    uint8_t  l3Err;
    uint8_t  l3Sensor;
    uint8_t  l3MeanLuma;
    uint8_t  rotFront;     // 0=0, 1=90CW, 2=180, 3=270CW (default 3 for FrontInner/FrontOuter roll=270)
    uint8_t  rotRear;      // default 1 (90CW) for RearUW roll=90
    uint8_t  flipFront;    // 0/1 horizontal mirror override
    uint8_t  flipRear;
    uint32_t l3RxPkts;
    uint32_t l3SofCount;
    uint32_t l3BufDoneCount;
    uint32_t l3SmmuFsr;
    uint32_t l3Stalls;
    uint32_t l3RxErr;
    uint32_t l3RdiErr;
    uint32_t ispAvgUs;
    uint8_t *ringVa;
    L1SurveyReport survey;
    L2ProbeResult l2Result;
    BabylonCamStreamConfig streamCfg;
    BabylonCamStreamStatus streamStatus;
    BabylonCamControls controls;
    BabylonCamStats stats;
    bool surveyDone;
    bool l2Done;
    bool initialized;
    bool serviceRegistered;
    char diagLine[192];
};

static DriverState gCam;
static CciController gCci;

// Phase 3.4B static L3 capture context (kept static so stack frames stay <= 256 B)
struct L3CaptureCtx {
    volatile uint32_t running;
    volatile uint32_t stopReq;
    MmRegion gcc;
    MmRegion camcc;
    MmRegion smmu;
    MmRegion csiphy;
    MmRegion csid;
    MmRegion vfe;
    MmRegion cci;
    IOBufferMemoryDescriptor *tableMem;
    uint64_t *tableVa;
    uint64_t  tablePa;
    IOBufferMemoryDescriptor *bufMem[kL3PingPongSlots];
    uint8_t  *bufVa[kL3PingPongSlots];
    struct sm8550_apps_smmu_domain smmuDomain;
    ArmSmmu4KConfig        smmuCfg;
    ArmSmmu4KResult        smmuRes;
    ArmSmmu4KContextConfig smmuCtxCfg;
    ArmSmmu4KProgramResult smmuProgRes;
    ArmSmmu4KRange         smmuRanges[kL3MaxSmmuRanges];
    size_t                 smmuRangeCount;
    L3PingPongState        pingPong;
    SensorAeState          ae;
    L3StallRecoveryState   stall;
    IspLutRgb              ispLut;
    IOLock                *uvcFrameLock;
    volatile uint32_t      uvcMode;
    uint32_t               uvcCaptureAlive;
    uint32_t               uvcRawSeq;
    uint32_t               uvcLatestSlot;
    uint32_t               uvcReadingSlot;
    uint32_t               uvcRawW;
    uint32_t               uvcRawH;
    uint32_t               uvcRawStride;
    uint8_t                uvcBayerOrder;
    uint8_t                uvcSensorId;
    bool smmuBankEnabled;
    bool smmuRouted;
};

static L3CaptureCtx gL3;

// Persistent 3-worker + caller (4-slice) parallel ISP pool (static BSS only; zero per-frame alloc/spawn).
struct IspWorkerPool {
    IOLock        *lock;
    uint32_t       initDone;
    uint32_t       workerCount; // 0..3 persistent workers (+ caller = 1..4 slices)
    uint32_t       generation;
    uint32_t       stage;       // 1 = Stage 1 demosaic, 2 = Stage 2 halo-safe post-filter
    uint32_t       sliceCount;
    uint32_t       doneMask;
    IspFrameJob    job;
    IspSliceStats  sliceStats[kIspMaxSlices];
    IspPostScratch scratch[kIspMaxSlices];
    IspPostHalo    halo;
};

static IspWorkerPool gIspPool;

static void ispSliceWorkerThread(void *arg, wait_result_t) {
    const uint32_t sliceIdx = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg));
    uint32_t lastGen = 0u;
    for (;;) {
        IOLockLock(gIspPool.lock);
        while (gIspPool.generation == lastGen) {
            (void)IOLockSleep(gIspPool.lock, &gIspPool.generation, THREAD_UNINT);
        }
        lastGen = gIspPool.generation;
        const uint32_t stg = gIspPool.stage;
        const uint32_t cnt = gIspPool.sliceCount;
        IOLockUnlock(gIspPool.lock);

        if (sliceIdx < cnt) {
            if (stg == 1u) {
                ispRunStage1Slice(gIspPool.job, sliceIdx, cnt, gIspPool.sliceStats[sliceIdx]);
            } else if (stg == 2u) {
                ispRunStage2Slice(gIspPool.job, sliceIdx, cnt, gIspPool.halo, gIspPool.scratch[sliceIdx]);
            }
        }

        IOLockLock(gIspPool.lock);
        gIspPool.doneMask |= (1u << sliceIdx);
        const uint32_t wantMask = ((1u << cnt) - 1u) & ~1u;
        if ((gIspPool.doneMask & wantMask) == wantMask) {
            IOLockWakeup(gIspPool.lock, &gIspPool.doneMask, true);
        }
        IOLockUnlock(gIspPool.lock);
    }
}

static __attribute__((noinline)) void ensureIspPoolStarted() {
    if (__atomic_load_n(&gIspPool.initDone, __ATOMIC_ACQUIRE) != 0u) return;
    if (!gIspPool.lock) gIspPool.lock = IOLockAlloc();
    if (!gIspPool.lock) return;
    IOLockLock(gIspPool.lock);
    if (gIspPool.initDone == 0u) {
        uint32_t spawned = 0u;
        for (uint32_t s = 1u; s < kIspMaxSlices; ++s) {
            thread_t thr = nullptr;
            if (kernel_thread_start(ispSliceWorkerThread, reinterpret_cast<void *>(static_cast<uintptr_t>(s)), &thr) == KERN_SUCCESS && thr) {
                thread_deallocate(thr);
                ++spawned;
            } else {
                break;
            }
        }
        gIspPool.workerCount = spawned;
        __atomic_store_n(&gIspPool.initDone, 1u, __ATOMIC_RELEASE);
    }
    IOLockUnlock(gIspPool.lock);
}

static __attribute__((noinline)) bool runIspParallel(const uint8_t *rawIn,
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
                                                     uint32_t *outRMean,
                                                     uint32_t *outGMean,
                                                     uint32_t *outBMean,
                                                     uint8_t rot90,
                                                     bool mirrorX,
                                                     const IspLutRgb *lut,
                                                     bool doPost) {
    ensureIspPoolStarted();
    const uint64_t t0 = camNowNs();
    if (!ispPrepareFrameJob(gIspPool.job, rawIn, rawBytes, rawW, rawH, rawStride,
                            p, outPixFmt, outW, outH, outBuf, outCap, rot90, mirrorX, lut, doPost)) {
        return false;
    }
    const uint32_t nSlices = (gIspPool.lock && gIspPool.workerCount > 0u && outH >= 64u)
                                 ? (1u + gIspPool.workerCount)
                                 : 1u;
    const uint32_t wantMask = ((1u << nSlices) - 1u) & ~1u;

    // Stage 1: 4-slice parallel 3x3 Bayer demosaic + rot/mirror + Gamma 2.2 LUT
    if (nSlices > 1u) {
        IOLockLock(gIspPool.lock);
        gIspPool.stage      = 1u;
        gIspPool.sliceCount = nSlices;
        gIspPool.doneMask   = 0u;
        ++gIspPool.generation;
        IOLockWakeup(gIspPool.lock, &gIspPool.generation, false);
        IOLockUnlock(gIspPool.lock);

        ispRunStage1Slice(gIspPool.job, 0u, nSlices, gIspPool.sliceStats[0]);

        IOLockLock(gIspPool.lock);
        while ((gIspPool.doneMask & wantMask) != wantMask) {
            (void)IOLockSleep(gIspPool.lock, &gIspPool.doneMask, THREAD_UNINT);
        }
        IOLockUnlock(gIspPool.lock);
    } else {
        ispRunStage1Slice(gIspPool.job, 0u, 1u, gIspPool.sliceStats[0]);
    }
    ispReduceSliceStats(gIspPool.sliceStats, nSlices, outW, outH,
                        outLumaMean, outRMean, outGMean, outBMean);

    // Stage 2: halo-snapshot + 4-slice parallel bit-exact NV12/YUY2 post-filter
    if (doPost && (outPixFmt == kBabylonCamPixFmtNV12 || outPixFmt == kBabylonCamPixFmtYUY2) &&
        outW <= sizeof(gIspPool.scratch[0].row0)) {
        if (nSlices > 1u) {
            ispSnapshotPostHalo(gIspPool.job, nSlices, gIspPool.halo);
            IOLockLock(gIspPool.lock);
            gIspPool.stage      = 2u;
            gIspPool.sliceCount = nSlices;
            gIspPool.doneMask   = 0u;
            ++gIspPool.generation;
            IOLockWakeup(gIspPool.lock, &gIspPool.generation, false);
            IOLockUnlock(gIspPool.lock);

            ispRunStage2Slice(gIspPool.job, 0u, nSlices, gIspPool.halo, gIspPool.scratch[0]);

            IOLockLock(gIspPool.lock);
            while ((gIspPool.doneMask & wantMask) != wantMask) {
                (void)IOLockSleep(gIspPool.lock, &gIspPool.doneMask, THREAD_UNINT);
            }
            IOLockUnlock(gIspPool.lock);
        } else {
            ispRunStage2Slice(gIspPool.job, 0u, 1u, gIspPool.halo, gIspPool.scratch[0]);
        }
    }

    const uint64_t dtNs = camNowNs() - t0;
    const uint32_t dtUs = static_cast<uint32_t>(dtNs / 1000ull);
    const uint32_t prev = __atomic_load_n(&gCam.ispAvgUs, __ATOMIC_RELAXED);
    const uint32_t nextAvg = prev ? ((prev * 7u + dtUs + 4u) >> 3) : dtUs;
    __atomic_store_n(&gCam.ispAvgUs, nextAvg, __ATOMIC_RELAXED);
    return true;
}

static void formatDiagLocked() {
    static const char kFmtOff[] BCAM_DC = "lvl=0 (off,0-mmio) st=%u sens=%u fr=%llu";
    static const char kFmtL1[]  BCAM_DC = "lvl=1 titan=%u cciM=0x%x csidM=0x%x smmu=%u(0x%x) cci0=0x%x err=%u";
    static const char kFmtL2[]  BCAM_DC = "lvl=%u s=%u rpmh=0x%x gcc=%u titan=%u cciClk=%u ldo=0x%x mclk=%u cciRev=0x%x id=0x%04x(uw=%04x fi=%04x fo=%04x rm=%04x) err=%u";
    static const char kFmtL3[]  BCAM_DC = "lvl=%u uw=%04x fi=%04x fo=%04x rm=%04x l3=%u(s=%u e=%u st=%u) pkt=%u sof=%u wm=%u fr=%llu lum=%u dg=%u rot=%u,%u err=%x/%x smmu=%u(0x%x)";
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
    if (gCam.hwLevel == kBabylonCamLevelOff) {
        snprintf(gCam.diagLine, sizeof(gCam.diagLine), kFmtOff,
                 gCam.streamState, gCam.activeSensor,
                 static_cast<unsigned long long>(gCam.stats.framesProduced));
        return;
    }
    if (gCam.hwLevel == kBabylonCamLevelSurvey) {
        snprintf(gCam.diagLine, sizeof(gCam.diagLine), kFmtL1,
                 static_cast<unsigned>(gCam.survey.titanTopOn),
                 static_cast<unsigned>(gCam.survey.cciClockedMask),
                 static_cast<unsigned>(gCam.survey.csidClockedMask),
                 static_cast<unsigned>(gCam.survey.smmuCamSmrCount),
                 gCam.survey.smmuFirstSmrVal,
                 gCam.survey.cciHwVersion[0],
                 static_cast<unsigned>(gCam.l2Err));
        return;
    }
    const uint16_t uwId = gCam.probedChipIds[kBabylonCamSensorRearUW] ? uint16_t(gCam.probedChipIds[kBabylonCamSensorRearUW]) : gCam.l2RawIds[kBabylonCamSensorRearUW];
    const uint16_t fiId = gCam.probedChipIds[kBabylonCamSensorFrontInner] ? uint16_t(gCam.probedChipIds[kBabylonCamSensorFrontInner]) : gCam.l2RawIds[kBabylonCamSensorFrontInner];
    const uint16_t foId = gCam.probedChipIds[kBabylonCamSensorFrontOuter] ? uint16_t(gCam.probedChipIds[kBabylonCamSensorFrontOuter]) : gCam.l2RawIds[kBabylonCamSensorFrontOuter];
    const uint16_t rmId = gCam.probedChipIds[kBabylonCamSensorRearMain] ? uint16_t(gCam.probedChipIds[kBabylonCamSensorRearMain]) : gCam.l2RawIds[kBabylonCamSensorRearMain];
    if (gCam.hwLevel >= kBabylonCamLevelDmaRaw) {
        snprintf(gCam.diagLine, sizeof(gCam.diagLine), kFmtL3,
                 gCam.hwLevel,
                 static_cast<unsigned>(uwId),
                 static_cast<unsigned>(fiId),
                 static_cast<unsigned>(foId),
                 static_cast<unsigned>(rmId),
                 static_cast<unsigned>(gCam.l3State),
                 static_cast<unsigned>(gCam.l3Sensor),
                 static_cast<unsigned>(gCam.l3Err),
                 gCam.l3Stalls,
                 gCam.l3RxPkts,
                 gCam.l3SofCount,
                 gCam.l3BufDoneCount,
                 static_cast<unsigned long long>(gCam.stats.framesProduced),
                 static_cast<unsigned>(gCam.l3MeanLuma),
                 static_cast<unsigned>(gL3.ae.digGainQ8),
                 static_cast<unsigned>(gCam.rotFront),
                 static_cast<unsigned>(gCam.rotRear),
                 gCam.l3RxErr,
                 gCam.l3RdiErr,
                 static_cast<unsigned>(gCam.stats.smmuFaults),
                 gCam.l3SmmuFsr);
        return;
    }
    snprintf(gCam.diagLine, sizeof(gCam.diagLine), kFmtL2,
             gCam.hwLevel,
             gCam.l2SensorIdx,
             static_cast<unsigned>(gCam.l2RpmhMask),
             static_cast<unsigned>(gCam.l2GccOk),
             static_cast<unsigned>(gCam.l2TitanOk),
             static_cast<unsigned>(gCam.l2CciClkOk),
             static_cast<unsigned>(gCam.l2LdoMask),
             static_cast<unsigned>(gCam.l2MclkOk),
             gCam.l2CciRev,
             static_cast<unsigned>(gCam.l2Result.chipId),
             static_cast<unsigned>(uwId),
             static_cast<unsigned>(fiId),
             static_cast<unsigned>(foId),
             static_cast<unsigned>(rmId),
             static_cast<unsigned>(gCam.l2Err));
#pragma clang diagnostic pop
}

static __attribute__((noinline)) void runL2ProbeLocked() {
    gCam.l2Err = 0u;
    gCam.l2RpmhMask = 0u;
    gCam.l2GccOk = 0u;
    gCam.l2TitanOk = 0u;
    gCam.l2CciClkOk = 0u;
    gCam.l2LdoMask = 0u;
    gCam.l2MclkOk = 0u;
    gCam.l2CciRev = 0u;
    memset(&gL2, 0, sizeof(gL2));

    if (!l2RpmhVoteCamss()) {
        gCam.l2RpmhMask = gL2.rpmhMask;
        gCam.l2Err = 10u; // RPMh mxc/mmcx vote failed
        goto cleanup;
    }
    gCam.l2RpmhMask = gL2.rpmhMask;

    {
        CamCcIo ccIo = {&gSurveyMaps, l2RdGcc, l2WrGcc, l2RdCamCc, l2WrCamCc, camUdelay};
        if (!camCcEnableTitanTop(ccIo, gL2.ccState)) {
            gCam.l2GccOk = gL2.ccState.gccEnabled;
            gCam.l2TitanOk = gL2.ccState.titanTopOn;
            gCam.l2Err = uint8_t(20u + gL2.ccState.failedStep);
            goto cleanup;
        }
        gCam.l2GccOk = gL2.ccState.gccEnabled;
        gCam.l2TitanOk = gL2.ccState.titanTopOn;

        if (!gL2.tlmm.open(kTlmmBasePa, 0x100000u)) {
            gCam.l2Err = 40u;
            camCcDisableTitanTop(ccIo, gL2.ccState);
            goto cleanup;
        }

        uint8_t list[4] = {kBabylonCamSensorRearUW, kBabylonCamSensorFrontInner, kBabylonCamSensorFrontOuter, kBabylonCamSensorRearMain};
        unsigned count = 4u;
        if (gCam.l2SensorExplicit && gCam.l2SensorIdx < kBabylonCamSensorCount) {
            list[0] = static_cast<uint8_t>(gCam.l2SensorIdx);
            count = 1u;
        }

        bool anyOk = false;
        for (unsigned i = 0u; i < count; ++i) {
            const uint8_t sIdx = list[i];
            const SensorHwSpec &spec = kBabylonSensors[sIdx];
            if (!getCciPins(spec.cciIndex, spec.cciMaster).supported) continue;

            if (!camCcEnableCci(ccIo, gL2.ccState, spec.cciIndex)) {
                if (!anyOk) gCam.l2Err = uint8_t(20u + gL2.ccState.failedStep);
                continue;
            }
            gCam.l2CciClkOk = 1u;

            if (!gSurveyMaps.cci[spec.cciIndex].va &&
                !gSurveyMaps.cci[spec.cciIndex].open(kCciBasePa[spec.cciIndex], kCciRegionBytes)) {
                camCcDisableCci(ccIo, gL2.ccState, spec.cciIndex);
                if (!anyOk) gCam.l2Err = 41u;
                continue;
            }
            const uint32_t rev = camRd32(gSurveyMaps.cci[spec.cciIndex].va, kCciHwVersion);
            if (!gCam.l2CciRev && rev) gCam.l2CciRev = rev;

            gL2.railState = {};
            gL2.ldoMask = 0u;
            gL2.mclkOk = 0u;
            SensorRailIo rio = {&gL2, l2VrmSet, l2RdTlmm, l2WrTlmm, camUdelay};
            configureCciPins(rio, gL2.railState, spec);

            CciIo cciIo = {const_cast<uint32_t *>(gSurveyMaps.cci[spec.cciIndex].va), cciMmRd, cciMmWr, camUdelay};
            gCci.resetState(cciIo, spec.cciMaster);
            L2PowerHooks pwr = {&gL2, l2HookRailsOn, l2HookRailsOff, l2HookMclkOn, l2HookMclkOff, l2HookSetReset, camUdelay};
            L2ProbeResult res = probeSensorIdL2(spec,
                                                static_cast<uint8_t>(gCam.l2AddrOverride & 0x7fu),
                                                static_cast<uint16_t>(gCam.l2RegOverride & 0xffffu),
                                                pwr, gCci, kBabylonCciTcxo100k);
            if (res.stepFailed == 5u && res.cciStatus == CciStatus::Nack) {
                IOSleep(10u);
                res = probeSensorIdL2(spec,
                                      static_cast<uint8_t>(gCam.l2AddrOverride & 0x7fu),
                                      static_cast<uint16_t>(gCam.l2RegOverride & 0xffffu),
                                      pwr, gCci, kBabylonCciTcxo100k);
            }
            restoreCciPins(rio, gL2.railState);
            gSurveyMaps.cci[spec.cciIndex].close();
            camCcDisableCci(ccIo, gL2.ccState, spec.cciIndex);

            gCam.stats.cciTransfers += gCci.transfers;
            gCam.stats.cciErrors += gCci.errors;
            if (gL2.ldoMask) gCam.l2LdoMask = gL2.ldoMask;
            if (gL2.mclkOk) gCam.l2MclkOk = 1u;
            if (res.chipId != 0u && res.chipId != 0xffffu) {
                gCam.l2RawIds[sIdx] = res.chipId;
            }

            if (res.stepFailed == 0u && res.chipId != 0u) {
                gCam.probedChipIds[sIdx] = res.chipId;
                if (!anyOk) {
                    gCam.l2SensorIdx = sIdx;
                    gCam.l2Result = res;
                    gCam.l2Err = 0u;
                    anyOk = true;
                }
            } else if (!anyOk && i == 0u) {
                gCam.l2SensorIdx = sIdx;
                gCam.l2Result = res;
                gCam.l2Err = res.stepFailed;
            }
            if (i + 1u < count) IOSleep(10u);
        }
        camCcDisableTitanTop(ccIo, gL2.ccState);
    }

cleanup:
    gL2.tlmm.close();
    gL2.rsc.close();
    if (gL2.cmdDb) {
        IOFreeData(gL2.cmdDb, kCamCmdDbBytes);
        gL2.cmdDb = nullptr;
    }
    gL2.rscReady = false;
    gCam.l2Done = true;
}

static uint32_t l3SmmuRd32(void *, uint32_t off) {
    return gL3.smmu.va ? camRd32(gL3.smmu.va, off) : 0u;
}
static void l3SmmuWr32(void *, uint32_t off, uint32_t v) {
    if (gL3.smmu.va) camWr32(gL3.smmu.va, off, v);
}
static int l3KitRd32(void *, size_t at, uint32_t *out) {
    if (!gL3.smmu.va || at + 4u > SM8550_APPS_SMMU_SIZE || !out) return 1;
    *out = camRd32(gL3.smmu.va, static_cast<uint32_t>(at));
    return 0;
}
static int l3KitRd64(void *, size_t at, uint64_t *out) {
    if (!gL3.smmu.va || at + 8u > SM8550_APPS_SMMU_SIZE || (at & 7u) || !out) return 1;
    *out = camRd64(gL3.smmu.va, static_cast<uint32_t>(at));
    return 0;
}
static int l3KitWr32(void *, size_t at, uint32_t v) {
    if (!gL3.smmu.va || at + 4u > SM8550_APPS_SMMU_SIZE) return 1;
    camWr32(gL3.smmu.va, static_cast<uint32_t>(at), v);
    return 0;
}
static int l3KitWr64(void *, size_t at, uint64_t v) {
    if (!gL3.smmu.va || at + 8u > SM8550_APPS_SMMU_SIZE || (at & 7u)) return 1;
    camWr64(gL3.smmu.va, static_cast<uint32_t>(at), v);
    return 0;
}
static int l3KitBarrier(void *) {
    __asm__ volatile("dsb sy" ::: "memory");
    return 0;
}

static uint32_t l3MmRd(void *ctx, uint32_t off) {
    return camRd32(static_cast<volatile uint32_t *>(ctx), off);
}
static void l3MmWr(void *ctx, uint32_t off, uint32_t v) {
    camWr32(static_cast<volatile uint32_t *>(ctx), off, v);
}

static uint64_t l3NextPhysSeg(void *ctx, uint64_t offset, uint64_t *lenOut) {
    auto *mem = static_cast<IOBufferMemoryDescriptor *>(ctx);
    IOByteCount segLen = 0u;
    const addr64_t pa = mem->getPhysicalSegment(offset, &segLen, kIOMemoryMapperNone);
    if (lenOut) *lenOut = static_cast<uint64_t>(segLen);
    return static_cast<uint64_t>(pa);
}

static __attribute__((noinline)) void l3SmmuTeardown() {
    const struct sm8550_apps_smmu_io sio = {nullptr, l3SmmuRd32, l3SmmuWr32};
    const ArmSmmu4KIo kit = {nullptr, static_cast<size_t>(SM8550_APPS_SMMU_SIZE),
                             l3KitRd32, l3KitRd64, l3KitWr32, l3KitWr64, l3KitBarrier};
    if ((gL3.smmuRouted || gL3.smmuBankEnabled) && gL3.smmu.va && sm8550_apps_smmu_lock()) {
        if (gL3.smmuRouted) {
            sm8550_apps_smmu_unroute(&sio, &gL3.smmuDomain);
            gL3.smmuRouted = false;
        }
        if (gL3.smmuBankEnabled) {
            (void)ArmSmmu4KDisableOwnedContext(&kit, gL3.smmuDomain.bank, &gL3.smmuCtxCfg, 1000u, &gL3.smmuProgRes);
            gL3.smmuBankEnabled = false;
        }
        sm8550_apps_smmu_unlock();
    }
    for (unsigned i = 0u; i < kL3PingPongSlots; ++i) {
        if (gL3.bufMem[i]) {
            gL3.bufMem[i]->complete(kIODirectionInOut);
            gL3.bufMem[i]->release();
            gL3.bufMem[i] = nullptr;
            gL3.bufVa[i] = nullptr;
        }
    }
    gL3.smmuRangeCount = 0u;
    // Retain gL3.tableMem (96 KiB contiguous pool) across stream stop/start so
    // page-table reallocation can never fail under physical memory fragmentation.
    gL3.smmu.close();
}

static __attribute__((noinline)) bool l3SmmuSetup() {
    if (!gL3.smmu.open(SM8550_APPS_SMMU_BASE, SM8550_APPS_SMMU_SIZE)) {
        gCam.l3Err = 50u;
        return false;
    }
    static const uint8_t kOas[6] BCAM_DC = {32u, 36u, 40u, 42u, 44u, 48u};
    const uint32_t id2 = camRd32(gL3.smmu.va, 0x28u);
    const unsigned oasCode = (id2 >> 4) & 0xfu;
    const unsigned outBits = (oasCode < 6u) ? kOas[oasCode] : 0u;
    if (!outBits) {
        gCam.l3Err = 51u;
        return false;
    }
    const uint64_t outputLimit = (outBits >= 64u) ? 0ull : (uint64_t(1u) << outBits);
    const uint64_t physMask = ((uint64_t(1u) << outBits) - 1ull) & ~uint64_t(4095u);

    // Lazily allocate 24 x 4 KiB contiguous page-table pool (96 KiB) ONCE and reuse it.
    if (!gL3.tableMem) {
        const IOOptionBits tblOpts = static_cast<IOOptionBits>(kIODirectionInOut) |
                                     static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous);
        IOBufferMemoryDescriptor *tbl = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, tblOpts, kL3SmmuTablePages * 4096u, physMask);
        if (!tbl) {
            gCam.l3Err = 52u;
            return false;
        }
        if (tbl->prepare(kIODirectionInOut) != kIOReturnSuccess) {
            tbl->release();
            gCam.l3Err = 52u;
            return false;
        }
        IOByteCount segLen = 0u;
        const uint64_t pa = tbl->getPhysicalSegment(0u, &segLen, kIOMemoryMapperNone);
        uint64_t *va = static_cast<uint64_t *>(tbl->getBytesNoCopy());
        if (!pa || !va || segLen < kL3SmmuTablePages * 4096u) {
            tbl->complete(kIODirectionInOut);
            tbl->release();
            gCam.l3Err = 53u;
            return false;
        }
        gL3.tableMem = tbl;
        gL3.tablePa = pa;
        gL3.tableVa = va;
    }
    memset(gL3.tableVa, 0, kL3SmmuTablePages * 4096u);

    // Allocate 3 x 7 MiB NON-CONTIGUOUS scatter-gather DMA buffers so fragmented RAM
    // never causes l3Err=54 (matching VideoProbe.cpp pageable+prepare pattern for outBits>=36).
    gL3.pingPong.init(kCamSmmuIovaBase);
    gL3.smmuRangeCount = 0u;
    for (unsigned i = 0u; i < kL3PingPongSlots; ++i) {
        IOBufferMemoryDescriptor *mem = (outBits >= 36u)
            ? IOBufferMemoryDescriptor::inTaskWithOptions(
                  kernel_task,
                  static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPageable),
                  kL3SlotAllocBytes,
                  4096u)
            : IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
                  kernel_task,
                  static_cast<IOOptionBits>(kIODirectionInOut),
                  kL3SlotAllocBytes,
                  physMask);
        if (!mem) {
            gCam.l3Err = 54u;
            return false;
        }
        if (mem->prepare(kIODirectionInOut) != kIOReturnSuccess) {
            mem->release();
            gCam.l3Err = 54u;
            return false;
        }
        gL3.bufMem[i] = mem;
        gL3.bufVa[i] = static_cast<uint8_t *>(mem->getBytesNoCopy());
        if (!gL3.bufVa[i]) {
            gCam.l3Err = 55u;
            return false;
        }
        memset(gL3.bufVa[i], 0, kL3SlotAllocBytes);
        camCleanInvToPoc(gL3.bufVa[i], kL3SlotAllocBytes);
        if (!l3CollectSlotScatterRanges(gL3.pingPong.iova[i], kL3SlotAllocBytes, outputLimit,
                                        mem, l3NextPhysSeg,
                                        gL3.smmuRanges, kL3MaxSmmuRanges, gL3.smmuRangeCount)) {
            gCam.l3Err = 55u;
            return false;
        }
    }
    for (size_t r = 0u; r < gL3.smmuRangeCount; ++r) {
        gL3.smmuRanges[r].permissions = ArmSmmu4KRead | ArmSmmu4KWrite;
        gL3.smmuRanges[r].writeback = 1u;
        gL3.smmuRanges[r].shareability = 3u;
    }

    gL3.smmuCfg = {32u, outBits, gL3.tablePa, kL3SmmuLeafBudget};
    gL3.smmuRes = {};
    if (ArmSmmu4KBuild(&gL3.smmuCfg, gL3.smmuRanges, gL3.smmuRangeCount, gL3.tableVa, kL3SmmuTablePages, &gL3.smmuRes) != ArmSmmu4KSuccess) {
        gCam.l3Err = 56u;
        return false;
    }
    camCleanInvToPoc(gL3.tableVa, kL3SmmuTablePages * 4096u);

    const uint16_t sids[2] = {kCamSmmuSid, static_cast<uint16_t>(kCamSmmuSid | kCamSmmuSidMask)};
    const struct sm8550_apps_smmu_io sio = {nullptr, l3SmmuRd32, l3SmmuWr32};
    const ArmSmmu4KIo kit = {nullptr, static_cast<size_t>(SM8550_APPS_SMMU_SIZE),
                             l3KitRd32, l3KitRd64, l3KitWr32, l3KitWr64, l3KitBarrier};
    if (!sm8550_apps_smmu_lock()) {
        gCam.l3Err = 57u;
        return false;
    }
    int rc = sm8550_apps_smmu_pick(&sio, sids, 2u, &gL3.smmuDomain);
    if (rc == 0) {
        gL3.smmuCtxCfg = {&gL3.smmuCfg, nullptr, &gL3.smmuRes, nullptr,
                          gL3.smmuDomain.id0, gL3.smmuDomain.id2, gL3.smmuDomain.asid,
                          0u, 0u, 0u, 0u};
        if (ArmSmmu4KProgramDisabledContext(&kit, gL3.smmuDomain.bank, &gL3.smmuCtxCfg, 1000u, &gL3.smmuProgRes) != ArmSmmu4KSuccess) {
            rc = -5;
        } else {
            gL3.smmuBankEnabled = true;
            rc = sm8550_apps_smmu_route(&sio, &gL3.smmuDomain);
            if (rc == 0) gL3.smmuRouted = true;
        }
    }
    sm8550_apps_smmu_unlock();
    if (rc != 0) {
        gCam.l3Err = 58u;
        return false;
    }
    return true;
}

static __attribute__((noinline)) void l3CommitFrame(const uint8_t *rawBuf,
                                                    uint32_t rawW,
                                                    uint32_t rawH,
                                                    uint32_t rawStride,
                                                    uint8_t bayerOrder,
                                                    uint8_t sensorId) {
    IOLockLock(gCam.lock);
    if (gCam.streamState != kBabylonCamStateStreaming || !gCam.ringVa) {
        IOLockUnlock(gCam.lock);
        return;
    }
    const BabylonCamStreamConfig cfg = gCam.streamCfg;
    const BabylonCamStreamStatus st = gCam.streamStatus;
    const BabylonCamControls ctrl = gCam.controls;
    const bool isFront = (sensorId <= kBabylonCamSensorFrontOuter);
    const uint8_t rot90 = isFront ? gCam.rotFront : gCam.rotRear;
    const bool mirrorX = isFront ? (gCam.flipFront != 0u) : (gCam.flipRear != 0u);
    auto *hdr = reinterpret_cast<BabylonCamRingHeader *>(gCam.ringVa);
    uint64_t nextSeq = 0u;
    const uint32_t slot = babylon_cam_ring_begin_write(hdr, &nextSeq);
    uint8_t *dst = gCam.ringVa + babylon_cam_ring_slot_offset(slot);
    IOLockUnlock(gCam.lock);

    IspParams isp{};
    isp.blackLevel = 64u;
    isp.rGainQ10 = ctrl.awbEnable ? gL3.ae.rGainQ10 : static_cast<uint16_t>(ctrl.rGainQ10);
    isp.gGainQ10 = 1024u;
    isp.bGainQ10 = ctrl.awbEnable ? gL3.ae.bGainQ10 : static_cast<uint16_t>(ctrl.bGainQ10);
    isp.bayer = static_cast<BayerOrder>(bayerOrder & 3u);

    uint32_t lumaMean = 0u, rMean = 0u, gMean = 0u, bMean = 0u;
    bool ok = false;
    if (cfg.pixelFormat == kBabylonCamPixFmtRAW10) {
        const size_t copyBytes = size_t(rawStride) * rawH;
        if (copyBytes <= BABYLON_CAM_SLOT_BYTES) {
            memcpy(dst, rawBuf, copyBytes);
            ok = true;
        }
    } else {
        buildIspLutRgb(isp, gL3.ae.digGainQ8, gL3.ispLut);
        ok = runIspParallel(rawBuf, kL3SlotAllocBytes, rawW, rawH, rawStride,
                            isp, cfg.pixelFormat, cfg.width, cfg.height,
                            dst, BABYLON_CAM_SLOT_BYTES, &lumaMean, &rMean, &gMean, &bMean,
                            rot90, mirrorX, &gL3.ispLut, true);
    }

    IOLockLock(gCam.lock);
    if (ok && gCam.ringVa && gCam.streamState == kBabylonCamStateStreaming) {
        BabylonCamSlotMeta &meta = hdr->slots[slot];
        meta.sequence = nextSeq;
        meta.timestampNs = camNowNs();
        meta.sensorId = sensorId;
        meta.pixelFormat = st.pixelFormat;
        meta.width = st.width;
        meta.height = st.height;
        meta.stride = st.stride;
        meta.uvOffset = st.uvOffset;
        meta.uvStride = st.uvStride;
        meta.payloadBytes = st.payloadBytes;
        meta.exposureUs = uint32_t(gL3.ae.exposureLines) * 10u;
        meta.gainX100 = (uint32_t(gL3.ae.gainReg) * 100u) >> 8;
        meta.flags = kBabylonCamFrameFlagValid |
                     ((sensorId <= kBabylonCamSensorFrontOuter) ? kBabylonCamFrameFlagMirrored : 0u);
        meta.reserved = 0u;
        babylon_cam_ring_commit_write(hdr, nextSeq);
        gCam.stats.framesProduced = nextSeq;
        gCam.stats.framesDropped = hdr->droppedFrames;
        gCam.stats.lastSofNs = meta.timestampNs;
        gCam.l3MeanLuma = static_cast<uint8_t>(lumaMean > 255u ? 255u : lumaMean);
        if (ctrl.awbEnable) gL3.ae.stepAwb(rMean, gMean, bMean);
    } else if (!ok && gCam.ringVa) {
        ++hdr->producerFaults;
    }
    IOLockUnlock(gCam.lock);
}

// Atomic OmniVision Group 0 Hold (0x3208) AE update for BOTH OV13B10 and OV20B.
static __attribute__((noinline)) void l3ApplyOvAe(uint8_t addr7, bool hasExp0) {
    const uint8_t grpStart[3]  = {0x32u, 0x08u, 0x00u};
    const uint8_t e0[3]        = {0x35u, 0x00u, 0x00u};
    const uint8_t eHi[3]       = {0x35u, 0x01u, static_cast<uint8_t>((gL3.ae.exposureLines >> 8) & 0xffu)};
    const uint8_t eLo[3]       = {0x35u, 0x02u, static_cast<uint8_t>(gL3.ae.exposureLines & 0xffu)};
    const uint8_t gHi[3]       = {0x35u, 0x08u, static_cast<uint8_t>((gL3.ae.gainReg >> 8) & 0x1fu)};
    const uint8_t gLo[3]       = {0x35u, 0x09u, static_cast<uint8_t>(gL3.ae.gainReg & 0xffu)};
    const uint8_t grpEnd[3]    = {0x32u, 0x08u, 0x10u};
    const uint8_t grpLaunch[3] = {0x32u, 0x08u, 0xa0u};
    (void)gCci.writeBytes(addr7, grpStart, 3u);
    if (hasExp0) (void)gCci.writeBytes(addr7, e0, 3u);
    (void)gCci.writeBytes(addr7, eHi, 3u);
    (void)gCci.writeBytes(addr7, eLo, 3u);
    (void)gCci.writeBytes(addr7, gHi, 3u);
    (void)gCci.writeBytes(addr7, gLo, 3u);
    (void)gCci.writeBytes(addr7, grpEnd, 3u);
    (void)gCci.writeBytes(addr7, grpLaunch, 3u);
}

// Atomic Sony IMX800 Group Parameter Hold (0x0104) AE update (0x0202..0x0205).
static __attribute__((noinline)) void l3ApplyImx800Ae(uint8_t addr7) {
    const uint16_t sonyGain = imx800LinearQ8ToAnalogGainReg(gL3.ae.gainReg);
    const uint8_t holdOn[3]  = {0x01u, 0x04u, 0x01u};
    const uint8_t eHi[3]     = {0x02u, 0x02u, static_cast<uint8_t>((gL3.ae.exposureLines >> 8) & 0xffu)};
    const uint8_t eLo[3]     = {0x02u, 0x03u, static_cast<uint8_t>(gL3.ae.exposureLines & 0xffu)};
    const uint8_t gHi[3]     = {0x02u, 0x04u, static_cast<uint8_t>((sonyGain >> 8) & 0x3fu)};
    const uint8_t gLo[3]     = {0x02u, 0x05u, static_cast<uint8_t>(sonyGain & 0xffu)};
    const uint8_t holdOff[3] = {0x01u, 0x04u, 0x00u};
    (void)gCci.writeBytes(addr7, holdOn, 3u);
    (void)gCci.writeBytes(addr7, eHi, 3u);
    (void)gCci.writeBytes(addr7, eLo, 3u);
    (void)gCci.writeBytes(addr7, gHi, 3u);
    (void)gCci.writeBytes(addr7, gLo, 3u);
    (void)gCci.writeBytes(addr7, holdOff, 3u);
}

// Non-fatal DW9800V AF VCM neutral hyperfocal initialization on CCI1 M0 (Rear Main IMX800).
// Failure/NACK is intentionally ignored so IMX800 capture still succeeds if VCM is busy.
static __attribute__((noinline)) void l3InitDw9800vFocus() {
    for (size_t i = 0u; i < (sizeof(kDw9800vInitSeq) / sizeof(kDw9800vInitSeq[0])); ++i) {
        const ActuatorRegWrite &w = kDw9800vInitSeq[i];
        if (w.valBytes == 2u) {
            const uint8_t buf[3] = {w.reg, static_cast<uint8_t>((w.val >> 8) & 0xffu),
                                    static_cast<uint8_t>(w.val & 0xffu)};
            if (gCci.writeBytes(kDw9800vI2cAddr7, buf, 3u) != CciStatus::Ok) return;
        } else {
            const uint8_t buf[2] = {w.reg, static_cast<uint8_t>(w.val & 0xffu)};
            if (gCci.writeBytes(kDw9800vI2cAddr7, buf, 2u) != CciStatus::Ok) return;
        }
        if (w.delayUs) camUdelay(nullptr, w.delayUs);
    }
}

static void cameraCaptureThread(void *, wait_result_t) {
    // Select live sensor: prefer requested probed sensor (FrontInner/FrontOuter/RearMain/RearUW), else RearUW.
    uint8_t sIdx = kBabylonCamSensorRearUW;
    if ((gCam.activeSensor == kBabylonCamSensorFrontInner ||
         gCam.activeSensor == kBabylonCamSensorFrontOuter ||
         gCam.activeSensor == kBabylonCamSensorRearMain) &&
        gCam.probedChipIds[gCam.activeSensor] != 0u) {
        sIdx = static_cast<uint8_t>(gCam.activeSensor);
    }
    const SensorHwSpec &spec = kBabylonSensors[sIdx];
    const SensorModeProfile *prof = defaultModeProfileForSensor(sIdx);
    const bool isOv20b  = (sIdx == kBabylonCamSensorFrontInner || sIdx == kBabylonCamSensorFrontOuter);
    const bool isImx800 = (sIdx == kBabylonCamSensorRearMain);
    gCam.l3Sensor = sIdx;
    gCam.l3State = 1u;
    gCam.l3Err = 0u;
    gCam.l3RxPkts = 0u;
    gCam.l3SofCount = 0u;
    gCam.l3BufDoneCount = 0u;
    gCam.l3SmmuFsr = 0u;
    gCam.l3Stalls = 0u;
    gCam.l3RxErr = 0u;
    gCam.l3RdiErr = 0u;
    if (isImx800) {
        gL3.ae.reset(0x1000u, 7436u, 0x0300u, 0x1000u);
    } else {
        gL3.ae.reset(0x0b00u, isOv20b ? 3300u : 3150u, isOv20b ? 0x0600u : 0x0500u, 0x0f80u);
    }

    bool railsUp = false, mclkUp = false, cciPinsUp = false, phyUp = false, csidUp = false, vfeUp = false, streamOn = false;
    uint32_t rawStride = 0u;
    size_t dmaBytes = 0u;
    memset(&gL2, 0, sizeof(gL2));

    if (!prof || (prof->isCphy && spec.lanes != 3u) || !getCciPins(spec.cciIndex, spec.cciMaster).supported) {
        gCam.l3Err = 60u;
        goto done;
    }
    rawStride = ((prof->rawWidth / 4u) * 5u + 15u) & ~15u;
    dmaBytes = size_t(rawStride) * prof->rawHeight;
    if (prof->rawWidth == 0u || prof->rawHeight == 0u || (prof->rawWidth & 3u) != 0u ||
        dmaBytes == 0u || dmaBytes + kCamDmaGuardBytes > kL3SlotAllocBytes) {
        gCam.l3Err = 69u;
        goto done;
    }
    if (!gSurveyMaps.gcc.open(kGccBasePa, 0x30000u) ||
        !gSurveyMaps.camcc.open(kCamCcBasePa, kCamCcRegionBytes) ||
        !gL2.tlmm.open(kTlmmBasePa, 0x100000u) ||
        !gL3.csiphy.open(kCsiphyBasePa(spec.csiphyIndex), kCsiphyRegionBytes) ||
        !gL3.csid.open(kCsidLite0BasePa, kCsidLiteRegionBytes) ||
        !gL3.vfe.open(kVfeLite0BasePa, kVfeLiteRegionBytes)) {
        gCam.l3Err = 61u;
        goto done;
    }
    if (!l2RpmhVoteCamss()) {
        gCam.l3Err = 62u;
        goto done;
    }
    if (!l3SmmuSetup()) {
        goto done;
    }

    {
        CamCcIo ccIo = {&gSurveyMaps, l2RdGcc, l2WrGcc, l2RdCamCc, l2WrCamCc, camUdelay};
        if (!camCcEnableTitanTop(ccIo, gL2.ccState)) {
            gCam.l3Err = uint8_t(20u + gL2.ccState.failedStep);
            goto done;
        }
        bool l3ClkOk = true;
        if (!camCcEnableL3CaptureClocks(ccIo, gL2.ccState, spec.csiphyIndex)) {
            gCam.l3Err = uint8_t(20u + gL2.ccState.failedStep);
            l3ClkOk = false;
        } else if (!camCcEnableCci(ccIo, gL2.ccState, spec.cciIndex)) {
            gCam.l3Err = uint8_t(20u + gL2.ccState.failedStep);
            l3ClkOk = false;
        } else if (!gL3.cci.open(kCciBasePa[spec.cciIndex], kCciRegionBytes)) {
            gCam.l3Err = 63u;
            l3ClkOk = false;
        }

        if (l3ClkOk) {
            SensorRailIo rio = {&gL2, l2VrmSet, l2RdTlmm, l2WrTlmm, camUdelay};
        do {
            configureCciPins(rio, gL2.railState, spec);
            cciPinsUp = true;
            setSensorResetPin(rio, gL2.railState, spec, false);
            if (!powerUpSensorRails(rio, gL2.railState, spec)) {
                gCam.l3Err = 64u;
                break;
            }
            railsUp = true;
            IOSleep(5u);
            configureMclkPin(rio, gL2.railState, spec, true);
            if (!camCcEnableMclk(ccIo, gL2.ccState, spec.mclkIndex)) {
                configureMclkPin(rio, gL2.railState, spec, false);
                gCam.l3Err = 65u;
                break;
            }
            mclkUp = true;
            IOSleep(2u);
            setSensorResetPin(rio, gL2.railState, spec, true);
            IOSleep(spec.resetDelayMs >= 5u ? spec.resetDelayMs : 5u);

            CciIo cciIo = {const_cast<uint32_t *>(gL3.cci.va), cciMmRd, cciMmWr, camUdelay};
            gCci.resetState(cciIo, spec.cciMaster);
            if (gCci.init(kBabylonCciTcxo100k) != CciStatus::Ok) {
                gCam.l3Err = 66u;
                break;
            }
            // Program receiver pipeline BEFORE sensor stream-on (CSIPHY -> CSID-lite0 -> IFE-lite0)
            MmIo32 phyIo  = {const_cast<uint32_t *>(gL3.csiphy.va), l3MmRd, l3MmWr, camUdelay};
            MmIo32 csidIo = {const_cast<uint32_t *>(gL3.csid.va),   l3MmRd, l3MmWr, camUdelay};
            MmIo32 vfeIo  = {const_cast<uint32_t *>(gL3.vfe.va),    l3MmRd, l3MmWr, camUdelay};

            if (prof->isCphy) {
                csiphyEnableCphy3Trio(phyIo, sm8550SettleCntForSensor(sIdx));
            } else {
                csiphyEnableDphy4Lane(phyIo, sm8550SettleCntForSensor(sIdx));
            }
            phyUp = true;
            if (!csidLiteReset(csidIo)) {
                gCam.l3Err = 67u;
                break;
            }
            const uint16_t laneAssign = prof->isCphy ? 0x0210u : 0x3210u;
            csidLiteStartRdi0(csidIo, spec.csiphyIndex, spec.lanes, kMipiDtRaw10, prof->isCphy != 0u, laneAssign);
            csidUp = true;
            vfeLiteStartRdi0(vfeIo, gL3.pingPong.iova[0], rawStride, prof->rawHeight);
            vfeUp = true;
            csidLiteRegUpdateRdi0(csidIo);

            // Program sensor init + mode + initial bright AE (+ DW9800V neutral AF for IMX800) + streamOn via CCI
            if (writeSensorRegTable(gCci, spec.i2cAddr7, prof->initSeq, prof->initCount, camUdelay, nullptr) != CciStatus::Ok ||
                writeSensorRegTable(gCci, spec.i2cAddr7, prof->modeSeq, prof->modeCount, camUdelay, nullptr) != CciStatus::Ok) {
                gCam.l3Err = 68u;
                break;
            }
            if (isImx800) {
                l3InitDw9800vFocus();
                l3ApplyImx800Ae(spec.i2cAddr7);
            } else {
                l3ApplyOvAe(spec.i2cAddr7, isOv20b);
            }
            if (writeSensorRegTable(gCci, spec.i2cAddr7, prof->streamOnSeq, prof->streamOnCount, camUdelay, nullptr) != CciStatus::Ok) {
                gCam.l3Err = 68u;
                break;
            }
            streamOn = true;
            gCam.l3State = 2u;

            const uint32_t cbFsrOff = (gL3.smmuDomain.pages + gL3.smmuDomain.bank) * 4096u + 0x58u;
            const uint64_t startNs = camNowNs();
            gL3.stall.reset(startNs);
            while (!__atomic_load_n(&gL3.stopReq, __ATOMIC_ACQUIRE)) {
                // Check SMMU fault status first
                const uint32_t fsr = camRd32(gL3.smmu.va, cbFsrOff);
                if (fsr & 0xc00001feu) {
                    camWr32(gL3.smmu.va, cbFsrOff, fsr);
                    gCam.l3SmmuFsr = fsr;
                    ++gCam.stats.smmuFaults;
                    gCam.l3Err = 70u;
                    break;
                }
                const CsidPollEvent ev = csidLitePollEvents(csidIo);
                gCam.l3RxPkts = ev.rxPkts;
                if (ev.rxRaw) gCam.l3RxErr |= ev.rxRaw;
                const uint32_t rdiErrBits = ev.rdi0Raw & ~(kCsidRdi0SofBit | kCsidRdi0RupDoneBit);
                if (rdiErrBits) gCam.l3RdiErr |= rdiErrBits;

                uint32_t doneSlot = 0u;
                if (ev.bufDone) {
                    ++gCam.l3BufDoneCount;
                    uint64_t fallbackIova = 0u;
                    doneSlot = gL3.pingPong.onBufDone(&fallbackIova);
                    if (fallbackIova != 0u) {
                        vfeLiteUpdateAddrRdi0(vfeIo, fallbackIova);
                        csidLiteRegUpdateRdi0(csidIo);
                    }
                }
                if (ev.sof) {
                    ++gCam.l3SofCount;
                    uint64_t prefetchIova = 0u;
                    if (gL3.pingPong.onSof(&prefetchIova)) {
                        vfeLiteUpdateAddrRdi0(vfeIo, prefetchIova);
                        csidLiteRegUpdateRdi0(csidIo);
                    }
                }
                const uint64_t nowNs = camNowNs();
                if (ev.bufDone) {
                    gL3.stall.onFrame(nowNs);
                    camCleanInvToPoc(gL3.bufVa[doneSlot], dmaBytes);
                    if (__atomic_load_n(&gL3.uvcMode, __ATOMIC_ACQUIRE) != 0u) {
                        if (gL3.uvcFrameLock) {
                            IOLockLock(gL3.uvcFrameLock);
                            gL3.uvcLatestSlot = doneSlot;
                            gL3.uvcRawW       = prof->rawWidth;
                            gL3.uvcRawH       = prof->rawHeight;
                            gL3.uvcRawStride  = rawStride;
                            gL3.uvcBayerOrder = prof->bayerOrder;
                            gL3.uvcSensorId   = sIdx;
                            ++gL3.uvcRawSeq;
                            IOLockWakeup(gL3.uvcFrameLock, &gL3.uvcRawSeq, true);
                            IOLockUnlock(gL3.uvcFrameLock);
                        }
                    } else {
                        l3CommitFrame(gL3.bufVa[doneSlot], prof->rawWidth, prof->rawHeight, rawStride, prof->bayerOrder, sIdx);
                    }

                    if ((gCam.l3BufDoneCount & 3u) == 0u && gCam.controls.aeEnable) {
                        const uint8_t curLuma = __atomic_load_n(&gCam.l3MeanLuma, __ATOMIC_RELAXED);
                        if (gL3.ae.stepAe(curLuma)) {
                            if (isImx800) l3ApplyImx800Ae(spec.i2cAddr7);
                            else l3ApplyOvAe(spec.i2cAddr7, isOv20b);
                        }
                    }
                } else if (gCam.l3BufDoneCount == 0u && (nowNs - startNs) > 3000000000ull) {
                    gCam.l3Err = 71u; // 3s startup watchdog timeout with 0 frames
                    break;
                } else {
                    const uint8_t stAct = gL3.stall.check(nowNs, gCam.l3BufDoneCount);
                    if (stAct == 1u) {
                        // Fast CSID-lite0 + VFE-lite0 mid-stream stall auto-recovery (<30 ms)
                        vfeLiteStopRdi0(vfeIo);
                        csidLiteStopRdi0(csidIo);
                        if (csidLiteReset(csidIo)) {
                            gL3.pingPong.init(kCamSmmuIovaBase);
                            csidLiteStartRdi0(csidIo, spec.csiphyIndex, spec.lanes, kMipiDtRaw10, prof->isCphy != 0u, laneAssign);
                            vfeLiteStartRdi0(vfeIo, gL3.pingPong.iova[0], rawStride, prof->rawHeight);
                            csidLiteRegUpdateRdi0(csidIo);
                            gCam.l3Stalls = gL3.stall.totalRecoveries;
                        } else {
                            gCam.l3Err = 72u;
                            break;
                        }
                    } else if (stAct == 2u) {
                        gCam.l3Err = 72u; // stall recovery budget exhausted
                        break;
                    }
                }
                IOSleep(2u);
            }
        } while (false);

        if (streamOn) {
            (void)writeSensorRegTable(gCci, spec.i2cAddr7, prof->streamOffSeq, prof->streamOffCount, camUdelay, nullptr);
        }
        if (vfeUp) {
            MmIo32 vfeIo = {const_cast<uint32_t *>(gL3.vfe.va), l3MmRd, l3MmWr, camUdelay};
            vfeLiteStopRdi0(vfeIo);
        }
        if (csidUp) {
            MmIo32 csidIo = {const_cast<uint32_t *>(gL3.csid.va), l3MmRd, l3MmWr, camUdelay};
            csidLiteStopRdi0(csidIo);
        }
        if (phyUp) {
            MmIo32 phyIo = {const_cast<uint32_t *>(gL3.csiphy.va), l3MmRd, l3MmWr, camUdelay};
            csiphyDisable(phyIo);
        }
        setSensorResetPin(rio, gL2.railState, spec, false);
        IOSleep(1u);
        if (mclkUp) {
            camCcDisableMclk(ccIo, gL2.ccState, spec.mclkIndex);
            configureMclkPin(rio, gL2.railState, spec, false);
        }
            if (railsUp) powerDownSensorRails(rio, gL2.railState);
            if (cciPinsUp) restoreCciPins(rio, gL2.railState);
            gL3.cci.close();
        }
        camCcDisableTitanTop(ccIo, gL2.ccState);
    }

done:
    if (gL3.uvcFrameLock) {
        IOLockLock(gL3.uvcFrameLock);
        gL3.uvcCaptureAlive = 0u;
        IOLockWakeup(gL3.uvcFrameLock, &gL3.uvcRawSeq, false);
        while (gL3.uvcReadingSlot != 0xffu) {
            AbsoluteTime dl{};
            clock_interval_to_deadline(10u, kMillisecondScale, &dl);
            (void)IOLockSleepDeadline(gL3.uvcFrameLock, &gL3.uvcReadingSlot, dl, THREAD_UNINT);
        }
        IOLockUnlock(gL3.uvcFrameLock);
    }
    l3SmmuTeardown();
    gL3.vfe.close();
    gL3.csid.close();
    gL3.csiphy.close();
    gL2.tlmm.close();
    gL2.rsc.close();
    if (gL2.cmdDb) {
        IOFreeData(gL2.cmdDb, kCamCmdDbBytes);
        gL2.cmdDb = nullptr;
    }
    gL2.rscReady = false;
    gSurveyMaps.camcc.close();
    gSurveyMaps.gcc.close();
    gCam.l3State = gCam.l3Err ? 3u : 0u;
    __atomic_store_n(&gL3.running, 0u, __ATOMIC_RELEASE);
}

static void runHardwareInitLocked() {
    if (gCam.hwLevel < kBabylonCamLevelSurvey) {
        formatDiagLocked();
        return;
    }
    gSurveyMaps.gcc.open(kGccBasePa, 0x30000u);
    gSurveyMaps.camcc.open(kCamCcBasePa, kCamCcRegionBytes);
    gSurveyMaps.smmu.open(kAppsSmmuBasePa, 0x2000u);

    L1SurveyIo io = {&gSurveyMaps, l1RdGcc, l1RdCamCc, l1RdCci, l1RdCsid, l1RdSmmu};
    runL1Survey(io, gCam.survey);
    gCam.surveyDone = true;

    if (gCam.hwLevel >= kBabylonCamLevelCciProbe) {
        runL2ProbeLocked();
    }

    for (unsigned i = 0u; i < 3u; ++i) gSurveyMaps.cci[i].close();
    for (unsigned i = 0u; i < 2u; ++i) gSurveyMaps.csid[i].close();
    gSurveyMaps.smmu.close();
    gSurveyMaps.camcc.close();
    gSurveyMaps.gcc.close();
    formatDiagLocked();
}

} // namespace

class BabylonCamera : public IOService {
    OSDeclareDefaultStructors(BabylonCamera)

    IOBufferMemoryDescriptor *ringDesc;
    uint8_t *ringVa;
    IOWorkLoop *workLoop;
    IOTimerEventSource *frameTimer;
    void *activeOwner;

    bool ensureRingAllocatedLocked() {
        if (ringDesc && ringVa) return true;
        ringDesc = IOBufferMemoryDescriptor::withOptions(
            static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryKernelUserShared),
            BABYLON_CAM_RING_TOTAL_BYTES,
            16384u);
        if (!ringDesc) return false;
        ringVa = static_cast<uint8_t *>(ringDesc->getBytesNoCopy());
        if (!ringVa) {
            ringDesc->release();
            ringDesc = nullptr;
            return false;
        }
        babylon_cam_ring_init(reinterpret_cast<BabylonCamRingHeader *>(ringVa), gCam.hwLevel);
        gCam.ringVa = ringVa;
        return true;
    }

    void produceTestFrameLocked() {
        if (gCam.streamState != kBabylonCamStateStreaming || !ringVa) return;
        auto *hdr = reinterpret_cast<BabylonCamRingHeader *>(ringVa);
        uint64_t nextSeq = 0u;
        const uint32_t slot = babylon_cam_ring_begin_write(hdr, &nextSeq);
        uint8_t *dst = ringVa + babylon_cam_ring_slot_offset(slot);
        if (!renderTestPatternFrame(gCam.streamCfg.pixelFormat,
                                    gCam.streamCfg.width,
                                    gCam.streamCfg.height,
                                    gCam.activeSensor,
                                    nextSeq,
                                    dst,
                                    BABYLON_CAM_SLOT_BYTES)) {
            ++hdr->producerFaults;
            return;
        }
        BabylonCamSlotMeta &meta = hdr->slots[slot];
        meta.sequence = nextSeq;
        meta.timestampNs = camNowNs();
        meta.sensorId = gCam.activeSensor;
        meta.pixelFormat = gCam.streamStatus.pixelFormat;
        meta.width = gCam.streamStatus.width;
        meta.height = gCam.streamStatus.height;
        meta.stride = gCam.streamStatus.stride;
        meta.uvOffset = gCam.streamStatus.uvOffset;
        meta.uvStride = gCam.streamStatus.uvStride;
        meta.payloadBytes = gCam.streamStatus.payloadBytes;
        meta.exposureUs = gCam.controls.exposureUs;
        meta.gainX100 = gCam.controls.gainX100;
        meta.flags = kBabylonCamFrameFlagValid | kBabylonCamFrameFlagTestPattern |
                     ((gCam.activeSensor <= kBabylonCamSensorFrontOuter) ? kBabylonCamFrameFlagMirrored : 0u);
        meta.reserved = 0u;
        babylon_cam_ring_commit_write(hdr, nextSeq);
        gCam.stats.framesProduced = nextSeq;
        gCam.stats.framesDropped = hdr->droppedFrames;
        gCam.stats.lastSofNs = meta.timestampNs;
    }

    static void onFrameTimer(OSObject *owner, IOTimerEventSource *sender) {
        auto *self = static_cast<BabylonCamera *>(owner);
        if (!self || !gCam.lock) return;
        uint32_t periodMs = 0u;
        IOLockLock(gCam.lock);
        if (gCam.streamState == kBabylonCamStateStreaming) {
            self->produceTestFrameLocked();
            const uint32_t fps = gCam.streamCfg.fps ? gCam.streamCfg.fps : 30u;
            periodMs = 1000u / fps;
            if (periodMs < 16u) periodMs = 16u;
        }
        IOLockUnlock(gCam.lock);
        if (periodMs && sender) sender->setTimeoutMS(periodMs);
    }

public:
    bool init(OSDictionary *dict = nullptr) override {
        if (!IOService::init(dict)) return false;
        ringDesc = nullptr;
        ringVa = nullptr;
        workLoop = nullptr;
        frameTimer = nullptr;
        activeOwner = nullptr;
        return true;
    }

    void free() override {
        if (frameTimer) {
            frameTimer->cancelTimeout();
            if (workLoop) workLoop->removeEventSource(frameTimer);
            frameTimer->release();
            frameTimer = nullptr;
        }
        if (workLoop) { workLoop->release(); workLoop = nullptr; }
        if (ringDesc) {
            if (gCam.lock) {
                IOLockLock(gCam.lock);
                gCam.ringVa = nullptr;
                IOLockUnlock(gCam.lock);
            }
            ringDesc->release(); ringDesc = nullptr; ringVa = nullptr;
        }
        IOService::free();
    }

    bool startCameraService() {
        workLoop = IOWorkLoop::workLoop();
        if (!workLoop) return false;
        frameTimer = IOTimerEventSource::timerEventSource(this, &BabylonCamera::onFrameTimer);
        if (!frameTimer || workLoop->addEventSource(frameTimer) != kIOReturnSuccess) return false;
        static const char kPropUc[] BCAM_DC = "IOUserClientClass";
        static const char kValUc[]  BCAM_DC = "BabylonCameraUserClient";
        static const char kPropSb[] BCAM_DC = "NativeSandboxGrantProcess";
        static const char kValSb[]  BCAM_DC = "BabylonCameraExt,com.babylon.Camera.Extension,BabylonCamera,BabylonTouchCont,VDCAssistant,cmioextensiond,Photo Booth";
        setProperty(kPropUc, kValUc);
        setProperty(kPropSb, kValSb);
        registerService();
        return true;
    }

    IOBufferMemoryDescriptor *retainRingMemory() {
        if (!gCam.lock) return nullptr;
        IOLockLock(gCam.lock);
        IOBufferMemoryDescriptor *out = nullptr;
        if (ensureRingAllocatedLocked()) {
            ringDesc->retain();
            out = ringDesc;
        }
        IOLockUnlock(gCam.lock);
        return out;
    }

    void fillDeviceInfo(BabylonCamDeviceInfo *out) {
        if (!out || !gCam.lock) return;
        IOLockLock(gCam.lock);
        memset(out, 0, sizeof(*out));
        out->version = BABYLON_CAM_ABI_VERSION;
        out->hwLevel = gCam.hwLevel;
        out->streamState = gCam.streamState;
        out->activeSensor = gCam.activeSensor;
        out->availableSensors = (1u << kBabylonCamSensorFrontInner) |
                                (1u << kBabylonCamSensorFrontOuter) |
                                (1u << kBabylonCamSensorRearMain) |
                                (1u << kBabylonCamSensorRearUW);
        for (unsigned i = 0u; i < kBabylonCamSensorCount; ++i) {
            out->probedChipIds[i] = gCam.probedChipIds[i];
        }
        out->ringSlotCount = BABYLON_CAM_RING_SLOTS;
        out->ringSlotBytes = BABYLON_CAM_SLOT_BYTES;
        out->ringDataOffset = BABYLON_CAM_RING_DATA_OFFSET;
        out->ringTotalBytes = BABYLON_CAM_RING_TOTAL_BYTES;
        out->maxWidth = BABYLON_CAM_MAX_WIDTH;
        out->maxHeight = BABYLON_CAM_MAX_HEIGHT;
        out->supportedFormats = 0x7u; // NV12 | BGRA | RAW10
        out->lastError = gCam.lastError;
        formatDiagLocked();
        strlcpy(out->diagSummary, gCam.diagLine, sizeof(out->diagSummary));
        IOLockUnlock(gCam.lock);
    }

    IOReturn setSensor(const BabylonCamSensorConfig *cfg, BabylonCamDeviceInfo *out) {
        if (!cfg || cfg->version != BABYLON_CAM_ABI_VERSION || cfg->sensorId >= kBabylonCamSensorCount) {
            return kIOReturnBadArgument;
        }
        if (!gCam.lock) return kIOReturnNotReady;
        IOLockLock(gCam.lock);
        gCam.activeSensor = cfg->sensorId;
        if (ringVa) {
            reinterpret_cast<BabylonCamRingHeader *>(ringVa)->activeSensor = gCam.activeSensor;
        }
        IOLockUnlock(gCam.lock);
        if (out) fillDeviceInfo(out);
        return kIOReturnSuccess;
    }

    IOReturn startStream(void *owner, const BabylonCamStreamConfig *cfg, BabylonCamStreamStatus *out) {
        if (!babylon_cam_validate_stream_config(cfg)) return kIOReturnBadArgument;
        if (!gCam.lock) return kIOReturnNotReady;
        const bool allowTest = (cfg->flags & kBabylonCamStreamFlagAllowTestPattern) != 0u;
        if (gCam.hwLevel < kBabylonCamLevelDmaRaw && !allowTest) return kIOReturnUnsupported;
        if (gCam.hwLevel < kBabylonCamLevelDmaRaw && cfg->pixelFormat == kBabylonCamPixFmtRAW10) {
            return kIOReturnUnsupported;
        }
        IOLockLock(gCam.lock);
        if (activeOwner && activeOwner != owner && gCam.streamState == kBabylonCamStateStreaming) {
            IOLockUnlock(gCam.lock);
            return kIOReturnBusy;
        }
        if (!ensureRingAllocatedLocked()) {
            IOLockUnlock(gCam.lock);
            return kIOReturnNoMemory;
        }
        gCam.activeSensor = cfg->sensorId;
        gCam.streamCfg = *cfg;
        memset(&gCam.streamStatus, 0, sizeof(gCam.streamStatus));
        gCam.streamStatus.version = BABYLON_CAM_ABI_VERSION;
        gCam.streamStatus.streamState = kBabylonCamStateStreaming;
        gCam.streamStatus.activeSensor = cfg->sensorId;
        gCam.streamStatus.pixelFormat = cfg->pixelFormat;
        gCam.streamStatus.width = cfg->width;
        gCam.streamStatus.height = cfg->height;
        gCam.streamStatus.fps = cfg->fps;
        babylon_cam_compute_layout(cfg->pixelFormat, cfg->width, cfg->height,
                                   &gCam.streamStatus.stride,
                                   &gCam.streamStatus.uvOffset,
                                   &gCam.streamStatus.uvStride,
                                   &gCam.streamStatus.payloadBytes);
        gCam.streamState = kBabylonCamStateStreaming;
        activeOwner = owner;
        auto *hdr = reinterpret_cast<BabylonCamRingHeader *>(ringVa);
        hdr->activeSensor = cfg->sensorId;
        hdr->streamState = kBabylonCamStateStreaming;
        if (out) *out = gCam.streamStatus;
        IOLockUnlock(gCam.lock);

        if (frameTimer && gCam.hwLevel < kBabylonCamLevelDmaRaw) {
            frameTimer->setTimeoutMS(10u);
        } else if (gCam.hwLevel >= kBabylonCamLevelDmaRaw) {
            // Stop any active Virtual UVC capture cleanly before IOUserClient claims hardware.
            if (__atomic_load_n(&gL3.uvcMode, __ATOMIC_ACQUIRE) != 0u &&
                __atomic_load_n(&gL3.running, __ATOMIC_ACQUIRE) != 0u) {
                __atomic_store_n(&gL3.stopReq, 1u, __ATOMIC_RELEASE);
                if (gL3.uvcFrameLock) {
                    IOLockLock(gL3.uvcFrameLock);
                    IOLockWakeup(gL3.uvcFrameLock, &gL3.uvcRawSeq, false);
                    IOLockUnlock(gL3.uvcFrameLock);
                }
            }
            // Wait briefly if a prior capture thread is finishing teardown
            for (unsigned w = 0u; w < 150u && __atomic_load_n(&gL3.running, __ATOMIC_ACQUIRE) != 0u; ++w) {
                IOSleep(10u);
            }
            if (__atomic_exchange_n(&gL3.running, 1u, __ATOMIC_ACQ_REL) == 0u) {
                __atomic_store_n(&gL3.uvcMode, 0u, __ATOMIC_RELEASE);
                __atomic_store_n(&gL3.stopReq, 0u, __ATOMIC_RELEASE);
                thread_t capThr = nullptr;
                if (kernel_thread_start(cameraCaptureThread, nullptr, &capThr) == KERN_SUCCESS && capThr) {
                    thread_deallocate(capThr);
                } else {
                    __atomic_store_n(&gL3.running, 0u, __ATOMIC_RELEASE);
                    gCam.l3Err = 72u;
                }
            }
        }
        return kIOReturnSuccess;
    }

    IOReturn stopStream(void *owner, BabylonCamStreamStatus *out) {
        if (!gCam.lock) return kIOReturnNotReady;
        bool shouldCancel = false;
        IOLockLock(gCam.lock);
        if (!owner || activeOwner == owner) {
            gCam.streamState = kBabylonCamStateIdle;
            gCam.streamStatus.streamState = kBabylonCamStateIdle;
            activeOwner = nullptr;
            if (ringVa) {
                reinterpret_cast<BabylonCamRingHeader *>(ringVa)->streamState = kBabylonCamStateIdle;
            }
            shouldCancel = true;
        }
        if (out) *out = gCam.streamStatus;
        IOLockUnlock(gCam.lock);
        if (shouldCancel) {
            __atomic_store_n(&gL3.stopReq, 1u, __ATOMIC_RELEASE);
            if (frameTimer) frameTimer->cancelTimeout();
        }
        return kIOReturnSuccess;
    }

    IOReturn setControls(const BabylonCamControls *in, BabylonCamControls *out) {
        if (!in || in->version != BABYLON_CAM_ABI_VERSION) return kIOReturnBadArgument;
        if (!gCam.lock) return kIOReturnNotReady;
        IOLockLock(gCam.lock);
        gCam.controls.version = BABYLON_CAM_ABI_VERSION;
        gCam.controls.aeEnable = in->aeEnable ? 1u : 0u;
        gCam.controls.awbEnable = in->awbEnable ? 1u : 0u;
        gCam.controls.exposureUs = (in->exposureUs < 100u) ? 100u : (in->exposureUs > 66000u ? 66000u : in->exposureUs);
        gCam.controls.gainX100 = (in->gainX100 < 100u) ? 100u : (in->gainX100 > 1600u ? 1600u : in->gainX100);
        gCam.controls.rGainQ10 = (in->rGainQ10 < 512u) ? 512u : (in->rGainQ10 > 4096u ? 4096u : in->rGainQ10);
        gCam.controls.bGainQ10 = (in->bGainQ10 < 512u) ? 512u : (in->bGainQ10 > 4096u ? 4096u : in->bGainQ10);
        gCam.stats.exposureUs = gCam.controls.exposureUs;
        gCam.stats.gainX100 = gCam.controls.gainX100;
        if (out) *out = gCam.controls;
        IOLockUnlock(gCam.lock);
        return kIOReturnSuccess;
    }

    void fillStats(BabylonCamStats *out) {
        if (!out || !gCam.lock) return;
        IOLockLock(gCam.lock);
        gCam.stats.version = BABYLON_CAM_ABI_VERSION;
        gCam.stats.hwLevel = gCam.hwLevel;
        gCam.stats.streamState = gCam.streamState;
        gCam.stats.activeSensor = gCam.activeSensor;
        gCam.stats.lastError = gCam.lastError;
        *out = gCam.stats;
        IOLockUnlock(gCam.lock);
    }
};

OSDefineMetaClassAndStructors(BabylonCamera, IOService)

class BabylonCameraUserClient : public IOUserClient {
    OSDeclareDefaultStructors(BabylonCameraUserClient)
    BabylonCamera *cam;

public:
    bool initWithTask(task_t task, void *security, UInt32 type, OSDictionary *properties) override {
        if (type != BABYLON_CAM_USERCLIENT_TYPE) return false;
        if (!IOUserClient::initWithTask(task, security, type, properties)) return false;
        cam = nullptr;
        return true;
    }

    bool start(IOService *provider) override {
        cam = OSDynamicCast(BabylonCamera, provider);
        if (!cam || !IOUserClient::start(provider)) {
            cam = nullptr;
            return false;
        }
        return true;
    }

    IOReturn clientClose() override {
        if (cam) cam->stopStream(this, nullptr);
        terminate();
        return kIOReturnSuccess;
    }

    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override {
        if (type != BABYLON_CAM_MEMORY_RING || !cam || !options || !memory) return kIOReturnBadArgument;
        IOBufferMemoryDescriptor *m = cam->retainRingMemory();
        if (!m) return kIOReturnNoMemory;
        *options = 0u;
        *memory = m;
        return kIOReturnSuccess;
    }

    IOReturn externalMethod(uint32_t selector,
                            IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *,
                            OSObject *,
                            void *) override {
        if (!cam || !args || selector >= kBabylonCamSelCount) return kIOReturnBadArgument;
        switch (selector) {
            case kBabylonCamSelGetInfo:
                if (!args->structureOutput || args->structureOutputSize < sizeof(BabylonCamDeviceInfo))
                    return kIOReturnBadArgument;
                cam->fillDeviceInfo(static_cast<BabylonCamDeviceInfo *>(args->structureOutput));
                args->structureOutputSize = sizeof(BabylonCamDeviceInfo);
                return kIOReturnSuccess;

            case kBabylonCamSelSetSensor:
                if (!args->structureInput || args->structureInputSize < sizeof(BabylonCamSensorConfig))
                    return kIOReturnBadArgument;
                if (args->structureOutput && args->structureOutputSize >= sizeof(BabylonCamDeviceInfo)) {
                    args->structureOutputSize = sizeof(BabylonCamDeviceInfo);
                    return cam->setSensor(static_cast<const BabylonCamSensorConfig *>(args->structureInput),
                                          static_cast<BabylonCamDeviceInfo *>(args->structureOutput));
                }
                return cam->setSensor(static_cast<const BabylonCamSensorConfig *>(args->structureInput), nullptr);

            case kBabylonCamSelStartStream:
                if (!args->structureInput || args->structureInputSize < sizeof(BabylonCamStreamConfig))
                    return kIOReturnBadArgument;
                if (args->structureOutput && args->structureOutputSize >= sizeof(BabylonCamStreamStatus)) {
                    args->structureOutputSize = sizeof(BabylonCamStreamStatus);
                    return cam->startStream(this,
                                            static_cast<const BabylonCamStreamConfig *>(args->structureInput),
                                            static_cast<BabylonCamStreamStatus *>(args->structureOutput));
                }
                return cam->startStream(this,
                                        static_cast<const BabylonCamStreamConfig *>(args->structureInput),
                                        nullptr);

            case kBabylonCamSelStopStream:
                if (args->structureOutput && args->structureOutputSize >= sizeof(BabylonCamStreamStatus)) {
                    args->structureOutputSize = sizeof(BabylonCamStreamStatus);
                    return cam->stopStream(this, static_cast<BabylonCamStreamStatus *>(args->structureOutput));
                }
                return cam->stopStream(this, nullptr);

            case kBabylonCamSelSetControls:
                if (!args->structureInput || args->structureInputSize < sizeof(BabylonCamControls))
                    return kIOReturnBadArgument;
                if (args->structureOutput && args->structureOutputSize >= sizeof(BabylonCamControls)) {
                    args->structureOutputSize = sizeof(BabylonCamControls);
                    return cam->setControls(static_cast<const BabylonCamControls *>(args->structureInput),
                                            static_cast<BabylonCamControls *>(args->structureOutput));
                }
                return cam->setControls(static_cast<const BabylonCamControls *>(args->structureInput), nullptr);

            case kBabylonCamSelGetStats:
                if (!args->structureOutput || args->structureOutputSize < sizeof(BabylonCamStats))
                    return kIOReturnBadArgument;
                cam->fillStats(static_cast<BabylonCamStats *>(args->structureOutput));
                args->structureOutputSize = sizeof(BabylonCamStats);
                return kIOReturnSuccess;

            default:
                return kIOReturnBadArgument;
        }
    }
};

OSDefineMetaClassAndStructors(BabylonCameraUserClient, IOUserClient)

static void cameraInitThread(void *, wait_result_t) {
    for (unsigned tries = 0u; tries < 100u && !IOService::getResourceService(); ++tries) {
        IOSleep(50u);
    }
    IOService *parent = IOService::getResourceService();
    if (!parent) {
        gCam.lastError = 3u;
        return;
    }

    IOLockLock(gCam.lock);
    runHardwareInitLocked();
    IOLockUnlock(gCam.lock);

    void *modHandle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!modHandle) {
        gCam.lastError = 10u;
        return;
    }
    babylon_camera_static_init();
    if (OSMetaClass::postModLoad(modHandle)) {
        gCam.lastError = 11u;
        return;
    }

    BabylonCamera *svc = OSTypeAlloc(BabylonCamera);
    if (!svc || !svc->init() || !svc->attach(parent)) {
        if (svc) svc->release();
        gCam.lastError = 1u;
        return;
    }
    if (!svc->start(parent) || !svc->startCameraService()) {
        svc->detach(parent);
        svc->release();
        gCam.lastError = 2u;
        return;
    }
    svc->retain();
    gCam.serviceRegistered = true;

#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
    // Pure-kernel Virtual UVC 1.1: default ON when babylon-camera>=3, babylon-uvc=0 escape hatch.
    // Defer 5 s after BabylonCamera registration so UsbProbe (IOSleep(3000)), IOUSBHostFamily,
    // and IOPMrootDomain have fully settled before attaching the virtual USB host controller.
    static const char kArgUvc[] BCAM_DC = "babylon-uvc";
    unsigned uvcEn = (gCam.hwLevel >= kBabylonCamLevelDmaRaw) ? 1u : 0u;
    (void)PE_parse_boot_argn(kArgUvc, &uvcEn, sizeof(uvcEn));
    if (uvcEn != 0u) {
        IOSleep(5000u);
        babylon_uvc_start();
    }
#endif
}

extern "C" void babylon_camera_start(void) {
    if (__atomic_exchange_n(&gCam.initialized, true, __ATOMIC_ACQ_REL)) return;
    gCam.lock = IOLockAlloc();
    gL3.uvcFrameLock = IOLockAlloc();
    gL3.uvcLatestSlot = 0xffu;
    gL3.uvcReadingSlot = 0xffu;
    if (!gCam.lock || !gL3.uvcFrameLock) return;

    static const char kArgLvl[]  BCAM_DC = "babylon-camera";
    static const char kArgSens[] BCAM_DC = "babylon-camera-sensor";
    static const char kArgAddr[] BCAM_DC = "babylon-camera-addr";
    static const char kArgReg[]  BCAM_DC = "babylon-camera-idreg";
    unsigned lvl = 0u;
    PE_parse_boot_argn(kArgLvl, &lvl, sizeof(lvl));
    if (lvl > kBabylonCamLevelLiveIsp) lvl = kBabylonCamLevelLiveIsp;
    gCam.hwLevel = lvl;
    gCam.activeSensor = kBabylonCamSensorRearUW;
    gCam.rotFront = 3u;  // 270 deg CW (FrontInner/FrontOuter roll=270)
    gCam.rotRear  = 1u;  // 90 deg CW (RearUW roll=90)
    gCam.flipFront = 0u;
    gCam.flipRear  = 1u; // Rear horizontal mirror verified live on MIX Fold 3
    gCam.l2SensorIdx = kBabylonCamSensorRearUW;
    gCam.l2SensorExplicit = PE_parse_boot_argn(kArgSens, &gCam.l2SensorIdx, sizeof(gCam.l2SensorIdx)) ? 1u : 0u;
    PE_parse_boot_argn(kArgAddr, &gCam.l2AddrOverride, sizeof(gCam.l2AddrOverride));
    PE_parse_boot_argn(kArgReg, &gCam.l2RegOverride, sizeof(gCam.l2RegOverride));

    gCam.controls.version = BABYLON_CAM_ABI_VERSION;
    gCam.controls.aeEnable = 1u;
    gCam.controls.awbEnable = 1u;
    gCam.controls.exposureUs = 16000u;
    gCam.controls.gainX100 = 100u;
    gCam.controls.rGainQ10 = 1024u;
    gCam.controls.bGainQ10 = 1024u;
    gCam.stats.exposureUs = 16000u;
    gCam.stats.gainX100 = 100u;

    thread_t thr = nullptr;
    if (kernel_thread_start(cameraInitThread, nullptr, &thr) == KERN_SUCCESS && thr) {
        thread_deallocate(thr);
    } else {
        gCam.lastError = 4u;
    }
}

extern "C" int babylon_camera_diag(char *buf, size_t cap) {
    if (!buf || cap == 0u) return -22;
    if (!gCam.initialized || !gCam.lock) {
        static const char kUninit[] BCAM_DC = "uninitialized";
        strlcpy(buf, kUninit, cap);
        return 0;
    }
    IOLockLock(gCam.lock);
    formatDiagLocked();
    strlcpy(buf, gCam.diagLine, cap);
    IOLockUnlock(gCam.lock);
    return 0;
}

// Runtime camera orientation/flip control via writable `kern.unixnu_babylon_camera`:
//   rot=0..3             -> set both front & rear rotation (0=0, 1=90CW, 2=180, 3=270CW)
//   rot=f:<0..3>,r:<0..3> (either or both)
//   flip=f:<0|1>,r:<0|1>  (either or both)
extern "C" int babylon_camera_control(const char *cmd) {
    if (!cmd || !gCam.initialized || !gCam.lock) return -22;
    uint8_t nf = 0xffu, nr = 0xffu, ff = 0xffu, fr = 0xffu;
    static const char kCmdRot[]  BCAM_DC = "rot=";
    static const char kCmdFlip[] BCAM_DC = "flip=";
    if (strncmp(cmd, kCmdRot, 4u) == 0) {
        const char *p = cmd + 4u;
        if (*p >= '0' && *p <= '3' && (p[1] == '\0' || p[1] == '\n' || p[1] == ' ')) {
            nf = nr = static_cast<uint8_t>(*p - '0');
        } else {
            while (*p) {
                if ((p[0] == 'f' || p[0] == 'F') && p[1] == ':' && p[2] >= '0' && p[2] <= '3') {
                    nf = static_cast<uint8_t>(p[2] - '0');
                    p += 3u;
                } else if ((p[0] == 'r' || p[0] == 'R') && p[1] == ':' && p[2] >= '0' && p[2] <= '3') {
                    nr = static_cast<uint8_t>(p[2] - '0');
                    p += 3u;
                } else {
                    ++p;
                }
            }
        }
    } else if (strncmp(cmd, kCmdFlip, 5u) == 0) {
        const char *p = cmd + 5u;
        while (*p) {
            if ((p[0] == 'f' || p[0] == 'F') && p[1] == ':' && (p[2] == '0' || p[2] == '1')) {
                ff = static_cast<uint8_t>(p[2] - '0');
                p += 3u;
            } else if ((p[0] == 'r' || p[0] == 'R') && p[1] == ':' && (p[2] == '0' || p[2] == '1')) {
                fr = static_cast<uint8_t>(p[2] - '0');
                p += 3u;
            } else {
                ++p;
            }
        }
    }
    if (nf == 0xffu && nr == 0xffu && ff == 0xffu && fr == 0xffu) return -22;
    IOLockLock(gCam.lock);
    if (nf <= 3u) gCam.rotFront = nf;
    if (nr <= 3u) gCam.rotRear  = nr;
    if (ff <= 1u) gCam.flipFront = ff;
    if (fr <= 1u) gCam.flipRear  = fr;
    IOLockUnlock(gCam.lock);
    return 0;
}

// ============================================================================
// Pure-kernel Virtual UVC 1.1 Bridge (BabylonCamUvcBridge.h)
// ============================================================================
extern "C" uint32_t babylon_cam_is_sensor_probed(uint32_t sensorId) {
    if (!gCam.initialized || sensorId >= kBabylonCamSensorCount) return 0u;
    return (gCam.probedChipIds[sensorId] != 0u) ? 1u : 0u;
}

extern "C" uint32_t babylon_cam_is_folded(void) {
    return (__atomic_load_n(&babylon_fold_closed, __ATOMIC_ACQUIRE) != 0u) ? 1u : 0u;
}

extern "C" int babylon_cam_uvc_start(uint32_t sensorId) {
    if (!gCam.initialized || !gCam.lock || !gL3.uvcFrameLock) return -19; // -ENODEV
    if (gCam.hwLevel < kBabylonCamLevelDmaRaw) return -19;
    if (sensorId >= kBabylonCamSensorCount || gCam.probedChipIds[sensorId] == 0u) return -19;

    IOLockLock(gCam.lock);
    if (gCam.streamState == kBabylonCamStateStreaming) {
        IOLockUnlock(gCam.lock);
        return -16; // -EBUSY (BabylonCameraUserClient owns hardware)
    }
    const bool sameActive = (__atomic_load_n(&gL3.running, __ATOMIC_ACQUIRE) != 0u &&
                             __atomic_load_n(&gL3.uvcMode, __ATOMIC_ACQUIRE) != 0u &&
                             __atomic_load_n(&gL3.stopReq, __ATOMIC_ACQUIRE) == 0u &&
                             gCam.activeSensor == sensorId);
    IOLockUnlock(gCam.lock);
    if (sameActive) return 0;

    // Stop any previous sensor cleanly before switching exclusive CSID-lite0/VFE-lite0 ownership.
    if (__atomic_load_n(&gL3.running, __ATOMIC_ACQUIRE) != 0u) {
        __atomic_store_n(&gL3.stopReq, 1u, __ATOMIC_RELEASE);
        IOLockLock(gL3.uvcFrameLock);
        IOLockWakeup(gL3.uvcFrameLock, &gL3.uvcRawSeq, false);
        IOLockUnlock(gL3.uvcFrameLock);
        for (unsigned w = 0u; w < 200u && __atomic_load_n(&gL3.running, __ATOMIC_ACQUIRE) != 0u; ++w) {
            IOSleep(10u);
        }
    }

    if (__atomic_exchange_n(&gL3.running, 1u, __ATOMIC_ACQ_REL) != 0u) return -16;

    IOLockLock(gCam.lock);
    if (gCam.streamState == kBabylonCamStateStreaming) {
        IOLockUnlock(gCam.lock);
        __atomic_store_n(&gL3.running, 0u, __ATOMIC_RELEASE);
        return -16;
    }
    gCam.activeSensor = sensorId;
    IOLockUnlock(gCam.lock);

    IOLockLock(gL3.uvcFrameLock);
    gL3.uvcLatestSlot   = 0xffu;
    gL3.uvcReadingSlot  = 0xffu;
    gL3.uvcRawSeq       = 0u;
    gL3.uvcCaptureAlive = 1u;
    IOLockUnlock(gL3.uvcFrameLock);

    __atomic_store_n(&gL3.uvcMode, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&gL3.stopReq, 0u, __ATOMIC_RELEASE);

    thread_t capThr = nullptr;
    if (kernel_thread_start(cameraCaptureThread, nullptr, &capThr) == KERN_SUCCESS && capThr) {
        thread_deallocate(capThr);
        return 0;
    }

    IOLockLock(gL3.uvcFrameLock);
    gL3.uvcCaptureAlive = 0u;
    IOLockUnlock(gL3.uvcFrameLock);
    __atomic_store_n(&gL3.uvcMode, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gL3.running, 0u, __ATOMIC_RELEASE);
    gCam.l3Err = 72u;
    return -5; // -EIO
}

extern "C" void babylon_cam_uvc_stop(void) {
    if (!gCam.initialized || !gL3.uvcFrameLock) return;
    if (__atomic_load_n(&gL3.uvcMode, __ATOMIC_ACQUIRE) == 0u) return;

    __atomic_store_n(&gL3.stopReq, 1u, __ATOMIC_RELEASE);
    IOLockLock(gL3.uvcFrameLock);
    IOLockWakeup(gL3.uvcFrameLock, &gL3.uvcRawSeq, false);
    IOLockUnlock(gL3.uvcFrameLock);

    for (unsigned w = 0u; w < 200u && __atomic_load_n(&gL3.running, __ATOMIC_ACQUIRE) != 0u; ++w) {
        IOSleep(10u);
    }
    __atomic_store_n(&gL3.uvcMode, 0u, __ATOMIC_RELEASE);
}

extern "C" int babylon_cam_uvc_grab_yuy2(uint8_t *dstYuy2, uint32_t width, uint32_t height,
                                         uint32_t *inOutSeq, uint32_t timeoutMs) {
    if (!dstYuy2 || !inOutSeq || !gCam.initialized || !gCam.lock || !gL3.uvcFrameLock) return -22;
    if (__atomic_load_n(&gL3.uvcMode, __ATOMIC_ACQUIRE) == 0u) return -5;

    const uint32_t wantSeq = *inOutSeq;
    uint32_t slot = 0xffu, seq = 0u, rawW = 0u, rawH = 0u, rawStride = 0u;
    uint8_t bayerOrder = 0u, sensorId = 0u;

    AbsoluteTime dl{};
    clock_interval_to_deadline(timeoutMs ? timeoutMs : 100u, kMillisecondScale, &dl);

    IOLockLock(gL3.uvcFrameLock);
    while (gL3.uvcCaptureAlive != 0u && gL3.uvcRawSeq == wantSeq) {
        const int wr = IOLockSleepDeadline(gL3.uvcFrameLock, &gL3.uvcRawSeq, dl, THREAD_UNINT);
        if (wr == THREAD_TIMED_OUT) break;
    }
    const bool alive = (gL3.uvcCaptureAlive != 0u);
    if (!alive) {
        IOLockUnlock(gL3.uvcFrameLock);
        return -5; // capture thread stopped/faulted
    }
    if (gL3.uvcRawSeq == wantSeq || gL3.uvcLatestSlot >= kL3PingPongSlots) {
        IOLockUnlock(gL3.uvcFrameLock);
        return -11; // -EAGAIN (warm-up or frame timeout)
    }
    slot              = gL3.uvcLatestSlot;
    gL3.uvcReadingSlot = slot;
    seq               = gL3.uvcRawSeq;
    rawW              = gL3.uvcRawW;
    rawH              = gL3.uvcRawH;
    rawStride         = gL3.uvcRawStride;
    bayerOrder        = gL3.uvcBayerOrder;
    sensorId          = gL3.uvcSensorId;
    const uint8_t *rawVa = gL3.bufVa[slot];
    IOLockUnlock(gL3.uvcFrameLock);

    IOLockLock(gCam.lock);
    const BabylonCamControls ctrl = gCam.controls;
    const bool isFront = (sensorId <= kBabylonCamSensorFrontOuter);
    const uint8_t rot90 = isFront ? gCam.rotFront : gCam.rotRear;
    const bool mirrorX = isFront ? (gCam.flipFront != 0u) : (gCam.flipRear != 0u);
    IOLockUnlock(gCam.lock);

    IspParams isp{};
    isp.blackLevel = 64u;
    isp.rGainQ10   = ctrl.awbEnable ? gL3.ae.rGainQ10 : static_cast<uint16_t>(ctrl.rGainQ10);
    isp.gGainQ10   = 1024u;
    isp.bGainQ10   = ctrl.awbEnable ? gL3.ae.bGainQ10 : static_cast<uint16_t>(ctrl.bGainQ10);
    isp.bayer      = static_cast<BayerOrder>(bayerOrder & 3u);

    uint32_t lumaMean = 0u, rMean = 0u, gMean = 0u, bMean = 0u;
    bool ok = false;
    if (rawVa) {
        buildIspLutRgb(isp, gL3.ae.digGainQ8, gL3.ispLut);
        ok = runIspParallel(rawVa, kL3SlotAllocBytes, rawW, rawH, rawStride,
                            isp, kBabylonCamPixFmtYUY2, width, height,
                            dstYuy2, size_t(width) * size_t(height) * 2u,
                            &lumaMean, &rMean, &gMean, &bMean,
                            rot90, mirrorX, &gL3.ispLut, true);
    }

    IOLockLock(gL3.uvcFrameLock);
    gL3.uvcReadingSlot = 0xffu;
    IOLockWakeup(gL3.uvcFrameLock, &gL3.uvcReadingSlot, false);
    IOLockUnlock(gL3.uvcFrameLock);

    if (!ok) return -5;

    *inOutSeq = seq;
    __atomic_store_n(&gCam.l3MeanLuma, static_cast<uint8_t>(lumaMean > 255u ? 255u : lumaMean), __ATOMIC_RELAXED);
    IOLockLock(gCam.lock);
    ++gCam.stats.framesProduced;
    gCam.stats.lastSofNs = camNowNs();
    if (ctrl.awbEnable) gL3.ae.stepAwb(rMean, gMean, bMean);
    IOLockUnlock(gCam.lock);
    return 0;
}

extern "C" uint32_t babylon_cam_get_avg_isp_us(void) {
    return __atomic_load_n(&gCam.ispAvgUs, __ATOMIC_RELAXED);
}
