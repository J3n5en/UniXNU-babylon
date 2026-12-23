// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi MIX Fold 3 (babylon, SM8550): ADSP SSC Sensor Hub driver.
//   - ADSP GLINK "fastrpcglink-apps-dsp" read-only apps_std reverse tunnel
//     over SM8550 shared SMMU pass-through (bypass) bank (SmmuBypass.h + AppsSmmuLock),
//     avoiding SM8550 Gunyah hypervisor Stage-1 reset on ADSP streams.
//   - Low-32-bit Write-Combine DMA buffer (default 0xd0020000, 64 KiB, zero memset/bzero on WC).
//   - QMI SNS_CLIENT_SVC (0x190 = 400) Nanopb client via ShengQrtr client port 0x4201:
//     subscribes to hinge_angle, hall, device_orient, accel, ambient_light.
//   - Drives babylon foldable inner <-> outer detection (25/45 deg hysteresis, 300 ms dwell)
//     and iPadOS-grade 4-way orientation debounce.
//   - Gated by boot-arg `babylon-sns=1` (safe instant fallback when unset/0).
#include "BabylonColorAls.h"
#include "BabylonSensorsProto.h"
#include "ShengAdsp.h"
#include "SmmuBypass.h"
#include "TouchBoard.h"

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>

extern "C" {
int  sheng_fw_open(const char *path, void **handle, uint64_t *size);
int  sheng_fw_read(void *handle, uint64_t offset, void *to, size_t length);
void sheng_fw_close(void *handle);

typedef void (*ShengQrtrClientRx)(void *context, uint32_t src_node, uint32_t src_port,
                                  const uint8_t *data, uint32_t length);
int  sheng_qrtr_bind_port(uint32_t port, ShengQrtrClientRx rx, void *context);
int  sheng_qrtr_send_data(uint32_t from_port, uint32_t dst_node, uint32_t dst_port,
                          const uint8_t *data, uint32_t length);
int  sheng_qrtr_find_service(uint32_t service, uint32_t *out_node, uint32_t *out_port,
                             uint32_t *out_inst);

bool sm8550_apps_smmu_lock(void);
void sm8550_apps_smmu_unlock(void);

extern volatile uint32_t babylon_fold_closed;
extern volatile uint32_t babylon_fold_events;
extern int babylon_set_active_display(uint32_t mode);
volatile uint32_t babylon_als_hid_sent = 0u;
}

using namespace babylon_sensors;

#define SNS_DC __attribute__((section("__DATA_CONST,__const")))
#define SNS_LOG(fmt, ...) do {                                              \
    static const char _sns_fmt[] SNS_DC = fmt;                              \
    _Pragma("clang diagnostic push")                                        \
    _Pragma("clang diagnostic ignored \"-Wformat-nonliteral\"")             \
    IOLog(_sns_fmt, ##__VA_ARGS__);                                         \
    _Pragma("clang diagnostic pop")                                         \
} while (0)

namespace {

struct SmmuLockGuard {
    bool held;
    SmmuLockGuard() : held(sm8550_apps_smmu_lock()) {}
    ~SmmuLockGuard() { if (held) sm8550_apps_smmu_unlock(); }
    bool ready() const { return held; }
    SmmuLockGuard(const SmmuLockGuard &) = delete;
    SmmuLockGuard &operator=(const SmmuLockGuard &) = delete;
};

static const char kRegVfsPath0[] SNS_DC = "/private/var/ngpu/firmware/sensors_registry.bin";
static const char kRegVfsPath1[] SNS_DC = "/private/var/firmware/qcom/sm8550/babylon/sensors_registry.bin";
static const char kRegVfsPath2[] SNS_DC = "/Users/babylon/Library/Firmware/sensors_registry.bin";
static const char *const kSensorsRegVfsPaths[] = {
    kRegVfsPath0,
    kRegVfsPath1,
    kRegVfsPath2,
};

// Default 64 KiB low-32-bit DMA region in the UEFI conventional gap 0xCCF80000..0xD8000000,
// right after AudioProbe (0xd0000000..0xd0010000) and DSI LP slots (0xd0010800..0xd0010fff).
// Wave 2B board.toml must extend owned_memory_outside_reserved to "0xd0000000:0x30000".
static constexpr uint64_t kDefaultFrpcLowPa = 0xd0020000ULL;
static constexpr uint32_t kFrpcBufSize      = 65536u; // 16 x 4 KiB slots

static uint64_t nowMs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

// Explicit Write-Combine safe memory helpers: NEVER invoke ARM64 memset/bzero (DC ZVA)
// on kIOMapWriteCombineCache mappings (PORTING_NOTES.md #2).
static void wcZero(volatile uint8_t *dst, size_t len) {
    size_t i = 0;
    while (i < len && ((reinterpret_cast<uintptr_t>(dst + i) & 7u) != 0u)) {
        dst[i++] = 0u;
    }
    volatile uint64_t *d64 = reinterpret_cast<volatile uint64_t *>(dst + i);
    size_t n64 = (len - i) / 8u;
    for (size_t k = 0; k < n64; ++k) d64[k] = 0ULL;
    i += n64 * 8u;
    while (i < len) dst[i++] = 0u;
    __asm__ volatile("dsb sy" ::: "memory");
}

static void wcCopyTo(volatile uint8_t *dst, const void *src, size_t len) {
    const uint8_t *s = static_cast<const uint8_t *>(src);
    for (size_t i = 0; i < len; ++i) dst[i] = s[i];
    __asm__ volatile("dsb sy" ::: "memory");
}

static void wcCopyFrom(void *dst, const volatile uint8_t *src, size_t len) {
    __asm__ volatile("dsb sy" ::: "memory");
    uint8_t *d = static_cast<uint8_t *>(dst);
    for (size_t i = 0; i < len; ++i) d[i] = src[i];
}

static void wcWrLe32(volatile uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xffu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xffu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xffu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xffu);
}

static void wcWrLe64(volatile uint8_t *p, uint64_t v) {
    wcWrLe32(p, static_cast<uint32_t>(v & 0xffffffffu));
    wcWrLe32(p + 4, static_cast<uint32_t>(v >> 32));
}

struct MmioWin {
    IOMemoryMap *map;
    volatile uint8_t *va;

    bool open(uint64_t phys, uint64_t size, IOOptionBits cache = kIOMapInhibitCache) {
        if (va) return true;
        const uint64_t granule = PAGE_SIZE;
        const uint64_t offset  = phys & (granule - 1u);
        const uint64_t span    = (size + offset + granule - 1u) & ~(granule - 1u);
        IODeviceMemory *mem = IODeviceMemory::withRange(phys - offset, span);
        if (!mem) return false;
        map = mem->map(kIOMapAnywhere | cache);
        mem->release();
        if (!map) return false;
        va = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress() + offset);
        return va != nullptr;
    }

    void close() {
        if (map) { map->release(); map = nullptr; }
        va = nullptr;
    }
};

static uint32_t smmuRd(void *ctx, unsigned off) {
    const volatile uint32_t *p = reinterpret_cast<const volatile uint32_t *>(
        static_cast<volatile uint8_t *>(ctx) + off);
    return *p;
}

