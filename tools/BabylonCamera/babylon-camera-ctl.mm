/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * babylon-camera-ctl — CLI status, sensor switcher, test-pattern toggle, and
 * kernel BabylonCameraUserClient ring verifier for Xiaomi MIX Fold 3 (babylon).
 */
#import <AVFoundation/AVFoundation.h>
#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mach/mach_vm.h>
#include <notify.h>
#include <unistd.h>
#include <vector>

#include "BabylonCameraAbi.h"
#include "BabylonCameraDevices.h"
#include "BabylonCameraFramePack.h"

static const char *sensorName(uint32_t id) {
    switch (id) {
        case kBabylonCamSensorFrontInner: return "FrontInner (0)";
        case kBabylonCamSensorFrontOuter: return "FrontOuter (1)";
        case kBabylonCamSensorRearMain:   return "RearMain (2)";
        case kBabylonCamSensorRearUW:     return "RearUW (3)";
        case kBabylonCamSensorRearTele32: return "RearTele32 (4)";
        case kBabylonCamSensorRearTele5x: return "RearTele5x (5)";
        default: return "Unknown";
    }
}

static bool parseSensorArg(const char *s, uint32_t *outId) {
    if (!s || !outId) return false;
    if (strcmp(s, "front-inner") == 0 || strcmp(s, "0") == 0) { *outId = kBabylonCamSensorFrontInner; return true; }
    if (strcmp(s, "front-outer") == 0 || strcmp(s, "1") == 0) { *outId = kBabylonCamSensorFrontOuter; return true; }
    if (strcmp(s, "rear-main") == 0   || strcmp(s, "2") == 0) { *outId = kBabylonCamSensorRearMain; return true; }
    if (strcmp(s, "rear-uw") == 0     || strcmp(s, "3") == 0) { *outId = kBabylonCamSensorRearUW; return true; }
    if (strcmp(s, "rear-tele32") == 0 || strcmp(s, "4") == 0) { *outId = kBabylonCamSensorRearTele32; return true; }
    if (strcmp(s, "rear-tele5x") == 0 || strcmp(s, "5") == 0) { *outId = kBabylonCamSensorRearTele5x; return true; }
    return false;
}

static io_connect_t openKernelCamera(void) {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(BABYLON_CAM_SERVICE_NAME));
    if (svc == IO_OBJECT_NULL) return IO_OBJECT_NULL;
    io_connect_t conn = IO_OBJECT_NULL;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), BABYLON_CAM_USERCLIENT_TYPE, &conn);
    IOObjectRelease(svc);
    return (kr == KERN_SUCCESS) ? conn : IO_OBJECT_NULL;
}

