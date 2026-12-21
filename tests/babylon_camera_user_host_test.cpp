/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Gate C Mac Host ASan+UBSan Unit Test for Xiaomi MIX Fold 3 (babylon)
 * Camera Userspace Frame-Ring Consumer, NV12/BGRA Pixel Packer, BT.709
 * Color Conversion, Bounds Protection, and Diagnostic Test Pattern Generator.
 */
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "BabylonCameraAbi.h"
#include "../tools/BabylonCamera/BabylonCameraFramePack.h"
#include "../tools/BabylonTouchControl/Headers/BabylonCameraFoldPolicy.h"

static void testRingConsumerHappyAndWraparound() {
    std::vector<uint8_t> ringMem(BABYLON_CAM_RING_TOTAL_BYTES, 0u);
    auto *hdr = reinterpret_cast<BabylonCamRingHeader *>(ringMem.data());
    babylon_cam_ring_init(hdr, kBabylonCamLevelLiveIsp);

    std::vector<uint8_t> dst(BABYLON_CAM_SLOT_BYTES, 0u);
    BabylonCamSlotMeta meta = {};
    size_t copied = 0u;

    /* Idle before any producer writes */
    assert(babylon_cam_consume_ring_frame(hdr, ringMem.data(), ringMem.size(), 0u,
                                          &meta, dst.data(), dst.size(), &copied) == kBabylonCamConsumeIdle);

    uint64_t lastSeq = 0u;
    for (uint32_t frame = 1u; frame <= 7u; ++frame) {
        const uint32_t fmt = (frame % 2u == 1u) ? kBabylonCamPixFmtNV12 : kBabylonCamPixFmtBGRA;
        const uint32_t w = (frame % 3u == 0u) ? 1920u : 1280u;
        const uint32_t h = (frame % 3u == 0u) ? 1080u : 720u;
        uint32_t stride = 0u, uvOff = 0u, uvStride = 0u, payload = 0u;
        assert(babylon_cam_compute_layout(fmt, w, h, &stride, &uvOff, &uvStride, &payload) == 1);

        uint64_t nextSeq = 0u;
        uint32_t slot = babylon_cam_ring_begin_write(hdr, &nextSeq);
        assert(nextSeq == (uint64_t)frame);
        const size_t slotOff = babylon_cam_ring_slot_offset(slot);
        uint8_t *slotPtr = ringMem.data() + slotOff;

        /* Stamp deterministic sentinel bytes at start and end of payload */
        slotPtr[0] = (uint8_t)(0xA0u + frame);
        slotPtr[payload - 1u] = (uint8_t)(0x50u + frame);

        BabylonCamSlotMeta m = {};
        m.sequence = nextSeq;
        m.timestampNs = 1000000000ull + nextSeq * 33333333ull;
        m.sensorId = (frame % 2u == 1u) ? kBabylonCamSensorFrontInner : kBabylonCamSensorRearMain;
        m.pixelFormat = fmt;
        m.width = w;
        m.height = h;
        m.stride = stride;
        m.uvOffset = uvOff;
        m.uvStride = uvStride;
        m.payloadBytes = payload;
        m.flags = kBabylonCamFrameFlagValid;
        hdr->slots[slot] = m;
        babylon_cam_ring_commit_write(hdr, nextSeq);

        /* Test both read-write ack and read-only mapping modes */
        const int ro = (frame == 4u) ? 1 : 0;
        BabylonCamConsumeResult r = babylon_cam_consume_ring_frame_ex(
            hdr, ringMem.data(), ringMem.size(), lastSeq, ro,
            &meta, dst.data(), dst.size(), &copied);
        assert(r == kBabylonCamConsumeOk);
        assert(meta.sequence == nextSeq);
        assert(copied == payload);
        assert(dst[0] == (uint8_t)(0xA0u + frame));
        assert(dst[payload - 1u] == (uint8_t)(0x50u + frame));
        if (!ro) {
            assert(hdr->readSeq == nextSeq);
        }
        lastSeq = meta.sequence;

        /* Re-polling with same lastSeq must return Idle */
        assert(babylon_cam_consume_ring_frame(hdr, ringMem.data(), ringMem.size(), lastSeq,
                                              &meta, dst.data(), dst.size(), &copied) == kBabylonCamConsumeIdle);
    }
    printf("  [PASS] SPSC ring consumer happy path, 1080p/720p NV12+BGRA, wraparound & RO mode\n");
}

