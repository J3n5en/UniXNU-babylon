/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Xiaomi MIX Fold 3 (babylon) CoreMediaIO Camera Extension (CMIOExtension).
 *
 * Exposes two native built-in cameras to Photo Booth, FaceTime, QuickTime,
 * WeChat, Chrome, and system_profiler SPCameraDataType:
 *   - Xiaomi MIX Fold 3 Camera (Front) -> FrontInner / FrontOuter
 *   - Xiaomi MIX Fold 3 Camera (Rear)  -> RearMain / RearUW / RearTele32 / RearTele5x
 *
 * Consumes frames from kernel IOService "BabylonCamera" (BabylonCameraUserClient)
 * via shared-memory SPSC ring (BabylonCameraAbi.h) and falls back cleanly to a
 * deterministic moving SMPTE test pattern when BABYLON_CAM_TEST_PATTERN=1,
 * TestPatternMode=1, or kernel hwLevel < kBabylonCamLevelDmaRaw.
 */
#import <Accelerate/Accelerate.h>
#import <CoreFoundation/CoreFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreMediaIO/CoreMediaIO.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurfaceRef.h>
#import <os/log.h>

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <mach/mach_time.h>
#include <mach/mach_vm.h>
#include <notify.h>
#include <vector>

#include "BabylonCameraAbi.h"
#include "BabylonCameraDevices.h"
#include "BabylonCameraFramePack.h"

/* Runtime-resolved macOS 27.x CoreMediaIO stream position key (1=Front, 2=Back). */
static CMIOExtensionProperty resolveStreamPositionProperty(void) {
    static CMIOExtensionProperty cached = nil;
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        void *sym = dlsym(RTLD_DEFAULT, "CMIOExtensionPropertyStreamPosition");
        if (sym) {
            cached = *(__unsafe_unretained CMIOExtensionProperty *)sym;
        }
    });
    return cached;
}

static os_log_t gCamLog = NULL;
static std::atomic<int> gNotifyStateToken{NOTIFY_TOKEN_INVALID};

namespace {

struct StreamFormatSpec {
    uint32_t width;
    uint32_t height;
    OSType pixelFormat; /* kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange or kCVPixelFormatType_32BGRA */
    uint32_t minFps;
    uint32_t maxFps;
};

/*
 * Order puts 720p30 NV12 ('420v') first for Photo Booth / FaceTime / WeChat compatibility
 * (>= 640x480, >= 24 fps, avoids BGRA->420v luma conversion damage) while also offering
 * 1080p30 NV12, 720p30/1080p30 BGRA (QuickTime), and 640x480 NV12.
 */
static constexpr StreamFormatSpec kFormatSpecs[] = {
    {1280u,  720u, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 15u, 30u},
    {1920u, 1080u, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 15u, 30u},
    {1280u,  720u, kCVPixelFormatType_32BGRA,                       15u, 30u},
    {1920u, 1080u, kCVPixelFormatType_32BGRA,                       15u, 30u},
    { 640u,  480u, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 15u, 30u},
};
static constexpr size_t kFormatSpecCount = sizeof(kFormatSpecs) / sizeof(kFormatSpecs[0]);
static constexpr NSInteger kMinPoolBuffers = 24; /* VideoToolbox SW H.264 holds 14-15 frames */

static uint64_t hostTimeNowNs() {
    static mach_timebase_info_data_t tb = {0, 0};
    if (tb.denom == 0) mach_timebase_info(&tb);
    const uint64_t t = mach_absolute_time();
    return (uint64_t)(((__uint128_t)t * tb.numer) / tb.denom);
}

static NSDictionary *cmTimeToDict(CMTime t) {
    return CFBridgingRelease(CMTimeCopyAsDictionary(t, kCFAllocatorDefault));
}

static bool isDurationValidForFormat(size_t idx, CMTime t) {
    if (idx >= kFormatSpecCount || !CMTIME_IS_NUMERIC(t) || t.epoch != 0 || t.value <= 0 || t.timescale <= 0) {
        return false;
    }
    const StreamFormatSpec &f = kFormatSpecs[idx];
    const __int128 lhsMax = (__int128)t.value * (int64_t)f.maxFps;
    const __int128 lhsMin = (__int128)t.value * (int64_t)f.minFps;
    return lhsMax >= t.timescale && lhsMin <= t.timescale;
}

static int readPrefInt(CFStringRef key, int fallback) {
    /* 1. Try system-wide /Library/Preferences (cross-UID readable by _cmiodalassistants uid 262) */
    CFPropertyListRef anyVal = CFPreferencesCopyValue(key, CFSTR(BABYLON_CAM_PREF_DOMAIN),
                                                      kCFPreferencesAnyUser, kCFPreferencesCurrentHost);
    if (anyVal) {
        int out = fallback;
        if (CFGetTypeID(anyVal) == CFNumberGetTypeID()) {
            CFNumberGetValue((CFNumberRef)anyVal, kCFNumberIntType, &out);
        }
        CFRelease(anyVal);
        return out;
    }
    /* 2. Fallback to current user domain */
    CFPreferencesAppSynchronize(CFSTR(BABYLON_CAM_PREF_DOMAIN));
    Boolean valid = false;
    CFIndex val = CFPreferencesGetAppIntegerValue(key, CFSTR(BABYLON_CAM_PREF_DOMAIN), &valid);
    return valid ? (int)val : fallback;
}

static bool readCrossUidNotifyConfig(uint32_t *outFront, uint32_t *outRear, uint32_t *outPattern) {
    int tok = gNotifyStateToken.load();
    if (tok == NOTIFY_TOKEN_INVALID) return false;
    uint64_t raw = 0u;
    if (notify_get_state(tok, &raw) != NOTIFY_STATUS_OK) return false;
    return babylon_cam_unpack_config_state(raw, outFront, outRear, outPattern) != 0;
}

static bool queryKernelActiveSensor(uint32_t *outSensor) {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(BABYLON_CAM_SERVICE_NAME));
    if (svc == IO_OBJECT_NULL) return false;
    io_connect_t conn = IO_OBJECT_NULL;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), BABYLON_CAM_USERCLIENT_TYPE, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS || conn == IO_OBJECT_NULL) return false;
    BabylonCamDeviceInfo info = {};
    size_t sz = sizeof(info);
    kr = IOConnectCallStructMethod(conn, kBabylonCamSelGetInfo, NULL, 0, &info, &sz);
    IOServiceClose(conn);
    if (kr != KERN_SUCCESS || sz != sizeof(info) || info.version != BABYLON_CAM_ABI_VERSION) return false;
    if (info.activeSensor >= kBabylonCamSensorCount) return false;
    if (outSensor) *outSensor = info.activeSensor;
    return true;
}

