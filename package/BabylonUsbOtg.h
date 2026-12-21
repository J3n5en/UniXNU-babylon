/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Pure C11/C++17 USB-C OTG runtime state machine & safety interlock for
 * Xiaomi MIX Fold 3 (babylon, SM8550).
 *
 * Safety invariants:
 * - Cold-boot default is OFF (mode 0) so CDC-ACM / USB-C NIC (en1) / Mac DFP
 *   debugging always has priority with zero boot-time USB role mutations.
 * - Fail-closed interlock against Mac/PC DFP host, USB-PD / MiPPS fast-charge,
 *   VBUS OVP (> 6000 mV), VBUS OCP (> 1500 mA), and low battery (< 10%).
 * - Automatic 10-minute (600 s) idle auto-off when no peripheral enumerates.
 * - Output format matches tools/BabylonTouchControl/Headers/BabylonUsbOtgStatus.h.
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
    BABYLON_OTG_OFF  = 0,
    BABYLON_OTG_USB2 = 1,
    BABYLON_OTG_USB3 = 2,
};

enum {
    BABYLON_OTG_FAULT_NONE        = 0,
    BABYLON_OTG_FAULT_DFP_HOST    = 1, /* Mac/PC DFP host attached (en1/serial priority) */
    BABYLON_OTG_FAULT_PD_FASTCHG  = 2, /* USB-PD / MiPPS fast-charge interlock */
    BABYLON_OTG_FAULT_LOW_BATTERY = 3, /* Battery < 10% */
    BABYLON_OTG_FAULT_VBUS_OVP    = 4, /* VBUS > 6000 mV */
    BABYLON_OTG_FAULT_VBUS_OCP    = 5, /* VBUS > 1500 mA */
    BABYLON_OTG_FAULT_NOT_READY   = 6, /* DWC3 controller not ready */
};

enum {
    BABYLON_OTG_DEFAULT_TIMEOUT_S = 600,
    BABYLON_OTG_MIN_TIMEOUT_S     = 30,
    BABYLON_OTG_MAX_TIMEOUT_S     = 3600,
    BABYLON_OTG_MIN_BATTERY_PCT   = 10,
    BABYLON_OTG_OVP_MV            = 6000,
    BABYLON_OTG_OCP_MA            = 1500,
};

typedef struct BabylonUsbOtgSample {
    int     usb_ready;
    int     peripheral_connected;
    int     dfp_host_connected;
    int     fast_charge_active; /* external USB-PD / MiPPS / AC charging active */
    int32_t vbus_mv;            /* -1 if unknown */
    int32_t vbus_ma;            /* -1 if unknown */
    int32_t battery_pct;        /* -1 if unknown */
} BabylonUsbOtgSample;

typedef struct BabylonUsbOtgCtrl {
    int32_t mode;
    int32_t host_active;
    int32_t peripheral_connected;
    int32_t dfp_host_connected;
    int32_t vbus_mv;
    int32_t vbus_ma;
    int32_t idle_sec;
    int32_t idle_timeout_sec;
    int32_t fault_code;
} BabylonUsbOtgCtrl;

static inline void babylon_otg_ctrl_init(BabylonUsbOtgCtrl *c) {
    if (!c) return;
    memset(c, 0, sizeof(*c));
    c->mode = BABYLON_OTG_OFF;
    c->vbus_mv = -1;
    c->vbus_ma = -1;
    c->idle_timeout_sec = BABYLON_OTG_DEFAULT_TIMEOUT_S;
}