static void testRingConsumerBoundsAndLapProtection() {
    std::vector<uint8_t> ringMem(BABYLON_CAM_RING_TOTAL_BYTES, 0u);
    auto *hdr = reinterpret_cast<BabylonCamRingHeader *>(ringMem.data());
    babylon_cam_ring_init(hdr, kBabylonCamLevelLiveIsp);

    std::vector<uint8_t> dst(BABYLON_CAM_SLOT_BYTES, 0u);
    BabylonCamSlotMeta meta = {};
    size_t copied = 0u;

    /* 1. Truncated ring buffer rejected */
    assert(babylon_cam_consume_ring_frame(hdr, ringMem.data(), BABYLON_CAM_RING_TOTAL_BYTES - 1u, 0u,
                                          &meta, dst.data(), dst.size(), &copied) == kBabylonCamConsumeInvalid);

    /* 2. Bad magic & bad ABI version rejected */
    hdr->magic = 0x12345678u;
    assert(babylon_cam_consume_ring_frame(hdr, ringMem.data(), ringMem.size(), 0u,
                                          &meta, dst.data(), dst.size(), &copied) == kBabylonCamConsumeInvalid);
    hdr->magic = BABYLON_CAM_RING_MAGIC;
    hdr->version = BABYLON_CAM_ABI_VERSION + 1u;
    assert(babylon_cam_consume_ring_frame(hdr, ringMem.data(), ringMem.size(), 0u,
                                          &meta, dst.data(), dst.size(), &copied) == kBabylonCamConsumeInvalid);
    hdr->version = BABYLON_CAM_ABI_VERSION;

    /* 3. Destination buffer overflow rejected cleanly without copying */
    uint32_t stride = 0u, uvOff = 0u, uvStride = 0u, payload = 0u;
    assert(babylon_cam_compute_layout(kBabylonCamPixFmtNV12, 1280u, 720u,
                                      &stride, &uvOff, &uvStride, &payload) == 1);
    uint64_t seq = 0u;
    uint32_t slot = babylon_cam_ring_begin_write(hdr, &seq);
    BabylonCamSlotMeta m = {};
    m.sequence = seq;
    m.sensorId = kBabylonCamSensorFrontInner;
    m.pixelFormat = kBabylonCamPixFmtNV12;
    m.width = 1280u;
    m.height = 720u;
    m.stride = stride;
    m.uvOffset = uvOff;
    m.uvStride = uvStride;
    m.payloadBytes = payload;
    m.flags = kBabylonCamFrameFlagValid;
    hdr->slots[slot] = m;
    babylon_cam_ring_commit_write(hdr, seq);

    assert(babylon_cam_consume_ring_frame(hdr, ringMem.data(), ringMem.size(), 0u,
                                          &meta, dst.data(), payload - 1u, &copied) == kBabylonCamConsumeOverflow);

    /* 4. Corrupted slot metadata (uvOffset overlapping Y plane / invalid sensor / oversized payload) */
    hdr->slots[slot].uvOffset = stride * 100u; /* overlaps Y plane! */
    assert(babylon_cam_consume_ring_frame(hdr, ringMem.data(), ringMem.size(), 0u,
                                          &meta, dst.data(), dst.size(), &copied) == kBabylonCamConsumeInvalid);
    hdr->slots[slot].uvOffset = uvOff;
    hdr->slots[slot].sensorId = kBabylonCamSensorCount; /* OOB sensor */
    assert(babylon_cam_consume_ring_frame(hdr, ringMem.data(), ringMem.size(), 0u,
                                          &meta, dst.data(), dst.size(), &copied) == kBabylonCamConsumeInvalid);
    hdr->slots[slot].sensorId = kBabylonCamSensorFrontInner;
    hdr->slots[slot].payloadBytes = BABYLON_CAM_SLOT_BYTES + 64u;
    assert(babylon_cam_consume_ring_frame(hdr, ringMem.data(), ringMem.size(), 0u,
                                          &meta, dst.data(), dst.size(), &copied) == kBabylonCamConsumeIdle);

    /* 5. Direct lap verification via babylon_cam_ring_verify_and_ack */
    hdr->slots[slot].payloadBytes = payload;
    hdr->writeSeq = 10u;
    assert(babylon_cam_ring_verify_and_ack(hdr, 7u) == 0); /* 10 >= 7 + 3 -> lapped */
    assert(hdr->consumerDrops == 1u);
    assert(babylon_cam_ring_verify_and_ack(hdr, 8u) == 1); /* 10 < 8 + 3 -> safe */
    assert(hdr->readSeq == 8u);

    printf("  [PASS] Ring consumer bounds, malformed metadata, overflow & lap protection\n");
}