static uint32_t selectedPhysicalSensor(bool isRear) {
    /* Priority 1: live cross-UID notifyd state published by uid 501 (BabylonTouchControl / ctl) */
    uint32_t nf = 0u, nr = 0u, np = 0u;
    if (readCrossUidNotifyConfig(&nf, &nr, &np)) {
        return isRear ? nr : nf;
    }
    /* Priority 2: kernel BabylonCamDeviceInfo.activeSensor if matching this camera side */
    uint32_t ks = 0u;
    if (queryKernelActiveSensor(&ks)) {
        if (isRear && ks >= kBabylonCamSensorRearMain && ks < kBabylonCamSensorCount) return ks;
        if (!isRear && (ks == kBabylonCamSensorFrontInner || ks == kBabylonCamSensorFrontOuter)) return ks;
    }
    /* Priority 3: kCFPreferencesAnyUser / current user preferences */
    if (isRear) {
        int s = readPrefInt(CFSTR(BABYLON_CAM_PREF_REAR_SENSOR), (int)kBabylonCamSensorRearUW);
        if (s < (int)kBabylonCamSensorRearMain || s >= (int)kBabylonCamSensorCount) {
            return kBabylonCamSensorRearUW;
        }
        return (uint32_t)s;
    }
    int s = readPrefInt(CFSTR(BABYLON_CAM_PREF_FRONT_SENSOR), (int)kBabylonCamSensorFrontInner);
    if (s != (int)kBabylonCamSensorFrontInner && s != (int)kBabylonCamSensorFrontOuter) {
        return kBabylonCamSensorFrontInner;
    }
    return (uint32_t)s;
}

static int testPatternPolicy() {
    const char *env = getenv("BABYLON_CAM_TEST_PATTERN");
    if (env && env[0] == '1') return 1; /* Force test pattern */
    if (env && env[0] == '0') return 2; /* Force real ring only */
    uint32_t nf = 0u, nr = 0u, np = 0u;
    if (readCrossUidNotifyConfig(&nf, &nr, &np)) {
        return (int)np;
    }
    int p = readPrefInt(CFSTR(BABYLON_CAM_PREF_TEST_PATTERN), 0); /* 0=Auto, 1=ForceOn, 2=ForceOff */
    return (p >= 0 && p <= 2) ? p : 0;
}

static CVReturn createIOSurfacePool(uint32_t width, uint32_t height, OSType pixFmt, CVPixelBufferPoolRef *outPool) {
    NSDictionary *poolAttrs = @{
        (__bridge NSString *)kCVPixelBufferPoolMinimumBufferCountKey : @(kMinPoolBuffers),
    };
    NSMutableDictionary *pbAttrs = [@{
        (__bridge NSString *)kCVPixelBufferWidthKey : @(width),
        (__bridge NSString *)kCVPixelBufferHeightKey : @(height),
        (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey : @(pixFmt),
        (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey : @{},
    } mutableCopy];
    if (pixFmt == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) {
        pbAttrs[(__bridge NSString *)kCVPixelBufferMetalCompatibilityKey] = @YES;
    }
    return CVPixelBufferPoolCreate(kCFAllocatorDefault,
                                   (__bridge CFDictionaryRef)poolAttrs,
                                   (__bridge CFDictionaryRef)pbAttrs,
                                   outPool);
}

static void attachColorProperties(CVPixelBufferRef pb) {
    CVBufferSetAttachment(pb, kCVImageBufferColorPrimariesKey,
                          kCVImageBufferColorPrimaries_ITU_R_709_2,
                          kCVAttachmentMode_ShouldPropagate);
    CVBufferSetAttachment(pb, kCVImageBufferTransferFunctionKey,
                          kCVImageBufferTransferFunction_ITU_R_709_2,
                          kCVAttachmentMode_ShouldPropagate);
    if (CVPixelBufferIsPlanar(pb)) {
        CVBufferSetAttachment(pb, kCVImageBufferYCbCrMatrixKey,
                              kCVImageBufferYCbCrMatrix_ITU_R_709_2,
                              kCVAttachmentMode_ShouldPropagate);
        CVBufferSetAttachment(pb, kCVImageBufferChromaLocationTopFieldKey,
                              kCVImageBufferChromaLocation_Center,
                              kCVAttachmentMode_ShouldPropagate);
    }
}

static bool scaleNv12Plane(const uint8_t *srcY, size_t srcYStride,
                           const uint8_t *srcUV, size_t srcUVStride,
                           uint32_t sw, uint32_t sh,
                           uint8_t *dstY, size_t dstYStride,
                           uint8_t *dstUV, size_t dstUVStride,
                           uint32_t dw, uint32_t dh) {
    if (sw == dw && sh == dh) {
        return babylon_cam_pack_nv12_to_cvplanes(srcY, srcYStride, srcUV, srcUVStride,
                                                 dw, dh, dstY, dstYStride, dstUV, dstUVStride) != 0;
    }
    if ((sw & 1u) || (sh & 1u) || (dw & 1u) || (dh & 1u) || sw < 2u || sh < 2u || dw < 2u || dh < 2u) {
        return false;
    }
    vImage_Buffer sY = {(void *)srcY, sh, sw, srcYStride};
    vImage_Buffer dY = {dstY, dh, dw, dstYStride};
    vImage_Buffer sC = {(void *)srcUV, sh / 2u, sw / 2u, srcUVStride};
    vImage_Buffer dC = {dstUV, dh / 2u, dw / 2u, dstUVStride};
    return vImageScale_Planar8(&sY, &dY, NULL, kvImageNoFlags) == kvImageNoError &&
           vImageScale_CbCr8(&sC, &dC, NULL, kvImageNoFlags) == kvImageNoError;
}

static bool scaleBgraPlane(const uint8_t *src, size_t srcStride, uint32_t sw, uint32_t sh,
                           uint8_t *dst, size_t dstStride, uint32_t dw, uint32_t dh) {
    if (sw == dw && sh == dh) {
        return babylon_cam_pack_bgra_to_cvplane(src, srcStride, dw, dh, dst, dstStride) != 0;
    }
    if (sw == 0u || sh == 0u || dw == 0u || dh == 0u) return false;
    vImage_Buffer s = {(void *)src, sh, sw, srcStride};
    vImage_Buffer d = {dst, dh, dw, dstStride};
    return vImageScale_ARGB8888(&s, &d, NULL, kvImageNoFlags) == kvImageNoError;
}

static bool isMappingReadOnly(mach_vm_address_t addr) {
    mach_vm_address_t regionAddr = addr;
    mach_vm_size_t regionSize = 0;
    vm_region_basic_info_data_64_t info = {};
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t objName = MACH_PORT_NULL;
    kern_return_t kr = mach_vm_region(mach_task_self(), &regionAddr, &regionSize,
                                      VM_REGION_BASIC_INFO_64,
                                      (vm_region_info_t)&info, &count, &objName);
    if (objName != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), objName);
    if (kr != KERN_SUCCESS) return true; /* Safe default: never mutate if unknown */
    return (info.protection & VM_PROT_WRITE) == 0;
}

} /* namespace */

