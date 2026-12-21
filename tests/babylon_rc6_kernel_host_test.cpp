/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Host ASan/UBSan test suite for RC6 Wave B1 kernel state machines:
 *   1. BabylonUsbOtg.h (USB-C OTG interlock, 10-min idle auto-off, status round-trip)
 *   2. BabylonBootGuard.h (SDAM 0x7148/0x7149 reboot flag & 0x71b8..0x71bb Boot Guard)
 *   3. BabylonOledUlps.h (DSI0/DSI1 ULPS, Clamshell outer-panel guard, 3s lockscreen grace)
 *   4. QcomIris VtWire.h (BplistView pure-integer IEEE754 & DataRateLimits parser)
 *   5. ShengHidInput TouchGestureCore.h (de3989f 1-Euro alpha_d=0.25 & Q8 sliding-anchor)
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../package/BabylonUsbOtg.h"
#include "../tools/BabylonTouchControl/Headers/BabylonUsbOtgStatus.h"
#include "../package/BabylonBootGuard.h"
#include "../package/BabylonOledUlps.h"
#include "../drivers/QcomIris/kernel/VtWire.h"
#include "../drivers/ShengHidInput/TouchGestureCore.h"

static void test_usb_otg() {
    BabylonUsbOtgCtrl c;
    babylon_otg_ctrl_init(&c);
    assert(c.mode == BABYLON_OTG_OFF);
    assert(c.host_active == 0);
    assert(c.idle_timeout_sec == 600);

    // Format <-> BabylonUsbOtgStatus.h parser round-trip
    char status[160];
    size_t n = babylon_otg_ctrl_format(&c, status, sizeof(status));
    assert(n > 0);
    BabylonUsbOtgState parsed;
    assert(babylon_otg_parse_status(status, -1, &parsed) == 1);
    assert(parsed.available == 1);
    assert(parsed.mode == 0);
    assert(parsed.hostActive == 0);
    assert(parsed.idleTimeoutSec == 600);
    assert(parsed.faultCode == 0);

    // Safety refusals
    BabylonUsbOtgSample s = {};
    s.usb_ready = 0;
    assert(babylon_otg_ctrl_request_mode(&c, BABYLON_OTG_USB2, &s) == -19);
    assert(c.mode == BABYLON_OTG_OFF && c.fault_code == BABYLON_OTG_FAULT_NOT_READY);

    s.usb_ready = 1;
    s.dfp_host_connected = 1;
    s.battery_pct = 80;
    assert(babylon_otg_ctrl_request_mode(&c, BABYLON_OTG_USB2, &s) == -16);
    assert(c.mode == BABYLON_OTG_OFF && c.fault_code == BABYLON_OTG_FAULT_DFP_HOST);

    s.dfp_host_connected = 0;
    s.fast_charge_active = 1;
    assert(babylon_otg_ctrl_request_mode(&c, BABYLON_OTG_USB2, &s) == -16);
    assert(c.mode == BABYLON_OTG_OFF && c.fault_code == BABYLON_OTG_FAULT_PD_FASTCHG);

    s.fast_charge_active = 0;
    s.vbus_mv = 9000;
    assert(babylon_otg_ctrl_request_mode(&c, BABYLON_OTG_USB2, &s) == -16);
    assert(c.mode == BABYLON_OTG_OFF && c.fault_code == BABYLON_OTG_FAULT_VBUS_OVP);

    s.vbus_mv = 5000;
    s.vbus_ma = 1800;
    assert(babylon_otg_ctrl_request_mode(&c, BABYLON_OTG_USB2, &s) == -16);
    assert(c.mode == BABYLON_OTG_OFF && c.fault_code == BABYLON_OTG_FAULT_VBUS_OCP);

    s.vbus_ma = 250;
    s.battery_pct = 9;
    assert(babylon_otg_ctrl_request_mode(&c, BABYLON_OTG_USB2, &s) == -16);
    assert(c.mode == BABYLON_OTG_OFF && c.fault_code == BABYLON_OTG_FAULT_LOW_BATTERY);

    // Safe activation (USB2 + USB3)
    s.battery_pct = 55;
    assert(babylon_otg_ctrl_request_mode(&c, BABYLON_OTG_USB2, &s) == 0);
    assert(c.mode == BABYLON_OTG_USB2 && c.host_active == 1 && c.fault_code == 0);

    // Idle auto-off timer resets when peripheral connected, trips at 600s when idle
    assert(babylon_otg_ctrl_tick(&c, &s, 300) == 0);
    assert(c.idle_sec == 300 && c.mode == BABYLON_OTG_USB2);
    s.peripheral_connected = 1;
    assert(babylon_otg_ctrl_tick(&c, &s, 10) == 0);
    assert(c.idle_sec == 0 && c.peripheral_connected == 1);
    s.peripheral_connected = 0;
    assert(babylon_otg_ctrl_tick(&c, &s, 599) == 0);
    assert(c.mode == BABYLON_OTG_USB2);
    assert(babylon_otg_ctrl_tick(&c, &s, 1) == 1);
    assert(c.mode == BABYLON_OTG_OFF && c.host_active == 0 && c.fault_code == 0);

    // Active mid-session trip on DFP Mac plug-in
    assert(babylon_otg_ctrl_request_mode(&c, BABYLON_OTG_USB3, &s) == 0);
    assert(c.mode == BABYLON_OTG_USB3);
    s.dfp_host_connected = 1;
    assert(babylon_otg_ctrl_tick(&c, &s, 1) == 1);
    assert(c.mode == BABYLON_OTG_OFF && c.fault_code == BABYLON_OTG_FAULT_DFP_HOST);

    // Round-trip formatted active status
    s.dfp_host_connected = 0;
    s.peripheral_connected = 1;
    assert(babylon_otg_ctrl_request_mode(&c, BABYLON_OTG_USB2, &s) == 0);
    babylon_otg_ctrl_format(&c, status, sizeof(status));
    assert(babylon_otg_parse_status(status, -1, &parsed) == 1);
    assert(parsed.mode == 1 && parsed.hostActive == 1 && parsed.peripheralConnected == 1);
    assert(parsed.vbusMv == 5000 && parsed.vbusMa == 250);

    // Write parser
    int32_t m = -1, t = -1;
    assert(babylon_otg_ctrl_parse_write("0", &m, &t) == 1 && m == 0 && t == -1);
    assert(babylon_otg_ctrl_parse_write("1\n", &m, &t) == 1 && m == 1);
    assert(babylon_otg_ctrl_parse_write("usb3", &m, &t) == 1 && m == 2);
    assert(babylon_otg_ctrl_parse_write("timeout=300", &m, &t) == 1 && m == -1 && t == 300);
    assert(babylon_otg_ctrl_parse_write("3", &m, &t) == 0);
    assert(babylon_otg_ctrl_parse_write("timeout=5", &m, &t) == 0);
    printf("  [PASS] test_usb_otg\n");
}

