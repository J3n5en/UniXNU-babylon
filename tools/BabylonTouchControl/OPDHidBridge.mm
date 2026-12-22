// SPDX-License-Identifier: BSD-2-Clause-Patent
// BabylonTouchControl HID Bridge:
//   - Seamless Vendor Control HID Report ID 6 & 7 support when Wave 2A kernel exposes UsagePage 0xFF00/0x01
//   - Zero-reboot USB HID Usage -> macOS CGKeyCode + CGEventPost(.cghidEventTap) fallback when !_hidConnected
//   - Bidirectional macOS Trackpad preference sync & Control Center Widget state sync
//   - NEVER modifies /Library/Preferences/com.apple.windowserver.displays.plist (preserves outer touch UUID!)

#import "OPDHidBridge.h"
#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <Carbon/Carbon.h>
#import <CoreGraphics/CoreGraphics.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/IOMessage.h>
#import <IOKit/hid/IOHIDManager.h>
#import <CoreFoundation/CoreFoundation.h>

#include <dlfcn.h>
#include <math.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <string>
#include <vector>
#include "Opd2515TouchGesture.h"
#include "Opd2515KbdProto.h"

extern "C" void opd_reload_control_center(void);

typedef CGError (*SLSSetDisplayRotationFn)(CGDirectDisplayID display, uint32_t rotation);
static CGError callSLSSetDisplayRotation(CGDirectDisplayID d, uint32_t deg) {
    static SLSSetDisplayRotationFn fn = NULL;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void *h = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY);
        if (h) fn = (SLSSetDisplayRotationFn)dlsym(h, "SLSSetDisplayRotation");
    });
    if (!fn) return kCGErrorNotImplemented;
    return fn(d, deg);
}

static int32_t readCurrentDisplayRotationDeg(void) {
    double r = CGDisplayRotation(CGMainDisplayID());
    return (int32_t)opd2515_kbd::normalizeRotationDeg((int)llround(r));
}

static BOOL isInnerDisplayActiveForAutoRotate(void) {
    CGDirectDisplayID mainId = CGMainDisplayID();
    if (!CGDisplayIsBuiltin(mainId)) return NO;
    int32_t dispMode = 0;
    size_t sz = sizeof(dispMode);
    if (sysctlbyname("kern.unixnu_babylon_display", &dispMode, &sz, NULL, 0) == 0) {
        if (dispMode == 1) return NO; // outer-only mode: never auto-rotate outer screen
    }
    return YES;
}

static BOOL parseSysctlIntToken(const char *haystack, const char *token, int32_t *outVal) {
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

static BOOL readBabylonOrientSysctl(int32_t *outOrient, uint32_t *outSeq, BOOL *outSupported) {
    char buf[256] = {0};
    size_t sz = sizeof(buf) - 1;
    if (sysctlbyname("kern.unixnu_babylon_orient", buf, &sz, NULL, 0) != 0) {
        if (outSupported) *outSupported = NO;
        return NO;
    }
    if (outSupported) *outSupported = YES;
    buf[sz] = '\0';
    int32_t valid = 1;
    if (parseSysctlIntToken(buf, "valid=", &valid) && valid == 0) {
        return NO;
    }
    int32_t orient = -1;
    if (!parseSysctlIntToken(buf, "orient=", &orient) || orient < 0 || orient > 3) {
        return NO;
    }
    int32_t seq = 0;
    (void)parseSysctlIntToken(buf, "seq=", &seq);
    if (outOrient) *outOrient = orient;
    if (outSeq) *outSeq = (seq > 0) ? (uint32_t)seq : 0u;
    return YES;
}

static BOOL isSessionOnConsole(void) {
    NSDictionary *sess = CFBridgingRelease(CGSessionCopyCurrentDictionary());
    if (!sess) return YES;
    NSNumber *onCon = sess[(__bridge NSString *)kCGSessionOnConsoleKey];
    if (!onCon) return YES;
    return onCon.boolValue;
}

typedef void (*CoreDockSendNotifFn)(CFStringRef notification, void *unused);
static void sendCoreDockNotification(CFStringRef notif) {
    static CoreDockSendNotifFn fn = NULL;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void *h = dlopen("/System/Library/Frameworks/ApplicationServices.framework/ApplicationServices", RTLD_LAZY);
        if (h) fn = (CoreDockSendNotifFn)dlsym(h, "CoreDockSendNotification");
    });
    if (fn && notif) fn(notif, NULL);
}

// -----------------------------------------------------------------------------
// USB HID Usage Page 0x07 -> macOS ANSI CGKeyCode lookup table (zero-reboot fallback)
// -----------------------------------------------------------------------------
static int hidUsageToCGKeyCode(uint8_t usage) {
    switch (usage) {
        case 0x04: return 0x00; // a
        case 0x05: return 0x0B; // b
        case 0x06: return 0x08; // c
        case 0x07: return 0x02; // d
        case 0x08: return 0x0E; // e
        case 0x09: return 0x03; // f
        case 0x0A: return 0x05; // g
        case 0x0B: return 0x04; // h
        case 0x0C: return 0x22; // i
        case 0x0D: return 0x26; // j
        case 0x0E: return 0x28; // k
        case 0x0F: return 0x25; // l
        case 0x10: return 0x2E; // m
        case 0x11: return 0x2D; // n
        case 0x12: return 0x1F; // o
        case 0x13: return 0x23; // p
        case 0x14: return 0x0C; // q
        case 0x15: return 0x0F; // r
        case 0x16: return 0x01; // s
        case 0x17: return 0x11; // t
        case 0x18: return 0x20; // u
        case 0x19: return 0x09; // v
        case 0x1A: return 0x0D; // w
        case 0x1B: return 0x07; // x
        case 0x1C: return 0x10; // y
        case 0x1D: return 0x06; // z

        case 0x1E: return 0x12; // 1
        case 0x1F: return 0x13; // 2
        case 0x20: return 0x14; // 3
        case 0x21: return 0x15; // 4
        case 0x22: return 0x17; // 5
        case 0x23: return 0x16; // 6
        case 0x24: return 0x1A; // 7
        case 0x25: return 0x1C; // 8
        case 0x26: return 0x19; // 9
        case 0x27: return 0x1D; // 0

        case 0x28: return 0x24; // Return
        case 0x29: return 0x35; // Escape
        case 0x2A: return 0x33; // Backspace (Delete)
        case 0x2B: return 0x30; // Tab
        case 0x2C: return 0x31; // Space
        case 0x2D: return 0x1B; // -
        case 0x2E: return 0x18; // =
        case 0x2F: return 0x21; // [
        case 0x30: return 0x1E; // ]
        case 0x31: return 0x2A; // backslash
        case 0x33: return 0x29; // ;
        case 0x34: return 0x27; // '
        case 0x35: return 0x32; // `
        case 0x36: return 0x2B; // ,
        case 0x37: return 0x2F; // .
        case 0x38: return 0x2C; // /
        case 0x39: return 0x39; // CapsLock

        case 0x3A: return 0x7A; // F1
        case 0x3B: return 0x78; // F2
        case 0x3C: return 0x63; // F3
        case 0x3D: return 0x76; // F4
        case 0x3E: return 0x60; // F5
        case 0x3F: return 0x61; // F6
        case 0x40: return 0x62; // F7
        case 0x41: return 0x64; // F8
        case 0x42: return 0x65; // F9
        case 0x43: return 0x6D; // F10
        case 0x44: return 0x67; // F11
        case 0x45: return 0x6F; // F12

        case 0x4A: return 0x73; // Home
        case 0x4B: return 0x74; // PageUp
        case 0x4C: return 0x75; // ForwardDelete
        case 0x4D: return 0x77; // End
        case 0x4E: return 0x79; // PageDown
        case 0x4F: return 0x7C; // RightArrow
        case 0x50: return 0x7B; // LeftArrow
        case 0x51: return 0x7D; // DownArrow
        case 0x52: return 0x7E; // UpArrow
        default:   return -1;
    }
}

static CGEventFlags hidModsToCGFlags(uint8_t mods) {
    CGEventFlags f = 0;
    if (mods & (opd2515_kbd::kModLCtrl  | opd2515_kbd::kModRCtrl))  f |= kCGEventFlagMaskControl;
    if (mods & (opd2515_kbd::kModLShift | opd2515_kbd::kModRShift)) f |= kCGEventFlagMaskShift;
    if (mods & (opd2515_kbd::kModLOpt   | opd2515_kbd::kModROpt))   f |= kCGEventFlagMaskAlternate;
    if (mods & (opd2515_kbd::kModLCmd   | opd2515_kbd::kModRCmd))   f |= kCGEventFlagMaskCommand;
    return f;
}

static NSString *const kDomainApp        = @"org.unixnu.BabylonTouchControl";
static NSString *const kDomainMultitouch = @"com.apple.AppleMultitouchTrackpad";
static NSString *const kNotifSetMode        = @"org.unixnu.opdtouch.SetMode";
static NSString *const kNotifTogglePanel    = @"org.unixnu.opdtouch.TogglePanel";
static NSString *const kNotifSetRotation    = @"org.unixnu.opdtouch.SetRotation";
static NSString *const kNotifToggleRotLock  = @"org.unixnu.opdtouch.ToggleRotationLock";
static NSString *const kNotifSetAutoRotate  = @"org.unixnu.opdtouch.SetAutoRotate";
static NSString *const kNotifSetDynVol      = @"org.unixnu.opdtouch.SetDynamicVolume";
static NSString *const kNotifSetRotAnim     = @"org.unixnu.opdtouch.SetRotationAnimation";
static NSString *const kNotifOrientDidChg   = @"org.unixnu.opdtouch.OrientationDidChange";
static NSString *const kStateFilePath       = @"/tmp/babylon_touch_mode.txt";
static NSString *const kControlStatePath    = @"/tmp/babylon_control_state.json";
static NSString *const kNotifControlAction  = @"org.unixnu.opdtouch.ControlAction";
static NSString *const kRotStateFilePath    = @"/tmp/babylon_display_rot.txt";

@implementation OPDTouchBridge {
    IOHIDManagerRef       _hidMgr;
    IOHIDDeviceRef        _ctrlDev;
    IOHIDManagerRef       _extKbdMgr;
    NSMutableSet<NSValue *> *_extKbdSet;
    IONotificationPortRef _notifyPort;
    io_object_t           _interestNotif;
    io_service_t          _ctrlService;
    NSTimer              *_pollTimer;
    NSTimer              *_orientTimer;
    BOOL                  _orientSysctlPresent;
    BOOL                  _pausedForSleep;

    uint32_t _mode;
    uint32_t _modeSeq;
    uint32_t _lastActionSeq;
    int32_t  _imuOrient;
    uint32_t _imuOrientSeq;
    int32_t  _displayRotDeg;
    dispatch_queue_t _hidIoQueue;
    BOOL     _rotationAnimation;
    BOOL     _rotationInFlight;
    BOOL     _hidConnected;
    BOOL     _hasExternalHardwareKeyboard;
    BOOL     _suppressPrefLoop;
    opd2515_touch::GestureConfig _cfg;

    // CGEvent / kernel HID held-key tracker (accessed strictly on _hidIoQueue)
    uint8_t  _cgHeldMods;
    uint8_t  _cgHeldKeys[opd2515_kbd::kKbdMaxKeys];
    BOOL     _hidKbdActive;
}

static void onServiceInterest(void *refcon, io_service_t service, uint32_t messageType, void *messageArgument) {
    (void)service; (void)messageArgument;
    if (messageType == kIOMessageServicePropertyChange) {
        OPDTouchBridge *self = (__bridge OPDTouchBridge *)refcon;
        dispatch_async(dispatch_get_main_queue(), ^{
            [self handleKernelModePropertyChange];
        });
    }
}

