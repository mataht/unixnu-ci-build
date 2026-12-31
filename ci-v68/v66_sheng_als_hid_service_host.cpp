// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real-source host verification of ShengAlsHidService.cpp + ShengAls.c + QcomQrtr.c (Cure K66-3):
//   1. handleStart() sets BOTH BootSeedExecuted=true (permanent) and BootSeededSample=true (dynamic)
//      and exposes finite 100-lux sample via copyEvent/copyMatchingEvent at t=0.000s.
//   2. Live ADSP QSH samples (e.g. 169 lux on Boot-67, or 100 lux < 250 ms) clear BootSeededSample=false
//      while permanently retaining BootSeedExecuted=true in IORegistry.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

using UInt32 = uint32_t;
using IOOptionBits = uint32_t;
using IOReturn = int32_t;
using IOHIDEventType = uint32_t;
static constexpr IOReturn kIOReturnSuccess = 0;
static constexpr IOHIDEventType kIOHIDEventTypeAmbientLightSensor = 12u;
static constexpr uint64_t NSEC_PER_MSEC = 1000000ULL;
#define mach_absolute_time v66_mock_mach_absolute_time
#define absolutetime_to_nanoseconds v66_mock_absolutetime_to_nanoseconds
static uint64_t gMockNowNs = 10000000ULL;
static inline uint64_t v66_mock_mach_absolute_time(void) { return gMockNowNs; }
static inline void v66_mock_absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *result) { *result = abstime; }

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
    gDispatchedEvents.clear();
    gLastCreatedTimer = nullptr;
    std::memset(&gQrtrBus, 0, sizeof(gQrtrBus));
    std::memset(gLastPkt, 0, sizeof(gLastPkt));
    qcom_qrtr_init(&gQrtrBus, 1u, mock_send, nullptr);
    sheng_als_attach();
    IOService provider{};
    auto *svc = static_cast<ShengAlsHidService *>(sheng_als_hid_allocate());
    assert(svc->handleStart(&provider));
    assert(sheng_als_hid_active() == 1);

    // 1. At boot (t = 0.000s), BOTH BootSeedExecuted and BootSeededSample are true!
    assert(svc->boolProps.count("BootSeedExecuted") == 1u && svc->boolProps["BootSeedExecuted"] == true);
    assert(svc->boolProps.count("BootSeededSample") == 1u && svc->boolProps["BootSeededSample"] == true);
    assert(svc->numProps["CurrentLux"] == SHENG_ALS_DEFAULT_BOOT_LUX);
    IOHIDEvent *bootEv = svc->copyMatchingEvent(nullptr);
    assert(bootEv != nullptr && bootEv->level == 100u);
    bootEv->release();

    assert(gLastCreatedTimer != nullptr && gLastCreatedTimer->armed);
    gLastCreatedTimer->fireIfArmed();
    assert(gDispatchedEvents.size() == 1u && gDispatchedEvents[0].level == 100u);

    // 2. Live ADSP QSH hardware sample arrives (169 lux, rawAdc = 4120, matching Boot-67 live log):
    //    BootSeededSample flips to false, while BootSeedExecuted remains permanently true!
    gMockNowNs += 35ULL * NSEC_PER_MSEC;
    sheng_als_hid_report_sample(169u, 4120u, 0u);
    assert(gLastCreatedTimer->armed);
    gLastCreatedTimer->fireIfArmed();
    assert(gDispatchedEvents.size() == 2u);
    assert(gDispatchedEvents[1].level == 169u && gDispatchedEvents[1].ch0 == 4120u);
    assert(svc->boolProps["BootSeededSample"] == false);
    assert(svc->boolProps["BootSeedExecuted"] == true);
    assert(svc->numProps["CurrentLux"] == 169ULL && svc->numProps["CurrentLuxValue"] == 169ULL);
    assert(svc->numProps["RawAdc"] == 4120ULL);

    // 3. Subsequent wake replay and ambient changes keep BootSeedExecuted == true permanently!
    gMockNowNs += 500ULL * NSEC_PER_MSEC;
    sheng_als_hid_report_sample(169u, 4120u, SHENG_ALS_FLAG_FORCE_REPLAY);
    gLastCreatedTimer->fireIfArmed();
    assert(gDispatchedEvents.size() == 3u);
    assert(svc->boolProps["BootSeededSample"] == false);
    assert(svc->boolProps["BootSeedExecuted"] == true);

    svc->handleStop(&provider);
    svc->release();
    std::puts("PASS K66-3: ShengAlsHidService permanent BootSeedExecuted=true & dynamic BootSeededSample verified");
    return 0;
}
