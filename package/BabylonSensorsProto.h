// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi MIX Fold 3 (babylon, SM8550): Zero-kernel-dependency ADSP SSC Sensors,
// FastRPC reverse-tunnel, QMI SNS_CLIENT_SVC (0x190) Nanopb codec, OPDSNSR1 RO
// registry archive reader, 4-way Auto-Rotation debounce, and Foldable Hinge-Angle
// hysteresis state machine.
//
// Shared verbatim between kernel driver (`package/BabylonSensors.cpp`) and Mac host
// ASan+UBSan unit tests (`tests/babylon_orient_host_test.cpp`). Pure integer (zero FPU).
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef KERNEL
#define SNS_PROTO_DC __attribute__((section("__DATA_CONST,__const")))
#else
#define SNS_PROTO_DC
#endif

#ifdef __cplusplus
namespace babylon_sensors {

// ---------------------------------------------------------------------------
// 1. SM8550 ADSP FastRPC & SMMU Constants (`sm8550.dtsi` compute-cb@3)
// ---------------------------------------------------------------------------
// SM8550 `fastrpc { qcom,glink-channels = "fastrpcglink-apps-dsp"; compute-cb@3 }`:
//   iommus = <&apps_smmu 0x1003 0x80>, <&apps_smmu 0x1063 0x0>;
// Expanding mask 0x80 yields three unmasked SIDs routed to the shared SMMU bypass
// bank (avoiding SM8550 Gunyah hypervisor Stage-1 reset on ADSP streams).
static constexpr uint16_t kSm8550FastRpcSids[3]    = { 0x1003u, 0x1083u, 0x1063u };
// Secondary babylon.dtb compute-cb12 (`shared-cb = <0x08>`): SID=5 fallback.
static constexpr uint16_t kSm8550FastRpcAltSids[3] = { 0x1005u, 0x1085u, 0x1065u };
static constexpr uint32_t kFrpcPdSensors           = 2u;
static constexpr uint32_t kFrpcSessionSid          = 3u;
static constexpr uint32_t kFrpcAltSessionSid       = 5u;
// SM8550 (Kalama) uses Linux default_soc_data.sid_pos = 32 (dsp = pa | (sid << 32)),
// unlike SM8845P/Kaanapali which shifted SID to bit 56.
static constexpr uint32_t kFrpcSidPos           = 32u;
static constexpr uint32_t kFrpcHandleInit       = 1u;
static constexpr uint32_t kFrpcHandleListener   = 3u;
static constexpr uint32_t kFrpcRmidAttach       = 0u;
static constexpr uint32_t kFrpcRmidRelease      = 1u;
static constexpr uint32_t kFrpcRmidAttachSns    = 8u;
static constexpr uint32_t kFrpcReadMax          = 32768u;
static constexpr uint32_t kAeeSuccess           = 0u;
static constexpr uint32_t kAeeEFailed           = 1u;
static constexpr uint32_t kAeeEBadParm          = 14u;
static constexpr uint32_t kAeeEUnsupported      = 20u;

// ---------------------------------------------------------------------------
// 2. Little-Endian Helpers
// ---------------------------------------------------------------------------
static inline uint16_t rdLe16(const uint8_t *p) {
    return static_cast<uint16_t>(static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8));
}

static inline uint32_t rdLe32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

static inline uint64_t rdLe64(const uint8_t *p) {
    return static_cast<uint64_t>(rdLe32(p)) | (static_cast<uint64_t>(rdLe32(p + 4)) << 32);
}

static inline void wrLe16(uint8_t *p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v & 0xffu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xffu);
}

static inline void wrLe32(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xffu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xffu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xffu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xffu);
}

static inline void wrLe64(uint8_t *p, uint64_t v) {
    wrLe32(p, static_cast<uint32_t>(v & 0xffffffffu));
    wrLe32(p + 4, static_cast<uint32_t>(v >> 32));
}

// ---------------------------------------------------------------------------
// 3. Flat Read-Only Sensor Registry Archive (`OPDSNSR1`) & Xiaomi Path Mapper
// ---------------------------------------------------------------------------
static constexpr uint32_t kRegHeaderSize = 16u;
static constexpr uint32_t kRegEntrySize  = 104u; // 96B path + 4B off + 4B size
static constexpr uint32_t kRegPathCap    = 96u;

static inline int cstrCmp(const char *a, const char *b) {
    while (*a && (*a == *b)) { ++a; ++b; }
    return static_cast<int>(static_cast<uint8_t>(*a)) - static_cast<int>(static_cast<uint8_t>(*b));
}

static inline size_t cstrLen(const char *s) {
    size_t n = 0;
    while (s && s[n]) ++n;
    return n;
}

static inline bool cstrStartsWith(const char *s, const char *prefix) {
    if (!s || !prefix) return false;
    while (*prefix) {
        if (*s++ != *prefix++) return false;
    }
    return true;
}

static inline bool cstrEq(const char *a, const char *b) {
    return a && b && cstrCmp(a, b) == 0;
}

static inline bool cstrJoin(char *dst, size_t cap, const char *a, const char *b) {
    size_t la = cstrLen(a), lb = cstrLen(b);
    if (la + lb + 1u > cap) return false;
    if (la) memcpy(dst, a, la);
    if (lb) memcpy(dst + la, b, lb);
    dst[la + lb] = '\0';
    return true;
}

static inline bool mapDspPathToVirtual(const char *env, const char *dspPath,
                                       char *outVpath, size_t outCap, bool *outIsDir) {
    if (outIsDir) *outIsDir = false;
    if (!dspPath || dspPath[0] == '\0' || !outVpath || outCap < 4u) return false;

    for (const char *c = dspPath; *c; ++c) {
        if (c[0] == '.' && c[1] == '.') return false;
    }

    char norm[224];
    size_t len = cstrLen(dspPath);
    if (len >= sizeof(norm)) return false;
    memcpy(norm, dspPath, len + 1u);
    while (len > 1u && norm[len - 1u] == '/') {
        norm[--len] = '\0';
    }

    static const char kDirs[][48] SNS_PROTO_DC = {
        "/vendor/etc/sensors",
        "/vendor/etc/sensors/config",
        "/mnt/vendor/persist/sensors",
        "/mnt/vendor/persist/sensors/registry",
        "/mnt/vendor/persist/sensors/registry/registry",
        "/persist/sensors",
        "/persist/sensors/registry",
        "/persist/sensors/registry/registry",
        "/odm/etc/sensors",
        "/odm/etc/sensors/config",
        "/odm/etc/sensor",
        "/odm/etc/sensor/config",
        "/sys/devices/soc0",
    };
    for (size_t i = 0; i < sizeof(kDirs) / sizeof(kDirs[0]); ++i) {
        if (cstrEq(norm, kDirs[i])) {
            if (outIsDir) *outIsDir = true;
            return cstrJoin(outVpath, outCap, "dir:", norm);
        }
    }

    static const char kRegCfg1[] SNS_PROTO_DC = "/vendor/etc/sensors/sns_reg_config";
    static const char kRegCfg2[] SNS_PROTO_DC = "/vendor/etc/sensors/sns_reg.conf";
    static const char kRegVirt[] SNS_PROTO_DC = "sensors/sns_reg.conf";
    if (cstrEq(norm, kRegCfg1) || cstrEq(norm, kRegCfg2)) {
        return cstrJoin(outVpath, outCap, kRegVirt, "");
    }

    if (norm[0] != '/') {
        static const char kEnvAdsp[] SNS_PROTO_DC = "ADSP_LIBRARY_PATH";
        static const char kDspPfx[]  SNS_PROTO_DC = "dsp/adsp/";
        if (env && cstrEq(env, kEnvAdsp)) {
            return cstrJoin(outVpath, outCap, kDspPfx, norm);
        }
        return false;
    }

    static const struct {
        char dspPrefix[48];
        char virtPrefix[24];
    } kMap[] SNS_PROTO_DC = {
        { "/mnt/vendor/persist/sensors/registry/registry/", "sensors/registry/"   },
        { "/persist/sensors/registry/registry/",            "sensors/registry/"   },
        { "/mnt/vendor/persist/sensors/registry/",          "sensors/regroot/"    },
        { "/persist/sensors/registry/",                     "sensors/regroot/"    },
        { "/mnt/vendor/persist/sensors/",                   "sensors/persist/"    },
        { "/persist/sensors/",                              "sensors/persist/"    },
        { "/vendor/etc/sensors/config/",                    "sensors/config/"     },
        { "/vendor/etc/sensors/",                           "sensors/vendor/"     },
        { "/sys/devices/soc0/",                             "socinfo/"            },
        { "/odm/etc/sensors/config/",                       "odm/sensors/config/" },
        { "/odm/etc/sensors/",                              "odm/sensors/"        },
        { "/odm/etc/sensor/config/",                        "odm/config/"         },
        { "/odm/etc/sensor/",                               "odm/sensor/"         },
    };
    for (size_t i = 0; i < sizeof(kMap) / sizeof(kMap[0]); ++i) {
        if (cstrStartsWith(norm, kMap[i].dspPrefix)) {
            const char *tail = norm + cstrLen(kMap[i].dspPrefix);
            if (*tail == '\0') return false;
            return cstrJoin(outVpath, outCap, kMap[i].virtPrefix, tail);
        }
    }
    return false;
}

