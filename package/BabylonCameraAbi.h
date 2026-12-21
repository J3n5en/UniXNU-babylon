/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Xiaomi MIX Fold 3 (babylon, SM8550 Spectra 680) Camera Kernel <-> Userland ABI.
 *
 * Pure C11 / C++17 header (zero IOKit / CoreMediaIO dependencies) shared verbatim
 * between:
 *   - Kernel driver:      UniXNU-babylon/package/BabylonCamera.cpp
 *   - CoreMediaIO plugin: Xiaomi MIX Fold 3 Camera DAL / CMIOExtension (@ux-apps)
 *   - Control app:        BabylonTouchControl
 *   - Gate C host tests:  UniXNU-babylon/tests/babylon_camera_host_test.cpp
 *
 * Shared memory contract (IOConnectMapMemory64, memoryType = kBabylonCamMemoryRing):
 *   [0 .. 16383]                  BabylonCamRingHeader (metadata + atomic SPSC ring cursors)
 *   [16384 + i * 9 MiB .. +9 MiB) Frame payload slot i (i = 0, 1, 2)
 *
 * Lock-free SPSC protocol:
 *   Producer (kernel): writes payload -> writes slots[slot] -> atomic_store(writeSeq, seq, RELEASE)
 *   Consumer (CMIO):   reads seq = atomic_load(writeSeq, ACQUIRE) -> slot = (seq - 1) % 3 ->
 *                      copies meta & payload -> re-checks writeSeq - seq < slotCount (no overwrite) ->
 *                      atomic_store(readSeq, seq, RELEASE).
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BABYLON_CAM_SERVICE_NAME     "BabylonCamera"
#define BABYLON_CAM_ABI_VERSION      1u
#define BABYLON_CAM_RING_MAGIC       0x4243414Du /* 'BCAM' */
#define BABYLON_CAM_USERCLIENT_TYPE  0u
#define BABYLON_CAM_MEMORY_RING      0u

#define BABYLON_CAM_RING_SLOTS       3u
#define BABYLON_CAM_RING_DATA_OFFSET 16384u /* 16 KiB page-aligned */
#define BABYLON_CAM_SLOT_BYTES       (9u * 1024u * 1024u) /* 9 MiB >= 1920x1080 BGRA (8.29 MiB) & NV12 (3.11 MiB) */
#define BABYLON_CAM_RING_TOTAL_BYTES (BABYLON_CAM_RING_DATA_OFFSET + (BABYLON_CAM_RING_SLOTS * BABYLON_CAM_SLOT_BYTES))

#define BABYLON_CAM_MAX_WIDTH        1920u
#define BABYLON_CAM_MAX_HEIGHT       1080u
#define BABYLON_CAM_MIN_WIDTH        320u
#define BABYLON_CAM_MIN_HEIGHT       240u
#define BABYLON_CAM_MIN_FPS          15u
#define BABYLON_CAM_MAX_FPS          60u

/* Physical camera sensors on Xiaomi MIX Fold 3 (from live_os3_fdt.dts). */
typedef enum BabylonCamSensorId {
    kBabylonCamSensorFrontInner = 0u, /* cam-sensor1: CCI0 M1, CSIPHY4 (shared front swio), MCLK5/RST5 */
    kBabylonCamSensorFrontOuter = 1u, /* cam-sensor2: CCI  M1, CSIPHY4 (shared front swio), MCLK4/RST4 */
    kBabylonCamSensorRearMain   = 2u, /* cam-sensor0: CCI  M0, CSIPHY2 (independent),       MCLK2/RST2 */
    kBabylonCamSensorRearUW     = 3u, /* cam-sensor3: CCI  M1, CSIPHY1,                     MCLK1/RST1 */
    kBabylonCamSensorRearTele32 = 4u, /* cam-sensor4: CCI  M0, CSIPHY0,                     MCLK3/RST3 */
    kBabylonCamSensorRearTele5x = 5u, /* cam-sensor5: CCI  M0, CSIPHY3,                     MCLK0/RST0 */
    kBabylonCamSensorCount      = 6u,
} BabylonCamSensorId;

/* FourCC pixel formats matching CoreVideo / CoreMediaIO. */
typedef enum BabylonCamPixelFormat {
    kBabylonCamPixFmtNV12  = 0x34323076u, /* '420v': BT.709 video-range bi-planar NV12 (Y + interleaved CbCr) */
    kBabylonCamPixFmtBGRA  = 0x42475241u, /* 'BGRA': 32-bit BGRA */
    kBabylonCamPixFmtRAW10 = 0x52415730u, /* 'RAW0': MIPI CSI-2 packed 10-bit Bayer diagnostic passthrough */
    kBabylonCamPixFmtYUY2  = 0x59555932u, /* 'YUY2': Packed 4:2:2 BT.709 video-range Y0 Cb Y1 Cr (UVC 1.1) */
} BabylonCamPixelFormat;