/* -------------------------------------------------------------------------- */
/* CMIOExtensionStreamSource                                                  */
/* -------------------------------------------------------------------------- */
@interface BabylonCameraStreamSource : NSObject <CMIOExtensionStreamSource>
@property(nonatomic, strong) CMIOExtensionStream *stream;
- (instancetype)initWithRear:(BOOL)isRear;
- (void)reloadUserConfig;
@end

@implementation BabylonCameraStreamSource {
    BOOL _isRear;
    NSArray<CMIOExtensionStreamFormat *> *_formats;
    CMFormatDescriptionRef _formatDescs[kFormatSpecCount];
    CVPixelBufferPoolRef _pools[kFormatSpecCount];

    NSObject *_lifecycleLock;
    dispatch_queue_t _outputQueue;
    dispatch_source_t _timer;
    dispatch_semaphore_t _timerCancelled;
    std::atomic<bool> _running;

    /* Owned by _outputQueue */
    NSUInteger _activeFormatIndex;
    CMTime _frameDuration;
    CMTime _maxFrameDuration;
    uint32_t _activeSensorId;
    int _patternPolicy;
    BOOL _configDirty;
    uint64_t _frameCounter;
    uint64_t _lastRingSeq;
    uint64_t _lastSentHostNs;
    uint64_t _ringFramesDelivered;
    uint64_t _repeatedFramesDelivered;
    uint64_t _patternFramesDelivered;
    uint64_t _streamStartNs;
    BOOL _hasLastRealFrame;
    BabylonCamSlotMeta _lastRealMeta;
    uint64_t _lastRealFrameNs;

    /* Kernel IOUserClient state (owned by _outputQueue while streaming) */
    io_connect_t _ioConn;
    mach_vm_address_t _ringAddr;
    mach_vm_size_t _ringSize;
    BOOL _ringReadOnly;
    BOOL _kernelStreaming;
    uint32_t _kernelHwLevel;
    std::vector<uint8_t> _scratchRingFrame;
    std::vector<uint8_t> _lastRealFrameBuf;
    std::vector<uint8_t> _scratchConvert;
}

- (instancetype)initWithRear:(BOOL)isRear {
    if (!(self = [super init])) return nil;
    _isRear = isRear;
    _lifecycleLock = [NSObject new];
    _outputQueue = dispatch_queue_create(isRear ? "com.babylon.Camera.rear.output" : "com.babylon.Camera.front.output",
                                         DISPATCH_QUEUE_SERIAL);
    _running.store(false);
    _activeFormatIndex = 0;
    _frameDuration = CMTimeMake(1, 30);
    _maxFrameDuration = CMTimeMake(1, 15);
    _activeSensorId = selectedPhysicalSensor(isRear);
    _patternPolicy = testPatternPolicy();

    NSMutableArray<CMIOExtensionStreamFormat *> *formats = [NSMutableArray arrayWithCapacity:kFormatSpecCount];
    for (size_t i = 0; i < kFormatSpecCount; ++i) {
        const StreamFormatSpec &f = kFormatSpecs[i];
        NSMutableDictionary *ext = [@{
            (__bridge NSString *)kCMFormatDescriptionExtension_ColorPrimaries :
                (__bridge NSString *)kCMFormatDescriptionColorPrimaries_ITU_R_709_2,
            (__bridge NSString *)kCMFormatDescriptionExtension_TransferFunction :
                (__bridge NSString *)kCMFormatDescriptionTransferFunction_ITU_R_709_2,
        } mutableCopy];
        if (f.pixelFormat == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) {
            ext[(__bridge NSString *)kCMFormatDescriptionExtension_YCbCrMatrix] =
                (__bridge NSString *)kCMFormatDescriptionYCbCrMatrix_ITU_R_709_2;
            ext[(__bridge NSString *)kCMFormatDescriptionExtension_ChromaLocationTopField] =
                (__bridge NSString *)kCMFormatDescriptionChromaLocation_Center;
        }
        OSStatus st = CMVideoFormatDescriptionCreate(kCFAllocatorDefault, f.pixelFormat,
                                                     (int32_t)f.width, (int32_t)f.height,
                                                     (__bridge CFDictionaryRef)ext, &_formatDescs[i]);
        if (st != noErr || !_formatDescs[i]) {
            os_log_error(gCamLog, "format desc create failed idx=%zu err=%d", i, (int)st);
            return nil;
        }
        CMIOExtensionStreamFormat *sf =
            [CMIOExtensionStreamFormat streamFormatWithFormatDescription:_formatDescs[i]
                                                        maxFrameDuration:CMTimeMake(1, (int32_t)f.minFps)
                                                        minFrameDuration:CMTimeMake(1, (int32_t)f.maxFps)
                                                     validFrameDurations:nil];
        [formats addObject:sf];
        CVReturn cvr = createIOSurfacePool(f.width, f.height, f.pixelFormat, &_pools[i]);
        if (cvr != kCVReturnSuccess || !_pools[i]) {
            os_log_error(gCamLog, "pixel buffer pool create failed idx=%zu err=%d", i, (int)cvr);
            return nil;
        }
    }
    _formats = [formats copy];
    return self;
}

- (void)dealloc {
    [self closeKernelOnOutputQueue];
    for (size_t i = 0; i < kFormatSpecCount; ++i) {
        if (_formatDescs[i]) CFRelease(_formatDescs[i]);
        if (_pools[i]) CVPixelBufferPoolRelease(_pools[i]);
    }
}

- (NSArray<CMIOExtensionStreamFormat *> *)formats {
    return _formats;
}

