// SPDX-License-Identifier: BSD-2-Clause-Patent
// ObjC++ telemetry & hardware control bridge implementation for Xiaomi MIX Fold 3 (babylon).

#import "OPDTelemetryBridge.h"
#import <AppKit/AppKit.h>
#import <CoreAudio/CoreAudio.h>
#import <CoreGraphics/CoreGraphics.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/ps/IOPowerSources.h>
#import <IOKit/ps/IOPSKeys.h>
#import <QuartzCore/QuartzCore.h>

#include <string>
#include <dlfcn.h>
#include <math.h>
#include <ifaddrs.h>
#include <mach/mach.h>
#include <mach/processor_info.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <net/if_media.h>
#include <notify.h>
#include <spawn.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "Headers/BabylonAlsCurve.h"
#include "Headers/BabylonCameraFoldPolicy.h"
#include "Headers/BabylonUsbOtgStatus.h"
#include "BabylonCameraAbi.h"
#include "BabylonCameraDevices.h"
#include "BabylonCameraFramePack.h"

static NSString *const kBabylonCamPrefFrontAutoFold = @"FrontSensorAutoFold";

extern char **environ;

@implementation OPDCoreTelemetrySample @end
@implementation OPDTelemetryHistoryPoint @end

static constexpr NSUInteger kMaxHistoryPoints = 900; // 15 min @ 1 Hz

static int32_t readSysctlInt(const char *name, int32_t defVal) {
    int32_t v = defVal;
    size_t sz = sizeof(v);
    if (sysctlbyname(name, &v, &sz, NULL, 0) != 0) return defVal;
    return v;
}

static BOOL readSysctlIntExact(const char *name, int32_t *outVal) {
    int32_t v = 0;
    size_t sz = sizeof(v);
    if (sysctlbyname(name, &v, &sz, NULL, 0) != 0) return NO;
    if (outVal) *outVal = v;
    return YES;
}

typedef int (*DSGetBrightnessFn)(CGDirectDisplayID display, float *brightness);
typedef int (*DSSetBrightnessFn)(CGDirectDisplayID display, float brightness);
typedef int (*DSGetAlsCompFn)(CGDirectDisplayID display, bool *enabled);
typedef int (*DSSetAlsCompFn)(CGDirectDisplayID display, bool enabled);
typedef CGError (*CGSConfigureDisplayEnabledFn)(CGDisplayConfigRef cfg, CGDirectDisplayID display, bool enabled);

static CGError callConfigureDisplayEnabled(CGDisplayConfigRef cfg, CGDirectDisplayID display, bool enabled) {
    static CGSConfigureDisplayEnabledFn fn = NULL;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void *h = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY);
        if (h) {
            fn = (CGSConfigureDisplayEnabledFn)dlsym(h, "CGSConfigureDisplayEnabled");
            if (!fn) fn = (CGSConfigureDisplayEnabledFn)dlsym(h, "SLSConfigureDisplayEnabled");
        }
    });
    if (!fn) return kCGErrorNotImplemented;
    return fn(cfg, display, enabled);
}

static BOOL isBabylonPhysicalOuterDisplay(CGDirectDisplayID d);

static void findBabylonDisplays(CGDirectDisplayID *innerOut, CGDirectDisplayID *outerOut) {
    CGDirectDisplayID ids[8];
    uint32_t cnt = 0;
    CGDirectDisplayID inner = kCGNullDirectDisplay, outer = kCGNullDirectDisplay;
    if (CGGetOnlineDisplayList(8, ids, &cnt) == kCGErrorSuccess) {
        for (uint32_t i = 0; i < cnt; ++i) {
            if (CGDisplayIsBuiltin(ids[i])) inner = ids[i];
            else if (isBabylonPhysicalOuterDisplay(ids[i])) outer = ids[i];
        }
    }
    if (innerOut) *innerOut = inner;
    if (outerOut) *outerOut = outer;
}

static CGDisplayModeRef copyBabylonOuterHiDpiMode(CGDirectDisplayID outer) {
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

static BOOL isBabylonPhysicalOuterDisplay(CGDirectDisplayID d) {
    if (d == kCGNullDirectDisplay) return NO;
    CGDisplayModeRef m = CGDisplayCopyDisplayMode(d);
    if (!m) return NO;
    size_t w = CGDisplayModeGetWidth(m), h = CGDisplayModeGetHeight(m);
    size_t pw = CGDisplayModeGetPixelWidth(m), ph = CGDisplayModeGetPixelHeight(m);
    CGDisplayModeRelease(m);
    return (pw == 1080 && ph == 2520) || (w == 540 && h == 1260) || (w == 1080 && h == 2520);
}

static BOOL isBabylonSessionScreenLocked(void) {
    CFDictionaryRef dict = CGSessionCopyCurrentDictionary();
    if (!dict) return NO;
    BOOL locked = NO;
    CFTypeRef val = CFDictionaryGetValue(dict, CFSTR("CGSSessionScreenIsLocked"));
    if (val && CFGetTypeID(val) == CFBooleanGetTypeID()) {
        locked = CFBooleanGetValue((CFBooleanRef)val) ? YES : NO;
    } else if (val && CFGetTypeID(val) == CFNumberGetTypeID()) {
        int v = 0;
        if (CFNumberGetValue((CFNumberRef)val, kCFNumberIntType, &v)) {
            locked = (v != 0);
        }
    }
    CFRelease(dict);
    return locked;
}

static BOOL isBabylonSessionOnConsole(void) {
    CFDictionaryRef dict = CGSessionCopyCurrentDictionary();
    if (!dict) return NO;
    BOOL onConsole = NO;
    CFTypeRef val = CFDictionaryGetValue(dict, kCGSessionOnConsoleKey);
    if (val && CFGetTypeID(val) == CFBooleanGetTypeID()) {
        onConsole = CFBooleanGetValue((CFBooleanRef)val) ? YES : NO;
    } else if (val && CFGetTypeID(val) == CFNumberGetTypeID()) {
        int v = 0;
        if (CFNumberGetValue((CFNumberRef)val, kCFNumberIntType, &v)) {
            onConsole = (v != 0);
        }
    }
    CFRelease(dict);
    return onConsole;
}

static CGError setBabylonDisplayEnabledSolo(CGDirectDisplayID d, bool enabled) {
    if (d == kCGNullDirectDisplay) return kCGErrorIllegalArgument;
    bool cur = CGDisplayIsActive(d);
    if (cur == enabled) return kCGErrorSuccess;
    CGDisplayConfigRef cfg = NULL;
    CGError err = CGBeginDisplayConfiguration(&cfg);
    if (err != kCGErrorSuccess || !cfg) return err;
    err = callConfigureDisplayEnabled(cfg, d, enabled);
    if (err != kCGErrorSuccess) {
        CGCancelDisplayConfiguration(cfg);
        return err;
    }
    return CGCompleteDisplayConfiguration(cfg, kCGConfigureForSession);
}

static void resolveDisplayServicesBrightness(DSGetBrightnessFn *outGet,
                                             DSSetBrightnessFn *outSet,
                                             DSGetAlsCompFn *outGetAls = NULL,
                                             DSSetAlsCompFn *outSetAls = NULL) {
    static DSGetBrightnessFn sGet = NULL;
    static DSSetBrightnessFn sSet = NULL;
    static DSGetAlsCompFn sGetAls = NULL;
    static DSSetAlsCompFn sSetAls = NULL;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void *h = dlopen("/System/Library/PrivateFrameworks/DisplayServices.framework/DisplayServices", RTLD_LAZY);
        if (h) {
            sGet = (DSGetBrightnessFn)dlsym(h, "DisplayServicesGetBrightness");
            sSet = (DSSetBrightnessFn)dlsym(h, "DisplayServicesSetBrightness");
            sGetAls = (DSGetAlsCompFn)dlsym(h, "DisplayServicesAmbientLightCompensationEnabled");
            sSetAls = (DSSetAlsCompFn)dlsym(h, "DisplayServicesEnableAmbientLightCompensation");
        }
    });
    if (outGet) *outGet = sGet;
    if (outSet) *outSet = sSet;
    if (outGetAls) *outGetAls = sGetAls;
    if (outSetAls) *outSetAls = sSetAls;
}

static NSString *readSysctlString(const char *name) {
    size_t sz = 0;
    if (sysctlbyname(name, NULL, &sz, NULL, 0) != 0 || sz == 0 || sz > 262144) return nil;
    std::string buf(sz, '\0');
    if (sysctlbyname(name, buf.data(), &sz, NULL, 0) != 0) return nil;
    while (!buf.empty() && buf.back() == '\0') buf.pop_back();
    return [NSString stringWithUTF8String:buf.c_str()];
}

static BOOL parseDoubleAfterToken(const char *haystack, const char *token, double *outVal) {
    if (!haystack || !token || !outVal) return NO;
    const char *p = strstr(haystack, token);
    if (!p) return NO;
    p += strlen(token);
    while (*p == ' ' || *p == '=') p++;
    char *end = NULL;
    double v = strtod(p, &end);
    if (end == p) return NO;
    *outVal = v;
    return YES;
}

static BOOL parseIntAfterToken(const char *haystack, const char *token, int32_t *outVal) {
    if (!haystack || !token || !outVal) return NO;
    const char *p = strstr(haystack, token);
    if (!p) return NO;
    p += strlen(token);
    while (*p == ' ' || *p == '=') p++;
    char *end = NULL;
    long v = strtol(p, &end, 10);
    if (end == p) return NO;
    *outVal = (int32_t)v;
    return YES;
}

static BOOL runCommandSync(NSArray<NSString *> *args) {
    if (args.count == 0) return NO;
    NSTask *task = [[NSTask alloc] init];
    task.executableURL = [NSURL fileURLWithPath:args[0]];
    if (args.count > 1) {
        task.arguments = [args subarrayWithRange:NSMakeRange(1, args.count - 1)];
    }
    task.standardOutput = [NSFileHandle fileHandleWithNullDevice];
    task.standardError = [NSFileHandle fileHandleWithNullDevice];
    NSError *err = nil;
    if (![task launchAndReturnError:&err]) return NO;
    [task waitUntilExit];
    return task.terminationStatus == 0;
}

@interface OPDTelemetryBridge () {
    NSTimer *_timer;
    NSTimer *_displayModeTimer;
    NSTimeInterval _requestedInterval;
    BOOL _pausedForSleep;
    int32_t _lastObservedDisplayMode;
    int32_t _pendingDisplaySyncRetries;
    BOOL _displaySyncInFlight;
    double _lastDisplaySyncDoneTs;
    double _innerMissingSinceTs;
    CGDirectDisplayID _knownInnerDisplayID;

    BabylonCamFoldTracker _camFoldTracker;
    BOOL _camFrontAutoFold;
    uint32_t _foldCamPollDivider;

    NSMutableArray<OPDTelemetryHistoryPoint *> *_history;
    OPDCoreTelemetrySample *_latestSample;

    processor_info_array_t _prevCpuInfo;
    mach_msg_type_number_t _prevCpuInfoCnt;
    natural_t _prevCpuCount;

    uint64_t _prevRxBytes;
    uint64_t _prevTxBytes;
    double _prevNetTs;
    BOOL _hasPrevNet;

    double _lastSampleTs;
    double _lastIpsCheckTs;
    BOOL _ipsScanInFlight;
    NSInteger _cachedNewIps;
    NSInteger _cachedTotalIps;
    NSArray<NSString *> *_cachedNewIpsNames;