/* Driver hardware enablement ladder (boot-arg babylon-camera=0|1|2|3|4, default 0). */
typedef enum BabylonCamHwLevel {
    kBabylonCamLevelOff      = 0u, /* Zero hardware MMIO; safe default */
    kBabylonCamLevelSurvey   = 1u, /* L1: Read-only CAMCC/GDSC/CCI/CSIPHY/CSID/SMMU inspection */
    kBabylonCamLevelCciProbe = 2u, /* L2: Single-sensor power/MCLK/reset + CCI Chip ID read */
    kBabylonCamLevelDmaRaw   = 3u, /* L3: CSIPHY -> CSID-lite -> IFE-lite RDI0 -> SMMU DMA ring */
    kBabylonCamLevelLiveIsp  = 4u, /* L4: Full live RAW10 -> integer ISP -> NV12/BGRA ring */
} BabylonCamHwLevel;

typedef enum BabylonCamStreamState {
    kBabylonCamStateIdle      = 0u,
    kBabylonCamStateStarting  = 1u,
    kBabylonCamStateStreaming = 2u,
    kBabylonCamStateStopping  = 3u,
    kBabylonCamStateFaulted   = 4u,
} BabylonCamStreamState;

/* IOUserClient external method selectors. */
typedef enum BabylonCamSelector {
    kBabylonCamSelGetInfo     = 0u, /* out: BabylonCamDeviceInfo */
    kBabylonCamSelSetSensor   = 1u, /* in:  BabylonCamSensorConfig, out: BabylonCamDeviceInfo */
    kBabylonCamSelStartStream = 2u, /* in:  BabylonCamStreamConfig, out: BabylonCamStreamStatus */
    kBabylonCamSelStopStream  = 3u, /* out: BabylonCamStreamStatus */
    kBabylonCamSelSetControls = 4u, /* in:  BabylonCamControls,     out: BabylonCamControls */
    kBabylonCamSelGetStats    = 5u, /* out: BabylonCamStats */
    kBabylonCamSelCount       = 6u,
} BabylonCamSelector;

/* Per-frame flags in BabylonCamSlotMeta.flags. */
enum {
    kBabylonCamFrameFlagValid       = 1u << 0,
    kBabylonCamFrameFlagTestPattern = 1u << 1, /* Diagnostic/fallback synthetic frame */
    kBabylonCamFrameFlagMirrored    = 1u << 2, /* Front camera horizontal mirror hint */
    kBabylonCamFrameFlagKeyDrop     = 1u << 3, /* Preceded by dropped frame(s) */
};

typedef struct BabylonCamSensorConfig {
    uint32_t version;   /* BABYLON_CAM_ABI_VERSION */
    uint32_t sensorId;  /* BabylonCamSensorId */
} BabylonCamSensorConfig;

typedef struct BabylonCamStreamConfig {
    uint32_t version;     /* BABYLON_CAM_ABI_VERSION */
    uint32_t sensorId;    /* BabylonCamSensorId */
    uint32_t pixelFormat; /* BabylonCamPixelFormat */
    uint32_t width;       /* e.g. 1920 or 1280 (even) */
    uint32_t height;      /* e.g. 1080 or 720  (even) */
    uint32_t fps;         /* e.g. 30 */
    uint32_t flags;       /* bit 0: allow kernel synthetic test pattern when hwLevel < 3 */
    uint32_t reserved;
} BabylonCamStreamConfig;

enum {
    kBabylonCamStreamFlagAllowTestPattern = 1u << 0,
};

typedef struct BabylonCamControls {
    uint32_t version;     /* BABYLON_CAM_ABI_VERSION */
    uint32_t aeEnable;    /* 1 = auto exposure, 0 = manual exposureUs/gainX100 */
    uint32_t awbEnable;   /* 1 = auto white balance, 0 = manual rGain/bGain */
    uint32_t exposureUs;  /* Manual exposure in microseconds (100..66000) */
    uint32_t gainX100;    /* Manual analog gain x100 (100 = 1.0x, max 1600 = 16.0x) */
    uint32_t rGainQ10;    /* Manual red WB gain in Q10 (1024 = 1.0x) */
    uint32_t bGainQ10;    /* Manual blue WB gain in Q10 (1024 = 1.0x) */
    uint32_t reserved;
} BabylonCamControls;

