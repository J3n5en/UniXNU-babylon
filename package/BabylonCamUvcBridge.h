// SPDX-License-Identifier: BSD-2-Clause-Patent
// Internal kernel bridge between BabylonCamera.cpp (SM8550 Spectra 680 L2/L3/L4 + 4-slice ISP)
// and BabylonVirtualUvc.cpp (pure-kernel USB 2.0 High-Speed UVC 1.1 Bulk-IN host controller).
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Called by BabylonCamera.cpp on macOS 27.3 after L2 sensor probing finishes (strong symbol on macOS).
void babylon_uvc_start(void);

// Returns 1 if physical sensorId (0..5) answered L2 CCI Chip ID probe, else 0.
uint32_t babylon_cam_is_sensor_probed(uint32_t sensorId);

// Returns 1 if MIX Fold 3 is currently folded closed (outer OLED active), else 0 (unfolded inner).
uint32_t babylon_cam_is_folded(void);

// Exclusively start live hardware capture on physical sensorId for Virtual UVC YUY2 streaming.
// Returns 0 on success, negative errno (-EBUSY/-ENODEV/-EIO) on failure.
int babylon_cam_uvc_start(uint32_t sensorId);

// Stop live hardware capture if currently owned by Virtual UVC (no-op if not UVC-owned).
void babylon_cam_uvc_stop(void);

// Wait via IOLockWakeup (up to timeoutMs) for the next live RAW10 DMA frame newer than *inOutSeq
// and run the 4-slice parallel ISP directly into dstYuy2 (width x height packed YUY2).
// Returns 0 on success (updating *inOutSeq), -11 (-EAGAIN) on timeout, -5 (-EIO) if capture stopped/faulted.
int babylon_cam_uvc_grab_yuy2(uint8_t *dstYuy2, uint32_t width, uint32_t height,
                              uint32_t *inOutSeq, uint32_t timeoutMs);

// Rolling average 4-slice ISP conversion latency in microseconds (0 before first frame).
uint32_t babylon_cam_get_avg_isp_us(void);

#ifdef __cplusplus
}
#endif