static void testNv12AndBgraPackAndConvert() {
    const uint32_t w = 320u, h = 240u;
    const size_t srcBgraStride = (size_t)w * 4u + 32u; /* padded source stride */
    const size_t dstBgraStride = (size_t)w * 4u + 64u; /* mismatched dest stride */
    const size_t nv12YStride = (size_t)w + 64u;
    const size_t nv12UVStride = (size_t)w + 96u;

    std::vector<uint8_t> srcBgra(srcBgraStride * h, 0xCCu);
    std::vector<uint8_t> dstBgra(dstBgraStride * h, 0x00u);
    std::vector<uint8_t> yPlane(nv12YStride * h, 0x00u);
    std::vector<uint8_t> uvPlane(nv12UVStride * (h / 2u), 0x00u);
    std::vector<uint8_t> yPacked(((size_t)w + 16u) * h, 0x00u);
    std::vector<uint8_t> uvPacked(((size_t)w + 16u) * (h / 2u), 0x00u);

    /* Fill 4 vertical quadrants: White, Black, Red, Blue */
    for (uint32_t y = 0u; y < h; ++y) {
        uint8_t *row = srcBgra.data() + (size_t)y * srcBgraStride;
        for (uint32_t x = 0u; x < w; ++x) {
            uint8_t *px = row + (size_t)x * 4u;
            if (x < w / 4u)      { px[0] = 255u; px[1] = 255u; px[2] = 255u; px[3] = 255u; } /* White */
            else if (x < w / 2u) { px[0] = 0u;   px[1] = 0u;   px[2] = 0u;   px[3] = 255u; } /* Black */
            else if (x < 3u*w/4u){ px[0] = 0u;   px[1] = 0u;   px[2] = 255u; px[3] = 255u; } /* Red */
            else                 { px[0] = 255u; px[1] = 0u;   px[2] = 0u;   px[3] = 255u; } /* Blue */
        }
    }

    /* BGRA pack with mismatched stride */
    assert(babylon_cam_pack_bgra_to_cvplane(srcBgra.data(), srcBgraStride, w, h,
                                            dstBgra.data(), dstBgraStride) == 1);
    assert(dstBgra[0] == 255u && dstBgra[2] == 255u);
    assert(dstBgra[(size_t)(w / 2u + 4u) * 4u + 2u] == 255u);
    assert(dstBgra[(size_t)(w / 2u + 4u) * 4u + 0u] == 0u);

    /* BGRA -> NV12 BT.709 video-range */
    assert(babylon_cam_bgra_to_nv12_bt709(srcBgra.data(), srcBgraStride, w, h,
                                          yPlane.data(), nv12YStride,
                                          uvPlane.data(), nv12UVStride) == 1);

    /* Verify video-range Y/Cb/Cr expectations: White Y~235, Black Y~16, Red Cr>200, Blue Cb>200 */
    assert(yPlane[10u] >= 230u && yPlane[10u] <= 235u);
    assert(yPlane[w / 4u + 10u] == 16u);
    assert(uvPlane[(w / 2u + 10u) + 1u] >= 220u); /* Red Cr */
    assert(uvPlane[(3u * w / 4u + 10u)] >= 220u); /* Blue Cb */

    /* NV12 pack into different CVPixelBuffer strides */
    assert(babylon_cam_pack_nv12_to_cvplanes(yPlane.data(), nv12YStride,
                                             uvPlane.data(), nv12UVStride,
                                             w, h,
                                             yPacked.data(), (size_t)w + 16u,
                                             uvPacked.data(), (size_t)w + 16u) == 1);

    /* NV12 -> BGRA round-trip accuracy */
    std::vector<uint8_t> roundTrip(dstBgraStride * h, 0x00u);
    assert(babylon_cam_nv12_to_bgra_bt709(yPacked.data(), (size_t)w + 16u,
                                          uvPacked.data(), (size_t)w + 16u,
                                          w, h,
                                          roundTrip.data(), dstBgraStride) == 1);
    /* White pixel round-trip */
    const uint8_t *wPx = roundTrip.data() + 10u * dstBgraStride + 10u * 4u;
    assert(wPx[0] >= 245u && wPx[1] >= 245u && wPx[2] >= 245u && wPx[3] == 255u);
    /* Red pixel round-trip */
    const uint8_t *rPx = roundTrip.data() + 10u * dstBgraStride + (size_t)(w / 2u + 10u) * 4u;
    assert(rPx[2] >= 235u && rPx[1] <= 20u && rPx[0] <= 20u);
    /* Blue pixel round-trip */
    const uint8_t *bPx = roundTrip.data() + 10u * dstBgraStride + (size_t)(3u * w / 4u + 10u) * 4u;
    assert(bPx[0] >= 235u && bPx[1] <= 20u && bPx[2] <= 20u);

    /* Invalid stride / odd dimensions rejected */
    assert(babylon_cam_pack_nv12_to_cvplanes(yPlane.data(), w - 1u, uvPlane.data(), w, w, h,
                                             yPacked.data(), w, uvPacked.data(), w) == 0);
    assert(babylon_cam_bgra_to_nv12_bt709(srcBgra.data(), srcBgraStride, 321u, 240u,
                                          yPlane.data(), nv12YStride, uvPlane.data(), nv12UVStride) == 0);
    assert(babylon_cam_pack_bgra_to_cvplane(srcBgra.data(), (size_t)w * 4u - 1u, w, h,
                                            dstBgra.data(), dstBgraStride) == 0);

    printf("  [PASS] NV12/BGRA stride packing, BT.709 conversion accuracy & bounds checks\n");
}