static inline int32_t babylon_otg_check_safety(const BabylonUsbOtgSample *s) {
    if (!s || !s->usb_ready) return BABYLON_OTG_FAULT_NOT_READY;
    if (s->dfp_host_connected) return BABYLON_OTG_FAULT_DFP_HOST;
    if (s->vbus_mv > BABYLON_OTG_OVP_MV) return BABYLON_OTG_FAULT_VBUS_OVP;
    if (s->fast_charge_active) return BABYLON_OTG_FAULT_PD_FASTCHG;
    if (s->vbus_ma > BABYLON_OTG_OCP_MA) return BABYLON_OTG_FAULT_VBUS_OCP;
    if (s->battery_pct >= 0 && s->battery_pct < BABYLON_OTG_MIN_BATTERY_PCT) {
        return BABYLON_OTG_FAULT_LOW_BATTERY;
    }
    return BABYLON_OTG_FAULT_NONE;
}

/*
 * Request a mode transition (0=Off, 1=USB2+5V, 2=USB3+5V).
 * Returns 0 on success, negative error code on refusal (mode stays OFF, fault_code set).
 */
static inline int babylon_otg_ctrl_request_mode(BabylonUsbOtgCtrl *c,
                                                int32_t req_mode,
                                                const BabylonUsbOtgSample *s) {
    if (!c || req_mode < BABYLON_OTG_OFF || req_mode > BABYLON_OTG_USB3) return -22; /* EINVAL */
    if (s) {
        c->peripheral_connected = s->peripheral_connected ? 1 : 0;
        c->dfp_host_connected = s->dfp_host_connected ? 1 : 0;
        c->vbus_mv = s->vbus_mv;
        c->vbus_ma = s->vbus_ma;
    }
    if (req_mode == BABYLON_OTG_OFF) {
        c->mode = BABYLON_OTG_OFF;
        c->host_active = 0;
        c->idle_sec = 0;
        c->fault_code = BABYLON_OTG_FAULT_NONE;
        return 0;
    }
    const int32_t fault = babylon_otg_check_safety(s);
    if (fault != BABYLON_OTG_FAULT_NONE) {
        c->mode = BABYLON_OTG_OFF;
        c->host_active = 0;
        c->idle_sec = 0;
        c->fault_code = fault;
        return (fault == BABYLON_OTG_FAULT_NOT_READY) ? -19 : -16; /* ENODEV / EBUSY */
    }
    c->mode = req_mode;
    c->host_active = 1;
    c->idle_sec = 0;
    c->fault_code = BABYLON_OTG_FAULT_NONE;
    return 0;
}

/*
 * Periodic 1-second watchdog tick.
 * Returns 1 if OTG transitioned OFF (due to safety trip or idle auto-off), 0 otherwise.
 */
static inline int babylon_otg_ctrl_tick(BabylonUsbOtgCtrl *c,
                                        const BabylonUsbOtgSample *s,
                                        int32_t dt_sec) {
    if (!c) return 0;
    if (s) {
        c->peripheral_connected = s->peripheral_connected ? 1 : 0;
        c->dfp_host_connected = s->dfp_host_connected ? 1 : 0;
        c->vbus_mv = s->vbus_mv;
        c->vbus_ma = s->vbus_ma;
    }
    if (c->mode == BABYLON_OTG_OFF) {
        c->host_active = 0;
        c->idle_sec = 0;
        return 0;
    }
    const int32_t fault = babylon_otg_check_safety(s);
    if (fault != BABYLON_OTG_FAULT_NONE) {
        c->mode = BABYLON_OTG_OFF;
        c->host_active = 0;
        c->idle_sec = 0;
        c->fault_code = fault;
        return 1;
    }
    c->host_active = 1;
    if (c->peripheral_connected) {
        c->idle_sec = 0;
        return 0;
    }
    if (dt_sec > 0) {
        if (c->idle_sec < 0) c->idle_sec = 0;
        if (c->idle_sec <= 1000000 - dt_sec) c->idle_sec += dt_sec;
    }
    if (c->idle_timeout_sec > 0 && c->idle_sec >= c->idle_timeout_sec) {
        c->mode = BABYLON_OTG_OFF;
        c->host_active = 0;
        c->fault_code = BABYLON_OTG_FAULT_NONE;
        return 1;
    }
    return 0;
}