static void onHidDeviceMatched(void *ctx, IOReturn res, void *sender, IOHIDDeviceRef dev) {
    (void)res; (void)sender;
    OPDTouchBridge *self = (__bridge OPDTouchBridge *)ctx;
    [self attachControlDevice:dev];
}

static void onHidDeviceRemoved(void *ctx, IOReturn res, void *sender, IOHIDDeviceRef dev) {
    (void)res; (void)sender;
    OPDTouchBridge *self = (__bridge OPDTouchBridge *)ctx;
    if (self->_ctrlDev == dev) {
        self->_ctrlDev = NULL;
        self->_hidConnected = NO;
        [self notifyStateChanged];
    }
}

static BOOL isSelfVirtualKeyboard(IOHIDDeviceRef dev) {
    if (!dev) return YES;
    CFTypeRef vidRef = IOHIDDeviceGetProperty(dev, CFSTR(kIOHIDVendorIDKey));
    CFTypeRef pidRef = IOHIDDeviceGetProperty(dev, CFSTR(kIOHIDProductIDKey));
    int vid = 0, pid = 0;
    if (vidRef && CFGetTypeID(vidRef) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)vidRef, kCFNumberIntType, &vid);
    if (pidRef && CFGetTypeID(pidRef) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)pidRef, kCFNumberIntType, &pid);
    if (vid == 0x0627 && pid == 0x0001) return YES;
    // Exclude synthetic kernel virtual HID probes (e.g. "Offline HID input probe" VID=0 PID=0 Transport="Virtual")
    if (vid == 0 && pid == 0) return YES;
    CFTypeRef transRef = IOHIDDeviceGetProperty(dev, CFSTR(kIOHIDTransportKey));
    if (transRef && CFGetTypeID(transRef) == CFStringGetTypeID()) {
        if (CFStringCompare((CFStringRef)transRef, CFSTR("Virtual"), kCFCompareCaseInsensitive) == kCFCompareEqualTo) {
            return YES;
        }
    }
    CFTypeRef prodRef = IOHIDDeviceGetProperty(dev, CFSTR(kIOHIDProductKey));
    if (prodRef && CFGetTypeID(prodRef) == CFStringGetTypeID()) {
        CFRange r1 = CFStringFind((CFStringRef)prodRef, CFSTR("Virtual Keyboard"), kCFCompareCaseInsensitive);
        if (r1.location != kCFNotFound) return YES;
        CFRange r2 = CFStringFind((CFStringRef)prodRef, CFSTR("UniXNU"), kCFCompareCaseInsensitive);
        if (r2.location != kCFNotFound) return YES;
        CFRange r3 = CFStringFind((CFStringRef)prodRef, CFSTR("Offline HID"), kCFCompareCaseInsensitive);
        if (r3.location != kCFNotFound) return YES;
        CFRange r4 = CFStringFind((CFStringRef)prodRef, CFSTR("Offline touch"), kCFCompareCaseInsensitive);
        if (r4.location != kCFNotFound) return YES;
    }
    return NO;
}

static void onExtKbdMatched(void *ctx, IOReturn res, void *sender, IOHIDDeviceRef dev) {
    (void)res; (void)sender;
    OPDTouchBridge *self = (__bridge OPDTouchBridge *)ctx;
    if (!self || isSelfVirtualKeyboard(dev)) return;
    [self handleExternalKeyboardDevice:dev added:YES];
}

static void onExtKbdRemoved(void *ctx, IOReturn res, void *sender, IOHIDDeviceRef dev) {
    (void)res; (void)sender;
    OPDTouchBridge *self = (__bridge OPDTouchBridge *)ctx;
    if (!self) return;
    [self handleExternalKeyboardDevice:dev added:NO];
}

- (instancetype)init {
    self = [super init];
    if (self) {
        _mode = opd2515_touch::kModeTouch;
        _modeSeq = 0;
        _imuOrient = -1;
        _imuOrientSeq = 0;
        _displayRotDeg = 0;
        dispatch_queue_attr_t hiAttr = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
        _hidIoQueue = dispatch_queue_create("org.unixnu.babylontouch.hidio", hiAttr);
        _rotationAnimation = YES;
        _rotationInFlight = NO;
        _cfg = opd2515_touch::defaultGestureConfig();
        _extKbdSet = [NSMutableSet set];
        _cgHeldMods = 0;
        memset(_cgHeldKeys, 0, sizeof(_cgHeldKeys));
        _hidKbdActive = YES;
    }
    return self;
}

- (void)start {
    [self loadMacOSTrackpadPreferencesIntoCfg];
    _displayRotDeg = readCurrentDisplayRotationDeg();
    _cfg.displayRotation = (uint8_t)((_displayRotDeg / 90) & 3);
    [self setupIOKitBridge];
    [self setupExternalKeyboardMonitor];
    [self setupDistributedNotifications];
    [[NSNotificationCenter defaultCenter] addObserver:self
                                             selector:@selector(onScreenParametersChanged:)
                                                 name:NSApplicationDidChangeScreenParametersNotification
                                               object:nil];
    NSNotificationCenter *wc = [[NSWorkspace sharedWorkspace] notificationCenter];
    [wc addObserver:self selector:@selector(onSessionDidBecomeActive:) name:NSWorkspaceSessionDidBecomeActiveNotification object:nil];
    [wc addObserver:self selector:@selector(onSleepOrResign:) name:NSWorkspaceScreensDidSleepNotification object:nil];
    [wc addObserver:self selector:@selector(onSleepOrResign:) name:NSWorkspaceSessionDidResignActiveNotification object:nil];
    [wc addObserver:self selector:@selector(onWake:) name:NSWorkspaceScreensDidWakeNotification object:nil];
    [self pullFromKernelNotify:NO];
    [self pushConfigToKernelWithMode:0];
    [self clearAllKeys];
    [self clearDirectTouchRect];
    [self writeSharedModeState];
    [self writeSharedRotationState];
    [self checkKernelOrientPropertyAnimated:NO];
    [self notifyStateChanged];

    [self armPollTimer];

    BOOL hasOrientSysctl = NO;
    (void)readBabylonOrientSysctl(NULL, NULL, &hasOrientSysctl);
    _orientSysctlPresent = hasOrientSysctl;
    [self reconcileOrientTimer];
}

- (void)armPollTimer {
    [_pollTimer invalidate];
    _pollTimer = nil;
    if (_pausedForSleep) return;
    __weak __typeof__(self) weakSelf = self;
    _pollTimer = [NSTimer scheduledTimerWithTimeInterval:2.0 repeats:YES block:^(NSTimer * _Nonnull t) {
        (void)t;
        OPDTouchBridge *s = weakSelf;
        if (!s) return;
        if (!s->_hidConnected || !s->_ctrlService) [s reconnectIOKitIfNeeded];
        [s pollKernelModeAndPrefsLight];
    }];
    _pollTimer.tolerance = 0.4;
}

- (void)onSleepOrResign:(NSNotification *)note {
    (void)note;
    _pausedForSleep = YES;
    [_orientTimer invalidate];
    _orientTimer = nil;
    [_pollTimer invalidate];
    _pollTimer = nil;
}

- (void)onWake:(NSNotification *)note {
    (void)note;
    _pausedForSleep = NO;
    [self armPollTimer];
    [self reconcileOrientTimer];
}

- (void)reconcileOrientTimer {
    BOOL need = !_pausedForSleep && _orientSysctlPresent && _cfg.autoRotateEnable && !_cfg.rotationLocked;
    if (need && !_orientTimer) {
        __weak __typeof__(self) weakSelf = self;
        _orientTimer = [NSTimer scheduledTimerWithTimeInterval:0.5 repeats:YES block:^(NSTimer * _Nonnull t) {
            (void)t;
            OPDTouchBridge *s = weakSelf;
            if (s) [s checkKernelOrientProperty];
        }];
        _orientTimer.tolerance = 0.12;
    } else if (!need && _orientTimer) {
        [_orientTimer invalidate];
        _orientTimer = nil;
    }
}

- (void)stop {
    [self clearAllKeys];
    [self clearDirectTouchRect];
    [_orientTimer invalidate];
    _orientTimer = nil;
    [_pollTimer invalidate];
    _pollTimer = nil;
    [[NSNotificationCenter defaultCenter] removeObserver:self];
    [[[NSWorkspace sharedWorkspace] notificationCenter] removeObserver:self];
    [[NSDistributedNotificationCenter defaultCenter] removeObserver:self];
    if (_interestNotif) { IOObjectRelease(_interestNotif); _interestNotif = 0; }
    if (_ctrlService)   { IOObjectRelease(_ctrlService); _ctrlService = 0; }
    if (_notifyPort)    { IONotificationPortDestroy(_notifyPort); _notifyPort = NULL; }
    if (_extKbdMgr)     { IOHIDManagerClose(_extKbdMgr, kIOHIDOptionsTypeNone); CFRelease(_extKbdMgr); _extKbdMgr = NULL; }
    [_extKbdSet removeAllObjects];
    if (_hidMgr)        { IOHIDManagerClose(_hidMgr, kIOHIDOptionsTypeNone); CFRelease(_hidMgr); _hidMgr = NULL; }
}

- (void)refreshNow {
    [self loadMacOSTrackpadPreferencesIntoCfg];
    [self pullFromKernelNotify:NO];
    [self notifyStateChanged];
}

// Property accessors
- (uint32_t)mode                { return _mode; }
- (uint32_t)modeSeq             { return _modeSeq; }
- (BOOL)hidConnected            { return _hidConnected; }
- (BOOL)hasExternalHardwareKeyboard { return _hasExternalHardwareKeyboard; }
- (double)trackingScale         { return opd2515_touch::gainQ4ToMacosTrackingScale(opd2515_touch::encodeGainQ4(_cfg)); }
- (double)gainMultiplier        { return (double)opd2515_touch::encodeGainQ4(_cfg) / 16.0; }
- (double)scrollScale           { return opd2515_touch::scrollStepPxToMacosScrollScale((uint8_t)_cfg.scrollStepPx); }
- (int32_t)scrollStepPx         { return _cfg.scrollStepPx; }
- (BOOL)naturalScroll           { return _cfg.naturalScroll; }
- (BOOL)tapToClick              { return _cfg.enableTapToClick; }
- (BOOL)twoFingerRightClick     { return _cfg.enableTwoFingerRightClick; }
- (BOOL)tapDrag                 { return _cfg.enableTapDrag; }
- (BOOL)inertiaScroll           { return _cfg.enableInertiaScroll; }
- (BOOL)threeFingerVert         { return _cfg.enableThreeFingerVert; }
- (BOOL)threeFingerHoriz        { return _cfg.enableThreeFingerHoriz; }
- (BOOL)fourFingerToggle        { return _cfg.enableFourFingerToggle; }
- (BOOL)edgeFilter              { return _cfg.enableEdgeFilter; }
- (BOOL)threeFingerDrag         { return _cfg.enableThreeFingerDrag; }
- (BOOL)threeFingerLookup       { return _cfg.enableThreeFingerLookup; }
- (BOOL)twoFingerPinch          { return _cfg.enableTwoFingerPinch; }
- (BOOL)dragLock                { return _cfg.enableDragLock; }
- (uint8_t)cornerSecondaryClick { return _cfg.cornerSecondaryClick; }
- (BOOL)swipeNav                { return _cfg.enableSwipeNav; }
- (BOOL)fourFingerVert          { return _cfg.enableFourFingerVert; }
- (BOOL)fourFingerHoriz         { return _cfg.enableFourFingerHoriz; }
- (BOOL)rightEdgeNotif          { return _cfg.enableRightEdgeNotif; }
- (BOOL)showDesktopPinch        { return _cfg.enableShowDesktopPinch; }
- (BOOL)smartZoom               { return _cfg.enableSmartZoom; }
- (BOOL)fourFingerSingleTapToggle { return _cfg.fourFingerSingleTapToggle; }
- (int32_t)displayRotationDeg   { return _displayRotDeg; }
- (BOOL)autoRotateEnable        { return _cfg.autoRotateEnable; }
- (BOOL)rotationLocked          { return _cfg.rotationLocked; }
- (BOOL)dynamicVolumeKeys       { return _cfg.dynamicVolumeKeys; }
- (BOOL)rotationAnimation       { return _rotationAnimation; }
- (int32_t)imuOrient            { return _imuOrient; }
- (uint32_t)imuOrientSeq        { return _imuOrientSeq; }