static void test_boot_guard_and_reboot() {
    // Allowlist check
    assert(babylon_reboot_parse_target("hyperos") == BABYLON_REBOOT_HYPEROS);
    assert(babylon_reboot_parse_target("  macos\n") == BABYLON_REBOOT_MACOS);
    assert(babylon_reboot_parse_target("fastboot") == BABYLON_REBOOT_FASTBOOT);
    assert(babylon_reboot_parse_target("recovery") == BABYLON_REBOOT_INVALID);
    assert(babylon_reboot_parse_target("") == BABYLON_REBOOT_INVALID);
    assert(babylon_reboot_parse_target(NULL) == BABYLON_REBOOT_INVALID);

    // SDAM 0x49 dual-boot flag matching firmware/selector/bootflag.h (0xA1 = ONCE_ANDROID, 0xA2 = ONCE_MACOS)
    uint8_t next = 0;
    assert(babylon_bootflag_next(0x00u, BABYLON_REBOOT_HYPEROS, &next) == BABYLON_BG_OK && next == 0xA1u);
    assert(babylon_bootflag_next(0x00u, BABYLON_REBOOT_MACOS, &next) == BABYLON_BG_OK && next == 0xA2u);
    assert(babylon_bootflag_next(0xA4u, BABYLON_REBOOT_HYPEROS, &next) == BABYLON_BG_OK && next == 0xA5u);
    // Fail-closed on foreign bytes
    assert(babylon_bootflag_next(0x55u, BABYLON_REBOOT_HYPEROS, &next) == BABYLON_BG_ERR_FOREIGN);
    assert(babylon_bootflag_next(0xA8u, BABYLON_REBOOT_HYPEROS, &next) == BABYLON_BG_ERR_FOREIGN);
    assert(babylon_bootflag_next(0xFFu, BABYLON_REBOOT_MACOS, &next) == BABYLON_BG_ERR_FOREIGN);

    // SDAM 0x48 reboot cell clear preserves bit 0
    assert(babylon_reboot_cell_clear(0x04u) == 0x00u);
    assert(babylon_reboot_cell_clear(0x05u) == 0x01u);

    // PMK8550 SDAM 0xb8..0xbb Boot Guard record
    const uint8_t virgin[4] = {0, 0, 0, 0};
    uint8_t armed[4] = {0};
    BabylonBootGuardRecord rec;
    assert(babylon_bg_arm_record(virgin, armed, &rec) == BABYLON_BG_OK);
    assert(rec.valid == 1 && rec.virgin == 1 && rec.foreign == 0);
    assert(armed[0] == BABYLON_BG_MAGIC && armed[1] == BABYLON_BG_STATE_ARMED && armed[2] == 0u);

    // Second boot from still-armed state increments fail_count -> 1
    uint8_t armed2[4] = {0};
    assert(babylon_bg_arm_record(armed, armed2, &rec) == BABYLON_BG_OK);
    assert(rec.fail_count == 1u && armed2[2] == 1u);

    // Foreign bytes MUST be rejected fail-closed
    const uint8_t foreign1[4] = {0xDE, 0xAD, 0xBE, 0xEF};
    assert(babylon_bg_arm_record(foreign1, armed2, &rec) == BABYLON_BG_ERR_FOREIGN);
    assert(rec.foreign == 1 && rec.valid == 0);

    // Corrupted checksum MUST be rejected fail-closed
    uint8_t badcsum[4] = {armed[0], armed[1], armed[2], (uint8_t)(armed[3] ^ 1u)};
    assert(babylon_bg_arm_record(badcsum, armed2, &rec) == BABYLON_BG_ERR_FOREIGN);
    assert(rec.foreign == 1);

    // Watchdog auto-disarm after 3 consecutive 2s ticks (6s) with >= 2 transfers
    BabylonBootGuardWatchdog w;
    babylon_bg_watchdog_init(&w);
    assert(babylon_bg_watchdog_step(&w, 2, 0) == 0);
    assert(babylon_bg_watchdog_step(&w, 2, 1) == 0);
    assert(babylon_bg_watchdog_step(&w, 2, 2) == 0);
    assert(babylon_bg_watchdog_step(&w, 2, 3) == 0);
    assert(babylon_bg_watchdog_step(&w, 2, 4) == 1);
    assert(w.disarmed == 1 && w.tripped == 0);

    // Watchdog 120s timeout trip when WindowServer never presents
    babylon_bg_watchdog_init(&w);
    int res = 0;
    for (int i = 0; i < 60; ++i) {
        res = babylon_bg_watchdog_step(&w, 2, 0);
        if (i < 59) assert(res == 0);
    }
    assert(res == 2 && w.tripped == 1 && w.disarmed == 0);
    printf("  [PASS] test_boot_guard_and_reboot\n");
}