- (NSSet<CMIOExtensionProperty> *)availableProperties {
    NSMutableSet<CMIOExtensionProperty> *props = [NSMutableSet setWithObjects:
        CMIOExtensionPropertyStreamActiveFormatIndex,
        CMIOExtensionPropertyStreamFrameDuration,
        CMIOExtensionPropertyStreamMaxFrameDuration,
        nil];
    CMIOExtensionProperty posProp = resolveStreamPositionProperty();
    if (posProp != nil) {
        [props addObject:posProp];
    }
    return props;
}

- (CMIOExtensionStreamProperties *)streamPropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties
                                                           error:(NSError **)outError {
    (void)outError;
    CMIOExtensionStreamProperties *p = [CMIOExtensionStreamProperties streamPropertiesWithDictionary:@{}];
    dispatch_sync(_outputQueue, ^{
        if ([properties containsObject:CMIOExtensionPropertyStreamActiveFormatIndex]) {
            p.activeFormatIndex = @(self->_activeFormatIndex);
        }
        if ([properties containsObject:CMIOExtensionPropertyStreamFrameDuration]) {
            p.frameDuration = cmTimeToDict(self->_frameDuration);
        }
        if ([properties containsObject:CMIOExtensionPropertyStreamMaxFrameDuration]) {
            p.maxFrameDuration = cmTimeToDict(self->_maxFrameDuration);
        }
        CMIOExtensionProperty posProp = resolveStreamPositionProperty();
        if (posProp != nil && [properties containsObject:posProp]) {
            /* AVCaptureDevicePositionFront = 1, AVCaptureDevicePositionBack = 2 */
            [p setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:@(self->_isRear ? 2 : 1)]
                    forProperty:posProp];
        }
    });
    return p;
}

- (void)retimeOnOutputQueue {
    if (!_timer) return;
    double sec = CMTimeGetSeconds(_frameDuration);
    if (sec < 1.0 / 60.0) sec = 1.0 / 30.0;
    if (sec > 1.0 / 15.0) sec = 1.0 / 15.0;
    uint64_t intervalNs = (uint64_t)llround(sec * (double)NSEC_PER_SEC);
    dispatch_source_set_timer(_timer, DISPATCH_TIME_NOW, intervalNs, NSEC_PER_MSEC);
}

- (BOOL)setStreamProperties:(CMIOExtensionStreamProperties *)properties error:(NSError **)outError {
    NSNumber *reqIdx = properties.activeFormatIndex;
    NSDictionary *reqDur = properties.frameDuration;
    NSDictionary *reqMax = properties.maxFrameDuration;
    __block BOOL ok = NO;
    dispatch_sync(_outputQueue, ^{
        NSUInteger nextIdx = self->_activeFormatIndex;
        if (reqIdx) {
            NSInteger idxVal = reqIdx.integerValue;
            if (idxVal < 0 || (size_t)idxVal >= kFormatSpecCount) return;
            nextIdx = (NSUInteger)idxVal;
        }
        CMTime dur = reqDur ? CMTimeMakeFromDictionary((__bridge CFDictionaryRef)reqDur) : self->_frameDuration;
        CMTime maxDur = reqMax ? CMTimeMakeFromDictionary((__bridge CFDictionaryRef)reqMax) : self->_maxFrameDuration;
        if (!isDurationValidForFormat(nextIdx, dur)) dur = CMTimeMake(1, 30);
        if (!isDurationValidForFormat(nextIdx, maxDur)) maxDur = CMTimeMake(1, 15);
        if (CMTimeCompare(dur, maxDur) > 0) {
            if (reqDur && !reqMax) maxDur = dur;
            else if (reqMax && !reqDur) dur = maxDur;
            else return;
        }
        BOOL changed = (nextIdx != self->_activeFormatIndex) ||
                       (CMTimeCompare(dur, self->_frameDuration) != 0);
        if (nextIdx != self->_activeFormatIndex) {
            CVPixelBufferPoolFlush(self->_pools[self->_activeFormatIndex], kCVPixelBufferPoolFlushExcessBuffers);
        }
        self->_activeFormatIndex = nextIdx;
        self->_frameDuration = dur;
        self->_maxFrameDuration = maxDur;
        [self->_stream notifyPropertiesChanged:@{
            CMIOExtensionPropertyStreamActiveFormatIndex : [CMIOExtensionPropertyState propertyStateWithValue:@(nextIdx)],
            CMIOExtensionPropertyStreamFrameDuration     : [CMIOExtensionPropertyState propertyStateWithValue:cmTimeToDict(dur)],
            CMIOExtensionPropertyStreamMaxFrameDuration  : [CMIOExtensionPropertyState propertyStateWithValue:cmTimeToDict(maxDur)],
        }];
        if (changed) {
            self->_configDirty = YES;
            [self retimeOnOutputQueue];
            if (self->_running.load() && self->_kernelStreaming) {
                [self restartKernelStreamOnOutputQueue];
            }
        }
        ok = YES;
    });
    if (!ok && outError) {
        *outError = [NSError errorWithDomain:NSPOSIXErrorDomain code:EINVAL userInfo:nil];
    }
    return ok;
}

- (BOOL)authorizedToStartStreamForClient:(CMIOExtensionClient *)client {
    (void)client;
    return YES;
}

- (void)reloadUserConfig {
    dispatch_async(_outputQueue, ^{
        uint32_t newSensor = selectedPhysicalSensor(self->_isRear);
        int newPolicy = testPatternPolicy();
        BOOL changed = (newSensor != self->_activeSensorId) || (newPolicy != self->_patternPolicy);
        self->_activeSensorId = newSensor;
        self->_patternPolicy = newPolicy;
        if (changed && self->_running.load()) {
            os_log(gCamLog, "camera config reloaded rear=%d sensor=%u policy=%d",
                   self->_isRear ? 1 : 0, newSensor, newPolicy);
            [self restartKernelStreamOnOutputQueue];
        }
    });
}

