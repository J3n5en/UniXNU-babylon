// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi MIX Fold 3 (babylon) Dual-Screen Switcher:
//   - Atomic kCGConfigureForSession display reconfiguration (NEVER writes displays.plist!)
//   - Respects SkyLight WS::Displays::configuration_engine::config_via_client_api rules:
//       1) CGSConfigureDisplayEnabled(cfg, d, true) MUST be a solo 1-op transaction (count==1)
//          and ONLY called when !CGDisplayIsActive(d) (otherwise SkyLight returns 1001).
//       2) CGSConfigureDisplayEnabled(cfg, d, false) MUST ONLY be called when CGDisplayIsActive(d)
//          (otherwise 1001), executed as a solo 1-op transaction AFTER promoting outer to main.
//       3) Standard mode/origin transactions NEVER mix CGSConfigureDisplayEnabled.

#include <CoreGraphics/CoreGraphics.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/sysctl.h>

extern CFUUIDRef CGDisplayCreateUUIDFromDisplayID(CGDirectDisplayID);

typedef CGError (*CGSConfigureDisplayEnabledFn)(CGDisplayConfigRef cfg, CGDirectDisplayID display, bool enabled);

static CGError configure_display_enabled(CGDisplayConfigRef cfg, CGDirectDisplayID display, bool enabled) {
    static CGSConfigureDisplayEnabledFn fn = NULL;
    static bool resolved = false;
    if (!resolved) {
        resolved = true;
        void *h = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY);
        if (h) {
            fn = (CGSConfigureDisplayEnabledFn)dlsym(h, "CGSConfigureDisplayEnabled");
            if (!fn) fn = (CGSConfigureDisplayEnabledFn)dlsym(h, "SLSConfigureDisplayEnabled");
        }
    }
    if (!fn) return kCGErrorNotImplemented;
    return fn(cfg, display, enabled);
}

static uint32_t get_mode(void) {
    uint32_t v = 0;
    size_t len = sizeof(v);
    if (sysctlbyname("kern.unixnu_babylon_display", &v, &len, NULL, 0) != 0) return 0;
    return v;
}

static uint32_t get_clamshell(void) {
    uint32_t v = 0;
    size_t len = sizeof(v);
    if (sysctlbyname("kern.unixnu_babylon_clamshell", &v, &len, NULL, 0) != 0) return 0;
    return v;
}

static int set_mode(uint32_t m) {
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "/usr/bin/sudo -n /usr/sbin/sysctl -w kern.unixnu_babylon_display=%u >/dev/null", m);
    return system(cmd);
}

static CGDirectDisplayID g_known_inner_id = (CGDirectDisplayID)1;

static void find_displays(CGDirectDisplayID *innerOut, CGDirectDisplayID *outerOut) {
    CGDirectDisplayID ids[8];
    uint32_t cnt = 0;
    CGDirectDisplayID inner = kCGNullDirectDisplay, outer = kCGNullDirectDisplay;
    if (CGGetOnlineDisplayList(8, ids, &cnt) == kCGErrorSuccess) {
        for (uint32_t i = 0; i < cnt; ++i) {
            if (CGDisplayIsBuiltin(ids[i])) inner = ids[i];
            else outer = ids[i];
        }
    }
    if (inner != kCGNullDirectDisplay) g_known_inner_id = inner;
    if (innerOut) *innerOut = inner;
    if (outerOut) *outerOut = outer;
}

static CGDisplayModeRef copy_outer_hidpi_mode(CGDirectDisplayID outer) {
    const void *keys[] = { kCGDisplayShowDuplicateLowResolutionModes };
    const void *vals[] = { kCFBooleanTrue };
    CFDictionaryRef opts = CFDictionaryCreate(NULL, keys, vals, 1,
                                              &kCFTypeDictionaryKeyCallBacks,
                                              &kCFTypeDictionaryValueCallBacks);
    CFArrayRef modes = CGDisplayCopyAllDisplayModes(outer, opts);
    if (opts) CFRelease(opts);
    if (!modes) return NULL;

    CFIndex n = CFArrayGetCount(modes);
    CGDisplayModeRef best = NULL;
    double bestHz = -1.0;
    for (CFIndex i = 0; i < n; ++i) {
        CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
        size_t w = CGDisplayModeGetWidth(m), h = CGDisplayModeGetHeight(m);
        size_t pw = CGDisplayModeGetPixelWidth(m), ph = CGDisplayModeGetPixelHeight(m);
        if (w == 540 && h == 1260 && pw == 1080 && ph == 2520) {
            double hz = CGDisplayModeGetRefreshRate(m);
            if (!best || hz > bestHz) {
                best = m;
                bestHz = hz;
            }
        }
    }
    if (best) CGDisplayModeRetain(best);
    CFRelease(modes);
    return best;
}

