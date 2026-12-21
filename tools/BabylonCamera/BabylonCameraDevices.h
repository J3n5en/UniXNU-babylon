/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Shared identifiers, fixed CMIO device/stream UUIDs, and App Group / Darwin
 * notification constants for Xiaomi MIX Fold 3 (babylon) Camera.
 */
#pragma once

#ifndef BABYLON_CAM_TEAM_ID
#define BABYLON_CAM_TEAM_ID          "TEAMID0000"
#endif
#define BABYLON_CAM_HOST_BUNDLE_ID   "com.babylon.Camera"
#define BABYLON_CAM_EXT_BUNDLE_ID    "com.babylon.Camera.Extension"
#define BABYLON_CAM_APP_GROUP        BABYLON_CAM_TEAM_ID ".com.babylon.Camera"
#define BABYLON_CAM_MACH_SERVICE     BABYLON_CAM_TEAM_ID ".com.babylon.Camera.Extension.service"
#define BABYLON_CAM_USERCLIENT_CLASS "BabylonCameraUserClient"
#define BABYLON_CAM_ENTITLEMENT_KEY  "com.babylon.camera.client"

#define BABYLON_CAM_MANUFACTURER     "Xiaomi / UniXNU-babylon"
#define BABYLON_CAM_MODEL_NAME       "Xiaomi MIX Fold 3"
#define BABYLON_CAM_PROVIDER_NAME    "Xiaomi MIX Fold 3 Camera"

#define BABYLON_CAM_FRONT_NAME       "Xiaomi MIX Fold 3 Camera (Front)"
#define BABYLON_CAM_REAR_NAME        "Xiaomi MIX Fold 3 Camera (Rear)"

/* Stable RFC 4122 UUIDs so macOS TCC, Photo Booth, FaceTime & QuickTime retain selection. */
#define BABYLON_CAM_FRONT_DEV_UUID   "42414259-4C4F-4E43-414D-000000000001"
#define BABYLON_CAM_FRONT_STR_UUID   "42414259-4C4F-4E43-414D-000000010001"
#define BABYLON_CAM_REAR_DEV_UUID    "42414259-4C4F-4E43-414D-000000000002"
#define BABYLON_CAM_REAR_STR_UUID    "42414259-4C4F-4E43-414D-000000010002"

/* Shared preference domain & keys for BabylonTouchControl <-> CMIOExtension control. */
#define BABYLON_CAM_PREF_DOMAIN       BABYLON_CAM_TEAM_ID ".com.babylon.Camera"
#define BABYLON_CAM_PREF_FRONT_SENSOR "FrontSensorId"      /* 0=FrontInner, 1=FrontOuter */
#define BABYLON_CAM_PREF_REAR_SENSOR  "RearSensorId"       /* 2=RearMain, 3=UW, 4=Tele32, 5=Tele5x */
#define BABYLON_CAM_PREF_TEST_PATTERN "TestPatternMode"    /* 0=Auto, 1=ForceOn, 2=ForceOff */
#define BABYLON_CAM_NOTIFY_CHANGED    "com.babylon.camera.configChanged"
#define BABYLON_CAM_NOTIFY_STATE      "com.babylon.camera.configState"
