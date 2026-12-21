/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Xiaomi MIX Fold 3 (babylon) Camera Userspace Ring Consumer, Pixel Packer &
 * Diagnostic Test-Pattern Generator.
 *
 * Pure C11/C++17 header (zero IOKit / CoreMediaIO / CoreVideo dependencies)
 * shared by:
 *   - tools/BabylonCamera/BabylonCameraExtension.mm (CMIOExtension)
 *   - tools/BabylonCamera/babylon-camera-ctl.mm     (CLI verifier)
 *   - tests/babylon_camera_user_host_test.cpp       (Gate C ASan+UBSan test)
 */
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "BabylonCameraAbi.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum BabylonCamConsumeResult {
    kBabylonCamConsumeIdle     = 0, /* No newer frame than lastConsumedSeq */
    kBabylonCamConsumeOk       = 1, /* Valid frame copied and verified */
    kBabylonCamConsumeLapped   = 2, /* Producer overwrote slot during copy */
    kBabylonCamConsumeInvalid  = 3, /* Header/slot metadata or ring bounds invalid */
    kBabylonCamConsumeOverflow = 4, /* Destination buffer too small */
} BabylonCamConsumeResult;

static inline int babylon_cam_rows_bounds_valid(size_t stride, size_t rowBytes, uint32_t rows) {
    if (rows == 0u || rowBytes == 0u || stride < rowBytes) return 0;
    return stride <= SIZE_MAX / (size_t)rows;
}

static inline int babylon_cam_validate_slot_meta(const BabylonCamSlotMeta *meta,
                                                 size_t slotCapacityBytes) {
    if (!meta) return 0;
    if ((meta->flags & kBabylonCamFrameFlagValid) == 0u) return 0;
    if (meta->sensorId >= kBabylonCamSensorCount) return 0;
    uint32_t minStride = 0u, minUvOff = 0u, minUvStride = 0u, minPayload = 0u;
    if (!babylon_cam_compute_layout(meta->pixelFormat, meta->width, meta->height,
                                    &minStride, &minUvOff, &minUvStride, &minPayload)) {
        return 0;
    }
    if (meta->payloadBytes == 0u || meta->payloadBytes > slotCapacityBytes) return 0;
    if (meta->pixelFormat == kBabylonCamPixFmtNV12) {
        if (meta->stride < meta->width || meta->uvStride < meta->width) return 0;
        const uint64_t yBytes = (uint64_t)meta->stride * (uint64_t)meta->height;
        const uint64_t uvBytes = (uint64_t)meta->uvStride * (uint64_t)(meta->height / 2u);
        if (meta->uvOffset < yBytes) return 0;
        if ((uint64_t)meta->uvOffset + uvBytes > (uint64_t)meta->payloadBytes) return 0;
    } else if (meta->pixelFormat == kBabylonCamPixFmtBGRA) {
        const uint64_t rowBytes = (uint64_t)meta->width * 4u;
        if (meta->stride < rowBytes) return 0;
        if ((uint64_t)meta->stride * (uint64_t)meta->height > (uint64_t)meta->payloadBytes) return 0;
    } else if (meta->pixelFormat == kBabylonCamPixFmtRAW10) {
        const uint64_t rowBytes = ((uint64_t)meta->width / 4u) * 5u;
        if (meta->stride < rowBytes) return 0;
        if ((uint64_t)meta->stride * (uint64_t)meta->height > (uint64_t)meta->payloadBytes) return 0;
    } else {
        return 0;
    }
    return 1;
}

/*
 * Bounds-checked lock-free SPSC frame ring consumer.
 * Copies the latest committed frame payload into dstBuf and verifies that the
 * producer did not lap the slot during the copy.
 * When readOnlyMapping == 0, publishes readSeq via babylon_cam_ring_verify_and_ack().
 * When readOnlyMapping != 0 (e.g. kernel mapped the ring kIOMapReadOnly), performs
 * the identical lap check without mutating shared memory (zero SIGBUS risk).
 */
