// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi MIX Fold 3 (babylon, SM8550 / Snapdragon X70 MPSS) cellular bring-up.
//
// Runtime-controlled via sysctl kern.unixnu_babylon_modem:
//   probe    - read-only audit of modemst1/2/fsc/fsg, modem_a FAT, cmd-db rails
//   ipaprobe - vote CN0/MC0/IP0 and read SM8550 IPA v5.5 regs (0x03f40000 + 0x5c)
//   ipafw    - PAS-load ipa_fws (PAS 0x0f) + read IPA v5.5 regs
//   ipasetup - SMMU bypass (0x4a0/0x4a2) + IPA v5.5 cfg + GSI v5.0 ch/ev rings
//   boot     - cold-boot MPSS + RO RMTFS + RO TFTP + ServLoc + IPA host + QMI UIM/DMS/NAS
//   ipaqmi   - send IPA 0x21 INIT_DRIVER to modem 0x31
//   online   - send QMI DMS Set Operating Mode = Online (0)
//   query    - re-query QMI UIM/DMS/NAS + dump remote QRTR services
//   nic      - create native macOS Ethernet NIC (en1) with in-kernel ARP responder
//   dial[:apn] - attach en1 + IPA setup + DPM/WDA/WDS data call + parse IPv4/GW/DNS/MTU
//   hangup   - WDS Stop Network Interface + drop en1 link
//   stop     - clean hangup + SMP2P stop + PAS shutdown (4, 0x26, 0x0f)
//
// Strictly read-only UFS policy: no UFS write path exists in this file.
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLocks.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <sys/errno.h>
#include <sys/kpi_mbuf.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include "AppsSmmuLock.h"

extern "C" {
#include "BabylonModemProto.h"
#include "BabylonCellEth.h"
#include "SmmuBypass.h"
#include "QcomGlink.h"
#include "QcomMdt.h"
#include "QcomQrtr.h"
#include "QcomRpmh.h"
#include "QcomScm.h"
#include "ShengScm.h"
#include "QcomSmem.h"
#include "QcomSmp2p.h"

int sheng_fw_open(const char *path, void **handle, uint64_t *size);
int sheng_fw_read(void *handle, uint64_t offset, void *to, size_t length);
void sheng_fw_close(void *handle);
int sheng_fw_modem_fat_open(const char *relpath, void **handle, uint64_t *size);
int sheng_fw_modem_fat_read(void *handle, uint64_t offset, void *to, size_t length);
void sheng_fw_modem_fat_close(void *handle);

bool sheng_adsp_is_ready(void);
void sheng_adsp_ipcc_register_mpss(void (*cb)(uint32_t signal));
void sheng_adsp_ipcc_ring(uint32_t client, uint32_t signal);
int sheng_adsp_qmp_send(const char *msg);
int sheng_adsp_rpmh_vote(const uint32_t *addrs, const uint32_t *vals, unsigned count);

bool babylon_cellular_nic_create(int (*output)(mbuf_t));
void babylon_cellular_nic_link(bool up);
bool babylon_cellular_nic_rx_frame(const uint8_t *frame, size_t len);
int armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *) __attribute__((weak_import));

int native_ufs_part_find(const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks) __attribute__((weak_import));
int native_ufs_part_read(uint32_t lun, uint64_t lba, uint32_t blocks, void *dst) __attribute__((weak_import));
}

