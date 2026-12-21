/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Pure C11/C++17 synthetic L2 Ethernet <-> Raw-IP bridge + ARP responder
 * and Qualcomm QMAPv1 / QMAPv5 framer/deframer for Xiaomi MIX Fold 3 (babylon).
 *
 * Exposes cellular Raw-IP bearer (mux_id=1) as a native macOS Ethernet NIC (en1):
 *   - RX: prepends 14-byte Ethernet header (dst=host MAC, src=gw MAC, 0x0800/0x86DD)
 *   - TX: answers ARP requests for virtual gateway IP in-kernel (zero modem traffic);
 *         strips 14-byte Ethernet header on IPv4/IPv6 and forwards Raw-IP to IPA QMAP.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BABYLON_CELL_ETH_HDR_LEN    14u
#define BABYLON_CELL_ARP_PKT_LEN    42u
#define BABYLON_CELL_MTU            1460u
#define BABYLON_QMAP_HDR_LEN        4u
#define BABYLON_QMAPV4_UL_CSUM_LEN  4u
#define BABYLON_QMAPV4_DL_CSUM_LEN  8u
#define BABYLON_QMAPV5_CSUM_LEN     4u

#define BABYLON_QMAP_MODE_V1        0
#define BABYLON_QMAP_MODE_V4        1
#define BABYLON_QMAP_MODE_V5        2

static const uint8_t kBabylonCellHostMac[6] = {0x02u, 0x58u, 0x70u, 0xbau, 0xb1u, 0x01u};
static const uint8_t kBabylonCellGwMac[6]   = {0x02u, 0x58u, 0x70u, 0xbau, 0xb1u, 0xfeu};

typedef enum BabylonEthTxAction {
    BABYLON_ETH_TX_DROP = 0,
    BABYLON_ETH_TX_IP   = 1, /* Raw-IP starts at pkt + 14 */
    BABYLON_ETH_TX_ARP_REPLY = 2, /* 42-byte ARP reply written to arp_reply_out */
} BabylonEthTxAction;

static inline uint16_t bce_be16(const uint8_t *p) { return (uint16_t)(((uint16_t)p[0] << 8) | p[1]); }
static inline void bce_put_be16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }

/*
 * Classifies an outgoing Ethernet frame from macOS en1.
 * For ARP requests targeting any IPv4 address (specifically gateway or proxy-ARP),
 * builds a 42-byte Ethernet ARP reply from kBabylonCellGwMac.
 */
