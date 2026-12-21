/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Pure C11/C++17 protocol & SM8550 hardware constants for Xiaomi MIX Fold 3
 * (babylon, Qualcomm SM8550 / Snapdragon X70 MPSS) cellular bring-up.
 *
 * Strictly read-only UFS policy: RMTFS and TFTP NEVER write back to UFS
 * partitions (modemst1/modemst2/fsg/fsc/modem_a). All modem writes stay in RAM.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- SM8550 (babylon live_os3_fdt.dts verified) hardware addresses ---- */
#define BABYLON_SMEM_BASE               0x81d00000ull
#define BABYLON_SMEM_SIZE               0x00200000u
#define BABYLON_TCSR_MUTEX_3            0x01f43000ull
#define BABYLON_CMD_DB_BASE             0x81c60000ull
#define BABYLON_CMD_DB_SIZE             0x00020000u

/* MPSS reserved memory regions (babylon.dts) */
#define BABYLON_MPSS_BASE               0x8a800000ull
#define BABYLON_MPSS_SIZE               0x10800000ull
#define BABYLON_MPSS_DTB_BASE           0x9b000000ull
#define BABYLON_MPSS_DTB_SIZE           0x00080000ull
#define BABYLON_IPA_FW_BASE             0x9b080000ull
#define BABYLON_IPA_FW_SIZE             0x00010000ull
#define BABYLON_IPA_GSI_MEM_BASE        0x9b090000ull
#define BABYLON_IPA_GSI_MEM_SIZE        0x0000a000ull
#define BABYLON_MPSS_DSM_BASE           0xd4d00000ull
#define BABYLON_MPSS_DSM_SIZE           0x03300000ull

/* Unused 32 MiB cdsp_region@9c900000 (no-map, < 4 GiB) sub-carveouts */
#define BABYLON_RMTFS_BUF_BASE          0x9c900000ull
#define BABYLON_RMTFS_BUF_SIZE          0x00280000u   /* 2.5 MiB */
#define BABYLON_MODEM_META_BASE         0x9cc00000ull
#define BABYLON_MODEM_META_SIZE         0x00010000u   /* 64 KiB: DTB/Modem/IPA meta + SCM assign */
#define BABYLON_MODEM_META_DTB_OFF      0x0000u       /* 8 KiB */
#define BABYLON_MODEM_META_IMG_OFF      0x2000u       /* 16 KiB */
#define BABYLON_MODEM_META_IPA_OFF      0x6000u       /* 8 KiB */
#define BABYLON_MODEM_SCM_BLK_OFF       0x8000u       /* 8 KiB: assign block + ext args */
#define BABYLON_IPA_DMA_BASE            0x9cd00000ull
#define BABYLON_IPA_DMA_SIZE            0x00200000u   /* 2 MiB: GSI rings + TX/RX buffers */

/* PAS IDs (Linux qcom_q6v5_pas.c sm8550_mpss_resource + babylon DTS) */
#define BABYLON_PAS_MPSS                4u
#define BABYLON_PAS_IPA                 0x0fu
#define BABYLON_PAS_MPSS_DTB            0x26u

/* SMEM / SMP2P / GLINK / IPCC for MPSS (babylon live_os3_fdt.dts verified) */
#define BABYLON_MPSS_PID                1u
#define BABYLON_MPSS_IPCC_CLIENT        2u
#define BABYLON_MPSS_SMP2P_OUT          0x1acu  /* 428 */
#define BABYLON_MPSS_SMP2P_IN           0x1b3u  /* 435 */
#define BABYLON_MPSS_GLINK_DESC         478u
#define BABYLON_MPSS_GLINK_TX           479u
#define BABYLON_MPSS_GLINK_RX           480u
#define BABYLON_MPSS_GLINK_FIFO         0x4000u
#define BABYLON_MPSS_IPCRTR_INTENT_SZ   4096u
#define BABYLON_MPSS_IPCRTR_INTENT_CNT  8u

/* SM8550 IPA v5.5 MMIO (babylon live_os3_fdt.dts: qcom,ipa@3e00000 + cfg-offset 0x140000) */
#define BABYLON_IPA_REG_BASE            0x03f40000ull
#define BABYLON_IPA_REG_SIZE            0x00010000u
#define BABYLON_IPA_SHARED_BASE         0x03f50000ull
#define BABYLON_IPA_SHARED_SIZE         0x00005000u
#define BABYLON_IPA_GSI_BASE            0x03e04000ull
#define BABYLON_IPA_GSI_SIZE            0x000fc000u
#define BABYLON_IPA_IMEM_ADDR           0x146a8000u
#define BABYLON_IPA_IMEM_SIZE           0x00002000u
#define BABYLON_IPA_Q6_SMEM_SIZE        0x0000b000u
#define BABYLON_IPA_SPI                 654u
#define BABYLON_GSI_SPI                 432u