    babylon_als::AlsConfig _alsCfg;
    babylon_als::AlsState  _alsState;
}
@end

@implementation OPDTelemetryBridge

@synthesize latestSample = _latestSample;

- (instancetype)init {
    self = [super init];
    if (self) {
        _history = [NSMutableArray arrayWithCapacity:kMaxHistoryPoints];
        _cachedNewIpsNames = @[];
        _knownInnerDisplayID = (CGDirectDisplayID)1;
        _lastObservedDisplayMode = readSysctlInt("kern.unixnu_babylon_display", 0);
        babylon_cam_fold_tracker_init(&_camFoldTracker);
        _camFrontAutoFold = [self readCameraFrontAutoFold];
        _foldCamPollDivider = 0u;

        NSNotificationCenter *wc = [[NSWorkspace sharedWorkspace] notificationCenter];
        [wc addObserver:self selector:@selector(onSleepOrResign:) name:NSWorkspaceScreensDidSleepNotification object:nil];
        [wc addObserver:self selector:@selector(onSleepOrResign:) name:NSWorkspaceWillSleepNotification object:nil];
        [wc addObserver:self selector:@selector(onSleepOrResign:) name:NSWorkspaceSessionDidResignActiveNotification object:nil];
        [wc addObserver:self selector:@selector(onWakeOrActive:) name:NSWorkspaceScreensDidWakeNotification object:nil];
        [wc addObserver:self selector:@selector(onWakeOrActive:) name:NSWorkspaceDidWakeNotification object:nil];
        [wc addObserver:self selector:@selector(onWakeOrActive:) name:NSWorkspaceSessionDidBecomeActiveNotification object:nil];
        [[NSNotificationCenter defaultCenter] addObserver:self
                                                 selector:@selector(onScreenParametersDidChange:)
                                                     name:NSApplicationDidChangeScreenParametersNotification
                                                   object:nil];
        [self armDisplayModeTimer];
        [self syncWindowServerForKernelDisplayMode];
        [self syncCameraFrontForCurrentFoldState:YES];
    }
    return self;
}

- (void)dealloc {
    [_timer invalidate];
    _timer = nil;
    [_displayModeTimer invalidate];
    _displayModeTimer = nil;
    [[NSNotificationCenter defaultCenter] removeObserver:self];
    [[[NSWorkspace sharedWorkspace] notificationCenter] removeObserver:self];
    if (_prevCpuInfo) {
        vm_deallocate(mach_task_self(), (vm_address_t)_prevCpuInfo, sizeof(integer_t) * _prevCpuInfoCnt);
        _prevCpuInfo = NULL;
    }
}

- (BOOL)isPolling { return _timer != nil && _timer.isValid; }

- (void)onSleepOrResign:(NSNotification *)note {
    (void)note;
    _pausedForSleep = YES;
    _innerMissingSinceTs = 0.0;
    [_timer invalidate];
    _timer = nil;
    [_displayModeTimer invalidate];
    _displayModeTimer = nil;
}

- (void)onWakeOrActive:(NSNotification *)note {
    (void)note;
    _pausedForSleep = NO;
    _innerMissingSinceTs = 0.0;
    if (_requestedInterval > 0) {
        [self armTimer];
    }
    [self armDisplayModeTimer];
    [self syncCameraFrontForCurrentFoldState:NO];
}

- (void)onScreenParametersDidChange:(NSNotification *)note {
    (void)note;
    if (_pausedForSleep || _displaySyncInFlight) return;
    if (!isBabylonSessionOnConsole() || isBabylonSessionScreenLocked()) return;
    if ((CACurrentMediaTime() - _lastDisplaySyncDoneTs) < 0.15) return;
    [self syncWindowServerForKernelDisplayMode];
}

- (void)armDisplayModeTimer {
    [_displayModeTimer invalidate];
    _displayModeTimer = nil;
    if (_pausedForSleep) return;
    __weak __typeof__(self) weakSelf = self;
    // Ultra-light 200ms single-int sysctl watcher (~2us) so unfold 1->0 re-enables inner screen
    // well inside the kernel's 500ms outer-unplug grace window (zero 0-active-display risk).
    _displayModeTimer = [NSTimer scheduledTimerWithTimeInterval:0.20 repeats:YES block:^(NSTimer * _Nonnull t) {
        (void)t;
        __strong __typeof__(self) s = weakSelf;
        if (s) [s pollDisplayModeFastTick];
    }];
    _displayModeTimer.tolerance = 0.04;
}

- (void)pollDisplayModeFastTick {
    if (_displaySyncInFlight) return;
    int32_t m = readSysctlInt("kern.unixnu_babylon_display", 0);
    BOOL changed = (m != _lastObservedDisplayMode);
    if (changed) {
        _lastObservedDisplayMode = m;
        _pendingDisplaySyncRetries = (m == 1 || m == 3) ? 20 : 4;
        if (self.onDisplayModeChanged) self.onDisplayModeChanged(m);
        [self syncWindowServerForKernelDisplayMode];
        if (_camFrontAutoFold) {
            [self syncCameraFrontForCurrentFoldState:NO];
        }
        return;
    }
    if (_camFrontAutoFold && (++_foldCamPollDivider % 3u) == 0u) {
        [self syncCameraFrontForCurrentFoldState:NO];
    }
    if (_pendingDisplaySyncRetries > 0) {
        _pendingDisplaySyncRetries--;
        [self syncWindowServerForKernelDisplayMode];
    } else if (_innerMissingSinceTs > 0.0) {
        [self syncWindowServerForKernelDisplayMode];
    }
}

- (void)syncWindowServerForKernelDisplayMode {
    if (_pausedForSleep || _displaySyncInFlight) return;
    if (!isBabylonSessionOnConsole() || isBabylonSessionScreenLocked()) {
        _innerMissingSinceTs = 0.0;
        return;
    }
    if (CGDisplayIsAsleep(CGMainDisplayID()) != 0) {
        _innerMissingSinceTs = 0.0;
        return;
    }
    int32_t mode = readSysctlInt("kern.unixnu_babylon_display", 0);
    int32_t clamshell = readSysctlInt("kern.unixnu_babylon_clamshell", 0);
    _lastObservedDisplayMode = mode;

    CGDirectDisplayID inner = kCGNullDirectDisplay, outer = kCGNullDirectDisplay;
    findBabylonDisplays(&inner, &outer);
    if (inner != kCGNullDirectDisplay) {
        _knownInnerDisplayID = inner;
        _innerMissingSinceTs = 0.0;
    }

    if (mode == 0) {
        if (inner == kCGNullDirectDisplay) {
            // Self-heal guard: if inner display was left session-disabled (missing from online list,
            // e.g. WindowServer fell back to virtual 1920x1080), re-enable _knownInnerDisplayID via solo 1-op.
            // Never fire during Fast User Switching (transient VirtualDisplay 7/8) or unfold unplug window:
            // require inner==0 to persist continuously for >= 1.5s while unlocked, awake, and on console.
            if (clamshell != 0 && isBabylonPhysicalOuterDisplay(outer) && _pendingDisplaySyncRetries > 1) {
                _innerMissingSinceTs = 0.0;
                return;
            }
            const double now = CACurrentMediaTime();
            if (_innerMissingSinceTs == 0.0) {
                _innerMissingSinceTs = now;
                return;
            }
            if ((now - _innerMissingSinceTs) < 1.5) {
                return;
            }
            _innerMissingSinceTs = 0.0;
            CGDirectDisplayID targetInner = (_knownInnerDisplayID != kCGNullDirectDisplay)
                                            ? _knownInnerDisplayID : (CGDirectDisplayID)1;
            _displaySyncInFlight = YES;
            CGError errHeal = setBabylonDisplayEnabledSolo(targetInner, true);
            _lastDisplaySyncDoneTs = CACurrentMediaTime();
            _displaySyncInFlight = NO;
            if (errHeal == kCGErrorSuccess) _pendingDisplaySyncRetries = 0;
            fprintf(stdout, "[babylon-disp] self-heal mode=0 inner=0 -> enable solo id=%u err=%d outer=%u\n",
                    targetInner, (int)errHeal, outer);
            fflush(stdout);
            return;
        }
        if (clamshell != 0) {
            // Kernel native Clamshell/Hotplug restores inner screen cleanly in one pass;
            // never race WindowServer with redundant Origin/Enabled transactions.
            _pendingDisplaySyncRetries = 0;
            return;
        }
        // Fallback (clamshell=0): guarantee inner screen is enabled (solo 1-op) & main (0,0)
        BOOL innerActive = CGDisplayIsActive(inner);
        BOOL innerMain = CGDisplayIsMain(inner);
        if (innerActive && innerMain) {
            _pendingDisplaySyncRetries = 0;
            return;
        }
        _displaySyncInFlight = YES;
        CGError errEnable = setBabylonDisplayEnabledSolo(inner, true);
        CGError errOrigin = kCGErrorSuccess;
        if (!CGDisplayIsMain(inner)) {
            CGDisplayConfigRef cfg = NULL;
            if (CGBeginDisplayConfiguration(&cfg) == kCGErrorSuccess && cfg) {
                CGConfigureDisplayOrigin(cfg, inner, 0, 0);
                if (outer != kCGNullDirectDisplay && CGDisplayIsActive(outer)) {
                    CGConfigureDisplayOrigin(cfg, outer, 1080, 0);
                }
                errOrigin = CGCompleteDisplayConfiguration(cfg, kCGConfigureForSession);
            }
        }
        _lastDisplaySyncDoneTs = CACurrentMediaTime();
        _displaySyncInFlight = NO;
        if (errEnable == kCGErrorSuccess && errOrigin == kCGErrorSuccess) _pendingDisplaySyncRetries = 0;
        fprintf(stdout, "[babylon-disp] sync mode=0 -> inner active=%d main=%d outer=%u eEn=%d eOrig=%d\n",
                (int)CGDisplayIsActive(inner), (int)CGDisplayIsMain(inner), outer, (int)errEnable, (int)errOrigin);
        fflush(stdout);
        return;
    }

    if (mode == 1) {
        if (outer == kCGNullDirectDisplay) return; // keep retrying until hotplug lands
        CGDisplayModeRef curOuter = CGDisplayCopyDisplayMode(outer);
        size_t ow = curOuter ? CGDisplayModeGetWidth(curOuter) : 0;
        size_t oh = curOuter ? CGDisplayModeGetHeight(curOuter) : 0;
        if (curOuter) CGDisplayModeRelease(curOuter);

        BOOL needMode = (ow != 540 || oh != 1260);
        BOOL outerActive = CGDisplayIsActive(outer);
        BOOL outerMain = CGDisplayIsMain(outer);
        BOOL innerHidden = (inner == kCGNullDirectDisplay) || !CGDisplayIsActive(inner);

        if (clamshell != 0) {
            // Kernel native Clamshell/Hotplug hides inner & promotes outer in one pass.
            // Wait until outer is the sole main display, then ONLY fix HiDPI mode if needed.
            if (!(outerActive && outerMain && innerHidden)) {
                return;
            }
            if (!needMode) {
                _pendingDisplaySyncRetries = 0;
                return;
            }
            _displaySyncInFlight = YES;
            CGDisplayModeRef best = copyBabylonOuterHiDpiMode(outer);
            CGError eMode = kCGErrorSuccess;
            if (best) {
                CGDisplayConfigRef cfg = NULL;
                if (CGBeginDisplayConfiguration(&cfg) == kCGErrorSuccess && cfg) {
                    CGConfigureDisplayWithDisplayMode(cfg, outer, best, NULL);
                    eMode = CGCompleteDisplayConfiguration(cfg, kCGConfigureForSession);
                }
                CGDisplayModeRelease(best);
            }
            _lastDisplaySyncDoneTs = CACurrentMediaTime();
            _displaySyncInFlight = NO;
            if (eMode == kCGErrorSuccess) _pendingDisplaySyncRetries = 0;
            fprintf(stdout, "[babylon-disp] sync mode=1 (clamshell=%d) -> outer HiDPI eMode=%d\n",
                    clamshell, (int)eMode);
            fflush(stdout);
            return;
        }

        // Fallback (clamshell=0):
        //   Step 1: pure standard CG transaction (NO CGSConfigureDisplayEnabled!) to set outer 540x1260 + main (0,0).
        //   Step 2: solo 1-op CGSConfigureDisplayEnabled(inner, false) to hide dark inner screen in session.
        if (outerActive && outerMain && !needMode && innerHidden) {
            _pendingDisplaySyncRetries = 0;
            return;
        }

        _displaySyncInFlight = YES;
        CGError eEnOuter = outerActive ? kCGErrorSuccess : setBabylonDisplayEnabledSolo(outer, true);
        CGError ePromote = kCGErrorSuccess;
        if (needMode || !outerMain) {
            CGDisplayModeRef best = needMode ? copyBabylonOuterHiDpiMode(outer) : NULL;
            CGDisplayConfigRef cfg = NULL;
            if (CGBeginDisplayConfiguration(&cfg) == kCGErrorSuccess && cfg) {
                if (best) CGConfigureDisplayWithDisplayMode(cfg, outer, best, NULL);
                CGConfigureDisplayOrigin(cfg, outer, 0, 0);
                if (inner != kCGNullDirectDisplay && CGDisplayIsActive(inner)) {
                    CGConfigureDisplayOrigin(cfg, inner, 540, 0);
                }
                ePromote = CGCompleteDisplayConfiguration(cfg, kCGConfigureForSession);
            }
            if (best) CGDisplayModeRelease(best);
        }
        CGError eHideInner = kCGErrorSuccess;
        if (inner != kCGNullDirectDisplay && CGDisplayIsActive(outer) && CGDisplayIsActive(inner)) {
            eHideInner = setBabylonDisplayEnabledSolo(inner, false);
        }
        _lastDisplaySyncDoneTs = CACurrentMediaTime();
        _displaySyncInFlight = NO;
        // Stop retrying once outer is promoted (even if SkyLight refuses hiding inner, do not loop!)
        if (ePromote == kCGErrorSuccess && (eHideInner == kCGErrorSuccess || eHideInner == kCGErrorIllegalArgument)) {
            _pendingDisplaySyncRetries = 0;
        }
        fprintf(stdout, "[babylon-disp] sync mode=1 -> outer active=%d main=%d innerActive=%d eEn=%d eProm=%d eHide=%d\n",
                (int)CGDisplayIsActive(outer), (int)CGDisplayIsMain(outer),
                inner != kCGNullDirectDisplay ? (int)CGDisplayIsActive(inner) : -1,
                (int)eEnOuter, (int)ePromote, (int)eHideInner);
        fflush(stdout);
        return;
    }

    if (mode == 3) {
        // Dual extended: re-enable any disabled display via solo 1-op, then pure CG origin/mode transaction.
        if (outer == kCGNullDirectDisplay || inner == kCGNullDirectDisplay) return;
        CGDisplayModeRef curOuter = CGDisplayCopyDisplayMode(outer);
        size_t ow = curOuter ? CGDisplayModeGetWidth(curOuter) : 0;
        size_t oh = curOuter ? CGDisplayModeGetHeight(curOuter) : 0;
        if (curOuter) CGDisplayModeRelease(curOuter);

        BOOL needMode = (ow != 540 || oh != 1260);
        if (CGDisplayIsActive(inner) && CGDisplayIsMain(inner) &&
            CGDisplayIsActive(outer) && !needMode) {
            _pendingDisplaySyncRetries = 0;
            return;
        }

        _displaySyncInFlight = YES;
        CGError eEnIn = CGDisplayIsActive(inner) ? kCGErrorSuccess : setBabylonDisplayEnabledSolo(inner, true);
        CGError eEnOut = CGDisplayIsActive(outer) ? kCGErrorSuccess : setBabylonDisplayEnabledSolo(outer, true);
        CGDisplayModeRef best = needMode ? copyBabylonOuterHiDpiMode(outer) : NULL;
        CGDisplayConfigRef cfg = NULL;
        CGError err = kCGErrorFailure;
        if (CGBeginDisplayConfiguration(&cfg) == kCGErrorSuccess && cfg) {
            int32_t innerW = 1080;
            CGConfigureDisplayOrigin(cfg, inner, 0, 0);
            CGRect ir = CGDisplayBounds(inner);
            if (ir.size.width >= 300.0) innerW = (int32_t)ir.size.width;
            if (best) CGConfigureDisplayWithDisplayMode(cfg, outer, best, NULL);
            CGConfigureDisplayOrigin(cfg, outer, innerW, 0);
            err = CGCompleteDisplayConfiguration(cfg, kCGConfigureForSession);
        }
        if (best) CGDisplayModeRelease(best);
        _lastDisplaySyncDoneTs = CACurrentMediaTime();
        _displaySyncInFlight = NO;
        if (err == kCGErrorSuccess) _pendingDisplaySyncRetries = 0;
        fprintf(stdout, "[babylon-disp] sync mode=3 -> innerActive=%d outerActive=%d eIn=%d eOut=%d err=%d\n",
                (int)CGDisplayIsActive(inner), (int)CGDisplayIsActive(outer),
                (int)eEnIn, (int)eEnOut, (int)err);
        fflush(stdout);
    }
}