static int cmdStatus(void) {
    CFPreferencesAppSynchronize(CFSTR(BABYLON_CAM_PREF_DOMAIN));
    Boolean valid = false;
    CFIndex frontPref = CFPreferencesGetAppIntegerValue(CFSTR(BABYLON_CAM_PREF_FRONT_SENSOR),
                                                        CFSTR(BABYLON_CAM_PREF_DOMAIN), &valid);
    uint32_t frontId = valid ? (uint32_t)frontPref : kBabylonCamSensorFrontInner;
    CFIndex rearPref = CFPreferencesGetAppIntegerValue(CFSTR(BABYLON_CAM_PREF_REAR_SENSOR),
                                                       CFSTR(BABYLON_CAM_PREF_DOMAIN), &valid);
    uint32_t rearId = valid ? (uint32_t)rearPref : kBabylonCamSensorRearUW;
    CFIndex patPref = CFPreferencesGetAppIntegerValue(CFSTR(BABYLON_CAM_PREF_TEST_PATTERN),
                                                      CFSTR(BABYLON_CAM_PREF_DOMAIN), &valid);
    int patMode = valid ? (int)patPref : 0;

    printf("Preferences (%s):\n", BABYLON_CAM_PREF_DOMAIN);
    printf("  FrontSensor     = %s\n", sensorName(frontId));
    printf("  RearSensor      = %s\n", sensorName(rearId));
    printf("  TestPatternMode = %d (%s)\n", patMode,
           patMode == 1 ? "ForceOn" : (patMode == 2 ? "ForceOff" : "Auto"));

    io_connect_t conn = openKernelCamera();
    if (conn == IO_OBJECT_NULL) {
        printf("Kernel IOService (%s): not present (userspace fallback active)\n", BABYLON_CAM_SERVICE_NAME);
    } else {
        BabylonCamDeviceInfo info = {};
        size_t infoSz = sizeof(info);
        kern_return_t kr = IOConnectCallStructMethod(conn, kBabylonCamSelGetInfo, NULL, 0, &info, &infoSz);
        if (kr == KERN_SUCCESS && infoSz == sizeof(info)) {
            printf("Kernel IOService (%s): ABI=%u hwLevel=%u state=%u active=%s mask=0x%x\n",
                   BABYLON_CAM_SERVICE_NAME, info.version, info.hwLevel, info.streamState,
                   sensorName(info.activeSensor), info.availableSensors);
            printf("  diag: %.127s\n", info.diagSummary);
        } else {
            printf("Kernel IOService (%s): GetInfo failed kr=%#x\n", BABYLON_CAM_SERVICE_NAME, kr);
        }
        BabylonCamStats st = {};
        size_t stSz = sizeof(st);
        if (IOConnectCallStructMethod(conn, kBabylonCamSelGetStats, NULL, 0, &st, &stSz) == KERN_SUCCESS &&
            stSz == sizeof(st)) {
            printf("  stats: frames=%llu dropped=%llu cci=%llu/%llu smmuFaults=%llu luma=%u\n",
                   st.framesProduced, st.framesDropped, st.cciTransfers, st.cciErrors,
                   st.smmuFaults, st.lumaMean);
        }
        IOServiceClose(conn);
    }

    AVCaptureDeviceDiscoverySession *sess = [AVCaptureDeviceDiscoverySession
        discoverySessionWithDeviceTypes:@[AVCaptureDeviceTypeBuiltInWideAngleCamera, AVCaptureDeviceTypeExternal]
                              mediaType:AVMediaTypeVideo
                               position:AVCaptureDevicePositionUnspecified];
    printf("AVFoundation Video Devices (%lu):\n", (unsigned long)sess.devices.count);
    for (AVCaptureDevice *d in sess.devices) {
        printf("  - %s | model=%s | uid=%s | pos=%ld\n",
               d.localizedName.UTF8String ?: "?",
               d.modelID.UTF8String ?: "?",
               d.uniqueID.UTF8String ?: "?",
               (long)d.position);
    }
    return 0;
}

static void readCurrentPrefs(uint32_t *outFront, uint32_t *outRear, uint32_t *outPattern) {
    CFPreferencesAppSynchronize(CFSTR(BABYLON_CAM_PREF_DOMAIN));
    Boolean valid = false;
    CFIndex fv = CFPreferencesGetAppIntegerValue(CFSTR(BABYLON_CAM_PREF_FRONT_SENSOR),
                                                 CFSTR(BABYLON_CAM_PREF_DOMAIN), &valid);
    uint32_t f = valid ? (uint32_t)fv : kBabylonCamSensorFrontInner;
    CFIndex rv = CFPreferencesGetAppIntegerValue(CFSTR(BABYLON_CAM_PREF_REAR_SENSOR),
                                                 CFSTR(BABYLON_CAM_PREF_DOMAIN), &valid);
    uint32_t r = valid ? (uint32_t)rv : kBabylonCamSensorRearUW;
    CFIndex pv = CFPreferencesGetAppIntegerValue(CFSTR(BABYLON_CAM_PREF_TEST_PATTERN),
                                                 CFSTR(BABYLON_CAM_PREF_DOMAIN), &valid);
    uint32_t p = valid ? (uint32_t)pv : 0u;
    if (f != kBabylonCamSensorFrontInner && f != kBabylonCamSensorFrontOuter) f = kBabylonCamSensorFrontInner;
    if (r < kBabylonCamSensorRearMain || r >= kBabylonCamSensorCount) r = kBabylonCamSensorRearUW;
    if (p > 2u) p = 0u;
    if (outFront) *outFront = f;
    if (outRear) *outRear = r;
    if (outPattern) *outPattern = p;
}