static void smmuWr(void *ctx, unsigned off, uint32_t val) {
    volatile uint32_t *p = reinterpret_cast<volatile uint32_t *>(
        static_cast<volatile uint8_t *>(ctx) + off);
    *p = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

enum SnsKindIdx : uint32_t {
    kKindHingeAngle  = 0,
    kKindDigitalHall = 1,
    kKindHall        = 2,
    kKindDevOrient   = 3,
    kKindAccel       = 4,
    kKindLight       = 5,
    kKindLightSec    = 6,
    kKindLightBack   = 7,
    kKindFoldStatus  = 8,
    kKindLidAngle    = 9,
    kKindXiaomiAls   = 10,
    kKindAlsFront    = 11,
    kKindPadWiseRgb  = 12,
    kKindWiseRgb     = 13,
    kKindDualCct     = 14,
    kKindCctFront    = 15,
    kKindCctFrontSec = 16,
    kKindCctBack     = 17,
    kKindCount       = 18,
};

static const char kKindName0[]  SNS_DC = "hinge_angle";
static const char kKindName1[]  SNS_DC = "digital_hall_switch";
static const char kKindName2[]  SNS_DC = "hall";
static const char kKindName3[]  SNS_DC = "device_orient";
static const char kKindName4[]  SNS_DC = "accel";
static const char kKindName5[]  SNS_DC = "ambient_light";
static const char kKindName6[]  SNS_DC = "ambient_light_sec";
static const char kKindName7[]  SNS_DC = "ambient_light_back";
static const char kKindName8[]  SNS_DC = "fold_status";
static const char kKindName9[]  SNS_DC = "lid_angle";
static const char kKindName10[] SNS_DC = "xiaomi_als";
static const char kKindName11[] SNS_DC = "als_front";
static const char kKindName12[] SNS_DC = "pad_wise_rgb";
static const char kKindName13[] SNS_DC = "wise_rgb";
static const char kKindName14[] SNS_DC = "dual_cct";
static const char kKindName15[] SNS_DC = "cct_front";
static const char kKindName16[] SNS_DC = "cct_front_sec";
static const char kKindName17[] SNS_DC = "cct_back";

static const char *const kKindNames[kKindCount] = {
    kKindName0, kKindName1, kKindName2, kKindName3, kKindName4,
    kKindName5, kKindName6, kKindName7,
    kKindName8, kKindName9, kKindName10, kKindName11, kKindName12, kKindName13,
    kKindName14, kKindName15, kKindName16, kKindName17,
};

static const bool kKindDefaultOnly[kKindCount] SNS_DC = {
    true, true, true, true, true,
    false, false, false,
    true, true, false, false, false, false,
    false, false, false, false,
};

static const bool kKindIsStream[kKindCount] SNS_DC = {
    false, false, false, false, true,
    false, false, false,
    false, false, false, false, false, false,
    false, false, false, false,
};

static int cctKindToChannel(int match) {
    if (match == static_cast<int>(kKindDualCct))     return 0;
    if (match == static_cast<int>(kKindCctFront))    return 1;
    if (match == static_cast<int>(kKindCctFrontSec)) return 2;
    if (match == static_cast<int>(kKindCctBack))     return 3;
    return -1;
}

static bool isHallKind(int match) {
    return match == static_cast<int>(kKindDigitalHall) ||
           match == static_cast<int>(kKindHall);
}

static bool isAlsKind(int match) {
    return match == static_cast<int>(kKindLight) ||
           match == static_cast<int>(kKindLightSec) ||
           match == static_cast<int>(kKindLightBack) ||
           match == static_cast<int>(kKindXiaomiAls) ||
           match == static_cast<int>(kKindAlsFront) ||
           match == static_cast<int>(kKindPadWiseRgb) ||
           match == static_cast<int>(kKindWiseRgb);
}

struct FrpcFd {
    const uint8_t *data;
    uint32_t size;
    uint32_t pos;
    bool used;
};

struct FrpcDir {
    char     prefix[64];
    uint32_t idx;
    bool     used;
};

struct SnsSlot {
    uint64_t low;
    uint64_t high;
    bool     answered;
    bool     found;
    bool     active;
    uint32_t samples;
    uint32_t lastMsgId;
    int32_t  lastVals[4];
    uint32_t lastValCount;
    uint32_t lastAcc;
    uint64_t lastSampleMs;
};

struct SensorState {
    // GLINK FastRPC channel
    ShengAdspChannel *frpcChan;
    volatile uint32_t frpcUp;
    volatile uint32_t qrtrBound;

    // Discovered SNS_CLIENT_SVC (0x190) endpoint on ADSP QRTR
    volatile uint32_t snsNode;
    volatile uint32_t snsPort;
    volatile uint32_t snsInst;

    // SM8550 SMMU bypass + low-32-bit WC DMA window
    MmioWin  smmu;
    MmioWin  dmaWin;
    uint64_t dmaPa;
    uint32_t smmuRoutedMask;
    uint32_t smmuBank;
    uint32_t smmuPages;
    volatile uint32_t smmuLive;

    // FastRPC state
    volatile uint64_t frpcRspCtx;
    volatile int32_t  frpcRspRet;
    volatile uint32_t frpcRspSeq;
    uint32_t frpcSeq;
    uint32_t activeSessionSid;
    uint32_t activeSidPos;
    uint32_t attachRmid;
    int32_t  attachRc;
    uint32_t lastSmmuFsr;
    volatile uint32_t frpcAttached;
    volatile uint32_t frpcThreadRunning;
    volatile uint32_t frpcStopReq;
    uint32_t frpcReqsServed;
    uint32_t frpcOpens;
    uint32_t frpcOpenFails;
    uint32_t frpcReads;
    uint32_t frpcReadBytes;
    uint32_t frpcStats;
    uint32_t frpcStatMisses;
    uint32_t frpcWrites;
    uint32_t frpcUnsup;
    uint64_t frpcUnsupMask;
    uint32_t frpcDirOpens;
    uint32_t frpcDirReads;
    uint32_t frpcTraceLen;
    uint32_t frpcErrTraceLen;
    FrpcFd   fds[24];
    FrpcDir  dirs[8];

    // Loaded RO sensor registry archive (`OPDSNSR1`)
    uint8_t *regBlob;
    uint64_t regBlobSize;

    // Heap-resident working buffers (keeps all function stack frames <= 256 B)
    uint8_t     frpcData[kFrpcReadMax];
    uint8_t     frpcRetEnc[kFrpcReadMax + 256u];
    uint8_t     frpcInBufs[1024u];
    uint8_t     frpcErrBuf[256u];
    uint8_t     frpcDirentOut[264u];
    char        tmpName[224u];
    char        tmpVpath[128u];
    char        tmpDirPrefix[64u];
    char        tmpEnv[40u];
    char        tmpMode[16u];
    char        frpcTrace[320u];
    char        frpcErrTrace[320u];
    uint8_t     qmiTxBuf[256u];
    SnsIndEvent indEvs[8];

    // QMI SNS_CLIENT_SVC state
    uint16_t snsTxn;
    uint32_t snsRespOk;
    uint32_t snsRespErr;
    uint32_t snsIndCnt;
    uint32_t snsAccelHz;
    SnsSlot  slots[kKindCount];

    // Orientation state
    OrientFilterState orientFilter;
    uint32_t          orientSource; // 0=auto, 1=device_orient, 2=accel
    volatile int32_t  pubOrient;    // -1 unknown, or 0..3
    volatile uint32_t pubOrientSeq;

    // Foldable hinge state
    HingeFilterState  hingeFilter;
    volatile uint32_t autoFoldEnabled;
    volatile uint32_t foldWorkBusy;
    volatile uint32_t hingeDwellBusy;
    volatile int32_t  foldPendingMode; // -1 none, 0 inner, 1 outer

    // Under-OLED ambient light sensor (ALS) state (primary inner + secondary outer)
    AlsFilterState    alsFilter;
    AlsFilterState    alsSecFilter;
    int32_t           activeAlsKind;    // primary ALS kind (-1 if none)
    int32_t           activeAlsSecKind; // secondary outer ALS kind (-1 if none)

    // Color-ALS / True Tone spectral CCT fusion state (dual_cct, cct_front, cct_front_sec, cct_back)
    babylon_color_als::ColorAlsFilterState colorAlsFilter;

    // Sleep state
    volatile uint32_t sleeping;
    volatile uint32_t wakeWorkBusy;
    volatile uint32_t wakeWorkPending;
    bool wasAccelActiveBeforeSleep;
    bool wasDoActiveBeforeSleep;
    bool wasLightActiveBeforeSleep;
    bool wasLightSecActiveBeforeSleep;
    uint8_t wasCctActiveMask;

    void (*volatile orientCb)(int32_t orient, uint32_t seq);
    void (*volatile foldCb)(int closed, int32_t angle_mdeg, uint32_t seq);
};

static SensorState *gSns = nullptr;
static IOLock *gSnsLock = nullptr;
static IOLock *gHingeLock = nullptr;
static IOLock *gColorAlsLock = nullptr;
// Persists runtime sysctl kern.unixnu_babylon_auto_fold=0|1 even if set before gSns init.
static volatile int32_t gEarlyAutoFold = -1; // -1 unset, 0 off, 1 on

// ---- Async Display Fold Worker (never blocks GLINK/QRTR RX callback!) ----
static void foldActionWorker(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "babylon-sns-fold");
    for (;;) {
        int32_t mode = __atomic_exchange_n(&gSns->foldPendingMode, -1, __ATOMIC_ACQ_REL);
        if (mode < 0) break;
        int rc = babylon_set_active_display(static_cast<uint32_t>(mode));
        SNS_LOG("babylon-sns: auto-fold switch -> %s (mode=%d rc=%d)\n",
              mode ? "OUTER" : "INNER", mode, rc);
    }
    __atomic_store_n(&gSns->foldWorkBusy, 0u, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
}

__attribute__((noinline))
static void dispatchFoldAction(bool closed, int32_t angleMilli, const char *srcTag) {
    if (!gSns) return;
    __atomic_store_n(&babylon_fold_closed, closed ? 1u : 0u, __ATOMIC_RELEASE);
    __atomic_fetch_add(&babylon_fold_events, 1u, __ATOMIC_RELAXED);
    SNS_LOG("babylon-sns: FOLD=%s (angle=%d mdeg seq=%u via=%s)\n",
          closed ? "CLOSED/OUTER" : "OPEN/INNER", angleMilli, gSns->hingeFilter.seq, srcTag);

    void (*cb)(int, int32_t, uint32_t) = __atomic_load_n(&gSns->foldCb, __ATOMIC_ACQUIRE);
    if (cb) cb(closed ? 1 : 0, angleMilli, gSns->hingeFilter.seq);

    if (__atomic_load_n(&gSns->autoFoldEnabled, __ATOMIC_ACQUIRE) != 0u) {
        __atomic_store_n(&gSns->foldPendingMode, closed ? 1 : 0, __ATOMIC_RELEASE);
        if (__atomic_exchange_n(&gSns->foldWorkBusy, 1u, __ATOMIC_ACQ_REL) == 0u) {
            thread_t th = nullptr;
            if (kernel_thread_start(foldActionWorker, nullptr, &th) == KERN_SUCCESS) {
                thread_deallocate(th);
            } else {
                __atomic_store_n(&gSns->foldWorkBusy, 0u, __ATOMIC_RELEASE);
            }
        }
    }
}

// One-shot async dwell confirmation for on-change hinge_angle samples:
// confirms a pending candClosed after dwellMs even if the hinge stopped moving and no
// second on-change indication arrives.
static void hingeDwellWorker(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "babylon-hinge-dwell");
    for (;;) {
        IOSleep(130);
        if (!gSns || !gHingeLock) break;
        HingeAction act = kHingeActionNone;
        int32_t angleMilli = -1;
        bool keepWaiting = false;
        IOLockLock(gHingeLock);
        act = hingeFilterTick(gSns->hingeFilter, nowMs());
        angleMilli = gSns->hingeFilter.lastAngleMilli;
        keepWaiting = (act == kHingeActionNone && gSns->hingeFilter.candClosed >= 0);
        IOLockUnlock(gHingeLock);
        if (act == kHingeActionFoldOuter) {
            dispatchFoldAction(true, angleMilli, "hinge-dwell");
            break;
        }
        if (act == kHingeActionUnfoldInner) {
            dispatchFoldAction(false, angleMilli, "hinge-dwell");
            break;
        }
        if (keepWaiting) continue;
        __atomic_store_n(&gSns->hingeDwellBusy, 0u, __ATOMIC_RELEASE);
        IOLockLock(gHingeLock);
        const bool recheck = (gSns->hingeFilter.candClosed >= 0);
        IOLockUnlock(gHingeLock);
        if (recheck && __atomic_exchange_n(&gSns->hingeDwellBusy, 1u, __ATOMIC_ACQ_REL) == 0u) {
            continue;
        }
        thread_terminate(current_thread());
        return;
    }
    if (gSns) __atomic_store_n(&gSns->hingeDwellBusy, 0u, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
}

static void scheduleHingeDwell() {
    if (!gSns) return;
    if (__atomic_exchange_n(&gSns->hingeDwellBusy, 1u, __ATOMIC_ACQ_REL) == 0u) {
        thread_t th = nullptr;
        if (kernel_thread_start(hingeDwellWorker, nullptr, &th) == KERN_SUCCESS) {
            thread_deallocate(th);
        } else {
            __atomic_store_n(&gSns->hingeDwellBusy, 0u, __ATOMIC_RELEASE);
        }
    }
}

static void publishOrient(int32_t orient, const char *srcTag) {
    if (!gSns || orient < 0 || orient > 3) return;
    int32_t prev = __atomic_load_n(&gSns->pubOrient, __ATOMIC_ACQUIRE);
    if (prev == orient) return;
    uint32_t seq = __atomic_fetch_add(&gSns->pubOrientSeq, 1u, __ATOMIC_ACQ_REL) + 1u;
    __atomic_store_n(&gSns->pubOrient, orient, __ATOMIC_RELEASE);
    SNS_LOG("babylon-sns: ORIENT=%d (%u deg) seq=%u via=%s\n",
          orient, static_cast<unsigned>(orient * 90), seq, srcTag);
    void (*cb)(int32_t, uint32_t) = __atomic_load_n(&gSns->orientCb, __ATOMIC_ACQUIRE);
    if (cb) cb(orient, seq);
}

// ---- SM8550 SMMU Bypass + Low-32-bit DMA Setup ----
__attribute__((noinline))
static bool setupFastRpcSmmu() {
    if (!gSns) return false;
    if (__atomic_load_n(&gSns->smmuLive, __ATOMIC_ACQUIRE)) return true;

    uint64_t pa = kDefaultFrpcLowPa;
    (void)PE_parse_boot_argn("babylon-sns-pa", &pa, sizeof(pa));
    if ((pa & 0xfffULL) != 0ULL || pa + kFrpcBufSize > 0x100000000ULL) {
        SNS_LOG("babylon-sns: invalid low DMA pa=0x%llx\n", static_cast<unsigned long long>(pa));
        return false;
    }
    if (!gSns->dmaWin.open(pa, kFrpcBufSize, kIOMapWriteCombineCache)) {
        SNS_LOG("babylon-sns: map low DMA pa=0x%llx failed\n", static_cast<unsigned long long>(pa));
        return false;
    }
    wcZero(gSns->dmaWin.va, kFrpcBufSize);
    gSns->dmaPa = pa;

    if (!gSns->smmu.open(TB_APPS_SMMU_BASE, TB_APPS_SMMU_SIZE, kIOMapInhibitCache)) {
        SNS_LOG("babylon-sns: map apps_smmu failed\n");
        return false;
    }

    struct smmu_io io = {
        const_cast<uint8_t *>(gSns->smmu.va),
        smmuRd,
        smmuWr,
    };
    SmmuLockGuard smmuGuard;
    if (!smmuGuard.ready()) {
        SNS_LOG("babylon-sns: sm8550_apps_smmu_lock busy\n");
        return false;
    }

    uint32_t mask = 0u;
    uint32_t bank = 0u;
    uint32_t pages = 0u;
    const uint16_t allSids[6] = {
        kSm8550FastRpcSids[0],    kSm8550FastRpcSids[1],    kSm8550FastRpcSids[2],
        kSm8550FastRpcAltSids[0], kSm8550FastRpcAltSids[1], kSm8550FastRpcAltSids[2],
    };
    for (unsigned i = 0; i < 6u; ++i) {
        struct smmu_plan plan = smmu_plan_bypass(&io, allSids[i], pa, kFrpcBufSize);
        const char *err = plan.error ? plan.error : smmu_configure_bypass(&io, &plan, allSids[i]);
        if (!err) {
            mask |= (1u << i);
            bank  = plan.bank;
            pages = plan.pages;
        } else {
            SNS_LOG("babylon-sns: SMMU bypass SID 0x%x failed: %s\n", allSids[i], err);
        }
    }
    gSns->smmuRoutedMask = mask;
    gSns->smmuBank       = bank;
    gSns->smmuPages      = pages;
    if ((mask & 1u) == 0u) return false;

    __atomic_store_n(&gSns->smmuLive, 1u, __ATOMIC_RELEASE);
    const uint64_t dspBase = pa | (static_cast<uint64_t>(gSns->activeSessionSid) << gSns->activeSidPos);
    SNS_LOG("babylon-sns: SMMU bypass UP bank=%u mask=0x%x pa=0x%llx sid=%u sidPos=%u dsp=0x%llx\n",
          bank, mask, static_cast<unsigned long long>(pa), gSns->activeSessionSid, gSns->activeSidPos,
          static_cast<unsigned long long>(dspBase));
    return true;
}

static uint32_t readBypassCbFsr() {
    if (!gSns || !__atomic_load_n(&gSns->smmuLive, __ATOMIC_ACQUIRE) || !gSns->smmu.va || !gSns->smmuPages) {
        return 0xffffffffu;
    }
    const unsigned off = (gSns->smmuPages + gSns->smmuBank) * 4096u + 0x58u;
    if (off + 4u > TB_APPS_SMMU_SIZE) return 0xffffffffu;
    return smmuRd(const_cast<uint8_t *>(gSns->smmu.va), off);
}

// ---- ADSP GLINK "fastrpcglink-apps-dsp" Callbacks ----
static void frpcStateCb(void *, int up) {
    if (!gSns) return;
    __atomic_store_n(&gSns->frpcUp, up ? 1u : 0u, __ATOMIC_RELEASE);
    SNS_LOG("babylon-sns: fastrpcglink-apps-dsp state=%s\n", up ? "UP" : "DOWN");
}

static void frpcRecvCb(void *, const uint8_t *data, uint32_t len) {
    if (!gSns || len < 12u) return;
    gSns->frpcRspCtx = rdLe64(data);
    gSns->frpcRspRet = static_cast<int32_t>(rdLe32(data + 8u));
    __atomic_fetch_add(&gSns->frpcRspSeq, 1u, __ATOMIC_ACQ_REL);
}

// ---- FastRPC Invoke Engine (WC-safe, bypass low-32-bit PA) ----
struct FrpcBuf {
    void    *ptr;
    uint32_t len;
};

__attribute__((noinline))
static int32_t frpcInvoke(uint32_t clientId, uint32_t handle, uint32_t method,
                          const FrpcBuf *in, uint32_t nin,
                          const FrpcBuf *out, uint32_t nout,
                          uint32_t slot, uint32_t spanPages,
                          uint32_t waitMs, bool keepWaitingOnStop) {
    if (!gSns || !gSns->frpcChan || !__atomic_load_n(&gSns->frpcUp, __ATOMIC_ACQUIRE) ||
        !__atomic_load_n(&gSns->smmuLive, __ATOMIC_ACQUIRE)) {
        return INT32_MIN;
    }
    const uint32_t n = nin + nout;
    if (n > 8u || slot + spanPages > (kFrpcBufSize / 4096u)) return INT32_MIN;

    volatile uint8_t *b = gSns->dmaWin.va + static_cast<size_t>(slot) * 0x1000u;
    const uintptr_t va  = reinterpret_cast<uintptr_t>(b);
    const uint32_t sid  = gSns->activeSessionSid ? gSns->activeSessionSid : kFrpcSessionSid;
    const uint32_t spos = gSns->activeSidPos ? gSns->activeSidPos : kFrpcSidPos;
    const uint64_t dsp  = (gSns->dmaPa + static_cast<uint64_t>(slot) * 0x1000ULL) |
                          (static_cast<uint64_t>(sid) << spos);
    const uint32_t spanBytes = spanPages * 0x1000u;
    const uint32_t meta = 40u * n + 8u * 16u + 4u * 64u + 4u;
    uint32_t off = (meta + 127u) & ~127u;

    wcZero(b, spanBytes);
    for (uint32_t i = 0u; i < n; ++i) {
        const FrpcBuf &x = (i < nin) ? in[i] : out[i - nin];
        uint64_t pv = 0u, page = 0u, pages = 0u;
        if (x.len != 0u) {
            off = (off + 127u) & ~127u;
            if (off + x.len > spanBytes) return INT32_MIN;
            pv    = static_cast<uint64_t>(va + off);
            page  = (dsp + off) & ~0xfffULL;
            pages = (((dsp + off + x.len - 1ULL) & ~0xfffULL) - page) / 0x1000ULL + 1ULL;
            if (i < nin && x.ptr) wcCopyTo(b + off, x.ptr, x.len);
            off += x.len;
        }
        wcWrLe64(b + 16u * i, pv);
        wcWrLe64(b + 16u * i + 8u, x.len);
        wcWrLe32(b + 16u * n + 8u * i, x.len ? 1u : 0u);
        wcWrLe32(b + 16u * n + 8u * i + 4u, i);
        wcWrLe64(b + 24u * n + 16u * i, page);
        wcWrLe64(b + 24u * n + 16u * i + 8u, pages * 0x1000ULL);
    }
    __asm__ volatile("dsb sy" ::: "memory");

    gSns->frpcSeq++;
    const uint64_t ctx = (static_cast<uint64_t>((slot + 1u) & 0xffu) << 8) |
                         (static_cast<uint64_t>(gSns->frpcSeq) << 16) | kFrpcPdSensors;
    const uint32_t sc  = ((method & 0x1fu) << 24) | ((nin & 0xffu) << 16) | ((nout & 0xffu) << 8);
    const uint32_t w[10] = {
        clientId, 1001u,
        static_cast<uint32_t>(ctx), static_cast<uint32_t>(ctx >> 32),
        handle, sc,
        static_cast<uint32_t>(dsp), static_cast<uint32_t>(dsp >> 32),
        (off + 0xfffu) & ~0xfffu, 0u,
    };

    uint32_t seq = __atomic_load_n(&gSns->frpcRspSeq, __ATOMIC_ACQUIRE);
    if (sheng_adsp_send(gSns->frpcChan, w, sizeof(w)) != 0) return INT32_MIN;

    const uint64_t t0 = nowMs();
    for (;;) {
        const uint32_t cur = __atomic_load_n(&gSns->frpcRspSeq, __ATOMIC_ACQUIRE);
        if (cur != seq) {
            seq = cur;
            if (gSns->frpcRspCtx != ctx) continue;
            off = (meta + 127u) & ~127u;
            for (uint32_t i = 0u; i < n; ++i) {
                const FrpcBuf &x = (i < nin) ? in[i] : out[i - nin];
                if (x.len != 0u) {
                    off = (off + 127u) & ~127u;
                    if (i >= nin && x.ptr) wcCopyFrom(x.ptr, b + off, x.len);
                    off += x.len;
                }
            }
            return gSns->frpcRspRet;
        }
        if (__atomic_load_n(&gSns->frpcStopReq, __ATOMIC_ACQUIRE)) return INT32_MIN;
        if (!keepWaitingOnStop && (nowMs() - t0) >= waitMs) return INT32_MIN;
        IOSleep(keepWaitingOnStop ? 5 : 2);
    }
}

// ---- Read-Only apps_std Handler ----
__attribute__((noinline))
static void traceFrpcOk(char tag, const char *detail) {
    if (!gSns) return;
    appendFrpcTraceToken(gSns->frpcTrace, sizeof(gSns->frpcTrace), &gSns->frpcTraceLen, tag, detail);
}

__attribute__((noinline))
static void traceFrpcErr(char tag, const char *detail) {
    if (!gSns) return;
    appendFrpcTraceToken(gSns->frpcErrTrace, sizeof(gSns->frpcErrTrace), &gSns->frpcErrTraceLen, tag, detail);
}

__attribute__((noinline))
static void openVirtualFile(const char *env, const char *name, const char *mode,
                            uint32_t *outFd, uint32_t *res) {
    bool isWrite = (mode[0] == 'w' || mode[0] == 'a' || strchr(mode, '+') != nullptr);
    bool isDir = false;
    const uint8_t *fdata = nullptr;
    uint32_t fsize = 0u;

    if (isWrite) {
        *res = kAeeEUnsupported;
        gSns->frpcWrites++;
        gSns->frpcOpenFails++;
        traceFrpcErr('W', name);
    } else if (!mapDspPathToVirtual(env, name, gSns->tmpVpath,
                                    sizeof(gSns->tmpVpath), &isDir) || isDir) {
        *res = isDir ? kAeeEFailed : kAeeEBadParm;
        gSns->frpcOpenFails++;
        traceFrpcErr('U', name);
        if (gSns->frpcOpenFails <= 32u) {
            SNS_LOG("babylon-sns: apps_std fopen UNMAPPED '%s' (env='%s')\n",
                  name, env ? env : "");
        }
    } else if (!lookupSensorRegFile(gSns->regBlob, gSns->regBlobSize,
                                    gSns->tmpVpath, &fdata, &fsize)) {
        *res = kAeeEFailed;
        gSns->frpcOpenFails++;
        traceFrpcErr('M', gSns->tmpVpath);
        if (gSns->frpcOpenFails <= 32u) {
            SNS_LOG("babylon-sns: apps_std fopen MISS '%s' -> '%s'\n",
                  name, gSns->tmpVpath);
        }
    } else {
        uint32_t f = 0u;
        while (f < 24u && gSns->fds[f].used) ++f;
        if (f >= 24u) {
            *res = kAeeEFailed;
            gSns->frpcOpenFails++;
            traceFrpcErr('F', gSns->tmpVpath);
        } else {
            gSns->fds[f] = { fdata, fsize, 0u, true };
            *outFd = f + 1u;
            *res   = kAeeSuccess;
            gSns->frpcOpens++;
            if (gSns->frpcOpens <= 10u) {
                traceFrpcOk('O', gSns->tmpVpath);
            }
        }
    }
}

__attribute__((noinline))
static bool mapDspPathNoInline(const char *env, const char *dspPath,
                               char *outVpath, size_t outCap, bool *outIsDir) {
    return mapDspPathToVirtual(env, dspPath, outVpath, outCap, outIsDir);
}

__attribute__((noinline))
static bool mapDspDirNoInline(const char *dspPath, char *outPrefix, size_t outCap) {
    return mapDspDirToVirtualPrefix(dspPath, outPrefix, outCap);
}

__attribute__((noinline))
static uint32_t handleAppsStd(uint32_t method, const uint8_t *const *p, const uint32_t *s,
                              uint32_t got, uint32_t nout, uint32_t *res) {
    uint32_t po[24];
    bzero(po, sizeof(po));
    const void *pp[4] = { po, gSns->frpcData, nullptr, nullptr };
    uint32_t sz[4]    = { 0u, 0u, 0u, 0u };
    *res = kAeeEUnsupported;
    uint32_t extMid = 0u;

    if (method == 0u && got >= 3u) { // apps_std_fopen
        uint32_t nl = s[1] < sizeof(gSns->tmpName) - 1u ? s[1] : static_cast<uint32_t>(sizeof(gSns->tmpName) - 1u);
        uint32_t ml = s[2] < sizeof(gSns->tmpMode) - 1u ? s[2] : static_cast<uint32_t>(sizeof(gSns->tmpMode) - 1u);
        memcpy(gSns->tmpName, p[1], nl); gSns->tmpName[nl] = '\0';
        memcpy(gSns->tmpMode, p[2], ml); gSns->tmpMode[ml] = '\0';
        sz[0] = 4u;
        openVirtualFile(nullptr, gSns->tmpName, gSns->tmpMode, &po[0], res);
    } else if (method == 19u && got >= 5u) { // apps_std_fopen_with_env
        uint32_t el = s[1] < sizeof(gSns->tmpEnv)  - 1u ? s[1] : static_cast<uint32_t>(sizeof(gSns->tmpEnv)  - 1u);
        uint32_t nl = s[3] < sizeof(gSns->tmpName) - 1u ? s[3] : static_cast<uint32_t>(sizeof(gSns->tmpName) - 1u);
        uint32_t ml = s[4] < sizeof(gSns->tmpMode) - 1u ? s[4] : static_cast<uint32_t>(sizeof(gSns->tmpMode) - 1u);
        memcpy(gSns->tmpEnv,  p[1], el); gSns->tmpEnv[el]  = '\0';
        memcpy(gSns->tmpName, p[3], nl); gSns->tmpName[nl] = '\0';
        memcpy(gSns->tmpMode, p[4], ml); gSns->tmpMode[ml] = '\0';
        sz[0] = 4u;
        openVirtualFile(gSns->tmpEnv, gSns->tmpName, gSns->tmpMode, &po[0], res);
    } else if ((method == 2u || method == 14u || method == 23u) && got >= 1u && s[0] >= 4u) {
        // apps_std_fflush (2), clearerr (14), fsync (23)
        uint32_t fd = rdLe32(p[0]) - 1u;
        *res = (fd < 24u && gSns->fds[fd].used) ? kAeeSuccess : kAeeEFailed;
    } else if (method == 3u && got >= 1u && s[0] >= 4u) { // apps_std_fclose
        uint32_t fd = rdLe32(p[0]) - 1u;
        *res = (fd < 24u && gSns->fds[fd].used) ? kAeeSuccess : kAeeEFailed;
        if (fd < 24u) gSns->fds[fd].used = false;
    } else if (method == 4u && got >= 1u && s[0] >= 8u) { // apps_std_fread
        uint32_t fd   = rdLe32(p[0]) - 1u;
        uint32_t want = rdLe32(p[0] + 4u);
        sz[0] = 8u;
        if (want > kFrpcReadMax || fd >= 24u || !gSns->fds[fd].used) {
            *res = kAeeEFailed;
        } else {
            bzero(gSns->frpcData, want);
            FrpcFd &f = gSns->fds[fd];
            uint32_t avail = (f.pos < f.size) ? (f.size - f.pos) : 0u;
            uint32_t n     = (want < avail) ? want : avail;
            if (n > 0u) memcpy(gSns->frpcData, f.data + f.pos, n);
            f.pos += n;
            po[0] = n;
            po[1] = (n < want) ? 1u : 0u;
            sz[1] = want; // Must return full zero-padded `want` bytes
            *res  = kAeeSuccess;
            gSns->frpcReads++;
            gSns->frpcReadBytes += n;
        }
    } else if (method == 8u && got >= 1u && s[0] >= 4u) { // apps_std_ftell
        uint32_t fd = rdLe32(p[0]) - 1u;
        sz[0] = 4u;
        if (fd < 24u && gSns->fds[fd].used) {
            po[0] = gSns->fds[fd].pos;
            *res  = kAeeSuccess;
        } else {
            *res = kAeeEFailed;
        }
    } else if (method == 9u && got >= 1u && s[0] >= 12u) { // apps_std_fseek
        uint32_t fd     = rdLe32(p[0]) - 1u;
        int32_t  off    = static_cast<int32_t>(rdLe32(p[0] + 4u));
        uint32_t whence = rdLe32(p[0] + 8u);
        if (fd >= 24u || !gSns->fds[fd].used || whence > 2u) {
            *res = kAeeEFailed;
        } else {
            int64_t base = (whence == 0u) ? 0
                         : (whence == 1u ? static_cast<int64_t>(gSns->fds[fd].pos)
                                         : static_cast<int64_t>(gSns->fds[fd].size));
            int64_t np = base + off;
            if (np < 0) *res = kAeeEFailed;
            else { gSns->fds[fd].pos = static_cast<uint32_t>(np); *res = kAeeSuccess; }
        }
    } else if (method == 10u && got >= 1u && s[0] >= 4u) { // apps_std_flen
        uint32_t fd = rdLe32(p[0]) - 1u;
        sz[0] = 8u;
        if (fd < 24u && gSns->fds[fd].used) {
            wrLe64(reinterpret_cast<uint8_t *>(po), gSns->fds[fd].size);
            *res = kAeeSuccess;
        } else {
            *res = kAeeEFailed;
        }
    } else if (method == 11u && got >= 1u && s[0] >= 4u) { // apps_std_rewind
        uint32_t fd = rdLe32(p[0]) - 1u;
        if (fd < 24u && gSns->fds[fd].used) {
            gSns->fds[fd].pos = 0u;
            *res = kAeeSuccess;
        } else {
            *res = kAeeEFailed;
        }
    } else if (method == 12u && got >= 1u && s[0] >= 4u) { // apps_std_feof
        uint32_t fd = rdLe32(p[0]) - 1u;
        sz[0] = 4u;
        if (fd < 24u && gSns->fds[fd].used) {
            po[0] = (gSns->fds[fd].pos >= gSns->fds[fd].size) ? 1u : 0u;
            *res  = kAeeSuccess;
        } else {
            *res = kAeeEFailed;
        }
    } else if (method == 13u && got >= 1u && s[0] >= 4u) { // apps_std_ferror
        uint32_t fd = rdLe32(p[0]) - 1u;
        sz[0] = 4u;
        if (fd < 24u && gSns->fds[fd].used) {
            po[0] = 0u;
            *res  = kAeeSuccess;
        } else {
            *res = kAeeEFailed;
        }
    } else if (method == 15u) { // apps_std_print_string
        *res = kAeeSuccess;
    } else if (method == 16u && got >= 2u && s[0] >= 8u) { // apps_std_getenv
        uint32_t el = s[1] < sizeof(gSns->tmpEnv) - 1u ? s[1] : static_cast<uint32_t>(sizeof(gSns->tmpEnv) - 1u);
        memcpy(gSns->tmpEnv, p[1], el); gSns->tmpEnv[el] = '\0';
        traceFrpcErr('G', gSns->tmpEnv);
        *res = kAeeEFailed;
    } else if (method == 20u && got >= 1u && s[0] >= 8u) { // apps_std_fgets
        uint32_t fd     = rdLe32(p[0]) - 1u;
        uint32_t bufLen = rdLe32(p[0] + 4u);
        sz[0] = 4u;
        if (bufLen == 0u || bufLen > kFrpcReadMax || fd >= 24u || !gSns->fds[fd].used) {
            *res = kAeeEFailed;
        } else {
            bzero(gSns->frpcData, bufLen);
            FrpcFd &f = gSns->fds[fd];
            uint32_t avail = (f.pos < f.size) ? (f.size - f.pos) : 0u;
            if (avail == 0u) {
                po[0] = 1u; // bEOF = 1
            } else {
                uint32_t maxCopy = (bufLen > 1u) ? (bufLen - 1u) : 0u;
                uint32_t n = 0u;
                while (n < maxCopy && n < avail) {
                    uint8_t c = f.data[f.pos + n];
                    gSns->frpcData[n++] = c;
                    if (c == '\n') break;
                }
                gSns->frpcData[n] = '\0';
                f.pos += n;
                po[0] = 0u; // bEOF = 0
                gSns->frpcReads++;
                gSns->frpcReadBytes += n;
            }
            sz[1] = bufLen;
            *res  = kAeeSuccess;
        }
    } else if (method == 22u && got >= 2u) { // apps_std_fileExists
        uint32_t nl = s[1] < sizeof(gSns->tmpName) - 1u ? s[1] : static_cast<uint32_t>(sizeof(gSns->tmpName) - 1u);
        memcpy(gSns->tmpName, p[1], nl); gSns->tmpName[nl] = '\0';
        sz[0] = 1u;
        gSns->frpcStats++;
        bool isDir = false;
        bool exists = false;
        if (mapDspPathNoInline(nullptr, gSns->tmpName, gSns->tmpVpath, sizeof(gSns->tmpVpath), &isDir)) {
            exists = isDir || lookupSensorRegFile(gSns->regBlob, gSns->regBlobSize,
                                                  gSns->tmpVpath, nullptr, nullptr);
        }
        reinterpret_cast<uint8_t *>(po)[0] = exists ? 1u : 0u;
        if (!exists) {
            gSns->frpcStatMisses++;
            traceFrpcErr('e', gSns->tmpName);
        } else if (gSns->frpcStats <= 8u) {
            traceFrpcOk('E', gSns->tmpName);
        }
        *res = kAeeSuccess;
    } else if (method == 26u && got >= 2u) { // apps_std_opendir
        uint32_t nl = s[1] < sizeof(gSns->tmpName) - 1u ? s[1] : static_cast<uint32_t>(sizeof(gSns->tmpName) - 1u);
        memcpy(gSns->tmpName, p[1], nl); gSns->tmpName[nl] = '\0';
        sz[0] = 8u;
        if (!mapDspDirNoInline(gSns->tmpName, gSns->tmpDirPrefix, sizeof(gSns->tmpDirPrefix))) {
            *res = kAeeEFailed;
            gSns->frpcOpenFails++;
            traceFrpcErr('d', gSns->tmpName);
        } else {
            uint32_t d = 0u;
            while (d < 8u && gSns->dirs[d].used) ++d;
            if (d >= 8u) {
                *res = kAeeEFailed;
                gSns->frpcOpenFails++;
                traceFrpcErr('d', gSns->tmpName);
            } else {
                size_t pl = cstrLen(gSns->tmpDirPrefix);
                if (pl >= sizeof(gSns->dirs[d].prefix)) pl = sizeof(gSns->dirs[d].prefix) - 1u;
                memcpy(gSns->dirs[d].prefix, gSns->tmpDirPrefix, pl);
                gSns->dirs[d].prefix[pl] = '\0';
                gSns->dirs[d].idx  = 0u;
                gSns->dirs[d].used = true;
                wrLe64(reinterpret_cast<uint8_t *>(po), static_cast<uint64_t>(d + 1u));
                *res = kAeeSuccess;
                gSns->frpcDirOpens++;
                traceFrpcOk('D', gSns->tmpDirPrefix);
            }
        }
    } else if (method == 27u && got >= 1u && s[0] >= 8u) { // apps_std_closedir
        uint64_t h = rdLe64(p[0]);
        if (h >= 1ULL && h <= 8ULL && gSns->dirs[h - 1ULL].used) {
            gSns->dirs[h - 1ULL].used = false;
            *res = kAeeSuccess;
        } else {
            *res = kAeeEFailed;
        }
    } else if (method == 28u && got >= 1u && s[0] >= 8u) { // apps_std_readdir
        bzero(gSns->frpcDirentOut, sizeof(gSns->frpcDirentOut));
        pp[0] = gSns->frpcDirentOut;
        sz[0] = 264u;
        uint64_t h = rdLe64(p[0]);
        if (h >= 1ULL && h <= 8ULL && gSns->dirs[h - 1ULL].used) {
            FrpcDir &dir = gSns->dirs[h - 1ULL];
            uint32_t ino = 0u;
            if (iterSensorRegDir(gSns->regBlob, gSns->regBlobSize, dir.prefix, &dir.idx,
                                 reinterpret_cast<char *>(gSns->frpcDirentOut + 4u), 255u, &ino)) {
                wrLe32(gSns->frpcDirentOut + 0u, ino);
                wrLe32(gSns->frpcDirentOut + 260u, 0u); // bEOF = 0
                gSns->frpcDirReads++;
            } else {
                wrLe32(gSns->frpcDirentOut + 260u, 1u); // bEOF = 1
            }
            *res = kAeeSuccess;
        } else {
            *res = kAeeEFailed;
        }
    } else if (method == 31u && got >= 1u && s[0] >= 4u) { // Extended dispatch (_mid)
        extMid = rdLe32(p[0]);
        if (extMid == 31u && got >= 2u) { // apps_std_stat
            uint32_t nl = s[1] < sizeof(gSns->tmpName) - 1u ? s[1] : static_cast<uint32_t>(sizeof(gSns->tmpName) - 1u);
            memcpy(gSns->tmpName, p[1], nl); gSns->tmpName[nl] = '\0';
            sz[0] = 96u;
            gSns->frpcStats++;
            bool isDir = false;
            const uint8_t *fdata = nullptr;
            uint32_t fsize = 0u;
            if (!mapDspPathNoInline(nullptr, gSns->tmpName, gSns->tmpVpath, sizeof(gSns->tmpVpath), &isDir)) {
                *res = kAeeEFailed;
                gSns->frpcStatMisses++;
                traceFrpcErr('s', gSns->tmpName);
            } else if (isDir || lookupSensorRegFile(gSns->regBlob, gSns->regBlobSize,
                                                    gSns->tmpVpath, &fdata, &fsize)) {
                uint8_t *b = reinterpret_cast<uint8_t *>(po);
                wrLe64(b + 0u, 4096ULL);
                wrLe64(b + 8u, 1ULL);
                wrLe64(b + 16u, static_cast<uint64_t>(gSns->frpcStats + 1u));
                po[6] = isDir ? 040555u : 0100444u;
                po[7] = 1u;
                wrLe64(b + 40u, isDir ? 0ULL : static_cast<uint64_t>(fsize));
                wrLe64(b + 64u, 1700000000ULL);
                wrLe64(b + 80u, 1700000000ULL);
                *res = kAeeSuccess;
                if (gSns->frpcStats <= 8u) {
                    traceFrpcOk('S', gSns->tmpName);
                }
            } else {
                *res = kAeeEFailed;
                gSns->frpcStatMisses++;
                traceFrpcErr('s', gSns->tmpName);
            }
        } else {
            gSns->frpcUnsup++;
            gSns->frpcUnsupMask |= (1ULL << (extMid < 64u ? extMid : 63u));
            char mtag[16];
            snprintf(mtag, sizeof(mtag), "m31.%u", extMid);
            traceFrpcErr('X', mtag);
            *res = kAeeEUnsupported;
        }
    } else {
        gSns->frpcUnsup++;
        gSns->frpcUnsupMask |= (1ULL << (method < 64u ? method : 63u));
        char mtag[16];
        snprintf(mtag, sizeof(mtag), "m%u", method);
        traceFrpcErr('X', mtag);
        *res = kAeeEUnsupported;
    }

    if (*res != kAeeSuccess) {
        bzero(sz, sizeof(sz));
        if (method == 0u || method == 19u || method == 5u ||
            method == 8u || method == 12u || method == 13u ||
            method == 16u || method == 20u) {
            sz[0] = 4u;
        } else if (method == 4u || method == 10u || method == 26u) {
            sz[0] = 8u;
        } else if (method == 22u) {
            sz[0] = 1u;
        } else if (method == 28u) {
            pp[0] = gSns->frpcDirentOut;
            sz[0] = 264u;
        } else if (method == 31u) {
            sz[0] = (extMid == 31u) ? 96u : ((extMid == 34u || extMid == 36u) ? 8u : 0u);
        }
        if ((method == 4u || method == 20u || method == 16u) && got >= 1u && s[0] >= 8u) {
            uint32_t want = rdLe32(p[0] + 4u);
            if (want <= kFrpcReadMax) {
                sz[1] = want;
                bzero(gSns->frpcData, want);
            }
        }
    }
    return frpcEnc(gSns->frpcRetEnc, sizeof(gSns->frpcRetEnc), pp, sz, nout < 4u ? nout : 4u);
}

static bool loadRegArchiveIfNeeded() {
    if (!gSns) return false;
    if (gSns->regBlob) return true;

    void *hdl = nullptr;
    uint64_t sz = 0;
    const char *usedPath = nullptr;
    for (size_t i = 0; i < sizeof(kSensorsRegVfsPaths) / sizeof(kSensorsRegVfsPaths[0]); ++i) {
        int err = sheng_fw_open(kSensorsRegVfsPaths[i], &hdl, &sz);
        if (err == 0 && sz >= kRegHeaderSize && sz <= 4u * 1024u * 1024u) {
            usedPath = kSensorsRegVfsPaths[i];
            break;
        }
        if (hdl) { sheng_fw_close(hdl); hdl = nullptr; }
    }
    if (!usedPath) return false;

    uint8_t *buf = static_cast<uint8_t *>(IOMallocData(static_cast<vm_size_t>(sz)));
    if (!buf) {
        sheng_fw_close(hdl);
        return false;
    }
    int err = sheng_fw_read(hdl, 0, buf, static_cast<size_t>(sz));
    sheng_fw_close(hdl);
    if (err != 0 || memcmp(buf, "OPDSNSR1", 8) != 0) {
        IOFreeData(buf, static_cast<vm_size_t>(sz));
        SNS_LOG("babylon-sns: invalid registry archive '%s' (err=%d)\n", usedPath, err);
        return false;
    }
    gSns->regBlob     = buf;
    gSns->regBlobSize = sz;
    SNS_LOG("babylon-sns: loaded registry '%s' (%llu B, %u files)\n",
          usedPath, static_cast<unsigned long long>(sz), rdLe32(buf + 8u));
    return true;
}

// ---- QMI SNS_CLIENT_SVC (0x190) RX Handler ----
__attribute__((noinline))
static void snsQrtrRxCb(void *, uint32_t, uint32_t, const uint8_t *data, uint32_t len) {
    if (!gSns || len < 7u) return;
    const uint8_t  flags   = data[0];
    const uint16_t msgId   = rdLe16(data + 3u);
    const uint16_t bodyLen = rdLe16(data + 5u);
    if (7u + bodyLen > len) return;

    if (flags == kQmiFlagResp && msgId == kSnsMsgControl) {
        uint16_t qRes = 0, qErr = 0;
        uint32_t at = 7u, end = 7u + bodyLen;
        while (at + 3u <= end) {
            uint8_t  t  = data[at];
            uint16_t tl = rdLe16(data + at + 1u);
            at += 3u;
            if (at + tl > end) break;
            if (t == 0x02u && tl >= 4u) {
                qRes = rdLe16(data + at);
                qErr = rdLe16(data + at + 2u);
                break;
            }
            at += tl;
        }
        if (qRes == 0u && qErr == 0u) gSns->snsRespOk++;
        else gSns->snsRespErr++;
        return;
    }

    if (flags != kQmiFlagInd) return;
    gSns->snsIndCnt++;

    uint64_t suidLo = 0, suidHi = 0;
    const uint32_t nEv = parseSnsQmiIndication(data, len, &suidLo, &suidHi, gSns->indEvs, 8u);
    const uint64_t tMs = nowMs();

    for (uint32_t i = 0u; i < nEv; ++i) {
        const SnsIndEvent &ev = gSns->indEvs[i];
        if (ev.isSuid) {
            for (uint32_t k = 0u; k < kKindCount; ++k) {
                if (cstrEq(ev.suid.dataType, kKindNames[k])) {
                    gSns->slots[k].answered = true;
                    gSns->slots[k].found    = (ev.suid.count > 0u);
                    gSns->slots[k].low      = ev.suid.low;
                    gSns->slots[k].high     = ev.suid.high;
                    SNS_LOG("babylon-sns: SUID %-14s count=%u suid=0x%016llx_%016llx\n",
                          kKindNames[k], ev.suid.count,
                          static_cast<unsigned long long>(ev.suid.high),
                          static_cast<unsigned long long>(ev.suid.low));
                    break;
                }
            }
            continue;
        }

        int match = -1;
        for (uint32_t k = 0u; k < kKindCount; ++k) {
            if (gSns->slots[k].found && gSns->slots[k].low == suidLo && gSns->slots[k].high == suidHi) {
                match = static_cast<int>(k);
                break;
            }
        }
        if (match < 0) continue;

        SnsSlot &sl = gSns->slots[match];
        sl.lastMsgId = ev.msgId;

        if (ev.isHall && isHallKind(match)) {
            const bool isNear = (ev.hallEventType != 0u);
            sl.samples++;
            sl.lastSampleMs = tMs;
            sl.lastValCount = 1u;
            sl.lastVals[0]  = isNear ? 0 : 1000;
            IOLockLock(gHingeLock);
            const HingeAction act = hingeFilterUpdateHall(gSns->hingeFilter, isNear, tMs);
            IOLockUnlock(gHingeLock);
            if (act == kHingeActionFoldOuter)  dispatchFoldAction(true,  0,      "hall-770");
            if (act == kHingeActionUnfoldInner) dispatchFoldAction(false, 180000, "hall-770");
            continue;
        }

        if (ev.isDevOrient && match == static_cast<int>(kKindDevOrient)) {
            sl.lastSampleMs = tMs;
            sl.lastValCount = 1u;
            sl.lastVals[0]  = (ev.devOrientState >= 0) ? (ev.devOrientState * 1000) : -1000;
            const int32_t q = mapDeviceOrientMilli(sl.lastVals[0], false,
                                                   gSns->orientFilter.cfg.swapLr,
                                                   gSns->orientFilter.cfg.rotOffset);
            if (q >= 0) {
                sl.samples++;
                if (gSns->orientSource != 2u) {
                    publishOrient(q, "device_orient-776");
                }
            }
            continue;
        }

        if (!ev.isMeas) continue;
        sl.samples++;
        sl.lastSampleMs = tMs;
        sl.lastAcc      = ev.meas.accuracy;
        sl.lastValCount = ev.meas.count < 4u ? ev.meas.count : 4u;
        for (uint32_t v = 0u; v < sl.lastValCount; ++v) sl.lastVals[v] = ev.meas.milli[v];

        if ((match == static_cast<int>(kKindHingeAngle) ||
             match == static_cast<int>(kKindLidAngle)) && sl.lastValCount >= 1u) {
            const bool finite = (ev.meas.finiteMask & 1u) != 0u;
            IOLockLock(gHingeLock);
            const HingeAction act = hingeFilterUpdateAngle(gSns->hingeFilter, sl.lastVals[0], finite, tMs);
            const bool needDwell = (act == kHingeActionNone && gSns->hingeFilter.candClosed >= 0);
            IOLockUnlock(gHingeLock);
            if (act == kHingeActionFoldOuter) {
                dispatchFoldAction(true, sl.lastVals[0], kKindNames[match]);
            } else if (act == kHingeActionUnfoldInner) {
                dispatchFoldAction(false, sl.lastVals[0], kKindNames[match]);
            } else if (needDwell) {
                scheduleHingeDwell();
            }
        } else if (isHallKind(match) && sl.lastValCount >= 1u) {
            IOLockLock(gHingeLock);
            const HingeAction act = hingeFilterUpdateHall(gSns->hingeFilter, sl.lastVals[0] < 500, tMs);
            IOLockUnlock(gHingeLock);
            if (act == kHingeActionFoldOuter)  dispatchFoldAction(true,  0,      "hall-meas");
            if (act == kHingeActionUnfoldInner) dispatchFoldAction(false, 180000, "hall-meas");
        } else if (isAlsKind(match) && sl.lastValCount >= 1u) {
            const bool finite = (ev.meas.finiteMask & 1u) != 0u;
            const bool folded = gSns->hingeFilter.closed ||
                                (__atomic_load_n(&babylon_fold_closed, __ATOMIC_ACQUIRE) != 0u);
            if (match == static_cast<int>(kKindLightSec)) {
                (void)alsFilterUpdate(gSns->alsSecFilter, sl.lastVals[0], finite, tMs);
                if (gSns->alsSecFilter.valid && (folded || !gSns->alsFilter.valid)) {
                    IOLockLock(gColorAlsLock);
                    (void)babylon_color_als::colorAlsUpdateLux(
                        gSns->colorAlsFilter, gSns->alsSecFilter.rawX100 * 10u, folded, tMs);
                    IOLockUnlock(gColorAlsLock);
                }
            } else {
                (void)alsFilterUpdate(gSns->alsFilter, sl.lastVals[0], finite, tMs);
                if (gSns->alsFilter.valid && (!folded || !gSns->alsSecFilter.valid)) {
                    IOLockLock(gColorAlsLock);
                    (void)babylon_color_als::colorAlsUpdateLux(
                        gSns->colorAlsFilter, gSns->alsFilter.rawX100 * 10u, folded, tMs);
                    IOLockUnlock(gColorAlsLock);
                }
            }
        } else if (cctKindToChannel(match) >= 0 && sl.lastValCount >= 1u) {
            const uint32_t chIdx = static_cast<uint32_t>(cctKindToChannel(match));
            const bool folded = gSns->hingeFilter.closed ||
                                (__atomic_load_n(&babylon_fold_closed, __ATOMIC_ACQUIRE) != 0u);
            IOLockLock(gColorAlsLock);
            (void)babylon_color_als::colorAlsUpdateCct(
                gSns->colorAlsFilter, chIdx, sl.lastVals, sl.lastValCount,
                ev.meas.finiteMask, folded, tMs);
            IOLockUnlock(gColorAlsLock);
        } else if (match == static_cast<int>(kKindDevOrient) && sl.lastValCount >= 1u) {
            int32_t q = mapDeviceOrientMilli(sl.lastVals[0], false,
                                             gSns->orientFilter.cfg.swapLr,
                                             gSns->orientFilter.cfg.rotOffset);
            if (q >= 0 && gSns->orientSource != 2u) {
                publishOrient(q, "device_orient");
            }
        } else if (match == static_cast<int>(kKindAccel) && sl.lastValCount >= 3u) {
            bool chg = orientFilterUpdateAccel(gSns->orientFilter,
                                               sl.lastVals[0], sl.lastVals[1], sl.lastVals[2], tMs);
            if (chg && shouldAccelFallbackOrient(gSns->orientSource, gSns->slots[kKindDevOrient].samples)) {
                publishOrient(gSns->orientFilter.currentOrient, "accel");
            }
        }
    }
}

static bool sendSnsQmi(uint32_t qlen) {
    if (!gSns || !qlen) return false;
    const uint32_t node = __atomic_load_n(&gSns->snsNode, __ATOMIC_ACQUIRE);
    const uint32_t port = __atomic_load_n(&gSns->snsPort, __ATOMIC_ACQUIRE);
    if (!node || !port) return false;
    return sheng_qrtr_send_data(kSnsClientPort, node, port, gSns->qmiTxBuf, qlen) == 0;
}

static bool snsSetStream(uint32_t kind, bool enable, uint32_t hz) {
    if (!gSns || kind >= kKindCount || !gSns->slots[kind].found) return false;
    SnsSlot &sl = gSns->slots[kind];
    IOLockLock(gSnsLock);
    const uint16_t txn = ++gSns->snsTxn;
    uint32_t qlen = 0u;
    if (!enable) {
        qlen = buildSnsDisableReq(txn, sl.low, sl.high, gSns->qmiTxBuf, sizeof(gSns->qmiTxBuf));
    } else if (kKindIsStream[kind]) {
        qlen = buildSnsStreamReq(txn, sl.low, sl.high, hz ? hz : 10u, gSns->qmiTxBuf, sizeof(gSns->qmiTxBuf));
    } else {
        qlen = buildSnsOnChangeReq(txn, sl.low, sl.high, gSns->qmiTxBuf, sizeof(gSns->qmiTxBuf));
    }
    const bool ok = sendSnsQmi(qlen);
    IOLockUnlock(gSnsLock);
    if (ok) sl.active = enable;
    return ok;
}

static bool snsSetStreamPaced(uint32_t kind, bool enable, uint32_t hz, uint32_t maxTries, bool abortOnSleep) {
    if (!gSns || kind >= kKindCount || !gSns->slots[kind].found) return false;
    for (uint32_t attempt = 0u; attempt < maxTries; ++attempt) {
        if (abortOnSleep && __atomic_load_n(&gSns->sleeping, __ATOMIC_ACQUIRE) != 0u) return false;
        if (snsSetStream(kind, enable, hz)) {
            IOSleep(15);
            return true;
        }
        IOSleep(25);
    }
    return false;
}

static void snsProbeAndStart() {
    if (!gSns) return;
    uint32_t node = 0, port = 0, inst = 0;
    if (sheng_qrtr_find_service(kQmiSvcSnsClient, &node, &port, &inst) != 0 || !node || !port) {
        return;
    }
    __atomic_store_n(&gSns->snsNode, node, __ATOMIC_RELEASE);
    __atomic_store_n(&gSns->snsPort, port, __ATOMIC_RELEASE);
    __atomic_store_n(&gSns->snsInst, inst, __ATOMIC_RELEASE);
    SNS_LOG("babylon-sns: SNS_CLIENT_SVC (0x190) ready node=%u port=0x%x inst=0x%x\n", node, port, inst);

    for (uint32_t k = 0u; k < kKindCount; ++k) {
        gSns->slots[k].answered = false;
        IOLockLock(gSnsLock);
        const uint16_t txn  = ++gSns->snsTxn;
        const uint32_t qlen = buildSnsSuidQuery(txn, kKindNames[k], gSns->qmiTxBuf,
                                                sizeof(gSns->qmiTxBuf), kKindDefaultOnly[k]);
        const bool sent = sendSnsQmi(qlen);
        IOLockUnlock(gSnsLock);
        if (!sent) continue;
        for (int wait = 0; wait < 80 && !gSns->slots[k].answered; ++wait) IOSleep(10);
    }

    (void)snsSetStreamPaced(kKindHingeAngle, true, 0u, 6u, false);
    if (!gSns->slots[kKindHingeAngle].found) {
        (void)snsSetStreamPaced(kKindLidAngle, true, 0u, 6u, false);
    }
    (void)snsSetStreamPaced(kKindFoldStatus, true, 0u, 6u, false);
    (void)snsSetStreamPaced(kKindDigitalHall, true, 0u, 6u, false);
    (void)snsSetStreamPaced(kKindHall, true, 0u, 6u, false);
    (void)snsSetStreamPaced(kKindDevOrient, true, 0u, 6u, false);
    (void)snsSetStreamPaced(kKindAccel, true, gSns->snsAccelHz, 6u, false);

    // Subscribe to primary ALS (prefer "ambient_light") + secondary outer ALS ("ambient_light_sec").
    static const uint32_t kAlsPriority[] SNS_DC = {
        kKindLight, kKindLightSec, kKindLightBack, kKindXiaomiAls, kKindAlsFront, kKindPadWiseRgb, kKindWiseRgb,
    };
    int32_t alsKind = -1;
    for (size_t i = 0; i < sizeof(kAlsPriority) / sizeof(kAlsPriority[0]); ++i) {
        if (gSns->slots[kAlsPriority[i]].found) {
            alsKind = static_cast<int32_t>(kAlsPriority[i]);
            break;
        }
    }
    gSns->activeAlsKind = alsKind;
    if (alsKind >= 0) {
        (void)snsSetStreamPaced(static_cast<uint32_t>(alsKind), true, 0u, 6u, false);
        SNS_LOG("babylon-sns: primary ALS subscribed via '%s'\n", kKindNames[alsKind]);
    }
    if (gSns->slots[kKindLightSec].found && alsKind != static_cast<int32_t>(kKindLightSec)) {
        gSns->activeAlsSecKind = static_cast<int32_t>(kKindLightSec);
        (void)snsSetStreamPaced(kKindLightSec, true, 0u, 6u, false);
        SNS_LOG("babylon-sns: secondary ALS subscribed via 'ambient_light_sec'\n");
    }

    // Subscribe to all available spectral Color-ALS / CCT channels for True Tone.
    static const uint32_t kCctKinds[4] SNS_DC = {
        kKindDualCct, kKindCctFront, kKindCctFrontSec, kKindCctBack,
    };
    for (uint32_t i = 0u; i < 4u; ++i) {
        const uint32_t k = kCctKinds[i];
        if (gSns->slots[k].found) {
            (void)snsSetStreamPaced(k, true, 0u, 6u, false);
            SNS_LOG("babylon-sns: color CCT subscribed via '%s'\n", kKindNames[k]);
        }
    }
}

// ---- FastRPC Background Reverse-Tunnel Thread ----
static void frpcWorkerThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "babylon-frpc");
    if (!setupFastRpcSmmu()) {
        __atomic_store_n(&gSns->frpcThreadRunning, 0u, __ATOMIC_RELEASE);
        thread_terminate(current_thread());
        return;
    }

    // 1. INIT_ATTACH (SENSORS_PD = 2): try SM8550 cb10 (SID=3) and babylon cb12 shared-cb (SID=5)
    static const struct {
        uint32_t sid;
        uint32_t sidPos;
        uint32_t rmid;
        uint32_t cid;
        uint32_t nin;
    } kAttachPlans[] SNS_DC = {
        { kFrpcSessionSid,    kFrpcSidPos, kFrpcRmidAttach,    1u, 1u }, // cb10 (SID=3, sid_pos=32, rmid=0, cid=1)
        { kFrpcAltSessionSid, kFrpcSidPos, kFrpcRmidAttach,    1u, 1u }, // cb12 shared-cb (SID=5, sid_pos=32, rmid=0, cid=1)
        { kFrpcSessionSid,    kFrpcSidPos, kFrpcRmidAttachSns, 1u, 1u }, // cb10 + ATTACH_SNS (rmid=8)
        { kFrpcAltSessionSid, kFrpcSidPos, kFrpcRmidAttachSns, 1u, 1u }, // cb12 + ATTACH_SNS (rmid=8)
        { kFrpcSessionSid,    kFrpcSidPos, kFrpcRmidAttach,    0u, 0u }, // cb10 zero-arg attach
        { kFrpcAltSessionSid, kFrpcSidPos, kFrpcRmidAttach,    0u, 0u }, // cb12 zero-arg attach
    };
    int32_t r = INT32_MIN;
    uint32_t attachCid = 1u;
    for (size_t i = 0; i < sizeof(kAttachPlans) / sizeof(kAttachPlans[0]); ++i) {
        gSns->activeSessionSid = kAttachPlans[i].sid;
        gSns->activeSidPos     = kAttachPlans[i].sidPos;
        gSns->attachRmid       = kAttachPlans[i].rmid;
        uint32_t cid           = kAttachPlans[i].cid;
        FrpcBuf attachIn       = { &cid, sizeof(cid) };
        r = frpcInvoke(0u, kFrpcHandleInit, kAttachPlans[i].rmid,
                       kAttachPlans[i].nin ? &attachIn : nullptr, kAttachPlans[i].nin,
                       nullptr, 0u, 0u, 1u, 3000u, false);
        gSns->attachRc    = r;
        gSns->lastSmmuFsr = readBypassCbFsr();
        if (r == 0) {
            attachCid = cid ? cid : 1u;
            SNS_LOG("babylon-sns: frpc INIT_ATTACH(PD=2) PASS (sid=%u sidPos=%u rmid=%u nin=%u fsr=0x%x)\n",
                  gSns->activeSessionSid, gSns->activeSidPos, gSns->attachRmid,
                  kAttachPlans[i].nin, gSns->lastSmmuFsr);
            break;
        }
        SNS_LOG("babylon-sns: frpc INIT_ATTACH(PD=2) try#%u failed rc=%d (sid=%u sidPos=%u rmid=%u nin=%u fsr=0x%x)\n",
              static_cast<unsigned>(i), r, gSns->activeSessionSid, gSns->activeSidPos,
              gSns->attachRmid, kAttachPlans[i].nin, gSns->lastSmmuFsr);
    }
    if (r != 0) {
        __atomic_store_n(&gSns->frpcThreadRunning, 0u, __ATOMIC_RELEASE);
        thread_terminate(current_thread());
        return;
    }
    __atomic_store_n(&gSns->frpcAttached, 1u, __ATOMIC_RELEASE);

    // 2. remotectl_open("adsp_default_listener")
    static const char kLstName[] SNS_DC = "adsp_default_listener";
    uint32_t openInP[2]  = { sizeof(kLstName), 256u };
    uint32_t openOutP[2] = { 0u, 0u };
    bzero(gSns->frpcErrBuf, sizeof(gSns->frpcErrBuf));
    FrpcBuf openIn[2]  = { { openInP, sizeof(openInP) }, { const_cast<char *>(kLstName), sizeof(kLstName) } };
    FrpcBuf openOut[2] = { { openOutP, sizeof(openOutP) }, { gSns->frpcErrBuf, 256u } };
    r = frpcInvoke(attachCid, 0u, 0u, openIn, 2u, openOut, 2u, 4u, 1u, 3000u, false);
    if (r != 0 || openOutP[1] != 0u) {
        gSns->attachRc    = r;
        gSns->lastSmmuFsr = readBypassCbFsr();
        SNS_LOG("babylon-sns: remotectl_open(listener) failed rc=%d dlerr=0x%x fsr=0x%x\n",
              r, openOutP[1], gSns->lastSmmuFsr);
        __atomic_store_n(&gSns->frpcThreadRunning, 0u, __ATOMIC_RELEASE);
        thread_terminate(current_thread());
        return;
    }
    const uint32_t lstHdl = openOutP[0];

    // 3. listener_register + listener_init2
    if (frpcInvoke(attachCid, lstHdl, 0u, nullptr, 0u, nullptr, 0u, 5u, 1u, 3000u, false) != 0 ||
        frpcInvoke(attachCid, kFrpcHandleListener, 3u, nullptr, 0u, nullptr, 0u, 2u, 1u, 3000u, false) != 0) {
        gSns->lastSmmuFsr = readBypassCbFsr();
        SNS_LOG("babylon-sns: listener register/init2 failed fsr=0x%x\n", gSns->lastSmmuFsr);
        __atomic_store_n(&gSns->frpcThreadRunning, 0u, __ATOMIC_RELEASE);
        thread_terminate(current_thread());
        return;
    }
    SNS_LOG("babylon-sns: FastRPC reverse-tunnel READY (serving RO apps_std, cid=%u)\n", attachCid);

    // 4. Reverse-tunnel next2 loop
    uint32_t rctx = 0u, res = 0xffffffffu, retLen = 0u;
    while (!__atomic_load_n(&gSns->frpcStopReq, __ATOMIC_ACQUIRE)) {
        uint32_t pin[4]  = { rctx, res, retLen, sizeof(gSns->frpcInBufs) };
        uint32_t pout[4] = { 0u, 0u, 0u, 0u };
        bzero(gSns->frpcInBufs, sizeof(gSns->frpcInBufs));
        FrpcBuf nin[2]  = { { pin, sizeof(pin) }, { gSns->frpcRetEnc, retLen } };
        FrpcBuf nout[2] = { { pout, sizeof(pout) }, { gSns->frpcInBufs, sizeof(gSns->frpcInBufs) } };

        r = frpcInvoke(attachCid, kFrpcHandleListener, 4u, nin, 2u, nout, 2u, 6u, 10u, 0u, true);
        if (r != 0) break;

        const uint32_t method  = (pout[2] >> 24) & 0x1fu;
        const uint32_t nInArg  = (pout[2] >> 16) & 0xffu;
        const uint32_t nOutArg = (pout[2] >> 8)  & 0xffu;
        const uint32_t inLen   = pout[3] < sizeof(gSns->frpcInBufs) ? pout[3] : static_cast<uint32_t>(sizeof(gSns->frpcInBufs));

        const uint8_t *argP[8] = {};
        uint32_t argS[8] = {};
        const uint32_t got = frpcDec(gSns->frpcInBufs, inLen, nInArg, argP, argS);

        rctx   = pout[0];
        res    = 0xffffffffu;
        retLen = 0u;
        gSns->frpcReqsServed++;

        if (pout[1] == 0u && method == 0u && got >= 2u) { // apps_remotectl open
            uint32_t po[2] = { 0u, 0u };
            uint32_t sz[2] = { sizeof(po), 0u };
            bzero(gSns->frpcErrBuf, sizeof(gSns->frpcErrBuf));
            const void *pp[2] = { po, gSns->frpcErrBuf };
            char nm[32];
            bzero(nm, sizeof(nm));
            uint32_t nml = argS[1] < sizeof(nm) - 1u ? argS[1] : static_cast<uint32_t>(sizeof(nm) - 1u);
            memcpy(nm, argP[1], nml);
            uint32_t h = cstrEq(nm, "apps_std") ? 1u : (cstrEq(nm, "apps_mem") ? 2u : 0u);
            if (!h) traceFrpcErr('R', nm);
            po[0] = h;
            po[1] = h ? 0u : 0xffffffffu;
            if (argS[0] >= 8u) {
                uint32_t el = rdLe32(argP[0] + 4u);
                sz[1] = el < sizeof(gSns->frpcErrBuf) ? el : static_cast<uint32_t>(sizeof(gSns->frpcErrBuf));
            }
            retLen = frpcEnc(gSns->frpcRetEnc, sizeof(gSns->frpcRetEnc), pp, sz, nOutArg < 2u ? nOutArg : 2u);
            res    = h ? 0u : 0xffffffffu;
        } else if (pout[1] == 0u && method == 1u) { // apps_remotectl close
            uint32_t po[1] = { 0u };
            uint32_t sz[2] = { 4u, 0u };
            const void *pp[2] = { po, nullptr };
            retLen = frpcEnc(gSns->frpcRetEnc, sizeof(gSns->frpcRetEnc), pp, sz, nOutArg < 2u ? nOutArg : 2u);
            res    = 0u;
        } else if (pout[1] == 1u) { // apps_std
            retLen = handleAppsStd(method, argP, argS, got, nOutArg, &res);
        } else {
            uint32_t sz[4] = { 0u, 0u, 0u, 0u };
            const void *pp[4] = { nullptr, nullptr, nullptr, nullptr };
            retLen = frpcEnc(gSns->frpcRetEnc, sizeof(gSns->frpcRetEnc), pp, sz, nOutArg < 4u ? nOutArg : 4u);
        }
    }

    __atomic_store_n(&gSns->frpcAttached, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gSns->frpcThreadRunning, 0u, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
}

