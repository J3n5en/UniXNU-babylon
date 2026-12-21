/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Pure C11/C++17 Follow-Fold Front Camera Policy for Xiaomi MIX Fold 3 (babylon).
 *
 * Maps 3-way front camera preference (Auto / Inner / Outer) + live fold state
 * (hingeClosed / displayMode) to physical sensor ID (FrontInner=0 or FrontOuter=1)
 * with deduplication so unchanged ticks never trigger redundant stream restarts.
 */
#pragma once

#include <stdint.h>
#include "BabylonCameraAbi.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum BabylonCamFrontMode {
    kBabylonCamFrontModeAuto  = -1, /* Follow fold state: unfolded -> 0, folded -> 1 */
    kBabylonCamFrontModeInner = 0,  /* Pinned to FrontInner (cam-sensor1) */
    kBabylonCamFrontModeOuter = 1,  /* Pinned to FrontOuter (cam-sensor2) */
} BabylonCamFrontMode;

typedef struct BabylonCamFoldTracker {
    int32_t lastPublishedSensor; /* -1 = uninitialized, else 0 or 1 */
} BabylonCamFoldTracker;

static inline void babylon_cam_fold_tracker_init(BabylonCamFoldTracker *t) {
    if (!t) return;
    t->lastPublishedSensor = -1;
}

static inline int32_t babylon_cam_normalize_front_mode(int32_t mode) {
    if (mode == kBabylonCamFrontModeInner) return kBabylonCamFrontModeInner;
    if (mode == kBabylonCamFrontModeOuter) return kBabylonCamFrontModeOuter;
    return kBabylonCamFrontModeAuto;
}

/*
 * Resolve target front physical sensor ID:
 *   - Manual Inner (0) -> kBabylonCamSensorFrontInner (0)
 *   - Manual Outer (1) -> kBabylonCamSensorFrontOuter (1)
 *   - Auto (-1):
 *       if hingeValid != 0 -> hingeClosed ? FrontOuter(1) : FrontInner(0)
 *       else               -> (displayMode == 1) ? FrontOuter(1) : FrontInner(0)
 */
static inline int32_t babylon_cam_resolve_front_sensor(int32_t frontMode,
                                                       int hingeValid,
                                                       int hingeClosed,
                                                       int32_t displayMode) {
    const int32_t m = babylon_cam_normalize_front_mode(frontMode);
    if (m == kBabylonCamFrontModeInner) return (int32_t)kBabylonCamSensorFrontInner;
    if (m == kBabylonCamFrontModeOuter) return (int32_t)kBabylonCamSensorFrontOuter;
    const int folded = hingeValid ? (hingeClosed != 0) : (displayMode == 1);
    return folded ? (int32_t)kBabylonCamSensorFrontOuter
                  : (int32_t)kBabylonCamSensorFrontInner;
}

/*
 * Step the deduplicating fold tracker.
 * Returns 1 if the effective front sensor changed and should be published
 * (cross-UID notifyd + kernel SetSensor), or 0 if unchanged (no-op).
 */
static inline int babylon_cam_fold_tracker_step(BabylonCamFoldTracker *t,
                                                int32_t frontMode,
                                                int hingeValid,
                                                int hingeClosed,
                                                int32_t displayMode,
                                                int32_t *outTargetSensor) {
    const int32_t target = babylon_cam_resolve_front_sensor(frontMode, hingeValid, hingeClosed, displayMode);
    if (outTargetSensor) *outTargetSensor = target;
    if (!t) return 1;
    if (t->lastPublishedSensor == target) return 0;
    t->lastPublishedSensor = target;
    return 1;
}

#ifdef __cplusplus
}
#endif
