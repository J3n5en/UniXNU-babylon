// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure-kernel Virtual UVC 1.1 Camera Host Controller for Xiaomi MIX Fold 3 (babylon, SM8550).
//
// Subclasses stock AppleUSBHostController & AppleUSBHostPort (macOS 27.3 IOUSBHostFamily)
// to present MIX Fold 3 cameras as 3 standard USB 2.0 High-Speed UVC 1.1 Bulk-IN cameras
// (1280x720 YUY2 @ 30fps, BT.709 video range, 64 KiB Bulk-IN packets = 29 packets/frame):
//   - Port 1 (PID 0x8552): Xiaomi MIX Fold 3 Rear Ultrawide (OV13B10)
//   - Port 2 (PID 0x8551): Xiaomi MIX Fold 3 Rear Main 50MP (IMX800 C-PHY + DW9800V AF)
//   - Port 3 (PID 0x8550): Xiaomi MIX Fold 3 Front (Auto Follow-Fold OV20B Inner/Outer, LAST -> LIFO default)
// Matched natively by Apple-signed UVCAssistant.systemextension + cameracaptured under SIP ON.
//
// Strictly adheres to Gate A Babylon* rules:
//   - Zero weak external imports
//   - Zero ___chkstk_darwin
//   - Every function stack frame <= 512 B
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <string.h>

#include "BabylonCamUvcBridge.h"
#include "BabylonUvcProto.h"
#include "OriginalUsbUvcABI.h"

#define BUVC_DC __attribute__((section("__DATA_CONST,__const")))

extern kmod_info_t g_kernel_kmod_info;

namespace {

using babylon_uvc::kFrameBytes;
using babylon_uvc::kFrameHeight;
using babylon_uvc::kFrameWidth;
using babylon_uvc::kHeaderBytes;
using babylon_uvc::kPortCount;
using babylon_uvc::kPortFront;
using babylon_uvc::kPortRearMain;
using babylon_uvc::kPortRearUW;
using babylon_uvc::UsbSetupPacket;
using babylon_uvc::UvcProbeCommit;

constexpr uint32_t kUsbSpeedHigh   = 2u;            // High-Speed (480 Mbps)
constexpr uint64_t kRetryBackoffNs = 500000000ULL;  // 500 ms retry throttle on HW start failure
constexpr uint32_t kIdleCloseMs    = 500u;          // 500 ms idle Bulk-IN closes sensor HW
constexpr uint32_t kFrameWaitMs    = 100u;          // 100 ms IOLockWakeup frame wait
constexpr uint32_t kWakePollMs     = 500u;

struct CreatePipeArgs {
    const void *endpointDescriptor;
    const void *configurationDescriptor;
    IOService  *device;
    IOService  *interface;
};

static uint64_t nowNanoseconds() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

static uint64_t nowMicroframes() {
    return nowNanoseconds() / 125000ULL;
}

static uint32_t queryProbedSensorMask() {
    uint32_t mask = 0u;
    for (uint32_t s = 0u; s < kBabylonCamSensorCount; ++s) {
        if (babylon_cam_is_sensor_probed(s) != 0u) mask |= (1u << s);
    }
    return mask;
}

struct QueuedReq {
    void     *req = nullptr;
    void     *pipe = nullptr;
    uint32_t  portIdx = 0u;
    bool      isBulk = false;
};

constexpr size_t kMaxQueue = 64u;

struct UvcStats {
    uint32_t stage = 0u;
    uint32_t portsCreated = 0u;
    uint32_t devicesCreated = 0u;
    uint32_t pipesCreated = 0u;
    uint32_t ctrlReqs = 0u;
    uint32_t ctrlDone = 0u;
    uint32_t uvcProbeReqs = 0u;
    uint32_t uvcCommitReqs = 0u;
    uint32_t bulkReqs = 0u;
    uint32_t bulkFramesSent = 0u;
    uint32_t bulkDrops = 0u;
    uint32_t bulkAborts = 0u;
    uint32_t streamOpens = 0u;
    uint32_t streamCloses = 0u;
    int32_t  activePort = -1;
    int32_t  activeSensor = -1;
    IOReturn hcPwrRc = 0;
    IOReturn pPwrRc[kPortCount]{};
    IOReturn pResetRc[kPortCount]{};
    IOReturn dPwrRc[kPortCount]{};
};

static UvcStats gUvcStats;
static uint32_t gUvcStarted;

static void fillNeutralBlackYuy2(uint8_t *dst, size_t bytes) {
    for (size_t i = 0u; i + 3u < bytes; i += 4u) {
        dst[i + 0u] = 0x10u; // Y0 = BT.709 video black
        dst[i + 1u] = 0x80u; // Cb neutral
        dst[i + 2u] = 0x10u; // Y1 = BT.709 video black
        dst[i + 3u] = 0x80u; // Cr neutral
    }
}

} // namespace

// ============================================================================
// BabylonVirtualUvcPort : AppleUSBHostPort
// ============================================================================
class BabylonVirtualUvcPort : public AppleUSBHostPort {
    OSDeclareDefaultStructors(BabylonVirtualUvcPort)
public:
    uint32_t   portIdx = 0u;
    bool       powered = true;
    IOService *createdDev = nullptr;

