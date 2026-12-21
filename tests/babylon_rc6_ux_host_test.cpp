/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Gate C Host ASan+UBSan Unit Test for RC6 BabylonTouchControl UX helpers:
 *   - BabylonUsbOtgStatus.h: kern.unixnu_babylon_otg status parsing (plain int,
 *     structured key-value, bounds clamping, fault/DFP/idle countdown)
 *   - Reboot target strict allowlist ("hyperos" / "macos" / "fastboot")
 */
#include <cassert>
#include <cstdint>
#include <cstdio>

#include "../tools/BabylonTouchControl/Headers/BabylonUsbOtgStatus.h"
#include "../tools/BabylonTouchControl/Headers/Opd2515TouchGesture.h"

static void testOtgPlainAndUnavailable() {
    BabylonUsbOtgState st;

    /* Unavailable kernel sysctl */
    assert(babylon_otg_parse_status(nullptr, -1, &st) == 0);
    assert(st.available == 0 && st.mode == 0 && st.hostActive == 0);

    /* Plain integer fallback (cold boot OFF = 0) */
    assert(babylon_otg_parse_status(nullptr, 0, &st) == 1);
    assert(st.available == 1 && st.mode == 0 && st.hostActive == 0 && st.idleTimeoutSec == 600);

    /* Plain string "1" and "2" */
    assert(babylon_otg_parse_status("1\n", -1, &st) == 1);
    assert(st.available == 1 && st.mode == 1 && st.hostActive == 1);

    assert(babylon_otg_parse_status("  2  ", -1, &st) == 1);
    assert(st.available == 1 && st.mode == 2 && st.hostActive == 1);

    /* Out-of-range integer rejected */
    assert(babylon_otg_parse_status("9", -1, &st) == 0);
    assert(st.available == 0);
    assert(babylon_otg_mode_is_valid(-1) == 0);
    assert(babylon_otg_mode_is_valid(3) == 0);
    assert(babylon_otg_mode_is_valid(0) == 1 && babylon_otg_mode_is_valid(2) == 1);

    printf("  [PASS] OTG plain integer & unavailable parsing\n");
}

static void testOtgStructuredKvAndBounds() {
    BabylonUsbOtgState st;

    /* Connected USB 2.0 peripheral with live VBUS & 0 idle */
    const char *s1 = "mode=1 active=1 conn=1 dfp=0 vbus_mv=5040 vbus_ma=185 idle_s=0 idle_timeout=600 fault=0";
    assert(babylon_otg_parse_status(s1, -1, &st) == 1);
    assert(st.available == 1 && st.mode == 1 && st.hostActive == 1);
    assert(st.peripheralConnected == 1 && st.dfpHostConnected == 0);
    assert(st.vbusMv == 5040 && st.vbusMa == 185);
    assert(st.idleSec == 0 && st.idleTimeoutSec == 600 && st.faultCode == 0);

    /* Experimental USB 3.x waiting idle countdown with alternate short keys */
    const char *s2 = "otg=2 host=1 devs=0 vbus=4980 ma=20 idle=145 timeout=600 err=0";
    assert(babylon_otg_parse_status(s2, -1, &st) == 1);
    assert(st.available == 1 && st.mode == 2 && st.hostActive == 1 && st.peripheralConnected == 0);
    assert(st.vbusMv == 4980 && st.vbusMa == 20 && st.idleSec == 145 && st.idleTimeoutSec == 600);

    /* Fault tripped + DFP host priority + out-of-range VBUS rejected cleanly */
    const char *s3 = "mode=0 active=0 dfp=1 vbus_mv=999999 vbus_ma=-5 idle_s=999999 fault=3";
    assert(babylon_otg_parse_status(s3, -1, &st) == 1);
    assert(st.mode == 0 && st.hostActive == 0 && st.dfpHostConnected == 1 && st.faultCode == 3);
    assert(st.vbusMv == -1 && st.vbusMa == -1 && st.idleSec == -1);

    /* Ensure "idle_timeout=300" does not collide with "timeout=" key check */
    const char *s4 = "mode=1 idle_timeout=300 idle=45";
    assert(babylon_otg_parse_status(s4, -1, &st) == 1);
    assert(st.idleTimeoutSec == 300 && st.idleSec == 45);

    printf("  [PASS] OTG structured KV parsing, key boundary safety & bounds clamping\n");
}

static void testRebootTargetAllowlist() {
    assert(babylon_reboot_target_is_valid("hyperos") == 1);
    assert(babylon_reboot_target_is_valid("macos") == 1);
    assert(babylon_reboot_target_is_valid("fastboot") == 1);

    /* Strict rejection of invalid / injection / empty targets */
    assert(babylon_reboot_target_is_valid(nullptr) == 0);
    assert(babylon_reboot_target_is_valid("") == 0);
    assert(babylon_reboot_target_is_valid("android") == 0);
    assert(babylon_reboot_target_is_valid("hyperos;rm -rf /") == 0);
    assert(babylon_reboot_target_is_valid("HyperOS") == 0);
    assert(babylon_reboot_target_is_valid("hyperos ") == 0);

    printf("  [PASS] Reboot target strict allowlist validation\n");
}

static void testTrackpadAntiJitterAndHoverDrift() {
    opd2515_touch::TouchGestureEngine g;
    opd2515_touch::initGestureEngine(g);
    g.prevCx = 500;
    g.prevCy = 500;

    /* 1. Let anchor settle for 12 still frames (~100 ms -> radius expands to 5.0 px) */
    int32_t rx = 0, ry = 0;
    for (int i = 0; i < 12; ++i) {
        rx = ry = 0;
        opd2515_touch::stepTrackpadPointerMove(g, 500, 500, rx, ry);
        assert(rx == 0 && ry == 0);
    }

    /* 2. Inject +-3px hover tremor around (500, 500) -> ZERO pointer jitter */
    int32_t totalJitter = 0;
    for (int i = 0; i < 30; ++i) {
        const int32_t dx = (i % 4 == 0) ? 3 : ((i % 4 == 2) ? -3 : 0);
        const int32_t dy = (i % 4 == 1) ? 3 : ((i % 4 == 3) ? -3 : 0);
        rx = ry = 0;
        opd2515_touch::stepTrackpadPointerMove(g, 500 + dx, 500 + dy, rx, ry);
        totalJitter += (rx < 0 ? -rx : rx) + (ry < 0 ? -ry : ry);
    }
    assert(totalJitter == 0);

    /* 3. Deliberate >= 10 px move bypasses hysteresis immediately */
    rx = ry = 0;
    opd2515_touch::stepTrackpadPointerMove(g, 514, 500, rx, ry);
    assert(rx >= 10 && ry == 0);

    printf("  [PASS] Virtual trackpad sliding-anchor anti-jitter (0 hover drift + crisp >=10px start)\n");
}

int main() {
    printf("=== BabylonTouchControl RC6 UX Host Unit Test (ASan+UBSan) ===\n");
    testOtgPlainAndUnavailable();
    testOtgStructuredKvAndBounds();
    testRebootTargetAllowlist();
    testTrackpadAntiJitterAndHoverDrift();
    printf("ALL BABYLON RC6 UX TESTS PASSED (4/4)\n");
    return 0;
}
