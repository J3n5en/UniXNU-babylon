/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Pure C11/C++17 OLED DSI0/DSI1 ULPS low-power sleep FSM & 3-second lockscreen
 * transition grace window for Xiaomi MIX Fold 3 (babylon, SM8550).
 *
 * Hardware map (SM8550 DSI 6G v2.7.0, ShengDisplayStandby.h / dsi_ctrl_hw_cmn.c):
 *   DSI0 (inner OLED): 0x0ae94000   DSI1 (outer OLED): 0x0ae96000
 *   Raw MMIO offsets (dsi.xml + DSI_6G_REG_SHIFT=4):
 *     DSI_LANE_STATUS = +0x0a8 (bits 4:0 STOPSTATE, bits 12:8 active-LOW ULPS status)
 *     DSI_LANE_CTRL   = +0x0ac (bits 4:0 ULPS_REQUEST, bits 12:8 ULPS_EXIT)
 *
 * Safety invariants:
 * - Clamshell active-panel guard: NEVER allow ULPS on the active outer panel
 *   (DSI1) while folded-awake (active_display == 1), nor on DSI0 while unfolded-awake
 *   (active_display == 0), nor on either panel in dual/mirror mode (active_display >= 2).
 * - 3000 ms lockscreen transition grace window: after power-button screen-off,
 *   defer ULPS and aggressive sleep pacing for 3000 ms (unless in PM system sleep)
 *   so loginwindow finishes painting the lock screen without pre-lock desktop flash.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#if !defined(KERNEL) && !defined(XNU_KERNEL_PRIVATE)
#include <stdio.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

enum {
    BABYLON_PANEL_INNER_DSI0 = 0,
    BABYLON_PANEL_OUTER_DSI1 = 1,
    BABYLON_PANEL_COUNT      = 2,
};

enum {
    BABYLON_DISP_INNER = 0,
    BABYLON_DISP_OUTER = 1,
    BABYLON_DISP_BOTH  = 2,
};

enum {
    BABYLON_ULPS_STATE_AWAKE    = 0,
    BABYLON_ULPS_STATE_DISP_OFF = 1,
    BABYLON_ULPS_STATE_ULPS     = 2,
};

enum {
    BABYLON_DSI_LANE_STATUS_RAW_OFF = 0x0a8u, /* SHENG_DSI_XML_LANE_STATUS (0xa4) + 4 */
    BABYLON_DSI_LANE_CTRL_RAW_OFF   = 0x0acu, /* SHENG_DSI_XML_LANE_CTRL   (0xa8) + 4 */
    BABYLON_DSI_ULPS_5LANES         = 0x1fu,  /* 4 data lanes + 1 clock lane */
    BABYLON_DSI_ULPS_REQ_MASK       = 0x0000001fu,
    BABYLON_DSI_ULPS_EXIT_MASK      = 0x00001f00u,
    BABYLON_DSI_ULPS_STAT_MASK      = 0x00001f00u, /* active-LOW: 0 = in ULPS */
    BABYLON_DSI_STOPSTATE_MASK      = 0x0000001fu,
    BABYLON_LOCKSCREEN_GRACE_MS     = 3000u,
};

static inline int babylon_dsi_lanes_in_ulps(uint32_t lane_status) {
    return (lane_status & BABYLON_DSI_ULPS_STAT_MASK) == 0u ? 1 : 0;
}

static inline int babylon_dsi_lanes_exited_ulps(uint32_t lane_status) {
    return (lane_status & BABYLON_DSI_ULPS_STAT_MASK) == BABYLON_DSI_ULPS_STAT_MASK ? 1 : 0;
}

static inline uint32_t babylon_dsi_lane_ctrl_enter(uint32_t cur) {
    return (cur & ~BABYLON_DSI_ULPS_EXIT_MASK) | BABYLON_DSI_ULPS_REQ_MASK;
}

static inline uint32_t babylon_dsi_lane_ctrl_exit(uint32_t cur) {
    return (cur & ~BABYLON_DSI_ULPS_REQ_MASK) | BABYLON_DSI_ULPS_EXIT_MASK;
}

