// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi MIX Fold 3 (babylon): Kernel-native Color-ALS IOHIDEventService for macOS True Tone.
//   - Subclasses original IOHIDEventService (compiled against IOHIDFamily public headers so
//     every virtual slot carries the exact arm64e PAC diversity of macOS 27.3 26C5035r).
//   - Publishes the verified CoreBrightness CBALSNode Color-ALS contract:
//     PrimaryUsagePage=0xFF00, PrimaryUsage=4, DeviceUsagePairs=[{0xFF00,4}], crgb=1,
//     Built-In=true, Orientation=1, Placement=1, ALSSensorType=7, Calibrated=true.
//   - Consumes live filtered (lux, CCT, CIE xy) from BabylonSensors (ADSP dual_cct /
//     cct_front / cct_front_sec / cct_back) and dispatches IOHIDAmbientLightSensorEventData
//     (colorSpace=1 XYZ, X/Y/Z, CCT, Lux) using 100% pure-integer IEEE-754 bit packing
//     (zero FP/NEON instructions, -mgeneral-regs-only safe).
//   - Gated off by default in HidInputProbe.cpp unless boot-arg `babylon-truetone=1` is set.

#include <IOKit/IOLib.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
// Suppress IOHIDEvent.h (which pulls in private IOHIDSystem IOHIDEventTypes.h);
// IOHIDEventService.h falls back cleanly to `typedef uint32_t IOHIDEventType;`
// and forward-declares `class IOHIDEvent;`.
#define _IOKIT_IOHIDEVENT_H 1
#include <IOKit/hid/IOHIDEventService.h>
#include <kern/clock.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <mach/mach_time.h>

#include "BabylonColorAls.h"

// Minimal ABI declaration matching IOHIDFamily IOHIDEvent::ambientLightSensorEvent
// (__ZN10IOHIDEvent23ambientLightSensorEventEyjjjjjj) without requiring private IOHIDEventTypes.h.
class IOHIDEvent : public OSObject {
public:
    static IOHIDEvent *ambientLightSensorEvent(UInt64 timeStamp, UInt32 level,
                                               UInt32 channel0 = 0, UInt32 channel1 = 0,
                                               UInt32 channel2 = 0, UInt32 channel3 = 0,
                                               IOOptionBits options = 0);
};

static_assert(sizeof(IOHIDEventService) == 200, "IOHIDEventService instance size must match 26C5035r (200 B)");

extern "C" {
bool babylon_sensors_get_color_als(uint32_t *outLuxMilli, uint32_t *outCctK,
                                   uint32_t *outXTenK, uint32_t *outYTenK,
                                   uint32_t *outSeq, uint8_t *outSrc);
extern volatile uint32_t babylon_als_hid_sent;
}