- (void)armTimer {
    [_timer invalidate];
    _timer = nil;
    if (_requestedInterval <= 0 || _pausedForSleep) return;
    __weak __typeof__(self) weakSelf = self;
    _timer = [NSTimer scheduledTimerWithTimeInterval:_requestedInterval repeats:YES block:^(NSTimer * _Nonnull t) {
        (void)t;
        __strong __typeof__(self) s = weakSelf;
        if (s) [s sampleNow];
    }];
    _timer.tolerance = MIN(_requestedInterval * 0.2, 0.5);
}

- (void)startPollingWithInterval:(NSTimeInterval)interval {
    if (interval < 0.25) interval = 0.25;
    _requestedInterval = interval;
    [self armTimer];
    if (!_latestSample) {
        [self sampleNow];
    } else if ((CACurrentMediaTime() - _lastSampleTs) >= 0.9) {
        __weak __typeof__(self) weakSelf = self;
        dispatch_async(dispatch_get_main_queue(), ^{
            __strong __typeof__(self) s = weakSelf;
            if (s && s->_requestedInterval > 0) {
                [s sampleNow];
            }
        });
    }
}

- (void)stopPolling {
    _requestedInterval = 0;
    _pausedForSleep = NO;
    [_timer invalidate];
    _timer = nil;
}

- (NSArray<NSNumber *> *)sampleCpuUsageWithTotal:(double *)outTotal {
    natural_t numCpus = 0;
    processor_info_array_t cpuInfo = NULL;
    mach_msg_type_number_t numCpuInfo = 0;
    kern_return_t kr = host_processor_info(mach_host_self(), PROCESSOR_CPU_LOAD_INFO, &numCpus, &cpuInfo, &numCpuInfo);
    if (kr != KERN_SUCCESS || !cpuInfo) {
        if (outTotal) *outTotal = 0.0;
        return @[];
    }
    NSMutableArray<NSNumber *> *arr = [NSMutableArray arrayWithCapacity:numCpus];
    double sumInUse = 0.0, sumTotal = 0.0;
    for (natural_t i = 0; i < numCpus; ++i) {
        integer_t user = cpuInfo[CPU_STATE_MAX * i + CPU_STATE_USER];
        integer_t sys  = cpuInfo[CPU_STATE_MAX * i + CPU_STATE_SYSTEM];
        integer_t nice = cpuInfo[CPU_STATE_MAX * i + CPU_STATE_NICE];
        integer_t idle = cpuInfo[CPU_STATE_MAX * i + CPU_STATE_IDLE];
        double inUse = (double)(user + sys + nice);
        double total = inUse + (double)idle;
        if (_prevCpuInfo && i < _prevCpuCount) {
            integer_t pu = _prevCpuInfo[CPU_STATE_MAX * i + CPU_STATE_USER];
            integer_t ps = _prevCpuInfo[CPU_STATE_MAX * i + CPU_STATE_SYSTEM];
            integer_t pn = _prevCpuInfo[CPU_STATE_MAX * i + CPU_STATE_NICE];
            integer_t pi = _prevCpuInfo[CPU_STATE_MAX * i + CPU_STATE_IDLE];
            inUse = (double)((user - pu) + (sys - ps) + (nice - pn));
            total = inUse + (double)(idle - pi);
        }
        double frac = (total > 0.0 && inUse >= 0.0) ? MIN(MAX(inUse / total, 0.0), 1.0) : 0.0;
        [arr addObject:@(frac)];
        sumInUse += MAX(inUse, 0.0);
        sumTotal += MAX(total, 0.0);
    }
    if (_prevCpuInfo) {
        vm_deallocate(mach_task_self(), (vm_address_t)_prevCpuInfo, sizeof(integer_t) * _prevCpuInfoCnt);
    }
    _prevCpuInfo = cpuInfo;
    _prevCpuInfoCnt = numCpuInfo;
    _prevCpuCount = numCpus;
    if (outTotal) *outTotal = (sumTotal > 0.0) ? MIN(MAX(sumInUse / sumTotal, 0.0), 1.0) : 0.0;
    return arr;
}

- (void)sampleNetEn0Rx:(double *)outRx tx:(double *)outTx {
    double now = CACurrentMediaTime();
    uint64_t rx = 0, tx = 0;
    BOOL found = NO;
    struct ifaddrs *ifap = NULL;
    if (getifaddrs(&ifap) == 0 && ifap) {
        for (struct ifaddrs *p = ifap; p; p = p->ifa_next) {
            if (!p->ifa_name || !p->ifa_data || !p->ifa_addr) continue;
            if (p->ifa_addr->sa_family != AF_LINK) continue;
            if (strcmp(p->ifa_name, "en0") == 0) {
                const struct if_data *ifd = (const struct if_data *)p->ifa_data;
                rx = ifd->ifi_ibytes;
                tx = ifd->ifi_obytes;
                found = YES;
                break;
            }
        }
        freeifaddrs(ifap);
    }
    double rxBps = 0.0, txBps = 0.0;
    if (found && _hasPrevNet && now > _prevNetTs + 0.05) {
        double dt = now - _prevNetTs;
        if (rx >= _prevRxBytes) rxBps = (double)(rx - _prevRxBytes) / dt;
        if (tx >= _prevTxBytes) txBps = (double)(tx - _prevTxBytes) / dt;
    }
    if (found) {
        _prevRxBytes = rx;
        _prevTxBytes = tx;
        _prevNetTs = now;
        _hasPrevNet = YES;
    }
    if (outRx) *outRx = rxBps;
    if (outTx) *outTx = txBps;
}