// SM8550 bring-up sequence: attach FastRPC IMMEDIATELY once `frpcUp && regBlob` are ready
// WITHOUT waiting for `0x190 SNS_CLIENT_SVC` first, because SM8550 sensor_pd requires
// FastRPC apps_std registry delivery before registering 0x190 on QRTR!
static void autoStartThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "babylon-sns-init");
    for (uint32_t sec = 0u; sec < 90u; ++sec) {
        IOSleep(1000);
        if (!gSns) break;
        if (!__atomic_load_n(&gSns->frpcUp, __ATOMIC_ACQUIRE)) continue;
        if (!loadRegArchiveIfNeeded()) continue;

        if (__atomic_exchange_n(&gSns->frpcThreadRunning, 1u, __ATOMIC_ACQ_REL) == 0u) {
            thread_t th = nullptr;
            if (kernel_thread_start(frpcWorkerThread, nullptr, &th) == KERN_SUCCESS) {
                thread_deallocate(th);
            } else {
                __atomic_store_n(&gSns->frpcThreadRunning, 0u, __ATOMIC_RELEASE);
                break;
            }
        }

        // Wait up to 60s for FastRPC registry parse + QRTR NEW_SERVER 0x190 announcement
        for (uint32_t w = 0u; w < 150u; ++w) {
            IOSleep(400);
            uint32_t n = 0, p = 0, inst = 0;
            if (sheng_qrtr_find_service(kQmiSvcSnsClient, &n, &p, &inst) == 0 && n && p) {
                IOSleep(500);
                snsProbeAndStart();
                if (!gSns->slots[kKindHingeAngle].found && !gSns->slots[kKindAccel].found) {
                    IOSleep(1500);
                    snsProbeAndStart();
                }
                break;
            }
        }
        break;
    }
    thread_terminate(current_thread());
}

} // namespace