namespace {

static constexpr UInt32 kAlsUsagePage          = 0xFF00u;
static constexpr UInt32 kAlsUsage              = 4u;
static constexpr UInt32 kDefaultReportUs       = 200000u; // 200 ms
static constexpr UInt32 kMinReportUs           = 100000u; // 100 ms
static constexpr UInt32 kMaxReportUs           = 2000000u; // 2000 ms
static constexpr UInt32 kAlsEventType          = 12u; // kIOHIDEventTypeAmbientLightSensor
static constexpr uint8_t kAlsColorSpaceXyz     = 1u;  // kIOHIDEventColorSpaceXYZ
static constexpr uint32_t kAlsDataMinSize      = 0x50u;
static constexpr uint64_t kHidHeartbeatMs      = 2000ULL;

static uint64_t nowMs() {
    uint64_t ns = 0ULL;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

static void setNumberProp(IOService *svc, const char *key, uint32_t val) __attribute__((noinline));
static void setNumberProp(IOService *svc, const char *key, uint32_t val) {
    OSNumber *n = OSNumber::withNumber(static_cast<unsigned long long>(val), 32);
    if (n) {
        svc->setProperty(key, n);
        n->release();
    }
}

struct AlsNumProp {
    const char *key;
    uint32_t    val;
};

static const AlsNumProp kAlsInitNumProps[] __attribute__((section("__DATA_CONST,__const"))) = {
    { "PrimaryUsagePage",            kAlsUsagePage },
    { "PrimaryUsage",                kAlsUsage },
    { "crgb",                        1u },
    { "Orientation",                 1u },
    { "Placement",                   1u },
    { "ALSSensorType",               7u },
    { "CurrentLux",                  0u },
    { "LocationID",                  5u },
    { "ReportInterval",              kDefaultReportUs },
    { "ALSFastIntegrationTime",      100000u },
    { "ALSSuperFastIntegrationTime", 99000u },
    { "ALSSlowIntegrationTime",      250000u },
    { "VendorID",                    0u },
    { "ProductID",                   0u },
};

// Matches NativeLegacyDisplay::containerID(u, false) so macOS CoreBrightness pairs
// this built-in ALS with the built-in display and enables the Auto-Brightness toggle.
static void formatBuiltinDisplayContainerUuid(uint64_t seed, char out[37]) {
    static const char label[] __attribute__((section("__DATA_CONST,__const"))) = "builtin-display-container";
    static const char hex[] __attribute__((section("__DATA_CONST,__const"))) = "0123456789ABCDEF";
    uint8_t u[16];
    uint64_t h = 0xcbf29ce484222325ull;
    for (unsigned i = 0; i < 8u; ++i) {
        h = (h ^ ((seed >> (8u * i)) & 0xffu)) * 0x100000001b3ull;
    }
    for (unsigned half = 0; half < 2u; ++half) {
        for (unsigned k = 0; label[k]; ++k) {
            h = (h ^ static_cast<uint8_t>(label[k])) * 0x100000001b3ull;
        }
        h = (h ^ static_cast<uint64_t>(half)) * 0x100000001b3ull;
        for (unsigned i = 0; i < 8u; ++i) {
            u[half * 8u + i] = static_cast<uint8_t>(h >> (8u * i));
        }
    }
    u[6] = static_cast<uint8_t>((u[6] & 0x0fu) | 0x50u);
    u[8] = static_cast<uint8_t>((u[8] & 0x3fu) | 0x80u);
    static const uint8_t dashAfter[16] __attribute__((section("__DATA_CONST,__const"))) = {
        0, 0, 0, 1, 0, 1, 0, 1, 0, 1, 0, 0, 0, 0, 0, 0
    };
    unsigned p = 0u;
    for (unsigned i = 0; i < 16u; ++i) {
        out[p++] = hex[(u[i] >> 4) & 0xfu];
        out[p++] = hex[u[i] & 0xfu];
        if (dashAfter[i]) out[p++] = '-';
    }
    out[p] = '\0';
}

// Build an IOHIDEvent of type AmbientLightSensor (12) carrying CIE XYZ + CCT + Lux
// at the verified 26C5035r IOHIDAmbientLightSensorEventData offsets (+0x25..+0x48),
// using 100% pure-integer IEEE-754 binary64 bit packing (zero FP/NEON).
static IOHIDEvent *buildColorAlsEvent(uint64_t ts, uint32_t luxMilli, uint32_t cctK) {
    const uint32_t luxInt = (luxMilli + 500u) / 1000u;
    IOHIDEvent *ev = IOHIDEvent::ambientLightSensorEvent(ts, luxInt, 0u, 0u, 0u, 0u, 0u);
    if (!ev) return nullptr;

    uint8_t *raw = nullptr;
    memcpy(&raw, reinterpret_cast<const uint8_t *>(ev) + 0x10u, sizeof(raw));
    if (!raw) return ev;

    uint32_t dataSize = 0u;
    memcpy(&dataSize, raw, sizeof(dataSize));
    if (dataSize < kAlsDataMinSize) return ev;

    uint64_t xMilli = 0ULL, yMilli = 0ULL, zMilli = 0ULL;
    babylon_color_als::cctLuxToXyzMilli(cctK, luxMilli, xMilli, yMilli, zMilli);

    const uint64_t xBits   = babylon_color_als::packMilliToIeee754Double(static_cast<int64_t>(xMilli));
    const uint64_t yBits   = babylon_color_als::packMilliToIeee754Double(static_cast<int64_t>(yMilli));
    const uint64_t zBits   = babylon_color_als::packMilliToIeee754Double(static_cast<int64_t>(zMilli));
    const uint64_t cctBits = babylon_color_als::packMilliToIeee754Double(static_cast<int64_t>(cctK) * 1000LL);
    const uint64_t luxBits = babylon_color_als::packMilliToIeee754Double(static_cast<int64_t>(luxMilli));

    raw[0x24u] = 0u;                // displayBrightnessChanged
    raw[0x25u] = kAlsColorSpaceXyz; // colorSpace = 1 (CIE XYZ)
    memcpy(raw + 0x28u, &xBits, sizeof(xBits));
    memcpy(raw + 0x30u, &yBits, sizeof(yBits));
    memcpy(raw + 0x38u, &zBits, sizeof(zBits));
    memcpy(raw + 0x40u, &cctBits, sizeof(cctBits));
    memcpy(raw + 0x48u, &luxBits, sizeof(luxBits));
    return ev;
}

static void queryCurrentColorAls(uint32_t &luxMilli, uint32_t &cctK, uint32_t &seq, bool &live) {
    luxMilli = babylon_color_als::kDefaultLuxMilli;
    cctK     = babylon_color_als::kDefaultCctK;
    seq      = 0u;
    live     = babylon_sensors_get_color_als(&luxMilli, &cctK, nullptr, nullptr, &seq, nullptr);
}

} // namespace

class BabylonAlsService : public IOHIDEventService {
    OSDeclareDefaultStructors(BabylonAlsService)