/* -------------------------------------------------------------------------- */
/* Kernel BabylonCameraUserClient lifecycle (always called on _outputQueue)   */
/* -------------------------------------------------------------------------- */
- (void)openKernelOnOutputQueue {
    [self closeKernelOnOutputQueue];
    _kernelHwLevel = kBabylonCamLevelOff;
    _streamStartNs = hostTimeNowNs();
    if (_patternPolicy == 1) {
        os_log(gCamLog, "camera rear=%d force local test pattern", _isRear ? 1 : 0);
        return;
    }

    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(BABYLON_CAM_SERVICE_NAME));
    if (svc == IO_OBJECT_NULL) {
        os_log(gCamLog, "BabylonCamera IOService absent; falling back to local diagnostic test pattern");
        return;
    }
    io_connect_t conn = IO_OBJECT_NULL;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), BABYLON_CAM_USERCLIENT_TYPE, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS || conn == IO_OBJECT_NULL) {
        os_log_error(gCamLog, "IOServiceOpen(BabylonCamera) failed kr=%#x; using test pattern fallback", kr);
        return;
    }

    BabylonCamDeviceInfo info = {};
    size_t infoSize = sizeof(info);
    kr = IOConnectCallStructMethod(conn, kBabylonCamSelGetInfo, NULL, 0, &info, &infoSize);
    if (kr != KERN_SUCCESS || infoSize != sizeof(info) || info.version != BABYLON_CAM_ABI_VERSION) {
        os_log_error(gCamLog, "kBabylonCamSelGetInfo failed kr=%#x ver=%u", kr, info.version);
        IOServiceClose(conn);
        return;
    }
    _kernelHwLevel = info.hwLevel;

    mach_vm_address_t addr = 0;
    mach_vm_size_t sz = 0;
    kr = IOConnectMapMemory64(conn, BABYLON_CAM_MEMORY_RING, mach_task_self(), &addr, &sz, kIOMapAnywhere);
    if (kr != KERN_SUCCESS) {
        kr = IOConnectMapMemory64(conn, BABYLON_CAM_MEMORY_RING, mach_task_self(), &addr, &sz,
                                  kIOMapAnywhere | kIOMapReadOnly);
    }
    if (kr != KERN_SUCCESS || addr == 0 || sz < BABYLON_CAM_RING_TOTAL_BYTES) {
        os_log_error(gCamLog, "IOConnectMapMemory64 failed kr=%#x sz=%llu", kr, sz);
        IOServiceClose(conn);
        return;
    }

    _ioConn = conn;
    _ringAddr = addr;
    _ringSize = sz;
    _ringReadOnly = isMappingReadOnly(addr) ? YES : NO;
    _lastRingSeq = 0;
    if (_scratchRingFrame.size() < BABYLON_CAM_SLOT_BYTES) {
        _scratchRingFrame.resize(BABYLON_CAM_SLOT_BYTES);
    }
    if (_lastRealFrameBuf.size() < BABYLON_CAM_SLOT_BYTES) {
        _lastRealFrameBuf.resize(BABYLON_CAM_SLOT_BYTES);
    }

    [self startKernelStreamOnOutputQueue];
}

- (void)startKernelStreamOnOutputQueue {
    if (_ioConn == IO_OBJECT_NULL) return;
    const StreamFormatSpec &spec = kFormatSpecs[_activeFormatIndex];
    BabylonCamStreamConfig cfg = {};
    cfg.version = BABYLON_CAM_ABI_VERSION;
    cfg.sensorId = _activeSensorId;
    cfg.pixelFormat = (spec.pixelFormat == kCVPixelFormatType_32BGRA)
                          ? kBabylonCamPixFmtBGRA
                          : kBabylonCamPixFmtNV12;
    cfg.width = spec.width;
    cfg.height = spec.height;
    cfg.fps = 30u;
    cfg.flags = (_patternPolicy == 2) ? 0u : kBabylonCamStreamFlagAllowTestPattern;

    BabylonCamStreamStatus st = {};
    size_t stSize = sizeof(st);
    kern_return_t kr = IOConnectCallStructMethod(_ioConn, kBabylonCamSelStartStream,
                                                 &cfg, sizeof(cfg), &st, &stSize);
    if (kr == KERN_SUCCESS && stSize == sizeof(st) && st.streamState == kBabylonCamStateStreaming) {
        _kernelStreaming = YES;
        os_log(gCamLog, "BabylonCamera kernel stream started sensor=%u %ux%u fmt=%#x hwLevel=%u ro=%d",
               cfg.sensorId, cfg.width, cfg.height, cfg.pixelFormat, _kernelHwLevel, _ringReadOnly ? 1 : 0);
    } else {
        _kernelStreaming = NO;
        os_log(gCamLog, "BabylonCamera kernel StartStream deferred kr=%#x state=%u; using fallback",
               kr, st.streamState);
    }
}

- (void)restartKernelStreamOnOutputQueue {
    if (_ioConn != IO_OBJECT_NULL && _kernelStreaming) {
        BabylonCamStreamStatus st = {};
        size_t stSize = sizeof(st);
        (void)IOConnectCallStructMethod(_ioConn, kBabylonCamSelStopStream, NULL, 0, &st, &stSize);
        _kernelStreaming = NO;
    }
    [self openKernelOnOutputQueue];
}

- (void)closeKernelOnOutputQueue {
    if (_ioConn != IO_OBJECT_NULL) {
        if (_kernelStreaming) {
            BabylonCamStreamStatus st = {};
            size_t stSize = sizeof(st);
            (void)IOConnectCallStructMethod(_ioConn, kBabylonCamSelStopStream, NULL, 0, &st, &stSize);
            _kernelStreaming = NO;
        }
        if (_ringAddr != 0) {
            IOConnectUnmapMemory64(_ioConn, BABYLON_CAM_MEMORY_RING, mach_task_self(), _ringAddr);
            _ringAddr = 0;
            _ringSize = 0;
        }
        IOServiceClose(_ioConn);
        _ioConn = IO_OBJECT_NULL;
    }
    _lastRingSeq = 0;
    _hasLastRealFrame = NO;
    memset(&_lastRealMeta, 0, sizeof(_lastRealMeta));
    _lastRealFrameNs = 0;
    _streamStartNs = 0;
}