    IOReturn PORT_POWER_OFF() override {
        powered = false;
        return kIOReturnSuccess;
    }
    IOReturn PORT_POWER_ON() override {
        powered = true;
        return kIOReturnSuccess;
    }
    IOReturn PORT_SUSPEND() override {
        return kIOReturnSuccess;
    }
    IOReturn PORT_RESUME() override {
        return kIOReturnSuccess;
    }
    IOService *PORT_RESET_AND_CREATE_DEVICE(uint32_t options) override {
        IOService *dev = this->PORT_CREATE_DEVICE(options);
        if (dev) createdDev = dev;
        return dev;
    }
    IOReturn PORT_GET_STATUS_GATED(uint32_t &status) override {
        status |= this->PORT_GET_PORT_TYPE();
        if (powered) {
            status |= 0x0300u | 0x1000u; // Connected High-Speed + Enabled
        }
        return kIOReturnSuccess;
    }
    uint32_t PORT_GET_SPEED() override {
        return powered ? kUsbSpeedHigh : 8u /* None */;
    }
};

OSDefineMetaClassAndStructors(BabylonVirtualUvcPort, AppleUSBHostPort)

// ============================================================================
// BabylonVirtualUvcController : AppleUSBHostController
// ============================================================================
class BabylonVirtualUvcController : public AppleUSBHostController {
    OSDeclareDefaultStructors(BabylonVirtualUvcController)
    using super = AppleUSBHostController;
public:
    IOLock                *qLock = nullptr;
    QueuedReq              queue[kMaxQueue]{};
    size_t                 qCount = 0u;
    void                  *ctrlDoneQ[kMaxQueue]{};
    size_t                 ctrlDoneCnt = 0u;
    bool                   ctrlThreadRunning = false;
    bool                   ctrlThreadStop = false;
    UvcProbeCommit         probeState[kPortCount]{};
    UvcProbeCommit         commitState[kPortCount]{};
    uint8_t                cfgVal[kPortCount]{};
    uint8_t                ctrlResp[256]{}; // Member-owned (keeps handleControl stack <= 192 B!)
    IOService             *devByPort[kPortCount]{};
    BabylonVirtualUvcPort *ports[kPortCount]{};
    uint32_t               portMap[kPortCount + 1u]{}; // portNum (1..3) -> logical portIdx (0..2)
    uint32_t               numPorts = 0u;
    uint16_t               nextUsbAddr = 0u;
    bool                   portsCreatedFlag = false;
    bool                   streamerRunning = false;
    bool                   streamerStop = false;
    uint8_t               *yuy2Buf = nullptr;

    bool init(OSDictionary *dict = nullptr) override {
        if (!super::init(dict)) return false;
        qLock = IOLockAlloc();
        for (uint32_t i = 0u; i < kPortCount; ++i) {
            probeState[i] = babylon_uvc::defaultProbeCommit();
            commitState[i] = babylon_uvc::defaultProbeCommit();
        }
        return qLock != nullptr;
    }

    bool start(IOService *provider) override {
        // Start control-completion worker BEFORE super::start(provider) so any early
        // GET_DESCRIPTOR triggered inside AppleUSBHostController::start -> HC_CREATE_PORTS
        // can complete immediately on workloop without deadlocking.
        if (!ctrlThreadRunning) {
            ctrlThreadRunning = true;
            ctrlThreadStop = false;
            thread_t thr = nullptr;
            if (kernel_thread_start(ctrlCompleterEntry, this, &thr) == KERN_SUCCESS && thr) {
                thread_deallocate(thr);
            } else {
                ctrlThreadRunning = false;
            }
        }
        if (!super::start(provider)) {
            if (qLock) {
                IOLockLock(qLock);
                ctrlThreadStop = true;
                IOLockWakeup(qLock, &ctrlDoneCnt, false);
                IOLockUnlock(qLock);
            }
            return false;
        }
        if (!portsCreatedFlag) {
            if (this->HC_CREATE_PORTS() != kIOReturnSuccess) return false;
        }
        return true;
    }

    void free() override {
        if (qLock) {
            IOLockLock(qLock);
            streamerStop = true;
            ctrlThreadStop = true;
            IOLockWakeup(qLock, &ctrlDoneCnt, false);
            IOLockWakeup(qLock, &qCount, false);
            IOLockUnlock(qLock);
        }
        if (yuy2Buf) { IOFreeData(yuy2Buf, kFrameBytes); yuy2Buf = nullptr; }
        if (qLock) { IOLockFree(qLock); qLock = nullptr; }
        super::free();
    }

    static IOReturn completeReqAction(OSObject *, void *arg0, void *, void *, void *) {
        if (arg0) uvc_req_complete(arg0);
        return kIOReturnSuccess;
    }

    void completeReqOnWorkLoop(void *req) {
        if (!req) return;
        IOService *dev = uvc_req_get_device(req);
        IOWorkLoop *wl = dev ? dev->getWorkLoop() : this->getWorkLoop();
        if (wl) {
            (void)wl->runAction(completeReqAction, this, req);
        } else {
            uvc_req_complete(req);
        }
    }

    void enqueueCtrlDoneLocked(void *req) {
        if (ctrlDoneCnt < kMaxQueue) {
            ctrlDoneQ[ctrlDoneCnt++] = req;
            IOLockWakeup(qLock, &ctrlDoneCnt, true);
        }
    }

    static void ctrlCompleterEntry(void *arg, wait_result_t) {
        static_cast<BabylonVirtualUvcController *>(arg)->ctrlCompleterLoop();
        thread_terminate(current_thread());
    }