static inline bool mapDspDirToVirtualPrefix(const char *dspPath,
                                            char *outPrefix, size_t outCap) {
    if (!dspPath || dspPath[0] == '\0' || !outPrefix || outCap < 4u) return false;
    for (const char *c = dspPath; *c; ++c) {
        if (c[0] == '.' && c[1] == '.') return false;
    }

    char norm[224];
    size_t len = cstrLen(dspPath);
    if (len >= sizeof(norm)) return false;
    memcpy(norm, dspPath, len + 1u);
    while (len > 1u && norm[len - 1u] == '/') {
        norm[--len] = '\0';
    }

    static const struct {
        char dspDir[48];
        char virtPrefix[24];
    } kDirMap[] SNS_PROTO_DC = {
        { "/mnt/vendor/persist/sensors/registry/registry", "sensors/registry/"   },
        { "/persist/sensors/registry/registry",            "sensors/registry/"   },
        { "/mnt/vendor/persist/sensors/registry",          "sensors/regroot/"    },
        { "/persist/sensors/registry",                     "sensors/regroot/"    },
        { "/mnt/vendor/persist/sensors",                   "sensors/persist/"    },
        { "/persist/sensors",                              "sensors/persist/"    },
        { "/vendor/etc/sensors/config",                    "sensors/config/"     },
        { "/vendor/etc/sensors",                           "sensors/vendor/"     },
        { "/sys/devices/soc0",                             "socinfo/"            },
        { "/odm/etc/sensors/config",                       "odm/sensors/config/" },
        { "/odm/etc/sensors",                              "odm/sensors/"        },
        { "/odm/etc/sensor/config",                        "odm/config/"         },
        { "/odm/etc/sensor",                               "odm/sensor/"         },
    };
    for (size_t i = 0; i < sizeof(kDirMap) / sizeof(kDirMap[0]); ++i) {
        if (cstrEq(norm, kDirMap[i].dspDir)) {
            return cstrJoin(outPrefix, outCap, kDirMap[i].virtPrefix, "");
        }
    }
    return false;
}

static inline bool lookupSensorRegFile(const uint8_t *blob, uint64_t blobSize,
                                       const char *vpath,
                                       const uint8_t **outData, uint32_t *outSize) {
    if (outData) *outData = nullptr;
    if (outSize) *outSize = 0u;
    if (!blob || blobSize < kRegHeaderSize || !vpath || vpath[0] == '\0') return false;
    if (memcmp(blob, "OPDSNSR1", 8) != 0) return false;

    const uint32_t count = rdLe32(blob + 8u);
    const uint32_t total = rdLe32(blob + 12u);
    if (total > blobSize || count == 0u || count > 4096u) return false;
    const uint64_t tableEnd = static_cast<uint64_t>(kRegHeaderSize) +
                              static_cast<uint64_t>(count) * kRegEntrySize;
    if (tableEnd > total) return false;

    uint32_t lo = 0u, hi = count;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        const uint8_t *ent = blob + kRegHeaderSize + static_cast<uint64_t>(mid) * kRegEntrySize;
        char name[kRegPathCap];
        memcpy(name, ent, kRegPathCap);
        name[kRegPathCap - 1u] = '\0';
        int cmp = cstrCmp(vpath, name);
        if (cmp == 0) {
            uint32_t off = rdLe32(ent + 96u);
            uint32_t sz  = rdLe32(ent + 100u);
            if (static_cast<uint64_t>(off) + static_cast<uint64_t>(sz) > total) return false;
            if (outData) *outData = blob + off;
            if (outSize) *outSize = sz;
            return true;
        }
        if (cmp < 0) hi = mid;
        else lo = mid + 1u;
    }
    return false;
}

static inline bool iterSensorRegDir(const uint8_t *blob, uint64_t blobSize,
                                    const char *vprefix, uint32_t *cursorIdx,
                                    char *outName, size_t outCap, uint32_t *outIno) {
    if (outName && outCap > 0u) outName[0] = '\0';
    if (outIno) *outIno = 0u;
    if (!blob || blobSize < kRegHeaderSize || !vprefix || vprefix[0] == '\0' ||
        !cursorIdx || !outName || outCap < 2u) {
        return false;
    }
    if (memcmp(blob, "OPDSNSR1", 8) != 0) return false;

    const uint32_t count = rdLe32(blob + 8u);
    const uint32_t total = rdLe32(blob + 12u);
    if (total > blobSize || count == 0u || count > 4096u) return false;
    const uint64_t tableEnd = static_cast<uint64_t>(kRegHeaderSize) +
                              static_cast<uint64_t>(count) * kRegEntrySize;
    if (tableEnd > total) return false;

    const size_t plen = cstrLen(vprefix);
    uint32_t i = *cursorIdx;
    while (i < count) {
        const uint8_t *ent = blob + kRegHeaderSize + static_cast<uint64_t>(i) * kRegEntrySize;
        char name[kRegPathCap];
        memcpy(name, ent, kRegPathCap);
        name[kRegPathCap - 1u] = '\0';
        ++i;
        if (!cstrStartsWith(name, vprefix)) continue;
        const char *tail = name + plen;
        if (*tail == '\0') continue;
        bool hasSlash = false;
        for (const char *c = tail; *c; ++c) {
            if (*c == '/') { hasSlash = true; break; }
        }
        if (hasSlash) continue;
        size_t tlen = cstrLen(tail);
        if (tlen >= outCap) tlen = outCap - 1u;
        memcpy(outName, tail, tlen);
        outName[tlen] = '\0';
        if (outIno) *outIno = i;
        *cursorIdx = i;
        return true;
    }
    *cursorIdx = count;
    return false;
}

