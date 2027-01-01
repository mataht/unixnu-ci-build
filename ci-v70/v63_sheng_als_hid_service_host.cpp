// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real-source host verification of ShengAlsHidService.cpp + ShengAls.c + QcomQrtr.c:
//   1. handleStart() synchronously exposes finite 100-lux sample via copyEvent/copyMatchingEvent
//      at t=0.000s (never nullptr!) and queues an immediate initial 100-lux IOHIDEvent even before
//      ADSP QSH sends any ON_CHANGE indication.
//   2. First real ADSP QSH STD_SENSOR_EVENT overwrites the boot seed, clears BootSeededSample=false,
//      and dispatches immediately even if integer lux == 100 within < 250 ms of boot.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

// ---- Minimal IOKit / XNU C++ mock headers for ShengAlsHidService.cpp ----
using UInt32 = uint32_t;
using IOOptionBits = uint32_t;
using IOReturn = int32_t;
using IOHIDEventType = uint32_t;
static constexpr IOReturn kIOReturnSuccess = 0;
static constexpr IOHIDEventType kIOHIDEventTypeAmbientLightSensor = 12u;
static constexpr uint64_t NSEC_PER_MSEC = 1000000ULL;
#define mach_absolute_time v63_mock_mach_absolute_time
#define absolutetime_to_nanoseconds v63_mock_absolutetime_to_nanoseconds
static uint64_t gMockNowNs = 10000000ULL; // 10 ms at boot
static inline uint64_t v63_mock_mach_absolute_time(void) { return gMockNowNs; }
static inline void v63_mock_absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *result) { *result = abstime; }

struct IOLock { std::mutex m; };
static inline IOLock *IOLockAlloc(void) { return new IOLock(); }
static inline void IOLockFree(IOLock *l) { delete l; }
static inline void IOLockLock(IOLock *l) { l->m.lock(); }
static inline void IOLockUnlock(IOLock *l) { l->m.unlock(); }

class OSObject {
public:
    int refCount = 1;
    virtual ~OSObject() = default;
    virtual void retain() { ++refCount; }
    virtual void release() { if (--refCount <= 0) delete this; }
    virtual void free() { delete this; }
};
#define OSDynamicCast(cls, obj) dynamic_cast<cls *>(obj)
#define OSSafeReleaseNULL(ptr) do { if (ptr) { (ptr)->release(); (ptr) = nullptr; } } while (0)
#define OSDeclareDefaultStructors(cls) public: cls() = default; ~cls() override = default; private:
#define OSDefineMetaClassAndStructors(cls, super)

class OSString : public OSObject {
public:
    std::string s;
    static OSString *withCString(const char *c) {
        auto *o = new OSString();
        o->s = c ? c : "";
        return o;
    }
};
class OSNumber : public OSObject {
public:
    uint64_t v = 0;
    static OSNumber *withNumber(uint64_t val) {
        auto *o = new OSNumber();
        o->v = val;
        return o;
    }
    uint32_t unsigned32BitValue() const { return static_cast<uint32_t>(v); }
};
class OSData : public OSObject {
public:
    std::vector<uint8_t> b;
    unsigned getLength() const { return static_cast<unsigned>(b.size()); }
    const void *getBytesNoCopy() const { return b.data(); }
};
class OSDictionary : public OSObject {
public:
    std::map<std::string, OSObject *> m;
    ~OSDictionary() override {
        for (auto &kv : m) if (kv.second) kv.second->release();
    }
    void setObject(const char *k, OSObject *o) {
        if (o) o->retain();
        if (m[k]) m[k]->release();
        m[k] = o;
    }
    OSObject *getObject(const char *k) const {
        auto it = m.find(k);
        return it == m.end() ? nullptr : it->second;
    }
};

static const int gIODTPlane = 1;
class IORegistryEntry : public OSObject {
public:
    std::map<std::string, uint64_t> numProps;
    std::map<std::string, bool> boolProps;
    std::map<std::string, std::string> strProps;
    static IORegistryEntry *fromPath(const char *, int) { return nullptr; }
    OSObject *getProperty(const char *) const { return nullptr; }
    void setProperty(const char *k, bool v) { boolProps[k] = v; }
    void setProperty(const char *k, const char *v) { strProps[k] = v ? v : ""; }
    void setProperty(const char *k, unsigned long long v, unsigned) { numProps[k] = v; }
};

class IOService : public IORegistryEntry {};
class IOTimerEventSource;
class IOWorkLoop : public OSObject {
public:
    static IOWorkLoop *workLoop() { return new IOWorkLoop(); }
    IOReturn addEventSource(IOTimerEventSource *) { return kIOReturnSuccess; }
    void removeEventSource(IOTimerEventSource *) {}
};