/* IPA v5.5 key register offsets from BABYLON_IPA_REG_BASE / BABYLON_IPA_GSI_BASE */
#define BABYLON_CIPA_FLAVOR_0           0x00000u
#define BABYLON_CIPA_COMP_CFG           0x00048u
#define BABYLON_CIPA_CLKON_CFG          0x00050u
#define BABYLON_CIPA_ROUTE              0x00054u
#define BABYLON_CIPA_SHARED_MEM_SIZE    0x0005cu
#define BABYLON_CIPA_QSB_MAX_WRITES     0x00070u
#define BABYLON_CIPA_QSB_MAX_READS      0x00074u
#define BABYLON_CIPA_LOCAL_PKT_PROC     0x00478u
#define BABYLON_CIPA_TX_CFG             0x00488u
#define BABYLON_CIPA_IDLE_IND_CFG       0x004a8u
#define BABYLON_CIPA_TIMERS_XO_DIV      0x004b0u
#define BABYLON_CIPA_TIMERS_PULSE_GRAN  0x004b4u
#define BABYLON_CIPA_SRC_RSRC_GRP_01    0x00500u
#define BABYLON_CIPA_SRC_RSRC_GRP_23    0x00504u
#define BABYLON_CIPA_SRC_RSRC_GRP_45    0x00508u
#define BABYLON_CIPA_DST_RSRC_GRP_01    0x00600u
#define BABYLON_CIPA_DST_RSRC_GRP_23    0x00604u
#define BABYLON_CIPA_DST_RSRC_GRP_45    0x00608u
#define BABYLON_CIPA_DST_RSRC_GRP_67    0x0060cu
#define BABYLON_CIPA_RSRC_STRIDE        0x00020u
#define BABYLON_CIPA_ENDP_INIT_CTRL     0x01000u
#define BABYLON_CIPA_ENDP_INIT_CFG      0x01008u
#define BABYLON_CIPA_ENDP_INIT_NAT      0x0100cu
#define BABYLON_CIPA_ENDP_INIT_HDR      0x01010u
#define BABYLON_CIPA_ENDP_INIT_HDR_EXT  0x01014u
#define BABYLON_CIPA_ENDP_INIT_HDR_MASK 0x01018u
#define BABYLON_CIPA_ENDP_INIT_MODE     0x01020u
#define BABYLON_CIPA_ENDP_INIT_AGGR     0x01024u
#define BABYLON_CIPA_ENDP_INIT_HOLB_EN  0x0102cu
#define BABYLON_CIPA_ENDP_INIT_DEAGGR   0x01034u
#define BABYLON_CIPA_ENDP_INIT_RSRC_GRP 0x01038u
#define BABYLON_CIPA_ENDP_INIT_SEQ      0x0103cu
#define BABYLON_CIPA_ENDP_STATUS        0x01040u
#define BABYLON_CIPA_ENDP_STRIDE        0x00080u
#define BABYLON_CIPA_IRQ_STTS           0x0c008u
#define BABYLON_CIPA_IRQ_EN             0x0c00cu
#define BABYLON_CIPA_IRQ_CLR            0x0c010u
#define BABYLON_CIPA_IRQ_SUSPEND_INFO   0x0c030u
#define BABYLON_CIPA_IRQ_SUSPEND_EN     0x0c050u
#define BABYLON_CIPA_IRQ_SUSPEND_CLR    0x0c070u

/* SM8550 IPA v5.5 AP<->Modem endpoints (coachz_ipa_v55.h / fuxi-endpoints.txt) */
#define BABYLON_IPA_EP_AP_CMD_TX        14u /* GSI ch 12, evt 0 */
#define BABYLON_IPA_EP_AP_LAN_RX        16u /* GSI ch 13, evt 1 */
#define BABYLON_IPA_EP_AP_MODEM_TX      2u  /* GSI ch 11, evt 2 */
#define BABYLON_IPA_EP_AP_MODEM_RX      24u /* GSI ch 1,  evt 3 (SM8550 phone MPSS: xigua/fuxi/babylon) */
#define BABYLON_IPA_EP_MODEM_AP_RX      22u /* TX status endpoint for AP_MODEM_TX */
#define BABYLON_IPA_GSI_CH_CMD          12u
#define BABYLON_IPA_GSI_EVT_CMD         0u
#define BABYLON_IPA_GSI_CH_LAN          13u
#define BABYLON_IPA_GSI_EVT_LAN         1u
#define BABYLON_IPA_GSI_CH_TX           11u
#define BABYLON_IPA_GSI_EVT_TX          2u
#define BABYLON_IPA_GSI_CH_RX           1u
#define BABYLON_IPA_GSI_EVT_RX          3u
#define BABYLON_APPS_SMMU_BASE          0x15000000ull
#define BABYLON_APPS_SMMU_SIZE          0x000d0000u
#define BABYLON_IPA_SMMU_SID0           0x4a0u
#define BABYLON_IPA_SMMU_SID1           0x4a2u