    void ctrlCompleterLoop() {
        for (;;) {
            void *req = nullptr;
            IOLockLock(qLock);
            while (ctrlDoneCnt == 0u && !ctrlThreadStop) {
                AbsoluteTime dl{};
                clock_interval_to_deadline(kWakePollMs, kMillisecondScale, &dl);
                (void)IOLockSleepDeadline(qLock, &ctrlDoneCnt, dl, THREAD_UNINT);
            }
            if (ctrlThreadStop && ctrlDoneCnt == 0u) {
                ctrlThreadRunning = false;
                IOLockUnlock(qLock);
                break;
            }
            req = ctrlDoneQ[0];
            for (size_t i = 1u; i < ctrlDoneCnt; ++i) ctrlDoneQ[i - 1u] = ctrlDoneQ[i];
            --ctrlDoneCnt;
            IOLockUnlock(qLock);

            completeReqOnWorkLoop(req);
            ++gUvcStats.ctrlDone;
        }
    }

    IOReturn HC_CREATE_PORTS() override {
        if (portsCreatedFlag) return kIOReturnSuccess;
        portsCreatedFlag = true;
        IOReturn rc = super::HC_CREATE_PORTS();
        if (rc != kIOReturnSuccess) return rc;

        static const char kPropPortNum[] BUVC_DC = "usb-port-number";
        static const char kPropPort[]    BUVC_DC = "port";
        static const char kPropConn[]    BUVC_DC = "UsbConnector";
        static const char kPropLoc[]     BUVC_DC = "locationID";

        uint32_t portsToExpose[kPortCount]{};
        uint32_t nPorts = babylon_uvc::collectProbedPorts(queryProbedSensorMask(), portsToExpose);
        if (nPorts > numPorts) nPorts = numPorts;

        for (uint32_t i = 0u; i < nPorts; ++i) {
            const uint32_t portNum = i + 1u;
            const uint32_t portIdx = portsToExpose[i];
            portMap[portNum] = portIdx;

            OSDictionary *pdict = OSDictionary::withCapacity(6);
            if (!pdict) continue;
            OSData *pnData = OSData::withBytes(&portNum, sizeof(portNum));
            OSData *pData  = OSData::withBytes(&portNum, sizeof(portNum));
            OSNumber *conn = OSNumber::withNumber(255ULL, 32); // Internal built-in connector
            const uint32_t locId = 0x05100000u + (portNum << 16);
            OSNumber *loc  = OSNumber::withNumber(locId, 32);
            if (pnData) { pdict->setObject(kPropPortNum, pnData); pnData->release(); }
            if (pData)  { pdict->setObject(kPropPort, pData); pData->release(); }
            if (conn)   { pdict->setObject(kPropConn, conn); conn->release(); }
            if (loc)    { pdict->setObject(kPropLoc, loc); loc->release(); }

            auto *port = new BabylonVirtualUvcPort;
            if (port && port->init(pdict)) {
                port->portIdx = portIdx;
                port->powered = true;
                if (port->attach(this)) {
                    if (port->start(this)) {
                        ports[i] = port;
                        port->registerService();
                        ++gUvcStats.portsCreated;
                    } else {
                        port->detach(this);
                        port->release();
                    }
                } else {
                    port->release();
                }
            } else if (port) {
                port->release();
            }
            pdict->release();
        }
        return kIOReturnSuccess;
    }

    IOService *HC_CREATE_DEVICE(uint32_t speed, uint32_t routeOrPort, uint32_t options) override {
        uint16_t addr = ++nextUsbAddr;
        if (addr == 0u || addr > 127u) addr = nextUsbAddr = 1u;
        IOService *dev = this->HC_CREATE_IOUSB_DEVICE(speed ? speed : kUsbSpeedHigh, addr, options);
        if (dev) {
            uint32_t portNum = routeOrPort;
            if (portNum > kPortCount) portNum = (routeOrPort >> 20) & 0xfu;
            const uint32_t portIdx = (portNum >= 1u && portNum <= kPortCount) ? portMap[portNum] : portMap[1];
            if (portIdx < kPortCount) devByPort[portIdx] = dev;
            ++gUvcStats.devicesCreated;
        }
        return dev;
    }

    IOReturn HC_DESTROY_DEVICE(IOService *dev) override {
        for (uint32_t i = 0u; i < kPortCount; ++i) {
            if (devByPort[i] == dev) {
                devByPort[i] = nullptr;
                if (gUvcStats.activePort == static_cast<int32_t>(i)) {
                    babylon_cam_uvc_stop();
                    gUvcStats.activePort = -1;
                    gUvcStats.activeSensor = -1;
                }
            }
        }
        return kIOReturnSuccess;
    }

    IOReturn HC_CREATE_PIPE_GATED(void *argsRaw, void **outPipe) override {
        if (!argsRaw || !outPipe) return kIOReturnBadArgument;
        const auto *a = static_cast<const CreatePipeArgs *>(argsRaw);
        const uint16_t addr = a->device ? uvc_dev_get_address(a->device) : 0u;
        void *pipe = uvc_pipe_create(a->endpointDescriptor, a->configurationDescriptor,
                                     this, a->device, a->interface, static_cast<uint8_t>(kUsbSpeedHigh), addr);
        *outPipe = pipe;
        if (!pipe) return kIOReturnNoMemory;
        ++gUvcStats.pipesCreated;
        return kIOReturnSuccess;
    }