static inline BabylonCamConsumeResult babylon_cam_consume_ring_frame_ex(
    BabylonCamRingHeader *hdr,
    const uint8_t *ringBase,
    size_t ringTotalBytes,
    uint64_t lastConsumedSeq,
    int readOnlyMapping,
    BabylonCamSlotMeta *outMeta,
    uint8_t *dstBuf,
    size_t dstCap,
    size_t *outCopiedBytes) {
    if (outCopiedBytes) *outCopiedBytes = 0u;
    if (!hdr || !ringBase || !outMeta || !dstBuf) return kBabylonCamConsumeInvalid;
    if (ringTotalBytes < (size_t)BABYLON_CAM_RING_TOTAL_BYTES) return kBabylonCamConsumeInvalid;
    if (hdr->magic != BABYLON_CAM_RING_MAGIC || hdr->version != BABYLON_CAM_ABI_VERSION) {
        return kBabylonCamConsumeInvalid;
    }
    if (hdr->slotCount != BABYLON_CAM_RING_SLOTS ||
        hdr->slotBytes != BABYLON_CAM_SLOT_BYTES ||
        hdr->dataOffset != BABYLON_CAM_RING_DATA_OFFSET) {
        return kBabylonCamConsumeInvalid;
    }

    uint32_t slotIdx = 0u;
    BabylonCamSlotMeta meta;
    memset(&meta, 0, sizeof(meta));
    if (!babylon_cam_ring_peek_latest(hdr, lastConsumedSeq, &slotIdx, &meta)) {
        return kBabylonCamConsumeIdle;
    }
    if (!babylon_cam_validate_slot_meta(&meta, hdr->slotBytes)) {
        return kBabylonCamConsumeInvalid;
    }
    const size_t slotOff = babylon_cam_ring_slot_offset(slotIdx);
    if (slotOff > ringTotalBytes || (size_t)meta.payloadBytes > ringTotalBytes - slotOff) {
        return kBabylonCamConsumeInvalid;
    }
    if ((size_t)meta.payloadBytes > dstCap) {
        return kBabylonCamConsumeOverflow;
    }

    memcpy(dstBuf, ringBase + slotOff, (size_t)meta.payloadBytes);
    if (readOnlyMapping) {
        const uint64_t wSeqNow = __atomic_load_n(&hdr->writeSeq, __ATOMIC_ACQUIRE);
        if (wSeqNow >= meta.sequence + BABYLON_CAM_RING_SLOTS) {
            return kBabylonCamConsumeLapped;
        }
    } else {
        if (!babylon_cam_ring_verify_and_ack(hdr, meta.sequence)) {
            return kBabylonCamConsumeLapped;
        }
    }

    *outMeta = meta;
    if (outCopiedBytes) *outCopiedBytes = (size_t)meta.payloadBytes;
    return kBabylonCamConsumeOk;
}

static inline BabylonCamConsumeResult babylon_cam_consume_ring_frame(
    BabylonCamRingHeader *hdr,
    const uint8_t *ringBase,
    size_t ringTotalBytes,
    uint64_t lastConsumedSeq,
    BabylonCamSlotMeta *outMeta,
    uint8_t *dstBuf,
    size_t dstCap,
    size_t *outCopiedBytes) {
    return babylon_cam_consume_ring_frame_ex(hdr, ringBase, ringTotalBytes, lastConsumedSeq,
                                             0, outMeta, dstBuf, dstCap, outCopiedBytes);
}

static inline void babylon_cam_copy_rows(const uint8_t *src, size_t srcStride,
                                         uint8_t *dst, size_t dstStride,
                                         size_t rowBytes, uint32_t rows) {
    if (srcStride == dstStride && srcStride == rowBytes) {
        memcpy(dst, src, rowBytes * (size_t)rows);
        return;
    }
    for (uint32_t y = 0u; y < rows; ++y) {
        memcpy(dst + (size_t)y * dstStride, src + (size_t)y * srcStride, rowBytes);
    }
}