- (void)sampleBatteryInto:(OPDCoreTelemetrySample *)s {
    s.batValid = NO;
    CFTypeRef blob = IOPSCopyPowerSourcesInfo();
    if (blob) {
        CFArrayRef list = IOPSCopyPowerSourcesList(blob);
        if (list) {
            CFIndex cnt = CFArrayGetCount(list);
            for (CFIndex i = 0; i < cnt; ++i) {
                CFDictionaryRef d = IOPSGetPowerSourceDescription(blob, CFArrayGetValueAtIndex(list, i));
                if (!d) continue;
                NSDictionary *dict = (__bridge NSDictionary *)d;
                NSNumber *cur = dict[@kIOPSCurrentCapacityKey];
                NSNumber *maxCap = dict[@kIOPSMaxCapacityKey];
                if (cur && maxCap && maxCap.doubleValue > 0) {
                    s.batValid = YES;
                    double pct = (cur.doubleValue / maxCap.doubleValue) * 100.0;
                    s.socPct = (uint8_t)MIN(MAX((int)llround(pct), 0), 100);
                    NSString *state = dict[@kIOPSPowerSourceStateKey];
                    s.usbOnline = [state isEqualToString:@kIOPSACPowerValue];
                    NSNumber *charging = dict[@kIOPSIsChargingKey];
                    s.dischg = !(charging ? charging.boolValue : s.usbOnline);
                    break;
                }
            }
            CFRelease(list);
        }
        CFRelease(blob);
    }

    // Best-effort IORegistry voltage/current/temperature from ShengBattery or AppleSmartBattery
    const char *batClasses[] = { "ShengBattery", "AppleSmartBattery", "IOPMPowerSource" };
    for (const char *cls : batClasses) {
        io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(cls));
        if (!svc) continue;
        const BOOL isSheng = (strcmp(cls, "ShengBattery") == 0) || IOObjectConformsTo(svc, "ShengBattery");
        CFMutableDictionaryRef props = NULL;
        if (IORegistryEntryCreateCFProperties(svc, &props, kCFAllocatorDefault, 0) == KERN_SUCCESS && props) {
            NSDictionary *p = CFBridgingRelease(props);
            NSNumber *v = p[@"Voltage"];
            NSNumber *a = p[@"InstantAmperage"] ?: p[@"Amperage"];
            NSNumber *t = p[@"Temperature"];
            if (v) s.vbatMv = v.intValue;
            if (a) s.ibatMa = a.intValue;
            if (v && a) s.powerMw = (int32_t)((int64_t)s.vbatMv * (int64_t)s.ibatMa / 1000LL);
            if (t) {
                // ShengBattery publishes Temperature in centi-°C (0.01°C, e.g. 3930 = 39.30°C);
                // AppleSmartBattery on real Macs reports deci-Kelvin (~2930..3180).
                double tv = t.doubleValue;
                if (isSheng) {
                    if (tv >= -4000.0 && tv <= 9000.0) s.batTempC = tv / 100.0;
                } else if (tv > 2000.0) {
                    s.batTempC = (tv / 10.0) - 273.15;
                } else if (tv > 100.0) {
                    s.batTempC = tv / 100.0;
                } else if (tv > 0.0) {
                    s.batTempC = tv;
                }
            }
            if (!s.batValid && p[@"CurrentCapacity"] && p[@"MaxCapacity"]) {
                double mc = [p[@"MaxCapacity"] doubleValue];
                if (mc > 0) {
                    s.batValid = YES;
                    s.socPct = (uint8_t)MIN(MAX((int)llround([p[@"CurrentCapacity"] doubleValue] * 100.0 / mc), 0), 100);
                    s.usbOnline = [p[@"ExternalConnected"] boolValue];
                    s.dischg = ![p[@"IsCharging"] boolValue];
                }
            }
            IOObjectRelease(svc);
            break;
        }
        IOObjectRelease(svc);
    }
}

- (void)refreshIpsCacheIfNeededWithUptimeMs:(uint64_t)uptimeMs force:(BOOL)force {
    double now = CACurrentMediaTime();
    if (!force && (_ipsScanInFlight || (now - _lastIpsCheckTs) < 10.0)) return;
    _lastIpsCheckTs = now;
    auto scanBlock = ^NSDictionary *(uint64_t upMs) {
        NSString *userDir = [@"~/Library/Logs/DiagnosticReports" stringByExpandingTildeInPath];
        NSArray<NSString *> *dirs = @[ @"/Library/Logs/DiagnosticReports", userDir ?: @"" ];
        NSDate *bootEst = [NSDate dateWithTimeIntervalSinceNow:-(double)upMs / 1000.0];
        NSInteger total = 0, recent = 0;
        NSMutableArray<NSString *> *names = [NSMutableArray array];
        NSMutableSet<NSString *> *seenDirs = [NSMutableSet set];
        for (NSString *dir in dirs) {
            if (dir.length == 0 || [seenDirs containsObject:dir]) continue;
            [seenDirs addObject:dir];
            NSArray<NSString *> *items = [[NSFileManager defaultManager] contentsOfDirectoryAtPath:dir error:nil];
            for (NSString *fn in items) {
                if (![fn hasSuffix:@".ips"]) continue;
                total++;
                NSString *full = [dir stringByAppendingPathComponent:fn];
                NSDictionary *attrs = [[NSFileManager defaultManager] attributesOfItemAtPath:full error:nil];
                NSDate *mtime = attrs[NSFileModificationDate];
                if (mtime && [mtime compare:bootEst] != NSOrderedAscending) {
                    recent++;
                    [names addObject:fn];
                }
            }
        }
        return @{ @"total": @(total), @"recent": @(recent), @"names": [names copy] };
    };
    if (force) {
        NSDictionary *res = scanBlock(uptimeMs);
        _cachedTotalIps = [res[@"total"] integerValue];
        _cachedNewIps = [res[@"recent"] integerValue];
        _cachedNewIpsNames = res[@"names"] ?: @[];
        return;
    }
    _ipsScanInFlight = YES;
    __weak __typeof__(self) weakSelf = self;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        NSDictionary *res = scanBlock(uptimeMs);
        dispatch_async(dispatch_get_main_queue(), ^{
            __strong __typeof__(self) s = weakSelf;
            if (!s) return;
            s->_cachedTotalIps = [res[@"total"] integerValue];
            s->_cachedNewIps = [res[@"recent"] integerValue];
            s->_cachedNewIpsNames = res[@"names"] ?: @[];
            s->_ipsScanInFlight = NO;
        });
    });
}

- (void)sampleThermalAndClocksInto:(OPDCoreTelemetrySample *)s {
    s.thermalValid = NO;
    s.cpuPeakTempC = 0.0;
    s.gpuTempC = 0.0;
    s.thermalLevel = 0;
    s.cpuEClockMhz = 0;
    s.cpuMClockMhz = 0;
    s.cpuPClockMhz = 0;

    NSString *cpufreq = readSysctlString("kern.unixnu_cpufreq");
    if (cpufreq.length > 0) {
        const char *cf = cpufreq.UTF8String;
        int32_t tl = 0;
        if (parseIntAfterToken(cf, "thermal_level=", &tl)) {
            s.thermalLevel = tl;
        }
        const char *d0 = strstr(cf, "\nd0 ");
        const char *d1 = strstr(cf, "\nd1 ");
        const char *d2 = strstr(cf, "\nd2 ");
        int32_t khz = 0;
        if (d0 && parseIntAfterToken(d0, "state_khz=", &khz) && khz > 0) s.cpuEClockMhz = khz / 1000;
        if (d1 && parseIntAfterToken(d1, "state_khz=", &khz) && khz > 0) s.cpuMClockMhz = khz / 1000;
        if (d2 && parseIntAfterToken(d2, "state_khz=", &khz) && khz > 0) s.cpuPClockMhz = khz / 1000;
    }

    NSString *diag = readSysctlString("kern.unixnu_disp_diag");
    if (diag.length > 0) {
        const char *ds = diag.UTF8String;
        const char *thLine = strstr(ds, "[thermal]");
        if (thLine) {
            const char *nl = strchr(thLine, '\n');
            std::string line = nl ? std::string(thLine, (size_t)(nl - thLine)) : std::string(thLine);
            const char *lp = line.c_str();
            double t0 = 0, t1 = 0, t2 = 0, tss = 0, tgpu = 0;
            double peak = 0.0;
            BOOL any = NO;
            if (parseDoubleAfterToken(lp, "cpu0-2 ", &t0)) { peak = fmax(peak, t0); any = YES; }
            if (parseDoubleAfterToken(lp, "cpu3-6 ", &t1)) { peak = fmax(peak, t1); any = YES; }
            if (parseDoubleAfterToken(lp, "cpu7 ", &t2))   { peak = fmax(peak, t2); any = YES; }
            if (parseDoubleAfterToken(lp, "cpuss ", &tss)) { peak = fmax(peak, tss); any = YES; }
            if (parseDoubleAfterToken(lp, "gpu ", &tgpu))  { s.gpuTempC = tgpu; any = YES; }
            if (any) {
                s.cpuPeakTempC = peak;
                s.thermalValid = YES;
            }
        }
    }
}

- (void)sampleNow {
    OPDCoreTelemetrySample *s = [[OPDCoreTelemetrySample alloc] init];
    struct timeval boottime = {};
    size_t btSz = sizeof(boottime);
    if (sysctlbyname("kern.boottime", &boottime, &btSz, NULL, 0) == 0 && boottime.tv_sec > 0) {
        time_t now = time(NULL);
        if (now > boottime.tv_sec) s.uptimeMs = (uint64_t)(now - boottime.tv_sec) * 1000ULL;
    }

    s.displayMode = [self readDisplayMode];
    s.micSource = [self readMicSource];
    s.powerMode = [self readPowerMode];
    s.vsyncHz = [self readVsyncHz];
    [self sampleThermalAndClocksInto:s];
    [self sampleSensorsInto:s];

    if (s.vsyncHz == 60 || s.vsyncHz == 120) {
        s.dpuRefreshHz = (uint8_t)s.vsyncHz;
    } else {
        CGDisplayModeRef dm = CGDisplayCopyDisplayMode(CGMainDisplayID());
        double hz = dm ? CGDisplayModeGetRefreshRate(dm) : 120.0;
        if (dm) CGDisplayModeRelease(dm);
        s.dpuRefreshHz = (uint8_t)(hz > 1.0 ? llround(hz) : 120);
    }

    [self sampleBatteryInto:s];
    int32_t cl = [self readChargeLimit];
    s.chgLimitOn = (cl >= 60 && cl <= 95);
    s.chgLimitPct = s.chgLimitOn ? (uint8_t)cl : 80;

    double cpuTot = 0.0;
    s.cpuCoreUsage = [self sampleCpuUsageWithTotal:&cpuTot];
    s.cpuTotalUsage = cpuTot;

    double rxBps = 0.0, txBps = 0.0;
    [self sampleNetEn0Rx:&rxBps tx:&txBps];
    s.wifiRxBps = rxBps;
    s.wifiTxBps = txBps;

    [self refreshIpsCacheIfNeededWithUptimeMs:s.uptimeMs force:NO];
    s.newIpsCount = _cachedNewIps;
    s.totalIpsCount = _cachedTotalIps;

    _latestSample = s;
    _lastSampleTs = CACurrentMediaTime();

    OPDTelemetryHistoryPoint *pt = [[OPDTelemetryHistoryPoint alloc] init];
    pt.timestamp = [NSDate timeIntervalSinceReferenceDate];
    pt.powerW = fabs((double)s.powerMw) / 1000.0;
    pt.cpuUsagePct = s.cpuTotalUsage * 100.0;
    pt.wifiRxKBps = s.wifiRxBps / 1024.0;
    pt.wifiTxKBps = s.wifiTxBps / 1024.0;
    pt.socPct = (double)s.socPct;
    [_history addObject:pt];
    if (_history.count > kMaxHistoryPoints) [_history removeObjectAtIndex:0];

    if (self.onSampleUpdated) self.onSampleUpdated(_latestSample);
}