static inline void appendFrpcTraceToken(char *buf, size_t cap, uint32_t *lenInOut,
                                        char tag, const char *detail) {
    if (!buf || cap < 8u || !lenInOut || !detail) return;
    uint32_t pos = *lenInOut;
    if (pos + 4u >= cap) return;

    const char *shortPref = "";
    const char *body = detail;
    static const struct {
        const char *from;
        const char *to;
    } kAbbr[] = {
        { "/mnt/vendor/persist/sensors/registry/registry/", "R/" },
        { "/mnt/vendor/persist/sensors/registry/",          "r/" },
        { "/mnt/vendor/persist/sensors/",                   "P/" },
        { "/persist/sensors/registry/registry/",            "R/" },
        { "/persist/sensors/registry/",                     "r/" },
        { "/persist/sensors/",                              "P/" },
        { "/vendor/etc/sensors/config/",                    "Vc/" },
        { "/vendor/etc/sensors/",                           "V/" },
        { "/odm/etc/sensors/config/",                       "Oc/" },
        { "/odm/etc/sensors/",                              "O/" },
        { "/sys/devices/soc0/",                             "S/" },
        { "sensors/registry/",                              "R/" },
        { "sensors/regroot/",                               "r/" },
        { "sensors/persist/",                               "P/" },
        { "sensors/config/",                                "Vc/" },
        { "odm/sensors/config/",                            "Oc/" },
        { "socinfo/",                                       "S/" },
    };
    for (size_t i = 0; i < sizeof(kAbbr) / sizeof(kAbbr[0]); ++i) {
        if (cstrStartsWith(detail, kAbbr[i].from)) {
            shortPref = kAbbr[i].to;
            body = detail + cstrLen(kAbbr[i].from);
            break;
        }
    }

    const size_t spLen = cstrLen(shortPref);
    size_t bLen = cstrLen(body);
    if (bLen > 28u) {
        body += (bLen - 28u);
        bLen = 28u;
    }
    const size_t need = (pos > 0u ? 1u : 0u) + 2u + spLen + bLen;
    if (pos + need + 1u > cap) return;

    if (pos > 0u) buf[pos++] = ' ';
    buf[pos++] = tag;
    buf[pos++] = ':';
    if (spLen) { memcpy(buf + pos, shortPref, spLen); pos += static_cast<uint32_t>(spLen); }
    if (bLen)  { memcpy(buf + pos, body, bLen);       pos += static_cast<uint32_t>(bLen); }
    buf[pos] = '\0';
    *lenInOut = pos;
}

// ---------------------------------------------------------------------------
// 4. FastRPC Reverse-Tunnel Buffer Marshalling (`frpcEnc` / `frpcDec`)
// ---------------------------------------------------------------------------
static inline uint32_t frpcEnc(uint8_t *out, uint32_t cap,
                               const void *const *ptrs, const uint32_t *sizes,
                               uint32_t n) {
    uint32_t at = 0u;
    for (uint32_t i = 0u; i < n; ++i) {
        if (at + 4u > cap) return 0u;
        wrLe32(out + at, sizes[i]);
        at += 4u;
        if (sizes[i] != 0u) {
            uint32_t aligned = (at + 7u) & ~7u;
            if (aligned + sizes[i] > cap) return 0u;
            while (at < aligned) out[at++] = 0u;
            if (ptrs[i]) memcpy(out + at, ptrs[i], sizes[i]);
            else memset(out + at, 0, sizes[i]);
            at += sizes[i];
        }
    }
    return at;
}

static inline uint32_t frpcDec(const uint8_t *buf, uint32_t len, uint32_t want,
                               const uint8_t **outPtrs, uint32_t *outSizes) {
    uint32_t at = 0u, n = 0u;
    while (n < want && n < 8u && at + 4u <= len) {
        uint32_t sz = rdLe32(buf + at);
        at += 4u;
        if (sz != 0u) {
            at = (at + 7u) & ~7u;
            if (at + sz > len) break;
        }
        outSizes[n] = sz;
        outPtrs[n]  = buf + at;
        at += sz;
        ++n;
    }
    return n;
}

// ---------------------------------------------------------------------------
// 5. QRTR v1 RESUME_TX & QMI SNS_CLIENT_SVC (0x190 = 400)
// ---------------------------------------------------------------------------
static constexpr uint32_t kQrtrVer1        = 1u;
static constexpr uint32_t kQrtrTypeResume  = 7u;
static constexpr uint32_t kQrtrNodeLocal   = 1u;
static constexpr uint32_t kQrtrHdrSize     = 32u;

static constexpr uint32_t kQmiSvcSnsClient = 0x190u; // 400
static constexpr uint32_t kSnsClientPort   = 0x4201u;

static constexpr uint8_t  kQmiFlagReq      = 0u;
static constexpr uint8_t  kQmiFlagResp     = 2u;
static constexpr uint8_t  kQmiFlagInd      = 4u;

static constexpr uint16_t kSnsMsgControl   = 0x0020u;
static constexpr uint16_t kSnsMsgIndSmall  = 0x0021u;
static constexpr uint16_t kSnsMsgIndLarge  = 0x0022u;

static constexpr uint64_t kSnsSuidLookupUid    = 0xababababababababULL;
static constexpr uint32_t kSnsReqDisable       = 10u;
static constexpr uint32_t kSnsReqSuid          = 512u;
static constexpr uint32_t kSnsReqStream        = 513u;
static constexpr uint32_t kSnsReqOnChange      = 514u;
static constexpr uint32_t kSnsEventConfig      = 768u;
static constexpr uint32_t kSnsEventHall        = 770u; // SNS_HALL_MSGID_SNS_HALL_EVENT
static constexpr uint32_t kSnsEventDevOrient   = 776u; // SNS_DEVICE_ORIENT_MSGID_SNS_DEVICE_ORIENT_EVENT
static constexpr uint32_t kSnsEventMeasurement = 1025u;

// Build Qualcomm-compliant QRTR RESUME_TX flow-control packet:
// Payload MUST carry (localNode, dstPort) so the remote ADSP resumes the
// flow-control window for our local destination port.
static inline uint32_t buildQrtrResumeTx(uint32_t localNode, uint32_t remoteNode,
                                         uint32_t remotePort, uint32_t localPort,
                                         uint8_t out[52]) {
    wrLe32(out + 0,  kQrtrVer1);
    wrLe32(out + 4,  kQrtrTypeResume);
    wrLe32(out + 8,  localNode);
    wrLe32(out + 12, localPort);
    wrLe32(out + 16, 0u);
    wrLe32(out + 20, 20u);
    wrLe32(out + 24, remoteNode);
    wrLe32(out + 28, remotePort);
    wrLe32(out + 32, kQrtrTypeResume);
    wrLe32(out + 36, localNode);
    wrLe32(out + 40, localPort);
    wrLe32(out + 44, 0u);
    wrLe32(out + 48, 0u);
    return 52u;
}

// ---------------------------------------------------------------------------
// 6. Nanopb Protobuf + IEEE-754 Pure-Integer Helpers (Zero FPU for Kernel!)
// ---------------------------------------------------------------------------
static inline uint8_t *pbPutVarint(uint8_t *o, uint8_t *end, uint64_t v) {
    do {
        if (o >= end) return nullptr;
        *o++ = static_cast<uint8_t>((v & 0x7fu) | (v > 0x7fu ? 0x80u : 0u));
        v >>= 7;
    } while (v != 0u);
    return o;
}