/* Pack bi-planar NV12 ('420v') into destination CVPixelBuffer Y/UV planes. */
static inline int babylon_cam_pack_nv12_to_cvplanes(const uint8_t *srcY, size_t srcYStride,
                                                    const uint8_t *srcUV, size_t srcUVStride,
                                                    uint32_t width, uint32_t height,
                                                    uint8_t *dstY, size_t dstYStride,
                                                    uint8_t *dstUV, size_t dstUVStride) {
    if (!srcY || !srcUV || !dstY || !dstUV) return 0;
    if (width < 2u || height < 2u || (width & 1u) != 0u || (height & 1u) != 0u) return 0;
    const uint32_t halfH = height / 2u;
    if (!babylon_cam_rows_bounds_valid(srcYStride, width, height) ||
        !babylon_cam_rows_bounds_valid(dstYStride, width, height) ||
        !babylon_cam_rows_bounds_valid(srcUVStride, width, halfH) ||
        !babylon_cam_rows_bounds_valid(dstUVStride, width, halfH)) {
        return 0;
    }
    babylon_cam_copy_rows(srcY, srcYStride, dstY, dstYStride, width, height);
    babylon_cam_copy_rows(srcUV, srcUVStride, dstUV, dstUVStride, width, halfH);
    return 1;
}

/* Pack 32-bit BGRA into destination CVPixelBuffer plane. */
static inline int babylon_cam_pack_bgra_to_cvplane(const uint8_t *src, size_t srcStride,
                                                   uint32_t width, uint32_t height,
                                                   uint8_t *dst, size_t dstStride) {
    if (!src || !dst || width == 0u || height == 0u) return 0;
    if (width > BABYLON_CAM_MAX_WIDTH || height > BABYLON_CAM_MAX_HEIGHT) return 0;
    const size_t rowBytes = (size_t)width * 4u;
    if (!babylon_cam_rows_bounds_valid(srcStride, rowBytes, height) ||
        !babylon_cam_rows_bounds_valid(dstStride, rowBytes, height)) {
        return 0;
    }
    babylon_cam_copy_rows(src, srcStride, dst, dstStride, rowBytes, height);
    return 1;
}

static inline uint8_t babylon_cam_clamp_u8(int32_t v, int32_t lo, int32_t hi) {
    if (v < lo) return (uint8_t)lo;
    if (v > hi) return (uint8_t)hi;
    return (uint8_t)v;
}

/*
 * Integer BT.709 video-range BGRA -> NV12 ('420v') conversion.
 * Y  in [16, 235]:  (47*R + 157*G + 16*B + 128) >> 8 + 16
 * Cb in [16, 240]: (-26*R -  87*G + 112*B + 128) >> 8 + 128  (2x2 box average)
 * Cr in [16, 240]: (112*R - 102*G -  10*B + 128) >> 8 + 128  (2x2 box average)
 */
