// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C Mac host ASan+UBSan unit test for SM8550 DWC3 OTG Host + PM8550B eUSB2 Repeater fixes (QcomEusb2Phy.h):
//   - SNPS eUSB2 PHY PLL_CPBIAS_CNTRL fix ({0x58, 0xfe, 0x02})
//   - MIX Fold 3 DTS-exact PM8550B Device vs Host 7-register tuning tables (0x50..0x57)
//   - SM8550 19.2 MHz DWC3 Host global registers (GCTL, GUCTL, GFLADJ, GUCTL1)
//   - hostStats() peripheral filter (excludes Virtual UVC cameras 0x2717:0x8550..0x855f & failed UsbEnumerationState stubs)
#include "../drivers/QcomDwc3/QcomEusb2Phy.h"

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace {

void testEusb2PhyAndRepeaterTables() {
    // 1. Verify PLL_CPBIAS_CNTRL fix in kQcomEusb2Init ({0x58, 0xfe, 0x02})
    bool foundCpbias = false;
    for (const auto &w : kQcomEusb2Init) {
        if (w.offset == 0x58u) {
            assert(w.mask == 0xfeu && w.value == 0x02u);
            foundCpbias = true;
        }
    }
    assert(foundCpbias);

    // 2. Verify MIX Fold 3 DTS-exact PM8550B Device vs Host 7-register tuning tables (live_os3_fdt.dts:14387-14388)
    constexpr size_t kDevN = sizeof(kQcomRepeaterTuneDevice) / sizeof(kQcomRepeaterTuneDevice[0]);
    constexpr size_t kHostN = sizeof(kQcomRepeaterTuneHost) / sizeof(kQcomRepeaterTuneHost[0]);
    static_assert(kDevN == 7u && kHostN == 7u, "MIX Fold 3 PM8550B tuning tables have 7 entries");

    const uint8_t expOff[7] = {0x50u, 0x51u, 0x52u, 0x53u, 0x54u, 0x55u, 0x57u};
    const uint8_t expDev[7] = {0x00u, 0x0cu, 0x03u, 0x06u, 0x02u, 0x03u, 0x05u};
    const uint8_t expHst[7] = {0x00u, 0x0cu, 0x03u, 0x06u, 0x02u, 0x03u, 0x03u};
    for (size_t i = 0; i < 7u; ++i) {
        assert(kQcomRepeaterTuneDevice[i].offset == expOff[i]);
        assert(kQcomRepeaterTuneDevice[i].value == expDev[i]);
        assert(kQcomRepeaterTuneHost[i].offset == expOff[i]);
        assert(kQcomRepeaterTuneHost[i].value == expHst[i]);
    }
}

void testDwc3Host19p2MhzGlobals() {
    // 1. GCTL: PRTCAP=1 (HOST), DSBLCLKGTNG=1 (bit 0), CORESOFTRESET=0 (bit 11), preserves PWRDNSCALE
    const uint32_t gctl = qcomDwc3HostGctl((0x2u << 12) | (1u << 11) | (0x100u << 19));
    assert(((gctl >> 12) & 3u) == 1u);
    assert((gctl & 1u) == 1u);
    assert((gctl & (1u << 11)) == 0u);
    assert(((gctl >> 19) & 0x1fffu) == 0x100u);

    // 2. GUCTL: REFCLKPER[31:22] = 52 ns (19.2 MHz), USBHSTINAUTORETRYEN(14) = 1, preserves other bits
    const uint32_t guctl = qcomDwc3HostGuctl((40u << 22) | 0x15u);
    assert(((guctl >> 22) & 0x3ffu) == 52u);
    assert((guctl & (1u << 14)) != 0u);
    assert((guctl & 0x15u) == 0x15u);

    // 3. GFLADJ: 19.2 MHz exact Linux dwc3_ref_clk_period values:
    //    30MHZ=0x20, SDBND_SEL=1 (bit 7), REFCLK_FLADJ=200 (bits 21:8), REFCLK_LPM_SEL=1 (bit 23),
    //    240MHZDECR=12 (bits 30:24), PLS1=1 (bit 31)
    const uint32_t gfladj = qcomDwc3HostGfladj(0u);
    assert((gfladj & 0x3fu) == 0x20u);
    assert((gfladj & (1u << 7)) != 0u);
    assert(((gfladj >> 8) & 0x3fffu) == 200u);
    assert((gfladj & (1u << 23)) != 0u);
    assert(((gfladj >> 24) & 0x7fu) == 12u);
    assert((gfladj & (1u << 31)) != 0u);
    assert(kDwc3GdbgLspOff == 0x174u);

    // 4. GUCTL1: PARKMODE_DISABLE_HS(16) | PARKMODE_DISABLE_SS(17) | RESUME_OPMODE_HS_HOST(10),
    //    and explicitly clears Device-only DEV_FORCE_20_CLK_FOR_30_CLK(26) in Host mode.
    const uint32_t guctl1 = qcomDwc3HostGuctl1(1u << 26);
    assert((guctl1 & (1u << 10)) != 0u);
    assert((guctl1 & (1u << 16)) != 0u);
    assert((guctl1 & (1u << 17)) != 0u);
    assert((guctl1 & (1u << 26)) == 0u);

    // 5. GUSB2PHYCFG: clears SUSPHY(6) | ENBLSLPM(8) | U2_FREECLK_EXISTS(30) while preserving PHYIF / USBTRDTIM
    const uint32_t phy2In = (1u << 30) | (9u << 10) | (1u << 8) | (1u << 6) | (1u << 3);
    const uint32_t phy2 = qcomDwc3HostGusb2PhyCfg(phy2In);
    assert((phy2 & ((1u << 6) | (1u << 8) | (1u << 30))) == 0u);
    assert(((phy2 >> 10) & 0xfu) == 9u);
    assert((phy2 & (1u << 3)) != 0u);
}

void testHostStatsPeripheralFilter() {
    // Exclude all 3 RC7 Virtual UVC cameras (VID 0x2717 PID 0x8550..0x8552), regardless of parent check
    assert(!qcomDwc3HostDeviceCountsAsPeripheral(true, false, false, 0x2717u, 0x8550u));
    assert(!qcomDwc3HostDeviceCountsAsPeripheral(true, false, false, 0x2717u, 0x8551u));
    assert(!qcomDwc3HostDeviceCountsAsPeripheral(true, false, false, 0x2717u, 0x8552u));
    assert(!qcomDwc3HostDeviceCountsAsPeripheral(true, false, true,  0x2717u, 0x8550u));

    // Exclude failed !registered enumeration stubs (UsbEnumerationState present, e.g. state=1)
    assert(!qcomDwc3HostDeviceCountsAsPeripheral(true, true, true, 0x046du, 0xc31cu));

    // Exclude inactive or non-xHCI-descendant devices
    assert(!qcomDwc3HostDeviceCountsAsPeripheral(false, false, true, 0x046du, 0xc31cu));
    assert(!qcomDwc3HostDeviceCountsAsPeripheral(true, false, false, 0x046du, 0xc31cu));

    // Accept real enumerated external USB peripherals under QcomDwc3Xhci (e.g. USB keyboard / hub / Xiaomi phone)
    assert(qcomDwc3HostDeviceCountsAsPeripheral(true, false, true, 0x046du, 0xc31cu));
    assert(qcomDwc3HostDeviceCountsAsPeripheral(true, false, true, 0x05acu, 0x024fu));
    assert(qcomDwc3HostDeviceCountsAsPeripheral(true, false, true, 0x2717u, 0xff48u)); // real Xiaomi USB device != 0x855x
}

} // namespace

int main() {
    testEusb2PhyAndRepeaterTables();
    testDwc3Host19p2MhzGlobals();
    testHostStatsPeripheralFilter();
    std::printf("babylon_dwc3_otg_host_test: ALL 3 suites PASS\n");
    return 0;
}