static bool outer_needs_hidpi(CGDirectDisplayID outer) {
    CGDisplayModeRef cur = CGDisplayCopyDisplayMode(outer);
    if (!cur) return true;
    bool need = (CGDisplayModeGetWidth(cur) != 540 || CGDisplayModeGetHeight(cur) != 1260);
    CGDisplayModeRelease(cur);
    return need;
}

// Solo 1-op transaction required by SkyLight (count==1 -> hardware_display_by_id)
static CGError set_display_enabled_solo(CGDirectDisplayID d, bool enabled) {
    if (d == kCGNullDirectDisplay) return kCGErrorIllegalArgument;
    bool cur = CGDisplayIsActive(d);
    if (cur == enabled) return kCGErrorSuccess;
    CGDisplayConfigRef cfg = NULL;
    CGError err = CGBeginDisplayConfiguration(&cfg);
    if (err != kCGErrorSuccess || !cfg) return err;
    err = configure_display_enabled(cfg, d, enabled);
    if (err != kCGErrorSuccess) {
        CGCancelDisplayConfiguration(cfg);
        return err;
    }
    return CGCompleteDisplayConfiguration(cfg, kCGConfigureForSession);
}

static bool ensure_inner_enabled_and_main(CGDirectDisplayID inner, CGDirectDisplayID outer) {
    if (inner == kCGNullDirectDisplay) {
        // Self-heal guard: inner display session-disabled & absent from online list (e.g. virtual 1920x1080 fallback)
        inner = (g_known_inner_id != kCGNullDirectDisplay) ? g_known_inner_id : (CGDirectDisplayID)1;
    }
    CGError e1 = set_display_enabled_solo(inner, true);
    if (e1 != kCGErrorSuccess) {
        fprintf(stderr, "babylon-screen: enable inner solo err=%d\n", (int)e1);
    }
    if (!CGDisplayIsMain(inner)) {
        CGDisplayConfigRef cfg = NULL;
        if (CGBeginDisplayConfiguration(&cfg) == kCGErrorSuccess && cfg) {
            CGConfigureDisplayOrigin(cfg, inner, 0, 0);
            if (outer != kCGNullDirectDisplay && CGDisplayIsActive(outer)) {
                CGConfigureDisplayOrigin(cfg, outer, 1080, 0);
            }
            CGError e2 = CGCompleteDisplayConfiguration(cfg, kCGConfigureForSession);
            if (e2 != kCGErrorSuccess) {
                fprintf(stderr, "babylon-screen: inner origin err=%d\n", (int)e2);
            }
        }
    }
    return CGDisplayIsActive(inner);
}