static inline int babylon_cam_bgra_to_nv12_bt709(const uint8_t *srcBgra, size_t srcStride,
                                                 uint32_t width, uint32_t height,
                                                 uint8_t *dstY, size_t dstYStride,
                                                 uint8_t *dstUV, size_t dstUVStride) {
    if (!srcBgra || !dstY || !dstUV) return 0;
    if (width < 2u || height < 2u || (width & 1u) != 0u || (height & 1u) != 0u) return 0;
    if (width > BABYLON_CAM_MAX_WIDTH || height > BABYLON_CAM_MAX_HEIGHT) return 0;
    const size_t bgraRow = (size_t)width * 4u;
    if (!babylon_cam_rows_bounds_valid(srcStride, bgraRow, height) ||
        !babylon_cam_rows_bounds_valid(dstYStride, width, height) ||
        !babylon_cam_rows_bounds_valid(dstUVStride, width, height / 2u)) {
        return 0;
    }

    for (uint32_t y = 0u; y < height; y += 2u) {
        const uint8_t *s0 = srcBgra + (size_t)y * srcStride;
        const uint8_t *s1 = s0 + srcStride;
        uint8_t *dy0 = dstY + (size_t)y * dstYStride;
        uint8_t *dy1 = dy0 + dstYStride;
        uint8_t *duv = dstUV + (size_t)(y / 2u) * dstUVStride;

        for (uint32_t x = 0u; x < width; x += 2u) {
            const uint8_t *p00 = s0 + (size_t)x * 4u;
            const uint8_t *p01 = p00 + 4u;
            const uint8_t *p10 = s1 + (size_t)x * 4u;
            const uint8_t *p11 = p10 + 4u;

            const int32_t b00 = p00[0], g00 = p00[1], r00 = p00[2];
            const int32_t b01 = p01[0], g01 = p01[1], r01 = p01[2];
            const int32_t b10 = p10[0], g10 = p10[1], r10 = p10[2];
            const int32_t b11 = p11[0], g11 = p11[1], r11 = p11[2];

            dy0[x]     = babylon_cam_clamp_u8(((47 * r00 + 157 * g00 + 16 * b00 + 128) >> 8) + 16, 16, 235);
            dy0[x + 1] = babylon_cam_clamp_u8(((47 * r01 + 157 * g01 + 16 * b01 + 128) >> 8) + 16, 16, 235);
            dy1[x]     = babylon_cam_clamp_u8(((47 * r10 + 157 * g10 + 16 * b10 + 128) >> 8) + 16, 16, 235);
            dy1[x + 1] = babylon_cam_clamp_u8(((47 * r11 + 157 * g11 + 16 * b11 + 128) >> 8) + 16, 16, 235);

            const int32_t rAvg = (r00 + r01 + r10 + r11 + 2) >> 2;
            const int32_t gAvg = (g00 + g01 + g10 + g11 + 2) >> 2;
            const int32_t bAvg = (b00 + b01 + b10 + b11 + 2) >> 2;

            const int32_t cb = ((-26 * rAvg - 87 * gAvg + 112 * bAvg + 128) >> 8) + 128;
            const int32_t cr = ((112 * rAvg - 102 * gAvg - 10 * bAvg + 128) >> 8) + 128;
            duv[x]     = babylon_cam_clamp_u8(cb, 16, 240);
            duv[x + 1] = babylon_cam_clamp_u8(cr, 16, 240);
        }
    }
    return 1;
}

/*
 * Integer BT.709 video-range NV12 ('420v') -> BGRA conversion.
 */
static inline int babylon_cam_nv12_to_bgra_bt709(const uint8_t *srcY, size_t srcYStride,
                                                 const uint8_t *srcUV, size_t srcUVStride,
                                                 uint32_t width, uint32_t height,
                                                 uint8_t *dstBgra, size_t dstStride) {
    if (!srcY || !srcUV || !dstBgra) return 0;
    if (width < 2u || height < 2u || (width & 1u) != 0u || (height & 1u) != 0u) return 0;
    if (width > BABYLON_CAM_MAX_WIDTH || height > BABYLON_CAM_MAX_HEIGHT) return 0;
    const size_t bgraRow = (size_t)width * 4u;
    if (!babylon_cam_rows_bounds_valid(srcYStride, width, height) ||
        !babylon_cam_rows_bounds_valid(srcUVStride, width, height / 2u) ||
        !babylon_cam_rows_bounds_valid(dstStride, bgraRow, height)) {
        return 0;
    }

    for (uint32_t y = 0u; y < height; ++y) {
        const uint8_t *sy = srcY + (size_t)y * srcYStride;
        const uint8_t *suv = srcUV + (size_t)(y / 2u) * srcUVStride;
        uint8_t *dst = dstBgra + (size_t)y * dstStride;
        for (uint32_t x = 0u; x < width; ++x) {
            const int32_t c = (int32_t)sy[x] - 16;
            const size_t uvIdx = (size_t)(x & ~1u);
            const int32_t d = (int32_t)suv[uvIdx] - 128;
            const int32_t e = (int32_t)suv[uvIdx + 1u] - 128;

            const int32_t yTerm = 298 * (c < 0 ? 0 : c);
            const int32_t r = (yTerm + 459 * e + 128) >> 8;
            const int32_t g = (yTerm - 55 * d - 136 * e + 128) >> 8;
            const int32_t b = (yTerm + 541 * d + 128) >> 8;

            uint8_t *px = dst + (size_t)x * 4u;
            px[0] = babylon_cam_clamp_u8(b, 0, 255);
            px[1] = babylon_cam_clamp_u8(g, 0, 255);
            px[2] = babylon_cam_clamp_u8(r, 0, 255);
            px[3] = 255u;
        }
    }
    return 1;
}

