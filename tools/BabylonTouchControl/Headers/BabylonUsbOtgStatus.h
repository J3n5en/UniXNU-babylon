/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Pure C11/C++17 USB-C OTG status parser & reboot target allowlist validator
 * for Xiaomi MIX Fold 3 (babylon) RC6 BabylonTouchControl.
 */
#pragma once

#include <ctype.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum BabylonUsbOtgMode {
    kBabylonUsbOtgOff  = 0, /* Default: USB-C NIC / serial (DFP Mac host) */
    kBabylonUsbOtgUsb2 = 1, /* OTG USB 2.0 + 5V VBUS boost */
    kBabylonUsbOtgUsb3 = 2, /* Experimental USB 3.x + 5V VBUS boost */
} BabylonUsbOtgMode;

typedef struct BabylonUsbOtgState {
    int     available;           /* 1 if kern.unixnu_babylon_otg exists */
    int32_t mode;                /* 0, 1, or 2 */
    int     hostActive;          /* 1 if xHCI host + 5V VBUS active */
    int     peripheralConnected; /* 1 if at least one USB peripheral enumerated */
    int     dfpHostConnected;    /* 1 if Mac/PC DFP host connected (NIC/serial priority) */
    int32_t vbusMv;              /* Measured VBUS mV (-1 if unknown) */
    int32_t vbusMa;              /* Measured VBUS mA (-1 if unknown) */
    int32_t idleSec;             /* Seconds idle with no peripheral (-1 if unknown) */
    int32_t idleTimeoutSec;      /* Auto-off timeout in seconds (default 600) */
    int32_t faultCode;           /* 0 = healthy, non-zero = OVP/OCP/low-bat/thermal trip */
} BabylonUsbOtgState;

static inline int babylon_otg_mode_is_valid(int32_t mode) {
    return mode >= kBabylonUsbOtgOff && mode <= kBabylonUsbOtgUsb3;
}

static inline int babylon_reboot_target_is_valid(const char *target) {
    if (!target || target[0] == '\0') return 0;
    return strcmp(target, "hyperos") == 0 ||
           strcmp(target, "macos") == 0 ||
           strcmp(target, "fastboot") == 0;
}

static inline int babylon_otg_parse_kv_int(const char *s, const char *key, int32_t *outVal) {
    if (!s || !key || !outVal) return 0;
    const size_t klen = strlen(key);
    const char *p = s;
    while ((p = strstr(p, key)) != NULL) {
        /* Require start-of-string or delimiter before key so "idle_timeout=" does not match "timeout=" unintentionally */
        if (p != s) {
            const unsigned char prev = (unsigned char)p[-1];
            if (isalnum(prev) || prev == '_') {
                p += klen;
                continue;
            }
        }
        const char *valStart = p + klen;
        if (*valStart != '=' && *valStart != ':') {
            p += klen;
            continue;
        }
        valStart++;
        while (*valStart == ' ') valStart++;
        char *end = NULL;
        long v = strtol(valStart, &end, 10);
        if (end == valStart) return 0;
        *outVal = (int32_t)v;
        return 1;
    }
    return 0;
}

static inline void babylon_otg_state_init(BabylonUsbOtgState *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->vbusMv = -1;
    out->vbusMa = -1;
    out->idleSec = -1;
    out->idleTimeoutSec = 600;
}

/*
 * Parse kern.unixnu_babylon_otg (either plain integer "0"/"1"/"2" or structured
 * status string such as "mode=1 active=1 conn=1 vbus=5000 ma=120 idle=0 timeout=600 fault=0").
 */
static inline int babylon_otg_parse_status(const char *raw,
                                           int32_t intModeFallback,
                                           BabylonUsbOtgState *out) {
    if (!out) return 0;
    babylon_otg_state_init(out);

    int hasAny = 0;
    if (babylon_otg_mode_is_valid(intModeFallback)) {
        out->mode = intModeFallback;
        out->available = 1;
        hasAny = 1;
    }

    if (!raw || raw[0] == '\0') {
        if (hasAny) {
            out->hostActive = (out->mode > 0) ? 1 : 0;
        }
        return hasAny;
    }

    /* Check plain integer string ("0", "1", "2") */
    const char *p = raw;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    if (*p != '\0') {
        char *end = NULL;
        long plain = strtol(p, &end, 10);
        while (end && (*end == ' ' || *end == '\t' || *end == '\n' || *end == '\r')) end++;
        if (end && end != p && *end == '\0' && babylon_otg_mode_is_valid((int32_t)plain)) {
            out->available = 1;
            out->mode = (int32_t)plain;
            out->hostActive = (out->mode > 0) ? 1 : 0;
            return 1;
        }
    }

    int32_t v = 0;
    if (babylon_otg_parse_kv_int(raw, "mode", &v) ||
        babylon_otg_parse_kv_int(raw, "otg", &v) ||
        babylon_otg_parse_kv_int(raw, "usb_otg", &v)) {
        if (babylon_otg_mode_is_valid(v)) {
            out->mode = v;
            out->available = 1;
            hasAny = 1;
        }
    }

    if (babylon_otg_parse_kv_int(raw, "active", &v) ||
        babylon_otg_parse_kv_int(raw, "host", &v) ||
        babylon_otg_parse_kv_int(raw, "host_active", &v)) {
        out->hostActive = (v != 0) ? 1 : 0;
        out->available = 1;
        hasAny = 1;
    } else if (hasAny) {
        out->hostActive = (out->mode > 0) ? 1 : 0;
    }

    if (babylon_otg_parse_kv_int(raw, "conn", &v) ||
        babylon_otg_parse_kv_int(raw, "connected", &v) ||
        babylon_otg_parse_kv_int(raw, "devs", &v) ||
        babylon_otg_parse_kv_int(raw, "dev", &v)) {
        out->peripheralConnected = (v > 0) ? 1 : 0;
    }

    if (babylon_otg_parse_kv_int(raw, "dfp", &v) ||
        babylon_otg_parse_kv_int(raw, "mac_host", &v)) {
        out->dfpHostConnected = (v != 0) ? 1 : 0;
    }

    if (babylon_otg_parse_kv_int(raw, "vbus_mv", &v) ||
        babylon_otg_parse_kv_int(raw, "vbus", &v)) {
        if (v >= 0 && v <= 25000) out->vbusMv = v;
    }

    if (babylon_otg_parse_kv_int(raw, "vbus_ma", &v) ||
        babylon_otg_parse_kv_int(raw, "ma", &v)) {
        if (v >= 0 && v <= 5000) out->vbusMa = v;
    }

    if (babylon_otg_parse_kv_int(raw, "idle_s", &v) ||
        babylon_otg_parse_kv_int(raw, "idle", &v)) {
        if (v >= 0 && v <= 86400) out->idleSec = v;
    }

    if (babylon_otg_parse_kv_int(raw, "idle_timeout", &v) ||
        babylon_otg_parse_kv_int(raw, "timeout", &v)) {
        if (v >= 0 && v <= 86400) out->idleTimeoutSec = v;
    }

    if (babylon_otg_parse_kv_int(raw, "fault", &v) ||
        babylon_otg_parse_kv_int(raw, "err", &v)) {
        out->faultCode = v;
    }

    return hasAny;
}

#ifdef __cplusplus
}
#endif
