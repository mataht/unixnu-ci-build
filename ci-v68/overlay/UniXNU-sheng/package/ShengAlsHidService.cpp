// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native macOS IOHIDEventService for the SM8550 ADSP QSH Ambient Light Sensor (aligned with QcomQshSensors #5).
// Publishes a built-in AppleVendor ALS service (UsagePage 0xFF00 / Usage 0x04, ALSSensorType = 8,
// SensorLocation = 0x101, integration times 99000/100000/250000 us, SensorPropertySupported = 1,
// Built-In = true, kUSBContainerID matching the built-in display) with full 31-bit HBM lux/raw_adc
// range and display-wake replay for CoreBrightness auto-brightness.
#include <IOKit/hid/IOHIDEventService.h>
#include <IOKit/hid/IOHIDEvent.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include <string.h>
#include "ShengAlsHidCore.h"

extern "C" {
// [0] stage, [1] lux reports in, [2] events dispatched, [3] copy_events,
// [4] report_interval_sets, [5] last_lux, [6] report_interval_us, [7] last_kelvin,
// [8] cct reports in, [9] colored events dispatched, [10..15] reserved
volatile int32_t native_als_hid_stats[16];
extern void sheng_als_wake_replay(void) __attribute__((weak_import));
#if !defined(__APPLE__) && !defined(TEST_ALS_COLOR_HOOKS)
static inline IOHIDEvent *sheng_als_ambient_event_color(
    uint64_t time_stamp, uint32_t level, uint32_t color_space,
    uint64_t x_bits, uint64_t y_bits, uint64_t z_bits, uint32_t options) {
    return IOHIDEvent::ambientLightSensorEvent(
        time_stamp, level, color_space,
        static_cast<uint32_t>(x_bits >> 32),
        static_cast<uint32_t>(y_bits >> 32),
        static_cast<uint32_t>(z_bits >> 32), options);
}
static inline void sheng_als_event_set_double(IOHIDEvent *, uint32_t, uint64_t, uint32_t) {}
#else
IOHIDEvent *sheng_als_ambient_event_color(uint64_t time_stamp, uint32_t level,
                                          uint32_t color_space, uint64_t x_bits,
                                          uint64_t y_bits, uint64_t z_bits, uint32_t options);
void sheng_als_event_set_double(IOHIDEvent *event, uint32_t field, uint64_t bits,
                                uint32_t options);
#endif
}

class ShengAlsHidService;
static ShengAlsHidService *volatile gAlsHidService = nullptr;

class ShengAlsHidService : public IOHIDEventService {
    OSDeclareDefaultStructors(ShengAlsHidService)

    IOWorkLoop *workLoop = nullptr;
    IOTimerEventSource *dispatchTimer = nullptr;
    IOLock *stateLock = nullptr;
    OSString *transportStr = nullptr;
    OSString *manufacturerStr = nullptr;
    OSString *productStr = nullptr;

    ShengAlsHidFilter filter{};
    uint32_t pendingLux = 0u;
    uint32_t pendingMlux = 0u;
    uint32_t pendingRawAdc = 0u;
    uint32_t pendingKelvin = 0u;
    uint32_t lastLux = 0u;
    uint32_t lastMlux = 0u;
    uint32_t lastRawAdc = 0u;
    uint32_t lastKelvin = 0u;
    ShengAlsChannels lastCh{};
    bool pendingValid = false;
    bool pendingKelvinValid = false;
    bool pendingForceReplay = false;
    bool pendingHardwareSample = false;
    bool hasSample = false;
    bool seededBootSample = false;

    uint32_t eventsDispatched = 0u;
    uint32_t copyEventCount = 0u;
    uint32_t copyMatchingEventCount = 0u;
    uint32_t reportIntervalSetCount = 0u;
    uint32_t wakeReplayCount = 0u;

    static uint64_t nowMs() {
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
        return ns / NSEC_PER_MSEC;
    }

