// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests (ASan/UBSan) for BabylonModemProto.h & BabylonCellEth.h
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>
#include "../BabylonModemProto.h"
#include "../BabylonCellEth.h"

static void testScmAssignLayout() {
    uint8_t buf[512];
    memset(buf, 0xaa, sizeof(buf));
    const uint32_t src[1] = {BABYLON_VMID_HLOS};
    const uint32_t dst[2] = {BABYLON_VMID_HLOS, BABYLON_VMID_MSS_MSA};
    const uint32_t prm[2] = {BABYLON_PERM_RW, BABYLON_PERM_RW};
    BabylonScmAssignLayout lay = {};
    babylon_scm_build_assign(buf, 0x9cc08000ull, 0x9c900000ull, 0x280000ull, src, 1, dst, prm, 2, &lay);
    assert(lay.src_pa == 0x9cc08000ull && lay.src_sz == 4u);
    assert(lay.mem_map_pa == 0x9cc08040ull && lay.mem_map_sz == 16u);
    assert(lay.dst_pa == 0x9cc08080ull && lay.dst_sz == 48u);
    assert(lay.ext_pa == 0x9cc080c0ull);
    assert(bm_le32(buf + 0) == BABYLON_VMID_HLOS);
    assert(bm_le32(buf + 0x40) == 0x9c900000u);
    assert(bm_le32(buf + 0x48) == 0x280000u);
    assert(bm_le32(buf + 0x80) == BABYLON_VMID_HLOS && bm_le32(buf + 0x84) == BABYLON_PERM_RW);
    assert(bm_le32(buf + 0x98) == BABYLON_VMID_MSS_MSA && bm_le32(buf + 0x9c) == BABYLON_PERM_RW);
    assert(bm_le32(buf + 0xc0) == 4u);
    assert(bm_le32(buf + 0xc8) == 0x9cc08080u);
    assert(bm_le32(buf + 0xd0) == 48u);
    assert((lay.arginfo & 0xfu) == 7u);
}

static void testQmiBuildersAndWdsSettings() {
    uint8_t buf[256];
    uint32_t n = bm_ipa_build_init_driver_req(buf, sizeof(buf), 1u, 0u);
    assert(n > 100u && buf[0] == 0u && bm_le16(buf + 3) == 0x0021u && bm_le16(buf + 5) == n - 7u);

    n = bm_dpm_build_open_port(buf, sizeof(buf), 2u);
    assert(n == 7u + 3u + 17u && bm_le16(buf + 3) == BABYLON_DPM_OPEN_PORT);
    assert(buf[7] == 0x11u && buf[10] == 1u);
    assert(bm_le32(buf + 11) == BABYLON_QMI_EP_EMBEDDED);
    assert(bm_le32(buf + 15) == BABYLON_QMI_EP_IFACE_1);
    assert(bm_le32(buf + 19) == BABYLON_IPA_EP_AP_MODEM_TX);
    assert(bm_le32(buf + 23) == BABYLON_IPA_EP_AP_MODEM_RX);

    n = bm_wda_build_set_data_format(buf, sizeof(buf), 3u, BABYLON_QMI_DAP_QMAPV4);
    assert(n > 40u && bm_le16(buf + 3) == BABYLON_WDA_SET_DATA_FORMAT);

    const uint8_t aid[7] = {0xa0, 0x00, 0x00, 0x00, 0x87, 0x10, 0x02};
    n = bm_uim_build_change_session(buf, sizeof(buf), 9u, 0u, 1u, 1u, aid, 7u);
    assert(n == 7u + 5u + 12u && bm_le16(buf + 3) == BABYLON_UIM_CHANGE_SESSION && buf[10] == 0u && buf[11] == 1u && buf[15] == 1u && buf[16] == 7u);

    n = bm_wds_build_bind_mux(buf, sizeof(buf), 4u, 1u);
    assert(n > 20u && bm_le16(buf + 3) == BABYLON_WDS_BIND_MUX);

    n = bm_wds_build_set_ip_family(buf, sizeof(buf), 5u, 4u);
    assert(n == 11u && bm_le16(buf + 3) == BABYLON_WDS_SET_IP_FAMILY && buf[10] == 4u);

    n = bm_wds_build_start_net(buf, sizeof(buf), 6u, "cmnet");
    assert(n == 7u + (3u + 5u) + (3u + 1u) && bm_le16(buf + 3) == BABYLON_WDS_START_NET);

    n = bm_wds_build_stop_net(buf, sizeof(buf), 7u, 0x12345678u);
    assert(n == 14u && bm_le16(buf + 3) == BABYLON_WDS_STOP_NET && bm_le32(buf + 10) == 0x12345678u);

    // Synthesize a WDS GET_CURRENT_SETTINGS response and parse it
    uint32_t at = 7u;
    uint8_t v[4];
    bm_qmi_put_result(buf, sizeof(buf), &at, 0, 0);
    bm_put32(v, 0x0a141e28u); bm_qmi_tlv_put(buf, sizeof(buf), &at, 0x1eu, v, 4u); // 10.20.30.40
    bm_put32(v, 0x0a141e01u); bm_qmi_tlv_put(buf, sizeof(buf), &at, 0x20u, v, 4u); // 10.20.30.1
    bm_put32(v, 0xffffff00u); bm_qmi_tlv_put(buf, sizeof(buf), &at, 0x21u, v, 4u); // 255.255.255.0
    bm_put32(v, 0xdf050505u); bm_qmi_tlv_put(buf, sizeof(buf), &at, 0x15u, v, 4u); // 223.5.5.5
    bm_put32(v, 1440u);       bm_qmi_tlv_put(buf, sizeof(buf), &at, 0x29u, v, 4u); // MTU 1440
    const uint32_t total = bm_qmi_finish(buf, 0x02u, 8u, BABYLON_WDS_GET_SETTINGS, at);
    BabylonWdsIpConfig cfg = {};
    bm_wds_parse_settings(buf, total, &cfg);
    assert(cfg.valid == 1u);
    assert(cfg.ipv4 == 0x0a141e28u);
    assert(cfg.gateway == 0x0a141e01u);
    assert(cfg.netmask == 0xffffff00u);
    assert(cfg.dns1 == 0xdf050505u);
    assert(cfg.mtu == 1440u);
}