    uint32_t portForDevice(IOService *dev) const {
        if (dev) {
            for (uint32_t i = 0u; i < kPortCount; ++i) {
                if (ports[i] && (ports[i]->createdDev == dev || dev->getProvider() == ports[i]))
                    return ports[i]->portIdx;
            }
            for (uint32_t i = 0u; i < kPortCount; ++i) {
                if (devByPort[i] == dev) return i;
            }
            const uint16_t addr = uvc_dev_get_address(dev);
            if (addr >= 1u && addr <= kPortCount) return portMap[addr];
        }
        return portMap[1];
    }

    __attribute__((noinline)) IOReturn handleControl(void *req, uint32_t portIdx, const UsbSetupPacket *s) {
        if (portIdx >= kPortCount) portIdx = 0u;
        ++gUvcStats.ctrlReqs;
        IOMemoryDescriptor *buf = uvc_req_get_buffer(req);
        const uint32_t ioLen = uvc_req_get_io_length(req);
        const bool isIn = (s->bmRequestType & 0x80u) != 0u;
        const uint8_t reqType = (s->bmRequestType >> 5) & 0x03u; // 0=Std, 1=Class
        const uint8_t recip   = s->bmRequestType & 0x1fu;

        memset(ctrlResp, 0, sizeof(ctrlResp));
        uint32_t respLen = 0u;
        IOReturn status = kIOReturnSuccess;

        if (reqType == 0u) {
            switch (s->bRequest) {
            case 0x06u: { // GET_DESCRIPTOR
                const uint8_t dType = static_cast<uint8_t>(s->wValue >> 8);
                const uint8_t dIdx  = static_cast<uint8_t>(s->wValue & 0xffu);
                if (dType == 0x01u) {
                    respLen = babylon_uvc::buildDeviceDesc(portIdx, ctrlResp);
                } else if (dType == 0x02u) {
                    memcpy(ctrlResp, babylon_uvc::kConfigDesc, sizeof(babylon_uvc::kConfigDesc));
                    respLen = sizeof(babylon_uvc::kConfigDesc);
                } else if (dType == 0x06u) {
                    memcpy(ctrlResp, babylon_uvc::kDeviceQualDesc, sizeof(babylon_uvc::kDeviceQualDesc));
                    respLen = sizeof(babylon_uvc::kDeviceQualDesc);
                } else if (dType == 0x03u) {
                    respLen = babylon_uvc::buildStringDesc(dIdx, portIdx, ctrlResp, sizeof(ctrlResp));
                    if (!respLen) status = kIOReturnNotResponding;
                } else {
                    status = kIOReturnUnsupported;
                }
                break;
            }
            case 0x05u: // SET_ADDRESS
                break;
            case 0x09u: // SET_CONFIGURATION
                cfgVal[portIdx] = static_cast<uint8_t>(s->wValue & 0xffu);
                break;
            case 0x08u: // GET_CONFIGURATION
                ctrlResp[0] = cfgVal[portIdx];
                respLen = 1u;
                break;
            case 0x0Bu: // SET_INTERFACE
                break;
            case 0x0Au: // GET_INTERFACE
                ctrlResp[0] = 0u;
                respLen = 1u;
                break;
            case 0x00u: // GET_STATUS
                ctrlResp[0] = 0u; ctrlResp[1] = 0u;
                respLen = 2u;
                break;
            case 0x01u: // CLEAR_FEATURE
            case 0x03u: // SET_FEATURE
                break;
            default:
                status = kIOReturnUnsupported;
                break;
            }
        } else if (reqType == 1u && recip == 1u) {
            const uint8_t iface = static_cast<uint8_t>(s->wIndex & 0xffu);
            const uint8_t cs    = static_cast<uint8_t>(s->wValue >> 8);
            const uint8_t bReq  = s->bRequest;

            if (iface == 1u && (cs == 0x01u || cs == 0x02u)) {
                UvcProbeCommit &st = (cs == 0x01u) ? probeState[portIdx] : commitState[portIdx];
                if (cs == 0x01u) ++gUvcStats.uvcProbeReqs;
                else             ++gUvcStats.uvcCommitReqs;

                if (bReq == 0x01u && !isIn) {
                    UvcProbeCommit incoming = babylon_uvc::defaultProbeCommit();
                    if (buf && ioLen >= 26u) {
                        const uint32_t n = ioLen < sizeof(UvcProbeCommit)
                                               ? ioLen
                                               : static_cast<uint32_t>(sizeof(UvcProbeCommit));
                        buf->readBytes(0, &incoming, n);
                    }
                    st = babylon_uvc::defaultProbeCommit();
                    st.bmHint = incoming.bmHint;
                    if (cs == 0x02u) probeState[portIdx] = st;
                    respLen = ioLen;
                } else if (isIn && (bReq == 0x81u || bReq == 0x82u || bReq == 0x83u || bReq == 0x87u)) {
                    UvcProbeCommit out = (bReq == 0x81u) ? st : babylon_uvc::defaultProbeCommit();
                    const uint32_t n = (ioLen >= 34u) ? 34u : ((ioLen >= 26u) ? 26u : ioLen);
                    memcpy(ctrlResp, &out, n);
                    respLen = n;
                } else if (isIn && bReq == 0x85u) { // GET_LEN
                    ctrlResp[0] = 34u; ctrlResp[1] = 0u; respLen = 2u;
                } else if (isIn && bReq == 0x86u) { // GET_INFO
                    ctrlResp[0] = 0x03u; respLen = 1u;
                } else {
                    status = kIOReturnUnsupported;
                }
            } else if (iface == 0u) {
                if (isIn && bReq == 0x81u) {
                    ctrlResp[0] = 0u; respLen = (ioLen > 0u && ioLen <= 4u) ? ioLen : 1u;
                } else if (isIn && bReq == 0x86u) {
                    ctrlResp[0] = 0x01u; respLen = 1u;
                } else if (!isIn && bReq == 0x01u) {
                    respLen = ioLen;
                } else {
                    status = kIOReturnUnsupported;
                }
            } else {
                status = kIOReturnUnsupported;
            }
        } else {
            status = kIOReturnUnsupported;
        }

        uint32_t xfer = 0u;
        if (status == kIOReturnSuccess) {
            if (isIn) {
                xfer = respLen < ioLen ? respLen : ioLen;
                if (buf && xfer > 0u) buf->writeBytes(0, ctrlResp, xfer);
            } else {
                xfer = ioLen;
            }
        }

        uvc_req_set_status(req, status);
        uvc_req_set_bytes_transferred(req, xfer);
        uvc_req_set_timestamp(req, mach_absolute_time());

        // Complete asynchronously after HC_IO_GATED returns so synchronous callers never recurse on the gate.
        IOLockLock(qLock);
        if (ctrlDoneCnt < kMaxQueue) {
            enqueueCtrlDoneLocked(req);
            IOLockUnlock(qLock);
        } else {
            IOLockUnlock(qLock);
            uvc_req_complete(req);
            ++gUvcStats.ctrlDone;
        }
        return kIOReturnSuccess;
    }