- (NSArray<OPDTelemetryHistoryPoint *> *)historyForWindowSeconds:(NSInteger)seconds {
    if (_history.count == 0) return @[];
    double cutoff = [NSDate timeIntervalSinceReferenceDate] - (double)MAX(seconds, 10);
    NSMutableArray<OPDTelemetryHistoryPoint *> *out = [NSMutableArray array];
    for (OPDTelemetryHistoryPoint *pt in _history) {
        if (pt.timestamp >= cutoff) [out addObject:pt];
    }
    return out;
}

- (int32_t)readDisplayMode {
    return readSysctlInt("kern.unixnu_babylon_display", 0);
}

- (void)runBabylonScreenArg:(NSString *)arg completion:(nullable void (^)(BOOL ok, int32_t newMode))completion {
    NSString *cmdArg = [arg copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        BOOL ok = runCommandSync(@[@"/usr/local/bin/babylon-screen", cmdArg]);
        int32_t mode = readSysctlInt("kern.unixnu_babylon_display", 0);
        dispatch_async(dispatch_get_main_queue(), ^{
            [self sampleNow];
            if (completion) completion(ok, mode);
        });
    });
}

- (int32_t)readChargeLimit {
    return readSysctlInt("kern.unixnu_charge_limit", 0);
}

- (BOOL)setChargeLimit:(int32_t)value {
    int32_t target = (value >= 60 && value <= 95) ? 80 : 0;
    if (sysctlbyname("kern.unixnu_charge_limit", NULL, NULL, &target, sizeof(target)) == 0) {
        return YES;
    }
    NSString *kv = [NSString stringWithFormat:@"kern.unixnu_charge_limit=%d", target];
    return runCommandSync(@[@"/usr/bin/sudo", @"-n", @"/usr/sbin/sysctl", @"-w", kv]);
}

- (int32_t)readMicSource {
    return readSysctlInt("kern.unixnu_babylon_mic", 1);
}

- (BOOL)setMicSource:(int32_t)value {
    if (value < 1 || value > 5) return NO;
    int32_t v = value;
    if (sysctlbyname("kern.unixnu_babylon_mic", NULL, NULL, &v, sizeof(v)) == 0) {
        return YES;
    }
    NSString *kv = [NSString stringWithFormat:@"kern.unixnu_babylon_mic=%d", v];
    return runCommandSync(@[@"/usr/bin/sudo", @"-n", @"/usr/sbin/sysctl", @"-w", kv]);
}

- (int32_t)readPowerMode {
    int32_t v = readSysctlInt("kern.unixnu_power_mode", 0);
    return (v >= 0 && v <= 2) ? v : 0;
}

- (BOOL)setPowerMode:(int32_t)mode {
    if (mode < 0 || mode > 2) return NO;
    int32_t v = mode;
    if (sysctlbyname("kern.unixnu_power_mode", NULL, NULL, &v, sizeof(v)) == 0) {
        return YES;
    }
    NSString *kv = [NSString stringWithFormat:@"kern.unixnu_power_mode=%d", v];
    return runCommandSync(@[@"/usr/bin/sudo", @"-n", @"/usr/sbin/sysctl", @"-w", kv]);
}

- (int32_t)readVsyncHz {
    int32_t v = 0;
    if (!readSysctlIntExact("kern.unixnu_vsync_hz", &v)) return 0;
    return (v == 60 || v == 120) ? v : 0;
}

static BOOL setDisplayRefreshRateForSession(int32_t targetHz) {
    CGDirectDisplayID disp = CGMainDisplayID();
    if (disp == kCGNullDirectDisplay) return NO;
    CGDisplayModeRef curMode = CGDisplayCopyDisplayMode(disp);
    if (!curMode) return NO;

    const size_t curW = CGDisplayModeGetWidth(curMode);
    const size_t curH = CGDisplayModeGetHeight(curMode);
    const size_t curPixW = CGDisplayModeGetPixelWidth(curMode);
    const size_t curPixH = CGDisplayModeGetPixelHeight(curMode);
    const double curHz = CGDisplayModeGetRefreshRate(curMode);
    CGDisplayModeRelease(curMode);

    if (fabs(curHz - (double)targetHz) < 1.5) {
        int32_t kv = 0;
        if (readSysctlIntExact("kern.unixnu_vsync_hz", &kv) && kv == targetHz) {
            return YES;
        }
    }

    NSDictionary *opts = @{ (__bridge NSString *)kCGDisplayShowDuplicateLowResolutionModes : @YES };
    CFArrayRef modes = CGDisplayCopyAllDisplayModes(disp, (__bridge CFDictionaryRef)opts);
    if (!modes) return NO;

    CGDisplayModeRef best = NULL;
    const CFIndex count = CFArrayGetCount(modes);
    for (CFIndex i = 0; i < count; ++i) {
        CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
        if (!m) continue;
        if (CGDisplayModeGetWidth(m) == curW &&
            CGDisplayModeGetHeight(m) == curH &&
            CGDisplayModeGetPixelWidth(m) == curPixW &&
            CGDisplayModeGetPixelHeight(m) == curPixH &&
            fabs(CGDisplayModeGetRefreshRate(m) - (double)targetHz) < 1.5) {
            best = m;
            break;
        }
    }

    BOOL ok = NO;
    if (best) {
        CGDisplayConfigRef cfg = NULL;
        if (CGBeginDisplayConfiguration(&cfg) == kCGErrorSuccess && cfg) {
            if (CGConfigureDisplayWithDisplayMode(cfg, disp, best, NULL) == kCGErrorSuccess) {
                // Persist via official CoreGraphics API so loginwindow (DisplayAnyUserSets) and
                // Aqua user session (DisplaySets) stay on the exact same Hz mode and never thrash
                // mode 19 <-> 17 + kCGSDisplayDidReconfigure2 timeouts during Fast User Switching.
                ok = (CGCompleteDisplayConfiguration(cfg, kCGConfigurePermanently) == kCGErrorSuccess);
            } else {
                CGCancelDisplayConfiguration(cfg);
            }
        }
    }
    CFRelease(modes);
    return ok;
}

- (BOOL)setVsyncHz:(int32_t)hz {
    if (hz != 60 && hz != 120) return NO;
    // Prefer native CoreDisplay mode switch (drives WindowServer -> setDigitalOutMode
    // -> gRuntimeVsyncHz + CVDisplayLink atomically while keeping loginwindow/session Hz aligned).
    if (setDisplayRefreshRateForSession(hz)) {
        return YES;
    }
    int32_t v = hz;
    if (sysctlbyname("kern.unixnu_vsync_hz", NULL, NULL, &v, sizeof(v)) == 0) {
        return YES;
    }
    NSString *kv = [NSString stringWithFormat:@"kern.unixnu_vsync_hz=%d", v];
    return runCommandSync(@[@"/usr/bin/sudo", @"-n", @"/usr/sbin/sysctl", @"-w", kv]);
}

- (int32_t)readAutoFold {
    int32_t v = 0;
    if (!readSysctlIntExact("kern.unixnu_babylon_auto_fold", &v)) return -1;
    return v ? 1 : 0;
}

- (BOOL)setAutoFold:(BOOL)enable {
    int32_t v = enable ? 1 : 0;
    if (sysctlbyname("kern.unixnu_babylon_auto_fold", NULL, NULL, &v, sizeof(v)) == 0) {
        return YES;
    }
    NSString *kv = [NSString stringWithFormat:@"kern.unixnu_babylon_auto_fold=%d", v];
    return runCommandSync(@[@"/usr/bin/sudo", @"-n", @"/usr/sbin/sysctl", @"-w", kv]);
}

- (BOOL)readAlsValid:(nullable BOOL *)outValid lux:(nullable int32_t *)outLux {
    NSString *str = readSysctlString("kern.unixnu_babylon_als");
    if (!str) {
        if (outValid) *outValid = NO;
        if (outLux) *outLux = -1;
        return NO;
    }
    const char *cs = str.UTF8String;
    int32_t validInt = 0;
    int32_t luxVal = -1;
    BOOL hasValid = parseIntAfterToken(cs, "valid=", &validInt);
    BOOL hasLux = parseIntAfterToken(cs, "lux=", &luxVal);
    BOOL isValid = (hasValid ? (validInt != 0) : hasLux) && luxVal >= 0 && luxVal <= 200000;
    if (outValid) *outValid = isValid;
    if (outLux) *outLux = isValid ? luxVal : -1;
    return YES;
}

- (BOOL)readHingeValid:(nullable BOOL *)outValid angleDeg:(nullable int32_t *)outDeg closed:(nullable BOOL *)outClosed {
    NSString *str = readSysctlString("kern.unixnu_babylon_hinge");
    if (!str) {
        if (outValid) *outValid = NO;
        if (outDeg) *outDeg = -1;
        if (outClosed) *outClosed = NO;
        return NO;
    }
    const char *cs = str.UTF8String;
    int32_t closedInt = 0;
    BOOL hasClosed = parseIntAfterToken(cs, "closed=", &closedInt);
    int32_t validInt = -1;
    BOOL hasValid = parseIntAfterToken(cs, "valid=", &validInt);
    int32_t rawAngle = -1;
    BOOL hasAngle = NO;
    if (parseIntAfterToken(cs, "angle_mdeg=", &rawAngle)) {
        hasAngle = (rawAngle >= 0);
        if (hasAngle) rawAngle = (rawAngle + 500) / 1000;
    } else if (parseIntAfterToken(cs, "angle=", &rawAngle)) {
        hasAngle = (rawAngle >= 0);
        if (hasAngle && rawAngle > 360) rawAngle = (rawAngle + 500) / 1000;
    }
    if (hasAngle && rawAngle > 180) rawAngle = 180;
    BOOL isValid = hasAngle && (!hasValid || validInt != 0);
    if (outValid) *outValid = isValid;
    if (outDeg) *outDeg = isValid ? rawAngle : -1;
    if (outClosed) *outClosed = hasClosed ? (closedInt != 0) : (isValid && rawAngle <= 25);
    return YES;
}

- (void)sampleSensorsInto:(OPDCoreTelemetrySample *)s {
    BOOL alsV = NO;
    int32_t lux = -1;
    s.alsSupported = [self readAlsValid:&alsV lux:&lux];
    s.alsValid = alsV;
    s.alsLux = lux;

    BOOL hV = NO;
    int32_t hDeg = -1;
    BOOL hClosed = NO;
    s.hingeSupported = [self readHingeValid:&hV angleDeg:&hDeg closed:&hClosed];
    s.hingeValid = hV;
    s.hingeAngleDeg = hDeg;
    s.hingeClosed = hClosed;

    int32_t af = [self readAutoFold];
    s.autoFoldSupported = (af >= 0);
    s.autoFoldEnabled = (af == 1);

    NSString *oStr = readSysctlString("kern.unixnu_babylon_orient");
    if (oStr) {
        s.orientSupported = YES;
        int32_t oVal = -1;
        if (parseIntAfterToken(oStr.UTF8String, "orient=", &oVal) && oVal >= 0 && oVal <= 3) {
            s.sensorOrient = oVal;
        } else {
            s.sensorOrient = -1;
        }
    } else {
        s.orientSupported = NO;
        s.sensorOrient = -1;
    }
    s.awdlActive = [self readAwdlActive];
}