static void testGsiTre() {
    uint8_t tre[16];
    bm_gsi_tre_fill(tre, 0x9ce60000ull, 128u, 0, 1, 1);
    assert(bm_le32(tre + 0) == 0x9ce60000u && bm_le32(tre + 4) == 0u);
    assert(bm_le16(tre + 8) == 128u && bm_le16(tre + 10) == 0u);
    assert(bm_le32(tre + 12) == ((0x2u << 16) | 0x600u));
}

static void testEthArpAndRxWrap() {
    // Build ARP request for gateway 10.20.30.1 from host 10.20.30.40
    uint8_t req[42] = {};
    memset(req + 0, 0xff, 6);
    memcpy(req + 6, kBabylonCellHostMac, 6);
    req[12] = 0x08; req[13] = 0x06;
    uint8_t *a = req + 14;
    a[1] = 1; a[2] = 0x08; a[3] = 0x00; a[4] = 6; a[5] = 4; a[7] = 1;
    memcpy(a + 8, kBabylonCellHostMac, 6);
    a[14] = 10; a[15] = 20; a[16] = 30; a[17] = 40;
    a[24] = 10; a[25] = 20; a[26] = 30; a[27] = 1;

    uint8_t rep[BABYLON_CELL_ARP_PKT_LEN] = {};
    assert(babylon_cell_eth_classify_tx(req, sizeof(req), kBabylonCellHostMac, kBabylonCellGwMac, rep) == BABYLON_ETH_TX_ARP_REPLY);
    assert(memcmp(rep + 0, kBabylonCellHostMac, 6) == 0);
    assert(memcmp(rep + 6, kBabylonCellGwMac, 6) == 0);
    assert(rep[12] == 0x08 && rep[13] == 0x06);
    assert(rep[14 + 7] == 2); // REPLY
    assert(memcmp(rep + 14 + 8, kBabylonCellGwMac, 6) == 0);
    assert(rep[14 + 14] == 10 && rep[14 + 17] == 1); // SPA = gateway
    assert(rep[14 + 24] == 10 && rep[14 + 27] == 40); // TPA = host

    // Gratuitous ARP (SPA == TPA) must be dropped
    a[27] = 40;
    assert(babylon_cell_eth_classify_tx(req, sizeof(req), kBabylonCellHostMac, kBabylonCellGwMac, rep) == BABYLON_ETH_TX_DROP);

    // RFC 5227 ARP Probe (SPA == 0.0.0.0, TPA == own IP) must be dropped so macOS DAD succeeds
    a[14] = 0; a[15] = 0; a[16] = 0; a[17] = 0;
    assert(babylon_cell_eth_classify_tx(req, sizeof(req), kBabylonCellHostMac, kBabylonCellGwMac, rep) == BABYLON_ETH_TX_DROP);

    // IPv4 TX classification + RX wrap roundtrip
    uint8_t ip4[29];
    memset(ip4, 0, sizeof(ip4));
    ip4[0] = 0x45; ip4[3] = 29; ip4[28] = 0x5a;
    uint8_t eth[64];
    const size_t elen = babylon_cell_eth_wrap_rx(ip4, sizeof(ip4), kBabylonCellHostMac, kBabylonCellGwMac, eth, sizeof(eth));
    assert(elen == 14u + sizeof(ip4));
    assert(eth[12] == 0x08 && eth[13] == 0x00);
    assert(babylon_cell_eth_classify_tx(eth, elen, kBabylonCellHostMac, kBabylonCellGwMac, rep) == BABYLON_ETH_TX_IP);
}