static void test_oled_ulps_and_grace() {
    // DSI lane ctrl/status helpers
    assert(babylon_dsi_lanes_in_ulps(0x00000000u) == 1);
    assert(babylon_dsi_lanes_in_ulps(0x00000100u) == 0);
    assert(babylon_dsi_lanes_exited_ulps(0x00001f1fu) == 1);
    assert(babylon_dsi_lane_ctrl_enter(0x001f0000u) == 0x001f001fu);
    assert(babylon_dsi_lane_ctrl_exit(0x001f001fu) == 0x001f1f00u);
    assert(babylon_dsi_lane_ctrl_clear(0x001f1f1fu) == 0x001f0000u);

    BabylonOledUlpsFsm f;
    babylon_ulps_fsm_init(&f, 1u);

    // Awake unfolded (mode 0): DSI0 MUST NOT sleep, inactive DSI1 may enter ULPS
    assert(babylon_ulps_fsm_plan(&f, 0, BABYLON_DISP_INNER, 0, 1000, 0) == BABYLON_ULPS_ACT_NONE);
    assert(babylon_ulps_fsm_plan(&f, 1, BABYLON_DISP_INNER, 0, 1000, 0) == BABYLON_ULPS_ACT_ENTER);
    babylon_ulps_fsm_record(&f, 1, BABYLON_ULPS_ACT_ENTER, 1);
    assert(f.panel_state[1] == BABYLON_ULPS_STATE_ULPS);

    // Clamshell fold to outer panel (mode 1, awake): outer DSI1 MUST immediately EXIT ULPS!
    assert(babylon_ulps_fsm_plan(&f, 1, BABYLON_DISP_OUTER, 0, 2000, 0) == BABYLON_ULPS_ACT_EXIT);
    assert(f.clamshell_guards == 1u);
    babylon_ulps_fsm_record(&f, 1, BABYLON_ULPS_ACT_EXIT, 1);
    assert(f.panel_state[1] == BABYLON_ULPS_STATE_AWAKE);
    // And outer DSI1 MUST NEVER re-enter ULPS while folded-awake
    assert(babylon_ulps_fsm_plan(&f, 1, BABYLON_DISP_OUTER, 0, 5000, 0) == BABYLON_ULPS_ACT_NONE);
    // Meanwhile inactive inner DSI0 may enter ULPS
    assert(babylon_ulps_fsm_plan(&f, 0, BABYLON_DISP_OUTER, 0, 5000, 0) == BABYLON_ULPS_ACT_ENTER);
    babylon_ulps_fsm_record(&f, 0, BABYLON_ULPS_ACT_ENTER, 1);

    // Screen-off 3-second lockscreen grace window
    assert(babylon_ulps_fsm_plan(&f, 1, BABYLON_DISP_OUTER, 1, 10000, 0) == BABYLON_ULPS_ACT_NONE);
    assert(babylon_ulps_fsm_plan(&f, 1, BABYLON_DISP_OUTER, 1, 12999, 0) == BABYLON_ULPS_ACT_NONE);
    assert(f.grace_deferrals >= 2u);
    assert(babylon_ulps_fsm_plan(&f, 1, BABYLON_DISP_OUTER, 1, 13000, 0) == BABYLON_ULPS_ACT_ENTER);
    babylon_ulps_fsm_record(&f, 1, BABYLON_ULPS_ACT_ENTER, 1);
    assert(f.panel_state[1] == BABYLON_ULPS_STATE_ULPS);

    // Quick wake -> immediate ULPS exit on active outer panel
    assert(babylon_ulps_fsm_plan(&f, 1, BABYLON_DISP_OUTER, 0, 13200, 0) == BABYLON_ULPS_ACT_EXIT);
    babylon_ulps_fsm_record(&f, 1, BABYLON_ULPS_ACT_EXIT, 1);

    // PM system sleep bypasses grace window immediately
    assert(babylon_lockscreen_grace_elapsed(20000, 20050, 1) == 1);
    assert(babylon_ulps_fsm_plan(&f, 1, BABYLON_DISP_OUTER, 1, 20050, 1) == BABYLON_ULPS_ACT_ENTER);

    // DISP_OFF failure path (#410 MUST-FIX #2):
    // If Enter sent 0x28+0x10 but ULPS lane timed out (ok=0 -> DISP_OFF):
    //   1) subsequent plan() while still sleeping MUST return ACT_NONE (no 200ms retry storm);
    //   2) waking / switching to that panel MUST return ACT_EXIT (sends 0x11 -> 0x29 -> DBV) and restore AWAKE!
    babylon_ulps_fsm_record(&f, 1, BABYLON_ULPS_ACT_ENTER, 0);
    assert(f.panel_state[1] == BABYLON_ULPS_STATE_DISP_OFF);
    assert(babylon_ulps_fsm_plan(&f, 1, BABYLON_DISP_OUTER, 1, 25000, 1) == BABYLON_ULPS_ACT_NONE);
    assert(babylon_ulps_fsm_plan(&f, 1, BABYLON_DISP_OUTER, 0, 25200, 0) == BABYLON_ULPS_ACT_EXIT);
    babylon_ulps_fsm_record(&f, 1, BABYLON_ULPS_ACT_EXIT, 1);
    assert(f.panel_state[1] == BABYLON_ULPS_STATE_AWAKE);

    // Disabling ULPS while in DISP_OFF also forces ACT_EXIT so panel never stays dark
    assert(babylon_ulps_fsm_plan(&f, 1, BABYLON_DISP_INNER, 0, 26000, 0) == BABYLON_ULPS_ACT_ENTER);
    babylon_ulps_fsm_record(&f, 1, BABYLON_ULPS_ACT_ENTER, 0);
    assert(f.panel_state[1] == BABYLON_ULPS_STATE_DISP_OFF);
    f.enabled = 0u;
    assert(babylon_ulps_fsm_plan(&f, 1, BABYLON_DISP_INNER, 0, 26200, 0) == BABYLON_ULPS_ACT_EXIT);
    babylon_ulps_fsm_record(&f, 1, BABYLON_ULPS_ACT_EXIT, 1);
    assert(f.panel_state[1] == BABYLON_ULPS_STATE_AWAKE);
    printf("  [PASS] test_oled_ulps_and_grace\n");
}