- (void)notifyStateChanged {
    if (self.onStateChanged) self.onStateChanged();
}

- (void)notifyModeSwitched:(uint32_t)m {
    opd_reload_control_center();
    if (self.onModeSwitched) self.onModeSwitched(m);
}

// Mutators
- (void)setTouchMode:(uint32_t)newMode {
    if (newMode < 1u || newMode > 4u) return;
    if (![self pushConfigToKernelWithMode:newMode]) {
        // Store locally even before Wave 2A kernel lands
        _mode = newMode;
        [self writeSharedModeState];
        [self notifyStateChanged];
    }
}

- (void)toggleTouchTrackpadMode {
    uint32_t nxt = (_mode == opd2515_touch::kModeTrackpad)
                       ? opd2515_touch::kModeTouch
                       : opd2515_touch::kModeTrackpad;
    [self setTouchMode:nxt];
}

- (void)commitConfigChange {
    _cfg.enableThreeFinger = (_cfg.enableThreeFingerVert || _cfg.enableThreeFingerHoriz);
    [self pushConfigToKernelWithMode:0];
    [self saveCfgToMacOSTrackpadPreferences];
    [self notifyStateChanged];
}

- (void)setTrackingScaleValue:(double)scaling {
    _cfg.gainNum = opd2515_touch::macosTrackingScaleToGainQ4(scaling);
    _cfg.gainDen = 16;
    [self commitConfigChange];
}

- (void)setScrollScaleValue:(double)scrolling {
    _cfg.scrollStepPx = opd2515_touch::macosScrollScaleToStepPx(scrolling);
    [self commitConfigChange];
}

- (void)setNaturalScrollValue:(BOOL)v        { _cfg.naturalScroll = v; [self commitConfigChange]; }
- (void)setTapToClickValue:(BOOL)v           { _cfg.enableTapToClick = v; [self commitConfigChange]; }
- (void)setTwoFingerRightClickValue:(BOOL)v  { _cfg.enableTwoFingerRightClick = v; [self commitConfigChange]; }
- (void)setTapDragValue:(BOOL)v              { _cfg.enableTapDrag = v; [self commitConfigChange]; }
- (void)setInertiaScrollValue:(BOOL)v        { _cfg.enableInertiaScroll = v; [self commitConfigChange]; }
- (void)setThreeFingerVertValue:(BOOL)v      { _cfg.enableThreeFingerVert = v; [self commitConfigChange]; }
- (void)setThreeFingerHorizValue:(BOOL)v     { _cfg.enableThreeFingerHoriz = v; [self commitConfigChange]; }
- (void)setFourFingerToggleValue:(BOOL)v          { _cfg.enableFourFingerToggle = v; [self commitConfigChange]; }
- (void)setEdgeFilterValue:(BOOL)v                { _cfg.enableEdgeFilter = v; [self commitConfigChange]; }
- (void)setThreeFingerDragValue:(BOOL)v           { _cfg.enableThreeFingerDrag = v; [self commitConfigChange]; }
- (void)setThreeFingerLookupValue:(BOOL)v         { _cfg.enableThreeFingerLookup = v; [self commitConfigChange]; }
- (void)setTwoFingerPinchValue:(BOOL)v            { _cfg.enableTwoFingerPinch = v; [self commitConfigChange]; }
- (void)setDragLockValue:(BOOL)v                  { _cfg.enableDragLock = v; [self commitConfigChange]; }
- (void)setCornerSecondaryClickValue:(uint8_t)v   { _cfg.cornerSecondaryClick = (v <= 2u ? v : 0u); [self commitConfigChange]; }
- (void)setSwipeNavValue:(BOOL)v                  { _cfg.enableSwipeNav = v; [self commitConfigChange]; }
- (void)setFourFingerVertValue:(BOOL)v            { _cfg.enableFourFingerVert = v; [self commitConfigChange]; }
- (void)setFourFingerHorizValue:(BOOL)v           { _cfg.enableFourFingerHoriz = v; [self commitConfigChange]; }
- (void)setRightEdgeNotifValue:(BOOL)v            { _cfg.enableRightEdgeNotif = v; [self commitConfigChange]; }
- (void)setShowDesktopPinchValue:(BOOL)v          { _cfg.enableShowDesktopPinch = v; [self commitConfigChange]; }
- (void)setSmartZoomValue:(BOOL)v                 { _cfg.enableSmartZoom = v; [self commitConfigChange]; }
- (void)setFourFingerSingleTapToggleValue:(BOOL)v { _cfg.fourFingerSingleTapToggle = v; [self commitConfigChange]; }

- (void)resetDefaults {
    uint8_t keepRot = _cfg.displayRotation;
    _cfg = opd2515_touch::defaultGestureConfig();
    _cfg.displayRotation = keepRot;
    _rotationAnimation = YES;
    [self commitConfigChange];
}

- (void)setDisplayRotationDeg:(int32_t)deg fromUser:(BOOL)fromUser {
    [self setDisplayRotationDeg:deg fromUser:fromUser animated:_rotationAnimation];
}

- (void)setDisplayRotationDeg:(int32_t)deg fromUser:(BOOL)fromUser animated:(BOOL)animated {
    if (!isSessionOnConsole()) return;
    // Safety redline: never auto-rotate outer display (preserves outer touch UUID mapping);
    // never touch /Library/Preferences/com.apple.windowserver.displays.plist.
    if (!fromUser && !isInnerDisplayActiveForAutoRotate()) return;
    int32_t norm = (int32_t)opd2515_kbd::normalizeRotationDeg((int)deg);
    if (_rotationInFlight) return;
    int32_t cur = readCurrentDisplayRotationDeg();
    if (norm == cur && norm == _displayRotDeg) {
        _cfg.displayRotation = (uint8_t)((norm / 90) & 3);
        [self pushConfigToKernelWithMode:0];
        [self writeSharedRotationState];
        return;
    }

    _rotationInFlight = YES;
    if (self.onBeforeDisplayRotation) {
        self.onBeforeDisplayRotation(norm);
    }

    __weak __typeof__(self) weakSelf = self;
    void (^commit)(void) = ^{
        OPDTouchBridge *s = weakSelf;
        if (!s) return;
        if (!isSessionOnConsole()) {
            s->_rotationInFlight = NO;
            return;
        }
        CGDirectDisplayID d = CGMainDisplayID();
        CGError err = callSLSSetDisplayRotation(d, (uint32_t)norm);
        if (err == kCGErrorSuccess) {
            s->_displayRotDeg = readCurrentDisplayRotationDeg();
            s->_cfg.displayRotation = (uint8_t)((s->_displayRotDeg / 90) & 3);
            [s pushConfigToKernelWithMode:0];
            [s writeSharedRotationState];
            [s postOrientationDidChange];
            [s notifyStateChanged];
            if (s.onOrientationHUD) {
                s.onOrientationHUD(s->_displayRotDeg, s->_cfg.rotationLocked, NO);
            }
        }
        s->_rotationInFlight = NO;
    };

    if (animated && self.onRotationWillChange) {
        self.onRotationWillChange(norm, commit);
    } else {
        commit();
    }
    (void)fromUser;
}

- (void)setAutoRotateEnableValue:(BOOL)v {
    _cfg.autoRotateEnable = v;
    [self commitConfigChange];
    [self reconcileOrientTimer];
    if (v && !_cfg.rotationLocked && _imuOrient >= 0 && _imuOrient <= 3) {
        int32_t targetDeg = _imuOrient * 90;
        if (targetDeg != _displayRotDeg) [self setDisplayRotationDeg:targetDeg fromUser:NO];
    }
}

- (void)setRotationLockedValue:(BOOL)v {
    if (_cfg.rotationLocked == v) return;
    _cfg.rotationLocked = v;
    [self commitConfigChange];
    [self reconcileOrientTimer];
    if (self.onOrientationHUD) self.onOrientationHUD(_displayRotDeg, v, YES);
    if (!v && _cfg.autoRotateEnable && _imuOrient >= 0 && _imuOrient <= 3) {
        int32_t targetDeg = _imuOrient * 90;
        if (targetDeg != _displayRotDeg) [self setDisplayRotationDeg:targetDeg fromUser:NO];
    }
}

- (void)toggleRotationLock {
    [self setRotationLockedValue:!_cfg.rotationLocked];
}

- (void)setDynamicVolumeKeysValue:(BOOL)v {
    _cfg.dynamicVolumeKeys = v;
    [self commitConfigChange];
}

- (void)setRotationAnimationValue:(BOOL)v {
    _rotationAnimation = v;
    [self saveCfgToMacOSTrackpadPreferences];
    [self notifyStateChanged];
}

- (void)onSessionDidBecomeActive:(NSNotification *)note {
    (void)note;
    _pausedForSleep = NO;
    _rotationInFlight = NO;
    [self armPollTimer];
    [self reconcileOrientTimer];
    __weak __typeof__(self) weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(160 * NSEC_PER_MSEC)), dispatch_get_main_queue(), ^{
        OPDTouchBridge *s = weakSelf;
        if (!s || !isSessionOnConsole()) return;
        int32_t nowDeg = readCurrentDisplayRotationDeg();
        if (nowDeg != s->_displayRotDeg) {
            s->_displayRotDeg = nowDeg;
            s->_cfg.displayRotation = (uint8_t)((nowDeg / 90) & 3);
            [s pushConfigToKernelWithMode:0];
            [s writeSharedRotationState];
            [s postOrientationDidChange];
            [s notifyStateChanged];
        }
        [s checkKernelOrientPropertyAnimated:NO];
    });
}

- (void)onScreenParametersChanged:(NSNotification *)note {
    (void)note;
    if (!isSessionOnConsole()) return;
    int32_t nowDeg = readCurrentDisplayRotationDeg();
    if (nowDeg != _displayRotDeg) {
        _displayRotDeg = nowDeg;
        _cfg.displayRotation = (uint8_t)((nowDeg / 90) & 3);
        [self pushConfigToKernelWithMode:0];
        [self writeSharedRotationState];
        [self postOrientationDidChange];
        [self notifyStateChanged];
    }
}

- (void)postOrientationDidChange {
    NSString *degStr = [NSString stringWithFormat:@"%d", _displayRotDeg];
    [[NSDistributedNotificationCenter defaultCenter]
        postNotificationName:kNotifOrientDidChg
                      object:degStr
                    userInfo:@{ @"rotation": @(_displayRotDeg), @"locked": @(_cfg.rotationLocked) }
          deliverImmediately:YES];
}

- (void)writeSharedRotationState {
    NSString *txt = [NSString stringWithFormat:@"%d %d %d %d %d\n",
                     _displayRotDeg,
                     _cfg.autoRotateEnable ? 1 : 0,
                     _cfg.rotationLocked ? 1 : 0,
                     _cfg.dynamicVolumeKeys ? 1 : 0,
                     _imuOrient];
    [txt writeToFile:kRotStateFilePath atomically:YES encoding:NSUTF8StringEncoding error:nil];
}