/* -------------------------------------------------------------------------- */
/* Frame packing & delivery (always on _outputQueue)                          */
/* -------------------------------------------------------------------------- */
- (BOOL)packRingFrame:(const BabylonCamSlotMeta &)meta
              payload:(const uint8_t *)payload
               intoPB:(CVPixelBufferRef)pb
                 spec:(const StreamFormatSpec &)spec {
    if (CVPixelBufferLockBaseAddress(pb, 0) != kCVReturnSuccess) return NO;
    BOOL ok = NO;

    if (spec.pixelFormat == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) {
        uint8_t *dstY = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
        size_t dstYStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
        uint8_t *dstUV = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
        size_t dstUVStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);

        if (meta.pixelFormat == kBabylonCamPixFmtNV12) {
            ok = scaleNv12Plane(payload, meta.stride,
                                payload + meta.uvOffset, meta.uvStride,
                                meta.width, meta.height,
                                dstY, dstYStride, dstUV, dstUVStride,
                                spec.width, spec.height) ? YES : NO;
        } else if (meta.pixelFormat == kBabylonCamPixFmtBGRA) {
            if (meta.width == spec.width && meta.height == spec.height) {
                ok = babylon_cam_bgra_to_nv12_bt709(payload, meta.stride,
                                                    spec.width, spec.height,
                                                    dstY, dstYStride, dstUV, dstUVStride) ? YES : NO;
            } else {
                const size_t tmpStride = (size_t)spec.width * 4u;
                const size_t tmpBytes = tmpStride * (size_t)spec.height;
                if (_scratchConvert.size() < tmpBytes) _scratchConvert.resize(tmpBytes);
                if (scaleBgraPlane(payload, meta.stride, meta.width, meta.height,
                                   _scratchConvert.data(), tmpStride, spec.width, spec.height)) {
                    ok = babylon_cam_bgra_to_nv12_bt709(_scratchConvert.data(), tmpStride,
                                                        spec.width, spec.height,
                                                        dstY, dstYStride, dstUV, dstUVStride) ? YES : NO;
                }
            }
        }
    } else if (spec.pixelFormat == kCVPixelFormatType_32BGRA) {
        uint8_t *dst = (uint8_t *)CVPixelBufferGetBaseAddress(pb);
        size_t dstStride = CVPixelBufferGetBytesPerRow(pb);

        if (meta.pixelFormat == kBabylonCamPixFmtBGRA) {
            ok = scaleBgraPlane(payload, meta.stride, meta.width, meta.height,
                                dst, dstStride, spec.width, spec.height) ? YES : NO;
        } else if (meta.pixelFormat == kBabylonCamPixFmtNV12) {
            if (meta.width == spec.width && meta.height == spec.height) {
                ok = babylon_cam_nv12_to_bgra_bt709(payload, meta.stride,
                                                    payload + meta.uvOffset, meta.uvStride,
                                                    spec.width, spec.height,
                                                    dst, dstStride) ? YES : NO;
            } else {
                const size_t yBytes = (size_t)spec.width * (size_t)spec.height;
                const size_t uvBytes = yBytes / 2u;
                if (_scratchConvert.size() < yBytes + uvBytes) _scratchConvert.resize(yBytes + uvBytes);
                if (scaleNv12Plane(payload, meta.stride,
                                   payload + meta.uvOffset, meta.uvStride,
                                   meta.width, meta.height,
                                   _scratchConvert.data(), spec.width,
                                   _scratchConvert.data() + yBytes, spec.width,
                                   spec.width, spec.height)) {
                    ok = babylon_cam_nv12_to_bgra_bt709(_scratchConvert.data(), spec.width,
                                                        _scratchConvert.data() + yBytes, spec.width,
                                                        spec.width, spec.height,
                                                        dst, dstStride) ? YES : NO;
                }
            }
        }
    }

    CVPixelBufferUnlockBaseAddress(pb, 0);
    return ok;
}

- (BOOL)renderFallbackPatternIntoPB:(CVPixelBufferRef)pb spec:(const StreamFormatSpec &)spec {
    if (CVPixelBufferLockBaseAddress(pb, 0) != kCVReturnSuccess) return NO;
    BOOL ok = NO;
    if (spec.pixelFormat == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) {
        uint8_t *dstY = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
        size_t dstYStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
        uint8_t *dstUV = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
        size_t dstUVStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
        ok = babylon_cam_render_test_pattern_nv12(dstY, dstYStride, dstUV, dstUVStride,
                                                  spec.width, spec.height,
                                                  _frameCounter, _activeSensorId) ? YES : NO;
    } else {
        uint8_t *dst = (uint8_t *)CVPixelBufferGetBaseAddress(pb);
        size_t dstStride = CVPixelBufferGetBytesPerRow(pb);
        ok = babylon_cam_render_test_pattern_bgra(dst, dstStride,
                                                  spec.width, spec.height,
                                                  _frameCounter, _activeSensorId) ? YES : NO;
    }
    CVPixelBufferUnlockBaseAddress(pb, 0);
    return ok;
}

- (void)tickOnOutputQueue {
    if (!_running.load()) return;
    const NSUInteger fmtIdx = _activeFormatIndex;
    const StreamFormatSpec &spec = kFormatSpecs[fmtIdx];

    const uint64_t nowNs = hostTimeNowNs();
    BabylonCamSlotMeta meta = {};
    size_t copied = 0;
    BabylonCamConsumeResult consumeRes = kBabylonCamConsumeIdle;

    if (_kernelStreaming && _ringAddr != 0 && _patternPolicy != 1) {
        consumeRes = babylon_cam_consume_ring_frame_ex(
            (BabylonCamRingHeader *)(uintptr_t)_ringAddr,
            (const uint8_t *)(uintptr_t)_ringAddr,
            (size_t)_ringSize,
            _lastRingSeq,
            _ringReadOnly ? 1 : 0,
            &meta,
            _scratchRingFrame.data(),
            _scratchRingFrame.size(),
            &copied);
    }

    const BabylonCamTickAction action = babylon_cam_decide_tick_action(
        _patternPolicy,
        _kernelStreaming ? 1 : 0,
        _kernelHwLevel,
        consumeRes,
        _hasLastRealFrame ? 1 : 0,
        _streamStartNs,
        _lastRealFrameNs,
        nowNs);

    if (action == kBabylonCamTickWaitStartup || action == kBabylonCamTickDropNoPattern) {
        return;
    }

    CVPixelBufferRef pb = NULL;
    CVReturn cvr = CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, _pools[fmtIdx], &pb);
    if (cvr != kCVReturnSuccess || !pb) {
        return;
    }

    BOOL filled = NO;
    uint64_t frameHostNs = nowNs;

    if (action == kBabylonCamTickSendNewReal) {
        _lastRingSeq = meta.sequence;
        std::swap(_scratchRingFrame, _lastRealFrameBuf);
        _lastRealMeta = meta;
        _hasLastRealFrame = YES;
        _lastRealFrameNs = nowNs;
        if (meta.timestampNs != 0) frameHostNs = meta.timestampNs;
        filled = [self packRingFrame:_lastRealMeta payload:_lastRealFrameBuf.data() intoPB:pb spec:spec];
        if (filled) ++_ringFramesDelivered;
    } else if (action == kBabylonCamTickRepeatLastReal) {
        filled = [self packRingFrame:_lastRealMeta payload:_lastRealFrameBuf.data() intoPB:pb spec:spec];
        if (filled) ++_repeatedFramesDelivered;
    } else {
        filled = [self renderFallbackPatternIntoPB:pb spec:spec];
        if (filled) ++_patternFramesDelivered;
    }

    if (!filled) {
        CVPixelBufferRelease(pb);
        return;
    }

    if (frameHostNs <= _lastSentHostNs) {
        frameHostNs = _lastSentHostNs + 1000000ull;
    }
    _lastSentHostNs = frameHostNs;

    attachColorProperties(pb);

    CMSampleTimingInfo timing = {};
    timing.duration = _frameDuration;
    timing.presentationTimeStamp = CMTimeMake((int64_t)frameHostNs, (int32_t)NSEC_PER_SEC);
    timing.decodeTimeStamp = kCMTimeInvalid;

    CMSampleBufferRef sbuf = NULL;
    OSStatus st = CMSampleBufferCreateReadyWithImageBuffer(kCFAllocatorDefault, pb,
                                                           _formatDescs[fmtIdx], &timing, &sbuf);
    CVPixelBufferRelease(pb);
    if (st != noErr || !sbuf) return;

    CMIOExtensionStreamDiscontinuityFlags disc = _configDirty
        ? CMIOExtensionStreamDiscontinuityFlagTime
        : CMIOExtensionStreamDiscontinuityFlagNone;
    _configDirty = NO;
    ++_frameCounter;

    [_stream sendSampleBuffer:sbuf discontinuity:disc hostTimeInNanoseconds:frameHostNs];
    CFRelease(sbuf);
}