extern "C" void babylon_sensors_start(void) {
    static bool sStarted = false;
    if (sStarted) return;

    unsigned enable = 0u;
    if (!PE_parse_boot_argn("babylon-sns", &enable, sizeof(enable)) || enable == 0u) return;
    sStarted = true;

    gSnsLock      = IOLockAlloc();
    gHingeLock    = IOLockAlloc();
    gColorAlsLock = IOLockAlloc();
    gSns          = static_cast<SensorState *>(IOMallocZero(sizeof(SensorState)));
    if (!gSnsLock || !gHingeLock || !gColorAlsLock || !gSns) return;

    orientFilterInit(gSns->orientFilter);
    alsFilterInit(gSns->alsFilter);
    alsFilterInit(gSns->alsSecFilter);
    babylon_color_als::colorAlsFilterInit(gSns->colorAlsFilter);
    const bool bootClosed = (__atomic_load_n(&babylon_fold_closed, __ATOMIC_ACQUIRE) != 0u);
    hingeFilterInit(gSns->hingeFilter, bootClosed);
    gSns->activeSessionSid = kFrpcSessionSid;
    gSns->activeSidPos     = kFrpcSidPos;
    gSns->attachRc         = 0;
    gSns->lastSmmuFsr      = 0u;
    gSns->pubOrient        = -1;
    gSns->snsAccelHz       = 10u;
    gSns->activeAlsKind    = -1;
    gSns->activeAlsSecKind = -1;
    gSns->foldPendingMode  = -1;
    const int32_t earlyAf = __atomic_load_n(&gEarlyAutoFold, __ATOMIC_ACQUIRE);
    gSns->autoFoldEnabled = (earlyAf >= 0) ? (earlyAf ? 1u : 0u)
                                           : ((enable >= 2u) ? 1u : 0u); // babylon-sns=1: observe; =2: auto-fold

    if (sheng_qrtr_bind_port(kSnsClientPort, snsQrtrRxCb, nullptr) == 0) {
        __atomic_store_n(&gSns->qrtrBound, 1u, __ATOMIC_RELEASE);
    }

    static const ShengAdspClient kFrpcClient = { frpcStateCb, frpcRecvCb };
    gSns->frpcChan = sheng_adsp_channel("fastrpcglink-apps-dsp", 512u, 8u, 0, &kFrpcClient, nullptr);

    thread_t th = nullptr;
    if (kernel_thread_start(autoStartThread, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    }
}

extern "C" void babylon_sensors_set_orient_cb(void (*cb)(int32_t orient, uint32_t seq)) {
    if (gSns) __atomic_store_n(&gSns->orientCb, cb, __ATOMIC_RELEASE);
}

extern "C" void babylon_sensors_set_fold_cb(void (*cb)(int closed, int32_t angle_mdeg, uint32_t seq)) {
    if (gSns) __atomic_store_n(&gSns->foldCb, cb, __ATOMIC_RELEASE);
}

extern "C" int32_t babylon_sensors_get_orient(uint32_t *out_seq) {
    if (!gSns) {
        if (out_seq) *out_seq = 0u;
        return -1;
    }
    if (out_seq) *out_seq = __atomic_load_n(&gSns->pubOrientSeq, __ATOMIC_ACQUIRE);
    return __atomic_load_n(&gSns->pubOrient, __ATOMIC_ACQUIRE);
}

extern "C" int32_t babylon_sensors_get_hinge_mdeg(void) {
    return gSns ? gSns->hingeFilter.lastAngleMilli : -1;
}

extern "C" int babylon_sensors_get_fold_closed(uint32_t *out_seq) {
    if (!gSns) {
        if (out_seq) *out_seq = 0u;
        return 0;
    }
    if (out_seq) *out_seq = gSns->hingeFilter.seq;
    return gSns->hingeFilter.closed ? 1 : 0;
}

static const AlsFilterState &selectActiveAls() {
    const bool folded = gSns->hingeFilter.closed ||
                        (__atomic_load_n(&babylon_fold_closed, __ATOMIC_ACQUIRE) != 0u);
    if (folded && gSns->alsSecFilter.valid) return gSns->alsSecFilter;
    if (gSns->alsFilter.valid) return gSns->alsFilter;
    if (gSns->alsSecFilter.valid) return gSns->alsSecFilter;
    return gSns->alsFilter;
}

extern "C" int babylon_sensors_get_als_lux(uint32_t *out_raw_x100) {
    if (!gSns) {
        if (out_raw_x100) *out_raw_x100 = 0u;
        return -1;
    }
    const AlsFilterState &als = selectActiveAls();
    if (!als.valid) {
        if (out_raw_x100) *out_raw_x100 = 0u;
        return -1;
    }
    if (out_raw_x100) *out_raw_x100 = als.rawX100;
    return static_cast<int>(als.lux);
}

static void wakeResumeWorker(void *, wait_result_t);

extern "C" void babylon_sensors_set_auto_fold(int enable) {
    if (enable == 2) {
        // On-demand sensor stream resubscribe trigger (keeps autoFoldEnabled=1).
        __atomic_store_n(&gEarlyAutoFold, 1, __ATOMIC_RELEASE);
        if (gSns) {
            __atomic_store_n(&gSns->autoFoldEnabled, 1u, __ATOMIC_RELEASE);
            if (__atomic_load_n(&gSns->sleeping, __ATOMIC_ACQUIRE) == 0u) {
                __atomic_store_n(&gSns->wakeWorkPending, 1u, __ATOMIC_RELEASE);
                if (__atomic_exchange_n(&gSns->wakeWorkBusy, 1u, __ATOMIC_ACQ_REL) == 0u) {
                    thread_t th = nullptr;
                    if (kernel_thread_start(wakeResumeWorker, nullptr, &th) == KERN_SUCCESS) {
                        thread_deallocate(th);
                    } else {
                        __atomic_store_n(&gSns->wakeWorkBusy, 0u, __ATOMIC_RELEASE);
                    }
                }
            }
        }
        return;
    }
    const uint32_t v = enable ? 1u : 0u;
    __atomic_store_n(&gEarlyAutoFold, static_cast<int32_t>(v), __ATOMIC_RELEASE);
    if (gSns) __atomic_store_n(&gSns->autoFoldEnabled, v, __ATOMIC_RELEASE);
}

extern "C" int babylon_sensors_get_auto_fold(void) {
    if (gSns) return static_cast<int>(__atomic_load_n(&gSns->autoFoldEnabled, __ATOMIC_ACQUIRE));
    const int32_t early = __atomic_load_n(&gEarlyAutoFold, __ATOMIC_ACQUIRE);
    return early > 0 ? 1 : 0;
}

static void wakeResumeWorker(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "babylon-sns-wake");
    static constexpr uint32_t kFoldKinds[5] = {
        kKindHingeAngle, kKindLidAngle, kKindFoldStatus, kKindDigitalHall, kKindHall,
    };
    static constexpr uint32_t kCctKinds[4] = {
        kKindDualCct, kKindCctFront, kKindCctFrontSec, kKindCctBack,
    };
    auto resubscribeAll = [&](bool refreshFold) -> uint32_t {
        uint32_t failures = 0u;
        auto want = [&](uint32_t kind, uint32_t hz) {
            if (!gSns->slots[kind].found) return;
            if (!snsSetStreamPaced(kind, true, hz, 6u, true)) ++failures;
        };
        want(kKindDevOrient, 0u);
        want(kKindAccel, gSns->snsAccelHz);
        if (gSns->activeAlsKind >= 0) want(static_cast<uint32_t>(gSns->activeAlsKind), 0u);
        if (gSns->activeAlsSecKind >= 0) want(static_cast<uint32_t>(gSns->activeAlsSecKind), 0u);
        for (uint32_t i = 0u; i < 4u; ++i) want(kCctKinds[i], 0u);

        if (__atomic_load_n(&gSns->sleeping, __ATOMIC_ACQUIRE) != 0u) return failures;
        if (refreshFold) {
            for (uint32_t i = 0u; i < 5u; ++i) {
                const uint32_t k = kFoldKinds[i];
                if (k == kKindLidAngle && gSns->slots[kKindHingeAngle].found) continue;
                if (gSns->slots[k].found) (void)snsSetStreamPaced(k, false, 0u, 4u, true);
            }
            IOSleep(60);
            if (__atomic_load_n(&gSns->sleeping, __ATOMIC_ACQUIRE) != 0u) return failures;
        }
        for (uint32_t i = 0u; i < 5u; ++i) {
            const uint32_t k = kFoldKinds[i];
            if (k == kKindLidAngle && gSns->slots[kKindHingeAngle].found) continue;
            if (gSns->slots[k].found && !snsSetStreamPaced(k, true, 0u, 8u, true)) ++failures;
        }
        return failures;
    };

    for (;;) {
        if (!gSns) break;
        if (__atomic_exchange_n(&gSns->wakeWorkPending, 0u, __ATOMIC_ACQ_REL) == 0u) break;
        if (__atomic_load_n(&gSns->sleeping, __ATOMIC_ACQUIRE) != 0u) break;

        IOSleep(80);
        if (__atomic_load_n(&gSns->sleeping, __ATOMIC_ACQUIRE) != 0u) break;

        const uint32_t indBefore = __atomic_load_n(&gSns->snsIndCnt, __ATOMIC_ACQUIRE);
        const uint32_t fail1 = resubscribeAll(false);
        SNS_LOG("babylon-sns: wake refresh done (fail=%u ind=%u)\n", fail1, indBefore);

        // Self-healing check: accel streams continuously when awake; if zero indications arrive
        // within 1.5s after wake, refresh QRTR service binding and force-refresh fold + stream subscriptions.
        bool wokeClean = true;
        for (uint32_t step = 0u; step < 15u; ++step) {
            IOSleep(100);
            if (__atomic_load_n(&gSns->sleeping, __ATOMIC_ACQUIRE) != 0u) {
                wokeClean = false;
                break;
            }
            if (__atomic_load_n(&gSns->snsIndCnt, __ATOMIC_ACQUIRE) != indBefore) break;
        }
        if (wokeClean && __atomic_load_n(&gSns->snsIndCnt, __ATOMIC_ACQUIRE) == indBefore) {
            uint32_t node = 0u, port = 0u, inst = 0u;
            if (sheng_qrtr_find_service(kQmiSvcSnsClient, &node, &port, &inst) == 0 && node && port) {
                __atomic_store_n(&gSns->snsNode, node, __ATOMIC_RELEASE);
                __atomic_store_n(&gSns->snsPort, port, __ATOMIC_RELEASE);
                __atomic_store_n(&gSns->snsInst, inst, __ATOMIC_RELEASE);
            }
            const uint32_t fail2 = resubscribeAll(true);
            SNS_LOG("babylon-sns: wake stall recovery pass (fail=%u ind=%u node=%u port=0x%x)\n",
                    fail2, __atomic_load_n(&gSns->snsIndCnt, __ATOMIC_ACQUIRE),
                    __atomic_load_n(&gSns->snsNode, __ATOMIC_ACQUIRE),
                    __atomic_load_n(&gSns->snsPort, __ATOMIC_ACQUIRE));
        }
    }
    if (gSns) {
        __atomic_store_n(&gSns->wakeWorkBusy, 0u, __ATOMIC_RELEASE);
        if (__atomic_load_n(&gSns->wakeWorkPending, __ATOMIC_ACQUIRE) != 0u &&
            __atomic_load_n(&gSns->sleeping, __ATOMIC_ACQUIRE) == 0u &&
            __atomic_exchange_n(&gSns->wakeWorkBusy, 1u, __ATOMIC_ACQ_REL) == 0u) {
            thread_t th = nullptr;
            if (kernel_thread_start(wakeResumeWorker, nullptr, &th) == KERN_SUCCESS) {
                thread_deallocate(th);
            } else {
                __atomic_store_n(&gSns->wakeWorkBusy, 0u, __ATOMIC_RELEASE);
            }
        }
    }
    thread_terminate(current_thread());
}