+ (void)postRemoteCommand:(NSString *)notificationName object:(nullable NSString *)obj {
    [[NSDistributedNotificationCenter defaultCenter]
        postNotificationName:notificationName object:obj userInfo:nil deliverImmediately:YES];
}

// -----------------------------------------------------------------------------
// IOKit HID Feature Report (Vendor 0xFF00 / Usage 0x01) — seamlessly lights up
// when Wave 2A kernel exposes Vendor Control HID (Report 6 & 7)
// -----------------------------------------------------------------------------
- (void)setupIOKitBridge {
    _hidMgr = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
    if (_hidMgr) {
        NSDictionary *match = @{
            @(kIOHIDDeviceUsagePageKey): @(0xFF00),
            @(kIOHIDDeviceUsageKey):     @(0x01),
        };
        IOHIDManagerSetDeviceMatching(_hidMgr, (__bridge CFDictionaryRef)match);
        IOHIDManagerRegisterDeviceMatchingCallback(_hidMgr, onHidDeviceMatched, (__bridge void *)self);
        IOHIDManagerRegisterDeviceRemovalCallback(_hidMgr, onHidDeviceRemoved, (__bridge void *)self);
        IOHIDManagerScheduleWithRunLoop(_hidMgr, CFRunLoopGetMain(), kCFRunLoopDefaultMode);
        IOHIDManagerOpen(_hidMgr, kIOHIDOptionsTypeNone);

        CFSetRef devs = IOHIDManagerCopyDevices(_hidMgr);
        if (devs) {
            CFIndex cnt = CFSetGetCount(devs);
            if (cnt > 0) {
                std::vector<IOHIDDeviceRef> arr((size_t)cnt, NULL);
                CFSetGetValues(devs, (const void **)arr.data());
                for (IOHIDDeviceRef d : arr) {
                    if ([self isCompatibleControlDevice:d]) {
                        [self attachControlDevice:d];
                        break;
                    }
                }
            }
            CFRelease(devs);
        }
    }
    [self attachIORegistryInterest];
}

- (BOOL)isCompatibleControlDevice:(IOHIDDeviceRef)dev {
    if (!dev) return NO;
    CFTypeRef vidRef = IOHIDDeviceGetProperty(dev, CFSTR(kIOHIDVendorIDKey));
    CFTypeRef pidRef = IOHIDDeviceGetProperty(dev, CFSTR(kIOHIDProductIDKey));
    int vid = 0, pid = 0;
    if (vidRef && CFGetTypeID(vidRef) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)vidRef, kCFNumberIntType, &vid);
    if (pidRef && CFGetTypeID(pidRef) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)pidRef, kCFNumberIntType, &pid);
    if (vid == 0x27c6 && pid == 0x9969) return YES;
    if (vid == 0x0627 || vid == 0x18d1) return YES;
    CFTypeRef prodRef = IOHIDDeviceGetProperty(dev, CFSTR(kIOHIDProductKey));
    if (prodRef && CFGetTypeID(prodRef) == CFStringGetTypeID()) {
        if (CFStringFind((CFStringRef)prodRef, CFSTR("Control"), kCFCompareCaseInsensitive).location != kCFNotFound) return YES;
        if (CFStringFind((CFStringRef)prodRef, CFSTR("UniXNU"), kCFCompareCaseInsensitive).location != kCFNotFound) return YES;
        if (CFStringFind((CFStringRef)prodRef, CFSTR("Babylon"), kCFCompareCaseInsensitive).location != kCFNotFound) return YES;
    }
    return NO;
}

- (void)attachControlDevice:(IOHIDDeviceRef)dev {
    if (!dev || ![self isCompatibleControlDevice:dev]) return;
    _ctrlDev = dev;
    IOReturn rc = IOHIDDeviceOpen(_ctrlDev, kIOHIDOptionsTypeNone);
    _hidConnected = (rc == kIOReturnSuccess || rc == kIOReturnExclusiveAccess);
    if (_hidConnected) {
        [self pullFromKernelNotify:NO];
        [self pushConfigToKernelWithMode:0];
        [self notifyStateChanged];
    }
}

- (void)attachIORegistryInterest {
    if (_interestNotif) return;
    const char *classes[] = { "NativeHidInput", "ShengHidInput", "Opd2515TouchHid" };
    for (const char *cls : classes) {
        CFMutableDictionaryRef matching = IOServiceMatching(cls);
        if (!matching) continue;
        io_iterator_t iter = 0;
        if (IOServiceGetMatchingServices(kIOMainPortDefault, matching, &iter) != KERN_SUCCESS) continue;
        io_service_t svc = 0;
        io_service_t fallbackSvc = 0;
        while ((svc = IOIteratorNext(iter)) != 0) {
            // Prefer the dedicated Control HID service (ProductID 0x9969),
            // which is the service that publishes Opd2515GestureAction notifications.
            CFNumberRef pidRef = (CFNumberRef)IORegistryEntryCreateCFProperty(svc, CFSTR("ProductID"), kCFAllocatorDefault, 0);
            int32_t pidVal = 0;
            if (pidRef && CFGetTypeID(pidRef) == CFNumberGetTypeID()) {
                CFNumberGetValue(pidRef, kCFNumberSInt32Type, &pidVal);
            }
            if (pidRef) CFRelease(pidRef);

            CFTypeRef p = IORegistryEntryCreateCFProperty(svc, CFSTR("Opd2515TouchMode"), kCFAllocatorDefault, 0);
            if (!p) p = IORegistryEntryCreateCFProperty(svc, CFSTR("TouchMode"), kCFAllocatorDefault, 0);
            if (p) {
                CFRelease(p);
                if (pidVal == 0x9969) {
                    _ctrlService = svc;
                    break;
                }
                if (!fallbackSvc) {
                    fallbackSvc = svc;
                    continue;
                }
            }
            IOObjectRelease(svc);
        }
        if (!_ctrlService && fallbackSvc) {
            _ctrlService = fallbackSvc;
            fallbackSvc = 0;
        }
        if (fallbackSvc) IOObjectRelease(fallbackSvc);
        IOObjectRelease(iter);
        if (_ctrlService) break;
    }

    if (_ctrlService) {
        if (_lastActionSeq == 0u) {
            CFNumberRef sRef = (CFNumberRef)IORegistryEntryCreateCFProperty(_ctrlService, CFSTR("Opd2515GestureActionSeq"), kCFAllocatorDefault, 0);
            if (sRef && CFGetTypeID(sRef) == CFNumberGetTypeID()) {
                uint32_t seq = 0u;
                CFNumberGetValue(sRef, kCFNumberSInt32Type, &seq);
                _lastActionSeq = seq;
            }
            if (sRef) CFRelease(sRef);
        }
        _notifyPort = IONotificationPortCreate(kIOMainPortDefault);
        if (_notifyPort) {
            CFRunLoopAddSource(CFRunLoopGetMain(), IONotificationPortGetRunLoopSource(_notifyPort), kCFRunLoopDefaultMode);
            IOServiceAddInterestNotification(_notifyPort, _ctrlService, kIOGeneralInterest,
                                             onServiceInterest, (__bridge void *)self, &_interestNotif);
        }
    }
}

- (void)reconnectIOKitIfNeeded {
    if (!_ctrlService) [self attachIORegistryInterest];
    if (_hidMgr && !_ctrlDev) {
        CFSetRef devs = IOHIDManagerCopyDevices(_hidMgr);
        if (devs) {
            CFIndex cnt = CFSetGetCount(devs);
            if (cnt > 0) {
                std::vector<IOHIDDeviceRef> arr((size_t)cnt, NULL);
                CFSetGetValues(devs, (const void **)arr.data());
                for (IOHIDDeviceRef d : arr) {
                    if ([self isCompatibleControlDevice:d]) {
                        [self attachControlDevice:d];
                        break;
                    }
                }
            }
            CFRelease(devs);
        }
    }
}

- (BOOL)readKernelModeFromIORegistry:(uint32_t *)outMode seq:(uint32_t *)outSeq {
    if (!_ctrlService) return NO;
    CFNumberRef mRef = (CFNumberRef)IORegistryEntryCreateCFProperty(_ctrlService, CFSTR("Opd2515TouchMode"), kCFAllocatorDefault, 0);
    CFNumberRef sRef = (CFNumberRef)IORegistryEntryCreateCFProperty(_ctrlService, CFSTR("Opd2515TouchModeSeq"), kCFAllocatorDefault, 0);
    BOOL ok = NO;
    if (mRef && CFGetTypeID(mRef) == CFNumberGetTypeID()) {
        uint32_t m = 0, s = 0;
        CFNumberGetValue(mRef, kCFNumberSInt32Type, &m);
        if (sRef && CFGetTypeID(sRef) == CFNumberGetTypeID()) CFNumberGetValue(sRef, kCFNumberSInt32Type, &s);
        if (outMode) *outMode = m;
        if (outSeq)  *outSeq = s;
        ok = (m >= 1 && m <= 4);
    }
    if (mRef) CFRelease(mRef);
    if (sRef) CFRelease(sRef);
    return ok;
}

- (void)checkKernelGestureAction {
    if (!_ctrlService) return;
    CFNumberRef aRef = (CFNumberRef)IORegistryEntryCreateCFProperty(_ctrlService, CFSTR("Opd2515GestureAction"), kCFAllocatorDefault, 0);
    CFNumberRef sRef = (CFNumberRef)IORegistryEntryCreateCFProperty(_ctrlService, CFSTR("Opd2515GestureActionSeq"), kCFAllocatorDefault, 0);
    if (aRef && sRef && CFGetTypeID(aRef) == CFNumberGetTypeID() && CFGetTypeID(sRef) == CFNumberGetTypeID()) {
        uint32_t act = 0, seq = 0;
        CFNumberGetValue(aRef, kCFNumberSInt32Type, &act);
        CFNumberGetValue(sRef, kCFNumberSInt32Type, &seq);
        if (seq != 0u && seq != _lastActionSeq) {
            _lastActionSeq = seq;
            if (act == opd2515_touch::kGestKeyShowDesktop) {
                sendCoreDockNotification(CFSTR("com.apple.showdesktop.awake"));
            } else if (act == opd2515_touch::kGestKeyLaunchpad) {
                sendCoreDockNotification(CFSTR("com.apple.launchpad.toggle"));
            } else if (act == opd2515_touch::kGestKeyToggleKeyboard) {
                if (self.onToggleKeyboardRequested) self.onToggleKeyboardRequested();
            } else if (act == opd2515_touch::kGestKeyControlCenter) {
                if (self.onTogglePanelRequested) self.onTogglePanelRequested();
            }
        }
    }
    if (aRef) CFRelease(aRef);
    if (sRef) CFRelease(sRef);
}

- (void)checkKernelOrientProperty {
    [self checkKernelOrientPropertyAnimated:_rotationAnimation];
}