    IOReturn HC_IO_GATED(void *req) override {
        if (!req) return kIOReturnBadArgument;
        IOService *dev = uvc_req_get_device(req);
        const uint32_t portIdx = portForDevice(dev);
        void *pipe = uvc_req_get_pipe(req);
        const auto *ep = pipe ? static_cast<const uint8_t *>(uvc_pipe_get_ep_desc(pipe, 0)) : nullptr;
        const uint8_t epAddr = ep ? ep[2] : 0u;
        const uint8_t epAttr = ep ? (ep[3] & 0x03u) : 0u;

        if (!ep || (epAddr & 0x0fu) == 0u || epAttr == 0u) {
            const auto *setup = static_cast<const UsbSetupPacket *>(uvc_req_get_setup(req));
            if (setup) return handleControl(req, portIdx, setup);
        }

        const bool isBulk = (epAddr == 0x81u);

        IOLockLock(qLock);
        if (qCount >= kMaxQueue) {
            IOLockUnlock(qLock);
            uvc_req_set_status(req, kIOReturnNoResources);
            uvc_req_set_bytes_transferred(req, 0);
            uvc_req_complete(req);
            return kIOReturnSuccess;
        }
        queue[qCount++] = QueuedReq{req, pipe, portIdx, isBulk};
        if (isBulk) {
            ++gUvcStats.bulkReqs;
            IOLockWakeup(qLock, &qCount, true);
        }
        const bool needStartThread = isBulk && !streamerRunning;
        if (needStartThread) {
            streamerRunning = true;
            streamerStop = false;
        }
        IOLockUnlock(qLock);

        if (needStartThread) {
            thread_t thr = nullptr;
            if (kernel_thread_start(bulkStreamerEntry, this, &thr) == KERN_SUCCESS && thr) {
                thread_deallocate(thr);
            } else {
                IOLockLock(qLock);
                streamerRunning = false;
                IOLockUnlock(qLock);
            }
        }
        return kIOReturnSuccess;
    }

    // Pop matching requests in 8-entry stack batches (64 B on stack -> Gate A <= 512 B compliant!).
    __attribute__((noinline)) void abortPipeReqs(void *pipe, IOReturn status) {
        for (;;) {
            void *batch[8];
            size_t nAbort = 0u;

            IOLockLock(qLock);
            size_t dst = 0u;
            for (size_t i = 0u; i < qCount; ++i) {
                if ((!pipe || queue[i].pipe == pipe) && nAbort < 8u) {
                    batch[nAbort++] = queue[i].req;
                } else {
                    queue[dst++] = queue[i];
                }
            }
            qCount = dst;
            IOLockUnlock(qLock);

            if (nAbort == 0u) break;

            for (size_t i = 0u; i < nAbort; ++i) {
                ++gUvcStats.bulkAborts;
                uvc_req_set_status(batch[i], status);
                uvc_req_set_bytes_transferred(batch[i], 0);
                IOService *dev = uvc_req_get_device(batch[i]);
                IOWorkLoop *wl = dev ? dev->getWorkLoop() : nullptr;
                if (wl && !wl->inGate()) {
                    IOLockLock(qLock);
                    if (ctrlDoneCnt < kMaxQueue) {
                        enqueueCtrlDoneLocked(batch[i]);
                        IOLockUnlock(qLock);
                        continue;
                    }
                    IOLockUnlock(qLock);
                }
                uvc_req_complete(batch[i]);
            }
        }
    }