- (BOOL)startStreamAndReturnError:(NSError **)outError {
    (void)outError;
    @synchronized (_lifecycleLock) {
        if (_running.load()) return YES;
        dispatch_sync(_outputQueue, ^{
            self->_activeSensorId = selectedPhysicalSensor(self->_isRear);
            self->_patternPolicy = testPatternPolicy();
            self->_frameCounter = 0;
            self->_lastSentHostNs = 0;
            self->_ringFramesDelivered = 0;
            self->_repeatedFramesDelivered = 0;
            self->_patternFramesDelivered = 0;
            self->_hasLastRealFrame = NO;
            memset(&self->_lastRealMeta, 0, sizeof(self->_lastRealMeta));
            self->_lastRealFrameNs = 0;
            self->_streamStartNs = hostTimeNowNs();
            self->_configDirty = YES;
            [self openKernelOnOutputQueue];
        });
        _running.store(true);
        dispatch_sync(_outputQueue, ^{
            self->_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, self->_outputQueue);
            self->_timerCancelled = dispatch_semaphore_create(0);
            dispatch_semaphore_t sem = self->_timerCancelled;
            dispatch_source_set_cancel_handler(self->_timer, ^{ dispatch_semaphore_signal(sem); });
            __weak BabylonCameraStreamSource *weakSelf = self;
            dispatch_source_set_event_handler(self->_timer, ^{ [weakSelf tickOnOutputQueue]; });
            [self retimeOnOutputQueue];
            dispatch_resume(self->_timer);
            os_log(gCamLog, "stream started rear=%d sensor=%u fmtIdx=%lu",
                   self->_isRear ? 1 : 0, self->_activeSensorId, (unsigned long)self->_activeFormatIndex);
        });
        return YES;
    }
}

- (BOOL)stopStreamAndReturnError:(NSError **)outError {
    (void)outError;
    @synchronized (_lifecycleLock) {
        if (!_running.load()) return YES;
        _running.store(false);
        __block dispatch_semaphore_t sem = nil;
        dispatch_sync(_outputQueue, ^{
            if (self->_timer) {
                sem = self->_timerCancelled;
                dispatch_source_cancel(self->_timer);
                self->_timer = nil;
                self->_timerCancelled = nil;
            }
        });
        if (sem) dispatch_semaphore_wait(sem, DISPATCH_TIME_FOREVER);
        dispatch_sync(_outputQueue, ^{
            [self closeKernelOnOutputQueue];
            for (size_t i = 0; i < kFormatSpecCount; ++i) {
                CVPixelBufferPoolFlush(self->_pools[i], kCVPixelBufferPoolFlushExcessBuffers);
            }
            os_log(gCamLog, "stream stopped rear=%d ringFrames=%llu repeatedFrames=%llu patternFrames=%llu",
                   self->_isRear ? 1 : 0, self->_ringFramesDelivered, self->_repeatedFramesDelivered,
                   self->_patternFramesDelivered);
        });
        return YES;
    }
}
@end

/* -------------------------------------------------------------------------- */
/* CMIOExtensionDeviceSource                                                  */
/* -------------------------------------------------------------------------- */
@interface BabylonCameraDeviceSource : NSObject <CMIOExtensionDeviceSource>
@property(nonatomic, strong) CMIOExtensionDevice *device;
@property(nonatomic, strong) BabylonCameraStreamSource *streamSource;
- (instancetype)initWithName:(NSString *)name
                  deviceUUID:(NSString *)devUUID
                  streamUUID:(NSString *)strUUID
                        rear:(BOOL)isRear;
@end

@implementation BabylonCameraDeviceSource
- (instancetype)initWithName:(NSString *)name
                  deviceUUID:(NSString *)devUUID
                  streamUUID:(NSString *)strUUID
                        rear:(BOOL)isRear {
    if (!(self = [super init])) return nil;
    NSUUID *dId = [[NSUUID alloc] initWithUUIDString:devUUID];
    NSUUID *sId = [[NSUUID alloc] initWithUUIDString:strUUID];
    _device = [CMIOExtensionDevice deviceWithLocalizedName:name deviceID:dId legacyDeviceID:devUUID source:self];
    _streamSource = [[BabylonCameraStreamSource alloc] initWithRear:isRear];
    if (!_streamSource) return nil;
    _streamSource.stream = [CMIOExtensionStream streamWithLocalizedName:name
                                                               streamID:sId
                                                              direction:CMIOExtensionStreamDirectionSource
                                                              clockType:CMIOExtensionStreamClockTypeHostTime
                                                                 source:_streamSource];
    NSError *err = nil;
    if (![_device addStream:_streamSource.stream error:&err]) {
        os_log_error(gCamLog, "addStream failed rear=%d err=%{public}@", isRear ? 1 : 0, err);
        return nil;
    }
    return self;
}

- (NSSet<CMIOExtensionProperty> *)availableProperties {
    return [NSSet setWithObjects:CMIOExtensionPropertyDeviceTransportType,
                                 CMIOExtensionPropertyDeviceModel, nil];
}