static inline uint8_t *pbPutFixed(uint8_t *o, uint8_t *end, uint64_t v, uint32_t n) {
    if (o + n > end) return nullptr;
    for (uint32_t i = 0u; i < n; ++i) {
        *o++ = static_cast<uint8_t>((v >> (8u * i)) & 0xffu);
    }
    return o;
}

static inline const uint8_t *pbNextField(const uint8_t *p, const uint8_t *end,
                                         uint32_t *field, uint32_t *wire,
                                         uint64_t *val, const uint8_t **bytes,
                                         uint32_t *blen) {
    if (!p || p >= end) return nullptr;
    uint64_t key = 0u;
    unsigned shift = 0u;
    while (p < end && shift < 64u) {
        uint8_t b = *p++;
        key |= static_cast<uint64_t>(b & 0x7fu) << shift;
        shift += 7u;
        if (!(b & 0x80u)) break;
    }
    *field = static_cast<uint32_t>(key >> 3);
    *wire  = static_cast<uint32_t>(key & 7u);
    *val   = 0u;
    *bytes = nullptr;
    *blen  = 0u;

    if (*wire == 0u || *wire == 2u) {
        uint64_t x = 0u;
        shift = 0u;
        while (p < end && shift < 64u) {
            uint8_t b = *p++;
            x |= static_cast<uint64_t>(b & 0x7fu) << shift;
            shift += 7u;
            if (!(b & 0x80u)) break;
        }
        if (*wire == 0u) {
            *val = x;
            return p;
        }
        if (x > static_cast<uint64_t>(end - p)) return nullptr;
        *bytes = p;
        *blen  = static_cast<uint32_t>(x);
        return p + x;
    }
    if (*wire == 1u || *wire == 5u) {
        uint32_t n = (*wire == 1u) ? 8u : 4u;
        if (static_cast<uint64_t>(end - p) < n) return nullptr;
        uint64_t x = 0u;
        for (uint32_t i = 0u; i < n; ++i) {
            x |= static_cast<uint64_t>(p[i]) << (8u * i);
        }
        *val = x;
        return p + n;
    }
    return nullptr;
}

static inline uint32_t floatBitsFromUint(uint32_t n) {
    if (n == 0u) return 0u;
    int top = 31;
    while (top > 0 && !(n & (1u << top))) --top;
    uint32_t mant = (top > 23) ? (n >> (top - 23)) : (n << (23 - top));
    return (static_cast<uint32_t>(top + 127) << 23) | (mant & 0x7fffffu);
}

static inline int32_t floatBitsToMilli(uint32_t bits) {
    uint32_t expRaw = (bits >> 23) & 0xffu;
    int32_t sign = (bits >> 31) ? -1 : 1;
    if (expRaw == 0u || expRaw == 0xffu) return 0; // Zero / subnormal / NaN / Inf -> safe 0
    int exp = static_cast<int>(expRaw) - 127;
    if (exp < -20) return 0;
    if (exp > 20) return sign * 2000000000;
    uint64_t m = (static_cast<uint64_t>(bits & 0x7fffffu) | 0x800000ULL) * 1000ULL;
    m = (exp >= 23) ? (m << (exp - 23)) : (m >> (23 - exp));
    if (m > 2000000000ULL) m = 2000000000ULL;
    return sign * static_cast<int32_t>(m);
}

static inline bool floatBitsIsFinite(uint32_t bits) {
    return ((bits >> 23) & 0xffu) != 0xffu;
}

// ---------------------------------------------------------------------------
// 7. SNS_CLIENT_SVC (0x190) QMI Request Encoder & Indication Decoder
// ---------------------------------------------------------------------------
static inline uint32_t buildSnsQmiRequest(uint16_t txn, uint64_t suidLow, uint64_t suidHigh,
                                          uint32_t msgId, const uint8_t *msg, uint32_t msgLen,
                                          uint8_t *out, uint32_t cap) {
    if (!out || msgLen > 80u) return 0u;
    uint8_t pb[140];
    uint8_t *o = pb, *pbEnd = pb + sizeof(pb);

    // f1: suid { f1 fixed64 low, f2 fixed64 high }
    *o++ = 0x0au; *o++ = 18u;
    *o++ = 0x09u; o = pbPutFixed(o, pbEnd, suidLow, 8u);
    if (!o) return 0u;
    *o++ = 0x11u; o = pbPutFixed(o, pbEnd, suidHigh, 8u);
    if (!o) return 0u;
    // f2: msg_id (fixed32)
    *o++ = 0x15u; o = pbPutFixed(o, pbEnd, msgId, 4u);
    if (!o) return 0u;
    // f3: susp_config { f1 client_proc=1(APPS), f2 delivery_type=0(WAKEUP) }
    *o++ = 0x1au; *o++ = 4u; *o++ = 0x08u; *o++ = 1u; *o++ = 0x10u; *o++ = 0u;
    // f4: request { f2 payload }
    *o++ = 0x22u;
    if (msgLen != 0u && msg) {
        uint8_t lenBytes = (msgLen < 128u) ? 1u : 2u;
        o = pbPutVarint(o, pbEnd, 1u + lenBytes + msgLen);
        if (!o || o >= pbEnd) return 0u;
        *o++ = 0x12u;
        o = pbPutVarint(o, pbEnd, msgLen);
        if (!o || o + msgLen > pbEnd) return 0u;
        memcpy(o, msg, msgLen);
        o += msgLen;
    } else {
        if (o >= pbEnd) return 0u;
        *o++ = 0u;
    }

    uint32_t pbLen = static_cast<uint32_t>(o - pb);
    uint32_t qmiBody = (3u + 2u + pbLen) + (3u + 1u);
    if (7u + qmiBody > cap) return 0u;

    uint8_t *q = out;
    *q++ = kQmiFlagReq;
    wrLe16(q, txn);                        q += 2u;
    wrLe16(q, kSnsMsgControl);             q += 2u;
    wrLe16(q, static_cast<uint16_t>(qmiBody)); q += 2u;
    // TLV 0x01: payload = { u16 pbLen, pb[pbLen] }
    *q++ = 0x01u;
    wrLe16(q, static_cast<uint16_t>(2u + pbLen)); q += 2u;
    wrLe16(q, static_cast<uint16_t>(pbLen));      q += 2u;
    memcpy(q, pb, pbLen);                         q += pbLen;
    // TLV 0x10: report_type = 1 (LARGE)
    *q++ = 0x10u;
    wrLe16(q, 1u); q += 2u;
    *q++ = 1u;
    return static_cast<uint32_t>(q - out);
}

static inline uint32_t buildSnsSuidQuery(uint16_t txn, const char *dataType,
                                         uint8_t *out, uint32_t cap, bool defaultOnly = true) {
    uint32_t n = static_cast<uint32_t>(cstrLen(dataType));
    if (n == 0u || n > 48u) return 0u;
    uint8_t m[64];
    uint32_t at = 0u;
    m[at++] = 0x0au; m[at++] = static_cast<uint8_t>(n);
    memcpy(m + at, dataType, n); at += n;
    m[at++] = 0x10u; m[at++] = 0u; // register_updates = false
    m[at++] = 0x18u; m[at++] = defaultOnly ? 1u : 0u;
    return buildSnsQmiRequest(txn, kSnsSuidLookupUid, kSnsSuidLookupUid,
                              kSnsReqSuid, m, at, out, cap);
}