    IOReturn HC_ABORT_PIPE_GATED(void *pipe, IOReturn status, IOService *) override {
        abortPipeReqs(pipe, status ? status : kIOReturnAborted);
        return kIOReturnSuccess;
    }
    IOReturn HC_CLEAR_PIPE_STALL_GATED(void *) override { return kIOReturnSuccess; }
    IOReturn HC_SUSPEND_PIPES_GATED(void *) override { return kIOReturnSuccess; }
    IOReturn HC_RESUME_PIPES_GATED(void *) override { return kIOReturnSuccess; }
    IOReturn HC_ADJUST_PIPE_GATED(void *, void *) override { return kIOReturnSuccess; }
    IOReturn HC_CLOSE_PIPE_GATED(void *pipe) override {
        abortPipeReqs(pipe, kIOReturnAborted);
        return kIOReturnSuccess;
    }
    IOReturn HC_ENABLE_STREAMS_GATED(void *) override { return kIOReturnUnsupported; }
    IOReturn HC_DISABLE_STREAMS_GATED(void *) override { return kIOReturnUnsupported; }
    IOReturn HC_CREATE_STREAM_GATED(void *, void *, uint32_t, void **) override { return kIOReturnUnsupported; }
    IOReturn HC_ABORT_STREAM_GATED(void *, IOReturn) override { return kIOReturnUnsupported; }
    IOReturn HC_CLOSE_STREAM_GATED(void *) override { return kIOReturnUnsupported; }
    void *HC_GET_DMA_COMMAND(uint32_t, uint32_t) override { return nullptr; }
    bool HC_FILTER_OCCURRED(void *) override { return false; }
    void HC_INTERRUPT_OCCURRED(void *, int) override {}
    uint64_t HC_GET_RAW_MICROFRAME() override { return nowMicroframes(); }
    uint64_t HC_MAKE_MICROFRAME(uint64_t frame, uint64_t) const override { return frame; }
    IOReturn HC_GEN_REF_MICROFRAME(uint64_t &out) override {
        out = nowMicroframes();
        return kIOReturnSuccess;
    }

    bool waitPopBulkReq(QueuedReq &out) {
        IOLockLock(qLock);
        for (;;) {
            for (size_t i = 0u; i < qCount; ++i) {
                if (queue[i].isBulk) {
                    out = queue[i];
                    for (size_t j = i + 1u; j < qCount; ++j) queue[j - 1u] = queue[j];
                    --qCount;
                    IOLockUnlock(qLock);
                    return true;
                }
            }
            if (streamerStop) {
                IOLockUnlock(qLock);
                return false;
            }
            AbsoluteTime dl{};
            clock_interval_to_deadline(kIdleCloseMs, kMillisecondScale, &dl);
            const int wr = IOLockSleepDeadline(qLock, &qCount, dl, THREAD_UNINT);
            if (wr == THREAD_TIMED_OUT) {
                bool hasBulk = false;
                for (size_t i = 0u; i < qCount; ++i) {
                    if (queue[i].isBulk) { hasBulk = true; break; }
                }
                if (!hasBulk) {
                    IOLockUnlock(qLock);
                    return false;
                }
            }
        }
    }

    static void bulkStreamerEntry(void *arg, wait_result_t) {
        static_cast<BabylonVirtualUvcController *>(arg)->bulkStreamerLoop();
        thread_terminate(current_thread());
    }

