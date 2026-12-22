// SPDX-License-Identifier: BSD-2-Clause-Patent
// ObjC++ telemetry & hardware control bridge for Xiaomi MIX Fold 3 (babylon):
//   - IOPSCopyPowerSourcesInfo() live battery telemetry
//   - host_processor_info() per-core CPU usage (8-core SM8550)
//   - getifaddrs() en0 Wi-Fi RX/TX throughput & .ips crash count
//   - babylon-screen (inner/outer/dual/toggle), kern.unixnu_charge_limit, kern.unixnu_babylon_mic, reboot

#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

@interface OPDCoreTelemetrySample : NSObject
@property (nonatomic, assign) uint64_t uptimeMs;
@property (nonatomic, assign) int32_t displayMode;   // 0=inner, 1=outer, 2=mirror, 3=dual
@property (nonatomic, assign) uint8_t dpuRefreshHz;
@property (nonatomic, assign) int32_t vsyncHz;       // 0=unsupported, 60 or 120
@property (nonatomic, assign) int32_t micSource;     // 1..5
@property (nonatomic, assign) int32_t powerMode;     // 0=auto/balanced, 1=low_power, 2=high_power

// Wave 2B ADSP SSC Sensors (ALS, Hinge, Orient)
@property (nonatomic, assign) BOOL alsSupported;
@property (nonatomic, assign) BOOL alsValid;
@property (nonatomic, assign) int32_t alsLux;        // -1 when invalid/unsupported
@property (nonatomic, assign) BOOL hingeSupported;
@property (nonatomic, assign) BOOL hingeValid;
@property (nonatomic, assign) int32_t hingeAngleDeg; // 0..180, -1 when unknown
@property (nonatomic, assign) BOOL hingeClosed;
@property (nonatomic, assign) BOOL autoFoldSupported;
@property (nonatomic, assign) BOOL autoFoldEnabled;
@property (nonatomic, assign) BOOL orientSupported;
@property (nonatomic, assign) int32_t sensorOrient;  // -1 unknown, or 0..3
@property (nonatomic, assign) BOOL awdlActive;

@property (nonatomic, assign) BOOL thermalValid;
@property (nonatomic, assign) double cpuPeakTempC;
@property (nonatomic, assign) double gpuTempC;
@property (nonatomic, assign) int32_t thermalLevel;
@property (nonatomic, assign) int32_t cpuEClockMhz;
@property (nonatomic, assign) int32_t cpuMClockMhz;
@property (nonatomic, assign) int32_t cpuPClockMhz;

@property (nonatomic, assign) BOOL batValid;
@property (nonatomic, assign) uint8_t socPct;
@property (nonatomic, assign) BOOL dischg;
@property (nonatomic, assign) BOOL usbOnline;
@property (nonatomic, assign) BOOL chgLimitOn;
@property (nonatomic, assign) uint8_t chgLimitPct;
@property (nonatomic, assign) int32_t vbatMv;
@property (nonatomic, assign) int32_t ibatMa;
@property (nonatomic, assign) int32_t powerMw;
@property (nonatomic, assign) double batTempC;

@property (nonatomic, copy) NSArray<NSNumber *> *cpuCoreUsage; // 0.0..1.0 per core
@property (nonatomic, assign) double cpuTotalUsage;            // 0.0..1.0
@property (nonatomic, assign) double wifiRxBps;
@property (nonatomic, assign) double wifiTxBps;
@property (nonatomic, assign) NSInteger newIpsCount;
@property (nonatomic, assign) NSInteger totalIpsCount;
@end

@interface OPDTelemetryHistoryPoint : NSObject
@property (nonatomic, assign) double timestamp;
@property (nonatomic, assign) double powerW;
@property (nonatomic, assign) double cpuUsagePct;
@property (nonatomic, assign) double wifiRxKBps;
@property (nonatomic, assign) double wifiTxKBps;
@property (nonatomic, assign) double socPct;
@end

@interface OPDTelemetryBridge : NSObject

@property (nonatomic, readonly, nullable) OPDCoreTelemetrySample *latestSample;
@property (nonatomic, readonly) BOOL isPolling;
@property (nonatomic, copy, nullable) void (^onSampleUpdated)(OPDCoreTelemetrySample *sample);
@property (nonatomic, copy, nullable) void (^onDisplayModeChanged)(int32_t newMode);
@property (nonatomic, copy, nullable) void (^onCameraFrontSensorChanged)(int32_t sensorId, BOOL autoFold);