static BOOL readKernelOledBrightness(float *outBrightness) {
    int32_t lvl = -1;
    if (!readSysctlIntExact("kern.unixnu_babylon_brightness", &lvl) || lvl < 0) return NO;
    if (lvl > 2047) lvl = 2047;
    float norm = 0.05f;
    if (lvl <= 0) {
        norm = 0.0f;
    } else if (lvl <= 228) {
        norm = 0.05f;
    } else {
        norm = 0.05f + 0.95f * (float)(lvl - 228) / (2047.0f - 228.0f);
    }
    if (outBrightness) *outBrightness = fminf(fmaxf(norm, 0.0f), 1.0f);
    return YES;
}

static BOOL writeKernelOledBrightness(float brightness) {
    float clamped = fminf(fmaxf(brightness, 0.05f), 1.0f);
    int32_t lvl = 228 + (int32_t)lroundf(((clamped - 0.05f) / 0.95f) * (2047.0f - 228.0f));
    if (lvl < 228) lvl = 228;
    if (lvl > 2047) lvl = 2047;
    return sysctlbyname("kern.unixnu_babylon_brightness", NULL, NULL, &lvl, sizeof(lvl)) == 0;
}

- (BOOL)readDisplayBrightness:(float *)outBrightness {
    CGDirectDisplayID mainDisp = CGMainDisplayID();
    if (CGDisplayIsBuiltin(mainDisp)) {
        DSGetBrightnessFn getFn = NULL;
        resolveDisplayServicesBrightness(&getFn, NULL);
        if (getFn) {
            float b = 0.5f;
            if (getFn(mainDisp, &b) == 0) {
                if (outBrightness) *outBrightness = fminf(fmaxf(b, 0.0f), 1.0f);
                return YES;
            }
        }
    }
    if (readKernelOledBrightness(outBrightness)) return YES;
    DSGetBrightnessFn getFn = NULL;
    resolveDisplayServicesBrightness(&getFn, NULL);
    if (!getFn) return NO;
    float b = 0.5f;
    if (getFn(mainDisp, &b) != 0) return NO;
    if (outBrightness) *outBrightness = fminf(fmaxf(b, 0.0f), 1.0f);
    return YES;
}

- (BOOL)setDisplayBrightness:(float)brightness {
    float clamped = fminf(fmaxf(brightness, 0.05f), 1.0f);
    CGDirectDisplayID mainDisp = CGMainDisplayID();
    if (CGDisplayIsBuiltin(mainDisp)) {
        DSSetBrightnessFn setFn = NULL;
        resolveDisplayServicesBrightness(NULL, &setFn);
        if (setFn && setFn(mainDisp, clamped) == 0) {
            return YES;
        }
    }
    if (writeKernelOledBrightness(clamped)) return YES;
    DSSetBrightnessFn setFn = NULL;
    resolveDisplayServicesBrightness(NULL, &setFn);
    if (!setFn) return NO;
    return setFn(mainDisp, clamped) == 0;
}

- (BOOL)readNativeAutoBrightnessEnabled:(nullable BOOL *)outEnabled {
    DSGetAlsCompFn getAls = NULL;
    resolveDisplayServicesBrightness(NULL, NULL, &getAls, NULL);
    if (!getAls) return NO;
    bool en = false;
    if (getAls(CGMainDisplayID(), &en) != 0) return NO;
    if (outEnabled) *outEnabled = en ? YES : NO;
    return YES;
}

- (BOOL)setNativeAutoBrightnessEnabled:(BOOL)enabled {
    DSSetAlsCompFn setAls = NULL;
    resolveDisplayServicesBrightness(NULL, NULL, NULL, &setAls);
    if (!setAls) return NO;
    CGDirectDisplayID displays[8];
    uint32_t count = 0;
    BOOL anyOk = NO;
    if (CGGetOnlineDisplayList(8, displays, &count) == kCGErrorSuccess && count > 0) {
        for (uint32_t i = 0; i < count; ++i) {
            if (setAls(displays[i], enabled ? true : false) == 0) anyOk = YES;
        }
    }
    if (!anyOk) {
        anyOk = (setAls(CGMainDisplayID(), enabled ? true : false) == 0);
    }
    return anyOk;
}

- (void)configureAlsBias:(double)bias startupMaxBrightness:(double)maxB startupGraceSec:(double)graceSec {
    _alsState.userBias = babylon_als::clampDouble(bias, _alsCfg.biasMin, _alsCfg.biasMax);
    _alsState.startupMaxBrightness = babylon_als::clampDouble(maxB, _alsCfg.minBrightness, _alsCfg.maxBrightness);
    _alsState.startupGraceUntil = (graceSec > 0.0) ? ([NSDate timeIntervalSinceReferenceDate] + graceSec) : 0.0;
}

- (void)notifyAlsDisplayChanged {
    babylon_als::onDisplayChanged(_alsState, (uint32_t)CGMainDisplayID());
}

- (void)resetAlsBias {
    babylon_als::resetBias(_alsState);
}

- (double)currentAlsBias {
    return _alsState.userBias;
}

- (int32_t)stepAutoBrightnessWithRawLux:(int32_t)rawLux
                   outAppliedBrightness:(nullable float *)outApplied
                         outBiasChanged:(nullable BOOL *)outBiasChanged {
    if (outBiasChanged) *outBiasChanged = NO;
    float cur = 0.35f;
    if (![self readDisplayBrightness:&cur]) return 0;
    const uint32_t dispId = (uint32_t)CGMainDisplayID();
    const double now = [NSDate timeIntervalSinceReferenceDate];
    babylon_als::AlsDecision dec = babylon_als::stepAls(_alsState, _alsCfg, (double)rawLux, (double)cur, dispId, now);
    if (outBiasChanged) *outBiasChanged = dec.biasUpdated ? YES : NO;
    if (dec.action == babylon_als::AlsAction::ApplyStep) {
        float next = (float)dec.nextBrightness;
        if ([self setDisplayBrightness:next]) {
            if (outApplied) *outApplied = next;
            return (int32_t)dec.action;
        }
        return 0;
    }
    if (outApplied) *outApplied = cur;
    return (int32_t)dec.action;
}

- (int32_t)readAirDropMode {
    CFPreferencesSynchronize(CFSTR("com.apple.sharingd"), kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPropertyListRef v = CFPreferencesCopyValue(CFSTR("DiscoverableMode"), CFSTR("com.apple.sharingd"),
                                                 kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    int32_t mode = 0;
    if (v) {
        if (CFGetTypeID(v) == CFStringGetTypeID()) {
            NSString *s = (__bridge NSString *)v;
            if ([s caseInsensitiveCompare:@"Everyone"] == NSOrderedSame) mode = 2;
            else if ([s caseInsensitiveCompare:@"Contacts Only"] == NSOrderedSame) mode = 1;
        }
        CFRelease(v);
    }
    return mode;
}

- (BOOL)setAirDropMode:(int32_t)mode {
    NSString *val = (mode == 2) ? @"Everyone" : ((mode == 1) ? @"Contacts Only" : @"Off");
    CFPreferencesSetValue(CFSTR("DiscoverableMode"), (__bridge CFStringRef)val,
                          CFSTR("com.apple.sharingd"), kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    BOOL ok = CFPreferencesSynchronize(CFSTR("com.apple.sharingd"), kCFPreferencesCurrentUser, kCFPreferencesAnyHost) ? YES : NO;
    (void)runCommandSync(@[@"/usr/bin/killall", @"sharingd"]);
    return ok;
}

- (BOOL)readAwdlActive {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return NO;
    struct ifmediareq ifmr = {};
    strlcpy(ifmr.ifm_name, "awdl0", sizeof(ifmr.ifm_name));
    BOOL active = NO;
    if (ioctl(fd, SIOCGIFMEDIA, &ifmr) == 0) {
        active = ((ifmr.ifm_status & IFM_AVALID) != 0) && ((ifmr.ifm_status & IFM_ACTIVE) != 0);
    }
    close(fd);
    return active;
}

static AudioObjectID findShengAudioDeviceId(void) {
    CFStringRef uid = CFSTR("ShengAudioDevice");
    AudioObjectID devId = kAudioObjectUnknown;
    AudioValueTranslation trans = { &uid, sizeof(uid), &devId, sizeof(devId) };
    AudioObjectPropertyAddress addr = {
        kAudioHardwarePropertyDeviceForUID,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    UInt32 sz = sizeof(trans);
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, NULL, &sz, &trans) != noErr) {
        return kAudioObjectUnknown;
    }
    return devId;
}

static constexpr AudioObjectPropertySelector kShengMicDenoiseProp = 0x6d63646eu; /* 'mcdn' */

- (int32_t)readMicDenoise {
    AudioObjectID dev = findShengAudioDeviceId();
    if (dev == kAudioObjectUnknown) return -1;
    AudioObjectPropertyAddress addr = {
        kShengMicDenoiseProp,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    if (!AudioObjectHasProperty(dev, &addr)) return -1;
    CFPropertyListRef val = NULL;
    UInt32 sz = sizeof(val);
    if (AudioObjectGetPropertyData(dev, &addr, 0, NULL, &sz, &val) != noErr || !val) return -1;
    int32_t res = 0;
    if (CFGetTypeID(val) == CFNumberGetTypeID()) {
        int iv = 0;
        if (CFNumberGetValue((CFNumberRef)val, kCFNumberIntType, &iv)) res = iv ? 1 : 0;
    } else if (CFGetTypeID(val) == CFBooleanGetTypeID()) {
        res = CFBooleanGetValue((CFBooleanRef)val) ? 1 : 0;
    }
    CFRelease(val);
    return res;
}

- (BOOL)setMicDenoise:(BOOL)enabled {
    AudioObjectID dev = findShengAudioDeviceId();
    if (dev == kAudioObjectUnknown) return NO;
    AudioObjectPropertyAddress addr = {
        kShengMicDenoiseProp,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    if (!AudioObjectHasProperty(dev, &addr)) return NO;
    int iv = enabled ? 1 : 0;
    CFPropertyListRef val = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &iv);
    if (!val) return NO;
    OSStatus st = AudioObjectSetPropertyData(dev, &addr, 0, NULL, sizeof(val), &val);
    CFRelease(val);
    return st == noErr;
}

static int gCamNotifyToken = NOTIFY_TOKEN_INVALID;

static int32_t readCameraPrefInt(CFStringRef key, int32_t fallback) {
    CFPreferencesAppSynchronize(CFSTR(BABYLON_CAM_PREF_DOMAIN));
    Boolean valid = false;
    CFIndex val = CFPreferencesGetAppIntegerValue(key, CFSTR(BABYLON_CAM_PREF_DOMAIN), &valid);
    if (valid) return (int32_t)val;
    CFPropertyListRef anyVal = CFPreferencesCopyValue(key, CFSTR(BABYLON_CAM_PREF_DOMAIN),
                                                      kCFPreferencesAnyUser, kCFPreferencesCurrentHost);
    if (anyVal) {
        int32_t out = fallback;
        if (CFGetTypeID(anyVal) == CFNumberGetTypeID()) {
            CFNumberGetValue((CFNumberRef)anyVal, kCFNumberSInt32Type, &out);
        }
        CFRelease(anyVal);
        return out;
    }
    return fallback;
}

static void publishCameraCrossUidState(void) {
    int32_t fs = readCameraPrefInt(CFSTR(BABYLON_CAM_PREF_FRONT_SENSOR), (int32_t)kBabylonCamSensorFrontInner);
    int32_t rs = readCameraPrefInt(CFSTR(BABYLON_CAM_PREF_REAR_SENSOR), (int32_t)kBabylonCamSensorRearUW);
    int32_t pm = readCameraPrefInt(CFSTR(BABYLON_CAM_PREF_TEST_PATTERN), 0);
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        (void)notify_register_check(BABYLON_CAM_NOTIFY_STATE, &gCamNotifyToken);
    });
    if (gCamNotifyToken != NOTIFY_TOKEN_INVALID) {
        const uint64_t packed = babylon_cam_pack_config_state((uint32_t)fs, (uint32_t)rs, (uint32_t)pm);
        (void)notify_set_state(gCamNotifyToken, packed);
        (void)notify_post(BABYLON_CAM_NOTIFY_STATE);
    }
}

static void writeCameraPrefAndNotify(CFStringRef key, int32_t value) {
    CFNumberRef num = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &value);
    if (num) {
        CFPreferencesSetAppValue(key, num, CFSTR(BABYLON_CAM_PREF_DOMAIN));
        CFRelease(num);
    }
    CFPreferencesAppSynchronize(CFSTR(BABYLON_CAM_PREF_DOMAIN));
    publishCameraCrossUidState();
    CFNotificationCenterPostNotification(CFNotificationCenterGetDarwinNotifyCenter(),
                                         CFSTR(BABYLON_CAM_NOTIFY_CHANGED), NULL, NULL, true);
}