    __attribute__((noinline)) void bulkStreamerLoop() {
        if (!yuy2Buf) yuy2Buf = static_cast<uint8_t *>(IOMallocData(kFrameBytes));
        if (!yuy2Buf) {
            IOLockLock(qLock);
            streamerRunning = false;
            IOLockUnlock(qLock);
            return;
        }

        const uint32_t probedMask = queryProbedSensorMask();
        uint8_t  fid          = 0u;
        uint32_t framePts     = 0u;

        for (;;) {
            uint32_t openSensor   = UINT32_MAX;
            uint32_t failedSensor = UINT32_MAX;
            uint64_t lastRetryNs  = 0u;
            uint32_t frameOff     = kFrameBytes;
            uint32_t lastSeq      = 0u;

            while (!streamerStop) {
                QueuedReq qr{};
                if (!waitPopBulkReq(qr)) break;

                // Resolve physical sensor dynamically so Port 3 (Front) follows fold/unfold live!
                const bool folded = (babylon_cam_is_folded() != 0u);
                const uint32_t wantSensor = babylon_uvc::resolvePhysicalSensor(qr.portIdx, folded, probedMask);

                if (wantSensor < kBabylonCamSensorCount && openSensor != wantSensor) {
                    const uint64_t nowNs = nowNanoseconds();
                    if (failedSensor != wantSensor || (nowNs - lastRetryNs) >= kRetryBackoffNs) {
                        if (openSensor < kBabylonCamSensorCount) {
                            babylon_cam_uvc_stop();
                            ++gUvcStats.streamCloses;
                        }
                        if (babylon_cam_uvc_start(wantSensor) == 0) {
                            openSensor   = wantSensor;
                            failedSensor = UINT32_MAX;
                            ++gUvcStats.streamOpens;
                            gUvcStats.activePort   = static_cast<int32_t>(qr.portIdx);
                            gUvcStats.activeSensor = static_cast<int32_t>(openSensor);
                        } else {
                            openSensor   = UINT32_MAX;
                            failedSensor = wantSensor;
                            lastRetryNs  = nowNs;
                            gUvcStats.activePort   = -1;
                            gUvcStats.activeSensor = -1;
                        }
                        frameOff = kFrameBytes;
                        lastSeq  = 0u;
                    }
                }

                if (frameOff >= kFrameBytes) {
                    bool gotReal = false;
                    if (openSensor < kBabylonCamSensorCount) {
                        const int grc = babylon_cam_uvc_grab_yuy2(yuy2Buf, kFrameWidth, kFrameHeight,
                                                                  &lastSeq, kFrameWaitMs);
                        if (grc == 0) {
                            gotReal = true;
                        } else if (grc == -5) {
                            // Capture thread exited/faulted -> drop ownership and apply 500 ms retry backoff.
                            babylon_cam_uvc_stop();
                            ++gUvcStats.streamCloses;
                            failedSensor = openSensor;
                            openSensor   = UINT32_MAX;
                            lastRetryNs  = nowNanoseconds();
                            gUvcStats.activePort   = -1;
                            gUvcStats.activeSensor = -1;
                        }
                    }
                    if (!gotReal) {
                        ++gUvcStats.bulkDrops;
                        fillNeutralBlackYuy2(yuy2Buf, kFrameBytes);
                        IOSleep(33u); // pace warm-up/fallback at ~30 fps
                    }
                    frameOff = 0u;
                    fid ^= 1u;
                    framePts = static_cast<uint32_t>((nowNanoseconds() / 1000ULL) * 48ULL);
                }

                IOMemoryDescriptor *buf = uvc_req_get_buffer(qr.req);
                const uint32_t reqLen = uvc_req_get_io_length(qr.req);
                bool isEof = false;
                const uint32_t payload = babylon_uvc::computeChunkSize(frameOff, reqLen, &isEof);

                uint8_t hdr[12]{};
                const uint16_t sof = static_cast<uint16_t>((nowMicroframes() >> 3) & 0x7ffu);
                babylon_uvc::buildPayloadHeader(hdr, fid, isEof, framePts, sof);

                uint32_t xfer = 0u;
                if (buf && reqLen >= kHeaderBytes) {
                    buf->writeBytes(0, hdr, kHeaderBytes);
                    if (payload > 0u) buf->writeBytes(kHeaderBytes, yuy2Buf + frameOff, payload);
                    xfer = kHeaderBytes + payload;
                }
                frameOff += payload;
                if (isEof) ++gUvcStats.bulkFramesSent;

                uvc_req_set_status(qr.req, kIOReturnSuccess);
                uvc_req_set_bytes_transferred(qr.req, xfer);
                uvc_req_set_timestamp(qr.req, mach_absolute_time());
                completeReqOnWorkLoop(qr.req);
            }

            if (openSensor < kBabylonCamSensorCount) {
                babylon_cam_uvc_stop();
                ++gUvcStats.streamCloses;
            }
            gUvcStats.activePort   = -1;
            gUvcStats.activeSensor = -1;

            // Atomically re-check for Bulk-IN URBs queued during the babylon_cam_uvc_stop() teardown window
            // so HC_IO_GATED (which saw streamerRunning==true) can never strand newly submitted URBs.
            IOLockLock(qLock);
            bool hasPendingBulk = false;
            if (!streamerStop) {
                for (size_t i = 0u; i < qCount; ++i) {
                    if (queue[i].isBulk) { hasPendingBulk = true; break; }
                }
            }
            if (!hasPendingBulk) {
                streamerRunning = false;
                IOLockUnlock(qLock);
                break;
            }
            IOLockUnlock(qLock);
        }
    }
};

OSDefineMetaClassAndStructors(BabylonVirtualUvcController, AppleUSBHostController)

extern "C" void babylon_virtual_uvc_static_init(void) __asm__("__GLOBAL__sub_I_BabylonVirtualUvc.cpp");

static BabylonVirtualUvcController *gUvcController;