static inline BabylonEthTxAction babylon_cell_eth_classify_tx(
    const uint8_t *frame, size_t len,
    const uint8_t host_mac[6], const uint8_t gw_mac[6],
    uint8_t arp_reply_out[BABYLON_CELL_ARP_PKT_LEN])
{
    if (!frame || len < BABYLON_CELL_ETH_HDR_LEN) return BABYLON_ETH_TX_DROP;
    const uint16_t etype = bce_be16(frame + 12);
    if (etype == 0x0800u || etype == 0x86DDu) {
        if (len <= BABYLON_CELL_ETH_HDR_LEN) return BABYLON_ETH_TX_DROP;
        const uint8_t ver = frame[BABYLON_CELL_ETH_HDR_LEN] >> 4;
        if ((etype == 0x0800u && ver == 4u) || (etype == 0x86DDu && ver == 6u)) {
            return BABYLON_ETH_TX_IP;
        }
        return BABYLON_ETH_TX_DROP;
    }
    if (etype == 0x0806u && len >= BABYLON_CELL_ARP_PKT_LEN && arp_reply_out) {
        const uint8_t *arp = frame + BABYLON_CELL_ETH_HDR_LEN;
        /* HTYPE=1 (Eth), PTYPE=0x0800 (IPv4), HLEN=6, PLEN=4, OPER=1 (Request) */
        if (bce_be16(arp + 0) == 1u && bce_be16(arp + 2) == 0x0800u &&
            arp[4] == 6u && arp[5] == 4u && bce_be16(arp + 6) == 1u) {
            /* Ignore RFC 5227 ARP probes (SPA == 0.0.0.0) and gratuitous ARP (SPA == TPA) so macOS IPConfiguration DAD succeeds */
            if ((arp[14] | arp[15] | arp[16] | arp[17]) == 0u) return BABYLON_ETH_TX_DROP;
            if (memcmp(arp + 14, arp + 24, 4) == 0) return BABYLON_ETH_TX_DROP;
            /* Ethernet header: dst = requester SHA (or host_mac), src = gw_mac, type = ARP */
            memcpy(arp_reply_out + 0, host_mac, 6);
            memcpy(arp_reply_out + 6, gw_mac, 6);
            bce_put_be16(arp_reply_out + 12, 0x0806u);
            /* ARP reply body */
            uint8_t *r = arp_reply_out + BABYLON_CELL_ETH_HDR_LEN;
            bce_put_be16(r + 0, 1u);
            bce_put_be16(r + 2, 0x0800u);
            r[4] = 6u;
            r[5] = 4u;
            bce_put_be16(r + 6, 2u); /* REPLY */
            memcpy(r + 8, gw_mac, 6);        /* SHA = virtual gateway MAC */
            memcpy(r + 14, arp + 24, 4);     /* SPA = requested TPA */
            memcpy(r + 18, arp + 8, 6);      /* THA = requester SHA */
            memcpy(r + 24, arp + 14, 4);     /* TPA = requester SPA */
            return BABYLON_ETH_TX_ARP_REPLY;
        }
    }
    return BABYLON_ETH_TX_DROP;
}

/*
 * Wraps a Raw-IP (v4 or v6) packet with a 14-byte Ethernet header into dst.
 * Returns total Ethernet frame length, or 0 on invalid packet/insufficient cap.
 */
static inline size_t babylon_cell_eth_wrap_rx(
    const uint8_t *ip, size_t ip_len,
    const uint8_t host_mac[6], const uint8_t gw_mac[6],
    uint8_t *dst, size_t dst_cap)
{
    if (!ip || !dst || ip_len < 20u || dst_cap < BABYLON_CELL_ETH_HDR_LEN + ip_len) return 0;
    const uint8_t ver = ip[0] >> 4;
    uint16_t etype = 0;
    if (ver == 4u) etype = 0x0800u;
    else if (ver == 6u && ip_len >= 40u) etype = 0x86DDu;
    else return 0;
    memcpy(dst + 0, host_mac, 6);
    memcpy(dst + 6, gw_mac, 6);
    bce_put_be16(dst + 12, etype);
    memcpy(dst + BABYLON_CELL_ETH_HDR_LEN, ip, ip_len);
    return BABYLON_CELL_ETH_HDR_LEN + ip_len;
}

/*
 * Encodes one Raw-IP packet into a QMAPv1 (4B hdr), QMAPv4 (4B hdr + 4B zeroed UL csum hdr),
 * or QMAPv5 (4B hdr with next_hdr=1 + 4B csum hdr with csum_en=0) frame.
 * Returns total frame length, or 0 on error.
 */