- (void)checkKernelOrientPropertyAnimated:(BOOL)animated {
    if (!isSessionOnConsole()) return;

    int32_t o = -1;
    uint32_t seq = 0u;
    BOOL haveReading = NO;
    BOOL sysctlSupported = NO;

    if (readBabylonOrientSysctl(&o, &seq, &sysctlSupported)) {
        haveReading = YES;
        if (!_orientSysctlPresent) {
            _orientSysctlPresent = YES;
            [self reconcileOrientTimer];
        }
    } else if (_ctrlService) {
        CFNumberRef oRef = (CFNumberRef)IORegistryEntryCreateCFProperty(_ctrlService, CFSTR("Opd2515Orient"), kCFAllocatorDefault, 0);
        CFNumberRef sRef = (CFNumberRef)IORegistryEntryCreateCFProperty(_ctrlService, CFSTR("Opd2515OrientSeq"), kCFAllocatorDefault, 0);
        if (oRef && sRef && CFGetTypeID(oRef) == CFNumberGetTypeID() && CFGetTypeID(sRef) == CFNumberGetTypeID()) {
            CFNumberGetValue(oRef, kCFNumberSInt32Type, &o);
            CFNumberGetValue(sRef, kCFNumberSInt32Type, &seq);
            haveReading = (o >= 0 && o <= 3);
        }
        if (oRef) CFRelease(oRef);
        if (sRef) CFRelease(sRef);
    }

    if (!haveReading) return;
    BOOL valid = (o >= 0 && o <= 3);
    BOOL seqChanged = (seq != 0u && seq != _imuOrientSeq) || (seq == 0u && o != _imuOrient);
    if (seqChanged || (valid && _cfg.autoRotateEnable && !_cfg.rotationLocked && !animated && (o * 90) != _displayRotDeg)) {
        _imuOrient = o;
        if (seq != 0u) _imuOrientSeq = seq;
        _cfg.imuValid = valid;
        _cfg.imuOrient = valid ? (uint8_t)o : 0u;
        [self writeSharedRotationState];
        [self notifyStateChanged];
        if (_cfg.imuValid && _cfg.autoRotateEnable && !_cfg.rotationLocked && isInnerDisplayActiveForAutoRotate()) {
            int32_t targetDeg = o * 90;
            if (targetDeg != _displayRotDeg) {
                [self setDisplayRotationDeg:targetDeg fromUser:NO animated:animated];
            }
        }
    }
}

- (void)handleKernelModePropertyChange {
    [self checkKernelGestureAction];
    [self checkKernelOrientProperty];
    uint32_t newMode = _mode, newSeq = _modeSeq;
    if ([self readKernelModeFromIORegistry:&newMode seq:&newSeq]) {
        BOOL changed = (newMode != _mode) || (newSeq != _modeSeq && _modeSeq != 0);
        _mode = newMode;
        _modeSeq = newSeq;
        if (changed) {
            [self writeSharedModeState];
            [self notifyStateChanged];
            [self notifyModeSwitched:_mode];
        }
    }
}

- (BOOL)pullFromKernelNotify:(BOOL)shouldNotify {
    if (_ctrlDev) {
        uint8_t buf[opd2515_touch::kTouchCtrlReportLen] = {0};
        CFIndex len = sizeof(buf);
        IOReturn rc = IOHIDDeviceGetReport(_ctrlDev, kIOHIDReportTypeFeature,
                                           opd2515_touch::kTouchCtrlReportId, buf, &len);
        if (rc == kIOReturnSuccess) {
            uint8_t pkt[opd2515_touch::kTouchCtrlReportLen] = {0};
            if (len >= (CFIndex)sizeof(pkt)) memcpy(pkt, buf, sizeof(pkt));
            else if (len == (CFIndex)(sizeof(pkt) - 1)) { pkt[0] = opd2515_touch::kTouchCtrlReportId; memcpy(pkt + 1, buf, sizeof(pkt) - 1); }
            opd2515_touch::TouchControlDecoded dec = {};
            if (opd2515_touch::decodeTouchControlReport(pkt, _cfg, dec)) {
                BOOL modeChanged = (dec.mode != _mode) && (_modeSeq != 0);
                _mode = dec.mode;
                _modeSeq = dec.modeSeq;
                [self writeSharedModeState];
                if (modeChanged && shouldNotify) [self notifyModeSwitched:_mode];
                return YES;
            }
        }
    }
    uint32_t m = _mode, s = _modeSeq;
    if ([self readKernelModeFromIORegistry:&m seq:&s]) {
        BOOL modeChanged = (m != _mode) && (_modeSeq != 0);
        _mode = m;
        _modeSeq = s;
        [self writeSharedModeState];
        if (modeChanged && shouldNotify) [self notifyModeSwitched:_mode];
        return YES;
    }
    return NO;
}

- (BOOL)pushConfigToKernelWithMode:(uint32_t)newMode {
    if (!_ctrlDev) return NO;
    uint8_t mask = opd2515_touch::kCtrlApplyConfig | opd2515_touch::kCtrlApplyRotation;
    uint32_t targetMode = _mode;
    if (newMode >= 1u && newMode <= 4u) {
        mask |= opd2515_touch::kCtrlApplyMode;
        targetMode = newMode;
    }
    uint8_t pkt[opd2515_touch::kTouchCtrlReportLen] = {0};
    opd2515_touch::encodeTouchControlReport(targetMode, _modeSeq, _cfg, mask, pkt);
    IOReturn rc = IOHIDDeviceSetReport(_ctrlDev, kIOHIDReportTypeFeature,
                                       opd2515_touch::kTouchCtrlReportId, pkt, sizeof(pkt));
    if (rc != kIOReturnSuccess) {
        rc = IOHIDDeviceSetReport(_ctrlDev, kIOHIDReportTypeFeature,
                                  opd2515_touch::kTouchCtrlReportId, pkt + 1, sizeof(pkt) - 1);
    }
    if (rc == kIOReturnSuccess && newMode >= 1u && newMode <= 4u) {
        BOOL changed = (newMode != _mode);
        _mode = newMode;
        [self writeSharedModeState];
        [self notifyStateChanged];
        if (changed) [self notifyModeSwitched:_mode];
    }
    return (rc == kIOReturnSuccess);
}

// -----------------------------------------------------------------------------
// Virtual Keyboard Injection:
//   Path 1 (Kernel HID connected): Feature Report ID 7 (Zero-TCC, works in SecureInput)
//   Path 2 (Zero-reboot userspace fallback): CGEventPost(.cghidEventTap) diff engine
// -----------------------------------------------------------------------------
- (BOOL)sendKbdInjectPacket:(const uint8_t[opd2515_kbd::kKbdInjectReportLen])pkt {
    if (!_ctrlDev) return NO;
    IOHIDDeviceRef dev = _ctrlDev;
    CFRetain(dev);
    NSData *payload = [NSData dataWithBytes:pkt length:opd2515_kbd::kKbdInjectReportLen];
    dispatch_async(_hidIoQueue, ^{
        const uint8_t *bytes = (const uint8_t *)payload.bytes;
        IOReturn rc = IOHIDDeviceSetReport(dev, kIOHIDReportTypeFeature,
                                           opd2515_kbd::kKbdInjectReportId,
                                           bytes, opd2515_kbd::kKbdInjectReportLen);
        if (rc != kIOReturnSuccess) {
            (void)IOHIDDeviceSetReport(dev, kIOHIDReportTypeFeature,
                                       opd2515_kbd::kKbdInjectReportId,
                                       bytes + 1, opd2515_kbd::kKbdInjectReportLen - 1);
        }
        CFRelease(dev);
    });
    return YES;
}

- (void)emitCGKeyDiffWithMods:(uint8_t)newMods keys:(const uint8_t[opd2515_kbd::kKbdMaxKeys])newKeys {
    CGEventSourceRef src = CGEventSourceCreate(kCGEventSourceStateHIDSystemState);
    if (!src) return;
    CGEventFlags oldFlags = hidModsToCGFlags(_cgHeldMods);
    CGEventFlags newFlags = hidModsToCGFlags(newMods);

    auto containsKey = [](const uint8_t arr[opd2515_kbd::kKbdMaxKeys], uint8_t u) -> bool {
        if (u == 0) return false;
        for (uint32_t i = 0; i < opd2515_kbd::kKbdMaxKeys; ++i) {
            if (arr[i] == u) return true;
        }
        return false;
    };

    struct ModKeyEntry { uint8_t bit; CGKeyCode vk; };
    static const ModKeyEntry kModEntries[8] = {
        { opd2515_kbd::kModLCtrl,  0x3B },
        { opd2515_kbd::kModLShift, 0x38 },
        { opd2515_kbd::kModLOpt,   0x3A },
        { opd2515_kbd::kModLCmd,   0x37 },
        { opd2515_kbd::kModRCtrl,  0x3E },
        { opd2515_kbd::kModRShift, 0x3C },
        { opd2515_kbd::kModROpt,   0x3D },
        { opd2515_kbd::kModRCmd,   0x36 },
    };

    auto postModFlags = [&](uint8_t bit, CGKeyCode vk, uint8_t curMask) {
        (void)bit;
        CGEventRef ev = CGEventCreateKeyboardEvent(src, vk, true);
        if (ev) {
            CGEventSetType(ev, kCGEventFlagsChanged);
            CGEventSetFlags(ev, hidModsToCGFlags(curMask));
            CGEventPost(kCGHIDEventTap, ev);
            CFRelease(ev);
        }
    };

    // 1. Release keys no longer held (while previous modifiers are still active)
    for (uint32_t i = 0; i < opd2515_kbd::kKbdMaxKeys; ++i) {
        uint8_t u = _cgHeldKeys[i];
        if (u != 0 && !containsKey(newKeys, u)) {
            int vk = hidUsageToCGKeyCode(u);
            if (vk >= 0) {
                CGEventRef ev = CGEventCreateKeyboardEvent(src, (CGKeyCode)vk, false);
                if (ev) {
                    CGEventSetFlags(ev, oldFlags);
                    CGEventPost(kCGHIDEventTap, ev);
                    CFRelease(ev);
                }
            }
        }
    }

    // 2. Press newly added modifiers BEFORE pressing newly added keys (also supports modifier-only holds!)
    uint8_t curMods = _cgHeldMods;
    for (int i = 0; i < 8; ++i) {
        uint8_t bit = kModEntries[i].bit;
        if ((newMods & bit) && !(curMods & bit)) {
            curMods |= bit;
            postModFlags(bit, kModEntries[i].vk, curMods);
        }
    }

    // 3. Press newly added keys
    for (uint32_t i = 0; i < opd2515_kbd::kKbdMaxKeys; ++i) {
        uint8_t u = newKeys[i];
        if (u != 0 && !containsKey(_cgHeldKeys, u)) {
            int vk = hidUsageToCGKeyCode(u);
            if (vk >= 0) {
                CGEventRef ev = CGEventCreateKeyboardEvent(src, (CGKeyCode)vk, true);
                if (ev) {
                    CGEventSetFlags(ev, newFlags);
                    CGEventPost(kCGHIDEventTap, ev);
                    CFRelease(ev);
                }
            }
        }
    }

    // 4. Release modifiers that are no longer held
    for (int i = 0; i < 8; ++i) {
        uint8_t bit = kModEntries[i].bit;
        if (!(newMods & bit) && (curMods & bit)) {
            curMods &= (uint8_t)(~bit);
            postModFlags(bit, kModEntries[i].vk, curMods);
        }
    }

    _cgHeldMods = newMods;
    memcpy(_cgHeldKeys, newKeys, opd2515_kbd::kKbdMaxKeys);
    CFRelease(src);
}

- (BOOL)sendFnKeyDown:(BOOL)down {
    dispatch_async(_hidIoQueue, ^{
        CGEventSourceRef src = CGEventSourceCreate(kCGEventSourceStateHIDSystemState);
        if (!src) return;
        CGEventRef ev = CGEventCreateKeyboardEvent(src, (CGKeyCode)0x3F, down ? true : false);
        if (ev) {
            CGEventSetType(ev, kCGEventFlagsChanged);
            CGEventSetFlags(ev, down ? kCGEventFlagMaskSecondaryFn : 0);
            CGEventPost(kCGHIDEventTap, ev);
            CFRelease(ev);
        }
        CFRelease(src);
    });
    return YES;
}