- (void)sampleNow;
- (void)startPollingWithInterval:(NSTimeInterval)interval;
- (void)stopPolling;
- (void)syncWindowServerForKernelDisplayMode;
- (NSArray<OPDTelemetryHistoryPoint *> *)historyForWindowSeconds:(NSInteger)seconds;

// MIX Fold 3 (babylon) sysctl & babylon-screen controls
- (int32_t)readDisplayMode;
- (void)runBabylonScreenArg:(NSString *)arg completion:(nullable void (^)(BOOL ok, int32_t newMode))completion;
- (int32_t)readChargeLimit;
- (BOOL)setChargeLimit:(int32_t)value; // 0 or 80
- (int32_t)readMicSource;
- (BOOL)setMicSource:(int32_t)value;   // 1..5
- (int32_t)readPowerMode;              // 0=balanced, 1=low_power, 2=high_power
- (BOOL)setPowerMode:(int32_t)mode;    // 0, 1, or 2
- (int32_t)readVsyncHz;                // 0=unsupported, 60 or 120
- (BOOL)setVsyncHz:(int32_t)hz;        // 60 or 120
- (int32_t)readAutoFold;               // -1=unsupported, 0=off, 1=on
- (BOOL)setAutoFold:(BOOL)enable;
- (BOOL)readAlsValid:(nullable BOOL *)outValid lux:(nullable int32_t *)outLux;
- (BOOL)readHingeValid:(nullable BOOL *)outValid angleDeg:(nullable int32_t *)outDeg closed:(nullable BOOL *)outClosed;
- (BOOL)readDisplayBrightness:(float *)outBrightness;
- (BOOL)setDisplayBrightness:(float)brightness;
- (BOOL)readNativeAutoBrightnessEnabled:(nullable BOOL *)outEnabled;
- (BOOL)setNativeAutoBrightnessEnabled:(BOOL)enabled;
- (void)configureAlsBias:(double)bias startupMaxBrightness:(double)maxB startupGraceSec:(double)graceSec;
- (void)notifyAlsDisplayChanged;
- (void)resetAlsBias;
- (double)currentAlsBias;
- (int32_t)stepAutoBrightnessWithRawLux:(int32_t)rawLux
                   outAppliedBrightness:(nullable float *)outApplied
                         outBiasChanged:(nullable BOOL *)outBiasChanged;

// AirDrop / AWDL & CoreAudio RNNoise Mic Denoise (zero-sudo)
- (int32_t)readAirDropMode;              // 0=Off, 1=Contacts Only, 2=Everyone
- (BOOL)setAirDropMode:(int32_t)mode;    // 0, 1, or 2
- (BOOL)readAwdlActive;
- (int32_t)readMicDenoise;               // -1=unsupported, 0=off, 1=on
- (BOOL)setMicDenoise:(BOOL)enabled;

// Wave 3.3 Camera (BabylonCamera IOService + CMIOExtension shared preferences, zero idle polling)
- (NSDictionary<NSString *, id> *)readCameraStatus;
- (BOOL)readCameraFrontAutoFold;
- (BOOL)setCameraFrontAutoFold:(BOOL)enabled;
- (int32_t)syncCameraFrontForCurrentFoldState:(BOOL)forcePublish;
- (BOOL)setCameraFrontSensor:(int32_t)sensorId; // 0=FrontInner, 1=FrontOuter (manual pin -> disables auto)
- (BOOL)setCameraRearSensor:(int32_t)sensorId;  // 2=RearMain, 3=UW, 4=Tele32, 5=Tele5x
- (BOOL)setCameraTestPatternMode:(int32_t)mode; // 0=Auto, 1=ForceOn, 2=ForceOff

// RC6 USB-C OTG runtime control (kern.unixnu_babylon_otg: 0=Off, 1=USB2+5V, 2=USB3+5V)
- (NSDictionary<NSString *, id> *)readUsbOtgStatus;
- (BOOL)setUsbOtgMode:(int32_t)mode;

// 5G Cellular (Snapdragon X70 MPSS -> en1 via kern.unixnu_babylon_modem & /usr/local/bin/babylon-5g)
- (NSDictionary<NSString *, id> *)readCellularStatus;
- (BOOL)runCellularAction:(NSString *)action;

// RC6 One-Click Reboot target (kern.unixnu_babylon_reboot: "hyperos" / "macos" / "fastboot")
- (BOOL)readRebootTargetSupported;
- (BOOL)triggerRebootTarget:(NSString *)target errorMessage:(NSString *_Nullable *_Nullable)outError;
- (BOOL)triggerReboot;

- (nullable NSString *)exportSanitizedReportWithError:(NSError *_Nullable *_Nullable)error;

@end

NS_ASSUME_NONNULL_END
