/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * QcomCamSensor.h - Image sensor descriptors and control helpers for Xiaomi Pad 6S Pro (sheng).
 *
 * Supported sensors:
 *   - Rear Main 50MP : Samsung S5KJN1   (CCI0 M1 @ 0x10, CSIPHY3 4-lane, RST GPIO 118, ID 0x38E1)
 *   - Front 32MP     : OmniVision OV32D40 (CCI1 M1 @ 0x10, CSIPHY4 4-lane, RST GPIO 120, ID 0x563244)
 *   - Rear Depth 2MP : OmniVision OV02B1B (CCI1 M0 @ 0x3C, CSIPHY1 1-lane, RST GPIO 117, ID 0x002B)
 */
#ifndef QCOM_CAM_SENSOR_H
#define QCOM_CAM_SENSOR_H

#include "QcomCamCci.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum QcomCamSensorId {
    QCOM_CAM_REAR_MAIN  = 0,
    QCOM_CAM_FRONT      = 1,
    QCOM_CAM_REAR_DEPTH = 2,
    QCOM_CAM_SENSOR_COUNT = 3
} QcomCamSensorId;

typedef enum QcomCamBayerFmt {
    QCOM_CAM_BAYER_GRBG = 0, /* S5KJN1:  (0,0)=G (0,1)=R (1,0)=B (1,1)=G */
    QCOM_CAM_BAYER_BGGR = 1, /* OV32D40: (0,0)=B (0,1)=G (1,0)=G (1,1)=R */
    QCOM_CAM_BAYER_RGGB = 2,
    QCOM_CAM_BAYER_GBRG = 3,
} QcomCamBayerFmt;

typedef struct QcomCamSensorReg {
    uint16_t reg;
    uint16_t val;
    uint8_t  nbytes;
} QcomCamSensorReg;

typedef struct QcomCamSensorDesc {
    QcomCamSensorId id;
    const char     *name;
    uint8_t         facing;            /* 0 = front, 1 = back */
    uint8_t         cci_idx;           /* 0 = CCI0, 1 = CCI1 */
    uint8_t         cci_region;        /* QCOM_CAM_REG_CCI0 / CCI1 */
    uint8_t         cci_master;        /* 0 or 1 */
    uint8_t         i2c_addr7;
    uint8_t         csiphy_id;         /* 1, 3, or 4 */
    uint8_t         csiphy_region;
    uint8_t         csid_region;
    uint8_t         vfe_region;
    uint8_t         csi_lanes;
    uint8_t         lane_pos[4];
    uint16_t        lane_assign;       /* default 0x3210 */
    uint16_t        reset_gpio;
    uint32_t        mclk_hz;
    uint64_t        link_freq_hz;
    uint32_t        raw_width;
    uint32_t        raw_height;
    uint32_t        raw_stride;
    uint32_t        raw_bytes;
    QcomCamBayerFmt bayer_fmt;
    uint16_t        chip_id_reg;
    uint8_t         chip_id_reg_bytes;
    uint8_t         chip_id_val_bytes;
    uint32_t        expected_chip_id;
    uint32_t        csid_spi;
    uint32_t        vfe_spi;
    uint32_t        csiphy_spi;
} QcomCamSensorDesc;

#define S5KJN1_RAW_WIDTH     4080U
#define S5KJN1_RAW_HEIGHT    2296U
#define S5KJN1_RAW_STRIDE    5104U /* ALIGN(4080 * 10 / 8 = 5100, 16) */
#define S5KJN1_RAW_BYTES     (S5KJN1_RAW_STRIDE * S5KJN1_RAW_HEIGHT)

#define OV32D40_RAW_WIDTH    3264U
#define OV32D40_RAW_HEIGHT   1836U
#define OV32D40_RAW_STRIDE   4080U /* ALIGN(3264 * 10 / 8 = 4080, 16) */
#define OV32D40_RAW_BYTES    (OV32D40_RAW_STRIDE * OV32D40_RAW_HEIGHT)

#define OV02B1B_RAW_WIDTH    1600U
#define OV02B1B_RAW_HEIGHT   1200U
#define OV02B1B_RAW_STRIDE   2000U /* ALIGN(1600 * 10 / 8 = 2000, 16) */
#define OV02B1B_RAW_BYTES    (OV02B1B_RAW_STRIDE * OV02B1B_RAW_HEIGHT)

const QcomCamSensorDesc *qcom_cam_sensor_desc(QcomCamSensorId id);
uint32_t qcom_cam_parse_be_id(const uint8_t *bytes, uint8_t count);
int      qcom_cam_sensor_validate_id(QcomCamSensorId id, const uint8_t *raw_id, uint8_t len);
uint32_t qcom_cam_sensor_probe(const QcomCamOps *ops, QcomCamSensorId id, uint32_t *out_id);
uint32_t qcom_cam_sensor_write_table(const QcomCamOps *ops, const QcomCamSensorDesc *d,
                                     const QcomCamSensorReg *tbl, uint32_t count, uint32_t *out_ok);
uint32_t qcom_cam_sensor_start_stream(const QcomCamOps *ops, QcomCamSensorId id,
                                      uint32_t *out_ok, uint32_t *out_first_err);
void     qcom_cam_sensor_stop_stream(const QcomCamOps *ops, QcomCamSensorId id);
uint32_t qcom_cam_sensor_set_exposure(const QcomCamOps *ops, QcomCamSensorId id, uint32_t lines);
uint32_t qcom_cam_sensor_set_gain(const QcomCamOps *ops, QcomCamSensorId id, uint16_t gain_reg);

/* Expose tables for verification tests */
const QcomCamSensorReg *qcom_cam_s5kjn1_init_regs(uint32_t *out_count);
const QcomCamSensorReg *qcom_cam_s5kjn1_mode_regs(uint32_t *out_count);
const QcomCamSensorReg *qcom_cam_ov32d40_init_regs(uint32_t *out_count);
const QcomCamSensorReg *qcom_cam_ov32d40_mode_regs(uint32_t *out_count);

#ifdef __cplusplus
}
#endif

#endif /* QCOM_CAM_SENSOR_H */