/*
 * Diagnostic moving color-bar + sweep-line + 24-bit frame counter + sensor-badge
 * test pattern in BGRA format (used when hwLevel < 3 or BABYLON_CAM_TEST_PATTERN=1).
 */
static inline int babylon_cam_render_test_pattern_bgra(uint8_t *dst, size_t dstStride,
                                                       uint32_t width, uint32_t height,
                                                       uint64_t frameIndex,
                                                       uint32_t sensorId) {
    if (!dst || width < 64u || height < 64u) return 0;
    if (width > BABYLON_CAM_MAX_WIDTH || height > BABYLON_CAM_MAX_HEIGHT) return 0;
    if (!babylon_cam_rows_bounds_valid(dstStride, (size_t)width * 4u, height)) return 0;

    /* SMPTE-inspired 8-bar BGRA palette */
    static const uint8_t kBars[8][3] = {
        {235u, 235u, 235u}, /* White   */
        { 16u, 235u, 235u}, /* Yellow  */
        {235u, 235u,  16u}, /* Cyan    */
        { 16u, 235u,  16u}, /* Green   */
        {235u,  16u, 235u}, /* Magenta */
        { 16u,  16u, 235u}, /* Red     */
        {235u,  16u,  16u}, /* Blue    */
        { 24u,  24u,  24u}, /* Dark    */
    };
    /* Distinct top-banner badge tint per physical sensorId (B, G, R) */
    static const uint8_t kSensorTint[kBabylonCamSensorCount][3] = {
        {240u, 180u,  40u}, /* 0: FrontInner (sky cyan-blue) */
        {240u, 220u,  60u}, /* 1: FrontOuter (bright aqua)   */
        { 60u, 140u, 245u}, /* 2: RearMain   (warm orange)   */
        { 90u, 220u, 120u}, /* 3: RearUW     (emerald)       */
        {200u,  90u, 220u}, /* 4: RearTele32 (violet)        */
        { 70u,  70u, 240u}, /* 5: RearTele5x (crimson)       */
    };
    const uint8_t *tint = kSensorTint[sensorId < kBabylonCamSensorCount ? sensorId : 0u];
    const uint32_t shift = (uint32_t)((frameIndex * 6u) % (uint64_t)width);
    const uint32_t sweep = (uint32_t)((frameIndex * 4u) % (uint64_t)height);
    const uint32_t bannerH = height / 10u;

    for (uint32_t y = 0u; y < height; ++y) {
        uint8_t *row = dst + (size_t)y * dstStride;
        const int isSweep = (y >= sweep && y < sweep + 4u);
        const int isBanner = (y < bannerH);
        for (uint32_t x = 0u; x < width; ++x) {
            uint8_t *px = row + (size_t)x * 4u;
            if (isSweep) {
                px[0] = 255u; px[1] = 255u; px[2] = 255u; px[3] = 255u;
            } else if (isBanner) {
                px[0] = tint[0]; px[1] = tint[1]; px[2] = tint[2]; px[3] = 255u;
            } else {
                const uint32_t barIdx = (((x + shift) % width) * 8u) / width;
                const uint8_t *c = kBars[barIdx & 7u];
                px[0] = c[0]; px[1] = c[1]; px[2] = c[2]; px[3] = 255u;
            }
        }
    }

    /* 24-bit monotonic frame counter squares inside the top banner */
    const uint32_t margin = 16u;
    const uint32_t cell = (width > 2u * margin) ? ((width - 2u * margin) / 24u) : 1u;
    const uint32_t sq = (cell > 4u) ? (cell - 4u) : cell;
    const uint32_t y0 = (bannerH > 20u) ? 8u : 2u;
    const uint32_t y1 = (y0 + 16u < bannerH) ? (y0 + 16u) : bannerH;
    for (uint32_t bit = 0u; bit < 24u; ++bit) {
        const uint8_t v = ((frameIndex >> (23u - bit)) & 1u) ? 250u : 16u;
        const uint32_t x0 = margin + bit * cell;
        const uint32_t x1 = (x0 + sq < width) ? (x0 + sq) : width;
        for (uint32_t y = y0; y < y1; ++y) {
            uint8_t *row = dst + (size_t)y * dstStride;
            for (uint32_t x = x0; x < x1; ++x) {
                uint8_t *px = row + (size_t)x * 4u;
                px[0] = v; px[1] = v; px[2] = v; px[3] = 255u;
            }
        }
    }
    return 1;
}