- (BOOL)sendKeyStateMods:(uint8_t)mods keys:(nullable const uint8_t *)keys count:(uint32_t)count {
    uint8_t norm[opd2515_kbd::kKbdMaxKeys] = {0};
    opd2515_kbd::normalizeKeyArray(keys, count, norm);

    // Submitting Keyboard Report ID 1 on the combined Built-In NativeHidInput device while a
    // direct-touch finger is still down (Backspace tap, key auto-repeat, 2-thumb rollover)
    // triggers macOS's 200 ms typing-palm suppression, swallowing touchesEnded and wedging the
    // key pressed. Prefer CGEventPost(kCGHIDEventTap) in normal contexts and reserve kernel
    // HID injection for Secure Event Input (password fields), CapsLock, or unmapped usages.
    BOOL canUseCG = (!IsSecureEventInputEnabled() && AXIsProcessTrusted());
    if (canUseCG) {
        for (uint32_t i = 0; i < opd2515_kbd::kKbdMaxKeys; ++i) {
            if (norm[i] != 0 && (norm[i] == 0x39 || hidUsageToCGKeyCode(norm[i]) < 0)) {
                canUseCG = NO;
                break;
            }
        }
    }

    NSData *keyData = [NSData dataWithBytes:norm length:sizeof(norm)];
    IOHIDDeviceRef dev = _ctrlDev;
    if (dev) CFRetain(dev);
    __weak __typeof__(self) weakSelf = self;
    if (canUseCG || !dev) {
        dispatch_async(_hidIoQueue, ^{
            OPDTouchBridge *s = weakSelf;
            if (s) {
                if (s->_hidKbdActive && dev) {
                    uint8_t clr[opd2515_kbd::kKbdInjectReportLen] = {0};
                    opd2515_kbd::encodeKbdClearAll(clr);
                    IOReturn rc = IOHIDDeviceSetReport(dev, kIOHIDReportTypeFeature,
                                                       opd2515_kbd::kKbdInjectReportId,
                                                       clr, opd2515_kbd::kKbdInjectReportLen);
                    if (rc != kIOReturnSuccess) {
                        (void)IOHIDDeviceSetReport(dev, kIOHIDReportTypeFeature,
                                                   opd2515_kbd::kKbdInjectReportId,
                                                   clr + 1, opd2515_kbd::kKbdInjectReportLen - 1);
                    }
                    s->_hidKbdActive = NO;
                }
                [s emitCGKeyDiffWithMods:mods keys:(const uint8_t *)keyData.bytes];
            }
            if (dev) CFRelease(dev);
        });
        return YES;
    }

    uint8_t pkt[opd2515_kbd::kKbdInjectReportLen] = {0};
    opd2515_kbd::encodeKbdSetKeyState(mods, norm, opd2515_kbd::kKbdMaxKeys, pkt);
    NSData *pktData = [NSData dataWithBytes:pkt length:sizeof(pkt)];
    BOOL hasAny = (mods != 0);
    for (uint32_t i = 0; i < opd2515_kbd::kKbdMaxKeys && !hasAny; ++i) {
        if (norm[i] != 0) hasAny = YES;
    }
    dispatch_async(_hidIoQueue, ^{
        OPDTouchBridge *s = weakSelf;
        if (s) {
            BOOL cgActive = (s->_cgHeldMods != 0);
            for (uint32_t i = 0; i < opd2515_kbd::kKbdMaxKeys && !cgActive; ++i) {
                if (s->_cgHeldKeys[i] != 0) cgActive = YES;
            }
            if (cgActive) {
                uint8_t zero[opd2515_kbd::kKbdMaxKeys] = {0};
                [s emitCGKeyDiffWithMods:0 keys:zero];
            }
            const uint8_t *bytes = (const uint8_t *)pktData.bytes;
            IOReturn rc = IOHIDDeviceSetReport(dev, kIOHIDReportTypeFeature,
                                               opd2515_kbd::kKbdInjectReportId,
                                               bytes, opd2515_kbd::kKbdInjectReportLen);
            if (rc != kIOReturnSuccess) {
                (void)IOHIDDeviceSetReport(dev, kIOHIDReportTypeFeature,
                                           opd2515_kbd::kKbdInjectReportId,
                                           bytes + 1, opd2515_kbd::kKbdInjectReportLen - 1);
            }
            s->_hidKbdActive = hasAny;
        }
        CFRelease(dev);
    });
    return YES;
}

- (BOOL)sendConsumerTap:(uint16_t)usage {
    if (_ctrlDev) {
        uint8_t pkt[opd2515_kbd::kKbdInjectReportLen] = {0};
        opd2515_kbd::encodeKbdConsumerTap(usage, pkt);
        return [self sendKbdInjectPacket:pkt];
    }
    if (usage == 0x029D) {
        // Fallback: Ctrl+Space input source cycle
        dispatch_async(_hidIoQueue, ^{
            CGEventSourceRef src = CGEventSourceCreate(kCGEventSourceStateHIDSystemState);
            if (!src) return;
            CGEventRef d = CGEventCreateKeyboardEvent(src, 0x31, true);
            CGEventRef u = CGEventCreateKeyboardEvent(src, 0x31, false);
            if (d) { CGEventSetFlags(d, kCGEventFlagMaskControl); CGEventPost(kCGHIDEventTap, d); CFRelease(d); }
            if (u) { CGEventSetFlags(u, kCGEventFlagMaskControl); CGEventPost(kCGHIDEventTap, u); CFRelease(u); }
            CFRelease(src);
        });
        return YES;
    }
    return NO;
}

- (BOOL)clearAllKeys {
    IOHIDDeviceRef dev = _ctrlDev;
    if (dev) CFRetain(dev);
    __weak __typeof__(self) weakSelf = self;
    dispatch_async(_hidIoQueue, ^{
        OPDTouchBridge *s = weakSelf;
        if (s) {
            BOOL cgActive = (s->_cgHeldMods != 0);
            for (uint32_t i = 0; i < opd2515_kbd::kKbdMaxKeys && !cgActive; ++i) {
                if (s->_cgHeldKeys[i] != 0) cgActive = YES;
            }
            if (cgActive) {
                uint8_t zeroKeys[opd2515_kbd::kKbdMaxKeys] = {0};
                [s emitCGKeyDiffWithMods:0 keys:zeroKeys];
            }
            if (s->_hidKbdActive && dev) {
                uint8_t pkt[opd2515_kbd::kKbdInjectReportLen] = {0};
                opd2515_kbd::encodeKbdClearAll(pkt);
                IOReturn rc = IOHIDDeviceSetReport(dev, kIOHIDReportTypeFeature,
                                                   opd2515_kbd::kKbdInjectReportId,
                                                   pkt, opd2515_kbd::kKbdInjectReportLen);
                if (rc != kIOReturnSuccess) {
                    (void)IOHIDDeviceSetReport(dev, kIOHIDReportTypeFeature,
                                               opd2515_kbd::kKbdInjectReportId,
                                               pkt + 1, opd2515_kbd::kKbdInjectReportLen - 1);
                }
                s->_hidKbdActive = NO;
            }
        }
        if (dev) CFRelease(dev);
    });
    return YES;
}

- (BOOL)setDirectTouchRectX0:(uint16_t)x0 y0:(uint16_t)y0 x1:(uint16_t)x1 y1:(uint16_t)y1 flags:(uint8_t)flags {
    if (!_ctrlDev) return NO;
    uint8_t pkt[opd2515_kbd::kKbdInjectReportLen] = {0};
    opd2515_kbd::KbdDirectRect r = { x0, y0, x1, y1 };
    opd2515_kbd::encodeKbdSetDirectRect(r, flags, pkt);
    return [self sendKbdInjectPacket:pkt];
}

- (BOOL)syncLogicalPanelFrame:(NSRect)panelFrame inScreenFrame:(NSRect)screenFrame rotationDeg:(int32_t)rotationDeg {
    if (!_ctrlDev) return NO;
    if (NSIsEmptyRect(panelFrame) || screenFrame.size.width <= 1.0 || screenFrame.size.height <= 1.0) {
        return [self clearDirectTouchRect];
    }
    opd2515_kbd::NormRect nr;
    nr.x0 = (panelFrame.origin.x - screenFrame.origin.x) / screenFrame.size.width;
    nr.x1 = (NSMaxX(panelFrame) - screenFrame.origin.x) / screenFrame.size.width;
    nr.y0 = (NSMaxY(screenFrame) - NSMaxY(panelFrame)) / screenFrame.size.height;
    nr.y1 = (NSMaxY(screenFrame) - panelFrame.origin.y) / screenFrame.size.height;
    // Dynamically use current main display native pixel bounds for inner (2160x1916) or outer (1080x2520)
    CGDisplayModeRef cm = CGDisplayCopyDisplayMode(CGMainDisplayID());
    uint16_t sw = cm ? (uint16_t)CGDisplayModeGetPixelWidth(cm) : 2160u;
    uint16_t sh = cm ? (uint16_t)CGDisplayModeGetPixelHeight(cm) : 1916u;
    if (cm) CGDisplayModeRelease(cm);
    opd2515_kbd::KbdDirectRect sr = opd2515_kbd::logicalRectToSensorRect(nr, (int)rotationDeg, sw, sh);
    uint8_t rotCode = (uint8_t)(opd2515_kbd::normalizeRotationDeg((int)rotationDeg) / 90);
    return [self setDirectTouchRectX0:sr.x0 y0:sr.y0 x1:sr.x1 y1:sr.y1 flags:rotCode];
}

- (BOOL)syncSecondaryLogicalPanelFrame:(NSRect)panelFrame inScreenFrame:(NSRect)screenFrame rotationDeg:(int32_t)rotationDeg {
    if (!_ctrlDev) return NO;
    if (NSIsEmptyRect(panelFrame) || screenFrame.size.width <= 1.0 || screenFrame.size.height <= 1.0) {
        return [self setDirectTouchRectX0:0 y0:0 x1:0 y1:0 flags:opd2515_kbd::kKbdRectFlagSecondary];
    }
    opd2515_kbd::NormRect nr;
    nr.x0 = (panelFrame.origin.x - screenFrame.origin.x) / screenFrame.size.width;
    nr.x1 = (NSMaxX(panelFrame) - screenFrame.origin.x) / screenFrame.size.width;
    nr.y0 = (NSMaxY(screenFrame) - NSMaxY(panelFrame)) / screenFrame.size.height;
    nr.y1 = (NSMaxY(screenFrame) - panelFrame.origin.y) / screenFrame.size.height;
    CGDisplayModeRef cm = CGDisplayCopyDisplayMode(CGMainDisplayID());
    uint16_t sw = cm ? (uint16_t)CGDisplayModeGetPixelWidth(cm) : 2160u;
    uint16_t sh = cm ? (uint16_t)CGDisplayModeGetPixelHeight(cm) : 1916u;
    if (cm) CGDisplayModeRelease(cm);
    opd2515_kbd::KbdDirectRect sr = opd2515_kbd::logicalRectToSensorRect(nr, (int)rotationDeg, sw, sh);
    uint8_t rotCode = (uint8_t)(opd2515_kbd::normalizeRotationDeg((int)rotationDeg) / 90) | opd2515_kbd::kKbdRectFlagSecondary;
    return [self setDirectTouchRectX0:sr.x0 y0:sr.y0 x1:sr.x1 y1:sr.y1 flags:rotCode];
}

- (BOOL)clearDirectTouchRect {
    return [self setDirectTouchRectX0:0 y0:0 x1:0 y1:0 flags:0];
}