static inline uint32_t buildSnsStreamReq(uint16_t txn, uint64_t low, uint64_t high,
                                         uint32_t hz, uint8_t *out, uint32_t cap) {
    uint8_t m[8];
    m[0] = 0x0du;
    wrLe32(m + 1, floatBitsFromUint(hz ? hz : 10u));
    return buildSnsQmiRequest(txn, low, high, kSnsReqStream, m, 5u, out, cap);
}

static inline uint32_t buildSnsOnChangeReq(uint16_t txn, uint64_t low, uint64_t high,
                                           uint8_t *out, uint32_t cap) {
    return buildSnsQmiRequest(txn, low, high, kSnsReqOnChange, nullptr, 0u, out, cap);
}

static inline uint32_t buildSnsDisableReq(uint16_t txn, uint64_t low, uint64_t high,
                                          uint8_t *out, uint32_t cap) {
    return buildSnsQmiRequest(txn, low, high, kSnsReqDisable, nullptr, 0u, out, cap);
}

struct SnsParsedSuid {
    char     dataType[32];
    uint64_t low;
    uint64_t high;
    uint64_t low2;   // Secondary SUID (e.g. dual IMU on foldables when defaultOnly=false)
    uint64_t high2;
    uint32_t count;
};

struct SnsParsedMeas {
    int32_t  milli[6];
    uint8_t  finiteMask; // bit i = 1 iff raw IEEE-754 float i was finite
    uint32_t count;
    uint32_t accuracy;
};

struct SnsIndEvent {
    uint32_t      msgId;
    uint64_t      ts;
    bool          isSuid;
    bool          isMeas;
    bool          isHall;
    bool          isDevOrient;
    uint32_t      hallEventType;  // SNS_HALL_EVENT_TYPE_FAR=0, NEAR=1
    int32_t       devOrientState; // SNS_DEVICE_ORIENT_EVENT_TYPE: 0..3, or -1 unknown
    uint8_t       rawHead[8];
    uint8_t       rawLen;
    SnsParsedSuid suid;
    SnsParsedMeas meas;
};

static inline void parseSnsSuidEventPayload(const uint8_t *p, uint32_t len, SnsParsedSuid &out) {
    memset(&out, 0, sizeof(out));
    const uint8_t *end = p + len;
    uint32_t f = 0, w = 0, bl = 0;
    uint64_t v = 0;
    const uint8_t *b = nullptr;
    while ((p = pbNextField(p, end, &f, &w, &v, &b, &bl)) != nullptr) {
        if (f == 1u && w == 2u && b) {
            uint32_t n = (bl < sizeof(out.dataType) - 1u) ? bl : static_cast<uint32_t>(sizeof(out.dataType) - 1u);
            memcpy(out.dataType, b, n);
            out.dataType[n] = '\0';
        } else if (f == 2u && w == 2u && b) {
            const uint8_t *sp = b, *send = b + bl;
            uint32_t sf = 0, sw = 0, sbl = 0;
            uint64_t sv = 0, lo = 0, hi = 0;
            const uint8_t *sb = nullptr;
            while ((sp = pbNextField(sp, send, &sf, &sw, &sv, &sb, &sbl)) != nullptr) {
                if (sf == 1u && sw == 1u) lo = sv;
                else if (sf == 2u && sw == 1u) hi = sv;
            }
            if (lo != 0u || hi != 0u) {
                if (out.count == 0u) {
                    out.low = lo;
                    out.high = hi;
                } else if (out.count == 1u) {
                    out.low2 = lo;
                    out.high2 = hi;
                }
                out.count++;
            }
        }
    }
}

static inline void parseSnsMeasPayload(const uint8_t *p, uint32_t len, SnsParsedMeas &out) {
    memset(&out, 0, sizeof(out));
    const uint8_t *end = p + len;
    uint32_t f = 0, w = 0, bl = 0;
    uint64_t v = 0;
    const uint8_t *b = nullptr;
    while ((p = pbNextField(p, end, &f, &w, &v, &b, &bl)) != nullptr) {
        if (f == 1u && w == 5u) {
            if (out.count < 6u) {
                uint32_t bits = static_cast<uint32_t>(v);
                if (floatBitsIsFinite(bits)) out.finiteMask |= static_cast<uint8_t>(1u << out.count);
                out.milli[out.count++] = floatBitsToMilli(bits);
            }
        } else if (f == 1u && w == 2u && b) {
            for (uint32_t off = 0u; off + 4u <= bl && out.count < 6u; off += 4u) {
                uint32_t bits = rdLe32(b + off);
                if (floatBitsIsFinite(bits)) out.finiteMask |= static_cast<uint8_t>(1u << out.count);
                out.milli[out.count++] = floatBitsToMilli(bits);
            }
        } else if (f == 2u && w == 0u) {
            out.accuracy = static_cast<uint32_t>(v);
        }
    }
}

