// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C ASan+UBSan host unit tests for DarwinBoot per-device hardware identity
// (UniXNU/drivers/DarwinBoot/DarwinBootPkg/Driver/DeviceIdentity.h).
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "../../UniXNU/drivers/DarwinBoot/DarwinBootPkg/Driver/DeviceIdentity.h"

namespace {

void appendU32Le(std::vector<uint8_t> &v, uint32_t x) {
    v.push_back(uint8_t(x & 0xffu));
    v.push_back(uint8_t((x >> 8) & 0xffu));
    v.push_back(uint8_t((x >> 16) & 0xffu));
    v.push_back(uint8_t((x >> 24) & 0xffu));
}

void appendU32Be(std::vector<uint8_t> &v, uint32_t x) {
    v.push_back(uint8_t((x >> 24) & 0xffu));
    v.push_back(uint8_t((x >> 16) & 0xffu));
    v.push_back(uint8_t((x >> 8) & 0xffu));
    v.push_back(uint8_t(x & 0xffu));
}

struct AdtProp {
    std::string name;
    std::vector<uint8_t> val;
};

struct AdtTree {
    std::vector<AdtProp> props;
    std::vector<AdtTree> children;
};

void serializeAdt(const AdtTree &n, std::vector<uint8_t> &out) {
    appendU32Le(out, uint32_t(n.props.size()));
    appendU32Le(out, uint32_t(n.children.size()));
    for (const auto &p : n.props) {
        uint8_t nm[32] = {};
        std::memcpy(nm, p.name.data(), p.name.size() < 31 ? p.name.size() : 31);
        out.insert(out.end(), nm, nm + 32);
        appendU32Le(out, uint32_t(p.val.size()));
        out.insert(out.end(), p.val.begin(), p.val.end());
        while (out.size() & 3u) out.push_back(0u);
    }
    for (const auto &c : n.children) serializeAdt(c, out);
}

std::vector<uint8_t> buildTestFdt(const std::string &serial, uint32_t boardId) {
    std::vector<uint8_t> strings;
    auto addStr = [&](const char *s) -> uint32_t {
        uint32_t off = uint32_t(strings.size());
        strings.insert(strings.end(), s, s + std::strlen(s) + 1);
        return off;
    };
    const uint32_t sSerial = addStr("serial-number");
    const uint32_t sBoard  = addStr("qcom,board-id");
    const uint32_t sOther  = addStr("compatible");

    std::vector<uint8_t> structs;
    appendU32Be(structs, 1u); // FDT_BEGIN_NODE ""
    structs.push_back(0u);
    while (structs.size() & 3u) structs.push_back(0u);

    auto addProp = [&](uint32_t nameOff, const uint8_t *val, size_t len) {
        appendU32Be(structs, 3u); // FDT_PROP
        appendU32Be(structs, uint32_t(len));
        appendU32Be(structs, nameOff);
        structs.insert(structs.end(), val, val + len);
        while (structs.size() & 3u) structs.push_back(0u);
    };
    const char compat[] = "xiaomi,babylon";
    addProp(sOther, reinterpret_cast<const uint8_t *>(compat), sizeof(compat));
    addProp(sSerial, reinterpret_cast<const uint8_t *>(serial.c_str()), serial.size() + 1);
    uint8_t bid[4];
    bid[0] = uint8_t(boardId >> 24);
    bid[1] = uint8_t(boardId >> 16);
    bid[2] = uint8_t(boardId >> 8);
    bid[3] = uint8_t(boardId);
    addProp(sBoard, bid, 4u);

    appendU32Be(structs, 2u); // FDT_END_NODE
    appendU32Be(structs, 9u); // FDT_END

    const uint32_t offStruct  = 40u;
    const uint32_t offStrings = offStruct + uint32_t(structs.size());
    const uint32_t totalSize  = offStrings + uint32_t(strings.size());

    std::vector<uint8_t> fdt;
    appendU32Be(fdt, 0xd00dfeedu);
    appendU32Be(fdt, totalSize);
    appendU32Be(fdt, offStruct);
    appendU32Be(fdt, offStrings);
    appendU32Be(fdt, 40u); // off_mem_rsvmap
    appendU32Be(fdt, 17u); // version
    appendU32Be(fdt, 16u); // last_comp_version
    appendU32Be(fdt, 0u);  // boot_cpuid
    appendU32Be(fdt, uint32_t(strings.size()));
    appendU32Be(fdt, uint32_t(structs.size()));
    fdt.insert(fdt.end(), structs.begin(), structs.end());
    fdt.insert(fdt.end(), strings.begin(), strings.end());
    return fdt;
}

void testSha256AndWifiMacParity() {
    // FIPS 180-4 vector: SHA-256("abc") = ba7816bf 8f01cfea 414140de 5dae2223 b00361a3 96177a9c b410ff61 f20015ad
    DARWIN_SHA256_CTX ctx;
    uint8_t dig[32];
    DarwinSha256Init(&ctx);
    DarwinSha256Update(&ctx, reinterpret_cast<const uint8_t *>("abc"), 3u);
    DarwinSha256Final(&ctx, dig);
    const uint8_t want[32] = {
        0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea,
        0x41, 0x41, 0x40, 0xde, 0x5d, 0xae, 0x22, 0x23,
        0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c,
        0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad,
    };
    assert(std::memcmp(dig, want, 32u) == 0);

    // Verify WifiProbe.cpp FNV-1a MAC parity for sample babylon ECID 0x1a2b3c4d!
    DARWIN_DEVICE_IDENTITY id{};
    DarwinIdFillDerivedFromEcid(0x000000001a2b3c4dull, &id);
    uint64_t h = 0xcbf29ce484222325ull;
    uint64_t seed = 0x000000001a2b3c4dull;
    for (unsigned i = 0; i < 8; ++i) h = (h ^ ((seed >> (8 * i)) & 0xffu)) * 0x100000001b3ull;
    uint8_t expectedMac[6];
    for (unsigned i = 0; i < 6; ++i) expectedMac[i] = uint8_t((h >> (8 * i)) & 0xffu);
    expectedMac[0] = uint8_t((expectedMac[0] & 0xfeu) | 0x02u);
    assert(std::memcmp(id.WifiMac, expectedMac, 6u) == 0);
    assert((id.WifiMac[0] & 0x03u) == 0x02u); // locally administered unicast
    assert((id.Rom[0] & 0x03u) == 0x02u);

    // Serial (10 chars) and MLB (17 chars) strictly within FairPlay alphabet (no I/O) and zero-padded to 32B
    const std::string alpha = "0123456789ABCDEFGHJKLMNPQRSTUVWXYZ";
    for (unsigned i = 0; i < DARWIN_SERIAL_CHARS; ++i) assert(alpha.find(char(id.Serial[i])) != std::string::npos);
    for (unsigned i = DARWIN_SERIAL_CHARS; i < DARWIN_SERIAL_BYTES; ++i) assert(id.Serial[i] == 0u);
    for (unsigned i = 0; i < DARWIN_MLB_CHARS; ++i) assert(alpha.find(char(id.Mlb[i])) != std::string::npos);
    for (unsigned i = DARWIN_MLB_CHARS; i < DARWIN_MLB_BYTES; ++i) assert(id.Mlb[i] == 0u);
}

void testFdtSeedAndIdentityBinCodec() {
    auto fdtA = buildTestFdt("BABYLON-UNIT-A-001", 0x00010008u);
    auto fdtB = buildTestFdt("BABYLON-UNIT-B-002", 0x00010008u);
    uint8_t seedA[64] = {}, seedB[64] = {};
    const size_t lenA = DarwinExtractFdtSeed(fdtA.data(), fdtA.size(), seedA, sizeof(seedA));
    const size_t lenB = DarwinExtractFdtSeed(fdtB.data(), fdtB.size(), seedB, sizeof(seedB));
    assert(lenA > 0u && lenB > 0u && (lenA != lenB || std::memcmp(seedA, seedB, lenA) != 0));

    // Malformed / truncated FDT safely returns 0 without OOB access under ASan
    uint8_t badFdt[40] = {};
    assert(DarwinExtractFdtSeed(badFdt, sizeof(badFdt), seedA, sizeof(seedA)) == 0u);
    assert(DarwinExtractFdtSeed(fdtA.data(), 16u, seedA, sizeof(seedA)) == 0u);

    DARWIN_DEVICE_IDENTITY idA1{}, idA2{}, idB{};
    DarwinDeriveDeviceIdentity(seedA, lenA, 0, 0, FALSE, 0x1234u, &idA1);
    DarwinDeriveDeviceIdentity(seedA, lenA, 0, 0, FALSE, 0x9999u, &idA2);
    DarwinDeriveDeviceIdentity(seedB, lenB, 0, 0, FALSE, 0x1234u, &idB);
    assert(idA1.Ecid != 0ull && idA1.Ecid == idA2.Ecid); // deterministic for same FDT serial without RNDR
    assert(idA1.Ecid != idB.Ecid);                       // distinct devices get distinct ECID/Serial/MLB/MAC
    assert(std::memcmp(idA1.WifiMac, idB.WifiMac, 6u) != 0);
    assert((idA1.Flags & DARWIN_IDENTITY_FLAG_FDT_SEED) != 0u);

    // RNDR mixing changes output and sets RNDR flag
    DARWIN_DEVICE_IDENTITY idRndr{};
    DarwinDeriveDeviceIdentity(seedA, lenA, 0x1122334455667788ull, 0x99aabbccddeeff00ull, TRUE, 0x42u, &idRndr);
    assert(idRndr.Ecid != idA1.Ecid);
    assert((idRndr.Flags & DARWIN_IDENTITY_FLAG_RNDR_MIX) != 0u);

    // IDENTITY.BIN 64-byte encode/decode round-trip + corruption rejection
    uint8_t fileBuf[DARWIN_IDENTITY_FILE_BYTES];
    DarwinIdentityEncodeFile(&idRndr, fileBuf);
    DARWIN_DEVICE_IDENTITY decoded{};
    assert(DarwinIdentityDecodeFile(fileBuf, sizeof(fileBuf), &decoded) == TRUE);
    assert(decoded.Ecid == idRndr.Ecid);
    assert(std::memcmp(decoded.Serial, idRndr.Serial, DARWIN_SERIAL_BYTES) == 0);
    assert(std::memcmp(decoded.Mlb, idRndr.Mlb, DARWIN_MLB_BYTES) == 0);
    assert(std::memcmp(decoded.Rom, idRndr.Rom, DARWIN_ROM_BYTES) == 0);
    assert(std::memcmp(decoded.WifiMac, idRndr.WifiMac, DARWIN_MAC_BYTES) == 0);

    // Flip 1 bit -> CRC32 rejects!
    fileBuf[20] ^= 0x01u;
    assert(DarwinIdentityDecodeFile(fileBuf, sizeof(fileBuf), &decoded) == FALSE);
    fileBuf[20] ^= 0x01u;
    // Wrong magic / wrong length -> rejects!
    fileBuf[0] = 'X';
    assert(DarwinIdentityDecodeFile(fileBuf, sizeof(fileBuf), &decoded) == FALSE);
    assert(DarwinIdentityDecodeFile(fileBuf, 32u, &decoded) == FALSE);
}

void testAdtPreservationAndFreshPatching() {
    // Helper to build an ADT with root + /chosen identity properties
    auto makeAdt = [](uint64_t ucid, bool withOptionalPlaceholders) {
        AdtTree chosen;
        chosen.props.push_back({"name", {'c','h','o','s','e','n',0}});
        std::vector<uint8_t> ucidBytes(8u, 0u);
        DarwinIdWrLe64(ucidBytes.data(), ucid);
        chosen.props.push_back({"unique-chip-id", ucidBytes});
        if (withOptionalPlaceholders) {
            chosen.props.push_back({"mac-address-wifi0", std::vector<uint8_t>(6u, 0u)});
        }
        AdtTree root;
        root.props.push_back({"name", {'d','e','v','i','c','e','-','t','r','e','e',0}});
        if (withOptionalPlaceholders) {
            root.props.push_back({"serial-number", std::vector<uint8_t>(32u, 0u)});
            root.props.push_back({"mlb-serial-number", std::vector<uint8_t>(32u, 0u)});
            root.props.push_back({"rom", std::vector<uint8_t>(6u, 0u)});
        }
        root.children.push_back(chosen);
        std::vector<uint8_t> blob;
        serializeAdt(root, blob);
        return blob;
    };

    DARWIN_DEVICE_IDENTITY otherId{};
    DarwinIdFillDerivedFromEcid(0xdeadbeefcafebabeull, &otherId);

    // 1. CRITICAL PRESERVATION RULE: Existing 0x1a2b3c4d ECID in ADT MUST be preserved verbatim!
    {
        auto blob = makeAdt(0x000000001a2b3c4dull, true);
        DARWIN_ADT_IDENTITY_OFFSETS offs{};
        assert(DarwinFindAdtIdentityOffsets(blob.data(), blob.size(), &offs) == TRUE);
        assert(offs.UniqueChipIdOffset != MAX_UINTN);
        assert(offs.MacAddressWifi0Offset != MAX_UINTN);
        assert(offs.SerialNumberOffset != MAX_UINTN);
        assert(offs.MlbSerialNumberOffset != MAX_UINTN);
        assert(offs.RomOffset != MAX_UINTN);

        uint64_t effEcid = 0;
        const uint32_t act = DarwinApplyIdentityToAdt(blob.data(), blob.size(), &offs, &otherId, FALSE, &effEcid);
        assert(act == DARWIN_ID_ACTION_PRESERVED);
        assert(effEcid == 0x000000001a2b3c4dull);
        assert(DarwinIdRdLe64(blob.data() + offs.UniqueChipIdOffset) == 0x000000001a2b3c4dull);

        // Zeroed optional placeholders were filled deterministically from the PRESERVED 0x1a2b3c4d (NOT otherId!)
        DARWIN_DEVICE_IDENTITY expected{};
        DarwinIdFillDerivedFromEcid(0x000000001a2b3c4dull, &expected);
        assert(std::memcmp(blob.data() + offs.MacAddressWifi0Offset, expected.WifiMac, 6u) == 0);
        assert(std::memcmp(blob.data() + offs.SerialNumberOffset, expected.Serial, 32u) == 0);
        assert(std::memcmp(blob.data() + offs.MlbSerialNumberOffset, expected.Mlb, 32u) == 0);
        assert(std::memcmp(blob.data() + offs.RomOffset, expected.Rom, 6u) == 0);
    }

    // 2. Fresh redistributable ADT (zero unique-chip-id placeholder): patched with candidate identity!
    {
        auto blob = makeAdt(0ull, true);
        DARWIN_ADT_IDENTITY_OFFSETS offs{};
        assert(DarwinFindAdtIdentityOffsets(blob.data(), blob.size(), &offs) == TRUE);
        uint64_t effEcid = 0;
        const uint32_t act = DarwinApplyIdentityToAdt(blob.data(), blob.size(), &offs, &otherId, FALSE, &effEcid);
        assert(act == DARWIN_ID_ACTION_PATCHED);
        assert(effEcid == 0xdeadbeefcafebabeull);
        assert(DarwinIdRdLe64(blob.data() + offs.UniqueChipIdOffset) == 0xdeadbeefcafebabeull);
        assert(std::memcmp(blob.data() + offs.MacAddressWifi0Offset, otherId.WifiMac, 6u) == 0);
        assert(std::memcmp(blob.data() + offs.SerialNumberOffset, otherId.Serial, 32u) == 0);
    }

    // 3. Explicit identity=force overrides existing ECID cleanly
    {
        auto blob = makeAdt(0x000000001a2b3c4dull, false);
        DARWIN_ADT_IDENTITY_OFFSETS offs{};
        assert(DarwinFindAdtIdentityOffsets(blob.data(), blob.size(), &offs) == TRUE);
        uint64_t effEcid = 0;
        const uint32_t act = DarwinApplyIdentityToAdt(blob.data(), blob.size(), &offs, &otherId, TRUE, &effEcid);
        assert(act == DARWIN_ID_ACTION_PATCHED);
        assert(effEcid == 0xdeadbeefcafebabeull);
        assert(DarwinIdRdLe64(blob.data() + offs.UniqueChipIdOffset) == 0xdeadbeefcafebabeull);
    }
}

} // namespace

int main() {
    testSha256AndWifiMacParity();
    testFdtSeedAndIdentityBinCodec();
    testAdtPreservationAndFreshPatching();
    std::printf("PASS: darwinboot_identity_host_test (SHA-256/WifiProbe MAC parity, FDT seed+IDENTITY.BIN CRC32 codec, existing ECID preservation & fresh ADT patching)\n");
    return 0;
}