static void apply_outer_only(CGDirectDisplayID outer, CGDirectDisplayID inner) {
    if (outer == kCGNullDirectDisplay) return;
    // Step 0: ensure outer is enabled only if currently inactive
    if (!CGDisplayIsActive(outer)) {
        CGError e0 = set_display_enabled_solo(outer, true);
        if (e0 != kCGErrorSuccess) fprintf(stderr, "babylon-screen: enable outer err=%d\n", (int)e0);
    }
    // Step 1: pure standard CG transaction (ZERO CGSConfigureDisplayEnabled!) to set HiDPI + main (0,0)
    CGDisplayModeRef best = outer_needs_hidpi(outer) ? copy_outer_hidpi_mode(outer) : NULL;
    if (best || !CGDisplayIsMain(outer)) {
        CGDisplayConfigRef cfg = NULL;
        CGError e1 = CGBeginDisplayConfiguration(&cfg);
        if (e1 == kCGErrorSuccess && cfg) {
            CGError em = best ? CGConfigureDisplayWithDisplayMode(cfg, outer, best, NULL) : kCGErrorSuccess;
            CGError eo1 = CGConfigureDisplayOrigin(cfg, outer, 0, 0);
            CGError eo2 = (inner != kCGNullDirectDisplay && CGDisplayIsActive(inner))
                          ? CGConfigureDisplayOrigin(cfg, inner, 540, 0)
                          : kCGErrorSuccess;
            CGError ec = CGCompleteDisplayConfiguration(cfg, kCGConfigureForSession);
            if (ec != kCGErrorSuccess) {
                fprintf(stderr, "babylon-screen: promote outer err=%d (mode=%d o1=%d o2=%d)\n",
                        (int)ec, (int)em, (int)eo1, (int)eo2);
            }
        }
    }
    if (best) CGDisplayModeRelease(best);

    // Step 2: solo 1-op session-disable of dark inner screen (only if outer is active & inner is active)
    if (inner != kCGNullDirectDisplay && CGDisplayIsActive(outer) && CGDisplayIsActive(inner)) {
        CGError ed = set_display_enabled_solo(inner, false);
        if (ed != kCGErrorSuccess) {
            fprintf(stderr, "babylon-screen: disable inner solo err=%d (outer stays main)\n", (int)ed);
        }
    }
}

static void apply_dual(CGDirectDisplayID inner, CGDirectDisplayID outer) {
    if (outer == kCGNullDirectDisplay) return;
    if (inner != kCGNullDirectDisplay && !CGDisplayIsActive(inner)) {
        set_display_enabled_solo(inner, true);
    }
    if (!CGDisplayIsActive(outer)) {
        set_display_enabled_solo(outer, true);
    }
    CGDisplayModeRef best = outer_needs_hidpi(outer) ? copy_outer_hidpi_mode(outer) : NULL;
    CGDisplayConfigRef cfg = NULL;
    if (CGBeginDisplayConfiguration(&cfg) == kCGErrorSuccess && cfg) {
        int32_t innerW = 1080;
        if (inner != kCGNullDirectDisplay) {
            CGConfigureDisplayOrigin(cfg, inner, 0, 0);
            CGRect ir = CGDisplayBounds(inner);
            if (ir.size.width >= 300.0) innerW = (int32_t)ir.size.width;
        }
        if (best) CGConfigureDisplayWithDisplayMode(cfg, outer, best, NULL);
        CGConfigureDisplayOrigin(cfg, outer, innerW, 0);
        CGError ec = CGCompleteDisplayConfiguration(cfg, kCGConfigureForSession);
        if (ec != kCGErrorSuccess) fprintf(stderr, "babylon-screen: dual err=%d\n", (int)ec);
    }
    if (best) CGDisplayModeRelease(best);
}

static void sync_to_kernel_mode(void) {
    uint32_t m = get_mode();
    CGDirectDisplayID inner = kCGNullDirectDisplay, outer = kCGNullDirectDisplay;
    find_displays(&inner, &outer);
    if (m == 0) {
        ensure_inner_enabled_and_main(inner, outer);
    } else if (m == 1) {
        for (int t = 0; t < 25 && outer == kCGNullDirectDisplay; ++t) {
            usleep(100000);
            find_displays(&inner, &outer);
        }
        if (outer != kCGNullDirectDisplay) apply_outer_only(outer, inner);
    } else if (m == 3) {
        for (int t = 0; t < 25 && outer == kCGNullDirectDisplay; ++t) {
            usleep(100000);
            find_displays(&inner, &outer);
        }
        if (outer != kCGNullDirectDisplay) apply_dual(inner, outer);
    }
}