class IOTimerEventSource;
static IOTimerEventSource *gLastCreatedTimer = nullptr;

class IOTimerEventSource : public OSObject {
public:
    using Action = void (*)(OSObject *, IOTimerEventSource *);
    OSObject *owner = nullptr;
    Action action = nullptr;
    bool armed = false;
    static IOTimerEventSource *timerEventSource(OSObject *o, Action a) {
        auto *t = new IOTimerEventSource();
        t->owner = o;
        t->action = a;
        gLastCreatedTimer = t;
        return t;
    }
    void setTimeoutUS(uint32_t) { armed = true; }
    void cancelTimeout() { armed = false; }
    void fireIfArmed() {
        if (armed) {
            armed = false;
            action(owner, this);
        }
    }
};

class IOHIDEvent : public OSObject {
public:
    uint64_t ts = 0;
    uint32_t level = 0, ch0 = 0, ch1 = 0, ch2 = 0, ch3 = 0;
    static IOHIDEvent *ambientLightSensorEvent(uint64_t t, uint32_t l, uint32_t c0, uint32_t c1, uint32_t c2, uint32_t c3, IOOptionBits) {
        auto *e = new IOHIDEvent();
        e->ts = t; e->level = l; e->ch0 = c0; e->ch1 = c1; e->ch2 = c2; e->ch3 = c3;
        return e;
    }
};

struct DispatchedAlsEvent {
    uint32_t level;
    uint32_t ch0;
};
static std::vector<DispatchedAlsEvent> gDispatchedEvents;

class IOHIDEventService : public IOService {
public:
    virtual IOWorkLoop *getWorkLoop() const { return nullptr; }
    virtual bool handleStart(IOService *) { return true; }
    virtual void handleStop(IOService *) {}
    virtual OSString *getTransport() { return nullptr; }
    virtual OSString *getManufacturer() { return nullptr; }
    virtual OSString *getProduct() { return nullptr; }
    virtual UInt32 getLocationID() { return 0; }
    virtual UInt32 getVendorID() { return 0; }
    virtual UInt32 getProductID() { return 0; }
    virtual UInt32 getPrimaryUsagePage() { return 0; }
    virtual UInt32 getPrimaryUsage() { return 0; }
    virtual UInt32 getReportInterval() { return 0; }
    virtual IOReturn setSystemProperties(OSDictionary *) { return kIOReturnSuccess; }
    virtual IOHIDEvent *copyEvent(IOHIDEventType, IOHIDEvent *, IOOptionBits) { return nullptr; }
    virtual IOHIDEvent *copyMatchingEvent(OSDictionary *) { return nullptr; }
    void dispatchEvent(IOHIDEvent *ev, IOOptionBits) {
        if (ev) gDispatchedEvents.push_back({ev->level, ev->ch0});
    }
};

extern "C" IOHIDEvent *sheng_als_ambient_event_color(
    uint64_t time_stamp, uint32_t level, uint32_t color_space,
    uint64_t x_bits, uint64_t y_bits, uint64_t z_bits, uint32_t options) {
    return IOHIDEvent::ambientLightSensorEvent(
        time_stamp, level, color_space,
        static_cast<uint32_t>(x_bits >> 32),
        static_cast<uint32_t>(y_bits >> 32),
        static_cast<uint32_t>(z_bits >> 32), options);
}
extern "C" void sheng_als_event_set_double(IOHIDEvent *, uint32_t, uint64_t, uint32_t) {}

#define TEST_NO_IOKIT_HEADERS 1
#define TEST_ALS_COLOR_HOOKS 1
#include "ShengAlsHidService_noinc.cpp"

extern "C" {
#include "QcomQrtr.h"
#include "QcomQshAls.h"
extern void sheng_als_attach(void);
}

static uint32_t gBootAlsMode = 2u;
static QcomQrtr gQrtrBus;
static uint8_t gLastPkt[512];

extern "C" int PE_parse_boot_argn(const char *name, void *ptr, int max_arg) {
    if (std::strcmp(name, "als") == 0 && max_arg == (int)sizeof(uint32_t)) {
        std::memcpy(ptr, &gBootAlsMode, sizeof(uint32_t));
        return 1;
    }
    return 0;
}
extern "C" uint64_t sheng_als_now_ms(void) { return gMockNowNs / NSEC_PER_MSEC; }
extern "C" void sheng_backlight_set_als(int32_t) {}
static int mock_send(void *, const uint8_t *pkt, uint32_t len) {
    if (len <= sizeof(gLastPkt)) std::memcpy(gLastPkt, pkt, len);
    return 0;
}
extern "C" int sheng_qrtr_register_port(uint32_t svc, uint32_t inst, uint32_t port, QcomQrtrReceive rx, void *ctx) {
    return qcom_qrtr_add_service(&gQrtrBus, svc, inst, port, rx, ctx);
}
extern "C" int sheng_qrtr_send_data(uint32_t fp, uint32_t n, uint32_t p, const uint8_t *d, uint32_t l) {
    return qcom_qrtr_send_data(&gQrtrBus, fp, n, p, d, l);
}
extern "C" void sheng_qrtr_set_service_hook(QcomQrtrServiceEvent h, void *ctx) {
    qcom_qrtr_set_service_hook(&gQrtrBus, h, ctx);
}