static void publishCrossUidConfig(uint32_t frontSensor, uint32_t rearSensor, uint32_t patternMode) {
    const uint64_t packed = babylon_cam_pack_config_state(frontSensor, rearSensor, patternMode);
    int tok = NOTIFY_TOKEN_INVALID;
    if (notify_register_check(BABYLON_CAM_NOTIFY_STATE, &tok) == NOTIFY_STATUS_OK) {
        (void)notify_set_state(tok, packed);
        (void)notify_post(BABYLON_CAM_NOTIFY_STATE);
        notify_cancel(tok);
    }
    CFNotificationCenterPostNotification(CFNotificationCenterGetDarwinNotifyCenter(),
                                         CFSTR(BABYLON_CAM_NOTIFY_CHANGED), NULL, NULL, true);
}

static int cmdSetSensor(const char *arg) {
    uint32_t sid = 0;
    if (!parseSensorArg(arg, &sid)) {
        fprintf(stderr, "invalid sensor: %s\n", arg ?: "(null)");
        return 2;
    }
    CFStringRef key = (sid <= kBabylonCamSensorFrontOuter)
                          ? CFSTR(BABYLON_CAM_PREF_FRONT_SENSOR)
                          : CFSTR(BABYLON_CAM_PREF_REAR_SENSOR);
    CFNumberRef num = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &sid);
    CFPreferencesSetAppValue(key, num, CFSTR(BABYLON_CAM_PREF_DOMAIN));
    if (geteuid() == 0) {
        CFPreferencesSetValue(key, num, CFSTR(BABYLON_CAM_PREF_DOMAIN),
                              kCFPreferencesAnyUser, kCFPreferencesCurrentHost);
        CFPreferencesSynchronize(CFSTR(BABYLON_CAM_PREF_DOMAIN),
                                 kCFPreferencesAnyUser, kCFPreferencesCurrentHost);
    }
    CFRelease(num);
    CFPreferencesAppSynchronize(CFSTR(BABYLON_CAM_PREF_DOMAIN));

    uint32_t f = 0u, r = 0u, p = 0u;
    readCurrentPrefs(&f, &r, &p);
    if (sid <= kBabylonCamSensorFrontOuter) f = sid; else r = sid;

    io_connect_t conn = openKernelCamera();
    if (conn != IO_OBJECT_NULL) {
        BabylonCamSensorConfig cfg = {BABYLON_CAM_ABI_VERSION, sid};
        BabylonCamDeviceInfo info = {};
        size_t sz = sizeof(info);
        kern_return_t kr = IOConnectCallStructMethod(conn, kBabylonCamSelSetSensor,
                                                     &cfg, sizeof(cfg), &info, &sz);
        printf("kernel SetSensor(%s) kr=%#x\n", sensorName(sid), kr);
        IOServiceClose(conn);
    }
    publishCrossUidConfig(f, r, p);
    printf("active sensor updated: %s\n", sensorName(sid));
    return 0;
}

static int cmdPattern(const char *arg) {
    int mode = 0;
    if (strcmp(arg, "auto") == 0) mode = 0;
    else if (strcmp(arg, "on") == 0) mode = 1;
    else if (strcmp(arg, "off") == 0) mode = 2;
    else {
        fprintf(stderr, "usage: babylon-camera-ctl pattern <auto|on|off>\n");
        return 2;
    }
    CFNumberRef num = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &mode);
    CFPreferencesSetAppValue(CFSTR(BABYLON_CAM_PREF_TEST_PATTERN), num, CFSTR(BABYLON_CAM_PREF_DOMAIN));
    if (geteuid() == 0) {
        CFPreferencesSetValue(CFSTR(BABYLON_CAM_PREF_TEST_PATTERN), num, CFSTR(BABYLON_CAM_PREF_DOMAIN),
                              kCFPreferencesAnyUser, kCFPreferencesCurrentHost);
        CFPreferencesSynchronize(CFSTR(BABYLON_CAM_PREF_DOMAIN),
                                 kCFPreferencesAnyUser, kCFPreferencesCurrentHost);
    }
    CFRelease(num);
    CFPreferencesAppSynchronize(CFSTR(BABYLON_CAM_PREF_DOMAIN));

    uint32_t f = 0u, r = 0u, p = 0u;
    readCurrentPrefs(&f, &r, &p);
    publishCrossUidConfig(f, r, (uint32_t)mode);
    printf("test pattern mode set: %s (%d)\n", arg, mode);
    return 0;
}