static inline uint32_t parseSnsQmiIndication(const uint8_t *qmi, uint32_t len,
                                             uint64_t *outSuidLow, uint64_t *outSuidHigh,
                                             SnsIndEvent *outEvents, uint32_t maxEvents) {
    if (outSuidLow)  *outSuidLow  = 0u;
    if (outSuidHigh) *outSuidHigh = 0u;
    if (!qmi || len < 7u) return 0u;
    uint8_t flags = qmi[0];
    uint16_t msgId = rdLe16(qmi + 3u);
    uint16_t bodyLen = rdLe16(qmi + 5u);
    if (flags != kQmiFlagInd) return 0u;
    if (msgId != kSnsMsgIndSmall && msgId != kSnsMsgIndLarge) return 0u;
    if (7u + bodyLen > len) return 0u;

    const uint8_t *pb = nullptr;
    uint32_t pbLen = 0u;
    uint32_t off = 7u, endOff = 7u + bodyLen;
    while (off + 3u <= endOff) {
        uint8_t t = qmi[off];
        uint16_t tl = rdLe16(qmi + off + 1u);
        off += 3u;
        if (off + tl > endOff) break;
        if (t == 0x02u && tl >= 2u) {
            uint16_t n = rdLe16(qmi + off);
            if (static_cast<uint32_t>(n) + 2u <= tl) {
                pb = qmi + off + 2u;
                pbLen = n;
            }
            break;
        }
        off += tl;
    }
    if (!pb || pbLen == 0u) return 0u;

    const uint8_t *p = pb, *pend = pb + pbLen;
    uint32_t f = 0, w = 0, bl = 0, nEv = 0u;
    uint64_t v = 0, suidLo = 0u, suidHi = 0u;
    const uint8_t *b = nullptr;
    while ((p = pbNextField(p, pend, &f, &w, &v, &b, &bl)) != nullptr) {
        if (f == 1u && w == 2u && b) {
            const uint8_t *sp = b, *send = b + bl;
            uint32_t sf = 0, sw = 0, sbl = 0;
            uint64_t sv = 0;
            const uint8_t *sb = nullptr;
            while ((sp = pbNextField(sp, send, &sf, &sw, &sv, &sb, &sbl)) != nullptr) {
                if (sf == 1u && sw == 1u) suidLo = sv;
                else if (sf == 2u && sw == 1u) suidHi = sv;
            }
        } else if (f == 2u && w == 2u && b && nEv < maxEvents) {
            SnsIndEvent &ev = outEvents[nEv];
            memset(&ev, 0, sizeof(ev));
            const uint8_t *ep = b, *eend = b + bl;
            uint32_t ef = 0, ew = 0, ebl = 0;
            uint64_t evv = 0;
            const uint8_t *eb = nullptr, *pay = nullptr;
            uint32_t payLen = 0u;
            while ((ep = pbNextField(ep, eend, &ef, &ew, &evv, &eb, &ebl)) != nullptr) {
                if (ef == 1u && ew == 5u) ev.msgId = static_cast<uint32_t>(evv);
                else if (ef == 2u && ew == 1u) ev.ts = evv;
                else if (ef == 3u && ew == 2u) { pay = eb; payLen = ebl; }
            }
            if (ev.msgId == kSnsEventConfig && suidLo == kSnsSuidLookupUid &&
                suidHi == kSnsSuidLookupUid && pay) {
                ev.isSuid = true;
                parseSnsSuidEventPayload(pay, payLen, ev.suid);
            } else if (ev.msgId == kSnsEventMeasurement && pay) {
                ev.isMeas = true;
                parseSnsMeasPayload(pay, payLen, ev.meas);
            } else if (ev.msgId == kSnsEventHall && pay) {
                ev.isHall = true;
                ev.rawLen = payLen < 8u ? static_cast<uint8_t>(payLen) : 8u;
                memcpy(ev.rawHead, pay, ev.rawLen);
                const uint8_t *hp = pay, *hend = pay + payLen;
                uint32_t hf = 0, hw = 0, hbl = 0;
                uint64_t hv = 0;
                const uint8_t *hb = nullptr;
                while ((hp = pbNextField(hp, hend, &hf, &hw, &hv, &hb, &hbl)) != nullptr) {
                    if (hf == 1u && hw == 0u) {
                        ev.hallEventType = static_cast<uint32_t>(hv);
                        break;
                    }
                }
            } else if (ev.msgId == kSnsEventDevOrient && pay) {
                ev.isDevOrient    = true;
                ev.devOrientState = -1;
                ev.rawLen = payLen < 8u ? static_cast<uint8_t>(payLen) : 8u;
                memcpy(ev.rawHead, pay, ev.rawLen);
                const uint8_t *dp = pay, *dend = pay + payLen;
                uint32_t df = 0, dw = 0, dbl = 0;
                uint64_t dv = 0;
                const uint8_t *db = nullptr;
                while ((dp = pbNextField(dp, dend, &df, &dw, &dv, &db, &dbl)) != nullptr) {
                    if (df == 1u && dw == 0u) {
                        int32_t st = static_cast<int32_t>(dv);
                        ev.devOrientState = (st >= 0 && st <= 3) ? st : -1;
                        break;
                    }
                }
            }
            ++nEv;
        }
    }
    if (outSuidLow)  *outSuidLow  = suidLo;
    if (outSuidHigh) *outSuidHigh = suidHi;
    return nEv;
}

// ---------------------------------------------------------------------------
// 8. 4-Way Auto-Rotation Debounce State Machine (Zero FPU)
// ---------------------------------------------------------------------------
struct OrientFilterConfig {
    int32_t  flatAzMaxMilli;     // default 8042 (0.82g)
    int32_t  magMinMilli;        // default 6865 (0.70g)
    int32_t  magMaxMilli;        // default 13239 (1.35g)
    int32_t  hystRatioPct;       // default 196 (tan(45+18) ≈ 1.96)
    uint32_t dwellMs;            // default 350 ms
    uint32_t lpfNum;             // IIR alpha numerator / 8 (default 4 => 0.5)
    uint8_t  swapLr;             // 1: Android CCW <-> macOS CW bridge
    uint8_t  invertUd;           // 0: +Y->0°, -Y->180°
    uint8_t  rotOffset;          // 1: MIX Fold 3 inner panel native 0° is +X up (hinge horizontal)
};

static inline OrientFilterConfig defaultOrientFilterConfig() {
    OrientFilterConfig c = {};
    c.flatAzMaxMilli = 8042;
    c.magMinMilli    = 6865;
    c.magMaxMilli    = 13239;
    c.hystRatioPct   = 196;
    c.dwellMs        = 350u;
    c.lpfNum         = 4u;
    c.swapLr         = 1u;
    c.invertUd       = 0u;
    c.rotOffset      = 1u;
    return c;
}

struct OrientFilterState {
    OrientFilterConfig cfg;
    int32_t  filtX, filtY, filtZ;
    bool     hasFilt;
    int32_t  currentOrient;     // -1 unknown, or 0..3
    int32_t  candOrient;        // -1 none, or 0..3
    uint64_t candSinceMs;
    uint32_t seq;
    uint32_t rejectedFlat;
    uint32_t rejectedShake;
    uint32_t rejectedHyst;
};

static inline void orientFilterInit(OrientFilterState &st) {
    memset(&st, 0, sizeof(st));
    st.cfg           = defaultOrientFilterConfig();
    st.currentOrient = -1;
    st.candOrient    = -1;
}

static inline int32_t orientAbs32(int32_t v) { return v < 0 ? -v : v; }

static inline bool orientFilterUpdateAccel(OrientFilterState &st,
                                           int32_t rawX, int32_t rawY, int32_t rawZ,
                                           uint64_t nowMs) {
    if (!st.hasFilt) {
        st.filtX = rawX;
        st.filtY = rawY;
        st.filtZ = rawZ;
        st.hasFilt = true;
    } else {
        int32_t a = static_cast<int32_t>((st.cfg.lpfNum >= 1u && st.cfg.lpfNum <= 8u) ? st.cfg.lpfNum : 4u);
        st.filtX = (st.filtX * (8 - a) + rawX * a) / 8;
        st.filtY = (st.filtY * (8 - a) + rawY * a) / 8;
        st.filtZ = (st.filtZ * (8 - a) + rawZ * a) / 8;
    }

    int64_t fx = st.filtX, fy = st.filtY, fz = st.filtZ;
    int64_t magSq = fx * fx + fy * fy + fz * fz;
    int64_t minSq = static_cast<int64_t>(st.cfg.magMinMilli) * st.cfg.magMinMilli;
    int64_t maxSq = static_cast<int64_t>(st.cfg.magMaxMilli) * st.cfg.magMaxMilli;

    if (magSq < minSq || magSq > maxSq) {
        st.candOrient = -1;
        st.rejectedShake++;
        return false;
    }

    int32_t azAbs = orientAbs32(st.filtZ);
    if (azAbs > st.cfg.flatAzMaxMilli) {
        st.candOrient = -1;
        st.rejectedFlat++;
        return false;
    }

    int32_t axAbs = orientAbs32(st.filtX);
    int32_t ayAbs = orientAbs32(st.filtY);
    int32_t cand = -1;
    int32_t ratio = (st.cfg.hystRatioPct >= 100) ? st.cfg.hystRatioPct : 196;

    if (ayAbs >= axAbs) {
        int32_t q = (st.filtY >= 0) ? (st.cfg.invertUd ? 2 : 0) : (st.cfg.invertUd ? 0 : 2);
        q = (q + static_cast<int32_t>(st.cfg.rotOffset)) & 3;
        if (q == st.currentOrient) {
            cand = q;
        } else if (static_cast<int64_t>(ayAbs) * 100 >= static_cast<int64_t>(axAbs) * ratio) {
            cand = q;
        }
    } else {
        int32_t q = (st.filtX >= 0) ? (st.cfg.swapLr ? 3 : 1) : (st.cfg.swapLr ? 1 : 3);
        q = (q + static_cast<int32_t>(st.cfg.rotOffset)) & 3;
        if (q == st.currentOrient) {
            cand = q;
        } else if (static_cast<int64_t>(axAbs) * 100 >= static_cast<int64_t>(ayAbs) * ratio) {
            cand = q;
        }
    }

    if (cand < 0) {
        st.candOrient = -1;
        st.rejectedHyst++;
        return false;
    }

    if (cand == st.currentOrient) {
        st.candOrient = cand;
        return false;
    }

    if (cand != st.candOrient) {
        st.candOrient  = cand;
        st.candSinceMs = nowMs;
        if (st.currentOrient < 0 && st.cfg.dwellMs == 0u) {
            st.currentOrient = cand;
            st.seq++;
            return true;
        }
        return false;
    }

    if (nowMs >= st.candSinceMs && (nowMs - st.candSinceMs) >= st.cfg.dwellMs) {
        st.currentOrient = cand;
        st.seq++;
        return true;
    }
    return false;
}