static io_connect_t openBabylonCameraClient(void) {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(BABYLON_CAM_SERVICE_NAME));
    if (svc == IO_OBJECT_NULL) return IO_OBJECT_NULL;
    io_connect_t conn = IO_OBJECT_NULL;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), BABYLON_CAM_USERCLIENT_TYPE, &conn);
    IOObjectRelease(svc);
    return (kr == KERN_SUCCESS) ? conn : IO_OBJECT_NULL;
}

- (BOOL)readCameraFrontAutoFold {
    int32_t v = readCameraPrefInt((__bridge CFStringRef)kBabylonCamPrefFrontAutoFold, 1);
    return v != 0;
}

- (BOOL)setCameraFrontAutoFold:(BOOL)enabled {
    _camFrontAutoFold = enabled;
    int32_t iv = enabled ? 1 : 0;
    CFNumberRef num = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &iv);
    if (num) {
        CFPreferencesSetAppValue((__bridge CFStringRef)kBabylonCamPrefFrontAutoFold,
                                 num, CFSTR(BABYLON_CAM_PREF_DOMAIN));
        CFRelease(num);
    }
    CFPreferencesAppSynchronize(CFSTR(BABYLON_CAM_PREF_DOMAIN));
    if (enabled) {
        [self syncCameraFrontForCurrentFoldState:NO];
    }
    return YES;
}

- (void)applyCameraFrontSensorInternal:(int32_t)sensorId {
    writeCameraPrefAndNotify(CFSTR(BABYLON_CAM_PREF_FRONT_SENSOR), sensorId);
    io_connect_t conn = openBabylonCameraClient();
    if (conn != IO_OBJECT_NULL) {
        BabylonCamSensorConfig cfg = {BABYLON_CAM_ABI_VERSION, (uint32_t)sensorId};
        BabylonCamDeviceInfo outInfo = {};
        size_t sz = sizeof(outInfo);
        (void)IOConnectCallStructMethod(conn, kBabylonCamSelSetSensor, &cfg, sizeof(cfg), &outInfo, &sz);
        IOServiceClose(conn);
    }
    if (self.onCameraFrontSensorChanged) {
        self.onCameraFrontSensorChanged(sensorId, _camFrontAutoFold);
    }
}

- (int32_t)syncCameraFrontForCurrentFoldState:(BOOL)forcePublish {
    BOOL hingeValid = NO;
    int32_t deg = -1;
    BOOL hingeClosed = NO;
    (void)[self readHingeValid:&hingeValid angleDeg:&deg closed:&hingeClosed];
    int32_t dispMode = readSysctlInt("kern.unixnu_babylon_display", _lastObservedDisplayMode);

    int32_t frontMode = _camFrontAutoFold
        ? kBabylonCamFrontModeAuto
        : readCameraPrefInt(CFSTR(BABYLON_CAM_PREF_FRONT_SENSOR), (int32_t)kBabylonCamSensorFrontInner);

    int32_t target = (int32_t)kBabylonCamSensorFrontInner;
    int changed = babylon_cam_fold_tracker_step(&_camFoldTracker,
                                                frontMode,
                                                hingeValid ? 1 : 0,
                                                hingeClosed ? 1 : 0,
                                                dispMode,
                                                &target);
    if (changed || forcePublish) {
        _camFoldTracker.lastPublishedSensor = target;
        [self applyCameraFrontSensorInternal:target];
    }
    return target;
}

- (NSDictionary<NSString *, id> *)readCameraStatus {
    _camFrontAutoFold = [self readCameraFrontAutoFold];
    int32_t frontSensor = readCameraPrefInt(CFSTR(BABYLON_CAM_PREF_FRONT_SENSOR), (int32_t)kBabylonCamSensorFrontInner);
    if (frontSensor != (int32_t)kBabylonCamSensorFrontInner && frontSensor != (int32_t)kBabylonCamSensorFrontOuter) {
        frontSensor = (int32_t)kBabylonCamSensorFrontInner;
    }
    int32_t rearSensor = readCameraPrefInt(CFSTR(BABYLON_CAM_PREF_REAR_SENSOR), (int32_t)kBabylonCamSensorRearUW);
    if (rearSensor < (int32_t)kBabylonCamSensorRearMain || rearSensor >= (int32_t)kBabylonCamSensorCount) {
        rearSensor = (int32_t)kBabylonCamSensorRearUW;
    }
    int32_t patternMode = readCameraPrefInt(CFSTR(BABYLON_CAM_PREF_TEST_PATTERN), 0);
    if (patternMode < 0 || patternMode > 2) patternMode = 0;

    BOOL kernelPresent = NO;
    int32_t hwLevel = 0;
    int32_t streamState = 0;
    NSString *diag = @"";

    io_connect_t conn = openBabylonCameraClient();
    if (conn != IO_OBJECT_NULL) {
        BabylonCamDeviceInfo info = {};
        size_t infoSz = sizeof(info);
        if (IOConnectCallStructMethod(conn, kBabylonCamSelGetInfo, NULL, 0, &info, &infoSz) == KERN_SUCCESS &&
            infoSz == sizeof(info) && info.version == BABYLON_CAM_ABI_VERSION) {
            kernelPresent = YES;
            hwLevel = (int32_t)info.hwLevel;
            streamState = (int32_t)info.streamState;
            char buf[sizeof(info.diagSummary) + 1];
            memcpy(buf, info.diagSummary, sizeof(info.diagSummary));
            buf[sizeof(info.diagSummary)] = '\0';
            diag = [NSString stringWithUTF8String:buf] ?: @"";
        }
        IOServiceClose(conn);
    }

    BOOL appInstalled = [[NSFileManager defaultManager] fileExistsAtPath:@"/Applications/BabylonCamera.app"];
    /* Keep notifyd state synced whenever uid 501 inspects status so _cmiodalassistants (uid 262) sees it */
    publishCameraCrossUidState();
    return @{
        @"kernelPresent": @(kernelPresent),
        @"hwLevel": @(hwLevel),
        @"streamState": @(streamState),
        @"diagSummary": diag,
        @"appInstalled": @(appInstalled),
        @"frontAutoFold": @(_camFrontAutoFold),
        @"frontSensor": @(frontSensor),
        @"rearSensor": @(rearSensor),
        @"testPatternMode": @(patternMode),
    };
}

- (BOOL)setCameraFrontSensor:(int32_t)sensorId {
    if (sensorId != (int32_t)kBabylonCamSensorFrontInner && sensorId != (int32_t)kBabylonCamSensorFrontOuter) {
        return NO;
    }
    /* Manual lens pin disables Auto Follow-Fold */
    (void)[self setCameraFrontAutoFold:NO];
    _camFoldTracker.lastPublishedSensor = sensorId;
    [self applyCameraFrontSensorInternal:sensorId];
    return YES;
}

- (BOOL)setCameraRearSensor:(int32_t)sensorId {
    if (sensorId < (int32_t)kBabylonCamSensorRearMain || sensorId >= (int32_t)kBabylonCamSensorCount) {
        return NO;
    }
    writeCameraPrefAndNotify(CFSTR(BABYLON_CAM_PREF_REAR_SENSOR), sensorId);
    io_connect_t conn = openBabylonCameraClient();
    if (conn != IO_OBJECT_NULL) {
        BabylonCamSensorConfig cfg = {BABYLON_CAM_ABI_VERSION, (uint32_t)sensorId};
        BabylonCamDeviceInfo outInfo = {};
        size_t sz = sizeof(outInfo);
        (void)IOConnectCallStructMethod(conn, kBabylonCamSelSetSensor, &cfg, sizeof(cfg), &outInfo, &sz);
        IOServiceClose(conn);
    }
    return YES;
}

- (BOOL)setCameraTestPatternMode:(int32_t)mode {
    if (mode < 0 || mode > 2) return NO;
    writeCameraPrefAndNotify(CFSTR(BABYLON_CAM_PREF_TEST_PATTERN), mode);
    return YES;
}

- (NSDictionary<NSString *, id> *)readUsbOtgStatus {
    int32_t intMode = -1;
    int32_t exactInt = 0;
    if (readSysctlIntExact("kern.unixnu_babylon_otg", &exactInt) && babylon_otg_mode_is_valid(exactInt)) {
        intMode = exactInt;
    }
    NSString *raw = readSysctlString("kern.unixnu_babylon_otg");
    if (!raw || raw.length == 0 || intMode >= 0) {
        NSString *aux = readSysctlString("kern.unixnu_babylon_otg_status");
        if (aux.length > 0) raw = aux;
    }
    BabylonUsbOtgState st;
    babylon_otg_parse_status(raw ? raw.UTF8String : NULL, intMode, &st);
    return @{
        @"available": @(st.available != 0),
        @"mode": @(st.mode),
        @"hostActive": @(st.hostActive != 0),
        @"peripheralConnected": @(st.peripheralConnected != 0),
        @"dfpHostConnected": @(st.dfpHostConnected != 0),
        @"vbusMv": @(st.vbusMv),
        @"vbusMa": @(st.vbusMa),
        @"idleSec": @(st.idleSec),
        @"idleTimeoutSec": @(st.idleTimeoutSec),
        @"faultCode": @(st.faultCode),
        @"raw": raw ?: @"",
    };
}

- (BOOL)setUsbOtgMode:(int32_t)mode {
    if (!babylon_otg_mode_is_valid(mode)) return NO;
    int32_t v = mode;
    if (sysctlbyname("kern.unixnu_babylon_otg", NULL, NULL, &v, sizeof(v)) == 0) {
        return YES;
    }
    char strBuf[4];
    snprintf(strBuf, sizeof(strBuf), "%d", (int)mode);
    if (sysctlbyname("kern.unixnu_babylon_otg", NULL, NULL, strBuf, strlen(strBuf) + 1) == 0) {
        return YES;
    }
    NSString *arg = [NSString stringWithFormat:@"kern.unixnu_babylon_otg=%d", (int)mode];
    return runCommandSync(@[@"/usr/bin/sudo", @"-n", @"/usr/sbin/sysctl", @"-w", arg]);
}