/* GSI v5.0 register offsets from BABYLON_IPA_GSI_BASE (coachz_ipa_v55.h) */
#define BABYLON_CGSI_INTER_EE_CH_MSK    0x0c01cu
#define BABYLON_CGSI_INTER_EE_EV_MSK    0x0c028u
#define BABYLON_CGSI_CH_CNTXT_0         0x14000u
#define BABYLON_CGSI_CH_CNTXT_1         0x14004u
#define BABYLON_CGSI_CH_CNTXT_2         0x14008u
#define BABYLON_CGSI_CH_CNTXT_3         0x1400cu
#define BABYLON_CGSI_CH_QOS             0x14048u
#define BABYLON_CGSI_CH_SCRATCH_0       0x1404cu
#define BABYLON_CGSI_CH_SCRATCH_1       0x14050u
#define BABYLON_CGSI_CH_SCRATCH_2       0x14054u
#define BABYLON_CGSI_CH_SCRATCH_3       0x14058u
#define BABYLON_CGSI_CH_STRIDE          0x00080u
#define BABYLON_CGSI_EV_CNTXT_0         0x1c000u
#define BABYLON_CGSI_EV_CNTXT_1         0x1c004u
#define BABYLON_CGSI_EV_CNTXT_2         0x1c008u
#define BABYLON_CGSI_EV_CNTXT_3         0x1c00cu
#define BABYLON_CGSI_EV_CNTXT_4         0x1c010u
#define BABYLON_CGSI_EV_CNTXT_8         0x1c020u
#define BABYLON_CGSI_EV_CNTXT_9         0x1c024u
#define BABYLON_CGSI_EV_CNTXT_10        0x1c028u
#define BABYLON_CGSI_EV_CNTXT_11        0x1c02cu
#define BABYLON_CGSI_EV_CNTXT_12        0x1c030u
#define BABYLON_CGSI_EV_CNTXT_13        0x1c034u
#define BABYLON_CGSI_EV_STRIDE          0x00080u
#define BABYLON_CGSI_CH_DB_0            0x24000u
#define BABYLON_CGSI_EV_DB_0            0x24800u
#define BABYLON_CGSI_STATUS             0x25000u
#define BABYLON_CGSI_CH_CMD             0x25008u
#define BABYLON_CGSI_EV_CMD             0x25010u
#define BABYLON_CGSI_HW_PARAM_2         0x25040u
#define BABYLON_CGSI_HW_PARAM_4         0x25050u
#define BABYLON_CGSI_TYPE_IRQ           0x25080u
#define BABYLON_CGSI_TYPE_IRQ_MSK       0x25088u
#define BABYLON_CGSI_SRC_CH_IRQ         0x25090u
#define BABYLON_CGSI_SRC_CH_IRQ_MSK     0x25094u
#define BABYLON_CGSI_SRC_CH_IRQ_CLR     0x25098u
#define BABYLON_CGSI_SRC_EV_IRQ         0x2509cu
#define BABYLON_CGSI_SRC_EV_IRQ_MSK     0x250a0u
#define BABYLON_CGSI_SRC_EV_IRQ_CLR     0x250a4u
#define BABYLON_CGSI_SRC_IEOB_IRQ       0x250a8u
#define BABYLON_CGSI_SRC_IEOB_IRQ_MSK   0x250acu
#define BABYLON_CGSI_SRC_IEOB_IRQ_CLR   0x250b0u
#define BABYLON_CGSI_GLOB_IRQ_STTS      0x25200u
#define BABYLON_CGSI_GLOB_IRQ_EN        0x25204u
#define BABYLON_CGSI_GLOB_IRQ_CLR       0x25208u
#define BABYLON_CGSI_GSI_IRQ_STTS       0x2520cu
#define BABYLON_CGSI_GSI_IRQ_EN         0x25210u
#define BABYLON_CGSI_GSI_IRQ_CLR        0x25214u
#define BABYLON_CGSI_INTSET             0x25220u
#define BABYLON_CGSI_ERROR_LOG          0x25240u
#define BABYLON_CGSI_ERROR_LOG_CLR      0x25244u