static void testDiagnosticPatterns() {
    const uint32_t w = 640u, h = 480u;
    const size_t yStride = 704u, uvStride = 704u, bgraStride = (size_t)w * 4u + 64u;
    std::vector<uint8_t> y0(yStride * h), uv0(uvStride * (h / 2u));
    std::vector<uint8_t> y1(yStride * h), uv1(uvStride * (h / 2u));
    std::vector<uint8_t> yRear(yStride * h), uvRear(uvStride * (h / 2u));
    std::vector<uint8_t> bgra0(bgraStride * h), bgra1(bgraStride * h);

    assert(babylon_cam_render_test_pattern_nv12(y0.data(), yStride, uv0.data(), uvStride,
                                                w, h, 0u, kBabylonCamSensorFrontInner) == 1);
    assert(babylon_cam_render_test_pattern_nv12(y1.data(), yStride, uv1.data(), uvStride,
                                                w, h, 5u, kBabylonCamSensorFrontInner) == 1);
    assert(babylon_cam_render_test_pattern_nv12(yRear.data(), yStride, uvRear.data(), uvStride,
                                                w, h, 0u, kBabylonCamSensorRearMain) == 1);

    /* Moving bars + counter change between frame 0 and frame 5 */
    assert(memcmp(y0.data(), y1.data(), y0.size()) != 0);
    /* Front vs Rear top banner differs visually */
    assert(memcmp(uv0.data(), uvRear.data(), uvStride * 4u) != 0);

    /* All Y samples remain within valid video range [16..235] */
    for (uint32_t y = 0u; y < h; ++y) {
        for (uint32_t x = 0u; x < w; ++x) {
            uint8_t luma = y0[(size_t)y * yStride + x];
            assert(luma >= 16u && luma <= 235u);
        }
    }

    assert(babylon_cam_render_test_pattern_bgra(bgra0.data(), bgraStride, w, h,
                                                1u, kBabylonCamSensorFrontOuter) == 1);
    assert(babylon_cam_render_test_pattern_bgra(bgra1.data(), bgraStride, w, h,
                                                2u, kBabylonCamSensorFrontOuter) == 1);
    assert(memcmp(bgra0.data(), bgra1.data(), bgra0.size()) != 0);

    /* Reject undersized / odd dimensions */
    assert(babylon_cam_render_test_pattern_nv12(y0.data(), yStride, uv0.data(), uvStride,
                                                32u, 32u, 0u, 0u) == 0);
    assert(babylon_cam_render_test_pattern_bgra(bgra0.data(), bgraStride, 32u, 32u, 0u, 0u) == 0);

    printf("  [PASS] Diagnostic NV12 & BGRA test patterns (motion, video-range, sensor badge)\n");
}

