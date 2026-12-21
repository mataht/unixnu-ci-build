/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * QcomCameraDarwin.h - XNU/IOKit kernel bridge ABI for SM8550 dual cameras.
 */
#ifndef QCOM_CAMERA_DARWIN_H
#define QCOM_CAMERA_DARWIN_H

#include <stdint.h>
#include "QcomCamPipeline.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct QcomCameraInfo {
    uint32_t powered_up;
    uint32_t sensors_awake;
    uint32_t smmu_cb;
    uint32_t cci0_ver;
    uint32_t cci1_ver;
    uint32_t rear_probed;
    uint32_t rear_chip_id;
    uint32_t rear_probe_err;
    uint32_t front_probed;
    uint32_t front_chip_id;
    uint32_t front_probe_err;
    uint32_t depth_probed;
    uint32_t depth_chip_id;
    uint32_t rear_frames;
    uint32_t front_frames;
    uint32_t rear_isr_count;
    uint32_t front_isr_count;
    uint32_t rear_streaming;
    uint32_t front_streaming;
    int32_t  bringup_error;
} QcomCameraInfo;

/* Boot telemetry snapshot exported for kernel log/sysctl readers:
 *   [0] stage (0=idle, 1=powered, 2=probed, <0=err)
 *   [1] bringup rpmh_mask, [2] rear_probed, [3] rear_chip_id, [4] rear_probe_err,
 *   [5] front_probed, [6] front_chip_id, [7] front_probe_err, [8] depth_probed,
 *   [9] depth_chip_id, [10] rear_frames, [11] front_frames, [12] rear_isr, [13] front_isr,
 *   [14] smmu_cb, [15] cci0_ver */
extern volatile int32_t native_camera_stats[16];

/* Initialize hardware mappings, power up SM8550 CAMSS, attach IRQs (SPI 605 / 376),
 * probe rear S5KJN1 + front OV32D40 (+ optional depth OV02B1B), and park sensors safely idle. */
int  qcom_camera_probe(void);
void qcom_camera_shutdown(void);

/* Camera control API (idx: 0 = rear S5KJN1, 1 = front OV32D40) */
int  qcom_camera_start(uint32_t idx);
void qcom_camera_stop(uint32_t idx);
void qcom_camera_idle(void);
int  qcom_camera_copy_nv12(uint32_t idx, uint8_t *nv12_dst, uint32_t dst_w, uint32_t dst_h);
int  qcom_camera_copy_yuy2(uint32_t idx, uint8_t *yuy2_dst, uint32_t dst_w, uint32_t dst_h);
/* Wait up to timeout_ms for a new frame (frameSeq != *last_seq), then debayer directly to YUY2.
 * Returns 1 if a fresh frame was copied, 0 if an existing ready frame was copied after timeout,
 * or negative if no hardware frame is available or on error. */
int  qcom_camera_grab_yuy2(uint32_t idx, uint8_t *yuy2_dst, uint32_t dst_w, uint32_t dst_h,
                           uint32_t *last_seq, uint32_t timeout_ms);
int  qcom_camera_set_exposure(uint32_t idx, uint32_t lines);
int  qcom_camera_set_gain(uint32_t idx, uint16_t gain_reg);
void qcom_camera_get_info(QcomCameraInfo *out);

#ifdef __cplusplus
}
#endif

#endif /* QCOM_CAMERA_DARWIN_H */