/* RPMh BCM command words for IPA power (CN0, MC0, IP0) */
#define BABYLON_BCM_KEEPALIVE_1         0x60004001u /* BCM_TCS_CMD(1,1,1,1) */
#define BABYLON_BCM_IPA_CLK_EN          0x60000001u /* BCM_TCS_CMD(1,1,0,1) */

/* SCM Memory Protection service (0x0c / 0x16) */
#define BABYLON_SCM_SVC_MP              0x0cu
#define BABYLON_SCM_MP_ASSIGN           0x16u
#define BABYLON_VMID_HLOS               0x03u
#define BABYLON_VMID_MSS_MSA            0x0fu
#define BABYLON_PERM_RW                 0x06u /* READ(4) | WRITE(2) */

/* QRTR local ports & service IDs */
#define BABYLON_QRTR_LOCAL_NODE         1u
#define BABYLON_PORT_SERVLOC            0x4001u
#define BABYLON_PORT_RMTFS              0x4002u
#define BABYLON_PORT_TFTP_V1            0x4003u
#define BABYLON_PORT_TFTP_V3            0x4004u
#define BABYLON_PORT_IPA_HOST           0x4005u
#define BABYLON_PORT_QMI_CLIENT         0x4020u /* DMS/UIM/NAS/IPA/DPM/WDA/WDS client */
#define BABYLON_PORT_TFTP_XFER_BASE     0x4010u

#define BABYLON_SVC_WDS                 0x0001u
#define BABYLON_SVC_DMS                 0x0002u
#define BABYLON_SVC_NAS                 0x0003u
#define BABYLON_SVC_UIM                 0x000bu
#define BABYLON_SVC_RMTFS               0x000eu
#define BABYLON_SVC_WDA                 0x001au
#define BABYLON_SVC_DPM                 0x002fu
#define BABYLON_SVC_IPA                 0x0031u
#define BABYLON_SVC_SERVLOC             0x0040u
#define BABYLON_SVC_TFTP                0x1000u