extern "C" void babylon_sensors_set_sleep(int sleeping) {
    if (!gSns) return;
    if (sleeping) {
        if (__atomic_exchange_n(&gSns->sleeping, 1u, __ATOMIC_ACQ_REL) == 0u) {
            gSns->wasAccelActiveBeforeSleep    = gSns->slots[kKindAccel].found;
            gSns->wasDoActiveBeforeSleep       = gSns->slots[kKindDevOrient].found;
            gSns->wasLightActiveBeforeSleep    = (gSns->activeAlsKind >= 0 &&
                                                  gSns->slots[gSns->activeAlsKind].found);
            gSns->wasLightSecActiveBeforeSleep = (gSns->activeAlsSecKind >= 0 &&
                                                  gSns->slots[gSns->activeAlsSecKind].found);
            auto stopIfActive = [](uint32_t kind) {
                if (gSns->slots[kind].active) {
                    (void)snsSetStream(kind, false, 0u);
                    IOSleep(5);
                }
            };
            stopIfActive(kKindAccel);
            stopIfActive(kKindDevOrient);
            if (gSns->activeAlsKind >= 0) stopIfActive(static_cast<uint32_t>(gSns->activeAlsKind));
            if (gSns->activeAlsSecKind >= 0) stopIfActive(static_cast<uint32_t>(gSns->activeAlsSecKind));
            static const uint32_t kCctKinds[4] = {
                kKindDualCct, kKindCctFront, kKindCctFrontSec, kKindCctBack,
            };
            gSns->wasCctActiveMask = 0u;
            for (uint32_t i = 0u; i < 4u; ++i) {
                if (gSns->slots[kCctKinds[i]].found) {
                    gSns->wasCctActiveMask |= static_cast<uint8_t>(1u << i);
                    stopIfActive(kCctKinds[i]);
                }
            }
            // Keep hinge_angle, fold_status & digital_hall_switch active during sleep.
        }
    } else {
        if (__atomic_exchange_n(&gSns->sleeping, 0u, __ATOMIC_ACQ_REL) == 1u) {
            __atomic_store_n(&gSns->wakeWorkPending, 1u, __ATOMIC_RELEASE);
            if (__atomic_exchange_n(&gSns->wakeWorkBusy, 1u, __ATOMIC_ACQ_REL) == 0u) {
                thread_t th = nullptr;
                if (kernel_thread_start(wakeResumeWorker, nullptr, &th) == KERN_SUCCESS) {
                    thread_deallocate(th);
                } else {
                    __atomic_store_n(&gSns->wakeWorkBusy, 0u, __ATOMIC_RELEASE);
                }
            }
        }
    }
}