static NSString *extractKvToken(const char *raw, const char *key) {
    if (!raw || !key) return @"";
    const size_t klen = strlen(key);
    const char *p = raw;
    while ((p = strstr(p, key)) != NULL) {
        if ((p == raw || p[-1] == ' ' || p[-1] == '(' || p[-1] == ',') && p[klen] == '=') {
            const char *v = p + klen + 1;
            const char *e = v;
            while (*e && *e != ' ' && *e != '\n' && *e != '\r') e++;
            return [[NSString alloc] initWithBytes:v length:(NSUInteger)(e - v) encoding:NSUTF8StringEncoding] ?: @"";
        }
        p += klen;
    }
    return @"";
}

static BOOL checkEn1HasIpv4(NSString * _Nullable *outIfName) {
    struct ifaddrs *ifap = NULL;
    if (getifaddrs(&ifap) != 0 || !ifap) return NO;
    BOOL found = NO;
    for (struct ifaddrs *ifa = ifap; ifa; ifa = ifa->ifa_next) {
        if (!ifa->ifa_name || !ifa->ifa_addr) continue;
        if (strcmp(ifa->ifa_name, "en1") != 0) continue;
        if (ifa->ifa_addr->sa_family == AF_INET && (ifa->ifa_flags & IFF_UP)) {
            found = YES;
            if (outIfName) *outIfName = @"en1";
            break;
        }
    }
    freeifaddrs(ifap);
    return found;
}

- (NSDictionary<NSString *, id> *)readCellularStatus {
    NSString *raw = readSysctlString("kern.unixnu_babylon_modem");
    BOOL available = (raw != nil && raw.length > 0);
    int stage = 0;
    int dms = -1;
    int nasState = -1, rat = 0, mcc = 0, mnc = 0, rsrp = -999;
    int uimCards = -1, slot0 = -1, app0 = -1, slot1 = -1, app1 = -1;
    int nicCreated = 0, nicUp = 0;
    unsigned int txPkts = 0, rxPkts = 0;
    int mtu = 0;
    NSString *imei = @"", *ip = @"", *gw = @"", *mask = @"", *dns = @"", *note = @"";

    if (available) {
        const char *cs = raw.UTF8String;
        const char *p = NULL;
        if ((p = strstr(cs, "st="))) stage = atoi(p + 3);
        if ((p = strstr(cs, "dms="))) dms = atoi(p + 4);
        if ((p = strstr(cs, "uim="))) {
            sscanf(p + 4, "%d(%d/%d,%d/%d)", &uimCards, &slot0, &app0, &slot1, &app1);
        }
        if ((p = strstr(cs, "nas="))) {
            sscanf(p + 4, "%d(rat=%d,%d-%d,rsrp=%d", &nasState, &rat, &mcc, &mnc, &rsrp);
        }
        if ((p = strstr(cs, "nic="))) {
            sscanf(p + 4, "%d/%d", &nicCreated, &nicUp);
        }
        if ((p = strstr(cs, "tx="))) {
            unsigned int d1 = 0, d2 = 0;
            sscanf(p + 3, "%u/%u/%u", &txPkts, &d1, &d2);
        }
        if ((p = strstr(cs, "rx="))) {
            unsigned int d1 = 0, d2 = 0;
            sscanf(p + 3, "%u/%u/%u", &rxPkts, &d1, &d2);
        }
        if ((p = strstr(cs, "mtu="))) mtu = atoi(p + 4);
        imei = extractKvToken(cs, "imei");
        ip   = extractKvToken(cs, "ip");
        gw   = extractKvToken(cs, "gw");
        mask = extractKvToken(cs, "mask");
        dns  = extractKvToken(cs, "dns");
        note = extractKvToken(cs, "note");
        if ([imei isEqualToString:@"-"]) imei = @"";
        if ([ip isEqualToString:@"-"]) ip = @"";
        if ([gw isEqualToString:@"-"]) gw = @"";
        if ([mask isEqualToString:@"-"]) mask = @"";
        if ([dns isEqualToString:@"-"]) dns = @"";
    }

    NSString *ifName = @"en1";
    BOOL en1Up = checkEn1HasIpv4(&ifName);
    BOOL simReady = (app0 == 7 || app1 == 7);
    BOOL helperPresent = [[NSFileManager defaultManager] isExecutableFileAtPath:@"/usr/local/bin/babylon-5g"];
    BOOL defRoute = en1Up && [[NSFileManager defaultManager] fileExistsAtPath:@"/tmp/babylon-5g-default-active"];

    return @{
        @"available": @(available),
        @"helperPresent": @(helperPresent),
        @"stage": @(stage),
        @"dms": @(dms),
        @"nasState": @(nasState),
        @"rat": @(rat),
        @"mcc": @(mcc),
        @"mnc": @(mnc),
        @"rsrp": @(rsrp),
        @"simReady": @(simReady),
        @"imei": imei,
        @"nicUp": @(nicUp != 0),
        @"en1Up": @(en1Up),
        @"defaultRoute": @(defRoute),
        @"ip": ip,
        @"gw": gw,
        @"mask": mask,
        @"dns": dns,
        @"mtu": @(mtu),
        @"txPkts": @(txPkts),
        @"rxPkts": @(rxPkts),
        @"note": note,
        @"raw": raw ?: @"",
    };
}

- (BOOL)runCellularAction:(NSString *)action {
    NSArray<NSString *> *args = nil;
    if ([action isEqualToString:@"up"]) {
        args = @[@"/usr/bin/sudo", @"-n", @"/usr/local/bin/babylon-5g", @"up"];
    } else if ([action isEqualToString:@"up-default"]) {
        args = @[@"/usr/bin/sudo", @"-n", @"/usr/local/bin/babylon-5g", @"up", @"--default-route"];
    } else if ([action isEqualToString:@"down"]) {
        args = @[@"/usr/bin/sudo", @"-n", @"/usr/local/bin/babylon-5g", @"down"];
    } else if ([action isEqualToString:@"stop"]) {
        args = @[@"/usr/bin/sudo", @"-n", @"/usr/local/bin/babylon-5g", @"stop"];
    } else if ([action isEqualToString:@"query"]) {
        args = @[@"/usr/bin/sudo", @"-n", @"/usr/local/bin/babylon-5g", @"query"];
    } else if ([action isEqualToString:@"route-5g"]) {
        args = @[@"/usr/bin/sudo", @"-n", @"/usr/local/bin/babylon-5g", @"route-5g"];
    } else if ([action isEqualToString:@"route-wifi"]) {
        args = @[@"/usr/bin/sudo", @"-n", @"/usr/local/bin/babylon-5g", @"route-wifi"];
    } else {
        return NO;
    }
    return runCommandSync(args);
}

- (BOOL)readRebootTargetSupported {
    size_t sz = 0;
    return sysctlbyname("kern.unixnu_babylon_reboot", NULL, &sz, NULL, 0) == 0;
}

- (BOOL)triggerRebootTarget:(NSString *)target errorMessage:(NSString *_Nullable *_Nullable)outError {
    const char *cs = target.UTF8String;
    if (!babylon_reboot_target_is_valid(cs)) {
        if (outError) *outError = @"非法的重启目标参数。";
        return NO;
    }
    if (![self readRebootTargetSupported]) {
        if (outError) *outError = @"当前内核未导出 kern.unixnu_babylon_reboot（需升级至 RC6 双系统内核后方可使用一键切回 HyperOS）。";
        return NO;
    }
    sync();
    usleep(200000);
    if (sysctlbyname("kern.unixnu_babylon_reboot", NULL, NULL, (void *)cs, strlen(cs) + 1) == 0) {
        return YES;
    }
    NSString *arg = [NSString stringWithFormat:@"kern.unixnu_babylon_reboot=%@", target];
    if (runCommandSync(@[@"/usr/bin/sudo", @"-n", @"/usr/sbin/sysctl", @"-w", arg])) {
        return YES;
    }
    if (outError) *outError = @"写入 kern.unixnu_babylon_reboot 失败（权限不足或内核拒绝）。";
    return NO;
}

- (BOOL)triggerReboot {
    sync();
    usleep(200000);
    return runCommandSync(@[@"/usr/bin/sudo", @"-n", @"/sbin/reboot"]);
}

- (nullable NSString *)exportSanitizedReportWithError:(NSError *_Nullable *_Nullable)error {
    [self sampleNow];
    [self refreshIpsCacheIfNeededWithUptimeMs:_latestSample.uptimeMs force:YES];

    NSDateFormatter *df = [[NSDateFormatter alloc] init];
    df.dateFormat = @"yyyyMMdd-HHmmss";
    NSString *stamp = [df stringFromDate:[NSDate date]];
    NSString *desktop = [NSSearchPathForDirectoriesInDomains(NSDesktopDirectory, NSUserDomainMask, YES) firstObject] ?: @"/tmp";
    NSString *base = [desktop stringByAppendingPathComponent:[NSString stringWithFormat:@"babylon-hw-report-%@", stamp]];
    NSString *jsonPath = [base stringByAppendingString:@".json"];
    NSString *mdPath = [base stringByAppendingString:@".md"];

    OPDCoreTelemetrySample *s = _latestSample;
    NSDictionary *payload = @{
        @"generatedAt": stamp,
        @"device": @"Xiaomi MIX Fold 3 (babylon)",
        @"uptimeMs": @(s.uptimeMs),
        @"displayMode": @(s.displayMode),
        @"refreshHz": @(s.dpuRefreshHz),
        @"micSource": @(s.micSource),
        @"powerMode": @(s.powerMode),
        @"cpuPeakTempC": @(s.cpuPeakTempC),
        @"gpuTempC": @(s.gpuTempC),
        @"thermalLevel": @(s.thermalLevel),
        @"cpuPClockMhz": @(s.cpuPClockMhz),
        @"cpuTotalPct": @(s.cpuTotalUsage * 100.0),
        @"socPct": @(s.socPct),
        @"usbOnline": @(s.usbOnline),
        @"chgLimitOn": @(s.chgLimitOn),
        @"chgLimitPct": @(s.chgLimitPct),
        @"wifiRxKBps": @(s.wifiRxBps / 1024.0),
        @"wifiTxKBps": @(s.wifiTxBps / 1024.0),
        @"newIpsCount": @(_cachedNewIps),
        @"newIpsFiles": _cachedNewIpsNames ?: @[]
    };
    NSData *jdata = [NSJSONSerialization dataWithJSONObject:payload options:NSJSONWritingPrettyPrinted error:error];
    if (!jdata || ![jdata writeToFile:jsonPath options:NSDataWritingAtomic error:error]) return nil;

    NSMutableString *md = [NSMutableString string];
    [md appendFormat:@"# Xiaomi MIX Fold 3 (babylon) 体检报告 (%@)\n\n", stamp];
    [md appendFormat:@"- **Uptime**: %.1f s | **Display Mode**: `%d` (`%u Hz`) | **New .ips**: `%ld`\n",
                     s.uptimeMs / 1000.0, s.displayMode, s.dpuRefreshHz, (long)_cachedNewIps];
    [md appendFormat:@"- **CPU**: `%.1f%%` | **Battery**: `%u%%` (USB=%u, limit=%s %u%%) | **Mic**: `%d`\n",
                     s.cpuTotalUsage * 100.0, s.socPct, s.usbOnline, s.chgLimitOn ? "ON" : "OFF", s.chgLimitPct, s.micSource];
    if (![md writeToFile:mdPath atomically:YES encoding:NSUTF8StringEncoding error:error]) return nil;
    return base;
}

@end