static inline uint32_t babylon_dsi_lane_ctrl_clear(uint32_t cur) {
    return cur & ~(BABYLON_DSI_ULPS_REQ_MASK | BABYLON_DSI_ULPS_EXIT_MASK);
}

/*
 * 3-second lockscreen transition grace window.
 * Returns 1 when sleep pacing / ULPS entry is permitted, 0 during the grace window.
 */
static inline int babylon_lockscreen_grace_elapsed(uint64_t panel_off_since_ms,
                                                   uint64_t now_ms,
                                                   int system_sleeping) {
    if (system_sleeping) return 1;
    if (panel_off_since_ms == 0u || now_ms < panel_off_since_ms) return 0;
    return (now_ms - panel_off_since_ms) >= (uint64_t)BABYLON_LOCKSCREEN_GRACE_MS ? 1 : 0;
}

/*
 * Clamshell-safe panel ULPS permission predicate.
 * Strictly guarantees an active panel (especially outer DSI1 in folded Clamshell
 * mode) NEVER enters ULPS while the system is awake.
 */
static inline int babylon_ulps_panel_may_sleep(int panel_id,
                                               uint32_t active_display,
                                               int system_panel_off,
                                               int grace_elapsed) {
    if (panel_id != BABYLON_PANEL_INNER_DSI0 && panel_id != BABYLON_PANEL_OUTER_DSI1) return 0;
    if (system_panel_off) {
        return grace_elapsed ? 1 : 0;
    }
    if (active_display == BABYLON_DISP_INNER) {
        return (panel_id == BABYLON_PANEL_OUTER_DSI1) ? 1 : 0;
    }
    if (active_display == BABYLON_DISP_OUTER) {
        /* Clamshell folded outer-panel mode: outer DSI1 is ACTIVE -> NEVER sleep! */
        return (panel_id == BABYLON_PANEL_INNER_DSI0) ? 1 : 0;
    }
    /* Dual / mirror mode (active_display >= 2): both panels active */
    return 0;
}

typedef struct BabylonOledUlpsFsm {
    uint8_t  enabled;
    uint8_t  panel_state[BABYLON_PANEL_COUNT];
    uint64_t panel_off_since_ms;
    uint32_t enters[BABYLON_PANEL_COUNT];
    uint32_t exits[BABYLON_PANEL_COUNT];
    uint32_t failures[BABYLON_PANEL_COUNT];
    uint32_t clamshell_guards;
    uint32_t grace_deferrals;
} BabylonOledUlpsFsm;

typedef enum BabylonUlpsAction {
    BABYLON_ULPS_ACT_NONE  = 0,
    BABYLON_ULPS_ACT_ENTER = 1,
    BABYLON_ULPS_ACT_EXIT  = 2,
} BabylonUlpsAction;

static inline void babylon_ulps_fsm_init(BabylonOledUlpsFsm *f, uint8_t enabled) {
    if (!f) return;
    memset(f, 0, sizeof(*f));
    f->enabled = enabled ? 1u : 0u;
    f->panel_state[0] = BABYLON_ULPS_STATE_AWAKE;
    f->panel_state[1] = BABYLON_ULPS_STATE_AWAKE;
}

static inline void babylon_ulps_fsm_observe_panel_off(BabylonOledUlpsFsm *f,
                                                      int system_panel_off,
                                                      uint64_t now_ms) {
    if (!f) return;
    if (system_panel_off) {
        if (f->panel_off_since_ms == 0u) f->panel_off_since_ms = now_ms ? now_ms : 1u;
    } else {
        f->panel_off_since_ms = 0u;
    }
}

/*
 * Plan the next ULPS transition for `panel_id` given current clamshell mode,
 * system panel_off flag, timestamp, and PM sleep state.
 */