static int cmdProbeRing(int targetFrames) {
    if (targetFrames <= 0 || targetFrames > 120) targetFrames = 10;
    io_connect_t conn = openKernelCamera();
    if (conn == IO_OBJECT_NULL) {
        fprintf(stderr, "BabylonCamera IOService not available\n");
        return 1;
    }
    mach_vm_address_t addr = 0;
    mach_vm_size_t sz = 0;
    bool readOnly = false;
    kern_return_t kr = IOConnectMapMemory64(conn, BABYLON_CAM_MEMORY_RING, mach_task_self(),
                                            &addr, &sz, kIOMapAnywhere);
    if (kr != KERN_SUCCESS) {
        readOnly = true;
        kr = IOConnectMapMemory64(conn, BABYLON_CAM_MEMORY_RING, mach_task_self(),
                                  &addr, &sz, kIOMapAnywhere | kIOMapReadOnly);
    }
    if (kr != KERN_SUCCESS || sz < BABYLON_CAM_RING_TOTAL_BYTES) {
        fprintf(stderr, "IOConnectMapMemory64 failed kr=%#x sz=%llu\n", kr, sz);
        IOServiceClose(conn);
        return 1;
    }

    BabylonCamStreamConfig cfg = {};
    cfg.version = BABYLON_CAM_ABI_VERSION;
    cfg.sensorId = kBabylonCamSensorFrontInner;
    cfg.pixelFormat = kBabylonCamPixFmtNV12;
    cfg.width = 1280u;
    cfg.height = 720u;
    cfg.fps = 30u;
    cfg.flags = kBabylonCamStreamFlagAllowTestPattern;

    BabylonCamStreamStatus st = {};
    size_t stSz = sizeof(st);
    kr = IOConnectCallStructMethod(conn, kBabylonCamSelStartStream, &cfg, sizeof(cfg), &st, &stSz);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "StartStream failed kr=%#x\n", kr);
        IOConnectUnmapMemory64(conn, BABYLON_CAM_MEMORY_RING, mach_task_self(), addr);
        IOServiceClose(conn);
        return 1;
    }

    std::vector<uint8_t> buf(BABYLON_CAM_SLOT_BYTES);
    uint64_t lastSeq = 0;
    int got = 0;
    for (int iter = 0; iter < targetFrames * 10 && got < targetFrames; ++iter) {
        BabylonCamSlotMeta meta = {};
        size_t copied = 0;
        BabylonCamConsumeResult r = babylon_cam_consume_ring_frame_ex(
            (BabylonCamRingHeader *)(uintptr_t)addr, (const uint8_t *)(uintptr_t)addr,
            (size_t)sz, lastSeq, readOnly ? 1 : 0, &meta, buf.data(), buf.size(), &copied);
        if (r == kBabylonCamConsumeOk) {
            lastSeq = meta.sequence;
            ++got;
            printf("  frame #%d: seq=%llu %ux%u fmt=%#x bytes=%zu flags=%#x\n",
                   got, meta.sequence, meta.width, meta.height, meta.pixelFormat, copied, meta.flags);
        } else {
            usleep(10000);
        }
    }

    (void)IOConnectCallStructMethod(conn, kBabylonCamSelStopStream, NULL, 0, &st, &stSz);
    IOConnectUnmapMemory64(conn, BABYLON_CAM_MEMORY_RING, mach_task_self(), addr);
    IOServiceClose(conn);
    printf("probe-ring finished: got %d/%d frames\n", got, targetFrames);
    return (got > 0) ? 0 : 1;
}

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        const char *cmd = (argc > 1) ? argv[1] : "status";
        if (strcmp(cmd, "status") == 0) return cmdStatus();
        if (strcmp(cmd, "sensor") == 0 && argc > 2) return cmdSetSensor(argv[2]);
        if (strcmp(cmd, "pattern") == 0 && argc > 2) return cmdPattern(argv[2]);
        if (strcmp(cmd, "probe-ring") == 0) return cmdProbeRing(argc > 2 ? atoi(argv[2]) : 10);
        fprintf(stderr,
                "usage: babylon-camera-ctl status | sensor <0..5|front-inner|front-outer|rear-main|rear-uw|rear-tele32|rear-tele5x> | pattern <auto|on|off> | probe-ring [N]\n");
        return 2;
    }
}