/*
 * Direct BT.709 video-range NV12 ('420v') test pattern generator (zero heap alloc).
 */
static inline int babylon_cam_render_test_pattern_nv12(uint8_t *dstY, size_t dstYStride,
                                                       uint8_t *dstUV, size_t dstUVStride,
                                                       uint32_t width, uint32_t height,
                                                       uint64_t frameIndex,
                                                       uint32_t sensorId) {
    if (!dstY || !dstUV || width < 64u || height < 64u || (width & 1u) != 0u || (height & 1u) != 0u) {
        return 0;
    }
    const uint32_t halfH = height / 2u;
    if (!babylon_cam_rows_bounds_valid(dstYStride, width, height) ||
        !babylon_cam_rows_bounds_valid(dstUVStride, width, halfH)) {
        return 0;
    }

    /* Precomputed BT.709 video-range (Y, Cb, Cr) for the 8 SMPTE color bars */
    static const uint8_t kBarYuv[8][3] = {
        {218u, 128u, 128u}, /* White   */
        {203u,  32u, 138u}, /* Yellow  */
        {175u, 148u,  32u}, /* Cyan    */
        {160u,  52u,  42u}, /* Green   */
        { 73u, 204u, 214u}, /* Magenta */
        { 58u, 108u, 224u}, /* Red     */
        { 30u, 224u, 118u}, /* Blue    */
        { 37u, 128u, 128u}, /* Dark    */
    };
    static const uint8_t kSensorYuv[kBabylonCamSensorCount][3] = {
        {148u, 178u,  74u}, /* 0: FrontInner (cyan-blue) */
        {178u, 166u,  70u}, /* 1: FrontOuter (aqua)      */
        {146u,  74u, 184u}, /* 2: RearMain   (orange)    */
        {170u,  82u,  88u}, /* 3: RearUW     (emerald)   */
        {118u, 168u, 178u}, /* 4: RearTele32 (violet)    */
        { 88u, 104u, 208u}, /* 5: RearTele5x (crimson)   */
    };
    const uint8_t *banner = kSensorYuv[sensorId < kBabylonCamSensorCount ? sensorId : 0u];
    const uint32_t shift = (uint32_t)((frameIndex * 6u) % (uint64_t)width) & ~1u;
    const uint32_t sweep = (uint32_t)((frameIndex * 4u) % (uint64_t)height) & ~1u;
    const uint32_t bannerH = (height / 10u) & ~1u;

    for (uint32_t y = 0u; y < height; ++y) {
        uint8_t *rowY = dstY + (size_t)y * dstYStride;
        const int isSweep = (y >= sweep && y < sweep + 4u);
        const int isBanner = (y < bannerH);
        if (isSweep) {
            memset(rowY, 235u, width);
        } else if (isBanner) {
            memset(rowY, banner[0], width);
        } else {
            for (uint32_t x = 0u; x < width; ++x) {
                const uint32_t barIdx = (((x + shift) % width) * 8u) / width;
                rowY[x] = kBarYuv[barIdx & 7u][0];
            }
        }
    }

    for (uint32_t cy = 0u; cy < halfH; ++cy) {
        const uint32_t y = cy * 2u;
        uint8_t *rowUV = dstUV + (size_t)cy * dstUVStride;
        const int isSweep = (y >= sweep && y < sweep + 4u);
        const int isBanner = (y < bannerH);
        for (uint32_t x = 0u; x < width; x += 2u) {
            if (isSweep) {
                rowUV[x] = 128u;
                rowUV[x + 1u] = 128u;
            } else if (isBanner) {
                rowUV[x] = banner[1];
                rowUV[x + 1u] = banner[2];
            } else {
                const uint32_t barIdx = (((x + shift) % width) * 8u) / width;
                rowUV[x] = kBarYuv[barIdx & 7u][1];
                rowUV[x + 1u] = kBarYuv[barIdx & 7u][2];
            }
        }
    }

    /* 24-bit monotonic frame counter squares (neutral chroma) inside banner */
    const uint32_t margin = 16u;
    const uint32_t cell = ((width > 2u * margin) ? ((width - 2u * margin) / 24u) : 2u) & ~1u;
    const uint32_t sq = (cell > 4u) ? (cell - 4u) : cell;
    const uint32_t y0 = (bannerH > 20u) ? 8u : 2u;
    const uint32_t y1 = ((y0 + 16u < bannerH) ? (y0 + 16u) : bannerH) & ~1u;
    if (cell >= 2u && sq >= 2u && y1 > y0) {
        for (uint32_t bit = 0u; bit < 24u; ++bit) {
            const uint8_t luma = ((frameIndex >> (23u - bit)) & 1u) ? 235u : 16u;
            const uint32_t x0 = (margin + bit * cell) & ~1u;
            const uint32_t x1 = ((x0 + sq < width) ? (x0 + sq) : width) & ~1u;
            if (x1 <= x0) continue;
            for (uint32_t y = y0; y < y1; ++y) {
                memset(dstY + (size_t)y * dstYStride + x0, luma, x1 - x0);
            }
            for (uint32_t y = y0; y < y1; y += 2u) {
                memset(dstUV + (size_t)(y / 2u) * dstUVStride + x0, 128u, x1 - x0);
            }
        }
    }
    return 1;
}