static inline BabylonUlpsAction babylon_ulps_fsm_plan(BabylonOledUlpsFsm *f,
                                                      int panel_id,
                                                      uint32_t active_display,
                                                      int system_panel_off,
                                                      uint64_t now_ms,
                                                      int system_sleeping) {
    if (!f || (panel_id != 0 && panel_id != 1)) return BABYLON_ULPS_ACT_NONE;
    babylon_ulps_fsm_observe_panel_off(f, system_panel_off, now_ms);
    const int grace_ok = babylon_lockscreen_grace_elapsed(f->panel_off_since_ms, now_ms, system_sleeping);
    const int may_sleep = babylon_ulps_panel_may_sleep(panel_id, active_display, system_panel_off, grace_ok);
    const uint8_t cur = f->panel_state[panel_id];

    if (!f->enabled) {
        return (cur != BABYLON_ULPS_STATE_AWAKE) ? BABYLON_ULPS_ACT_EXIT : BABYLON_ULPS_ACT_NONE;
    }
    if (may_sleep) {
        // Only enter from AWAKE; DISP_OFF means 0x28/0x10 already ran (ULPS lane failed) -> never retry-storm every 200ms.
        return (cur == BABYLON_ULPS_STATE_AWAKE) ? BABYLON_ULPS_ACT_ENTER : BABYLON_ULPS_ACT_NONE;
    }
    if (system_panel_off && !grace_ok && cur == BABYLON_ULPS_STATE_AWAKE) {
        f->grace_deferrals++;
    }
    if (!system_panel_off && active_display == BABYLON_DISP_OUTER && panel_id == BABYLON_PANEL_OUTER_DSI1) {
        if (cur != BABYLON_ULPS_STATE_AWAKE) {
            f->clamshell_guards++;
            return BABYLON_ULPS_ACT_EXIT;
        }
    }
    // Always run full EXIT (ULPS exit -> 0x11 -> 0x29 -> DBV) for BOTH ULPS and DISP_OFF states!
    return (cur != BABYLON_ULPS_STATE_AWAKE) ? BABYLON_ULPS_ACT_EXIT : BABYLON_ULPS_ACT_NONE;
}

static inline void babylon_ulps_fsm_record(BabylonOledUlpsFsm *f,
                                           int panel_id,
                                           BabylonUlpsAction act,
                                           int ok) {
    if (!f || (panel_id != 0 && panel_id != 1)) return;
    if (act == BABYLON_ULPS_ACT_ENTER) {
        if (ok) {
            f->panel_state[panel_id] = BABYLON_ULPS_STATE_ULPS;
            f->enters[panel_id]++;
        } else {
            f->panel_state[panel_id] = BABYLON_ULPS_STATE_DISP_OFF;
            f->failures[panel_id]++;
        }
    } else if (act == BABYLON_ULPS_ACT_EXIT) {
        if (ok) {
            f->panel_state[panel_id] = BABYLON_ULPS_STATE_AWAKE;
            f->exits[panel_id]++;
        } else {
            f->failures[panel_id]++;
        }
    }
}

static inline size_t babylon_ulps_fsm_format(const BabylonOledUlpsFsm *f,
                                             char *out,
                                             size_t cap) {
    if (!f || !out || cap == 0) return 0;
    static const char kFmt[]
#if defined(__APPLE__) && defined(KERNEL)
        __attribute__((section("__DATA_CONST,__const")))
#endif
        = "enabled=%u grace_ms=%u dsi0=%u dsi1=%u enters=%u/%u exits=%u/%u fails=%u/%u clamshell_guards=%u";
    const int n = snprintf(out, cap, kFmt,
                           (unsigned)f->enabled, (unsigned)BABYLON_LOCKSCREEN_GRACE_MS,
                           (unsigned)f->panel_state[0], (unsigned)f->panel_state[1],
                           (unsigned)f->enters[0], (unsigned)f->enters[1],
                           (unsigned)f->exits[0], (unsigned)f->exits[1],
                           (unsigned)f->failures[0], (unsigned)f->failures[1],
                           (unsigned)f->clamshell_guards);
    if (n < 0) { out[0] = '\0'; return 0; }
    return ((size_t)n >= cap) ? (cap - 1) : (size_t)n;
}

#ifdef __cplusplus
}
#endif