typedef struct BabylonCamDeviceInfo {
    uint32_t version;          /* BABYLON_CAM_ABI_VERSION */
    uint32_t hwLevel;          /* Active boot-arg babylon-camera level (0..4) */
    uint32_t streamState;      /* BabylonCamStreamState */
    uint32_t activeSensor;     /* BabylonCamSensorId */
    uint32_t availableSensors; /* Bitmask of usable sensors (1u << sensorId) */
    uint32_t probedChipIds[kBabylonCamSensorCount]; /* CCI Chip ID if probed (0 = unprobed) */
    uint32_t ringSlotCount;    /* BABYLON_CAM_RING_SLOTS (3) */
    uint32_t ringSlotBytes;    /* BABYLON_CAM_SLOT_BYTES (9 MiB) */
    uint32_t ringDataOffset;   /* BABYLON_CAM_RING_DATA_OFFSET (16384) */
    uint32_t ringTotalBytes;   /* BABYLON_CAM_RING_TOTAL_BYTES */
    uint32_t maxWidth;         /* BABYLON_CAM_MAX_WIDTH */
    uint32_t maxHeight;        /* BABYLON_CAM_MAX_HEIGHT */
    uint32_t supportedFormats; /* bit 0=NV12, bit 1=BGRA, bit 2=RAW10 */
    uint32_t lastError;        /* 0 or subsystem step error code */
    char     diagSummary[128]; /* Short human-readable hardware status */
} BabylonCamDeviceInfo;

typedef struct BabylonCamStreamStatus {
    uint32_t version;      /* BABYLON_CAM_ABI_VERSION */
    uint32_t streamState;  /* BabylonCamStreamState */
    uint32_t activeSensor; /* BabylonCamSensorId */
    uint32_t pixelFormat;  /* Active BabylonCamPixelFormat */
    uint32_t width;
    uint32_t height;
    uint32_t fps;
    uint32_t stride;       /* Bytes per line of plane 0 */
    uint32_t uvOffset;     /* Byte offset of plane 1 (NV12 only, else 0) */
    uint32_t uvStride;     /* Bytes per line of plane 1 (NV12 only, else 0) */
    uint32_t payloadBytes; /* Total frame bytes written per slot */
    uint32_t lastError;
} BabylonCamStreamStatus;

typedef struct BabylonCamStats {
    uint32_t version;       /* BABYLON_CAM_ABI_VERSION */
    uint32_t hwLevel;
    uint32_t streamState;
    uint32_t activeSensor;
    uint64_t framesProduced;
    uint64_t framesDropped;
    uint64_t cciTransfers;
    uint64_t cciErrors;
    uint64_t smmuFaults;
    uint64_t lastSofNs;
    uint32_t exposureUs;
    uint32_t gainX100;
    uint32_t lumaMean;      /* 0..255 */
    uint32_t lastError;
} BabylonCamStats;

/* Metadata for one frame payload slot in shared memory. */
typedef struct BabylonCamSlotMeta {
    uint64_t sequence;     /* 1-based monotonic frame sequence matching writeSeq */
    uint64_t timestampNs;  /* mach_absolute_time in nanoseconds */
    uint32_t sensorId;     /* BabylonCamSensorId */
    uint32_t pixelFormat;  /* BabylonCamPixelFormat */
    uint32_t width;
    uint32_t height;
    uint32_t stride;       /* Plane 0 bytes-per-row (64-byte aligned) */
    uint32_t uvOffset;     /* Plane 1 byte offset inside slot (NV12 only) */
    uint32_t uvStride;     /* Plane 1 bytes-per-row (NV12 only) */
    uint32_t payloadBytes; /* Total valid bytes in this slot */
    uint32_t exposureUs;
    uint32_t gainX100;
    uint32_t flags;        /* kBabylonCamFrameFlag* */
    uint32_t reserved;
} BabylonCamSlotMeta;