- (CMIOExtensionDeviceProperties *)devicePropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties
                                                           error:(NSError **)outError {
    (void)outError;
    CMIOExtensionDeviceProperties *p = [CMIOExtensionDeviceProperties devicePropertiesWithDictionary:@{}];
    if ([properties containsObject:CMIOExtensionPropertyDeviceTransportType]) {
        p.transportType = @((uint32_t)'bltn'); /* kIOAudioDeviceTransportTypeBuiltIn */
    }
    if ([properties containsObject:CMIOExtensionPropertyDeviceModel]) {
        p.model = @BABYLON_CAM_MODEL_NAME;
    }
    return p;
}

- (BOOL)setDeviceProperties:(CMIOExtensionDeviceProperties *)deviceProperties error:(NSError **)outError {
    (void)deviceProperties;
    (void)outError;
    return YES;
}
@end

/* -------------------------------------------------------------------------- */
/* CMIOExtensionProviderSource                                                */
/* -------------------------------------------------------------------------- */
@interface BabylonCameraProviderSource : NSObject <CMIOExtensionProviderSource>
@property(nonatomic, strong) CMIOExtensionProvider *provider;
@property(nonatomic, strong) NSArray<BabylonCameraDeviceSource *> *devices;
- (instancetype)initWithClientQueue:(dispatch_queue_t)queue;
- (void)handleConfigChanged;
@end

static void onDarwinConfigChanged(CFNotificationCenterRef center, void *observer,
                                  CFNotificationName name, const void *object, CFDictionaryRef info) {
    (void)center; (void)name; (void)object; (void)info;
    BabylonCameraProviderSource *src = (__bridge BabylonCameraProviderSource *)observer;
    [src handleConfigChanged];
}

@implementation BabylonCameraProviderSource
- (instancetype)initWithClientQueue:(dispatch_queue_t)queue {
    if (!(self = [super init])) return nil;
    _provider = [CMIOExtensionProvider providerWithSource:self clientQueue:queue];
    BabylonCameraDeviceSource *front =
        [[BabylonCameraDeviceSource alloc] initWithName:@BABYLON_CAM_FRONT_NAME
                                             deviceUUID:@BABYLON_CAM_FRONT_DEV_UUID
                                             streamUUID:@BABYLON_CAM_FRONT_STR_UUID
                                                   rear:NO];
    BabylonCameraDeviceSource *rear =
        [[BabylonCameraDeviceSource alloc] initWithName:@BABYLON_CAM_REAR_NAME
                                             deviceUUID:@BABYLON_CAM_REAR_DEV_UUID
                                             streamUUID:@BABYLON_CAM_REAR_STR_UUID
                                                   rear:YES];
    if (!front || !rear) return nil;
    _devices = @[front, rear];
    for (BabylonCameraDeviceSource *d in _devices) {
        NSError *err = nil;
        if (![_provider addDevice:d.device error:&err]) {
            os_log_error(gCamLog, "addDevice %{public}@ failed: %{public}@", d.device.localizedName, err);
            return nil;
        }
        os_log(gCamLog, "registered CMIO device: %{public}@", d.device.localizedName);
    }
    int tok = NOTIFY_TOKEN_INVALID;
    __weak BabylonCameraProviderSource *weakSelf = self;
    if (notify_register_dispatch(BABYLON_CAM_NOTIFY_STATE, &tok, queue, ^(int t) {
            (void)t;
            [weakSelf handleConfigChanged];
        }) == NOTIFY_STATUS_OK) {
        gNotifyStateToken.store(tok);
    }
    CFNotificationCenterAddObserver(CFNotificationCenterGetDarwinNotifyCenter(),
                                    (__bridge const void *)self,
                                    onDarwinConfigChanged,
                                    CFSTR(BABYLON_CAM_NOTIFY_CHANGED),
                                    NULL,
                                    CFNotificationSuspensionBehaviorDeliverImmediately);
    return self;
}

- (void)dealloc {
    int tok = gNotifyStateToken.exchange(NOTIFY_TOKEN_INVALID);
    if (tok != NOTIFY_TOKEN_INVALID) {
        notify_cancel(tok);
    }
    CFNotificationCenterRemoveObserver(CFNotificationCenterGetDarwinNotifyCenter(),
                                       (__bridge const void *)self,
                                       CFSTR(BABYLON_CAM_NOTIFY_CHANGED),
                                       NULL);
}

- (void)handleConfigChanged {
    for (BabylonCameraDeviceSource *d in _devices) {
        [d.streamSource reloadUserConfig];
    }
}

- (BOOL)connectClient:(CMIOExtensionClient *)client error:(NSError **)outError {
    (void)outError;
    os_log(gCamLog, "client connected: %{public}@", client.clientID);
    return YES;
}

- (void)disconnectClient:(CMIOExtensionClient *)client {
    os_log(gCamLog, "client disconnected: %{public}@", client.clientID);
}

- (NSSet<CMIOExtensionProperty> *)availableProperties {
    return [NSSet setWithObjects:CMIOExtensionPropertyProviderManufacturer,
                                 CMIOExtensionPropertyProviderName, nil];
}

- (CMIOExtensionProviderProperties *)providerPropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties
                                                               error:(NSError **)outError {
    (void)outError;
    CMIOExtensionProviderProperties *p = [CMIOExtensionProviderProperties providerPropertiesWithDictionary:@{}];
    if ([properties containsObject:CMIOExtensionPropertyProviderManufacturer]) {
        p.manufacturer = @BABYLON_CAM_MANUFACTURER;
    }
    if ([properties containsObject:CMIOExtensionPropertyProviderName]) {
        p.name = @BABYLON_CAM_PROVIDER_NAME;
    }
    return p;
}

- (BOOL)setProviderProperties:(CMIOExtensionProviderProperties *)providerProperties error:(NSError **)outError {
    (void)providerProperties;
    (void)outError;
    return YES;
}
@end

int main(void) {
    @autoreleasepool {
        gCamLog = os_log_create(BABYLON_CAM_HOST_BUNDLE_ID, "extension");
        os_log(gCamLog, "Xiaomi MIX Fold 3 Camera CMIOExtension starting (abi=%u)", BABYLON_CAM_ABI_VERSION);
        dispatch_queue_t q = dispatch_queue_create("com.babylon.Camera.provider", DISPATCH_QUEUE_SERIAL);
        __attribute__((objc_precise_lifetime)) BabylonCameraProviderSource *src =
            [[BabylonCameraProviderSource alloc] initWithClientQueue:q];
        if (!src) return 1;
        [CMIOExtensionProvider startServiceWithProvider:src.provider];
        CFRunLoopRun();
    }
    return 0;
}