    void publishContainerID() {
        uint64_t seed = 0;
        if (IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane)) {
            OSData *id = OSDynamicCast(OSData, chosen->getProperty("unique-chip-id"));
            if (id && id->getLength() >= sizeof(seed)) {
                memcpy(&seed, id->getBytesNoCopy(), sizeof(seed));
            }
            chosen->release();
        }
        char uuid[37];
        sheng_als_format_container_uuid(seed, uuid);
        setProperty("kUSBContainerID", uuid);
    }

    static void dispatchTimerFired(OSObject *owner, IOTimerEventSource *) {
        ShengAlsHidService *self = OSDynamicCast(ShengAlsHidService, owner);
        if (self) self->flushPending();
    }

    IOHIDEvent *makeEvent(uint64_t timestamp, uint32_t lux, uint32_t mlux, uint32_t kelvin,
                          const ShengAlsChannels &ch, bool *colored) {
        if (colored) *colored = false;
        uint64_t xyz[3];
        if (kelvin > 0u && mlux > 0u &&
            sheng_als_kelvin_mlux_to_xyz_bits(kelvin, mlux, xyz)) {
            IOHIDEvent *event = sheng_als_ambient_event_color(
                timestamp, lux, SHENG_ALS_HID_COLOR_SPACE_XYZ,
                xyz[0], xyz[1], xyz[2], 0u);
            if (event) {
                sheng_als_event_set_double(
                    event, SHENG_ALS_HID_FIELD_AMBIENT_ILLUMINANCE, xyz[1], 0u);
                sheng_als_event_set_double(
                    event, SHENG_ALS_HID_FIELD_AMBIENT_COLOR_TEMPERATURE,
                    sheng_als_kelvin_to_double_bits(kelvin), 0u);
                if (colored) *colored = true;
                return event;
            }
        }
        return IOHIDEvent::ambientLightSensorEvent(
            timestamp, lux, ch.ch0, ch.ch1, ch.ch2, ch.ch3, 0u);
    }

    void flushPending() {
        if (!stateLock) return;
        uint32_t lux = 0u;
        uint32_t mlux = 0u;
        uint32_t rawAdc = 0u;
        uint32_t kelvin = 0u;
        bool valid = false;
        bool kelvinValid = false;
        bool forceReplay = false;
        bool hwSample = false;
        IOLockLock(stateLock);
        if (pendingValid) {
            lux = pendingLux;
            mlux = pendingMlux;
            rawAdc = pendingRawAdc;
            forceReplay = pendingForceReplay;
            hwSample = pendingHardwareSample;
            pendingValid = false;
            pendingForceReplay = false;
            pendingHardwareSample = false;
            valid = true;
        }
        if (pendingKelvinValid) {
            kelvin = pendingKelvin;
            pendingKelvinValid = false;
            kelvinValid = true;
        }
        IOLockUnlock(stateLock);
        if (!valid && !kelvinValid) return;

        const uint64_t ms = nowMs();
        bool emit = false;
        bool haveSample = false;
        bool clearedBootSeed = false;
        uint32_t curLux = 0u, curMlux = 0u, curRawAdc = 0u, curKelvin = 0u;
        ShengAlsChannels curCh{};

        IOLockLock(stateLock);
        if (valid) {
            lux = sheng_als_clamp_value(lux);
            rawAdc = sheng_als_clamp_value(rawAdc);
            if (mlux == 0u && lux > 0u) mlux = sheng_als_lux_to_mlux(lux);
            ShengAlsChannels ch{};
            sheng_als_derive_channels(lux, rawAdc, &ch);
            lastLux = lux;
            lastMlux = mlux;
            lastRawAdc = rawAdc;
            lastCh = ch;
            hasSample = true;
        }
        if (kelvinValid && kelvin > 0u) {
            lastKelvin = kelvin;
        }
        if (hasSample) {
            curLux = lastLux;
            curMlux = lastMlux;
            curRawAdc = lastRawAdc;
            curKelvin = lastKelvin;
            curCh = lastCh;
            haveSample = true;
            bool forceAccept = forceReplay;
            if (hwSample && seededBootSample) {
                seededBootSample = false;
                clearedBootSeed = true;
                forceAccept = true;
            }
            emit = sheng_als_hid_filter_accept_color_ex(&filter, curLux, curKelvin, ms, forceAccept ? 1 : 0) != 0;
        }
        IOLockUnlock(stateLock);
        if (!haveSample) return;

        native_als_hid_stats[5] = static_cast<int32_t>(curLux);
        native_als_hid_stats[7] = static_cast<int32_t>(curKelvin);
        if (clearedBootSeed) {
            setProperty("BootSeededSample", false);
        }
        if (!emit) return;

        setProperty("CurrentLux", static_cast<unsigned long long>(curLux), 32);
        setProperty("CurrentLuxValue", static_cast<unsigned long long>(curLux), 32);
        if (valid) {
            setProperty("RawAdc", static_cast<unsigned long long>(curRawAdc), 32);
        }
        if (curKelvin > 0u) {
            setProperty("CurrentCCT", static_cast<unsigned long long>(curKelvin), 32);
        }
        bool colored = false;
        IOHIDEvent *event = makeEvent(mach_absolute_time(), curLux, curMlux, curKelvin, curCh, &colored);
        if (event) {
            dispatchEvent(event, 0u);
            event->release();
            native_als_hid_stats[2] = native_als_hid_stats[2] + 1;
            if (colored) native_als_hid_stats[9] = native_als_hid_stats[9] + 1;
            const uint32_t dispatched = __atomic_add_fetch(&eventsDispatched, 1u, __ATOMIC_RELAXED);
            setProperty("EventsDispatched", static_cast<unsigned long long>(dispatched), 32);
            if (forceReplay) {
                const uint32_t replays = __atomic_add_fetch(&wakeReplayCount, 1u, __ATOMIC_RELAXED);
                setProperty("WakeReplayCount", static_cast<unsigned long long>(replays), 32);
            }
        }
    }