    OSArray            *_usagePairs;
    OSString           *_transport;
    OSString           *_product;
    OSString           *_manufacturer;
    IOTimerEventSource *_pollTimer;
    UInt32              _reportIntervalUs;
    uint32_t            _lastSeq;
    uint64_t            _lastDispatchMs;
    bool                _sentInitial;

    static void onPollTimer(OSObject *owner, IOTimerEventSource *sender);
    void pollAndDispatch();
    void stopPollTimer();

public:
    bool init(OSDictionary *properties = nullptr) APPLE_KEXT_OVERRIDE;
    void free() APPLE_KEXT_OVERRIDE;
    bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
    void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
    IOReturn setProperties(OSObject *properties) APPLE_KEXT_OVERRIDE;
    IOReturn setSystemProperties(OSDictionary *properties) APPLE_KEXT_OVERRIDE;
    IOHIDEvent *copyEvent(IOHIDEventType type, IOHIDEvent *matching = nullptr,
                          IOOptionBits options = 0) APPLE_KEXT_OVERRIDE;
    IOHIDEvent *copyMatchingEvent(OSDictionary *matching) APPLE_KEXT_OVERRIDE;

protected:
    bool handleStart(IOService *provider) APPLE_KEXT_OVERRIDE;
    void handleStop(IOService *provider) APPLE_KEXT_OVERRIDE;
    UInt32 getPrimaryUsagePage() APPLE_KEXT_OVERRIDE;
    UInt32 getPrimaryUsage() APPLE_KEXT_OVERRIDE;
    OSArray *getDeviceUsagePairs() APPLE_KEXT_OVERRIDE;
    UInt32 getReportInterval() APPLE_KEXT_OVERRIDE;
    OSString *getTransport() APPLE_KEXT_OVERRIDE;
    OSString *getProduct() APPLE_KEXT_OVERRIDE;
    OSString *getManufacturer() APPLE_KEXT_OVERRIDE;
    UInt32 getLocationID() APPLE_KEXT_OVERRIDE;
    UInt32 getVendorID() APPLE_KEXT_OVERRIDE;
    UInt32 getProductID() APPLE_KEXT_OVERRIDE;
};

#define super IOHIDEventService
OSDefineMetaClassAndStructors(BabylonAlsService, IOHIDEventService)

bool BabylonAlsService::init(OSDictionary *properties) {
    if (!super::init(properties)) return false;
    _usagePairs       = nullptr;
    _transport        = nullptr;
    _product          = nullptr;
    _manufacturer     = nullptr;
    _pollTimer        = nullptr;
    _reportIntervalUs = kDefaultReportUs;
    _lastSeq          = 0u;
    _lastDispatchMs   = 0ULL;
    _sentInitial      = false;
    return true;
}

void BabylonAlsService::free() {
    OSSafeReleaseNULL(_pollTimer);
    OSSafeReleaseNULL(_usagePairs);
    OSSafeReleaseNULL(_transport);
    OSSafeReleaseNULL(_product);
    OSSafeReleaseNULL(_manufacturer);
    super::free();
}

bool BabylonAlsService::handleStart(IOService *provider) {
    if (!super::handleStart(provider)) return false;

    _transport    = OSString::withCString("ADSP");
    _product      = OSString::withCString("als");
    _manufacturer = OSString::withCString("Apple");
    _usagePairs   = OSArray::withCapacity(1);
    if (!_transport || !_product || !_manufacturer || !_usagePairs) return false;

    OSDictionary *pair = OSDictionary::withCapacity(2);
    OSNumber *pageNum  = OSNumber::withNumber(static_cast<unsigned long long>(kAlsUsagePage), 32);
    OSNumber *useNum   = OSNumber::withNumber(static_cast<unsigned long long>(kAlsUsage), 32);
    if (!pair || !pageNum || !useNum) {
        OSSafeReleaseNULL(pair);
        OSSafeReleaseNULL(pageNum);
        OSSafeReleaseNULL(useNum);
        return false;
    }
    pair->setObject("DeviceUsagePage", pageNum);
    pair->setObject("DeviceUsage", useNum);
    _usagePairs->setObject(pair);
    pair->release();
    pageNum->release();
    useNum->release();

    // Publish CoreBrightness CBALSNode Color-ALS contract properties BEFORE
    // IOHIDEventService::start() evaluates Built-In (for HIDRMDeviceState="Allowed")
    // and registers the service.
    setProperty("Built-In", kOSBooleanTrue);
    setProperty("Calibrated", kOSBooleanTrue);
    setProperty("HIDServiceSupport", kOSBooleanTrue);
    setProperty("Transport", _transport);
    setProperty("Product", _product);
    setProperty("Manufacturer", _manufacturer);
    setProperty("DeviceUsagePairs", _usagePairs);
    for (size_t i = 0; i < sizeof(kAlsInitNumProps) / sizeof(kAlsInitNumProps[0]); ++i) {
        setNumberProp(this, kAlsInitNumProps[i].key, kAlsInitNumProps[i].val);
    }
    uint64_t seed = 0ULL;
    if (IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane)) {
        OSData *id = OSDynamicCast(OSData, chosen->getProperty("unique-chip-id"));
        if (id && id->getLength() >= sizeof(seed)) {
            memcpy(&seed, id->getBytesNoCopy(), sizeof(seed));
        }
        chosen->release();
    }
    char containerUuid[37];
    formatBuiltinDisplayContainerUuid(seed, containerUuid);
    setProperty("kUSBContainerID", containerUuid);
    return true;
}