static inline int32_t mapDeviceOrientMilli(int32_t valMilli, bool oneBased,
                                           uint8_t swapLr, uint8_t rotOffset = 1u) {
    if (valMilli < -500) return -1;
    int32_t v = (valMilli + 500) / 1000;
    int32_t q = -1;
    if (oneBased) {
        if (v >= 1 && v <= 4) q = (v - 1) & 3;
    } else {
        if (v >= 0 && v <= 3) q = v & 3;
    }
    if (q < 0) return -1;
    if (q == 1 && swapLr) q = 3;
    else if (q == 3 && swapLr) q = 1;
    return (q + static_cast<int32_t>(rotOffset)) & 3;
}

// Deadlock-free orientation arbitration:
// Never suppress accel fallback merely because `device_orient` was subscribed (`active=true`);
// only defer to `device_orient` once it has actually produced valid samples (`devOrientSamples > 0`).
static inline bool shouldAccelFallbackOrient(uint32_t orientSource, uint32_t devOrientSamples) {
    return (orientSource == 2u) || (orientSource == 0u && devOrientSamples == 0u);
}

// ---------------------------------------------------------------------------
// 9. Foldable Hinge-Angle Hysteresis & Hall Fallback State Machine (Zero FPU)
// ---------------------------------------------------------------------------
// MIX Fold 3 (babylon) automatic inner <-> outer switch policy:
//   - Angle <= 25.0 deg (25000 mdeg) held >= 120 ms -> FOLDED (switch to outer 1080x2520)
//   - Angle >= 45.0 deg (45000 mdeg) held >= 120 ms -> UNFOLDED (switch to inner 2160x1916)
//   - Deadband (25.0 .. 45.0 deg) holds current state so flex/tent posture never chatters.
//   - Hall sensor (msgId=770, 150 ms edge debounce) acts as fallback only when hinge_angle
//     has not reported live samples.
enum HingeAction : uint8_t {
    kHingeActionNone        = 0,
    kHingeActionFoldOuter   = 1, // folded closed -> switch to outer OLED
    kHingeActionUnfoldInner = 2, // unfolded open -> switch to inner OLED
};

struct HingeFilterConfig {
    int32_t  closeDegMilli;  // default 25000 (25.0 deg)
    int32_t  openDegMilli;   // default 45000 (45.0 deg)
    int32_t  minValidMilli;  // default 0
    int32_t  maxValidMilli;  // default 185000 (185.0 deg)
    uint32_t dwellMs;        // default 120 ms
    uint32_t hallDebounceMs; // default 150 ms
};

static inline HingeFilterConfig defaultHingeFilterConfig() {
    HingeFilterConfig c = {};
    c.closeDegMilli  = 25000;
    c.openDegMilli   = 45000;
    c.minValidMilli  = 0;
    c.maxValidMilli  = 185000;
    c.dwellMs        = 120u;
    c.hallDebounceMs = 150u;
    return c;
}

struct HingeFilterState {
    HingeFilterConfig cfg;
    bool     initialized;
    bool     hasLiveAngle;
    bool     closed;         // debounced fold state: true=folded/outer, false=unfolded/inner
    int8_t   candClosed;     // -1 none, 0 open, 1 closed
    uint64_t candSinceMs;
    uint64_t lastHallEdgeMs;
    int32_t  lastAngleMilli; // -1 if none yet
    uint32_t seq;
    uint32_t foldCount;
    uint32_t unfoldCount;
    uint32_t rejectedInvalid;
    uint32_t rejectedDeadband;
};

static inline void hingeFilterInit(HingeFilterState &st, bool initialClosed = false) {
    memset(&st, 0, sizeof(st));
    st.cfg            = defaultHingeFilterConfig();
    st.closed         = initialClosed;
    st.candClosed     = -1;
    st.lastAngleMilli = -1;
}

static inline HingeAction hingeFilterUpdateAngle(HingeFilterState &st,
                                                 int32_t angleMilli,
                                                 bool finite,
                                                 uint64_t nowMs) {
    if (!finite || angleMilli < st.cfg.minValidMilli || angleMilli > st.cfg.maxValidMilli) {
        st.rejectedInvalid++;
        return kHingeActionNone;
    }

    st.hasLiveAngle   = true;
    st.lastAngleMilli = angleMilli;

    // Classify against hysteresis thresholds:
    //   <= closeDegMilli -> wantClosed = 1
    //   >= openDegMilli  -> wantClosed = 0
    //   in between       -> deadband (-1, clear pending candidate and hold current state)
    int8_t wantClosed = -1;
    if (angleMilli <= st.cfg.closeDegMilli) {
        wantClosed = 1;
    } else if (angleMilli >= st.cfg.openDegMilli) {
        wantClosed = 0;
    }

    if (!st.initialized) {
        st.initialized = true;
        // If initial reading already matches assumed boot state (or is inside deadband),
        // stay quiet; if it strongly disagrees past threshold, let dwell confirm transition.
        if (wantClosed < 0 || (wantClosed == 1) == st.closed) {
            st.candClosed = -1;
            return kHingeActionNone;
        }
    }

    if (wantClosed < 0) {
        st.candClosed = -1;
        st.rejectedDeadband++;
        return kHingeActionNone;
    }

    const bool wantBool = (wantClosed == 1);
    if (wantBool == st.closed) {
        st.candClosed = -1;
        return kHingeActionNone;
    }

    if (st.candClosed != wantClosed) {
        st.candClosed  = wantClosed;
        st.candSinceMs = nowMs;
        if (st.cfg.dwellMs == 0u) {
            st.closed = wantBool;
            st.candClosed = -1;
            st.seq++;
            if (wantBool) { st.foldCount++; return kHingeActionFoldOuter; }
            st.unfoldCount++;
            return kHingeActionUnfoldInner;
        }
        return kHingeActionNone;
    }

    if (nowMs >= st.candSinceMs && (nowMs - st.candSinceMs) >= st.cfg.dwellMs) {
        st.closed = wantBool;
        st.candClosed = -1;
        st.seq++;
        if (wantBool) {
            st.foldCount++;
            return kHingeActionFoldOuter;
        }
        st.unfoldCount++;
        return kHingeActionUnfoldInner;
    }
    return kHingeActionNone;
}

