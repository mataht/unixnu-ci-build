/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure-C11 ambient light sensor HID event helpers for macOS CoreBrightness (aligned with QcomQshSensors #5):
 * full 31-bit HBM lux/raw_adc range (0..0x7fffffff), channel derivation (ch0 raw_adc/lux),
 * report-interval clamping, display-wake force_replay filtering, copyMatchingEvent predicate,
 * and built-in display container UUID derivation. Zero FP and zero kernel dependencies. */
#ifndef SHENG_ALS_HID_CORE_H
#define SHENG_ALS_HID_CORE_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SHENG_ALS_HID_USAGE_PAGE_APPLE_VENDOR  0xff00u
#define SHENG_ALS_HID_USAGE_ALS                0x0004u
#define SHENG_ALS_HID_EVENT_TYPE_ALS           12u
#define SHENG_ALS_HID_MAX_LUX                  0x7fffffffu
#define SHENG_ALS_HID_DEFAULT_INTERVAL_US      250000u
#define SHENG_ALS_HID_MIN_INTERVAL_US          50000u
#define SHENG_ALS_HID_MAX_INTERVAL_US          5000000u

#define SHENG_ALS_SENSOR_TYPE                  8u
#define SHENG_ALS_PLACEMENT_FRONT              1u
#define SHENG_ALS_ORIENTATION_NORTH            1u
#define SHENG_ALS_LOCATION_FRONT               0x0101u
#define SHENG_ALS_FAST_INTEGRATION_US          100000u
#define SHENG_ALS_SUPER_FAST_INTEGRATION_US    99000u
#define SHENG_ALS_SLOW_INTEGRATION_US          250000u
#define SHENG_ALS_SENSOR_PROP_REPORT_INT       1u
#define SHENG_ALS_FLAG_FORCE_REPLAY            (1u << 0)
#define SHENG_ALS_DEFAULT_BOOT_LUX             100u
#define SHENG_ALS_HID_CCT_MIN_KELVIN           1000u
#define SHENG_ALS_HID_CCT_MAX_KELVIN           15000u
#define SHENG_ALS_HID_CCT_DELTA_K              40u
#define SHENG_ALS_HID_COLOR_SPACE_XYZ          1u
#define SHENG_ALS_HID_FIELD_AMBIENT_BASE       (12u << 16)
#define SHENG_ALS_HID_FIELD_AMBIENT_COLOR_SPACE       (SHENG_ALS_HID_FIELD_AMBIENT_BASE | 6u)
#define SHENG_ALS_HID_FIELD_AMBIENT_COLOR_TEMPERATURE (SHENG_ALS_HID_FIELD_AMBIENT_BASE | 10u)
#define SHENG_ALS_HID_FIELD_AMBIENT_ILLUMINANCE       (SHENG_ALS_HID_FIELD_AMBIENT_BASE | 11u)

typedef struct {
    uint32_t ch0;
    uint32_t ch1;
    uint32_t ch2;
    uint32_t ch3;
} ShengAlsChannels;

typedef struct {
    uint32_t report_interval_us;
    uint32_t last_lux;
    uint32_t last_kelvin;
    uint64_t last_dispatch_ms;
    uint8_t  has_dispatched;
    uint8_t  has_kelvin;
} ShengAlsHidFilter;

static inline uint32_t sheng_als_clamp_value(uint32_t v)
{
    return v > SHENG_ALS_HID_MAX_LUX ? SHENG_ALS_HID_MAX_LUX : v;
}

static inline uint32_t sheng_als_lux_to_mlux(uint32_t lux)
{
    const uint32_t max_lux = UINT32_MAX / 1000u;
    return lux > max_lux ? (max_lux * 1000u) : (lux * 1000u);
}

static inline uint32_t sheng_als_mlux_to_lux(uint32_t mlux)
{
    const uint64_t rounded = ((uint64_t)mlux + 500ull) / 1000ull;
    return rounded > SHENG_ALS_HID_MAX_LUX ? SHENG_ALS_HID_MAX_LUX : (uint32_t)rounded;
}

static inline uint32_t sheng_als_clamp_report_interval_us(uint32_t us)
{
    if (us == 0u) return SHENG_ALS_HID_DEFAULT_INTERVAL_US;
    if (us < SHENG_ALS_HID_MIN_INTERVAL_US) return SHENG_ALS_HID_MIN_INTERVAL_US;
    if (us > SHENG_ALS_HID_MAX_INTERVAL_US) return SHENG_ALS_HID_MAX_INTERVAL_US;
    return us;
}

static inline void sheng_als_derive_channels(uint32_t lux, uint32_t raw_adc, ShengAlsChannels *out)
{
    if (!out) return;
    out->ch0 = 0u;
    out->ch1 = 0u;
    out->ch2 = 0u;
    out->ch3 = 0u;
    if (raw_adc > 0u) {
        out->ch0 = sheng_als_clamp_value(raw_adc);
    } else if (lux > 0u) {
        out->ch0 = sheng_als_clamp_value(lux);
    }
}

static inline void sheng_als_hid_filter_init(ShengAlsHidFilter *f, uint32_t interval_us)
{
    if (!f) return;
    f->report_interval_us = sheng_als_clamp_report_interval_us(interval_us);
    f->last_lux = 0u;
    f->last_kelvin = 0u;
    f->last_dispatch_ms = 0u;
    f->has_dispatched = 0u;
    f->has_kelvin = 0u;
}

static inline void sheng_als_hid_filter_set_interval(ShengAlsHidFilter *f, uint32_t interval_us)
{
    if (!f) return;
    f->report_interval_us = sheng_als_clamp_report_interval_us(interval_us);
}

static inline int sheng_als_hid_filter_accept_color_ex(ShengAlsHidFilter *f, uint32_t lux,
                                                        uint32_t kelvin, uint64_t now_ms, int force_replay)
{
    if (!f) return 0;
    lux = sheng_als_clamp_value(lux);
    const uint64_t min_ms = (uint64_t)f->report_interval_us / 1000ull;
    uint32_t kelvin_delta = 0u;
    if (kelvin != 0u) {
        kelvin_delta = !f->has_kelvin
            ? SHENG_ALS_HID_CCT_DELTA_K
            : (kelvin > f->last_kelvin ? kelvin - f->last_kelvin
                                       : f->last_kelvin - kelvin);
    }
    if (!f->has_dispatched ||
        force_replay != 0 ||
        lux != f->last_lux ||
        kelvin_delta >= SHENG_ALS_HID_CCT_DELTA_K ||
        now_ms < f->last_dispatch_ms ||
        (now_ms - f->last_dispatch_ms) >= min_ms) {
        f->has_dispatched = 1u;
        f->last_lux = lux;
        if (kelvin != 0u) {
            f->last_kelvin = kelvin;
            f->has_kelvin = 1u;
        }
        f->last_dispatch_ms = now_ms;
        return 1;
    }
    return 0;
}

static inline int sheng_als_hid_filter_accept_color(ShengAlsHidFilter *f, uint32_t lux,
                                                    uint32_t kelvin, uint64_t now_ms)
{
    return sheng_als_hid_filter_accept_color_ex(f, lux, kelvin, now_ms, 0);
}

static inline int sheng_als_hid_filter_accept_ex(ShengAlsHidFilter *f, uint32_t lux, uint64_t now_ms, int force_replay)
{
    return sheng_als_hid_filter_accept_color_ex(f, lux, 0u, now_ms, force_replay);
}

static inline int sheng_als_hid_filter_accept(ShengAlsHidFilter *f, uint32_t lux, uint64_t now_ms)
{
    return sheng_als_hid_filter_accept_color_ex(f, lux, 0u, now_ms, 0);
}

/* Fixed-point Planckian-locus conversion from Kelvin and millilux to CIE 1931 XYZ
 * IEEE-754 binary64 bit patterns. Pure integer arithmetic (-mgeneral-regs-only safe). */
static inline uint32_t sheng_als_ratio_q30(uint64_t num, uint64_t den)
{
    if (den == 0u) return 0u;
    uint64_t rem = num;
    if (rem >= den) rem %= den;
    uint32_t q = 0u;
    for (unsigned i = 0u; i < 30u; ++i) {
        rem <<= 1;
        q <<= 1;
        if (rem >= den) {
            rem -= den;
            q |= 1u;
        }
    }
    return q;
}

static inline uint64_t sheng_als_ratio_to_double_bits(uint64_t num, uint64_t den)
{
    if (num == 0u || den == 0u) return 0u;
    int32_t exponent = 0;
    while (num < den) {
        num <<= 1;
        --exponent;
    }
    while (num >= (den << 1)) {
        den <<= 1;
        ++exponent;
    }
    uint64_t rem = num - den;
    uint64_t mantissa = 1ull << 52;
    for (int32_t i = 51; i >= 0; --i) {
        rem <<= 1;
        if (rem >= den) {
            rem -= den;
            mantissa |= 1ull << i;
        }
    }
    const int32_t biased = 1023 + exponent;
    if (biased <= 0) return 0u;
    if (biased >= 2047) return 0x7ff0000000000000ull;
    return ((uint64_t)biased << 52) | (mantissa & ((1ull << 52) - 1ull));
}

static inline uint64_t sheng_als_kelvin_to_double_bits(uint32_t kelvin)
{
    return sheng_als_ratio_to_double_bits((uint64_t)kelvin, 1ull);
}

static inline int sheng_als_kelvin_mlux_to_xyz_bits(uint32_t kelvin, uint32_t mlux,
                                                    uint64_t xyz_bits[3])
{
    if (!xyz_bits) return 0;
    xyz_bits[0] = xyz_bits[1] = xyz_bits[2] = 0u;
    if (kelvin == 0u) return 0;
    uint64_t t = kelvin;
    if (t < SHENG_ALS_HID_CCT_MIN_KELVIN) t = SHENG_ALS_HID_CCT_MIN_KELVIN;
    if (t > SHENG_ALS_HID_CCT_MAX_KELVIN) t = SHENG_ALS_HID_CCT_MAX_KELVIN;
    if (mlux > (uint32_t)SHENG_ALS_HID_MAX_LUX * 1000u)
        mlux = (uint32_t)SHENG_ALS_HID_MAX_LUX * 1000u;
    if (mlux == 0u) return 1;

    const uint64_t t2 = t * t;
    const uint64_t num_u = 860117757000ull + 154118254ull * t + 128641ull * t2;
    const uint64_t den_u = 1000000000000ull + 842420235ull * t + 708145ull * t2;
    const uint64_t num_v = 317398726000ull + 42280625ull * t + 42048ull * t2;
    const uint64_t den_v = 1000000000000ull - 28974182ull * t + 161456ull * t2;
    const uint64_t u30 = sheng_als_ratio_q30(num_u, den_u);
    const uint64_t v30 = sheng_als_ratio_q30(num_v, den_v);
    const int64_t d30 = 2ll * (int64_t)u30 - 8ll * (int64_t)v30 + 4ll * (int64_t)(1ull << 30);
    if (d30 <= 0) return 1;
    uint64_t x30 = ((uint64_t)(3ull * u30) << 30) / (uint64_t)d30;
    uint64_t y30 = ((uint64_t)(2ull * v30) << 30) / (uint64_t)d30;
    if (x30 > (1ull << 30)) x30 = 1ull << 30;
    if (y30 > (1ull << 30)) y30 = 1ull << 30;
    const uint64_t z30 = (x30 + y30 < (1ull << 30)) ? ((1ull << 30) - x30 - y30) : 0u;
    if (y30 == 0u) return 1;
    const uint64_t yden = 1000ull * y30;
    xyz_bits[0] = sheng_als_ratio_to_double_bits((uint64_t)mlux * x30, yden);
    xyz_bits[1] = sheng_als_ratio_to_double_bits((uint64_t)mlux, 1000ull);
    xyz_bits[2] = sheng_als_ratio_to_double_bits((uint64_t)mlux * z30, yden);
    return 1;
}

static inline int sheng_als_matching_accepts(int has_event_type, uint32_t event_type)
{
    return (!has_event_type || event_type == SHENG_ALS_HID_EVENT_TYPE_ALS) ? 1 : 0;
}

static inline void sheng_als_format_container_uuid(uint64_t seed, char out[37])
{
    static const char label[] = "builtin-display-container";
    static const char hex[] = "0123456789ABCDEF";
    uint8_t u[16];
    uint64_t h = 0xcbf29ce484222325ull;
    for (unsigned i = 0; i < 8u; ++i) {
        h = (h ^ ((seed >> (8u * i)) & 0xffu)) * 0x100000001b3ull;
    }
    for (unsigned half = 0; half < 2u; ++half) {
        for (unsigned k = 0; label[k]; ++k) {
            h = (h ^ (uint8_t)label[k]) * 0x100000001b3ull;
        }
        h = (h ^ (uint64_t)half) * 0x100000001b3ull;
        for (unsigned i = 0; i < 8u; ++i) {
            u[half * 8u + i] = (uint8_t)(h >> (8u * i));
        }
    }
    u[6] = (uint8_t)((u[6] & 0x0fu) | 0x50u);
    u[8] = (uint8_t)((u[8] & 0x3fu) | 0x80u);
    static const uint8_t dash_after[16] = { 0, 0, 0, 1, 0, 1, 0, 1, 0, 1, 0, 0, 0, 0, 0, 0 };
    unsigned p = 0u;
    for (unsigned i = 0; i < 16u; ++i) {
        out[p++] = hex[(u[i] >> 4) & 0xfu];
        out[p++] = hex[u[i] & 0xfu];
        if (dash_after[i]) out[p++] = '-';
    }
    out[p] = 0;
}

#ifdef __cplusplus
}
#endif

#endif /* SHENG_ALS_HID_CORE_H */