// -----------------------------------------------------------------------------
// External Physical Keyboard Monitor
// -----------------------------------------------------------------------------
- (void)setupExternalKeyboardMonitor {
    _extKbdMgr = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
    if (!_extKbdMgr) return;
    NSDictionary *match = @{
        @(kIOHIDDeviceUsagePageKey): @(0x01),
        @(kIOHIDDeviceUsageKey):     @(0x06),
    };
    IOHIDManagerSetDeviceMatching(_extKbdMgr, (__bridge CFDictionaryRef)match);
    IOHIDManagerRegisterDeviceMatchingCallback(_extKbdMgr, onExtKbdMatched, (__bridge void *)self);
    IOHIDManagerRegisterDeviceRemovalCallback(_extKbdMgr, onExtKbdRemoved, (__bridge void *)self);
    IOHIDManagerScheduleWithRunLoop(_extKbdMgr, CFRunLoopGetMain(), kCFRunLoopDefaultMode);
    IOHIDManagerOpen(_extKbdMgr, kIOHIDOptionsTypeNone);

    CFSetRef devs = IOHIDManagerCopyDevices(_extKbdMgr);
    if (devs) {
        CFIndex cnt = CFSetGetCount(devs);
        if (cnt > 0) {
            std::vector<IOHIDDeviceRef> arr((size_t)cnt, NULL);
            CFSetGetValues(devs, (const void **)arr.data());
            for (IOHIDDeviceRef d : arr) {
                if (d && !isSelfVirtualKeyboard(d)) {
                    [_extKbdSet addObject:[NSValue valueWithPointer:d]];
                }
            }
        }
        CFRelease(devs);
    }
    _hasExternalHardwareKeyboard = (_extKbdSet.count > 0);
}

- (void)handleExternalKeyboardDevice:(IOHIDDeviceRef)dev added:(BOOL)added {
    NSValue *key = [NSValue valueWithPointer:dev];
    if (added) [_extKbdSet addObject:key];
    else       [_extKbdSet removeObject:key];
    BOOL nowHas = (_extKbdSet.count > 0);
    if (nowHas != _hasExternalHardwareKeyboard) {
        _hasExternalHardwareKeyboard = nowHas;
        if (self.onExternalKeyboardChanged) self.onExternalKeyboardChanged(nowHas);
        [self notifyStateChanged];
    }
}