// Confirms a pending on-change hinge candidate once `dwellMs` has elapsed with no
// contradicting sample (prevents single-sample stationary 180 deg / 0 deg wake or snap
// transitions from stalling forever waiting for a second on-change event).
static inline HingeAction hingeFilterTick(HingeFilterState &st, uint64_t nowMs) {
    if (st.candClosed < 0) return kHingeActionNone;
    const bool wantBool = (st.candClosed == 1);
    if (wantBool == st.closed) {
        st.candClosed = -1;
        return kHingeActionNone;
    }
    if (nowMs >= st.candSinceMs && (nowMs - st.candSinceMs) >= st.cfg.dwellMs) {
        st.closed     = wantBool;
        st.candClosed = -1;
        st.seq++;
        if (wantBool) {
            st.foldCount++;
            return kHingeActionFoldOuter;
        }
        st.unfoldCount++;
        return kHingeActionUnfoldInner;
    }
    return kHingeActionNone;
}

// Hall magnetic cover fallback: hallNear=true (NEAR/CLOSED), false (FAR/OPEN).
// Automatically ignored once live continuous `hinge_angle` samples are arriving.
static inline HingeAction hingeFilterUpdateHall(HingeFilterState &st,
                                                bool hallNear,
                                                uint64_t nowMs) {
    if (st.hasLiveAngle) return kHingeActionNone;
    if (!st.initialized) {
        st.initialized    = true;
        st.closed         = hallNear;
        st.lastHallEdgeMs = nowMs;
        return kHingeActionNone;
    }
    if (hallNear == st.closed) return kHingeActionNone;
    if (nowMs >= st.lastHallEdgeMs && (nowMs - st.lastHallEdgeMs) < st.cfg.hallDebounceMs) {
        return kHingeActionNone;
    }
    st.closed         = hallNear;
    st.lastHallEdgeMs = nowMs;
    st.seq++;
    if (hallNear) {
        st.foldCount++;
        return kHingeActionFoldOuter;
    }
    st.unfoldCount++;
    return kHingeActionUnfoldInner;
}

// ---------------------------------------------------------------------------
// 10. Under-OLED Ambient Light Sensor (ALS) Filter & Auto-Fold Gate (Zero FPU)
// ---------------------------------------------------------------------------
// Decodes QMI 0x190 `ambient_light` (and Xiaomi aliases) msgId=1025 lux float
// via pure-integer IEEE-754 milli-lux (0..200000 lux), rejecting NaN/Inf/negative
// and >200000 lux spikes, and applying pure-integer IIR smoothing.
static constexpr int32_t kAlsMaxMilliLux = 200000000; // 200,000.000 lux

struct AlsFilterConfig {
    int32_t  maxMilliLux; // default 200000000 (200000 lux)
    uint32_t lpfNum;      // IIR alpha numerator / 8 (default 3 => 0.375)
};

static inline AlsFilterConfig defaultAlsFilterConfig() {
    AlsFilterConfig c = {};
    c.maxMilliLux = kAlsMaxMilliLux;
    c.lpfNum      = 3u;
    return c;
}

struct AlsFilterState {
    AlsFilterConfig cfg;
    bool     valid;
    int32_t  rawMilliLux;     // last valid raw milli-lux
    uint32_t rawX100;         // last valid lux * 100 (e.g. 185.40 lux -> 18540)
    int32_t  filtMilliLux;    // IIR-smoothed milli-lux
    uint32_t lux;             // rounded integer lux
    uint32_t samples;         // accepted valid sample count
    uint32_t rejectedInvalid; // rejected NaN / Inf / <0 / >maxMilliLux
    uint64_t lastSampleMs;
};

static inline void alsFilterInit(AlsFilterState &st) {
    memset(&st, 0, sizeof(st));
    st.cfg = defaultAlsFilterConfig();
}

// Returns true if sample was accepted and state updated.
static inline bool alsFilterUpdate(AlsFilterState &st,
                                   int32_t rawMilliLux,
                                   bool finite,
                                   uint64_t nowMs) {
    const int32_t maxMl = (st.cfg.maxMilliLux > 0) ? st.cfg.maxMilliLux : kAlsMaxMilliLux;
    if (!finite || rawMilliLux < 0 || rawMilliLux > maxMl) {
        st.rejectedInvalid++;
        return false;
    }

    st.rawMilliLux  = rawMilliLux;
    st.rawX100      = static_cast<uint32_t>(rawMilliLux / 10);
    st.lastSampleMs = nowMs;
    st.samples++;

    if (!st.valid) {
        st.valid        = true;
        st.filtMilliLux = rawMilliLux;
    } else {
        const int64_t a = static_cast<int64_t>((st.cfg.lpfNum >= 1u && st.cfg.lpfNum <= 8u) ? st.cfg.lpfNum : 3u);
        st.filtMilliLux = static_cast<int32_t>(
            (static_cast<int64_t>(st.filtMilliLux) * (8 - a) + static_cast<int64_t>(rawMilliLux) * a) / 8);
    }
    st.lux = static_cast<uint32_t>((st.filtMilliLux + 500) / 1000);
    return true;
}

// Runtime auto-fold enable gate (mirrors kern.unixnu_babylon_auto_fold=0|1):
// returns target display mode (0=inner, 1=outer) when enabled and action != None, else -1.
static inline int32_t evalAutoFoldSwitch(bool autoFoldEnabled, HingeAction action) {
    if (!autoFoldEnabled) return -1;
    if (action == kHingeActionFoldOuter)   return 1;
    if (action == kHingeActionUnfoldInner) return 0;
    return -1;
}

} // namespace babylon_sensors
#endif // __cplusplus

#ifdef __cplusplus
extern "C" {
#endif

// Kernel driver entry point (called from AdspProbe.cpp when adsp >= 2).
void     babylon_sensors_start(void);

// Optional kernel callbacks (invoked on orientation or debounced fold transitions).
void     babylon_sensors_set_orient_cb(void (*cb)(int32_t orient, uint32_t seq));
void     babylon_sensors_set_fold_cb(void (*cb)(int closed, int32_t angle_mdeg, uint32_t seq));

// Direct telemetry getters.
int32_t  babylon_sensors_get_orient(uint32_t *out_seq);
int32_t  babylon_sensors_get_hinge_mdeg(void);
int      babylon_sensors_get_fold_closed(uint32_t *out_seq);
int      babylon_sensors_get_als_lux(uint32_t *out_raw_x100);

// Runtime auto-fold toggle (wired to sysctl kern.unixnu_babylon_auto_fold=0|1).
int      babylon_sensors_get_auto_fold(void);
void     babylon_sensors_set_auto_fold(int enable);

// Sleep/wake stream throttling (keeps hinge_angle & hall active during sleep).
void     babylon_sensors_set_sleep(int sleeping);

// Sysctl string formatters for BootDiagExport.c (return bytes written excluding NUL, 0 on bad args):
//   kern.unixnu_babylon_sensors -> babylon_sensors_format_diag
//   kern.unixnu_babylon_hinge   -> babylon_sensors_format_hinge
//   kern.unixnu_babylon_orient  -> babylon_sensors_format_orient
//   kern.unixnu_babylon_als     -> babylon_sensors_format_als
int      babylon_sensors_format_diag(char *buf, size_t cap);
int      babylon_sensors_format_hinge(char *buf, size_t cap);
int      babylon_sensors_format_orient(char *buf, size_t cap);
int      babylon_sensors_format_als(char *buf, size_t cap);

#ifdef __cplusplus
}
#endif