/*
 * Cross-UID (uid 501 <-> uid 262 _cmiodalassistants) 64-bit notifyd state codec.
 * Layout:
 *   bits [63:32] = BABYLON_CAM_RING_MAGIC (0x4243414D 'BCAM')
 *   bits [31:24] = version (1)
 *   bits [23:16] = frontSensorId (0..1)
 *   bits [15: 8] = rearSensorId  (2..5)
 *   bits [ 7: 0] = testPatternMode (0=Auto, 1=ForceOn, 2=ForceOff)
 */
static inline uint64_t babylon_cam_pack_config_state(uint32_t frontSensor,
                                                     uint32_t rearSensor,
                                                     uint32_t testPatternMode) {
    if (frontSensor != kBabylonCamSensorFrontInner && frontSensor != kBabylonCamSensorFrontOuter) {
        frontSensor = kBabylonCamSensorFrontInner;
    }
    if (rearSensor < kBabylonCamSensorRearMain || rearSensor >= kBabylonCamSensorCount) {
        rearSensor = kBabylonCamSensorRearUW;
    }
    if (testPatternMode > 2u) {
        testPatternMode = 0u;
    }
    return ((uint64_t)BABYLON_CAM_RING_MAGIC << 32) |
           ((uint64_t)1u << 24) |
           ((uint64_t)(frontSensor & 0xFFu) << 16) |
           ((uint64_t)(rearSensor & 0xFFu) << 8) |
           (uint64_t)(testPatternMode & 0xFFu);
}

