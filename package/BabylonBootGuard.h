/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Pure C11/C++17 dual-boot target (SDAM 0x7148/0x7149) & fail-closed
 * PMK8550 SDAM Boot Guard (0x71b8..0x71bb) state machine for
 * Xiaomi MIX Fold 3 (babylon, SM8550).
 *
 * Register layout (pmk8550@0:sdam@7100, PPID 0x071, EE 0):
 *   0x48      : ABL reboot reason (bits 7:1; 2<<1 = 0x04 fastboot, 0x00 normal)
 *   0x49      : Dual-boot selector flag (matches firmware/selector/bootflag.h):
 *               0x00 baseline, 0xA0|bits active:
 *               0x01 = ONCE_ANDROID (HyperOS one-shot, next boot stays macOS)
 *               0x02 = ONCE_MACOS
 *               0x04 = DEFAULT_ANDROID
 *   0xb8..0xbb: Boot Guard 4-byte record (disjoint from BoardClock 0xbc..0xbf):
 *               [0] magic = 0x47 ('G')
 *               [1] state = 0 (disarmed), 1 (armed), 2 (tripped)
 *               [2] fail_count (0..15)
 *               [3] checksum = (b0 ^ b1 ^ b2 ^ 0x5A)
 *
 * Fail-closed rule: if 0x49 or 0xb8..0xbb holds non-zero bytes that do NOT
 * match our magic/checksum, NEVER overwrite them.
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
    BABYLON_SDAM_REBOOT_CELL     = 0x48u,
    BABYLON_SDAM_BOOTFLAG_CELL   = 0x49u,
    BABYLON_SDAM_BOOTGUARD_BASE  = 0xb8u, /* 4 bytes: 0xb8..0xbb */
    BABYLON_SDAM_BOOTGUARD_LEN   = 4u,

    BABYLON_BF_MAGIC_MASK        = 0xF0u,
    BABYLON_BF_MAGIC_VAL         = 0xA0u,
    BABYLON_BF_ONCE_ANDROID      = 0x01u,
    BABYLON_BF_ONCE_MACOS        = 0x02u,
    BABYLON_BF_DEFAULT_ANDROID   = 0x04u,
    BABYLON_BF_VALID_BITS        = 0x07u,

    BABYLON_BG_MAGIC             = 0x47u,
    BABYLON_BG_CSUM_XOR          = 0x5Au,
    BABYLON_BG_STATE_DISARMED    = 0u,
    BABYLON_BG_STATE_ARMED       = 1u,
    BABYLON_BG_STATE_TRIPPED     = 2u,
    BABYLON_BG_MAX_FAILS         = 15u,
    BABYLON_BG_FALLBACK_FAILS    = 2u,

    BABYLON_BG_TIMEOUT_S         = 120u,
    BABYLON_BG_TICK_S            = 2u,
    BABYLON_BG_STABLE_TICKS      = 3u, /* 3 x 2s = 6s with transfer_calls >= 2 */
    BABYLON_BG_MIN_TRANSFERS     = 2u,
};

enum {
    BABYLON_REBOOT_INVALID  = 0,
    BABYLON_REBOOT_HYPEROS  = 1,
    BABYLON_REBOOT_MACOS    = 2,
    BABYLON_REBOOT_FASTBOOT = 3,
};

enum {
    BABYLON_BG_OK          = 0,
    BABYLON_BG_ERR_INVALID = 1,
    BABYLON_BG_ERR_FOREIGN = 2,
    BABYLON_BG_ERR_IO      = 3,
    BABYLON_BG_ERR_VERIFY  = 4,
};

typedef struct BabylonBootGuardRecord {
    uint8_t valid;      /* 1 if magic+checksum valid (or virgin initialized) */
    uint8_t virgin;     /* 1 if raw bytes were all 0x00 */
    uint8_t foreign;    /* 1 if non-zero foreign bytes detected (DO NOT WRITE!) */
    uint8_t state;      /* 0=disarmed, 1=armed, 2=tripped */
    uint8_t fail_count; /* 0..15 */
} BabylonBootGuardRecord;

typedef struct BabylonBootGuardWatchdog {
    uint32_t elapsed_s;
    uint32_t stable_ticks;
    uint8_t  disarmed;
    uint8_t  tripped;
} BabylonBootGuardWatchdog;

static inline int babylon_reboot_parse_target(const char *s) {
    if (!s) return BABYLON_REBOOT_INVALID;
    while (*s == ' ' || *s == '\t') s++;
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' ||
                       s[len - 1] == '\r' || s[len - 1] == '\n')) {
        len--;
    }
    if (len == 7 && memcmp(s, "hyperos", 7) == 0) return BABYLON_REBOOT_HYPEROS;
    if (len == 5 && memcmp(s, "macos", 5) == 0) return BABYLON_REBOOT_MACOS;
    if (len == 8 && memcmp(s, "fastboot", 8) == 0) return BABYLON_REBOOT_FASTBOOT;
    return BABYLON_REBOOT_INVALID;
}

/*
 * Validate existing SDAM 0x49 byte (0x00 or 0xA0..0xA7) and compute next value
 * for a one-shot target without altering DEFAULT_ANDROID (bit 2).
 * Returns BABYLON_BG_OK or BABYLON_BG_ERR_FOREIGN.
 */