static inline int babylon_otg_parse_dec(const char *p, int32_t *out) {
    if (!p || !out) return 0;
    while (*p == ' ' || *p == '\t') p++;
    if (*p < '0' || *p > '9') return 0;
    int64_t acc = 0;
    while (*p >= '0' && *p <= '9') {
        acc = acc * 10 + (*p - '0');
        if (acc > 1000000) return 0;
        p++;
    }
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p != '\0') return 0;
    *out = (int32_t)acc;
    return 1;
}

/*
 * Parse a write payload to kern.unixnu_babylon_otg.
 * Accepts "0"/"1"/"2", "off"/"usb2"/"usb3", "mode=N", or "timeout=N".
 * Sets *out_mode (>=0 if present, -1 otherwise) and *out_timeout_s (>0 if present, -1 otherwise).
 * Returns 1 if valid, 0 if invalid.
 */
static inline int babylon_otg_ctrl_parse_write(const char *buf,
                                               int32_t *out_mode,
                                               int32_t *out_timeout_s) {
    if (!buf || !out_mode || !out_timeout_s) return 0;
    *out_mode = -1;
    *out_timeout_s = -1;
    while (*buf == ' ' || *buf == '\t') buf++;
    size_t len = strlen(buf);
    while (len > 0 && (buf[len - 1] == ' ' || buf[len - 1] == '\t' ||
                       buf[len - 1] == '\r' || buf[len - 1] == '\n')) {
        len--;
    }
    if (len == 0 || len >= 32) return 0;
    char tmp[32];
    memcpy(tmp, buf, len);
    tmp[len] = '\0';

    int32_t v = 0;
    if (babylon_otg_parse_dec(tmp, &v)) {
        if (v < BABYLON_OTG_OFF || v > BABYLON_OTG_USB3) return 0;
        *out_mode = v;
        return 1;
    }
    if (strcmp(tmp, "off") == 0) { *out_mode = BABYLON_OTG_OFF; return 1; }
    if (strcmp(tmp, "usb2") == 0) { *out_mode = BABYLON_OTG_USB2; return 1; }
    if (strcmp(tmp, "usb3") == 0) { *out_mode = BABYLON_OTG_USB3; return 1; }
    if (strncmp(tmp, "mode=", 5) == 0 && babylon_otg_parse_dec(tmp + 5, &v)) {
        if (v < BABYLON_OTG_OFF || v > BABYLON_OTG_USB3) return 0;
        *out_mode = v;
        return 1;
    }
    if (strncmp(tmp, "timeout=", 8) == 0 && babylon_otg_parse_dec(tmp + 8, &v)) {
        if (v < BABYLON_OTG_MIN_TIMEOUT_S || v > BABYLON_OTG_MAX_TIMEOUT_S) return 0;
        *out_timeout_s = v;
        return 1;
    }
    return 0;
}

static inline size_t babylon_otg_ctrl_format(const BabylonUsbOtgCtrl *c,
                                             char *out,
                                             size_t cap) {
    if (!c || !out || cap == 0) return 0;
    static const char kFmt[]
#if defined(__APPLE__) && defined(KERNEL)
        __attribute__((section("__DATA_CONST,__const")))
#endif
        = "mode=%d active=%d conn=%d dfp=%d vbus=%d ma=%d idle=%d timeout=%d fault=%d";
    int n = snprintf(out, cap, kFmt,
                     (int)c->mode, (int)c->host_active, (int)c->peripheral_connected,
                     (int)c->dfp_host_connected, (int)c->vbus_mv, (int)c->vbus_ma,
                     (int)c->idle_sec, (int)c->idle_timeout_sec, (int)c->fault_code);
    if (n < 0) { out[0] = '\0'; return 0; }
    return ((size_t)n >= cap) ? (cap - 1) : (size_t)n;
}

#ifdef __cplusplus
}
#endif
