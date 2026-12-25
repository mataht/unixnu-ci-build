// Host test of the combo PHY's mode changes in QcomDwc3.cpp. Built and run by tests/check_phy_mode.py.
// The model: DisplayPort-only mode stops the USB 3 half, only a full init starts it again, and the controller becomes ready after a
// reset only if the clock selected for it runs.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>

static unsigned checks;
#define CHECK(x) do {++checks; if (!(x)) {std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); std::exit(1);}} while (0)

struct IOMemoryMap {void release() {}};
struct Region {IOMemoryMap *map; volatile uint32_t *va;};
struct IOLock {int depth;};
static void IOLockLock(IOLock *l) {CHECK(!l->depth++);}
static void IOLockUnlock(IOLock *l) {CHECK(!--l->depth);}
static void IOSleep(unsigned) {}
static void barrier() {}
#define IOLog(...) ((void)0)

static uint32_t gccMem[0x60000 / 4], scratchMem[0x40], phyMem[0x3000 / 4], tlmmMem[0x30000 / 4], globalsMem[0x2000 / 4];
static IOMemoryMap map;
static Region gGcc = {&map, gccMem}, gScratch = {&map, scratchMem}, gQmpPhy = {&map, phyMem}, gGlobals = {&map, globalsMem};
static uint32_t native_usb_stats[64];
static IOLock lock, *gPhyMuxLock = &lock;
static bool gSuperSpeed, gDpModeActive, gDpFourLane, gDpReverse, gUsbSsDisabled, gHostRoleActive, gDeviceStackAllowed;
static bool gRetimerReady = true, gRetimerPowered = true;
static uint8_t gRetimerMode = 1;
static uint32_t gCoreTransitioning;
enum Role {kRoleNone, kRoleDevice, kRoleHost};
static int gCoreRole = kRoleDevice;
struct QcomDwc3Nub {static void route(QcomDwc3Nub *) {}};
struct QcomDwc3HostTracker {bool device_role;};
static QcomDwc3HostTracker gUsbHostTracker;
static void qcom_dwc3_host_tracker_set_role(QcomDwc3HostTracker *t, bool d) {t->device_role = d;}
#include "QcomQmpUsb3.h"

static bool usb3Running, initWorks = true;
static unsigned inits;
static uint32_t com(uint32_t offset) {return phyMem[offset / 4];}
static void settle() {if (com(kQmpComMode) == 2) usb3Running = false;}
static bool mapRegion(Region &r, uint64_t, uint64_t) {r = {&map, tlmmMem}; return true;}
static bool rcg(uint32_t, uint32_t) {return true;}
static bool branch(uint32_t) {return true;}
static bool retimerInit(bool, bool) {CHECK(lock.depth == 1); gRetimerPowered = true; gRetimerMode = 1; return true;}
static bool qmpInit(bool reverse) {
    CHECK(lock.depth == 1);
    ++inits;
    phyMem[kQmpComMode / 4] = 1; phyMem[kQmpComTypec / 4] = 2u | reverse;
    return usb3Running = initWorks;
}
static bool clockRuns() {return (scratchMem[2] & 1u) || usb3Running;}
static uint32_t hostQuirksMask() {return 0x40e;}
static void vbusOverride(bool) {}
static void clocksAndResets() {}
static void reinitEusb2ForRole(bool) {}
static void applyDwc3HostQuirks(bool) {}
static bool ready;
static void waitXhciCnrClear() {ready = clockRuns();}
static void selectUtmiClock();
static void selectPipeClock();
#include "phy-mode.inc"

static void plug(bool reverse) {tlmmMem[(11 * 0x1000 + 4) / 4] = reverse;}
static void dp(bool active, bool four, bool reverse) {CHECK(qcom_qmp_set_dp_mode(active, four, reverse) == 0); settle();}
static void role(int r) {followOrientation(r == kRoleHost); ready = false; setCoreRole(r);}
static bool pipeClock() {return !(scratchMem[2] & 0x109u);}
static void boot(bool reverse) {
    for (auto &w : phyMem) w = 0;
    scratchMem[2] = 0; native_usb_stats[34] = 0; gCoreRole = kRoleDevice; gDpModeActive = gDpFourLane = gDpReverse = false;
    initWorks = true; plug(reverse); gSuperSpeed = superSpeedInit(); selectPipeClock(); inits = 0;
    CHECK(gSuperSpeed && usb3Running);
}

int main() {
    // A dock, a monitor that takes all four lanes, the dock again: USB 3 and the controller work each time.
    boot(true); role(kRoleHost); CHECK(ready && pipeClock());
    dp(true, false, true); CHECK(usb3Running && com(kQmpComMode) == 3 && !inits);     // a running link is left alone
    dp(true, true, true); CHECK(!usb3Running && !pipeClock() && clockRuns());
    dp(false, false, true); CHECK(usb3Running && pipeClock() && com(kQmpComMode) == 1 && inits == 1);
    role(kRoleDevice); role(kRoleHost); CHECK(ready && usb3Running && pipeClock());
    dp(true, false, true); CHECK(usb3Running && com(kQmpComMode) == 3 && !(com(kQmpComResetOvrd) & 0xfu));

    // Replugged so fast that the unplug is never seen, and the role comes first or last.
    for (const bool roleFirst : {false, true}) {
        boot(true); role(kRoleHost); dp(true, true, true);
        if (roleFirst) {role(kRoleDevice); role(kRoleHost); CHECK(ready);}
        dp(true, false, true); CHECK(usb3Running && pipeClock() && com(kQmpComMode) == 3);
        if (!roleFirst) {role(kRoleDevice); role(kRoleHost); CHECK(ready);}
    }
    // Four lanes to four lanes with the plug turned: still no USB 3, and it comes back afterwards.
    boot(false); dp(true, true, false); dp(true, true, true); CHECK(!usb3Running && !inits);
    dp(false, false, false); CHECK(usb3Running && inits == 1);

    // The plug's orientation is compared with what the PHY was last given, whoever gave it.
    boot(true); dp(true, false, true); dp(false, false, false); CHECK((com(kQmpComTypec) & 1u) == 0);
    role(kRoleHost); CHECK((com(kQmpComTypec) & 1u) == 1 && usb3Running);
    // DisplayPort that starts while the orientation is being followed does not cost USB 3 for the rest of the boot.
    boot(true); dp(true, false, true); CHECK(superSpeedInit() && gSuperSpeed);

    // An unplug powers the retimer down; the next role powers it up again, also after four lanes.
    boot(true); dp(true, true, true); dp(false, false, true); gRetimerPowered = false; gRetimerMode = 0;
    role(kRoleHost); CHECK(gRetimerPowered && ready && usb3Running && pipeClock() && inits == 1);

    // A PHY that does not start leaves USB 2 working, and USB 3 turned off by boot argument stays off.
    boot(true); dp(true, true, true); initWorks = false; dp(false, false, true); CHECK(!gSuperSpeed && !pipeClock() && clockRuns());
    role(kRoleHost); CHECK(ready);
    boot(true); gSuperSpeed = false; selectUtmiClock(); dp(true, true, true); dp(false, false, true); CHECK(!inits && clockRuns());
    std::printf("PASS combo PHY modes: %u checks\n", checks);
}