static int clampSnprintfLen(int n, size_t cap) {
    if (n <= 0 || cap == 0u) return 0;
    return static_cast<size_t>(n) < cap ? n : static_cast<int>(cap - 1u);
}

// SNS_DC hoisted to top of file to keep __TEXT,__cstring / __TEXT,__const out of __PRELINK_TEXT.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"

extern "C" int babylon_sensors_format_diag(char *buf, size_t cap) {
    if (!buf || cap == 0u) return 0;
    if (!gSns) {
        static const char kFmtOff[] SNS_DC = "sns: disabled (set babylon-sns=1|2)\n";
        return clampSnprintfLen(snprintf(buf, cap, kFmtOff), cap);
    }
    const SnsSlot &h = gSns->slots[kKindHingeAngle];
    const SnsSlot &a = gSns->slots[kKindAccel];
    const AlsFilterState &als = selectActiveAls();
    const uint32_t hallCnt = gSns->slots[kKindDigitalHall].samples + gSns->slots[kKindHall].samples;
    const uint32_t liveFsr = readBypassCbFsr();

    static const char kFmtSns1[] SNS_DC =
        "sns: frpc=%u attached=%u sid=%u sidPos=%u rmid=%u rc=%d smmu=0x%x(cb%u,fsr=0x%x) "
        "qrtr=%u sns0x190=%u:0x%x reg=%lluB reqs=%u opens=%u miss=%u ind=%u\n";
    static const char kFmtSns2[] SNS_DC =
        "sns-apps: stats=%u(smiss=%u) dirs=%u(r=%u) wr=%u unsup=%u(0x%llx) rd=%u(%uB)\n"
        "sns-trace: %s\n"
        "sns-err: %s\n";
    static const char kFmtSns3[] SNS_DC =
        "sns-fold: closed=%u auto=%u angle=%d mdeg seq=%u hinge_n=%u hall_n=%u\n"
        "sns-orient: orient=%d seq=%u accel=(%d,%d,%d) n=%u do_n=%u\n"
        "sns-als: valid=%u lux=%u raw=%u samples=%u suid=%u\n";

    size_t off = 0u;
    off += static_cast<size_t>(clampSnprintfLen(
        snprintf(buf + off, cap - off, kFmtSns1,
                 gSns->frpcUp, gSns->frpcAttached, gSns->activeSessionSid, gSns->activeSidPos,
                 gSns->attachRmid, gSns->attachRc,
                 gSns->smmuRoutedMask, gSns->smmuBank, liveFsr != 0xffffffffu ? liveFsr : gSns->lastSmmuFsr,
                 gSns->qrtrBound, gSns->snsNode, gSns->snsPort,
                 static_cast<unsigned long long>(gSns->regBlobSize),
                 gSns->frpcReqsServed, gSns->frpcOpens, gSns->frpcOpenFails, gSns->snsIndCnt),
        cap - off));
    if (off + 1u < cap) {
        off += static_cast<size_t>(clampSnprintfLen(
            snprintf(buf + off, cap - off, kFmtSns2,
                     gSns->frpcStats, gSns->frpcStatMisses, gSns->frpcDirOpens, gSns->frpcDirReads,
                     gSns->frpcWrites, gSns->frpcUnsup, static_cast<unsigned long long>(gSns->frpcUnsupMask),
                     gSns->frpcReads, gSns->frpcReadBytes,
                     gSns->frpcTraceLen ? gSns->frpcTrace : "-",
                     gSns->frpcErrTraceLen ? gSns->frpcErrTrace : "-"),
            cap - off));
    }
    if (off + 1u < cap) {
        off += static_cast<size_t>(clampSnprintfLen(
            snprintf(buf + off, cap - off, kFmtSns3,
                     gSns->hingeFilter.closed ? 1u : 0u, gSns->autoFoldEnabled,
                     gSns->hingeFilter.lastAngleMilli, gSns->hingeFilter.seq,
                     h.samples, hallCnt,
                     gSns->pubOrient, gSns->pubOrientSeq,
                     a.lastVals[0], a.lastVals[1], a.lastVals[2], a.samples,
                     gSns->slots[kKindDevOrient].samples,
                     als.valid ? 1u : 0u, als.lux, als.rawX100, als.samples,
                     (gSns->activeAlsKind >= 0 || gSns->activeAlsSecKind >= 0) ? 1u : 0u),
            cap - off));
    }
    return static_cast<int>(off);
}