static void testCrossUidNotifyStateCodec() {
    for (uint32_t fs = 0u; fs <= 1u; ++fs) {
        for (uint32_t rs = 2u; rs <= 5u; ++rs) {
            for (uint32_t pm = 0u; pm <= 2u; ++pm) {
                const uint64_t packed = babylon_cam_pack_config_state(fs, rs, pm);
                uint32_t outF = 99u, outR = 99u, outP = 99u;
                assert(babylon_cam_unpack_config_state(packed, &outF, &outR, &outP) == 1);
                assert(outF == fs && outR == rs && outP == pm);
            }
        }
    }
    /* Out-of-range inputs clamped during pack (rear defaults to RearUW=3) */
    uint32_t f = 99u, r = 99u, p = 99u;
    assert(babylon_cam_unpack_config_state(babylon_cam_pack_config_state(9u, 0u, 9u), &f, &r, &p) == 1);
    assert(f == kBabylonCamSensorFrontInner && r == kBabylonCamSensorRearUW && p == 0u);

    /* Corrupted / zero / wrong magic / wrong version / invalid fields rejected on unpack */
    assert(babylon_cam_unpack_config_state(0u, &f, &r, &p) == 0);
    assert(babylon_cam_unpack_config_state(0x1234567801000200ull, &f, &r, &p) == 0);
    assert(babylon_cam_unpack_config_state(((uint64_t)BABYLON_CAM_RING_MAGIC << 32) | (2ull << 24) | (0ull << 16) | (2ull << 8), &f, &r, &p) == 0);
    assert(babylon_cam_unpack_config_state(((uint64_t)BABYLON_CAM_RING_MAGIC << 32) | (1ull << 24) | (2ull << 16) | (2ull << 8), &f, &r, &p) == 0);
    assert(babylon_cam_unpack_config_state(((uint64_t)BABYLON_CAM_RING_MAGIC << 32) | (1ull << 24) | (0ull << 16) | (1ull << 8), &f, &r, &p) == 0);
    assert(babylon_cam_unpack_config_state(((uint64_t)BABYLON_CAM_RING_MAGIC << 32) | (1ull << 24) | (0ull << 16) | (2ull << 8) | 3ull, &f, &r, &p) == 0);

    printf("  [PASS] Cross-UID notifyd 64-bit state codec (all valid combos + corrupt reject)\n");
}