static inline int babylon_bootflag_next(uint8_t before, int target, uint8_t *out_next) {
    if (!out_next) return BABYLON_BG_ERR_INVALID;
    const int is_clean = (before == 0x00u);
    const int is_ours = ((before & BABYLON_BF_MAGIC_MASK) == BABYLON_BF_MAGIC_VAL) &&
                        ((before & (uint8_t)~(BABYLON_BF_MAGIC_MASK | BABYLON_BF_VALID_BITS)) == 0u);
    if (!is_clean && !is_ours) return BABYLON_BG_ERR_FOREIGN;
    const uint8_t keep_default = is_ours ? (uint8_t)(before & BABYLON_BF_DEFAULT_ANDROID) : 0u;
    if (target == BABYLON_REBOOT_HYPEROS) {
        *out_next = (uint8_t)(BABYLON_BF_MAGIC_VAL | keep_default | BABYLON_BF_ONCE_ANDROID);
        return BABYLON_BG_OK;
    }
    if (target == BABYLON_REBOOT_MACOS) {
        *out_next = (uint8_t)(BABYLON_BF_MAGIC_VAL | keep_default | BABYLON_BF_ONCE_MACOS);
        return BABYLON_BG_OK;
    }
    return BABYLON_BG_ERR_INVALID;
}

/* Clear ABL reboot-reason bits 7:1 while preserving bit 0. */
static inline uint8_t babylon_reboot_cell_clear(uint8_t before) {
    return (uint8_t)(before & 0x01u);
}

static inline uint8_t babylon_bg_checksum(uint8_t magic, uint8_t state, uint8_t fails) {
    return (uint8_t)(magic ^ state ^ fails ^ BABYLON_BG_CSUM_XOR);
}

static inline void babylon_bg_decode(const uint8_t raw[4], BabylonBootGuardRecord *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!raw) return;
    if (raw[0] == 0u && raw[1] == 0u && raw[2] == 0u && raw[3] == 0u) {
        out->valid = 1u;
        out->virgin = 1u;
        out->state = BABYLON_BG_STATE_DISARMED;
        out->fail_count = 0u;
        return;
    }
    const uint8_t expected = babylon_bg_checksum(raw[0], raw[1], raw[2]);
    if (raw[0] == BABYLON_BG_MAGIC &&
        raw[1] <= BABYLON_BG_STATE_TRIPPED &&
        raw[2] <= BABYLON_BG_MAX_FAILS &&
        raw[3] == expected) {
        out->valid = 1u;
        out->state = raw[1];
        out->fail_count = raw[2];
        return;
    }
    out->foreign = 1u;
}

static inline void babylon_bg_encode(uint8_t state, uint8_t fail_count, uint8_t out[4]) {
    if (!out) return;
    if (state > BABYLON_BG_STATE_TRIPPED) state = BABYLON_BG_STATE_TRIPPED;
    if (fail_count > BABYLON_BG_MAX_FAILS) fail_count = BABYLON_BG_MAX_FAILS;
    out[0] = BABYLON_BG_MAGIC;
    out[1] = state;
    out[2] = fail_count;
    out[3] = babylon_bg_checksum(out[0], out[1], out[2]);
}

/*
 * Compute the armed record at boot start.
 * If the previous boot left state == ARMED or TRIPPED, increments fail_count (clamped to 15).
 * Returns BABYLON_BG_ERR_FOREIGN if existing raw bytes are foreign (caller must not write).
 */
static inline int babylon_bg_arm_record(const uint8_t raw[4], uint8_t out[4], BabylonBootGuardRecord *decoded) {
    BabylonBootGuardRecord rec;
    babylon_bg_decode(raw, &rec);
    if (decoded) *decoded = rec;
    if (rec.foreign) return BABYLON_BG_ERR_FOREIGN;
    uint8_t next_fails = rec.fail_count;
    if (rec.state == BABYLON_BG_STATE_ARMED || rec.state == BABYLON_BG_STATE_TRIPPED) {
        if (next_fails < BABYLON_BG_MAX_FAILS) next_fails++;
    }
    babylon_bg_encode(BABYLON_BG_STATE_ARMED, next_fails, out);
    if (decoded) {
        decoded->state = BABYLON_BG_STATE_ARMED;
        decoded->fail_count = next_fails;
    }
    return BABYLON_BG_OK;
}

static inline void babylon_bg_watchdog_init(BabylonBootGuardWatchdog *w) {
    if (!w) return;
    memset(w, 0, sizeof(*w));
}

/*
 * Advance watchdog by dt_s seconds with current native_legacy_transfer_calls.
 * Returns:
 *   0 = still armed / monitoring
 *   1 = newly disarmed (WindowServer stable for 6s with >= 2 transfers)
 *   2 = tripped (120s elapsed without WindowServer stabilizing)
 */
static inline int babylon_bg_watchdog_step(BabylonBootGuardWatchdog *w,
                                           uint32_t dt_s,
                                           uint32_t transfer_calls) {
    if (!w || w->disarmed || w->tripped) return 0;
    w->elapsed_s += dt_s;
    if (transfer_calls >= BABYLON_BG_MIN_TRANSFERS) {
        w->stable_ticks++;
        if (w->stable_ticks >= BABYLON_BG_STABLE_TICKS) {
            w->disarmed = 1u;
            return 1;
        }
    } else {
        w->stable_ticks = 0u;
    }
    if (w->elapsed_s >= BABYLON_BG_TIMEOUT_S) {
        w->tripped = 1u;
        return 2;
    }
    return 0;
}

#ifdef __cplusplus
}
#endif