extern "C" void babylon_uvc_start(void) {
    uint32_t expected = 0u;
    if (!__atomic_compare_exchange_n(&gUvcStarted, &expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;

    gUvcStats.stage = 1u;
    uint32_t portsToExpose[kPortCount]{};
    const uint32_t portCount = babylon_uvc::collectProbedPorts(queryProbedSensorMask(), portsToExpose);
    if (portCount == 0u) {
        gUvcStats.stage = 2u; // No physical camera sensors answered L2 probe; skip ghost UVC nodes.
        return;
    }

    static const char kKextUsbCommon[] BUVC_DC = "com.apple.driver.usb.AppleUSBCommon";
    static const char kKextUsbHost[]   BUVC_DC = "com.apple.iokit.IOUSBHostFamily";
    static const char kNubName[]       BUVC_DC = "babylon-virtual-uvc";
    static const char kHcName[]        BUVC_DC = "BabylonVirtualUvcController";
    static const char kPropPortCnt[]   BUVC_DC = "port-count";
    static const char kPropLoc[]       BUVC_DC = "locationID";

    (void)OSKextLoadKextWithIdentifier(kKextUsbCommon);
    (void)OSKextLoadKextWithIdentifier(kKextUsbHost);
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) { gUvcStats.stage = 91u; return; }
    babylon_virtual_uvc_static_init();
    if (OSMetaClass::postModLoad(handle)) { gUvcStats.stage = 92u; return; }

    IOService *platform = IOService::getPlatform();
    if (!platform) { gUvcStats.stage = 3u; return; }

    IOService *nub = new IOService;
    if (!nub || !nub->init()) { OSSafeReleaseNULL(nub); gUvcStats.stage = 4u; return; }
    nub->setName(kNubName);
    if (!nub->attach(platform) || !nub->start(platform)) {
        nub->detach(platform);
        nub->release();
        gUvcStats.stage = 5u;
        return;
    }
    static IOPMPowerState kNubStates[2] = {
        {1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {1, kIOPMDeviceUsable, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    };
    nub->PMinit();
    platform->joinPMtree(nub);
    if (nub->registerPowerDriver(nub, kNubStates, 2) == kIOReturnSuccess) {
        nub->makeUsable();
        nub->changePowerStateTo(1);
        nub->changePowerStateToPriv(1);
    }

    auto *hc = new BabylonVirtualUvcController;
    if (!hc) { gUvcStats.stage = 6u; return; }

    OSDictionary *props = OSDictionary::withCapacity(6);
    if (props) {
        OSData *pc = OSData::withBytes(&portCount, sizeof(portCount));
        OSNumber *loc = OSNumber::withNumber(0x05000000ULL, 32);
        if (pc)  { props->setObject(kPropPortCnt, pc); pc->release(); }
        if (loc) { props->setObject(kPropLoc, loc); loc->release(); }
    }

    if (!hc->init(props)) {
        OSSafeReleaseNULL(props);
        hc->release();
        gUvcStats.stage = 7u;
        return;
    }
    OSSafeReleaseNULL(props);
    hc->numPorts = portCount;
    hc->setName(kHcName);

    if (!hc->attach(nub)) {
        hc->release();
        gUvcStats.stage = 8u;
        return;
    }
    if (!hc->start(nub)) {
        hc->detach(nub);
        hc->release();
        gUvcStats.stage = 9u;
        return;
    }
    hc->registerService();
    gUvcController = hc;
    gUvcStats.stage = 10u;

    for (unsigned w = 0u; w < 20u && hc->getPowerState() < 3u; ++w) IOSleep(10u);
    if (hc->getPowerState() < 3u) {
        (void)hc->powerStateWillChangeTo(kIOPMPowerOn, 3, hc);
        gUvcStats.hcPwrRc = hc->setPowerState(3, hc);
        if (gUvcStats.hcPwrRc != kIOReturnSuccess && !nub->isOpen(hc)) {
            nub->open(hc);
            gUvcStats.hcPwrRc = hc->setPowerState(3, hc);
        }
        (void)hc->powerStateDidChangeTo(kIOPMPowerOn, 3, hc);
    } else {
        gUvcStats.hcPwrRc = kIOReturnSuccess;
    }
    IOSleep(40u);

    // Serialize each virtual port's power-on -> reset -> device enumeration one at a time.
    for (uint32_t i = 0u; i < kPortCount; ++i) {
        BabylonVirtualUvcPort *p = hc->ports[i];
        if (!p) continue;
        IOReturn prc = kIOReturnSuccess;
        if (p->getPowerState() < 3u) {
            (void)p->powerStateWillChangeTo(kIOPMPowerOn, 3, p);
            prc = p->setPowerState(3, p);
            (void)p->powerStateDidChangeTo(kIOPMPowerOn, 3, p);
        }
        gUvcStats.pPwrRc[i] = prc;
        IOReturn rrc = uvc_port_reset(p, 0, 0);
        for (int wait = 0; wait < 25 && !p->createdDev && !hc->devByPort[p->portIdx]; ++wait) {
            if (wait == 10) {
                if (p->getPowerState() < 3u) {
                    (void)p->powerStateWillChangeTo(kIOPMPowerOn, 3, p);
                    (void)p->setPowerState(3, p);
                    (void)p->powerStateDidChangeTo(kIOPMPowerOn, 3, p);
                }
                rrc = uvc_port_reset(p, 0, 0);
            }
            IOSleep(20u);
        }
        gUvcStats.pResetRc[i] = rrc;

        IOService *dev = p->createdDev ? p->createdDev : hc->devByPort[p->portIdx];
        if (!dev) continue;
        hc->devByPort[p->portIdx] = dev;
        IOReturn drc = kIOReturnSuccess;
        if (dev->getPowerState() < 2u) {
            (void)dev->powerStateDidChangeTo(kIOPMPowerOn, 3, p);
            drc = dev->setPowerState(2, dev);
        }
        gUvcStats.dPwrRc[i] = drc;
        IOSleep(80u);
    }
    gUvcStats.stage = 11u;
}

extern "C" size_t babylon_uvc_diag(char *dst, size_t cap) {
    if (!dst || cap == 0u) return 0u;
    static const char kFmt[] BUVC_DC =
        "uvc: stage=%u ports=%u devs=%u pipes=%u act=%d(s=%d) frames=%u drops=%u "
        "bulk=%u aborts=%u open=%u close=%u isp_us=%u ctrl=%u/%u probe=%u commit=%u";
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
    const int n = snprintf(dst, cap, kFmt,
                           gUvcStats.stage,
                           gUvcStats.portsCreated,
                           gUvcStats.devicesCreated,
                           gUvcStats.pipesCreated,
                           gUvcStats.activePort,
                           gUvcStats.activeSensor,
                           gUvcStats.bulkFramesSent,
                           gUvcStats.bulkDrops,
                           gUvcStats.bulkReqs,
                           gUvcStats.bulkAborts,
                           gUvcStats.streamOpens,
                           gUvcStats.streamCloses,
                           babylon_cam_get_avg_isp_us(),
                           gUvcStats.ctrlReqs,
                           gUvcStats.ctrlDone,
                           gUvcStats.uvcProbeReqs,
                           gUvcStats.uvcCommitReqs);
#pragma clang diagnostic pop
    return n > 0 ? (static_cast<size_t>(n) < cap ? static_cast<size_t>(n) : cap - 1u) : 0u;
}