extern "C" int babylon_sensors_format_hinge(char *buf, size_t cap) {
    if (!buf || cap == 0u) return 0;
    if (!gSns) {
        static const char kFmtH0[] SNS_DC = "valid=0 angle=-1 mdeg=-1 closed=0 auto=%d seq=0 samples=0 hall=0\n";
        const int af = babylon_sensors_get_auto_fold();
        return clampSnprintfLen(snprintf(buf, cap, kFmtH0, af), cap);
    }
    static const char kFmtH1[] SNS_DC = "valid=%u angle=%d mdeg=%d closed=%u auto=%u seq=%u samples=%u hall=%u\n";
    const bool valid    = gSns->hingeFilter.hasLiveAngle;
    const int32_t mdeg  = gSns->hingeFilter.lastAngleMilli;
    const int32_t deg   = valid ? ((mdeg + 500) / 1000) : -1;
    const uint32_t hCnt = gSns->slots[kKindHingeAngle].samples + gSns->slots[kKindLidAngle].samples;
    const uint32_t hall = gSns->slots[kKindDigitalHall].samples + gSns->slots[kKindHall].samples;
    const int n = snprintf(
        buf, cap, kFmtH1,
        valid ? 1u : 0u, deg, mdeg,
        gSns->hingeFilter.closed ? 1u : 0u,
        __atomic_load_n(&gSns->autoFoldEnabled, __ATOMIC_ACQUIRE),
        gSns->hingeFilter.seq, hCnt, hall);
    return clampSnprintfLen(n, cap);
}