/* Shared-memory header located at byte 0 of kBabylonCamMemoryRing. */
typedef struct BabylonCamRingHeader {
    uint32_t magic;          /* BABYLON_CAM_RING_MAGIC */
    uint32_t version;        /* BABYLON_CAM_ABI_VERSION */
    uint32_t slotCount;      /* BABYLON_CAM_RING_SLOTS (3) */
    uint32_t slotBytes;      /* BABYLON_CAM_SLOT_BYTES */
    uint32_t dataOffset;     /* BABYLON_CAM_RING_DATA_OFFSET */
    uint32_t hwLevel;        /* BabylonCamHwLevel */
    uint32_t streamState;    /* BabylonCamStreamState */
    uint32_t activeSensor;   /* BabylonCamSensorId */

    /* Producer-owned cache line (64-byte aligned). */
    uint64_t writeSeq;       /* Total committed frames; latest slot = (writeSeq - 1) % slotCount */
    uint64_t droppedFrames;
    uint64_t producerFaults;
    uint64_t reservedProd[5];

    /* Consumer-owned cache line. */
    uint64_t readSeq;        /* Last sequence consumed by userland */
    uint64_t consumerDrops;
    uint64_t reservedCons[6];

    BabylonCamSlotMeta slots[BABYLON_CAM_RING_SLOTS];
} BabylonCamRingHeader;

#ifdef __cplusplus
static_assert(sizeof(BabylonCamRingHeader) <= BABYLON_CAM_RING_DATA_OFFSET,
              "BabylonCamRingHeader must fit inside the 16 KiB header page");
#else
_Static_assert(sizeof(BabylonCamRingHeader) <= BABYLON_CAM_RING_DATA_OFFSET,
               "BabylonCamRingHeader must fit inside the 16 KiB header page");
#endif

/* -------------------------------------------------------------------------
 * Portable inline geometry & lock-free SPSC ring helpers
 * ------------------------------------------------------------------------- */

static inline uint32_t babylon_cam_align64(uint32_t v) {
    return (v + 63u) & ~63u;
}

static inline int babylon_cam_compute_layout(uint32_t pixelFormat,
                                             uint32_t width,
                                             uint32_t height,
                                             uint32_t *outStride,
                                             uint32_t *outUvOffset,
                                             uint32_t *outUvStride,
                                             uint32_t *outPayloadBytes) {
    if (width < BABYLON_CAM_MIN_WIDTH || width > BABYLON_CAM_MAX_WIDTH ||
        height < BABYLON_CAM_MIN_HEIGHT || height > BABYLON_CAM_MAX_HEIGHT ||
        (width & 1u) != 0u || (height & 1u) != 0u) {
        return 0;
    }
    uint32_t stride = 0u, uvOff = 0u, uvStride = 0u, total = 0u;
    if (pixelFormat == kBabylonCamPixFmtNV12) {
        stride = babylon_cam_align64(width);
        uvStride = stride;
        uvOff = stride * height;
        total = uvOff + uvStride * (height / 2u);
    } else if (pixelFormat == kBabylonCamPixFmtBGRA) {
        stride = babylon_cam_align64(width * 4u);
        total = stride * height;
    } else if (pixelFormat == kBabylonCamPixFmtRAW10) {
        if ((width & 3u) != 0u) return 0;
        stride = babylon_cam_align64((width / 4u) * 5u);
        total = stride * height;
    } else if (pixelFormat == kBabylonCamPixFmtYUY2) {
        /* UVC 1.1 uncompressed YUY2 requires tightly packed width * 2 bytes/row. */
        stride = width * 2u;
        total = stride * height;
    } else {
        return 0;
    }
    if (total == 0u || total > BABYLON_CAM_SLOT_BYTES) return 0;
    if (outStride) *outStride = stride;
    if (outUvOffset) *outUvOffset = uvOff;
    if (outUvStride) *outUvStride = uvStride;
    if (outPayloadBytes) *outPayloadBytes = total;
    return 1;
}

static inline int babylon_cam_validate_stream_config(const BabylonCamStreamConfig *cfg) {
    if (!cfg || cfg->version != BABYLON_CAM_ABI_VERSION) return 0;
    if (cfg->sensorId >= kBabylonCamSensorCount) return 0;
    if (cfg->fps < BABYLON_CAM_MIN_FPS || cfg->fps > BABYLON_CAM_MAX_FPS) return 0;
    return babylon_cam_compute_layout(cfg->pixelFormat, cfg->width, cfg->height, NULL, NULL, NULL, NULL);
}

static inline size_t babylon_cam_ring_slot_offset(uint32_t slotIdx) {
    return (size_t)BABYLON_CAM_RING_DATA_OFFSET + (size_t)(slotIdx % BABYLON_CAM_RING_SLOTS) * (size_t)BABYLON_CAM_SLOT_BYTES;
}