// -----------------------------------------------------------------------------
// Bidirectional Sync with macOS System Settings -> Trackpad Preferences
// -----------------------------------------------------------------------------
static BOOL readCFBoolPref(CFStringRef key, CFStringRef domain, BOOL fallback) {
    CFPropertyListRef v = CFPreferencesCopyValue(key, domain, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    if (!v) return fallback;
    BOOL res = fallback;
    if (CFGetTypeID(v) == CFBooleanGetTypeID()) res = CFBooleanGetValue((CFBooleanRef)v) ? YES : NO;
    else if (CFGetTypeID(v) == CFNumberGetTypeID()) {
        int iv = 0;
        if (CFNumberGetValue((CFNumberRef)v, kCFNumberIntType, &iv)) res = (iv != 0);
    }
    CFRelease(v);
    return res;
}

static int readCFIntPref(CFStringRef key, CFStringRef domain, int fallback) {
    CFPropertyListRef v = CFPreferencesCopyValue(key, domain, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    if (!v) return fallback;
    int res = fallback;
    if (CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)v, kCFNumberIntType, &res);
    else if (CFGetTypeID(v) == CFBooleanGetTypeID()) res = CFBooleanGetValue((CFBooleanRef)v) ? 1 : 0;
    CFRelease(v);
    return res;
}

static double readCFDoublePref(CFStringRef key, CFStringRef domain, double fallback) {
    CFPropertyListRef v = CFPreferencesCopyValue(key, domain, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    if (!v) return fallback;
    double res = fallback;
    if (CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)v, kCFNumberDoubleType, &res);
    CFRelease(v);
    return res;
}

- (BOOL)loadMacOSTrackpadPreferencesIntoCfg {
    CFPreferencesSynchronize(kCFPreferencesAnyApplication, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSynchronize((__bridge CFStringRef)kDomainMultitouch, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSynchronize((__bridge CFStringRef)kDomainApp, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);

    opd2515_touch::GestureConfig next = _cfg;
    next.naturalScroll = readCFBoolPref(CFSTR("com.apple.swipescrolldirection"), kCFPreferencesAnyApplication, YES);
    double scaling = readCFDoublePref(CFSTR("com.apple.trackpad.scaling"), kCFPreferencesAnyApplication, 0.875);
    next.gainNum = opd2515_touch::macosTrackingScaleToGainQ4(scaling);
    next.gainDen = 16;
    double scrollSpd = readCFDoublePref(CFSTR("com.apple.trackpad.scrolling"), kCFPreferencesAnyApplication, 0.45);
    next.scrollStepPx = opd2515_touch::macosScrollScaleToStepPx(scrollSpd);

    CFStringRef mt = (__bridge CFStringRef)kDomainMultitouch;
    next.enableTapToClick          = readCFBoolPref(CFSTR("Clicking"), mt, YES);
    next.enableTwoFingerRightClick = readCFBoolPref(CFSTR("TrackpadRightClick"), mt, YES);
    next.enableTapDrag             = readCFBoolPref(CFSTR("Dragging"), mt, YES);
    next.enableDragLock            = readCFBoolPref(CFSTR("DragLock"), mt, NO);
    next.enableInertiaScroll       = readCFBoolPref(CFSTR("TrackpadMomentumScroll"), mt, YES);
    next.enableThreeFingerVert     = (readCFIntPref(CFSTR("TrackpadThreeFingerVertSwipeGesture"), mt, 2) != 0);
    next.enableThreeFingerHoriz    = (readCFIntPref(CFSTR("TrackpadThreeFingerHorizSwipeGesture"), mt, 2) != 0);
    next.enableThreeFingerDrag     = readCFBoolPref(CFSTR("TrackpadThreeFingerDrag"), mt, NO);
    next.enableThreeFingerLookup   = (readCFIntPref(CFSTR("TrackpadThreeFingerTapGesture"), mt, 2) != 0);
    next.enableTwoFingerPinch      = readCFBoolPref(CFSTR("TrackpadPinch"), mt, YES);
    int corner                     = readCFIntPref(CFSTR("TrackpadCornerSecondaryClick"), mt, 0);
    next.cornerSecondaryClick      = (corner >= 0 && corner <= 2) ? (uint8_t)corner : 0u;
    next.enableSwipeNav            = readCFBoolPref(CFSTR("AppleEnableSwipeNavigateWithScrolls"), kCFPreferencesAnyApplication, YES);
    next.enableFourFingerVert      = (readCFIntPref(CFSTR("TrackpadFourFingerVertSwipeGesture"), mt, 2) != 0);
    next.enableFourFingerHoriz     = (readCFIntPref(CFSTR("TrackpadFourFingerHorizSwipeGesture"), mt, 2) != 0);
    next.enableRightEdgeNotif      = (readCFIntPref(CFSTR("TrackpadTwoFingerFromRightEdgeSwipeGesture"), mt, 3) != 0);
    next.enableShowDesktopPinch    = (readCFIntPref(CFSTR("TrackpadFiveFingerPinchGesture"), mt, 2) != 0) ||
                                     (readCFIntPref(CFSTR("TrackpadFourFingerPinchGesture"), mt, 2) != 0);
    next.enableSmartZoom           = (readCFIntPref(CFSTR("TrackpadTwoFingerDoubleTapGesture"), mt, 1) != 0);

    CFStringRef app = (__bridge CFStringRef)kDomainApp;
    next.enableFourFingerToggle    = readCFBoolPref(CFSTR("FourFingerDoubleTapToggle"), app, YES);
    next.fourFingerSingleTapToggle = readCFBoolPref(CFSTR("FourFingerToggleSingleTap"), app, NO);
    next.enableEdgeFilter          = readCFBoolPref(CFSTR("EdgePalmRejection"), app, YES);
    next.autoRotateEnable          = readCFBoolPref(CFSTR("AutoRotateEnable"), app, YES);
    next.rotationLocked            = readCFBoolPref(CFSTR("RotationLocked"), app, NO);
    next.dynamicVolumeKeys         = readCFBoolPref(CFSTR("DynamicVolumeKeys"), app, YES);
    _rotationAnimation             = readCFBoolPref(CFSTR("RotationAnimation"), app, YES);
    next.enableThreeFinger         = (next.enableThreeFingerVert || next.enableThreeFingerHoriz);

    BOOL changed = (memcmp(&next, &_cfg, sizeof(next)) != 0);
    _cfg = next;
    return changed;
}

- (void)saveCfgToMacOSTrackpadPreferences {
    _suppressPrefLoop = YES;
    CFStringRef mt  = (__bridge CFStringRef)kDomainMultitouch;
    CFStringRef app = (__bridge CFStringRef)kDomainApp;

    double scaling   = opd2515_touch::gainQ4ToMacosTrackingScale(opd2515_touch::encodeGainQ4(_cfg));
    double scrollSpd = opd2515_touch::scrollStepPxToMacosScrollScale((uint8_t)_cfg.scrollStepPx);

    CFPreferencesSetValue(CFSTR("com.apple.swipescrolldirection"), _cfg.naturalScroll ? kCFBooleanTrue : kCFBooleanFalse,
                          kCFPreferencesAnyApplication, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFNumberRef scNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberDoubleType, &scaling);
    CFPreferencesSetValue(CFSTR("com.apple.trackpad.scaling"), scNum,
                          kCFPreferencesAnyApplication, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFRelease(scNum);
    CFNumberRef scrNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberDoubleType, &scrollSpd);
    CFPreferencesSetValue(CFSTR("com.apple.trackpad.scrolling"), scrNum,
                          kCFPreferencesAnyApplication, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFRelease(scrNum);
    CFPreferencesSetValue(CFSTR("AppleEnableSwipeNavigateWithScrolls"), _cfg.enableSwipeNav ? kCFBooleanTrue : kCFBooleanFalse,
                          kCFPreferencesAnyApplication, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSynchronize(kCFPreferencesAnyApplication, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);

    auto setMTInt = [&](CFStringRef key, int val) {
        CFNumberRef n = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &val);
        CFPreferencesSetValue(key, n, mt, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
        CFRelease(n);
    };
    CFPreferencesSetValue(CFSTR("Clicking"), _cfg.enableTapToClick ? kCFBooleanTrue : kCFBooleanFalse, mt, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSetValue(CFSTR("TrackpadRightClick"), _cfg.enableTwoFingerRightClick ? kCFBooleanTrue : kCFBooleanFalse, mt, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSetValue(CFSTR("Dragging"), _cfg.enableTapDrag ? kCFBooleanTrue : kCFBooleanFalse, mt, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSetValue(CFSTR("DragLock"), _cfg.enableDragLock ? kCFBooleanTrue : kCFBooleanFalse, mt, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSetValue(CFSTR("TrackpadMomentumScroll"), _cfg.enableInertiaScroll ? kCFBooleanTrue : kCFBooleanFalse, mt, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSetValue(CFSTR("TrackpadThreeFingerDrag"), _cfg.enableThreeFingerDrag ? kCFBooleanTrue : kCFBooleanFalse, mt, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSetValue(CFSTR("TrackpadPinch"), _cfg.enableTwoFingerPinch ? kCFBooleanTrue : kCFBooleanFalse, mt, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    setMTInt(CFSTR("TrackpadThreeFingerTapGesture"), _cfg.enableThreeFingerLookup ? 2 : 0);
    setMTInt(CFSTR("TrackpadCornerSecondaryClick"), (int)_cfg.cornerSecondaryClick);
    setMTInt(CFSTR("TrackpadThreeFingerVertSwipeGesture"), _cfg.enableThreeFingerVert ? 2 : 0);
    setMTInt(CFSTR("TrackpadThreeFingerHorizSwipeGesture"), _cfg.enableThreeFingerHoriz ? 2 : 0);
    setMTInt(CFSTR("TrackpadFourFingerVertSwipeGesture"), _cfg.enableFourFingerVert ? 2 : 0);
    setMTInt(CFSTR("TrackpadFourFingerHorizSwipeGesture"), _cfg.enableFourFingerHoriz ? 2 : 0);
    setMTInt(CFSTR("TrackpadTwoFingerFromRightEdgeSwipeGesture"), _cfg.enableRightEdgeNotif ? 3 : 0);
    setMTInt(CFSTR("TrackpadFiveFingerPinchGesture"), _cfg.enableShowDesktopPinch ? 2 : 0);
    setMTInt(CFSTR("TrackpadFourFingerPinchGesture"), _cfg.enableShowDesktopPinch ? 2 : 0);
    setMTInt(CFSTR("TrackpadTwoFingerDoubleTapGesture"), _cfg.enableSmartZoom ? 1 : 0);
    CFPreferencesSynchronize(mt, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);

    CFPreferencesSetValue(CFSTR("FourFingerDoubleTapToggle"), _cfg.enableFourFingerToggle ? kCFBooleanTrue : kCFBooleanFalse, app, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSetValue(CFSTR("FourFingerToggleSingleTap"), _cfg.fourFingerSingleTapToggle ? kCFBooleanTrue : kCFBooleanFalse, app, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSetValue(CFSTR("EdgePalmRejection"), _cfg.enableEdgeFilter ? kCFBooleanTrue : kCFBooleanFalse, app, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSetValue(CFSTR("AutoRotateEnable"), _cfg.autoRotateEnable ? kCFBooleanTrue : kCFBooleanFalse, app, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSetValue(CFSTR("RotationLocked"), _cfg.rotationLocked ? kCFBooleanTrue : kCFBooleanFalse, app, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSetValue(CFSTR("DynamicVolumeKeys"), _cfg.dynamicVolumeKeys ? kCFBooleanTrue : kCFBooleanFalse, app, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSetValue(CFSTR("RotationAnimation"), _rotationAnimation ? kCFBooleanTrue : kCFBooleanFalse, app, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSynchronize(app, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);

    __weak __typeof__(self) weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(220 * NSEC_PER_MSEC)), dispatch_get_main_queue(), ^{
        OPDTouchBridge *s = weakSelf;
        if (s) s->_suppressPrefLoop = NO;
    });
}

- (void)setupDistributedNotifications {
    NSDistributedNotificationCenter *dnc = [NSDistributedNotificationCenter defaultCenter];
    NSArray<NSString *> *sysNotifs = @[
        @"TrackingDidChangeNotification",
        @"SwipeScrollDirectionDidChangeNotification",
        @"TapBehaviorDidChangeNotification",
        @"com.apple.AppleMultitouchTrackpadDomainDidChangeNotification",
    ];
    for (NSString *name in sysNotifs) {
        [dnc addObserver:self selector:@selector(onMacOSTrackpadPrefChanged:) name:name object:nil];
    }
    [dnc addObserver:self selector:@selector(onExternalSetMode:) name:kNotifSetMode object:nil];
    [dnc addObserver:self selector:@selector(onExternalTogglePanel:) name:kNotifTogglePanel object:nil];
    [dnc addObserver:self selector:@selector(onExternalSetRotation:) name:kNotifSetRotation object:nil];
    [dnc addObserver:self selector:@selector(onExternalToggleRotLock:) name:kNotifToggleRotLock object:nil];
    [dnc addObserver:self selector:@selector(onExternalSetAutoRotate:) name:kNotifSetAutoRotate object:nil];
    [dnc addObserver:self selector:@selector(onExternalSetDynVol:) name:kNotifSetDynVol object:nil];
    [dnc addObserver:self selector:@selector(onExternalSetRotAnim:) name:kNotifSetRotAnim object:nil];
    [dnc addObserver:self selector:@selector(onExternalControlAction:) name:kNotifControlAction object:nil];
}

- (void)onMacOSTrackpadPrefChanged:(NSNotification *)note {
    (void)note;
    if (_suppressPrefLoop) return;
    if ([self loadMacOSTrackpadPreferencesIntoCfg]) {
        [self pushConfigToKernelWithMode:0];
        [self notifyStateChanged];
    }
}

- (void)onExternalSetMode:(NSNotification *)note {
    NSString *obj = [note.object isKindOfClass:[NSString class]] ? (NSString *)note.object : nil;
    uint32_t target = 0;
    if ([obj isEqualToString:@"trackpad"] || [obj isEqualToString:@"4"]) target = opd2515_touch::kModeTrackpad;
    else if ([obj isEqualToString:@"touch"] || [obj isEqualToString:@"1"]) target = opd2515_touch::kModeTouch;
    else if ([obj isEqualToString:@"mouse"] || [obj isEqualToString:@"2"]) target = opd2515_touch::kModeMouse;
    else if ([obj isEqualToString:@"toggle"]) {
        target = (_mode == opd2515_touch::kModeTrackpad) ? opd2515_touch::kModeTouch : opd2515_touch::kModeTrackpad;
    }
    if (target >= 1u && target <= 4u) [self setTouchMode:target];
}

- (void)onExternalTogglePanel:(NSNotification *)note {
    (void)note;
    if (self.onTogglePanelRequested) self.onTogglePanelRequested();
}

- (void)onExternalSetRotation:(NSNotification *)note {
    NSString *obj = [note.object isKindOfClass:[NSString class]] ? (NSString *)note.object : nil;
    if (!obj) return;
    [self setDisplayRotationDeg:(int32_t)[obj intValue] fromUser:YES];
}

- (void)onExternalToggleRotLock:(NSNotification *)note {
    NSString *obj = [note.object isKindOfClass:[NSString class]] ? (NSString *)note.object : nil;
    if ([obj isEqualToString:@"1"]) [self setRotationLockedValue:YES];
    else if ([obj isEqualToString:@"0"]) [self setRotationLockedValue:NO];
    else [self toggleRotationLock];
}

- (void)onExternalSetAutoRotate:(NSNotification *)note {
    NSString *obj = [note.object isKindOfClass:[NSString class]] ? (NSString *)note.object : nil;
    if (obj) [self setAutoRotateEnableValue:[obj isEqualToString:@"1"]];
}

- (void)onExternalSetDynVol:(NSNotification *)note {
    NSString *obj = [note.object isKindOfClass:[NSString class]] ? (NSString *)note.object : nil;
    if (obj) [self setDynamicVolumeKeysValue:[obj isEqualToString:@"1"]];
}

- (void)onExternalSetRotAnim:(NSNotification *)note {
    NSString *obj = [note.object isKindOfClass:[NSString class]] ? (NSString *)note.object : nil;
    if (obj) [self setRotationAnimationValue:[obj isEqualToString:@"1"]];
}

- (void)onExternalControlAction:(NSNotification *)note {
    NSString *obj = [note.object isKindOfClass:[NSString class]] ? (NSString *)note.object : nil;
    if (!obj) return;
    NSRange eq = [obj rangeOfString:@"="];
    if (eq.location == NSNotFound) return;
    NSString *action = [obj substringToIndex:eq.location];
    NSString *val = [obj substringFromIndex:eq.location + 1];
    if ([action isEqualToString:@"touch_mode"]) {
        if ([val isEqualToString:@"trackpad"]) [self setTouchMode:opd2515_touch::kModeTrackpad];
        else if ([val isEqualToString:@"mouse"]) [self setTouchMode:opd2515_touch::kModeMouse];
        else [self setTouchMode:opd2515_touch::kModeTouch];
    } else if ([action isEqualToString:@"rotation_lock"]) {
        [self setRotationLockedValue:[val isEqualToString:@"1"]];
    } else if ([action isEqualToString:@"auto_rotate"]) {
        [self setAutoRotateEnableValue:[val isEqualToString:@"1"]];
    }
    if (self.onControlAction) {
        self.onControlAction(action, val);
    }
}

- (void)syncControlWidgetStateWithKeyboardVisible:(BOOL)kbdVis
                                      displayMode:(int32_t)displayMode
                                    chargeLimitOn:(BOOL)chgOn
                                   chargeLimitPct:(int32_t)chgPct
                                        powerMode:(int32_t)powerMode {
    static NSString *sLastJson = nil;
    NSString *modeName = (_mode == opd2515_touch::kModeTrackpad) ? @"trackpad"
                       : (_mode == opd2515_touch::kModeMouse ? @"mouse" : @"touch");
    NSDictionary *dict = @{
        @"touchMode": modeName,
        @"keyboardVisible": @(kbdVis),
        @"rotationLocked": @(_cfg.rotationLocked),
        @"rotationDeg": @(_displayRotDeg),
        @"autoRotate": @(_cfg.autoRotateEnable),
        @"displayMode": @(displayMode),
        @"chargeLimitOn": @(chgOn),
        @"chargeLimitPct": @(chgPct > 0 ? chgPct : 80),
        @"powerMode": @(powerMode),
    };
    NSData *data = [NSJSONSerialization dataWithJSONObject:dict options:NSJSONWritingSortedKeys error:nil];
    if (!data) return;
    NSString *json = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
    if (sLastJson && [sLastJson isEqualToString:json]) return;
    sLastJson = json;
    [data writeToFile:kControlStatePath options:NSDataWritingAtomic error:nil];
    opd_reload_control_center();
}

- (void)pollKernelModeAndPrefsLight {
    if (!isSessionOnConsole()) return;
    [self checkKernelGestureAction];
    [self checkKernelOrientProperty];
    int32_t nowDeg = readCurrentDisplayRotationDeg();
    if (nowDeg != _displayRotDeg) {
        _displayRotDeg = nowDeg;
        _cfg.displayRotation = (uint8_t)((nowDeg / 90) & 3);
        [self pushConfigToKernelWithMode:0];
        [self writeSharedRotationState];
        [self postOrientationDidChange];
        [self notifyStateChanged];
    }
    uint32_t m = _mode, s = _modeSeq;
    if ([self readKernelModeFromIORegistry:&m seq:&s]) {
        if (m != _mode || (s != _modeSeq && _modeSeq != 0)) {
            _mode = m;
            _modeSeq = s;
            [self writeSharedModeState];
            [self notifyStateChanged];
            [self notifyModeSwitched:_mode];
        }
    }
    if (!_suppressPrefLoop && [self loadMacOSTrackpadPreferencesIntoCfg]) {
        [self pushConfigToKernelWithMode:0];
        [self notifyStateChanged];
    }
}

- (void)writeSharedModeState {
    NSString *name = (_mode == opd2515_touch::kModeTrackpad) ? @"trackpad"
                   : (_mode == opd2515_touch::kModeMouse ? @"mouse" : @"touch");
    [name writeToFile:kStateFilePath atomically:YES encoding:NSUTF8StringEncoding error:nil];

    CFStringRef app = (__bridge CFStringRef)kDomainApp;
    CFPreferencesSetValue(CFSTR("CurrentMode"), (__bridge CFStringRef)name,
                          app, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    int isTp = (_mode == opd2515_touch::kModeTrackpad) ? 1 : 0;
    CFNumberRef isTpNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &isTp);
    CFPreferencesSetValue(CFSTR("IsTrackpadMode"), isTpNum,
                          app, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFRelease(isTpNum);
    CFPreferencesSynchronize(app, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
}

@end
