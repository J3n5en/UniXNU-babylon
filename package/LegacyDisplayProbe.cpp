// SPDX-License-Identifier: BSD-2-Clause-Patent
// Bounded offline original lifecycle instrument; no desktop claim.
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOUserClient.h>
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
#include <IOKit/pwr_mgt/RootDomain.h>
#endif
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSerialize.h>
#include <libkern/c++/OSData.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <sys/proc.h>
#include <pexpert/pexpert.h>
#include <mach/kmod.h>
#include <machine/machine_routines.h>
#include "LidClamshell.h"
#include "ShengDisplayStandby.h"
#include "BabylonOledUlps.h"
#include "TouchBoard.h"
extern "C" kmod_info_t g_kernel_kmod_info;
extern "C" void native_legacy_display_static_init(void) __asm__("__GLOBAL__sub_I_NativeLegacyDisplay.cpp");
extern "C" IOService *native_legacy_display_allocate(void);
extern "C" void sheng_external_display_static_init(void) __asm__("__GLOBAL__sub_I_ShengExternalDisplay.cpp") __attribute__((weak_import));
extern "C" IOService *sheng_external_display_allocate(void) __attribute__((weak_import));
extern "C" void native_gop_presenter_static_init(void) __asm__("__GLOBAL__sub_I_NativeGOPPresenter.cpp");
extern "C" IOService *native_gop_presenter_create(void);
static IOService *pendingLegacyDisplay;
static IOService *activeGOPPresenter,*activeGOPNub;
static IOService *activeExternalDisplay,*activeExternalNub;
// GPU hand-off presenter (fb-gpu=1, phase 4): lives beside the display driver, which offers it frames instead of copying them.
static IOService *gpuHandoffPresenter;
extern "C" bool native_gop_gpu_offer(IOService *,void *display,IOMemoryDescriptor *,uint64_t stride,uint32_t width,uint32_t height,uint32_t format);
extern "C" void native_gop_presenter_set_source(IOService *presenter,IOService *nub);
volatile uint32_t native_legacy_gpu_fallbacks,native_legacy_gpu_last_status;
static IOService *activeLegacyDisplay;
// Keep one diagnostic mapping alive until reboot, even after backend stop.
// The pulse is permanently closed before any system-frame copy.
static IOMemoryMap *diagnosticAnchorMapping;
extern "C" int boot_progress_pulse_anchor(uintptr_t,uint64_t,unsigned,unsigned,unsigned) __attribute__((weak_import));
static IORegistryEntry *unitScaleChosen;
static bool unitScaleAdded,unitRotationAdded;
// babylon (Xiaomi MIX Fold 3) dual-display bring-up telemetry & fold-state monitor.
// [0] valid, [1..11] DISP_CC (gdsc, ahb, mdp, pclk0, pclk1, byte0, byte0i, byte1, byte1i, esc0, esc1),
// [12..19] DSI0 (hw, ctrl, st0, clk, clkst, lane, dma, vid), [20..27] DSI1 (same),
// [28..35] INTF1/2 (timing_en, status, tear_check, autorefresh x2),
// [36..47] CTL0..3 (layer0, intf_active, flush x4),
// [48..55] first 2 active SSPP pipes (idx, src_size, src0_addr, stride0 x2),
// [56..61] TLMM IO+CTL (gpio 17, 86, 87, 133, 178, 186), [62] sec_off_applied, [63] reserved.
extern "C" {
volatile uint32_t babylon_disp_snap[64];
volatile uint32_t babylon_disp_ext[32];
volatile uint32_t babylon_fold_closed = 0;
volatile uint32_t babylon_fold_events = 0;
volatile uint32_t babylon_fold_gpio = 0;
volatile uint32_t babylon_active_display = 0; // 0=inner, 1=outer, 2=both
volatile uint32_t babylon_outer_native = 0;   // 1 when macOS display mode is native 1080x2520 outer
extern volatile uint32_t sheng_system_sleeping __attribute__((weak_import));
}

static volatile uint32_t *babylonMapAligned(uint64_t pa, uint64_t len, IOMemoryMap *&map);

static IOLock *volatile gBabylonDsiCmdLock = nullptr;
static IOLock *babylonLazyLock(IOLock *volatile *slot) {
    IOLock *l = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    if (l) return l;
    IOLock *fresh = IOLockAlloc();
    if (!fresh) return nullptr;
    IOLock *expected = nullptr;
    if (!__atomic_compare_exchange_n(slot, &expected, fresh, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        IOLockFree(fresh);
        return expected;
    }
    return fresh;
}
extern "C" void babylon_dsi_cmd_lock(void) {
    if (IOLock *l = babylonLazyLock(&gBabylonDsiCmdLock)) IOLockLock(l);
}
extern "C" void babylon_dsi_cmd_unlock(void) {
    if (IOLock *l = __atomic_load_n(&gBabylonDsiCmdLock, __ATOMIC_ACQUIRE)) IOLockUnlock(l);
}

// Sends a single MSM DSI 6G v2.7 LP DCS command packet over DSI0 or DSI1 using the reserved
// low-32-bit DMA slot (0xd0010c00, non-overlapping with AudioProbe 0xd0000000 and OLED backlight 0xd0010800).
static bool babylonSendDsiPacket(uint64_t dsiBase, const uint8_t *pkt, uint32_t bytes) {
    if (!pkt || !bytes || (bytes & 3u) || bytes > 64u) return false;
    IOMemoryMap *ccMap = nullptr, *dsiMap = nullptr, *dmaMap = nullptr;
    bool ok = false;
    if (volatile uint32_t *cc = babylonMapAligned(SHENG_DISP_CC_BASE, SHENG_DISP_CC_SIZE, ccMap)) {
        if (volatile uint32_t *dsi = babylonMapAligned(dsiBase, 0x1000u, dsiMap)) {
            constexpr uint64_t kDmaPage = 0xd0010000ULL;
            constexpr uint32_t kDmaOff = 0xc00u;
            IODeviceMemory *dm = IODeviceMemory::withRange(kDmaPage, 4096u);
            dmaMap = dm ? dm->map(kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
            if (dm) dm->release();
            if (dmaMap) {
                const uint32_t ctrlOff = sheng_dsi_reg_off(SHENG_DSI_XML_CTRL) / 4;
                const uint32_t st0Off = sheng_dsi_reg_off(SHENG_DSI_XML_STATUS0) / 4;
                const uint32_t dmaCtlOff = sheng_dsi_reg_off(SHENG_DSI_XML_CMD_DMA_CTRL) / 4;
                const uint32_t intrOff = sheng_dsi_reg_off(SHENG_DSI_XML_INTR_CTRL) / 4;
                babylon_dsi_cmd_lock();
                if (sheng_disp_mmio_clocks_ready(cc[SHENG_DISP_CC_MDSS_GDSC / 4], cc[SHENG_DISP_CC_AHB_CBCR / 4]) &&
                    sheng_disp_cbcr_is_running(cc[SHENG_DISP_CC_MDP_CBCR / 4]) &&
                    sheng_disp_cbcr_is_running(cc[SHENG_DISP_CC_ESC0_CBCR / 4]) &&
                    (dsi[ctrlOff] & SHENG_DSI_CTRL_ENABLE)) {
                    uint8_t *va = reinterpret_cast<uint8_t *>(dmaMap->getVirtualAddress() + kDmaOff);
                    memcpy(va, pkt, bytes);
                    __asm__ volatile("dc cvac, %0\ndsb sy" :: "r"(va) : "memory");
                    for (unsigned i = 0; i < 200 && (dsi[st0Off] & SHENG_DSI_STATUS0_DMA_BUSY); ++i) IODelay(10);
                    if (!(dsi[st0Off] & SHENG_DSI_STATUS0_DMA_BUSY)) {
                        dsi[dmaCtlOff] = (dsi[dmaCtlOff] & ~SHENG_DSI_CMD_DMA_BROADCAST_EN) |
                                         SHENG_DSI_CMD_DMA_FROM_FB | SHENG_DSI_CMD_DMA_LOW_POWER;
                        dsi[intrOff] = sheng_dsi_intr_clear_word(dsi[intrOff], SHENG_DSI_IRQ_CMD_DMA_DONE);
                        dsi[sheng_dsi_reg_off(SHENG_DSI_XML_DMA_BASE) / 4] = static_cast<uint32_t>(kDmaPage + kDmaOff);
                        dsi[sheng_dsi_reg_off(SHENG_DSI_XML_DMA_LEN) / 4] = bytes;
                        __asm__ volatile("dsb sy" ::: "memory");
                        dsi[sheng_dsi_reg_off(SHENG_DSI_XML_TRIG_DMA) / 4] = 1u;
                        __asm__ volatile("dsb sy" ::: "memory");
                        for (unsigned i = 0; i < 1000 && !ok; ++i) {
                            const uint32_t intr = dsi[intrOff];
                            if (intr & SHENG_DSI_IRQ_CMD_DMA_DONE) {
                                dsi[intrOff] = sheng_dsi_intr_clear_word(intr, SHENG_DSI_IRQ_CMD_DMA_DONE);
                                ok = true;
                            } else IODelay(20);
                        }
                    }
                }
                babylon_dsi_cmd_unlock();
            }
        }
    }
    if (dmaMap) dmaMap->release();
    if (dsiMap) dsiMap->release();
    if (ccMap) ccMap->release();
    return ok;
}

static bool babylonSendDsiShort(uint64_t dsiBase, uint8_t dcsCmd) {
    uint8_t pkt[4];
    sheng_dsi_pack_dcs_short(0u, dcsCmd, 0, 0u, 1, pkt);
    return babylonSendDsiPacket(dsiBase, pkt, sizeof pkt);
}

static bool babylonSendDsiDbv(uint64_t dsiBase, uint16_t dbv) {
    const uint8_t pkt[8] = {
        0x03u, 0x00u, 0x39u, static_cast<uint8_t>(SHENG_MSM_DSI_DMA_FLAG_LAST | SHENG_MSM_DSI_DMA_FLAG_LONG),
        0x51u, static_cast<uint8_t>((dbv >> 8) & 0x0fu), static_cast<uint8_t>(dbv & 0xffu), 0x00u
    };
    return babylonSendDsiPacket(dsiBase, pkt, sizeof pkt);
}

static volatile uint32_t *babylonMapAligned(uint64_t pa, uint64_t len, IOMemoryMap *&map) {
    const uint64_t mask = static_cast<uint64_t>(PAGE_SIZE) - 1u;
    const uint64_t off = pa & mask;
    const uint64_t span = (len + off + mask) & ~mask;
    IODeviceMemory *mem = IODeviceMemory::withRange(pa - off, span);
    map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (mem) mem->release();
    return map ? reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress() + off) : nullptr;
}

static void babylonSnapshotDisplay() {
    volatile uint32_t *s = babylon_disp_snap;
    if (s[0]) return;
    IOMemoryMap *ccMap = nullptr, *d0Map = nullptr, *d1Map = nullptr, *mdpMap = nullptr;
    if (volatile uint32_t *cc = babylonMapAligned(SHENG_DISP_CC_BASE, SHENG_DISP_CC_SIZE, ccMap)) {
        s[1] = cc[SHENG_DISP_CC_MDSS_GDSC / 4];
        s[2] = cc[SHENG_DISP_CC_AHB_CBCR / 4];
        s[3] = cc[SHENG_DISP_CC_MDP_CBCR / 4];
        s[4] = cc[SHENG_DISP_CC_PCLK0_CBCR / 4];
        s[5] = cc[SHENG_DISP_CC_PCLK1_CBCR / 4];
        s[6] = cc[SHENG_DISP_CC_BYTE0_CBCR / 4];
        s[7] = cc[SHENG_DISP_CC_BYTE0_INTF_CBCR / 4];
        s[8] = cc[SHENG_DISP_CC_BYTE1_CBCR / 4];
        s[9] = cc[SHENG_DISP_CC_BYTE1_INTF_CBCR / 4];
        s[10] = cc[SHENG_DISP_CC_ESC0_CBCR / 4];
        s[11] = cc[SHENG_DISP_CC_ESC1_CBCR / 4];
        if (sheng_disp_mmio_clocks_ready(s[1], s[2]) && sheng_disp_cbcr_is_running(s[3])) {
            auto snapDsi = [](uint64_t base, IOMemoryMap *&m, volatile uint32_t *dst) -> volatile uint32_t * {
                volatile uint32_t *d = babylonMapAligned(base, 0x1000u, m);
                if (d) {
                    dst[0] = d[SHENG_DSI_RAW_HW_VERSION / 4];
                    dst[1] = d[sheng_dsi_reg_off(SHENG_DSI_XML_CTRL) / 4];
                    dst[2] = d[sheng_dsi_reg_off(SHENG_DSI_XML_STATUS0) / 4];
                    dst[3] = d[sheng_dsi_reg_off(SHENG_DSI_XML_CLK_CTRL) / 4];
                    dst[4] = d[sheng_dsi_reg_off(SHENG_DSI_XML_CLK_STATUS) / 4];
                    dst[5] = d[sheng_dsi_reg_off(SHENG_DSI_XML_LANE_STATUS) / 4];
                    dst[6] = d[sheng_dsi_reg_off(SHENG_DSI_XML_CMD_DMA_CTRL) / 4];
                    dst[7] = d[sheng_dsi_reg_off(SHENG_DSI_XML_VID_CFG0) / 4];
                }
                return d;
            };
            if (volatile uint32_t *d0 = snapDsi(SHENG_DISP_DSI0_BASE, d0Map, s + 12)) {
                babylon_disp_ext[0] = d0[sheng_dsi_reg_off(0x054u) / 4]; // CMD_MDP_STREAM0_CTRL
                babylon_disp_ext[1] = d0[sheng_dsi_reg_off(0x058u) / 4]; // CMD_MDP_STREAM0_TOTAL
                babylon_disp_ext[2] = d0[sheng_dsi_reg_off(0x2a4u) / 4]; // COMMAND_COMPRESSION_MODE_CTRL
            }
            if (volatile uint32_t *d1 = snapDsi(SHENG_DISP_DSI1_BASE, d1Map, s + 20)) {
                babylon_disp_ext[3] = d1[sheng_dsi_reg_off(0x054u) / 4]; // CMD_MDP_STREAM0_CTRL
                babylon_disp_ext[4] = d1[sheng_dsi_reg_off(0x058u) / 4]; // CMD_MDP_STREAM0_TOTAL
                babylon_disp_ext[5] = d1[sheng_dsi_reg_off(0x2a4u) / 4]; // COMMAND_COMPRESSION_MODE_CTRL
            }
            if (volatile uint32_t *mdp = babylonMapAligned(SHENG_DISP_MDP_BASE, SHENG_DISP_MDP_SIZE, mdpMap)) {
                babylon_disp_ext[6] = mdp[0x44004u / 4]; // LM0 OUT_SIZE
                babylon_disp_ext[7] = mdp[0x45004u / 4]; // LM1 OUT_SIZE
                babylon_disp_ext[8] = mdp[0x46004u / 4]; // LM2 OUT_SIZE
                babylon_disp_ext[9] = mdp[0x47004u / 4]; // LM3 OUT_SIZE
                babylon_disp_ext[10] = mdp[0x15000u / 4]; // CTL0 LAYER_0
                babylon_disp_ext[11] = mdp[0x15004u / 4]; // CTL0 LAYER_1
                babylon_disp_ext[12] = mdp[0x150e8u / 4]; // CTL0 DSC_ACTIVE
                babylon_disp_ext[13] = mdp[0x15014u / 4]; // CTL0 TOP
                babylon_disp_ext[14] = mdp[0x16000u / 4]; // CTL1 LAYER_0
                babylon_disp_ext[15] = mdp[0x16008u / 4]; // CTL1 LAYER_2 (LM2!)
                babylon_disp_ext[16] = mdp[0x160e8u / 4]; // CTL1 DSC_ACTIVE
                babylon_disp_ext[17] = mdp[0x16048u / 4]; // CTL1 LAYER_2_EXT
                babylon_disp_ext[18] = mdp[0x80000u / 4]; // DSC0 common
                babylon_disp_ext[19] = mdp[0x80200u / 4]; // DSC0 enc
                babylon_disp_ext[20] = mdp[0x81000u / 4]; // DSC1 common
                babylon_disp_ext[21] = mdp[0x81200u / 4]; // DSC1 enc
                const uint32_t intfOff[2] = {SHENG_DISP_INTF1_OFF, SHENG_DISP_INTF2_OFF};
                for (unsigned i = 0; i < 2; ++i) {
                    const uint32_t b = intfOff[i];
                    s[28 + 4 * i] = mdp[(b + 0x6cu) / 4];
                    s[29 + 4 * i] = mdp[(b + SHENG_DISP_INTF_STATUS) / 4];
                    s[30 + 4 * i] = mdp[(b + 0x284u) / 4];
                    s[31 + 4 * i] = mdp[(b + 0x2b4u) / 4];
                }
                for (unsigned c = 0; c < 4; ++c) {
                    const uint32_t b = 0x15000u + c * 0x1000u;
                    s[36 + 3 * c] = mdp[(b + 0x00u) / 4];
                    s[37 + 3 * c] = mdp[(b + 0xf4u) / 4];
                    s[38 + 3 * c] = mdp[(b + 0x18u) / 4];
                }
                static const uint32_t kPipes[10] = {0x4000, 0x6000, 0x8000, 0xa000, 0x24000, 0x26000, 0x28000, 0x2a000, 0x2c000, 0x2e000};
                unsigned found = 0;
                for (unsigned p = 0; p < 10 && found < 4; ++p) {
                    const uint32_t sz = mdp[(kPipes[p] + 0x00u) / 4];
                    if (!sz) continue;
                    if (found < 2) {
                        s[48 + 4 * found] = p;
                        s[49 + 4 * found] = sz;
                        s[50 + 4 * found] = mdp[(kPipes[p] + 0x14u) / 4];
                        s[51 + 4 * found] = mdp[(kPipes[p] + 0x24u) / 4];
                    } else if (found == 2) {
                        babylon_disp_ext[24] = p;
                        babylon_disp_ext[25] = sz;
                        babylon_disp_ext[26] = mdp[(kPipes[p] + 0x14u) / 4];
                        babylon_disp_ext[27] = mdp[(kPipes[p] + 0x24u) / 4];
                    } else {
                        babylon_disp_ext[28] = p;
                        babylon_disp_ext[29] = sz;
                    }
                    ++found;
                }
            }
        }
    }
    static const uint32_t kPins[6] = {17u, 86u, 87u, 133u, 178u, 186u};
    for (unsigned i = 0; i < 6; ++i) {
        IOMemoryMap *pm = nullptr;
        if (volatile uint32_t *g = babylonMapAligned(TB_TLMM_BASE + static_cast<uint64_t>(kPins[i]) * TB_GPIO_STRIDE, TB_GPIO_STRIDE, pm)) {
            s[56 + i] = (g[0] & 0xffffu) | ((g[1] & 0xffffu) << 16);
        }
        if (pm) pm->release();
    }
    if (mdpMap) mdpMap->release();
    if (d1Map) d1Map->release();
    if (d0Map) d0Map->release();
    if (ccMap) ccMap->release();
    s[0] = 1u;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
    static const char f_cc[] __attribute__((section("__DATA_CONST,__const"))) =
        "babylon disp snap: cc gdsc=%x ahb=%x mdp=%x p0/1=%x/%x b0/1=%x/%x e0/1=%x/%x\n";
    static const char f_dsi[] __attribute__((section("__DATA_CONST,__const"))) =
        "babylon disp snap: dsi0 ctrl=%x st=%x clk=%x/%x lane=%x | dsi1 ctrl=%x st=%x clk=%x/%x lane=%x\n";
    static const char f_intf[] __attribute__((section("__DATA_CONST,__const"))) =
        "babylon disp snap: i1 te=%x st=%x tc=%x ar=%x | i2 te=%x st=%x tc=%x ar=%x | p[%u] sz=%x a=%x str=%x p[%u] sz=%x a=%x str=%x\n";
    static const char f_ctl[] __attribute__((section("__DATA_CONST,__const"))) =
        "babylon disp snap: ctl0=%x/%x ctl1=%x/%x ctl2=%x/%x | gpio 17=%x 86=%x 87=%x 133=%x 178=%x 186=%x\n";
    IOLog(f_cc, s[1], s[2], s[3], s[4], s[5], s[6], s[8], s[10], s[11]);
    IOLog(f_dsi, s[13], s[14], s[15], s[16], s[17], s[21], s[22], s[23], s[24], s[25]);
    IOLog(f_intf, s[28], s[29], s[30], s[31], s[32], s[33], s[34], s[35],
          s[48], s[49], s[50], s[51], s[52], s[53], s[54], s[55]);
    IOLog(f_ctl, s[36], s[37], s[39], s[40], s[42], s[43], s[56], s[57], s[58], s[59], s[60], s[61]);
#pragma clang diagnostic pop
}

extern "C" int babylon_set_active_display(uint32_t mode);
extern "C" int babylon_sensors_get_auto_fold(void);

static void babylonFoldThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "babylon fold");
    IOMemoryMap *map = nullptr;
    volatile uint32_t *g17 = babylonMapAligned(TB_TLMM_BASE + 17ULL * TB_GPIO_STRIDE, TB_GPIO_STRIDE, map);
    if (!g17) {thread_terminate(current_thread()); return;}
    auto readClosed = [&]() -> uint32_t {
        const uint32_t ctl = g17[0], io = g17[1];
        babylon_fold_gpio = (ctl & 0xffffu) | ((io & 0xffffu) << 16);
        return (io & 1u) == 0u ? 1u : 0u; // hall_key active-low: 0 = folded/closed, 1 = unfolded/open
    };
    uint32_t stable = readClosed(), pending = stable, streak = 0;
    __atomic_store_n(&babylon_fold_closed, stable, __ATOMIC_RELEASE);