struct RxCapture {
    std::vector<std::vector<uint8_t>> pkts;
    std::vector<uint8_t> muxes;
};

static void captureCb(void *ctx, uint8_t mux_id, const uint8_t *ip, size_t ip_len) {
    auto *cap = static_cast<RxCapture *>(ctx);
    cap->muxes.push_back(mux_id);
    cap->pkts.emplace_back(ip, ip + ip_len);
}

static void testQmapModesAndAgg() {
    uint8_t ip4[25] = {};
    ip4[0] = 0x45; ip4[3] = 25; ip4[24] = 0xab;
    uint8_t ip6[44] = {};
    ip6[0] = 0x60; ip6[43] = 0xcd;

    // Test QMAPv1 single + aggregated (TX unpadded)
    uint8_t wire[256] = {};
    size_t n1 = babylon_qmap_encode(1u, BABYLON_QMAP_MODE_V1, ip4, sizeof(ip4), wire, sizeof(wire));
    assert(n1 == 4u + 25u);
    size_t n2 = babylon_qmap_encode(1u, BABYLON_QMAP_MODE_V1, ip6, sizeof(ip6), wire + n1, sizeof(wire) - n1);
    assert(n2 == 4u + 44u);
    RxCapture cap;
    assert(babylon_qmap_decode_agg(wire, n1 + n2, BABYLON_QMAP_MODE_V1, captureCb, &cap) == 2u);
    assert(cap.pkts.size() == 2u && cap.pkts[0].size() == sizeof(ip4) && cap.pkts[0][24] == 0xab);
    assert(cap.pkts[1].size() == sizeof(ip6) && cap.pkts[1][43] == 0xcd);

    // Test QMAPv4 TX (8B hdr, no pad) + RX (4B hdr + IP + 8B DL csum trailer)
    size_t v4tx = babylon_qmap_encode(1u, BABYLON_QMAP_MODE_V4, ip4, sizeof(ip4), wire, sizeof(wire));
    assert(v4tx == 8u + sizeof(ip4) && wire[0] == 0u && wire[1] == 1u && wire[4] == 0u);
    // Synthesize two aggregated MAPv4 DL frames
    uint8_t dl[256] = {};
    size_t pos = 0;
    dl[pos] = 0; dl[pos + 1] = 1; dl[pos + 2] = 0; dl[pos + 3] = sizeof(ip4);
    memcpy(dl + pos + 4, ip4, sizeof(ip4));
    pos += 4u + sizeof(ip4) + 8u; // +8B DL checksum trailer
    dl[pos] = 0; dl[pos + 1] = 1; dl[pos + 2] = 0; dl[pos + 3] = sizeof(ip6);
    memcpy(dl + pos + 4, ip6, sizeof(ip6));
    pos += 4u + sizeof(ip6) + 8u;
    cap.pkts.clear(); cap.muxes.clear();
    assert(babylon_qmap_decode_agg(dl, pos, BABYLON_QMAP_MODE_V4, captureCb, &cap) == 2u);
    assert(cap.pkts.size() == 2u && cap.pkts[0].size() == sizeof(ip4) && cap.pkts[1].size() == sizeof(ip6));

    // Test QMAPv5 roundtrip (RMNET_MAP_HEADER_TYPE_CSUM_OFFLOAD = 2 -> 0x04)
    size_t v5 = babylon_qmap_encode(1u, BABYLON_QMAP_MODE_V5, ip4, sizeof(ip4), wire, sizeof(wire));
    assert(v5 == 8u + 25u && wire[0] == 0x40u && wire[4] == 0x04u);
    cap.pkts.clear();
    assert(babylon_qmap_decode_agg(wire, v5, BABYLON_QMAP_MODE_V5, captureCb, &cap) == 1u);
    assert(cap.pkts.size() == 1u && cap.pkts[0].size() == sizeof(ip4) && cap.pkts[0][24] == 0xab);
}

int main() {
    testScmAssignLayout();
    testQmiBuildersAndWdsSettings();
    testGsiTre();
    testEthArpAndRxWrap();
    testQmapModesAndAgg();
    printf("PASS babylon_modem_host_test (SCM + QMI/WDS + GSI TRE + ARP/Eth + QMAPv1/v4/v5)\n");
    return 0;
}