public:
    IOWorkLoop *getWorkLoop() const override {
        return workLoop;
    }

    bool handleStart(IOService *provider) override {
        if (!IOHIDEventService::handleStart(provider)) return false;

        stateLock = IOLockAlloc();
        workLoop = IOWorkLoop::workLoop();
        if (!stateLock || !workLoop) return false;

        dispatchTimer = IOTimerEventSource::timerEventSource(this, &ShengAlsHidService::dispatchTimerFired);
        if (!dispatchTimer || workLoop->addEventSource(dispatchTimer) != kIOReturnSuccess) {
            OSSafeReleaseNULL(dispatchTimer);
            return false;
        }

        transportStr = OSString::withCString("ADSP");
        manufacturerStr = OSString::withCString("Xiaomi");
        productStr = OSString::withCString("als");
        if (!transportStr || !manufacturerStr || !productStr) return false;

        sheng_als_hid_filter_init(&filter, SHENG_ALS_HID_DEFAULT_INTERVAL_US);
        lastLux = SHENG_ALS_DEFAULT_BOOT_LUX;
        lastMlux = sheng_als_lux_to_mlux(SHENG_ALS_DEFAULT_BOOT_LUX);
        lastRawAdc = 0u;
        lastKelvin = 0u;
        sheng_als_derive_channels(lastLux, lastRawAdc, &lastCh);
        hasSample = true;
        seededBootSample = true;

        setProperty("Built-In", true);
        setProperty("HIDServiceSupport", true);
        setProperty("PrimaryUsagePage", static_cast<unsigned long long>(SHENG_ALS_HID_USAGE_PAGE_APPLE_VENDOR), 32);
        setProperty("PrimaryUsage", static_cast<unsigned long long>(SHENG_ALS_HID_USAGE_ALS), 32);
        setProperty("Orientation", static_cast<unsigned long long>(SHENG_ALS_ORIENTATION_NORTH), 32);
        setProperty("Placement", static_cast<unsigned long long>(SHENG_ALS_PLACEMENT_FRONT), 32);
        setProperty("SensorLocation", static_cast<unsigned long long>(SHENG_ALS_LOCATION_FRONT), 32);
        setProperty("ALSSensorType", static_cast<unsigned long long>(SHENG_ALS_SENSOR_TYPE), 32);
        setProperty("crgb", 1ULL, 32);
        setProperty("ColorSupport", 1ULL, 32);
        setProperty("ALSFastIntegrationTime", static_cast<unsigned long long>(SHENG_ALS_FAST_INTEGRATION_US), 32);
        setProperty("ALSSuperFastIntegrationTime", static_cast<unsigned long long>(SHENG_ALS_SUPER_FAST_INTEGRATION_US), 32);
        setProperty("ALSSlowIntegrationTime", static_cast<unsigned long long>(SHENG_ALS_SLOW_INTEGRATION_US), 32);
        setProperty("ReportInterval", static_cast<unsigned long long>(filter.report_interval_us), 32);
        setProperty("SensorPropertySupported", static_cast<unsigned long long>(SHENG_ALS_SENSOR_PROP_REPORT_INT), 32);
        setProperty("EventsDispatched", 0ULL, 32);
        setProperty("CopyEventCount", 0ULL, 32);
        setProperty("CopyMatchingEventCount", 0ULL, 32);
        setProperty("ReportIntervalSetCount", 0ULL, 32);
        setProperty("WakeReplayCount", 0ULL, 32);
        setProperty("CurrentLux", static_cast<unsigned long long>(lastLux), 32);
        setProperty("CurrentLuxValue", static_cast<unsigned long long>(lastLux), 32);
        setProperty("RawAdc", 0ULL, 32);
        setProperty("BootSeedExecuted", true);
        setProperty("BootSeededSample", true);
        publishContainerID();

        native_als_hid_stats[5] = static_cast<int32_t>(lastLux);
        native_als_hid_stats[6] = static_cast<int32_t>(filter.report_interval_us);
        __atomic_store_n(&gAlsHidService, this, __ATOMIC_RELEASE);
        native_als_hid_stats[0] = 1;
        if (&sheng_als_wake_replay) sheng_als_wake_replay();
        bool hasQueued = false;
        IOLockLock(stateLock);
        hasQueued = pendingValid;
        IOLockUnlock(stateLock);
        if (!hasQueued) {
            onAlsSample(SHENG_ALS_DEFAULT_BOOT_LUX, 0u, SHENG_ALS_FLAG_FORCE_REPLAY);
        }
        return true;
    }

    void handleStop(IOService *provider) override {
        ShengAlsHidService *expected = this;
        (void)__atomic_compare_exchange_n(&gAlsHidService, &expected, nullptr, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
        native_als_hid_stats[0] = 0;
        if (dispatchTimer) {
            dispatchTimer->cancelTimeout();
            if (workLoop) workLoop->removeEventSource(dispatchTimer);
            OSSafeReleaseNULL(dispatchTimer);
        }
        IOHIDEventService::handleStop(provider);
    }

    void free() override {
        ShengAlsHidService *expected = this;
        (void)__atomic_compare_exchange_n(&gAlsHidService, &expected, nullptr, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
        if (dispatchTimer) {
            dispatchTimer->cancelTimeout();
            if (workLoop) workLoop->removeEventSource(dispatchTimer);
            OSSafeReleaseNULL(dispatchTimer);
        }
        OSSafeReleaseNULL(transportStr);
        OSSafeReleaseNULL(manufacturerStr);
        OSSafeReleaseNULL(productStr);
        OSSafeReleaseNULL(workLoop);
        if (stateLock) {
            IOLockFree(stateLock);
            stateLock = nullptr;
        }
        IOHIDEventService::free();
    }

    OSString *getTransport() override { return transportStr; }
    OSString *getManufacturer() override { return manufacturerStr; }
    OSString *getProduct() override { return productStr; }
    UInt32 getLocationID() override { return 5u; }
    UInt32 getVendorID() override { return 0u; }
    UInt32 getProductID() override { return 0u; }
    UInt32 getPrimaryUsagePage() override { return SHENG_ALS_HID_USAGE_PAGE_APPLE_VENDOR; }
    UInt32 getPrimaryUsage() override { return SHENG_ALS_HID_USAGE_ALS; }

    UInt32 getReportInterval() override {
        if (!stateLock) return SHENG_ALS_HID_DEFAULT_INTERVAL_US;
        IOLockLock(stateLock);
        const UInt32 interval = filter.report_interval_us;
        IOLockUnlock(stateLock);
        return interval;
    }

    IOReturn setSystemProperties(OSDictionary *properties) override {
        if (properties && stateLock) {
            if (OSNumber *ri = OSDynamicCast(OSNumber, properties->getObject("ReportInterval"))) {
                const uint32_t clamped = sheng_als_clamp_report_interval_us(ri->unsigned32BitValue());
                IOLockLock(stateLock);
                sheng_als_hid_filter_set_interval(&filter, clamped);
                IOLockUnlock(stateLock);
                setProperty("ReportInterval", static_cast<unsigned long long>(clamped), 32);
                native_als_hid_stats[4] = native_als_hid_stats[4] + 1;
                native_als_hid_stats[6] = static_cast<int32_t>(clamped);
                const uint32_t sets = __atomic_add_fetch(&reportIntervalSetCount, 1u, __ATOMIC_RELAXED);
                setProperty("ReportIntervalSetCount", static_cast<unsigned long long>(sets), 32);
            }
        }
        return IOHIDEventService::setSystemProperties(properties);
    }

    IOHIDEvent *copyEvent(IOHIDEventType type, IOHIDEvent *, IOOptionBits) override {
        if (type != kIOHIDEventTypeAmbientLightSensor || !stateLock) return nullptr;
        IOLockLock(stateLock);
        const bool ok = hasSample;
        const uint32_t lux = lastLux;
        const uint32_t mlux = lastMlux;
        const uint32_t kelvin = lastKelvin;
        const ShengAlsChannels ch = lastCh;
        IOLockUnlock(stateLock);
        if (!ok) return nullptr;
        native_als_hid_stats[3] = native_als_hid_stats[3] + 1;
        const uint32_t copies = __atomic_add_fetch(&copyEventCount, 1u, __ATOMIC_RELAXED);
        setProperty("CopyEventCount", static_cast<unsigned long long>(copies), 32);
        bool colored = false;
        IOHIDEvent *event = makeEvent(mach_absolute_time(), lux, mlux, kelvin, ch, &colored);
        if (event && colored) native_als_hid_stats[9] = native_als_hid_stats[9] + 1;
        return event;
    }

    IOHIDEvent *copyMatchingEvent(OSDictionary *matching) override {
        int hasType = 0;
        uint32_t evType = 0u;
        if (matching) {
            if (OSNumber *typeNum = OSDynamicCast(OSNumber, matching->getObject("EventType"))) {
                hasType = 1;
                evType = typeNum->unsigned32BitValue();
            }
        }
        if (!sheng_als_matching_accepts(hasType, evType)) return nullptr;
        const uint32_t matches = __atomic_add_fetch(&copyMatchingEventCount, 1u, __ATOMIC_RELAXED);
        setProperty("CopyMatchingEventCount", static_cast<unsigned long long>(matches), 32);
        return copyEvent(kIOHIDEventTypeAmbientLightSensor, nullptr, 0u);
    }

    void onAlsSample(uint32_t lux, uint32_t rawAdc, uint32_t flags, uint32_t mlux = 0u) {
        if (!stateLock || !dispatchTimer) return;
        IOLockLock(stateLock);
        pendingLux = lux;
        pendingMlux = mlux ? mlux : sheng_als_lux_to_mlux(lux);
        pendingRawAdc = rawAdc;
        pendingValid = true;
        if ((flags & SHENG_ALS_FLAG_FORCE_REPLAY) != 0u) {
            pendingForceReplay = true;
        } else {
            pendingHardwareSample = true;
        }
        IOLockUnlock(stateLock);
        native_als_hid_stats[1] = native_als_hid_stats[1] + 1;
        dispatchTimer->setTimeoutUS(1);
    }

    void onCctSample(uint32_t kelvin) {
        if (!stateLock || !dispatchTimer || kelvin == 0u) return;
        IOLockLock(stateLock);
        pendingKelvin = kelvin;
        pendingKelvinValid = true;
        IOLockUnlock(stateLock);
        native_als_hid_stats[8] = native_als_hid_stats[8] + 1;
        dispatchTimer->setTimeoutUS(1);
    }
};

OSDefineMetaClassAndStructors(ShengAlsHidService, IOHIDEventService)

extern "C" IOService *sheng_als_hid_allocate(void) {
    return new ShengAlsHidService;
}

extern "C" int sheng_als_hid_active(void) {
    return __atomic_load_n(&gAlsHidService, __ATOMIC_ACQUIRE) != nullptr ? 1 : 0;
}

extern "C" void sheng_als_hid_report_sample(uint32_t lux, uint32_t raw_adc, uint32_t flags) {
    ShengAlsHidService *svc = __atomic_load_n(&gAlsHidService, __ATOMIC_ACQUIRE);
    if (svc) svc->onAlsSample(lux, raw_adc, flags);
}

extern "C" void sheng_als_hid_report_lux(uint32_t mlux) {
    ShengAlsHidService *svc = __atomic_load_n(&gAlsHidService, __ATOMIC_ACQUIRE);
    if (svc) svc->onAlsSample(sheng_als_mlux_to_lux(mlux), 0u, 0u, mlux);
}

extern "C" void sheng_als_hid_report_cct(uint32_t kelvin) {
    ShengAlsHidService *svc = __atomic_load_n(&gAlsHidService, __ATOMIC_ACQUIRE);
    if (svc) svc->onCctSample(kelvin);
}