#define LDP_DC __attribute__((section("__DATA_CONST,__const")))
    static const char f_init[] LDP_DC = "babylon fold: initial %s (gpio17=0x%x)\n";
    static const char f_chg[] LDP_DC = "babylon fold: %s (events=%u gpio17=0x%x)\n";
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
    IOLog(f_init, stable ? "CLOSED" : "OPEN", babylon_fold_gpio);
    for (;;) {
        IOSleep(50);
        if (&sheng_system_sleeping && __atomic_load_n(&sheng_system_sleeping, __ATOMIC_ACQUIRE)) continue;
        const uint32_t cur = readClosed();
        if (cur == stable) {streak = 0; pending = stable; continue;}
        if (cur != pending) {pending = cur; streak = 1; continue;}
        if (++streak >= 2u) {
            stable = cur;
            streak = 0;
            __atomic_store_n(&babylon_fold_closed, stable, __ATOMIC_RELEASE);
            const uint32_t ev = babylon_fold_events + 1u;
            babylon_fold_events = ev;
            unsigned secMode = 0;
            PE_parse_boot_argn("babylon-sec-off", &secMode, sizeof secMode);
            if (secMode == 2u && babylon_disp_ext[22] != 0u && babylon_sensors_get_auto_fold()) {
                const uint32_t wantMode = stable ? 1u : 0u;
                if (__atomic_load_n(&babylon_active_display, __ATOMIC_ACQUIRE) != wantMode) {
                    (void)babylon_set_active_display(wantMode);
                }
            }
            IOLog(f_chg, stable ? "CLOSED" : "OPEN", ev, babylon_fold_gpio);
        }
    }
#pragma clang diagnostic pop
}

static constexpr uint64_t kBabylonInnerFbPa = 0xb8000000ULL;
static constexpr uint64_t kBabylonOuterFbFallbackPa = 0xb8fc9900ULL;
static constexpr uint32_t kBabylonInnerW = 2160u, kBabylonInnerH = 1916u;
static constexpr uint32_t kBabylonOuterW = 1080u, kBabylonOuterH = 2520u;
static volatile uint32_t babylonOuterPipeReady = 0;

static uint64_t babylonOuterFbPa() {
    const uint32_t p2Sz = babylon_disp_ext[25];
    const uint32_t p2Addr = babylon_disp_ext[26];
    if (p2Sz == ((kBabylonOuterH << 16) | kBabylonOuterW) && p2Addr >= 0xb8000000u && p2Addr < 0xba000000u) {
        return static_cast<uint64_t>(p2Addr);
    }
    return kBabylonOuterFbFallbackPa;
}

extern "C" uint64_t babylon_outer_fb_pa(void) { return babylonOuterFbPa(); }