bool BabylonAlsService::start(IOService *provider) {
    if (!super::start(provider)) return false;

    IOWorkLoop *wl = getWorkLoop();
    if (wl) {
        _pollTimer = IOTimerEventSource::timerEventSource(this, &BabylonAlsService::onPollTimer);
        if (_pollTimer && wl->addEventSource(_pollTimer) == kIOReturnSuccess) {
            _pollTimer->setTimeoutMS(250u);
        } else {
            OSSafeReleaseNULL(_pollTimer);
        }
    }
    IOLog("babylon-als: Color-ALS IOHIDEventService started (crgb=1, 0xFF00/4, timer=%s)\n",
          _pollTimer ? "ok" : "none");
    return true;
}

void BabylonAlsService::stopPollTimer() {
    if (_pollTimer) {
        _pollTimer->cancelTimeout();
        if (IOWorkLoop *wl = getWorkLoop()) {
            wl->removeEventSource(_pollTimer);
        }
        OSSafeReleaseNULL(_pollTimer);
    }
}

void BabylonAlsService::handleStop(IOService *provider) {
    stopPollTimer();
    super::handleStop(provider);
}

void BabylonAlsService::stop(IOService *provider) {
    stopPollTimer();
    super::stop(provider);
}

UInt32 BabylonAlsService::getPrimaryUsagePage() { return kAlsUsagePage; }
UInt32 BabylonAlsService::getPrimaryUsage() { return kAlsUsage; }
OSArray *BabylonAlsService::getDeviceUsagePairs() { return _usagePairs; }
UInt32 BabylonAlsService::getReportInterval() { return _reportIntervalUs; }
OSString *BabylonAlsService::getTransport() { return _transport; }
OSString *BabylonAlsService::getProduct() { return _product; }
OSString *BabylonAlsService::getManufacturer() { return _manufacturer; }
UInt32 BabylonAlsService::getLocationID() { return 5u; }
UInt32 BabylonAlsService::getVendorID() { return 0u; }
UInt32 BabylonAlsService::getProductID() { return 0u; }