extern "C" int babylon_sensors_format_orient(char *buf, size_t cap) {
    if (!buf || cap == 0u) return 0;
    if (!gSns) {
        static const char kFmtO0[] SNS_DC = "valid=0 orient=-1 deg=-1 seq=0 accel=0,0,0 samples=0\n";
        return clampSnprintfLen(snprintf(buf, cap, kFmtO0), cap);
    }
    static const char kFmtO1[] SNS_DC = "valid=%u orient=%d deg=%d seq=%u accel=%d,%d,%d samples=%u\n";
    uint32_t seq = 0u;
    const int32_t o  = babylon_sensors_get_orient(&seq);
    const bool valid = (o >= 0 && o <= 3);
    const SnsSlot &a = gSns->slots[kKindAccel];
    const int n = snprintf(
        buf, cap, kFmtO1,
        valid ? 1u : 0u, o, valid ? (o * 90) : -1, seq,
        a.lastVals[0], a.lastVals[1], a.lastVals[2], a.samples);
    return clampSnprintfLen(n, cap);
}

extern "C" int babylon_sensors_format_als(char *buf, size_t cap) {
    if (!buf || cap == 0u) return 0;
    if (!gSns) {
        static const char kFmtA0[] SNS_DC = "valid=0 lux=0 raw=0 samples=0 suid=0\n";
        return clampSnprintfLen(snprintf(buf, cap, kFmtA0), cap);
    }
    static const char kFmtA1[] SNS_DC = "valid=%u lux=%u raw=%u samples=%u suid=%u\n";
    const AlsFilterState &als = selectActiveAls();
    const int n = snprintf(
        buf, cap, kFmtA1,
        als.valid ? 1u : 0u,
        als.lux,
        als.rawX100,
        als.samples,
        (gSns->activeAlsKind >= 0 || gSns->activeAlsSecKind >= 0) ? 1u : 0u);
    return clampSnprintfLen(n, cap);
}

extern "C" bool babylon_sensors_get_color_als(uint32_t *outLuxMilli, uint32_t *outCctK,
                                              uint32_t *outXTenK, uint32_t *outYTenK,
                                              uint32_t *outSeq, uint8_t *outSrc) {
    if (!gSns || !gColorAlsLock) {
        if (outLuxMilli) *outLuxMilli = babylon_color_als::kDefaultLuxMilli;
        if (outCctK)     *outCctK     = babylon_color_als::kDefaultCctK;
        uint32_t dx = 0u, dy = 0u;
        babylon_color_als::cctToCieXyTenK(babylon_color_als::kDefaultCctK, dx, dy);
        if (outXTenK) *outXTenK = dx;
        if (outYTenK) *outYTenK = dy;
        if (outSeq)   *outSeq   = 0u;
        if (outSrc)   *outSrc   = babylon_color_als::kColorSrcFallback;
        return false;
    }
    IOLockLock(gColorAlsLock);
    const babylon_color_als::ColorAlsFilterState &c = gSns->colorAlsFilter;
    const bool ready = c.hasLux || c.hasColor;
    if (outLuxMilli) *outLuxMilli = c.pubLuxMilli;
    if (outCctK)     *outCctK     = c.pubCctK;
    if (outXTenK)    *outXTenK    = c.pubXTenK;
    if (outYTenK)    *outYTenK    = c.pubYTenK;
    if (outSeq)      *outSeq      = c.pubSeq;
    if (outSrc)      *outSrc      = c.pubSrc;
    IOLockUnlock(gColorAlsLock);
    return ready;
}

extern "C" int babylon_sensors_format_als_color(char *buf, size_t cap) {
    if (!buf || cap == 0u) return 0;
    const uint32_t hidSent = __atomic_load_n(&babylon_als_hid_sent, __ATOMIC_RELAXED);
    if (!gSns || !gColorAlsLock) {
        static const char kFmtC0[] SNS_DC =
            "valid=0 has_color=0 frozen=0 src=fallback lux_m=%u cct=%uK xy=3128,3292 seq=0 hid_sent=%u\n";
        return clampSnprintfLen(
            snprintf(buf, cap, kFmtC0,
                     babylon_color_als::kDefaultLuxMilli, babylon_color_als::kDefaultCctK, hidSent),
            cap);
    }
    static const char kFmtC1[] SNS_DC =
        "valid=%u has_color=%u frozen=%u src=%s lux_m=%u cct=%uK xy=%u,%u seq=%u suid_mask=0x%x hid_sent=%u\n";
    static const char kFmtC2[] SNS_DC = "  %s: valid=%u cct=%uK n=%u raw=(%d,%d,%d,%d)\n";
    IOLockLock(gColorAlsLock);
    const babylon_color_als::ColorAlsFilterState snap = gSns->colorAlsFilter;
    IOLockUnlock(gColorAlsLock);
    const bool ready = snap.hasLux || snap.hasColor;
    const uint32_t suidMask =
        (gSns->slots[kKindDualCct].found     ? 1u : 0u) |
        (gSns->slots[kKindCctFront].found    ? 2u : 0u) |
        (gSns->slots[kKindCctFrontSec].found ? 4u : 0u) |
        (gSns->slots[kKindCctBack].found     ? 8u : 0u);
    size_t off = 0u;
    off += static_cast<size_t>(clampSnprintfLen(
        snprintf(buf + off, cap - off, kFmtC1,
                 ready ? 1u : 0u, snap.hasColor ? 1u : 0u, snap.lowLightFrozen ? 1u : 0u,
                 babylon_color_als::colorAlsSrcName(snap.pubSrc),
                 snap.pubLuxMilli, snap.pubCctK, snap.pubXTenK, snap.pubYTenK,
                 snap.pubSeq, suidMask, hidSent),
        cap - off));
    static const char *const kChTags[4] = { "dual", "front", "sec", "back" };
    for (uint32_t i = 0u; i < 4u && off + 1u < cap; ++i) {
        const babylon_color_als::CctChannelSample &ch = snap.ch[i];
        off += static_cast<size_t>(clampSnprintfLen(
            snprintf(buf + off, cap - off, kFmtC2,
                     kChTags[i], ch.valid ? 1u : 0u, ch.cctK, ch.samples,
                     ch.rawVals[0], ch.rawVals[1], ch.rawVals[2], ch.rawVals[3]),
            cap - off));
    }
    return static_cast<int>(off);
}
#pragma clang diagnostic pop