static uint32_t *babylonMapFbWc(uint64_t pa, uint64_t len, IOMemoryMap *&map) {
    const uint64_t mask = static_cast<uint64_t>(PAGE_SIZE) - 1u;
    const uint64_t off = pa & mask;
    const uint64_t span = (len + off + mask) & ~mask;
    IODeviceMemory *mem = IODeviceMemory::withRange(pa - off, span);
    map = mem ? mem->map(kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
    if (mem) mem->release();
    return map ? reinterpret_cast<uint32_t *>(map->getVirtualAddress() + off) : nullptr;
}

static void babylonBlitOnce(const uint32_t *src, volatile uint32_t *outBase) {
    // Exact 2:1 box-averaged downscale: 2160x1916 -> 1080x958 centered at y=781..1738 on 1080x2520 outer OLED.
    volatile uint32_t *dst = outBase + 781u * kBabylonOuterW;
    for (uint32_t y = 0; y < 958u; ++y) {
        const uint64_t *r0 = reinterpret_cast<const uint64_t *>(src + (2u * y) * kBabylonInnerW);
        const uint64_t *r1 = reinterpret_cast<const uint64_t *>(src + (2u * y + 1u) * kBabylonInnerW);
        volatile uint32_t *d = dst + y * kBabylonOuterW;
        for (uint32_t x = 0; x < kBabylonOuterW; ++x) {
            const uint64_t p0 = r0[x], p1 = r1[x];
            const uint32_t a = static_cast<uint32_t>(p0), b = static_cast<uint32_t>(p0 >> 32);
            const uint32_t c = static_cast<uint32_t>(p1), e = static_cast<uint32_t>(p1 >> 32);
            const uint32_t rb = (((a & 0x00ff00ffu) + (b & 0x00ff00ffu) + (c & 0x00ff00ffu) + (e & 0x00ff00ffu)) >> 2) & 0x00ff00ffu;
            const uint32_t g  = (((a & 0x0000ff00u) + (b & 0x0000ff00u) + (c & 0x0000ff00u) + (e & 0x0000ff00u)) >> 2) & 0x0000ff00u;
            d[x] = 0xff000000u | rb | g;
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

extern "C" int native_legacy_set_outer_plugged(uint32_t plugged);
extern "C" int native_legacy_set_main_plugged(uint32_t plugged);

static volatile uint32_t babylon_clamshell_mode = 1u; // 0=off, 1=IOPMrootDomain clamshell, 2=gMainDisplay hotplug

extern "C" uint32_t babylon_get_clamshell_mode(void) {
    return __atomic_load_n(&babylon_clamshell_mode, __ATOMIC_ACQUIRE);
}

extern "C" int babylon_set_clamshell_mode(uint32_t mode) {
    if (mode > 2u) return -22;
    __atomic_store_n(&babylon_clamshell_mode, mode, __ATOMIC_RELEASE);
    return 0;
}

#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
extern "C" void babylon_root_set_clamshell_sleep_disable(IOPMrootDomain *root, bool disable, uint32_t bitmask)
    __asm__("__ZN14IOPMrootDomain24setClamShellSleepDisableEbj");
#endif

static bool babylonSetRootClamshell(bool closed) {
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
    IOPMrootDomain *root = IOService::getPMRootDomain();
    if (!root) return false;
    // Private bit 0x10 (outside Internal=0x01 and Powerd=0x02): guarantees shouldSleepOnClamshellClosed(),
    // shouldSleepOnRTCAlarmWake(), and checkSystemCanSustainFullWake() never sleep on battery.
    static constexpr uint32_t kBabylonClamshellSleepDisableBit = 0x10u;
    static constexpr uint32_t kSetValue = 1u << 16;
    babylon_root_set_clamshell_sleep_disable(root, true, kBabylonClamshellSleepDisableBit);
    root->receivePowerNotification(closed ? kIOPMClamshellClosed : (kIOPMClamshellOpened | kSetValue));
    static const char f_cl[] LDP_DC = "babylon clamshell: rootDomain %s (sleepDisableMask|=0x10)\n";
    static const char s_cl[] LDP_DC = "closed";
    static const char s_op[] LDP_DC = "open";
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
    IOLog(f_cl, closed ? s_cl : s_op);
#pragma clang diagnostic pop
    return true;
#else
    (void)closed;
    return false;
#endif
}

static IOLock *volatile gBabylonClamshellLock = nullptr;
static uint32_t gAppliedInnerHidden = 0; // 0=visible, 1=IOPMrootDomain closed, 2=gMainDisplay unplugged
static uint64_t gOuterPluggedAtUs = 0;
static uint64_t gInnerRestoredAtUs = 0;

static void babylonRestoreInnerDisplaySync() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    const uint64_t nowUs = ns / 1000ULL;
    IOLock *lk = babylonLazyLock(&gBabylonClamshellLock);
    if (lk) IOLockLock(lk);
    if (gAppliedInnerHidden != 0u) {
        bool restored = false;
        if (gAppliedInnerHidden == 1u) {
            restored = babylonSetRootClamshell(false);
        } else if (gAppliedInnerHidden == 2u) {
            restored = (native_legacy_set_main_plugged(1u) == 0);
        }
        if (restored) {
            gAppliedInnerHidden = 0u;
            gInnerRestoredAtUs = nowUs;
            gOuterPluggedAtUs = nowUs;
        }
    }
    if (lk) IOLockUnlock(lk);
}

static void babylonOuterBlitThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "babylon outer-fb");
    IOMemoryMap *inMap = nullptr, *outMap = nullptr;
    const uint32_t *src = nullptr;
    volatile uint32_t *outBase = nullptr;
    bool cleared = false;
    uint32_t appliedPlugged = 0;
    uint64_t unplugPendingSinceUs = 0;
    for (;;) {
        const uint32_t mode = __atomic_load_n(&babylon_active_display, __ATOMIC_ACQUIRE);
        const uint32_t clamCfg = __atomic_load_n(&babylon_clamshell_mode, __ATOMIC_ACQUIRE);
        const uint32_t wantPlugged = (mode == 1u || mode == 3u) ? 1u : 0u;
        const uint32_t wantInnerHidden = (mode == 1u && (clamCfg == 1u || clamCfg == 2u)) ? clamCfg : 0u;
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
        const uint64_t nowUs = ns / 1000ULL;
        IOLock *clLock = babylonLazyLock(&gBabylonClamshellLock);

        // Step A (make-before-break): always bring outer online before hiding inner.
        if (wantPlugged == 1u && appliedPlugged == 0u) {
            unplugPendingSinceUs = 0;
            if (native_legacy_set_outer_plugged(1u) == 0) {
                appliedPlugged = 1u;
                if (clLock) IOLockLock(clLock);
                gOuterPluggedAtUs = nowUs;
                if (clLock) IOLockUnlock(clLock);
                __atomic_store_n(&babylon_outer_native, 1u, __ATOMIC_RELEASE);
            }
        }

        // Step B: reconcile inner hidden state cleanly (always restore old mode before switching or unfolding).
        uint32_t appliedInnerHidden = 0;
        uint64_t innerRestoredAtUs = 0;
        if (clLock) IOLockLock(clLock);
        if (gAppliedInnerHidden != 0u && gAppliedInnerHidden != wantInnerHidden) {
            bool restored = false;
            if (gAppliedInnerHidden == 1u) {
                restored = babylonSetRootClamshell(false);
            } else if (gAppliedInnerHidden == 2u) {
                restored = (native_legacy_set_main_plugged(1u) == 0);
            }
            if (restored) {
                gAppliedInnerHidden = 0u;
                gInnerRestoredAtUs = nowUs;
                gOuterPluggedAtUs = nowUs; // settle window before applying an alternate hide mode (1 <-> 2)
            }
        } else if (gAppliedInnerHidden == 0u && wantInnerHidden != 0u) {
            if (appliedPlugged == 1u && nowUs >= gOuterPluggedAtUs + 80000ULL) {
                if (wantInnerHidden == 1u) {
                    if (babylonSetRootClamshell(true)) gAppliedInnerHidden = 1u;
                } else if (wantInnerHidden == 2u) {
                    if (native_legacy_set_main_plugged(0u) == 0) gAppliedInnerHidden = 2u;
                }
            }
        }
        appliedInnerHidden = gAppliedInnerHidden;
        innerRestoredAtUs = gInnerRestoredAtUs;
        if (clLock) IOLockUnlock(clLock);

        // Step C (make-before-break): unplug outer only after inner is restored + grace window
        // (150 ms with kernel clamshell/hotplug, 500 ms when clamshell=0 for userspace re-enable).
        if (wantPlugged == 0u && appliedPlugged == 1u) {
            if (appliedInnerHidden == 0u) {
                if (unplugPendingSinceUs == 0u) unplugPendingSinceUs = nowUs;
                const uint64_t readyBase = (innerRestoredAtUs > unplugPendingSinceUs) ? innerRestoredAtUs : unplugPendingSinceUs;
                const uint64_t unplugGraceUs = (clamCfg != 0u) ? 150000ULL : 500000ULL;
                if (nowUs >= readyBase + unplugGraceUs) {
                    if (native_legacy_set_outer_plugged(0u) == 0) {
                        appliedPlugged = 0u;
                        __atomic_store_n(&babylon_outer_native, 0u, __ATOMIC_RELEASE);
                        cleared = false;
                        unplugPendingSinceUs = 0u;
                    }
                }
            } else {
                unplugPendingSinceUs = 0u;
            }
        } else {
            unplugPendingSinceUs = 0u;
        }
        if (mode != 2u || appliedPlugged != 0u || (&sheng_system_sleeping && __atomic_load_n(&sheng_system_sleeping, __ATOMIC_ACQUIRE))) {
            const bool transitioning = (wantPlugged != appliedPlugged) || (wantInnerHidden != appliedInnerHidden);
            IOSleep(transitioning ? 20u : 60u);
            continue;
        }
        if (!src) src = babylonMapFbWc(kBabylonInnerFbPa, kBabylonInnerW * kBabylonInnerH * 4u, inMap);
        if (!outBase) outBase = babylonMapFbWc(babylonOuterFbPa(), kBabylonOuterW * kBabylonOuterH * 4u, outMap);
        if (!src || !outBase) { IOSleep(200); continue; }
        if (!cleared) {
            // Clear top (0..780) and bottom (1739..2519) letterbox bars to pure black using explicit 32-bit stores.
            const uint32_t topPx = 781u * kBabylonOuterW;
            const uint32_t botStart = (781u + 958u) * kBabylonOuterW;
            const uint32_t totalPx = kBabylonOuterW * kBabylonOuterH;
            for (uint32_t i = 0; i < topPx; ++i) outBase[i] = 0xff000000u;
            for (uint32_t i = botStart; i < totalPx; ++i) outBase[i] = 0xff000000u;
            cleared = true;
            __atomic_store_n(&babylonOuterPipeReady, 1u, __ATOMIC_RELEASE);
            babylon_disp_ext[30] = (babylon_disp_ext[24] & 0xffu) | (1u << 16);
        }
        babylonBlitOnce(src, outBase);
        babylon_disp_ext[31] = babylon_disp_ext[31] + 1u;
        IOSleep(33);
    }
}

extern "C" uint32_t babylon_oled_current_dbv(void);
extern "C" void babylon_backlight_on_inner_active(void);
extern "C" void native_legacy_direct_set_fold_bypass(uint32_t bypass);
extern "C" void native_legacy_outer_direct_set_fold_bypass(uint32_t bypass);
extern "C" void native_legacy_direct_set_mirror_bypass(uint32_t bypass);
extern "C" void sheng_dpu9_reset_layout(void);
extern "C" volatile uint32_t native_legacy_panel_off;
extern "C" { volatile uint32_t native_external_display_active = 0; }

static IOLock *gBabylonUlpsLock;
static IOLock *gBabylonUlpsHwLock;
static BabylonOledUlpsFsm gBabylonUlpsFsm;
static bool gBabylonUlpsInited;

static uint64_t babylonNowMs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

static uint64_t babylonPanelDsiBase(int panel) {
    return (panel == BABYLON_PANEL_OUTER_DSI1) ? SHENG_DISP_DSI1_BASE : SHENG_DISP_DSI0_BASE;
}

static bool babylonDsiClocksUp(volatile uint32_t *cc) {
    if (!cc) return false;
    return sheng_disp_mmio_clocks_ready(cc[SHENG_DISP_CC_MDSS_GDSC / 4], cc[SHENG_DISP_CC_AHB_CBCR / 4]) &&
           sheng_disp_cbcr_is_running(cc[SHENG_DISP_CC_MDP_CBCR / 4]);
}

static bool babylonDsiEnterUlpsHw(uint64_t dsiBase) {
    IOMemoryMap *ccMap = nullptr, *dsiMap = nullptr;
    bool ok = false;
    if (volatile uint32_t *cc = babylonMapAligned(SHENG_DISP_CC_BASE, SHENG_DISP_CC_SIZE, ccMap)) {
        if (babylonDsiClocksUp(cc)) {
            if (volatile uint32_t *dsi = babylonMapAligned(dsiBase, 0x1000u, dsiMap)) {
                const uint32_t cur = dsi[BABYLON_DSI_LANE_CTRL_RAW_OFF / 4];
                dsi[BABYLON_DSI_LANE_CTRL_RAW_OFF / 4] = babylon_dsi_lane_ctrl_enter(cur);
                __asm__ volatile("dsb sy" ::: "memory");
                for (unsigned i = 0; i < 100u; ++i) {
                    const uint32_t st = dsi[BABYLON_DSI_LANE_STATUS_RAW_OFF / 4];
                    if (babylon_dsi_lanes_in_ulps(st)) { ok = true; break; }
                    IODelay(100);
                }
                if (!ok) {
                    // Fail-safe abort: never leave partial ULPS request asserted.
                    dsi[BABYLON_DSI_LANE_CTRL_RAW_OFF / 4] = babylon_dsi_lane_ctrl_exit(cur);
                    __asm__ volatile("dsb sy" ::: "memory");
                    IODelay(1200);
                    dsi[BABYLON_DSI_LANE_CTRL_RAW_OFF / 4] = babylon_dsi_lane_ctrl_clear(cur);
                    __asm__ volatile("dsb sy" ::: "memory");
                }
            }
        }
    }
    if (dsiMap) dsiMap->release();
    if (ccMap) ccMap->release();
    return ok;
}

static bool babylonDsiExitUlpsHw(uint64_t dsiBase) {
    IOMemoryMap *ccMap = nullptr, *dsiMap = nullptr;
    bool ok = false;
    if (volatile uint32_t *cc = babylonMapAligned(SHENG_DISP_CC_BASE, SHENG_DISP_CC_SIZE, ccMap)) {
        if (babylonDsiClocksUp(cc)) {
            if (volatile uint32_t *dsi = babylonMapAligned(dsiBase, 0x1000u, dsiMap)) {
                const uint32_t cur = dsi[BABYLON_DSI_LANE_CTRL_RAW_OFF / 4];
                dsi[BABYLON_DSI_LANE_CTRL_RAW_OFF / 4] = babylon_dsi_lane_ctrl_exit(cur);
                __asm__ volatile("dsb sy" ::: "memory");
                IODelay(1200);
                dsi[BABYLON_DSI_LANE_CTRL_RAW_OFF / 4] = babylon_dsi_lane_ctrl_clear(cur);
                __asm__ volatile("dsb sy" ::: "memory");
                IODelay(200);
                for (unsigned i = 0; i < 50u; ++i) {
                    const uint32_t st = dsi[BABYLON_DSI_LANE_STATUS_RAW_OFF / 4];
                    if (babylon_dsi_lanes_exited_ulps(st)) { ok = true; break; }
                    IODelay(100);
                }
            }
        }
    }
    if (dsiMap) dsiMap->release();
    if (ccMap) ccMap->release();
    return ok;
}

static bool babylonPanelSleepEnterHw(int panel) {
    const uint64_t base = babylonPanelDsiBase(panel);
    if (!babylonSendDsiShort(base, SHENG_MIPI_DCS_SET_DISPLAY_OFF)) return false;
    IOSleep(35);
    if (!babylonSendDsiShort(base, SHENG_MIPI_DCS_ENTER_SLEEP_MODE)) return false;
    IOSleep(120);
    return babylonDsiEnterUlpsHw(base);
}

static bool babylonPanelSleepExitHw(int panel) {
    const uint64_t base = babylonPanelDsiBase(panel);
    (void)babylonDsiExitUlpsHw(base);
    (void)babylonSendDsiShort(base, SHENG_MIPI_DCS_EXIT_SLEEP_MODE);
    IOSleep(120);
    const bool onOk = babylonSendDsiShort(base, SHENG_MIPI_DCS_SET_DISPLAY_ON);
    (void)babylonSendDsiDbv(base, static_cast<uint16_t>(babylon_oled_current_dbv()));
    return onOk;
}

static void babylonUlpsEnsureAwake(int panel) {
    if (!gBabylonUlpsLock || !gBabylonUlpsHwLock || (panel != 0 && panel != 1)) return;
    IOLockLock(gBabylonUlpsHwLock);
    IOLockLock(gBabylonUlpsLock);
    const bool needExit = gBabylonUlpsInited && gBabylonUlpsFsm.panel_state[panel] != BABYLON_ULPS_STATE_AWAKE;
    IOLockUnlock(gBabylonUlpsLock);
    if (needExit) {
        const bool ok = babylonPanelSleepExitHw(panel);
        IOLockLock(gBabylonUlpsLock);
        babylon_ulps_fsm_record(&gBabylonUlpsFsm, panel, BABYLON_ULPS_ACT_EXIT, ok ? 1 : 0);
        IOLockUnlock(gBabylonUlpsLock);
    }
    IOLockUnlock(gBabylonUlpsHwLock);
}

static void babylonUlpsThread(void *, wait_result_t) {
    for (;;) {
        IOSleep(200);
        if (!gBabylonUlpsLock || !gBabylonUlpsHwLock) continue;
        for (int p = 0; p < BABYLON_PANEL_COUNT; ++p) {
            IOLockLock(gBabylonUlpsHwLock);
            // Re-sample live display/panel_off state after acquiring HW lock so a concurrent
            // fold-switch or power-key wake can never race with a stale ENTER sequence.
            const uint32_t disp = __atomic_load_n(&babylon_active_display, __ATOMIC_ACQUIRE);
            const int off = __atomic_load_n(&native_legacy_panel_off, __ATOMIC_ACQUIRE) != 0u ? 1 : 0;
            const uint64_t nowMs = babylonNowMs();
            IOLockLock(gBabylonUlpsLock);
            const BabylonUlpsAction act = babylon_ulps_fsm_plan(&gBabylonUlpsFsm, p, disp, off, nowMs, 0);
            IOLockUnlock(gBabylonUlpsLock);
            if (act == BABYLON_ULPS_ACT_ENTER) {
                const bool ok = babylonPanelSleepEnterHw(p);
                IOLockLock(gBabylonUlpsLock);
                babylon_ulps_fsm_record(&gBabylonUlpsFsm, p, act, ok ? 1 : 0);
                IOLockUnlock(gBabylonUlpsLock);
            } else if (act == BABYLON_ULPS_ACT_EXIT) {
                const bool ok = babylonPanelSleepExitHw(p);
                IOLockLock(gBabylonUlpsLock);
                babylon_ulps_fsm_record(&gBabylonUlpsFsm, p, act, ok ? 1 : 0);
                IOLockUnlock(gBabylonUlpsLock);
            }
            IOLockUnlock(gBabylonUlpsHwLock);
        }
    }
}

extern "C" void babylon_ulps_wake_active(void) {
    const uint32_t disp = __atomic_load_n(&babylon_active_display, __ATOMIC_ACQUIRE);
    if (disp == BABYLON_DISP_INNER || disp >= BABYLON_DISP_BOTH) babylonUlpsEnsureAwake(BABYLON_PANEL_INNER_DSI0);
    if (disp == BABYLON_DISP_OUTER || disp >= BABYLON_DISP_BOTH) babylonUlpsEnsureAwake(BABYLON_PANEL_OUTER_DSI1);
}

extern "C" int babylon_display_is_sleep_paced(void) {
    const int off = __atomic_load_n(&native_legacy_panel_off, __ATOMIC_ACQUIRE) != 0u ? 1 : 0;
    if (!off) return 0;
    if (!gBabylonUlpsLock || !gBabylonUlpsInited) return 1;
    IOLockLock(gBabylonUlpsLock);
    const uint64_t since = gBabylonUlpsFsm.panel_off_since_ms;
    IOLockUnlock(gBabylonUlpsLock);
    return babylon_lockscreen_grace_elapsed(since, babylonNowMs(), 0);
}

extern "C" int babylon_ulps_set_enabled(int on) {
    if (!gBabylonUlpsLock) return -19;
    IOLockLock(gBabylonUlpsLock);
    gBabylonUlpsFsm.enabled = on ? 1u : 0u;
    IOLockUnlock(gBabylonUlpsLock);
    if (!on) {
        babylonUlpsEnsureAwake(BABYLON_PANEL_INNER_DSI0);
        babylonUlpsEnsureAwake(BABYLON_PANEL_OUTER_DSI1);
    }
    return 0;
}

extern "C" size_t babylon_ulps_format_status(char *out, size_t cap) {
    BabylonOledUlpsFsm snap;
    if (!gBabylonUlpsLock || !gBabylonUlpsInited) {
        babylon_ulps_fsm_init(&snap, 0u);
        return babylon_ulps_fsm_format(&snap, out, cap);
    }
    IOLockLock(gBabylonUlpsLock);
    snap = gBabylonUlpsFsm;
    IOLockUnlock(gBabylonUlpsLock);
    return babylon_ulps_fsm_format(&snap, out, cap);
}

extern "C" int babylon_set_active_display(uint32_t mode) {
    if (mode > 3u) return -22;
    if (&sheng_display_standby_wait_awake) sheng_display_standby_wait_awake();
    const uint32_t prev = __atomic_load_n(&babylon_active_display, __ATOMIC_ACQUIRE);
    __atomic_store_n(&babylon_active_display, mode, __ATOMIC_RELEASE);
    if (mode == 0u) {
        __atomic_store_n(&babylon_fold_closed, 0u, __ATOMIC_RELEASE);
        // Synchronously reopen Clamshell/inner display before relighting DSI0 so CoreBrightness/wakeFired cannot push stale DBV=0.
        babylonRestoreInnerDisplaySync();
        // Return outer VIG2 to boot FB (0xb8fc9900/0x10e0) and wait for CTL1_FLUSH latch while DSI1 TE is still alive (before DCS 0x28).
        native_legacy_outer_direct_set_fold_bypass(1u);
        (void)babylonSendDsiShort(SHENG_DISP_DSI1_BASE, SHENG_MIPI_DCS_SET_DISPLAY_OFF);
        babylonUlpsEnsureAwake(BABYLON_PANEL_INNER_DSI0);
        if (prev != 0u) {
            (void)babylonSendDsiShort(SHENG_DISP_DSI0_BASE, SHENG_MIPI_DCS_SET_DISPLAY_ON);
        }
        (void)babylonSendDsiDbv(SHENG_DISP_DSI0_BASE, static_cast<uint16_t>(babylon_oled_current_dbv()));
        babylon_backlight_on_inner_active();
        native_legacy_direct_set_mirror_bypass(0u);
        native_legacy_direct_set_fold_bypass(0u);
        sheng_dpu9_reset_layout();
    } else if (mode == 1u) {
        __atomic_store_n(&babylon_fold_closed, 1u, __ATOMIC_RELEASE);
        // Return inner VIG0/VIG1 to boot FB and wait for CTL0_FLUSH latch while DSI0 TE is still alive (before DCS 0x28).
        native_legacy_direct_set_fold_bypass(1u);
        (void)babylonSendDsiShort(SHENG_DISP_DSI0_BASE, SHENG_MIPI_DCS_SET_DISPLAY_OFF);
        babylonUlpsEnsureAwake(BABYLON_PANEL_OUTER_DSI1);
        (void)babylonSendDsiShort(SHENG_DISP_DSI1_BASE, SHENG_MIPI_DCS_SET_DISPLAY_ON);
        (void)babylonSendDsiDbv(SHENG_DISP_DSI1_BASE, static_cast<uint16_t>(babylon_oled_current_dbv()));
        native_legacy_direct_set_mirror_bypass(0u);
        native_legacy_outer_direct_set_fold_bypass(0u);
    } else {
        // Mirror / both: bypass direct scanout on both screens so inner/outer use 0xb8000000 / 0xb8fc9900 for babylonOuterBlitThread.
        native_legacy_direct_set_mirror_bypass(1u);
        native_legacy_direct_set_fold_bypass(0u);
        native_legacy_outer_direct_set_fold_bypass(0u);
        babylonUlpsEnsureAwake(BABYLON_PANEL_INNER_DSI0);
        babylonUlpsEnsureAwake(BABYLON_PANEL_OUTER_DSI1);
        if (prev == 1u) (void)babylonSendDsiShort(SHENG_DISP_DSI0_BASE, SHENG_MIPI_DCS_SET_DISPLAY_ON);
        (void)babylonSendDsiShort(SHENG_DISP_DSI1_BASE, SHENG_MIPI_DCS_SET_DISPLAY_ON);
        (void)babylonSendDsiDbv(SHENG_DISP_DSI1_BASE, static_cast<uint16_t>(babylon_oled_current_dbv()));
    }
    babylon_disp_ext[23] = babylon_disp_ext[23] + 1u;
    return 0;
}

extern "C" void babylon_set_outer_native(uint32_t on) {
    __atomic_store_n(&babylon_outer_native, on ? 1u : 0u, __ATOMIC_RELEASE);
    (void)babylon_set_active_display(on ? 1u : 0u);
}

extern "C" void babylon_read_all_gpios(uint32_t out[7]) {
    for (unsigned w = 0; w < 7u; ++w) out[w] = 0u;
    IOMemoryMap *m = nullptr;
    if (volatile uint32_t *tlmm = babylonMapAligned(TB_TLMM_BASE, 210u * TB_GPIO_STRIDE, m)) {
        for (unsigned g = 0; g < 210u; ++g) {
            if (g >= 32u && g <= 39u) continue; // skip secure/reserved TZ GPIOs
            const uint32_t io = tlmm[(g * TB_GPIO_STRIDE + 4u) / 4];
            if (io & 1u) out[g >> 5] |= (1u << (g & 31u));
        }
    }
    if (m) m->release();
}

static void babylonStartFoldMonitor() {
    // Safe default OFF until live hardware validation; opt in via babylon-ulps=1 or kern.unixnu_babylon_ulps=1.
    unsigned ulpsOn = 0;
    PE_parse_boot_argn("babylon-ulps", &ulpsOn, sizeof ulpsOn);
    if (!gBabylonUlpsLock) gBabylonUlpsLock = IOLockAlloc();
    if (!gBabylonUlpsHwLock) gBabylonUlpsHwLock = IOLockAlloc();
    if (gBabylonUlpsLock && gBabylonUlpsHwLock && !gBabylonUlpsInited) {
        IOLockLock(gBabylonUlpsLock);
        babylon_ulps_fsm_init(&gBabylonUlpsFsm, ulpsOn != 0u ? 1u : 0u);
        gBabylonUlpsInited = true;
        IOLockUnlock(gBabylonUlpsLock);
        thread_t ulpsTh = nullptr;
        if (kernel_thread_start(babylonUlpsThread, nullptr, &ulpsTh) == KERN_SUCCESS) thread_deallocate(ulpsTh);
    }
    unsigned enabled = 1;
    PE_parse_boot_argn("babylon-fold", &enabled, sizeof enabled);
    if (enabled != 1) return;
    thread_t thread = nullptr;
    if (kernel_thread_start(babylonFoldThread, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
    if (kernel_thread_start(babylonOuterBlitThread, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}

// babylon (Xiaomi MIX Fold 3): inner display uses DSI0 (GPIO 133, ldob10/11/13); outer OLED uses DSI1
// (0xae96000), reset GPIO 178, and VDDD enable GPIO 186.
//   babylon-sec-off=1: hard power-off (disable DSI1 engines, drive GPIO 178/186 LOW).
//   babylon-sec-off=2: clean MIPI DCS 0x28 Display OFF over DSI1 (preserves DSI1 PHY/panel init for
//                      instant fold-switch wake; automatically falls back to mode 1 if DCS fails).
static void babylonDisableSecondaryPanel() {
    unsigned off = 0;
    if (!PE_parse_boot_argn("babylon-sec-off", &off, sizeof off) || (off != 1u && off != 2u)) return;
    if (off == 2u) {
        if (babylonSendDsiShort(SHENG_DISP_DSI1_BASE, SHENG_MIPI_DCS_SET_DISPLAY_OFF)) {
            babylon_disp_ext[22] = 1u;
            babylon_disp_snap[62] = 2u;
            static const char m_ok[] LDP_DC = "babylon sec-panel standby: DSI1 DCS 0x28 OK (PHY kept warm for fold switch)\n";
            IOLog("%s", m_ok);
            return;
        }
        static const char m_fail[] LDP_DC = "babylon sec-panel standby: DSI1 DCS 0x28 failed, falling back to hard off\n";
        IOLog("%s", m_fail);
    }
    uint32_t dsi1Before = 0, dsi1After = 0, rstBefore = 0, vdddBefore = 0;
    IOMemoryMap *ccMap = nullptr, *dsiMap = nullptr, *rstMap = nullptr, *vdddMap = nullptr;
    if (volatile uint32_t *cc = babylonMapAligned(SHENG_DISP_CC_BASE, SHENG_DISP_CC_SIZE, ccMap)) {
        const uint32_t gdsc = cc[SHENG_DISP_CC_MDSS_GDSC / 4];
        const uint32_t ahb = cc[SHENG_DISP_CC_AHB_CBCR / 4];
        const uint32_t mdp = cc[SHENG_DISP_CC_MDP_CBCR / 4];
        if (sheng_disp_mmio_clocks_ready(gdsc, ahb) && sheng_disp_cbcr_is_running(mdp)) {
            if (volatile uint32_t *dsi1 = babylonMapAligned(SHENG_DISP_DSI1_BASE, 0x1000u, dsiMap)) {
                const uint32_t ctrlOff = sheng_dsi_reg_off(SHENG_DSI_XML_CTRL) / 4;
                dsi1Before = dsi1[ctrlOff];
                if (dsi1Before & SHENG_DSI_CTRL_ENGINES_MASK) {
                    dsi1[ctrlOff] = dsi1Before & ~SHENG_DSI_CTRL_ENGINES_MASK;
                    __asm__ volatile("dsb sy" ::: "memory");
                }
                dsi1After = dsi1[ctrlOff];
            }
        }
    }
    if (volatile uint32_t *rst = babylonMapAligned(TB_TLMM_BASE + 178ULL * TB_GPIO_STRIDE, TB_GPIO_STRIDE, rstMap)) {
        rstBefore = rst[1];
        rst[1] = 0u;
        __asm__ volatile("dsb sy" ::: "memory");
        rst[0] = (1u << 9);
        rst[1] = 0u;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    IOSleep(15);
    if (volatile uint32_t *vddd = babylonMapAligned(TB_TLMM_BASE + 186ULL * TB_GPIO_STRIDE, TB_GPIO_STRIDE, vdddMap)) {
        vdddBefore = vddd[1];
        vddd[1] = 0u;
        __asm__ volatile("dsb sy" ::: "memory");
        vddd[0] = (1u << 9);
        vddd[1] = 0u;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    if (vdddMap) vdddMap->release();
    if (rstMap) rstMap->release();
    if (dsiMap) dsiMap->release();
    if (ccMap) ccMap->release();
    babylon_disp_snap[62] = 1u;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
    static const char f_off[] LDP_DC = "babylon sec-panel off: dsi1_ctrl=0x%x->0x%x rst178=0x%x->0 vddd186=0x%x->0\n";
    IOLog(f_off, dsi1Before, dsi1After, rstBefore, vdddBefore);
#pragma clang diagnostic pop
}
static void finishUnitScalePolicy(bool keep) {
    if(unitScaleChosen && !keep) {
        if(unitScaleAdded)unitScaleChosen->removeProperty("display-scale");
        if(unitRotationAdded)unitScaleChosen->removeProperty("display-rotation");
    }
    OSSafeReleaseNULL(unitScaleChosen);unitScaleAdded=false;unitRotationAdded=false;
}
static bool publishOrMatchWord(IORegistryEntry *entry,const char *key,uint32_t value,bool &added) {
    OSObject *previous=entry->getProperty(key);
    if(previous) {
        OSData *data=OSDynamicCast(OSData,previous);uint32_t word=0;
        if(!data || data->getLength()!=sizeof(word))return false;
        memcpy(&word,data->getBytesNoCopy(),sizeof(word));return word==value;
    }
    OSData *data=OSData::withBytes(&value,sizeof(value));
    bool result=data && entry->setProperty(key,data);OSSafeReleaseNULL(data);added=result;return result;
}
extern "C" {
volatile uint32_t native_legacy_stage;
volatile int native_legacy_meta_status=-1;
volatile uint32_t native_legacy_init_result,native_legacy_start_result,native_legacy_probe_match;
volatile uint32_t native_legacy_parent_match,native_legacy_object_size,native_legacy_released;
volatile uint64_t native_legacy_object,native_legacy_nub,native_legacy_workloop;
volatile uint32_t native_legacy_guard_slot;
volatile uint64_t native_legacy_guard_object,native_legacy_guard_caller;
volatile int native_legacy_surface_status=-1;
volatile uint32_t native_legacy_surface_found;
volatile uint64_t native_legacy_video_base,native_legacy_video_bytes;
volatile uint64_t native_legacy_gop_map,native_legacy_gop_virtual,native_legacy_gop_physical,native_legacy_gop_bytes;
volatile uint32_t native_legacy_gop_width,native_legacy_gop_height;
volatile uint32_t native_legacy_registration_calls,native_legacy_properties_length;
volatile uint32_t native_legacy_dt_attached;
volatile int native_legacy_unit_scale_status=-1;
volatile uint32_t native_legacy_unit_scale_calls,native_legacy_chosen_scale,native_legacy_chosen_rotation;
volatile uint32_t native_legacy_pm_stage,native_legacy_pm_calls,native_legacy_pm_callbacks,native_legacy_pm_ordinal;
volatile int native_legacy_pm_status=-1;
volatile uint32_t native_legacy_swap_validation_calls,native_legacy_swap_validation_result,native_legacy_swap_validation_reason;
volatile uint64_t native_legacy_swap_request,native_legacy_swap_surface;
volatile uint32_t native_legacy_transfer_calls;
volatile int native_legacy_transfer_status=-1;
volatile uint64_t native_legacy_transfer_bytes,native_legacy_transfer_request;
volatile uint32_t native_legacy_retirement_calls,native_legacy_retired_generation,native_legacy_presented_generation,native_legacy_retired_frames;
volatile uint64_t native_legacy_retired_current,native_legacy_retired_pending;
char native_legacy_properties[4096];
volatile uint32_t native_legacy_client_calls,native_legacy_client_type;
volatile int native_legacy_client_pid,native_legacy_client_status=-1;
volatile uint64_t native_legacy_client_task,native_legacy_client_object;
char native_legacy_client_class[64];
extern kern_return_t OSKextLoadKextWithIdentifier(const char *);
extern int boot_progress_prepare_scanout(void) __attribute__((weak_import));
extern void boot_progress_cancel_scanout(void) __attribute__((weak_import));
extern void boot_progress_stage(const char *) __attribute__((weak_import));
volatile uint32_t native_legacy_prepare_calls,native_legacy_prepare_reason,native_legacy_prepare_attempts;
volatile uint32_t native_legacy_prepare_failures,native_legacy_prepare_retried,native_legacy_prepare_max_attempts;
volatile uint64_t native_legacy_prepare_wait_us;
static uint64_t probeNowUs(void) {uint64_t ns;absolutetime_to_nanoseconds(mach_absolute_time(),&ns);return ns/1000;}
bool native_legacy_prepare_scanout(void) {
    native_legacy_prepare_calls=native_legacy_prepare_calls+1;native_legacy_prepare_reason=0;native_legacy_prepare_attempts=0;
    if (!boot_progress_prepare_scanout) return true;
    if (ml_at_interrupt_context()) {native_legacy_prepare_reason=1;return false;}
    if (!ml_get_interrupts_enabled()) {native_legacy_prepare_reason=2;return false;}
    // Yield to any in-flight diagnostic writer; never spin on a preempted
    // holder or claim a frame that the console can still overwrite.
    const uint64_t began=probeNowUs();
    for (unsigned attempt=0;attempt<100;++attempt) {
        native_legacy_prepare_attempts=attempt+1;
        if (boot_progress_prepare_scanout()) {
            if(attempt) {
                native_legacy_prepare_retried=native_legacy_prepare_retried+1;native_legacy_prepare_wait_us=native_legacy_prepare_wait_us+(probeNowUs()-began);
                if(attempt+1>native_legacy_prepare_max_attempts)native_legacy_prepare_max_attempts=attempt+1;
            }
            return true;
        }
        IOSleep(1);
    }
    native_legacy_prepare_failures=native_legacy_prepare_failures+1;native_legacy_prepare_wait_us=native_legacy_prepare_wait_us+(probeNowUs()-began);
    native_legacy_prepare_reason=3;
    if(boot_progress_cancel_scanout)boot_progress_cancel_scanout();
    return false;
}
// Every exit of the display probes passes here. A probe that did not publish the display (stage 10) says where it stopped, once
// per exit: without the display the OS finds no framebuffer, and the stage is otherwise visible only in memory.
__attribute__((noinline)) void native_legacy_display_checkpoint(void) {
    __asm__ volatile("" ::: "memory");
    if(native_legacy_stage==10)return;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
    static const char f_np[] LDP_DC = "NativeLegacyDisplay: not published: stage %u meta %d init %u surface %d/%u probe %u start %u dt %u scale %d\n";
    IOLog(f_np, native_legacy_stage,native_legacy_meta_status,native_legacy_init_result,native_legacy_surface_status,
          native_legacy_surface_found,native_legacy_probe_match,native_legacy_start_result,native_legacy_dt_attached,
          native_legacy_unit_scale_status);
#pragma clang diagnostic pop
}
__attribute__((noinline)) void native_legacy_gop_mapping_checkpoint(void) {__asm__ volatile("" ::: "memory");}
__attribute__((noinline)) void native_legacy_client_checkpoint(void) {__asm__ volatile("" ::: "memory");}
void native_legacy_pm_observed(unsigned stage,IOReturn status,unsigned long ordinal) {
    native_legacy_pm_stage=stage;native_legacy_pm_status=status;native_legacy_pm_ordinal=(uint32_t)ordinal;
    native_legacy_pm_calls=native_legacy_pm_calls+1;
    if(stage==3)native_legacy_pm_callbacks=native_legacy_pm_callbacks+1;
}
__attribute__((noinline)) void native_legacy_swap_validation_checkpoint(bool,unsigned,const void *,const void *) {__asm__ volatile("" ::: "memory");}
// Last rejected swap request, copied from the original request layout the validator reads (offsets
// qualified in NativeLegacyDisplay::validateSwap). Observation only; nothing here changes the verdict.
volatile uint32_t native_legacy_swap_accepted_count,native_legacy_swap_rejected_count,native_legacy_rej_reason;
volatile uint64_t native_legacy_rej_surfaces[4];
volatile uint32_t native_legacy_rej_state[3],native_legacy_rej_options[3],native_legacy_rej_size[2],native_legacy_rej_rects[2][4];
char native_legacy_rej_class[32];
volatile uint64_t native_legacy_rej_surface[7];   // width, height, format, planes, stride, allocation, descriptor bytes of the last rejected surface
void native_legacy_surface_rejected(uint64_t width,uint64_t height,uint32_t format,uint32_t planes,uint64_t stride,uint64_t allocation,uint64_t bytes) {
    native_legacy_rej_surface[0]=width;native_legacy_rej_surface[1]=height;native_legacy_rej_surface[2]=format;native_legacy_rej_surface[3]=planes;
    native_legacy_rej_surface[4]=stride;native_legacy_rej_surface[5]=allocation;native_legacy_rej_surface[6]=bytes;
}
// The display's request layout (rectangles, masks, options, dimensions, surfaces); the iPadOS 17 one when the display has none.
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
extern "C" const unsigned native_legacy_request_layout[6] __attribute__((weak_import));
#endif
static void recordRejectedSwap(unsigned reason,const void *request,const void *surface) {
    const unsigned char *bytes=reinterpret_cast<const unsigned char *>(request);
    if(!bytes)return;
    static const unsigned ios17[6]={17,81,792,804,816,2624};
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
    const unsigned *layout=&native_legacy_request_layout?native_legacy_request_layout:ios17;
#else
    const unsigned *layout=ios17;
#endif
    native_legacy_rej_reason=reason;
    uint64_t surfaces[4]={};memcpy(surfaces,bytes+layout[5],sizeof(surfaces));
    for(unsigned i=0;i<4;++i)native_legacy_rej_surfaces[i]=surfaces[i];
    for(unsigned i=0;i<3;++i){uint32_t a=0,b=0;memcpy(&a,bytes+layout[2]+4*i,4);memcpy(&b,bytes+layout[3]+4*i,4);
        native_legacy_rej_state[i]=a;native_legacy_rej_options[i]=b;}
    uint32_t w=0,h=0;memcpy(&w,bytes+layout[4],4);memcpy(&h,bytes+layout[4]+4,4);native_legacy_rej_size[0]=w;native_legacy_rej_size[1]=h;
    const unsigned rectOffsets[2]={layout[0],layout[1]};
    for(unsigned r=0;r<2;++r){uint32_t rect[4]={};memcpy(rect,bytes+rectOffsets[r],sizeof(rect));
        for(unsigned i=0;i<4;++i)native_legacy_rej_rects[r][i]=rect[i];}
    char name[32]={};
    if(surface){const OSObject *object=reinterpret_cast<const OSObject *>(surface);
        const OSMetaClass *meta=object->getMetaClass();const char *cls=meta?meta->getClassName():nullptr;
        if(cls)strlcpy(name,cls,sizeof(name));}
    memcpy(native_legacy_rej_class,name,sizeof(name));
}
// Content statistics of presented frames (copy = kind 0, blank fill = kind 1): the first 32 are kept, with the time
// in seconds since the first frame. A per-frame record shows the animation cadence and when the OS blanks the panel.
#define NATIVE_LEGACY_FRAMES 32
volatile uint32_t native_legacy_frame_count;
volatile uint32_t native_legacy_frame_kind[NATIVE_LEGACY_FRAMES];
volatile uint32_t native_legacy_frame_time[NATIVE_LEGACY_FRAMES];
volatile uint64_t native_legacy_frame_stats[NATIVE_LEGACY_FRAMES][5];
static uint64_t frameEpoch;
void native_legacy_frame_observed(unsigned kind,uint64_t count,uint64_t minx,uint64_t miny,uint64_t maxx,uint64_t maxy) {
    uint32_t n=native_legacy_frame_count;
    uint64_t now,frequency;
    __asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(now));__asm__ volatile("mrs %0, cntfrq_el0":"=r"(frequency));
    if(!frameEpoch)frameEpoch=now;
    if(n<NATIVE_LEGACY_FRAMES) {
        native_legacy_frame_kind[n]=kind;
        native_legacy_frame_time[n]=frequency?(uint32_t)((now-frameEpoch)/frequency):0;
        native_legacy_frame_stats[n][0]=count;native_legacy_frame_stats[n][1]=minx;native_legacy_frame_stats[n][2]=miny;
        native_legacy_frame_stats[n][3]=maxx;native_legacy_frame_stats[n][4]=maxy;
    }
    native_legacy_frame_count=n+1;
    if(n<NATIVE_LEGACY_FRAMES) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
        static const char f_frm[] LDP_DC = "sheng-fb: frame %u kind %u: %llu lit pixels in (%llu,%llu)-(%llu,%llu)\n";
        printf(f_frm,n,kind,count,minx,miny,maxx,maxy);
#pragma clang diagnostic pop
    }
}
volatile uint32_t native_legacy_frame_colors[8][4];
volatile uint64_t native_legacy_frame_color_counts[8][4],native_legacy_frame_color_other[8];
// Called right after the matching native_legacy_frame_observed(); fills slot count-1 (or the blank slot).
void native_legacy_frame_colors_observed(const uint32_t *colors,const uint64_t *counts,uint64_t other) {
    uint32_t n=native_legacy_frame_count;
    if(!n || n>8)return;   // dominant colours are kept for the first eight frames only
    n-=1;
    for(unsigned i=0;i<4;++i){native_legacy_frame_colors[n][i]=colors[i];native_legacy_frame_color_counts[n][i]=counts[i];}
    native_legacy_frame_color_other[n]=other;
}
// The life of every accepted swap, from the kernel's side: validated (the client submitted it), offered to the GPU copy (or started on the CPU),
// and retired. Times are microseconds since boot; the last 64 are kept.
struct SwapEvent {uint64_t submitted,offered,done;uint32_t number;};
static SwapEvent swapEvents[64];static uint32_t swapEventCount;
extern "C" void native_legacy_swap_stage(unsigned stage) {
    const uint64_t now=probeNowUs();
    uint32_t total=swapEventCount;
    if(stage==0) {
        SwapEvent &e=swapEvents[total%64];e={now,0,0,total+1};swapEventCount=total+1;return;
    }
    uint32_t first=total>64?total-64:0;
    for(uint32_t i=first;i<total;++i) {
        SwapEvent &e=swapEvents[i%64];
        if(stage==1 && !e.offered && !e.done){e.offered=now;return;}
        if(stage==2 && !e.done){e.done=now;if(!e.offered)e.offered=now;return;}
    }
}
extern "C" unsigned native_legacy_swap_timeline(char *out,unsigned cap) {
    unsigned at=0;out[0]=0;
    uint32_t total=swapEventCount,first=total>40?total-40:0;
    for(uint32_t i=first;i<total && at+90<cap;++i) {
        const SwapEvent &e=swapEvents[i%64];
        uint64_t previous=i>first?swapEvents[(i-1)%64].submitted:e.submitted;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
        static const char f_tl[] LDP_DC = "W%u t=%llu.%03llus +%llums offer=%lldms done=%lldms\n";
        at+=snprintf(out+at,cap-at,f_tl,e.number,(unsigned long long)(e.submitted/1000000),
            (unsigned long long)((e.submitted/1000)%1000),(unsigned long long)((e.submitted-previous)/1000),
            e.offered?(long long)((e.offered-e.submitted)/1000):-1LL,e.done?(long long)((e.done-e.submitted)/1000):-1LL);
#pragma clang diagnostic pop
    }
    return at;
}
// The display refresh tick (NativeLegacyDisplay, vsync): vsync messages sent, arms, idle stops, late ticks, starts, refresh
// properties reported at that rate, and the rate.
static volatile uint64_t vsyncEvents[6];
static volatile unsigned vsyncHz;
// Each tick event while the diagnostic export holds a ring (BootDiagExport.c kernel.vsync.bin): (mach time << 3) | event, events as above
// (0 armed, 1 sent, 2 idle stop, 3 late, 4 started, 5 refresh reported). native_legacy_vsync_count counts every one.
extern "C" {uint64_t *native_legacy_vsync_ring;volatile uint32_t native_legacy_vsync_count;}
void native_legacy_vsync_observed(unsigned event,unsigned hz) {
    if(event<6)vsyncEvents[event]=vsyncEvents[event]+1;
    vsyncHz=hz;
    if(uint64_t *ring=native_legacy_vsync_ring) {
        const uint32_t n=__atomic_fetch_add(&native_legacy_vsync_count,1u,__ATOMIC_RELAXED);
        ring[n&65535]=(mach_absolute_time()<<3)|(event&7);
    }
}
// What the compositor presents and where each frame goes (NativeLegacyDisplay.cpp native_legacy_formats).
extern "C" volatile uint32_t native_legacy_formats[10] __attribute__((weak_import));
// The scanout report: the prepare counters, the refresh tick (sent stays 0 while no client asks for vsync messages: the macOS render server
// paces itself with its own display timer at the published refresh interval), then the formats: swaps accepted as BGRA/compressed BGRA/half
// float, refused for their format with the last such format, and the frames' paths: fetched by the display pipes, copied by the GPU client
// (8-bit/half float), converted by the CPU (8-bit/half float).
extern "C" unsigned native_legacy_prepare_report(char *out,unsigned cap) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
    static const char f_prep[] __attribute__((section("__DATA_CONST,__const"))) =
        "prepare calls=%u failures=%u retried=%u max_attempts=%u waited_ms=%llu vsync hz=%u sent=%llu arms=%llu idle=%llu late=%llu start=%llu refresh=%llu";
    static const char f_fmt[] __attribute__((section("__DATA_CONST,__const"))) =
        " fmt %u/%u/%u no %u:%08x direct %u gpu %u/%u cpu %u/%u";
    unsigned at=(unsigned)snprintf(out,cap,f_prep,
        native_legacy_prepare_calls,native_legacy_prepare_failures,native_legacy_prepare_retried,native_legacy_prepare_max_attempts,
        (unsigned long long)(native_legacy_prepare_wait_us/1000),vsyncHz,(unsigned long long)vsyncEvents[1],(unsigned long long)vsyncEvents[0],
        (unsigned long long)vsyncEvents[2],(unsigned long long)vsyncEvents[3],(unsigned long long)vsyncEvents[4],(unsigned long long)vsyncEvents[5]);
    if(&native_legacy_formats && at<cap) {
        const volatile uint32_t *f=native_legacy_formats;
        at+=(unsigned)snprintf(out+at,cap-at,f_fmt,f[0],f[1],f[2],f[3],f[4],f[5],f[6],f[7],f[8],f[9]);
    }
#pragma clang diagnostic pop
    return at;
}
extern "C" void sheng_backlight_display(bool on) __attribute__((weak_import));   // AppleARMBacklight.cpp
extern "C" volatile uint32_t native_legacy_panel_off;
void native_legacy_swap_validation_observed(bool accepted,unsigned reason,const void *request,const void *surface) {
    if(accepted)native_legacy_swap_stage(0);
    if(accepted)native_legacy_swap_accepted_count=native_legacy_swap_accepted_count+1;
    else {native_legacy_swap_rejected_count=native_legacy_swap_rejected_count+1;recordRejectedSwap(reason,request,surface);}
    native_legacy_swap_validation_calls=native_legacy_swap_validation_calls+1;
    native_legacy_swap_validation_result=accepted;native_legacy_swap_validation_reason=reason;
    native_legacy_swap_request=(uintptr_t)request;native_legacy_swap_surface=(uintptr_t)surface;
    native_legacy_swap_validation_checkpoint(accepted,reason,request,surface);
    const enum lid_display_state display=lid_display_from_swap(accepted,reason);
    if(display!=LidDisplaySame && sheng_backlight_display) {
        if(display==LidDisplayOn || __atomic_load_n(&native_legacy_panel_off,__ATOMIC_ACQUIRE)!=0u) {
            sheng_backlight_display(display==LidDisplayOn);
        }
    }
}
// Time of the pixel copy into the scanout buffer (counter ticks): swaps completed, last/maximum/sum, for the banner.
volatile uint64_t native_legacy_copy_n,native_legacy_copy_last,native_legacy_copy_max,native_legacy_copy_sum,native_legacy_copy_bytes_last,native_legacy_copy_bytes_sum;
void native_legacy_copy_timing_observed(uint64_t ticks,uint64_t bytes) {
    native_legacy_copy_bytes_last=bytes;native_legacy_copy_bytes_sum=native_legacy_copy_bytes_sum+bytes;
    native_legacy_copy_n=native_legacy_copy_n+1;native_legacy_copy_last=ticks;native_legacy_copy_sum=native_legacy_copy_sum+ticks;
    if(ticks>native_legacy_copy_max)native_legacy_copy_max=ticks;
    if(native_legacy_copy_n<=32) {
        uint64_t frequency;__asm__ volatile("mrs %0, cntfrq_el0":"=r"(frequency));
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
        static const char f_cp[] LDP_DC = "sheng-fb: copy %u: %llu bytes in %llu us\n";
        printf(f_cp,(unsigned)native_legacy_copy_n,bytes,frequency?ticks*1000000/frequency:0);
#pragma clang diagnostic pop
    }
}
__attribute__((noinline)) void native_legacy_transfer_observed(IOReturn status,const void *request,uint64_t bytes) {
    native_legacy_transfer_calls=native_legacy_transfer_calls+1;
    if(status==kIOReturnSuccess)native_legacy_swap_stage(2);
    native_legacy_transfer_status=status;native_legacy_transfer_request=(uintptr_t)request;native_legacy_transfer_bytes=bytes;
    if(status!=kIOReturnSuccess && boot_progress_stage) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
        static const char f_dc[] LDP_DC = "DISPLAY COPY FAILED status=%08x prepare=%u tries=%u";
        char message[120];snprintf(message,sizeof(message),f_dc,
          (unsigned)status,native_legacy_prepare_reason,native_legacy_prepare_attempts);
#pragma clang diagnostic pop
        boot_progress_stage(message);
    }
}
bool native_legacy_gpu_offer(void *display,IOMemoryDescriptor *memory,uint64_t stride,uint32_t width,uint32_t height,uint32_t format) {
    return gpuHandoffPresenter && native_gop_gpu_offer(gpuHandoffPresenter,display,memory,stride,width,height,format);
}
void native_legacy_gpu_fallback_observed(int status) {
    native_legacy_gpu_last_status=(uint32_t)status;native_legacy_gpu_fallbacks=native_legacy_gpu_fallbacks+1;
}
__attribute__((noinline)) void native_legacy_retirement_observed(IOService *display) {
    const unsigned char *bytes=reinterpret_cast<const unsigned char *>(display);
    uint64_t current=0,pending=0;uint32_t completed=0,presented=0,frames=0;
    memcpy(&current,bytes+5472,8);memcpy(&pending,bytes+5480,8);
    memcpy(&completed,bytes+5820,4);memcpy(&presented,bytes+5824,4);memcpy(&frames,bytes+252,4);
    native_legacy_retired_current=current;native_legacy_retired_pending=pending;
    native_legacy_retired_generation=completed;native_legacy_presented_generation=presented;native_legacy_retired_frames=frames;
    native_legacy_retirement_calls=native_legacy_retirement_calls+1;
}
// The display object's properties as they are now (the registration copy above predates setDisplayRefreshProperties and the rest): for the
// UFS log. Returns the bytes written (NUL-terminated).
extern "C" unsigned native_legacy_properties_now(char *out,unsigned cap) {
    if(!out || !cap)return 0;
    out[0]=0;
    IOService *display=reinterpret_cast<IOService *>(native_legacy_object);
    if(!display)return 0;
    OSSerialize *xml=OSSerialize::withCapacity(8192);
    unsigned size=0;
    if(xml && display->serializeProperties(xml)) {
        size=xml->getLength();if(size>=cap)size=cap-1;
        memcpy(out,xml->text(),size);out[size]=0;
    }
    OSSafeReleaseNULL(xml);
    return size;
}
void native_legacy_registration_observed(IOService *display) {
    native_legacy_registration_calls=native_legacy_registration_calls+1;
    OSSerialize *xml=OSSerialize::withCapacity(2048);
    if(xml && display->serializeProperties(xml)) {
        unsigned size=xml->getLength();if(size>=sizeof(native_legacy_properties))size=sizeof(native_legacy_properties)-1;
        memcpy(native_legacy_properties,xml->text(),size);native_legacy_properties[size]=0;native_legacy_properties_length=size;
    }
    OSSafeReleaseNULL(xml);
}
void native_legacy_client_enter(task_t task,uint32_t type) {
    native_legacy_client_calls=native_legacy_client_calls+1;native_legacy_client_task=(uintptr_t)task;
    native_legacy_client_type=type;native_legacy_client_pid=task?proc_pid((proc_t)get_bsdtask_info(task)):0;
}
// Every framebuffer user client seen (object, pid), with what it does: the original client's vtable is copied and two entries (externalMethod, slot 168,
// and registerNotificationPort(port,type,refCon), slot 175) are pointed at wrappers that count and forward to the original function. The original code
// is not touched; only this object's vptr names the copy. XNU's ARM64 vptr points at slot 0 (the original code dispatches with ldr x8,[vptr,#slot*8]).
enum {kSeenClients=8,kSelectors=96,kRegEvents=8,kVtableSlots=256};
struct ClientStat {
    uintptr_t object;int pid;uint32_t calls,fails;uint32_t selector_calls[kSelectors],selector_fails[kSelectors],selector_status[kSelectors];
    unsigned regs;struct {uint32_t type;uint64_t port;uint32_t ref,status;} reg[kRegEvents];
    uint64_t sel6_first[3],sel6_last[3];uint32_t sel6_distinct;uint64_t sel6_seen[8][3];uint32_t sel6_calls[8],sel6_fails[8],sel6_status[8];
    uint32_t seq_count;struct {uint32_t a,b,c,status,done,presented;} seq[24];
    uintptr_t original_external,original_register;
};
static ClientStat seenClients[kSeenClients];static unsigned seenClientCount;
typedef IOReturn (*ExternalFn)(IOUserClient *,uint32_t,IOExternalMethodArguments *,IOExternalMethodDispatch *,OSObject *,void *);
typedef IOReturn (*RegisterFn)(IOUserClient *,mach_port_t,UInt32,UInt32);
static ClientStat *statFor(IOUserClient *client) {
    for(unsigned i=0;i<seenClientCount;++i)if(seenClients[i].object==(uintptr_t)client)return &seenClients[i];
    return nullptr;
}
static IOReturn wrappedExternal(IOUserClient *client,uint32_t selector,IOExternalMethodArguments *args,IOExternalMethodDispatch *dispatch,OSObject *target,void *ref) {
    ClientStat *stat=statFor(client);
    IOReturn status=stat?reinterpret_cast<ExternalFn>(stat->original_external)(client,selector,args,dispatch,target,ref):kIOReturnNotAttached;
    if(stat) {
        if(selector==6 && args && args->scalarInput && args->scalarInputCount>=3) {
            const uint64_t *in=args->scalarInput;
            if(!stat->sel6_distinct && !stat->sel6_first[0] && !stat->sel6_first[1])memcpy(stat->sel6_first,in,sizeof stat->sel6_first);
            memcpy(stat->sel6_last,in,sizeof stat->sel6_last);
            int at=-1;
            for(unsigned k=0;k<stat->sel6_distinct && k<8;++k)if(!memcmp(stat->sel6_seen[k],in,24))at=(int)k;
            if(at<0 && stat->sel6_distinct<8){at=(int)stat->sel6_distinct++;memcpy(stat->sel6_seen[at],in,24);}
            if(stat->seq_count<24){
                auto &e=stat->seq[stat->seq_count++];e.a=(uint32_t)in[0];e.b=(uint32_t)in[1];e.c=(uint32_t)in[2];e.status=(uint32_t)status;
                const unsigned char *object=reinterpret_cast<const unsigned char *>(native_legacy_object);
                e.done=e.presented=0;if(object){memcpy(&e.done,object+5820,4);memcpy(&e.presented,object+5824,4);}
            }
            if(at>=0){++stat->sel6_calls[at];if(status)++stat->sel6_fails[at];stat->sel6_status[at]=(uint32_t)status;}
        }
        ++stat->calls;if(status)++stat->fails;
        if(selector<kSelectors){++stat->selector_calls[selector];if(status)++stat->selector_fails[selector];stat->selector_status[selector]=(uint32_t)status;}
    }
    return status;
}
static IOReturn wrappedRegister(IOUserClient *client,mach_port_t port,UInt32 type,UInt32 refCon) {
    ClientStat *stat=statFor(client);
    IOReturn status=stat?reinterpret_cast<RegisterFn>(stat->original_register)(client,port,type,refCon):kIOReturnNotAttached;
    if(stat && stat->regs<kRegEvents){auto &e=stat->reg[stat->regs++];e.type=type;e.port=(uint64_t)(uintptr_t)port;e.ref=refCon;e.status=(uint32_t)status;}
    return status;
}
static void interpose(IOUserClient *client,int pid) {
#if __has_feature(ptrauth_calls)
    // The vtable pointer and its entries are signed: a copied vtable would not authenticate. Clients are not interposed.
    (void)client;(void)pid;return;
#endif
    if(seenClientCount>=kSeenClients)return;
    ClientStat &stat=seenClients[seenClientCount];
    memset(&stat,0,sizeof stat);
    uintptr_t *vtable=*reinterpret_cast<uintptr_t **>(client);
    uintptr_t *copy=static_cast<uintptr_t *>(IOMalloc(kVtableSlots*sizeof(uintptr_t)));
    if(!copy)return;
    memcpy(copy,vtable,kVtableSlots*sizeof(uintptr_t));
    stat.object=(uintptr_t)client;stat.pid=pid;stat.original_external=copy[168];stat.original_register=copy[175];
    copy[168]=(uintptr_t)&wrappedExternal;copy[175]=(uintptr_t)&wrappedRegister;
    ++seenClientCount;
    *reinterpret_cast<uintptr_t **>(client)=copy;
}
// The display object's state words the original wait selector tests (offsets 5832..5864, as dwords), for the log.
extern "C" unsigned native_legacy_state_words(char *out,unsigned cap) {
    out[0]=0;
    const unsigned char *object=reinterpret_cast<const unsigned char *>(native_legacy_object);
    if(!object)return 0;
    unsigned at=snprintf(out,cap,"d+5808:");
    for(unsigned o=5808;o<5872 && at+16<cap;o+=4){uint32_t v;memcpy(&v,object+o,4);at+=snprintf(out+at,cap-at," %x",v);}
    return at;
}
extern "C" unsigned native_legacy_clients_dump(char *out,unsigned cap) {
    unsigned at=0;out[0]=0;
    for(unsigned c=0;c<seenClientCount && at+120<cap;++c) {
        const ClientStat &s=seenClients[c];
        at+=snprintf(out+at,cap-at,"C%u pid=%d calls=%u fails=%u regs=%u",c,s.pid,s.calls,s.fails,s.regs);
        for(unsigned r=0;r<s.regs && r<kRegEvents && at+60<cap;++r)
            at+=snprintf(out+at,cap-at," reg(t%u,p%llx,r%x)=%x",s.reg[r].type,(unsigned long long)s.reg[r].port,s.reg[r].ref,s.reg[r].status);
        at+=snprintf(out+at,cap-at,"\n");
        for(unsigned k=0;k<s.sel6_distinct && k<8 && at+100<cap;++k)
            at+=snprintf(out+at,cap-at,"  sel6 args %llx %llx %llx: %u calls %u fails last %x\n",(unsigned long long)s.sel6_seen[k][0],(unsigned long long)s.sel6_seen[k][1],(unsigned long long)s.sel6_seen[k][2],s.sel6_calls[k],s.sel6_fails[k],s.sel6_status[k]);
        for(unsigned k=0;k<s.seq_count && at+90<cap;++k)
            at+=snprintf(out+at,cap-at,"  s6#%u %x %x %x -> %x [5820]=%x [5824]=%x\n",k,s.seq[k].a,s.seq[k].b,s.seq[k].c,s.seq[k].status,s.seq[k].done,s.seq[k].presented);
        unsigned n=0;
        for(unsigned sel=0;sel<kSelectors && at+40<cap;++sel) {
            if(!s.selector_calls[sel])continue;
            if(!n)at+=snprintf(out+at,cap-at,"  sel");
            at+=snprintf(out+at,cap-at," %u:%u/%u/%x",sel,s.selector_calls[sel],s.selector_fails[sel],s.selector_status[sel]);
            if(++n%6==0)at+=snprintf(out+at,cap-at,"\n  sel");
        }
        if(n)at+=snprintf(out+at,cap-at,"\n");
    }
    return at;
}
void native_legacy_client_observed(IOReturn status,IOUserClient *client) {
    if(client && !status)interpose(client,native_legacy_client_pid);
    native_legacy_client_status=status;native_legacy_client_object=(uintptr_t)client;
    if(client)strlcpy(native_legacy_client_class,client->getMetaClass()->getClassName(),sizeof(native_legacy_client_class));
    native_legacy_client_checkpoint();
}
__attribute__((noinline)) bool native_legacy_gop_mapping_observed(IOService *object,IOMemoryMap *mapping,uint32_t width,uint32_t height) {
    if((uintptr_t)object!=native_legacy_object)panic("NativeLegacyDisplay: wrong mapping owner");
    native_legacy_gop_map=(uintptr_t)mapping;native_legacy_gop_virtual=mapping->getVirtualAddress();
    native_legacy_gop_physical=mapping->getPhysicalAddress();native_legacy_gop_bytes=mapping->getLength();
    native_legacy_gop_width=width;native_legacy_gop_height=height;
    if(boot_progress_pulse_anchor && !diagnosticAnchorMapping) {
        PE_Video anchorVideo={};
        if(!PE_current_console(&anchorVideo) && anchorVideo.v_depth==32 &&
           anchorVideo.v_rowBytes<=65536 &&
           anchorVideo.v_width==width && anchorVideo.v_height==height &&
           anchorVideo.v_baseAddr==mapping->getPhysicalAddress() && !anchorVideo.v_rotate) {
            mapping->retain();
            if(boot_progress_pulse_anchor(mapping->getVirtualAddress(),mapping->getLength(),width,height,
                (unsigned)anchorVideo.v_rowBytes))diagnosticAnchorMapping=mapping;
            else mapping->release();
        }
    }
    native_legacy_gop_mapping_checkpoint();
    unsigned enabled=0;PE_parse_boot_argn("offline-legacy-unit-scale",&enabled,sizeof(enabled));
    if(!enabled)return true;
    native_legacy_unit_scale_calls=native_legacy_unit_scale_calls+1;native_legacy_unit_scale_status=1;
    unsigned phase=0;PE_parse_boot_argn("offline-legacy-phase",&phase,sizeof(phase));
    PE_Video video={};
    // The value is the UI scale: logical points = actual scanout pixels / scale (1..3). It changes
    // only the published display-scale; the scanout copy still moves one actual pixel per pixel.
    if(enabled<1 || enabled>3 || phase!=4 || unitScaleChosen || PE_current_console(&video) ||
       video.v_width!=width || video.v_height!=height || video.v_rotate ||
       mapping->getPhysicalAddress()!=video.v_baseAddr)return false;
    // Explicit offline UI policy: `enabled` actual GOP scanout pixels per logical
    // point in each direction (1 = native pixels). This is not physical pixel density,
    // panel timing, an Apple device identity or a synthesized mode list.
    unitScaleChosen=IORegistryEntry::fromPath("/chosen",gIODTPlane);
    if(!unitScaleChosen || !publishOrMatchWord(unitScaleChosen,"display-scale",enabled,unitScaleAdded) ||
       !publishOrMatchWord(unitScaleChosen,"display-rotation",video.v_rotate,unitRotationAdded)) {
        finishUnitScalePolicy(false);return false;
    }
    OSData *scale=OSDynamicCast(OSData,unitScaleChosen->getProperty("display-scale"));
    OSData *rotation=OSDynamicCast(OSData,unitScaleChosen->getProperty("display-rotation"));
    uint32_t actualScale=0,actualRotation=0;
    if(!scale || !rotation || scale->getLength()!=4 || rotation->getLength()!=4) {
        finishUnitScalePolicy(false);return false;
    }
    memcpy(&actualScale,scale->getBytesNoCopy(),4);memcpy(&actualRotation,rotation->getBytesNoCopy(),4);
    native_legacy_chosen_scale=actualScale;native_legacy_chosen_rotation=actualRotation;
    native_legacy_unit_scale_status=actualScale==enabled && actualRotation==video.v_rotate?0:2;
    if(native_legacy_unit_scale_status){finishUnitScalePolicy(false);return false;}
    return true;
}
__attribute__((noreturn,noinline)) void native_legacy_backend_guard(unsigned slot,void *object,void *caller) {
    native_legacy_guard_slot=slot;native_legacy_guard_object=(uintptr_t)object;native_legacy_guard_caller=(uintptr_t)caller;
    panic("NativeLegacyDisplay: leaf=%u caller=%llx stage=%u PM=%u swap=%u/%u copy=%08x bytes=%llu retire=%u handoff=%u/%u",
      slot,(uint64_t)(uintptr_t)caller,native_legacy_stage,native_legacy_pm_stage,
      native_legacy_swap_validation_result,native_legacy_swap_validation_reason,
      (unsigned)native_legacy_transfer_status,native_legacy_transfer_bytes,native_legacy_retirement_calls,
      native_legacy_prepare_reason,native_legacy_prepare_attempts);
}
void native_legacy_display_probe(void);
void native_legacy_display_probe(void) {
    // The registration path and optional original-userclient inspection both
    // reach this boot-thread entry. Run class constructors only once; a second
    // postModLoad would attempt to register the same metaclasses again.
    if(native_legacy_stage)return;
    native_legacy_stage=1;void *handle=OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if(!handle){native_legacy_display_checkpoint();return;}
    native_legacy_display_static_init();
    {unsigned dpLvl=0;if(PE_parse_boot_argn("dp",&dpLvl,sizeof dpLvl) && dpLvl>=3u && &sheng_external_display_static_init)sheng_external_display_static_init();}
    native_gop_presenter_static_init();native_legacy_meta_status=OSMetaClass::postModLoad(handle);
    if(native_legacy_meta_status){native_legacy_display_checkpoint();return;}
    PE_Video video={};native_legacy_stage=2;
    if(PE_current_console(&video) || !video.v_baseAddr || !video.v_width || !video.v_height || video.v_depth!=32
        || video.v_rotate || video.v_width>16384 || video.v_height>16384 || video.v_rowBytes<video.v_width*4
        || video.v_rowBytes>UINT64_MAX/video.v_height){native_legacy_display_checkpoint();return;}
    IOService *display=native_legacy_display_allocate();native_legacy_object=(uintptr_t)display;
    if(!display){native_legacy_display_checkpoint();return;}
    native_legacy_object_size=display->getMetaClass()->getClassSize();
    native_legacy_parent_match=(display->metaCast("IOMobileFramebufferLegacy") && display->metaCast("IOMobileFramebuffer") && display->metaCast("IOService"));
    native_legacy_stage=3;native_legacy_init_result=display->init();
    unsigned phase=1;PE_parse_boot_argn("offline-legacy-phase",&phase,sizeof(phase));
    if(native_legacy_init_result && (phase==2 || phase==3 || phase==4)) {
        // IOSurface matches the real IOBSD resource, published by bsd_autoconf.
        // Retain this actual object until that normal lifecycle boundary.
        pendingLegacyDisplay=display;return;
    }
    native_legacy_stage=7;display->release();native_legacy_released=1;native_legacy_stage=8;
    native_legacy_display_checkpoint();
}
void native_legacy_display_late_probe(void);
extern void native_hid_input_probe(void);
extern void native_keystore_probe(void);
extern void native_touch_probe(void);
extern void sheng_cpufreq_probe(void);
extern void sheng_thermal_probe(void) __attribute__((weak_import));       // ThermalProbe.cpp, thermal=1
extern void sheng_thermal_level_probe(void) __attribute__((weak_import)); // ThermalLevel.cpp, thermal-level=1
extern void sheng_board_clock_probe(void) __attribute__((weak_import));   // BoardClock.cpp, board-clock=<bits>
extern void sheng_gpu_pool_probe(void) __attribute__((weak_import));      // GpuMemoryPool.cpp, before the GPU driver allocates
extern void sheng_gpu_power_probe(void);
extern "C" void sheng_video_probe(void) __attribute__((weak_import));
extern void sheng_wifi_probe(void);
extern void sheng_bluetooth_probe(void) __attribute__((weak_import));
extern void sheng_usb_probe(void) __attribute__((weak_import));
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
extern "C" void sheng_ethernet_probe(void) __attribute__((weak_import));   // macOS builds only (ShengEthernet.cpp)
extern "C" void sheng_software_aes_probe(void) __attribute__((weak_import));   // macOS builds only (SoftwareAesProbe.cpp)
#endif
extern void sheng_adsp_probe(void);
extern void sheng_battery_probe(void);
extern void sheng_audio_probe(void);
extern void sheng_buttons_probe(void);
extern void sheng_backlight_probe(void);
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
extern "C" void sheng_devauth_probe(void) __attribute__((weak_import));   // macOS builds only (ShengDevauthProbe.cpp), keyboard=1
#endif
extern "C" void sheng_keyboard_probe(void) __attribute__((weak_import));
extern "C" void sheng_sleep_probe(void) __attribute__((weak_import));
extern "C" void sheng_fingerprint_probe(void) __attribute__((weak_import));
extern "C" void sheng_dpu9_backend_probe(void) __attribute__((weak_import));
extern "C" void sheng_dpu_probe(void);
extern "C" void sheng_display_standby_probe(void) __attribute__((weak_import));
extern "C" void sheng_dp_probe(void) __attribute__((weak_import));
extern "C" int sheng_ext_display_attach(void) {
    if (activeExternalDisplay) return 0;
    if (!&sheng_external_display_allocate) return -1;
    IOService *parent = IOService::getResourceService();
    IORegistryEntry *dtParent = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
    if (!parent || !dtParent) { OSSafeReleaseNULL(dtParent); return -2; }
    IOService *extDisp = sheng_external_display_allocate();
    IOService *extNub = new IOService;
    int rc = -3;
    if (extDisp && extNub && extDisp->init() && extNub->init()) {
        extNub->setName("ShengExternalFramebuffer");
        const char extType[] = "ext-display-subsystem";
        OSData *extTypeData = OSData::withBytes(extType, sizeof(extType));
        if (extNub->attach(parent) && extNub->start(parent)) {
            bool extDt = false;
            if (extTypeData && extNub->setProperty("device_type", extTypeData)) {
                extNub->setProperty("external", kOSBooleanTrue);
                extNub->setName("dispext0", gIODTPlane);
                extDt = extNub->attachToParent(dtParent, gIODTPlane);
            }
            SInt32 extScore = 0;
            bool extAttached = false, extStarted = false;
            if (extDt && extDisp->probe(extNub, &extScore) == extDisp) {
                extAttached = extDisp->attach(extNub);
                if (extAttached) extStarted = extDisp->start(extNub);
            }
            if (extStarted) {
                activeExternalDisplay = extDisp;
                activeExternalNub = extNub;
                extDisp = nullptr;
                extNub = nullptr;
                rc = 0;
            } else {
                IOLog("sheng ext: attach failed dt=%u att=%u\n", extDt ? 1u : 0u, extAttached ? 1u : 0u);
                if (extAttached) extDisp->detach(extNub);
                if (extDt) extNub->detachFromParent(dtParent, gIODTPlane);
                extNub->stop(parent);
                extNub->detach(parent);
                rc = extDt ? (extAttached ? -6 : -5) : -4;
            }
        }
        OSSafeReleaseNULL(extTypeData);
    }
    OSSafeReleaseNULL(extDisp);
    OSSafeReleaseNULL(extNub);
    OSSafeReleaseNULL(dtParent);
    return rc;
}
// IOKit's busy services while the registry is not quiet: the network configuration names interfaces only once IOKit is quiet (or after its
// 240 s limit), and the TimeSync clock manager waits for quiet too, so a service whose matching never ends holds up the network, TimeSync
// and everything waiting on them (macOS run28: en0 named after 240 s, WindowServer waiting on clocksyncd). Every 10 s for 10 minutes, while
// the root's busy count is not 0, the busy leaves (a busy service none of whose children is busy) are logged when the set changes: class,
// name, busy count, and whether the service's own matching has finished.
extern "C" int boot_kthread_report_nth(const char *prefix, unsigned nth, char *name, unsigned name_size, char *out, unsigned size);
// [0] the latest busy set, [1..3] matching threads that are not idle, for the diagnostic page (BootLog.c).
extern "C" {char native_iokit_busy_text[4][192];}
namespace {
// IOKit's matching threads, once, when the same busy set has stayed for two rounds: which thread holds a service's matching and where.
void reportConfigThreads() {
    unsigned kept = 1;
    for (unsigned n = 0, tries = 0; n < 16 && tries < 64; ++tries) {
        char name[64], where[400];
        // The kernel task's lock is only tried: a busy lock is taken again a little later.
        if (boot_kthread_report_nth("IOConfigThread", n, name, sizeof name, where, sizeof where)) {
            if (n >= 1 && tries > 8) break;
            IOSleep(5);
            continue;
        }
        IOLog("IOKit matching thread %u %s: %s\n", n, name, where);
        if (kept < 4) snprintf(native_iokit_busy_text[kept++], sizeof native_iokit_busy_text[0], "T%u %.40s %.140s", n, name, where);
        ++n;
    }
}
void busyReport(void *, wait_result_t) {
    char last[400] = "";
    unsigned same = 0;
    bool threadsShown = false;
    for (unsigned round = 1; round <= 60; ++round) {
        IOSleep(10000);
        IOService *root = IOService::getServiceRoot();
        const UInt32 busy = root ? root->getBusyState() : 0;
        char line[400];
        int at = snprintf(line, sizeof line, "IOKit busy %u:", (unsigned)busy);
        unsigned shown = 0;
        if (busy) {
            if (IORegistryIterator *it = IORegistryIterator::iterateOver(gIOServicePlane, kIORegistryIterateRecursively)) {
                while (OSObject *object = it->getNextObject()) {
                    IOService *service = OSDynamicCast(IOService, object);
                    if (!service || !service->getBusyState()) continue;
                    bool busyChild = false;
                    if (OSIterator *children = service->getChildIterator(gIOServicePlane)) {
                        while (OSObject *child = children->getNextObject()) {
                            IOService *c = OSDynamicCast(IOService, child);
                            if (c && c->getBusyState()) {busyChild = true; break;}
                        }
                        children->release();
                    }
                    if (busyChild) continue;
                    if (at < (int)sizeof line - 2)
                        at += snprintf(line + at, sizeof line - at, " %s(%s,%u,%c)", service->getName(), service->getMetaClass()->getClassName(),
                                       (unsigned)service->getBusyState(), (service->getState() & kIOServiceMatchedState) ? 'm' : '-');
                    if (++shown >= 8) break;
                }
                it->release();
            }
        }
        if (strcmp(line, last)) {
            IOLog("%s\n", line);
            strlcpy(last, line, sizeof last);
            snprintf(native_iokit_busy_text[0], sizeof native_iokit_busy_text[0], "%u s %.170s", round * 10, line);
            same = 0;
        } else if (busy && ++same == 2 && !threadsShown) {
            threadsShown = true;
            reportConfigThreads();
        }
        if (!busy && round > 3) break;
    }
    thread_terminate(current_thread());
}
}  // namespace

void native_legacy_display_late_probe(void) {
    {thread_t thread = nullptr; if (kernel_thread_start(busyReport, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);}
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
    // First: AppleImage4's start already waits for an IOAESAccelerator, holding its expert lock (SoftwareAesProbe.cpp).
    if (sheng_software_aes_probe) sheng_software_aes_probe();
#endif
    native_keystore_probe();
    sheng_cpufreq_probe();
    if (sheng_thermal_probe) sheng_thermal_probe();
    if (sheng_thermal_level_probe) sheng_thermal_level_probe();
    if (sheng_board_clock_probe) sheng_board_clock_probe();
    if (sheng_gpu_pool_probe) sheng_gpu_pool_probe();
    sheng_gpu_power_probe();
    if (sheng_video_probe) sheng_video_probe();
    native_touch_probe();
    sheng_wifi_probe();
    if (sheng_bluetooth_probe) sheng_bluetooth_probe();
    if (sheng_usb_probe) sheng_usb_probe();
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
    if (sheng_ethernet_probe) sheng_ethernet_probe();
#endif
    sheng_adsp_probe();
    if (sheng_dp_probe) sheng_dp_probe();
    sheng_battery_probe();
    sheng_audio_probe();
    sheng_buttons_probe();
    sheng_backlight_probe();
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
    if (sheng_devauth_probe) sheng_devauth_probe();
#endif
    if (sheng_keyboard_probe) sheng_keyboard_probe();
    if (sheng_sleep_probe) sheng_sleep_probe();
    if (sheng_fingerprint_probe) sheng_fingerprint_probe();
    if (sheng_dpu9_backend_probe) sheng_dpu9_backend_probe();
    sheng_dpu_probe();
    if (sheng_display_standby_probe) sheng_display_standby_probe();
    native_hid_input_probe();
    IOService *display=pendingLegacyDisplay;if(!display){native_legacy_display_checkpoint();return;}pendingLegacyDisplay=nullptr;
    native_legacy_surface_status=OSKextLoadKextWithIdentifier("com.apple.iokit.IOSurface");
    // The IOSurface root service: iOS and iPadOS name it IOCoreSurfaceRoot; macOS leaves it unnamed, so its name is its class,
    // IOSurfaceRoot. IONameMatch takes either.
    OSDictionary *matching=OSDictionary::withCapacity(1);
    {
        const OSObject *names[]={OSString::withCString("IOCoreSurfaceRoot"),OSString::withCString("IOSurfaceRoot")};
        OSArray *list=names[0] && names[1]?OSArray::withObjects(names,2):nullptr;
        if(!matching || !list || !matching->setObject(gIONameMatchKey,list))OSSafeReleaseNULL(matching);
        OSSafeReleaseNULL(list);
        for(const OSObject *name:names)if(name)name->release();
    }
    IOService *surface=matching?IOService::waitForMatchingService(matching,5000000000ULL):nullptr;
    native_legacy_surface_found=surface!=nullptr;OSSafeReleaseNULL(surface);OSSafeReleaseNULL(matching);
    PE_Video video={};
    if(!native_legacy_surface_status && native_legacy_surface_found && !PE_current_console(&video)
        && video.v_baseAddr && video.v_width && video.v_height && video.v_depth==32
        && !video.v_rotate && video.v_width<=16384 && video.v_height<=16384
        && video.v_rowBytes>=video.v_width*4 && video.v_rowBytes<=UINT64_MAX/video.v_height) {
        native_legacy_video_base=video.v_baseAddr;native_legacy_video_bytes=video.v_rowBytes*video.v_height;
        // A real firmware framebuffer resource, with addresses and extent
        // obtained from the actual GOP handoff. It has no invented compatible,
        // display list, panel timing, GPU/fence completion or vendor registers.
        // A plain service: an IOPlatformDevice expects the platform expert as its provider (compareName calls it), not the resources.
        native_legacy_stage=4;IOService *nub=new IOService;
        native_legacy_nub=(uintptr_t)nub;bool nubAttached=false,nubStarted=false,attached=false,started=false;
        IORegistryEntry *displayTreeParent=nullptr;bool dtAttached=false;
        IOService *parent=IOService::getResourceService();
        IODeviceMemory *memory=IODeviceMemory::withRange(video.v_baseAddr,video.v_rowBytes*video.v_height);
        OSArray *ranges=OSArray::withCapacity(1);
        if(nub && memory && ranges && parent && nub->init()) {
            ranges->setObject(memory);nub->setDeviceMemory(ranges);nub->setName("NativeGOPFramebuffer");
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
            // macOS: the panel's density (12.4 inch, 3048 x 2032: 294 dots per inch), which the framebuffer reports as its dot pitch
            // and turns into the display's physical size. Without one WindowServer saw a 0 x 0 inch panel and made the unscaled
            // 3048 x 2032 mode the default (macOS run40); with it the default is the 2x mode, 1524 x 1016 points.
            {
                const uint32_t dotsPerInch=294;
                if(OSData *pitch=OSData::withBytes(&dotsPerInch,sizeof(dotsPerInch))){nub->setProperty("dot-pitch",pitch);pitch->release();}
            }
#endif
            nubAttached=nub->attach(parent);if(nubAttached)nubStarted=nub->start(parent);
            if(nubStarted) {
                unsigned phase=0;PE_parse_boot_argn("offline-legacy-phase",&phase,sizeof(phase));
                if(phase==4) {
                    // This is the actually implemented GOP display subsystem,
                    // attached to its real firmware framebuffer memory resource.
                    // No Apple/vendor compatible or panel timing is supplied.
                    displayTreeParent=IORegistryEntry::fromPath("/arm-io",gIODTPlane);
                    const char type[]="display-subsystem";OSData *data=OSData::withBytes(type,sizeof(type));
                    if(displayTreeParent && data && nub->setProperty("device_type",data)) {
                        nub->setName("gop-display",gIODTPlane);dtAttached=nub->attachToParent(displayTreeParent,gIODTPlane);
                    }
                    OSSafeReleaseNULL(data);native_legacy_dt_attached=dtAttached;
                }
                if(phase==3) {
                    IOService *presenter=native_gop_presenter_create();bool presenterAttached=false;
                    if(presenter && presenter->init() && (presenterAttached=presenter->attach(nub)) && presenter->start(nub)) {
                        // Explicit own transport service only. The incomplete
                        // original framebuffer backend is never published.
                        activeGOPPresenter=presenter;activeGOPNub=nub;nub=nullptr;nubAttached=false;nubStarted=false;
                    } else {if(presenterAttached)presenter->detach(nub);OSSafeReleaseNULL(presenter);}
                } else {
                    SInt32 score=0;native_legacy_probe_match=(phase!=4 || dtAttached) && display->probe(nub,&score)==display;
                    if(native_legacy_probe_match)attached=display->attach(nub);
                    if(attached){native_legacy_stage=5;started=display->start(nub);native_legacy_start_result=started;}
                    if(started && phase==4) {
                        activeLegacyDisplay=display;activeGOPNub=nub;native_legacy_stage=10;
                        {
                            unsigned gpu=0;PE_parse_boot_argn("fb-gpu",&gpu,sizeof gpu);
                            if(gpu==1) {
                                IOService *handoff=native_gop_presenter_create();
                                // Not a child of the display subsystem's node: the original display code enumerates that node's children (int-075/077:
                                // SpringBoard found no display and crashed with the presenter attached there, registered or not).
                                IOService *home=IOService::getResourceService();
                                bool handoffAttached=false;
                                if(handoff && home)native_gop_presenter_set_source(handoff,nub);
                                if(handoff && home && handoff->init() && (handoffAttached=handoff->attach(home)) && handoff->start(home))gpuHandoffPresenter=handoff;
                                else {if(handoffAttached)handoff->detach(home);OSSafeReleaseNULL(handoff);}
                            }
                        }
                        babylonSnapshotDisplay();
                        babylonDisableSecondaryPanel();
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
                        {
                            // Register a 2nd independent NativeLegacyDisplay (isMainDisplay() == false) for the
                            // 1080x2520 outer OLED @ 0xb8fc9900; starts unplugged and hotplugs on demand.
                            IOService *outerNub = new IOService;
                            IOService *outerDisp = native_legacy_display_allocate();
                            if (outerNub && outerDisp && outerNub->init() && outerDisp->init()) {
                                outerDisp->setProperty("external", kOSBooleanTrue);
                                outerNub->setName("NativeOuterFramebuffer");
                                outerNub->setProperty("babylon-outer-display", kOSBooleanTrue);
                                const uint32_t outerDpi = 420u;
                                if (OSData *op = OSData::withBytes(&outerDpi, sizeof outerDpi)) {
                                    outerNub->setProperty("dot-pitch", op);
                                    op->release();
                                }
                                bool oNubAtt = outerNub->attach(parent);
                                bool oNubSt = oNubAtt && outerNub->start(parent);
                                bool oDtAtt = false;
                                if (oNubSt && displayTreeParent) {
                                    const char type[] = "display-subsystem";
                                    if (OSData *dt = OSData::withBytes(type, sizeof type)) {
                                        if (outerNub->setProperty("device_type", dt)) {
                                            outerNub->setName("gop-display-outer", gIODTPlane);
                                            oDtAtt = outerNub->attachToParent(displayTreeParent, gIODTPlane);
                                        }
                                        dt->release();
                                    }
                                }
                                SInt32 oScore = 0;
                                bool oAtt = oDtAtt && outerDisp->probe(outerNub, &oScore) == outerDisp && outerDisp->attach(outerNub);
                                bool oSt = oAtt && outerDisp->start(outerNub);
                                static const char f_out[] LDP_DC = "babylon outer-display: nub=%d dt=%d start=%d\n";
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
                                IOLog(f_out, oNubSt, oDtAtt, oSt);
#pragma clang diagnostic pop
                                if (!oSt) {
                                    if (oAtt) outerDisp->detach(outerNub);
                                    if (oDtAtt) outerNub->detachFromParent(displayTreeParent, gIODTPlane);
                                    if (oNubSt) outerNub->stop(parent);
                                    if (oNubAtt) outerNub->detach(parent);
                                    OSSafeReleaseNULL(outerDisp);
                                    OSSafeReleaseNULL(outerNub);
                                }
                            } else {
                                OSSafeReleaseNULL(outerDisp);
                                OSSafeReleaseNULL(outerNub);
                            }
                        }
#endif
                        babylonStartFoldMonitor();
                        finishUnitScalePolicy(true);
                        OSSafeReleaseNULL(displayTreeParent);
                        native_legacy_display_checkpoint();return;
                    }
                }
            }
        }
        native_legacy_stage=6;finishUnitScalePolicy(false);
        if(started)display->stop(nub);if(attached)display->detach(nub);
        if(dtAttached)nub->detachFromParent(displayTreeParent,gIODTPlane);
        if(nubStarted)nub->stop(parent);if(nubAttached)nub->detach(parent);
        OSSafeReleaseNULL(ranges);OSSafeReleaseNULL(memory);OSSafeReleaseNULL(nub);
        OSSafeReleaseNULL(displayTreeParent);
    }
    native_legacy_stage=7;display->release();native_legacy_released=1;native_legacy_stage=8;
    native_legacy_display_checkpoint();
}
// Pre-launchd display publication barrier: ensures IOMobileFramebufferLegacy finishes publishing
// before launchd starts WindowServer / backboardd (bounded wait, never blocks indefinitely).
extern "C" void sheng_wait_display_ready(uint32_t timeout_ms) {
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("offline-legacy-register", &enabled, sizeof(enabled)) || enabled != 1) return;
    if (!timeout_ms) timeout_ms = 3000u;
    for (uint32_t elapsed = 0; elapsed < timeout_ms; elapsed += 10u) {
        const uint32_t st = __atomic_load_n(&native_legacy_stage, __ATOMIC_ACQUIRE);
        if (st >= 8u) return;
        IOSleep(10);
    }
}
// DPU 9.0 UBWC 4.0 direct-scanout hooks (GopFramebuffer PR #19): disabled while babylon runs dpu-scanout=0.
bool native_dpu_ubwc_ready(void) { return false; }
uint32_t native_dpu_ubwc_hbb(void) { return 15u; }
void native_dpu_set_scanout_slot(unsigned, uint64_t) {}
bool native_dpu_retain_ubwc_companion(uint64_t, IOMemoryDescriptor **out_comp,
                                      uint32_t *, uint32_t *, uint32_t *, uint32_t *) {
    if (out_comp) *out_comp = nullptr;
    return false;
}
bool native_dpu_ubwc_companion_matches(uint64_t, const IOMemoryDescriptor *, bool cur_active) {
    return !cur_active;
}
}
