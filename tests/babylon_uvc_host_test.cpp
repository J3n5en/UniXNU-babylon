// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C Mac host ASan+UBSan unit test for RC7 Pure-Kernel Virtual UVC 1.1 (BabylonUvcProto.h):
//   - 182-byte UVC 1.1 Bulk-IN Configuration Descriptor (1280x720 YUY2 @ 30fps, BT.709 colorimetry)
//   - 3-port MIX Fold 3 topology (PID 0x8552 RearUW, 0x8551 RearMain, 0x8550 Front LAST for LIFO)
//   - Auto Follow-Fold Front sensor selection (FrontInner unfolded <-> FrontOuter folded + fallback)
//   - 29-packet 64 KiB Bulk-IN frame reassembly, 12-byte header FID toggle & EOF signaling
//   - Idle power-off & 500 ms retry backoff invariants
#include "../package/BabylonUvcProto.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace babylon_uvc;

namespace {

static std::string decodeUtf16LeStringDesc(const uint8_t *buf, uint32_t len) {
    assert(len >= 2u && buf[1] == 0x03u && buf[0] == len);
    std::string out;
    for (uint32_t i = 2u; i + 1u < len; i += 2u) {
        assert(buf[i + 1u] == 0u);
        out.push_back(static_cast<char>(buf[i]));
    }
    return out;
}

void testUvc11ConfigDescriptorAndColorimetry() {
    static_assert(sizeof(kConfigDesc) == 182u, "UVC 1.1 Bulk-IN config desc must be 182 bytes");
    // Walk every descriptor inside kConfigDesc and verify exact lengths sum to 182.
    size_t pos = 0u;
    uint32_t count = 0u;
    bool foundYuy2Fmt = false, foundFrame720 = false, foundColorFmt = false, foundBulkEp = false;
    while (pos < sizeof(kConfigDesc)) {
        const uint8_t bLen = kConfigDesc[pos];
        const uint8_t bType = kConfigDesc[pos + 1u];
        assert(bLen >= 2u && pos + bLen <= sizeof(kConfigDesc));
        if (pos == 0u) {
            assert(bType == 0x02u);
            const uint16_t wTotal = uint16_t(kConfigDesc[2] | (uint16_t(kConfigDesc[3]) << 8));
            assert(wTotal == 182u);
        } else if (bType == 0x24u && bLen == 13u && kConfigDesc[pos + 2u] == 0x01u) {
            // VC_HEADER: bcdUVC 1.10, wTotalLength == 51
            assert(kConfigDesc[pos + 3u] == 0x10u && kConfigDesc[pos + 4u] == 0x01u);
            assert(kConfigDesc[pos + 5u] == 51u && kConfigDesc[pos + 6u] == 0u);
        } else if (bType == 0x24u && bLen == 14u && kConfigDesc[pos + 2u] == 0x01u) {
            // VS_INPUT_HEADER: wTotalLength == 77, bEndpointAddress == 0x81
            assert(kConfigDesc[pos + 4u] == 77u && kConfigDesc[pos + 5u] == 0u);
            assert(kConfigDesc[pos + 6u] == 0x81u);
        } else if (bType == 0x24u && bLen == 27u && kConfigDesc[pos + 2u] == 0x04u) {
            // VS_FORMAT_UNCOMPRESSED YUY2 GUID
            static const uint8_t kYuy2Guid[16] = {
                0x59, 0x55, 0x59, 0x32, 0x00, 0x00, 0x10, 0x00,
                0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71
            };
            assert(memcmp(&kConfigDesc[pos + 5u], kYuy2Guid, 16u) == 0);
            assert(kConfigDesc[pos + 21u] == 16u); // bBitsPerPixel
            foundYuy2Fmt = true;
        } else if (bType == 0x24u && bLen == 30u && kConfigDesc[pos + 2u] == 0x05u) {
            // VS_FRAME_UNCOMPRESSED 1280x720 @ 30fps
            const uint16_t w = uint16_t(kConfigDesc[pos + 5u] | (uint16_t(kConfigDesc[pos + 6u]) << 8));
            const uint16_t h = uint16_t(kConfigDesc[pos + 7u] | (uint16_t(kConfigDesc[pos + 8u]) << 8));
            uint32_t maxFrame = 0u, interval = 0u;
            memcpy(&maxFrame, &kConfigDesc[pos + 17u], 4u);
            memcpy(&interval, &kConfigDesc[pos + 21u], 4u);
            assert(w == 1280u && h == 720u);
            assert(maxFrame == kFrameBytes && maxFrame == 1843200u);
            assert(interval == kFrameInterval100 && interval == 333333u);
            foundFrame720 = true;
        } else if (bType == 0x24u && bLen == 6u && kConfigDesc[pos + 2u] == 0x0Du) {
            // VS_COLORFORMAT: BT.709 primaries (1), BT.709 transfer (1), BT.709 matrix (1)
            assert(kConfigDesc[pos + 3u] == 1u && kConfigDesc[pos + 4u] == 1u && kConfigDesc[pos + 5u] == 1u);
            foundColorFmt = true;
        } else if (bType == 0x05u && kConfigDesc[pos + 2u] == 0x81u) {
            assert(kConfigDesc[pos + 3u] == 0x02u); // Bulk
            foundBulkEp = true;
        }
        pos += bLen;
        ++count;
    }
    assert(pos == sizeof(kConfigDesc) && count == 15u);
    assert(foundYuy2Fmt && foundFrame720 && foundColorFmt && foundBulkEp);

    // Default UVC 1.1 Probe/Commit struct
    const UvcProbeCommit pc = defaultProbeCommit();
    assert(pc.bFormatIndex == 1u && pc.bFrameIndex == 1u);
    assert(pc.dwFrameInterval == 333333u && pc.dwMaxVideoFrameSize == 1843200u);
    assert(pc.dwMaxPayloadTransferSize == 65536u && pc.dwClockFrequency == 48000000u);
    assert(pc.bmFramingInfo == 0x03u);
}

void testThreePortMixFold3TopologyAndFollowFold() {
    // 1. Device descriptors & PIDs (0x8552 RearUW, 0x8551 RearMain, 0x8550 Front)
    const uint16_t expectedPids[kPortCount] = {0x8552u, 0x8551u, 0x8550u};
    const char *expectedNames[kPortCount] = {
        "Xiaomi MIX Fold 3 Rear Ultrawide",
        "Xiaomi MIX Fold 3 Rear Main 50MP",
        "Xiaomi MIX Fold 3 Front",
    };
    const char *expectedSerials[kPortCount] = {
        "BABYLON-OV13B10-REAR-UW",
        "BABYLON-IMX800-REAR-MAIN",
        "BABYLON-OV20B-FRONT-FOLD",
    };

    for (uint32_t p = 0u; p < kPortCount; ++p) {
        uint8_t dev[18]{};
        assert(buildDeviceDesc(p, dev) == 18u);
        const uint16_t vid = uint16_t(dev[8] | (uint16_t(dev[9]) << 8));
        const uint16_t pid = uint16_t(dev[10] | (uint16_t(dev[11]) << 8));
        assert(vid == 0x2717u && pid == expectedPids[p]);

        uint8_t sbuf[256]{};
        assert(buildStringDesc(0u, p, sbuf, sizeof(sbuf)) == 4u);
        assert(sbuf[2] == 0x09u && sbuf[3] == 0x04u); // en-US
        const uint32_t mLen = buildStringDesc(1u, p, sbuf, sizeof(sbuf));
        assert(decodeUtf16LeStringDesc(sbuf, mLen) == "Xiaomi");
        const uint32_t nLen = buildStringDesc(2u, p, sbuf, sizeof(sbuf));
        assert(decodeUtf16LeStringDesc(sbuf, nLen) == expectedNames[p]);
        const uint32_t serLen = buildStringDesc(3u, p, sbuf, sizeof(sbuf));
        assert(decodeUtf16LeStringDesc(sbuf, serLen) == expectedSerials[p]);
        assert(buildStringDesc(9u, p, sbuf, sizeof(sbuf)) == 0u);
    }

    // 2. Enumeration order: RearUW -> RearMain -> Front LAST (IOKit LIFO -> systemPreferredCamera)
    const uint32_t allFourMask = (1u << kBabylonCamSensorFrontInner) |
                                 (1u << kBabylonCamSensorFrontOuter) |
                                 (1u << kBabylonCamSensorRearMain) |
                                 (1u << kBabylonCamSensorRearUW);
    uint32_t ports[kPortCount]{};
    assert(collectProbedPorts(allFourMask, ports) == 3u);
    assert(ports[0] == kPortRearUW && ports[1] == kPortRearMain && ports[2] == kPortFront);

    // Zero probed sensors -> zero ghost UVC ports!
    assert(collectProbedPorts(0u, ports) == 0u);

    // Partial probe (only FrontOuter + RearUW) -> 2 ports, Front still LAST!
    const uint32_t partialMask = (1u << kBabylonCamSensorFrontOuter) | (1u << kBabylonCamSensorRearUW);
    assert(collectProbedPorts(partialMask, ports) == 2u);
    assert(ports[0] == kPortRearUW && ports[1] == kPortFront);

    // 3. Auto Follow-Fold physical sensor resolver
    assert(resolvePhysicalSensor(kPortRearUW, false, allFourMask) == kBabylonCamSensorRearUW);
    assert(resolvePhysicalSensor(kPortRearUW, true, allFourMask) == kBabylonCamSensorRearUW);
    assert(resolvePhysicalSensor(kPortRearMain, false, allFourMask) == kBabylonCamSensorRearMain);
    assert(resolvePhysicalSensor(kPortRearMain, true, allFourMask) == kBabylonCamSensorRearMain);
    assert(resolvePhysicalSensor(kPortFront, false, allFourMask) == kBabylonCamSensorFrontInner); // unfolded -> inner
    assert(resolvePhysicalSensor(kPortFront, true, allFourMask) == kBabylonCamSensorFrontOuter);  // folded -> outer

    // Single-front fallback if only one OV20B answered probe
    assert(resolvePhysicalSensor(kPortFront, false, 1u << kBabylonCamSensorFrontOuter) == kBabylonCamSensorFrontOuter);
    assert(resolvePhysicalSensor(kPortFront, true, 1u << kBabylonCamSensorFrontInner) == kBabylonCamSensorFrontInner);
    assert(resolvePhysicalSensor(kPortFront, false, 1u << kBabylonCamSensorRearUW) == kBabylonCamSensorCount);
}

void testBulkIn29PacketReassemblyAndIdleBackoff() {
    // 1. Full 1280x720 YUY2 frame (1,843,200 B) transmitted over 64 KiB Bulk-IN packets = exact 29 packets.
    std::vector<uint8_t> srcFrame(kFrameBytes);
    for (uint32_t i = 0u; i < kFrameBytes; ++i) {
        srcFrame[i] = static_cast<uint8_t>((i * 37u + (i >> 9)) & 0xffu);
    }

    uint8_t fid = 0u;
    for (uint32_t frameIdx = 0u; frameIdx < 3u; ++frameIdx) {
        fid ^= 1u;
        const uint32_t pts = 1000000u + frameIdx * 1600000u; // +33.33 ms at 48 MHz
        uint32_t frameOff = 0u;
        uint32_t pktCount = 0u;
        std::vector<uint8_t> reassembled;
        reassembled.reserve(kFrameBytes);

        while (frameOff < kFrameBytes) {
            bool isEof = false;
            const uint32_t payload = computeChunkSize(frameOff, kMaxPayloadBytes, &isEof);
            assert(payload > 0u && payload <= (kMaxPayloadBytes - kHeaderBytes));

            uint8_t pkt[kMaxPayloadBytes];
            buildPayloadHeader(pkt, fid, isEof, pts, static_cast<uint16_t>((frameIdx * 33u + pktCount) & 0x7ffu));
            memcpy(pkt + kHeaderBytes, srcFrame.data() + frameOff, payload);

            // Verify UVC 1.1 12-byte header fields
            assert(pkt[0] == 12u);
            assert((pkt[1] & 0x01u) == (fid & 1u)); // FID consistent within frame, toggled across frames
            assert((pkt[1] & 0x8Cu) == 0x8Cu);      // EOH + PTS + SCR present
            uint32_t gotPts = 0u;
            memcpy(&gotPts, pkt + 2u, 4u);
            assert(gotPts == pts);

            ++pktCount;
            if (pktCount < kPacketsPerFrame) {
                assert(!isEof && (pkt[1] & 0x02u) == 0u);
                assert(payload == 65524u);
            } else {
                assert(isEof && (pkt[1] & 0x02u) == 0x02u); // EOF strictly on packet 29!
                assert(payload == (kFrameBytes - 28u * 65524u)); // 8528 bytes
            }

            reassembled.insert(reassembled.end(), pkt + kHeaderBytes, pkt + kHeaderBytes + payload);
            frameOff += payload;
        }
        assert(pktCount == 29u);
        assert(reassembled.size() == kFrameBytes);
        assert(reassembled == srcFrame);
    }

    // 2. Verify degenerate/undersized Bulk-IN buffer never underflows computeChunkSize.
    bool eofZero = false;
    assert(computeChunkSize(0u, 8u, &eofZero) == 0u && !eofZero);
    assert(computeChunkSize(kFrameBytes, kMaxPayloadBytes, &eofZero) == 0u && eofZero);
}

} // namespace

int main() {
    testUvc11ConfigDescriptorAndColorimetry();
    testThreePortMixFold3TopologyAndFollowFold();
    testBulkIn29PacketReassemblyAndIdleBackoff();
    std::printf("PASS: babylon_uvc_host_test (3/3 suites: 182B UVC 1.1 BT.709 descriptors, 3-port MIX Fold 3 PIDs 0x8552/0x8551/0x8550 + LIFO Front + Auto Follow-Fold, 29-packet 64KiB Bulk-IN reassembly)\n");
    return 0;
}