static inline uint16_t bm_le16(const uint8_t *p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
static inline uint32_t bm_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline void bm_put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void bm_put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static inline void bm_put64(uint8_t *p, uint64_t v) {
    bm_put32(p, (uint32_t)v);
    bm_put32(p + 4, (uint32_t)(v >> 32));
}

/* ---- SCM MP_ASSIGN (0x0c/0x16) layout builder ---- */
typedef struct BabylonScmAssignLayout {
    uint64_t mem_map_pa;
    uint64_t src_pa;
    uint64_t dst_pa;
    uint64_t ext_pa;
    uint32_t mem_map_sz;
    uint32_t src_sz;
    uint32_t dst_sz;
    uint32_t arginfo;
} BabylonScmAssignLayout;

/*
 * Builds the 64-byte-aligned SCM MP_ASSIGN block + 56-byte external args block
 * inside a <4 GiB scratch buffer (buf_va / buf_pa, >= 512 bytes).
 */
static inline void babylon_scm_build_assign(volatile uint8_t *buf_va, uint64_t buf_pa,
                                            uint64_t region_pa, uint64_t region_sz,
                                            const uint32_t *src_vmids, unsigned src_cnt,
                                            const uint32_t *dst_vmids, const uint32_t *dst_perms,
                                            unsigned dst_cnt, BabylonScmAssignLayout *out) {
    uint8_t tmp[384];
    memset(tmp, 0, sizeof(tmp));
    const uint32_t src_off = 0u;
    const uint32_t src_sz = src_cnt * 4u;
    const uint32_t map_off = (src_sz + 63u) & ~63u;
    const uint32_t map_sz = 16u;
    const uint32_t dst_off = map_off + 64u;
    const uint32_t dst_sz = dst_cnt * 24u;
    const uint32_t ext_off = (dst_off + dst_sz + 63u) & ~63u;

    for (unsigned i = 0; i < src_cnt; ++i) bm_put32(tmp + src_off + i * 4u, src_vmids[i]);
    bm_put64(tmp + map_off, region_pa);
    bm_put64(tmp + map_off + 8u, region_sz);
    for (unsigned i = 0; i < dst_cnt; ++i) {
        bm_put32(tmp + dst_off + i * 24u, dst_vmids[i]);
        bm_put32(tmp + dst_off + i * 24u + 4u, dst_perms[i]);
    }
    bm_put64(tmp + ext_off + 0u, src_sz);
    bm_put64(tmp + ext_off + 8u, buf_pa + dst_off);
    bm_put64(tmp + ext_off + 16u, dst_sz);
    bm_put64(tmp + ext_off + 24u, 0u);

    for (unsigned i = 0; i < ext_off + 56u; ++i) buf_va[i] = tmp[i];

    out->mem_map_pa = buf_pa + map_off;
    out->mem_map_sz = map_sz;
    out->src_pa = buf_pa + src_off;
    out->src_sz = src_sz;
    out->dst_pa = buf_pa + dst_off;
    out->dst_sz = dst_sz;
    out->ext_pa = buf_pa + ext_off;
    /* QCOM_SCM_ARGS(7, RO, VAL, RO, VAL, RO, VAL, VAL) */
    out->arginfo = 7u | (1u << 4) | (0u << 6) | (1u << 8) | (0u << 10) | (1u << 12) | (0u << 14) | (0u << 16);
}

/* ---- QMI TLV builder helpers ---- */
static inline int bm_qmi_tlv_put(uint8_t *buf, uint32_t cap, uint32_t *at, uint8_t type,
                                 const void *val, uint16_t len) {
    if (*at + 3u + len > cap) return -1;
    buf[(*at)++] = type;
    bm_put16(buf + *at, len);
    *at += 2u;
    if (len && val) memcpy(buf + *at, val, len);
    *at += len;
    return 0;
}

static inline uint32_t bm_qmi_finish(uint8_t *buf, uint8_t type, uint16_t txn, uint16_t msg, uint32_t total) {
    buf[0] = type;
    bm_put16(buf + 1, txn);
    bm_put16(buf + 3, msg);
    bm_put16(buf + 5, (uint16_t)(total - 7u));
    return total;
}

static inline void bm_qmi_put_result(uint8_t *buf, uint32_t cap, uint32_t *at, uint16_t res, uint16_t err) {
    uint8_t v[4];
    bm_put16(v, res);
    bm_put16(v + 2, err);
    bm_qmi_tlv_put(buf, cap, at, 0x02u, v, 4u);
}

/* ---- RMTFS (Service 0x0e) protocol ---- */
#define BABYLON_RMTFS_FILES             4u
#define BABYLON_RMTFS_SECTOR_SIZE       512u

static const char *const kBabylonRmtfsPaths[BABYLON_RMTFS_FILES] = {
    "/boot/modem_fs1", "/boot/modem_fs2", "/boot/modem_fsc", "/boot/modem_fsg"
};
static const char *const kBabylonRmtfsParts[BABYLON_RMTFS_FILES] = {
    "modemst1", "modemst2", "fsc", "fsg"
};

/* ---- IPA v5.5 QMI INIT_DRIVER (0x0021) builder ---- */
/*
 * Exact TLV IDs & SM8550 IPA v5.5 memory map from Linux v6.14
 * drivers/net/ipa/ipa_qmi.c, ipa_qmi_msg.c, data/ipa_data-v5.5.c.
 */
static inline uint32_t bm_ipa_build_init_driver_req(uint8_t *out, uint32_t cap, uint16_t txn, uint32_t mem_off) {
    uint32_t at = 7u;
    uint8_t v[16];
    /* TLV 0x10: platform_type = MSM_ANDROID (3) */
    bm_put32(v, 3u);
    bm_qmi_tlv_put(out, cap, &at, 0x10u, v, 4u);
    /* TLV 0x11: hdr_tbl_info (start, end inclusive) -> MODEM_HEADER 0x1708+0x240 */
    bm_put32(v, mem_off + 0x1708u);
    bm_put32(v + 4, mem_off + 0x1708u + 0x240u - 1u);
    bm_qmi_tlv_put(out, cap, &at, 0x11u, v, 8u);
    /* TLV 0x12: v4_route_tbl_info (start, modem_route_count - 1 = 10) -> V4_ROUTE 0x1528 */
    bm_put32(v, mem_off + 0x1528u);
    bm_put32(v + 4, 10u);
    bm_qmi_tlv_put(out, cap, &at, 0x12u, v, 8u);
    /* TLV 0x13: v6_route_tbl_info (start, 10) -> V6_ROUTE 0x1668 */
    bm_put32(v, mem_off + 0x1668u);
    bm_put32(v + 4, 10u);
    bm_qmi_tlv_put(out, cap, &at, 0x13u, v, 8u);
    /* TLV 0x14: v4_filter_tbl_start -> V4_FILTER 0x1308 */
    bm_put32(v, mem_off + 0x1308u);
    bm_qmi_tlv_put(out, cap, &at, 0x14u, v, 4u);
    /* TLV 0x15: v6_filter_tbl_start -> V6_FILTER 0x1408 */
    bm_put32(v, mem_off + 0x1408u);
    bm_qmi_tlv_put(out, cap, &at, 0x15u, v, 4u);
    /* TLV 0x16: modem_mem_info -> IPA_MEM_MODEM (0x3898, size 0x0d48) */
    bm_put32(v, mem_off + 0x3898u);
    bm_put32(v + 4, 0x0d48u);
    bm_qmi_tlv_put(out, cap, &at, 0x16u, v, 8u);
    /* TLV 0x17: ctrl_comm_dest_end_pt = AP_MODEM_RX (24) */
    bm_put32(v, BABYLON_IPA_EP_AP_MODEM_RX);
    bm_qmi_tlv_put(out, cap, &at, 0x17u, v, 4u);
    /* TLV 0x18: skip_uc_load = 0 (first boot) */
    v[0] = 0u;
    bm_qmi_tlv_put(out, cap, &at, 0x18u, v, 1u);
    /* TLV 0x19: hdr_proc_ctx_tbl_info -> MODEM_PROC_CTX 0x1b40+0xb20 */
    bm_put32(v, mem_off + 0x1b40u);
    bm_put32(v + 4, mem_off + 0x1b40u + 0xb20u - 1u);
    bm_qmi_tlv_put(out, cap, &at, 0x19u, v, 8u);
    /* TLV 0x1b: v4_hash_route_tbl_info -> V4_ROUTE_HASHED 0x1488, end=10 */
    bm_put32(v, mem_off + 0x1488u);
    bm_put32(v + 4, 10u);
    bm_qmi_tlv_put(out, cap, &at, 0x1bu, v, 8u);
    /* TLV 0x1c: v6_hash_route_tbl_info -> V6_ROUTE_HASHED 0x15c8, end=10 */
    bm_put32(v, mem_off + 0x15c8u);
    bm_put32(v + 4, 10u);
    bm_qmi_tlv_put(out, cap, &at, 0x1cu, v, 8u);
    /* TLV 0x1d: v4_hash_filter_tbl_start -> V4_FILTER_HASHED 0x1288 */
    bm_put32(v, mem_off + 0x1288u);
    bm_qmi_tlv_put(out, cap, &at, 0x1du, v, 4u);
    /* TLV 0x1e: v6_hash_filter_tbl_start -> V6_FILTER_HASHED 0x1388 */
    bm_put32(v, mem_off + 0x1388u);
    bm_qmi_tlv_put(out, cap, &at, 0x1eu, v, 4u);
    /* TLV 0x1f: hw_stats_quota_base_addr -> STATS_QUOTA_MODEM 0x2868 */
    bm_put32(v, mem_off + 0x2868u);
    bm_qmi_tlv_put(out, cap, &at, 0x1fu, v, 4u);
    /* TLV 0x20: hw_stats_quota_size -> mem_off + 0x60 */
    bm_put32(v, mem_off + 0x60u);
    bm_qmi_tlv_put(out, cap, &at, 0x20u, v, 4u);
    /* TLV 0x21: hw_stats_drop_base_addr -> STATS_DROP 0x3870 */
    bm_put32(v, mem_off + 0x3870u);
    bm_qmi_tlv_put(out, cap, &at, 0x21u, v, 4u);
    /* TLV 0x22: hw_stats_drop_size -> mem_off + 0x20 */
    bm_put32(v, mem_off + 0x20u);
    bm_qmi_tlv_put(out, cap, &at, 0x22u, v, 4u);
    return bm_qmi_finish(out, 0x00u, txn, 0x0021u, at);
}

/* ---- QMI Data Control Plane: DPM Open Port, WDA Set Data Format, WDS Dial/Settings ---- */
#define BABYLON_DPM_OPEN_PORT           0x0020u
#define BABYLON_WDA_SET_DATA_FORMAT     0x0020u
#define BABYLON_WDS_START_NET           0x0020u
#define BABYLON_WDS_STOP_NET            0x0021u
#define BABYLON_WDS_GET_SETTINGS        0x002du
#define BABYLON_WDS_SET_IP_FAMILY       0x004du
#define BABYLON_WDS_BIND_MUX            0x00a2u

#define BABYLON_QMI_EP_EMBEDDED         4u
#define BABYLON_QMI_EP_IFACE_1          1u
#define BABYLON_QMI_LLP_RAW_IP          2u
#define BABYLON_QMI_DAP_QMAP            5u
#define BABYLON_QMI_DAP_QMAPV4          8u
#define BABYLON_QMI_DAP_QMAPV5          9u

/* GSI v5.0 TRE encoder: {addr le64, len_or_opcode le16, 0, flags le32} */
static inline void bm_gsi_tre_fill(uint8_t tre[16], uint64_t addr, uint16_t len_or_op,
                                   int is_cmd, int last, int bei) {
    bm_put64(tre + 0, addr);
    bm_put16(tre + 8, len_or_op);
    bm_put16(tre + 10, 0u);
    uint32_t flags = (is_cmd ? 0x3u : 0x2u) << 16; /* RE_IMMD_CMD=3, RE_XFER=2 */
    flags |= last ? (0x200u | (bei ? 0x400u : 0u)) : 0x1u; /* IEOT | BEI | CHAIN */
    bm_put32(tre + 12, flags);
}

static inline uint32_t bm_dpm_build_open_port(uint8_t *out, uint32_t cap, uint16_t txn) {
    uint32_t at = 7u;
    uint8_t port[17];
    port[0] = 1u; /* 1 hardware data port */
    bm_put32(port + 1, BABYLON_QMI_EP_EMBEDDED);
    bm_put32(port + 5, BABYLON_QMI_EP_IFACE_1);
    bm_put32(port + 9, BABYLON_IPA_EP_AP_MODEM_TX);  /* modem RX = AP_MODEM_TX (2) */
    bm_put32(port + 13, BABYLON_IPA_EP_AP_MODEM_RX); /* modem TX = AP_MODEM_RX (24) */
    bm_qmi_tlv_put(out, cap, &at, 0x11u, port, (uint16_t)sizeof(port));
    return bm_qmi_finish(out, 0x00u, txn, BABYLON_DPM_OPEN_PORT, at);
}

/* ---- QMI UIM Change Provisioning Session (0x0038) builder ---- */
#define BABYLON_UIM_CHANGE_SESSION      0x0038u
static inline uint32_t bm_uim_build_change_session(uint8_t *out, uint32_t cap, uint16_t txn,
                                                   uint8_t session_type, uint8_t activate,
                                                   uint8_t slot_1based, const uint8_t *aid, uint8_t aid_len) {
    if (!aid || !aid_len || aid_len > 32u) return 0u;
    uint32_t at = 7u;
    const uint8_t sc[2] = {session_type, activate};
    if (bm_qmi_tlv_put(out, cap, &at, 0x01u, sc, 2u)) return 0u;
    uint8_t ai[34];
    ai[0] = slot_1based;
    ai[1] = aid_len;
    memcpy(ai + 2, aid, aid_len);
    if (bm_qmi_tlv_put(out, cap, &at, 0x10u, ai, (uint16_t)(2u + aid_len))) return 0u;
    return bm_qmi_finish(out, 0x00u, txn, BABYLON_UIM_CHANGE_SESSION, at);
}

static inline uint32_t bm_wda_build_set_data_format(uint8_t *out, uint32_t cap, uint16_t txn, uint32_t dap) {
    uint32_t at = 7u;
    uint8_t v[8];
    const uint8_t qos = 0u;
    bm_qmi_tlv_put(out, cap, &at, 0x10u, &qos, 1u);
    bm_put32(v, BABYLON_QMI_LLP_RAW_IP); bm_qmi_tlv_put(out, cap, &at, 0x11u, v, 4u);
    bm_put32(v, dap);                    bm_qmi_tlv_put(out, cap, &at, 0x12u, v, 4u);
    bm_put32(v, dap);                    bm_qmi_tlv_put(out, cap, &at, 0x13u, v, 4u);
    bm_put32(v, 1u);                     bm_qmi_tlv_put(out, cap, &at, 0x15u, v, 4u); /* DL max datagrams */
    bm_put32(v, 2048u);                  bm_qmi_tlv_put(out, cap, &at, 0x16u, v, 4u); /* DL max bytes */
    bm_put32(v, 1u);                     bm_qmi_tlv_put(out, cap, &at, 0x1bu, v, 4u); /* UL max datagrams */
    bm_put32(v, 2048u);                  bm_qmi_tlv_put(out, cap, &at, 0x1cu, v, 4u); /* UL max bytes */
    bm_put32(v, BABYLON_QMI_EP_EMBEDDED); bm_put32(v + 4, BABYLON_QMI_EP_IFACE_1);
    bm_qmi_tlv_put(out, cap, &at, 0x17u, v, 8u);
    return bm_qmi_finish(out, 0x00u, txn, BABYLON_WDA_SET_DATA_FORMAT, at);
}

static inline uint32_t bm_wds_build_bind_mux(uint8_t *out, uint32_t cap, uint16_t txn, uint8_t mux_id) {
    uint32_t at = 7u;
    uint8_t v[8];
    bm_put32(v, BABYLON_QMI_EP_EMBEDDED); bm_put32(v + 4, BABYLON_QMI_EP_IFACE_1);
    bm_qmi_tlv_put(out, cap, &at, 0x10u, v, 8u);
    bm_qmi_tlv_put(out, cap, &at, 0x11u, &mux_id, 1u);
    bm_put32(v, 1u); /* client_type = tethered/tethered-embedded (1) */
    bm_qmi_tlv_put(out, cap, &at, 0x13u, v, 4u);
    return bm_qmi_finish(out, 0x00u, txn, BABYLON_WDS_BIND_MUX, at);
}

static inline uint32_t bm_wds_build_set_ip_family(uint8_t *out, uint32_t cap, uint16_t txn, uint8_t fam) {
    uint32_t at = 7u;
    bm_qmi_tlv_put(out, cap, &at, 0x01u, &fam, 1u);
    return bm_qmi_finish(out, 0x00u, txn, BABYLON_WDS_SET_IP_FAMILY, at);
}

static inline uint32_t bm_wds_build_start_net(uint8_t *out, uint32_t cap, uint16_t txn, const char *apn) {
    uint32_t at = 7u;
    if (apn && apn[0]) {
        bm_qmi_tlv_put(out, cap, &at, 0x14u, apn, (uint16_t)strlen(apn));
    }
    uint8_t ipf = 4u; /* IPv4 */
    bm_qmi_tlv_put(out, cap, &at, 0x19u, &ipf, 1u);
    return bm_qmi_finish(out, 0x00u, txn, BABYLON_WDS_START_NET, at);
}

static inline uint32_t bm_wds_build_stop_net(uint8_t *out, uint32_t cap, uint16_t txn, uint32_t pkt_handle) {
    uint32_t at = 7u;
    uint8_t v[4];
    bm_put32(v, pkt_handle);
    bm_qmi_tlv_put(out, cap, &at, 0x01u, v, 4u);
    return bm_qmi_finish(out, 0x00u, txn, BABYLON_WDS_STOP_NET, at);
}

static inline uint32_t bm_wds_build_get_settings(uint8_t *out, uint32_t cap, uint16_t txn) {
    uint32_t at = 7u;
    uint8_t v[4];
    /* Request IPv4 addr, gateway, subnet, primary/secondary DNS, MTU */
    bm_put32(v, 0x0000e318u);
    bm_qmi_tlv_put(out, cap, &at, 0x10u, v, 4u);
    return bm_qmi_finish(out, 0x00u, txn, BABYLON_WDS_GET_SETTINGS, at);
}

typedef struct BabylonWdsIpConfig {
    uint32_t ipv4;     /* host-order QMI IPv4 (MSB = first octet) */
    uint32_t gateway;
    uint32_t netmask;
    uint32_t dns1;
    uint32_t dns2;
    uint32_t mtu;
    uint8_t  valid;
} BabylonWdsIpConfig;

static inline void bm_wds_parse_settings(const uint8_t *sdu, uint32_t len, BabylonWdsIpConfig *cfg) {
    if (!sdu || !cfg || len < 7u) return;
    const uint32_t body = bm_le16(sdu + 5);
    if (7u + body > len) return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->mtu = 1460u;
    for (uint32_t at = 7u; at + 3u <= 7u + body;) {
        const uint8_t t = sdu[at];
        const uint16_t l = bm_le16(sdu + at + 1);
        if (at + 3u + l > 7u + body) break;
        const uint8_t *v = sdu + at + 3u;
        if (l >= 4u) {
            if (t == 0x1eu) { cfg->ipv4 = bm_le32(v); cfg->valid = 1u; }
            else if (t == 0x20u) cfg->gateway = bm_le32(v);
            else if (t == 0x21u) cfg->netmask = bm_le32(v);
            else if (t == 0x15u) cfg->dns1 = bm_le32(v);
            else if (t == 0x16u) cfg->dns2 = bm_le32(v);
            else if (t == 0x29u) cfg->mtu = bm_le32(v);
        }
        at += 3u + l;
    }
}

#ifdef __cplusplus
}
#endif