static inline void babylon_cam_ring_init(BabylonCamRingHeader *hdr, uint32_t hwLevel) {
    if (!hdr) return;
    unsigned char *p = (unsigned char *)hdr;
    for (size_t i = 0; i < sizeof(*hdr); ++i) p[i] = 0u;
    hdr->magic = BABYLON_CAM_RING_MAGIC;
    hdr->version = BABYLON_CAM_ABI_VERSION;
    hdr->slotCount = BABYLON_CAM_RING_SLOTS;
    hdr->slotBytes = BABYLON_CAM_SLOT_BYTES;
    hdr->dataOffset = BABYLON_CAM_RING_DATA_OFFSET;
    hdr->hwLevel = hwLevel;
    hdr->streamState = kBabylonCamStateIdle;
    hdr->activeSensor = kBabylonCamSensorFrontInner;
}

/* Producer: select next write slot and monotonic sequence (1-based). Never blocks. */
static inline uint32_t babylon_cam_ring_begin_write(BabylonCamRingHeader *hdr, uint64_t *outNextSeq) {
    const uint64_t curWrite = __atomic_load_n(&hdr->writeSeq, __ATOMIC_RELAXED);
    const uint64_t curRead  = __atomic_load_n(&hdr->readSeq, __ATOMIC_ACQUIRE);
    const uint64_t nextSeq  = curWrite + 1u;
    if (curWrite > curRead && (curWrite - curRead) >= BABYLON_CAM_RING_SLOTS) {
        __atomic_fetch_add(&hdr->droppedFrames, 1u, __ATOMIC_RELAXED);
    }
    if (outNextSeq) *outNextSeq = nextSeq;
    return (uint32_t)((nextSeq - 1u) % BABYLON_CAM_RING_SLOTS);
}

/* Producer: publish completed slot payload + metadata to consumer. */
static inline void babylon_cam_ring_commit_write(BabylonCamRingHeader *hdr, uint64_t nextSeq) {
    __atomic_store_n(&hdr->writeSeq, nextSeq, __ATOMIC_RELEASE);
}

/*
 * Consumer: inspect whether a newer frame than lastConsumedSeq is ready.
 * Returns 1 if a fresh slot is available (populates outSlotIdx & outMeta), 0 if idle.
 * After copying payload out of shared memory, call babylon_cam_ring_verify_and_ack()
 * to confirm the producer did not lap the slot during copy.
 */
static inline int babylon_cam_ring_peek_latest(const BabylonCamRingHeader *hdr,
                                               uint64_t lastConsumedSeq,
                                               uint32_t *outSlotIdx,
                                               BabylonCamSlotMeta *outMeta) {
    if (!hdr || hdr->magic != BABYLON_CAM_RING_MAGIC || hdr->version != BABYLON_CAM_ABI_VERSION) return 0;
    const uint64_t wSeq = __atomic_load_n(&hdr->writeSeq, __ATOMIC_ACQUIRE);
    if (wSeq == 0u || wSeq <= lastConsumedSeq) return 0;
    const uint32_t slot = (uint32_t)((wSeq - 1u) % BABYLON_CAM_RING_SLOTS);
    BabylonCamSlotMeta meta = hdr->slots[slot];
    const uint64_t wSeqAfter = __atomic_load_n(&hdr->writeSeq, __ATOMIC_ACQUIRE);
    if (wSeqAfter >= wSeq + BABYLON_CAM_RING_SLOTS) return 0; /* lapped while reading meta */
    if (meta.sequence != wSeq || (meta.flags & kBabylonCamFrameFlagValid) == 0u) return 0;
    if (meta.payloadBytes == 0u || meta.payloadBytes > BABYLON_CAM_SLOT_BYTES) return 0;
    if (outSlotIdx) *outSlotIdx = slot;
    if (outMeta) *outMeta = meta;
    return 1;
}

/* Consumer: verify slot was not overwritten during payload copy and publish readSeq. */
static inline int babylon_cam_ring_verify_and_ack(BabylonCamRingHeader *hdr, uint64_t consumedSeq) {
    if (!hdr || consumedSeq == 0u) return 0;
    const uint64_t wSeqNow = __atomic_load_n(&hdr->writeSeq, __ATOMIC_ACQUIRE);
    if (wSeqNow >= consumedSeq + BABYLON_CAM_RING_SLOTS) {
        __atomic_fetch_add(&hdr->consumerDrops, 1u, __ATOMIC_RELAXED);
        return 0;
    }
    __atomic_store_n(&hdr->readSeq, consumedSeq, __ATOMIC_RELEASE);
    return 1;
}

#ifdef __cplusplus
}
#endif