static void test_vtwire_bplist_and_trackpad() {
    // IEEE754 pure-integer conversions in VtWire.h
    int64_t out = 0;
    // 2.5 in IEEE754 float64 = 0x4004000000000000
    assert(vtwire::BplistView::ieee64ToScaledInt(0x4004000000000000ULL, 1000, out) && out == 2500);
    // 30.0 in IEEE754 float32 = 0x41f00000
    assert(vtwire::BplistView::ieee32ToScaledInt(0x41f00000u, 1, out) && out == 30);
    // NaN / Inf rejected
    assert(!vtwire::BplistView::ieee64ToScaledInt(0x7ff8000000000000ULL, 1, out));
    assert(!vtwire::BplistView::ieee32ToScaledInt(0x7f800000u, 1, out));

    // Round-trip a Plist dictionary through BplistView
    vtwire::Plist p;
    const int k1 = p.string("AverageBitRate");
    const int v1 = p.integer(12000000);
    const int k2 = p.string("RealTime");
    const int v2 = p.boolean(true);
    const int k3 = p.string("DataRateLimits");
    const int arrItems[2] = {p.integer(1500000), p.integer(1)};
    const int v3 = p.array(arrItems, 2);
    const int keys[3] = {k1, k2, k3};
    const int vals[3] = {v1, v2, v3};
    const int root = p.dict(keys, vals, 3);
    uint8_t buf[512];
    const uint32_t len = p.write(root, buf, sizeof(buf));
    assert(len > 40);

    vtwire::BplistView bp;
    assert(bp.init(buf, len));
    int64_t gotBps = 0, gotBytes = 0, gotMs = 0;
    bool gotRt = false;
    assert(bp.forEachDict(bp.top, [&](const char *k, uint64_t vref) {
        if (!strcmp(k, "AverageBitRate")) assert(bp.readInt64(vref, gotBps));
        else if (!strcmp(k, "RealTime")) assert(bp.readBool(vref, gotRt));
        else if (!strcmp(k, "DataRateLimits")) assert(bp.readRateLimitPair(vref, gotBytes, gotMs));
    }));
    assert(gotBps == 12000000 && gotRt && gotBytes == 1500000 && gotMs == 1000);

    // Malformed / truncated bplist rejected safely
    vtwire::BplistView bad;
    assert(!bad.init(buf, 20));

    // Trackpad anti-jitter (de3989f): One-Euro alpha_d=0.25 + Q8 sliding anchor
    babylon_touch::TouchOneEuroSlot slot;
    babylon_touch::resetOneEuroSlot(slot);
    int32_t ox = 0, oy = 0;
    babylon_touch::filterOneEuroStep(slot, 500, 500, 2160, 1916, 2u, ox, oy);
    assert(ox == 500 && oy == 500);
    // 1 px single-frame noise spike should be damped heavily (minAlpha=72/256 ~ 0.28)
    babylon_touch::filterOneEuroStep(slot, 501, 500, 2160, 1916, 2u, ox, oy);
    assert(ox == 500 && oy == 500);

    babylon_touch::TouchGestureEngine g;
    babylon_touch::initGestureEngine(g, 2160, 1916);
    g.prevCx = 1000;
    g.prevCy = 1000;
    int32_t rx = 0, ry = 0;
    // 2 px hover micro-jitter must stay completely stationary
    babylon_touch::stepTrackpadPointerMove(g, 1002, 1001, rx, ry);
    assert(rx == 0 && ry == 0);
    // Deliberate 15 px move bypasses hysteresis immediately
    babylon_touch::stepTrackpadPointerMove(g, 1015, 1000, rx, ry);
    assert(rx > 0);
    printf("  [PASS] test_vtwire_bplist_and_trackpad\n");
}

int main() {
    test_usb_otg();
    test_boot_guard_and_reboot();
    test_oled_ulps_and_grace();
    test_vtwire_bplist_and_trackpad();
    printf("ALL RC6 KERNEL HOST TESTS PASSED (4/4)\n");
    return 0;
}