static void dump_displays(void) {
    CGDirectDisplayID ids[8];
    uint32_t cnt = 0;
    CGGetOnlineDisplayList(8, ids, &cnt);
    printf("kernel_mode=%u online=%u\n", get_mode(), cnt);
    for (uint32_t i = 0; i < cnt; ++i) {
        CGDisplayModeRef m = CGDisplayCopyDisplayMode(ids[i]);
        CGRect b = CGDisplayBounds(ids[i]);
        CFUUIDRef u = CGDisplayCreateUUIDFromDisplayID(ids[i]);
        CFStringRef s = u ? CFUUIDCreateString(NULL, u) : NULL;
        char ubuf[64] = {0};
        if (s) CFStringGetCString(s, ubuf, sizeof(ubuf), kCFStringEncodingUTF8);
        printf("  id=%u builtin=%d active=%d main=%d origin=(%.0f,%.0f) logical=%zux%zu pixel=%zux%zu hz=%.0f uuid=%s\n",
               ids[i], CGDisplayIsBuiltin(ids[i]), CGDisplayIsActive(ids[i]), CGDisplayIsMain(ids[i]),
               b.origin.x, b.origin.y,
               m ? CGDisplayModeGetWidth(m) : 0, m ? CGDisplayModeGetHeight(m) : 0,
               m ? CGDisplayModeGetPixelWidth(m) : 0, m ? CGDisplayModeGetPixelHeight(m) : 0,
               m ? CGDisplayModeGetRefreshRate(m) : 0.0, ubuf);
        if (s) CFRelease(s);
        if (u) CFRelease(u);
        if (m) CGDisplayModeRelease(m);
    }
}

int main(int argc, char **argv) {
    const char *arg = argc > 1 ? argv[1] : "status";
    if (strcmp(arg, "status") == 0) { dump_displays(); return 0; }
    if (strcmp(arg, "sync") == 0) { sync_to_kernel_mode(); usleep(150000); dump_displays(); return 0; }
    if (strcmp(arg, "toggle") == 0) arg = (get_mode() == 0) ? "outer" : "inner";
    if (strcmp(arg, "inner") == 0) {
        if (get_clamshell() == 0) {
            CGDirectDisplayID inner = kCGNullDirectDisplay, outer = kCGNullDirectDisplay;
            find_displays(&inner, &outer);
            // Zero-active-display guard (clamshell=0 only): re-enable inner BEFORE kernel unplugs outer!
            if (ensure_inner_enabled_and_main(inner, outer)) {
                usleep(120000);
            }
        }
        if (set_mode(0) != 0) { fprintf(stderr, "sysctl failed\n"); return 1; }
        usleep(600000);
        CGDirectDisplayID inner = kCGNullDirectDisplay, outer = kCGNullDirectDisplay;
        find_displays(&inner, &outer);
        if (get_clamshell() == 0 || inner == kCGNullDirectDisplay) {
            ensure_inner_enabled_and_main(inner, outer);
        }
        dump_displays();
        return 0;
    }
    if (strcmp(arg, "outer") == 0 || strcmp(arg, "dual") == 0) {
        uint32_t target = (strcmp(arg, "outer") == 0) ? 1 : 3;
        if (set_mode(target) != 0) { fprintf(stderr, "sysctl failed\n"); return 1; }
        CGDirectDisplayID inner = kCGNullDirectDisplay, outer = kCGNullDirectDisplay;
        for (int t = 0; t < 40; ++t) {
            find_displays(&inner, &outer);
            if (outer != kCGNullDirectDisplay) break;
            usleep(100000);
        }
        if (outer != kCGNullDirectDisplay) {
            if (target == 1 && get_clamshell() != 0) {
                // Wait for kernel native Clamshell to hide inner & promote outer, then ONLY ensure 540x1260 HiDPI
                for (int t = 0; t < 20; ++t) {
                    find_displays(&inner, &outer);
                    if (outer != kCGNullDirectDisplay && CGDisplayIsMain(outer) &&
                        (inner == kCGNullDirectDisplay || !CGDisplayIsActive(inner))) break;
                    usleep(100000);
                }
                if (outer != kCGNullDirectDisplay && outer_needs_hidpi(outer)) {
                    CGDisplayModeRef best = copy_outer_hidpi_mode(outer);
                    if (best) {
                        CGDisplayConfigRef cfg = NULL;
                        if (CGBeginDisplayConfiguration(&cfg) == kCGErrorSuccess && cfg) {
                            CGConfigureDisplayWithDisplayMode(cfg, outer, best, NULL);
                            CGCompleteDisplayConfiguration(cfg, kCGConfigureForSession);
                        }
                        CGDisplayModeRelease(best);
                    }
                }
            } else if (target == 1) {
                apply_outer_only(outer, inner);
            } else {
                apply_dual(inner, outer);
            }
        }
        usleep(150000);
        dump_displays();
        return 0;
    }
    fprintf(stderr, "Usage: babylon-screen [status|inner|outer|dual|toggle|sync]\n");
    return 2;
}