static void testTickHoldAndStartupGracePolicy() {
    const uint64_t t0 = 10000000000ull;

    /* 1. Startup grace window (< 2.0s) on hwLevel >= 3 suppresses color bars */
    assert(babylon_cam_decide_tick_action(0, 1, kBabylonCamLevelDmaRaw, kBabylonCamConsumeIdle,
                                          0, t0, 0u, t0 + 500000000ull) == kBabylonCamTickWaitStartup);
    assert(babylon_cam_decide_tick_action(0, 1, kBabylonCamLevelDmaRaw, kBabylonCamConsumeIdle,
                                          0, t0, 0u, t0 + BABYLON_CAM_STARTUP_GRACE_NS - 1ull) == kBabylonCamTickWaitStartup);
    /* Once >= 2.0s passes with zero frames, fall back cleanly to color bars */
    assert(babylon_cam_decide_tick_action(0, 1, kBabylonCamLevelDmaRaw, kBabylonCamConsumeIdle,
                                          0, t0, 0u, t0 + BABYLON_CAM_STARTUP_GRACE_NS) == kBabylonCamTickSendPattern);

    /* 2. Fresh ring frame always publishes immediately when policy != ForceOn */
    assert(babylon_cam_decide_tick_action(0, 1, kBabylonCamLevelDmaRaw, kBabylonCamConsumeOk,
                                          0, t0, 0u, t0 + 300000000ull) == kBabylonCamTickSendNewReal);

    /* 3. Mid-stream idle/lapped ticks hold last real frame for < 2.5s (no color-bar flicker!) */
    const uint64_t tLast = t0 + 300000000ull;
    assert(babylon_cam_decide_tick_action(0, 1, kBabylonCamLevelDmaRaw, kBabylonCamConsumeIdle,
                                          1, t0, tLast, tLast + 33000000ull) == kBabylonCamTickRepeatLastReal);
    assert(babylon_cam_decide_tick_action(0, 1, kBabylonCamLevelDmaRaw, kBabylonCamConsumeLapped,
                                          1, t0, tLast, tLast + BABYLON_CAM_HOLD_LAST_REAL_NS - 1ull) == kBabylonCamTickRepeatLastReal);
    /* Stall >= 2.5s falls back to color bars in Auto mode */
    assert(babylon_cam_decide_tick_action(0, 1, kBabylonCamLevelDmaRaw, kBabylonCamConsumeIdle,
                                          1, t0, tLast, tLast + BABYLON_CAM_HOLD_LAST_REAL_NS) == kBabylonCamTickSendPattern);

    /* 4. ForceOn (policy=1) always emits test pattern even if real frame is ready */
    assert(babylon_cam_decide_tick_action(1, 1, kBabylonCamLevelLiveIsp, kBabylonCamConsumeOk,
                                          1, t0, tLast, tLast + 1000000ull) == kBabylonCamTickSendPattern);

    /* 5. ForceOff (policy=2) with kernel streaming never flashes color bars on stall */
    assert(babylon_cam_decide_tick_action(2, 1, kBabylonCamLevelDmaRaw, kBabylonCamConsumeIdle,
                                          1, t0, tLast, tLast + BABYLON_CAM_HOLD_LAST_REAL_NS + 1000ull) == kBabylonCamTickDropNoPattern);

    /* 6. hwLevel < 3 (L1/L2) without real frames falls back to test pattern immediately */
    assert(babylon_cam_decide_tick_action(0, 1, kBabylonCamLevelSurvey, kBabylonCamConsumeIdle,
                                          0, t0, 0u, t0 + 33000000ull) == kBabylonCamTickSendPattern);

    printf("  [PASS] Tick hold-last-real-frame (<2.5s) & startup grace (<2.0s) policy\n");
}