static inline int babylon_cam_unpack_config_state(uint64_t state,
                                                  uint32_t *outFrontSensor,
                                                  uint32_t *outRearSensor,
                                                  uint32_t *outTestPatternMode) {
    const uint32_t magic = (uint32_t)(state >> 32);
    const uint32_t ver = (uint32_t)((state >> 24) & 0xFFu);
    if (magic != BABYLON_CAM_RING_MAGIC || ver != 1u) return 0;
    const uint32_t fs = (uint32_t)((state >> 16) & 0xFFu);
    const uint32_t rs = (uint32_t)((state >> 8) & 0xFFu);
    const uint32_t pm = (uint32_t)(state & 0xFFu);
    if (fs != kBabylonCamSensorFrontInner && fs != kBabylonCamSensorFrontOuter) return 0;
    if (rs < kBabylonCamSensorRearMain || rs >= kBabylonCamSensorCount) return 0;
    if (pm > 2u) return 0;
    if (outFrontSensor) *outFrontSensor = fs;
    if (outRearSensor) *outRearSensor = rs;
    if (outTestPatternMode) *outTestPatternMode = pm;
    return 1;
}

/*
 * Frame delivery tick decision policy for CMIOExtension output timer.
 * Prevents flashing SMPTE color bars during hardware sensor bring-up (< 2.0s)
 * or between hardware ISP frames (< 2.5s hold of last valid real frame).
 */
#define BABYLON_CAM_STARTUP_GRACE_NS  UINT64_C(2000000000) /* 2.0 s */
#define BABYLON_CAM_HOLD_LAST_REAL_NS UINT64_C(2500000000) /* 2.5 s */

typedef enum BabylonCamTickAction {
    kBabylonCamTickSendNewReal    = 0, /* Consume newly arrived ring frame & publish */
    kBabylonCamTickRepeatLastReal = 1, /* Hold/repeat last valid hardware frame */
    kBabylonCamTickWaitStartup    = 2, /* Suppress tick while awaiting first hw frame */
    kBabylonCamTickDropNoPattern  = 3, /* Force-hardware-only stall: drop tick */
    kBabylonCamTickSendPattern    = 4, /* Render diagnostic SMPTE color bars */
} BabylonCamTickAction;

static inline BabylonCamTickAction babylon_cam_decide_tick_action(
    int patternPolicy,         /* 0=Auto, 1=ForceOn, 2=ForceOff */
    int kernelStreaming,
    uint32_t kernelHwLevel,
    BabylonCamConsumeResult consumeRes,
    int hasLastRealFrame,
    uint64_t streamStartNs,
    uint64_t lastRealFrameNs,
    uint64_t nowNs) {
    if (patternPolicy == 1) {
        return kBabylonCamTickSendPattern;
    }
    if (kernelStreaming && consumeRes == kBabylonCamConsumeOk) {
        return kBabylonCamTickSendNewReal;
    }
    if (kernelStreaming && hasLastRealFrame &&
        nowNs >= lastRealFrameNs &&
        (nowNs - lastRealFrameNs) < BABYLON_CAM_HOLD_LAST_REAL_NS) {
        return kBabylonCamTickRepeatLastReal;
    }
    if (kernelStreaming && !hasLastRealFrame &&
        kernelHwLevel >= kBabylonCamLevelDmaRaw &&
        nowNs >= streamStartNs &&
        (nowNs - streamStartNs) < BABYLON_CAM_STARTUP_GRACE_NS) {
        return kBabylonCamTickWaitStartup;
    }
    if (patternPolicy == 2 && kernelStreaming) {
        return kBabylonCamTickDropNoPattern;
    }
    return kBabylonCamTickSendPattern;
}

#ifdef __cplusplus
}
#endif