int main() {
    // Case A: ShengAlsHidService starts BEFORE sheng_als_attach() (or while QSH has 0 events).
    gDispatchedEvents.clear();
    gLastCreatedTimer = nullptr;
    IOService provider{};
    auto *svc = static_cast<ShengAlsHidService *>(sheng_als_hid_allocate());
    assert(svc->handleStart(&provider));
    assert(sheng_als_hid_active() == 1);

    // 1. Even BEFORE timer fires, copyEvent / copyMatchingEvent MUST immediately return 100 lux (never nullptr!).
    assert(svc->boolProps["BootSeededSample"] == true);
    assert(svc->numProps["CurrentLux"] == SHENG_ALS_DEFAULT_BOOT_LUX);
    IOHIDEvent *bootEv = svc->copyMatchingEvent(nullptr);
    assert(bootEv != nullptr && bootEv->level == 100u && bootEv->ch0 == 100u);
    bootEv->release();

    // 2. Firing the 1us workloop timer dispatches the initial 100-lux IOHIDEvent to CoreBrightness!
    assert(gLastCreatedTimer != nullptr && gLastCreatedTimer->armed);
    gLastCreatedTimer->fireIfArmed();
    assert(gDispatchedEvents.size() == 1u && gDispatchedEvents[0].level == 100u && gDispatchedEvents[0].ch0 == 100u);

    // 3. First real hardware QSH sample arriving 20 ms later with SAME 100 lux + real rawAdc=2450
    //    MUST NOT be dropped by the 250ms duplicate-lux filter: it must force-emit and clear BootSeededSample!
    gMockNowNs += 20ULL * NSEC_PER_MSEC; // +20 ms (< 250 ms default interval!)
    sheng_als_hid_report_sample(100u, 2450u, 0u /* hardware sample, not wake replay */);
    assert(gLastCreatedTimer->armed);
    gLastCreatedTimer->fireIfArmed();
    assert(gDispatchedEvents.size() == 2u);
    assert(gDispatchedEvents[1].level == 100u && gDispatchedEvents[1].ch0 == 2450u);
    assert(svc->boolProps["BootSeededSample"] == false);
    assert(svc->numProps["RawAdc"] == 2450ULL);

    // 4. Subsequent duplicate hardware 100-lux sample 10 ms later IS rate-limited by 250ms filter as normal,
    //    while a lux change to 14 lux dispatches immediately!
    gMockNowNs += 10ULL * NSEC_PER_MSEC;
    sheng_als_hid_report_sample(100u, 2455u, 0u);
    gLastCreatedTimer->fireIfArmed();
    assert(gDispatchedEvents.size() == 2u);

    gMockNowNs += 10ULL * NSEC_PER_MSEC;
    sheng_als_hid_report_sample(14u, 380u, 0u);
    gLastCreatedTimer->fireIfArmed();
    assert(gDispatchedEvents.size() == 3u && gDispatchedEvents[2].level == 14u && gDispatchedEvents[2].ch0 == 380u);
    assert(svc->numProps["CurrentLux"] == 14ULL);

    // Case B: sheng_als_attach() runs FIRST, then ShengAlsHidService::handleStart() replays 100 lux from ShengAls cache.
    svc->handleStop(&provider);
    svc->release();
    gDispatchedEvents.clear();
    gBootAlsMode = 2u;
    qcom_qrtr_init(&gQrtrBus, 1u, mock_send, nullptr);
    sheng_als_attach();
    auto *svc2 = static_cast<ShengAlsHidService *>(sheng_als_hid_allocate());
    assert(svc2->handleStart(&provider));
    assert(gLastCreatedTimer != nullptr && gLastCreatedTimer->armed);
    gLastCreatedTimer->fireIfArmed();
    assert(gDispatchedEvents.size() == 1u && gDispatchedEvents[0].level == 100u);
    svc2->handleStop(&provider);
    svc2->release();

    std::puts("PASS ShengAlsHidService + ShengAls zero-second 100-lux boot seed & first-QSH-sample overwrite");
    return 0;
}