static inline size_t babylon_qmap_encode(
    uint8_t mux_id, int qmap_mode,
    const uint8_t *ip, size_t ip_len,
    uint8_t *out, size_t out_cap)
{
    if (!ip || !out || !ip_len || ip_len > 65500u) return 0;
    if (qmap_mode == BABYLON_QMAP_MODE_V4) {
        /* MAPv4 (Linux rmnet_map_add_map_header): flags=0, mux, pkt_len=ip_len, 4B zero UL csum, IP */
        const size_t hdr = BABYLON_QMAP_HDR_LEN + BABYLON_QMAPV4_UL_CSUM_LEN;
        const size_t total = hdr + ip_len;
        if (total > out_cap) return 0;
        out[0] = 0x00u;
        out[1] = mux_id;
        bce_put_be16(out + 2, (uint16_t)ip_len);
        out[4] = 0u; out[5] = 0u; out[6] = 0u; out[7] = 0u;
        memcpy(out + hdr, ip, ip_len);
        return total;
    }
    const int is_v5 = (qmap_mode == BABYLON_QMAP_MODE_V5);
    const size_t hdr = is_v5 ? (BABYLON_QMAP_HDR_LEN + BABYLON_QMAPV5_CSUM_LEN) : BABYLON_QMAP_HDR_LEN;
    const size_t total = hdr + ip_len;
    if (total > out_cap) return 0;
    out[0] = is_v5 ? 0x40u : 0x00u; /* bit6=next_hdr for QMAPv5; TX is unpadded (Linux rmnet) */
    out[1] = mux_id;
    bce_put_be16(out + 2, (uint16_t)ip_len);
    if (is_v5) {
        /* Linux if_rmnet.h: RMNET_MAP_HEADER_TYPE_CSUM_OFFLOAD = 2 -> header_info = 2 << 1 = 0x04 */
        out[4] = 0x04u;
        out[5] = 0x00u; /* csum_info=0 (SW checksum already computed) */
        out[6] = 0x00u;
        out[7] = 0x00u;
    }
    memcpy(out + hdr, ip, ip_len);
    return total;
}

/*
 * Iterates QMAP (single or aggregated QMAPv1 / QMAPv4 / QMAPv5) frames inside an IPA RX buffer
 * and invokes cb(ctx, mux_id, ip_ptr, ip_len) for each valid IPv4/IPv6 packet.
 * Returns number of IP packets delivered.
 */
typedef void (*babylon_qmap_rx_cb)(void *ctx, uint8_t mux_id, const uint8_t *ip, size_t ip_len);

static inline unsigned babylon_qmap_decode_agg(
    const uint8_t *buf, size_t len, int qmap_mode, babylon_qmap_rx_cb cb, void *ctx)
{
    if (!buf || !cb || !len) return 0;
    unsigned delivered = 0;
    size_t off = 0;
    while (off + BABYLON_QMAP_HDR_LEN <= len) {
        const uint8_t b0 = buf[off];
        const uint8_t is_cmd = (b0 >> 7) & 1u;
        const uint8_t has_next = (b0 >> 6) & 1u;
        const uint8_t pad = b0 & 0x3fu;
        const uint8_t mux = buf[off + 1];
        const uint16_t plen = bce_be16(buf + off + 2);
        const size_t hdr = BABYLON_QMAP_HDR_LEN + (has_next ? BABYLON_QMAPV5_CSUM_LEN : 0u);
        size_t trl = (qmap_mode == BABYLON_QMAP_MODE_V4 && !has_next) ? BABYLON_QMAPV4_DL_CSUM_LEN : 0u;
        if (trl && off + hdr + plen == len) trl = 0u; /* accept trailer-less QMAP frame cleanly */
        if (!plen || off + hdr + plen + trl > len) break;
        if (!is_cmd && plen > pad) {
            const size_t ip_len = (size_t)plen - pad;
            const uint8_t *ip = buf + off + hdr;
            if (ip_len >= 20u) {
                const uint8_t ver = ip[0] >> 4;
                if (ver == 4u || (ver == 6u && ip_len >= 40u)) {
                    cb(ctx, mux, ip, ip_len);
                    delivered++;
                }
            }
        }
        off += hdr + plen + trl;
    }
    /* Fallback: if modem sent bare Raw-IP (WDA DAP=0), deliver directly */
    if (!delivered && len >= 20u) {
        const uint8_t ver = buf[0] >> 4;
        if ((ver == 4u && bce_be16(buf + 2) <= len) || (ver == 6u && len >= 40u)) {
            cb(ctx, 1u, buf, len);
            delivered = 1u;
        }
    }
    return delivered;
}

#ifdef __cplusplus
}
#endif