namespace {

enum Stage {
    StIdle = 0,
    StProbed = 1,
    StRmtfsLoaded = 2,
    StAssigned = 3,
    StSmp2p = 4,
    StLoadState = 5,
    StRails = 6,
    StDtb = 7,
    StModemLoaded = 8,
    StModemReset = 9,
    StReady = 10,
    StGlink = 11,
    StQrtrUp = 12,
};

constexpr uint32_t kEvSmp2p = 1u << 0;
constexpr uint32_t kEvGlink = 1u << 1;
constexpr uint32_t kEvCmd   = 1u << 2;
constexpr uint32_t kEvIpa   = 1u << 3;
constexpr uint32_t kFatal   = 1u << 0;
constexpr uint32_t kReady   = 1u << 1;

// DMA carveouts inside BABYLON_IPA_DMA_BASE (0x9cd00000, 2 MiB, 64 KiB aligned, <4 GiB)
constexpr uint32_t kDmaTreTx   = 0x00000u; // 512 * 16 = 8 KiB (ch 11 AP_MODEM_TX)
constexpr uint32_t kDmaEvtTx   = 0x02000u; // 512 * 16 = 8 KiB (evt 2)
constexpr uint32_t kDmaTreCmd  = 0x04000u; // 256 * 16 = 4 KiB (ch 12 AP_COMMAND_TX)
constexpr uint32_t kDmaEvtCmd  = 0x05000u; // 256 * 16 = 4 KiB (evt 0)
constexpr uint32_t kDmaTreLan  = 0x06000u; // 256 * 16 = 4 KiB (ch 13 AP_LAN_RX)
constexpr uint32_t kDmaEvtLan  = 0x07000u; // 256 * 16 = 4 KiB (evt 1)
constexpr uint32_t kDmaTreRx   = 0x08000u; // 256 * 16 = 4 KiB (ch 1  AP_MODEM_RX)
constexpr uint32_t kDmaEvtRx   = 0x09000u; // 256 * 16 = 4 KiB (evt 3)
constexpr uint32_t kDmaZero    = 0x10000u; // 8 KiB zero buffer
constexpr uint32_t kDmaCmdPl   = 0x12000u; // 256 * 32 = 8 KiB command payload pool
constexpr uint32_t kDmaTbl     = 0x14000u; // 512 B filter/route table (128B aligned)
constexpr uint32_t kDmaLanBuf  = 0x20000u; // 32 * 8 KiB = 256 KiB (AP_LAN_RX)
constexpr uint32_t kDmaRxBuf   = 0x60000u; // 128 * 8 KiB = 1 MiB (AP_MODEM_RX)
constexpr uint32_t kDmaTxBuf   = 0x160000u; // 256 * 2 KiB = 512 KiB (AP_MODEM_TX)
constexpr uint32_t kLanBufCnt  = 32u;
constexpr uint32_t kRxBufCnt   = 128u;
constexpr uint32_t kTxSlotCnt  = 256u;
constexpr uint32_t kRxBufSz    = 8192u;
constexpr uint32_t kRxSkbPad   = 64u;
constexpr uint32_t kTxSlotSz   = 2048u;

struct Window {
    IOMemoryMap *map;
    volatile uint8_t *va;
    uint64_t size;
};

static bool mapWin(Window &w, uint64_t base, uint64_t size, IOOptionBits cache = kIOMapInhibitCache) {
    if (w.va) return true;
    const uint64_t granule = PAGE_SIZE;
    const uint64_t offset = base & (granule - 1u);
    const uint64_t span = (size + offset + granule - 1u) & ~(granule - 1u);
    IODeviceMemory *mem = IODeviceMemory::withRange(base - offset, span);
    w.map = mem ? mem->map(kIOMapAnywhere | cache) : nullptr;
    if (mem) mem->release();
    w.va = w.map ? reinterpret_cast<volatile uint8_t *>(w.map->getVirtualAddress() + offset) : nullptr;
    w.size = w.va ? size : 0;
    return w.va != nullptr;
}

static void unmapWin(Window &w) {
    if (w.map) w.map->release();
    w = {};
}

static inline uint32_t rd32(const Window &w, uint64_t off) {
    return *reinterpret_cast<volatile uint32_t *>(w.va + off);
}
static inline void wr32(const Window &w, uint64_t off, uint32_t v) {
    *reinterpret_cast<volatile uint32_t *>(w.va + off) = v;
    __asm__ volatile("dsb sy" ::: "memory");
}

struct ScmRes {
    int64_t x0;
    uint64_t x1;
};

static ScmRes doScm(uint32_t svc, uint32_t cmd, uint32_t arginfo,
                    uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
    ScmRes res = {-1, 0};
    for (unsigned busy = 0; busy < 60; ++busy) {
        uint64_t fn = qcom_scm_fn(svc, cmd), session = 0;
        unsigned resumes = 0;
        sheng_scm_lock();
        for (;;) {
            register uint64_t x0 __asm__("x0") = fn, x1 __asm__("x1") = arginfo, x2 __asm__("x2") = a0, x3 __asm__("x3") = a1;
            register uint64_t x4 __asm__("x4") = a2, x5 __asm__("x5") = a3, x6 __asm__("x6") = session, x7 __asm__("x7") = 0;
            __asm__ volatile("smc #0"
                             : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
                             :
                             : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
            res = {(int64_t)x0, x1};
            if ((int64_t)x0 != QCOM_SCM_INTERRUPTED || ++resumes > 100000u) break;
            fn = QCOM_SCM_INTERRUPTED;
            session = x6;
        }
        sheng_scm_unlock();
        if (res.x0 != QCOM_SCM_V2_EBUSY) break;
        IOSleep(30);
    }
    return res;
}

static inline bool scmOk(ScmRes r) { return r.x0 == 0 && r.x1 == 0; }

struct RmtfsFile {
    uint8_t *data;
    uint64_t size;
    uint32_t lun;
    uint64_t first;
    uint64_t blocks;
    bool present;
    bool open;
};

struct TftpXfer {
    bool active;
    bool is_write;
    uint32_t local_port;
    uint32_t remote_node;
    uint32_t remote_port;
    void *fat_handle;
    uint64_t file_size;
    uint64_t seek;
    uint64_t limit;
    uint32_t blksize;
    uint32_t windowsize;
    uint16_t next_block;
    bool eof_sent;
};

struct ModemState {
    IOLock *lock;
    IOLock *tx_lock;
    bool thread_started;
    volatile uint32_t pending_ev;
    volatile uint32_t req_cmd; // 1=probe,2=ipaprobe,3=ipafw,4=boot,5=ipaqmi,6=online,7=query,8=ipasetup,9=nic,10=dial,11=hangup,12=stop
    char req_apn[64];

    int32_t stage;
    int32_t last_err;
    int64_t last_scm_x0;
    uint64_t last_scm_x1;
    char note[128];

    // Probe telemetry
    uint32_t part_mask;
    uint32_t part_kb[BABYLON_RMTFS_FILES];
    uint32_t fw_mask; // bit0=dtb, bit1=modem, bit2=ipa_fws, bit3=modemr.jsn
    uint32_t dtb_segs, modem_segs, ipa_segs;
    uint32_t cmd_db_mask; // bit0=cx,1=mss,2=CN0,3=MC0,4=IP0
    uint32_t addr_cx, val_cx, addr_mss, val_mss;
    uint32_t addr_cn0, addr_mc0, addr_ip0;

    // IPA v5.5 / GSI v5.0 telemetry & ring state
    bool ipa_voted;
    bool ipa_fw_loaded;
    bool ipa_regs_ok;
    bool ipa_smmu_ok;
    bool ipa_data_ready;
    bool ipa_irqs_attached;
    uint32_t ipa_flavor0;
    uint32_t ipa_shared_reg;
    uint32_t ipa_mem_off;
    uint32_t ipa_mem_sz;
    uint32_t gsi_status;
    uint32_t gsi_hw2, gsi_hw4;
    uint32_t ipa_qmi_20, ipa_qmi_21, ipa_qmi_35, ipa_qmi_22;
    uint32_t ipa_ind_node, ipa_ind_port;
    uint16_t ipa_qmi_21_err;
    uint32_t cmd_ev_hw;
    uint32_t gsi_type_en, gsi_ieob_en;
    volatile uint32_t gsi_irqs, ipa_irqs;
    uint32_t cmd_tre_idx, cmd_ev_idx;
    uint32_t lan_tre_idx, lan_ev_idx, lan_out;
    uint32_t tx_tre_idx, tx_ev_idx, tx_out;
    uint32_t rx_tre_idx, rx_ev_idx, rx_out;
    uint16_t rx_tre_buf[256];
    uint16_t rx_free[kRxBufCnt];
    uint32_t rx_free_cnt;
    uint16_t lan_tre_buf[256];
    uint16_t lan_free[kLanBufCnt];
    uint32_t lan_free_cnt;

    // MPSS windows & IPC
    bool mem_assigned;
    Window smem_w, mutex_w, rmtfs_w, meta_w, ipa_reg_w, ipa_shared_w, ipa_gsi_w, ipa_dma_w;
    QcomSmem smem;
    QcomSmemPartition part;
    QcomSmp2p p2p;
    int stop_entry;
    int ipa_p2p_entry;
    volatile uint32_t slave_bits;
    uint32_t ipcc_irqs;
    uint32_t ready_ms;

    QcomGlink glink;
    QcomGlinkChannel *ipcrtr;
    bool glink_started;
    QcomQrtr qrtr;
    uint8_t *ipcrtr_storage;

    // RMTFS & TFTP state (strictly RO UFS)
    RmtfsFile rmtfs[BABYLON_RMTFS_FILES];
    uint32_t rmtfs_opens, rmtfs_reads, rmtfs_writes, rmtfs_allocs, rmtfs_errs;
    TftpXfer tftp_xfers[4];
    uint32_t tftp_reqs, tftp_ans, tftp_reads, tftp_writes, tftp_miss;
    uint32_t servloc_reqs, servloc_ans;

    // QMI client & data call state
    uint16_t qmi_txn;
    bool initial_queried;
    uint32_t qmi_rx_cnt;
    uint16_t wait_txn, wait_msg;
    bool wait_done;
    uint16_t wait_qmi_err;
    uint32_t wait_rsp_len;
    uint8_t *wait_rsp;

    int32_t dms_op_mode;       // -1 unknown, 0=online, 1=lpm, 5=persist
    int32_t uim_cards;
    int32_t uim_slot0_state;   // 0=absent, 1=present
    int32_t uim_slot1_state;
    int32_t uim_app0_state;    // 7=ready
    int32_t uim_app1_state;
    uint8_t uim_usim_slot;     // 1-based slot carrying USIM (type 2)
    uint8_t uim_usim_aid_len;
    uint8_t uim_usim_aid[32];
    bool    uim_prov_sent;
    int32_t dpm_rc, wda_rc, bind_rc;
    int32_t nas_reg_state;     // 0=not reg, 1=registered
    uint16_t nas_mcc, nas_mnc;
    uint8_t nas_rat;           // 4=GSM,5=UMTS,8=LTE,12=NR5G
    int16_t nas_rsrp;
    char imei[24];
    char plmn[32];

    // Cellular virtual Ethernet NIC (en1) & data session
    bool nic_created;
    bool nic_link_up;
    int qmap_mode;             // BABYLON_QMAP_MODE_V4 default, negotiated via WDA
    uint32_t wda_ul_dap, wda_dl_dap;
    uint32_t wds_pkt_handle;
    BabylonWdsIpConfig ip_cfg;
    uint32_t cell_tx_pkts, cell_tx_drops, cell_rx_pkts, cell_rx_frames, cell_arp_replies;
    uint32_t rx_last_len, rx_peek0, rx_peek1;

    // Scratch buffers kept off kernel stacks (large arrays heap-allocated via IOMallocData)
    QcomMdtImage mdt_scratch;
    uint8_t *qmi_rsp;
    uint8_t *tftp_buf;
    uint8_t *fw_chunk;
    uint8_t *tx_frame;
    uint8_t *rx_eth;
};

static ModemState *gM;

static void setNote(const char *s) {
    if (!gM) return;
    strlcpy(gM->note, s ? s : "", sizeof(gM->note));
}

static void failStep(int st, int err, const char *msg) {
    if (!gM) return;
    gM->stage = -st;
    gM->last_err = err;
    setNote(msg);
    IOLog("[bm] fail st=%d err=%d %s scm=%lld/%#llx\n",
          st, err, msg ? msg : "", (long long)gM->last_scm_x0, (unsigned long long)gM->last_scm_x1);
}

static void wakeThread(uint32_t ev) {
    if (!gM) return;
    __atomic_fetch_or(&gM->pending_ev, ev, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&gM->pending_ev);
}

static void mpssIpccCallback(uint32_t signal) {
    if (!gM) return;
    __atomic_fetch_add(&gM->ipcc_irqs, 1u, __ATOMIC_RELAXED);
    if (signal == QCOM_IPCC_SIGNAL_SMP2P) wakeThread(kEvSmp2p);
    else if (signal == QCOM_IPCC_SIGNAL_GLINK_QMP) wakeThread(kEvGlink);
}

static void kickMpssSmp2p() { sheng_adsp_ipcc_ring(BABYLON_MPSS_IPCC_CLIENT, QCOM_IPCC_SIGNAL_SMP2P); }
static void kickMpssGlink(void *) { sheng_adsp_ipcc_ring(BABYLON_MPSS_IPCC_CLIENT, QCOM_IPCC_SIGNAL_GLINK_QMP); }

static bool lockSmem() {
    for (unsigned i = 0; i < 1000; ++i) {
        wr32(gM->mutex_w, 0, 1);
        if (rd32(gM->mutex_w, 0) == 1) return true;
        IODelay(10);
    }
    return false;
}
static void unlockSmem() { wr32(gM->mutex_w, 0, 0); }

static int allocSmemItem(uint16_t id, uint32_t sz) {
    if (!lockSmem()) return -16;
    const int rc = qcom_smem_alloc(&gM->smem, &gM->part, id, sz);
    unlockSmem();
    return rc == QcomSmemExists ? 0 : rc;
}

static volatile uint8_t *findSmemItem(uint16_t id, uint32_t *sz) {
    uint32_t at = 0, bytes = 0;
    if (qcom_smem_find(&gM->smem, &gM->part, id, &at, &bytes)) return nullptr;
    if (sz) *sz = bytes;
    return gM->smem_w.va + at;
}

static bool lookupCmdDb() {
    Window db = {};
    if (!mapWin(db, BABYLON_CMD_DB_BASE, BABYLON_CMD_DB_SIZE)) return false;
    uint8_t *copy = static_cast<uint8_t *>(IOMallocData(BABYLON_CMD_DB_SIZE));
    if (!copy) { unmapWin(db); return false; }
    for (uint32_t i = 0; i < BABYLON_CMD_DB_SIZE; i += 4) {
        const uint32_t w = rd32(db, i);
        memcpy(copy + i, &w, 4);
    }
    unmapWin(db);

    QcomRpmhResource r = {};
    uint32_t idx = 0;
    gM->cmd_db_mask = 0;
    if (!qcom_cmd_db_find(copy, BABYLON_CMD_DB_SIZE, "cx.lvl", &r) && !qcom_rpmh_level_index(&r, 0xffffffffu, &idx)) {
        gM->addr_cx = r.address; gM->val_cx = idx; gM->cmd_db_mask |= 1u << 0;
    }
    if (!qcom_cmd_db_find(copy, BABYLON_CMD_DB_SIZE, "mss.lvl", &r) && !qcom_rpmh_level_index(&r, 0xffffffffu, &idx)) {
        gM->addr_mss = r.address; gM->val_mss = idx; gM->cmd_db_mask |= 1u << 1;
    }
    if (!qcom_cmd_db_find(copy, BABYLON_CMD_DB_SIZE, "CN0", &r)) { gM->addr_cn0 = r.address; gM->cmd_db_mask |= 1u << 2; }
    if (!qcom_cmd_db_find(copy, BABYLON_CMD_DB_SIZE, "MC0", &r)) { gM->addr_mc0 = r.address; gM->cmd_db_mask |= 1u << 3; }
    if (!qcom_cmd_db_find(copy, BABYLON_CMD_DB_SIZE, "IP0", &r)) { gM->addr_ip0 = r.address; gM->cmd_db_mask |= 1u << 4; }
    IOFreeData(copy, BABYLON_CMD_DB_SIZE);
    return gM->cmd_db_mask == 0x1fu;
}

static int fwReadCb(void *ctx, uint64_t off, void *to, size_t len) {
    return sheng_fw_read(ctx, off, to, len);
}

static int scmAssignMem(uint64_t region_pa, uint64_t region_sz,
                        const uint32_t *src, unsigned src_cnt,
                        const uint32_t *dst, const uint32_t *perms, unsigned dst_cnt) {
    if (!mapWin(gM->meta_w, BABYLON_MODEM_META_BASE, BABYLON_MODEM_META_SIZE, kIOMapWriteCombineCache)) return -12;
    BabylonScmAssignLayout lay = {};
    babylon_scm_build_assign(gM->meta_w.va + BABYLON_MODEM_SCM_BLK_OFF,
                             BABYLON_MODEM_META_BASE + BABYLON_MODEM_SCM_BLK_OFF,
                             region_pa, region_sz, src, src_cnt, dst, perms, dst_cnt, &lay);
    __asm__ volatile("dsb sy" ::: "memory");
    ScmRes r = doScm(BABYLON_SCM_SVC_MP, BABYLON_SCM_MP_ASSIGN, lay.arginfo,
                     lay.mem_map_pa, lay.mem_map_sz, lay.src_pa, lay.ext_pa);
    gM->last_scm_x0 = r.x0;
    gM->last_scm_x1 = r.x1;
    return scmOk(r) ? 0 : -1;
}

static int pasLoadAndBoot(const char *fw_name, uint32_t pas_id,
                          uint64_t region_base, uint64_t region_size,
                          uint32_t meta_off, uint32_t meta_cap, bool do_reset) {
    void *hdl = nullptr;
    uint64_t fsz = 0;
    int rc = sheng_fw_open(fw_name, &hdl, &fsz);
    if (rc) return rc;
    QcomMdtImage &mdt = gM->mdt_scratch;
    bzero(&mdt, sizeof(mdt));
    rc = qcom_mdt_parse(&mdt, fsz, fwReadCb, hdl);
    if (rc) { sheng_fw_close(hdl); return -20 + rc; }
    const uint64_t msz = qcom_mdt_metadata_size(&mdt);
    if (!msz || msz > meta_cap) { sheng_fw_close(hdl); return -28; }
    if (!mapWin(gM->meta_w, BABYLON_MODEM_META_BASE, BABYLON_MODEM_META_SIZE, kIOMapWriteCombineCache)) {
        sheng_fw_close(hdl); return -12;
    }
    uint8_t *tmp = static_cast<uint8_t *>(IOMallocData((vm_size_t)msz));
    if (!tmp) { sheng_fw_close(hdl); return -12; }
    rc = qcom_mdt_metadata(&mdt, fwReadCb, hdl, tmp, msz);
    if (!rc) {
        volatile uint8_t *dst = gM->meta_w.va + meta_off;
        for (uint64_t i = 0; i < msz; ++i) dst[i] = tmp[i];
        __asm__ volatile("dsb sy" ::: "memory");
    }
    IOFreeData(tmp, (vm_size_t)msz);
    if (rc) { sheng_fw_close(hdl); return -29; }

    ScmRes r = doScm(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_INIT_IMAGE,
                     qcom_scm_args(2, QCOM_SCM_VAL, QCOM_SCM_RW, 0),
                     pas_id, BABYLON_MODEM_META_BASE + meta_off, 0, 0);
    gM->last_scm_x0 = r.x0; gM->last_scm_x1 = r.x1;
    if (!scmOk(r)) { sheng_fw_close(hdl); return -31; }

    if (mdt.relocatable) {
        r = doScm(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_MEM_SETUP,
                  qcom_scm_args(3, 0, 0, 0),
                  pas_id, region_base, qcom_mdt_span(&mdt), 0);
        gM->last_scm_x0 = r.x0; gM->last_scm_x1 = r.x1;
        if (!scmOk(r)) { sheng_fw_close(hdl); return -32; }
    }

    Window dstw = {};
    if (!mapWin(dstw, region_base, region_size, kIOMapWriteCombineCache)) {
        sheng_fw_close(hdl); return -12;
    }
    for (unsigned i = 0; i < mdt.count; ++i) {
        if (!mdt.segment[i].load) continue;
        uint64_t off = 0;
        if (qcom_mdt_place(&mdt, i, region_base, region_size, &off)) {
            unmapWin(dstw); sheng_fw_close(hdl); return -33;
        }
        uint64_t done = 0;
        while (done < mdt.segment[i].file_size) {
            const size_t n = (mdt.segment[i].file_size - done) > 65536u
                             ? 65536u : (size_t)(mdt.segment[i].file_size - done);
            if (sheng_fw_read(hdl, mdt.segment[i].file_offset + done, gM->fw_chunk, n)) {
                unmapWin(dstw); sheng_fw_close(hdl); return -34;
            }
            volatile uint8_t *p = dstw.va + off + done;
            for (size_t b = 0; b < n; ++b) p[b] = gM->fw_chunk[b];
            done += n;
        }
        if (mdt.segment[i].memory_size > mdt.segment[i].file_size) {
            volatile uint8_t *p = dstw.va + off + mdt.segment[i].file_size;
            const uint64_t zlen = mdt.segment[i].memory_size - mdt.segment[i].file_size;
            for (uint64_t b = 0; b < zlen; ++b) p[b] = 0;
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
    unmapWin(dstw);
    sheng_fw_close(hdl);

    if (do_reset) {
        r = doScm(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_AUTH_AND_RESET,
                  qcom_scm_args(1, 0, 0, 0), pas_id, 0, 0, 0);
        gM->last_scm_x0 = r.x0; gM->last_scm_x1 = r.x1;
        if (!scmOk(r)) return -35;
    }
    return 0;
}

// ---- Phase 1 Read-Only Probe ----
static void doProbe() {
    gM->part_mask = 0;
    for (unsigned i = 0; i < BABYLON_RMTFS_FILES; ++i) {
        uint32_t lun = 0; uint64_t first = 0, blocks = 0;
        if (native_ufs_part_find && native_ufs_part_find(kBabylonRmtfsParts[i], &lun, &first, &blocks)) {
            gM->part_mask |= 1u << i;
            gM->part_kb[i] = (uint32_t)(blocks * 4u);
        }
    }
    gM->fw_mask = 0;
    const char *fws[3] = {"modem:modem_dtb", "modem:modem", "modem:ipa_fws"};
    uint32_t *segs[3] = {&gM->dtb_segs, &gM->modem_segs, &gM->ipa_segs};
    for (unsigned i = 0; i < 3; ++i) {
        void *h = nullptr; uint64_t sz = 0;
        if (!sheng_fw_open(fws[i], &h, &sz)) {
            bzero(&gM->mdt_scratch, sizeof(gM->mdt_scratch));
            if (!qcom_mdt_parse(&gM->mdt_scratch, sz, fwReadCb, h)) {
                gM->fw_mask |= 1u << i;
                *segs[i] = gM->mdt_scratch.count;
            }
            sheng_fw_close(h);
        }
    }
    {
        void *h = nullptr; uint64_t sz = 0;
        if (!sheng_fw_modem_fat_open("image/modemr.jsn", &h, &sz)) {
            gM->fw_mask |= 1u << 3;
            sheng_fw_modem_fat_close(h);
        }
    }
    lookupCmdDb();
    if (gM->stage == StIdle) gM->stage = StProbed;
    setNote("ok");
}

// ---- IPA v5.5 Power + Register Probe (0x03f40000 + 0x5c!) ----
static void doIpaProbe(bool load_fw) {
    if (!sheng_adsp_is_ready()) { setNote("no_adsp"); return; }
    if ((gM->cmd_db_mask & 0x1cu) != 0x1cu) lookupCmdDb();
    if ((gM->cmd_db_mask & 0x1cu) != 0x1cu) { setNote("no_bcm"); return; }

    if (!gM->ipa_voted) {
        const uint32_t addrs[3] = {gM->addr_cn0, gM->addr_mc0, gM->addr_ip0};
        const uint32_t vals[3]  = {BABYLON_BCM_KEEPALIVE_1, BABYLON_BCM_KEEPALIVE_1, BABYLON_BCM_IPA_CLK_EN};
        const int rc = sheng_adsp_rpmh_vote(addrs, vals, 3);
        if (rc) { setNote("ipa_vote"); gM->last_err = rc; return; }
        gM->ipa_voted = true;
    }
    if (load_fw && !gM->ipa_fw_loaded) {
        const int rc = pasLoadAndBoot("modem:ipa_fws", BABYLON_PAS_IPA,
                                      BABYLON_IPA_FW_BASE, BABYLON_IPA_FW_SIZE,
                                      BABYLON_MODEM_META_IPA_OFF, 0x2000u, true);
        if (rc) { gM->last_err = rc; setNote("ipa_fw"); return; }
        gM->ipa_fw_loaded = true;
    }
    if (!mapWin(gM->ipa_reg_w, BABYLON_IPA_REG_BASE, BABYLON_IPA_REG_SIZE, kIOMapInhibitCache) ||
        !mapWin(gM->ipa_gsi_w, BABYLON_IPA_GSI_BASE, BABYLON_IPA_GSI_SIZE, kIOMapInhibitCache)) {
        setNote("ipa_map");
        return;
    }
    gM->ipa_flavor0 = rd32(gM->ipa_reg_w, BABYLON_CIPA_FLAVOR_0);
    gM->ipa_shared_reg = rd32(gM->ipa_reg_w, BABYLON_CIPA_SHARED_MEM_SIZE);
    gM->ipa_mem_off = ((gM->ipa_shared_reg >> 16) & 0xffffu) * 8u;
    gM->ipa_mem_sz  = (gM->ipa_shared_reg & 0xffffu) * 8u;
    gM->gsi_status  = rd32(gM->ipa_gsi_w, BABYLON_CGSI_STATUS);
    gM->ipa_regs_ok = true;
    setNote("ipa_ok");
}

// ---- QRTR Services: ServLoc (0x40), RMTFS (0x0e), TFTP (0x1000), IPA Host (0x31) ----
static int qrtrSendCb(void *, const uint8_t *pkt, uint32_t len) {
    if (!gM->ipcrtr || !gM->ipcrtr->up) return -1;
    return qcom_glink_send(&gM->glink, gM->ipcrtr, pkt, len) == QcomGlinkOk ? 0 : -1;
}

static void onServLocRx(void *, QcomQrtr *q, uint32_t port, uint32_t node, uint32_t from_port,
                        const uint8_t *data, uint32_t len) {
    static const char *const kModemSvcs[] = {"tms/servreg", "gps/gps_service", nullptr};
    static const QcomPdDomain kDomains[] = {{"msm/modem/root_pd", 180u, kModemSvcs}};
    gM->servloc_reqs++;
    const uint32_t n = qcom_servloc_answer(kDomains, 1, data, len, gM->qmi_rsp, 4096u);
    if (n && !qcom_qrtr_send_data(q, port, node, from_port, gM->qmi_rsp, n)) gM->servloc_ans++;
}

static void onRmtfsRx(void *, QcomQrtr *q, uint32_t port, uint32_t node, uint32_t from_port,
                      const uint8_t *data, uint32_t len) {
    QcomQmiMessage m;
    if (qcom_qmi_parse(data, len, &m) || m.type != QCOM_QMI_REQUEST) return;
    uint32_t at = 7u;
    uint16_t res = 0, err = 0;

    if (m.message == 1u) { // OPEN
        uint32_t plen = 0;
        const uint8_t *path = qcom_qmi_tlv(&m, 0x01u, &plen);
        uint32_t fid = 0;
        if (path) {
            while (plen && !path[plen - 1]) --plen;
            for (unsigned i = 0; i < BABYLON_RMTFS_FILES; ++i) {
                if (strlen(kBabylonRmtfsPaths[i]) == plen &&
                    !memcmp(kBabylonRmtfsPaths[i], path, plen) && gM->rmtfs[i].present) {
                    fid = i + 1u;
                    gM->rmtfs[i].open = true;
                    gM->rmtfs_opens++;
                    break;
                }
            }
        }
        if (!fid) { res = 1; err = 1; gM->rmtfs_errs++; }
        bm_qmi_put_result(gM->qmi_rsp, 4096u, &at, res, err);
        if (fid) {
            uint8_t v[4]; bm_put32(v, fid);
            bm_qmi_tlv_put(gM->qmi_rsp, 4096u, &at, 0x10u, v, 4u);
        }
    } else if (m.message == 2u) { // CLOSE
        uint32_t vlen = 0;
        const uint8_t *fv = qcom_qmi_tlv(&m, 0x01u, &vlen);
        const uint32_t fid = (fv && vlen >= 4) ? bm_le32(fv) : 0;
        if (fid >= 1 && fid <= BABYLON_RMTFS_FILES) gM->rmtfs[fid - 1].open = false;
        bm_qmi_put_result(gM->qmi_rsp, 4096u, &at, 0, 0);
    } else if (m.message == 3u) { // RW_IOVEC
        uint32_t flen = 0, dlen = 0, ilen = 0;
        const uint8_t *fv = qcom_qmi_tlv(&m, 0x01u, &flen);
        const uint8_t *dv = qcom_qmi_tlv(&m, 0x02u, &dlen);
        const uint8_t *iv = qcom_qmi_tlv(&m, 0x03u, &ilen);
        const uint32_t fid = (fv && flen >= 4) ? bm_le32(fv) : 0;
        const uint8_t dir = (dv && dlen >= 1) ? dv[0] : 0xffu; // 0=read, 1=write
        if (fid < 1 || fid > BABYLON_RMTFS_FILES || !gM->rmtfs[fid - 1].open || !iv || ilen < 1) {
            res = 1; err = 1; gM->rmtfs_errs++;
        } else {
            RmtfsFile &f = gM->rmtfs[fid - 1];
            const uint8_t cnt = iv[0];
            if (ilen < 1u + (uint32_t)cnt * 12u) { res = 1; err = 2; gM->rmtfs_errs++; }
            else {
                for (unsigned e = 0; e < cnt; ++e) {
                    const uint32_t sec = bm_le32(iv + 1 + e * 12);
                    const uint32_t bpa = bm_le32(iv + 1 + e * 12 + 4);
                    const uint32_t nsec = bm_le32(iv + 1 + e * 12 + 8);
                    const uint64_t foff = (uint64_t)sec * BABYLON_RMTFS_SECTOR_SIZE;
                    const uint64_t nbytes = (uint64_t)nsec * BABYLON_RMTFS_SECTOR_SIZE;
                    if (foff + nbytes > f.size || bpa < BABYLON_RMTFS_BUF_BASE ||
                        (bpa - BABYLON_RMTFS_BUF_BASE) + nbytes > BABYLON_RMTFS_BUF_SIZE) {
                        res = 1; err = 1; gM->rmtfs_errs++; break;
                    }
                    volatile uint8_t *buf = gM->rmtfs_w.va + (bpa - BABYLON_RMTFS_BUF_BASE);
                    if (dir == 0u) { // Modem READs from storage -> copy RAM copy into shared buffer
                        for (uint64_t b = 0; b < nbytes; ++b) buf[b] = f.data[foff + b];
                        __asm__ volatile("dsb sy" ::: "memory");
                        gM->rmtfs_reads += nsec;
                    } else { // Modem WRITEs -> RAM copy ONLY (NEVER UFS!)
                        __asm__ volatile("dsb sy" ::: "memory");
                        for (uint64_t b = 0; b < nbytes; ++b) f.data[foff + b] = buf[b];
                        gM->rmtfs_writes += nsec;
                    }
                }
            }
        }
        bm_qmi_put_result(gM->qmi_rsp, 4096u, &at, res, err);
    } else if (m.message == 4u) { // ALLOC_BUFF
        gM->rmtfs_allocs++;
        bm_qmi_put_result(gM->qmi_rsp, 4096u, &at, 0, 0);
        uint8_t v[8]; bm_put64(v, BABYLON_RMTFS_BUF_BASE);
        bm_qmi_tlv_put(gM->qmi_rsp, 4096u, &at, 0x10u, v, 8u);
    } else if (m.message == 5u) { // GET_DEV_ERROR
        bm_qmi_put_result(gM->qmi_rsp, 4096u, &at, 0, 0);
        uint8_t z = 0;
        bm_qmi_tlv_put(gM->qmi_rsp, 4096u, &at, 0x10u, &z, 1u);
    } else {
        bm_qmi_put_result(gM->qmi_rsp, 4096u, &at, 1, 2);
    }
    const uint32_t total = bm_qmi_finish(gM->qmi_rsp, QCOM_QMI_RESPONSE, m.transaction, m.message, at);
    qcom_qrtr_send_data(q, port, node, from_port, gM->qmi_rsp, total);
}

// ---- Minimal RO TFTP Server (Service 0x1000 v1/v3) ----
static bool hasDotDot(const char *s) {
    if (!s) return true;
    for (size_t i = 0; s[i] && s[i + 1]; ++i) {
        if (s[i] == '.' && s[i + 1] == '.') return true;
    }
    return false;
}

static bool mapTftpPath(const char *req_path, char *out, size_t cap) {
    if (!req_path || hasDotDot(req_path)) return false;
    static const char *const kPrefixes[] = {
        "/readonly/firmware/image/",
        "/readonly/vendor/firmware_mnt/image/",
        "/readonly/vendor/firmware/",
        "/readonly/firmware/",
    };
    for (unsigned i = 0; i < 4; ++i) {
        const size_t plen = strlen(kPrefixes[i]);
        if (!strncmp(req_path, kPrefixes[i], plen)) {
            snprintf(out, cap, "image/%s", req_path + plen);
            return true;
        }
    }
    return false;
}

static void tftpSendError(QcomQrtr *q, uint32_t from_port, uint32_t node, uint32_t dst_port, uint16_t code, const char *msg) {
    uint8_t p[64];
    p[0] = 0; p[1] = 5; p[2] = (uint8_t)(code >> 8); p[3] = (uint8_t)code;
    const size_t n = strlcpy((char *)(p + 4), msg, sizeof(p) - 4);
    qcom_qrtr_send_data(q, from_port, node, dst_port, p, (uint32_t)(4 + n + 1));
}

static void tftpSendWindow(QcomQrtr *q, TftpXfer &x) {
    if (!x.active || x.is_write || x.eof_sent || !x.fat_handle) return;
    const uint32_t win = x.windowsize ? x.windowsize : 1u;
    for (uint32_t w = 0; w < win && !x.eof_sent; ++w) {
        const uint16_t blk = x.next_block;
        const uint64_t rel = (uint64_t)(blk - 1u) * x.blksize;
        uint32_t take = 0;
        if (rel < x.limit) {
            const uint64_t rem = x.limit - rel;
            take = rem > x.blksize ? x.blksize : (uint32_t)rem;
            if (take && sheng_fw_modem_fat_read(x.fat_handle, x.seek + rel, gM->tftp_buf + 4, take)) {
                tftpSendError(q, x.local_port, x.remote_node, x.remote_port, 0, "read err");
                sheng_fw_modem_fat_close(x.fat_handle);
                x.fat_handle = nullptr; x.active = false;
                return;
            }
        }
        gM->tftp_buf[0] = 0; gM->tftp_buf[1] = 3; // DATA
        gM->tftp_buf[2] = (uint8_t)(blk >> 8); gM->tftp_buf[3] = (uint8_t)blk;
        if (qcom_qrtr_send_data(q, x.local_port, x.remote_node, x.remote_port, gM->tftp_buf, 4u + take)) break;
        x.next_block++;
        gM->tftp_reads++;
        if (take < x.blksize) x.eof_sent = true;
    }
}

static void onTftpXferRx(void *, QcomQrtr *q, uint32_t port, uint32_t node, uint32_t from_port,
                         const uint8_t *data, uint32_t len) {
    if (len < 4) return;
    const uint16_t op = (uint16_t)((data[0] << 8) | data[1]);
    for (unsigned i = 0; i < 4; ++i) {
        TftpXfer &x = gM->tftp_xfers[i];
        if (!x.active || x.local_port != port) continue;
        if (op == 4u && !x.is_write) { // ACK
            if (x.eof_sent) {
                if (x.fat_handle) { sheng_fw_modem_fat_close(x.fat_handle); x.fat_handle = nullptr; }
                x.active = false;
            } else {
                tftpSendWindow(q, x);
            }
        } else if (op == 3u && x.is_write) { // DATA (discarded safely, ACKed)
            const uint16_t blk = (uint16_t)((data[2] << 8) | data[3]);
            uint8_t ack[4] = {0, 4, (uint8_t)(blk >> 8), (uint8_t)blk};
            qcom_qrtr_send_data(q, port, node, from_port, ack, 4);
            gM->tftp_writes++;
            if (len - 4 < x.blksize) x.active = false;
        } else if (op == 5u) { // ERROR
            if (x.fat_handle) { sheng_fw_modem_fat_close(x.fat_handle); x.fat_handle = nullptr; }
            x.active = false;
        }
        return;
    }
}

static void onTftpReqRx(void *, QcomQrtr *q, uint32_t port, uint32_t node, uint32_t from_port,
                        const uint8_t *data, uint32_t len) {
    (void)port;
    if (len < 4) return;
    gM->tftp_reqs++;
    const uint16_t op = (uint16_t)((data[0] << 8) | data[1]);
    if (op != 1u && op != 2u) return;

    // Parse NUL-terminated path, mode, and optional k/v pairs
    uint32_t pos = 2u;
    const char *path = (const char *)(data + pos);
    while (pos < len && data[pos]) pos++;
    if (pos >= len) return;
    pos++; // skip NUL
    while (pos < len && data[pos]) pos++; // skip mode
    if (pos < len) pos++;

    uint32_t blksize = 512u, timeoutms = 1000u;
    uint64_t rsize = 0, seek = 0;
    bool has_opts = false, want_tsize = false;
    while (pos < len) {
        const char *k = (const char *)(data + pos);
        while (pos < len && data[pos]) pos++;
        if (pos >= len) break;
        pos++;
        const char *v = (const char *)(data + pos);
        while (pos < len && data[pos]) pos++;
        if (pos < len) pos++;
        has_opts = true;
        uint64_t num = 0;
        for (const char *p = v; *p >= '0' && *p <= '9'; ++p) num = num * 10u + (uint64_t)(*p - '0');
        if (!strcasecmp(k, "blksize") && num >= 8u) {
            blksize = num > 3584u ? 3584u : (uint32_t)num;
        } else if (!strcasecmp(k, "timeoutms") && num >= 1u && num <= 255000u) {
            timeoutms = (uint32_t)num;
        } else if (!strcasecmp(k, "tsize")) {
            want_tsize = true;
        } else if (!strcasecmp(k, "rsize") && num >= 1u) {
            rsize = num;
        } else if (!strcasecmp(k, "seek")) {
            seek = num;
        }
    }

    // Pick a free transfer slot
    int slot = -1;
    for (unsigned i = 0; i < 4; ++i) if (!gM->tftp_xfers[i].active) { slot = (int)i; break; }
    if (slot < 0) {
        slot = 0;
        if (gM->tftp_xfers[0].fat_handle) {
            sheng_fw_modem_fat_close(gM->tftp_xfers[0].fat_handle);
            gM->tftp_xfers[0].fat_handle = nullptr;
        }
    }
    TftpXfer &x = gM->tftp_xfers[slot];
    x = {};
    x.local_port = BABYLON_PORT_TFTP_XFER_BASE + (uint32_t)slot;
    x.remote_node = node;
    x.remote_port = from_port;
    x.blksize = blksize;
    x.windowsize = 1u; // Keep wsize=1 so GLINK peer intents never starve
    x.seek = seek;
    x.next_block = 1;

    if (op == 2u) { // WRQ -> accept into sink, never touch UFS
        x.active = true; x.is_write = true;
        gM->tftp_ans++;
        if (has_opts) {
            uint8_t oack[128]; uint32_t o = 2; oack[0] = 0; oack[1] = 6;
            o += (uint32_t)snprintf((char *)oack + o, sizeof(oack) - o, "blksize") + 1;
            o += (uint32_t)snprintf((char *)oack + o, sizeof(oack) - o, "%u", blksize) + 1;
            o += (uint32_t)snprintf((char *)oack + o, sizeof(oack) - o, "timeoutms") + 1;
            o += (uint32_t)snprintf((char *)oack + o, sizeof(oack) - o, "%u", timeoutms) + 1;
            o += (uint32_t)snprintf((char *)oack + o, sizeof(oack) - o, "wsize") + 1;
            o += (uint32_t)snprintf((char *)oack + o, sizeof(oack) - o, "1") + 1;
            qcom_qrtr_send_data(q, x.local_port, node, from_port, oack, o);
        } else {
            uint8_t ack[4] = {0, 4, 0, 0};
            qcom_qrtr_send_data(q, x.local_port, node, from_port, ack, 4);
        }
        return;
    }

    char fat_path[160];
    if (!mapTftpPath(path, fat_path, sizeof(fat_path)) ||
        sheng_fw_modem_fat_open(fat_path, &x.fat_handle, &x.file_size)) {
        gM->tftp_miss++;
        tftpSendError(q, x.local_port, node, from_port, 1, "File not found");
        return;
    }
    x.limit = (x.seek < x.file_size) ? (x.file_size - x.seek) : 0ull;
    if (rsize && rsize < x.limit) x.limit = rsize;
    x.active = true;
    gM->tftp_ans++;
    if (has_opts) {
        uint8_t oack[160]; uint32_t o = 2; oack[0] = 0; oack[1] = 6;
        o += (uint32_t)snprintf((char *)oack + o, sizeof(oack) - o, "blksize") + 1;
        o += (uint32_t)snprintf((char *)oack + o, sizeof(oack) - o, "%u", blksize) + 1;
        o += (uint32_t)snprintf((char *)oack + o, sizeof(oack) - o, "timeoutms") + 1;
        o += (uint32_t)snprintf((char *)oack + o, sizeof(oack) - o, "%u", timeoutms) + 1;
        if (want_tsize) {
            o += (uint32_t)snprintf((char *)oack + o, sizeof(oack) - o, "tsize") + 1;
            o += (uint32_t)snprintf((char *)oack + o, sizeof(oack) - o, "%llu", (unsigned long long)x.file_size) + 1;
        }
        o += (uint32_t)snprintf((char *)oack + o, sizeof(oack) - o, "wsize") + 1;
        o += (uint32_t)snprintf((char *)oack + o, sizeof(oack) - o, "1") + 1;
        if (rsize) {
            o += (uint32_t)snprintf((char *)oack + o, sizeof(oack) - o, "rsize") + 1;
            o += (uint32_t)snprintf((char *)oack + o, sizeof(oack) - o, "%llu", (unsigned long long)rsize) + 1;
        }
        if (seek) {
            o += (uint32_t)snprintf((char *)oack + o, sizeof(oack) - o, "seek") + 1;
            o += (uint32_t)snprintf((char *)oack + o, sizeof(oack) - o, "%llu", (unsigned long long)seek) + 1;
        }
        qcom_qrtr_send_data(q, x.local_port, node, from_port, oack, o);
    } else {
        tftpSendWindow(q, x);
    }
}

// ---- IPA Host QMI Service (0x31) ----
static void trySendIpaInitComplete(QcomQrtr *q) {
    if (!gM->ipa_qmi_20 || !gM->ipa_qmi_21 || !gM->ipa_qmi_35 || gM->ipa_qmi_22) return;
    if (gM->ipa_qmi_21_err != 0u) return;
    uint32_t iat = 7u;
    bm_qmi_put_result(gM->qmi_rsp, 4096u, &iat, 0, 0);
    const uint32_t itot = bm_qmi_finish(gM->qmi_rsp, QCOM_QMI_INDICATION, ++gM->qmi_txn, 0x0022u, iat);
    if (!qcom_qrtr_send_data(q, BABYLON_PORT_IPA_HOST, gM->ipa_ind_node, gM->ipa_ind_port, gM->qmi_rsp, itot)) {
        gM->ipa_qmi_22++;
    }
}

static void onIpaHostRx(void *, QcomQrtr *q, uint32_t port, uint32_t node, uint32_t from_port,
                        const uint8_t *data, uint32_t len) {
    QcomQmiMessage m;
    if (qcom_qmi_parse(data, len, &m) || m.type != QCOM_QMI_REQUEST) return;
    uint32_t at = 7u;
    bm_qmi_put_result(gM->qmi_rsp, 4096u, &at, 0, 0);
    if (m.message == 0x0020u) {
        gM->ipa_qmi_20++;
        gM->ipa_ind_node = node;
        gM->ipa_ind_port = from_port;
    } else if (m.message == 0x0035u) {
        gM->ipa_qmi_35++;
    }
    const uint32_t total = bm_qmi_finish(gM->qmi_rsp, QCOM_QMI_RESPONSE, m.transaction, m.message, at);
    qcom_qrtr_send_data(q, port, node, from_port, gM->qmi_rsp, total);
    trySendIpaInitComplete(q);
}

// ---- QMI Client (UIM 0x0B / DMS 0x02 / NAS 0x03 / IPA 0x31) ----
static int findRemoteSvc(uint32_t svc, uint32_t *out_node, uint32_t *out_port) {
    const int idx = qcom_qrtr_find_remote(&gM->qrtr, svc);
    if (idx < 0) return -1;
    *out_node = gM->qrtr.remote[idx].node;
    *out_port = gM->qrtr.remote[idx].port;
    return 0;
}

static void sendSimpleQmi(uint32_t svc, uint16_t msg_id, const uint8_t *tlv, uint32_t tlv_len) {
    uint32_t node = 0, port = 0;
    if (findRemoteSvc(svc, &node, &port)) return;
    uint8_t req[64];
    uint32_t at = 7u;
    if (tlv && tlv_len && at + tlv_len <= sizeof(req)) {
        memcpy(req + at, tlv, tlv_len);
        at += tlv_len;
    }
    const uint32_t total = bm_qmi_finish(req, QCOM_QMI_REQUEST, ++gM->qmi_txn, msg_id, at);
    qcom_qrtr_send_data(&gM->qrtr, BABYLON_PORT_QMI_CLIENT, node, port, req, total);
}

static void queryRadioStatus() {
    sendSimpleQmi(BABYLON_SVC_UIM, 0x002fu, nullptr, 0); // UIM GET_CARD_STATUS
    sendSimpleQmi(BABYLON_SVC_DMS, 0x002du, nullptr, 0); // DMS GET_OPERATING_MODE
    sendSimpleQmi(BABYLON_SVC_DMS, 0x0025u, nullptr, 0); // DMS GET_DEVICE_SERIAL_NUMBERS
    sendSimpleQmi(BABYLON_SVC_NAS, 0x0024u, nullptr, 0); // NAS GET_SERVING_SYSTEM
    sendSimpleQmi(BABYLON_SVC_NAS, 0x004fu, nullptr, 0); // NAS GET_SIGNAL_INFO
}

static void onQmiClientRx(void *, QcomQrtr *, uint32_t, uint32_t node, uint32_t from_port,
                          const uint8_t *data, uint32_t len) {
    QcomQmiMessage m;
    if (qcom_qmi_parse(data, len, &m)) return;
    gM->qmi_rx_cnt++;
    // Match sender service from qrtr remote table
    uint32_t svc = 0;
    for (uint32_t i = 0; i < gM->qrtr.remote_count; ++i) {
        if (gM->qrtr.remote[i].node == node && gM->qrtr.remote[i].port == from_port) {
            svc = gM->qrtr.remote[i].service;
            break;
        }
    }
    uint32_t sz = 0;
    if (svc == BABYLON_SVC_DMS) {
        if (m.message == 0x002du) { // GET_OPERATING_MODE
            if (const uint8_t *v = qcom_qmi_tlv(&m, 0x01u, &sz); v && sz >= 1) gM->dms_op_mode = v[0];
        } else if (m.message == 0x0025u) { // GET_DEVICE_SERIAL_NUMBERS (TLV 0x11 = IMEI)
            if (const uint8_t *v = qcom_qmi_tlv(&m, 0x11u, &sz); v && sz > 0) {
                const uint32_t n = sz >= sizeof(gM->imei) ? (uint32_t)sizeof(gM->imei) - 1u : sz;
                memcpy(gM->imei, v, n); gM->imei[n] = 0;
            }
        }
    } else if (svc == BABYLON_SVC_UIM && m.message == 0x002fu) { // GET_CARD_STATUS
        if (const uint8_t *v = qcom_qmi_tlv(&m, 0x10u, &sz); v && sz >= 10u) {
            const uint8_t ncards = v[8];
            gM->uim_cards = ncards;
            uint32_t p = 9u;
            for (uint8_t c = 0; c < ncards && c < 2 && p + 6u <= sz; ++c) {
                const uint8_t cstate = v[p];
                const uint8_t napps = v[p + 5];
                if (c == 0) gM->uim_slot0_state = cstate; else gM->uim_slot1_state = cstate;
                p += 6u;
                for (uint8_t a = 0; a < napps && p + 7u <= sz; ++a) {
                    const uint8_t atype = v[p];
                    const uint8_t astate = v[p + 1];
                    const uint8_t aid_len = v[p + 6];
                    if (p + 7u + aid_len + 7u > sz) { p = sz; break; }
                    if (atype == 2u) { // USIM
                        if (c == 0) gM->uim_app0_state = astate; else gM->uim_app1_state = astate;
                        if (aid_len > 0u && aid_len <= 32u && !gM->uim_usim_aid_len) {
                            gM->uim_usim_slot = (uint8_t)(c + 1u);
                            gM->uim_usim_aid_len = aid_len;
                            memcpy(gM->uim_usim_aid, v + p + 7u, aid_len);
                        }
                    } else if (a == 0) {
                        if (c == 0 && gM->uim_app0_state < 0) gM->uim_app0_state = astate;
                        else if (c == 1 && gM->uim_app1_state < 0) gM->uim_app1_state = astate;
                    }
                    p += 7u + aid_len + 7u;
                }
            }
            // Auto-provision USIM into GW_PRIMARY if DETECTED (not yet READY=7)
            if (!gM->uim_prov_sent && gM->uim_usim_aid_len > 0u) {
                const int32_t st = (gM->uim_usim_slot == 1u) ? gM->uim_app0_state : gM->uim_app1_state;
                if (st != 7) {
                    uint8_t sreq[64];
                    const uint32_t sn = bm_uim_build_change_session(
                        sreq, sizeof(sreq), ++gM->qmi_txn, 0u, 1u,
                        gM->uim_usim_slot, gM->uim_usim_aid, gM->uim_usim_aid_len);
                    uint32_t un = 0, up = 0;
                    if (sn && !findRemoteSvc(BABYLON_SVC_UIM, &un, &up) &&
                        !qcom_qrtr_send_data(&gM->qrtr, BABYLON_PORT_QMI_CLIENT, un, up, sreq, sn)) {
                        gM->uim_prov_sent = true;
                    }
                }
            }
        }
    } else if (svc == BABYLON_SVC_NAS) {
        if (m.message == 0x0024u) { // GET_SERVING_SYSTEM
            if (const uint8_t *v = qcom_qmi_tlv(&m, 0x01u, &sz); v && sz >= 5) {
                gM->nas_reg_state = v[0];
                const uint8_t nrat = v[4]; // [0]=reg,[1]=cs,[2]=ps,[3]=sel,[4]=num_rat,[5..]=rats
                if (nrat > 0 && sz >= 6u) gM->nas_rat = v[5];
            }
            if (const uint8_t *v = qcom_qmi_tlv(&m, 0x12u, &sz); v && sz >= 5) {
                gM->nas_mcc = bm_le16(v);
                gM->nas_mnc = bm_le16(v + 2);
                const uint8_t dlen = v[4];
                if (dlen && 5u + dlen <= sz) {
                    const uint32_t n = dlen >= sizeof(gM->plmn) ? (uint32_t)sizeof(gM->plmn) - 1u : dlen;
                    uint32_t o = 0;
                    for (uint32_t k = 0; k < n; ++k) {
                        const uint8_t ch = v[5 + k];
                        if (ch >= 0x20u && ch <= 0x7eu) gM->plmn[o++] = (char)ch;
                    }
                    gM->plmn[o] = 0;
                }
            }
        } else if (m.message == 0x004fu) { // GET_SIGNAL_INFO
            // TLV 0x17 = NR5G sig info (rsrp int16), TLV 0x14 = LTE sig info (rssi, rsrq, rsrp int16)
            if (const uint8_t *v = qcom_qmi_tlv(&m, 0x17u, &sz); v && sz >= 2) {
                gM->nas_rsrp = (int16_t)bm_le16(v);
            } else if (const uint8_t *v = qcom_qmi_tlv(&m, 0x14u, &sz); v && sz >= 4) {
                gM->nas_rsrp = (int16_t)bm_le16(v + 2);
            }
        }
    } else if (svc == BABYLON_SVC_IPA && m.message == 0x0021u) {
        gM->ipa_qmi_21++;
        if (const uint8_t *rv = qcom_qmi_tlv(&m, 0x02u, &sz); rv && sz >= 4u) {
            gM->ipa_qmi_21_err = bm_le16(rv) ? bm_le16(rv + 2) : 0u;
        }
        trySendIpaInitComplete(&gM->qrtr);
    }
    if (gM->wait_msg && m.type == QCOM_QMI_RESPONSE && m.message == gM->wait_msg && m.transaction == gM->wait_txn) {
        uint16_t qerr = 0;
        if (const uint8_t *rv = qcom_qmi_tlv(&m, 0x02u, &sz); rv && sz >= 4u) {
            if (bm_le16(rv) != 0u) qerr = bm_le16(rv + 2);
        }
        gM->wait_qmi_err = qerr;
        const uint32_t cpy = len > 4096u ? 4096u : len;
        if (gM->wait_rsp && cpy) memcpy(gM->wait_rsp, data, cpy);
        gM->wait_rsp_len = cpy;
        gM->wait_done = true;
    }
}

static void onGlinkState(void *, QcomGlinkChannel *, int up) {
    if (up) {
        gM->stage = StQrtrUp;
        qcom_qrtr_start(&gM->qrtr);
        setNote("qrtr_up");
    }
}

static void onGlinkRx(void *, QcomGlinkChannel *, const uint8_t *data, uint32_t len) {
    qcom_qrtr_receive(&gM->qrtr, data, len);
}

static void serviceSmp2p() {
    if (!gM->p2p.in) {
        if (volatile uint8_t *in = findSmemItem(BABYLON_MPSS_SMP2P_IN, nullptr)) {
            if (!qcom_smp2p_check_in(reinterpret_cast<volatile uint32_t *>(in), 0, BABYLON_MPSS_PID)) {
                gM->p2p.in = reinterpret_cast<volatile uint32_t *>(in);
            }
        }
    }
    if (!gM->p2p.in) return;
    uint32_t val = 0, changed = 0;
    if (qcom_smp2p_service(&gM->p2p, "slave-kernel", &val, &changed)) kickMpssSmp2p();
    gM->slave_bits = val;
}

static void serviceGlink() {
    if (!gM->glink_started) return;
    if (!gM->glink.rx.data) {
        uint32_t sz = 0;
        if (volatile uint8_t *rx = findSmemItem(BABYLON_MPSS_GLINK_RX, &sz)) {
            qcom_glink_set_rx(&gM->glink, rx, sz);
        }
    }
    qcom_glink_poll(&gM->glink);
}

// ---- Full MPSS Cold Boot ----
static void doBoot() {
    if (gM->stage >= StReady) { setNote("booted"); return; }
    if (!sheng_adsp_is_ready()) { failStep(StProbed, -19, "no_adsp"); return; }
    doProbe();
    if ((gM->fw_mask & 0x3u) != 0x3u) { failStep(StProbed, -2, "no_fw"); return; }
    if ((gM->cmd_db_mask & 0x3u) != 0x3u) { failStep(StRails, -2, "no_db"); return; }

    // 1. Read modemst1/modemst2/fsc/fsg strictly read-only into kernel RAM
    if (!native_ufs_part_find || !native_ufs_part_read) { failStep(StRmtfsLoaded, -19, "no_ufs"); return; }
    for (unsigned i = 0; i < BABYLON_RMTFS_FILES; ++i) {
        RmtfsFile &f = gM->rmtfs[i];
        if (f.present) continue;
        if (!native_ufs_part_find(kBabylonRmtfsParts[i], &f.lun, &f.first, &f.blocks) || !f.blocks || f.blocks > 16384u) {
            failStep(StRmtfsLoaded, -(int)(i + 1), "rmtfs_part");
            return;
        }
        const uint64_t bytes = f.blocks * 4096u;
        f.data = static_cast<uint8_t *>(IOMallocData((vm_size_t)bytes));
        if (!f.data) { failStep(StRmtfsLoaded, -12, "oom"); return; }
        f.size = bytes;
        uint64_t at = 0;
        while (at < f.blocks) {
            const uint32_t n = (f.blocks - at) > 256u ? 256u : (uint32_t)(f.blocks - at);
            if (!native_ufs_part_read(f.lun, f.first + at, n, f.data + at * 4096u)) {
                failStep(StRmtfsLoaded, -5, "ufs_rd");
                return;
            }
            at += n;
        }
        f.present = true;
    }
    if (!mapWin(gM->rmtfs_w, BABYLON_RMTFS_BUF_BASE, BABYLON_RMTFS_BUF_SIZE, kIOMapWriteCombineCache)) {
        failStep(StRmtfsLoaded, -12, "rmtfs_map"); return;
    }
    for (uint32_t i = 0; i < BABYLON_RMTFS_BUF_SIZE; i += 4) wr32(gM->rmtfs_w, i, 0);
    gM->stage = StRmtfsLoaded;

    // 2. SCM MP_ASSIGN (once per host boot): RMTFS buffer -> HLOS+MSS_MSA, DSM -> MSS_MSA
    if (!gM->mem_assigned) {
        const uint32_t src[1] = {BABYLON_VMID_HLOS};
        const uint32_t dst_r[2] = {BABYLON_VMID_HLOS, BABYLON_VMID_MSS_MSA};
        const uint32_t prm_r[2] = {BABYLON_PERM_RW, BABYLON_PERM_RW};
        if (scmAssignMem(BABYLON_RMTFS_BUF_BASE, BABYLON_RMTFS_BUF_SIZE, src, 1, dst_r, prm_r, 2)) {
            failStep(StAssigned, -1, "assign_r"); return;
        }
        const uint32_t dst_d[1] = {BABYLON_VMID_MSS_MSA};
        const uint32_t prm_d[1] = {BABYLON_PERM_RW};
        if (scmAssignMem(BABYLON_MPSS_DSM_BASE, BABYLON_MPSS_DSM_SIZE, src, 1, dst_d, prm_d, 1)) {
            failStep(StAssigned, -2, "assign_d"); return;
        }
        gM->mem_assigned = true;
    }
    gM->stage = StAssigned;

    // 3. SMEM + SMP2P + IPCC registration
    if (!mapWin(gM->smem_w, BABYLON_SMEM_BASE, BABYLON_SMEM_SIZE, kIOMapInhibitCache) ||
        !mapWin(gM->mutex_w, BABYLON_TCSR_MUTEX_3, 0x1000u, kIOMapInhibitCache)) {
        failStep(StSmp2p, -12, "smem_map"); return;
    }
    gM->smem = {gM->smem_w.va, BABYLON_SMEM_SIZE};
    if (qcom_smem_partition(&gM->smem, QCOM_SMEM_HOST_APPS, BABYLON_MPSS_PID, &gM->part)) {
        failStep(StSmp2p, -2, "smem_part"); return;
    }
    if (allocSmemItem(BABYLON_MPSS_SMP2P_OUT, QCOM_SMP2P_ITEM_BYTES)) {
        failStep(StSmp2p, -12, "smp2p"); return;
    }
    qcom_smp2p_init_out(&gM->p2p, reinterpret_cast<volatile uint32_t *>(findSmemItem(BABYLON_MPSS_SMP2P_OUT, nullptr)),
                        0, BABYLON_MPSS_PID);
    gM->stop_entry = qcom_smp2p_add_entry(&gM->p2p, "master-kernel");
    gM->ipa_p2p_entry = qcom_smp2p_add_entry(&gM->p2p, "ipa");
    sheng_adsp_ipcc_register_mpss(mpssIpccCallback);
    kickMpssSmp2p();
    gM->stage = StSmp2p;

    // 4. AOSS QMP load_state for modem
    {
        static const char kQmp[] = "{class: image, res: load_state, name: modem, val: on}";
        const int rc = sheng_adsp_qmp_send(kQmp);
        if (rc) { failStep(StLoadState, rc, "qmp"); return; }
    }
    gM->stage = StLoadState;

    // 5. RPMh proxy rails (cx.lvl, mss.lvl) + IPA power (CN0, MC0, IP0) — max 4 cmds per TCS!
    {
        const uint32_t rails_a[2] = {gM->addr_cx, gM->addr_mss};
        const uint32_t rails_v[2] = {gM->val_cx, gM->val_mss};
        int rc = sheng_adsp_rpmh_vote(rails_a, rails_v, 2u);
        if (rc) { failStep(StRails, rc, "rpmh"); return; }
        if ((gM->cmd_db_mask & 0x1cu) == 0x1cu) {
            const uint32_t ipa_a[3] = {gM->addr_cn0, gM->addr_mc0, gM->addr_ip0};
            const uint32_t ipa_v[3] = {BABYLON_BCM_KEEPALIVE_1, BABYLON_BCM_KEEPALIVE_1, BABYLON_BCM_IPA_CLK_EN};
            rc = sheng_adsp_rpmh_vote(ipa_a, ipa_v, 3u);
            if (!rc) gM->ipa_voted = true;
        }
    }
    gM->stage = StRails;

    // 6. PAS load & boot modem_dtb (PAS 0x26) then modem (PAS 4)
    {
        int rc = pasLoadAndBoot("modem:modem_dtb", BABYLON_PAS_MPSS_DTB,
                                BABYLON_MPSS_DTB_BASE, BABYLON_MPSS_DTB_SIZE,
                                BABYLON_MODEM_META_DTB_OFF, 0x2000u, true);
        if (rc) { failStep(StDtb, rc, "dtb_pas"); return; }
        gM->stage = StDtb;

        rc = pasLoadAndBoot("modem:modem", BABYLON_PAS_MPSS,
                            BABYLON_MPSS_BASE, BABYLON_MPSS_SIZE,
                            BABYLON_MODEM_META_IMG_OFF, 0x4000u, false);
        if (rc) { failStep(StModemLoaded, rc, "mpss_ld"); return; }
        gM->stage = StModemLoaded;

        const uint64_t began = mach_absolute_time();
        ScmRes r = doScm(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_AUTH_AND_RESET,
                         qcom_scm_args(1, 0, 0, 0), BABYLON_PAS_MPSS, 0, 0, 0);
        gM->last_scm_x0 = r.x0; gM->last_scm_x1 = r.x1;
        if (!scmOk(r)) { failStep(StModemReset, -3, "mpss_rst"); return; }
        gM->stage = StModemReset;

        uint64_t dl;
        clock_interval_to_deadline(8000, kMillisecondScale, &dl);
        while (!(gM->slave_bits & (kReady | kFatal)) && mach_absolute_time() < dl) {
            serviceSmp2p();
            if (gM->slave_bits & (kReady | kFatal)) break;
            IOSleep(20);
        }
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
        gM->ready_ms = (uint32_t)(ns / 1000000ULL);
        if (!(gM->slave_bits & kReady) || (gM->slave_bits & kFatal)) {
            failStep(StReady, (gM->slave_bits & kFatal) ? -5 : -60, "mpss_tmo");
            return;
        }
        gM->stage = StReady;
    }

    // 7. Start GLINK IPCRTR + QRTR + 5 host services + QMI client port
    if (allocSmemItem(BABYLON_MPSS_GLINK_DESC, 32u) || allocSmemItem(BABYLON_MPSS_GLINK_TX, BABYLON_MPSS_GLINK_FIFO)) {
        failStep(StGlink, -12, "glink_alloc"); return;
    }
    uint32_t tx_sz = 0;
    volatile uint32_t *desc = reinterpret_cast<volatile uint32_t *>(findSmemItem(BABYLON_MPSS_GLINK_DESC, nullptr));
    volatile uint8_t *txf = findSmemItem(BABYLON_MPSS_GLINK_TX, &tx_sz);
    if (!desc || !txf) { failStep(StGlink, -2, "glink_smem"); return; }

    const QcomGlinkFifo tx = {&desc[1], &desc[0], txf, tx_sz};
    const QcomGlinkFifo rx = {&desc[3], &desc[2], nullptr, 0};
    qcom_glink_init(&gM->glink, tx, rx, kickMpssGlink, nullptr);
    static const QcomGlinkClient kGlinkClient = {onGlinkState, onGlinkRx};
    gM->ipcrtr = qcom_glink_channel(&gM->glink, "IPCRTR",
                                    BABYLON_MPSS_IPCRTR_INTENT_SZ, BABYLON_MPSS_IPCRTR_INTENT_CNT,
                                    gM->ipcrtr_storage, &kGlinkClient, nullptr, 0);
    qcom_qrtr_init(&gM->qrtr, BABYLON_QRTR_LOCAL_NODE, qrtrSendCb, nullptr);
    qcom_qrtr_add_service(&gM->qrtr, BABYLON_SVC_SERVLOC, 0x101u, BABYLON_PORT_SERVLOC, onServLocRx, nullptr);
    qcom_qrtr_add_service(&gM->qrtr, BABYLON_SVC_RMTFS,   0x001u, BABYLON_PORT_RMTFS,   onRmtfsRx,   nullptr);
    qcom_qrtr_add_service(&gM->qrtr, BABYLON_SVC_TFTP,    0x001u, BABYLON_PORT_TFTP_V1, onTftpReqRx, nullptr);
    qcom_qrtr_add_service(&gM->qrtr, BABYLON_SVC_TFTP,    0x003u, BABYLON_PORT_TFTP_V3, onTftpReqRx, nullptr);
    qcom_qrtr_add_service(&gM->qrtr, BABYLON_SVC_IPA,     0x101u, BABYLON_PORT_IPA_HOST, onIpaHostRx, nullptr);
    for (unsigned i = 0; i < 4; ++i) {
        qcom_qrtr_add_client(&gM->qrtr, BABYLON_PORT_TFTP_XFER_BASE + i, onTftpXferRx, nullptr);
    }
    qcom_qrtr_add_client(&gM->qrtr, BABYLON_PORT_QMI_CLIENT, onQmiClientRx, nullptr);

    gM->glink_started = true;
    gM->stage = StGlink;
    serviceGlink();
    setNote("booted");
}

static void doIpaQmiInitDriver() {
    if (!gM->ipa_regs_ok) doIpaProbe(false);
    if (!gM->ipa_regs_ok) return;
    uint32_t node = 0, port = 0;
    bool found = false;
    for (uint32_t i = 0; i < gM->qrtr.remote_count; ++i) {
        if (gM->qrtr.remote[i].service == BABYLON_SVC_IPA) {
            node = gM->qrtr.remote[i].node;
            port = gM->qrtr.remote[i].port;
            found = true;
            break;
        }
    }
    if (!found) { setNote("no_ipa31"); return; }
    uint8_t req[256];
    const uint32_t total = bm_ipa_build_init_driver_req(req, sizeof(req), ++gM->qmi_txn, gM->ipa_mem_off);
    setNote(!qcom_qrtr_send_data(&gM->qrtr, BABYLON_PORT_QMI_CLIENT, node, port, req, total) ? "ipa21_tx" : "ipa21_err");
}

static void doSetOnline() {
    const uint8_t tlv[4] = {0x01u, 0x01u, 0x00u, 0x00u};
    sendSimpleQmi(BABYLON_SVC_DMS, 0x002eu, tlv, 4);
    IOSleep(250);
    queryRadioStatus();
    setNote("online");
}

// ---- Phase 3 & 4: APPS SMMU Bypass + IPA v5.5 / GSI v5.0 Data Path + QMI Dialer + en1 Bridge ----

static uint32_t smmuRdCb(void *ctx, unsigned off) {
    return rd32(*static_cast<const Window *>(ctx), off);
}
static void smmuWrCb(void *ctx, unsigned off, uint32_t val) {
    wr32(*static_cast<const Window *>(ctx), off, val);
}

static bool bypassIpaSmmu() {
    if (gM->ipa_smmu_ok) return true;
    Window sw = {};
    if (!mapWin(sw, BABYLON_APPS_SMMU_BASE, BABYLON_APPS_SMMU_SIZE, kIOMapInhibitCache)) {
        setNote("smmu_map");
        return false;
    }
    AppsSmmuLock lk;
    if (!lk.ready()) { unmapWin(sw); setNote("smmu_lk"); return false; }
    const struct smmu_io io = {&sw, smmuRdCb, smmuWrCb};
    const uint16_t sids[2] = {BABYLON_IPA_SMMU_SID0, BABYLON_IPA_SMMU_SID1};
    for (unsigned i = 0; i < 2; ++i) {
        const struct smmu_plan plan = smmu_plan_bypass(&io, sids[i], BABYLON_IPA_DMA_BASE, BABYLON_IPA_DMA_SIZE);
        const char *err = smmu_configure_bypass(&io, &plan, sids[i]);
        if (err) {
            unmapWin(sw);
            setNote(err);
            return false;
        }
    }
    unmapWin(sw);
    gM->ipa_smmu_ok = true;
    return true;
}

static inline uint32_t gsiRd(uint32_t off) { return rd32(gM->ipa_gsi_w, off); }
static inline void gsiWr(uint32_t off, uint32_t v) { wr32(gM->ipa_gsi_w, off, v); }
static inline uint32_t ipaRd(uint32_t off) { return rd32(gM->ipa_reg_w, off); }
static inline void ipaWr(uint32_t off, uint32_t v) { wr32(gM->ipa_reg_w, off, v); }

static inline void dmaWmb() { __asm__ volatile("dmb oshst" ::: "memory"); }
static inline void dmaRmb() { __asm__ volatile("dmb oshld" ::: "memory"); }

static void gsiTypeUpdate(uint32_t mask) {
    gM->gsi_type_en = mask;
    gsiWr(BABYLON_CGSI_TYPE_IRQ_MSK, mask);
}

static void gsiServiceIrq(bool *cmd_done) {
    for (unsigned iter = 0; iter < 32u; ++iter) {
        uint32_t pending = gsiRd(BABYLON_CGSI_TYPE_IRQ);
        if (!pending) break;
        if (pending & 0x01u) { // CH_CTRL
            const uint32_t m = gsiRd(BABYLON_CGSI_SRC_CH_IRQ);
            gsiWr(BABYLON_CGSI_SRC_CH_IRQ_CLR, m);
            if (m && cmd_done) *cmd_done = true;
        }
        if (pending & 0x02u) { // EV_CTRL
            const uint32_t m = gsiRd(BABYLON_CGSI_SRC_EV_IRQ);
            gsiWr(BABYLON_CGSI_SRC_EV_IRQ_CLR, m);
            if (m && cmd_done) *cmd_done = true;
        }
        if (pending & 0x04u) { // GLOB_EE
            const uint32_t v = gsiRd(BABYLON_CGSI_GLOB_IRQ_STTS);
            if (v & 1u) {
                (void)gsiRd(BABYLON_CGSI_ERROR_LOG);
                gsiWr(BABYLON_CGSI_ERROR_LOG, 0u);
                gsiWr(BABYLON_CGSI_ERROR_LOG_CLR, ~0u);
            }
            gsiWr(BABYLON_CGSI_GLOB_IRQ_CLR, v);
        }
        if (pending & 0x08u) { // IEOB
            const uint32_t m = gsiRd(BABYLON_CGSI_SRC_IEOB_IRQ);
            gM->gsi_ieob_en &= ~m;
            if (!gM->gsi_ieob_en) gsiTypeUpdate(gM->gsi_type_en & ~0x08u);
            gsiWr(BABYLON_CGSI_SRC_IEOB_IRQ_MSK, gM->gsi_ieob_en);
            gsiWr(BABYLON_CGSI_SRC_IEOB_IRQ_CLR, m);
        }
        if (pending & 0x40u) { // GENERAL
            const uint32_t v = gsiRd(BABYLON_CGSI_GSI_IRQ_STTS);
            gsiWr(BABYLON_CGSI_GSI_IRQ_CLR, v);
        }
    }
}

static void gsiEnableIeob(uint32_t ev_id) {
    const bool first = (gM->gsi_ieob_en == 0u);
    gM->gsi_ieob_en |= (1u << ev_id);
    gsiWr(BABYLON_CGSI_SRC_IEOB_IRQ_MSK, gM->gsi_ieob_en);
    if (first) gsiTypeUpdate(gM->gsi_type_en | 0x08u);
}

static bool gsiEvCmd(uint32_t ev_id, uint32_t opcode, uint32_t want_state) {
    gsiWr(BABYLON_CGSI_SRC_EV_IRQ_CLR, ~0u);
    gsiWr(BABYLON_CGSI_SRC_EV_IRQ_MSK, 1u << ev_id);
    gsiTypeUpdate(gM->gsi_type_en | 0x02u);
    bool done = false;
    gsiWr(BABYLON_CGSI_EV_CMD, (ev_id & 0xffu) | (opcode << 24));
    for (unsigned t = 0; t < 2500u && !done; ++t) {
        gsiServiceIrq(&done);
        if (!done) IODelay(20);
    }
    gsiTypeUpdate(gM->gsi_type_en & ~0x02u);
    gsiWr(BABYLON_CGSI_SRC_EV_IRQ_MSK, 0u);
    const uint32_t st = (gsiRd(BABYLON_CGSI_EV_CNTXT_0 + ev_id * BABYLON_CGSI_EV_STRIDE) >> 20) & 0xfu;
    return st == want_state;
}

static bool gsiChCmd(uint32_t ch_id, uint32_t opcode, uint32_t want_state) {
    gsiWr(BABYLON_CGSI_SRC_CH_IRQ_CLR, ~0u);
    gsiWr(BABYLON_CGSI_SRC_CH_IRQ_MSK, 1u << ch_id);
    gsiTypeUpdate(gM->gsi_type_en | 0x01u);
    bool done = false;
    gsiWr(BABYLON_CGSI_CH_CMD, (ch_id & 0xffu) | (opcode << 24));
    for (unsigned t = 0; t < 2500u && !done; ++t) {
        gsiServiceIrq(&done);
        if (!done) IODelay(20);
    }
    gsiTypeUpdate(gM->gsi_type_en & ~0x01u);
    gsiWr(BABYLON_CGSI_SRC_CH_IRQ_MSK, 0u);
    const uint32_t st = (gsiRd(BABYLON_CGSI_CH_CNTXT_0 + ch_id * BABYLON_CGSI_CH_STRIDE) >> 20) & 0xfu;
    return st == want_state;
}

static void gsiEvDoorbell(uint32_t ev_id, uint32_t ev_off, uint32_t count, uint32_t next_idx) {
    const uint32_t pa = (uint32_t)(BABYLON_IPA_DMA_BASE + ev_off + ((next_idx - 1u) % count) * 16u);
    gsiWr(BABYLON_CGSI_EV_DB_0 + ev_id * 8u, pa);
}

static void gsiChDoorbell(uint32_t ch_id, uint32_t tre_off, uint32_t count, uint32_t next_idx) {
    const uint32_t pa = (uint32_t)(BABYLON_IPA_DMA_BASE + tre_off + (next_idx % count) * 16u);
    gsiWr(BABYLON_CGSI_CH_DB_0 + ch_id * 8u, pa);
}

static bool gsiAllocAndProgramPair(uint32_t ch_id, uint32_t ev_id, uint32_t tre_off, uint32_t ev_off,
                                   uint32_t count, uint32_t tlv, bool toward_ipa, bool is_cmd) {
    const uint32_t ev_st = (gsiRd(BABYLON_CGSI_EV_CNTXT_0 + ev_id * BABYLON_CGSI_EV_STRIDE) >> 20) & 0xfu;
    if (ev_st == 0u && !gsiEvCmd(ev_id, 0u, 1u)) return false;
    const uint64_t ev_pa = BABYLON_IPA_DMA_BASE + ev_off;
    const uint32_t eo = ev_id * BABYLON_CGSI_EV_STRIDE;
    gsiWr(BABYLON_CGSI_EV_CNTXT_0 + eo, 2u | 0x80u | (16u << 24)); // GPI, IRQ, elem=16
    gsiWr(BABYLON_CGSI_EV_CNTXT_1 + eo, count * 16u);
    gsiWr(BABYLON_CGSI_EV_CNTXT_2 + eo, (uint32_t)ev_pa);
    gsiWr(BABYLON_CGSI_EV_CNTXT_3 + eo, (uint32_t)(ev_pa >> 32));
    gsiWr(BABYLON_CGSI_EV_CNTXT_8 + eo, 32u | (1u << 16)); // MODT=32 (1ms), MODC=1
    gsiWr(BABYLON_CGSI_EV_CNTXT_9 + eo, 0u);
    gsiWr(BABYLON_CGSI_EV_CNTXT_10 + eo, 0u);
    gsiWr(BABYLON_CGSI_EV_CNTXT_11 + eo, 0u);
    gsiWr(BABYLON_CGSI_EV_CNTXT_12 + eo, 0u);
    gsiWr(BABYLON_CGSI_EV_CNTXT_13 + eo, 0u);
    gsiEvDoorbell(ev_id, ev_off, count, 0u);

    const uint32_t ch_st = (gsiRd(BABYLON_CGSI_CH_CNTXT_0 + ch_id * BABYLON_CGSI_CH_STRIDE) >> 20) & 0xfu;
    if (ch_st == 0u && !gsiChCmd(ch_id, 0u, 1u)) return false;
    const uint64_t tr_pa = BABYLON_IPA_DMA_BASE + tre_off;
    const uint32_t co = ch_id * BABYLON_CGSI_CH_STRIDE;
    // GSI v5.0: ERINDEX in CH_CNTXT_1[31:24], DB_IN_BYTES (bit 24) required on all channels!
    gsiWr(BABYLON_CGSI_CH_CNTXT_0 + co, 2u | (toward_ipa ? 0x80u : 0u) | (16u << 24));
    gsiWr(BABYLON_CGSI_CH_CNTXT_1 + co, (count * 16u) | (ev_id << 24));
    gsiWr(BABYLON_CGSI_CH_CNTXT_2 + co, (uint32_t)tr_pa);
    gsiWr(BABYLON_CGSI_CH_CNTXT_3 + co, (uint32_t)(tr_pa >> 32));
    gsiWr(BABYLON_CGSI_CH_QOS + co, (is_cmd ? 0xfu : (1u << 10)) | (1u << 24));
    gsiWr(BABYLON_CGSI_CH_SCRATCH_0 + co, 0u);
    gsiWr(BABYLON_CGSI_CH_SCRATCH_1 + co, 0u);
    gsiWr(BABYLON_CGSI_CH_SCRATCH_2 + co, (tlv * 16u) << 16);
    const uint32_t s3 = gsiRd(BABYLON_CGSI_CH_SCRATCH_3 + co);
    gsiWr(BABYLON_CGSI_CH_SCRATCH_3 + co, (32u << 16) | (s3 & 0xffffu));
    return true;
}

static void programModemDataEps(int mode) {
    const bool ul_csum = (mode == BABYLON_QMAP_MODE_V4 || mode == BABYLON_QMAP_MODE_V5);
    const bool dl_csum = (mode == BABYLON_QMAP_MODE_V4 || mode == BABYLON_QMAP_MODE_V5);
    const uint32_t tx_hdr_len = ul_csum ? 8u : 4u;
    const uint32_t rx_hdr_len = dl_csum ? 8u : 4u;
    // AP_MODEM_TX (ep 2): IPA v5.5 CS_OFFLOAD_INLINE=1, CS_METADATA_HDR_OFFSET=1
    {
        const uint32_t o = BABYLON_IPA_EP_AP_MODEM_TX * BABYLON_CIPA_ENDP_STRIDE;
        ipaWr(BABYLON_CIPA_ENDP_INIT_CFG + o, ul_csum ? ((1u << 1) | (1u << 3)) : 0u);
        ipaWr(BABYLON_CIPA_ENDP_INIT_NAT + o, 0u);
        ipaWr(BABYLON_CIPA_ENDP_INIT_HDR + o, tx_hdr_len | (1u << 6)); // HDR_LEN + OFST_METADATA_VALID
        ipaWr(BABYLON_CIPA_ENDP_INIT_HDR_EXT + o, 1u); // HDR_ENDIANNESS (BE)
        ipaWr(BABYLON_CIPA_ENDP_INIT_MODE + o, 0u);
        ipaWr(BABYLON_CIPA_ENDP_INIT_AGGR + o, 0u);
        ipaWr(BABYLON_CIPA_ENDP_INIT_DEAGGR + o, 0u);
        ipaWr(BABYLON_CIPA_ENDP_INIT_RSRC_GRP + o, 0u);
        ipaWr(BABYLON_CIPA_ENDP_INIT_SEQ + o, 4u); // IPA_SEQ_2_PASS_SKIP_LAST_UC
        ipaWr(BABYLON_CIPA_ENDP_STATUS + o, 1u | (BABYLON_IPA_EP_MODEM_AP_RX << 1));
    }
    // AP_MODEM_RX (ep 24): IPA v5.5 CS_OFFLOAD_INLINE=1 when csum, HDR_LEN=8 (QMAPv5) or 4 (QMAPv1)
    {
        const uint32_t o = BABYLON_IPA_EP_AP_MODEM_RX * BABYLON_CIPA_ENDP_STRIDE;
        ipaWr(BABYLON_CIPA_ENDP_INIT_CFG + o, dl_csum ? (1u << 1) : 0u);
        ipaWr(BABYLON_CIPA_ENDP_INIT_HDR + o, rx_hdr_len | (1u << 6) | (1u << 7) | (1u << 19) | (2u << 20));
        ipaWr(BABYLON_CIPA_ENDP_INIT_HDR_EXT + o, 1u | (1u << 1) | (1u << 3)); // BE + TOTAL_LEN_OR_PAD + INC_PAD
        ipaWr(BABYLON_CIPA_ENDP_INIT_HDR_MASK + o, 0xff000000u);
        // AGGR: EN=1, GENERIC=4, BYTE_LIMIT=6KB, TIME_LIMIT=5 (500us @ 100us gran), SW_EOF_ACTIVE
        ipaWr(BABYLON_CIPA_ENDP_INIT_AGGR + o, 1u | (4u << 2) | (6u << 5) | (5u << 12) | (1u << 23));
        ipaWr(BABYLON_CIPA_ENDP_INIT_HOLB_EN + o, 0u);
        ipaWr(BABYLON_CIPA_ENDP_INIT_RSRC_GRP + o, 1u);
        ipaWr(BABYLON_CIPA_ENDP_STATUS + o, 0u);
    }
}

static void programAllApEndpoints() {
    // AP_COMMAND_TX (ep 14): DMA_MODE=3 -> dest AP_LAN_RX (ep 16)
    {
        const uint32_t o = BABYLON_IPA_EP_AP_CMD_TX * BABYLON_CIPA_ENDP_STRIDE;
        ipaWr(BABYLON_CIPA_ENDP_INIT_CFG + o, 0u);
        ipaWr(BABYLON_CIPA_ENDP_INIT_NAT + o, 0u);
        ipaWr(BABYLON_CIPA_ENDP_INIT_HDR + o, 0u);
        ipaWr(BABYLON_CIPA_ENDP_INIT_HDR_EXT + o, 0u);
        ipaWr(BABYLON_CIPA_ENDP_INIT_MODE + o, 3u | (BABYLON_IPA_EP_AP_LAN_RX << 4));
        ipaWr(BABYLON_CIPA_ENDP_INIT_AGGR + o, 0u);
        ipaWr(BABYLON_CIPA_ENDP_INIT_DEAGGR + o, 0u);
        ipaWr(BABYLON_CIPA_ENDP_INIT_RSRC_GRP + o, 0u);
        ipaWr(BABYLON_CIPA_ENDP_INIT_SEQ + o, 0u);
        ipaWr(BABYLON_CIPA_ENDP_STATUS + o, 0u);
    }
    // AP_LAN_RX (ep 16): aggregation + status_enable + pad_align=2
    {
        const uint32_t o = BABYLON_IPA_EP_AP_LAN_RX * BABYLON_CIPA_ENDP_STRIDE;
        ipaWr(BABYLON_CIPA_ENDP_INIT_CFG + o, 0u);
        ipaWr(BABYLON_CIPA_ENDP_INIT_HDR + o, 0u);
        ipaWr(BABYLON_CIPA_ENDP_INIT_HDR_EXT + o, 2u << 10);
        ipaWr(BABYLON_CIPA_ENDP_INIT_HDR_MASK + o, 0u);
        ipaWr(BABYLON_CIPA_ENDP_INIT_AGGR + o, 1u | (4u << 2) | (6u << 5) | (5u << 12));
        ipaWr(BABYLON_CIPA_ENDP_INIT_HOLB_EN + o, 0u);
        ipaWr(BABYLON_CIPA_ENDP_INIT_RSRC_GRP + o, 0u);
        ipaWr(BABYLON_CIPA_ENDP_STATUS + o, 1u);
    }
    programModemDataEps(gM->qmap_mode);
}

struct IpaImmCmd {
    uint16_t opcode;
    uint8_t len;
    uint8_t payload[24];
};

static bool runIpaCmds(const IpaImmCmd *cmds, unsigned count) {
    if (!count || count > 8u) return false;
    const uint32_t first = gM->cmd_tre_idx;
    for (unsigned i = 0; i < count; ++i) {
        const uint32_t idx = first + i;
        const uint32_t slot = idx & 255u;
        volatile uint8_t *pl = gM->ipa_dma_w.va + kDmaCmdPl + slot * 32u;
        for (unsigned b = 0; b < 32u; ++b) pl[b] = b < cmds[i].len ? cmds[i].payload[b] : 0u;
        uint8_t tre[16];
        bm_gsi_tre_fill(tre, BABYLON_IPA_DMA_BASE + kDmaCmdPl + slot * 32u,
                        cmds[i].opcode, 1, (i + 1u == count) ? 1 : 0, 1);
        volatile uint8_t *td = gM->ipa_dma_w.va + kDmaTreCmd + slot * 16u;
        for (unsigned b = 0; b < 16u; ++b) td[b] = tre[b];
    }
    gM->cmd_tre_idx = first + count;
    dmaWmb();
    gsiChDoorbell(BABYLON_IPA_GSI_CH_CMD, kDmaTreCmd, 256u, gM->cmd_tre_idx);

    const uint32_t last_tre = (first + count - 1u) & 255u;
    const uint32_t ev_base = (uint32_t)(BABYLON_IPA_DMA_BASE + kDmaEvtCmd);
    const uint32_t tr_base = (uint32_t)(BABYLON_IPA_DMA_BASE + kDmaTreCmd);
    for (unsigned w = 0; w < 50000u; ++w) {
        const uint32_t hw = gsiRd(BABYLON_CGSI_EV_CNTXT_4 + BABYLON_IPA_GSI_EVT_CMD * BABYLON_CGSI_EV_STRIDE);
        const uint32_t hw_idx = (hw - ev_base) / 16u;
        if (hw_idx != (gM->cmd_ev_idx & 255u)) {
            dmaRmb();
            bool done = false;
            while ((gM->cmd_ev_idx & 255u) != hw_idx) {
                volatile const uint8_t *ev = gM->ipa_dma_w.va + kDmaEvtCmd + (gM->cmd_ev_idx & 255u) * 16u;
                uint8_t eb[16];
                for (unsigned b = 0; b < 16u; ++b) eb[b] = ev[b];
                const uint32_t tre_i = (bm_le32(eb) - tr_base) / 16u;
                if (eb[15] == BABYLON_IPA_GSI_CH_CMD && tre_i == last_tre) done = true;
                gM->cmd_ev_idx++;
            }
            gsiEvDoorbell(BABYLON_IPA_GSI_EVT_CMD, kDmaEvtCmd, 256u, gM->cmd_ev_idx);
            if (done) return true;
        }
        IODelay(20);
    }
    gM->cmd_ev_hw = gsiRd(BABYLON_CGSI_EV_CNTXT_4 + BABYLON_IPA_GSI_EVT_CMD * BABYLON_CGSI_EV_STRIDE);
    return false;
}

static void replenishRxRing(bool is_modem) {
    uint32_t &free_cnt = is_modem ? gM->rx_free_cnt : gM->lan_free_cnt;
    uint32_t &tre_idx  = is_modem ? gM->rx_tre_idx  : gM->lan_tre_idx;
    uint32_t &out_cnt  = is_modem ? gM->rx_out      : gM->lan_out;
    uint16_t *free_arr = is_modem ? gM->rx_free     : gM->lan_free;
    uint16_t *tre_map  = is_modem ? gM->rx_tre_buf  : gM->lan_tre_buf;
    const uint32_t buf_base = is_modem ? kDmaRxBuf : kDmaLanBuf;
    const uint32_t tre_off  = is_modem ? kDmaTreRx : kDmaTreLan;
    const uint32_t ch_id    = is_modem ? BABYLON_IPA_GSI_CH_RX : BABYLON_IPA_GSI_CH_LAN;
    const uint32_t cap      = is_modem ? kRxBufCnt : kLanBufCnt;

    bool queued = false;
    while (out_cnt < cap && free_cnt > 0u) {
        const uint16_t b = free_arr[--free_cnt];
        const uint64_t pa = BABYLON_IPA_DMA_BASE + buf_base + (uint64_t)b * kRxBufSz + kRxSkbPad;
        uint8_t tre[16];
        bm_gsi_tre_fill(tre, pa, (uint16_t)(kRxBufSz - kRxSkbPad), 0, 1, 0);
        const uint32_t slot = tre_idx & 255u;
        volatile uint8_t *td = gM->ipa_dma_w.va + tre_off + slot * 16u;
        for (unsigned i = 0; i < 16u; ++i) td[i] = tre[i];
        tre_map[slot] = b;
        tre_idx++;
        out_cnt++;
        queued = true;
    }
    if (queued) {
        dmaWmb();
        gsiChDoorbell(ch_id, tre_off, 256u, tre_idx);
    }
}

static void onQmapRxIp(void *, uint8_t mux_id, const uint8_t *ip, size_t ip_len) {
    (void)mux_id;
    const size_t flen = babylon_cell_eth_wrap_rx(ip, ip_len, kBabylonCellHostMac, kBabylonCellGwMac,
                                                 gM->rx_eth, 2048u);
    if (flen && babylon_cellular_nic_rx_frame(gM->rx_eth, flen)) {
        gM->cell_rx_pkts++;
    }
}

static void pollModemTxLocked() {
    if (!gM->ipa_data_ready) return;
    const uint32_t ev_base = (uint32_t)(BABYLON_IPA_DMA_BASE + kDmaEvtTx);
    const uint32_t tr_base = (uint32_t)(BABYLON_IPA_DMA_BASE + kDmaTreTx);
    const uint32_t hw = gsiRd(BABYLON_CGSI_EV_CNTXT_4 + BABYLON_IPA_GSI_EVT_TX * BABYLON_CGSI_EV_STRIDE);
    const uint32_t hw_idx = (hw - ev_base) / 16u;
    if (hw_idx == (gM->tx_ev_idx & 511u)) {
        gsiEnableIeob(BABYLON_IPA_GSI_EVT_TX);
        return;
    }
    dmaRmb();
    while ((gM->tx_ev_idx & 511u) != hw_idx) {
        volatile const uint8_t *ev = gM->ipa_dma_w.va + kDmaEvtTx + (gM->tx_ev_idx & 511u) * 16u;
        uint8_t eb[16];
        for (unsigned b = 0; b < 16u; ++b) eb[b] = ev[b];
        const uint32_t tre_i = (bm_le32(eb) - tr_base) / 16u;
        if (eb[15] == BABYLON_IPA_GSI_CH_TX && gM->tx_out > 0u) {
            const uint32_t oldest = gM->tx_tre_idx - gM->tx_out;
            const uint32_t done = ((tre_i - (oldest & 511u)) & 511u) + 1u;
            gM->tx_out = (done <= gM->tx_out) ? (gM->tx_out - done) : 0u;
        }
        gM->tx_ev_idx++;
    }
    gsiEvDoorbell(BABYLON_IPA_GSI_EVT_TX, kDmaEvtTx, 512u, gM->tx_ev_idx);
    gsiEnableIeob(BABYLON_IPA_GSI_EVT_TX);
}

static void pollModemRx() {
    if (!gM->ipa_data_ready) return;
    // Drain AP_MODEM_RX (ch 1, evt 3)
    {
        const uint32_t ev_base = (uint32_t)(BABYLON_IPA_DMA_BASE + kDmaEvtRx);
        const uint32_t tr_base = (uint32_t)(BABYLON_IPA_DMA_BASE + kDmaTreRx);
        const uint32_t hw = gsiRd(BABYLON_CGSI_EV_CNTXT_4 + BABYLON_IPA_GSI_EVT_RX * BABYLON_CGSI_EV_STRIDE);
        const uint32_t hw_idx = (hw - ev_base) / 16u;
        if (hw_idx != (gM->rx_ev_idx & 255u)) {
            dmaRmb();
            while ((gM->rx_ev_idx & 255u) != hw_idx) {
                volatile const uint8_t *ev = gM->ipa_dma_w.va + kDmaEvtRx + (gM->rx_ev_idx & 255u) * 16u;
                uint8_t eb[16];
                for (unsigned b = 0; b < 16u; ++b) eb[b] = ev[b];
                const uint32_t tre_i = (bm_le32(eb) - tr_base) / 16u;
                const uint32_t rlen = bm_le16(eb + 8);
                const uint16_t b = gM->rx_tre_buf[tre_i & 255u];
                if (eb[15] == BABYLON_IPA_GSI_CH_RX && rlen > 0u && rlen <= (kRxBufSz - kRxSkbPad)) {
                    const uint8_t *buf = const_cast<const uint8_t *>(
                        reinterpret_cast<const volatile uint8_t *>(gM->ipa_dma_w.va + kDmaRxBuf + (uint64_t)b * kRxBufSz + kRxSkbPad));
                    gM->cell_rx_frames++;
                    gM->rx_last_len = rlen;
                    if (rlen >= 8u) {
                        gM->rx_peek0 = ((uint32_t)buf[0] << 24) | ((uint32_t)buf[1] << 16) | ((uint32_t)buf[2] << 8) | buf[3];
                        gM->rx_peek1 = ((uint32_t)buf[4] << 24) | ((uint32_t)buf[5] << 16) | ((uint32_t)buf[6] << 8) | buf[7];
                    }
                    babylon_qmap_decode_agg(buf, rlen, gM->qmap_mode, onQmapRxIp, nullptr);
                }
                if (gM->rx_free_cnt < kRxBufCnt) gM->rx_free[gM->rx_free_cnt++] = b;
                if (gM->rx_out > 0u) gM->rx_out--;
                gM->rx_ev_idx++;
            }
            gsiEvDoorbell(BABYLON_IPA_GSI_EVT_RX, kDmaEvtRx, 256u, gM->rx_ev_idx);
            replenishRxRing(true);
        }
        gsiEnableIeob(BABYLON_IPA_GSI_EVT_RX);
    }
    // Drain AP_LAN_RX (ch 13, evt 1) exception ring so it never stalls
    {
        const uint32_t ev_base = (uint32_t)(BABYLON_IPA_DMA_BASE + kDmaEvtLan);
        const uint32_t tr_base = (uint32_t)(BABYLON_IPA_DMA_BASE + kDmaTreLan);
        const uint32_t hw = gsiRd(BABYLON_CGSI_EV_CNTXT_4 + BABYLON_IPA_GSI_EVT_LAN * BABYLON_CGSI_EV_STRIDE);
        const uint32_t hw_idx = (hw - ev_base) / 16u;
        if (hw_idx != (gM->lan_ev_idx & 255u)) {
            dmaRmb();
            while ((gM->lan_ev_idx & 255u) != hw_idx) {
                volatile const uint8_t *ev = gM->ipa_dma_w.va + kDmaEvtLan + (gM->lan_ev_idx & 255u) * 16u;
                uint8_t eb[16];
                for (unsigned b = 0; b < 16u; ++b) eb[b] = ev[b];
                const uint32_t tre_i = (bm_le32(eb) - tr_base) / 16u;
                const uint16_t b = gM->lan_tre_buf[tre_i & 255u];
                if (gM->lan_free_cnt < kLanBufCnt) gM->lan_free[gM->lan_free_cnt++] = b;
                if (gM->lan_out > 0u) gM->lan_out--;
                gM->lan_ev_idx++;
            }
            gsiEvDoorbell(BABYLON_IPA_GSI_EVT_LAN, kDmaEvtLan, 256u, gM->lan_ev_idx);
            replenishRxRing(false);
        }
        gsiEnableIeob(BABYLON_IPA_GSI_EVT_LAN);
    }
}

static void serviceIpaIrq() {
    if (!gM->ipa_regs_ok) return;
    const uint32_t st = ipaRd(BABYLON_CIPA_IRQ_STTS);
    if (!st) return;
    if (st & (1u << 14)) { // TX_SUSPEND
        for (uint32_t u = 0; u < 2u; ++u) {
            const uint32_t info = ipaRd(BABYLON_CIPA_IRQ_SUSPEND_INFO + u * 4u);
            if (info) ipaWr(BABYLON_CIPA_IRQ_SUSPEND_CLR + u * 4u, info);
        }
    }
    ipaWr(BABYLON_CIPA_IRQ_CLR, st);
}

static void gsiSpiHandler(void *) {
    if (!gM) return;
    __atomic_fetch_add(&gM->gsi_irqs, 1u, __ATOMIC_RELAXED);
    gsiServiceIrq(nullptr);
    wakeThread(kEvIpa);
}

static void ipaSpiHandler(void *) {
    if (!gM) return;
    __atomic_fetch_add(&gM->ipa_irqs, 1u, __ATOMIC_RELAXED);
    serviceIpaIrq();
    wakeThread(kEvIpa);
}

static int doIpaSetup() {
    if (gM->ipa_data_ready) return 0;
    if (!gM->ipa_regs_ok) doIpaProbe(true);
    if (!gM->ipa_regs_ok) return -ENODEV;
    if (!mapWin(gM->ipa_shared_w, BABYLON_IPA_SHARED_BASE, BABYLON_IPA_SHARED_SIZE, kIOMapInhibitCache) ||
        !mapWin(gM->ipa_dma_w, BABYLON_IPA_DMA_BASE, BABYLON_IPA_DMA_SIZE, kIOMapWriteCombineCache)) {
        setNote("dma_map");
        return -ENOMEM;
    }
    if (!bypassIpaSmmu()) return -EIO;

    // 1. IPA v5.5 hardware config (keep CLKON_CFG untouched on v4.5+, exact Qtime order)
    ipaWr(BABYLON_CIPA_COMP_CFG, ipaRd(BABYLON_CIPA_COMP_CFG) | 0x180u);
    ipaWr(BABYLON_CIPA_QSB_MAX_WRITES, 0u);
    ipaWr(BABYLON_CIPA_QSB_MAX_READS, 12u | (8u << 4));
    ipaWr(BABYLON_CIPA_TIMERS_XO_DIV, 0u);
    ipaWr(BABYLON_CIPA_TIMERS_PULSE_GRAN, 3u | (4u << 3) | (5u << 6) | (5u << 9));
    ipaWr(BABYLON_CIPA_TIMERS_XO_DIV, 191u);
    ipaWr(BABYLON_CIPA_TIMERS_XO_DIV, 191u | (1u << 31));
    ipaWr(BABYLON_CIPA_IDLE_IND_CFG, 256u);

    // SM8550 IPA v5.5 resource group limits (inline writes to save __TEXT,__const)
    ipaWr(BABYLON_CIPA_SRC_RSRC_GRP_01 + 0x00u, 0x0a040903u); ipaWr(BABYLON_CIPA_SRC_RSRC_GRP_23 + 0x00u, 0u); ipaWr(BABYLON_CIPA_SRC_RSRC_GRP_45 + 0x00u, 0x3f003f01u);
    ipaWr(BABYLON_CIPA_SRC_RSRC_GRP_01 + 0x20u, 0x0c0c0909u); ipaWr(BABYLON_CIPA_SRC_RSRC_GRP_23 + 0x20u, 0u); ipaWr(BABYLON_CIPA_SRC_RSRC_GRP_45 + 0x20u, 0x00000a0au);
    ipaWr(BABYLON_CIPA_SRC_RSRC_GRP_01 + 0x40u, 0x18180909u); ipaWr(BABYLON_CIPA_SRC_RSRC_GRP_23 + 0x40u, 0u); ipaWr(BABYLON_CIPA_SRC_RSRC_GRP_45 + 0x40u, 0x00001414u);
    ipaWr(BABYLON_CIPA_SRC_RSRC_GRP_01 + 0x60u, 0x3f003f00u); ipaWr(BABYLON_CIPA_SRC_RSRC_GRP_23 + 0x60u, 0u); ipaWr(BABYLON_CIPA_SRC_RSRC_GRP_45 + 0x60u, 0x3f003f01u);
    ipaWr(BABYLON_CIPA_SRC_RSRC_GRP_01 + 0x80u, 0x10101616u); ipaWr(BABYLON_CIPA_SRC_RSRC_GRP_23 + 0x80u, 0u); ipaWr(BABYLON_CIPA_SRC_RSRC_GRP_45 + 0x80u, 0x00001010u);
    ipaWr(BABYLON_CIPA_DST_RSRC_GRP_01 + 0x00u, 0x05050606u); ipaWr(BABYLON_CIPA_DST_RSRC_GRP_23 + 0x00u, 0u); ipaWr(BABYLON_CIPA_DST_RSRC_GRP_45 + 0x00u, 0u); ipaWr(BABYLON_CIPA_DST_RSRC_GRP_67 + 0x00u, 0x00002727u);
    ipaWr(BABYLON_CIPA_DST_RSRC_GRP_01 + 0x20u, 0x03000300u); ipaWr(BABYLON_CIPA_DST_RSRC_GRP_23 + 0x20u, 0u); ipaWr(BABYLON_CIPA_DST_RSRC_GRP_45 + 0x20u, 0u); ipaWr(BABYLON_CIPA_DST_RSRC_GRP_67 + 0x20u, 0u);
    ipaWr(BABYLON_CIPA_DST_RSRC_GRP_01 + 0x40u, 0x3f003f00u); ipaWr(BABYLON_CIPA_DST_RSRC_GRP_23 + 0x40u, 0u); ipaWr(BABYLON_CIPA_DST_RSRC_GRP_45 + 0x40u, 0u); ipaWr(BABYLON_CIPA_DST_RSRC_GRP_67 + 0x40u, 0u);

    // Write IPA shared-memory canaries (0xdeadbeef) before all SM8550 canary_count=2 regions
    const uint16_t cb[15] = {
        0x1288u, 0x1308u, 0x1388u, 0x1408u, 0x1488u, 0x1528u, 0x15c8u, 0x1668u,
        0x1708u, 0x1b40u, 0x2868u, 0x29b8u, 0x2cd0u, 0x3898u, 0x4ee8u
    };
    for (unsigned i = 0; i < 15u; ++i) {
        const uint32_t base = gM->ipa_mem_off + cb[i];
        if (base >= 8u && base <= BABYLON_IPA_SHARED_SIZE) {
            wr32(gM->ipa_shared_w, base - 4u, 0xdeadbeefu);
            wr32(gM->ipa_shared_w, base - 8u, 0xdeadbeefu);
        }
    }
    ipaWr(BABYLON_CIPA_IRQ_EN, (1u << 2) | (1u << 3));

    // 2. Check GSI v5.0 enabled (modem loads GSI firmware on SM8550)
    gM->gsi_status = gsiRd(BABYLON_CGSI_STATUS);
    if (!(gM->gsi_status & 1u)) {
        setNote("no_gsi");
        return -EAGAIN;
    }

    // Zero rings + zero buffer + command payload pool + table
    for (uint32_t off = 0; off < 0x15000u; off += 4u) wr32(gM->ipa_dma_w, off, 0u);

    gsiWr(BABYLON_CGSI_INTSET, 1u); // IRQ mode
    gsiTypeUpdate(0u);
    gsiWr(BABYLON_CGSI_SRC_CH_IRQ_MSK, 0u);
    gsiWr(BABYLON_CGSI_SRC_EV_IRQ_MSK, 0u);
    gsiWr(BABYLON_CGSI_GLOB_IRQ_EN, 0u);
    gsiWr(BABYLON_CGSI_SRC_IEOB_IRQ_MSK, 0u);
    gsiWr(BABYLON_CGSI_INTER_EE_CH_MSK, 0u);
    gsiWr(BABYLON_CGSI_INTER_EE_EV_MSK, 0u);
    gsiWr(BABYLON_CGSI_GSI_IRQ_EN, 0u);
    gsiWr(BABYLON_CGSI_ERROR_LOG, 0u);
    gM->gsi_hw2 = gsiRd(BABYLON_CGSI_HW_PARAM_2);
    gM->gsi_hw4 = gsiRd(BABYLON_CGSI_HW_PARAM_4);
    gsiWr(BABYLON_CGSI_GLOB_IRQ_EN, 1u);
    gsiWr(BABYLON_CGSI_GSI_IRQ_EN, 0x0eu);
    gsiTypeUpdate(0x04u | 0x40u); // GLOB_EE | GENERAL

    // Allocate & program 4 AP GSI channels (ch12/ev0, ch13/ev1, ch11/ev2, ch1/ev3)
    if (!gsiAllocAndProgramPair(BABYLON_IPA_GSI_CH_CMD, BABYLON_IPA_GSI_EVT_CMD, kDmaTreCmd, kDmaEvtCmd, 256u, 20u, true, true) ||
        !gsiAllocAndProgramPair(BABYLON_IPA_GSI_CH_LAN, BABYLON_IPA_GSI_EVT_LAN, kDmaTreLan, kDmaEvtLan, 256u, 9u, false, false) ||
        !gsiAllocAndProgramPair(BABYLON_IPA_GSI_CH_TX,  BABYLON_IPA_GSI_EVT_TX,  kDmaTreTx,  kDmaEvtTx,  512u, 25u, true, false) ||
        !gsiAllocAndProgramPair(BABYLON_IPA_GSI_CH_RX,  BABYLON_IPA_GSI_EVT_RX,  kDmaTreRx,  kDmaEvtRx,  256u, 9u, false, false)) {
        setNote("gsi_alloc");
        return -EIO;
    }

    // 3. Program AP endpoints, start AP_COMMAND_TX, run mem_setup + table_setup
    programAllApEndpoints();
    if (!gsiChCmd(BABYLON_IPA_GSI_CH_CMD, 1u, 2u)) { setNote("cmd_start"); return -EIO; }

    const uint64_t zero_pa = BABYLON_IPA_DMA_BASE + kDmaZero;
    const uint64_t tbl_pa  = BABYLON_IPA_DMA_BASE + kDmaTbl;
    {
        uint8_t tbl[256];
        memset(tbl, 0, sizeof(tbl));
        bm_put64(tbl + 0u, 0ull);
        bm_put64(tbl + 8u, (1ull << 2) | (1ull << 12) | (1ull << 15));
        for (unsigned i = 0; i < 20u; ++i) bm_put64(tbl + 16u + i * 8u, tbl_pa);
        volatile uint8_t *dst = gM->ipa_dma_w.va + kDmaTbl;
        for (unsigned i = 0; i < sizeof(tbl); ++i) dst[i] = tbl[i];
        dmaWmb();
    }

    {
        IpaImmCmd c[5];
        memset(c, 0, sizeof(c));
        c[0].opcode = 0x9u; c[0].len = 16u;
        bm_put64(c[0].payload, zero_pa);
        bm_put32(c[0].payload + 8u, 0x240u | (((gM->ipa_mem_off + 0x1708u) & 0xffffu) << 12));
        c[1].opcode = 0x13u; c[1].len = 16u;
        bm_put16(c[1].payload + 2u, 0xb20u); bm_put16(c[1].payload + 4u, (uint16_t)(gM->ipa_mem_off + 0x1b40u));
        bm_put64(c[1].payload + 8u, zero_pa);
        c[2].opcode = 0x13u; c[2].len = 16u;
        bm_put16(c[2].payload + 2u, 0x200u); bm_put16(c[2].payload + 4u, (uint16_t)(gM->ipa_mem_off + 0x2660u));
        bm_put64(c[2].payload + 8u, zero_pa);
        c[3].opcode = 0x13u; c[3].len = 16u;
        bm_put16(c[3].payload + 2u, 0x60u); bm_put16(c[3].payload + 4u, (uint16_t)(gM->ipa_mem_off + 0x2868u));
        bm_put64(c[3].payload + 8u, zero_pa);
        c[4].opcode = 0x13u; c[4].len = 16u;
        bm_put16(c[4].payload + 2u, 0x0d48u); bm_put16(c[4].payload + 4u, (uint16_t)(gM->ipa_mem_off + 0x3898u));
        bm_put64(c[4].payload + 8u, zero_pa);
        if (!runIpaCmds(c, 5u)) { setNote("mem_tmo"); return -ETIMEDOUT; }
    }
    ipaWr(BABYLON_CIPA_LOCAL_PKT_PROC, (gM->ipa_mem_off + 0x1b40u) & 0x3ffffu);

    {
        IpaImmCmd c[4];
        memset(c, 0, sizeof(c));
        const uint16_t ops[4]  = {0x3u, 0x4u, 0x7u, 0x8u};
        const uint16_t hoff[4] = {0x1288u, 0x1388u, 0x1488u, 0x15c8u};
        const uint16_t noff[4] = {0x1308u, 0x1408u, 0x1528u, 0x1668u};
        const uint16_t sz[4]   = {32u, 32u, 152u, 152u}; // route table is 0x98 (152B), preserves canaries!
        for (unsigned i = 0; i < 4u; ++i) {
            c[i].opcode = ops[i]; c[i].len = 24u;
            const uint64_t ta = tbl_pa + (i < 2u ? 8u : 16u);
            bm_put64(c[i].payload + 0u, ta);
            const uint64_t fl = (uint64_t)(sz[i] & 0xfffu)
                              | ((uint64_t)((gM->ipa_mem_off + hoff[i]) & 0xffffu) << 12)
                              | ((uint64_t)(sz[i] & 0xfffu) << 28)
                              | ((uint64_t)((gM->ipa_mem_off + noff[i]) & 0xffffu) << 40);
            bm_put64(c[i].payload + 8u, fl);
            bm_put64(c[i].payload + 16u, ta);
        }
        if (!runIpaCmds(c, 4u)) { setNote("tbl_tmo"); return -ETIMEDOUT; }
    }

    // 4. Start AP_LAN_RX, AP_MODEM_TX, AP_MODEM_RX and replenish RX buffers
    gM->lan_free_cnt = kLanBufCnt;
    for (uint32_t i = 0; i < kLanBufCnt; ++i) gM->lan_free[i] = (uint16_t)(kLanBufCnt - 1u - i);
    gM->rx_free_cnt = kRxBufCnt;
    for (uint32_t i = 0; i < kRxBufCnt; ++i) gM->rx_free[i] = (uint16_t)(kRxBufCnt - 1u - i);

    if (!gsiChCmd(BABYLON_IPA_GSI_CH_LAN, 1u, 2u) ||
        !gsiChCmd(BABYLON_IPA_GSI_CH_TX,  1u, 2u) ||
        !gsiChCmd(BABYLON_IPA_GSI_CH_RX,  1u, 2u)) {
        setNote("data_start");
        return -EIO;
    }
    ipaWr(BABYLON_CIPA_IRQ_SUSPEND_EN, (1u << BABYLON_IPA_EP_AP_LAN_RX) | (1u << BABYLON_IPA_EP_AP_MODEM_RX));
    ipaWr(BABYLON_CIPA_IRQ_EN, ipaRd(BABYLON_CIPA_IRQ_EN) | (1u << 14));
    ipaWr(BABYLON_CIPA_ROUTE, BABYLON_IPA_EP_AP_LAN_RX | (BABYLON_IPA_EP_AP_LAN_RX << 8) | (1u << 26) | (1u << 27));
    gsiEnableIeob(BABYLON_IPA_GSI_EVT_LAN);
    gsiEnableIeob(BABYLON_IPA_GSI_EVT_TX);
    gsiEnableIeob(BABYLON_IPA_GSI_EVT_RX);
    replenishRxRing(false);
    replenishRxRing(true);

    if (!gM->ipa_irqs_attached && armcpu_spi_attach) {
        armcpu_spi_attach(32u + BABYLON_GSI_SPI, false, gsiSpiHandler, nullptr, nullptr, nullptr);
        armcpu_spi_attach(32u + BABYLON_IPA_SPI, true, ipaSpiHandler, nullptr, nullptr, nullptr);
        gM->ipa_irqs_attached = true;
    }
    gM->ipa_data_ready = true;
    setNote("ipa_rdy");
    return 0;
}

static int cellularTxMbuf(mbuf_t m) {
    if (!m) return 0;
    if (!gM || !gM->tx_lock || !gM->tx_frame) { mbuf_freem(m); return ENXIO; }
    const size_t len = mbuf_pkthdr_len(m);
    if (len < BABYLON_CELL_ETH_HDR_LEN || len > 2048u) {
        mbuf_freem(m);
        __atomic_fetch_add(&gM->cell_tx_drops, 1u, __ATOMIC_RELAXED);
        return 0;
    }

    uint8_t arp_reply[BABYLON_CELL_ARP_PKT_LEN];
    IOLockLock(gM->tx_lock);
    const errno_t cerr = mbuf_copydata(m, 0, len, gM->tx_frame);
    mbuf_freem(m);
    if (cerr != 0) {
        gM->cell_tx_drops++;
        IOLockUnlock(gM->tx_lock);
        return 0;
    }
    const BabylonEthTxAction act = babylon_cell_eth_classify_tx(
        gM->tx_frame, len, kBabylonCellHostMac, kBabylonCellGwMac, arp_reply);
    if (act == BABYLON_ETH_TX_ARP_REPLY) {
        gM->cell_arp_replies++;
        IOLockUnlock(gM->tx_lock);
        babylon_cellular_nic_rx_frame(arp_reply, BABYLON_CELL_ARP_PKT_LEN);
        return 0;
    }
    if (act != BABYLON_ETH_TX_IP) {
        gM->cell_tx_drops++;
        IOLockUnlock(gM->tx_lock);
        return 0;
    }
    if (!gM->ipa_data_ready || !gM->nic_link_up) {
        gM->cell_tx_drops++;
        IOLockUnlock(gM->tx_lock);
        return 0;
    }
    if (gM->tx_out >= kTxSlotCnt) pollModemTxLocked();
    if (gM->tx_out >= kTxSlotCnt) {
        gM->cell_tx_drops++;
        IOLockUnlock(gM->tx_lock);
        return ENOBUFS;
    }
    const uint32_t slot = gM->tx_tre_idx % kTxSlotCnt;
    uint8_t *dst = const_cast<uint8_t *>(
        reinterpret_cast<volatile uint8_t *>(gM->ipa_dma_w.va + kDmaTxBuf + (uint64_t)slot * kTxSlotSz));
    const size_t qlen = babylon_qmap_encode(1u, gM->qmap_mode,
                                            gM->tx_frame + BABYLON_CELL_ETH_HDR_LEN,
                                            len - BABYLON_CELL_ETH_HDR_LEN,
                                            dst, kTxSlotSz);
    if (!qlen) {
        gM->cell_tx_drops++;
        IOLockUnlock(gM->tx_lock);
        return EMSGSIZE;
    }
    uint8_t tre[16];
    bm_gsi_tre_fill(tre, BABYLON_IPA_DMA_BASE + kDmaTxBuf + (uint64_t)slot * kTxSlotSz,
                    (uint16_t)qlen, 0, 1, 1);
    volatile uint8_t *td = gM->ipa_dma_w.va + kDmaTreTx + (gM->tx_tre_idx & 511u) * 16u;
    for (unsigned i = 0; i < 16u; ++i) td[i] = tre[i];
    gM->tx_tre_idx++;
    gM->tx_out++;
    dmaWmb();
    gsiChDoorbell(BABYLON_IPA_GSI_CH_TX, kDmaTreTx, 512u, gM->tx_tre_idx);
    gM->cell_tx_pkts++;
    IOLockUnlock(gM->tx_lock);
    return 0;
}

static bool doNicCreate() {
    if (gM->nic_created) return true;
    if (babylon_cellular_nic_create(cellularTxMbuf)) {
        gM->nic_created = true;
        setNote("nic_ok");
        return true;
    }
    setNote("nic_err");
    return false;
}

static int sendQmiSync(uint32_t svc, const uint8_t *req, uint32_t req_len, uint16_t msg_id, uint16_t txn, unsigned timeout_ms) {
    uint32_t node = 0, port = 0;
    if (findRemoteSvc(svc, &node, &port)) return -ENODEV;
    gM->wait_txn = txn;
    gM->wait_msg = msg_id;
    gM->wait_done = false;
    gM->wait_qmi_err = 0xffffu;
    gM->wait_rsp_len = 0u;
    if (qcom_qrtr_send_data(&gM->qrtr, BABYLON_PORT_QMI_CLIENT, node, port, req, req_len)) {
        gM->wait_msg = 0u;
        return -EIO;
    }
    uint64_t dl;
    clock_interval_to_deadline(timeout_ms, kMillisecondScale, &dl);
    while (!gM->wait_done && mach_absolute_time() < dl) {
        serviceGlink();
        if (gM->wait_done) break;
        IOSleep(10);
    }
    gM->wait_msg = 0u;
    if (!gM->wait_done) return -ETIMEDOUT;
    return gM->wait_qmi_err == 0u ? 0 : (int)gM->wait_qmi_err;
}

static void doDial() {
    if (!gM->glink_started) { setNote("no_boot"); return; }
    doNicCreate();
    if (!gM->ipa_data_ready && doIpaSetup() != 0) return;
    if (!gM->ipa_qmi_21) {
        doIpaQmiInitDriver();
        for (unsigned i = 0; i < 80u && !gM->ipa_qmi_22; ++i) { serviceGlink(); IOSleep(25); }
    } else if (!gM->ipa_qmi_22) {
        for (unsigned i = 0; i < 40u && !gM->ipa_qmi_22; ++i) { serviceGlink(); IOSleep(25); }
    }

    uint8_t req[160];
    {
        const uint16_t txn = ++gM->qmi_txn;
        const uint32_t n = bm_dpm_build_open_port(req, sizeof(req), txn);
        gM->dpm_rc = sendQmiSync(BABYLON_SVC_DPM, req, n, BABYLON_DPM_OPEN_PORT, txn, 2000u);
    }
    {
        const uint32_t daps[3] = {BABYLON_QMI_DAP_QMAP, BABYLON_QMI_DAP_QMAPV5, BABYLON_QMI_DAP_QMAPV4};
        gM->wda_rc = -1;
        for (unsigned i = 0; i < 3u; ++i) {
            const uint16_t txn = ++gM->qmi_txn;
            const uint32_t n = bm_wda_build_set_data_format(req, sizeof(req), txn, daps[i]);
            gM->wda_rc = sendQmiSync(BABYLON_SVC_WDA, req, n, BABYLON_WDA_SET_DATA_FORMAT, txn, 2000u);
            if (gM->wda_rc == 0) {
                QcomQmiMessage rm;
                uint32_t sz = 0;
                if (!qcom_qmi_parse(gM->wait_rsp, gM->wait_rsp_len, &rm)) {
                    if (const uint8_t *v = qcom_qmi_tlv(&rm, 0x12u, &sz); v && sz >= 4u) gM->wda_ul_dap = bm_le32(v);
                    if (const uint8_t *v = qcom_qmi_tlv(&rm, 0x13u, &sz); v && sz >= 4u) gM->wda_dl_dap = bm_le32(v);
                }
                const uint32_t eff = gM->wda_dl_dap ? gM->wda_dl_dap : gM->wda_ul_dap;
                if (eff == 0u && i < 2u) continue;
                const uint32_t use = eff ? eff : daps[i];
                const int new_mode = (use == BABYLON_QMI_DAP_QMAP) ? BABYLON_QMAP_MODE_V1
                                   : (use == BABYLON_QMI_DAP_QMAPV5 ? BABYLON_QMAP_MODE_V5 : BABYLON_QMAP_MODE_V4);
                if (new_mode != gM->qmap_mode) {
                    gM->qmap_mode = new_mode;
                    if (gM->ipa_regs_ok) programModemDataEps(gM->qmap_mode);
                }
                break;
            }
        }
    }
    {
        uint16_t txn = ++gM->qmi_txn;
        uint32_t n = bm_wds_build_bind_mux(req, sizeof(req), txn, 1u);
        gM->bind_rc = sendQmiSync(BABYLON_SVC_WDS, req, n, BABYLON_WDS_BIND_MUX, txn, 2000u);
        txn = ++gM->qmi_txn;
        n = bm_wds_build_set_ip_family(req, sizeof(req), txn, 4u);
        (void)sendQmiSync(BABYLON_SVC_WDS, req, n, BABYLON_WDS_SET_IP_FAMILY, txn, 2000u);
    }
    {
        const uint16_t txn = ++gM->qmi_txn;
        const uint32_t n = bm_wds_build_start_net(req, sizeof(req), txn, gM->req_apn[0] ? gM->req_apn : nullptr);
        const int rc = sendQmiSync(BABYLON_SVC_WDS, req, n, BABYLON_WDS_START_NET, txn, 8000u);
        if (rc != 0 && rc != 26) { // 26 = QMI_ERR_NO_EFFECT (already connected)
            gM->last_err = rc;
            snprintf(gM->note, sizeof(gM->note), "wds_err=%d", rc);
            return;
        }
        if (rc == 0) {
            QcomQmiMessage rm;
            uint32_t sz = 0;
            if (!qcom_qmi_parse(gM->wait_rsp, gM->wait_rsp_len, &rm)) {
                if (const uint8_t *v = qcom_qmi_tlv(&rm, 0x01u, &sz); v && sz >= 4u) gM->wds_pkt_handle = bm_le32(v);
            }
        }
    }
    {
        const uint16_t txn = ++gM->qmi_txn;
        const uint32_t n = bm_wds_build_get_settings(req, sizeof(req), txn);
        if (sendQmiSync(BABYLON_SVC_WDS, req, n, BABYLON_WDS_GET_SETTINGS, txn, 3000u) == 0) {
            bm_wds_parse_settings(gM->wait_rsp, gM->wait_rsp_len, &gM->ip_cfg);
        }
    }
    if (gM->nic_created) {
        babylon_cellular_nic_link(true);
        gM->nic_link_up = true;
    }
    setNote(gM->ipa_data_ready ? "dial_ok" : "dial_ok_nogsi");
}

static void doHangup() {
    if (gM->wds_pkt_handle && gM->glink_started) {
        uint8_t req[32];
        const uint16_t txn = ++gM->qmi_txn;
        const uint32_t n = bm_wds_build_stop_net(req, sizeof(req), txn, gM->wds_pkt_handle);
        (void)sendQmiSync(BABYLON_SVC_WDS, req, n, BABYLON_WDS_STOP_NET, txn, 2000u);
    }
    gM->wds_pkt_handle = 0u;
    memset(&gM->ip_cfg, 0, sizeof(gM->ip_cfg));
    if (gM->nic_created) {
        babylon_cellular_nic_link(false);
        gM->nic_link_up = false;
    }
    setNote("hangup");
}

static void doStop() {
    doHangup();
    if (gM->stage >= StSmp2p && gM->p2p.out && gM->stop_entry >= 0) {
        if (qcom_smp2p_update(&gM->p2p, gM->stop_entry, 1u, 1u)) kickMpssSmp2p();
        IOSleep(200);
    }
    if (gM->stage >= StModemLoaded) {
        (void)doScm(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_SHUTDOWN, qcom_scm_args(1, 0, 0, 0), BABYLON_PAS_MPSS, 0, 0, 0);
    }
    if (gM->stage >= StDtb) {
        (void)doScm(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_SHUTDOWN, qcom_scm_args(1, 0, 0, 0), BABYLON_PAS_MPSS_DTB, 0, 0, 0);
    }
    if (gM->ipa_fw_loaded) {
        (void)doScm(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_SHUTDOWN, qcom_scm_args(1, 0, 0, 0), BABYLON_PAS_IPA, 0, 0, 0);
        gM->ipa_fw_loaded = false;
    }
    gM->glink_started = false;
    gM->ipa_data_ready = false;
    gM->ipa_qmi_20 = gM->ipa_qmi_21 = gM->ipa_qmi_35 = gM->ipa_qmi_22 = 0u;
    gM->ipa_qmi_21_err = 0u;
    gM->initial_queried = false;
    gM->uim_prov_sent = false;
    gM->dms_op_mode = -1;
    gM->nas_reg_state = -1;
    gM->nas_rsrp = -999;
    gM->stage = StIdle;
    setNote("stopped");
}

static void modemThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "babylon_modem");
    for (;;) {
        uint32_t ev = __atomic_exchange_n(&gM->pending_ev, 0u, __ATOMIC_ACQ_REL);
        if (!ev) {
            const uint32_t wait_ms = gM->ipa_data_ready ? 10u : (gM->glink_started ? 200u : 2000u);
            assert_wait_timeout((event_t)&gM->pending_ev, THREAD_UNINT, wait_ms, kMillisecondScale);
            ev = __atomic_exchange_n(&gM->pending_ev, 0u, __ATOMIC_ACQ_REL);
            if (ev) clear_wait(current_thread(), THREAD_AWAKENED);
            else {
                thread_block(THREAD_CONTINUE_NULL);
                ev = __atomic_exchange_n(&gM->pending_ev, 0u, __ATOMIC_ACQ_REL);
            }
        }
        const uint32_t cmd = __atomic_exchange_n(&gM->req_cmd, 0u, __ATOMIC_ACQ_REL);
        if (cmd == 1u) doProbe();
        else if (cmd == 2u) doIpaProbe(false);
        else if (cmd == 3u) doIpaProbe(true);
        else if (cmd == 4u) doBoot();
        else if (cmd == 5u) doIpaQmiInitDriver();
        else if (cmd == 6u) doSetOnline();
        else if (cmd == 7u) queryRadioStatus();
        else if (cmd == 8u) (void)doIpaSetup();
        else if (cmd == 9u) (void)doNicCreate();
        else if (cmd == 10u) doDial();
        else if (cmd == 11u) doHangup();
        else if (cmd == 12u) doStop();

        if (gM->stage >= StSmp2p) serviceSmp2p();
        if (gM->glink_started) {
            serviceGlink();
            if (!gM->initial_queried && gM->qrtr.remote_count >= 10 &&
                qcom_qrtr_find_remote(&gM->qrtr, BABYLON_SVC_DMS) >= 0 &&
                qcom_qrtr_find_remote(&gM->qrtr, BABYLON_SVC_UIM) >= 0 &&
                qcom_qrtr_find_remote(&gM->qrtr, BABYLON_SVC_NAS) >= 0) {
                gM->initial_queried = true;
                queryRadioStatus();
            }
        }
        if (gM->ipa_data_ready) {
            gsiServiceIrq(nullptr);
            serviceIpaIrq();
            pollModemRx();
            if (gM->tx_out > 0u) {
                IOLockLock(gM->tx_lock);
                pollModemTxLocked();
                IOLockUnlock(gM->tx_lock);
            }
        }
    }
}

static bool ensureInit() {
    if (gM) return true;
    ModemState *m = static_cast<ModemState *>(IOMallocData(sizeof(ModemState)));
    if (!m) return false;
    bzero(m, sizeof(*m));
    m->ipcrtr_storage = static_cast<uint8_t *>(IOMallocData(BABYLON_MPSS_IPCRTR_INTENT_CNT * BABYLON_MPSS_IPCRTR_INTENT_SZ));
    m->qmi_rsp = static_cast<uint8_t *>(IOMallocData(4096u));
    m->wait_rsp = static_cast<uint8_t *>(IOMallocData(4096u));
    m->tftp_buf = static_cast<uint8_t *>(IOMallocData(4096u));
    m->fw_chunk = static_cast<uint8_t *>(IOMallocData(65536u));
    m->tx_frame = static_cast<uint8_t *>(IOMallocData(2048u));
    m->rx_eth = static_cast<uint8_t *>(IOMallocData(2048u));
    if (!m->ipcrtr_storage || !m->qmi_rsp || !m->wait_rsp || !m->tftp_buf || !m->fw_chunk || !m->tx_frame || !m->rx_eth) {
        if (m->ipcrtr_storage) IOFreeData(m->ipcrtr_storage, BABYLON_MPSS_IPCRTR_INTENT_CNT * BABYLON_MPSS_IPCRTR_INTENT_SZ);
        if (m->qmi_rsp) IOFreeData(m->qmi_rsp, 4096u);
        if (m->wait_rsp) IOFreeData(m->wait_rsp, 4096u);
        if (m->tftp_buf) IOFreeData(m->tftp_buf, 4096u);
        if (m->fw_chunk) IOFreeData(m->fw_chunk, 65536u);
        if (m->tx_frame) IOFreeData(m->tx_frame, 2048u);
        if (m->rx_eth) IOFreeData(m->rx_eth, 2048u);
        IOFreeData(m, sizeof(ModemState));
        return false;
    }
    m->lock = IOLockAlloc();
    m->tx_lock = IOLockAlloc();
    m->qmap_mode = BABYLON_QMAP_MODE_V1;
    m->dms_op_mode = -1;
    m->uim_cards = -1;
    m->uim_slot0_state = -1;
    m->uim_slot1_state = -1;
    m->uim_app0_state = -1;
    m->uim_app1_state = -1;
    m->nas_reg_state = -1;
    m->nas_rsrp = -999;
    gM = m;
    thread_t th = nullptr;
    if (kernel_thread_start(modemThread, nullptr, &th) == KERN_SUCCESS) {
        gM->thread_started = true;
        thread_deallocate(th);
    }
    return true;
}

static void fmtIpv4(uint32_t ip, char out[16]) {
    if (!ip) { out[0] = '-'; out[1] = 0; return; }
    snprintf(out, 16u, "%u.%u.%u.%u", (ip >> 24) & 0xffu, (ip >> 16) & 0xffu, (ip >> 8) & 0xffu, ip & 0xffu);
}

} // namespace

extern "C" size_t babylon_modem_format_status(char *out, size_t cap) {
    if (!out || !cap) return 0;
    if (!gM) {
        return (size_t)snprintf(out, cap, "st=0 idle");
    }
    char ip_s[16], gw_s[16], nm_s[16], d1_s[16];
    fmtIpv4(gM->ip_cfg.ipv4, ip_s);
    fmtIpv4(gM->ip_cfg.gateway, gw_s);
    fmtIpv4(gM->ip_cfg.netmask, nm_s);
    fmtIpv4(gM->ip_cfg.dns1, d1_s);
    return (size_t)snprintf(
        out, cap,
        "st=%d err=%d scm=%lld/%#llx parts=%#x fw=%#x cmddb=%#x "
        "smp2p=%#x rdy=%ums irq=%u glink=%u/%u qrtr=%u(%u/%u) "
        "loc=%u/%u rmtfs=%u/%u/%u/%u tftp=%u/%u/%u "
        "ipa=%u(fw=%u,smmu=%u,dp=%u,fl=%#x,off=%#x,sz=%#x,gsi=%#x,q=%u/%u/%u/%u) "
        "dms=%d uim=%d(%d/%d,%d/%d) nas=%d(rat=%u,%u-%02u,rsrp=%d,plmn=%s) imei=%s "
        "nic=%u/%u qmap=%d(%u/%u,%d/%d/%d) hdl=%#x ip=%s gw=%s mask=%s dns=%s mtu=%u tx=%u/%u/%u rx=%u/%u/%u(%u:%08x%08x) arp=%u note=%s",
        gM->stage, gM->last_err, (long long)gM->last_scm_x0, (unsigned long long)gM->last_scm_x1,
        gM->part_mask, gM->fw_mask, gM->cmd_db_mask,
        gM->slave_bits, gM->ready_ms, gM->ipcc_irqs,
        gM->ipcrtr ? (unsigned)gM->ipcrtr->up : 0u, gM->glink.rx_messages,
        gM->qrtr.remote_count, gM->qrtr.rx_packets, gM->qrtr.tx_packets,
        gM->servloc_reqs, gM->servloc_ans,
        gM->rmtfs_opens, gM->rmtfs_reads, gM->rmtfs_writes, gM->rmtfs_allocs,
        gM->tftp_reqs, gM->tftp_ans, gM->tftp_reads,
        gM->ipa_regs_ok ? 1u : 0u, gM->ipa_fw_loaded ? 1u : 0u,
        gM->ipa_smmu_ok ? 1u : 0u, gM->ipa_data_ready ? 1u : 0u,
        gM->ipa_flavor0, gM->ipa_mem_off, gM->ipa_mem_sz, gM->gsi_status,
        gM->ipa_qmi_20, gM->ipa_qmi_21, gM->ipa_qmi_35, gM->ipa_qmi_22,
        gM->dms_op_mode, gM->uim_cards, gM->uim_slot0_state, gM->uim_app0_state,
        gM->uim_slot1_state, gM->uim_app1_state,
        gM->nas_reg_state, gM->nas_rat, gM->nas_mcc, gM->nas_mnc, gM->nas_rsrp,
        gM->plmn[0] ? gM->plmn : "-", gM->imei[0] ? gM->imei : "-",
        gM->nic_created ? 1u : 0u, gM->nic_link_up ? 1u : 0u,
        gM->qmap_mode, gM->wda_ul_dap, gM->wda_dl_dap, gM->dpm_rc, gM->wda_rc, gM->bind_rc, gM->wds_pkt_handle,
        ip_s, gw_s, nm_s, d1_s, gM->ip_cfg.mtu,
        gM->cell_tx_pkts, gM->tx_ev_idx, gM->cell_tx_drops, gM->cell_rx_pkts, gM->cell_rx_frames, gM->lan_ev_idx,
        gM->rx_last_len, gM->rx_peek0, gM->rx_peek1, gM->cell_arp_replies,
        gM->note);
}

extern "C" int babylon_modem_control(const char *cmd) {
    if (!cmd) return EINVAL;
    while (*cmd == ' ' || *cmd == '\t') cmd++;
    uint32_t c = 0;
    const char *apn = nullptr;
    if (!strncmp(cmd, "probe", 5)) c = 1u;
    else if (!strncmp(cmd, "ipaprobe", 8)) c = 2u;
    else if (!strncmp(cmd, "ipafw", 5)) c = 3u;
    else if (!strncmp(cmd, "ipasetup", 8)) c = 8u;
    else if (!strncmp(cmd, "boot", 4)) c = 4u;
    else if (!strncmp(cmd, "ipaqmi", 6)) c = 5u;
    else if (!strncmp(cmd, "online", 6)) c = 6u;
    else if (!strncmp(cmd, "query", 5)) c = 7u;
    else if (!strncmp(cmd, "nic", 3)) c = 9u;
    else if (!strncmp(cmd, "dial", 4)) {
        c = 10u;
        if (cmd[4] == ':') apn = cmd + 5;
    } else if (!strncmp(cmd, "hangup", 6)) c = 11u;
    else if (!strncmp(cmd, "stop", 4)) c = 12u;
    else return EINVAL;
    if (!ensureInit()) return ENOMEM;
    if (c == 10u) {
        if (apn && apn[0]) strlcpy(gM->req_apn, apn, sizeof(gM->req_apn));
        else gM->req_apn[0] = 0;
    }
    __atomic_store_n(&gM->req_cmd, c, __ATOMIC_RELEASE);
    wakeThread(kEvCmd);
    return 0;
}