IOReturn BabylonAlsService::setProperties(OSObject *properties) {
    if (OSDictionary *dict = OSDynamicCast(OSDictionary, properties)) {
        if (OSNumber *ri = OSDynamicCast(OSNumber, dict->getObject("ReportInterval"))) {
            UInt32 us = ri->unsigned32BitValue();
            if (us < kMinReportUs) us = kMinReportUs;
            if (us > kMaxReportUs) us = kMaxReportUs;
            _reportIntervalUs = us;
            setNumberProp(this, "ReportInterval", _reportIntervalUs);
        }
    }
    (void)super::setProperties(properties);
    return kIOReturnSuccess;
}

IOReturn BabylonAlsService::setSystemProperties(OSDictionary *properties) {
    if (properties) {
        if (OSNumber *ri = OSDynamicCast(OSNumber, properties->getObject("ReportInterval"))) {
            UInt32 us = ri->unsigned32BitValue();
            if (us < kMinReportUs) us = kMinReportUs;
            if (us > kMaxReportUs) us = kMaxReportUs;
            _reportIntervalUs = us;
            setNumberProp(this, "ReportInterval", _reportIntervalUs);
        }
    }
    return super::setSystemProperties(properties);
}

IOHIDEvent *BabylonAlsService::copyEvent(IOHIDEventType type, IOHIDEvent *matching, IOOptionBits options) {
    if (type == kAlsEventType) {
        uint32_t luxMilli = 0u, cctK = 0u, seq = 0u;
        bool live = false;
        queryCurrentColorAls(luxMilli, cctK, seq, live);
        return buildColorAlsEvent(mach_absolute_time(), luxMilli, cctK);
    }
    return super::copyEvent(type, matching, options);
}

IOHIDEvent *BabylonAlsService::copyMatchingEvent(OSDictionary *matching) {
    if (matching) {
        if (OSNumber *typeNum = OSDynamicCast(OSNumber, matching->getObject("EventType"))) {
            if (typeNum->unsigned32BitValue() != kAlsEventType) return nullptr;
        }
    }
    return copyEvent(kAlsEventType, nullptr, 0u);
}

void BabylonAlsService::onPollTimer(OSObject *owner, IOTimerEventSource *sender) {
    if (BabylonAlsService *self = OSDynamicCast(BabylonAlsService, owner)) {
        self->pollAndDispatch();
        if (sender && self->_pollTimer == sender) {
            UInt32 periodMs = self->_reportIntervalUs / 1000u;
            if (periodMs < 100u) periodMs = 100u;
            if (periodMs > 2000u) periodMs = 2000u;
            sender->setTimeoutMS(periodMs);
        }
    }
}

void BabylonAlsService::pollAndDispatch() {
    uint32_t luxMilli = 0u, cctK = 0u, seq = 0u;
    bool live = false;
    queryCurrentColorAls(luxMilli, cctK, seq, live);

    const uint64_t tMs = nowMs();
    const bool heartbeat = !_sentInitial ||
                           (tMs >= _lastDispatchMs && (tMs - _lastDispatchMs) >= kHidHeartbeatMs);
    if (!_sentInitial || (live && seq != _lastSeq) || heartbeat) {
        const uint32_t luxInt = (luxMilli + 500u) / 1000u;
        setNumberProp(this, "CurrentLux", luxInt);
        IOHIDEvent *ev = buildColorAlsEvent(mach_absolute_time(), luxMilli, cctK);
        if (ev) {
            dispatchEvent(ev, 0u);
            ev->release();
            __atomic_fetch_add(&babylon_als_hid_sent, 1u, __ATOMIC_RELAXED);
            _sentInitial    = true;
            _lastSeq        = seq;
            _lastDispatchMs = tMs;
        }
    }
}

extern "C" IOService *babylon_als_service_allocate(void) {
    return new BabylonAlsService;
}