static void testFollowFoldFrontCameraPolicy() {
    BabylonCamFoldTracker t;
    babylon_cam_fold_tracker_init(&t);
    int32_t target = -1;

    /* 1. Auto + unfolded (hingeValid=1, closed=0) -> FrontInner(0), first step publishes */
    assert(babylon_cam_fold_tracker_step(&t, kBabylonCamFrontModeAuto, 1, 0, 0, &target) == 1);
    assert(target == (int32_t)kBabylonCamSensorFrontInner);

    /* 2. Repeated poll with same unfolded state -> deduplicated (0, no redundant restart!) */
    assert(babylon_cam_fold_tracker_step(&t, kBabylonCamFrontModeAuto, 1, 0, 0, &target) == 0);
    assert(target == (int32_t)kBabylonCamSensorFrontInner);

    /* 3. Fold transition (closed=1) -> FrontOuter(1), publishes once then deduplicates */
    assert(babylon_cam_fold_tracker_step(&t, kBabylonCamFrontModeAuto, 1, 1, 1, &target) == 1);
    assert(target == (int32_t)kBabylonCamSensorFrontOuter);
    assert(babylon_cam_fold_tracker_step(&t, kBabylonCamFrontModeAuto, 1, 1, 1, &target) == 0);

    /* 4. Unfold transition (closed=0) -> back to FrontInner(0) */
    assert(babylon_cam_fold_tracker_step(&t, kBabylonCamFrontModeAuto, 1, 0, 0, &target) == 1);
    assert(target == (int32_t)kBabylonCamSensorFrontInner);

    /* 5. Fallback to displayMode when hinge sensor is unavailable (hingeValid=0) */
    assert(babylon_cam_fold_tracker_step(&t, kBabylonCamFrontModeAuto, 0, 0, 1, &target) == 1);
    assert(target == (int32_t)kBabylonCamSensorFrontOuter);
    assert(babylon_cam_fold_tracker_step(&t, kBabylonCamFrontModeAuto, 0, 1, 0, &target) == 1);
    assert(target == (int32_t)kBabylonCamSensorFrontInner);

    /* 6. Manual override pins lens regardless of fold state */
    assert(babylon_cam_fold_tracker_step(&t, kBabylonCamFrontModeOuter, 1, 0, 0, &target) == 1);
    assert(target == (int32_t)kBabylonCamSensorFrontOuter);
    assert(babylon_cam_fold_tracker_step(&t, kBabylonCamFrontModeOuter, 1, 1, 1, &target) == 0);
    assert(babylon_cam_fold_tracker_step(&t, kBabylonCamFrontModeInner, 1, 1, 1, &target) == 1);
    assert(target == (int32_t)kBabylonCamSensorFrontInner);

    /* 7. Re-enabling Auto while folded immediately switches back to FrontOuter(1) */
    assert(babylon_cam_fold_tracker_step(&t, kBabylonCamFrontModeAuto, 1, 1, 1, &target) == 1);
    assert(target == (int32_t)kBabylonCamSensorFrontOuter);

    printf("  [PASS] Auto follow-fold front camera policy (auto/manual/fallback/dedup)\n");
}

int main() {
    printf("=== BabylonCamera Userspace Host Unit Test (ASan+UBSan) ===\n");
    testRingConsumerHappyAndWraparound();
    testRingConsumerBoundsAndLapProtection();
    testNv12AndBgraPackAndConvert();
    testDiagnosticPatterns();
    testCrossUidNotifyStateCodec();
    testTickHoldAndStartupGracePolicy();
    testFollowFoldFrontCameraPolicy();
    printf("ALL BABYLON CAMERA USERSPACE TESTS PASSED (7/7)\n");
    return 0;
}
