// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure-kernel UVC 1.1 Bulk-IN protocol descriptors, 3-port MIX Fold 3 topology,
// auto follow-fold front sensor selection, and 64 KiB Bulk-IN packet helpers.
// Pure C++17 header (zero IOKit dependencies) — audited by Gate C ASan+UBSan host tests.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "BabylonCameraAbi.h"

#ifdef KERNEL
#define BUVC_PROTO_DC __attribute__((section("__DATA_CONST,__const")))
#else
#define BUVC_PROTO_DC
#endif

namespace babylon_uvc {

// Logical UVC ports (enumerated in this exact order so Port 3 = Front attaches LAST,
// matching first in IOKit LIFO discovery and becoming macOS systemPreferredCamera).
constexpr uint32_t kPortRearUW   = 0u; // Port 1: OV13B10 Rear Ultrawide
constexpr uint32_t kPortRearMain = 1u; // Port 2: IMX800 Rear Main 50MP + DW9800V AF
constexpr uint32_t kPortFront    = 2u; // Port 3: OV20B Front (Auto Follow-Fold Inner/Outer)
constexpr uint32_t kPortCount    = 3u;

constexpr uint16_t kUsbVendorId         = 0x2717u; // Xiaomi
constexpr uint16_t kUsbProductFront     = 0x8550u;
constexpr uint16_t kUsbProductRearMain  = 0x8551u;
constexpr uint16_t kUsbProductRearUW    = 0x8552u;

constexpr uint32_t kFrameWidth          = 1280u;
constexpr uint32_t kFrameHeight         = 720u;
constexpr uint32_t kFrameBytes          = kFrameWidth * kFrameHeight * 2u; // 1,843,200 B YUY2
constexpr uint32_t kMaxPayloadBytes     = 65536u;                          // 64 KiB Bulk-IN packets
constexpr uint32_t kFrameInterval100    = 333333u;                         // 30 fps in 100 ns units
constexpr uint32_t kClockHz             = 48000000u;                       // 48 MHz UVC clock
constexpr uint32_t kHeaderBytes         = 12u;

// Number of 64 KiB Bulk-IN packets required per 1280x720 YUY2 frame:
// ceil(1,843,200 / (65536 - 12)) = ceil(1,843,200 / 65524) = 29 packets.
constexpr uint32_t kPacketsPerFrame     =
    (kFrameBytes + (kMaxPayloadBytes - kHeaderBytes) - 1u) / (kMaxPayloadBytes - kHeaderBytes);
static_assert(kPacketsPerFrame == 29u, "1280x720 YUY2 in 64 KiB Bulk-IN must be 29 packets/frame");

struct __attribute__((packed)) UsbSetupPacket {
    uint8_t  bmRequestType;
    uint8_t  bRequest;
    uint16_t wValue;
    uint16_t wIndex;
    uint16_t wLength;
};
static_assert(sizeof(UsbSetupPacket) == 8, "USB setup packet size");

struct __attribute__((packed)) UvcProbeCommit {
    uint16_t bmHint;
    uint8_t  bFormatIndex;
    uint8_t  bFrameIndex;
    uint32_t dwFrameInterval;
    uint16_t wKeyFrameRate;
    uint16_t wPFrameRate;
    uint16_t wCompQuality;
    uint16_t wCompWindowSize;
    uint16_t wDelay;
    uint32_t dwMaxVideoFrameSize;
    uint32_t dwMaxPayloadTransferSize;
    // UVC 1.1 optional extra 8 bytes (34 bytes total)
    uint32_t dwClockFrequency;
    uint8_t  bmFramingInfo;
    uint8_t  bPreferedVersion;
    uint8_t  bMinVersion;
    uint8_t  bMaxVersion;
};
static_assert(sizeof(UvcProbeCommit) == 34, "UVC 1.1 Probe/Commit struct size");

inline constexpr uint16_t productIdForPort(uint32_t portIdx) {
    if (portIdx == kPortRearUW)   return kUsbProductRearUW;
    if (portIdx == kPortRearMain) return kUsbProductRearMain;
    return kUsbProductFront;
}

// Determine which logical ports are physically backed by probed sensors (probedMask bit i = sensor i probed).
// Enumerates RearUW -> RearMain -> Front so Front attaches LAST (IOKit LIFO -> systemPreferredCamera).
inline uint32_t collectProbedPorts(uint32_t probedMask, uint32_t outPorts[kPortCount]) {
    uint32_t n = 0u;
    if ((probedMask & (1u << kBabylonCamSensorRearUW)) != 0u) {
        outPorts[n++] = kPortRearUW;
    }
    if ((probedMask & (1u << kBabylonCamSensorRearMain)) != 0u) {
        outPorts[n++] = kPortRearMain;
    }
    if ((probedMask & ((1u << kBabylonCamSensorFrontInner) | (1u << kBabylonCamSensorFrontOuter))) != 0u) {
        outPorts[n++] = kPortFront;
    }
    return n;
}

// Resolve logical UVC port + current fold state -> physical BabylonCamSensorId (or kBabylonCamSensorCount if unavailable).
inline uint32_t resolvePhysicalSensor(uint32_t portIdx, bool folded, uint32_t probedMask) {
    if (portIdx == kPortRearUW) {
        return (probedMask & (1u << kBabylonCamSensorRearUW)) ? kBabylonCamSensorRearUW : kBabylonCamSensorCount;
    }
    if (portIdx == kPortRearMain) {
        return (probedMask & (1u << kBabylonCamSensorRearMain)) ? kBabylonCamSensorRearMain : kBabylonCamSensorCount;
    }
    if (portIdx == kPortFront) {
        const uint32_t primary  = folded ? kBabylonCamSensorFrontOuter : kBabylonCamSensorFrontInner;
        const uint32_t fallback = folded ? kBabylonCamSensorFrontInner : kBabylonCamSensorFrontOuter;
        if ((probedMask & (1u << primary)) != 0u)  return primary;
        if ((probedMask & (1u << fallback)) != 0u) return fallback;
    }
    return kBabylonCamSensorCount;
}

// Standard USB 2.0 Device Descriptor template (idProduct patched per port).
static const uint8_t kDeviceDescTemplate[18] BUVC_PROTO_DC = {
    18,         // bLength
    0x01,       // bDescriptorType = DEVICE
    0x00, 0x02, // bcdUSB = 2.00
    0xEF,       // bDeviceClass = Misc (IAD)
    0x02,       // bDeviceSubClass = Common
    0x01,       // bDeviceProtocol = IAD
    64,         // bMaxPacketSize0
    0x17, 0x27, // idVendor = 0x2717 (Xiaomi)
    0x50, 0x85, // idProduct (patched per port: 0x8552 / 0x8551 / 0x8550)
    0x00, 0x01, // bcdDevice = 1.00
    1,          // iManufacturer
    2,          // iProduct
    3,          // iSerialNumber
    1,          // bNumConfigurations
};

static const uint8_t kDeviceQualDesc[10] BUVC_PROTO_DC = {
    10, 0x06, 0x00, 0x02, 0xEF, 0x02, 0x01, 64, 1, 0
};

// Complete UVC 1.1 Bulk-IN Configuration Descriptor (182 bytes exact):
//   Config(9) + IAD(8)
//   + VC Ifc0(9) + VC_HEADER(13) + VC_INPUT_TERM(18) + VC_PROC_UNIT(11) + VC_OUT_TERM(9)
//     + EP 0x82 Intr(7) + CS_EP Intr(5)
//   + VS Ifc1 alt0(9) + VS_INPUT_HDR(14) + VS_FMT_UNCOMP YUY2(27) + VS_FRAME 1280x720(30)
//     + VS_COLORFORMAT(6) + EP 0x81 Bulk(7)
//   VC CS total = 13 + 18 + 11 + 9 = 51 (0x33)
//   VS CS total = 14 + 27 + 30 + 6 = 77 (0x4D)
//   Total       = 17 + 72 + 93 = 182 (0x00B6)
static const uint8_t kConfigDesc[182] BUVC_PROTO_DC = {
    // Configuration Descriptor (9)
    9, 0x02, 182, 0,
    2,          // bNumInterfaces
    1,          // bConfigurationValue
    0,          // iConfiguration
    0x80,       // bmAttributes (bus powered)
    250,        // bMaxPower (500 mA)

    // Interface Association Descriptor (8)
    8, 0x0B,
    0,          // bFirstInterface
    2,          // bInterfaceCount
    0x0E,       // bFunctionClass = CC_VIDEO
    0x03,       // bFunctionSubClass = SC_VIDEO_INTERFACE_COLLECTION
    0x00,       // bFunctionProtocol
    2,          // iFunction

    // --- Interface 0: VideoControl (VC) ---
    9, 0x04, 0, 0, 1, 0x0E, 0x01, 0x00, 2,

    // CS_INTERFACE: VC_HEADER (13), wTotalLength = 51 (0x0033)
    13, 0x24, 0x01,
    0x10, 0x01,             // bcdUVC = 1.10
    51, 0x00,               // wTotalLength = 51
    0x00, 0x6C, 0xDC, 0x02, // dwClockFrequency = 48,000,000 Hz
    1,                      // bInCollection
    1,                      // baInterfaceNr(1) = 1

    // CS_INTERFACE: VC_INPUT_TERMINAL (Camera Terminal, 18)
    18, 0x24, 0x02,
    1,          // bTerminalID = 1
    0x01, 0x02, // wTerminalType = ITT_CAMERA (0x0201)
    0,          // bAssocTerminal
    0,          // iTerminal
    0x00, 0x00, // wObjectiveFocalLengthMin
    0x00, 0x00, // wObjectiveFocalLengthMax
    0x00, 0x00, // wOcularFocalLength
    3,          // bControlSize
    0x00, 0x00, 0x00,

    // CS_INTERFACE: VC_PROCESSING_UNIT (11)
    11, 0x24, 0x05,
    2,          // bUnitID = 2
    1,          // bSourceID = 1
    0x00, 0x00, // wMaxMultiplier
    2,          // bControlSize
    0x00, 0x00, // bmControls
    0,          // iProcessing

    // CS_INTERFACE: VC_OUTPUT_TERMINAL (9)
    9, 0x24, 0x03,
    3,          // bTerminalID = 3
    0x01, 0x01, // wTerminalType = TT_STREAMING (0x0101)
    0,          // bAssocTerminal
    2,          // bSourceID = 2
    0,          // iTerminal

    // Standard Interrupt Endpoint Descriptor EP 0x82 (7)
    7, 0x05, 0x82, 0x03, 16, 0x00, 8,

    // Class-Specific Interrupt Endpoint Descriptor (5)
    5, 0x25, 0x03, 16, 0x00,

    // --- Interface 1 alt 0: VideoStreaming (VS) Bulk-IN ---
    9, 0x04, 1, 0, 1, 0x0E, 0x02, 0x00, 0,

    // CS_INTERFACE: VS_INPUT_HEADER (14), wTotalLength = 77 (0x004D)
    14, 0x24, 0x01,
    1,          // bNumFormats = 1
    77, 0x00,   // wTotalLength = 77
    0x81,       // bEndpointAddress = 0x81 (Bulk-IN)
    0x00,       // bmInfo
    3,          // bTerminalLink = 3
    0x00,       // bStillCaptureMethod
    0x00,       // bTriggerSupport
    0x00,       // bTriggerUsage
    1,          // bControlSize
    0x00,       // bmaControls(1)

    // CS_INTERFACE: VS_FORMAT_UNCOMPRESSED YUY2 (27)
    27, 0x24, 0x04,
    1,          // bFormatIndex = 1
    1,          // bNumFrameDescriptors = 1
    // GUID YUY2: 32595559-0000-0010-8000-00AA00389B71
    0x59, 0x55, 0x59, 0x32, 0x00, 0x00, 0x10, 0x00,
    0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71,
    16,         // bBitsPerPixel = 16
    1,          // bDefaultFrameIndex = 1
    16, 9,      // bAspectRatioX, bAspectRatioY
    0x00,       // bmInterlaceFlags
    0x00,       // bCopyProtect

    // CS_INTERFACE: VS_FRAME_UNCOMPRESSED 1280x720 @ 30fps (30)
    30, 0x24, 0x05,
    1,                      // bFrameIndex = 1
    0x00,                   // bmCapabilities
    0x00, 0x05,             // wWidth = 1280 (0x0500)
    0xD0, 0x02,             // wHeight = 720 (0x02D0)
    0x00, 0x00, 0x5E, 0x1A, // dwMinBitRate = 442,368,000 bps
    0x00, 0x00, 0x5E, 0x1A, // dwMaxBitRate = 442,368,000 bps
    0x00, 0x20, 0x1C, 0x00, // dwMaxVideoFrameBufferSize = 1,843,200 (0x001C2000)
    0x15, 0x16, 0x05, 0x00, // dwDefaultFrameInterval = 333,333 (0x00051615)
    1,                      // bFrameIntervalType = 1 discrete interval
    0x15, 0x16, 0x05, 0x00, // dwFrameInterval(1) = 333,333

    // CS_INTERFACE: VS_COLORFORMAT (6) - matches BT.709 video-range coefficients in BabylonCamCore.h
    6, 0x24, 0x0D,
    1,          // bColorPrimaries = BT.709 / sRGB
    1,          // bTransferCharacteristics = BT.709
    1,          // bMatrixCoefficients = BT.709

    // Standard Bulk-IN Endpoint Descriptor EP 0x81 (7)
    7, 0x05, 0x81, 0x02, 0x00, 0x02, 0x00, // wMaxPacketSize = 512, Bulk
};

inline uint32_t buildDeviceDesc(uint32_t portIdx, uint8_t out[18]) {
    memcpy(out, kDeviceDescTemplate, sizeof(kDeviceDescTemplate));
    const uint16_t pid = productIdForPort(portIdx);
    out[10] = static_cast<uint8_t>(pid & 0xffu);
    out[11] = static_cast<uint8_t>(pid >> 8);
    return sizeof(kDeviceDescTemplate);
}

inline const char *productNameForPort(uint32_t portIdx) {
    static const char kProdUW[]   BUVC_PROTO_DC = "Xiaomi MIX Fold 3 Rear Ultrawide";
    static const char kProdMain[] BUVC_PROTO_DC = "Xiaomi MIX Fold 3 Rear Main 50MP";
    static const char kProdFrt[]  BUVC_PROTO_DC = "Xiaomi MIX Fold 3 Front";
    if (portIdx == kPortRearUW)   return kProdUW;
    if (portIdx == kPortRearMain) return kProdMain;
    return kProdFrt;
}

inline const char *serialForPort(uint32_t portIdx) {
    static const char kSerUW[]   BUVC_PROTO_DC = "BABYLON-OV13B10-REAR-UW";
    static const char kSerMain[] BUVC_PROTO_DC = "BABYLON-IMX800-REAR-MAIN";
    static const char kSerFrt[]  BUVC_PROTO_DC = "BABYLON-OV20B-FRONT-FOLD";
    if (portIdx == kPortRearUW)   return kSerUW;
    if (portIdx == kPortRearMain) return kSerMain;
    return kSerFrt;
}

inline uint32_t buildStringDesc(uint8_t idx, uint32_t portIdx, uint8_t *out, uint32_t cap) {
    if (idx == 0u) {
        if (cap < 4u) return 0u;
        out[0] = 4u; out[1] = 0x03u; out[2] = 0x09u; out[3] = 0x04u; // en-US
        return 4u;
    }
    static const char kMfrXiaomi[] BUVC_PROTO_DC = "Xiaomi";
    const char *s = nullptr;
    if (idx == 1u)      s = kMfrXiaomi;
    else if (idx == 2u) s = productNameForPort(portIdx);
    else if (idx == 3u) s = serialForPort(portIdx);
    else return 0u;

    const size_t len = strlen(s);
    uint32_t total = static_cast<uint32_t>(2u + len * 2u);
    if (total > 254u) total = 254u;
    if (total > cap) total = cap;
    if (total < 2u) return 0u;
    out[0] = static_cast<uint8_t>(2u + len * 2u);
    out[1] = 0x03u;
    for (size_t i = 0u; i < len && (2u + i * 2u + 1u) < total; ++i) {
        out[2u + i * 2u]     = static_cast<uint8_t>(s[i]);
        out[2u + i * 2u + 1u] = 0u;
    }
    return total;
}

inline UvcProbeCommit defaultProbeCommit() {
    UvcProbeCommit p{};
    p.bmHint = 1u;
    p.bFormatIndex = 1u;
    p.bFrameIndex = 1u;
    p.dwFrameInterval = kFrameInterval100;
    p.wDelay = 33u;
    p.dwMaxVideoFrameSize = kFrameBytes;
    p.dwMaxPayloadTransferSize = kMaxPayloadBytes;
    p.dwClockFrequency = kClockHz;
    p.bmFramingInfo = 0x03u; // FID + EOF
    p.bPreferedVersion = 1u;
    p.bMinVersion = 1u;
    p.bMaxVersion = 1u;
    return p;
}

inline uint32_t computeChunkSize(uint32_t frameOff, uint32_t reqLen, bool *isEof) {
    const uint32_t maxChunk = (reqLen > kHeaderBytes) ? (reqLen - kHeaderBytes) : 0u;
    const uint32_t rem = (frameOff < kFrameBytes) ? (kFrameBytes - frameOff) : 0u;
    const uint32_t payload = (rem < maxChunk) ? rem : maxChunk;
    if (isEof) *isEof = (frameOff + payload >= kFrameBytes);
    return payload;
}

inline void buildPayloadHeader(uint8_t hdr[12], uint8_t fid, bool isEof, uint32_t framePts, uint16_t sof) {
    hdr[0] = static_cast<uint8_t>(kHeaderBytes);
    hdr[1] = static_cast<uint8_t>((fid & 1u) | 0x80u | 0x04u | 0x08u | (isEof ? 0x02u : 0x00u));
    memcpy(hdr + 2, &framePts, 4);
    memcpy(hdr + 6, &framePts, 4);
    memcpy(hdr + 10, &sof, 2);
}

} // namespace babylon_uvc
